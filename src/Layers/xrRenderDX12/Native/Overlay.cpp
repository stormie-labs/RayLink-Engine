#include "Overlay.h"
#include "Bindings.h"
#include "Frames.h"
#include "Pipelines.h"
#include <imgui.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstddef>

namespace dx12::native
{
namespace
{
using Microsoft::WRL::ComPtr;

HRESULT Compile(const char* entry, const char* profile, ID3DBlob** out)
{
    static constexpr char shader[] = R"(
        cbuffer Projection : register(b0) { float2 origin; float2 scale; }
        Texture2D atlas : register(t0);
        SamplerState linearClamp : register(s0);
        struct Vertex { float4 position : SV_Position; float2 uv : TEXCOORD; float4 color : COLOR; };
        Vertex vs(float2 pos : POSITION, float2 uv : TEXCOORD, float4 color : COLOR)
        {
            Vertex v;
            v.position = float4((pos - origin) * scale + float2(-1, 1), 0, 1);
            v.uv = uv;
            v.color = color;
            return v;
        }
        float4 ps(Vertex v) : SV_Target { return v.color * atlas.Sample(linearClamp, v.uv); }
    )";
    ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(shader, sizeof(shader) - 1, "Overlay", nullptr, nullptr,
        entry, profile, 0, 0, out, &errors);
    if (errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
    return hr;
}

HRESULT Prepare(ID3D12Device* device, DXGI_FORMAT format, Draw& draw)
{
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {1, &range};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 0, 4};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MaxAnisotropy = 1;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const D3D12_ROOT_SIGNATURE_DESC signature{2, params, 1, &sampler,
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> serialized, vs, ps;
    HRESULT hr = D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr);
    if (FAILED(hr)) return hr;
    ComPtr<ID3D12RootSignature> root;
    hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&root));
    if (FAILED(hr)) return hr;
    hr = Compile("vs", "vs_5_0", &vs);
    if (FAILED(hr)) return hr;
    hr = Compile("ps", "ps_5_0", &ps);
    if (FAILED(hr)) return hr;

    static_assert(IM_COL32_R_SHIFT == 0 && IM_COL32_B_SHIFT == 16, "Expected RGBA ImDrawVert colors");
    const D3D12_INPUT_ELEMENT_DESC input[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(ImDrawVert, pos), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(ImDrawVert, uv), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, offsetof(ImDrawVert, col), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = root.Get();
    pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pso.InputLayout = {input, 3};
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    const D3D12_DEPTH_STENCILOP_DESC keep{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
        D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    pso.DepthStencilState.FrontFace = pso.DepthStencilState.BackFace = keep;
    pso.BlendState.RenderTarget[0] = {TRUE, FALSE, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA,
        D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD,
        D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
    pso.SampleMask = UINT_MAX;
    pso.SampleDesc.Count = 1;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = format;
    Pipelines pipelines;
    hr = pipelines.Initialize(device);
    return FAILED(hr) ? hr : draw.Prepare(pipelines, pso);
}

HRESULT UploadAtlas(Frames& frames, Texture& atlas, ImFontAtlas& fonts)
{
    // Discard restores the texture's prior state. A discarded first upload must
    // therefore be recorded again, including its staging buffer.
    if (atlas.IsInState(0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)) return S_OK;
    unsigned char* pixels{};
    int width{}, height{};
    fonts.GetTexDataAsRGBA32(&pixels, &width, &height);
    const auto desc = atlas.Get()->GetDesc();
    if (!pixels || UINT64(width) != desc.Width || UINT(height) != desc.Height) return E_UNEXPECTED;
    const size_t pitch = size_t(width) * 4;
    ComPtr<ID3D12Resource> upload;
    HRESULT hr = atlas.Upload(frames, 0, pixels, pitch * size_t(height), pitch, 0, &upload);
    if (FAILED(hr)) return hr;
    hr = frames.KeepAlive(upload.Get());
    return FAILED(hr) ? hr : atlas.Transition(frames, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

HRESULT UploadList(Bindings& bindings, const ImDrawList& list, D3D12_VERTEX_BUFFER_VIEW& vb, D3D12_INDEX_BUFFER_VIEW& ib)
{
    static_assert(sizeof(ImDrawIdx) == 2 || sizeof(ImDrawIdx) == 4);
    if (UINT(list.VtxBuffer.Size) > UINT_MAX / sizeof(ImDrawVert) ||
        UINT(list.IdxBuffer.Size) > UINT_MAX / sizeof(ImDrawIdx)) return E_INVALIDARG;
    // Callback-only lists still need valid views when resetting the render state.
    const ImDrawVert emptyVertex{};
    const ImDrawIdx emptyIndex{};
    vb = {0, UINT((std::max)(1, list.VtxBuffer.Size) * sizeof(ImDrawVert)), sizeof(ImDrawVert)};
    ib = {0, UINT((std::max)(1, list.IdxBuffer.Size) * sizeof(ImDrawIdx)),
        sizeof(ImDrawIdx) == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
    HRESULT hr = bindings.Upload(list.VtxBuffer.empty() ? &emptyVertex : list.VtxBuffer.Data,
        vb.SizeInBytes, alignof(ImDrawVert), &vb.BufferLocation);
    if (FAILED(hr)) return hr;
    return bindings.Upload(list.IdxBuffer.empty() ? &emptyIndex : list.IdxBuffer.Data,
        ib.SizeInBytes, alignof(ImDrawIdx), &ib.BufferLocation);
}

LONG Clip(float value, float origin, float scale, float limit)
{
    return static_cast<LONG>(std::clamp((value - origin) * scale, 0.f, limit));
}
}

Overlay::~Overlay()
{
    if (!context || ImGui::GetCurrentContext() != context) return;
    auto& io = ImGui::GetIO();
    if (io.BackendRendererUserData != this) return;
    if (io.Fonts->TexID == reinterpret_cast<ImTextureID>(this)) io.Fonts->SetTexID(0);
    io.BackendFlags &= ~ImGuiBackendFlags_RendererHasVtxOffset;
    io.BackendRendererUserData = nullptr;
    io.BackendRendererName = nullptr;
}

HRESULT Overlay::Initialize(ID3D12Device* device, DXGI_FORMAT format)
{
    if (!device || format == DXGI_FORMAT_UNKNOWN) return E_INVALIDARG;
    if (context || !ImGui::GetCurrentContext()) return E_UNEXPECTED;
    auto& io = ImGui::GetIO();
    if (io.BackendRendererUserData || !io.Fonts || io.Fonts->Locked || io.Fonts->TexID ||
        io.Fonts->Fonts.empty()) return E_UNEXPECTED;
    unsigned char* pixels{};
    int width{}, height{};
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    if (!pixels || width <= 0 || height <= 0) return E_FAIL;

    HRESULT hr = Prepare(device, format, draw);
    if (FAILED(hr)) return hr;
    const D3D12_RESOURCE_DESC image{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, UINT64(width), UINT(height),
        1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    hr = atlas.Create(device, image, D3D12_RESOURCE_STATE_COPY_DEST);
    if (FAILED(hr)) return hr;
    const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    hr = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(view.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) return hr;
    device->CreateShaderResourceView(atlas.Get(), nullptr, view->GetCPUDescriptorHandleForHeapStart());

    context = ImGui::GetCurrentContext();
    io.BackendRendererUserData = this;
    io.BackendRendererName = "RayLink DX12";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
    io.Fonts->SetTexID(reinterpret_cast<ImTextureID>(this));
    return S_OK;
}

HRESULT Overlay::SetFormat(ID3D12Device* device, DXGI_FORMAT format)
{
    if (!context || ImGui::GetCurrentContext() != context) return E_UNEXPECTED;
    if (!device || format == DXGI_FORMAT_UNKNOWN) return E_INVALIDARG;
    ComPtr<ID3D12Device> owner;
    const HRESULT hr = atlas.Get()->GetDevice(IID_PPV_ARGS(&owner));
    if (FAILED(hr)) return hr;
    if (owner.Get() != device) return E_INVALIDARG;
    // Draw::Prepare replaces both objects only on success. Frames retains any
    // previous pipeline and root signature referenced by recorded commands.
    return Prepare(device, format, draw);
}

HRESULT Overlay::Record(Frames& frames, Bindings& bindings, D3D12_CPU_DESCRIPTOR_HANDLE rtv, ImDrawData* data)
{
    if (!context || ImGui::GetCurrentContext() != context || !frames.List()) return E_UNEXPECTED;
    if (!rtv.ptr || !data || !data->Valid || data->CmdListsCount != data->CmdLists.Size) return E_INVALIDARG;
    const auto origin = data->DisplayPos;
    const auto size = data->DisplaySize;
    const auto scale = data->FramebufferScale;
    const float width = size.x * scale.x, height = size.y * scale.y;
    if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !(scale.x > 0) || !(scale.y > 0) ||
        !std::isfinite(width) || !std::isfinite(height) ||
        width > D3D12_VIEWPORT_BOUNDS_MAX || height > D3D12_VIEWPORT_BOUNDS_MAX) return E_INVALIDARG;
    if (width <= 0 || height <= 0 || data->CmdLists.empty()) return S_OK;

    auto& fonts = *ImGui::GetIO().Fonts;
    const auto id = reinterpret_cast<ImTextureID>(this);
    if (fonts.TexID != id) return E_UNEXPECTED;
    HRESULT hr = frames.KeepAlive(atlas.Get());
    if (FAILED(hr)) return hr;
    hr = UploadAtlas(frames, atlas, fonts);
    if (FAILED(hr)) return hr;
    const auto srv = view->GetCPUDescriptorHandleForHeapStart();
    RootTable table{};
    hr = bindings.Table(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &srv, 1, &table.handle);
    if (FAILED(hr)) return hr;

    const float projection[] = {origin.x, origin.y, 2.f / size.x, -2.f / size.y};
    const RootConstants constants{1, 0, 4, projection};
    D3D12_VERTEX_BUFFER_VIEW vb{};
    IndexedDraw pass{};
    pass.viewport = {0, 0, width, height, 0, 1};
    pass.targets = &rtv;
    pass.targetCount = 1;
    pass.tables = &table;
    pass.tableCount = 1;
    pass.constants = &constants;
    pass.constantCount = 1;
    pass.vertices = &vb;
    pass.vertexCount = 1;
    HRESULT result = S_OK;
    for (const auto* list : data->CmdLists)
    {
        if (!list) return E_INVALIDARG;
        hr = UploadList(bindings, *list, vb, pass.indices);
        if (FAILED(hr)) return hr;
        bool bound = false;
        for (const auto& cmd : list->CmdBuffer)
        {
            if (cmd.UserCallback)
            {
                const bool reset = cmd.UserCallback == ImDrawCallback_ResetRenderState;
                if (reset || !bound)
                {
                    // Bind even before a callback that precedes the first visible draw.
                    pass.scissor = {0, 0, LONG(width), LONG(height)};
                    pass.firstIndex = pass.indexCount = 0;
                    pass.baseVertex = 0;
                    hr = draw.Record(frames, bindings, pass);
                    if (FAILED(hr)) return hr;
                    bound = true;
                }
                if (!reset) cmd.UserCallback(list, &cmd);
                continue;
            }
            if (!cmd.ElemCount) continue;
            if (cmd.GetTexID() != id)
            {
                result = S_FALSE;
                continue;
            }
            const auto clip = cmd.ClipRect;
            if (!(clip.x < clip.z && clip.y < clip.w)) continue;
            pass.scissor = {Clip(clip.x, origin.x, scale.x, width), Clip(clip.y, origin.y, scale.y, height),
                Clip(clip.z, origin.x, scale.x, width), Clip(clip.w, origin.y, scale.y, height)};
            if (pass.scissor.left >= pass.scissor.right || pass.scissor.top >= pass.scissor.bottom) continue;
            if (cmd.VtxOffset >= UINT(list->VtxBuffer.Size) ||
                UINT64(cmd.IdxOffset) + cmd.ElemCount > UINT(list->IdxBuffer.Size)) return E_INVALIDARG;
            pass.baseVertex = INT(cmd.VtxOffset);
            pass.firstIndex = cmd.IdxOffset;
            pass.indexCount = cmd.ElemCount;
            hr = draw.Record(frames, bindings, pass);
            if (FAILED(hr)) return hr;
            bound = true;
        }
    }
    return result;
}
}
