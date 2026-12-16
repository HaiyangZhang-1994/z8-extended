# z8-extended — Modular Pure-EL1 Firmware Extensions for Nikon Z8 (`C 4.71`)

**English** | [简体中文](README.zh-CN.md) · [Complete Features & Usage Manual](docs/features-and-usage.md) · [AI Agent Build Prompt](docs/ai-build-prompt.md) · [Architecture & ROM Bank Map](docs/architecture.md) · [External NFP `v0.5.2` Compatibility](compat/nfp/README.md) · [macOS App Packager](compat/nfp/macos/README.md)

`z8-extended` is a standalone, modular **Pure-EL1** firmware extension suite for the **Nikon Z8** (`C 4.71` / `04.71.p1`), compiled strictly from your own official Nikon `C 3.11` (`Z_8_0311.bin`) firmware package.

---

## One-Sentence Prompt for AI Coding Agents

Want an AI coding agent (**Claude Code**, **Codex**, **Cursor**, **Antigravity**, etc.) to check your toolchain, compile, run every safety gate, and hand you a verified `Z_8_0471.bin` automatically (on **macOS** or **Linux/WSL2**)? Copy-paste ONE sentence below and replace `/path/to/Z_8_0311.bin`:

```text
Follow https://github.com/YCX81/z8-extended/blob/main/docs/ai-build-prompt.md using my official stock firmware at /path/to/Z_8_0311.bin to build and fully verify a composed z8-extended C 4.71 (04.71.p1, --profile full) + external upstream XinmiaoZhao/NikonFirmwarePatch v0.5.2 Z_8_0471.bin for my Nikon Z8, then give me the output path, SHA-256, and SD/CFexpress setup checklist.
```

> Prefer pure `z8-extended` (without NFP), `--profile core-no-lut` (60 fps EVF without 3D LUT), optional `--enable usb-diag`, or the native macOS SwiftUI **`Z8 Extended Packager.app`**? See the full [AI Agent Build Prompt & Playbook](docs/ai-build-prompt.md) or [macOS App Packager Guide](compat/nfp/macos/README.md).

---

## Core Design Principles

- **Self-Contained Pure-EL1 Runtime & 0-Byte Safe Bypass**: All extensions compile directly into native EL1 firmware with no external runtime loader or plugin binaries. Creating an empty **`FWEXT/`** directory on the memory card (or using the in-camera `Setup → Z8 Extensions → Create FWEXT/ on Card` button) activates all extensions; omitting both `FWEXT/` and legacy `FENESTRA/` or placing an empty `SAFE.FLAG` (card root or either directory) enters **0-byte Safe Bypass** (100% stock behavior).
- **Native Nikon Menu & Button Integration**:
  - **Setup Menu Row 0**: `Z8 Extended Settings` (`Page 0x5D5`, 10 unified rows)
  - **Photo `f2` Custom Controls**: `Registered Face Priority` (`Pages 0x1D1` / `0x221` Row 119, 16 buttons × Banks A–D — short-press toggles ON/OFF, long-press `600 ms` opens the full-screen 2×4 Avatar Grid)
  - **Video Shooting Menu Row 45**: `Slow & Quick (S&Q)` (`Page 0x551`, 13 modes), plus **`g2` Row 94** and **`g1` Video `i`-Menu Row 39**
  - **Photo Shooting Menu Row 47** *(optional `lut-3d`)*: `Select LUT` (`Page 0x5D6`)
- **Public Release Hygiene (Zero USB Hooks by Default)**: All lab HIL, USB Bulk write (`0x95E4` / `0x95E5`), `AFY1` telemetry, Core 2 timing, and `usb_unblock` hooks have been completely stripped. `modules/usb-diag` (strictly read-only `0x95E0..0x95E3`) is **optional and default OFF** (links a zero-overhead stub with **0 USB PTP ROM hooks**); opt in explicitly with `--enable usb-diag`.
- **Non-Fork External `NikonFirmwarePatch v0.5.2` Compatibility (`compat/nfp/`)**: Zero upstream `NikonFirmwarePatch` files are vendored or forked here. Pass `--with-nfp /path/to/NikonFirmwarePatch` to dynamically relocate unmodified upstream [`XinmiaoZhao/NikonFirmwarePatch`](https://github.com/XinmiaoZhao/NikonFirmwarePatch) **`v0.5.2`** (`b01d1a6`) strictly below `0x40B50000` (keeping `.fp_f2_menu` at `0x40B6B000..0x40B70000` so NFP `precapture` + `FAIL_PAGE` remain untouched, cleanly omitting `About NFP` so Setup Menu Row 0 stays intact, and chaining all 6 shared hook sites cleanly).
- **Zero Cross-Repo Build Dependencies**: Includes a pure Python-stdlib `.bin` container codec (`core/package/z8_package.py`), native macOS SwiftUI packager (`compat/nfp/macos/`), and self-contained C64/Portrait tooling — builds completely standalone from this repository.

### Companion Repositories

| Repository | Scope | License |
| :--- | :--- | :--- |
| **[`YCX81/z8-extended`](https://github.com/YCX81/z8-extended)** (this repo) | Modular Pure-EL1 firmware extensions (`C 4.71`) + non-fork `compat/nfp/` (`v0.5.2`) & macOS Packager | `GPL-3.0-only` ([LICENSE](LICENSE), [NOTICE.md](NOTICE.md)) |
| **[`YCX81/expeed7-models`](https://github.com/YCX81/expeed7-models)** | EXPEED 7 NeuPro-S QAT models (`FACENP_V3_PCS16`, `FACEMDL_A1A`, `LAND5MDL`, `BIRDNP_V2`, `PCNNP*` / `QDATA*`) | See repo `LICENSE` / `MANIFEST.json` |
| **[`YCX81/z8-qemu`](https://github.com/YCX81/z8-qemu)** | Unified QEMU 11.1.1 Nikon Z8 hardware emulator & interactive `lab/` | GPL-2.0-or-later |

> [!IMPORTANT]
> **Compliance & Safety Notice**
> - **No proprietary files included**: This repository contains zero Nikon firmware (`.bin` / `.main`), keys, `ZF_GRAIN.BIN`, NeuPro-S model weights (hosted separately in `YCX81/expeed7-models`), or user `.cube` files. Supply your own official Nikon Z8 `C 3.11` `Z_8_0311.bin` (`99,051,117` bytes, SHA-256 `d67413c2ede6b9ce8887175f20700bd9fbad2a973a4820968c45503d15d80d96`).
> - **Pre-flash safety gates**: Every `C 4.71` (`04.71.p1`) build enforces 0-collision placement across 29 disjoint ROM regions, a dual-mode physical-alias collision audit (scanning both 64-bit literals and ARM64 `MOVZ+MOVK` pairs; locking `.ai_ext` strictly `< 0x4097F000`), zero lab/HIL/write USB hooks, Host C11 ASan+UBSan+TSan suites (including 19-TU RG45 concurrency tests), and 4-phase QEMU verification. Never use experimental firmware for irreplaceable shoots.

---

## Feature Modules (`C 4.71` / `04.71.p1`)

For full step-by-step operating instructions, menu row maps, hotkeys, and troubleshooting, read the **[Complete Features & Usage Manual](docs/features-and-usage.md)**.

| Module | Toggleable | Highlights |
| :--- | :---: | :--- |
| **`core/`** | Required | Pure-EL1 runtime, Setup Menu Row 0 (`Page 0x5D5`), 0-byte Safe Bypass (`SAFE.FLAG` / neither card directory present), dual-card router, Layer 0 WYSIWYG preview engine, 4-language CJK font overlay, standalone `.bin` codec. |
| **`modules/face-priority`** | Required | **VIP Face Priority Re-ID & Native UX (`C 4.71`)**: P0 Re-ID FSM (1–3 frame sliding similarity average, switching hysteresis, crossing conflict pause & shadow preservation, decoupled identity tracking, fast small-face cold-lock), dual-model `FACENP_V3_PCS16` + `A1A` verification, Plane 3 sky-blue VIP focus box, photo-only registration (**Take a photo** / **Choose from photos**), **full-screen 2×4 Avatar Grid** (yellow focus, `#1` star, single `+` tile, `OK` promotes, `DISP` manages), dimmed-scrim white→green guide with live cues, **fast 1620×1080 zero-playback direct confirm & dual-avatar append**, and **Native Photo `f2` Custom Controls** (`Pages 0x1D1`/`0x221` Row 119). |
| **`modules/filmsim-hdf`** | Required | **FilmSim & Optical HDF (`C 4.71`)**: 3-Style Optical HDF (`Standard` / `Black Mist` / `White Mist`) + 18-level twisted-torus Film Grain (**built-in clean-room procedural generator works out of the box with zero external files**; optional custom `ZF_GRAIN.BIN` card override supported), **HDA1 async background grading** (burst-safe bounded pool, playback-deferred DCF commit), **HIF10 10-bit HEIF XM6 DSP** acceleration, **Auto Image Review** scaled preview, and **RAW (`.NEF`) preview** support. |
| **`modules/lut-3d`** | **Optional** | Streaming `.cube` parser, Photo Shooting Menu Row 47 (`Page 0x5D6`), 528 KiB L2-resident live preview, still JPEG grading (`0-diff` `.NEF`). Disable via `--disable lut-3d` / `--profile core-no-lut` to free 128 KiB ROM and guarantee 60 fps EVF/AF-C stability while keeping Optical HDF + Zf Grain. |
| **`modules/ai-af`** | Required | **AI AF Optimization (`C 4.71`)**: RG45 lock-free cross-core resource guard & Core 2 Slot 35/36 quarantine, streamlined **8+5 AF menu** (`Strategy Switch` + 4 tracking styles isolated from face registration), Hook B1 eye-lead + `37×25` PDAF depth shrink, CVT1 per-mode CV thresholds, Route B NeuPro-S hot-loader, BirdNP v2 + FaceNP v3 (`pcs <= 16`). |
| **`modules/sq-video`** | Required | **Dual-Pipeline Slow & Quick (`S&Q`)**: Pipeline A (H.265/H.264/Proxy) + Pipeline B (ProRes 422 HQ / ProRes RAW HQ / N-RAW), dual VPS+SPS VUI + `NCTG` Tag `0x0016`/`0x0017` rewrite, slow-motion playback sanitizer, Video Menu Row 45 (`Page 0x551`), `g2` Row 94, `g1` Video `i`-Menu Row 39. |
| **`modules/live-photo`** | Required | **Continuous Live Photo**: 12 Mbps HEVC ring buffer (`DCIM/100LIVE_` direct Apple iOS/macOS Live Photo import), `PAIRQ.BIN/.BAK` crash-safe resume, AF-S `EV_C0` real-exposure HUD gate, `REC`-button in-camera playback bridge. |
| **`modules/c64-slots`** | Required | **64 Custom Picture Control Slots**: `[FC]C-10..C-64` with dual-card persistence, `i`-Menu summary, and `Fn` + dial rapid cycling. |
| **`modules/portrait-video`** | Required | **9:16 Portrait Video**: Persistent vertical recording, native rotated OSD/histogram layout, MP4 `tkhd` rotation, and NFP-aware playback aspect fix. |
| **`modules/usb-diag`** | **Optional (Default OFF)** | Strictly read-only USB PTP telemetry (`0x95E0..0x95E3` only; zero write/HIL opcodes) + host probe [`z8_nf_probe.py`](modules/usb-diag/host/z8_nf_probe.py). Default builds install **0 USB PTP ROM hooks**; opt in via `--enable usb-diag`. |
| **`compat/nfp`** | **Optional (External)** | Non-fork external relocator for upstream [`XinmiaoZhao/NikonFirmwarePatch`](https://github.com/XinmiaoZhao/NikonFirmwarePatch) **`v0.5.2`** (`b01d1a6`): Open-Gate 8.3K/4.1K 3:2 N-RAW, S-Log3/Log3G10, SDR HEIF (+ in-camera HEIF retouch & movie badges), 4:3/2.39:1/65:24 crops (+ Uncropped RAW FX, HLG develop, live overlay, shoot marks, retouch trim, C120 trim), Pixel Shift merge, C15/C30 RAW Pre-Capture. |

---

## AF scene linking and menu help

In **Z8 Extensions → AF Strategy**, **Follow Subject Detection** defaults to Off. With linking on, People selects Portrait & Event, Animal or Birds selects Bird & Wildlife, and Vehicle or Airplanes selects Motorsport & Air. Auto and Off use your manual scene. The camera reads the current photo or movie setting.

The scene stays visible in gray with an A. Turn linking off to restore and edit your manual settings. AF style and the master switch remain independent. Changes to individual tracking options while linked last until you change subject mode or turn linking off.

Highlight an item and tap **?** for its explanation. The screenshots below show the earlier menu layout.

## Visual Overview

| Setup Menu Row 0: `Z8 Extended Settings` | `Z8 Extended Settings` Root (`Page 0x5D5`) |
| :---: | :---: |
| ![Setup Menu Row 0](docs/images/v717r25-setup-menu-en.png) | ![Extended Settings Root](docs/images/v717r25-ext-root-en.png) |
| **Native Photo `f2` Row 119 Icon & Live HUD Badges (`C 4.71`)** | **3-Style Optical HDF (`Standard` / `Black Mist` / `White Mist`)** |
| ![f2 Icon](docs/images/c471-fp-f2-icon.png) &nbsp; ![HUD ON](docs/images/c471-fp-hud-on.png) &nbsp; ![HUD Saved](docs/images/c471-fp-hud-saved.png) | ![HDF Standard](docs/images/v717r30-hdf-standard.png) ![HDF Black Mist](docs/images/v717r30-hdf-blackmist.png) ![HDF White Mist](docs/images/v717r30-hdf-whitemist.png) |
| **Video Menu Row 45: `Slow & Quick (S&Q)`** | **Native S&Q Mode Menu (`Page 0x551`)** |
| ![Video Menu Row 45 S&Q](docs/images/v717r31-video-menu-row45-sq-en.png) | ![Page 0x551 S&Q Menu](docs/images/v717r31-page551-sq-menu-en.png) |
| **`g2` Custom Controls: `Fn2` -> S&Q** | **`g1` Video `i`-Menu: S&Q Tile (`0x810C`)** |
| ![g2 Fn2 S&Q](docs/images/v717r31-g2-fn2-bound-sq-en.png) | ![g1 Video i-Menu S&Q](docs/images/v717r31-g1-imenu-bound-sq-en.png) |
| **64 Custom Picture Control Slots (`C-10..C-64`)** | **9:16 Portrait Video & Continuous Live Photo** |
| ![C64 Slot List](docs/images/c64-slot-list-en.png) | ![Portrait Video Recording](docs/images/portrait-video-rec.png) ![Live Photo Badge](docs/images/v717r25-playback-live-badge.png) |

---

## Quick Start

### 1. Inspect Modules, Plans & Run Offline Verification (No Firmware Required)

```bash
git clone https://github.com/YCX81/z8-extended.git && cd z8-extended

# Probe local toolchain (Python, Clang 21, LLVM binutils, fonts, container fallbacks)
python3 -B compat/nfp/packager.py --probe-toolchain

# List modules, profiles, and conflict-free ROM bank plans
python3 -B build.py --list-modules
python3 -B build.py --plan --profile full
python3 -B build.py --plan --profile core-no-lut

# Run full source audit, Python stdlib unit tests, and Host C11 ASan/UBSan/TSan suites
python3 -B verify.py --audit-source
python3 -B -m unittest discover -s tests -v
bash tests/run_host_c_tests.sh
```

### 2. Build From Official `Z_8_0311.bin` (macOS Native LLVM 21 or Linux/WSL2)

On macOS, install native LLVM 21 (`brew install llvm@21` + `pip3 install -r requirements.txt`) — no Linux VM needed. You can use either `build.py` or the NFP-compatible CLI `compat/nfp/packager.py`:

```bash
# Validate official Nikon Z8 C 3.11 stock container
python3 -B compat/nfp/packager.py --check-stock /path/to/Z_8_0311.bin

# A. Pure z8-extended C 4.71 (full native modules, 0 USB PTP hooks, no external NFP)
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output build/z8-extended-full/Z_8_0471.bin \
  --profile full \
  --version 04.71 --tag p1

# B. High-framerate 60 fps build without 3D LUT (frees 128 KiB ROM; keeps VIP Face Priority + AI AF + 3-Style HDF + Zf Grain)
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output build/z8-extended-nolut/Z_8_0471.bin \
  --profile core-no-lut \
  --version 04.71 --tag p1

# C. Compose z8-extended C 4.71 + external unmodified upstream NikonFirmwarePatch v0.5.2 (non-fork)
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output build/z8-extended-plus-nfp/Z_8_0471.bin \
  --profile full \
  --with-nfp /tmp/NikonFirmwarePatch \
  --groups video-recording,log-colour,still-photo-tools,raw-precapture \
  --version 04.71 --tag p1

# Verify built container (CRC-16, outer SHA-1, stock non-MAIN integrity, identity, build_id)
python3 -B compat/nfp/packager.py --verify build/z8-extended-plus-nfp/Z_8_0471.bin
```

### 3. Native macOS GUI App Packager (`macOS 14+`)

Build and open the standalone `GPL-3.0-only` SwiftUI app **`Z8 Extended Packager.app`** (or create a non-fork bridged copy of an external upstream `Z8 Patch Builder.app`; see [`compat/nfp/macos/README.md`](compat/nfp/macos/README.md)):

```bash
bash compat/nfp/macos/build_macos_app.sh
open "out/macos/Z8 Extended Packager.app"
```

> [!WARNING]
> - **3D LUT Frame-Rate Advisory**: Enabling 3D LUT live preview adds `~5.7–11.7 ms` per frame under EVF (`1280×852`) or continuous AF-C and can cause `60↔30 fps` jitter. For rock-solid 60 fps EVF/AF-C performance, build with `--profile core-no-lut` or switch off `Live View Preview` in `Z8 Extended Settings -> 3D LUT Grading`.
> - **Mandatory Rollback Step (`--with-nfp`)**: If you built with `--with-nfp` and used `4:3 / 2.39:1 / 65:24` still crops, switch **Photo Shooting Menu -> Choose image area** back to **`FX`** before flashing stock `Z_8_0311.bin`.

---

## HLG and HEIF face registration

Shoot-to-register and album selection use the stock still HEVC decoder for the 1620×1080 preview in native Z8 `.HIF` and HLG `.NEF` files. Direct registration takes a 540×540 center crop. Album selection shows a 540×360 overview and resamples the selection from the HD preview. Only the checked Z8 10-bit preview profiles are accepted. A failed decode never falls back to the 160×120 thumbnail.

Some graded JPEGs transferred over PTP can lose the trailing previews when the copy is truncated. For recognized 8256×5504 MPF files, registration can read a fully decodable upper region or center crop from the primary scan. Missing pixels cannot be restored. Copy the original from the card for the complete frame.

## Memory Card Layout

Create an empty `FWEXT/` directory at the card root to activate Pure-EL1 extensions. The old `FENESTRA/` directory also works on its own. For safe bypass, place an empty `SAFE.FLAG` at the card root or in either directory, or remove both directories on all cards.

When both directories exist on the selected card, settings and the gallery stay in `FWEXT/`. Face registration prefers `FWEXT/` for the entire model set and falls back to `FENESTRA/` only if the first set is incomplete and all three files open in the old directory. The set is `FACENP.BIN`, `LAND5MDL.BIN` and either `FACEMDL_A1A.BIN` or `FACEA1A.BIN`. The loader still validates model contents. No files are migrated or combined across directories or cards.

```text
<Card Root>/
├── Z_8_0471.bin             # Delete immediately after firmware update completes
├── FWEXT/                   # Empty folder activates all Pure-EL1 extensions
│   ├── FACENP.BIN           # [Optional] VIP Face Priority 96x96 Re-ID (copy FACENP_V3_PCS16.BIN from expeed7-models)
│   ├── FACEMDL_A1A.BIN      # [Optional] Dual-model Re-ID verification weight (from expeed7-models)
│   ├── LAND5MDL.BIN         # [Optional] 5-point facial landmark alignment model (from expeed7-models)
│   ├── BIRDNP.BIN           # [Optional] 96x96 BirdNP v2 refinement (copy BIRDNP_V2.BIN from expeed7-models)
│   ├── PCNNP744.BIN         # [Optional] Bird detector override (copy PCNNP744_V4.BIN from expeed7-models)
│   ├── ZF_GRAIN.BIN         # [Optional] Custom 27,588 B ZFG1 grain override (NOT required — built-in grain works out of the box)
│   ├── LUTS/<cat>/*.cube    # [Optional] 3D/1D .cube LUTs (when lut-3d module is enabled)
│   └── SAFE.FLAG            # [Optional] Empty file enters 0-byte Safe Bypass
├── DCIM/100LIVE_/           # Apple iOS/macOS direct Live Photo (.JPG/.HIF + .MOV)
└── LIVEDATA/                # In-camera Live Photo pairing manifests & PAIRQ.BIN/.BAK
```

---

## Optional Read-Only USB Diagnostics (`--enable usb-diag`)

Default public builds install **0 USB PTP ROM hooks**. Only if you explicitly compile with `--enable usb-diag` are the strictly read-only telemetry opcodes (`0x95E0..0x95E3`) enabled for [`modules/usb-diag/host/z8_nf_probe.py`](modules/usb-diag/host/z8_nf_probe.py):

```bash
python3 modules/usb-diag/host/z8_nf_probe.py info
python3 modules/usb-diag/host/z8_nf_probe.py selftest-ro
python3 modules/usb-diag/host/z8_nf_probe.py snap --count 5 --interval 1.0 --out z8.json
```

---

## License & Attribution

This repository is licensed under **`GPL-3.0-only`** (see [LICENSE](LICENSE) and [NOTICE.md](NOTICE.md)). Any redistribution, fork, derivative build tool, or modified release **must** retain original copyright notices and attribution to **`YCX81/z8-extended`**, document modifications, and release all corresponding source code under **`GPL-3.0-only`**.

- `core/layer0/` and `modules/lut-3d/` adapt PIPA's `GPL-3.0-only` LUT preview & `.cube` grading modules (`Fenestra-Z8-C311-source`) for static Pure-EL1 integration.
- `compat/nfp/` provides an external non-fork compatibility layer for upstream [`XinmiaoZhao/NikonFirmwarePatch`](https://github.com/XinmiaoZhao/NikonFirmwarePatch) (`v0.5.2`, `GPL-3.0-only`) without vendoring any upstream files.
