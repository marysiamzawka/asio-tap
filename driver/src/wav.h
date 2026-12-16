// Minimal float32 WAV writer. The header is rewritten on flush_header() so a crashed host
// still leaves a playable file.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

class WavWriter {
public:
    ~WavWriter() { close(); }

    bool open(const std::wstring &path, uint16_t channels, uint32_t rate) {
        channels_ = channels;
        rate_ = rate;
        data_bytes_ = 0;
        if (_wfopen_s(&f_, path.c_str(), L"wb") != 0 || !f_) {
            f_ = nullptr;
            return false;
        }
        write_header();
        return true;
    }

    bool is_open() const { return f_ != nullptr; }

    void write(const float *interleaved, size_t frames) {
        if (!f_) return;
        fwrite(interleaved, sizeof(float) * channels_, frames, f_);
        data_bytes_ += static_cast<uint64_t>(frames) * channels_ * sizeof(float);
    }

    void flush_header() {
        if (!f_) return;
        const long pos = ftell(f_);
        fseek(f_, 0, SEEK_SET);
        write_header();
        fseek(f_, pos, SEEK_SET);
        fflush(f_);
    }

    void close() {
        if (!f_) return;
        fseek(f_, 0, SEEK_SET);
        write_header();
        fclose(f_);
        f_ = nullptr;
    }

private:
    void write_header() {
        const uint32_t block = channels_ * 4u;
        const uint32_t data = static_cast<uint32_t>(data_bytes_);
        const uint32_t riff = 36u + data;
        const uint16_t fmt_tag = 3, bits = 32, align = static_cast<uint16_t>(block);
        const uint32_t fmt_len = 16, bps = rate_ * block;
        fwrite("RIFF", 1, 4, f_); fwrite(&riff, 4, 1, f_); fwrite("WAVE", 1, 4, f_);
        fwrite("fmt ", 1, 4, f_); fwrite(&fmt_len, 4, 1, f_); fwrite(&fmt_tag, 2, 1, f_);
        fwrite(&channels_, 2, 1, f_); fwrite(&rate_, 4, 1, f_); fwrite(&bps, 4, 1, f_);
        fwrite(&align, 2, 1, f_); fwrite(&bits, 2, 1, f_);
        fwrite("data", 1, 4, f_); fwrite(&data, 4, 1, f_);
    }

    FILE *f_ = nullptr;
    uint16_t channels_ = 2;
    uint32_t rate_ = 48000;
    uint64_t data_bytes_ = 0;
};
