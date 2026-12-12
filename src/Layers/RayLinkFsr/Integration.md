# FidelityFX on the DX12 renderer

Contract, December 7, 2026. R4 records D3D12 draws directly into the temporal color and depth images. A separate command list runs the provider on the same direct queue, so a failed dispatch can discard its commands and preserve the scene for spatial scaling. R4 renders the world at the resolution selected by AMD. Display dimensions stay stable for UI and other engine threads. A render-only size override covers allocation and scene passes. Camera jitter is in render pixels. Depth and unjittered current-to-previous motion feed both effects. A camera cut, skipped scene or reset invalidates history. The resolved scene goes to the display before normal HUD drawing and supplies AMD's HUD-less color. Menus skip temporal processing. An unavailable SDK, unsupported format or unsupported MSAA configuration keeps native rendering. A failed dispatch must still display the scene.

Both R4 modules register the saved settings. Only the DX12 build imports RayLinkFsr.props. Upscaling and generation default off. Mode, quality and generation take effect on restart. Sharpness is live. The renderer owns the queue and swap chain reference. It calls BeforeResize after draining, releases the chain before Shutdown and calls BeforePresent once per presentation.

Inputs are the isolated c19b333c7 engine, the owner's independent requirements, and AMD's official [FidelityFX SDK 1.1.4](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/c6efa6bf7f2027b3ec94f28578bb5965eabb9e55). Consulted its public C headers, DX12 swap chain provider and fsrapi sample for API semantics. Acquisition records exact files and hashes. The signed combined runtime avoids a custom shader compiler toolchain. Ship the two MIT notices alongside it.

Acceptance includes an offline integrity check, CPU temporal math checks, R4 integration checks, and GPU validation of resize, menus, camera cuts, HUD, scopes, mode switching and missing DLL fallback. GPU validation needs the integrated renderer.

## Build and distribution

Run these commands in this directory. The build verifies the ignored local SDK cache and never downloads dependencies automatically.

```powershell
# Provision from AMD once on a connected machine.
.\Acquire.ps1 -Fetch
# Alternatively copy the eight pinned inputs from a matching SDK tree or another verified cache.
.\Acquire.ps1 -Source X:\offline\FidelityFX-SDK
# Verify offline. Unexpected files, linked paths and changed hashes fail closed.
.\Acquire.ps1
```

The DX12 target stages `amd_fidelityfx_dx12.dll`, `FidelityFX-AMD-LICENSE.txt` and `FidelityFX-Microsoft-LICENSE.txt` together in the executable directory. Distribute all three. The original DLL signature validated as Advanced Micro Devices during acquisition. Runtime loading uses the renderer module directory and system dependencies. The build verifies SHA-256. The program does not rehash installed files.

## Coverage and limits

The standalone Windows smoke in `tests/tools/test_independent_fsr_native.cpp` creates a D3D12 direct queue and a native scene context. It checks camera cuts, all five modes, jitter, pixel readback and suspension. Its `fg` mode submits to a hidden swap chain and counts successful generated frame dispatches with and without upscaling. Use `missing` in a separate folder without the DLL to check fallback. With the DLL present, `warp` verifies that the software adapter falls back before dispatch. A dispatch count cannot establish visual quality or displayed FPS.

Camera motion comes from depth and successive unjittered matrices. A second draw of opaque hardware-skinned meshes supplies per-pixel character and first-person motion from current and previous bone poses. The layout follows the isolated engine's `xrRender/FSkinned.cpp`. The pass captures stream allocations, viewport and pose constants during each geometry draw. It replays those draws in an isolated scene context after the depth buffer is complete, so occluded fragments keep camera motion. New, occluded and unsupported meshes retain camera motion or zero in the first-person depth slice. The primary history survives auxiliary scope renders and resets when entering or leaving a scope. The extra draw has a cost. Test its GPU and CPU recording time with `tests/tools/test_independent_fsr_skin.cpp` and profile representative game scenes.

Software-skinned objects, independently moving unskinned meshes, shader-driven vegetation, transparency, shader-pack vertex displacement and postprocess distortion can still ghost. No shader-pack-specific motion encoding is assumed. The regular HUD renders at display size after resolution. Effects already composited into the scene remain temporal. The postprocessed menu and secondary views use spatial scaling. HDR10 and MSAA retain native rendering. Validate camera motion, scopes, HUD, menus, resize and frame pacing in the integrated game on each supported shader pack.

## Shared temporal inputs

The NVIDIA adapter receives the same camera, color, depth, motion and HUD-less output through `NativeFrame`. The render pass supplies unjittered view and projection matrices, jitter in render pixels and current-to-previous motion in UV units. Textures enter and leave the provider in `D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE`. The provider borrows these references for the submitted frame. The output is copied into a separate display surface before normal HUD drawing.

An enabled upscaler selects the provider. A mismatched generation request stays off. With upscaling off, a supported generation provider can run at display size. The shared pass loads AMD only for an AMD request. Streamline initialization, hardware checks, feature support and Reflex timing belong to the NVIDIA adapter. Read effective mode and capability commands to distinguish saved preferences from active features.

AMD generation uses the same direct queue for interpolation and the next scene write. The renderer checks queue identity and disables asynchronous interpolation explicitly. Queue order protects the HUD-less color even when scaling is off and the next scene writes directly into that surface. See [AMD resource lifetime](https://gpuopen.com/manuals/fsr_sdk/techniques/frame-interpolation-api/#resource-lifetime). Enabling a separate interpolation queue requires independent color storage and synchronization. Presentation drains are reserved for detachment and teardown.

## XeSS Super Resolution and Frame Generation

The DX12 build accepts `-p:RayLinkIntel=true` to enable XeSS and XeLL. Provision or verify the pinned
[Intel XeSS SDK 3.0.2](https://github.com/intel/xess/releases/tag/v3.0.2) with the same acquisition script.

```powershell
.\Acquire.ps1 -Intel -Fetch
.\Acquire.ps1 -Intel
```

The target places `libxess.dll`, `libxess_fg.dll`, `libxell.dll`, and `XeSS-INTEL-LICENSE.txt` beside the executable.
Distribute them together.
The adapter loads the adjacent DLL and uses the SDK's input resolution for the selected quality preset.
It converts the common current-to-previous UV motion into render pixels and uses low-resolution depth and
LDR color. It dispatches on the normal temporal queue, with the same cut, resize and fallback paths as the
other upscalers. Use `r4_upscaler xess` or the DX12 graphics menu. `r4_xess_available` reports that the
adapter and runtime are available, and `r4_upscaler_active` reports the effective provider.

Select `r4_framegen xess` with native resolution or XeSS upscaling. The proxy uses one interpolated frame per
rendered frame and composites the existing HUD from the presented frame and the scene color before HUD drawing.
The engine supplies the unjittered camera matrices, low-resolution depth and velocity, and display-resolution
scene color. It records the vendor's input copies on the temporal queue before Present, then restores the
input texture states. XeLL markers and frame inputs share one ID. Menu frames suspend generation and camera
cuts reset the interpolation history. `r4_xess_fg_available` reports support. The effective mode and generated
frame count come from the proxy's Present status.

## Presentation and overlay safety

The proxy borrows the HUD-less output and the callback context. The renderer drains pending presentations, detaches generation and waits for completion before releasing either. A failed wait, detach or context destruction blocks presentation and retains the remaining resources. Full teardown can retry. On a terminal failure the process keeps the callback storage alive until exit. The standalone lifetime test injects failures at each stage.

After color resolution, matching display and render sizes permit a whole depth/stencil copy. At reduced resolution a fullscreen pass writes nearest scene depth to the display and clears the scene-specific stencil bits. Menus start with far depth and zero stencil. The scaled path clears to these same defaults before drawing so a failed depth pass cannot expose the prior frame. The hardware smoke checks depth and stencil readback in both paths.
