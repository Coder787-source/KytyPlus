# Experimental DLSS for PS5 Pro PSSR

KytyPlus can use NVIDIA NGX super resolution for compatible guest PSSR requests. It does not apply DLSS to arbitrary games or replace the existing FSR presentation upscaler.

The PS5 Pro checkbox selects the emulated hardware. A game enters Trinity execution mode only when its `param.json` `attribute3` has the Pro-support bit (bit 22), following KytyPS5's content gate. Base-only games retain base kernel/AGC behavior and their existing rendering path even when the hardware checkbox is on. Pro-capable games use the PSSR HLE independently of whether DLSS is available; unsupported NGX requests use the existing linear PSSR fallback. PS4 titles continue through the external PS4 backend, which ignores these PS5-only options.

On Windows or Linux, select PS5 Pro and DLSS for PSSR in the KytyPlus settings, leave the model directory empty for automatic NGX discovery, or choose a directory containing a legally obtained compatible NVIDIA DLSS model (nvngx_dlss.dll on Windows or libnvidia-ngx-dlss.so.* on Linux). An NVIDIA RTX device with supported NGX driver is required. No proprietary model or driver library is distributed with KytyPlus.

CLI example: kyty_emulator --game <game> --console-model ps5-pro --dlss auto. Alternatively, pass --dlss <model-directory>. Automatic mode searches beside the executable and uses the driver's NGX discovery; it cannot guarantee a model is installed. If needed, obtain a compatible release model from https://github.com/NVIDIA/DLSS under NVIDIA's terms. Optional --dlss-preset A through O selects a render preset. If NGX is unavailable or a request cannot be handled by the temporal backend, the PSSR path uses linear scaling. The setting is opt-in; the existing base console and FSR settings remain unchanged. macOS does not support this NVIDIA backend.

Adapted from KytyPS5/KytyPS5, commit 782a85c621bd849762599a6a0e790596be119505 (nmzik) and its PSSR prerequisites, under GPL-2.0. Runtime compatibility with individual titles remains experimental.

## Manual model setup (Windows and Linux)

1. Install a supported NVIDIA RTX driver.
2. If a compatible model is not already available through local NGX discovery, obtain it yourself directly from NVIDIA:
   - **Windows x64:** [`nvngx_dlss.dll` in the official release folder](https://github.com/NVIDIA/DLSS/tree/main/lib/Windows_x86_64/rel).
   - **Linux x64:** `libnvidia-ngx-dlss.so.*` in the [official release folder](https://github.com/NVIDIA/DLSS/tree/main/lib/Linux_x86_64/rel).

   These NVIDIA-owned proprietary binaries are subject to the [NVIDIA RTX SDKs license](https://github.com/NVIDIA/DLSS/blob/main/LICENSE.txt), not KytyPlus's GPL-2.0 license. KytyPlus does not download or distribute them. Select the Super Resolution model, not the separate Frame Generation or Ray Reconstruction libraries.
3. In the launcher, enable PS5 Pro and DLSS for PSSR. Browse to the directory containing the model, or leave the folder empty to use normal local NGX discovery.

On Windows, the selected directory must contain `nvngx_dlss.dll`. `nvngx_dlssd.dll` is Ray Reconstruction, `nvngx_dlssg.dll` is Frame Generation, and `nvsdk_ngx_s.lib` is a development import/static library; none replaces the Super Resolution model used here. Extra files in the folder are ignored. An unavailable model disables the optional NGX backend rather than rejecting the game command line. The log records the title's selected execution mode and the NGX initialization stage so crash reports can distinguish them.
4. Launch a PSSR-compatible title. If NGX cannot initialize or the request is unsupported, the PSSR path falls back to linear scaling. The FSR presentation settings remain independent.

If you previously downloaded a model through an older KytyPlus launcher, you can manually select its existing model directory if you are entitled to use it under NVIDIA's terms. The launcher no longer searches its old downloader cache or installs models. Existing local files are not deleted.

The upstream-derived integration is distributed under the project's GPL-2.0 license; NVIDIA's separately obtained proprietary runtime remains subject to NVIDIA's own license. This notice does not grant additional linking or redistribution permissions.
