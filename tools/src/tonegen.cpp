// tonegen - plays a sine tone through WASAPI shared mode to a chosen render endpoint,
// from a process that owns a real top-level window (so Discord/OBS window pickers can
// target it). Stand-in for "the game process with ASIO Tap rendering inside it".
//
// usage:
//   tonegen --list
//   tonegen [--device <name substring>] [--mute] [--volume <0..1>]
//           [--freq <hz>] [--amp <linear 0..1>] [--seconds <n>]

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <wrl/client.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <string>
#include <thread>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

using Microsoft::WRL::ComPtr;

namespace {

// PKEY_Device_FriendlyName, defined locally to avoid the initguid dance
const PROPERTYKEY kFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

constexpr double kPi = 3.14159265358979323846;
constexpr UINT32 kRate = 48000;

struct Options {
    std::wstring device; // substring of the endpoint friendly name; empty = default endpoint
    bool list = false;
    bool mute = false;
    float volume = 1.0f; // always applied explicitly: Windows may remember per-app volume
    double freq = 440.0;
    double amp = 0.03; // about -30 dBFS: quiet on purpose
    double seconds = 0; // 0 = run until the window is closed
};

std::atomic<bool> g_stop{false};
std::wstring g_status;

void fail(const wchar_t *what, HRESULT hr) {
    fwprintf(stderr, L"error: %ls failed, hr=0x%08lX\n", what, static_cast<unsigned long>(hr));
}

std::wstring lower(std::wstring s) {
    for (auto &c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

std::wstring friendly_name(IMMDevice *dev) {
    std::wstring name = L"?";
    ComPtr<IPropertyStore> ps;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &ps))) return name;
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(ps->GetValue(kFriendlyName, &v)) && v.vt == VT_LPWSTR) name = v.pwszVal;
    PropVariantClear(&v);
    return name;
}

std::wstring device_id(IMMDevice *dev) {
    LPWSTR id = nullptr;
    std::wstring out;
    if (SUCCEEDED(dev->GetId(&id)) && id) {
        out = id;
        CoTaskMemFree(id);
    }
    return out;
}

bool parse_args(int argc, wchar_t **argv, Options &o) {
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        auto next = [&]() -> const wchar_t * { return (i + 1 < argc) ? argv[++i] : nullptr; };
        if (a == L"--list") o.list = true;
        else if (a == L"--mute") o.mute = true;
        else if (a == L"--device") { auto v = next(); if (!v) return false; o.device = v; }
        else if (a == L"--volume") { auto v = next(); if (!v) return false; o.volume = static_cast<float>(_wtof(v)); }
        else if (a == L"--freq") { auto v = next(); if (!v) return false; o.freq = _wtof(v); }
        else if (a == L"--amp") { auto v = next(); if (!v) return false; o.amp = _wtof(v); }
        else if (a == L"--seconds") { auto v = next(); if (!v) return false; o.seconds = _wtof(v); }
        else { fwprintf(stderr, L"unknown argument: %ls\n", a.c_str()); return false; }
    }
    return true;
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        InflateRect(&rc, -12, -12);
        DrawTextW(dc, g_status.c_str(), -1, &rc, DT_LEFT | DT_TOP | DT_WORDBREAK);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void render_loop(IAudioClient *client, IAudioRenderClient *render, HANDLE ev, const Options &o) {
    // the render thread joins the process MTA; the interfaces were created there too
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    UINT32 buf_frames = 0;
    client->GetBufferSize(&buf_frames);
    double phase = 0.0;
    const double step = 2.0 * kPi * o.freq / kRate;

    auto fill = [&](UINT32 n) {
        BYTE *data = nullptr;
        if (FAILED(render->GetBuffer(n, &data))) return;
        float *f = reinterpret_cast<float *>(data);
        for (UINT32 i = 0; i < n; i++) {
            const float s = static_cast<float>(o.amp * std::sin(phase));
            f[2 * i] = s;
            f[2 * i + 1] = s;
            phase += step;
            if (phase > 2.0 * kPi) phase -= 2.0 * kPi;
        }
        render->ReleaseBuffer(n, 0);
    };

    fill(buf_frames);
    client->Start();
    while (!g_stop.load()) {
        WaitForSingleObject(ev, 200);
        UINT32 pad = 0;
        if (FAILED(client->GetCurrentPadding(&pad))) break;
        if (buf_frames > pad) fill(buf_frames - pad);
    }
    client->Stop();
    CoUninitialize();
}

} // namespace

int wmain(int argc, wchar_t **argv) {
    Options o;
    if (!parse_args(argc, argv, o)) return 2;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) { fail(L"CoInitializeEx", hr); return 1; }

    ComPtr<IMMDeviceEnumerator> en;
    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (FAILED(hr)) { fail(L"CoCreateInstance(MMDeviceEnumerator)", hr); return 1; }

    ComPtr<IMMDevice> def;
    std::wstring def_id;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def))) def_id = device_id(def.Get());

    ComPtr<IMMDeviceCollection> coll;
    hr = en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll);
    if (FAILED(hr)) { fail(L"EnumAudioEndpoints", hr); return 1; }
    UINT count = 0;
    coll->GetCount(&count);

    ComPtr<IMMDevice> dev;
    for (UINT i = 0; i < count; i++) {
        ComPtr<IMMDevice> d;
        if (FAILED(coll->Item(i, &d))) continue;
        const std::wstring name = friendly_name(d.Get());
        const bool is_def = device_id(d.Get()) == def_id;
        if (o.list) wprintf(L"  [%u]%ls %ls\n", i, is_def ? L" (default)" : L"", name.c_str());
        if (!o.device.empty() && !dev && lower(name).find(lower(o.device)) != std::wstring::npos) dev = d;
    }
    if (o.list) return 0;
    if (o.device.empty()) dev = def;
    if (!dev) {
        fwprintf(stderr, L"error: no active render endpoint matches '%ls' (try --list)\n", o.device.c_str());
        return 1;
    }
    const std::wstring dev_name = friendly_name(dev.Get());

    ComPtr<IAudioClient> client;
    hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client);
    if (FAILED(hr)) { fail(L"IMMDevice::Activate(IAudioClient)", hr); return 1; }

    // fixed float stereo 48 kHz; the shared-mode engine converts to the endpoint mix format
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wf.nChannels = 2;
    wf.nSamplesPerSec = kRate;
    wf.wBitsPerSample = 32;
    wf.nBlockAlign = wf.nChannels * wf.wBitsPerSample / 8;
    wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
    const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                        AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000 /* 100 ms */, 0, &wf, nullptr);
    if (FAILED(hr)) { fail(L"IAudioClient::Initialize", hr); return 1; }

    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    client->SetEventHandle(ev);

    ComPtr<IAudioRenderClient> render;
    hr = client->GetService(IID_PPV_ARGS(&render));
    if (FAILED(hr)) { fail(L"GetService(IAudioRenderClient)", hr); return 1; }

    // session mute/volume = what the Windows volume mixer shows for this app on this device.
    // set both explicitly every run because Windows can persist per-app settings
    ComPtr<ISimpleAudioVolume> vol;
    hr = client->GetService(IID_PPV_ARGS(&vol));
    if (FAILED(hr)) { fail(L"GetService(ISimpleAudioVolume)", hr); return 1; }
    vol->SetMute(o.mute ? TRUE : FALSE, nullptr);
    vol->SetMasterVolume(o.volume, nullptr);

    wchar_t buf[512];
    swprintf(buf, 512,
             L"tonegen pid=%lu\ndevice: %ls%ls\nsession: mute=%d volume=%.2f\ntone: %.1f Hz, amp=%.3f",
             GetCurrentProcessId(), dev_name.c_str(), device_id(dev.Get()) == def_id ? L" (default)" : L"",
             o.mute ? 1 : 0, o.volume, o.freq, o.amp);
    g_status = buf;
    wprintf(L"%ls\n", buf);
    fflush(stdout);

    std::thread audio(render_loop, client.Get(), render.Get(), ev, std::cref(o));

    WNDCLASSW wc{};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"asio_tap_tonegen";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    RegisterClassW(&wc);
    swprintf(buf, 512, L"tonegen (pid %lu)", GetCurrentProcessId());
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, buf, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                560, 170, nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    if (o.seconds > 0) SetTimer(hwnd, 1, static_cast<UINT>(o.seconds * 1000.0), nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_stop = true;
    audio.join();

    // leave the per-app session state clean for the next run
    vol->SetMute(FALSE, nullptr);
    vol->SetMasterVolume(1.0f, nullptr);
    CloseHandle(ev);
    return 0;
}
