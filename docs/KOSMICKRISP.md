# Experimental KosmicKrisp backend (macOS)

KytyPlus can select Mesa's KosmicKrisp through the Vulkan Loader on Apple
Silicon with macOS 26 or later, including an x86_64 emulator running under
Rosetta if the driver and loader have x86_64 slices. Intel Macs and older
macOS keep direct MoltenVK. Vulkan 1.4 conformance does not guarantee
optional extensions such as mesh shaders or exact guest Wave64 semantics.

## Selection

Run from the release directory (or use the app's executable path):

```sh
KYTY_MACOS_VULKAN=kosmickrisp ./kyty_emulator --game "/path/to/app0" --printf-direction Console
KYTY_MACOS_VULKAN=moltenvk ./kyty_emulator --game "/path/to/app0" --printf-direction Console
KYTY_MACOS_VULKAN=auto ./kyty_emulator --game "/path/to/app0" --printf-direction Console
```

Auto is the default. It enumerates both bundled ICDs, prefers mesh-capable
devices and then prefers the non-portability implementation. If the loader
cannot create the SDL window it retries direct MoltenVK. If a driver fails
after device selection, use explicit MoltenVK on the next launch; live
driver migration is not supported. Explicit KosmicKrisp never silently
changes the test to MoltenVK. Existing SDL_VULKAN_LIBRARY overrides take
precedence. For an installed SDK, explicitly set SDL_VULKAN_LIBRARY to
its Vulkan loader and VK_DRIVER_FILES to its KosmicKrisp ICD manifest.

Check the "Vulkan selected driver" line, not just the selected device name.
For the issue #30 retest use Auto GPU in the launcher, the same Astro Bot
version and save, separate clean pipeline caches for each driver, and the
same scenes and angles. Record the candidate mesh flags, selected driver,
subgroup sizes, frame rate, and visual differences. A driver without mesh
shader support may not boot Astro Bot; that is not a rendering fix.

Official driver docs: https://docs.mesa3d.org/drivers/kosmickrisp.html
Official SDK docs: https://vulkan.lunarg.com/doc/view/latest/mac/getting_started.html

The existing shadPS4 release supplies the optional driver files; packaging
checks their x86_64 slices and leaves MoltenVK unchanged if incompatible.
Standalone ICD manifests sit beside the dylibs; inside the signed macOS app,
ICD manifests are in Contents/Resources and point into Contents/Frameworks.
No speculative Wave64 changes are included in this driver A/B experiment.
