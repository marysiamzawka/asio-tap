#include "wasapi_out.h"

#include "log.h"

#include <cwctype>

using Microsoft::WRL::ComPtr;

namespace {

// PKEY_Device_FriendlyName
const PROPERTYKEY kFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

std::wstring lower(std::wstring s) {
    for (auto &c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

std::wstring friendly_name(IMMDevice *dev) {
    std::wstring name;
    ComPtr<IPropertyStore> ps;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &ps))) return name;
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(ps->GetValue(kFriendlyName, &v)) && v.vt == VT_LPWSTR) name = v.pwszVal;
    PropVariantClear(&v);
    return name;
}

std::string narrow(const std::wstring &w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

} // namespace

bool WasapiOut::open(const std::wstring &device_substr, uint32_t rate) {
    close();

    ComPtr<IMMDeviceEnumerator> en;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (FAILED(hr)) {
        logf("output: MMDeviceEnumerator failed, hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }

    ComPtr<IMMDevice> dev;
    if (device_substr.empty()) {
        en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    } else {
        ComPtr<IMMDeviceCollection> coll;
        if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll))) {
            UINT count = 0;
            coll->GetCount(&count);
            const std::wstring want = lower(device_substr);
            for (UINT i = 0; i < count && !dev; i++) {
                ComPtr<IMMDevice> d;
                if (SUCCEEDED(coll->Item(i, &d)) && lower(friendly_name(d.Get())).find(want) != std::wstring::npos) {
                    dev = d;
                }
            }
        }
    }
    if (!dev) {
        logf("output: no active render endpoint matches '%s'", narrow(device_substr).c_str());
        return false;
    }
    device_name_ = narrow(friendly_name(dev.Get()));

    ComPtr<IAudioClient> client;
    hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client);
    if (FAILED(hr)) {
        logf("output: Activate(IAudioClient) on '%s' failed, hr=0x%08lX", device_name_.c_str(),
             static_cast<unsigned long>(hr));
        return false;
    }

    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wf.nChannels = 2;
    wf.nSamplesPerSec = rate;
    wf.wBitsPerSample = 32;
    wf.nBlockAlign = 8;
    wf.nAvgBytesPerSec = rate * 8;
    const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                        AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 300000 /* 30 ms */, 0, &wf, nullptr);
    if (FAILED(hr)) {
        logf("output: Initialize on '%s' failed, hr=0x%08lX", device_name_.c_str(), static_cast<unsigned long>(hr));
        return false;
    }

    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    client->SetEventHandle(event_);
    hr = client->GetService(IID_PPV_ARGS(&render_));
    if (FAILED(hr)) {
        logf("output: GetService(IAudioRenderClient) failed, hr=0x%08lX", static_cast<unsigned long>(hr));
        close();
        return false;
    }
    client->GetBufferSize(&buffer_frames_);

    // the session must stay unmuted at full volume: per-process loopback captures after it
    ComPtr<ISimpleAudioVolume> vol;
    if (SUCCEEDED(client->GetService(IID_PPV_ARGS(&vol)))) {
        vol->SetMute(FALSE, nullptr);
        vol->SetMasterVolume(1.0f, nullptr);
    }

    // start with a buffer of silence so the engine doesn't glitch before the first fill
    BYTE *data = nullptr;
    if (SUCCEEDED(render_->GetBuffer(buffer_frames_, &data))) {
        render_->ReleaseBuffer(buffer_frames_, AUDCLNT_BUFFERFLAGS_SILENT);
    }
    hr = client->Start();
    if (FAILED(hr)) {
        logf("output: Start failed, hr=0x%08lX", static_cast<unsigned long>(hr));
        render_.Reset();
        CloseHandle(event_);
        event_ = nullptr;
        return false;
    }
    client_ = client;
    logf("output: streaming to '%s' at %u Hz stereo float (buffer %u frames)", device_name_.c_str(), rate,
         buffer_frames_);
    return true;
}

void WasapiOut::close() {
    if (client_) client_->Stop();
    render_.Reset();
    client_.Reset();
    if (event_) {
        CloseHandle(event_);
        event_ = nullptr;
    }
}

long WasapiOut::writable() {
    if (!client_) return -1;
    UINT32 pad = 0;
    const HRESULT hr = client_->GetCurrentPadding(&pad);
    if (FAILED(hr)) {
        logf("output: device lost (hr=0x%08lX), will retry", static_cast<unsigned long>(hr));
        return -1;
    }
    return static_cast<long>(buffer_frames_ - pad);
}

float *WasapiOut::acquire(uint32_t n) {
    BYTE *data = nullptr;
    if (!render_ || FAILED(render_->GetBuffer(n, &data))) return nullptr;
    return reinterpret_cast<float *>(data);
}

void WasapiOut::release(uint32_t n) {
    if (render_) render_->ReleaseBuffer(n, 0);
}
