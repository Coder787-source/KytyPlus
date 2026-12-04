#!/usr/bin/env python3
"""Apply a narrowly scoped experimental MoltenVK mesh-memory budget rebalance."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import sys

REVISION = "b93bdef3e3a218a2a670c9a25f65682967ebdc85"
SOURCE = "MoltenVK/MoltenVK/GPUObjects/MVKDevice.mm"
BLOB = "b6dea714037baea257f7dab2fd3b8edd92fb64e9"
REPLACEMENTS = (
    ("\t\t\t\tuint32_t meshShared = (lim.maxComputeSharedMemorySize - sizeof(uint32_t[2]) - meshPrims * sizeof(uint32_t[4])) / 2;", "\t\t\t\t// Keep the upstream staging reservation. Rebalance exactly one dword\n\t\t\t\t// from the output budget to LDS on the 32 KiB threadgroup-memory tier.\n\t\t\t\t// Astro Bot requests a full 12 KiB of LDS. The total budget is unchanged.\n\t\t\t\tconst uint32_t meshStaging = sizeof(uint32_t[2]) + meshPrims * sizeof(uint32_t[4]);\n\t\t\t\tconst uint32_t meshBudget = lim.maxComputeSharedMemorySize > meshStaging\n\t\t\t\t\t? lim.maxComputeSharedMemorySize - meshStaging : 0;\n\t\t\t\tuint32_t meshShared = meshBudget / 2;\n\t\t\t\tuint32_t meshOutput = meshShared;\n\t\t\t\tif (lim.maxComputeSharedMemorySize == 32u * KIBI &&\n\t\t\t\t\tmeshShared == 12u * KIBI - sizeof(uint32_t)) {\n\t\t\t\t\tmeshShared += sizeof(uint32_t);\n\t\t\t\t\tmeshOutput -= sizeof(uint32_t);\n\t\t\t\t}"),
    ("\t\t\t\tmeshProps->maxMeshSharedMemorySize = meshProps->maxMeshOutputMemorySize = meshShared;", "\t\t\t\tmeshProps->maxMeshSharedMemorySize = meshShared;\n\t\t\t\tmeshProps->maxMeshOutputMemorySize = meshOutput;"),
    ("\t\t\t\tmeshProps->maxMeshPayloadAndSharedMemorySize = meshProps->maxMeshPayloadAndOutputMemorySize = payload + meshShared;", "\t\t\t\tmeshProps->maxMeshPayloadAndSharedMemorySize = payload + meshShared;\n\t\t\t\tmeshProps->maxMeshPayloadAndOutputMemorySize = payload + meshOutput;"),
)

def patched_source(source: str) -> str:
    for old, new in REPLACEMENTS:
        if source.count(old) != 1:
            raise ValueError("Expected exactly one upstream mesh-budget anchor: " + old)
        source = source.replace(old, new, 1)
    return source

def git_blob(data: bytes) -> str:
    return hashlib.sha1(b"blob " + str(len(data)).encode("ascii") + b"\0" + data).hexdigest()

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
    source = path.read_bytes()
    if git_blob(source) != BLOB:
        sys.exit("Refusing to patch a changed MoltenVK source file")
    result = patched_source(source.decode("utf-8")).encode("utf-8")
    path.write_bytes(result)
    print("MoltenVK mesh budget: 32768 - 8200 = 24568 bytes; LDS 12288, output 12280.")

if __name__ == "__main__":
    main()
