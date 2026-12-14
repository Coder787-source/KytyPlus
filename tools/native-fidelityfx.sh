#!/usr/bin/env bash
set -euo pipefail
# Fetch SDK tooling only; no game sources/assets. Both source revisions pinned.
COMMUNITY=0e91ca1ef78f5a521455736b812b310f4cd65c5a
AMD=7539ae8b6568ad29ed78a753404351daf3b5cca7
fetch_sparse() {
    local repo="$1" commit="$2" dest="$3" subtree="$4"
    if [[ ! -d "$dest/.git" ]]; then
        mkdir -p "$dest"
        git -C "$dest" init -q
        git -C "$dest" remote add origin "$repo"
        git -C "$dest" sparse-checkout init --cone
        git -C "$dest" sparse-checkout set "$subtree"
        git -C "$dest" -c protocol.version=2 fetch --depth=1 --filter=blob:none origin "$commit"
        git -C "$dest" checkout --detach -q FETCH_HEAD
    fi
    test "$(git -C "$dest" rev-parse HEAD)" = "$commit"
}
root="$(cd "$(dirname "$0")/.." && pwd)"
mode="$1"
work="$2"
mkdir -p "$work"
work="$(cd "$work" && pwd)"
fetch_sparse https://github.com/JonathanDC64/Soulbrandt.git "$COMMUNITY" "$work/community" tools/ffx
fetch_sparse https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK.git "$AMD" "$work/sdk" Kits/FidelityFX
case "$mode" in
    shaders)
        python3 -I "$work/community/tools/ffx/prepare.py" \
          --kit "$work/sdk/Kits/FidelityFX" --out "$work/ffx-out" \
          --dxc "$(command -v dxc)" --spirv-cross "$(command -v spirv-cross)"
        test -n "$(find "$work/ffx-out/gen" -name '*permutations.h' -print -quit)"
        ;;
    macos)
        gen="$(cd "$3" && pwd)"
        install_dir="$(cd "$4" && pwd)"
        moltenvk="$install_dir/libMoltenVK.dylib"
        app="$install_dir/KytyPlus.app"
        test -f "$moltenvk"
        test -d "$app/Contents/MacOS"
        lipo "$moltenvk" -verify_arch x86_64
        # Link to the same MoltenVK implementation SDL loads, not a second
        # Vulkan loader. Patch the pinned external build recipe only.
        python3 - "$work/community/tools/ffx/CMakeLists.txt" <<'PY'
from pathlib import Path
import sys
p=Path(sys.argv[1])
s=p.read_text()
start=s.index("function(ffx_mac_loader target)")
end=s.index("endfunction()",start)+len("endfunction()")
s=s[:start]+"""function(ffx_mac_loader target)
  set_target_properties(@D@{target} PROPERTIES
    INSTALL_RPATH "@loader_path;@loader_path/../Frameworks"
    BUILD_WITH_INSTALL_RPATH ON)
endfunction()""".replace("@D@","$")+s[end:]
p.write_text(s)
PY
        cmake -S "$work/community/tools/ffx" -B "$work/build" -G Ninja \
          -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=x86_64 \
          -DCMAKE_OSX_DEPLOYMENT_TARGET=13.3 \
          -DVulkan_INCLUDE_DIR="$root/3rdparty/Vulkan-Headers/include" \
          -DVulkan_LIBRARY="$moltenvk" \
          -DFFX_KIT="$work/sdk/Kits/FidelityFX" -DFFX_GEN_DIR="$gen"
        cmake --build "$work/build" --target amd_fidelityfx_framegeneration_vk --parallel 3
        lib="$work/build/libamd_fidelityfx_framegeneration_vk.dylib"
        lipo "$lib" -verify_arch x86_64
        old="$(otool -L "$lib" | awk '/libMoltenVK[.]dylib/{print $1;exit}')"
        test -n "$old"
        if [[ "$old" != '@rpath/libMoltenVK.dylib' ]]; then
            install_name_tool -change "$old" '@rpath/libMoltenVK.dylib' "$lib"
        fi
        calls="$(nm -gU "$lib" | awk '$2=="T"{print $3}' | sed 's/^_//' | sort | tr '\n' ' ')"
        test "$calls" = 'ffxConfigure ffxCreateContext ffxDestroyContext ffxDispatch ffxQuery '
        codesign --force --sign - --timestamp=none "$lib"
        install -m 755 "$lib" "$install_dir/$(basename "$lib")"
        install -m 755 "$lib" "$app/Contents/Frameworks/$(basename "$lib")"
        install -d "$app/Contents/Resources/licenses"
        install -m 644 "$root/3rdparty/fidelityfx-2.4.0-api/"LICENSE*.txt "$app/Contents/Resources/licenses/"
        codesign --force --sign - --timestamp=none "$app"
        codesign --verify --deep --strict "$app"
        otool -L "$install_dir/$(basename "$lib")"
        ;;
    *) echo "Unknown mode: $mode" >&2; exit 2;;
esac
