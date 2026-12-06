#!/usr/bin/env python3
"""Fix mesh-output topology tracking so MoltenVK applies triangle cull/fill state."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import sys

REVISION = "b93bdef3e3a218a2a670c9a25f65682967ebdc85"
SOURCE = "MoltenVK/MoltenVK/GPUObjects/MVKPipeline.mm"
BLOB = "e6a6593f3acd19d29dc14833c237e136722f97c6"

HELPER = r'''
// Returns the primitive topology emitted by the selected mesh entry point.
// A mesh pipeline has no input-assembly state, so its SPIR-V execution mode is authoritative.
static VkPrimitiveTopology mvkMeshOutputTopology(const VkGraphicsPipelineCreateInfo* pCreateInfo) {
\tif (pCreateInfo == nullptr || pCreateInfo->pStages == nullptr) {
\t\treturn VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
\t}

\tfor (uint32_t stageIndex = 0; stageIndex < pCreateInfo->stageCount; stageIndex++) {
\t\tconst VkPipelineShaderStageCreateInfo& stage = pCreateInfo->pStages[stageIndex];
\t\tif (stage.stage != VK_SHADER_STAGE_MESH_BIT_EXT || stage.pName == nullptr) {
\t\t\tcontinue;
\t\t}

\t\tconst uint32_t* code = nullptr;
\t\tsize_t wordCount = 0;
\t\tif (stage.module != VK_NULL_HANDLE) {
\t\t\tconst auto& spirv = ((MVKShaderModule*)stage.module)->getSPIRV();
\t\t\tif (!spirv.empty()) {
\t\t\t\tcode = spirv.data();
\t\t\t\twordCount = spirv.size();
\t\t\t}
\t\t} else {
\t\t\tfor (const auto* next = (const VkBaseInStructure*)stage.pNext; next; next = next->pNext) {
\t\t\t\tif (next->sType != VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
\t\t\t\t\tcontinue;
\t\t\t\t}
\t\t\t\tconst auto* moduleInfo = (const VkShaderModuleCreateInfo*)next;
\t\t\t\tif (moduleInfo->pCode != nullptr && moduleInfo->codeSize % sizeof(uint32_t) == 0) {
\t\t\t\t\tcode = moduleInfo->pCode;
\t\t\t\t\twordCount = moduleInfo->codeSize / sizeof(uint32_t);
\t\t\t\t}
\t\t\t\tbreak;
\t\t\t}
\t\t}

\t\tif (code == nullptr || wordCount < 5 || code[0] != 0x07230203u) {
\t\t\tcontinue;
\t\t}

\t\tuint32_t entryPoint = 0;
\t\tfor (size_t word = 5; word < wordCount;) {
\t\t\tconst uint32_t instruction = code[word];
\t\t\tconst size_t instructionWordCount = instruction >> 16;
\t\t\tconst uint32_t opcode = instruction & 0xffffu;
\t\t\tif (instructionWordCount == 0 || instructionWordCount > wordCount - word) {
\t\t\t\tbreak;
\t\t\t}
\t\t\tif (opcode == spv::OpEntryPoint && instructionWordCount >= 4 &&
\t\t\t    code[word + 1] == spv::ExecutionModelMeshEXT) {
\t\t\t\tconst char* entryName = reinterpret_cast<const char*>(&code[word + 3]);
\t\t\t\tconst size_t entryNameBytes = (instructionWordCount - 3) * sizeof(uint32_t);
\t\t\t\tconst auto* terminator = static_cast<const char*>(std::memchr(entryName, '\\0', entryNameBytes));
\t\t\t\tif (terminator != nullptr &&
\t\t\t\t    std::string_view(entryName, static_cast<size_t>(terminator - entryName)) == stage.pName) {
\t\t\t\t\tentryPoint = code[word + 2];
\t\t\t\t\tbreak;
\t\t\t\t}
\t\t\t}
\t\t\tword += instructionWordCount;
\t\t}

\t\tif (entryPoint == 0) {
\t\t\tcontinue;
\t\t}

\t\tfor (size_t word = 5; word < wordCount;) {
\t\t\tconst uint32_t instruction = code[word];
\t\t\tconst size_t instructionWordCount = instruction >> 16;
\t\t\tconst uint32_t opcode = instruction & 0xffffu;
\t\t\tif (instructionWordCount == 0 || instructionWordCount > wordCount - word) {
\t\t\t\tbreak;
\t\t\t}
\t\t\tif (opcode == spv::OpExecutionMode && instructionWordCount >= 3 &&
\t\t\t    code[word + 1] == entryPoint) {
\t\t\t\tswitch (code[word + 2]) {
\t\t\t\t\tcase spv::ExecutionModeOutputPoints:
\t\t\t\t\t\treturn VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
\t\t\t\t\tcase spv::ExecutionModeOutputLinesEXT:
\t\t\t\t\t\treturn VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
\t\t\t\t\tcase spv::ExecutionModeOutputTrianglesEXT:
\t\t\t\t\t\treturn VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
\t\t\t\t\tdefault:
\t\t\t\t\t\tbreak;
\t\t\t\t}
\t\t\t}
\t\t\tword += instructionWordCount;
\t\t}
\t}

\treturn VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}
'''.replace("\\t", "\t").replace("'\\\\0'", "'\\0'")

REPLACEMENTS = (
    (
        "#include <sstream>\n",
        "#include <sstream>\n#include <cstring>\n#include <string_view>\n",
    ),
    (
        "MVKGraphicsPipeline::MVKGraphicsPipeline(MVKDevice* device,",
        HELPER + "\nMVKGraphicsPipeline::MVKGraphicsPipeline(MVKDevice* device,",
    ),
    (
        "\tVkGraphicsPipelineCreateInfo meshCreateInfo;\n"
        "\t_isMeshPipeline = std::any_of(pCreateInfo->pStages, pCreateInfo->pStages + pCreateInfo->stageCount,\n"
        "\t\t\t\t\t\t\t\t  [](const VkPipelineShaderStageCreateInfo& ss) { return ss.stage == VK_SHADER_STAGE_MESH_BIT_EXT; });\n"
        "\tif (_isMeshPipeline) {\n"
        "\t\tmeshCreateInfo = *pCreateInfo;\n"
        "\t\tmeshCreateInfo.pVertexInputState = &noVertexInput;\n"
        "\t\tmeshCreateInfo.pInputAssemblyState = nullptr;\n"
        "\t\tpCreateInfo = &meshCreateInfo;\n"
        "\t}",
        "\tVkGraphicsPipelineCreateInfo meshCreateInfo;\n"
        "\tVkPrimitiveTopology meshTopology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;\n"
        "\t_isMeshPipeline = std::any_of(pCreateInfo->pStages, pCreateInfo->pStages + pCreateInfo->stageCount,\n"
        "\t\t\t\t\t\t\t\t  [](const VkPipelineShaderStageCreateInfo& ss) { return ss.stage == VK_SHADER_STAGE_MESH_BIT_EXT; });\n"
        "\tif (_isMeshPipeline) {\n"
        "\t\tmeshCreateInfo = *pCreateInfo;\n"
        "\t\tmeshCreateInfo.pVertexInputState = &noVertexInput;\n"
        "\t\tmeshCreateInfo.pInputAssemblyState = nullptr;\n"
        "\t\tpCreateInfo = &meshCreateInfo;\n"
        "\t\tmeshTopology = mvkMeshOutputTopology(pCreateInfo);\n"
        "\t}",
    ),
    (
        "\t// Extract dynamic state first, because it can affect many configurations.\n",
        "\t// Extract dynamic state first, because it can affect many configurations.\n",
    ),
    (
        "\t// Extract dynamic state first, as it can affect many configurations.\n"
        "\tinitDynamicState(pCreateInfo);\n",
        "\t// Extract dynamic state first, as it can affect many configurations.\n"
        "\tinitDynamicState(pCreateInfo);\n"
        "\tif (_isMeshPipeline) {\n"
        "\t\t// Mesh output topology is fixed by the SPIR-V execution mode, not input assembly.\n"
        "\t\t_dynamicStateFlags.removeAll({ MVKRenderStateFlag::PrimitiveTopology,\n"
        "\t\t                                MVKRenderStateFlag::PrimitiveRestartEnable });\n"
        "\t}\n",
    ),
    (
        "\t_primitiveTopologyClass = MTLPrimitiveTopologyClassUnspecified;\n"
        "\tif (pCreateInfo->pInputAssemblyState)\n"
        "\t\t_primitiveTopologyClass = mvkMTLPrimitiveTopologyClassFromVkPrimitiveTopology(pCreateInfo->pInputAssemblyState->topology);\n",
        "\t_primitiveTopologyClass = MTLPrimitiveTopologyClassUnspecified;\n"
        "\tif (pCreateInfo->pInputAssemblyState)\n"
        "\t\t_primitiveTopologyClass = mvkMTLPrimitiveTopologyClassFromVkPrimitiveTopology(pCreateInfo->pInputAssemblyState->topology);\n"
        "\telse if (_isMeshPipeline)\n"
        "\t\t_primitiveTopologyClass = mvkMTLPrimitiveTopologyClassFromVkPrimitiveTopology(meshTopology);\n",
    ),
    (
        "\t// Topology\n"
        "\t_vkPrimitiveTopology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;\n",
        "\t// Topology\n"
        "\t_vkPrimitiveTopology = _isMeshPipeline ? meshTopology : VK_PRIMITIVE_TOPOLOGY_POINT_LIST;\n",
    ),
)


def git_blob(data: bytes) -> str:
    return hashlib.sha1(b"blob " + str(len(data)).encode("ascii") + b"\0" + data).hexdigest()


def replace_once(source: str, old: str, new: str) -> str:
    count = source.count(old)
    if count != 1:
        raise ValueError(f"Expected exactly one MoltenVK mesh-pipeline anchor, found {count}")
    return source.replace(old, new, 1)


def patched_source(source: str) -> str:
    for old, new in REPLACEMENTS:
        if old == new:
            continue
        source = replace_once(source, old, new)
    required = (
        "static VkPrimitiveTopology mvkMeshOutputTopology(",
        "_dynamicStateFlags.removeAll({ MVKRenderStateFlag::PrimitiveTopology,",
        "_primitiveTopologyClass = mvkMTLPrimitiveTopologyClassFromVkPrimitiveTopology(meshTopology);",
        "_vkPrimitiveTopology = _isMeshPipeline ? meshTopology : VK_PRIMITIVE_TOPOLOGY_POINT_LIST;",
    )
    for token in required:
        if source.count(token) != 1:
            raise ValueError("Patched MoltenVK source failed verification: " + token)
    return source


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path)
    args = parser.parse_args()
    root = args.checkout.resolve()
    revision = subprocess.check_output(
        ["git", "-C", str(root), "rev-parse", "HEAD"], text=True
    ).strip()
    if revision != REVISION:
        sys.exit("Refusing to patch a different MoltenVK revision: " + revision)
    path = root / SOURCE
    original = path.read_bytes()
    if git_blob(original) != BLOB:
        sys.exit("Refusing to patch a changed MoltenVK pipeline source file")
    result = patched_source(original.decode("utf-8")).encode("utf-8")
    path.write_bytes(result)
    print("MoltenVK mesh topology: derive primitive type from the selected mesh entry point; restore cull/fill state tracking.")


if __name__ == "__main__":
    main()
