#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dx12::native::dds_detail
{
enum class BlockEncoding { none, bc1, bc2, bc3 };

using Byte = uint8_t;
using Rgba = std::array<Byte, 4>;

inline uint32_t LittleEndian(const Byte* input, size_t count)
{
    uint32_t value = 0;
    for (size_t i = 0; i < count; ++i)
        value |= uint32_t(input[i]) << (8 * i);
    return value;
}

inline Rgba Expand565(uint32_t value)
{
    const uint32_t red = value >> 11;
    const uint32_t green = (value >> 5) & 63;
    const uint32_t blue = value & 31;
    return {Byte((red << 3) | (red >> 2)), Byte((green << 2) | (green >> 4)),
            Byte((blue << 3) | (blue >> 2)), 255};
}

inline std::array<Rgba, 4> ColorPalette(const Byte* data, BlockEncoding encoding)
{
    const auto first = LittleEndian(data, 2);
    const auto second = LittleEndian(data + 2, 2);
    const bool threeColors = encoding == BlockEncoding::bc1 && first <= second;
    std::array<Rgba, 4> colors{Expand565(first), Expand565(second), {}, {}};
    colors[2][3] = 255;
    if (!threeColors)
        colors[3][3] = 255;
    for (size_t channel = 0; channel < 3; ++channel)
    {
        const auto a = colors[0][channel];
        const auto b = colors[1][channel];
        colors[2][channel] = threeColors ? Byte((a + b) / 2) : Byte((2 * a + b) / 3);
        if (!threeColors)
            colors[3][channel] = Byte((a + 2 * b) / 3);
    }
    return colors;
}

inline std::array<Byte, 8> AlphaPalette(const Byte* data)
{
    const auto a = data[0];
    const auto b = data[1];
    std::array<Byte, 8> alpha{a, b};
    const int steps = a > b ? 7 : 5;
    for (int step = 1; step < steps; ++step)
        alpha[step + 1] = Byte(((steps - step) * a + step * b) / steps);
    if (steps == 5)
        alpha[7] = 255;
    return alpha;
}

inline void DecodeBlocks(BlockEncoding encoding, const Byte* input, size_t inputPitch,
    Byte* output, size_t width, size_t height)
{
    constexpr size_t edge = 4;
    const size_t alphaBytes = encoding == BlockEncoding::bc1 ? 0 : 8;
    for (size_t y = 0; y < height; y += edge)
    {
        const Byte* block = input + (y / edge) * inputPitch;
        const size_t rows = (std::min)(edge, height - y);
        for (size_t x = 0; x < width; x += edge, block += 8 + alphaBytes)
        {
            const Byte* colors = block + alphaBytes;
            const auto palette = ColorPalette(colors, encoding);
            const auto alpha = encoding == BlockEncoding::bc3 ? AlphaPalette(block) : std::array<Byte, 8>{};
            const auto alphaIndices = encoding == BlockEncoding::bc3 ?
                uint64_t(LittleEndian(block + 2, 4)) | (uint64_t(LittleEndian(block + 6, 2)) << 32) : 0;
            const size_t columns = (std::min)(edge, width - x);
            for (size_t row = 0; row < rows; ++row)
            {
                Byte* dst = output + ((y + row) * width + x) * 4;
                for (size_t column = 0; column < columns; ++column)
                {
                    Rgba pixel = palette[(colors[4 + row] >> (column * 2)) & 3];
                    const size_t index = row * edge + column;
                    if (encoding == BlockEncoding::bc2)
                        pixel[3] = Byte(((block[index / 2] >> ((index % 2) * 4)) & 15) * 17);
                    else if (encoding == BlockEncoding::bc3)
                        pixel[3] = alpha[(alphaIndices >> (index * 3)) & 7];
                    std::memcpy(dst + column * 4, pixel.data(), 4);
                }
            }
        }
    }
}
}
