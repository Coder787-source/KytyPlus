# KytyPlus v7.2 ? U59 experimental build

This release is based on Jetsku's public U59 int22 renderer (dd9f9901),
with KytyPlus changes. The existing v7.1/main lineage remains available.
This is a separate experimental compatibility build, not a claim that
all earlier KytyPlus features or macOS patches have been ported.

## Changes
- AMD dense BDA page table workaround for Astro Bot PPSA21564/PPSA21567.
  Tested locally in Sky Garden on Radeon 780M; retains about 512 MiB.
- Optional FSR 3.1.3 optical-flow frame generation on AMD Vulkan via F9.
  Uses synthetic depth and zero motion vectors, not verified guest temporal
  inputs. Disabled by default; no 30-native/60-generated FPS claim.
- Low-cadence frame generation guards, memory-budget limit, and combined
  presentation submission. Sustained FPS gains were not established.
- Opt-in selected-module SPIR-V simplification (KYTY_SPIRV_TRY=r@hashes).
- Opt-in local hybrid LDS experiment: 16 KiB workgroup memory plus original
  device-memory spill, exact module matching, two compute shaders. The
  original backing allocation remains. No significant FPS jump observed.

## SDK support
FidelityFX SDK 1.1.3 API headers are included under MIT, with one portability
change to the export declaration. Windows x64 retrieves the pinned signed
AMD Vulkan DLL and verifies its SHA-256 during configuration. Linux and
macOS compile the API and can be configured with a matching native provider
using KYTY_FSR31_RUNTIME_LIBRARY or an absolute KYTY_FSR31_LIBRARY path.
No official native Linux/macOS provider is bundled, and native frame
generation on these platforms is unverified. The AMD-only runtime gate
remains; Apple Silicon is not enabled for frame generation. Native
presentation remains available without a provider.

## Local hybrid LDS (advanced, optional)
No copyrighted game shaders, saves, firmware, or pipeline caches are
distributed. Close the emulator and generate the modules from your own
uncompressed translated cache using Python and the Vulkan SDK tools:

    python tools/kytyplus-performance/prepare-hybrid-lds.py /path/to/PPSA21567.programs.bin /path/to/VulkanSDK/bin /path/to/empty/HybridLds

Set KYTY_HYBRID_LDS_DIR to the resulting directory (or add it to the local
title preset). Only exact original SPIR-V permutations match; unsupported
forms fail closed. Validate the report hashes before enabling the experiment.
Do not distribute these locally derived modules. Keep the normal renderer
for other games and untested hardware.

## Testing and limitations
Windows 780M local tests reached gameplay; no consistent native FPS increase.
Linux/macOS builds and runtime correctness require platform-specific testing.
No promise of compatibility parity with v7.1. The release workflow packages
only successful platform builds. Report regressions using the project issue tracker.

## Attribution
Kyty, KytyPS5, Jetsku's U59 work, the original KytyPlus contributors and
testers, and AMD GPUOpen/FidelityFX. See the README, original upstream
history, and the KytyPlus main branch's license and credits.
