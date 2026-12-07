#!/usr/bin/env bash
# Bundle the released fallback and the pinned mesh-capable MoltenVK driver.
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
: "${RUNNER_TEMP:?RUNNER_TEMP must be set}"
: "${MOLTENVK_VERSION:?MOLTENVK_VERSION must be set}"
: "${MOLTENVK_SHA256:?MOLTENVK_SHA256 must be set}"

# Validate all pinned source transformations and the 32 KiB mesh-memory arithmetic
# before downloading dependencies or starting the expensive MoltenVK build.
python3 tests/test_moltenvk_mesh_pipeline.py
python3 tests/test_spirv_cross_mesh_position.py
python3 tests/test_moltenvk_mesh_budget.py "${CXX:-clang++}"

archive="$RUNNER_TEMP/MoltenVK-macos.tar"
package="$RUNNER_TEMP/MoltenVK"
curl --fail --location --retry 3 \
  --output "$archive" \
  "https://github.com/KhronosGroup/MoltenVK/releases/download/$MOLTENVK_VERSION/MoltenVK-macos.tar"
echo "$MOLTENVK_SHA256  $archive" | shasum -a 256 --check
tar -xf "$archive" -C "$RUNNER_TEMP"
install -m 755 \
  "$package/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib" \
  _Build/macos/install/libMoltenVK.dylib
install -m 644 "$package/LICENSE" _Build/macos/install/LICENSE.MoltenVK
codesign --force --sign - --timestamp=none _Build/macos/install/libMoltenVK.dylib

revision=b93bdef3e3a218a2a670c9a25f65682967ebdc85
mesh_dir="$RUNNER_TEMP/MoltenVK-mesh-$revision"
rm -rf "$mesh_dir"
mkdir -p "$mesh_dir"
git -C "$mesh_dir" init
git -C "$mesh_dir" remote add origin https://github.com/KhronosGroup/MoltenVK.git
git -C "$mesh_dir" fetch --no-tags --depth=1 origin "$revision"
git -C "$mesh_dir" checkout --detach FETCH_HEAD
if [[ "$(git -C "$mesh_dir" rev-parse HEAD)" != "$revision" ]]; then
  echo "Unexpected MoltenVK revision" >&2
  exit 1
fi
python3 scripts/patch_moltenvk_mesh_budget.py "$mesh_dir"
python3 scripts/patch_moltenvk_mesh_pipeline.py "$mesh_dir"
git -C "$mesh_dir" diff --check

# Keep MoltenVK's pinned SPIRV-Cross revision to avoid unrelated API and Cereal
# serialization changes. Apply the two mesh-position fixes on that exact revision.
spirv_cross_revision=6c09849fe88c48eaed08413aa022aaa136a3a057
spirv_cross_dir="$RUNNER_TEMP/SPIRV-Cross-mesh-$spirv_cross_revision"
rm -rf "$spirv_cross_dir"
mkdir -p "$spirv_cross_dir"
git -C "$spirv_cross_dir" init
git -C "$spirv_cross_dir" remote add origin https://github.com/KhronosGroup/SPIRV-Cross.git
git -C "$spirv_cross_dir" fetch --no-tags --depth=1 origin "$spirv_cross_revision"
git -C "$spirv_cross_dir" checkout --detach FETCH_HEAD
if [[ "$(git -C "$spirv_cross_dir" rev-parse HEAD)" != "$spirv_cross_revision" ]]; then
  echo "Unexpected SPIRV-Cross revision" >&2
  exit 1
fi
python3 scripts/patch_spirv_cross_mesh_position.py "$spirv_cross_dir"
git -C "$spirv_cross_dir" diff --check

(
  cd "$mesh_dir"
  ./fetchDependencies --macos --spirv-cross-root "$spirv_cross_dir"
  test -f External/SPIRV-Cross/spirv_msl.cpp
  grep -Fq "options.vertex.fixup_clipspace && builtin == BuiltInPosition" External/SPIRV-Cross/spirv_msl.cpp
  grep -Fq "has_decoration(orig_var, DecorationBuiltIn)" External/SPIRV-Cross/spirv_msl.cpp
  make macos
)

install_dir="_Build/macos/install"
app="$install_dir/KytyPlus.app"
frameworks="$app/Contents/Frameworks"
driver="$mesh_dir/Package/Latest/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib"
test -f "$driver"
lipo "$driver" -verify_arch x86_64
mv "$install_dir/libMoltenVK.dylib" "$install_dir/libMoltenVK-1.4.2.dylib"
install -m 755 "$driver" "$install_dir/libMoltenVK.dylib"
install -m 644 "$mesh_dir/LICENSE" "$install_dir/LICENSE.MoltenVK-mesh"
codesign --force --sign - --timestamp=none "$install_dir/libMoltenVK.dylib"
mkdir -p "$frameworks"
install -m 755 "$install_dir/libMoltenVK.dylib" "$frameworks/libMoltenVK.dylib"
install -m 755 "$install_dir/libMoltenVK-1.4.2.dylib" "$frameworks/libMoltenVK-1.4.2.dylib"
codesign --force --sign - --options runtime --entitlements src/macos_jit.entitlements "$app/Contents/MacOS/kyty_emulator"
codesign --force --sign - --timestamp=none --preserve-metadata=entitlements,requirements,flags "$app"
codesign --verify --strict "$app/Contents/MacOS/kyty_emulator"
codesign --verify --strict "$frameworks/libMoltenVK.dylib"
codesign --verify --strict "$install_dir/libMoltenVK-1.4.2.dylib"
printf '%s\n' 'MoltenVK mesh PR #2842 b93bdef3e3a218a2a670c9a25f65682967ebdc85; 32 KiB profile: 16384-byte LDS, 8184-byte output, 8200-byte staging; mesh topology/cull/fill state fix; SPIRV-Cross 6c09849 standalone Position Y-flip and conditional clip-space Z fixup. Experimental; Apple Silicon gameplay validation pending; 1.4.2 fallback included.' > "$install_dir/MOLTENVK_VERSION.txt"

