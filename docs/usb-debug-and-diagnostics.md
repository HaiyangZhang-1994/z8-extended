# USB Debugging, HIL & Black-Box Diagnostics Guide (`feat/usb-debug-diag` / `04.71.d9`)

**English** | [简体中文](usb-debug-and-diagnostics.zh-CN.md) · [Back to README](../README.md)

This document explains the two diagnostic subsystems included on the standalone **`feat/usb-debug-diag`** branch (`04.71.d9`, `bcdDevice = 0x0471`):

1. **Anti-Battery-Pull Fault/Crash Black-Box + Photo-Linked AF Trajectory & Recipe Replay (`core/diag/`)**: always-on, zero-privacy-leak diagnostic recorders writing structured TLV bundles and per-shot AF trajectory records under `FWEXT\DIAG\`.
2. **Clean-Room Pure-EL1 USB Debug & HIL Engine (`modules/usb-diag/`)**: enabled by default on this branch for read-only memory/register inspection, hands-free virtual key/shutter automation, high-speed `0x95E4` USB 3.2 card staging & firmware updates, and USB-connected playback/recording/FW-update UI unblocking — and cleanly removable via `--disable usb-diag`.

---

## 1. Quick Build Commands

Every configuration builds directly from an official Nikon Z8 `C 3.11` (`Z_8_0311.bin`) package using `build.py` (or `compat/nfp/packager.py`), with zero external scripts required:

```bash
git clone -b feat/usb-debug-diag https://github.com/YCX81/z8-extended.git && cd z8-extended

# A. Default diagnostic + USB Debug/HIL build (04.71.d9, all modules enabled)
python3 -B build.py \
  --stock /path/to/Z_8_0311.bin \
  --output-dir out/diag-full

# B. Diagnostic + USB Debug/HIL composed with external unmodified NikonFirmwarePatch v0.5.2
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch
python3 -B build.py \
  --stock /path/to/Z_8_0311.bin \
  --with-nfp /tmp/NikonFirmwarePatch \
  --output-dir out/diag-plus-nfp

# C. High-framerate 60 fps diagnostic + USB Debug/HIL without 3D LUT
python3 -B build.py \
  --stock /path/to/Z_8_0311.bin \
  --profile core-no-lut \
  --output-dir out/diag-nolut

# D. Fault black-box + Photo AF Replay ONLY, with ZERO USB/HIL ROM hooks
python3 -B build.py \
  --stock /path/to/Z_8_0311.bin \
  --disable usb-diag \
  --output-dir out/diag-no-usb
```

> [!NOTE]
> When `--disable usb-diag` is passed, the build links `modules/usb-diag/stub/usb_diag_stub.c`, leaves the entire `.hil_lab` bank (`0x40ADD000..0x40AE6000`) at 0 bytes, and installs **0** USB PTP / unblock ROM hooks while keeping both Phase 1 black-box diagnostics and Phase 2 photo-linked AF replay active.

---

## 2. Phase 1: Anti-Battery-Pull Fault/Crash Black-Box (`FWEXT\DIAG\`)

When a field tester hits an unexpected freeze, lockup, slow enrollment, model load failure, or abnormal power-off (battery pull), the firmware automatically persists compact, CRC32-verified telemetry into `<Card>:\FWEXT\DIAG\`:

| File | Purpose |
| :--- | :--- |
| `SESS_0.BIN`, `SESS_1.BIN` | Alternating boot session ledgers (`boot_seq`, `build_id`, active drive, clean-shutdown marker). Detects an unclean power-off / battery pull on the next boot and emits a `TRIG_PREV_CRASH` incident automatically. |
| `LAST_OP.BIN` | Lightweight checkpoint written before high-risk operations (model load, face enrollment start, async I/O) so an in-flight freeze leaves exact proof of which step stalled. |
| `ERR_0.BIN` .. `ERR_7.BIN` | Rotating 8-slot TLV fault bundles (24 standard whitelist TLVs, 25 on `PREV_CRASH`: `CARD`, `ECFG`, `NBOD`, `BRDC`, `MFBX`, `PCRS`, `PHRP`, `PVTR`, `AFDM`, `AFST`, ring events, and self-heal counters), each protected by IEEE CRC32. |

### Always-On `04.71.d9` Preview, Dual-Model & AF Strategy TLVs

In addition to core fault/crash black-box records, `04.71.d9` captures three dedicated always-on telemetry TLVs inside `ERR_0..7.BIN` (24 standard whitelist TLVs, or 25 when `PCRS` is attached on `PREV_CRASH`, preserving strict zero-PII guarantees):

| TLV / Event | Size | Scope |
| :--- | :---: | :--- |
| **`PVTR`** + `0x0220..0x0222` | `128 B` | Always-on preview tearing & DMA-chase jelly telemetry (`stock_scan_wrap`, mid-VSYNC flips, 25/40 ms ISP gaps, L0 copy/lag0 tear aborts, LivePhoto pool/FR torn drops) paired with `PV_SCAN_OVERLAP` (`0x0220`), `PV_L0_TEAR_DROP` (`0x0221`), and `PV_LIVE_TORN` (`0x0222`). |
| **`AFDM`** + `0x0223` | `192 B` | Dual-Model Core 1 + Core 2 coordination funnel covering `M1 Auto-HD`, `BIRD_C2`, `FACE_C2` (3-engine People pipeline), `ANI_C2` (Animal zoom/patrol), and `Route-B`, paired with `AF_DUAL_ERR` (`0x0223`) on Core 2 error, bundle mismatch, or fallback deltas. |
| **`AFST`** | `192 B` | AF strategy engines snapshot covering `SubjectPolicy v2` (`ZSP1` sticky/decoy/coast/anatomical-lock counters), `CVT1` dual-stage consumer thresholds (including Birds `AF-ON` 600/400 low-threshold frames), `B1L4` window sync, `OSB1` DET-TRK bias tracking, and `PLN1` airplane cockpit refine/hold. |

### Privacy Guarantees for Testers

I designed `ERR_0..7.BIN`, `SESS_*.BIN`, and `LAST_OP.BIN` so testers can attach `FWEXT\DIAG\` to a GitHub issue safely:

- **Zero face embeddings / feature vectors** are written to diagnostic files.
- **Zero registered person names or labels** are written to diagnostic files.
- **Zero camera photos, thumbnails, or raw pixel buffers** are embedded inside `ERR_0..7.BIN`.
- `tools/z8_diag_decode.py` runs an explicit privacy audit on every decoded incident and flags any unexpected payload.

### Exporting & Decoding `FWEXT\DIAG\`

1. Copy the `FWEXT\DIAG\` directory from the active CFexpress/SD card to your computer.
2. Run the offline decoder:

```bash
# Human-readable summary + automatic root-cause hypothesis ranking
python3 tools/z8_diag_decode.py /path/to/FWEXT/DIAG

# Export structured JSON for bug reports
python3 tools/z8_diag_decode.py /path/to/FWEXT/DIAG --json > diag_report.json
```

If you are filing a bug report, zip `FWEXT\DIAG\` (excluding `DCIM/` photos unless you want to inspect photo-linked AF replay locally) and include the shortcode printed on screen or by `z8_diag_decode.py`.

---

## 3. Phase 2: Photo-Linked AF Trajectory, Strategy Forensics & Color Recipe Replay

During normal still shooting, the Phase 2 recorder pairs each captured shutter event with a ring of pre/post-shutter AF frames (`AFT1` / `L2T1` / `AFX_B1` / `AFX_L4` / `PDAF_DEPTH` strategy trace, subject boxes, 30-bin PDAF depth, Core 2 sub-NPU state including `c2_kind = 4` `ANI_C2`, and active FilmSim/HDF/Grain/LUT recipe) and appends CRC32-checked chunks to a bounded 4 × 1 MiB rotating log:

- `<Card>:\FWEXT\DIAG\SHOTS_00.BIN` .. `SHOTS_03.BIN`
- `<Card>:\FWEXT\DIAG\SHOT_IDX.CSV`

Each 96-byte `Z8DiagTrkFrame` carries all 8 enriched `Z8DiagAfxB1.b1_ext_flags` bits in `b1_ext_flags16[15:8]`:
- `bits [3:0]`: `VIP_LOCKED`, `L5_EYE`, `BIRD_ASYM`, `C2_ACTIVE`
- `bits [7:4]`: `C2_ZOOM` (Core 2 high-res local crop zoom > 1.0×), `RESCUE_OR_HOLD` (Core 2 IPU dropout rescue or Airplane `PLN1` rigid cockpit hold), `POL_GUARD` (`ZSP1` anatomical pose lock or bilateral PDAF depth spike guard), and `CVT_ACTIVE` (`CVT1` threshold override or Birds `AF-ON` 600/400 low threshold)

### Per-Shot AF Strategy Diagnostics & Offline Single-File HTML Replay

Run `tools/z8_photo_af_replay.py` against `FWEXT\DIAG\` and (optionally) your `DCIM/` folder to pair each `DSC_XXXX` record with its JPEG or embedded `.NEF` preview and run automated per-shot + session AF strategy forensics (`af_diagnosis` & `af_strategy_summary`):

- **Pre-shutter target stability**: counts `final_gid` switches in `[-1000 ms .. 0 ms]` (`PRE_SHUTTER_GID_SWITCH`) and detects `SubjectPolicy v2` / `VIP` overrides holding against stock Nikon hijacking (`POLICY_ANTI_HIJACK_HELD`).
- **Part hierarchy & B1 refinement**: flags pre-shutter Eye/Cockpit lock dropping to Head/Body at shutter (`EYE_DROP_AT_SHUTTER`), `b1_mutated_rate`, and `l4_window_area_ratio`.
- **Tracking source & coasting mix**: `DET` / `TRK` / `PRED` / `COAST` / `MANUAL` pre-shutter breakdown and `SHUTTER_DURING_COAST` / high `det_age >= 6` warnings.
- **Dual-Model Core 1 + Core 2 contribution**: dominant `c2_kind` (`BIRD_C2`, `FACE_C2`, `M1_AUTO`, `ANI_C2`), `DUAL_NPU_ZOOM_LOCK`, peak `c2_zoom_x`, mean/anchor `c2_conf`, and `RESCUE_OR_HOLD` / `POL_GUARD` / `CVT_ACTIVE` frame counts.
- **37×25 PDAF bimodal depth conflict**: tracks foreground/background separation (`bin_gap >= 3`), Hook B1 background bleed trimming (`B1_DEPTH_DECOY_TRIMMED`), and warns on `bin_gap >= 4` at shutter without `DEPTH_SHRUNK` (`BIMODAL_BG_RISK`).

```bash
# Summary table in terminal (includes session AF strategy verdict & tag counts)
python3 tools/z8_photo_af_replay.py /path/to/FWEXT/DIAG

# Generate a 100% offline, self-contained HTML replay viewer + JSON export
python3 tools/z8_photo_af_replay.py \
  /path/to/FWEXT/DIAG \
  --photos-dir /path/to/DCIM \
  --html af_replay.html \
  --json af_replay.json
```

The generated HTML5 player has **zero external URLs**, embeds previews locally as data URLs, and surfaces both the Dual-Model badge (`ANI_C2`/`BIRD_C2`/`FACE_C2`/`M1_AUTO`, zoom, and `b1_ext_flags` pills) and the per-shot **AF Strategy Diagnosis** tags & notes directly in the inspector panel.

> [!IMPORTANT]
> **Optical & Focus Disclaimer**: AF trajectory boxes and `in_focus` / `AFT1` telemetry reflect the camera's internal AF decision state recorded in DRAM around the shutter timestamp. They are diagnostic decision traces and are **not** a guarantee of final optical sharpness at the focal plane.

---

## 4. Clean-Room Pure-EL1 USB Debug & HIL Engine (`modules/usb-diag/`)

When `usb-diag` is enabled (default on `feat/usb-debug-diag`), the firmware installs the clean-room PTP transport (`0x95E0..0x95E5`) and HIL controller in `.hil_lab` (`0x40ADD000..0x40AE6000`).

### Security & Safety Boundaries

I intentionally enforce strict boundaries in both EL1 firmware and the host CLI:

- **Zero arbitrary RAM write / AT / shell opcodes**: raw memory write requests, AT commands, and shell execution are hard-rejected at the EL1 dispatcher (`NF_PTP_UNSUPPORTED`).
- **Read-only memory & register inspection**: `0x95E0..0x95E3` and `0x95E5` bulk reads allow inspecting validated DRAM (`0x0A...`; `0x0E...` pointers automatically normalized to `0x0A...`) and ROM/RODATA (`0x40..0x50`) windows without mutating live memory.
- **Bounded virtual button/shutter holds (`<= 15.0 s`)**: every virtual key or MC-N10 S1/S2 shutter hold is clamped to `15,000 ms` by an EL1 hardware timer watchdog and immediately aborts if the physical **`MENU`** or **`PLAY`** button is pressed.
- **0-Byte Safe Bypass**: placing `SAFE.FLAG` at the card root or inside `FWEXT/` (or removing card directories) puts the HIL engine into dormant bypass, rejects HIL RPCs with `NF_PTP_CLOSED`, and reverts all USB UI unblock gates to 100% stock Nikon behavior.
- **USB UI Unblock Safety Locks**: the 9 USB-connected unblock hooks (Setup Menu FW Update, Playback + 5 subviews, and Movie Recording over USB MTP/PTP) automatically re-lock under UVC/Webcam mode, MC-N10 accessory mode, active HIL card staging, standby quiesce, or `SAFE.FLAG`.

### Host CLI Tools (`modules/usb-diag/host/`)

On macOS, stop `PTPCamera` / `ptpcamerad` before claiming the USB interface (you can use the included helper [`modules/usb-diag/host/scripts/z8_mac_usb_guard.sh`](../modules/usb-diag/host/scripts/z8_mac_usb_guard.sh)):

```bash
# macOS only: release macOS PTP daemon lock before USB probe
bash modules/usb-diag/host/scripts/z8_mac_usb_guard.sh prep

# 1. Read-only identity, runtime health, and read-only enforcement self-test
python3 modules/usb-diag/host/z8_nf_probe.py info
python3 modules/usb-diag/host/z8_nf_probe.py selftest-ro
python3 modules/usb-diag/host/z8_nf_probe.py snap --count 5 --interval 1.0 --out z8_snap.json

# 2. Live HIL telemetry & hands-free camera control
python3 modules/usb-diag/host/z8_hil_ctl.py ping
python3 modules/usb-diag/host/z8_hil_ctl.py liveview
python3 modules/usb-diag/host/z8_hil_ctl.py af-area auto    # True Auto-Area AF (0x8011)
python3 modules/usb-diag/host/z8_hil_ctl.py af-mode af-c
python3 modules/usb-diag/host/z8_hil_ctl.py subj-detect --photo birds

# 3. High-speed 0x95E4 bulk file upload to FWEXT\ (CRC32 readback verified)
python3 modules/usb-diag/host/z8_hil_ctl.py push-file \
  --src /path/to/PCNNP744.BIN \
  --name PCNNP744.BIN \
  --drive A

# 4. Hands-free USB 3.2 firmware staging & native Nikon update (checks battery + CRC-HQX)
python3 modules/usb-diag/host/z8_hil_ctl.py update-fw \
  --bin out/diag-full/Z_8_0471.bin \
  --drive A
```

---

## 5. ROM Bank Layout & Pre-Flash Verification Gates

All diagnostic and USB-debug banks are strictly disjoint and validated by `verify.py` and `build.py`:

| Bank | Address Range | Size | Owner | Notes |
| :--- | :--- | :---: | :--- | :--- |
| `.diag_d1` | `0x40B7F000..0x40B8A000` | `44 KiB` | `core` | Dedicated Phase 1/2 black-box diagnostic bank (`4 KiB` guard above NFP precapture) |
| `.diag_p2_fzh` | `0x401FF200..0x401FFF80` | `3.375 KiB` | `core` | Phase 2 photo-linked AF replay helpers (tail of `font_zh`) |
| `.diag_p2_csp` | `0x40A2F900..0x40A30000` | `1.75 KiB` | `core` | Phase 2 photo-linked AF replay helpers (tail of `cardslot_paths`) |
| `.hil_lab` | `0x40ADD000..0x40AE6000` | `36 KiB` | `module:usb-diag` | PTP + HIL controller + USB unblock hooks (`0 B` when `--disable usb-diag`) |
| `.ai_ext` | `<= 0x4097EF4F` | Hard ceiling | `module:ai-af` | Strictly `< 0x4097F000` to prevent physical-alias collision with NFP `v0.50+` |

Before flashing any build to a camera, I run the full verification matrix:

1. `python3 -B verify.py --audit-source` (0 violations, `GPL-3.0-only` SPDX compliance, disjoint ROM banks).
2. `bash tests/run_host_c_tests.sh` (Host C11 ASan+UBSan+TSan suites covering PTP, HIL, USB unblock matrix, Phase 1 black-box, Phase 2 photo replay, and RG45 concurrency).
3. `python3 -m pytest tests/` (Python unit & C-to-Python end-to-end decoder/replay/HIL CLI suites).
4. Cross-compiled ARM64 package verification (`verify.py --check-package`, per-object `0 FP / 0 sdot / 0 non-NEON SIMD`, `0` split LL/SC, `.ai_ext < 0x4097F000`) and QEMU `11.1.1` boot verification.
