#pragma once
#include <d3d12.h>
#include <memory>

namespace dx12::native
{
namespace detail { struct TextureStates; }

enum class Pass : UINT
{
    Opaque, Details, Sun, Lights, Combine, Lighting, Reflections, Atmosphere, Blur, Final,
    Ambient, Indirect, Water, Contact, LocalContact, Antialias, Post, Lens, Count
};
// The pass names the frame probe and the performance overlay write.
inline constexpr const char* pass_names[] = {"opaque", "details", "sun", "lights", "combine",
    "lighting", "reflections", "atmosphere", "blur", "final", "ambient", "indirect",
    "water", "contact", "local_contact", "aa", "post", "lens"};
static_assert(sizeof(pass_names) / sizeof(*pass_names) == UINT(Pass::Count));
struct PassTimings
{
    UINT64 submission{};
    double markedUs{}; // Sum of marked command lists, including their unmarked commands.
    static_assert(UINT(Pass::Count) <= 32, "Pass tracking uses a 32-bit mask");
    double us[UINT(Pass::Count)];
    PassTimings() { for (auto& value : us) value = -1; }
    double Us(Pass pass) const { return us[UINT(pass)]; }
};

enum class FenceWait { Allocator, Readback, Synchronize, Drain, Count };
struct FenceWaitSample
{
    UINT64 calls{};
    double milliseconds{};
};
struct FenceWaitTotals
{
    FenceWaitSample samples[static_cast<UINT>(FenceWait::Count)]{};
    const FenceWaitSample& For(FenceWait reason) const { return samples[static_cast<UINT>(reason)]; }
};

// Single recording thread. The caller owns transitions, presentation and resize.
class Frames final
{
public:
    Frames();
    ~Frames();
    Frames(const Frames&) = delete;
    Frames& operator=(const Frames&) = delete;
    HRESULT Initialize(ID3D12Device*, ID3D12CommandQueue*, UINT count);
    HRESULT Begin(UINT index);
    HRESULT Submit();
    HRESULT Discard();
    HRESULT WaitIdle();
    ID3D12GraphicsCommandList* List() const;
    HRESULT KeepAlive(IUnknown*);
    // Records a barrier on the open list. While a Batch is open, barriers wait and reach the list in one call when
    // the outermost Batch ends; a transition that undoes the previous one of the same subresource cancels it.
    // Record nothing that reads or writes a resource while a Batch is open.
    void Barrier(const D3D12_RESOURCE_BARRIER&);
    class Batch
    {
        Frames& frames;
    public:
        explicit Batch(Frames& owner) : frames(owner) { frames.OpenBarriers(); }
        ~Batch() { frames.CloseBarriers(); }
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;
    };
    // ResourceBarrier calls and the barriers in them since Initialize.
    struct BarrierCounts { UINT64 calls{}, barriers{}; };
    BarrierCounts Barriers() const;
    // CPU time blocked on a fence in the last Begin, WaitFor or WaitIdle.
    double LastWaitMs() const;
    double TotalWaitMs() const;
    FenceWaitTotals WaitTotals() const; // Same recording thread as Begin and WaitFor.
    // Latest completed list sampled by Begin or WaitIdle, excluding Present
    // and timestamp resolve. Zero until the first completed sample.
    double LastGpuMs() const;
    // Pairs must be in one list. Finish groups complete pairs from successive
    // lists into one output sample, published only when its final fence retires.
    void MarkPass(Pass, bool begin);
    // Optional observer runs on the recording thread when this final list retires.
    // The ticket is opaque. Discarded lists never notify the observer.
    using PassObserver = void (*)(UINT64, const PassTimings&) noexcept;
    void FinishPasses(UINT64 ticket = 0, PassObserver observer = nullptr);
    PassTimings LastPasses() const;
    // Fence values belong to this initialization only. Wait before reusing CPU uploads.
    UINT64 LastSubmission() const;
    UINT64 CompletedSubmission() const;
    HRESULT WaitFor(UINT64 value, FenceWait reason = FenceWait::Synchronize);
private:
    friend class Texture;
    void OpenBarriers();
    void CloseBarriers();
    HRESULT Track(const std::shared_ptr<detail::TextureStates>&, ID3D12Resource*);
    struct State;
    std::unique_ptr<State> state;
};
}
