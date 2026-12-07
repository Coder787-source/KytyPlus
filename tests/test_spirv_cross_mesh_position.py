#!/usr/bin/env python3
"""Validate the pinned SPIRV-Cross mesh-position patch without compiling the driver."""
import importlib.util
from pathlib import Path

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location(
    "spirv_cross_mesh_position", root / "scripts/patch_spirv_cross_mesh_position.py"
)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)

fixture = "\n".join(old for old, _ in module.REPLACEMENTS)
patched = module.patched_source(fixture)
for old, new in module.REPLACEMENTS:
    if new not in patched:
        raise AssertionError("replacement missing from patched fixture")
for token in (
    "else if (has_decoration(orig_var, DecorationBuiltIn))",
    "if (options.vertex.fixup_clipspace && builtin == BuiltInPosition)",
    "if (options.vertex.flip_vert_y && builtin == BuiltInPosition)",
):
    if patched.count(token) != 1:
        raise AssertionError("missing or duplicated patch output: " + token)

try:
    module.patched_source(patched)
except ValueError:
    pass
else:
    raise AssertionError("reapplying the SPIRV-Cross patch must fail its anchor checks")

print("SPIRV-Cross mesh-position patch checks passed")
