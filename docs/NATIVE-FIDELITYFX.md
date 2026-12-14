# Bundled native FidelityFX providers

Windows keeps the original signed FSR 3.1.3 provider and its SDK 1.1.3 ABI. Linux x86-64 packages retrieve the pinned Soulbrandt ffx-2.4.0-1 FSR 3 Vulkan provider at configure time, verifying SHA-256. macOS x86-64/Rosetta packages build the same MIT-licensed community provider from source, using pinned AMD SDK 2.4.0 headers and generated SPIR-V. The upstream macOS download is ARM64 and cannot be loaded into an x86-64 emulator. The macOS provider links to the bundled MoltenVK implementation that SDL uses. An explicit alternate Vulkan loader is not supported by this provider.

- Native provider source: https://github.com/JonathanDC64/Soulbrandt/tree/0e91ca1ef78f5a521455736b812b310f4cd65c5a/tools/ffx
- AMD source: https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX
- Linux binary and manifest: https://github.com/JonathanDC64/Soulbrandt/releases/tag/ffx-2.4.0-1

The alternative ychwch 1.1.4 Linux port provides a lower-level Vulkan backend, not a verified drop-in library for the five FidelityFX API calls. The Soulbrandt provider was selected for both Unix targets because it implements the API used by KytyPlus. MIT notices are included with the packages. No copyrighted game code or assets are included.

F9 requests experimental optical-flow frame generation. Native resolution is unchanged; guest motion and depth are still synthetic. Windows/Linux remain AMD-only; macOS permits Apple or AMD with the bundled MoltenVK. The provider version, symbols, memory limit, device and format guards remain in place. Failure retains ordinary presentation. SDK 2.4.0 is the API/source release, not a claim of FSR 4 support. Only the FSR 3 frame-generation provider is built/packaged. The Windows and Unix ABIs are intentionally separate. Native runtime correctness, FPS gains and real Mac hardware compatibility are unverified. Linux still requires an appropriate system Vulkan driver.

Source builders may disable KYTY_BUNDLE_FSR31 to avoid the Linux fetch or specify KYTY_FSR31_RUNTIME_LIBRARY with the matching provider. CI performs the macOS source build; no downloaded ARM64 library is misrepresented as x86-64. Build failures block release publication.

The earlier v7.2 tag is unchanged. The current main uses the tested experimental U59 renderer and retains the prior main commit in its history; not all features of the previous renderer have been ported. v7.2.1 is the corrective prerelease for the native packaging changes.

## CI fixes

The v7.2 workflow requested build_flags_tests without enabling its x86-64-v3 option. The new generic Windows build no longer requests that conditional target. Unix compilation enables exceptions only in the existing diagnostic translation units, including compileWatch.cpp, which catches logging and thread-start errors.

## v7.3 default on newer Apple Silicon Macs

On Apple Silicon with macOS 26 or newer, KytyPlus now selects the bundled KosmicKrisp
loader/ICD automatically. The native FidelityFX provider remains linked to MoltenVK and
is deliberately disabled with KosmicKrisp to avoid mixing Vulkan objects across drivers.
Use `KYTY_VULKAN_BACKEND=moltenvk` before launching if you need to test that provider.
Explicit SDL or ICD environment overrides take precedence. See [v7.3 notes](../release-notes-v7.3.md).
