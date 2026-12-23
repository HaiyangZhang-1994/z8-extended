# `compat/spaf` — attribution and provenance

This directory contains an optional external adapter for **z8-extended**. It does
not contain Nikon firmware, keys, models, third-party LUTs or prebuilt byte diffs.

## Single-point AF subject detection

- Upstream: [South-Bridge/z8-single-point-subject-detection](https://github.com/South-Bridge/z8-single-point-subject-detection)
- Version: `v36-lite` (single-point subject detection data, GPL-3.0-only)
- The adapter reads the following files from the unmodified external checkout at
  build time only:
  - `data/af0447-spans-lite.json`
  - `data/patches-lite.json`
  - `data/core_lite.bin` (`bddb329f746446e61e3641ee7162b5a212a568dddd4689164915db937c4f247a`)
  - `data/arena_v35.bin` (`68f01f1cb9df467ce8a9a8d3dc25545c4d7c3fd85529c8fcf5ffb1fa07b0b86f`)
- The adapter relocates the core and arena into the registered `spaf_core` bank
  (`0x40ADD000..0x40AE0000`), rewrites branches/ADR/ADRP, migrates the title
  message id to `0xFAD`, dynamically chains the build's `live_ui_menu_text` and NFP
  Q3 hooks, and gates the main runtime entries on safe bypass.

## License

The upstream data and this adapter are distributed under **GPL-3.0-only**. The
original upstream GPL notice applies. See the repository-level
`LICENSES/GPL-3.0-only.txt` and the upstream repository for details.

## Validation note

The upstream single-point AF project reports real-camera validation on Z8 C 3.11.
The K5 04.71.k5 port was real-camera validated by the port author. This
z8-extended adapter has been checked statically and applied to full-profile
builds; it has **not** yet been validated on a real Z8, and the relevant QEMU
regression (including `ai-af` Hook B1/L4, VIP Plane 3 blue box and NFP v0.5.2) is
still required.
