#!/usr/bin/env python3
"""Patch the pinned SPIRV-Cross mesh output path for Metal position semantics."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import sys

REVISION = "6c09849fe88c48eaed08413aa022aaa136a3a057"
SOURCE = "spirv_msl.cpp"
BLOB = "c5a9d4332a10e2d40f287e5a6136ea58b695092a"

REPLACEMENTS = (
    (
        "\t\t\t}\n\n"
        "\t\t\tstatement(\"spvV.\", to_member_name(type_vert, index), \" = \", to_name(orig_var), \"[spvVI]\", access, \";\");",
        "\t\t\t}\n"
        "\t\t\telse if (has_decoration(orig_var, DecorationBuiltIn))\n"
        "\t\t\t{\n"
        "\t\t\t\tbuiltin = BuiltIn(get_decoration(orig_var, DecorationBuiltIn));\n"
        "\t\t\t}\n\n"
        "\t\t\tstatement(\"spvV.\", to_member_name(type_vert, index), \" = \", to_name(orig_var), \"[spvVI]\", access, \";\");",
    ),
    (
        "\t\t\tif (options.vertex.flip_vert_y && builtin == BuiltInPosition)\n"
        "\t\t\t{",
        "\t\t\tif (options.vertex.fixup_clipspace && builtin == BuiltInPosition)\n"
        "\t\t\t{\n"
        "\t\t\t\tstatement(\"spvV.\", to_member_name(type_vert, index), \".z = (spvV.\",\n"
        "\t\t\t\t          to_member_name(type_vert, index), \".z + spvV.\",\n"
        "\t\t\t\t          to_member_name(type_vert, index), \".w) * 0.5;       // Adjust clip-space for Metal\");\n"
        "\t\t\t}\n"
        "\t\t\tif (options.vertex.flip_vert_y && builtin == BuiltInPosition)\n"
        "\t\t\t{",
    ),
)


def git_blob(data: bytes) -> str:
    return hashlib.sha1(b"blob " + str(len(data)).encode("ascii") + b"\0" + data).hexdigest()


def replace_once(source: str, old: str, new: str) -> str:
    count = source.count(old)
    if count != 1:
        raise ValueError(f"Expected exactly one SPIRV-Cross mesh-output anchor, found {count}")
    return source.replace(old, new, 1)


def patched_source(source: str) -> str:
    for old, new in REPLACEMENTS:
        source = replace_once(source, old, new)
    required = (
        "else if (has_decoration(orig_var, DecorationBuiltIn))",
        "if (options.vertex.fixup_clipspace && builtin == BuiltInPosition)",
        "if (options.vertex.flip_vert_y && builtin == BuiltInPosition)",
    )
    for token in required:
        if source.count(token) != 1:
            raise ValueError("Patched SPIRV-Cross source failed verification: " + token)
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
        sys.exit("Refusing to patch a different SPIRV-Cross revision: " + revision)
    path = root / SOURCE
    original = path.read_bytes()
    if git_blob(original) != BLOB:
        sys.exit("Refusing to patch a changed SPIRV-Cross source file")
    result = patched_source(original.decode("utf-8")).encode("utf-8")
    path.write_bytes(result)
    print("SPIRV-Cross mesh outputs: standalone BuiltIn Position + conditional clip-space Z fixup + Y flip.")


if __name__ == "__main__":
    main()
