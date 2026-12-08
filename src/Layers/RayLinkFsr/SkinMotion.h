#pragma once
#include <d3d11.h>
namespace dx12::scene { class Context; class Image; class ShaderResourceView; class Buffer; }

namespace RayLinkFsr::SkinMotion
{
using ReadBone = void (*)(void* owner, unsigned index, float* affineRows);

bool Create(dx12::scene::Context*, dx12::scene::Image* velocity, void (*log)(const char*));
void Destroy();
void Begin(dx12::scene::Context* effects, dx12::scene::ShaderResourceView* depth, bool reset);
bool Recording();
void Draw(void* owner, dx12::scene::Buffer* vertices, dx12::scene::Buffer* indices, unsigned stride, unsigned weights,
    unsigned first, unsigned count, unsigned bones, ReadBone read, const float* clip, const float* raster,
    const D3D11_VIEWPORT& viewport);
dx12::scene::ShaderResourceView* Finish();
}
