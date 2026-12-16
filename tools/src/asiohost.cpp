// asiohost - a minimal ASIO host for testing ASIO Tap without a real app.
// Loads a registered ASIO driver by name, plays a sine on the first two outputs for N
// seconds, and writes a reference WAV of exactly what it put into the driver buffers
// (converted with the same code the tap uses), so the tap's capture can be null-tested.
//
// usage: asiohost [--driver "<registry name>"] [--seconds <n>] [--timeinfo]
//                 [--amp <0..1>] [--ref <file.wav>]

#include "../../driver/src/asio_abi.h"
#include "../../driver/src/sample_convert.h"
#include "../../driver/src/wav.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")

namespace {

constexpr double kPi = 3.14159265358979323846;

IASIO *g_drv = nullptr;
ASIOBufferInfo g_bufs[2]{};
ASIOSampleType g_type = ASIOSTInt32LSB;
size_t g_bytes = 4;
long g_frames = 0;
double g_rate = 44100.0;
double g_amp = 0.03;
double g_phase_l = 0.0, g_phase_r = 0.0;
bool g_supports_timeinfo = false;

// reference capture: preallocated, written only by the callback thread
std::vector<float> g_ref;
std::atomic<size_t> g_ref_frames{0};
std::atomic<long> g_callbacks{0};

void put_sample(uint8_t *p, double s) {
    switch (g_type) {
    case ASIOSTInt16LSB: {
        const int16_t v = static_cast<int16_t>(std::lrint(s * 32767.0));
        std::memcpy(p, &v, 2);
        break;
    }
    case ASIOSTInt24LSB: {
        const int32_t v = static_cast<int32_t>(std::lrint(s * 8388607.0));
        p[0] = static_cast<uint8_t>(v);
        p[1] = static_cast<uint8_t>(v >> 8);
        p[2] = static_cast<uint8_t>(v >> 16);
        break;
    }
    case ASIOSTInt32LSB: {
        const int32_t v = static_cast<int32_t>(std::lrint(s * 2147483647.0));
        std::memcpy(p, &v, 4);
        break;
    }
    case ASIOSTFloat32LSB: {
        const float v = static_cast<float>(s);
        std::memcpy(p, &v, 4);
        break;
    }
    case ASIOSTFloat64LSB: std::memcpy(p, &s, 8); break;
    case ASIOSTInt32LSB16:
    case ASIOSTInt32LSB18:
    case ASIOSTInt32LSB20:
    case ASIOSTInt32LSB24: {
        static const double full[] = {32767.0, 131071.0, 524287.0, 8388607.0};
        const int32_t v = static_cast<int32_t>(std::lrint(s * full[g_type - ASIOSTInt32LSB16]));
        std::memcpy(p, &v, 4);
        break;
    }
    default: break;
    }
}

void fill(long index) {
    // left 440 Hz, right 660 Hz, so a channel swap would show up in the null test
    uint8_t *l = static_cast<uint8_t *>(g_bufs[0].buffers[index]);
    uint8_t *r = static_cast<uint8_t *>(g_bufs[1].buffers[index]);
    const double sl = 2.0 * kPi * 440.0 / g_rate, sr = 2.0 * kPi * 660.0 / g_rate;
    size_t base = g_ref_frames.load(std::memory_order_relaxed);
    for (long i = 0; i < g_frames; i++) {
        put_sample(l + i * g_bytes, g_amp * std::sin(g_phase_l));
        put_sample(r + i * g_bytes, g_amp * std::sin(g_phase_r));
        g_phase_l = std::fmod(g_phase_l + sl, 2.0 * kPi);
        g_phase_r = std::fmod(g_phase_r + sr, 2.0 * kPi);
        if ((base + 1) * 2 <= g_ref.size()) {
            g_ref[base * 2] = asio_sample_to_float(l + i * g_bytes, g_type);
            g_ref[base * 2 + 1] = asio_sample_to_float(r + i * g_bytes, g_type);
            base++;
        }
    }
    g_ref_frames.store(base, std::memory_order_relaxed);
    g_callbacks.fetch_add(1, std::memory_order_relaxed);
}

void cb_buffer_switch(long index, ASIOBool) { fill(index); }

ASIOTime *cb_buffer_switch_time_info(ASIOTime *params, long index, ASIOBool) {
    fill(index);
    return params;
}

void cb_sample_rate_did_change(ASIOSampleRate r) { std::printf("sampleRateDidChange(%.0f)\n", r); }

long cb_asio_message(long selector, long value, void *, double *) {
    switch (selector) {
    case kAsioSelectorSupported:
        return (value == kAsioEngineVersion || value == kAsioSupportsTimeInfo || value == kAsioResetRequest) ? 1 : 0;
    case kAsioEngineVersion: return 2;
    case kAsioSupportsTimeInfo: return g_supports_timeinfo ? 1 : 0;
    case kAsioResetRequest:
        std::printf("driver requested reset\n");
        return 1;
    default: return 0;
    }
}

bool resolve(const std::wstring &name, CLSID &out) {
    HKEY key;
    const std::wstring path = L"SOFTWARE\\ASIO\\" + name;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) return false;
    wchar_t buf[128];
    DWORD size = sizeof(buf), type = 0;
    const LONG r = RegQueryValueExW(key, L"CLSID", nullptr, &type, reinterpret_cast<BYTE *>(buf), &size);
    RegCloseKey(key);
    buf[127] = 0;
    return r == ERROR_SUCCESS && type == REG_SZ && SUCCEEDED(CLSIDFromString(buf, &out));
}

} // namespace

int wmain(int argc, wchar_t **argv) {
    std::wstring driver = L"ASIO Tap";
    std::wstring ref_path = L"asiohost_ref.wav";
    double seconds = 5.0;
    double want_rate = 0.0; // 0 = keep the driver's current rate
    long want_buffer = 0;   // 0 = driver's preferred size
    int cycles = 0;         // extra setSampleRate + stop rounds before createBuffers (some apps do several)
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        auto next = [&]() -> const wchar_t * { return (i + 1 < argc) ? argv[++i] : L""; };
        if (a == L"--driver") driver = next();
        else if (a == L"--seconds") seconds = _wtof(next());
        else if (a == L"--amp") g_amp = _wtof(next());
        else if (a == L"--ref") ref_path = next();
        else if (a == L"--timeinfo") g_supports_timeinfo = true;
        else if (a == L"--rate") want_rate = _wtof(next());
        else if (a == L"--buffer") want_buffer = _wtol(next());
        else if (a == L"--cycles") cycles = _wtoi(next());
        else { fwprintf(stderr, L"unknown argument: %ls\n", a.c_str()); return 2; }
    }

    CoInitialize(nullptr); // STA, like typical ASIO hosts

    CLSID clsid;
    if (!resolve(driver, clsid)) { fwprintf(stderr, L"error: '%ls' not registered\n", driver.c_str()); return 1; }
    HRESULT hr = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid, reinterpret_cast<void **>(&g_drv));
    if (FAILED(hr) || !g_drv) { fwprintf(stderr, L"error: CoCreateInstance hr=0x%08lX\n", (unsigned long)hr); return 1; }

    if (!g_drv->init(GetDesktopWindow())) {
        char msg[128] = {};
        g_drv->getErrorMessage(msg);
        std::fprintf(stderr, "error: init failed: %s\n", msg);
        g_drv->Release();
        return 1;
    }
    char name[64] = {};
    g_drv->getDriverName(name);
    long in = 0, out = 0, mn = 0, mx = 0, pref = 0, gran = 0;
    g_drv->getChannels(&in, &out);
    g_drv->getBufferSize(&mn, &mx, &pref, &gran);
    g_drv->getSampleRate(&g_rate);
    std::printf("driver '%s': in=%ld out=%ld buffer min=%ld max=%ld pref=%ld, rate=%.0f\n", name, in, out, mn, mx,
                pref, g_rate);
    if (out < 2) { std::fprintf(stderr, "error: need 2 outputs\n"); return 1; }

    if (want_rate > 0.0) {
        for (int c = 0; c <= cycles; c++) {
            const ASIOError can = g_drv->canSampleRate(want_rate);
            const ASIOError set = g_drv->setSampleRate(want_rate);
            double now = 0.0;
            g_drv->getSampleRate(&now);
            const ASIOError st = (c < cycles) ? g_drv->stop() : ASE_OK;
            std::printf("round %d: canSampleRate(%.0f)=%ld setSampleRate(%.0f)=%ld getSampleRate=%.0f%s\n", c,
                        want_rate, can, want_rate, set, now, (c < cycles) ? (st == ASE_OK ? " stop=0" : " stop=err") : "");
        }
        g_rate = want_rate;
        g_drv->getSampleRate(&g_rate);
    }

    g_frames = want_buffer > 0 ? want_buffer : pref;
    g_ref.assign(static_cast<size_t>((seconds + 1.0) * g_rate) * 2, 0.0f);
    for (int c = 0; c < 2; c++) {
        g_bufs[c].isInput = ASIOFalse;
        g_bufs[c].channelNum = c;
    }
    static ASIOCallbacks cbs{&cb_buffer_switch, &cb_sample_rate_did_change, &cb_asio_message,
                             &cb_buffer_switch_time_info};
    ASIOError e = g_drv->createBuffers(g_bufs, 2, g_frames, &cbs);
    if (e != ASE_OK) { std::fprintf(stderr, "error: createBuffers -> %ld\n", e); return 1; }

    ASIOChannelInfo ci{};
    ci.channel = 0;
    ci.isInput = ASIOFalse;
    g_drv->getChannelInfo(&ci);
    g_type = ci.type;
    g_bytes = asio_sample_bytes(g_type);
    if (!g_bytes) { std::fprintf(stderr, "error: unsupported sample type %ld\n", g_type); return 1; }
    std::printf("output format %s, %ld frames/buffer, timeinfo=%d\n", asio_sample_type_name(g_type), g_frames,
                g_supports_timeinfo ? 1 : 0);

    e = g_drv->start();
    if (e != ASE_OK) { std::fprintf(stderr, "error: start -> %ld\n", e); return 1; }
    std::printf("playing %.1f s...\n", seconds);
    std::fflush(stdout);

    // pump messages while waiting: STA drivers may post to this thread
    const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(seconds * 1000.0);
    while (GetTickCount64() < end) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        Sleep(10);
    }

    g_drv->stop();
    g_drv->disposeBuffers();
    g_drv->Release();
    CoUninitialize();

    const size_t frames = g_ref_frames.load();
    WavWriter wav;
    if (wav.open(ref_path, 2, static_cast<uint32_t>(g_rate + 0.5))) {
        wav.write(g_ref.data(), frames);
        wav.close();
    }
    std::printf("callbacks=%ld frames=%zu (%.2f s), reference written\n", g_callbacks.load(), frames,
                frames / g_rate);
    return 0;
}
