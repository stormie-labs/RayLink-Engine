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

## Pipeline store and stage linkage

`Native/Pipelines` keeps every pipeline it creates in memory and, in game
builds, in `$app_data_root$\shaders_cache\dx12_pipelines.bin`. The file
belongs to one machine and never leaves it. At device creation a worker
below normal priority reads it and creates the stored pipelines again,
offering each driver cached blob. The frame finds an existing pipeline
without a lock. On a miss it checks the worker's inbox once and otherwise
creates the pipeline itself. It never waits for the worker. New pipelines
are queued and appended after warm-up. Root signatures from material layouts
are shared by serialized form so stored pipelines match the frame's roots.
A damaged record ends the readable prefix. A refused cached blob, a damaged
or foreign file starts the store over with this run's pipelines. A second
game on the machine that holds the file runs without writing. A warm-up cut
short by a lost device leaves the file as it was. Set
`RAYLINK_DX12_NO_PIPELINE_STORE=1` to compare a run without the store.

The file stays below 256 MB. An append past the limit writes the file again
from the pipelines this run created or claimed, so records nobody uses, such
as shaders of an earlier mod version, leave it. The worker keeps only hashes
of the stored blobs. A pipeline created ahead that no frame claims within
five minutes of the last claim is released, and a frame that needs it later
creates it as without the store. `warm_expired` and `store_compacted` in
the `[DX12-pso]` line count both.

D3D12 refuses a pixel shader whose input registers differ from the
previous stage's outputs. D3D11 drew such pairs. `Native/Linkage.h` creates
the pipeline with a signed copy of the pixel shader instead. A system value
such as `SV_Position` moves to the producer's register. An undeclared input
the producer lacks is removed. Another input takes the semantic of the single
compatible output on its register. Other mismatches keep the original
bytecode and the driver refuses it as before. The key keeps the original
bytecode. Each pair is reported once as `[DX12-link]`.

With `RAYLINK_DX12_SHADER_TIMINGS=1`, each `[DX12-pso]` line covers one
frame with creation work. `gap_ms` is the interval since the previous
Present. `graphics_max_ms`, `compute_max_ms` and `roots_max_ms` give the
longest single call. `heaps` counts descriptor heap pairs created after
exhaustion. `store_hits` counts first lookups served by the worker. The
`warm_*` and `store_*` fields describe the worker for this device.
Match spikes in a frame graph to lines with a large `gap_ms`.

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

`r4_frame_latency` (default 2, 0 to 3) is the number of frames the CPU may
queue ahead of the display. Every swap chain is created with the frame
latency waitable object: the plain chain, the Streamline proxy and the FSR
frame generation proxy, whose own object is duplicated. The engine waits on
it at the start of each frame, before input and game logic, once per Present
that entered the queue. A wait lasts at most 200 ms. Five timeouts in a row
pause the waits for 600 Presents, and a failed wait stops them until the
next swap chain. Zero creates the
chain without the object, so DXGI limits the queue inside Present as before.
The value applies when the game starts again (the swap chain is made once per run). `r4_frame_times` reports the waits,
timeouts and wait times, and the barrier calls of the latest output.

Each draw records the transitions of its targets, streams and views in one
`ResourceBarrier` call. Copies and resolves group their pair, and a texture
or view groups its subresources. A transition that undoes the previous one of
the same subresource in a group cancels it.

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

Add `--rank` to print the three largest median CPU intervals in 20 typical
iterations and the three largest median increases in the longest 1%. Nested
intervals count once. Unattributed time stays visible. A dominant episode
is a consecutive run of sampled iterations where one interval had the largest
positive increase. Ties have no unique leader. Overlap with a worker during
the join only establishes timing. Use the QPC ticks to inspect matching stacks
and GPU work before attributing a delay.

### Level changes

Set `RAYLINK_TRAVEL_TIMINGS=1` before starting each participating game.
Run `python tests/tools/travel_summary.py host.log client.log` in the package
checkout. Each file, process and local sequence has its own timeline. Use
the epoch and handshake to correlate participants. Never subtract their
clocks. Refused, cancelled and unfinished attempts stay in the report.
A missing request or incomplete input lock interval has no duration.

`host_arrived` and client `live` describe different local milestones.
The fade signal can precede a visible fade. Releasing the loading screen
can precede unlocking input. To measure time to usable play, also capture
the first visible response to input and the first full-quality frame.

Pass `--observations marks.csv` to attach reviewed capture evidence. The UTF-8
CSV header is `source,pid,seq,freq,request_qpc,event,qpc,evidence,position`.
Resolve both file paths relative to the CSV. Copy the process, sequence,
frequency and request tick from the local log. Use observation ticks aligned
to that same machine's QPC. Record the first visible scene as `scene`, first
visible reaction as `input`, first full-quality frame as `quality`, and an
optional independently confirmed network action as `ack`. Provide the
capture file and a frame or time reference for each. The reader checks the
file and timestamps. The reviewer determines what is visible. For successful
attempts with all three image marks, `usable_ms` measures from the request
to the later of the response and full quality. Other attempts stay listed.

For isolated comparisons, set `RAYLINK_DX12_NO_DRAW_REUSE=1` in the game
process to disable reuse of unchanged draw state. Set
`RAYLINK_DX12_NO_SRV_REUSE=1` to repeat full resource state checks on
shader resource table hits, or `RAYLINK_DX12_NO_CRC_FAST=1` to restore full
shader include line scanning in shared preprocessing. Restart between variants.

Set `RAYLINK_DX12_SHARED_TABLES=1` before startup to try sharing descriptor
tables across graphics materials with identical reflected registers. The
context compares each layout once and keeps its register descriptions until
context destruction. Each draw still checks buffer addresses, image leases
and resource states. Heap rotation and discard invalidate GPU handles.
This experiment defaults off because checking incompatible materials can
cost CPU time. With it enabled, `r4_frame_compare draw` includes table sharing
alongside the other draw optimizations.

### Comparing a renderer change in one session

Load a level, disable frame generation and any frame cap, choose a fixed view,
then run `r4_frame_compare noise` and close the console. Repeat with the
feature of interest. Keep the camera still for about 145 seconds per run. Use `r4_frame_compare stop` to cancel. Settings are never
saved by this command. Loading, opening the menu, moving out of the camera
tolerance, resizing, losing a real presentation or a long gap cancels the run.

Each pair compares the selected feature disabled (A) with the normal path (B).
Six pairs alternate AB and BA. Each window settles for two seconds and measures
ten seconds of intervals between successful real Presents. The log gives FPS,
the reciprocal of the mean slowest one percent (rounded up), nearest-rank
frame times (p50/p95/p99/p99.9), and counts over 16.7/25/33.3/50 ms.
Each window appears twice, with and without its settling period. Phase switches
are outside both windows. For steady FPS and 1% low the log gives the median and range of paired differences
and how many pairs improved. A positive difference favours B. A normal
window must exercise the feature. Run a separate frame probe for attribution.
Weather, AI and GPU clock changes can still affect the result. Comparing paths
in the same executable does not reproduce an older release.

| Argument | Work compared | Startup requirement |
| --- | --- | --- |
| `noise` | Keep both paths unchanged to estimate variation | Default |
| `draw` | Reuse unchanged draw state | Default |
| `images` | Preserve unchanged descriptors across image updates | Default |
| `constants` | Use root CBVs for eligible single-buffer graphics stages | `RAYLINK_DX12_DIRECT_CBV=1` |
| `trees` | Group adjacent static trees in the colour pass | `RAYLINK_DX12_CANOPY=1` and matching shader rules |
| `queue` | Sort a sealed dynamic pass during static draws | `RAYLINK_DX12_QUEUE_SORT=1` |

Both tree windows use the adapted vertex program. Compare against a separate
default run to include the shader cost. The direct constant path keeps a table
layout for short or missing buffers. Queue overlap uses the same sequential
sort for eligible passes and joins before consuming any dynamic packet.

### Additional experiments

`RAYLINK_DX12_STATIC_WORKERS` and `RAYLINK_DX12_SUN_WORKERS` accept one to
three extra workers for large visibility lists. Set `RAYLINK_DX12_STATIC_VERIFY=1`
to compare visits while consuming the serial result. Check total process CPU
and background responsiveness along with frame time.

`RAYLINK_DX12_EARLY_BUMP=1` allows reading preloaded material names while image
work continues. With `RAYLINK_DX12_SHADER_TIMINGS=1`, compare the complete
load and first playable frames. Nested stage times overlap. For file indexing,
`RAYLINK_FS_REUSE_PARENTS=1` reuses verified directory chains during startup.
`RAYLINK_FS_INDEX_STATS=1` reports index metadata including the game subset.
A metadata checksum alone cannot verify the contents of loose files.

### Timing reports

`r4_frame_times` prints the most recent CPU waits, submit and Present times,
and completed GPU samples. Scene fence totals count blocking waits and sum their
duration since the scene recorder was initialized. They report allocator reuse,
CPU readback, explicit synchronization and queue drains separately.
Console and network callers read the same snapshot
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
