#!/usr/bin/env bash
# Reuse the already pinned shadPS4 package's Vulkan loader and Mesa ICD.
# Never advertise an arm64-only driver to the x86_64 emulator.
set -euo pipefail
install_dir="${1:?usage: bundle_kosmickrisp_macos.sh install-directory}"
app="$install_dir/KytyPlus.app"
frameworks="$app/Contents/Frameworks"
resources="$app/Contents/Resources"
for lib in libvulkan.dylib libvulkan_kosmickrisp.dylib; do
  if [[ ! -s "$install_dir/$lib" ]] || ! lipo "$install_dir/$lib" -verify_arch x86_64; then
    echo "::error::KosmicKrisp backend required for v7.3 macOS packages; missing x86_64 library: $lib"
    exit 1
  fi
done
test -s "$install_dir/libMoltenVK.dylib"
test -s "$install_dir/kosmickrisp_mesa_icd.json"
mkdir -p "$frameworks" "$resources"
test -s "$frameworks/libMoltenVK.dylib"
python3 - "$install_dir" <<'PY'
import json
import pathlib
import sys

root = pathlib.Path(sys.argv[1])
source = json.loads((root / "kosmickrisp_mesa_icd.json").read_text())
icd = source["ICD"]
# Preserve the upstream API version rather than advertising an invented version.
assert isinstance(icd["api_version"], str) and icd["api_version"]
icd["library_path"] = "./libvulkan_kosmickrisp.dylib"
(root / "kyty_kosmickrisp.json").write_text(json.dumps(source, indent=2) + "\n")
molten = {"file_format_version": "1.0.0", "ICD": {
    "library_path": "./libMoltenVK.dylib", "api_version": "1.3.0",
    "is_portability_driver": True}}
(root / "kyty_moltenvk.json").write_text(json.dumps(molten, indent=2) + "\n")
PY
for lib in libvulkan.dylib libvulkan_kosmickrisp.dylib; do
  codesign --force --sign - --timestamp=none "$install_dir/$lib"
  install -m 755 "$install_dir/$lib" "$frameworks/$lib"
  codesign --verify --strict "$frameworks/$lib"
  otool -L "$frameworks/$lib"
done
# Frameworks is a nested-code directory: unsigned JSON there makes codesign
# reject the app. Put manifests in Resources and resolve the ICD paths relative
# to each manifest (the standalone distribution keeps its own root manifests).
python3 - "$install_dir" "$resources" <<'PY'
import json
import pathlib
import sys

root, resources = map(pathlib.Path, sys.argv[1:])
for name, library in (
    ("kyty_kosmickrisp.json", "libvulkan_kosmickrisp.dylib"),
    ("kyty_moltenvk.json", "libMoltenVK.dylib"),
):
    manifest = json.loads((root / name).read_text())
    manifest["ICD"]["library_path"] = "../Frameworks/" + library
    target = resources / name
    target.write_text(json.dumps(manifest, indent=2) + "\n")
    target.chmod(0o644)
    for location in (root / name, target):
        icd = json.loads(location.read_text())["ICD"]
        binary = (location.parent / icd["library_path"]).resolve(strict=True)
        if binary.name != library or not binary.is_file() or binary.stat().st_size == 0:
            raise RuntimeError(f"{location}: invalid ICD library {binary}")
        print(f"{location}: verified ICD path {binary}")
PY
# Keep upstream provenance separate from KytyPlus code.
printf '%s\n' 'KosmicKrisp and Vulkan Loader: shadPS4 v.0.18.0 macOS release, SHA256 3543e255e2c9bad792ff77000f251493c9af3b32fef7ce5dab3a40906b403fed. Mesa: https://gitlab.freedesktop.org/mesa/mesa ; Vulkan Loader: https://github.com/KhronosGroup/Vulkan-Loader ; packaging: https://github.com/shadexternals/mesa-kosmickrisp' > "$install_dir/KOSMICKRISP_SOURCE.txt"
codesign --force --sign - --timestamp=none --preserve-metadata=entitlements,requirements,flags "$app"
codesign --verify --strict "$app"
