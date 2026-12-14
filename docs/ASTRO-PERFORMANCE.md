# Astro performance checks

KytyPlus loads packaged defaults for Astro Bot (PPSA21564 and PPSA21567) and Astro’s Playroom (PPSA01325). Keep the presets directory next to the executable. The macOS app includes it under Contents/Resources.

The shared profile enables queued and coalesced Vulkan submissions, command recording, repeated draw preparation reuse, shader caching, pipeline prefetch and deferred page protection. Each title keeps its own overrides. Astro Bot uses adaptive write-fault windows. Larger windows reduce repeated faults during streaming writes and can increase upload traffic for sparse writes. GPU-owned pages still require readback.

A title file beside the executable or one directory up replaces the packaged profile. Existing environment settings take precedence over packaged values. To compare against the code defaults, start the emulator directly with KYTY_TITLE_PRESET=none. To isolate fault tracking, keep the profile and set KYTY_FAULT_AHEAD_ADAPT=64 for fixed 64 KiB windows or auto for adaptive windows.

## Windows benchmark

Start a fresh PowerShell session in the extracted build directory. Replace the example path with the game directory containing eboot.bin and sce_sys.

```powershell
$env:KYTY_BENCHMARK_HIDDEN = '1'
$env:KYTY_FSR3_FG = '0'
$env:KYTY_FAULT_COST_LOG = '10'
.\kyty_emulator.exe --game 'D:\Games\PPSA01325-app' --screen-width 1280 --screen-height 720 --vulkan-validation false --shader-log-direction Silent --printf-direction Silent
```

This mode creates a hidden SDL window and requires a working Vulkan display session. Rendering and presentation remain active. The output size does not force the guest’s internal resolution. After the first nonblank main-layer frame, the emulator warms up for 30 seconds, measures for 60 seconds of wall time and exits through the usual window close path. Only a completed run prints a Benchmark result line. No first frame within 120 seconds or no native frames during measurement produces a failure message. The timer starts when the window event loop begins.

Use native_fps for the rate of new main-layer frames. The presented rate can include other layers or generated frames. Each interval also logs the raw counts. For a comparison use the same game version, save, scene, inputs, output size, GPU and cache state. An unattended intro or title screen measures just that sequence. Record where it stops and compare repeated warm runs of the same sequence. Results from one title cannot establish the performance of the other.
