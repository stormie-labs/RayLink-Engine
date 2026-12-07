# Independent DX12 migration

Contract recorded before implementation, 2026-12-07. The DX11-AVX solution
configuration stays the default. Adding /p:RayLinkDX12=true builds an isolated
R4 library and executable. R4 retains its scene and UI draws through Microsoft's
D3D11On12 driver. The application owns a D3D12 direct queue, stable wrapped color
target, rotating DXGI images and explicit transfers. This stage is hybrid.

Acceptance includes a standalone Microsoft WARP test of submitted pixels,
query completion, resize, teardown and recreation. Hardware testing must cover
fullscreen, focus changes, HDR, VRR, GAMMA, HUD, shadows, texture stability,
performance, optional FidelityFX and both mixed-API multiplayer directions.

Inputs used for the device layer

- Clean engine c19b333c76753f45cf3e5f3e9a76a392a0cae02c and the independent requirements.
- Windows SDK 10.0.26100.0 under the Microsoft Windows SDK license. Headers
  and import libraries are used in place. No SDK implementation is vendored.
- Microsoft Learn [D3D11On12](https://learn.microsoft.com/en-us/windows/win32/direct3d12/direct3d-11-on-12),
  [device creation](https://learn.microsoft.com/en-us/windows/win32/api/d3d11on12/nf-d3d11on12-d3d11on12createdevice),
  [wrapping resources](https://learn.microsoft.com/en-us/windows/win32/api/d3d11on12/nf-d3d11on12-id3d11on12device-createwrappedresource),
  [swap chains](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgifactory2-createswapchainforhwnd)
  and [allocator reuse](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandallocator-reset),
  consulted 2026-12-07. No examples were imported.

## Verification

From the paired cooperative repository, run `python tests/tools/run_dx12_device.py`
and optionally add `--hardware` to test the primary GPU after WARP. It exercises
the device layer without loading game content or vendor middleware. It checks
both rotating images by GPU readback, an occlusion query, odd-width screenshot
rows, focus-style resize, dimension changes and recreation. The hardware timing
measures a hidden 1080p clear, transfer and Present with a final queue drain.
It cannot predict gameplay frame times. The launcher probe checks every hardware
adapter driving an attached desktop display before game initialization. The
launcher does not read the profile monitor, so one unsupported display adapter
can conservatively select DX11. Startup uses the profile monitor directly.
A changed topology or a failed device startup logs the reason and exits 54034. Normal HDR screenshots retain R4's existing
restriction. Asynchronous captures convert PQ Rec.2020 to tightly packed sRGB
using the game's white point and clip out-of-gamut values.

## Next native R4 work

1. Capture baseline frame times and pass counts for the same scene, camera,
   settings and shader pack on both executables. Separate CPU recording time,
   GPU timestamps and presentation pacing. Include shader compilation stalls.
2. Retain the common scene traversal. Collect compiled R4 shader bytecode,
   reflected bindings, vertex layouts and immutable render state at creation.
   Cache native pipeline objects by those inputs, target formats, sample count,
   topology and root signature. Invalidate on shader or device replacement.
3. Track resource states per subresource. Allocate shader-visible descriptors,
   constants and upload ranges per in-flight frame. Retire allocations and
   replaced textures only after their submitting queue fence completes.
4. Port a complete opaque geometry pass with its depth target and material
   variants. Choose a compatible path for the whole pass before recording.
   Unsupported mod bindings stay on the existing bridge until supported.
   Transfer ownership at pass boundaries and avoid per-draw queue flushes.
5. Compare depth, G-buffer channels, shadows, texture streaming, HUD and GAMMA
   images. Extend to lighting, transparencies and UI after correctness and
   frame-time comparisons pass. Remove the bridge only after the remaining
   query, screenshot and middleware paths have equivalent native coverage.

Additional Microsoft references consulted on 2026-12-07 include
[resource checkout](https://learn.microsoft.com/en-us/windows/win32/api/d3d11on12/nf-d3d11on12-id3d11on12device2-unwrapunderlyingresource),
[resource return](https://learn.microsoft.com/en-us/windows/win32/api/d3d11on12/nf-d3d11on12-id3d11on12device2-returnunderlyingresource)
and [HDR color handling](https://learn.microsoft.com/en-us/windows/win32/direct3darticles/high-dynamic-range).

DX12 leaves ReShade on its standard Present path. Effects can process the HUD.
The manual pre-HUD addon caches a previous swap image and command list, so
startup, device resets and focus changes keep that addon disabled on DX12.
DX11 retains the manual path. Check the actual GAMMA preset, depth access and
frame-generation ordering in a live game before claiming visual compatibility.
