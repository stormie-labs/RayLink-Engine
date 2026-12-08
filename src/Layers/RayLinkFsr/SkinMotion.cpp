#include "SkinMotion.h"
#include "../xrRenderDX12/Scene/Context.h"
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <array>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace RayLinkFsr::SkinMotion
{
using namespace dx12::scene;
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
struct Packet
{
    ComPtr<Buffer> vertices, indices, constants;
    D3D11_VIEWPORT viewport{};
    UINT first{}, count{}, stride{}, weights{};
};
struct State
{
    ComPtr<RenderTargetView> target;
    ComPtr<ShaderResourceView> view;
    ComPtr<VertexShader> vertex;
    ComPtr<PixelShader> pixel;
    ComPtr<InputLayout> layouts[4];
    ComPtr<RasterizerState> raster;
    std::vector<Packet> packets;
    size_t count{};
    HRESULT failure{S_OK};
    void (*log)(const char*){};
    // Separate histories for world and near-depth HUD draws of the same model.
    std::unordered_map<void*, Pose> current[2], previous[2];
    Context* context{};
} state;

bool build(Context* device, Image* velocity, void (*log)(const char*))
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
    state.log = log;
    return SUCCEEDED(device->CreateRenderTargetView(velocity, nullptr, &state.target)) &&
        SUCCEEDED(device->CreateShaderResourceView(velocity, nullptr, &state.view));
}
}

bool Create(Context* device, Image* velocity, void (*log)(const char*))
{
    Destroy();
    if (build(device, velocity, log)) return true;
    Destroy();
    return false;
}

void Destroy() { state = State{}; }
bool Recording() { return state.context != nullptr; }

void Begin(Context* ctx, ShaderResourceView* depth, bool reset)
{
    if (!state.target) return;
    for (unsigned layer = 0; layer < 2; ++layer)
    {
        state.current[layer].swap(state.previous[layer]);
        state.current[layer].clear();
        if (reset) state.previous[layer].clear();
    }
    state.context = ctx;
    state.failure = S_OK;
    state.count = 0;
    ctx->ClearState();
    const float sentinel[] = {2.f, 2.f, 0.f, 0.f};
    ctx->ClearRenderTargetView(state.target.Get(), sentinel);
    ctx->OMSetRenderTargets(1, state.target.GetAddressOf(), nullptr);
    ctx->RSSetState(state.raster.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(state.vertex.Get(), nullptr, 0);
    ctx->PSSetShader(state.pixel.Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &depth);
}

void Draw(void* owner, Buffer* vb, Buffer* ib, unsigned stride, unsigned weights,
    unsigned first, unsigned count, unsigned bones, ReadBone read, const float* clip, const float* raster,
    const D3D11_VIEWPORT& viewport)
try
{
    auto* ctx = state.context;
    constexpr unsigned strides[] = {36, 44, 44, 40};
    if (!ctx || FAILED(state.failure) || !owner || !vb || !ib || !bones || bones > maxBones || weights < 1 ||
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
    if (state.count == state.packets.size()) state.packets.emplace_back();
    auto& packet = state.packets[state.count++];
    state.failure = vb->Capture(&packet.vertices);
    if (FAILED(state.failure)) return;
    state.failure = ib->Capture(&packet.indices);
    if (FAILED(state.failure)) return;
    packet.first = first;
    packet.count = count;
    packet.stride = stride;
    packet.weights = weights;
    packet.viewport = viewport;
    if (!packet.constants)
    {
        const D3D11_BUFFER_DESC d{sizeof(Header) + 2 * maxBones * sizeof(Bone), D3D11_USAGE_DYNAMIC,
            D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        state.failure = ctx->CreateBuffer(&d, nullptr, &packet.constants);
        if (FAILED(state.failure)) return;
    }
    Header header{};
    memcpy(header.raster, raster, sizeof(header.raster));
    memcpy(header.current, pose.clip, sizeof(header.current));
    memcpy(header.previous, old.clip, sizeof(header.previous));
    header.weights = weights;
    header.bones = bones;
    D3D11_MAPPED_SUBRESOURCE map{};
    state.failure = ctx->Map(packet.constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map);
    if (FAILED(state.failure)) return;
    memcpy(map.pData, &header, sizeof(header));
    auto* rows = static_cast<unsigned char*>(map.pData) + sizeof(header);
    for (unsigned i = 0; i < bones; ++i)
    {
        memcpy(rows, pose.bones[i].data(), sizeof(Bone));
        memcpy(rows + sizeof(Bone), old.bones[i].data(), sizeof(Bone));
        rows += 2 * sizeof(Bone);
    }
    state.failure = ctx->Unmap(packet.constants.Get(), 0);
}
catch (const std::bad_alloc&) { state.failure = E_OUTOFMEMORY; }

ShaderResourceView* Finish()
{
    auto* ctx = state.context;
    if (!ctx) return nullptr;
    // Depth is final only now. Each packet retains the stream allocations,
    // pose constants and viewport that were current during the G-buffer draw.
    for (size_t i = 0; i < state.count; ++i)
    {
        auto& packet = state.packets[i];
        if (SUCCEEDED(state.failure))
        {
            const UINT offset = 0;
            ctx->RSSetViewports(1, &packet.viewport);
            ctx->IASetInputLayout(state.layouts[packet.weights-1].Get());
            ctx->IASetVertexBuffers(0, 1, packet.vertices.GetAddressOf(), &packet.stride, &offset);
            ctx->IASetIndexBuffer(packet.indices.Get(), DXGI_FORMAT_R16_UINT, 0);
            ctx->VSSetConstantBuffers(0, 1, packet.constants.GetAddressOf());
            ctx->DrawIndexed(packet.count, packet.first, 0);
            state.failure = ctx->Status();
        }
        packet.vertices.Reset();
        packet.indices.Reset();
    }
    if (SUCCEEDED(state.failure)) state.failure = ctx->Status();
    ctx->ClearState();
    state.context = nullptr;
    if (FAILED(state.failure))
    {
        if (state.log) state.log("Character motion replay failed. Using camera motion");
        return nullptr;
    }
    return state.view.Get();
}
}
