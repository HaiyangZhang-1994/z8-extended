# z8-extended — Modular Pure-EL1 Firmware Extensions for Nikon Z8 (`C 3.11`)

**English** | [简体中文](README.zh-CN.md) · [Architecture & ROM Bank Map](docs/architecture.md) · [External NFP Compatibility](compat/nfp/README.md)

`z8-extended` is a standalone, modular **Zero-Fenestra Pure-EL1** firmware extension suite for **Nikon Z8** (built strictly from your own official `C 3.11` `Z_8_0311.bin`).

It is cleanly decoupled from both the Fenestra `.wlm` plugin runtime and the hardware emulator, and **is NOT a fork of `NikonFirmwarePatch`**:
- **100% Zero Fenestra**: No Fenestra Core, no `.wlm` modules, no `STARTUP-Z8.0`, no `BOOT-Z8.FLAG`. Everything integrates natively into EL1 — **Setup Menu Row 0 (`Z8 Extended Settings`, Page `0x5D5`)**, **Video Shooting Menu Row 45 (`Slow & Quick (S&Q)`, Page `0x551`)**, **`f2` Photo Custom Controls (Pages `0x1D1`/`0x221` Row 119)**, **`g2` Custom Controls Row 94**, **`g1` Video `i`-Menu Row 39**, and optional **Photo Shooting Menu Row 47 (`Select LUT`, Page `0x5D6`)**.
- **Modular Feature Architecture**: Core runtime (`core/`) + self-contained feature modules (`modules/`), including compile-time toggling of `lut-3d` (`--profile core-no-lut` / `--disable lut-3d` links a zero-overhead scalar stub, frees 128 KiB ROM across Bank 1 & Bank 2, and preserves 60 fps Optical HDF + Zf Film Grain preview) and **zero USB PTP ROM hooks by default** (`usb-diag` is optional and default OFF; opt in via `--enable usb-diag` for strictly read-only `0x95E0..0x95E3` telemetry).
- **Non-Fork External NFP Compatibility (`compat/nfp/`)**: Zero upstream `NikonFirmwarePatch` files are vendored or forked here. Pass `--with-nfp /path/to/NikonFirmwarePatch` to dynamically relocate upstream `XinmiaoZhao/NikonFirmwarePatch` `v0.5.1` (conflict-free regions below `0x40B50000` + superset hook coordinators) and compose it cleanly onto `z8-extended`.
- **Zero Cross-Repo Dependencies**: Includes a standalone Python-stdlib `.bin` container codec (`core/package/z8_package.py`) and self-contained C64/Portrait tooling — requires neither `z8-qemu` nor `fenestra-z8` to build.

### Companion Repositories

| Repository | Scope | License |
| :--- | :--- | :--- |
| **[`YCX81/z8-extended`](https://github.com/YCX81/z8-extended)** (this repo) | Modular Pure-EL1 firmware extensions (`C 4.71`) + non-fork `compat/nfp/` | MIT + per-module SPDX ([NOTICE.md](NOTICE.md)) |
| **[`YCX81/expeed7-models`](https://github.com/YCX81/expeed7-models)** | EXPEED 7 NeuPro-S QAT models (`FACENP_V3_PCS16`, `BIRDNP_V2`, and `PCNNP*` / `QDATA*` profiles) | See repo `LICENSE` / `MANIFEST.json` |
| **[`YCX81/fenestra-z8`](https://github.com/YCX81/fenestra-z8)** | Fenestra Z8 Core runtime & `.wlm` plugin SDK (`V71.7-r17`) | CC BY-NC-SA 4.0 + `EXCEPTIONS.md` |
| **[`YCX81/z8-qemu`](https://github.com/YCX81/z8-qemu)** | Unified QEMU 11.1.1 Nikon Z8 hardware emulator & interactive `lab/` | GPL-2.0-or-later |

> [!IMPORTANT]
> **Compliance & Safety Notice**
> - **No proprietary files included**: This repository contains zero Nikon firmware (`.bin` / `.main`), keys, `ZF_GRAIN.BIN`, NeuPro-S model binaries (hosted separately in `YCX81/expeed7-models`), or user `.cube` files. Supply your own official Nikon Z8 `C 3.11` `Z_8_0311.bin` (`99,051,117` bytes, SHA-256 `d67413c2ede6b9ce8887175f20700bd9fbad2a973a4820968c45503d15d80d96`).
> - **Safety gates & release hygiene**: Every `C 4.71` (`04.71.p1`) build enforces 0-collision ROM bank placement across 29 disjoint regions (retiring & zeroing legacy `.enroll_ux` `0x40A06000..0x40A10000`), a dual-mode ROM physical-alias collision gate (scanning both 64-bit literals and ARM64 `MOVZ+MOVK` pairs; keeping `.ai_ext` strictly `< 0x4097F000`), zero lab/HIL/write USB hooks in public builds, 9 Host C11 ASan+UBSan+TSan suites (including 19-TU RG45 concurrency hardening), and 4-phase pre-flash QEMU verification. Always verify builds before flashing and never use experimental firmware for irreplaceable work.

---

## Feature Modules

| Module | Toggleable | Highlights |
| :--- | :---: | :--- |
| **`core/`** | Required | Pure-EL1 runtime, Setup Menu Row 0 (`Page 0x5D5`), 0-byte Safe Bypass (`SAFE.FLAG` / no `FENESTRA/`), dual-card router, Layer 0 WYSIWYG preview engine, CJK 4-language font overlay, standalone `.bin` codec. |
| **`modules/live-photo`** | Required | Continuous 12 Mbps HEVC Live Photo (`DCIM/100LIVE_` Apple iOS/macOS direct Live Photo import), `PAIRQ.BIN/.BAK` crash-safe resume, AF-S `EV_C0` real-exposure HUD gate, `REC`-button playback bridge. |
| **`modules/filmsim-hdf`** | Required | **3-Style Optical HDF** (Standard / Black Mist / White Mist) + **18-level twisted-torus Nikon Zf Film Grain**, **HDA1 async background grading** (burst-safe, playback-deferred DCF commit), **HIF10 10-bit HEIF XM6 DSP** (`text_z8fx_0x418c4580.bin`), Auto Image Review scaling, and RAW preview support. |
| **`modules/lut-3d`** | **Optional** | Streaming `.cube` parser, 528 KiB L2-resident 3D LUT preview, still JPEG grading (`0-diff` `.NEF`), Photo Shooting Menu Row 47 (`Page 0x5D6`). Disable via `--disable lut-3d` / `--profile core-no-lut` for 60 fps EVF stability and 128 KiB free ROM. |
| **`modules/c64-slots`** | Required | Self-contained 64 Custom Picture Control slots (`[FC]C-10..C-64`) with dual-card persistence and `Fn`+dial cycling. |
| **`modules/portrait-video`** | Required | Persistent 9:16 portrait video recording, native vertical OSD/histogram alignment, MP4 `tkhd` rotation, and NFP-aware playback aspect fix. |
| **`modules/sq-video`** | Required | Dual-pipeline S&Q (Pipeline A: H.265/H.264/Proxy + Pipeline B: ProRes 422 HQ / ProRes RAW HQ / N-RAW), dual VPS+SPS VUI + `NCTG` Tag `0x0016`/`0x0017` rewrite, slow-motion playback sanitizer, Video Menu Row 45 (`Page 0x551`), `g2` Row 94, `g1` Video `i`-Menu Row 39. |
| **`modules/usb-diag`** | **Optional (Default OFF)** | Strictly read-only USB PTP diagnostics (`0x95E0..0x95E3` only; zero write/HIL opcodes) + cross-platform host probe [`z8_nf_probe.py`](modules/usb-diag/host/z8_nf_probe.py). Default builds link a zero-overhead stub and install **0 USB PTP ROM hooks**; opt in with `--enable usb-diag`. |
| **`modules/ai-af`** | Required | **AI AF Optimization (`C 4.71`)**: RG45 lock-free cross-core resource guard & Core 2 Slot 35/36 quarantine, SubjectPolicy v2 with streamlined 7+5 AF menu (`Strategy Switch` + 4 tracking styles with enrollment isolation), Hook B1 eye-lead + `37×25` PDAF depth shrink, CVT1 per-mode CV thresholds, Route B NeuPro-S hot-loader, BirdNP v2 & FaceNP v3 (`pcs <= 16`) runtimes. |
| **`modules/face-priority`** | Required | **VIP Face Priority Re-ID & Native UX (`C 4.71`)**: P0 Re-ID state machine (sliding window, crossing conflict pause & hysteresis, decoupled identity tracking, fast small-face cold-lock), dual-model `FACENP_V3_PCS16` + `A1A` verification, Plane 3 sky-blue VIP focus box, **full-screen 2×4 Avatar Grid** (yellow focus frame, `#1` priority star, single `+` entry), **dimmed-scrim center guide** with live dynamic cues, **fast 1620×1080 zero-playback direct confirm & dual-avatar append**, and **Native Photo `f2` Custom Controls** (Pages `0x1D1`/`0x221` Row 119). |
| **`compat/nfp`** | **Optional (External)** | Non-fork compatibility relocator for official [XinmiaoZhao/NikonFirmwarePatch](https://github.com/XinmiaoZhao/NikonFirmwarePatch) `v0.5.1` (Open-Gate 8.3K/4.1K 3:2 N-RAW, S-Log3/Log3G10, SDR HEIF, 4:3/2.39:1/65:24 crops, Pixel Shift merge, C15/C30 RAW Pre-Capture). |

---

## Visual Overview (`V71.7-r31` Pure EL1 Baseline)

| Video Menu Row 45: `Slow & Quick (S&Q)` | Native S&Q Menu (`Page 0x551`) |
| :---: | :---: |
| ![Video Menu Row 45 S&Q](docs/images/v717r31-video-menu-row45-sq-en.png) | ![Page 0x551 S&Q Menu](docs/images/v717r31-page551-sq-menu-en.png) |
| **`g2` Custom Controls: `Fn2` -> S&Q** | **`g1` Video `i`-Menu: S&Q Tile (`0x810C`)** |
| ![g2 Fn2 S&Q](docs/images/v717r31-g2-fn2-bound-sq-en.png) | ![g1 Video i-Menu S&Q](docs/images/v717r31-g1-imenu-bound-sq-en.png) |
| **Setup Menu Row 0: `Z8 Extended Settings`** | **`Z8 Extended Settings` Root (`Pure Mode`)** |
| ![Setup Menu Row 0](docs/images/v717r25-setup-menu-en.png) | ![Extended Settings Root](docs/images/v717r25-ext-root-en.png) |

| 3-Style Optical HDF: `Standard` | `Black Mist` | `White Mist` |
| :---: | :---: | :---: |
| ![HDF Standard](docs/images/v717r30-hdf-standard.png) | ![HDF Black Mist](docs/images/v717r30-hdf-blackmist.png) | ![HDF White Mist](docs/images/v717r30-hdf-whitemist.png) |

---

## Quick Start

### 1. Inspect Modules, Plans & Run Offline Verification (No Firmware Required)

```bash
git clone https://github.com/YCX81/z8-extended.git && cd z8-extended

# List core, modules, external compat adapters, and profiles
python3 build.py --list-modules

# Inspect conflict-free ROM bank map for full vs no-LUT vs +NFP plans
python3 build.py --plan --profile full
python3 build.py --plan --profile core-no-lut
python3 build.py --plan --profile full --with-nfp /path/to/NikonFirmwarePatch

# Audit source tree, bank disjointness, and run stdlib + Host C11 ASan/UBSan suites
python3 verify.py --audit-source
python3 -B -m unittest discover -s tests -v
bash tests/run_host_c_tests.sh
```

### 2. Build From Official `Z_8_0311.bin` (Linux / WSL2 with LLVM/Clang 21)

```bash
# Check official stock Z_8_0311.bin
python3 build.py --check-stock /path/to/Z_8_0311.bin

# A. Pure z8-extended (full native modules, zero USB PTP hooks, zero external NFP)
python3 build.py \
  --stock /path/to/Z_8_0311.bin \
  --profile full \
  --version 04.71 --tag p1 \
  --output-dir build/z8-extended-full

# B. High-framerate 60 fps build without 3D LUT (frees 128 KiB ROM, keeps AI AF + Face Priority + 3-Style HDF + Zf Grain)
python3 build.py \
  --stock /path/to/Z_8_0311.bin \
  --profile core-no-lut \
  --version 04.71 --tag p1 \
  --output-dir build/z8-extended-nolut

# C. Compose z8-extended + external upstream NikonFirmwarePatch v0.5.1 (non-fork!)
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch
python3 build.py \
  --stock /path/to/Z_8_0311.bin \
  --profile full \
  --with-nfp /tmp/NikonFirmwarePatch \
  --version 04.71 --tag p1 \
  --output-dir build/z8-extended-plus-nfp
```

> [!WARNING]
> **3D LUT Frame-Rate Advisory**: Enabling 3D LUT live preview adds `~5.7–11.7 ms` per frame under EVF (`1280×852`) or continuous AF-C and can cause `60↔30 fps` jitter. For rock-solid 60 fps EVF/AF-C performance, build with `--profile core-no-lut` or disable `Live View Preview` inside `Z8 Extended Settings -> 3D LUT Grading`.
> **Before reverting to stock firmware**: If you built with `--with-nfp` and used `4:3 / 2.39:1 / 65:24` still crops, switch `Photo Shooting Menu -> Choose image area` back to **`FX`** before flashing stock `Z_8_0311.bin`.

## Memory Card Layout

Create an empty `FENESTRA/` directory on the card root to activate Pure-EL1 extensions (zero `.wlm` or `STARTUP-Z8.0` files needed; place an empty `SAFE.FLAG` anywhere in root or `FENESTRA/` for 0-byte Safe Bypass):

```text
<Card Root>/
├── Z_8_0471.bin             # Remove immediately after firmware update
├── FENESTRA/                # Empty folder activates extensions (no .wlm files!)
│   ├── FACENP_V3_PCS16.BIN  # [Optional] 96x96 128-D VIP Face Re-ID model (from expeed7-models)
│   ├── BIRDNP.BIN           # [Optional] 96x96 BirdNP v2 refinement model (from expeed7-models)
│   ├── ZF_GRAIN.BIN         # [Optional] User-supplied 27,588 B Zf grain map (only for Film Grain)
│   ├── LUTS/<cat>/*.cube    # [Optional] 3D/1D .cube LUTs (if lut-3d module enabled)
│   └── SAFE.FLAG            # [Optional] Place to enter 0-byte Safe Bypass
├── DCIM/100LIVE_/           # Apple iOS/macOS direct Live Photo (.JPG/.HIF + .MOV)
└── LIVEDATA/                # In-camera Live Photo pairing manifests & PAIRQ.BIN/.BAK
```

## Optional Read-Only USB Diagnostics (`--enable usb-diag`)

Default public builds install **zero USB PTP ROM hooks**. If you explicitly build with `--enable usb-diag`, you can query strictly read-only telemetry (`0x95E0..0x95E3`) via:

```bash
python3 modules/usb-diag/host/z8_nf_probe.py info
python3 modules/usb-diag/host/z8_nf_probe.py selftest-ro
python3 modules/usb-diag/host/z8_nf_probe.py snap --count 5 --interval 1.0 --out z8.json
```
