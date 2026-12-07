#include "SkinMotion.h"
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <array>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace RayLinkFsr::SkinMotion
{
namespace
{
using Microsoft::WRL::ComPtr;
constexpr unsigned maxBones = 256;
using Bone = std::array<float, 12>;
struct Pose
{
    float clip[16];
    std::vector<Bone> bones;
};
struct Header
{
    float raster[16], current[16], previous[16];
    unsigned weights, bones, padding[2];
};
static_assert(sizeof(Header) == 208);
struct State
{
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11ShaderResourceView> view;
    ComPtr<ID3D11VertexShader> vertex;
    ComPtr<ID3D11PixelShader> pixel;
    ComPtr<ID3D11InputLayout> layouts[4];
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11Buffer> constants;
    // Separate histories for world and near-depth HUD draws of the same model.
    std::unordered_map<void*, Pose> current[2], previous[2];
    ID3D11DeviceContext* context{};
} state;

bool build(ID3D11Device* device, unsigned width, unsigned height, void (*log)(const char*))
{
    static constexpr char source[] =
#include "SkinMotion.hlsl.inl"
    ;
    auto compile = [&](const char* entry, const char* profile, ID3DBlob** code)
    {
        ComPtr<ID3DBlob> errors;
        HRESULT hr = D3DCompile(source, sizeof(source)-1, "Character motion", nullptr, nullptr, entry,
            profile, D3DCOMPILE_ENABLE_STRICTNESS, 0, code, &errors);
        if (FAILED(hr) && errors) log(static_cast<const char*>(errors->GetBufferPointer()));
        return SUCCEEDED(hr);
    };
    ComPtr<ID3DBlob> vs, ps;
    if (!compile("skin", "vs_5_0", &vs) || !compile("velocity", "ps_5_0", &ps)) return false;
    if (FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &state.vertex)) ||
        FAILED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &state.pixel))) return false;
    for (unsigned weights = 1; weights <= 4; ++weights)
    {
        // Unused attributes alias valid fields, keeping every fetch inside its vertex stride.
        D3D11_INPUT_ELEMENT_DESC layout[] = {
            {"POSITION",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"NORMAL",0,DXGI_FORMAT_R32_UINT,0,16,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TANGENT",0,DXGI_FORMAT_R32_UINT,0,20,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"BINORMAL",0,DXGI_FORMAT_R32_UINT,0,24,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,weights == 2 || weights == 3 ? 36u : 28u,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TEXCOORD",1,DXGI_FORMAT_R32_UINT,0,weights == 4 ? 36u : 16u,D3D11_INPUT_PER_VERTEX_DATA,0}
        };
        if (FAILED(device->CreateInputLayout(layout, ARRAYSIZE(layout), vs->GetBufferPointer(),
            vs->GetBufferSize(), &state.layouts[weights-1]))) return false;
    }
    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = TRUE;
    if (FAILED(device->CreateRasterizerState(&raster, &state.raster))) return false;
    D3D11_BUFFER_DESC constants{};
    constants.ByteWidth = sizeof(Header) + 2 * maxBones * sizeof(Bone);
    constants.Usage = D3D11_USAGE_DYNAMIC;
    constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    constants.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&constants, nullptr, &state.constants))) return false;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = width;
    d.Height = height;
    d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_R16G16_FLOAT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> texture;
    return SUCCEEDED(device->CreateTexture2D(&d, nullptr, &texture)) &&
        SUCCEEDED(device->CreateRenderTargetView(texture.Get(), nullptr, &state.target)) &&
        SUCCEEDED(device->CreateShaderResourceView(texture.Get(), nullptr, &state.view));
}
}

bool Create(ID3D11Device* device, unsigned width, unsigned height, void (*log)(const char*))
{
    Destroy();
    if (build(device, width, height, log)) return true;
    Destroy();
    return false;
}

void Destroy() { state = State{}; }
bool Recording() { return state.context != nullptr; }

void Begin(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* depth, bool reset)
{
    if (!state.target) return;
    for (unsigned layer = 0; layer < 2; ++layer)
    {
        state.current[layer].swap(state.previous[layer]);
        state.current[layer].clear();
        if (reset) state.previous[layer].clear();
    }
    state.context = ctx;
    const float sentinel[] = {2.f, 2.f, 0.f, 0.f};
    ctx->ClearRenderTargetView(state.target.Get(), sentinel);
    ctx->OMSetRenderTargets(1, state.target.GetAddressOf(), nullptr);
    ctx->RSSetState(state.raster.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(state.vertex.Get(), nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, state.constants.GetAddressOf());
    ctx->PSSetShader(state.pixel.Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &depth);
}

void Draw(void* owner, ID3D11Buffer* vb, ID3D11Buffer* ib, unsigned stride, unsigned weights,
    unsigned first, unsigned count, unsigned bones, ReadBone read, const float* clip, const float* raster,
    const D3D11_VIEWPORT& viewport)
{
    auto* ctx = state.context;
    constexpr unsigned strides[] = {36, 44, 44, 40};
    if (!ctx || !owner || !vb || !ib || !bones || bones > maxBones || weights < 1 ||
        weights > 4 || stride != strides[weights-1]) return;
    const unsigned layer = viewport.MaxDepth < 0.5f ? 1 : 0;
    auto [it, inserted] = state.current[layer].try_emplace(owner);
    auto& pose = it->second;
    if (inserted)
    {
        memcpy(pose.clip, clip, sizeof(pose.clip));
        pose.bones.resize(bones);
        for (unsigned i = 0; i < bones; ++i) read(owner, i, pose.bones[i].data());
    }
    const auto previous = state.previous[layer].find(owner);
    if (previous == state.previous[layer].end() || previous->second.bones.size() != bones ||
        pose.bones.size() != bones) return;
    const auto& old = previous->second;
    Header header{};
    memcpy(header.raster, raster, sizeof(header.raster));
    memcpy(header.current, pose.clip, sizeof(header.current));
    memcpy(header.previous, old.clip, sizeof(header.previous));
    header.weights = weights;
    header.bones = bones;
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(ctx->Map(state.constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) return;
    memcpy(map.pData, &header, sizeof(header));
    auto* rows = static_cast<unsigned char*>(map.pData) + sizeof(header);
    for (unsigned i = 0; i < bones; ++i)
    {
        memcpy(rows, pose.bones[i].data(), sizeof(Bone));
        memcpy(rows + sizeof(Bone), old.bones[i].data(), sizeof(Bone));
        rows += 2 * sizeof(Bone);
    }
    ctx->Unmap(state.constants.Get(), 0);
    const UINT offset = 0;
    ctx->RSSetViewports(1, &viewport);
    ctx->IASetInputLayout(state.layouts[weights-1].Get());
    ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
    ctx->DrawIndexed(count, first, 0);
}

ID3D11ShaderResourceView* Finish()
{
    if (!state.context) return nullptr;
    state.context->OMSetRenderTargets(0, nullptr, nullptr);
    state.context->ClearState();
    state.context = nullptr;
    return state.view.Get();
}
}
