# Native DX12 renderer

The default solution builds the DX11 client. The build property
`RayLinkDX12=true` selects a separate R4 library and executable with private
intermediates. The graphics choice belongs to each local client. Network
messages and saved worlds are independent of that choice.

## Frame ownership

R4 shares material descriptions and shader bytecode between builds.
`xrRenderDX10/RenderTypes.h` selects the runtime handles at compile time.
The DX12 executable uses a direct queue for scene draws, dispatches, temporal
effects, the HUD and presentation. Some CPU descriptions retain Windows SDK
D3D11 type names. They carry data across the R4 boundary.

- `Scene/Recorder` owns frame recording. Model workers submit initial data
  through separate upload lists on the same queue before publishing resources.
  Texture workers can stage files independently. The decoder checks the payload
  because some mod textures with a DDS extension contain PNG data.
- `Native/Frames` retains referenced objects through the submission fence.
  A discarded list rolls back tracked texture states. Reusing a frame slot
  requires completion of its previous submission.
- `Native/Layout` reflects shader registers. `Scene/Material` selects the
  graphics or compute pipeline. Sparse color outputs keep their shader indices.
  Descriptor exhaustion rotates the heap pair on the same list so a visibility
  query can finish. Constant uploads remain immutable for earlier draws.
- All scene contexts on one recorder share the emitted graphics state. Wrap
  raw graphics commands in `Recorder::ExternalGraphics` so nested callbacks
  restore their state too. Scene keeps bounded constant views in a separate
  table and checks each upload address and size. Reusing an image table still
  checks its backing allocations and transitions the views. A new heap
  generation invalidates every cached table handle.
- A mod can supply a sibling `.ps.dx12` rule for a pixel shader with an unused
  four-component input that receives three components. Line one is the lowercase
  SHA-256 of the original source with CRLF normalized to LF. Line two gives the
  exact declaration through its semicolon. Only a unique unused field in the
  matching source is narrowed in memory. Its compiled variants use a separate
  cache. Recheck both shader stages when updating the mod.
- The composed color surface has a stable identity for sampling and captures.
  Presentation copies it to the current swap image. Resize drains outstanding
  work. A focus transition can preserve the scene views.
- ReShade runs at Present and can affect the HUD. The manual pre-HUD addon
  caches an earlier swap image and command list and stays disabled on DX12.
  Normal HDR screenshots retain R4's restriction. Asynchronous captures convert
  PQ Rec.2020 to sRGB with the configured white point.

## Sun shadows

Each cascade tracks the fractional shadow grid at the camera as the sun
turns. Moving the camera under a fixed sun leaves the world grid unchanged.
The secondary view keeps its own history. This preserves actual sun and
wind movement.

The disposable static queue for opaque sun depth can draw up to 16 copies
of a tree mesh together. An eligible run has identical state, shader stages,
constant bindings and textures. Only depth is writable. The normal transform
serves instance zero. Extra transforms occupy three reflected rows each.
Included wind functions read the same instance transform as the vertex
position. Read-only stencil tests are compatible with grouping.
Different geometry, per-tree lighting, LOD constants, translucent passes
and unsupported shaders keep individual draws. The scene and its object
visibility stay unchanged. `r4_frame_times` reports eligible instances and
draws for the last output, including eligible singles.

The mod opts in with a sibling `.vs.dx12` file. Its first line identifies
the LF-normalized vertex source by SHA-256. For a wrapper the second line
names the sibling vertex file included at the end. At most two wrappers
can precede a base shader. Each source needs its own matching rule. The
adapter keeps the wrapper defines, selects the matrix by instance ID and
uses a separate shader cache. Missing or changed inputs follow the usual
shader lookup, which may use packaged bytecode. Recheck the rules after
changing a shader pack.

Only the far opaque cascade may reuse its depth and matching light transform
on the next frame. Near and middle shadows and lighting still update every
frame. A moving far caster can lag by one frame, at most 50 ms. Rapid motion,
changed projection, translucent shadows and secondary views prevent reuse.
An unused copy expires after 120 rendered frame numbers. Level changes flag
a reset for the render thread. Check saved, reused and failed copies through
`r4_frame_times` and inspect both sides of the middle boundary during motion.

## Controls and diagnostics

`r__framelimit` sets the normal cap. `r__background_framelimit` defaults to
60 when the window loses focus, including with `g_always_active`. Zero disables
the additional cap. A lower normal cap wins. The dedicated server keeps its
own tick budget. Record actual focus and both settings when comparing runs.

`r4_frame_probe` records 3600 engine iterations, allows eight more iterations
for pending samples and writes `frame_probe_*.csv` in the log directory.
Run `python tests/tools/dx12_trace_summary.py trace.csv new_summary.csv` in
the package checkout to compare 20 typical and 20 longest iterations. Worker
intervals overlap the main thread. The last observed worker at join can help
locate a delay, but scheduling and dependencies need separate verification.
A zero fence indicates an unmatched GPU result. `marked_gpu_us` sums entire
command lists containing markers, including unmarked commands on those lists.
It excludes other lists and idle gaps between lists. Wait deltas span successive
successful Presents. Use separate runs without the probe to compare FPS.

For isolated comparisons, set `RAYLINK_DX12_NO_DRAW_REUSE=1` in the game
process to disable reuse of unchanged draw state. Set
`RAYLINK_DX12_NO_SRV_REUSE=1` to repeat full resource state checks on
shader resource table hits, or `RAYLINK_DX12_NO_CRC_FAST=1` to restore full
shader include line scanning in shared preprocessing. Restart between variants.

`r4_frame_times` prints the most recent CPU waits, submit and Present times,
and completed GPU samples. Console and network callers read the same snapshot
published after a successful Present. Resize clears it. Dedicated servers have
no presentation timings. Samples can refer to different submissions.
The next Present arms pass timestamps for 600 subsequent outputs. Run the command
again during that window to read the last completed output and extend the
window. A missing or interrupted pass reports -1. Timings cover the marked
regions only. The five combine intervals partition that pass. They cover initial
lighting and ambient occlusion, reflections and forward drawing, atmospheric
effects including the first bloom pass, blur and secondary bloom, then final
composition. The detail line breaks out AO and indirect light inside lighting,
water inside reflections, and AA and postprocessing inside final composition.
The contact line measures sun and local contact shadows separately. Count
each interval only once when calculating totals.
Use a sustained capture to assess frame pacing.

For desktop contention, run the paired repository's
`tests/tools/dx12_background.cpp` probe once idle and once during the same
camera sequence. Match its UTC rows to the measured interval. Count missed
60 Hz deadlines and inspect CPU wake and GPU completion separately. The
probe copies 256 KiB on a second queue by default. Pass `1080p` after the
sample duration to copy 8,294,400 bytes per tick. Video decoding, browser
composition and input latency require their own checks.

`-dxgi_dbg` requests device removal diagnostics and the validation layer.
If the optional layer is unavailable the log says so and removal diagnostics
remain requested. Use an ordinary launch for performance measurements.
The launcher probe checks attached desktop adapters before profile selection.
Runtime startup uses the profile monitor and reports failure with exit 54034.
If display discovery reports 0x887A0002, check that the Windows session has
an attached hardware display. A disconnected session can still run offscreen
device tests. Recheck the launcher probe in the active session before timing.

## Verification from the paired cooperative repository

- `python tests/tools/run_dx12_device.py --hardware` exercises WARP and the
  primary GPU. It reads rotating swap images, checks queries and screenshot
  rows, resizes and recreates the device. Its hidden clear timing is a smoke test.
- `python tests/tools/run_native_renderer.py --hardware --integration` covers
  resource lifetime, copies, shader bindings, draws, queries, heap rollover,
  overlays and the pinned temporal provider. Omit both flags for standalone
  software tests. The integration cases require the pinned SDK.
- `python tests/tools/test_native_shadow_history.py --hardware` checks depth
  restoration, discarded lists, reuse limits and expiry on WARP and hardware.
- `tests/tools/dx12_background.cpp` measures scheduling delays in a separate
  process with a small 60 Hz queue workload. Compare idle and gameplay windows
  on the same adapter. Desktop video and input need their own checks.
- In game, compare the same scene, camera, weather, resolution, mod profile
  and settings. Report actual frame times separately from generated presents.
  Inspect depth, shadows during motion, textures, HUD and captures. Exercise
  fullscreen, focus changes, HDR, VRR and both mixed-renderer multiplayer roles.

The device layer uses the installed Windows SDK headers and import libraries.
The independent implementation started from engine
`c19b333c76753f45cf3e5f3e9a76a392a0cae02c`.
