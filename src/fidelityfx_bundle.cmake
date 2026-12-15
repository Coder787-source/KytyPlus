# AMD FidelityFX SDK v1.1.3 API headers are vendored with their upstream MIT license.
# On Windows x64, obtain AMD's original signed Vulkan provider from the pinned
# source commit and verify its bytes. No separate user installation is required.
option(KYTY_BUNDLE_FSR31 "Bundle pinned platform-specific FSR Vulkan provider" ON)
option(KYTY_ENABLE_FSR31_API "Compile platform-specific FidelityFX Vulkan API" ON)
set(KYTY_FSR31_SDK_ROOT "" CACHE PATH "Optional FidelityFX SDK v1.1.3 checkout")
set(KYTY_FSR31_RUNTIME_LIBRARY "" CACHE FILEPATH "Optional matching platform-native FSR Vulkan provider")
if(KYTY_ENABLE_FSR31_API AND KYTY_BUNDLE_FSR31 AND WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND
   NOT CMAKE_SYSTEM_PROCESSOR MATCHES "[Aa][Rr][Mm]|aarch64")
    if(NOT KYTY_FSR31_SDK_ROOT)
        set(KYTY_FSR31_SDK_ROOT "${KYTY_THIRD_PARTY_DIR}/fidelityfx-1.1.3")
    endif()
    if(NOT KYTY_FSR31_RUNTIME_LIBRARY)
        set(_ffx_cache "${CMAKE_BINARY_DIR}/_deps/fidelityfx-1.1.3")
        set(_ffx_dll "${_ffx_cache}/amd_fidelityfx_vk.dll")
        set(_ffx_sha "04a455bb7c01af1adc630f3be41bd85689b6a8565199e25b09696240750f6d1e")
        set(_ffx_valid FALSE)
        if(EXISTS "${_ffx_dll}")
            file(SHA256 "${_ffx_dll}" _ffx_actual_sha)
            if(_ffx_actual_sha STREQUAL _ffx_sha)
                set(_ffx_valid TRUE)
            endif()
        endif()
        if(NOT _ffx_valid)
            file(MAKE_DIRECTORY "${_ffx_cache}")
            file(DOWNLOAD
                "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/54fbaafdc34716811751bea5032700e78f5a0f33/PrebuiltSignedDLL/amd_fidelityfx_vk.dll"
                "${_ffx_dll}.tmp" EXPECTED_HASH "SHA256=${_ffx_sha}" TLS_VERIFY ON
                TIMEOUT 180 SHOW_PROGRESS)
            file(RENAME "${_ffx_dll}.tmp" "${_ffx_dll}")
        endif()
        set(KYTY_FSR31_RUNTIME_LIBRARY "${_ffx_dll}")
    endif()
endif()
# The native Linux port exports the complete FidelityFX API. Pin the
# immutable upstream release and validate the library before packaging.
if(KYTY_ENABLE_FSR31_API AND KYTY_BUNDLE_FSR31 AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND NOT KYTY_FSR31_RUNTIME_LIBRARY)
    set(_ffx_native_cache "${CMAKE_BINARY_DIR}/_deps/fidelityfx-2.4.0")
    set(_ffx_so "${_ffx_native_cache}/libamd_fidelityfx_framegeneration_vk.so")
    set(_ffx_so_sha "d3cc7f2e822cab827f13c9e6d9f7848c32e43c087d78b4c21b8f214a7266f855")
    set(_ffx_valid FALSE)
    if(EXISTS "${_ffx_so}")
        file(SHA256 "${_ffx_so}" _ffx_actual_sha)
        if(_ffx_actual_sha STREQUAL _ffx_so_sha)
            set(_ffx_valid TRUE)
        endif()
    endif()
    if(NOT _ffx_valid)
        file(MAKE_DIRECTORY "${_ffx_native_cache}")
        file(DOWNLOAD
            "https://github.com/JonathanDC64/Soulbrandt/releases/download/ffx-2.4.0-1/libamd_fidelityfx_framegeneration_vk.so"
            "${_ffx_so}.tmp" EXPECTED_HASH "SHA256=${_ffx_so_sha}" TLS_VERIFY ON TIMEOUT 180)
        file(RENAME "${_ffx_so}.tmp" "${_ffx_so}")
    endif()
    set(KYTY_FSR31_RUNTIME_LIBRARY "${_ffx_so}")
endif()
if(KYTY_ENABLE_FSR31_API AND NOT KYTY_FSR31_SDK_ROOT)
    set(KYTY_FSR31_SDK_ROOT "${KYTY_THIRD_PARTY_DIR}/fidelityfx-1.1.3")
endif()
if(KYTY_ENABLE_FSR31_API AND KYTY_FSR31_SDK_ROOT AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(_ffx_include "${KYTY_FSR31_SDK_ROOT}/ffx-api/include")
    if(NOT EXISTS "${_ffx_include}/ffx_api/ffx_upscale.h" OR
       NOT EXISTS "${_ffx_include}/ffx_api/vk/ffx_api_vk.h")
        message(FATAL_ERROR "KYTY_FSR31_SDK_ROOT must point to FidelityFX SDK v1.1.3")
    endif()
    # Temporal upscaling uses the 1.1.3 ABI. The Unix frame-generation provider
    # is separate and must never be loaded through this API.
    set_source_files_properties(
        "${KYTY_SOURCE_DIR}/graphics/presentation/fsr31InputCapture.cpp"
        "${KYTY_SOURCE_DIR}/graphics/presentation/fsr31Upscaler.cpp"
        PROPERTIES COMPILE_DEFINITIONS KYTY_HAS_FSR31=1 INCLUDE_DIRECTORIES "${_ffx_include}")
    # Windows uses the pinned 1.1.3 ABI. Unix uses the 2.4.0 API
    # for the separately built FSR 3 frame-generation provider.
    if(UNIX)
        set(_ffx_native "${KYTY_THIRD_PARTY_DIR}/fidelityfx-2.4.0-api")
        set_source_files_properties(
            "${KYTY_SOURCE_DIR}/graphics/presentation/fsr31FrameGeneration.cpp"
            PROPERTIES COMPILE_DEFINITIONS "KYTY_HAS_FSR31=1;KYTY_FFX_NATIVE_24=1"
            INCLUDE_DIRECTORIES "${_ffx_native}/api/include;${_ffx_native}/framegeneration/include")
        install(FILES "${_ffx_native}/LICENSE.AMD.txt" "${_ffx_native}/LICENSE.Soulbrandt.txt"
                DESTINATION licenses)
    else()
        set_source_files_properties(
            "${KYTY_SOURCE_DIR}/graphics/presentation/fsr31FrameGeneration.cpp"
            PROPERTIES COMPILE_DEFINITIONS KYTY_HAS_FSR31=1 INCLUDE_DIRECTORIES "${_ffx_include}")
        install(FILES "${KYTY_FSR31_SDK_ROOT}/LICENSE.txt" DESTINATION licenses RENAME FidelityFX-SDK-1.1.3.txt)
    endif()
    if(KYTY_FSR31_RUNTIME_LIBRARY)
        if(NOT EXISTS "${KYTY_FSR31_RUNTIME_LIBRARY}")
            message(FATAL_ERROR "FSR 3.1 provider library not found")
        endif()
        if(WIN32)
            set(_ffx_runtime_name amd_fidelityfx_vk.dll)
        elseif(APPLE)
            set(_ffx_runtime_name libamd_fidelityfx_framegeneration_vk.dylib)
        else()
            set(_ffx_runtime_name libamd_fidelityfx_framegeneration_vk.so)
        endif()
        add_custom_command(TARGET kyty_emulator POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${KYTY_FSR31_RUNTIME_LIBRARY}"
                    "$<TARGET_FILE_DIR:kyty_emulator>/${_ffx_runtime_name}" VERBATIM)
        install(FILES "${KYTY_FSR31_RUNTIME_LIBRARY}" DESTINATION . RENAME "${_ffx_runtime_name}")
        message(STATUS "Bundling FidelityFX provider: ${KYTY_FSR31_RUNTIME_LIBRARY}")
    else()
        message(STATUS "FidelityFX API enabled; no native runtime bundled")
    endif()
else()
    message(STATUS "No compatible FidelityFX 3.1 provider configured; spatial/blit fallback available")
endif()
