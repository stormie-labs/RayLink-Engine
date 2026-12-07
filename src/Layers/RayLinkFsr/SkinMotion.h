#pragma once
#include <d3d11.h>

namespace RayLinkFsr::SkinMotion
{
using ReadBone = void (*)(void* owner, unsigned index, float* affineRows);

bool Create(ID3D11Device*, unsigned width, unsigned height, void (*log)(const char*));
void Destroy();
void Begin(ID3D11DeviceContext* deferred, ID3D11ShaderResourceView* depth, bool reset);
bool Recording();
void Draw(void* owner, ID3D11Buffer* vertices, ID3D11Buffer* indices, unsigned stride, unsigned weights,
    unsigned first, unsigned count, unsigned bones, ReadBone read, const float* clip, const float* raster,
    const D3D11_VIEWPORT& viewport);
ID3D11ShaderResourceView* Finish();
}
