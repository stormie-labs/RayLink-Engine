#pragma once
#include <cmath>

namespace dx12
{
// The wire format is tightly packed BGRA8. Staging rows may have padding and
// a READ mapping cannot be used as a writable conversion buffer.
inline void PackCapture(const void* data, unsigned pitch, unsigned width, unsigned height,
    bool hdr, float whiteNits, bool preserveAlpha, unsigned* output)
{
    float linear[1024];
    if (hdr)
    {
        // SMPTE ST 2084 inverse EOTF. Normalize to the game's paper white.
        for (unsigned i = 0; i < 1024; ++i)
        {
            const float signal = std::pow(i / 1023.f, 32.f / 2523.f);
            const float numerator = signal > 3424.f / 4096.f ? signal - 3424.f / 4096.f : 0.f;
            const float denominator = (2413.f - 2392.f * signal) / 128.f;
            linear[i] = (10000.f / whiteNits) * std::pow(numerator / denominator, 16384.f / 2610.f);
        }
    }
    const auto srgb = [](float c) -> unsigned
    {
        if (c <= 0.f) return 0;
        if (c >= 1.f) return 255;
        const float encoded = c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f;
        return static_cast<unsigned>(encoded * 255.f + 0.5f);
    };
    for (unsigned y = 0; y < height; ++y)
    {
        const auto row = reinterpret_cast<const unsigned*>(static_cast<const unsigned char*>(data) + y * pitch);
        for (unsigned x = 0; x < width; ++x)
        {
            const unsigned p = row[x];
            if (!hdr)
            {
                const unsigned alpha = preserveAlpha ? p & 0xff000000u : 0xff000000u;
                *output++ = alpha | ((p & 255u) << 16) | (p & 0xff00u) | ((p >> 16) & 255u);
                continue;
            }
            // Convert linear Rec.2020 primaries to linear sRGB before clipping.
            const float r = linear[p & 1023u], g = linear[(p >> 10) & 1023u], b = linear[(p >> 20) & 1023u];
            const unsigned alpha = preserveAlpha ? (p >> 30) * 85u : 255u;
            *output++ = (alpha << 24) | (srgb(1.660491f*r - 0.587641f*g - 0.072850f*b) << 16)
                | (srgb(-0.124550f*r + 1.132900f*g - 0.008350f*b) << 8)
                | srgb(-0.018151f*r - 0.100579f*g + 1.118730f*b);
        }
    }
}
}
