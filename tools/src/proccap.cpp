// proccap - records one process tree's audio with Windows per-process loopback
// (AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK, Windows 10 2004+), the same mechanism
// Discord stream audio and OBS "Application Audio Capture" use. Prints a live level meter,
// optionally saves a float WAV, and ends with a machine-readable RESULT line.
//
// usage:
//   proccap (--pid <n> | --name <exe>) [--seconds <n>] [--out <file.wav>]

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <cmath>
#include <cstdio>
#include <string>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "mmdevapi.lib")

using Microsoft::WRL::ComPtr;
using namespace Microsoft::WRL;

namespace {

constexpr UINT32 kRate = 48000;
constexpr UINT32 kChannels = 2;
constexpr double kSilentDb = -80.0; // below this overall RMS we call it silence

struct Options {
    DWORD pid = 0;
    std::wstring name;
    double seconds = 5.0;
    std::wstring out;
};

void fail(const wchar_t *what, HRESULT hr) {
    fwprintf(stderr, L"error: %ls failed, hr=0x%08lX\n", what, static_cast<unsigned long>(hr));
}

double to_db(double lin) { return lin > 0.0 ? 20.0 * std::log10(lin) : -999.0; }

DWORD find_pid(const std::wstring &exe) {
    DWORD pid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, exe.c_str()) == 0) { pid = pe.th32ProcessID; break; }
    }
    CloseHandle(snap);
    return pid;
}

bool parse_args(int argc, wchar_t **argv, Options &o) {
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        auto next = [&]() -> const wchar_t * { return (i + 1 < argc) ? argv[++i] : nullptr; };
        if (a == L"--pid") { auto v = next(); if (!v) return false; o.pid = static_cast<DWORD>(_wtoi(v)); }
        else if (a == L"--name") { auto v = next(); if (!v) return false; o.name = v; }
        else if (a == L"--seconds") { auto v = next(); if (!v) return false; o.seconds = _wtof(v); }
        else if (a == L"--out") { auto v = next(); if (!v) return false; o.out = v; }
        else { fwprintf(stderr, L"unknown argument: %ls\n", a.c_str()); return false; }
    }
    return o.pid != 0 || !o.name.empty();
}

// completion handler for ActivateAudioInterfaceAsync; must be agile (FtmBase)
class ActivateHandler
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, FtmBase, IActivateAudioInterfaceCompletionHandler> {
public:
    ActivateHandler() { done = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    ~ActivateHandler() override { CloseHandle(done); }

    STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation *op) override {
        HRESULT act = E_FAIL;
        ComPtr<IUnknown> unk;
        HRESULT hr = op->GetActivateResult(&act, &unk);
        if (SUCCEEDED(hr)) hr = act;
        if (SUCCEEDED(hr)) hr = unk.As(&client);
        result = hr;
        SetEvent(done);
        return S_OK;
    }

    HANDLE done = nullptr;
    HRESULT result = E_PENDING;
    ComPtr<IAudioClient> client;
};

// minimal float WAV writer; sizes are patched on close
struct WavWriter {
    FILE *f = nullptr;
    UINT64 data_bytes = 0;

    bool open(const std::wstring &path) {
        if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return false;
        write_header();
        return true;
    }
    void write_header() {
        const UINT32 block = kChannels * 4;
        const UINT32 riff = static_cast<UINT32>(36 + data_bytes);
        const UINT32 data = static_cast<UINT32>(data_bytes);
        const UINT16 fmt_tag = 3, ch = kChannels, bits = 32, align = static_cast<UINT16>(block);
        const UINT32 fmt_len = 16, rate = kRate, bps = kRate * block;
        fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVE", 1, 4, f);
        fwrite("fmt ", 1, 4, f); fwrite(&fmt_len, 4, 1, f); fwrite(&fmt_tag, 2, 1, f);
        fwrite(&ch, 2, 1, f); fwrite(&rate, 4, 1, f); fwrite(&bps, 4, 1, f);
        fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f);
        fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    }
    void write(const float *samples, UINT32 frames) {
        if (!f) return;
        fwrite(samples, sizeof(float) * kChannels, frames, f);
        data_bytes += static_cast<UINT64>(frames) * kChannels * sizeof(float);
    }
    void write_silence(UINT32 frames) {
        static const float zeros[kChannels * 256] = {};
        while (frames) {
            const UINT32 n = frames > 256 ? 256 : frames;
            write(zeros, n);
            frames -= n;
        }
    }
    void close() {
        if (!f) return;
        fseek(f, 0, SEEK_SET);
        write_header();
        fclose(f);
        f = nullptr;
    }
};

struct Stats {
    UINT64 frames = 0, nonsilent = 0, packets = 0, silent_flag_packets = 0;
    double sumsq = 0.0, peak = 0.0;

    void add(const float *s, UINT32 n) {
        frames += n;
        if (!s) return; // silent packet: contributes zeros
        for (UINT32 i = 0; i < n; i++) {
            double fm = 0.0;
            for (UINT32 c = 0; c < kChannels; c++) {
                const double v = s[i * kChannels + c];
                sumsq += v * v;
                const double a = std::fabs(v);
                if (a > peak) peak = a;
                if (a > fm) fm = a;
            }
            if (fm > 1e-5) nonsilent++;
        }
    }
    double rms() const { return frames ? std::sqrt(sumsq / (static_cast<double>(frames) * kChannels)) : 0.0; }
};

} // namespace

int wmain(int argc, wchar_t **argv) {
    Options o;
    if (!parse_args(argc, argv, o)) {
        fwprintf(stderr, L"usage: proccap (--pid <n> | --name <exe>) [--seconds <n>] [--out <file.wav>]\n");
        return 2;
    }
    if (!o.pid) {
        o.pid = find_pid(o.name);
        if (!o.pid) { fwprintf(stderr, L"error: no process named '%ls'\n", o.name.c_str()); return 1; }
    }

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) { fail(L"CoInitializeEx", hr); return 1; }

    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = o.pid;
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT pv{};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(params);
    pv.blob.pBlobData = reinterpret_cast<BYTE *>(&params);

    auto handler = Make<ActivateHandler>();
    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv,
                                     handler.Get(), &op);
    if (FAILED(hr)) { fail(L"ActivateAudioInterfaceAsync", hr); return 1; }
    WaitForSingleObject(handler->done, INFINITE);
    if (FAILED(handler->result)) { fail(L"process loopback activation", handler->result); return 1; }
    ComPtr<IAudioClient> client = handler->client;

    // process loopback has no mix format; we must state one and let the engine convert
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wf.nChannels = kChannels;
    wf.nSamplesPerSec = kRate;
    wf.wBitsPerSample = 32;
    wf.nBlockAlign = wf.nChannels * wf.wBitsPerSample / 8;
    wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                            2000000 /* 200 ms */, 0, &wf, nullptr);
    if (FAILED(hr)) { fail(L"IAudioClient::Initialize", hr); return 1; }

    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    hr = client->SetEventHandle(ev);
    if (FAILED(hr)) { fail(L"SetEventHandle", hr); return 1; }

    ComPtr<IAudioCaptureClient> cap;
    hr = client->GetService(IID_PPV_ARGS(&cap));
    if (FAILED(hr)) { fail(L"GetService(IAudioCaptureClient)", hr); return 1; }

    WavWriter wav;
    if (!o.out.empty() && !wav.open(o.out)) fwprintf(stderr, L"warning: cannot open %ls\n", o.out.c_str());

    wprintf(L"capturing pid %lu (and children) for %.1f s\n", o.pid, o.seconds);
    fflush(stdout);

    hr = client->Start();
    if (FAILED(hr)) { fail(L"IAudioClient::Start", hr); return 1; }

    Stats total, window;
    const ULONGLONG t0 = GetTickCount64();
    const ULONGLONG end = t0 + static_cast<ULONGLONG>(o.seconds * 1000.0);
    ULONGLONG next_print = t0 + 250;

    while (GetTickCount64() < end) {
        WaitForSingleObject(ev, 50);
        UINT32 n = 0;
        while (SUCCEEDED(cap->GetNextPacketSize(&n)) && n > 0) {
            BYTE *data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            if (FAILED(cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
            const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            const float *s = silent ? nullptr : reinterpret_cast<const float *>(data);
            total.packets++;
            if (silent) total.silent_flag_packets++;
            total.add(s, frames);
            window.add(s, frames);
            if (s) wav.write(s, frames); else wav.write_silence(frames);
            cap->ReleaseBuffer(frames);
        }

        const ULONGLONG now = GetTickCount64();
        if (now >= next_print) {
            const double t = (now - t0) / 1000.0;
            if (window.frames == 0) {
                wprintf(L"  t=%5.2fs  no packets\n", t);
            } else {
                const double db = to_db(window.rms());
                int bars = db < -90 ? 0 : static_cast<int>((db + 90.0) / 3.0);
                if (bars > 30) bars = 30;
                wprintf(L"  t=%5.2fs  rms=%7.1f dBFS  |%-30ls|\n", t, db, std::wstring(bars, L'#').c_str());
            }
            fflush(stdout);
            window = Stats{};
            next_print += 250;
        }
    }

    client->Stop();
    wav.close();
    CloseHandle(ev);

    const double rms_db = to_db(total.rms());
    const wchar_t *verdict = total.frames == 0 ? L"NO_DATA" : (rms_db > kSilentDb ? L"CAPTURED" : L"SILENT");
    wprintf(L"RESULT verdict=%ls frames=%llu audio_s=%.2f rms_dbfs=%.1f peak_dbfs=%.1f nonsilent_pct=%.1f "
            L"packets=%llu silent_flag_packets=%llu\n",
            verdict, total.frames, total.frames / static_cast<double>(kRate), rms_db, to_db(total.peak),
            total.frames ? 100.0 * total.nonsilent / total.frames : 0.0, total.packets, total.silent_flag_packets);
    return 0;
}
