#pragma once

// The material layer shares data descriptions across backends. Handles are
// selected at build time and never cross the renderer boundary.
#ifdef RAYLINK_DX12
#include "../xrRenderDX12/Scene/Context.h"
#else
#include <d3d11_1.h>
#endif

namespace r4gpu
{
#ifdef RAYLINK_DX12
using Device = dx12::scene::Context;
using Device1 = dx12::scene::Context;
using DeviceContext = dx12::scene::Context;
using DeviceContext1 = dx12::scene::Context;
using Buffer = dx12::scene::Buffer;
using Texture1D = dx12::scene::Image;
using Texture2D = dx12::scene::Image;
using Texture3D = dx12::scene::Image;
using Resource = dx12::scene::Resource;
using InputLayout = dx12::scene::InputLayout;
using VertexShader = dx12::scene::VertexShader;
using PixelShader = dx12::scene::PixelShader;
using GeometryShader = dx12::scene::GeometryShader;
using HullShader = dx12::scene::HullShader;
using DomainShader = dx12::scene::DomainShader;
using ComputeShader = dx12::scene::ComputeShader;
using SamplerState = dx12::scene::SamplerState;
using BlendState = dx12::scene::BlendState;
using RasterizerState = dx12::scene::RasterizerState;
using DepthStencilState = dx12::scene::DepthStencilState;
using Query = dx12::scene::Query;
using ShaderResourceView = dx12::scene::ShaderResourceView;
using UnorderedAccessView = dx12::scene::UnorderedAccessView;
using DepthStencilView = dx12::scene::DepthStencilView;
using RenderTargetView = dx12::scene::RenderTargetView;
#else
using Device = ID3D11Device;
using Device1 = ID3D11Device1;
using DeviceContext = ID3D11DeviceContext;
using DeviceContext1 = ID3D11DeviceContext1;
using Buffer = ID3D11Buffer;
using Texture1D = ID3D11Texture1D;
using Texture2D = ID3D11Texture2D;
using Texture3D = ID3D11Texture3D;
using Resource = ID3D11Resource;
using InputLayout = ID3D11InputLayout;
using VertexShader = ID3D11VertexShader;
using PixelShader = ID3D11PixelShader;
using GeometryShader = ID3D11GeometryShader;
using HullShader = ID3D11HullShader;
using DomainShader = ID3D11DomainShader;
using ComputeShader = ID3D11ComputeShader;
using SamplerState = ID3D11SamplerState;
using BlendState = ID3D11BlendState;
using RasterizerState = ID3D11RasterizerState;
using DepthStencilState = ID3D11DepthStencilState;
using Query = ID3D11Query;
using ShaderResourceView = ID3D11ShaderResourceView;
using UnorderedAccessView = ID3D11UnorderedAccessView;
using DepthStencilView = ID3D11DepthStencilView;
using RenderTargetView = ID3D11RenderTargetView;
#endif
}
