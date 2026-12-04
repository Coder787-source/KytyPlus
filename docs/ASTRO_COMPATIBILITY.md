# Astro compatibility engine

The Windows Astro Bot compatibility engine is built from the tested BryKytyPS5-based
KytyPlus source at [`51e9c4817675694b757a4e8bac4ec43a68fc6e95`](https://github.com/Coder787-source/KytyPlus/commit/51e9c4817675694b757a4e8bac4ec43a68fc6e95).
It retains the complete Bry emulation core from `a9e1ae5d9117a45ace7ebfcccd3e1f5444b6128a`,
with KytyPlus branding and optional conservative SPIR-V optimization. Thanks to
[BryanKAdams/BryKytyPS5](https://github.com/BryanKAdams/BryKytyPS5) and its upstream contributors.

## Build and use

In Actions, open **Astro compatibility engine (Windows)** and download the
`KytyPlus-Astro-Compatibility-Windows-x64` artifact after a successful build.
Extract it into a separate directory. Use your own game dump:

```powershell
.\kyty_emulator.exe --game "C:\Games\ASTRO BOT" --shader-optimization-type Performance --vulkan-validation false --shader-validation false --printf-direction Silent
```

Use `--shader-optimization-type None` to select the original shader path.
The optimization keeps bindings and specialization constants, retains stage interfaces,
validates modified SPIR-V, and falls back to the original module on rejection.
No fast math, precision reduction, skipped draws, or relaxed memory synchronization
are enabled by this patch. Faster FPS and pixel-equivalence are not yet measured.

For a reproducible local build, check out the source revision in a separate worktree,
initialize its submodules, and follow its CMake configuration:

```powershell
git worktree add --detach ../KytyPlus-Astro 51e9c4817675694b757a4e8bac4ec43a68fc6e95
git -C ../KytyPlus-Astro submodule update --init --recursive
```

The user confirmed that Astro Bot boots in this build on Windows. Astro's Playroom is
expected to benefit from shared core fixes but has not been tested. This standalone
engine uses base PS5 behavior; the main feature engine retains the existing launcher,
PS5 Pro, FSR 3.1, expanded HLE, and release/signing configuration. Those features have
not yet been ported into the tested compatibility engine. Do not overwrite the
existing installation or share its shader caches with the standalone engine.


## Experimental macOS x86_64 (Rosetta 2)

The macOS compatibility job builds the Bry-based engine at `8de138719ae83500e522a91481074b3e650253ac`.
Both engines now use a Darwin SSE4a fallback for EXTRQ and INSERTQ (immediate and
register forms). This addresses the instruction reported in issue #27, not all
possible Rosetta CPU instructions. The Windows artifact remains pinned to the
previously boot-tested revision. The macOS artifact is experimental; no Apple
Silicon gameplay or mesh-shader compatibility has yet been verified. Extract to
a separate directory and run `./kyty_emulator --game /path/to/game --shader-optimization-type None`.


### Descriptor arrays and experimental mesh support

Both engines now select regular descriptor sets instead of push descriptors on
macOS, addressing the SPIRV-Cross descriptor-array aliasing error reported in
issue #27. Windows retains its existing descriptor path. The original macOS
artifact uses MoltenVK 1.4.2; a separate experimental Mesh artifact builds
MoltenVK [PR #2842](https://github.com/KhronosGroup/MoltenVK/pull/2842) from pinned
revision `b93bdef3e3a218a2a670c9a25f65682967ebdc85`. It is not a stable MoltenVK
release. Extract separately. Vulkan mesh feature checks and shared-memory limits
are deliberately retained. This does not implement a compute mesh fallback
or resolve the reported 12288-byte LDS allocation versus 12284-byte driver limit.
The experimental artifact requires actual Apple Silicon testing.

The Darwin EXTRQ/INSERTQ path is ported directly from KytyPS5 revision d3e325159e5ce6cdb580c6f6b360430489fd0cda. The first-trap log uses a signal-safe stderr write instead of the upstream logging allocator. macOS CI additionally executes the reported opcode through a native SIGILL handler.


### Experimental mesh LDS budget correction

The mesh-capable driver reserves 8,200 bytes for mesh staging on a 32 KiB
threadgroup-memory device. The upstream driver divides the remaining 24,568
bytes equally, reporting 12,284 bytes for each category. The patch assigns
12,288 bytes to LDS and 12,280 bytes to output; the total is unchanged.
The payload-related properties are updated consistently. Other device tiers
retain the existing equal partition. Guest LDS allocation and Vulkan feature
and limit checks are unchanged. This is a driver-budget experiment, not a
general mesh emulation fallback, and cannot guarantee that a particular
Metal pipeline fits. The Mac CI matrix packages separate regular and Bry
engines, each with stable and experimental drivers. Apple Silicon runtime
validation is still required. Do not use the mesh driver as a system-wide
replacement.
