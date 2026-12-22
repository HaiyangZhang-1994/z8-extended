# USB Debugging, HIL & Black-Box Diagnostics Guide (`feat/usb-debug-diag` / `04.71.d4`)

**English** | [简体中文](usb-debug-and-diagnostics.zh-CN.md) · [Back to README](../README.md)

This document explains the two diagnostic subsystems included on the standalone **`feat/usb-debug-diag`** branch (`04.71.d4`, `bcdDevice = 0x0471`):

1. **Anti-Battery-Pull Fault/Crash Black-Box + Photo-Linked AF Trajectory & Recipe Replay (`core/diag/`)**: always-on, zero-privacy-leak diagnostic recorders writing structured TLV bundles and per-shot AF trajectory records under `FWEXT\DIAG\`.
2. **Clean-Room Pure-EL1 USB Debug & HIL Engine (`modules/usb-diag/`)**: enabled by default on this branch for read-only memory/register inspection, hands-free virtual key/shutter automation, high-speed `0x95E4` USB 3.2 card staging & firmware updates, and USB-connected playback/recording/FW-update UI unblocking — and cleanly removable via `--disable usb-diag`.

---

## 1. Quick Build Commands

Every configuration builds directly from an official Nikon Z8 `C 3.11` (`Z_8_0311.bin`) package using `build.py` (or `compat/nfp/packager.py`), with zero external scripts required:

```bash
git clone -b feat/usb-debug-diag https://github.com/YCX81/z8-extended.git && cd z8-extended

# A. Default diagnostic + USB Debug/HIL build (04.71.d4, all modules enabled)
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
| `ERR_0.BIN` .. `ERR_7.BIN` | Rotating 8-slot TLV fault bundles (`CARD`, `ECFG`, `NBOD`, `BRDC`, `MFBX`, `PCRS`, ring events, and self-heal counters), each protected by IEEE CRC32. |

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

## 3. Phase 2: Photo-Linked AF Trajectory & Color Recipe Replay

During normal still shooting, the Phase 2 recorder pairs each captured shutter event with a ring of pre/post-shutter AF frames (`AFT1` / `AFX1` strategy trace, subject boxes, PDAF depth bin, Core 2 sub-NPU state, and active FilmSim/HDF/Grain/LUT recipe) and appends CRC32-checked chunks to a bounded 4 × 1 MiB rotating log:

- `<Card>:\FWEXT\DIAG\SHOTS_00.BIN` .. `SHOTS_03.BIN`
- `<Card>:\FWEXT\DIAG\SHOT_IDX.CSV`

### Generating an Offline Single-File HTML Replay

Run `tools/z8_photo_af_replay.py` against `FWEXT\DIAG\` and (optionally) your `DCIM/` folder to pair each `DSC_XXXX` record with its JPEG or embedded `.NEF` preview:

```bash
# Summary table in terminal
python3 tools/z8_photo_af_replay.py /path/to/FWEXT/DIAG

# Generate a 100% offline, self-contained HTML replay viewer + JSON export
python3 tools/z8_photo_af_replay.py \
  /path/to/FWEXT/DIAG \
  --photos-dir /path/to/DCIM \
  --html af_replay.html \
  --json af_replay.json
```

The generated HTML file has **zero external URLs** and embeds previews locally as data URLs so you can inspect AF tracking decisions frame by frame completely offline.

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
