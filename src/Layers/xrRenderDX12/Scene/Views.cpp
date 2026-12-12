#include "Views.h"
#include <algorithm>
#include <array>
#include <bitset>
#include <mutex>
#include <new>
#include <type_traits>

namespace dx12::scene
{
using Microsoft::WRL::ComPtr;
namespace detail
{
constexpr UINT pageSize = 256;
struct Page
{
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT stride{};
    std::bitset<pageSize> used;
};

// A frame retains the lease, not just the heap. This prevents premature slot
// reuse when the owner is released or a buffer gets a new allocation.
struct Lease final : IUnknown
{
    std::atomic<ULONG> refs{1};
    std::shared_ptr<DescriptorPool> pool;
    Page* page{};
    UINT index{};
    ComPtr<ID3D12Resource> backing;
    ~Lease();

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --refs;
        if (!left) delete this;
        return left;
    }
};

struct DescriptorPool
{
    std::mutex lock;
    std::array<std::vector<std::unique_ptr<Page>>, D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES> pages;
    ComPtr<ID3D12Device> device;

    HRESULT Allocate(ID3D12Device* owner, D3D12_DESCRIPTOR_HEAP_TYPE type, Lease& lease,
                     D3D12_CPU_DESCRIPTOR_HANDLE& handle)
    {
        std::lock_guard<std::mutex> guard(lock);
        if (!owner || (device && device.Get() != owner)) return E_INVALIDARG;
        if (!device) device = owner;
        auto& group = pages[type];
        Page* page = nullptr;
        for (auto& candidate : group)
            if (!candidate->used.all())
            {
                page = candidate.get();
                break;
            }
        if (!page)
        {
            auto next = std::make_unique<Page>();
            D3D12_DESCRIPTOR_HEAP_DESC desc{type, pageSize, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            HRESULT hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&next->heap));
            if (FAILED(hr)) return hr;
            next->stride = device->GetDescriptorHandleIncrementSize(type);
            page = next.get();
            group.push_back(std::move(next));
        }
        while (page->used[lease.index])
            ++lease.index;
        page->used.set(lease.index);
        lease.page = page;
        handle = page->heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(lease.index) * page->stride;
        return S_OK;
    }
};

Lease::~Lease()
{
    if (!page) return;
    std::lock_guard<std::mutex> guard(pool->lock);
    page->used.reset(index);
}
}

HRESULT Descriptor::Refresh(ID3D12Device* device)
try
{
    auto* current = resource ? resource->Native() : nullptr;
    if (resource && !current) return E_UNEXPECTED;
    if (lease && backing == current) return pool->device.Get() == device ? S_OK : E_INVALIDARG;
    ComPtr<detail::Lease> next;
    next.Attach(new detail::Lease);
    next->pool = pool;
    next->backing = current;
    D3D12_CPU_DESCRIPTOR_HANDLE fresh{};
    HRESULT hr = pool->Allocate(device, type, *next.Get(), fresh);
    if (FAILED(hr)) return hr;
    Write(device, fresh);
    handle = fresh;
    backing = current;
    lease = next;
    return S_OK;
}
catch (const std::bad_alloc&)
{
    return E_OUTOFMEMORY;
}

HRESULT Descriptor::Handle(Recorder& rec, D3D12_CPU_DESCRIPTOR_HANDLE* out)
{
    if (!out) return E_POINTER;
    *out = {};
    HRESULT hr = Refresh(rec.Device());
    if (SUCCEEDED(hr)) hr = rec.Begin();
    // An exported dynamic buffer descriptor can be consumed directly. Mark its
    // allocation busy even when the caller did not need a barrier on the upload heap.
    if (SUCCEEDED(hr) && dynamicBuffer)
        hr = static_cast<Buffer*>(resource.Get())->Transition(rec, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (SUCCEEDED(hr)) hr = rec.Frames().KeepAlive(lease.Get());
    if (SUCCEEDED(hr)) *out = handle;
    return hr;
}

bool Descriptor::Owns(ID3D12Device* device) const
{
    return device && pool->device.Get() == device;
}

UINT View::SharedPlanes(const View& other) const
{
    if (Target() != other.Target() && Target()->Native() != other.Target()->Native()) return 0;
    // Buffer elements and volume W slices share a single subresource per mip.
    const auto& b = other.range;
    if (range.mip >= b.mip + b.levels || b.mip >= range.mip + range.levels ||
        range.slice >= b.slice + b.slices || b.slice >= range.slice + range.slices)
        return 0;
    return (((1u << range.planes) - 1) << range.plane) & (((1u << b.planes) - 1) << b.plane);
}

bool View::ConflictsWithRead(const View& reader) const
{
    return (SharedPlanes(reader) & ~range.readOnly) != 0;
}

HRESULT View::Transition(Recorder& rec, D3D12_RESOURCE_STATES state, const DepthStencilView* simultaneousDepth)
{
    if (!Owns(rec.Device())) return E_INVALIDARG;
    D3D11_RESOURCE_DIMENSION dimension{};
    resource->GetType(&dimension);
    if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        return static_cast<Buffer*>(Target())->Transition(rec, state);
    auto& surface = static_cast<Image*>(Target())->Surface();
    const UINT shared = simultaneousDepth ? SharedPlanes(*simultaneousDepth) : 0;
    if (shared && (shared & ~simultaneousDepth->range.readOnly)) return E_INVALIDARG;
    if (!shared && !range.readOnly && surface.RecordedIn(rec.Frames(), state)) return S_OK;
    HRESULT hr = rec.Begin();
    if (FAILED(hr)) return hr;
    if (range.whole && !shared) return surface.Transition(rec.Frames(), state);
    const auto& desc = surface.Description();
    const UINT layers = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
    // The subresources of the view reach the list in one call.
    native::Frames::Batch batch(rec.Frames());
    for (UINT p = range.plane; p < range.plane + range.planes; ++p)
    {
        auto target = state;
        if ((range.readOnly & (1u << p)) && (state & D3D12_RESOURCE_STATE_DEPTH_WRITE))
        {
            target &= ~D3D12_RESOURCE_STATE_DEPTH_WRITE;
            target |= D3D12_RESOURCE_STATE_DEPTH_READ;
        }
        for (UINT s = range.slice; s < range.slice + range.slices; ++s)
            for (UINT m = range.mip; m < range.mip + range.levels; ++m)
            {
                auto access = target;
                if (shared & (1u << p))
                {
                    const auto& depth = simultaneousDepth->range;
                    if (s >= depth.slice && s < depth.slice + depth.slices &&
                        m >= depth.mip && m < depth.mip + depth.levels)
                        access |= D3D12_RESOURCE_STATE_DEPTH_READ;
                }
                hr = surface.Transition(rec.Frames(), access, m + desc.MipLevels * (s + layers * p));
                if (FAILED(hr)) return hr;
            }
    }
    return S_OK;
}

namespace
{
using detail::Range;
using Srv = D3D11_SHADER_RESOURCE_VIEW_DESC;
using Rtv = D3D11_RENDER_TARGET_VIEW_DESC;
using Dsv = D3D11_DEPTH_STENCIL_VIEW_DESC;
using Uav = D3D11_UNORDERED_ACCESS_VIEW_DESC;

bool Span(UINT first, UINT& count, UINT total)
{
    if (first >= total) return false;
    if (count == UINT_MAX) count = total - first;
    return count && count <= total - first;
}

DXGI_FORMAT DefaultFormat(DXGI_FORMAT f, bool depth)
{
    switch (f)
    {
    case DXGI_FORMAT_R24G8_TYPELESS:
        return depth ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return depth ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
        return depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
        return depth ? DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    default:
        return f;
    }
}

bool Compatible(DXGI_FORMAT base, DXGI_FORMAT view)
{
    if (base == view || DefaultFormat(base, true) == view || DefaultFormat(base, false) == view) return true;
    switch (base)
    {
    case DXGI_FORMAT_R24G8_TYPELESS:
        return view == DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return view == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    case DXGI_FORMAT_R32_TYPELESS:
        return view == DXGI_FORMAT_R32_UINT || view == DXGI_FORMAT_R32_SINT;
    case DXGI_FORMAT_R16_TYPELESS:
        return view >= DXGI_FORMAT_R16_FLOAT && view <= DXGI_FORMAT_R16_SINT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return view >= DXGI_FORMAT_R8G8B8A8_UNORM && view <= DXGI_FORMAT_R8G8B8A8_SINT;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return view == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    default:
        return false;
    }
}

UINT ElementSize(DXGI_FORMAT f)
{
    if (f >= DXGI_FORMAT_R32G32B32A32_FLOAT && f <= DXGI_FORMAT_R32G32B32A32_SINT) return 16;
    if (f >= DXGI_FORMAT_R32G32B32_FLOAT && f <= DXGI_FORMAT_R32G32B32_SINT) return 12;
    if ((f >= DXGI_FORMAT_R16G16B16A16_FLOAT && f <= DXGI_FORMAT_R16G16B16A16_SINT) ||
        (f >= DXGI_FORMAT_R32G32_FLOAT && f <= DXGI_FORMAT_R32G32_SINT))
        return 8;
    if ((f >= DXGI_FORMAT_R10G10B10A2_UNORM && f <= DXGI_FORMAT_R11G11B10_FLOAT) ||
        (f >= DXGI_FORMAT_R8G8B8A8_UNORM && f <= DXGI_FORMAT_R8G8B8A8_SINT) ||
        (f >= DXGI_FORMAT_R16G16_FLOAT && f <= DXGI_FORMAT_R16G16_SINT) ||
        (f >= DXGI_FORMAT_R32_FLOAT && f <= DXGI_FORMAT_R32_SINT))
        return 4;
    if ((f >= DXGI_FORMAT_R8G8_UNORM && f <= DXGI_FORMAT_R8G8_SINT) ||
        (f >= DXGI_FORMAT_R16_FLOAT && f <= DXGI_FORMAT_R16_SINT && f != DXGI_FORMAT_D16_UNORM))
        return 2;
    return f >= DXGI_FORMAT_R8_UNORM && f <= DXGI_FORMAT_R8_SINT ? 1 : 0;
}

template<class D, class N> bool BufferView(const D3D11_BUFFER_DESC& b, D& d, N& n, bool defaults)
{
    constexpr bool srv = std::is_same_v<D, Srv>;
    constexpr bool uav = std::is_same_v<D, Uav>;
    const UINT bind = srv ? D3D11_BIND_SHADER_RESOURCE : D3D11_BIND_UNORDERED_ACCESS;
    if (!(b.BindFlags & bind)) return false;
    const UINT stride = (b.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) ? b.StructureByteStride : 0;
    if ((b.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) &&
        (!stride || stride % 4 || stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES || b.ByteWidth % stride))
        return false;
    if (defaults)
    {
        if (!stride) return false;
        d.ViewDimension = static_cast<decltype(d.ViewDimension)>(1);
        d.Buffer.NumElements = b.ByteWidth / stride;
    }
    bool raw = false;
    UINT first{};
    UINT* count{};
    if constexpr (srv)
    {
        n.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (d.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX)
        {
            if (d.BufferEx.Flags != D3D11_BUFFEREX_SRV_FLAG_RAW) return false;
            raw = true;
            first = d.BufferEx.FirstElement;
            count = &d.BufferEx.NumElements;
            n.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        }
    }
    if constexpr (uav)
    {
        if (d.Buffer.Flags & ~UINT(D3D11_BUFFER_UAV_FLAG_RAW)) return false;
        raw = d.Buffer.Flags != 0;
        if (raw) n.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    }
    if (!count)
    {
        if (UINT(d.ViewDimension) != 1) return false;
        first = d.Buffer.FirstElement;
        count = &d.Buffer.NumElements;
    }
    if (raw &&
        (!(b.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS) || d.Format != DXGI_FORMAT_R32_TYPELESS || stride))
        return false;
    if (stride && d.Format != DXGI_FORMAT_UNKNOWN) return false;
    const UINT size = raw ? 4 : (stride ? stride : ElementSize(d.Format));
    if (!size || !Span(first, *count, b.ByteWidth / size)) return false;
    n.Format = d.Format;
    n.ViewDimension = static_cast<decltype(n.ViewDimension)>(1);
    n.Buffer.FirstElement = first;
    n.Buffer.NumElements = *count;
    n.Buffer.StructureByteStride = stride;
    return true;
}

template<class D, class N> bool ImageView(ID3D12Device* device, Image& image, D& d, N& n, Range& range, bool defaults)
{
    constexpr bool srv = std::is_same_v<D, Srv>;
    constexpr bool depth = std::is_same_v<D, Dsv>;
    constexpr bool uav = std::is_same_v<D, Uav>;
    const auto resource = image.Native()->GetDesc();
    const bool volume = resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const bool one = resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    const bool ms = resource.SampleDesc.Count > 1;
    const UINT layers = volume ? 1u : resource.DepthOrArraySize;
    const UINT levels = resource.MipLevels;
    UINT bind{}, misc{};
    if (one)
    {
        D3D11_TEXTURE1D_DESC info{};
        image.GetDesc(&info);
        bind = info.BindFlags;
    }
    else if (volume)
    {
        D3D11_TEXTURE3D_DESC info{};
        image.GetDesc(&info);
        bind = info.BindFlags;
    }
    else
    {
        D3D11_TEXTURE2D_DESC info{};
        image.GetDesc(&info);
        bind = info.BindFlags;
        misc = info.MiscFlags;
    }
    const UINT required =
        srv ? D3D11_BIND_SHADER_RESOURCE : (depth ? D3D11_BIND_DEPTH_STENCIL : (uav ? D3D11_BIND_UNORDERED_ACCESS : D3D11_BIND_RENDER_TARGET));
    if (!(bind & required) || (depth && volume) || (uav && ms)) return false;
    if (d.Format == DXGI_FORMAT_UNKNOWN) d.Format = DefaultFormat(resource.Format, depth);
    if (!Compatible(resource.Format, d.Format)) return false;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{d.Format, {}, {}};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))) return false;
    const UINT needed =
        srv ? (D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)
            : (depth ? D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL
                     : (uav ? D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW : D3D12_FORMAT_SUPPORT1_RENDER_TARGET));
    if (!(support.Support1 & needed)) return false;
    n.Format = d.Format;
    const bool cube = (misc & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0;
    const UINT base =
        one ? D3D11_SRV_DIMENSION_TEXTURE1D : (ms ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D);
    // DSV dimensions omit BUFFER. The remaining image dimensions share the SRV ordering.
    const UINT shift = depth ? 1u : 0u;
    UINT shape = UINT(d.ViewDimension) + shift;
    if (defaults)
    {
        shape = volume ? UINT(D3D11_SRV_DIMENSION_TEXTURE3D) : base + UINT(layers > 1);
        if constexpr (srv)
            if (cube) shape = layers == 6 ? D3D11_SRV_DIMENSION_TEXTURECUBE : D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
        d.ViewDimension = static_cast<decltype(d.ViewDimension)>(shape - shift);
    }
    n.ViewDimension = static_cast<decltype(n.ViewDimension)>(d.ViewDimension);
    if constexpr (depth)
    {
        D3D12_FEATURE_DATA_FORMAT_INFO info{resource.Format, 0};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info)))) return false;
        range.planes = info.PlaneCount;
        if (d.Flags & ~(range.planes == 2 ? 3u : 1u)) return false;
        range.readOnly = d.Flags;
        n.Flags = static_cast<D3D12_DSV_FLAGS>(d.Flags);
    }
    if constexpr (srv)
    {
        n.Shader4ComponentMapping = image.ComponentMapping();
        if (d.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT || d.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT)
            range.plane = 1;
    }

    auto mips = [&](auto& from, auto& to)
    {
        if constexpr (std::is_same_v<D, Srv>)
        {
            if (defaults) from.MipLevels = levels;
            if (!Span(from.MostDetailedMip, from.MipLevels, levels)) return false;
            range.mip = to.MostDetailedMip = from.MostDetailedMip;
            range.levels = to.MipLevels = from.MipLevels;
        }
        else
            range.mip = to.MipSlice = from.MipSlice;
        return range.mip < levels;
    };
    auto slices = [&](auto& from, auto& to)
    {
        if (defaults) from.ArraySize = layers;
        if (!Span(from.FirstArraySlice, from.ArraySize, layers)) return false;
        range.slice = to.FirstArraySlice = from.FirstArraySlice;
        range.slices = to.ArraySize = from.ArraySize;
        return true;
    };
    if constexpr (!depth)
    {
        if (volume)
        {
            if (shape != D3D11_SRV_DIMENSION_TEXTURE3D || !mips(d.Texture3D, n.Texture3D)) return false;
            if constexpr (!srv)
            {
                // All W slices of a mip share a single transition.
                const UINT z = (std::max)(1u, UINT(resource.DepthOrArraySize) >> range.mip);
                if (defaults) d.Texture3D.WSize = z;
                if (!Span(d.Texture3D.FirstWSlice, d.Texture3D.WSize, z)) return false;
                n.Texture3D.FirstWSlice = d.Texture3D.FirstWSlice;
                n.Texture3D.WSize = d.Texture3D.WSize;
            }
            return true;
        }
    }
    if constexpr (srv)
    {
        if (shape == D3D11_SRV_DIMENSION_TEXTURECUBE)
        {
            range.slices = 6;
            return cube && layers >= 6 && mips(d.TextureCube, n.TextureCube);
        }
        if (shape == D3D11_SRV_DIMENSION_TEXTURECUBEARRAY)
        {
            auto& from = d.TextureCubeArray;
            auto& to = n.TextureCubeArray;
            if (defaults) from.NumCubes = layers / 6;
            if (!cube || from.First2DArrayFace % 6 || !Span(from.First2DArrayFace / 6, from.NumCubes, layers / 6))
                return false;
            range.slice = to.First2DArrayFace = from.First2DArrayFace;
            to.NumCubes = from.NumCubes;
            range.slices = from.NumCubes * 6;
            return mips(from, to);
        }
    }
    const bool array = shape == base + 1;
    if (!array && (shape != base || layers != 1)) return false;
    if (one)
        return array ? mips(d.Texture1DArray, n.Texture1DArray) && slices(d.Texture1DArray, n.Texture1DArray)
                     : mips(d.Texture1D, n.Texture1D);
    if constexpr (!uav)
        if (ms) return !array || slices(d.Texture2DMSArray, n.Texture2DMSArray);
    if constexpr (!depth)
    {
        if (array)
            n.Texture2DArray.PlaneSlice = range.plane;
        else
            n.Texture2D.PlaneSlice = range.plane;
    }
    return array ? mips(d.Texture2DArray, n.Texture2DArray) && slices(d.Texture2DArray, n.Texture2DArray)
                 : mips(d.Texture2D, n.Texture2D);
}

bool Address(D3D11_TEXTURE_ADDRESS_MODE mode)
{
    return mode >= D3D11_TEXTURE_ADDRESS_WRAP && mode <= D3D11_TEXTURE_ADDRESS_MIRROR_ONCE;
}
}

Views::Views(Recorder& owner) : recorder(owner), pool(std::make_shared<detail::DescriptorPool>()) {}

template<class T, class D> HRESULT Views::Create(Resource* target, const D* desc, T** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!target || !target->Native() || !recorder.Device()) return E_INVALIDARG;
    ComPtr<ID3D12Device> device;
    HRESULT hr = target->Native()->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(hr)) return hr;
    if (device.Get() != recorder.Device()) return E_INVALIDARG;
    ComPtr<T> view;
    view.Attach(new (std::nothrow) T);
    if (!view) return E_OUTOFMEMORY;
    view->resource = target;
    view->pool = pool;
    if (desc) view->desc = *desc;
    if (target->Native()->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        D3D11_BUFFER_DESC info{};
        static_cast<Buffer*>(target)->GetDesc(&info);
        view->dynamicBuffer = info.Usage == D3D11_USAGE_DYNAMIC;
        if constexpr (std::is_same_v<D, Dsv> || std::is_same_v<D, Rtv>)
            return E_INVALIDARG;
        else if (!BufferView(info, view->desc, view->converted, !desc))
            return E_INVALIDARG;
    }
    else if (!ImageView(device.Get(), *static_cast<Image*>(target), view->desc, view->converted, view->range, !desc))
        return E_INVALIDARG;
    else
    {
        const auto image = target->Native()->GetDesc();
        const UINT layers = image.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : image.DepthOrArraySize;
        auto& range = view->range;
        if (!range.readOnly && range.levels == image.MipLevels && range.slices == layers)
        {
            D3D12_FEATURE_DATA_FORMAT_INFO info{image.Format, 0};
            hr = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info));
            if (FAILED(hr)) return hr;
            range.whole = range.planes == info.PlaneCount;
        }
    }
    hr = view->Refresh(device.Get());
    if (SUCCEEDED(hr)) *out = view.Detach();
    return hr;
}

// facade: texture loading uses the same typed shader view call across backends.
HRESULT Views::CreateShaderResourceView(Resource* target, const D3D11_SHADER_RESOURCE_VIEW_DESC* desc,
                                        ShaderResourceView** out)
{
    return Create(target, desc, out);
}

void ShaderResourceView::Write(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE dst) const
{
    device->CreateShaderResourceView(Target()->Native(), &converted, dst);
}

// facade: render target setup uses the same typed device call across backends.
HRESULT Views::CreateRenderTargetView(Resource* target, const D3D11_RENDER_TARGET_VIEW_DESC* desc,
                                      RenderTargetView** out)
{
    return Create(target, desc, out);
}

void RenderTargetView::Write(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE dst) const
{
    device->CreateRenderTargetView(Target()->Native(), &converted, dst);
}

// facade: depth setup uses the same typed device call across backends.
HRESULT Views::CreateDepthStencilView(Resource* target, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc,
                                      DepthStencilView** out)
{
    return Create(target, desc, out);
}

void DepthStencilView::Write(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE dst) const
{
    device->CreateDepthStencilView(Target()->Native(), &converted, dst);
}

// facade: compute target setup uses the same typed device call across backends.
HRESULT Views::CreateUnorderedAccessView(Resource* target, const D3D11_UNORDERED_ACCESS_VIEW_DESC* desc,
                                         UnorderedAccessView** out)
{
    return Create(target, desc, out);
}

void UnorderedAccessView::Write(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE dst) const
{
    device->CreateUnorderedAccessView(Target()->Native(), nullptr, &converted, dst);
}

HRESULT Views::CreateSamplerState(const D3D11_SAMPLER_DESC* desc, SamplerState** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!recorder.Device() || !desc || !Address(desc->AddressU) || !Address(desc->AddressV) ||
        !Address(desc->AddressW) || !(desc->MinLOD <= desc->MaxLOD) ||
        !(desc->MipLODBias >= D3D12_MIP_LOD_BIAS_MIN && desc->MipLODBias <= D3D12_MIP_LOD_BIAS_MAX))
        return E_INVALIDARG;
    const UINT filter = UINT(desc->Filter);
    const bool anisotropic = (filter & 0x40) != 0;
    if ((filter & ~0x1d5u) || (anisotropic && ((filter & 0x15) != 0x15 || !desc->MaxAnisotropy ||
                                               desc->MaxAnisotropy > D3D12_MAX_MAXANISOTROPY)))
        return E_INVALIDARG;
    if ((filter & 0x180) == 0x80 &&
        (desc->ComparisonFunc < D3D11_COMPARISON_NEVER || desc->ComparisonFunc > D3D11_COMPARISON_ALWAYS))
        return E_INVALIDARG;
    ComPtr<SamplerState> state;
    state.Attach(new (std::nothrow) SamplerState);
    if (!state) return E_OUTOFMEMORY;
    state->pool = pool;
    state->desc = *desc;
    HRESULT hr = state->Refresh(recorder.Device());
    if (SUCCEEDED(hr)) *out = state.Detach();
    return hr;
}

void SamplerState::Write(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE dst) const
{
    D3D12_SAMPLER_DESC n{};
    n.Filter = static_cast<D3D12_FILTER>(desc.Filter);
    n.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(desc.AddressU);
    n.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(desc.AddressV);
    n.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(desc.AddressW);
    n.MipLODBias = desc.MipLODBias;
    n.MaxAnisotropy = (UINT(desc.Filter) & 0x40) ? desc.MaxAnisotropy : 1;
    n.ComparisonFunc = (UINT(desc.Filter) & 0x180) == 0x80 ? static_cast<D3D12_COMPARISON_FUNC>(desc.ComparisonFunc)
                                                           : D3D12_COMPARISON_FUNC_NEVER;
    std::copy_n(desc.BorderColor, 4, n.BorderColor);
    n.MinLOD = desc.MinLOD;
    n.MaxLOD = desc.MaxLOD;
    device->CreateSampler(&n, dst);
}
}
