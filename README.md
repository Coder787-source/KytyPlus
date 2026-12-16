# KytyPlus

> [!IMPORTANT]
> **Development has resumed.** I have returned to active development of KytyPlus, and the project will remain active for the foreseeable future. Update frequency will vary depending on how much free time I have available: some updates may arrive quickly, while others may take longer. There is no fixed release schedule, but development is continuing.

[![Build KytyPlus (Windows)](https://img.shields.io/github/check-runs/Coder787-source/KytyPlus/main?nameFilter=Build%20KytyPlus%20%28Windows%29&label=Build%20KytyPlus%20%28Windows%29)](https://github.com/Coder787-source/KytyPlus/actions/workflows/build.yml)
[![Build KytyPlus (Linux)](https://img.shields.io/github/check-runs/Coder787-source/KytyPlus/main?nameFilter=Build%20KytyPlus%20%28Linux%29&label=Build%20KytyPlus%20%28Linux%29)](https://github.com/Coder787-source/KytyPlus/actions/workflows/build.yml)
[![Build KytyPlus (macOS)](https://img.shields.io/github/check-runs/Coder787-source/KytyPlus/main?nameFilter=Build%20KytyPlus%20%28macOS%29&label=Build%20KytyPlus%20%28macOS%29)](https://github.com/Coder787-source/KytyPlus/actions/workflows/build.yml)
[![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20macOS%20%7C%20Linux-0078D4.svg)](#system-requirements)
[![Status](https://img.shields.io/badge/status-Early%20Development-blue.svg)](#current-status)
[![License](https://img.shields.io/badge/license-GPL--2.0-blue.svg)](LICENSE)

**KytyPlus** is a KytyPS5-based PlayStation 5 emulator for **Windows, macOS, and Linux**. This repository is a
standalone project derived from [KytyPS5](https://github.com/KytyPS5/KytyPS5) (itself based on
[Kyty](https://github.com/InoriRus/Kyty)), with additional work focused on **iGPU optimization**,
**build stability**, and cross-platform compatibility. The current KytyPlus renderer incorporates
[Jetsku's U59 int22 work](https://github.com/Jetsku/KytyPS5).
Earlier KytyPlus features and test results are documented as history where they have not been
verified with this renderer.

> [!CAUTION]
> **Early-development software.** Many games still crash, hang, black-screen, or render incorrectly.
> “Boots further” is not the same as “playable.” Do not expect AAA titles to run well.

For installation, game setup, and troubleshooting, see the [KytyPlus Wiki](https://github.com/Coder787-source/KytyPlus/wiki).

## 🚨 WE NEED GAME TESTERS 🚨

Help test the current build on Windows, macOS, and Linux. Compatibility, rendering, input, and
performance need reports tied to a specific release and machine.

If you have a legally obtained PS5 game dump:
1. Download the [latest release](https://github.com/Coder787-source/KytyPlus/releases).
2. Load your game via the GUI.
3. If it crashes, click the **Share Log** button in the log viewer or screenshot the log.
4. [Submit a new Issue](https://github.com/Coder787-source/KytyPlus/issues) and paste the log(or add the screenshot).

**You don't need to be a developer. You just need to have a game file. Every report helps.**

## See it in action

Video of **Dead Cells booting to the main menu** on KytyPlus v1.8 (i7-9700K, RTX 4060 Ti, external HDD).
Tested and recorded by **@CorpseSlayer**: full report and system specs in [KytyPlus issue #3](https://github.com/Coder787-source/KytyPlus/issues/3).

[▶ Watch on YouTube](https://www.youtube.com/watch?v=1vXa9zByq68) (CC-BY 4.0: reuse with credit to @CorpseSlayer)
[▶ Watch on Google Drive](https://drive.google.com/file/d/1_7IoA9B2iV-H1VUGtYyxEGiN6PYI2vbu/view?pli=1)

> Footage of a commercial game reaching menu: the project's first confirmed [boot-to-menu result](https://github.com/Coder787-source/KytyPlus/blob/v7.1/COMPATIBILITY.md). Past-menu state has not been tested.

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
| iGPU-focused development and compatibility testing | A claim that games are “fixed” or playable |
| Windows / macOS / Linux + Vulkan focused | A finished, stable emulator |
| Tester-oriented (logs welcome) | A place to request illegal files |

---

## Current status

### v7.3 series: macOS focus

Apple Silicon Macs on **macOS Tahoe 26 or newer** automatically select the bundled
**KosmicKrisp** backend, including under Rosetta 2. Older macOS and Intel Macs retain
MoltenVK. The macOS startup requirement for `fillModeNonSolid` is removed; unsupported
non-solid polygon modes use filled rendering with a diagnostic. Explicit loader/ICD overrides
are preserved. See the [v7.3.1 release notes](release-notes-v7.3.1.md) for backend overrides,
fallback behavior, and remaining testing needs. Separate driver-matched FidelityFX providers
allow F9 frame-generation requests with either KosmicKrisp or MoltenVK when runtime capability
checks pass. Real Mac output quality and performance still need testing.


Windows, macOS, and Linux builds are available. Vulkan 1.3 is required; macOS uses an
x86-64 build under Rosetta 2 on Apple Silicon, with KosmicKrisp selected on macOS 26+
and MoltenVK retained for older systems and explicit overrides.

The current build uses the U59 int22 renderer with KytyPlus's AMD dense BDA page-table
workaround and experimental presentation changes. Windows testing reached Astro Bot gameplay
on Radeon 780M. Linux, Windows, and macOS completed the build and packaging checks in
[run 49224873039](https://github.com/Coder787-source/KytyPlus/actions/runs/49224873039);
those checks do not establish game compatibility or performance on every platform.

Earlier KytyPlus releases used a different renderer. Their screenshots, compatibility reports,
and feature history remain useful references, but support for every earlier feature has not
been established in the current renderer.

### Astro Bot adaptive timing

The Windows, Linux, and macOS launchers default to [adaptive timing](tools/astro-bot-adaptive-timing.md)
for PPSA21567 update 01.019.000. Stock timing stays in effect at 30 FPS and above.
Below 30 FPS, the tested tuned delta time receives a +1.5% adjustment. This does
not raise native FPS or reduce graphics settings. First use needs internet access
to retrieve the verified community patch; subsequent launches use a local cache.

### Renderer and presentation features

- **U59 renderer:** shader and pipeline caching, precompile support, title presets, and
  command-processor and memory-management work from Jetsku's fork. Keep the bundled preset
  files beside the launcher. See the [U59 changes](docs/CHANGES-U59.md) and
  [upstream integration notes](docs/EXPERIMENTAL.md) for the original tests and limitations;
  upstream benchmark figures are not KytyPlus performance results.
- **AMD iGPU compatibility:** a dense BDA page-table workaround for Astro Bot
  PPSA21564/PPSA21567, locally tested in Sky Garden on Radeon 780M. It retains about 512 MiB;
  a consistent native FPS increase has not been established.
- **FSR 3.1 temporal upscaling** can read scene color, depth, motion vectors and camera
  jitter directly from compatible libPsml requests before HUD composition. Select
  **FSR 3.1 (temporal)**, enable **PS5 Pro mode** and leave the PSSR selector on
  **FSR 3.1 (linear fallback)**. DLSS takes priority if explicitly selected and working.
  The log reports `FSR 3.1 temporal dispatch active (PSSR)` after a successful dispatch.
  This path requires a compatible 3.1.3 Vulkan provider and a game that sends usable
  temporal requests. It needs no guest patch or mailbox. The Windows build bundles
  the provider. A custom provider path must be absolute in `KYTY_FSR31_UPSCALER_LIBRARY`.
  The game controls render size. The capture pass uses its active rectangle, jitter,
  motion scale, pre-exposure, depth direction and reset flag. For projection metadata
  absent from the packet it assumes 60° vertical FOV, 0.1 and 1000 clipping distances
  and one meter per world unit. FSR uses automatic exposure. Unsupported requests
  retain the linear PSSR pass. The optional `KYTY_FSR31_MAILBOX` integration remains
  available, and eligible SDR window upscales fall back to FSR 1.
- **Experimental FSR 3.1 frame generation** can be requested in the launcher or
  toggled during play with **F9**. It uses optical flow, synthetic depth and zero
  motion vectors. It does not lower the game's native resolution, and sustained FPS
  gains have not been established. Unsupported or failed configurations retain ordinary presentation.
- **Platform-specific FidelityFX providers:** Windows x64 uses AMD's signed FSR 3.1.3 Vulkan
  provider. Linux x86-64 retrieves a pinned, SHA-256-verified Soulbrandt FSR 3 provider.
  macOS builds separate x86-64/Rosetta providers linked to the bundled
  Vulkan loader for KosmicKrisp and directly to MoltenVK for the older path. Windows/Linux frame generation is AMD-only; macOS permits Apple or AMD
  through that bundled loader. Real-hardware runtime correctness and performance of the
  native Unix providers still need testing. SDK 2.4.0 is not a claim of FSR 4 support.
  See [native FidelityFX setup and packaging](docs/NATIVE-FIDELITYFX.md).
- **Advanced, opt-in experiments:** selected-module SPIR-V simplification and a local hybrid
  LDS experiment. These require exact shader matching and are not general compatibility fixes.
  See the [v7.2 experiment instructions](release-notes-v7.2.md); for current native-provider
  availability, use the newer [provider documentation](docs/NATIVE-FIDELITYFX.md).
- **DLSS** uses the selected NVIDIA model folder for supported PS5 Pro titles.
  If Vulkan rejects extra NGX extensions, KytyPlus logs the error and retries
  startup without those extensions. Linear PSSR scaling remains available.
- **macOS** probes image view minimum LOD and 64-bit buffer atomics at startup.
  Without the LOD feature, views omit the clamp and retain all accessible mip levels.
  Without 64-bit buffer atomics, unused-result 64-bit buffer AND, OR and XOR operations
  use two 32-bit atomics. Only each half is atomic. Shaders that consume the old
  value or require other 64-bit atomic operations may still fail.

Compatibility is still **early**. A title that no longer hits one known crash will often hit the
next unimplemented feature. Always test with a **fresh build** and attach logs when reporting.
> Help test KytyPlus: [share your results](https://github.com/Coder787-source/KytyPlus/discussions/2)
> or [file a compatibility report](https://github.com/Coder787-source/KytyPlus/issues/new?template=compatibility.yml).
> Browse existing results in the [historical compatibility list](https://github.com/Coder787-source/KytyPlus/blob/v7.1/COMPATIBILITY.md).
>
> **Have a question or need help (config, a game not booting)?** Open an issue:
> it's not just for bug reports. I read every one and reply. Questions are welcome, even if it's
> just "how do I map my controller" or "does this work on my GPU." Better to ask than guess.

---

## iGPU status

This project started on an integrated-GPU machine, with iGPUs / UMA as a development focus.
The Silent Hill 2 results below are historical measurements from an earlier KytyPlus renderer,
not measurements of the current U59 build. Current Radeon 780M testing is described in
[Current status](#current-status).

### First confirmed real-game run on an iGPU

*Silent Hill 2 Remake* (PPSA08709, UE5, PS5-native): AMD **Radeon 840M** iGPU (512 MB),
Ryzen AI 5 340, shared system memory (15.2 GB), 1280×800 display, windowed at 1166×656.
Multi-minute session on a dev build (post-v3.4).

**What was observed:**

- **Rendering correctness:** the game's first interactive screen (content-warning / title flow)
  draws with **no visible graphical glitches**: crisp text, correct layout, working QR code,
  no corruption or garbling anywhere in the frame.
- **Presentation:** the game allocates and renders native 3840×2160 buffers; the presenter scales
  them into the 1166×656 window with a single filtered blit. The present path is stable end-to-end.
- **Stability:** 4,088 frames and ~149,000 GPU submits over a ~4-minute session with **zero GPU
  hangs, zero device losses, zero crashes**, ending in a clean exit: no Windows driver reset
  (TDR) was triggered at any point.
- **Performance:** **~3.9 FPS.** Expected for an early HLE emulator driving a 2024 AAA UE5 title
  on an entry-level iGPU: the title is not playable yet. This figure is from the warning screen;
  deeper gameplay is untested and likely heavier.
- **Audio / controller input:** not evaluated in this session.
- **Known visual limitation waiting ahead:** one UE5 volumetric (fog) compute pass is currently
  skipped to contain a GPU hang on this APU: volumetric/fog effects will look wrong in gameplay
  until that pass is implemented properly. A storage-image atomic feature guard is also active.
  Both are emulator-side workarounds; no game files are modified.

This is a **correctness milestone, not a playability claim**: geometry, text, compute and the
full present pipeline demonstrably work on shared-memory iGPU hardware; performance is the next
frontier. The session was ended manually at the warning screen, so the title **could boot
farther, but that is untested**: nothing in the observed run suggested a wall right behind
it. See [COMPATIBILITY.md](https://github.com/Coder787-source/KytyPlus/blob/v7.1/COMPATIBILITY.md).

If you have an **iGPU system** (e.g. Radeon 780M, Intel Arc iGPU) **and legally obtained game dumps**,
a boot/menu report with logs and a rig description is still extremely valuable: one data point
does not establish a pattern. Please share it in
[discussions](https://github.com/Coder787-source/KytyPlus/discussions/2) or as a
[compatibility report](https://github.com/Coder787-source/KytyPlus/issues/new?template=compatibility.yml).

## Press / Coverage

### KytyPlus

- **GameGaz** (大人のためのゲーム講座, JP): has tracked KytyPlus releases since v1.9:
  - [GameGaz Daily 2026.8.16](https://gamegaz.com/2026081645948): KytyPlus v2.7 (iGPU auto-detection, unified PS4/PS5 dispatch)
  - [GameGaz Daily 2026.8.3](https://gamegaz.com/2026080345888/): KytyPlus v2.0 (enhanced caching)

### Upstream KytyPS5

These links cover the *upstream* KytyPS5 project (the lineage KytyPlus is derived from), not
KytyPlus itself. Listed for context only.

- [GameGaz Daily 2026.8.4](https://gamegaz.com/2026080445890/): KytyPS5 2026-08-03-e8752ac

> Coverage links are external and not affiliated with this project. They are listed for community
> reference only.
---

## Screenshots
These screenshots document earlier KytyPlus builds. They illustrate early boot capability,
not playability or a verified result for the current renderer.

### Silent Hill 2 Remake (PPSA08709):first rendered run on an iGPU

Historical boot progression on an **AMD Radeon 840M** (512 MB, shared memory), using HLE.
An earlier upstream boot failure is documented in
[KytyPS5 #210](https://github.com/KytyPS5/KytyPS5/issues/210).
Game:Konami Digital Entertainment / Bloober Team: shown here for interoperability
documentation only.

<table align="center">
  <tr>
    <td align="center">
      <strong>KONAMI logo</strong><br>
      <img src="https://raw.githubusercontent.com/Coder787-source/KytyPlus/v7.1/docs/screenshots/sh2-01-konami.png" width="300" alt="KONAMI splash on KytyPlus">
    </td>
    <td align="center">
      <strong>Bloober Team</strong><br>
      <img src="https://raw.githubusercontent.com/Coder787-source/KytyPlus/v7.1/docs/screenshots/sh2-02-bloober.png" width="300" alt="Bloober Team logo on KytyPlus">
    </td>
  </tr>
  <tr>
    <td align="center">
      <strong>Unreal Engine logo</strong><br>
      <img src="https://raw.githubusercontent.com/Coder787-source/KytyPlus/v7.1/docs/screenshots/sh2-03-unreal.png" width="300" alt="Unreal Engine logo on KytyPlus">
    </td>
    <td align="center">
      <strong>Content-warning screen</strong><br>
      <img src="https://raw.githubusercontent.com/Coder787-source/KytyPlus/v7.1/docs/screenshots/sh2-04-warning.png" width="300" alt="Silent Hill 2 content-warning screen on KytyPlus">
    </td>
  </tr>
</table>


---

## System requirements

### Runtime

- Windows 10 (1803+) or Windows 11, **64-bit** (Vulkan 1.3)
- CPU: x86-64
- macOS on Apple Silicon with Rosetta 2 (Vulkan via bundled MoltenVK)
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
> **Important:** Before using KytyPlus, please read our [Legal Disclaimer](https://github.com/Coder787-source/KytyPlus/blob/v7.1/DISCLAIMER.md) regarding trademarks and the legal acquisition of guest system files.

## Install options

### Option A: Download a Release build (testers)

1. Open the repository **Releases** page.
2. Download the complete release archive for your operating system, including its runtime libraries and data.
3. Extract somewhere writable (example: `C:\KytyPlus\`).
4. Run `kyty_launcher.exe` or `kyty_emulator.exe` as described in [Running](#running).

> [!IMPORTANT]
> Under GPL-2.0, redistributed binaries must be paired with corresponding source availability.
> Prefer official project Releases that point at a git tag/commit.

### Option B: Build from source

#### Windows

##### Build dependencies

| Dependency | Notes |
|------------|--------|
| Git | Submodules required |
| CMake 3.19+ | On PATH |
| Ninja | On PATH |
| Visual Studio 2022 or Build Tools | **Desktop C++** + **C++ Clang tools for Windows** (`clang-cl`) |
| Qt 6 (MSVC 2022 64-bit) | Widgets, Network, Concurrent (e.g. `C:\Qt\6.10.3\msvc2022_64`) |
| Vulkan SDK / glslang | Provides `glslangValidator` or `glslang` at configure time |
| Python 3 | Required by bundled SPIRV-Tools during configuration |

`cl.exe` alone is **not** supported: use **`clang-cl`**.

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

Install the **CMake Tools** and **C/C++** extensions. Open the repository in an x64 VS developer
environment, select the Clang toolchain, and set `CMAKE_PREFIX_PATH` to your installed Qt directory.
Use the same configure/build commands shown above.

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
| MoltenVK | Required at runtime; CI bundles the loader and driver |
| Python 3 | Required during configuration and native-provider generation |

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
_Build/macos/install/kyty_launcher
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
  clang lld ninja-build cmake git python3 pkg-config \
  glslang-tools \
  libgl1-mesa-dev libwayland-dev wayland-protocols \
  libx11-dev libxext-dev libxcursor-dev libxfixes-dev \
  libxi-dev libxrandr-dev libxkbcommon-dev libxss-dev libxtst-dev \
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
_Build/linux/install/kyty_launcher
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
3. Select a game and run it. Keep release preset files and runtime libraries beside the binaries.

Linux and macOS command-line launches:

```bash
./_Build/linux/install/kyty_emulator --game "/games/MyDump"
./_Build/macos/install/kyty_emulator --game "/games/MyDump"
```

The current launcher also supports ZArchive (`.zar`) dumps whose archive root contains `eboot.bin`.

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
- iGPU / UMA systems: shared memory pressure can be substantial. Include available RAM and GPU
  memory usage in reports; see the current and historical [iGPU results](#igpu-status).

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

- [Jetsku/KytyPS5](https://github.com/Jetsku/KytyPS5): U59/int22 renderer and performance work underlying the current experimental KytyPlus renderer.

- [KytyPS5/KytyPS5](https://github.com/KytyPS5/KytyPS5): primary upstream and foundation of
  KytyPlus. Multiple upstream updates have been merged into this repository, including shader,
  buffer-atomic, filesystem, RenderDoc, and platform-build improvements.
- [BryanKAdams/BryKytyPS5](https://github.com/BryanKAdams/BryKytyPS5): fork based on KytyPS5.
  KytyPlus incorporates its Astro Bot / Astro's Playroom compatibility work, including wave32,
  shader, mesh-dispatch, SSE4a, DCC fast-clear, texture-streaming, and synchronization fixes.
  See the [KytyPlus integration commit](https://github.com/Coder787-source/KytyPlus/commit/8a5f041ef1de52c12c939fa483fe43c9813c4f5e).
- [InoriRus/Kyty](https://github.com/InoriRus/Kyty): original Kyty project and an upstream
  ancestor of the emulator; its MIT license is preserved in
  [`LICENSES/Kyty-MIT.txt`](LICENSES/Kyty-MIT.txt).

### Individual contributions

- [SamuelH98](https://github.com/SamuelH98): NAPS decoding improvements, merged in
  [KytyPlus PR #22](https://github.com/Coder787-source/KytyPlus/pull/22).

### Testers and compatibility reports

Thanks to the people who tested games and builds, shared diagnostic logs or footage, and reproduced issues across releases.

| Tester | Contribution | Report |
| --- | --- | --- |
| [@2mg](https://github.com/2mg) | Tested *Demon’s Souls* across releases and shared launch failures, missing-log diagnostics, and tutorial performance. | [Issue #16](https://github.com/Coder787-source/KytyPlus/issues/16), [follow-up #17](https://github.com/Coder787-source/KytyPlus/issues/17#issuecomment-6497204519) |
| [@Coder787-source](https://github.com/Coder787-source) | Maintainer testing on Radeon 840M, including the *Silent Hill 2 Remake* warning screen and early *Astro Bot* gameplay. | [Compatibility list](https://github.com/Coder787-source/KytyPlus/blob/v7.1/COMPATIBILITY.md), [iGPU test notes](https://github.com/Coder787-source/KytyPlus#igpu-status) |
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
| [@Tarek2013](https://github.com/Tarek2013) | Community tester. |: |
| [@Tanaka-zi](https://github.com/Tanaka-zi) | Retested *Demon’s Souls* on Linux across builds and documented crashes in the intro and character creator. | [Issue #17](https://github.com/Coder787-source/KytyPlus/issues/17) |
| [@testa9401-jpg](https://github.com/testa9401-jpg) | Shared a comparative KytyPS5 run that reached the menu before a Vulkan device-loss crash on a Radeon RX 6700 XT. | [Discussion #15 comment](https://github.com/Coder787-source/KytyPlus/discussions/15#discussioncomment-20053175) |
| [@XBIT-ST](https://github.com/XBIT-ST) | Tested the launcher and reported invisible menu buttons that still responded to clicks. | [Issue #11](https://github.com/Coder787-source/KytyPlus/issues/11) |
| [@ztaxEvador](https://github.com/ztaxEvador) | Reported *Sonic Superstars* gameplay, stutter, and level-transition crashes on Windows and supplied a follow-up crash log. | [Issue #12](https://github.com/Coder787-source/KytyPlus/issues/12) |

The v3.9 entries for *Klonoa Phantasy Reverie Series* and *Smurfs Kart* refer to recordings that are now unavailable. Tester names for those recordings could not be verified. [Compatibility list](https://github.com/Coder787-source/KytyPlus/blob/v7.1/COMPATIBILITY.md)

### Related reference project

- [shadps4-emu/shadPS4](https://github.com/shadps4-emu/shadPS4): consulted as a reference for
  memory-model understanding and AVPlayer-related work. It is credited here as a reference
  project, not as a fork merged into KytyPlus.

Earlier integrated forks are credited for their historical contributions; not every prior fix is present in the U59 renderer. Only projects whose code or contributions are incorporated into this repository are described
as integrated above; projects merely evaluated or used for comparison are not represented as
merged forks.

Third-party components retain their original copyrights and licenses. The KytyPlus GPL-2.0
license does not replace the separate licenses of bundled dependencies.

### Third-party license notices

| Component | Copyright, license and source |
| --- | --- |
| AMD FidelityFX SDK 1.1.3 / signed Windows Vulkan FSR 3.1.3 provider | Copyright (C) 2024 Advanced Micro Devices, Inc.; [MIT license](3rdparty/fidelityfx-1.1.3/LICENSE.txt); [upstream SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) |
| AMD FidelityFX native Unix provider sources | [AMD license](3rdparty/fidelityfx-2.4.0-api/LICENSE.AMD.txt); [pinned source and build details](docs/NATIVE-FIDELITYFX.md) |
| Soulbrandt native FSR provider | [MIT license](3rdparty/fidelityfx-2.4.0-api/LICENSE.Soulbrandt.txt); [upstream project](https://github.com/JonathanDC64/Soulbrandt) |
| mingw-w64 winpthreads | [Full copyright notices, permission terms and disclaimers](3rdparty/winpthread/COPYING) |
| Qt 6 | [Qt open-source licensing information](https://www.qt.io/licensing/open-source-lgpl-obligations); [Qt source](https://code.qt.io/cgit/qt/qtbase.git/) |
| FFmpeg | LGPL-2.1-or-later for the bundled build; see the archive's licenses/ffmpeg directory for its copyright notices and pinned corresponding source information. |

The v7.4 Windows archive contains the original AMD provider and winpthreads runtime but was
published without their separate license notice files. Their full notices are available above
and must accompany redistribution. This README is not a substitute for including all applicable
license texts and corresponding-source information in binary distributions.

<details>
<summary>AMD FidelityFX SDK 1.1.3: full MIT copyright and permission notice</summary>

~~~text
This file is part of the FidelityFX SDK.

Copyright (C) 2024 Advanced Micro Devices, Inc.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files(the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions :

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
~~~

</details>

When publishing binaries, comply with GPL-2.0: provide Corresponding Source for the exact build.


### Native FidelityFX provider credits

- [JonathanDC64/Soulbrandt](https://github.com/JonathanDC64/Soulbrandt): MIT-licensed Linux and macOS Vulkan FSR 3 provider build and portability tooling.
- [AMD GPUOpen](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK): FidelityFX SDK and the selected MIT-licensed provider sources. See the third-party license notices above for the full license texts and redistribution requirements.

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
