#pragma once
#include <windows.h>
#include <dxgiformat.h>
#include <vector>
namespace dx12::scene
{
enum class Bitmap
{
    Jpeg,
    Png,
    Tga
};
// S_FALSE only for non-PNG input. Success returns tightly packed, straight RGBA8.
HRESULT TryDecodePng(const void*, size_t, UINT&, UINT&, std::vector<unsigned char>&);
// Input pixels are packed BGRA, top row first.
HRESULT EncodeBitmap(const UINT*, UINT, UINT, Bitmap, std::vector<unsigned char>&);
HRESULT EncodeDds(const UINT*, UINT, UINT, DXGI_FORMAT, std::vector<unsigned char>&);
}
