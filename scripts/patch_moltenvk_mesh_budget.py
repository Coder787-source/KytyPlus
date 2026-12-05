#!/usr/bin/env python3
"""Apply the experimental MoltenVK mesh-memory budget profile for Apple GPUs."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import sys

REVISION = "b93bdef3e3a218a2a670c9a25f65682967ebdc85"
SOURCE = "MoltenVK/MoltenVK/GPUObjects/MVKDevice.mm"
BLOB = "b6dea714037baea257f7dab2fd3b8edd92fb64e9"
OLD_MESH = "				uint32_t meshShared = (lim.maxComputeSharedMemorySize - sizeof(uint32_t[2]) - meshPrims * sizeof(uint32_t[4])) / 2;"
NEW_MESH = (
    "				// Preserve the guest mesh shader's full 16 KiB LDS requirement on 32 KiB Apple GPUs.\n"
    "				// The remaining 8,184 bytes are available for staged mesh outputs after\n"
    "				// reserving the two counters and 512 triangle indices.\n"
    "				const uint32_t meshStaging = sizeof(uint32_t[2]) + meshPrims * sizeof(uint32_t[4]);\n"
    "				const uint32_t meshBudget = lim.maxComputeSharedMemorySize > meshStaging\n"
    "					? lim.maxComputeSharedMemorySize - meshStaging : 0;\n"
    "				uint32_t meshShared = meshBudget / 2;\n"
    "				uint32_t meshOutput = meshBudget - meshShared;\n"
    "				if (lim.maxComputeSharedMemorySize == 32u * KIBI &&\n"
    "					meshBudget >= 16u * KIBI) {\n"
    "					meshShared = 16u * KIBI;\n"
    "					meshOutput = meshBudget - meshShared;\n"
    "				}"
)
REPLACEMENTS = (
    (OLD_MESH, NEW_MESH),
    (
        "				meshProps->maxMeshSharedMemorySize = meshProps->maxMeshOutputMemorySize = meshShared;",
        "				meshProps->maxMeshSharedMemorySize = meshShared;\n"
        "				meshProps->maxMeshOutputMemorySize = meshOutput;"
    ),
    (
        "				meshProps->maxMeshPayloadAndSharedMemorySize = meshProps->maxMeshPayloadAndOutputMemorySize = payload + meshShared;",
        "				meshProps->maxMeshPayloadAndSharedMemorySize = payload + meshShared;\n"
        "				meshProps->maxMeshPayloadAndOutputMemorySize = payload + meshOutput;"
    ),
)


def patched_source(source: str) -> str:
    for old, new in REPLACEMENTS:
        if source.count(old) != 1:
            raise ValueError("Expected exactly one upstream mesh-budget anchor: " + old)
        source = source.replace(old, new, 1)
    return source


def git_blob(data: bytes) -> str:
    return hashlib.sha1(b"blob " + str(len(data)).encode("ascii") + bytes([0]) + data).hexdigest()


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
    print("MoltenVK mesh budget: 32768 - 8200 = 24568 bytes; LDS 16384, output 8184.")


if __name__ == "__main__":
    main()