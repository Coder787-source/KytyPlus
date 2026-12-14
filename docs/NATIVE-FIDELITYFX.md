# Bundled native FidelityFX providers

Windows keeps the original signed FSR 3.1.3 provider and its SDK 1.1.3 ABI. Linux x86-64
retrieves the pinned Soulbrandt ffx-2.4.0-1 FSR 3 Vulkan provider at configure time with
SHA-256 verification. macOS x86-64/Rosetta builds two driver-matched providers from the
same pinned MIT source and generated SPIR-V:

| Active renderer | Provider | Linked Vulkan implementation |
| --- | --- | --- |
| Direct MoltenVK | `libamd_fidelityfx_framegeneration_vk.dylib` | Bundled `libMoltenVK.dylib` |
| KosmicKrisp | `libamd_fidelityfx_framegeneration_kosmickrisp_vk.dylib` | Bundled `libvulkan.dylib`, using the renderer's selected ICD |

Both libraries are included beside the standalone emulator and in KytyPlus.app's Frameworks.
They use the same Vulkan device and command-buffer callback as the renderer. Neither creates
a second device or transfers images between drivers. Before any provider API query, KytyPlus
compares the provider's linked `vkGetInstanceProcAddr` identity with the renderer's dispatcher.
A mismatch or an older custom provider without that identity entry point is rejected.

## Can KosmicKrisp run frame generation?

The source-level answer is that its advertised Vulkan feature set provides a plausible FSR 3
compute path, not that frame generation has been demonstrated on every Mac.
Mesa identifies KosmicKrisp as an Apple Silicon Vulkan implementation over Metal 4 on macOS 26+.
Its driver source advertises compute subgroups of 32 lanes, subgroup arithmetic, ballots,
shuffles and quad operations, typed storage images, and FP16.

The pinned FSR 3 optical-flow/interpolation source provides FP32 and wave32 shader permutations.
The macOS provider explicitly selects that conservative path rather than treating every
advertised optional feature as enabled on the emulator's existing device. No FSR 4 or
hardware optical-flow accelerator is required by this selected FSR 3 implementation.

Primary references:
- [Mesa KosmicKrisp documentation](https://docs.mesa3d.org/drivers/kosmickrisp.html)
- [Mesa driver feature/property source](https://chromium.googlesource.com/external/gitlab.freedesktop.org/mesa/mesa/+/276eace58baa521a306b72a8b3fce06445a11fea/src/kosmickrisp/vulkan/kk_physical_device.c)
- [AMD frame interpolation documentation](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/frame-interpolation/)
- [Pinned AMD frame interpolation source](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX/framegeneration/fsr3/internal/ffx_frameinterpolation.cpp)
- [Pinned AMD optical-flow source](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX/framegeneration/fsr3/internal/ffx_opticalflow.cpp)

Driver versions can differ from these source snapshots. KytyPlus queries the actual device at
runtime: enabled storage-image features, compute subgroup operations and size, compute limits,
and the sampled/storage/atomic/color-attachment capabilities used by the selected effects.
Missing capabilities disable FG and log the reason. Pipeline creation errors propagate before
dispatch, and failed partial contexts release their effect, resource and scratch allocations; an unsupported driver is not treated as a successfully initialized provider.

## Using and reporting results

F9 requests experimental optical-flow frame generation. Apple and AMD devices remain eligible
on macOS; Windows/Linux retain their AMD-only policy. The existing cadence, memory-budget,
resource-allocation, and context checks still apply. Long native frames defer interpolation;
a provider or resource failure retains ordinary presentation. Normal mode requires stable native
frame intervals of at most 40 ms (about 25 FPS). Advanced testing may opt into
`KYTY_FSR3_FG_LOW_CADENCE=1` for intervals up to 120 ms; this remains an experiment, and
loading stalls still reset interpolation history.

Guest depth and motion inputs remain synthetic. The provider integration does not establish
native temporal-input correctness, visual quality, an FPS increase, or real M4 Pro success.
Include the selected driver/provider log, context result, macOS version, GPU, title ID, native
FPS and generated-frame rate when testing.

`KYTY_VULKAN_BACKEND=moltenvk` selects the older renderer path; Apple Silicon on macOS 26+
otherwise defaults to KosmicKrisp. Explicit SDL/ICD environment settings take precedence.
`KYTY_FSR31_LIBRARY` may override the provider path, but a custom Mac provider must expose
the matching Vulkan-dispatch identity and use the portable shader policy.

## Source and packaging

- Native provider source: https://github.com/JonathanDC64/Soulbrandt/tree/0e91ca1ef78f5a521455736b812b310f4cd65c5a/tools/ffx
- AMD source: https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX
- Linux binary/manifest: https://github.com/JonathanDC64/Soulbrandt/releases/tag/ffx-2.4.0-1

The macOS recipe pins both source revisions, retains the upstream shader-generation stamp,
and builds x86-64 libraries instead of reusing an incompatible ARM64 download. It validates
loader dependencies and exported functions before signing and packaging each provider.
`tools/prepare-native-fidelityfx.py` applies exact pinned-source patches for the conservative
capability policy, error propagation, and dispatch identity. No game assets are included.
SDK 2.4.0 names the source/API release; only its FSR 3 provider is built here.

Source builders may disable `KYTY_BUNDLE_FSR31` to avoid the Linux fetch or specify
`KYTY_FSR31_RUNTIME_LIBRARY` for a matching native provider. MIT notices accompany packages.
The earlier release tags remain unchanged.
