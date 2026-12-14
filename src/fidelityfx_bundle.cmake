# AMD FidelityFX SDK v1.1.3 API headers are vendored with their upstream MIT license.
# On Windows x64, obtain AMD's original signed Vulkan provider from the pinned
# source commit and verify its bytes. No separate user installation is required.
option(KYTY_BUNDLE_FSR31 "Bundle AMD's signed FSR 3.1.3 Windows x64 Vulkan provider" ON)
option(KYTY_ENABLE_FSR31_API "Compile FidelityFX SDK 1.1.3 Vulkan API" ON)
set(KYTY_FSR31_SDK_ROOT "" CACHE PATH "Optional FidelityFX SDK v1.1.3 checkout")
set(KYTY_FSR31_RUNTIME_LIBRARY "" CACHE FILEPATH "Optional matching Vulkan FSR 3.1.3 provider")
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
if(KYTY_ENABLE_FSR31_API AND NOT KYTY_FSR31_SDK_ROOT)
    set(KYTY_FSR31_SDK_ROOT "${KYTY_THIRD_PARTY_DIR}/fidelityfx-1.1.3")
endif()
if(KYTY_ENABLE_FSR31_API AND KYTY_FSR31_SDK_ROOT AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(_ffx_include "${KYTY_FSR31_SDK_ROOT}/ffx-api/include")
    if(NOT EXISTS "${_ffx_include}/ffx_api/ffx_upscale.h" OR
       NOT EXISTS "${_ffx_include}/ffx_api/vk/ffx_api_vk.h")
        message(FATAL_ERROR "KYTY_FSR31_SDK_ROOT must point to FidelityFX SDK v1.1.3")
    endif()
    # Only the SDK-dependent translation unit needs these flags.
    set_source_files_properties(

        "${KYTY_SOURCE_DIR}/graphics/presentation/fsr31FrameGeneration.cpp"
        PROPERTIES COMPILE_DEFINITIONS KYTY_HAS_FSR31=1 INCLUDE_DIRECTORIES "${_ffx_include}")
    install(FILES "${KYTY_FSR31_SDK_ROOT}/LICENSE.txt" DESTINATION licenses RENAME FidelityFX-SDK-1.1.3.txt)
    if(KYTY_FSR31_RUNTIME_LIBRARY)
        if(NOT EXISTS "${KYTY_FSR31_RUNTIME_LIBRARY}")
            message(FATAL_ERROR "FSR 3.1 provider library not found")
        endif()
        if(WIN32)
            set(_ffx_runtime_name amd_fidelityfx_vk.dll)
        elseif(APPLE)
            set(_ffx_runtime_name libamd_fidelityfx_vk.dylib)
        else()
            set(_ffx_runtime_name libamd_fidelityfx_vk.so)
        endif()
        add_custom_command(TARGET kyty_emulator POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${KYTY_FSR31_RUNTIME_LIBRARY}"
                    "$<TARGET_FILE_DIR:kyty_emulator>/${_ffx_runtime_name}" VERBATIM)
        install(FILES "${KYTY_FSR31_RUNTIME_LIBRARY}" DESTINATION . RENAME "${_ffx_runtime_name}")
        message(STATUS "Bundling FidelityFX 3.1.3 provider: ${KYTY_FSR31_RUNTIME_LIBRARY}")
    else()
        message(STATUS "FidelityFX API enabled; no native runtime bundled")
    endif()
else()
    message(STATUS "No compatible FidelityFX 3.1 provider configured; spatial/blit fallback available")
endif()
