// WASAPI shared-mode stereo float output to a render endpoint chosen by name substring.
// Lives on the capture consumer thread (which must have COM initialized). Because that
// thread runs inside the app's process, Windows per-process loopback (Discord stream
// audio, OBS Application Audio Capture) attributes this stream to the app.
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

class WasapiOut {
public:
    ~WasapiOut() { close(); }

    // device_substr: case-insensitive substring of the endpoint's friendly name; empty = default.
    // rate: the stream's sample rate (the engine converts to the endpoint's mix rate).
    bool open(const std::wstring &device_substr, uint32_t rate);
    void close();
    bool is_open() const { return client_ != nullptr; }
    HANDLE event() const { return event_; }
    const std::string &device_name() const { return device_name_; }

    // frames that can be written now; < 0 means the device is gone (close and reopen later)
    long writable();
    // stereo interleaved float buffer for n frames, or nullptr on error
    float *acquire(uint32_t n);
    void release(uint32_t n);

private:
    Microsoft::WRL::ComPtr<IAudioClient> client_;
    Microsoft::WRL::ComPtr<IAudioRenderClient> render_;
    HANDLE event_ = nullptr;
    uint32_t buffer_frames_ = 0;
    std::string device_name_;
};
