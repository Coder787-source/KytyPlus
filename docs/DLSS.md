# Experimental DLSS for PS5 Pro PSSR

KytyPlus can use NVIDIA NGX super resolution for compatible guest PSSR requests. It does not apply DLSS to arbitrary games or replace the existing FSR presentation upscaler.

On Windows or Linux, select PS5 Pro and DLSS for PSSR in the KytyPlus settings, leave the model directory empty for automatic NGX discovery, or choose a directory containing a legally obtained compatible NVIDIA DLSS model (nvngx_dlss.dll on Windows or libnvidia-ngx-dlss.so.* on Linux). An NVIDIA RTX device with supported NGX driver is required. No proprietary model or driver library is distributed with KytyPlus.

CLI example: kyty_emulator --game <game> --console-model ps5-pro --dlss auto. Alternatively, pass --dlss <model-directory>. Automatic mode searches beside the executable and uses the driver's NGX discovery; it cannot guarantee a model is installed. If needed, obtain a compatible release model from https://github.com/NVIDIA/DLSS under NVIDIA's terms. Optional --dlss-preset A through O selects a render preset. If NGX is unavailable or a request cannot be handled by the temporal backend, the PSSR path uses linear scaling. The setting is opt-in; the existing base console and FSR settings remain unchanged. macOS does not support this NVIDIA backend.

Adapted from KytyPS5/KytyPS5, commit 782a85c621bd849762599a6a0e790596be119505 (nmzik) and its PSSR prerequisites, under GPL-2.0. Runtime compatibility with individual titles remains experimental.
