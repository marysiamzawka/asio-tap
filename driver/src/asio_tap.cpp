// ASIO Tap: a pass-through ASIO driver. It wraps a real ASIO driver (named in asio_tap.ini),
// forwards every call unchanged, and hands the real driver its own buffer-switch callbacks.
// Those call the host's callback first, then copy the finished output half into a
// lock-free ring (see capture.h). The device-bound buffers are only ever read.

#include "asio_abi.h"
#include "capture.h"
#include "log.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

// {E0CEF960-4679-406D-B832-0334BDCB04C0}
static const CLSID CLSID_AsioTap = {0xe0cef960, 0x4679, 0x406d, {0xb8, 0x32, 0x03, 0x34, 0xbd, 0xcb, 0x04, 0xc0}};

namespace {

HMODULE g_module = nullptr;
std::atomic<long> g_objects{0};
std::atomic<long> g_locks{0};

// ASIO callbacks carry no user pointer and a process runs one ASIO stream at a time, so the
// trampolines reach the host's callbacks and the capture through globals.
ASIOCallbacks g_host_cb{};  // written in createBuffers before the stream exists
ASIOCallbacks g_proxy_cb{}; // what the real driver sees
std::atomic<Capture *> g_capture{nullptr};

std::string narrow(const std::wstring &w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring module_dir() {
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(g_module, path, MAX_PATH);
    std::wstring p(path, n);
    const size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : p.substr(0, slash);
}

std::wstring host_exe_stem() {
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring p(path, n);
    const size_t slash = p.find_last_of(L"\\/");
    if (slash != std::wstring::npos) p = p.substr(slash + 1);
    const size_t dot = p.find_last_of(L'.');
    if (dot != std::wstring::npos) p = p.substr(0, dot);
    return p;
}

std::wstring guid_str(REFGUID g) {
    wchar_t buf[64];
    StringFromGUID2(g, buf, 64);
    return buf;
}

struct Config {
    std::wstring driver = L"Focusrite USB ASIO";
    std::wstring output_dir;
    bool tap = true;  // false = pure pass-through, our callbacks are never installed
    bool wav = false; // write the raw tap to a WAV per stream
    bool output = true;
    std::wstring output_device;
    double target_ms = 40.0;
    double max_ms = 200.0;

    bool capture_wanted() const { return tap && (wav || output); }
};

Config load_config() {
    Config c;
    const std::wstring dir = module_dir();
    const std::wstring ini = dir + L"\\asio_tap.ini";
    wchar_t buf[512];
    GetPrivateProfileStringW(L"tap", L"driver", c.driver.c_str(), buf, 512, ini.c_str());
    c.driver = buf;
    GetPrivateProfileStringW(L"tap", L"output_dir", L"", buf, 512, ini.c_str());
    c.output_dir = buf[0] ? buf : dir + L"\\captures";
    c.tap = GetPrivateProfileIntW(L"tap", L"enabled", 1, ini.c_str()) != 0;
    c.wav = GetPrivateProfileIntW(L"tap", L"wav", 0, ini.c_str()) != 0;
    c.output = GetPrivateProfileIntW(L"output", L"enabled", 1, ini.c_str()) != 0;
    GetPrivateProfileStringW(L"output", L"device", L"", buf, 512, ini.c_str());
    c.output_device = buf;
    c.target_ms = GetPrivateProfileIntW(L"output", L"target_ms", 40, ini.c_str());
    c.max_ms = GetPrivateProfileIntW(L"output", L"max_ms", 200, ini.c_str());
    return c;
}

// looks up HKLM\SOFTWARE\ASIO\<name>\CLSID
bool resolve_driver_clsid(const std::wstring &name, CLSID &out) {
    HKEY key;
    const std::wstring path = L"SOFTWARE\\ASIO\\" + name;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) return false;
    wchar_t buf[128];
    DWORD size = sizeof(buf);
    DWORD type = 0;
    const LONG r = RegQueryValueExW(key, L"CLSID", nullptr, &type, reinterpret_cast<BYTE *>(buf), &size);
    RegCloseKey(key);
    if (r != ERROR_SUCCESS || type != REG_SZ) return false;
    buf[127] = 0;
    return SUCCEEDED(CLSIDFromString(buf, &out));
}

void __cdecl proxy_buffer_switch(long index, ASIOBool direct) {
    if (g_host_cb.bufferSwitch) g_host_cb.bufferSwitch(index, direct);
    if (Capture *c = g_capture.load(std::memory_order_acquire)) c->on_buffer(index);
}

ASIOTime *__cdecl proxy_buffer_switch_time_info(ASIOTime *params, long index, ASIOBool direct) {
    ASIOTime *ret = params;
    if (g_host_cb.bufferSwitchTimeInfo) {
        ret = g_host_cb.bufferSwitchTimeInfo(params, index, direct);
    } else if (g_host_cb.bufferSwitch) {
        g_host_cb.bufferSwitch(index, direct);
    }
    if (Capture *c = g_capture.load(std::memory_order_acquire)) c->on_buffer(index);
    return ret;
}

class AsioTap final : public IASIO {
public:
    AsioTap() { g_objects.fetch_add(1); }

    ~AsioTap() {
        if (real_) {
            // releasing the real driver stops any callbacks before we free the capture
            real_->Release();
            real_ = nullptr;
        }
        teardown_capture();
        logf("ASIO Tap instance destroyed");
        g_objects.fetch_sub(1);
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == CLSID_AsioTap) {
            *ppv = static_cast<IASIO *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(refs_.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override {
        const long r = refs_.fetch_sub(1) - 1;
        if (r == 0) delete this;
        return static_cast<ULONG>(r);
    }

    // IASIO
    ASIOBool __thiscall init(void *sysHandle) override {
        if (!real_) {
            cfg_ = load_config();
            CreateDirectoryW(cfg_.output_dir.c_str(), nullptr);
            log_open(cfg_.output_dir + L"\\asio_tap.log");
            wchar_t exe[MAX_PATH];
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            logf("init: host '%s', wrapping '%s', tap=%d wav=%d output=%d device='%s'", narrow(exe).c_str(),
                 narrow(cfg_.driver).c_str(), cfg_.tap ? 1 : 0, cfg_.wav ? 1 : 0, cfg_.output ? 1 : 0,
                 narrow(cfg_.output_device).c_str());

            CLSID real_clsid;
            if (!resolve_driver_clsid(cfg_.driver, real_clsid)) {
                set_error("ASIO Tap: wrapped driver not found in registry");
                logf("init: no HKLM\\SOFTWARE\\ASIO\\%s\\CLSID", narrow(cfg_.driver).c_str());
                return ASIOFalse;
            }
            if (real_clsid == CLSID_AsioTap) {
                set_error("ASIO Tap: refusing to wrap itself");
                logf("init: configured driver is ASIO Tap itself");
                return ASIOFalse;
            }
            const HRESULT hr = CoCreateInstance(real_clsid, nullptr, CLSCTX_INPROC_SERVER, real_clsid,
                                                reinterpret_cast<void **>(&real_));
            if (FAILED(hr) || !real_) {
                real_ = nullptr;
                set_error("ASIO Tap: cannot create wrapped driver");
                logf("init: CoCreateInstance(%s) failed, hr=0x%08lX", narrow(guid_str(real_clsid)).c_str(),
                     static_cast<unsigned long>(hr));
                return ASIOFalse;
            }
            logf("init: created wrapped driver %s", narrow(guid_str(real_clsid)).c_str());
        }
        const ASIOBool ok = real_->init(sysHandle);
        char name[64] = {};
        real_->getDriverName(name);
        logf("init: wrapped driver '%s' init -> %ld", name, ok);
        return ok;
    }

    void __thiscall getDriverName(char *name) override {
        if (!name) return;
        if (real_) {
            real_->getDriverName(name);
        } else {
            strcpy_s(name, 32, "ASIO Tap");
        }
    }

    long __thiscall getDriverVersion() override { return real_ ? real_->getDriverVersion() : 1; }

    void __thiscall getErrorMessage(char *string) override {
        if (!string) return;
        if (!error_.empty() || !real_) {
            strncpy_s(string, 124, error_.empty() ? "ASIO Tap: not initialized" : error_.c_str(), _TRUNCATE);
        } else {
            real_->getErrorMessage(string);
        }
    }

    ASIOError __thiscall start() override {
        if (!real_) return ASE_NotPresent;
        const ASIOError e = real_->start();
        logf("start -> %ld", e);
        return e;
    }

    ASIOError __thiscall stop() override {
        if (!real_) return ASE_NotPresent;
        const ASIOError e = real_->stop();
        logf("stop -> %ld", e);
        return e;
    }

    ASIOError __thiscall getChannels(long *in, long *out) override {
        return real_ ? real_->getChannels(in, out) : ASE_NotPresent;
    }
    ASIOError __thiscall getLatencies(long *in, long *out) override {
        return real_ ? real_->getLatencies(in, out) : ASE_NotPresent;
    }
    ASIOError __thiscall getBufferSize(long *mn, long *mx, long *pref, long *gran) override {
        return real_ ? real_->getBufferSize(mn, mx, pref, gran) : ASE_NotPresent;
    }
    ASIOError __thiscall canSampleRate(ASIOSampleRate r) override {
        return real_ ? real_->canSampleRate(r) : ASE_NotPresent;
    }
    ASIOError __thiscall getSampleRate(ASIOSampleRate *r) override {
        return real_ ? real_->getSampleRate(r) : ASE_NotPresent;
    }
    ASIOError __thiscall setSampleRate(ASIOSampleRate r) override {
        if (!real_) return ASE_NotPresent;
        const ASIOError e = real_->setSampleRate(r);
        logf("setSampleRate(%.0f) -> %ld", r, e);
        return e;
    }
    ASIOError __thiscall getClockSources(ASIOClockSource *c, long *n) override {
        return real_ ? real_->getClockSources(c, n) : ASE_NotPresent;
    }
    ASIOError __thiscall setClockSource(long ref) override {
        return real_ ? real_->setClockSource(ref) : ASE_NotPresent;
    }
    ASIOError __thiscall getSamplePosition(ASIOSamples *s, ASIOTimeStamp *t) override {
        return real_ ? real_->getSamplePosition(s, t) : ASE_NotPresent;
    }
    ASIOError __thiscall getChannelInfo(ASIOChannelInfo *info) override {
        return real_ ? real_->getChannelInfo(info) : ASE_NotPresent;
    }

    ASIOError __thiscall createBuffers(ASIOBufferInfo *infos, long n, long size, ASIOCallbacks *cb) override {
        if (!real_) return ASE_NotPresent;
        teardown_capture();

        ASIOCallbacks *effective = cb;
        if (cfg_.capture_wanted() && cb) {
            // only the buffer-switch callbacks are trampolined (that's where the audio is);
            // sampleRateDidChange and asioMessage are passed as the host's own pointers
            g_host_cb = *cb;
            g_proxy_cb = {};
            g_proxy_cb.bufferSwitch = &proxy_buffer_switch;
            g_proxy_cb.sampleRateDidChange = cb->sampleRateDidChange;
            g_proxy_cb.asioMessage = cb->asioMessage;
            g_proxy_cb.bufferSwitchTimeInfo = cb->bufferSwitchTimeInfo ? &proxy_buffer_switch_time_info : nullptr;
            effective = &g_proxy_cb;
        }

        const ASIOError e = real_->createBuffers(infos, n, size, effective);
        logf("createBuffers(channels=%ld, size=%ld, timeinfo=%d) -> %ld", n, size,
             (cb && cb->bufferSwitchTimeInfo) ? 1 : 0, e);
        if (e == ASE_OK && effective == &g_proxy_cb) setup_capture(infos, n, size);
        return e;
    }

    ASIOError __thiscall disposeBuffers() override {
        if (!real_) return ASE_NotPresent;
        const ASIOError e = real_->disposeBuffers();
        logf("disposeBuffers -> %ld", e);
        // the real driver guarantees no more buffer switches once its buffers are gone
        teardown_capture();
        return e;
    }

    ASIOError __thiscall controlPanel() override { return real_ ? real_->controlPanel() : ASE_NotPresent; }
    ASIOError __thiscall future(long selector, void *opt) override {
        return real_ ? real_->future(selector, opt) : ASE_NotPresent;
    }
    ASIOError __thiscall outputReady() override { return real_ ? real_->outputReady() : ASE_NotPresent; }

private:
    void set_error(const char *msg) { error_ = msg; }

    void setup_capture(ASIOBufferInfo *infos, long n, long size) {
        std::vector<Capture::ChannelBuffers> outputs;
        ASIOSampleType type = -1;
        for (long i = 0; i < n; i++) {
            if (infos[i].isInput) continue;
            ASIOChannelInfo ci{};
            ci.channel = infos[i].channelNum;
            ci.isInput = ASIOFalse;
            if (real_->getChannelInfo(&ci) != ASE_OK) {
                logf("capture: getChannelInfo(%ld) failed, capture disabled", ci.channel);
                return;
            }
            if (type == -1) type = ci.type;
            if (ci.type != type) {
                logf("capture: mixed output sample types (%ld vs %ld), capture disabled", type, ci.type);
                return;
            }
            outputs.push_back({infos[i].buffers[0], infos[i].buffers[1]});
        }
        ASIOSampleRate rate = 0.0;
        real_->getSampleRate(&rate);

        CaptureOptions opts;
        if (cfg_.wav) {
            SYSTEMTIME st;
            GetLocalTime(&st);
            wchar_t name[128];
            swprintf(name, 128, L"\\%ls_%04u%02u%02u-%02u%02u%02u_%u.wav", host_exe_stem().c_str(), st.wYear,
                     st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, ++capture_seq_);
            opts.wav_path = cfg_.output_dir + name;
        }
        opts.output = cfg_.output;
        opts.output_device = cfg_.output_device;
        opts.target_ms = cfg_.target_ms;
        opts.max_ms = cfg_.max_ms;

        capture_ = Capture::create(outputs, type, size, rate, opts);
        g_capture.store(capture_.get(), std::memory_order_release);
    }

    void teardown_capture() {
        g_capture.store(nullptr, std::memory_order_release);
        capture_.reset();
    }

    std::atomic<long> refs_{1};
    IASIO *real_ = nullptr;
    Config cfg_;
    std::string error_;
    std::unique_ptr<Capture> capture_;
    unsigned capture_seq_ = 0;
};

class Factory final : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory *>(this);
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown *outer, REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        AsioTap *tap = new (std::nothrow) AsioTap();
        if (!tap) return E_OUTOFMEMORY;
        const HRESULT hr = tap->QueryInterface(riid, ppv);
        tap->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) g_locks.fetch_add(1); else g_locks.fetch_sub(1);
        return S_OK;
    }
};

Factory g_factory;

} // namespace

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = inst;
        DisableThreadLibraryCalls(inst);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID *ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (rclsid != CLSID_AsioTap) return CLASS_E_CLASSNOTAVAILABLE;
    return g_factory.QueryInterface(riid, ppv);
}

STDAPI DllCanUnloadNow() {
    return (g_objects.load() == 0 && g_locks.load() == 0) ? S_OK : S_FALSE;
}
