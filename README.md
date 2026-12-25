# z8-extended — Modular Pure-EL1 Firmware Extensions for Nikon Z8 (`C 4.71`)

**English** | [简体中文](README.zh-CN.md) · [USB Debug & Black-Box Diagnostics Guide (`04.71.e1`)](docs/usb-debug-and-diagnostics.md) · [Complete Features & Usage Manual](docs/features-and-usage.md) · [AI Agent Build Prompt](docs/ai-build-prompt.md) · [Architecture & ROM Bank Map](docs/architecture.md) · [External NFP `v0.5.2` Compatibility](compat/nfp/README.md) · [macOS App Packager](compat/nfp/macos/README.md) · [Contributing](CONTRIBUTING.md)

`z8-extended` is a standalone, modular **Pure-EL1** firmware extension suite for the **Nikon Z8** (`C 4.71`), compiled strictly from your own official Nikon `C 3.11` (`Z_8_0311.bin`) firmware package.

> [!IMPORTANT]
> **Diagnostic & USB-Debug Branch (`feat/usb-debug-diag` / `04.71.e1`, `bcdDevice = 0x0471`)**
>
> This branch packages the complete `z8-extended` firmware together with two out-of-the-box diagnostic subsystems — see the **[USB Debug & Black-Box Diagnostics Guide](docs/usb-debug-and-diagnostics.md)** for full details:
> 1. **Anti-Battery-Pull Fault/Crash Black-Box + Photo-Linked AF Trajectory & Recipe Replay (`core/diag/`)**: automatically writes CRC32-verified fault bundles (`FWEXT\DIAG\ERR_0..7.BIN`, `SESS_0/1.BIN`, `LAST_OP.BIN`) and per-shot AF trajectory logs (`SHOTS_00..03.BIN`, `SHOT_IDX.CSV`). **Privacy guarantee**: `ERR_0..7.BIN` contains **zero** face embeddings, **zero** registered person names, and **zero** photos/pixels, so testers can safely zip and share `FWEXT\DIAG\` in bug reports.
> 2. **Clean-Room Pure-EL1 USB Debug & HIL Engine (`modules/usb-diag/`, default ON on this branch)**: read-only PTP memory/register inspection (`0x95E0..0x95E3`, `0x95E5`), high-speed `0x95E4` USB 3.2 card staging & hands-free `update-fw`, bounded `<= 15 s` virtual key/shutter control, and 9 USB-connected UI/recording unblock hooks (hard-rejects arbitrary RAM writes / AT / shell). Pass **`--disable usb-diag`** to strip all USB/unblock hooks (`0 B` `.hil_lab`) while keeping black-box diagnostics and photo AF replay.
>
> ```bash
> # Build default diagnostic + USB-Debug firmware (04.71.e1); add --with-nfp <dir> or --disable usb-diag as needed
> python3 -B build.py --stock /path/to/Z_8_0311.bin --output-dir out/diag-full
>
> # Decode FWEXT/DIAG/ fault reports or generate an offline HTML photo AF trajectory replay
> python3 tools/z8_diag_decode.py /path/to/FWEXT/DIAG
> python3 tools/z8_photo_af_replay.py /path/to/FWEXT/DIAG --photos-dir /path/to/DCIM --html replay.html
>
> # Live read-only USB probe & hands-free HIL control (run z8_mac_usb_guard.sh prep first on macOS)
> python3 modules/usb-diag/host/z8_nf_probe.py info
> python3 modules/usb-diag/host/z8_hil_ctl.py ping
> ```

---

## One-Sentence Prompt for AI Coding Agents

Want an AI coding agent (**Claude Code**, **Codex**, **Cursor**, **Antigravity**, etc.) to check your toolchain, compile, run every safety gate, and hand you a verified `Z_8_0471.bin` automatically (on **macOS** or **Linux/WSL2**)? Copy-paste ONE sentence below and replace `/path/to/Z_8_0311.bin`:

```text
Follow https://github.com/YCX81/z8-extended/blob/main/docs/ai-build-prompt.md using my official stock firmware at /path/to/Z_8_0311.bin to build and fully verify a composed z8-extended C 4.71 (04.71.p3, --profile full) + external upstream XinmiaoZhao/NikonFirmwarePatch v0.5.2 Z_8_0471.bin for my Nikon Z8, then give me the output path, SHA-256, and SD/CFexpress setup checklist.
```

> Prefer pure `z8-extended` (without NFP), `--profile core-no-lut` (60 fps EVF without 3D LUT), optional `--enable usb-diag`, or the native macOS SwiftUI **`Z8 Extended Packager.app`**? See the full [AI Agent Build Prompt & Playbook](docs/ai-build-prompt.md) or [macOS App Packager Guide](compat/nfp/macos/README.md).

---

## Core Design Principles

- **Self-Contained Pure-EL1 Runtime & 0-Byte Safe Bypass**: All extensions compile directly into native EL1 firmware with no external runtime loader or plugin binaries. Creating an empty **`FWEXT/`** directory on the memory card (or using the in-camera `Setup → Z8 Extensions → Create FWEXT/ on Card` button) activates all extensions; omitting both `FWEXT/` and legacy `FENESTRA/` or placing an empty `SAFE.FLAG` (card root or either directory) enters **0-byte Safe Bypass** (100% stock behavior).
- **Native Nikon Menu & Button Integration**:
  - **Setup Menu Row 0**: `Z8 Extensions` (`Page 0x5D5`, 10 unified rows) with a full scrollable multi-line **`?` Help Viewer (`Page 0x7`)** covering 91 items across all 4 languages (`EN / zh-CN / zh-TW / JA`, 0 missing Stage 3 CJK glyphs)
  - **Photo `f2` Custom Controls**: `Registered Face Priority` (`Pages 0x1D1` / `0x221` Row 119, 16 buttons × Banks A–D — short-press toggles ON/OFF, long-press `600 ms` opens the full-screen 2×4 Avatar Grid)
  - **Video Shooting Menu Row 45**: `Slow & Quick (S&Q)` (`Page 0x551`, 13 modes), plus **`g2` Row 94** and **`g1` Video `i`-Menu Row 39**
  - **Photo Shooting Menu Row 47** *(optional `lut-3d`)*: `Select LUT` (`Page 0x5D6`)
- **Branch-Specific Diagnostic & USB Hygiene (`feat/usb-debug-diag`)**: On this diagnostic branch, `modules/usb-diag` (clean-room `0x95E0..0x95E5` read-only inspection + bounded HIL controller + 9 USB UI unblock hooks; arbitrary RAM writes / AT / shell remain hard-rejected) is **enabled by default** and cleanly removable with `--disable usb-diag` (links a zero-overhead stub with **0 USB/unblock ROM hooks** and `0 B` `.hil_lab`). For a release build without USB hooks or black-box recorders, use the `main` branch.
- **Non-Fork External `NikonFirmwarePatch v0.5.2` Compatibility (`compat/nfp/`)**: Zero upstream `NikonFirmwarePatch` files are vendored or forked here. Pass `--with-nfp /path/to/NikonFirmwarePatch` to dynamically relocate unmodified upstream [`XinmiaoZhao/NikonFirmwarePatch`](https://github.com/XinmiaoZhao/NikonFirmwarePatch) **`v0.5.2`** (`b01d1a6`) strictly below `0x40B50000` (keeping `.fp_f2_menu` at `0x40B6B000..0x40B70000` so NFP `precapture` + `FAIL_PAGE` remain untouched, cleanly omitting `About NFP` so Setup Menu Row 0 stays intact, and chaining all 6 shared hook sites cleanly).
- **Optional Single-Point AF Compatibility (`compat/spaf/`)**: An external adapter for South-Bridge `z8-single-point-subject-detection` `v36-lite` (GPL-3.0). Pass `--with-spaf /path/to/checkout` to read the unmodified external `data/` at build time and relocate the 1,552 B core + 7,600 B arena into the registered alias-free `spaf_core` bank (`0x40948000..0x4094B000`), dynamically chain `live_ui_menu_text` and NFP Q3 hooks, and gate the runtime entries on safe bypass. No prebuilt binary diff is stored. See [`compat/spaf/README.md`](compat/spaf/README.md). Experimental; not real-camera validated on z8-extended yet.
- **Zero Cross-Repo Build Dependencies**: Includes a pure Python-stdlib `.bin` container codec (`core/package/z8_package.py`), native macOS SwiftUI packager (`compat/nfp/macos/`), and self-contained C64/Portrait tooling — builds completely standalone from this repository.

### Companion Repositories

| Repository | Scope | License |
| :--- | :--- | :--- |
| **[`YCX81/z8-extended`](https://github.com/YCX81/z8-extended)** (this repo) | Modular Pure-EL1 firmware extensions (`C 4.71`) + non-fork `compat/nfp/` (`v0.5.2`) & macOS Packager | `GPL-3.0-only` ([LICENSE](LICENSE), [NOTICE.md](NOTICE.md)) |
| **[`YCX81/expeed7-models`](https://github.com/YCX81/expeed7-models)** | EXPEED 7 NeuPro-S QAT models (`M1U480`, `FACE_C2`, `BODYNP`, `FACENP_V3_PCS16`, `FACEA1A` / `FACEMDL_A1A`, `LAND5`, `BIRDFIND` / `BIRDEXAM`, `PCNNP*` / `QDATA*`) | See repo `LICENSE` / `MANIFEST.json` |
| **[`YCX81/z8-qemu`](https://github.com/YCX81/z8-qemu)** | Unified QEMU 11.1.1 Nikon Z8 hardware emulator & interactive `lab/` | GPL-2.0-or-later |

> [!IMPORTANT]
> **Compliance & Safety Notice**
> - **No proprietary files included**: This repository contains zero Nikon firmware (`.bin` / `.main`), keys, `ZF_GRAIN.BIN`, NeuPro-S model weights (hosted separately in `YCX81/expeed7-models`), or user `.cube` files. Supply your own official Nikon Z8 `C 3.11` `Z_8_0311.bin` (`99,051,117` bytes, SHA-256 `d67413c2ede6b9ce8887175f20700bd9fbad2a973a4820968c45503d15d80d96`).
> - **Pre-flash safety gates**: Every `C 4.71` (`04.71.p3`) build enforces 0-collision placement across all disjoint ROM regions (including `+118.75 KiB` across 9 zero-collision `reserve_*` banks and a 100% zero-guarded `0x40B0E000..0x40B10000` NFP Log recording workspace), a dual-mode physical-alias collision audit (scanning both 64-bit literals and ARM64 `MOVZ+MOVK` pairs; locking `.ai_ext` strictly `< 0x4097F000`), zero lab/HIL/write USB hooks, Host C11 ASan+UBSan+TSan suites (including 19-TU RG45 concurrency tests), and 4-phase QEMU verification. Never use experimental firmware for irreplaceable shoots.

---

## Feature Modules (`C 4.71` / `04.71.p3`)

For full step-by-step operating instructions, menu row maps, hotkeys, and troubleshooting, read the **[Complete Features & Usage Manual](docs/features-and-usage.md)**.

| Module | Toggleable | Highlights |
| :--- | :---: | :--- |
| **`core/`** | Required | Pure-EL1 runtime, Setup Menu Row 0 (`Page 0x5D5`), full multi-line `?` Help Viewer (`Page 0x7`, 91 items × 4 languages), 0-byte Safe Bypass (`SAFE.FLAG` / neither card directory present), dual-card router, Layer 0 WYSIWYG preview engine, 4-language CJK font overlay, standalone `.bin` codec. |
| **`modules/face-priority`** | Required | **VIP Face Priority Re-ID & Native UX (`C 4.71`)**: Photo & **Video mode** VIP recognition (**Core 2 `Slot 35 FACENP V3 + A1A`** + **`BODYNP.BIN`** body Re-ID with automatic `16:9` letterbox vs Open Gate `3:2` alignment and smooth 24 Hz/120p freshness cadence), P0 Re-ID FSM (1–3 frame sliding similarity average, switching hysteresis, grey-zone `A1A` re-verification, crossing conflict pause & shadow preservation, decoupled identity tracking, fast small-face cold-lock), **`Z8FaceVault`** zero-reenroll automatic feature migration + 3-tier dual-model verification, Plane 3 sky-blue VIP focus box, photo-only registration (**Take a photo** / **Choose from photos**, portrait-orientation registration, non-face album rejection, stale-buffer single-face confirm protection & album black-screen fix), **full-screen 2×4 Avatar Grid** (yellow focus, `#1` star, single `+` tile, `OK` promotes, `DISP` manages), dimmed-scrim white→green guide, **fast 1620×1080 zero-playback direct confirm & dual-avatar append**, and **Native Photo `f2` Custom Controls** (`Pages 0x1D1`/`0x221` Row 119) with **dual-badge LiveView HUD coexistence** (`LIVE` / `S&Q` + `60×60` Face Priority badge, automatically hidden in `i`-Menu, Info Display, shortcut overlays, and menus). |
| **`modules/filmsim-hdf`** | Required | **FilmSim & Optical HDF (`C 4.71`)**: 3-Style Optical HDF (`Standard` / `Black Mist` / `White Mist`) + 18-level twisted-torus Film Grain (**built-in clean-room procedural generator works out of the box with zero external files**; optional custom `ZF_GRAIN.BIN` card override supported), **HDA1 async background grading** (burst-safe bounded pool, playback-deferred DCF commit), **HIF10 10-bit HEIF XM6 DSP** acceleration, **Auto Image Review** scaled preview, and **RAW (`.NEF`) preview** support. |
| **`modules/lut-3d`** | **Optional** | Streaming `.cube` parser, Photo Shooting Menu Row 47 (`Page 0x5D6`), 528 KiB L2-resident live preview, still JPEG grading (`0-diff` `.NEF`). Disable via `--disable lut-3d` / `--profile core-no-lut` to free 128 KiB ROM and guarantee 60 fps EVF/AF-C stability while keeping Optical HDF + Zf Grain. |
| **`modules/bird-af`** | **Optional** | **Bird AF (beta)**: with the subject set to `Birds` in photo mode it runs by itself; custom settings a1 to a3 and the limiter act on it as on the stock focus. A finder looks for birds in the whole picture (`BIRDFIND.BIN`), an examiner looks closer at each (`BIRDEXAM.BIN` on Core 2), one set of rules holds the bird through branches, other birds and gaps, and its distance is taken from the phase cells layer by layer. Disable via `--disable bird-af`; without the module or its two files birds are left to the stock firmware. |
| **`modules/ai-af`** | Required | **AI AF Optimization (`C 4.71`)**: **10+5 AF Strategy menu** with **Row 8 `Core 2 HD Sub-NPU`** (**default `On (Auto)`**; Photo `Auto` `M1U480.BIN` 480p 30 Hz, `People` `FACE_C2.BIN` + `BODYNP.BIN`; Video full People Core 2 `Slot 35` VIP + `Slot 36` `FACE_C2.BIN` + `BODYNP.BIN` even when VIP is Off, `16:9` / Open Gate `3:2` aligned at 24 Hz; Auto HD 480 Photo-only), RG45 lock-free cross-core resource guard, Hook B1 eye-lead + `37×25` PDAF depth shrink, CVT1 per-mode CV thresholds, Route B hot-loader, FaceNP v3 (`pcs <= 16`). |
| **`modules/sq-video`** | Required | **Dual-Pipeline Slow & Quick (`S&Q`)**: Pipeline A (H.265/H.264/Proxy) + Pipeline B (ProRes 422 HQ / ProRes RAW HQ / N-RAW), dual VPS+SPS VUI + `NCTG` Tag `0x0016`/`0x0017` rewrite, slow-motion playback sanitizer, Video Menu Row 45 (`Page 0x551`), `g2` Row 94, `g1` Video `i`-Menu Row 39. |
| **`modules/live-photo`** | Required | **Continuous Live Photo**: 12 Mbps HEVC ring buffer (`DCIM/100LIVE_` direct Apple iOS/macOS Live Photo import), `PAIRQ.BIN/.BAK` crash-safe resume, AF-S `EV_C0` real-exposure HUD gate, dual-badge LiveView HUD coexistence with auto-hide on menus/overlays, `REC`-button in-camera playback bridge. |
| **`modules/c64-slots`** | Required | **64 Custom Picture Control Slots**: `[FC]C-10..C-64` with dual-card persistence, SHOOT A/B/C/D bank-switch isolation, debounced + pre-shutdown synchronous selector flush (retains immediate switch-and-power-off choices), `i`-Menu summary, and `Fn` + dial rapid cycling. |
| **`modules/portrait-video`** | Required | **9:16 Portrait Video**: Persistent vertical recording, native rotated OSD/histogram layout, MP4 `tkhd` rotation, and NFP-aware playback aspect fix. |
| **`modules/usb-diag`** | **Optional (Default ON here)** | Clean-room Pure-EL1 USB Debug & HIL engine (`0x95E0..0x95E5`, read-only RAM/register inspection, `0x95E4` bulk card stager, `<= 15 s` virtual key/shutter driver, hands-free `update-fw`, and 9 USB UI/recording unblock hooks; raw RAM writes hard-rejected) + [`z8_nf_probe.py`](modules/usb-diag/host/z8_nf_probe.py) & [`z8_hil_ctl.py`](modules/usb-diag/host/z8_hil_ctl.py). Disable cleanly via `--disable usb-diag` (`0` USB hooks). |
| **`compat/nfp`** | **Optional (External)** | Non-fork external relocator for upstream [`XinmiaoZhao/NikonFirmwarePatch`](https://github.com/XinmiaoZhao/NikonFirmwarePatch) **`v0.5.2`** (`b01d1a6`): Open-Gate 8.3K/4.1K 3:2 N-RAW, S-Log3/Log3G10, SDR HEIF (+ in-camera HEIF retouch & movie badges), 4:3/2.39:1/65:24 crops (+ Uncropped RAW FX, HLG develop, live overlay, shoot marks, retouch trim, C120 trim), Pixel Shift merge, C15/C30 RAW Pre-Capture. |
| **`compat/spaf`** | **Optional (External adapter)** | `--with-spaf` external adapter for South-Bridge single-point AF subject detection (`v36-lite`): dynamically relocates core/arena into the registered alias-free `spaf_core` bank, chains the current menu text handler and NFP Q3 hook, migrates the title id to `0xFAD`, gates runtime entries on safe bypass, and adds photo Single-point detection box + AF point coexistence, the native `Active subject detection options` menu and persistent masks. See [`compat/spaf/README.md`](compat/spaf/README.md). |

---

## Core 2 HD Sub-NPU, AF Scene Linking & `?` Help Viewer

In **Setup → Z8 Extensions → AF Strategy** (**10 rows** on the main page + 5 rows under **Advanced AF >**):

- **Row 1 — `Enable Bird AF Boost (beta)` (default: `On`)**: With the subject set to `Birds` in photo mode, `modules/bird-af` runs by itself, whatever the rows below say; the scene, style and stability rows turn gray for as long. `Off` leaves birds to the stock AF logic. Builds without the module have no such row.
- **Row 8 — `Core 2 HD Sub-NPU` (default: `On (Auto)`)**: 4 modes — **`On (Auto)`**, `People Only`, `Auto HD 480`, and `Off`.
  - **Photo mode**: `Auto` runs `M1U480.BIN` 480p 30 Hz full-frame HD detection; `People` runs `FACE_C2.BIN` distant/small-face/RC1/crossing HD zoom plus `BODYNP.BIN` body Re-ID.
  - **Video mode**: Full People Core 2 support — both `Slot 35` VIP Face Recognition (`FACENP V3 + A1A`) and `Slot 36` `FACE_C2.BIN` + `BODYNP.BIN` (active in Video People mode even when VIP is `Off` if `Core 2 HD Sub-NPU` is `On (Auto)` or `People Only`), with automatic `16:9` letterbox vs Open Gate `3:2` coordinate alignment and smooth 24 Hz cadence. Turning `Core 2 HD Sub-NPU` `Off` leaves Video `Slot 35` VIP unaffected. `M1U480.BIN` remains strictly Photo-only.
- **Row 3 — `Follow Subject Detection` (default: `Off`)**: With linking on, People selects Portrait & Event, Animal selects Wildlife, and Vehicle or Airplanes selects Motorsport & Air. Auto and Off use your manual scene; Birds go by `bird-af`, or without it by the stock AF logic. The scene stays visible in gray with an `A`; turning linking off restores your manual preset, while `AF Style` and the master switch stay independent.
- **Full Multi-Line `?` Help Viewer (`Page 0x7`)**: Highlight any row in `Z8 Extensions` (`Page 0x5D5`) and press the physical **`?`** button (or tap the top-right **`?`** icon) to open a full scrollable multi-line help sheet in all 4 languages (`EN / zh-CN / zh-TW / JA`, 91 items, 0 missing Stage 3 CJK glyphs). The screenshots below show the earlier menu layout.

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
  --version 04.71 --tag p3

# B. High-framerate 60 fps build without 3D LUT (frees 128 KiB ROM; keeps VIP Face Priority + AI AF + 3-Style HDF + Zf Grain)
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output build/z8-extended-nolut/Z_8_0471.bin \
  --profile core-no-lut \
  --version 04.71 --tag p3

# C. Compose z8-extended C 4.71 (full: 3D LUT + Bird AF + AI AF + VIP Face) + external unmodified upstream NikonFirmwarePatch v0.5.2 (non-fork)
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output build/z8-extended-plus-nfp/Z_8_0471.bin \
  --profile full \
  --with-nfp /tmp/NikonFirmwarePatch \
  --groups video-recording,log-colour,still-photo-tools,raw-precapture \
  --version 04.71 --tag p3

# D. Optional: add external single-point AF subject detection adapter (South-Bridge v36-lite, no vendored data)
git clone https://github.com/South-Bridge/z8-single-point-subject-detection.git /tmp/z8-single-point
# Works with build.py directly OR combined with --with-nfp via compat/nfp/packager.py:
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output build/z8-extended-plus-nfp-spaf/Z_8_0471.bin \
  --profile full \
  --with-nfp /tmp/NikonFirmwarePatch \
  --with-spaf /tmp/z8-single-point \
  --groups video-recording,log-colour,still-photo-tools,raw-precapture \
  --version 04.71 --tag e1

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

When both directories exist on the selected card, settings and the gallery stay in `FWEXT/`. Face registration prefers `FWEXT/` for the entire model set and falls back to `FENESTRA/` only if the first set is incomplete and all three files open in the old directory. The set is `FACENP.BIN`, `LAND5.BIN` (or `LAND5MDL.BIN`), and `FACEA1A.BIN` (or `FACEMDL_A1A.BIN`). Existing VIP galleries migrate automatically via `Z8FaceVault` with zero re-enrollment. The loader still validates model contents, and no files are migrated or combined across directories or cards.

```text
<Card Root>/
├── Z_8_0471.bin             # Delete immediately after firmware update completes
├── FWEXT/                   # Empty folder activates all Pure-EL1 extensions
│   ├── M1U480.BIN           # [Optional] Core 2 Slot 36 Auto-mode 480p 30 Hz full-frame HD detector (Photo-only)
│   ├── FACE_C2.BIN          # [Optional] Core 2 Slot 36 People distant/small-face/crossing HD zoom (Photo & Video)
│   ├── BODYNP.BIN           # [Optional] Body Re-ID for People tracking & occlusion recovery (Photo & Video)
│   ├── BIRDFIND.BIN         # [Optional] Finder of bird-af, main path (Photo Birds; goes with BIRDEXAM.BIN)
│   ├── BIRDEXAM.BIN         # [Optional] Examiner of bird-af, Core 2 Slot 35 (Photo Birds; goes with BIRDFIND.BIN)
│   ├── FACENP.BIN           # [Optional] VIP Face Priority 96x96 Re-ID (copy FACENP_V3_PCS16.BIN; Photo & Video)
│   ├── FACEA1A.BIN          # [Optional] ARM64 INT8 dual-model cross-verifier (also accepts FACEMDL_A1A.BIN)
│   ├── LAND5.BIN            # [Optional] 5-point facial landmark aligner (also accepts LAND5MDL.BIN)
│   ├── ZF_GRAIN.BIN         # [Optional] Custom 27,588 B ZFG1 grain override (NOT required — built-in grain works out of the box)
│   ├── LUTS/<cat>/*.cube    # [Optional] 3D/1D .cube LUTs (when lut-3d module is enabled)
│   └── SAFE.FLAG            # [Optional] Empty file enters 0-byte Safe Bypass
├── DCIM/100LIVE_/           # Apple iOS/macOS direct Live Photo (.JPG/.HIF + .MOV)
└── LIVEDATA/                # In-camera Live Photo pairing manifests & PAIRQ.BIN/.BAK
```

---

## USB Debug, HIL & Offline Diagnostic Tools (`feat/usb-debug-diag`)

On this branch (`04.71.e1`), both the anti-battery-pull diagnostic black-box (`tools/z8_diag_decode.py`, `tools/z8_photo_af_replay.py`) and the clean-room Pure-EL1 USB Debug/HIL module (`0x95E0..0x95E5`) are enabled by default (disable USB hooks anytime with `--disable usb-diag`). See [`docs/usb-debug-and-diagnostics.md`](docs/usb-debug-and-diagnostics.md) for the complete guide:

```bash
# Offline black-box fault decoder & photo-linked AF trajectory replay
python3 tools/z8_diag_decode.py /path/to/FWEXT/DIAG
python3 tools/z8_photo_af_replay.py --diag /path/to/FWEXT/DIAG --dcim /path/to/DCIM --html af_replay.html

# Live USB probe & hands-free HIL control (raw RAM writes are hard-rejected)
python3 modules/usb-diag/host/z8_nf_probe.py info
python3 modules/usb-diag/host/z8_nf_probe.py selftest-ro
python3 modules/usb-diag/host/z8_hil_ctl.py ping
```

---

## License & Attribution

This repository is licensed under **`GPL-3.0-only`** (see [LICENSE](LICENSE) and [NOTICE.md](NOTICE.md)). Any redistribution, fork, derivative build tool, or modified release **must** retain original copyright notices and attribution to **`YCX81/z8-extended`**, document modifications, and release all corresponding source code under **`GPL-3.0-only`**.

- `core/layer0/` and `modules/lut-3d/` adapt PIPA's `GPL-3.0-only` LUT preview & `.cube` grading modules (`Fenestra-Z8-C311-source`) for static Pure-EL1 integration.
- `compat/spaf/` provides a GPL-3.0 compatibility overlay for South-Bridge [`z8-single-point-subject-detection`](https://github.com/South-Bridge/z8-single-point-subject-detection) `v36-lite`; the original data/feature is GPL-3.0 and is not part of the default module profile.
- `compat/nfp/` provides an external non-fork compatibility layer for upstream [`XinmiaoZhao/NikonFirmwarePatch`](https://github.com/XinmiaoZhao/NikonFirmwarePatch) (`v0.5.2`, `GPL-3.0-only`) without vendoring any upstream files.
