#!/usr/bin/env python3
"""Adapt the pinned Soulbrandt recipe for driver-matched macOS providers."""
import argparse
import ast
from pathlib import Path

IDENTITY_SOURCE = """#include <vulkan/vulkan.h>
extern "C" __attribute__((visibility("default")))
PFN_vkGetInstanceProcAddr kytyFfxVulkanInstanceProcAddr() {
    return &vkGetInstanceProcAddr;
}
"""

def adapt(community: Path, kit: Path) -> None:
    cmake_path = community / "CMakeLists.txt"
    cmake = cmake_path.read_text()
    start = cmake.index("function(ffx_mac_loader target)")
    end = cmake.index("endfunction()", start) + len("endfunction()")
    cmake = cmake[:start] + """function(ffx_mac_loader target)
  set_target_properties(${target} PROPERTIES
    INSTALL_RPATH "@loader_path;@loader_path/../Frameworks"
    BUILD_WITH_INSTALL_RPATH ON)
endfunction()""" + cmake[end:]
    marker = "# KYTY_DRIVER_MATCHED_FFX"
    if marker not in cmake:
        cmake += """
# KYTY_DRIVER_MATCHED_FFX
target_sources(amd_fidelityfx_framegeneration_vk PRIVATE
  "${CMAKE_CURRENT_LIST_DIR}/kyty_vulkan_identity.cpp")
"""
    (community / "kyty_vulkan_identity.cpp").write_text(IDENTITY_SOURCE)
    cmake_path.write_text(cmake)

    prepare_path = community / "prepare.py"
    source = prepare_path.read_text()
    tree = ast.parse(source)
    assignment = next(n for n in tree.body if isinstance(n, ast.Assign)
                      and any(isinstance(t, ast.Name) and t.id == "PATCHES" for t in n.targets))
    existing = ast.literal_eval(assignment.value)
    additions = []
    backend_rel = "backend/vk/ffx_vk.cpp"
    old = "    return FFX_OK;\n}\n\nFfxErrorCode DestroyBackendContextVK"
    new = """    // The emulator's device does not enable every advertised optional feature.
    // Use the portable FP32/wave32 path, not physical-device FP16/Wave64 guesses.
    deviceCapabilities->fp16Supported = false;
    deviceCapabilities->waveLaneCountMin = 32;
    deviceCapabilities->waveLaneCountMax = 32;
    deviceCapabilities->deviceCoherentMemorySupported = false;
    deviceCapabilities->bufferMarkerSupported = false;
    deviceCapabilities->extendedSynchronizationSupported = false;
    deviceCapabilities->shaderStorageBufferArrayNonUniformIndexing = false;
""" + old
    additions.append((backend_rel, old, new))

    # Both effects ignored failed pipeline creation. Propagate errors before dispatch.
    for effect, count in (("ffx_frameinterpolation", 11), ("ffx_opticalflow", 7)):
        rel = f"framegeneration/fsr3/internal/{effect}.cpp"
        lines = (kit / rel).read_text().splitlines(keepends=True)
        calls = [line for line in lines if line.lstrip().startswith("CreateComputePipeline(")]
        if len(calls) != count:
            raise RuntimeError(f"{rel}: expected {count} pinned pipeline creation calls")
        for line in calls:
            indent = line[:len(line) - len(line.lstrip())]
            call = line.strip().removesuffix(";")
            additions.append((rel, line, indent + "FFX_VALIDATE(" + call + ");\n"))

    # Release partially created effects when a resource or pipeline fails.
    for effect, create, release, context_type in (
        ("ffx_frameinterpolation", "frameinterpolationCreate", "frameinterpolationRelease",
         "FfxFrameInterpolationContext_Private"),
        ("ffx_opticalflow", "opticalflowCreate", "opticalflowRelease", "FfxOpticalflowContext_Private"),
    ):
        rel = f"framegeneration/fsr3/internal/{effect}.cpp"
        text = (kit / rel).read_text()
        start = text.index("static FfxErrorCode " + create + "(")
        end = text.index("\nstatic FfxErrorCode " + release + "(", start)
        old_create = text[start:end]
        signature, body = old_create.split("{", 1)
        body = body[:body.rfind("}")]
        checked = "    FFX_RETURN_ON_ERROR(errorCode == FFX_OK, errorCode);"
        if checked not in body:
            raise RuntimeError(f"{rel}: missing backend creation result")
        body = body.replace(checked, checked + "\n    backend_created = true;", 1)
        wrapped = (f"static FfxErrorCode {release}({context_type}* context);\n\n" +
                   signature + "{\n    bool backend_created = false;\n" +
                   "    const auto result = [&]() -> FfxErrorCode {\n" + body +
                   "    }();\n    if (result != FFX_OK && backend_created) {\n" +
                   f"        {release}(context);\n" +
                   "    }\n    return result;\n}\n")
        additions.append((rel, old_create, wrapped))

    rel = "framegeneration/fsr3/internal/ffx_provider_fsr3framegeneration.cpp"
    old_alloc = "        internal_context->header.provider = this;"
    new_alloc = """        internal_context->header.provider = this;
        internal_context->backendInterfaceFi = {};
        internal_context->backendInterfaceShared = {};
        for (auto& resource : internal_context->sharedResources) resource = {};
        struct PendingCreation {
            InternalFgContext* value;
            Allocator& allocator;
            bool shared = false, opticalflow = false, interpolation = false, committed = false;
            ~PendingCreation() {
                if (committed) return;
                if (interpolation) ffxFrameInterpolationContextDestroy(&value->fiContext);
                if (opticalflow) ffxOpticalflowContextDestroy(&value->ofContext);
                if (shared) {
                    for (const auto& resource : value->sharedResources) {
                        if (resource.internalIndex != 0)
                            value->backendInterfaceShared.fpDestroyResource(
                                &value->backendInterfaceShared, resource, value->effectContextIdShared);
                    }
                    value->backendInterfaceShared.fpDestroyBackendContext(
                        &value->backendInterfaceShared, value->effectContextIdShared);
                }
                if (value->backendInterfaceFi.scratchBuffer)
                    allocator.dealloc(value->backendInterfaceFi.scratchBuffer);
                if (value->backendInterfaceShared.scratchBuffer)
                    allocator.dealloc(value->backendInterfaceShared.scratchBuffer);
                allocator.dealloc(value);
            }
        } pending {internal_context, alloc};"""
    additions.append((rel, old_alloc, new_alloc))
    provider = (kit / rel).read_text()
    for needle, flag in (
        ("TRY2(internal_context->backendInterfaceShared.fpCreateBackendContext(", "shared"),
        ("TRY2(ffxOpticalflowContextCreate(", "opticalflow"),
        ("TRY2(ffxFrameInterpolationContextCreate(", "interpolation"),
    ):
        line = next(line for line in provider.splitlines(keepends=True) if needle in line)
        additions.append((rel, line, line + "            pending." + flag + " = true;\n"))
    additions.append((rel, "        *context = internal_context;",
                       "        pending.committed = true;\n        *context = internal_context;"))

    # A rejected driver pipeline must not retain its temporary shader module.
    old = """    if (backendContext->vkFunctionTable.vkCreateComputePipelines(backendContext->device, nullptr, 1, &pipelineCreateInfo, nullptr, &computePipeline) != VK_SUCCESS) {
        return FFX_ERROR_BACKEND_API_ERROR;
    }"""
    new = """    if (backendContext->vkFunctionTable.vkCreateComputePipelines(backendContext->device, nullptr, 1, &pipelineCreateInfo, nullptr, &computePipeline) != VK_SUCCESS) {
        backendContext->vkFunctionTable.vkDestroyShaderModule(backendContext->device, shaderModule, nullptr);
        return FFX_ERROR_BACKEND_API_ERROR;
    }"""
    additions.append((backend_rel, old, new))
    for rel, old, new in additions:
        text = (kit / rel).read_text()
        if text.count(old) != 1:
            raise RuntimeError(f"{rel}: pinned patch anchor absent or ambiguous")
    missing = [patch for patch in additions if patch not in existing]
    if missing:
        lines = source.splitlines(keepends=True)
        index = assignment.value.end_lineno - 1
        lines[index:index] = ["    " + repr(patch) + ",\n" for patch in missing]
        updated = "".join(lines)
        ast.parse(updated)
        prepare_path.write_text(updated)

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("community", type=Path)
    parser.add_argument("kit", type=Path)
    args = parser.parse_args()
    adapt(args.community, args.kit)
