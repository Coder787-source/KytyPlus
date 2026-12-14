# KytyPlus v7.3: macOS backend selection and KosmicKrisp startup

v7.2 remains the earlier Windows-oriented experimental release. v7.3 focuses on macOS
startup and backend selection while retaining the existing Windows and Linux build paths.

## Apple Silicon on macOS Tahoe 26 and newer

KytyPlus automatically selects the packaged KosmicKrisp Vulkan driver on Apple Silicon
running macOS 26 or newer, including x86-64 builds running through Rosetta 2.
The selector checks the host architecture and OS product version, then selects both the
bundled Vulkan loader and its KosmicKrisp ICD manifest before creating the SDL Vulkan window.
Both the standalone distribution and KytyPlus.app layouts are supported.

Older macOS versions and Intel Macs retain MoltenVK. An incomplete bundle or a loader-load
failure during automatic selection falls back to MoltenVK and is logged. This is not a
promise to recover from every later driver or Vulkan-device initialization failure.
Release packaging requires the x86-64 KosmicKrisp libraries rather than silently omitting them.

## fillModeNonSolid startup rejection

The M4 Pro report stopped during device selection because fillModeNonSolid was required.
On macOS this feature is now optional, and logical-device creation enables it only if supported.
Filled polygons work without it. Requested non-solid polygon modes use filled rendering when
the feature is absent, with a diagnostic; wireframe and polygon-point rendering are approximations.
Windows and Linux keep their previous device-selection requirements.

## Overrides and diagnostics

Explicit SDL_VULKAN_LIBRARY, VK_DRIVER_FILES, and VK_ICD_FILENAMES settings are preserved.
An explicit ICD setting uses the bundled Vulkan loader rather than direct MoltenVK when available.
KYTY_VULKAN_BACKEND accepts auto, moltenvk, or kosmickrisp when no lower-level override is present.
A forced kosmickrisp selection reports missing files or loader failure instead of silently switching.

The startup log names the selected backend, loader, and ICD. Include that log, macOS version,
CPU/GPU, game ID, and furthest point reached when reporting the retest.
The native FidelityFX provider is linked to MoltenVK and remains disabled with KosmicKrisp;
F9 frame generation is not available on that backend. Ordinary presentation remains enabled.

## Validation limits

Host-policy and bundle-discovery tests cover OS boundaries, Apple Silicon versus Intel policy,
explicit backend requests, app and standalone paths (including spaces), and incomplete bundles.
Real M4 Pro startup, game rendering, and performance still require a tester run.
This change does not claim to fix all macOS shading artifacts or establish Windows/macOS parity.
