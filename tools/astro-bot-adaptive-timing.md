# Astro Bot adaptive timing

This preset is for **Astro Bot, PPSA21567, update 01.019.000, eboot.bin** only.
It keeps stock timing at 30 FPS and above. Below 30 FPS it uses the tested
smoothed delta time, including the +1.5% adjustment. This changes gameplay
timing, not native FPS, and does not enable resolution cuts, lighting cuts,
frame generation, or video changes.

## Automatic in the launcher

Launch Astro Bot normally on Windows, Linux, or macOS. On first use the launcher
downloads the pinned public community patch over HTTPS, checks its checksum, and
caches the resulting plan locally. A cached verified plan works offline.
If retrieval fails or the original game bytes differ, the game runs with stock timing.
An existing `_Patches/PPSA21567.json` takes priority and is never overwritten.
The automatic default does not run during shader precompile.

R1 + Cross toggles the timing changes for the current session. To disable the
automatic preset, start the launcher with `KYTY_ASTRO_ADAPTIVE_TIMING=0` in its
environment. This does not disable a separately installed patch.

## Manual setup, offline transfer, or command line

Close the game and run this from the folder containing the launcher
(Python 3 required):

```powershell
py -3 presets/astro-bot-adaptive-timing.py --install .
```

On Linux, use `python3` in place of `py -3`. On macOS, open Terminal in
`KytyPlus.app/Contents/MacOS` and run
`python3 ../Resources/presets/astro-bot-adaptive-timing.py --install .`.

The script downloads and verifies the pinned community patch and writes
`_Patches/PPSA21567.json`. It refuses to overwrite an active patch; back up
any existing file before trying this one. To generate a standalone JSON
instead, use `--output AstroBot-Adaptive-Timing.json` and pass it to the
emulator with `--game-patch AstroBot-Adaptive-Timing.json`.

The loader checks the game identity and original instruction bytes. Keep all
three timing-related mods together. To remove a manually installed preset, move
its JSON out of `_Patches` or restore your previous file.

Source: [KytyPS5-Modules and the community timing/physics patch contributors](https://github.com/KytyPS5/KytyPS5-Modules/blob/4a3dbb85a7c08bf70210f487b2ace9edc7da638c/patches/json/PPSA21567_01_019_000_Astro_Bot_1.json).
KytyPlus adds the under-30 FPS gate and timing adjustment without distributing
the original community JSON or changing the game files.
