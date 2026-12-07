# Astro compatibility engine

The Windows Astro Bot compatibility engine is built from the tested BryKytyPS5-based
KytyPlus source at [`51e9c4817675694b757a4e8bac4ec43a68fc6e95`](https://github.com/Coder787-source/KytyPlus/commit/51e9c4817675694b757a4e8bac4ec43a68fc6e95).
It retains the complete Bry emulation core from `a9e1ae5d9117a45ace7ebfcccd3e1f5444b6128a`,
with KytyPlus branding and optional conservative SPIR-V optimization. Thanks to
[BryanKAdams/BryKytyPS5](https://github.com/BryanKAdams/BryKytyPS5) and its upstream contributors.

## Build and use

In Actions, manually run **Astro compatibility engine (Windows)** and download the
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


## macOS x86_64 (Rosetta 2)

The regular KytyPlus macOS release job is the sole macOS build. The standalone
Windows Bry-based compatibility engine remains pinned to its boot-tested source.
The older Bry macOS source is retained in history but is not separately built.

Issue #27: the M4 Pro tester verified the upstream SSE4a recovery, regular
descriptor sets, the MoltenVK mesh-shader development revision
`b93bdef3e3a218a2a670c9a25f65682967ebdc85`, mesh pipeline creation and, with
memory-fault patching enabled, the first real 3840x2160 guest frame. The current
32 KiB budget profile reserves 8,200 bytes for staging and partitions the
remaining 24,568 bytes into 16,384 bytes LDS and 8,184 bytes mesh output. This
supersedes the earlier 12,288/12,280 split; the revised allocation still needs
fresh Apple Silicon runtime confirmation. The dark, blocky hull shading artifacts
and remaining CPU/driver overhead reported in issue #27 are not yet verified fixed.
The packed 11:11:10 UNorm gather path now decodes each returned texel and
its descriptor constants as floating-point values. The regression case covers
11-bit and 10-bit channels plus constant one and zero. Command-buffer acquisition
searches all reusable slots before querying the driver and avoids resetting
never-recorded buffers, while retaining the existing UMA memory bound.
Draw/dispatch completion polling now queries the timeline only for a submitted,
unretired callback; descriptor-pool exhaustion explicitly refreshes the timeline
before allocating another pool. The changes preserve command submission order,
completion ticks and existing GPU waits. They reduce avoidable driver calls,
but do not coalesce guest command lists or establish an FPS improvement.
These changes have not been measured or validated on Apple Silicon yet.

The regular loader enables the entire guest-instruction trampoline lifecycle
on macOS with memory-fault protection on. On Darwin x86_64, decoded
VEX.256 VMOVUPS stores with nonnegative RSP-relative displacements and no
index or explicit segment override are lowered into four 64-bit MOV stores.
The trampoline preserves the full source YMM, flags, R11 and RSP on successful
completion and restores the source before each faulting store. Scratch space
is below the guest red zone. The scalar sequence is intended for recoverable
guarded-page faults, not precise rollback of an unrecoverable vector fault.
Unsupported addressing modes remain unchanged. No title-specific RVA is
patched.

The mesh-capable driver is bundled as libMoltenVK.dylib, and released 1.4.2 is
available as libMoltenVK-1.4.2.dylib. For a manual fallback set
SDL_VULKAN_LIBRARY and QT_VULKAN_LIB to the absolute path of the 1.4.2 library
before launching. Do not replace system Vulkan libraries.

The new generalized AVX rewrite requires Apple Silicon runtime confirmation.
The read fault reported at 0x90737d174 is not proven to be an HLE failure.
Additional diagnostics report the previous RIP-relative MOV EAX data slot
when safely readable. No invalid guest pointer or missing HLE result is
silently fabricated.
