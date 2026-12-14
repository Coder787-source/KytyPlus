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
        app="$install_dir/KytyPlus.app"
        test -d "$app/Contents/MacOS"
        python3 "$root/tools/prepare-native-fidelityfx.py" \
          "$work/community/tools/ffx" "$work/sdk/Kits/FidelityFX"
        for backend in moltenvk kosmickrisp; do
            if [[ "$backend" == moltenvk ]]; then
                loader="$install_dir/libMoltenVK.dylib"
                name=libamd_fidelityfx_framegeneration_vk.dylib
                deployment_target=13.3
            else
                loader="$install_dir/libvulkan.dylib"
                name=libamd_fidelityfx_framegeneration_kosmickrisp_vk.dylib
                deployment_target=26.0
            fi
            test -f "$loader"
            lipo "$loader" -verify_arch x86_64
            build="$work/build-$backend"
            cmake -S "$work/community/tools/ffx" -B "$build" -G Ninja \
              -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=x86_64 \
              -DCMAKE_OSX_DEPLOYMENT_TARGET="$deployment_target" \
              -DVulkan_INCLUDE_DIR="$root/3rdparty/Vulkan-Headers/include" \
              -DVulkan_LIBRARY="$loader" -DFFX_FG_SWAPCHAIN=OFF \
              -DFFX_KIT="$work/sdk/Kits/FidelityFX" -DFFX_GEN_DIR="$gen"
            cmake --build "$build" --target amd_fidelityfx_framegeneration_vk --parallel 3
            lib="$build/libamd_fidelityfx_framegeneration_vk.dylib"
            lipo "$lib" -verify_arch x86_64
            loader_name="$(basename "$loader")"
            # The file may be named libvulkan.dylib while its LC_ID_DYLIB is
            # @rpath/libvulkan.1.dylib. Use the linked library's actual install ID.
            old="$(otool -arch x86_64 -D "$loader" | sed -n '2p' | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')"
            test -n "$old"
            linked="$(otool -arch x86_64 -L "$lib")"
            if ! grep -Fq -- "$old (compatibility version " <<< "$linked"; then
                echo "::error::Provider does not reference the selected loader install ID: $old" >&2
                exit 1
            fi
            if [[ "$old" != "@rpath/$loader_name" ]]; then
                install_name_tool -change "$old" "@rpath/$loader_name" "$lib"
            fi
            install_name_tool -id "@rpath/$name" "$lib"
            # Each provider must depend on its selected implementation alone.
            deps="$(otool -arch x86_64 -L "$lib" | tail -n +2)"
            if ! grep -Fq -- "@rpath/$loader_name (compatibility version " <<< "$deps"; then
                echo "::error::Provider loader dependency was not normalized to @rpath/$loader_name" >&2
                exit 1
            fi
            if [[ "$backend" == kosmickrisp ]] && grep -q 'libMoltenVK[.]dylib' <<< "$deps"; then
                echo "::error::KosmicKrisp provider unexpectedly links MoltenVK" >&2
                exit 1
            fi
            calls="$(nm -gU "$lib" | awk '$2=="T"{print $3}' | sed 's/^_//' | sort | tr '\n' ' ')"
            test "$calls" = 'ffxConfigure ffxCreateContext ffxDestroyContext ffxDispatch ffxQuery kytyFfxVulkanInstanceProcAddr '
            codesign --force --sign - --timestamp=none "$lib"
            install -m 755 "$lib" "$install_dir/$name"
            install -m 755 "$lib" "$app/Contents/Frameworks/$name"
            codesign --verify --strict "$install_dir/$name"
            codesign --verify --strict "$app/Contents/Frameworks/$name"
            otool -L "$install_dir/$name"
        done
        install -d "$app/Contents/Resources/licenses"
        install -m 644 "$root/3rdparty/fidelityfx-2.4.0-api/"LICENSE*.txt "$app/Contents/Resources/licenses/"
        codesign --force --sign - --timestamp=none "$app"
        codesign --verify --deep --strict "$app"
        ;;
    *) echo "Unknown mode: $mode" >&2; exit 2;;
esac
