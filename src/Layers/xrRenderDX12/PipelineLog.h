#pragma once

// Include once in the renderer translation unit that owns the engine log bridge.
#include "PipelineTimings.h"
#include <d3d12.h>
#include <cstring>

namespace dx12::pipeline_time
{
void ReportFrame() { Report(Msg); }

// RAYLINK_DX12_NO_PIPELINE_STORE=1 runs without the store, for comparisons in the same build.
bool PipelineStore(char* path, size_t size)
{
    char off[2];
    if (GetEnvironmentVariableA("RAYLINK_DX12_NO_PIPELINE_STORE", off, 2) == 1 && off[0] == '1') return false;
    string_path file;
    FS.update_path(file, "$app_data_root$", "shaders_cache\\dx12_pipelines.bin");
    const size_t length = std::strlen(file);
    if (!length || length >= size) return false;
    std::memcpy(path, file, length + 1);
    return true;
}

void ReportFailure(bool compute, const char* stage, HRESULT hr)
{
    Msg("! [DX12-pso-failure] type=%s stage=%s hr=0x%08x", compute ? "compute" : "graphics", stage, unsigned(hr));
}

namespace
{
// The scene retains bytecode without source names. The 16 bytes after the
// DXBC tag identify the same container in the shader cache, in file order.
const char* ContainerId(D3D12_SHADER_BYTECODE code, char (&id)[33])
{
    if (!code.pShaderBytecode && !code.BytecodeLength) return "none";
    const auto* bytes = static_cast<const BYTE*>(code.pShaderBytecode);
    if (!bytes || code.BytecodeLength < 20 || std::memcmp(bytes, "DXBC", 4)) return "invalid";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 16; ++i)
    {
        id[2*i] = hex[bytes[4+i] >> 4];
        id[2*i+1] = hex[bytes[4+i] & 15];
    }
    id[32] = 0;
    return id;
}

const char* InputSemantic(const char* name)
{
    if (!name || !*name) return "invalid";
    for (unsigned i = 0; i < 64; ++i)
    {
        const char c = name[i];
        if (!c) return name;
        if (!(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '_')
            return "invalid";
    }
    return "invalid";
}
}

void ReportLink(bool repaired, const D3D12_SHADER_BYTECODE& producer, const D3D12_SHADER_BYTECODE& pixel,
    const char* detail) noexcept
{
    try
    {
        char from[33], to[33];
        Msg("%s [DX12-link] %s producer=%s ps=%s: %s", repaired ? "*" : "!", repaired ? "repaired" : "unrepairable",
            ContainerId(producer, from), ContainerId(pixel, to), detail);
    }
    catch (...)
    {
        // The pipeline is still created or refused as reported by the caller.
    }
}

void ReportGraphicsFailure(HRESULT hr, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, unsigned topology) noexcept
{
    try
    {
        const DWORD tid = GetCurrentThreadId();
        const auto& z = d.DepthStencilState;
        const auto& r = d.RasterizerState;
        const auto& b = d.BlendState;
        const auto& layout = d.InputLayout;
        Msg("! [DX12-pso-desc] thread=%lu hr=0x%08x topology=%u type=%u samples=%u quality=%u mask=0x%08x "
            "targets=%u inputs=%u strip_cut=%u flags=0x%x node_mask=0x%x", tid, unsigned(hr), topology,
            unsigned(d.PrimitiveTopologyType), d.SampleDesc.Count, d.SampleDesc.Quality, d.SampleMask,
            d.NumRenderTargets, layout.NumElements, unsigned(d.IBStripCutValue), unsigned(d.Flags), d.NodeMask);
        auto stage = [tid](const char* name, D3D12_SHADER_BYTECODE code)
        {
            char id[33];
            Msg("! [DX12-pso-desc] thread=%lu stage=%s dxbc=%s bytes=%llu", tid, name,
                ContainerId(code, id), static_cast<unsigned long long>(code.BytecodeLength));
        };
        stage("VS", d.VS);
        stage("HS", d.HS);
        stage("DS", d.DS);
        stage("GS", d.GS);
        stage("PS", d.PS);
        // The refused stages' bytes, once per container in the logs folder: why the driver refused them is read off
        // these with a disassembler.
        auto keep = [](const char* name, D3D12_SHADER_BYTECODE code)
        {
            char id[33];
            if (ContainerId(code, id) != id) return;
            string_path file;
            xr_sprintf(file, "dx12_pso_%s_%s.dxbc", name, id);
            if (FS.exist("$logs$", file)) return;
            if (IWriter* w = FS.w_open("$logs$", file))
            {
                w->w(code.pShaderBytecode, u32(code.BytecodeLength));
                FS.w_close(w);
            }
        };
        keep("vs", d.VS);
        keep("hs", d.HS);
        keep("ds", d.DS);
        keep("gs", d.GS);
        keep("ps", d.PS);
        Msg("! [DX12-pso-desc] thread=%lu dsv=%u depth=%d write=%u func=%u stencil=%d read_mask=0x%02x "
            "write_mask=0x%02x fill=%u cull=%u depth_clip=%d multisample=%d forced_samples=%u "
            "independent_blend=%d alpha_to_coverage=%d", tid, unsigned(d.DSVFormat), z.DepthEnable,
            unsigned(z.DepthWriteMask), unsigned(z.DepthFunc), z.StencilEnable, unsigned(z.StencilReadMask),
            unsigned(z.StencilWriteMask), unsigned(r.FillMode), unsigned(r.CullMode), r.DepthClipEnable,
            r.MultisampleEnable, r.ForcedSampleCount, b.IndependentBlendEnable, b.AlphaToCoverageEnable);
        for (UINT i = 0; i < d.NumRenderTargets && i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        {
            const auto& rt = b.RenderTarget[b.IndependentBlendEnable ? i : 0];
            Msg("! [DX12-pso-desc] thread=%lu rt=%u format=%u mask=0x%02x blend=%d src=%u dst=%u op=%u "
                "alpha_src=%u alpha_dst=%u alpha_op=%u logic=%d logic_op=%u", tid, i, unsigned(d.RTVFormats[i]),
                unsigned(rt.RenderTargetWriteMask), rt.BlendEnable, unsigned(rt.SrcBlend), unsigned(rt.DestBlend),
                unsigned(rt.BlendOp), unsigned(rt.SrcBlendAlpha), unsigned(rt.DestBlendAlpha),
                unsigned(rt.BlendOpAlpha), rt.LogicOpEnable, unsigned(rt.LogicOp));
        }
        if (!layout.pInputElementDescs || layout.NumElements > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT)
        {
            if (layout.NumElements) Msg("! [DX12-pso-desc] thread=%lu layout=invalid", tid);
            return;
        }
        for (UINT i = 0; i < layout.NumElements; ++i)
        {
            const auto& input = layout.pInputElementDescs[i];
            Msg("! [DX12-pso-desc] thread=%lu input=%u semantic=%s index=%u format=%u slot=%u offset=%u class=%u step=%u",
                tid, i, InputSemantic(input.SemanticName), input.SemanticIndex, unsigned(input.Format), input.InputSlot,
                input.AlignedByteOffset, unsigned(input.InputSlotClass), input.InstanceDataStepRate);
        }
    }
    catch (...)
    {
        // Logging can itself run out of memory. Preserve the original graphics failure.
    }
}
}
