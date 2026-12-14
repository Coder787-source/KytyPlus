#!/usr/bin/env python3
"""Validate the pinned MoltenVK mesh-topology patch without compiling the driver."""
import importlib.util
from pathlib import Path

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location(
    "moltenvk_mesh_pipeline", root / "scripts/patch_moltenvk_mesh_pipeline.py"
)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)

fixture = "\n".join(old for old, _ in module.REPLACEMENTS)
patched = module.patched_source(fixture)
for old, new in module.REPLACEMENTS:
    if old != new and new not in patched:
        raise AssertionError("replacement missing from patched fixture")
for token in (
    "static VkPrimitiveTopology mvkMeshOutputTopology(",
    "case spv::ExecutionModeOutputPoints:",
    "case spv::ExecutionModeOutputLinesEXT:",
    "case spv::ExecutionModeOutputTrianglesEXT:",
    "_dynamicStateFlags.removeAll({ MVKRenderStateFlag::PrimitiveTopology,",
    "_primitiveTopologyClass = mvkMTLPrimitiveTopologyClassFromVkPrimitiveTopology(meshTopology);",
    "_vkPrimitiveTopology = _isMeshPipeline ? meshTopology : VK_PRIMITIVE_TOPOLOGY_POINT_LIST;",
):
    if patched.count(token) != 1:
        raise AssertionError("missing or duplicated patch output: " + token)

try:
    module.patched_source(patched)
except ValueError:
    pass
else:
    raise AssertionError("reapplying the MoltenVK patch must fail its anchor checks")

print("MoltenVK mesh-topology patch checks passed")
