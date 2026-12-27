# Legal Notices, Attribution & License Boundaries

`z8-extended` is an independent, modular Pure-EL1 firmware extension project for
the Nikon Z8 (`C 3.11`). It is **not affiliated with or endorsed by Nikon Corporation**
and **does not distribute** Nikon firmware binaries, cryptographic keys, extracted
camera assets (`ZF_GRAIN.BIN`), or third-party LUT files.

## License & Mandatory Attribution (`GPL-3.0-only`)

The project code is licensed under the **GNU General Public License v3.0
only (`GPL-3.0-only`)**. See the verbatim license text in [LICENSE](LICENSE) and
[LICENSES/GPL-3.0-only.txt](LICENSES/GPL-3.0-only.txt).

In accordance with **GPL-3.0 Section 5** and **Section 7(b)** (Preservation of
specified reasonable legal notices or author attributions):

- Any redistribution, fork, derivative work, packaged firmware builder, or modified
  binary/source release based on `z8-extended` **MUST**:
  1. Preserve original copyright notices (`Copyright (c) 2026 YCX81`) and clear
     attribution pointing back to **`YCX81/z8-extended`** (`https://github.com/YCX81/z8-extended`).
  2. Carry prominent notices stating that you modified the files and giving a
     relevant date.
  3. Release the entire corresponding source code under **`GPL-3.0-only`**
     (no closed-source or proprietary re-packaging).

## Component Provenance & Upstream Attribution

The bundled [Noto Sans SC variable font](third_party/noto-sans-sc/NotoSansSC-wght.ttf)
is licensed under the [SIL Open Font License 1.1](third_party/noto-sans-sc/OFL.txt).
Copyright 2014–2021 Adobe, with Reserved Font Name “Source”.
The font is a byte-for-byte copy of [Google Fonts’ `NotoSansSC[wght].ttf`](https://github.com/google/fonts/tree/main/ofl/notosanssc)
renamed on disk. Its SHA-256 is `a3041811a78c361b1de50f953c805e0244951c21c5bd412f7232ef0d899af0da`.
Keep the accompanying copyright and license text with the font when redistributing it.

| Path | License | Provenance & Attribution |
| :--- | :--- | :--- |
| `build.py`, `verify.py`, `core/package/`, `core/pipeline/`, `core/display/`, `core/runtime/`, `core/font-cjk/`, `modules/live-photo/`, `modules/filmsim-hdf/`, `modules/sq-video/`, `modules/c64-slots/`, `modules/portrait-video/`, `modules/usb-diag/`, `modules/ai-af/`, `modules/face-priority/`, `modules/lut-3d/stub/`, `compat/nfp/`, `tests/` | **GPL-3.0-only** | Original work authored for `z8-extended` (`Copyright (c) 2026 YCX81`), including clean-room Pure-EL1 OpenVG/GUI display library (`core/display/` & `core/runtime/pb-fix37/native_ui.c`). |
| `core/layer0/`, `modules/lut-3d/lut_core/`, `modules/lut-3d/lut_menu/` | **GPL-3.0-only** | Adapted from PIPA's `Fenestra-Z8-C311-source` (`modules/jpeg_lut/`, `modules/lut_preview/`, `nativepacks/z8_photo_menu/`, `host/build_z8_photo_menu.py`, licensed under `GPL-3.0-only`), modified by YCX81 (2026) for static Pure-EL1 unified integration into `z8-extended`. |
| `modules/burst-focus/` | **GPL-3.0-only** | Written for `z8-extended` (2026). The one-frame detection (`bf_detection()` in `bf_focus.c`: hook site, state numbers and the swap) is derived from "Detection 60/s" of [Born2Ski/NikonFirmwarePatch](https://github.com/Born2Ski/NikonFirmwarePatch) photo-tools v19.0 beta 2 (commit `28776f8`, `z8nvme/detrate.inc`, `GPL-3.0`), changed and reduced for this module on 2026-12-27. The waiting frame of the autofocus is original. |
| External upstream `NikonFirmwarePatch` (optional, supplied locally by user via `--with-nfp`) | **GPL-3.0-only** | **Not forked or vendored in this repository.** Upstream: [XinmiaoZhao/NikonFirmwarePatch](https://github.com/XinmiaoZhao/NikonFirmwarePatch) (`v0.5.2`, `GPL-3.0-only`). `compat/nfp/` dynamically relocates and composes an unmodified external checkout without copying upstream files into `z8-extended`. |
| External upstream `z8-single-point-subject-detection` (optional external adapter, `compat/spaf/`) | **GPL-3.0-only** | **External adapter.** Upstream: [South-Bridge/z8-single-point-subject-detection](https://github.com/South-Bridge/z8-single-point-subject-detection) `v36-lite` (`GPL-3.0`). `compat/spaf/relocate_spaf.py` reads an unmodified external checkout via `--with-spaf`; no upstream source, prebuilt diff or firmware is included. |

## Companion Repositories (Decoupled Ecosystem)

- **[YCX81/z8-extended](https://github.com/YCX81/z8-extended)** (this repo) — Modular Pure-EL1 firmware extensions (`C 4.71`, `GPL-3.0-only`) + non-fork `compat/nfp/` (`v0.5.2`) & macOS Packager.
- **[YCX81/expeed7-models](https://github.com/YCX81/expeed7-models)** — EXPEED 7 NeuPro-S QAT models (`FACENP_V3_PCS16` and `PCNNP*`/`QDATA*` detector sets).
- **[YCX81/z8-qemu](https://github.com/YCX81/z8-qemu)** — Unified QEMU 11.1.1 Nikon Z8 hardware emulator and interactive lab (`GPL-2.0-or-later`).
