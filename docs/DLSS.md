# Experimental DLSS for PS5 Pro PSSR

KytyPlus can use NVIDIA NGX super resolution for compatible guest PSSR requests. It does not apply DLSS to arbitrary games or replace the existing FSR presentation upscaler.

On Windows or Linux, select PS5 Pro and DLSS for PSSR in the KytyPlus settings, leave the model directory empty for automatic NGX discovery, or choose a directory containing a legally obtained compatible NVIDIA DLSS model (nvngx_dlss.dll on Windows or libnvidia-ngx-dlss.so.* on Linux). An NVIDIA RTX device with supported NGX driver is required. No proprietary model or driver library is distributed with KytyPlus.

CLI example: kyty_emulator --game <game> --console-model ps5-pro --dlss auto. Alternatively, pass --dlss <model-directory>. Automatic mode searches beside the executable and uses the driver's NGX discovery; it cannot guarantee a model is installed. If needed, obtain a compatible release model from https://github.com/NVIDIA/DLSS under NVIDIA's terms. Optional --dlss-preset A through O selects a render preset. If NGX is unavailable or a request cannot be handled by the temporal backend, the PSSR path uses linear scaling. The setting is opt-in; the existing base console and FSR settings remain unchanged. macOS does not support this NVIDIA backend.

Adapted from KytyPS5/KytyPS5, commit 782a85c621bd849762599a6a0e790596be119505 (nmzik) and its PSSR prerequisites, under GPL-2.0. Runtime compatibility with individual titles remains experimental.

## Optional first-run installation

On Windows and Linux, the launcher checks for an RTX adapter, then a verified local model or an existing runtime next to the emulator or in known driver directories. If it cannot find one, it offers to download NVIDIA DLSS Super Resolution 310.9.16 directly from the official NVIDIA/DLSS repository at immutable commit 9981c6350dc58c0ce21f024fd65e31e851c31689. Read and accept NVIDIA's license in the installer before downloading. The download verifies the exact byte length and official Git blob digest, writes atomically to a versioned per-user data directory, and is reused after verification. No proprietary runtime is included in KytyPlus releases. A cancellation, failed download or unsupported GPU leaves normal NGX discovery and linear PSSR fallback intact. Direct CLI launches continue to use normal NGX discovery; automatic downloading is a launcher feature. An explicit model directory bypasses the installer.
