#!/usr/bin/env bash
# Reuse the already pinned shadPS4 package's Vulkan loader and Mesa ICD.
# Never advertise an arm64-only driver to the x86_64 emulator.
set -euo pipefail
install_dir="${1:?usage: bundle_kosmickrisp_macos.sh install-directory}"
app="$install_dir/KytyPlus.app"
frameworks="$app/Contents/Frameworks"
for lib in libvulkan.dylib libvulkan_kosmickrisp.dylib; do
  if [[ ! -s "$install_dir/$lib" ]] || ! lipo "$install_dir/$lib" -verify_arch x86_64; then
    echo "::warning::KosmicKrisp backend unavailable for x86_64; keeping direct MoltenVK"
    exit 0
  fi
done
test -s "$install_dir/libMoltenVK.dylib"
test -s "$install_dir/kosmickrisp_mesa_icd.json"
mkdir -p "$frameworks"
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
for manifest in kyty_kosmickrisp.json kyty_moltenvk.json; do
  install -m 644 "$install_dir/$manifest" "$frameworks/$manifest"
done
# Preserve the upstream package's license/notice files when provided; do
# not present the Mesa driver as KytyPlus code.
printf '%s\n' 'KosmicKrisp and Vulkan Loader: shadPS4 v.0.18.0 macOS release, SHA256 3543e255e2c9bad792ff77000f251493c9af3b32fef7ce5dab3a40906b403fed. Mesa: https://gitlab.freedesktop.org/mesa/mesa ; Vulkan Loader: https://github.com/KhronosGroup/Vulkan-Loader ; packaging: https://github.com/shadexternals/mesa-kosmickrisp' > "$install_dir/KOSMICKRISP_SOURCE.txt"
codesign --force --sign - --timestamp=none --preserve-metadata=entitlements,requirements,flags "$app"
codesign --verify --strict "$app"
