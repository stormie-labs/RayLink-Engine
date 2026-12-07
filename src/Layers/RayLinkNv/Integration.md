# NVIDIA integration contract

Inputs checked 2026-12-07. Use only the independent R4 base, the shared temporal
contract, Windows SDK 10.0.26100.0 and the [official Streamline release](https://github.com/NVIDIA-RTX/Streamline/releases/tag/v2.14.16)
pinned in sdk.json. The archive supplies the core, manual hooking, DLSS, DLSS-G
and Reflex programming guides and public API declarations. No samples imported.

DX11 has no Streamline code or loads. DX12 checks the selected adapter and the
private signed runtime before initialization. One motion/depth producer serves
one temporal provider. A single swap chain belongs to one generation provider.
Unsupported features stay inactive. Effective settings come from runtime checks.
Verify default-off, absent files, tampering, mixed settings, camera cuts, HUD,
resize, proxy teardown and measured generated presentations before release.

## Builds and distribution

The default DX12 build omits this provider entirely. Add both MSBuild properties
`RayLinkDX12=true` and `RayLinkNvidia=true` to the DX11-AVX solution configuration.
This produces `AnomalyDX12NVAVX.exe`, a separate static library and intermediates.
The build verifies the official archive digest, each runtime file hash and each
production DLL's Authenticode signer. Only the verified manifest files are
staged in `bin_dbg/RayLinkNv`. Private SDK files are ignored. Keep this directory
beside the enabled executable and exclude it from the default package.

The runtime checks the selected NVIDIA adapter, pinned DLL bytes and absence
of unexpected DLLs before loading the interposer by absolute path. Manual DXGI
integration leaves the R4 device native. The project UUID identifies this
integration as a custom engine. It is not a vendor-issued application ID.
No OTA plugin loading, direct Reflex SDK, Vulkan, Nsight or development DLL is
requested. The provider consumes unjittered matrices, normalized current-to-
previous motion, depth and a separate HUD-less display image. A multiplier
counts the real frame. Active generation requires reported extra presentations.
The shared temporal path currently excludes HDR10 and MSAA. AMD frame generation
owns its own swap chain, so that choice also disables Streamline Reflex.

Review the exact staged notices before release. The [Streamline framework license](https://github.com/NVIDIA-RTX/Streamline/blob/v2.14.16/license.txt)
covers its source with an Nsight exception. The proprietary DLSS binaries carry
the [NVIDIA RTX terms](https://github.com/NVIDIA/DLSS/blob/main/LICENSE.txt).
The archive also contains the [Reflex notice](https://github.com/NVIDIA-RTX/Streamline/blob/v2.14.16/external/reflex-sdk-vk/reflex.license.txt).
Keep the staged notices and protective distribution terms. The RTX supplement
requires attribution on the splash, any About screen and game credits. Submit
samples of proposed mark uses at least two weeks in advance and obtain written
approval before use. Silence does not grant approval. Notify NVIDIA before
commercial release under section 4. This implementation provides review copy
only. No approval or notification is represented here.

Test on an RTX machine before release. Verify capabilities on unsupported and
supported drivers, DLAA and each scale, moving objects, transparent effects,
HUD composition, skipped views, resets, Reflex latency markers, GPU scheduling,
per-present generated counts and transitions between gameplay and menus. Check
the NVIDIA variant missing its private folder still renders without acceleration.
