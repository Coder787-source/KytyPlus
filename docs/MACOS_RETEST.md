# macOS v7.0 retest

This is an experimental renderer retest, not a claim of complete PS5 GPU emulation.

## Changes
- Materialize supported pending DCC/CMASK fast clears before metadata-only draws.
- Preserve ordinary 16-bit strip indices on Metal by widening when necessary.
- Apply explicit truncation for supported unblended linear UNorm color exports.
- Select a 32-bit lock-backed implementation of the currently decoded LDS qword
  add, OR, unsigned maximum and compare/store operations when native atomics
  are unavailable. Mixed-width atomic RMWs share the lock. On macOS this path
  requires macOS 15 or later and a Metal 3.2 or newer shader backend.
- Preserve existing native paths when the required device features are available.

## Retest
Use the packaged MoltenVK driver, retain the full emulator log, and reproduce
the same Astro Bot scene and camera angle as the previous report. Compare the
spaceship hull, moon and memory-card shadows and record frame rate. Report any
hang or crash with the last shader hash and frame number. In particular retain
ShaderAtomic64, ColorMetadata, Wave64 fragment audit and macos-wave lines.
Do not infer that a device feature warning means the game used that feature.

## Known limitations
The software atomic fallback has not yet been exercised on an Apple GPU;
progress under contention is unverified. General buffer/image qword atomics
are not emulated by this LDS-only fallback. Arbitrary mixed DCC metadata,
compressed payload decoding, and independent cross-subgroup fragment
execution remain incomplete. Blended color rounding and 32-bit all-ones
indices with disabled Metal strip restart remain unsupported cases.
