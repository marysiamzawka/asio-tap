// ASIO sample formats -> float. Shared by the driver's capture thread and the test host,
// so a null test can compare bit-for-bit. Never used on the realtime thread.
#pragma once

#include "asio_abi.h"

#include <cstdint>
#include <cstring>

// bytes per sample for formats we can convert; 0 = unsupported
inline size_t asio_sample_bytes(ASIOSampleType t) {
    switch (t) {
    case ASIOSTInt16LSB: return 2;
    case ASIOSTInt24LSB: return 3;
    case ASIOSTInt32LSB:
    case ASIOSTFloat32LSB:
    case ASIOSTInt32LSB16:
    case ASIOSTInt32LSB18:
    case ASIOSTInt32LSB20:
    case ASIOSTInt32LSB24: return 4;
    case ASIOSTFloat64LSB: return 8;
    default: return 0;
    }
}

inline const char *asio_sample_type_name(ASIOSampleType t) {
    switch (t) {
    case ASIOSTInt16LSB: return "Int16LSB";
    case ASIOSTInt24LSB: return "Int24LSB";
    case ASIOSTInt32LSB: return "Int32LSB";
    case ASIOSTFloat32LSB: return "Float32LSB";
    case ASIOSTFloat64LSB: return "Float64LSB";
    case ASIOSTInt32LSB16: return "Int32LSB16";
    case ASIOSTInt32LSB18: return "Int32LSB18";
    case ASIOSTInt32LSB20: return "Int32LSB20";
    case ASIOSTInt32LSB24: return "Int32LSB24";
    default: return "unsupported";
    }
}

inline float asio_sample_to_float(const uint8_t *p, ASIOSampleType t) {
    switch (t) {
    case ASIOSTInt16LSB: {
        int16_t v;
        std::memcpy(&v, p, 2);
        return static_cast<float>(v) * (1.0f / 32768.0f);
    }
    case ASIOSTInt24LSB: {
        const int32_t v = static_cast<int32_t>((static_cast<uint32_t>(p[0]) << 8) |
                                               (static_cast<uint32_t>(p[1]) << 16) |
                                               (static_cast<uint32_t>(p[2]) << 24));
        return static_cast<float>(v) * (1.0f / 2147483648.0f);
    }
    case ASIOSTInt32LSB: {
        int32_t v;
        std::memcpy(&v, p, 4);
        return static_cast<float>(v) * (1.0f / 2147483648.0f);
    }
    case ASIOSTFloat32LSB: {
        float v;
        std::memcpy(&v, p, 4);
        return v;
    }
    case ASIOSTFloat64LSB: {
        double v;
        std::memcpy(&v, p, 8);
        return static_cast<float>(v);
    }
    case ASIOSTInt32LSB16:
    case ASIOSTInt32LSB18:
    case ASIOSTInt32LSB20:
    case ASIOSTInt32LSB24: {
        // value sits in the low N bits of a 32-bit container, sign-extended
        static const float scale[] = {1.0f / 32768.0f, 1.0f / 131072.0f, 1.0f / 524288.0f, 1.0f / 8388608.0f};
        int32_t v;
        std::memcpy(&v, p, 4);
        return static_cast<float>(v) * scale[t - ASIOSTInt32LSB16];
    }
    default: return 0.0f;
    }
}
