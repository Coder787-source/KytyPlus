# AMD FidelityFX SDK API 1.1.3

Public API headers (with a portable FFX_API_ENTRY declaration) and LICENSE.txt from AMD's MIT-licensed FidelityFX SDK v1.1.3, commit 54fbaafdc34716811751bea5032700e78f5a0f33.

Source: https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/54fbaafdc34716811751bea5032700e78f5a0f33

Windows x64 builds retrieve AMD's upstream signed `PrebuiltSignedDLL/amd_fidelityfx_vk.dll` from this exact commit and verify SHA-256 `04a455bb7c01af1adc630f3be41bd85689b6a8565199e25b09696240750f6d1e` before bundling it. No runtime download is performed. The provider is not built from modified sources. For unsupported hosts, the existing spatial fallback remains available. No retail-title temporal profile is claimed verified.

Linux and macOS use the API headers and optional native provider configured by KYTY_FSR31_RUNTIME_LIBRARY. No native Unix library is shipped by this integration; Apple Silicon FG remains disabled by the AMD vendor gate.
