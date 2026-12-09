# KytyPlus

> [!IMPORTANT]
> **Development has resumed.** I have returned to active development of KytyPlus, and the project will remain active for the foreseeable future. Update frequency will vary depending on how much free time I have available: some updates may arrive quickly, while others may take longer. There is no fixed release schedule, but development is continuing.

[![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20macOS%20%7C%20Linux-0078D4.svg)](#system-requirements)
[![Status](https://img.shields.io/badge/status-Early%20Development-blue.svg)](#current-status)
[![License](https://img.shields.io/badge/license-GPL--2.0-blue.svg)](LICENSE)

**KytyPlus** is a KytyPS5-based PlayStation 5 emulator for **Windows, macOS, and Linux**. This repository is a
standalone project derived from [KytyPS5](https://github.com/KytyPS5/KytyPS5) (itself based on
[Kyty](https://github.com/InoriRus/Kyty)), with additional work focused on **iGPU optimization**,
**build stability**, and a **unified PS4/PS5 dispatch** (iGPU status: first real-game result achieved; see [iGPU status](#igpu-status)).

> [!CAUTION]
> **Early-development software.** Many games still crash, hang, black-screen, or render incorrectly.
> “Boots further” is not the same as “playable.” Do not expect AAA titles to run well.

For installation, game setup, and troubleshooting, see the [KytyPlus Wiki](https://github.com/Coder787-source/KytyPlus/wiki).

## 🚨 WE NEED GAME TESTERS 🚨

KytyPlus has a validated PKG/PFS parser, a strict ELF loader, and working SDL controller mapping. The infrastructure works. **The only thing missing is game results.**

If you have a decrypted PS4 or PS5 game file (eboot.bin/ELF, or .PKG):
1. Download the [latest release](https://github.com/Coder787-source/KytyPlus/releases).
2. Load your game via the GUI.
3. If it crashes, click the **Share Log** button in the log viewer or screenshot the log.
4. [Submit a new Issue](https://github.com/Coder787-source/KytyPlus/issues) and paste the log(or add the screenshot).

**You don't need to be a developer. You just need to have a game file. Every report helps.**

## See it in action

Video of **Dead Cells booting to the main menu** on KytyPlus v1.8 (i7-9700K, RTX 4060 Ti, external HDD).
Tested and recorded by **@CorpseSlayer** — full report and system specs in [KytyPlus issue #3](https://github.com/Coder787-source/KytyPlus/issues/3).

[▶ Watch on YouTube](https://www.youtube.com/watch?v=1vXa9zByq68) (CC-BY 4.0 — reuse with credit to @CorpseSlayer)
[▶ Watch on Google Drive](https://drive.google.com/file/d/1_7IoA9B2iV-H1VUGtYyxEGiN6PYI2vbu/view?pli=1)

> Footage of a commercial game reaching menu — the project's first confirmed [boot-to-menu result](COMPATIBILITY.md). Past-menu state has not been tested.

---

## Disclaimers

### Affiliation and trademarks

- KytyPlus is **not affiliated with, endorsed by, or connected to** Sony Interactive Entertainment,
  PlayStation, or any Sony subsidiary.
- “PlayStation,” “PS5,” and related marks are trademarks of their respective owners.
- This project is an independent community emulator.

### Legal use only

- KytyPlus **does not include** games, game dumps, or Sony system firmware.
- Use **only** game files you have obtained **legally**.
- Do **not** ask maintainers for piracy links, firmware dumps, or copyrighted `sce_module` SPRXs.
- Distributing copyrighted dumps or firmware with this software is **illegal**.

### No warranty

- Provided **as-is**, without warranty of any kind.
- Builds may break saves, drivers, or performance expectations. Use at your own risk.
- Binary releases must remain accompanied by (or clearly linked to) the corresponding **source**
  under **GPL-2.0**.

### What this project is / is not

| Is | Is not |
|----|--------|
| A compatibility-oriented KytyPS5 derivative | An official Sony product |
| iGPU optimization + unified PS4/PS5 dispatch | A claim that games are “fixed” or playable |
| Windows / macOS / Linux + Vulkan focused | A finished, stable emulator |
| Tester-oriented (logs welcome) | A place to request illegal files |

---

## Current status

Windows, macOS, and Linux. Vulkan 1.3 required (MoltenVK on macOS).

Upstream KytyPS5 can already boot a range of 2D/3D titles (UE4/5, Unity, custom engines). KytyPlus
inherits that capability and adds an optimization/tooling layer on top — see the
"Features exclusive to KytyPlus" section below for what's genuinely new.

### Features exclusive to KytyPlus

These are **not** in upstream Kyty or KytyPS5. Each is implemented and compiled; the first group is
wired into a live code path, the second is mechanism only. Game-level benefit is **not yet
validated** on real hardware — that is what testers are for.

**Fully wired, validated where noted:**

- **Shader / pipeline disk cache** — compiled Vulkan pipelines persist to `_PipelineCache/<TitleID>.bin` and reload on subsequent launches, skipping work for shaders that haven’t changed. A compatibility check rejects stale caches. *(First in the PS5 scene. Game-level benefit unvalidated.)*
- **Configurable present mode** — VSync / Mailbox / Immediate, selected in the launcher and applied when the swapchain is created, with a fallback to a mode the surface actually offers. *(First in the PS5 scene.)*
- **PKG package parser + full PFS filesystem parser** — parses Sony `.pkg` package files (PS4/PS5 digital games / updates) via `--install-pkg`, extracts the inner PFS image, then walks the full filesystem (PFS superblock, D32/S32/S64 inodes, directory enumeration, indirect block traversal, PFSC/zlib decompression). *(First in the PS5 scene.)*
- **Install .PKG GUI buttons** — "Install Package (.pkg)" buttons in the launcher, so users no longer need the command line to install. Fixes the discoverability gap where users previously couldn't find the install path.
-  **Unified PS4/PS5 dispatch** — auto-detects PS4 vs PS5 from the game ELF and dispatches PS4 titles to an embedded **shadPS4** subprocess, reparenting its window into KytyPlus with unified saves.

**Implemented; validated only as mechanism / spec, not on real games or hardware:**

- **FSR 1.0 upscaler** — edge-adaptive spatial upscaling (EASU + RCAS) implemented in
  `src/graphics/presentation/fsrUpscaler.cpp`, selectable in the launcher (method + sharpness). The
  code compiles and the setting round-trips, but the present path does not call it yet, so frames
  are scaled by the swapchain blit instead. *(Not in effect until it is wired.)*
- **Present filter and aspect ratio** — `present_filter` (Nearest / Linear / Cubic) and
  `aspect_ratio` (Stretch / 16:9 / 4:3 / Integer) parse, persist and appear in the launcher;
  `GetPresentFilter()` and `GetAspectRatio()` still have no callers in the graphics code.
- **iGPU auto-optimization** — detects integrated GPUs (e.g. Radeon 780M-class) via the Vulkan
  device type and applies the iGPU defaults: a texture LOD bias and present-mode adjustments. It
  deliberately leaves the user's FSR choice alone (`ApplyIgpuDefaults` in
  `src/common/emulatorConfig.cpp`). `force_igpu_mode` lets you opt in on a discrete GPU for testing.
  *(First PS5 emulator to focus on iGPU optimization. Game-level benefit unvalidated.)*
- **UMA heap detection** — detects unified-memory architectures (device-local + host-visible + host-coherent). Detection is live; the staging-bypass itself is not yet wired.
- **Bandwidth-aware adaptive LOD bias** — monitors frame timing and ramps texture LOD bias up under bandwidth pressure / down with headroom, invalidating stale samplers via a generation counter. *(First in the PS5 scene. Mechanism self-validatable; game-level benefit unvalidated.)*
- **MMIO bus + NVMe LLE foundation** — a real address-range router for memory-mapped devices (registered in the boot path) plus an NVMe controller rewritten as an `MmioDevice` talking to the real MMU. *(First LLE infrastructure in the PS5 scene. Not yet exercised by games — groundwork, not a working storage path.)*
- **Extended CPU instruction emulation** — software-emulates 15+ x86-64 instructions that fault on hosts lacking them (RDTSC/RDTSCP, CPUID hypervisor leaves, XGETBV/XSETBV, RDMSR/WRMSR, RDPMC/RDPRU/RDPID, CLZERO, WBINVD/INVD, MWAIT, descriptor-table/status-word ops). *(Extends upstream’s MONITORX/MWAITX + SSE4a + SHA-NI baseline. Strictly additive, no-regression.)*
- **EXIT diagnostics** — 24 highest-impact unimplemented-path guards upgraded from raw condition strings to descriptive messages, so tester crash logs say what opcode/register/syscall was missing. *(No-regression.)*
- **Config validation** — case-insensitive parsing, deprecated names transparently migrated (e.g. `Fsr31` → `Fsr1`), invalid values rejected with a clear log message.
> [!NOTE]
> All of the above are implemented and compiled. The first group is wired into a live code path;
> the second group is mechanism only and not in effect yet. Game-level benefit is **not yet
> verified** either way. That’s why we need testers to be able to test these
> features, so that together, we can build a better emulator.

Compatibility is still **early**. A title that no longer hits one known crash will often hit the
next unimplemented feature. Always test with a **fresh build** and attach logs when reporting.
> Help test KytyPlus: [share your results](https://github.com/Coder787-source/KytyPlus/discussions/2)
> or [file a compatibility report](https://github.com/Coder787-source/KytyPlus/issues/new?template=compatibility.yml).
> Browse existing results in the [compatibility list](COMPATIBILITY.md).
>
> **Have a question or need help (config, a game not booting)?** Open an issue —
> it's not just for bug reports. I read every one and reply. Questions are welcome, even if it's
> just "how do I map my controller" or "does this work on my GPU." Better to ask than guess.

---

## iGPU status

This project started on an integrated-GPU machine, so several defaults and allocator choices were
made **with iGPUs / UMA in mind**. That design intent now has a first real result behind it.

### First confirmed real-game run on an iGPU

*Silent Hill 2 Remake* (PPSA08709, UE5, PS5-native) — AMD **Radeon 840M** iGPU (512 MB),
Ryzen AI 5 340, shared system memory (15.2 GB), 1280×800 display, windowed at 1166×656.
Multi-minute session on a dev build (post-v3.4).

**What was observed:**

- **Rendering correctness:** the game's first interactive screen (content-warning / title flow)
  draws with **no visible graphical glitches** — crisp text, correct layout, working QR code,
  no corruption or garbling anywhere in the frame.
- **Presentation:** the game allocates and renders native 3840×2160 buffers; the presenter scales
  them into the 1166×656 window with a single filtered blit. The present path is stable end-to-end.
- **Stability:** 4,088 frames and ~149,000 GPU submits over a ~4-minute session with **zero GPU
  hangs, zero device losses, zero crashes**, ending in a clean exit — no Windows driver reset
  (TDR) was triggered at any point.
- **Performance:** **~3.9 FPS.** Expected for an early HLE emulator driving a 2024 AAA UE5 title
  on an entry-level iGPU — the title is not playable yet. This figure is from the warning screen;
  deeper gameplay is untested and likely heavier.
- **Audio / controller input:** not evaluated in this session.
- **Known visual limitation waiting ahead:** one UE5 volumetric (fog) compute pass is currently
  skipped to contain a GPU hang on this APU — volumetric/fog effects will look wrong in gameplay
  until that pass is implemented properly. A storage-image atomic feature guard is also active.
  Both are emulator-side workarounds; no game files are modified.

This is a **correctness milestone, not a playability claim**: geometry, text, compute and the
full present pipeline demonstrably work on shared-memory iGPU hardware; performance is the next
frontier. The session was ended manually at the warning screen, so the title **could boot
farther, but that is untested** — nothing in the observed run suggested a wall right behind
it. See [COMPATIBILITY.md](COMPATIBILITY.md).

If you have an **iGPU system** (e.g. Radeon 780M, Intel Arc iGPU) **and legally obtained game dumps**,
a boot/menu report with logs and a rig description is still extremely valuable — one data point
does not establish a pattern. Please share it in
[discussions](https://github.com/Coder787-source/KytyPlus/discussions/2) or as a
[compatibility report](https://github.com/Coder787-source/KytyPlus/issues/new?template=compatibility.yml).

## Press / Coverage

### KytyPlus

- **GameGaz** (大人のためのゲーム講座, JP) — has tracked KytyPlus releases since v1.9:
  - [GameGaz Daily 2026.8.16](https://gamegaz.com/2026081645948) — KytyPlus v2.7 (iGPU auto-detection, unified PS4/PS5 dispatch)
  - [GameGaz Daily 2026.8.3](https://gamegaz.com/2026080345888/) — KytyPlus v2.0 (enhanced caching)

### Upstream KytyPS5

These links cover the *upstream* KytyPS5 project (the lineage KytyPlus is derived from), not
KytyPlus itself. Listed for context only.

- [GameGaz Daily 2026.8.4](https://gamegaz.com/2026080445890/) — KytyPS5 2026-08-03-e8752ac

> Coverage links are external and not affiliated with this project. They are listed for community
> reference only.
---

## Screenshots
Screenshots below are from KytyPlus illustrate early boot capability — not KytyPlus
playability guarantees.

### Silent Hill 2 Remake (PPSA08709):first rendered run on an iGPU

Boot progression on an **AMD Radeon 840M** (512 MB, shared memory), pure HLE, farthest
documented result for this title in the PS5 emulation scene (upstream baseline: crash at
boot/splash on discrete GPUs: [KytyPS5 #210](https://github.com/KytyPS5/KytyPS5/issues/210)).
Game:Konami Digital Entertainment / Bloober Team  shown here for interoperability
documentation only.

<table align="center">
  <tr>
    <td align="center">
      <strong>Unreal Engine Logo</strong><br>
      <img src="docs/screenshots/sh2-01-konami.png" width="300" alt="KONAMI splash on KytyPlus">
    </td>
    <td align="center">
      <strong>Bloober Team</strong><br>
      <img src="docs/screenshots/sh2-02-bloober.png" width="300" alt="Bloober Team logo on KytyPlus">
    </td>
  </tr>
  <tr>
    <td align="center">
      <strong>Konami Logo</strong><br>
      <img src="docs/screenshots/sh2-03-unreal.png" width="300" alt="Unreal Engine logo on KytyPlus">
    </td>
    <td align="center">
      <strong>Content-warning screen</strong><br>
      <img src="docs/screenshots/sh2-04-warning.png" width="300" alt="Silent Hill 2 content-warning screen on KytyPlus">
    </td>
  </tr>
</table>


---

## System requirements

### Runtime

- Windows 10 (1803+) or Windows 11, **64-bit** (Vulkan 1.3)
- CPU: x86-64
- macOS 12+ (Vulkan 1.3 via MoltenVK)
- Linux (Vulkan 1.3)
- GPU: **Vulkan 1.3** capable, with current drivers (AMD / NVIDIA / Intel)
- RAM: 16 GB minimum; **32 GB recommended** (especially on iGPU / UMA systems)

### What you need to run a game

- A **legally obtained** dumped game or demo directory, typically containing:
  - `eboot.bin` (Prospero ELF; sometimes named `.elf`)
  - Supporting files (`sce_sys`, data folders, etc. as required by the title)
- KytyPlus expects **Prospero / FreeBSD-OSABI** ELFs. Generic homebrew SDK ELFs with System V OSABI
  are often rejected (`elf is not valid` / `EI_OSABI != ELFOSABI_FREEBSD`).

---
> **Important:** Before using KytyPlus, please read our [Legal Disclaimer](./DISCLAIMER.md) regarding trademarks and the legal acquisition of guest system files.

## Install options

### Option A — Download a Release build (testers)

1. Open the repository **Releases** page.
2. Download the latest install zip (full `_Build/windows/install` tree — **not** a lone `.exe`).
3. Extract somewhere writable (example: `C:\KytyPlus\`).
4. Run `kyty_launcher.exe` or `kyty_emulator.exe` as described in [Running](#running).

> [!IMPORTANT]
> Under GPL-2.0, redistributed binaries must be paired with corresponding source availability.
> Prefer official project Releases that point at a git tag/commit.

### Option B — Build from source

#### Windows

##### Build dependencies

| Dependency | Notes |
|------------|--------|
| Git | Submodules required |
| CMake 3.19+ | On PATH |
| Ninja | On PATH |
| Visual Studio 2022 or Build Tools | **Desktop C++** + **C++ Clang tools for Windows** (`clang-cl`) |
| Qt 6 (MSVC 2022 64-bit) | Widgets, Network, Concurrent (e.g. `C:\Qt\6.10.3\msvc2022_64`) |
| Vulkan SDK | Provides `glslangValidator` (required at configure time) |

`cl.exe` alone is **not** supported — use **`clang-cl`**.

##### Configure and build

Open an **x64 Native Tools / Developer** shell for VS 2022, then:

```powershell
cd C:\path\to\KytyPlus

git submodule update --init --recursive

cmake -S . -B _Build/windows -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_C_COMPILER=clang-cl `
  -DCMAKE_CXX_COMPILER=clang-cl `
  -DCMAKE_PREFIX_PATH="C:/Qt/6.10.3/msvc2022_64"

cmake --build _Build/windows --target launcher
cmake --install _Build/windows --prefix _Build/windows/install
```

Replace the Qt path with your installed version. After a successful install you should have:

```text
_Build\windows\install\kyty_launcher.exe
_Build\windows\install\kyty_emulator.exe
```

(plus Qt/runtime DLLs staged next to them)

#### Visual Studio Code

A CMake Tools setup lives in [`.vscode`](.vscode):

1. Install **CMake Tools** and **C/C++** extensions.
2. Set `CMAKE_PREFIX_PATH` in [`.vscode/settings.json`](.vscode/settings.json) to your Qt path.
3. Set `--game` in [`.vscode/launch.json`](.vscode/launch.json) for debugging.
4. Configure/build from an x64 VS developer environment.

#### macOS

Built and tested on **macOS 15** with **Xcode 26** and **Qt 6.10.3** (clang_64). macOS uses
**MoltenVK** to provide Vulkan 1.3; the CI build bundles `libMoltenVK.dylib` next to the binaries.

##### Build dependencies

| Dependency | Notes |
|------------|--------|
| Git | Submodules required |
| CMake 3.19+ | On PATH |
| Ninja | `brew install ninja` |
| Xcode 26 (clang++) | Command Line Tools or full Xcode |
| Qt 6 (clang_64) | Widgets, Network, Concurrent (e.g. `~/Qt/6.10.3/macos`) |
| glslang | `brew install glslang` (provides `glslangValidator`) |
| MoltenVK | Optional at build time; required at **runtime**. CI bundles v1.4.2 |

##### Configure and build

```bash
cd /path/to/KytyPlus

git submodule update --init --recursive

cmake -S . -B _Build/macos -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=x86_64 \
  -DCMAKE_C_COMPILER=clang \
  -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_PREFIX_PATH="$HOME/Qt/6.10.3/macos"

cmake --build _Build/macos --target launcher
cmake --install _Build/macos --prefix _Build/macos/install
```

To run the built binaries, place `libMoltenVK.dylib` next to `kyty_emulator` (or install the
Vulkan SDK). After a successful install you should have:

```text
_Build/macos/install/launcher
_Build/macos/install/kyty_emulator
```

> [!NOTE]
> The CI build targets **x86_64** (`-DCMAKE_OSX_ARCHITECTURES=x86_64`). Apple Silicon users can
> run the x86_64 build under Rosetta 2; a native arm64 build is not yet provided by CI.

#### Linux

Built and tested on **Ubuntu 24.04** with **Clang** and **Qt 6.10.3** (linux_gcc_64). Vulkan 1.3
is provided by your system Mesa/NVIDIA drivers.

##### Build dependencies

```bash
sudo apt-get update
sudo apt-get install --no-install-recommends --yes \
  clang lld ninja-build cmake git \
  glslang-tools \
  libgl1-mesa-dev libwayland-dev wayland-protocols \
  libx11-dev libxext-dev libxcursor-dev libxfixes-dev \
  libxi-dev libxrandr-dev libxkbcommon-dev libxss-dev \
  libasound2-dev libpulse-dev libudev-dev libdbus-1-dev
```

Plus **Qt 6** (Widgets, Network, Concurrent), e.g. `~/Qt/6.10.3/gcc_64`.

##### Configure and build

```bash
cd /path/to/KytyPlus

git submodule update --init --recursive

cmake -S . -B _Build/linux -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang \
  -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_PREFIX_PATH="$HOME/Qt/6.10.3/gcc_64"

cmake --build _Build/linux --target launcher
cmake --install _Build/linux --prefix _Build/linux/install
```

After a successful install you should have:

```text
_Build/linux/install/launcher
_Build/linux/install/kyty_emulator
```

Qt plugins and shared libraries are staged under `_Build/linux/install/lib` and found via an
`$ORIGIN/lib` RPATH, so run the binaries from the install prefix directly.

---

## Running

Update GPU drivers before reporting graphics bugs.

### Graphical launcher

```powershell
.\_Build\windows\install\kyty_launcher.exe
```

1. Open global settings and add a folder that contains your dumped games.
2. The launcher searches recursively for directories with **`eboot.bin`**.
3. Select a game and run it.

### Command line

Game **directory** (loads `/app0/eboot.bin`):

```powershell
.\_Build\windows\install\kyty_emulator.exe --game "D:\Games\MyDump"
```

Specific **ELF** / `eboot.bin` (parent folder becomes `/app0`):

```powershell
.\_Build\windows\install\kyty_emulator.exe --game "D:\Games\MyDump\eboot.bin"
```

```powershell
.\_Build\windows\install\kyty_emulator.exe --game "D:\Games\MyDump\something.elf"
```

See all options:

```powershell
.\_Build\windows\install\kyty_emulator.exe --help
```

### Tips

- Keep dumps on a fast local disk; long paths and permission-locked folders cause avoidable pain.
- For bug reports, enable logging as needed and attach the **full** log, especially the final
  `--- Error ---` block and stack trace.
- iGPU / UMA systems: shared memory pressure is normal. **Note:** KytyPlus has **not yet been verified to boot or run on any integrated GPU** — iGPU-friendly defaults are by design intent, not confirmed behavior (see [iGPU status](#igpu-status)).

---

## Reporting bugs

1. Search existing issues first.
2. Include: game title, serial/title ID if known, KytyPlus commit or Release name, GPU/CPU/RAM, OS.
3. Attach the complete log file.
4. Describe exact steps (boot → menu → crash, etc.).

Expect crashes and incomplete features. Actionable reports with logs help more than “doesn’t work.”

---

## Contributing

- Prefer focused changes that build on Windows with the documented toolchain.
- Open an issue before large redesigns.
- Keep PRs reviewable; include tests when practical.

### Formatting

```powershell
python -m pip install pre-commit
python -m pre_commit install --install-hooks
```

Formats staged `.cpp`, `.h`, and `.inc` files under `src`.

### AI use

AI tools may be used for research and assistance. Contributors must review, understand, and test
everything they submit. Disclose meaningful AI involvement in pull requests. Unverified generated
dumps may be closed without review.

---

## Developer map

PS5 graphics are AMD RDNA 2–based. Useful reference:
[RDNA 2 ISA Guide (70648)](https://docs.amd.com/v/u/en-US/rdna2-shader-instruction-set-architecture).

| Area | Path |
|------|------|
| Shader decode / IR / SPIR-V | [`src/graphics/shader/recompiler`](src/graphics/shader/recompiler) |
| Guest GPU (Prospero) | [`src/graphics/guest_gpu`](src/graphics/guest_gpu) |
| Host Vulkan backend | [`src/graphics/host_gpu`](src/graphics/host_gpu) |
| Tests | [`tests`](tests) |

Renderer target: **Vulkan 1.3**.

---

## License and credits

KytyPlus is licensed under the
[GNU General Public License version 2](LICENSE) (`GPL-2.0-only`). KytyPlus builds on the
KytyPS5 codebase and incorporates work from the upstream projects and forks listed below.

### Upstream projects and integrated forks

- [KytyPS5/KytyPS5](https://github.com/KytyPS5/KytyPS5) — primary upstream and foundation of
  KytyPlus. Multiple upstream updates have been merged into this repository, including shader,
  buffer-atomic, filesystem, RenderDoc, and platform-build improvements.
- [BryanKAdams/BryKytyPS5](https://github.com/BryanKAdams/BryKytyPS5) — fork based on KytyPS5.
  KytyPlus incorporates its Astro Bot / Astro's Playroom compatibility work, including wave32,
  shader, mesh-dispatch, SSE4a, DCC fast-clear, texture-streaming, and synchronization fixes.
  See the [KytyPlus integration commit](https://github.com/Coder787-source/KytyPlus/commit/8a5f041ef1de52c12c939fa483fe43c9813c4f5e).
- [InoriRus/Kyty](https://github.com/InoriRus/Kyty) — original Kyty project and an upstream
  ancestor of the emulator; its MIT license is preserved in
  [`LICENSES/Kyty-MIT.txt`](LICENSES/Kyty-MIT.txt).

### Individual contributions

- [SamuelH98](https://github.com/SamuelH98) — NAPS decoding improvements, merged in
  [KytyPlus PR #22](https://github.com/Coder787-source/KytyPlus/pull/22).

### Testers and compatibility reports

Thanks to the people who tested games and builds, shared diagnostic logs or footage, and reproduced issues across releases.

| Tester | Contribution | Report |
| --- | --- | --- |
| [@2mg](https://github.com/2mg) | Tested *Demon’s Souls* across releases and shared launch failures, missing-log diagnostics, and tutorial performance. | [Issue #16](https://github.com/Coder787-source/KytyPlus/issues/16), [follow-up #17](https://github.com/Coder787-source/KytyPlus/issues/17#issuecomment-6497204519) |
| [@Coder787-source](https://github.com/Coder787-source) | Maintainer testing on Radeon 840M, including the *Silent Hill 2 Remake* warning screen and early *Astro Bot* gameplay. | [Compatibility list](https://github.com/Coder787-source/KytyPlus/blob/main/COMPATIBILITY.md), [iGPU test notes](https://github.com/Coder787-source/KytyPlus#igpu-status) |
| [@CorpseSlayer](https://github.com/CorpseSlayer) | Recorded early *Dead Cells* menu footage and tested external-drive launching and the command-line workaround. | [Issue #3](https://github.com/Coder787-source/KytyPlus/issues/3#issuecomment-5142512788) |
| [@d1983daniel-collab](https://github.com/d1983daniel-collab) | Tested *Astro Bot* on Apple M4 Pro with Rosetta 2 and MoltenVK, documenting rendering milestones, shader issues, frame rate, and repeatable artifacts. | [Issue #27](https://github.com/Coder787-source/KytyPlus/issues/27), [issue #30](https://github.com/Coder787-source/KytyPlus/issues/30) |
| [@DioBrandolo](https://github.com/DioBrandolo) | Reported a crash after the 2D logos when *Astro Bot* began loading 3D graphics. | [Issue #23](https://github.com/Coder787-source/KytyPlus/issues/23) |
| [@djsmiley007](https://github.com/djsmiley007) | Retested *LEGO Voyagers* on Apple M1 and supplied MoltenVK logs and observations of a black screen with audio. | [Issue #18](https://github.com/Coder787-source/KytyPlus/issues/18) |
| [@gh0sti](https://github.com/gh0sti) | Reported that the macOS launcher could not find the emulator and confirmed that newer builds resolved it. | [Issue #21](https://github.com/Coder787-source/KytyPlus/issues/21) |
| [@M4fk33s](https://github.com/M4fk33s) | Reported *Astro Bot* crashing after the intro on Linux with KytyPlus v5.9. | [Issue #26](https://github.com/Coder787-source/KytyPlus/issues/26) |
| [@Naimbd69](https://github.com/Naimbd69) | Compared releases on Intel Arc A580 and supplied *Dead Cells* launch diagnostics and a *New Joe & Mac: Caveman Ninja* path-loading log. | [Discussion #15](https://github.com/Coder787-source/KytyPlus/discussions/15#discussion-11002991), [follow-up](https://github.com/Coder787-source/KytyPlus/discussions/15#discussioncomment-18895681) |
| [@pknetworksolutions](https://github.com/pknetworksolutions) | Reported and retested *Gran Turismo 7* package extraction failures, sharing NAPS logs across builds. | [Issue #20](https://github.com/Coder787-source/KytyPlus/issues/20) |
| [@SamuelH98](https://github.com/SamuelH98) | Reproduced the *Gran Turismo 7* package decode failure and tested the NAPS decoder correction. | [Issue #20 test](https://github.com/Coder787-source/KytyPlus/issues/20#issuecomment-6757509493), [PR #22](https://github.com/Coder787-source/KytyPlus/pull/22) |
| [@Shooter-24](https://github.com/Shooter-24) | Tested *Astro’s Playroom* launching and reported problems loading a patch and locating the game log. | [Issue #13](https://github.com/Coder787-source/KytyPlus/issues/13) |
| [@Tanaka-zi](https://github.com/Tanaka-zi) | Retested *Demon’s Souls* on Linux across builds and documented crashes in the intro and character creator. | [Issue #17](https://github.com/Coder787-source/KytyPlus/issues/17) |
| [@testa9401-jpg](https://github.com/testa9401-jpg) | Shared a comparative KytyPS5 run that reached the menu before a Vulkan device-loss crash on a Radeon RX 6700 XT. | [Discussion #15 comment](https://github.com/Coder787-source/KytyPlus/discussions/15#discussioncomment-20053175) |
| [@XBIT-ST](https://github.com/XBIT-ST) | Tested the launcher and reported invisible menu buttons that still responded to clicks. | [Issue #11](https://github.com/Coder787-source/KytyPlus/issues/11) |
| [@ztaxEvador](https://github.com/ztaxEvador) | Reported *Sonic Superstars* gameplay, stutter, and level-transition crashes on Windows and supplied a follow-up crash log. | [Issue #12](https://github.com/Coder787-source/KytyPlus/issues/12) |

The v3.9 entries for *Klonoa Phantasy Reverie Series* and *Smurfs Kart* refer to recordings that are now unavailable. Tester names for those recordings could not be verified. [Compatibility list](https://github.com/Coder787-source/KytyPlus/blob/main/COMPATIBILITY.md)

### Related reference project

- [shadps4-emu/shadPS4](https://github.com/shadps4-emu/shadPS4) — consulted as a reference for
  memory-model understanding and AVPlayer-related work. It is credited here as a reference
  project, not as a fork merged into KytyPlus.

Only projects whose code or contributions are incorporated into this repository are described
as integrated above; projects merely evaluated or used for comparison are not represented as
merged forks.

Third-party components remain under their own licenses as included in the tree.

When publishing binaries, comply with GPL-2.0: provide Corresponding Source for the exact build.

---

## FAQ

**Can I run a raw `.elf`?**  
Yes, via `--game path\to\file.elf`, if it is a valid Prospero ELF. Homebrew SDK ELFs with the wrong
OSABI are often rejected.

**Do I need PS5 firmware?**  
Not for the intended HLE path. Do not request or redistribute firmware here.

**Is game X playable?**  
Assume **no** until a tester confirms with a specific build. Prefer “boots / menu / ingame crash”
labels over “playable.”

**Why not ship only `kyty_emulator.exe`?**  
It depends on staged DLLs and data from the install prefix, and GPL requires source availability
with binaries.
### Experimental graphics features

- **PS5 Pro mode:** experimental console-mode reporting and AGC compatibility; not native PSSR or a guarantee of Pro-enhanced rendering.
- **FSR 3.1.3:** Windows x64 builds bundle AMD's official signed Vulkan provider. Genuine temporal upscaling requires verified scene inputs; the spatial fallback is used otherwise. See [FSR 3.1 integration and title-profile discovery](docs/FSR31.md).
- **Optional NVIDIA DLSS for PS5 Pro PSSR:** Uses the upstream KytyPS5-derived NGX backend on supported RTX systems. FSR remains the default presentation upscaler. If needed, manually obtain `nvngx_dlss.dll` from NVIDIA's [official Windows x64 release folder](https://github.com/NVIDIA/DLSS/tree/main/lib/Windows_x86_64/rel) or `libnvidia-ngx-dlss.so.*` from its [official Linux x64 release folder](https://github.com/NVIDIA/DLSS/tree/main/lib/Linux_x86_64/rel), then select the containing directory in the launcher. These NVIDIA-owned proprietary binaries are subject to the [NVIDIA RTX SDKs license](https://github.com/NVIDIA/DLSS/blob/main/LICENSE.txt), not KytyPlus's GPL-2.0 license; KytyPlus neither downloads nor bundles them. See [manual DLSS setup and attribution](docs/DLSS.md).
- **Community testing:** report your OS, CPU/GPU, RAM, driver, title ID/version, exact build, settings, FPS, furthest point reached, and emulator logs. Please use legally obtained dumps. In particular, Silent Hill 2's memory-pressure crash and Demon's Souls' low frame rate need verification on additional hardware.

