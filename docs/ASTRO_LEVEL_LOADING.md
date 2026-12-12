# Astro Bot level-loading recovery

This change ports the file-read recovery from KytyPS5 PR [#838](https://github.com/KytyPS5/KytyPS5/pull/838) by ew-sudo and the POSIX equivalent from [#1165](https://github.com/KytyPS5/KytyPS5/pull/1165). A protected guest destination can make a kernel-mode file read fail or stop short even when the file has more data. Retry through a bounded host buffer, permitting user-mode GPU page-fault recovery only for logically writable guest ranges. The original file cursor, EOF and ordinary I/O failure semantics are preserved. Guest memory ranges must remain allocated while an I/O operation is in progress.

The generated SRT walker fault recovery adapts upstream commit [bdf48dcf](https://github.com/KytyPS5/KytyPS5/commit/bdf48dcf), related to PR [#1365](https://github.com/KytyPS5/KytyPS5/pull/1365). Only a recognized DWORD load in the active thread's generated walker is recovered after normal GPU/reserved-range handling; unrelated exceptions are not suppressed.

KytyPlus already filters helper invocations in subgroup ballots (the issue addressed by [#1881](https://github.com/KytyPS5/KytyPS5/pull/1881)), slices oversized mesh dispatches, and implements a mip-statistics relief heuristic. These paths are not replaced or assumed to prove correct behavior on every host.

Upstream game tests in [#745](https://github.com/KytyPS5/KytyPS5/issues/745) and [#1511](https://github.com/KytyPS5/KytyPS5/issues/1511) show that these fixes plus mesh slicing can allow Sky Garden to load. This port still needs an independent test on KytyPlus, including PPSA21567 01.019.000, AMD iGPU and macOS. No game executable changes or loop caps are applied.

Retest with file logging enabled (`--printf-direction File`), optionally `KYTY_DEBUG_MIP_STATS=1` for streaming statistics. Use the existing save, enter Gorilla Nebula and Sky Garden, confirm the warp exits and sustained gameplay works, and retain the log if it stalls. Compare process memory and repeated reads rather than interpreting rendering of the tunnel as loading progress.
