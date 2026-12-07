#!/usr/bin/env python3
"""Test exact upstream source anchors and compile the patched arithmetic."""
import importlib.util
from pathlib import Path
import sys
import tempfile
import subprocess

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("mesh_budget", root / "scripts/patch_moltenvk_mesh_budget.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
fixture = "\t\t\tcase VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT: {\n\t\t\t\tauto* meshProps = (VkPhysicalDeviceMeshShaderPropertiesEXT*)next;\n\t\t\t\tauto& lim = _properties.limits;\n\t\t\t\t// object grids are unbounded, mesh grids are bounded per GPU family by the Metal feature set tables,\n\t\t\t\t// and each mesh grid dimension is 16 bits. payload is object memory.\n\t\t\t\tuint32_t meshGrid = _gpuCapabilities.supportsApple10 ? (1u << 22) - 1 : _gpuCapabilities.supportsApple9 ? (1u << 20) - 1 : 1024;\n\t\t\t\tuint32_t payload = 16 * KIBI;\n\t\t\t\tuint32_t meshVerts = 256, meshPrims = 512;\t\t// metal::mesh limits\n\t\t\t\t// SPIRV-Cross stages mesh outputs, their counts (a uint2) and triangle indices (a 16-byte uint3 each) in threadgroup\n\t\t\t\t// memory next to shared variables, so shared and output memory split the rest. Metal takes 16 bytes of object\n\t\t\t\t// threadgroup memory (measured).\n\t\t\t\tuint32_t meshShared = (lim.maxComputeSharedMemorySize - sizeof(uint32_t[2]) - meshPrims * sizeof(uint32_t[4])) / 2;\n\t\t\t\tuint32_t taskShared = lim.maxComputeSharedMemorySize - 16;\n\t\t\t\tfor (uint32_t i = 0; i < 3; i++) {\n\t\t\t\t\tmeshProps->maxTaskWorkGroupCount[i] = lim.maxComputeWorkGroupCount[i];\n\t\t\t\t\tmeshProps->maxTaskWorkGroupSize[i] = meshProps->maxMeshWorkGroupSize[i] = lim.maxComputeWorkGroupSize[i];\n\t\t\t\t\tmeshProps->maxMeshWorkGroupCount[i] = std::min<uint32_t>(meshGrid, numeric_limits<uint16_t>::max());\n\t\t\t\t}\n\t\t\t\tmeshProps->maxTaskWorkGroupTotalCount = kMVKUndefinedLargeUInt32;\n\t\t\t\tmeshProps->maxTaskWorkGroupInvocations = meshProps->maxMeshWorkGroupInvocations = lim.maxComputeWorkGroupInvocations;\n\t\t\t\tmeshProps->maxTaskPayloadSize = payload;\n\t\t\t\tmeshProps->maxTaskSharedMemorySize = taskShared;\n\t\t\t\tmeshProps->maxTaskPayloadAndSharedMemorySize = payload + taskShared;\n\t\t\t\tmeshProps->maxMeshSharedMemorySize = meshProps->maxMeshOutputMemorySize = meshShared;\n\t\t\t\tmeshProps->maxMeshPayloadAndSharedMemorySize = meshProps->maxMeshPayloadAndOutputMemorySize = payload + meshShared;\n\t\t\t\tmeshProps->maxMeshWorkGroupTotalCount = meshGrid;\n\t\t\t\tmeshProps->maxMeshOutputComponents = lim.maxVertexOutputComponents;\n\t\t\t\tmeshProps->maxMeshOutputVertices = meshVerts;\n\t\t\t\tmeshProps->maxMeshOutputPrimitives = meshPrims;\n\t\t\t\tmeshProps->maxMeshOutputLayers = lim.maxFramebufferLayers;\n\t\t\t\tmeshProps->maxMeshMultiviewViewCount = 1;\n\t\t\t\tmeshProps->meshOutputPerVertexGranularity = meshProps->meshOutputPerPrimitiveGranularity = 1;\n\t\t\t\tmeshProps->maxPreferredTaskWorkGroupInvocations = meshProps->maxPreferredMeshWorkGroupInvocations = _metalFeatures.maxSubgroupSize;\n\t\t\t\tmeshProps->prefersLocalInvocationVertexOutput = meshProps->prefersLocalInvocationPrimitiveOutput = false;\n\t\t\t\tmeshProps->prefersCompactVertexOutput = meshProps->prefersCompactPrimitiveOutput = false;\n\t\t\t\tbreak;\n\t\t\t}\n\t\t\tcase VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTI_DRAW_PROPERTIES_EXT: {\n\t\t\t\tauto* multiDrawProps = (VkPhysicalDeviceMultiDrawPropertiesEXT*)next;\n\t\t\t\t// Each draw is encoded as a separate command, so no limit is imposed.\n"
patched = module.patched_source(fixture)
assert "uint32_t meshOutput = meshBudget - meshShared;" in patched
assert "meshShared = 16u * KIBI;" in patched
assert "maxMeshOutputMemorySize = meshOutput;" in patched
assert "maxMeshPayloadAndOutputMemorySize = payload + meshOutput;" in patched
try:
    module.patched_source(patched)
except ValueError:
    pass
else:
    raise AssertionError("Double application must fail")

start = patched.index("const uint32_t meshStaging =")
end = patched.index("uint32_t taskShared", start)
arithmetic = patched[start:end]
code = """#include <cstdint>
#include <cassert>
#include <utility>
constexpr uint32_t KIBI = 1024;
std::pair<uint32_t, uint32_t> budget(uint32_t available, uint32_t meshPrims) {
    struct { uint32_t maxComputeSharedMemorySize; } lim{available};
""" + arithmetic + """
    return {meshShared, meshOutput};
}
int main() {
    const auto [lds, output] = budget(32768, 512);
    assert(lds == 16384 && output == 8184);
    assert(lds + output + 8200 == 32768);
    const auto [otherLds, otherOutput] = budget(65536, 512);
    assert(otherLds == 28668 && otherOutput == 28668);
    const auto [smallLds, smallOutput] = budget(8192, 512);
    assert(smallLds == 0 && smallOutput == 0);
    return 0;
}
"""
with tempfile.TemporaryDirectory() as work:
    path = Path(work)
    (path / "test.cpp").write_text(code, encoding="utf-8")
    executable = path / ("test.exe" if sys.platform == "win32" else "test")
    subprocess.run([sys.argv[1], "-std=c++17", "-Wall", "-Wextra", "-Werror", str(path / "test.cpp"), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
print("MoltenVK mesh-budget source and arithmetic checks passed")
