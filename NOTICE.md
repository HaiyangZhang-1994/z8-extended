# Legal Notices, Attribution & License Boundaries

`z8-extended` is an independent, modular Pure-EL1 firmware extension project for
Nikon Z8 (`C 3.11`). It is **not affiliated with or endorsed by Nikon Corporation**
and **does not distribute** Nikon firmware binaries, cryptographic keys, extracted
camera assets (`ZF_GRAIN.BIN`), or third-party LUT files.

## Component License Map

Each component retains its own license and per-file SPDX header:

| Path | License | Notes & Upstream Provenance |
| :--- | :--- | :--- |
| `build.py`, `verify.py`, `core/package/`, `core/pipeline/`, `core/runtime/ext_menu/`, `modules/live-photo/`, `modules/filmsim-hdf/`, `modules/sq-video/`, `modules/usb-diag/`, `modules/ai-af/`, `modules/face-priority/`, `modules/lut-3d/stub/`, `compat/nfp/`, `tests/` | **MIT** | Authored for `z8-extended` (YCX81, 2026). |
| `core/layer0/`, `modules/lut-3d/lut_core/`, `modules/lut-3d/lut_menu/` | **GPL-3.0-only** | Retains per-file `SPDX-License-Identifier: GPL-3.0-only`. |
| `modules/c64-slots/tools/`, `modules/portrait-video/tools/` | **GPL-2.0-or-later** | Self-contained C64 slot & portrait layout patch tools (YCX81, 2026); see `LICENSES/GPL-2.0-or-later.txt`. |
| `core/display/` | **CC BY-NC-SA 4.0 + Photography Permission** | Minimal native OpenVG/GUI display binding adapted from [WonderLantern/Fenestra](https://github.com/WonderLantern/Fenestra); see `LICENSES/CC-BY-NC-SA-4.0.txt` and `LICENSES/FENESTRA-EXCEPTIONS.md`. |
| External upstream `NikonFirmwarePatch` (used only via `compat/nfp/` when `--with-nfp` is explicitly supplied by the user) | **GPL-3.0-only** | **Not forked or vendored in this repository.** Upstream: [XinmiaoZhao/NikonFirmwarePatch](https://github.com/XinmiaoZhao/NikonFirmwarePatch). |

## Companion Repositories (Decoupled Ecosystem)

- **[YCX81/z8-extended](https://github.com/YCX81/z8-extended)** (this repo) — Modular Pure-EL1 firmware extensions (`C 4.71`, Zero Fenestra, non-fork `compat/nfp/`).
- **[YCX81/expeed7-models](https://github.com/YCX81/expeed7-models)** — EXPEED 7 NeuPro-S QAT models (`FACENP_V3_PCS16`, `BIRDNP_V2`, and `PCNNP*`/`QDATA*` detector sets).
- **[YCX81/fenestra-z8](https://github.com/YCX81/fenestra-z8)** — Emulation-only Fenestra Z8 port, Core runtime, and `.wlm` plugin SDK (`CC BY-NC-SA 4.0 + EXCEPTIONS.md`).
- **[YCX81/z8-qemu](https://github.com/YCX81/z8-qemu)** — Unified QEMU 11.1.1 Nikon Z8 hardware emulator and interactive lab (`GPL-2.0-or-later`).
