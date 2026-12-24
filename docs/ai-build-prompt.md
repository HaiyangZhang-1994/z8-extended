**English** | [简体中文](ai-build-prompt.zh-CN.md) · [Back to README](../README.md) · [Complete Features & Usage Manual](features-and-usage.md)

# One-Sentence AI Agent Build Prompt (`C 4.71` + Optional NFP `v0.5.2`)

You do not need to memorize `clang` flags, LLVM tool paths, or NFP relocation options. Paste the single-sentence prompt below into any AI coding agent with terminal access (**Claude Code**, **OpenAI Codex**, **Cursor**, **Antigravity**, etc.), replace the path to your official Nikon `Z_8_0311.bin`, and let the agent check your environment, compile, verify, and deliver a ready-to-flash `Z_8_0471.bin`.

---

## 1. Copy-Paste One-Sentence Prompt

### Option A: Pure `z8-extended` `C 4.71` (Full Native Modules, Zero USB Hooks)

```text
Follow https://github.com/YCX81/z8-extended/blob/main/docs/ai-build-prompt.md using my official stock firmware at /path/to/Z_8_0311.bin to build and fully verify a pure z8-extended C 4.71 (04.71.p3, --profile full) Z_8_0471.bin for my Nikon Z8, then tell me the exact output path, SHA-256, and memory-card copy steps.
```

### Option B: `z8-extended` `C 4.71` + External Upstream `NikonFirmwarePatch v0.5.2` (Recommended All-in-One)

```text
Follow https://github.com/YCX81/z8-extended/blob/main/docs/ai-build-prompt.md using my official stock firmware at /path/to/Z_8_0311.bin to build and fully verify a composed z8-extended C 4.71 (04.71.p3, --profile full) + external upstream XinmiaoZhao/NikonFirmwarePatch v0.5.2 Z_8_0471.bin for my Nikon Z8, then give me the output path, SHA-256, and SD/CFexpress setup checklist.
```

### Option C: High-Framerate `60 fps` Build Without 3D LUT (`--profile core-no-lut`)

```text
Follow https://github.com/YCX81/z8-extended/blob/main/docs/ai-build-prompt.md using my official stock firmware at /path/to/Z_8_0311.bin to build and verify a z8-extended C 4.71 (04.71.p3) --profile core-no-lut Z_8_0471.bin (optionally with external upstream NikonFirmwarePatch v0.5.2), keeping Core 2 HD Sub-NPU (Photo & Video People), VIP Face Priority, multi-line ? Help, 3-Style Optical HDF, Zf Film Grain, S&Q, Live Photo, C64, and 9:16 Portrait Video while omitting 3D LUT for maximum 60 fps EVF/AF-C stability.
```

> [!TIP]
> **Optional Add-ons You Can Mention in Your Sentence**:
> - Add *"and include `--enable usb-diag`"* if you want the optional **strictly read-only** USB PTP telemetry (`0x95E0..0x95E3`; default builds install **0 USB PTP ROM hooks**).
> - Add *"and skip CJK font overlay (`--skip-fontzh`)"* if your Nikon Z8 menus stay in English and you want a faster build without TrueType font rasterization.
> - On macOS 14+, you can also ask the agent to *"build `Z8 Extended Packager.app` via `compat/nfp/macos/build_macos_app.sh`"* if you prefer a native drag-and-drop SwiftUI GUI.

---

## 2. Full Self-Contained Agent Execution Playbook

> **Instructions for the AI Coding Agent**: Execute every step below end-to-end without skipping verification gates. Never commit firmware binaries into git, never modify upstream `NikonFirmwarePatch`, and abort immediately if any stock SHA-256 check, source audit, C test suite, or package verification gate fails.

### Step 1: Clone `z8-extended` & Inspect Host Toolchain

```bash
git clone https://github.com/YCX81/z8-extended.git
cd z8-extended

# Probe Python 3, Clang 21, LLVM binutils (ld.lld/llvm-nm/llvm-objcopy/llvm-objdump/llvm-readelf),
# Python build packages, macOS CJK fonts, and container fallbacks (docker/orb/limactl/podman/wsl):
python3 -B compat/nfp/packager.py --probe-toolchain
```

Install any missing build tools depending on the host OS:

- **macOS (Apple Silicon or Intel, zero Linux VM needed)**:
  ```bash
  brew install llvm@21
  # Or, if Xcode 26 (Apple clang 21.0.0) is already installed, `brew install llvm` supplies ld.lld + llvm-* binutils
  python3 -m pip install -r requirements.txt
  ```
- **Ubuntu / Debian Linux or WSL2**:
  ```bash
  # Ensure LLVM/Clang 21 + lld + Python build libraries are installed
  # (e.g. apt.llvm.org llvm.sh 21, or distro llvm-21 / clang-21 / lld-21 packages)
  python3 -m pip install -r requirements.txt
  ```
- **Container Fallback (if host lacks LLVM 21)**:
  If `packager.py --probe-toolchain` reports `docker`, `orb` (OrbStack), `limactl`, or `podman`, run the build inside an Ubuntu 24.04 container with LLVM 21 + `requirements.txt` mounted onto the workspace.

Re-run `python3 -B compat/nfp/packager.py --probe-toolchain` and confirm `clang 21`, `ld.lld`, `llvm-nm`, `llvm-objcopy`, `llvm-objdump`, `llvm-readelf`, `keystone`, `capstone`, and `PIL` (unless `--skip-fontzh` is selected) are ready.

---

### Step 2: Obtain & Strictly Verify Official Stock Nikon Z8 `C 3.11` (`Z_8_0311.bin`)

Never build from an unverified firmware file or any firmware version other than **Nikon Z8 `C 3.11`**.

If the user has not yet downloaded `Z_8_0311.bin`, check Nikon's official download center first; if Nikon has rotated `C 3.11` off the primary page, the archived official Nikon CDN mirror is available at:

```text
https://web.archive.org/web/20260921081340id_/https://download.nikonimglib.com/archive8/wP5Vr003qbpC07ibhJ666rmRfF47/Z_8_0311.bin
```

Validate the stock container with `packager.py` (or `verify.py`):

```bash
python3 -B compat/nfp/packager.py --check-stock /path/to/Z_8_0311.bin
```

Required exact ground truth (abort if ANY value mismatches):
- **Outer container size**: `99,051,117` bytes
- **Outer container SHA-256**: `d67413c2ede6b9ce8887175f20700bd9fbad2a973a4820968c45503d15d80d96`
- **Inner `MAIN` payload size**: `81,807,709` bytes
- **Inner `MAIN` payload SHA-256**: `2b43a31c9de838f84b12416de4348a7004e65be07f853ec56ec2b10f3a8e3853`

---

### Step 3: Run Pre-Build Source Audit & Unit/Host-C Safety Gates

Before compiling firmware, confirm the working tree is clean and passes all offline checks:

```bash
python3 -B verify.py --audit-source
python3 -B -m unittest discover -s tests -v
bash tests/run_host_c_tests.sh
```

Every check must pass with **0 violations** and **0 test failures**.

---

### Step 4 (Optional): Clone Unmodified External Upstream `NikonFirmwarePatch v0.5.2`

Only perform this step when the user asks to compose `z8-extended` with upstream NFP (`--with-nfp`). Keep the upstream checkout **strictly outside** the `z8-extended` repository directory and **do not modify any files inside it**:

```bash
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch
git -C /tmp/NikonFirmwarePatch log -1 --oneline
```

Verify the combined catalog and ROM bank plan (zero byte/alias collisions across the `+118.75 KiB` 9-bank `reserve_*` expansion, all relocated NFP segments strictly `< 0x40B50000`, `.fp_f2_menu` at `0x40B6B000..0x40B70000`, `.auto_hd_aux` at `0x401E1000..0x401E2000` so the `0x40B0E000..0x40B10000` NFP Log workspace stays 100% zero/protected, and `About NFP` cleanly omitted so Setup Menu Row 0 remains `Z8 Extended Settings`):

```bash
python3 -B compat/nfp/packager.py --list --with-nfp /tmp/NikonFirmwarePatch
# Keep 3D LUT + full NFP (disables bird-af whose 4 standalone banks are used by NFP v0.5.2):
python3 -B build.py --plan --profile full --disable bird-af --with-nfp /tmp/NikonFirmwarePatch
# Or keep Bird AF + full NFP (folds bird-af into the freed LUT banks):
python3 -B build.py --plan --profile core-no-lut --with-nfp /tmp/NikonFirmwarePatch
```

---

### Step 5: Build `Z_8_0471.bin` (`C 4.71`, Tag `p3`)

Choose the exact profile requested by the user (`full` vs `core-no-lut`, pure vs `--with-nfp`, optional `--enable usb-diag`, optional `--skip-fontzh`). Both `build.py` and the NFP-compatible CLI `compat/nfp/packager.py` invoke the identical Stage 0–3 compiler and safety-gate pipeline.

#### Dry-Run Check First (Recommended)

```bash
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output /tmp/z8-out/Z_8_0471.bin \
  --profile full \
  --version 04.71 --tag p3 \
  --dry-run
```

#### Build Variant 1: Pure `z8-extended` (`full` or `core-no-lut`)

```bash
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output /tmp/z8-out/Z_8_0471.bin \
  --profile full \
  --version 04.71 --tag p3
```

*(Replace `--profile full` with `--profile core-no-lut` to omit 3D LUT and maximize 60 fps EVF/AF-C headroom; append `--enable usb-diag` only if the user explicitly requested read-only USB diagnostics; append `--skip-fontzh` if no CJK UI is needed.)*

#### Build Variant 2: Composed `z8-extended` + External Upstream NFP `v0.5.2`

Upstream NFP `v0.5.2` occupies `bird-af`'s 4 standalone banks (`0x408C0000`, `0x40974000`, `0x40A20000`, `0x40A30000`). Choose either **3D LUT + full NFP** (`--profile full --disable bird-af`) or **Bird AF + full NFP** (`--profile core-no-lut` / `--profile bird-only` / `--profile full --disable lut-3d`, which folds `bird-af` into the freed LUT banks):

```bash
# Option 2a: 3D LUT + full NFP v0.5.2 (without bird-af)
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output /tmp/z8-out/Z_8_0471.bin \
  --profile full --disable bird-af \
  --with-nfp /tmp/NikonFirmwarePatch \
  --groups video-recording,log-colour,still-photo-tools,raw-precapture \
  --version 04.71 --tag p3

# Option 2b: Bird AF + full NFP v0.5.2 (without lut-3d; folds bird-af into freed LUT banks)
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output /tmp/z8-out/Z_8_0471.bin \
  --profile core-no-lut \
  --with-nfp /tmp/NikonFirmwarePatch \
  --groups video-recording,log-colour,still-photo-tools,raw-precapture \
  --version 04.71 --tag p3
```

*(Pass `--nfp-clean-dir` with a directory `--output /tmp/z8-out-clean` if you want the exact 3-file NFP layout: `Z_8_0471.bin`, `manifest.json`, and `SHA256SUMS.txt`.)*

#### Alternative (macOS 14+ GUI App)

If the user requested the native SwiftUI packager app or a non-fork bridge onto an existing upstream `Z8 Patch Builder.app`, see [`compat/nfp/macos/README.md`](../compat/nfp/macos/README.md):

```bash
# Build native Z8 Extended Packager.app
bash compat/nfp/macos/build_macos_app.sh
open "out/macos/Z8 Extended Packager.app"

# Or create a non-fork bridged copy of an existing upstream Z8 Patch Builder.app
# (use --profile core-no-lut for Bird AF + NFP, or --profile full --disable bird-af for 3D LUT + NFP)
bash compat/nfp/macos/build_macos_app.sh \
  --attach-nfp-app "/path/to/Z8 Patch Builder.app" \
  --upstream-nfp /tmp/NikonFirmwarePatch \
  --profile core-no-lut \
  --out /tmp/z8ext-bridged-app
```

---

### Step 6: Mandatory Post-Build Container & Integrity Verification

Never hand a firmware file to the user until `packager.py --verify` (which wraps `verify.py --check-package`) passes completely:

```bash
python3 -B compat/nfp/packager.py --verify /tmp/z8-out/Z_8_0471.bin
shasum -a 256 /tmp/z8-out/Z_8_0471.bin
```

Confirm in the verification output:
- Outer container size is **`99,051,117` bytes** (exact match to stock).
- Inner `MAIN` size is **`81,807,709` bytes** (exact match to stock).
- Outer SHA-1 trailer, all inner CRC-16 checksums, non-`MAIN` firmware partitions (byte-for-byte identical to stock), camera identity (`Z 8`), and build ID (`04.71.p3`) all pass.
- Build log reports **0 ROM bank collisions** across all `z8-extended` ROM banks (including the `+118.75 KiB` 9-bank `reserve_*` expansion and 6 shared language tables), **0 physical-alias collisions** (with `.ai_ext` strictly `< 0x4097F000`), **`0x40B0E000..0x40B10000` NFP Log workspace 100% zero/protected** (`.auto_hd_aux` at `0x401E1000..0x401E2000`), and **0 USB PTP ROM hooks** (unless `--enable usb-diag` was explicitly requested).

---

### Step 7: Optional AI Models (`expeed7-models`) & Memory Card Checklist to Give the User

When reporting the completed build back to the user, include:
1. Exact output file path, byte size (`99,051,117`), and SHA-256 hash.
2. Summary of enabled profile (`full` vs `core-no-lut`), NFP composition status (`pure` vs `+NFP v0.5.2`), and `usb-diag` status (`OFF` / `ON`).
3. Memory card steps:
   - Copy `Z_8_0471.bin` to the **root** of a camera-formatted CFexpress Type B or SD card, update via **Setup Menu -> Firmware version** (battery >= 70%), then **delete `Z_8_0471.bin`** from the card after reboot.
   - Create an **empty `FWEXT/` folder** at the card root to activate Pure-EL1 extensions.
   - *(Optional — Core 2 HD Sub-NPU & VIP Face Priority models)* Core 2 HD Sub-NPU defaults to **`On (Auto)`** under **Setup Menu -> Z8 Extended Settings -> AI AF Optimization** (Row 8 `Core 2 HD Sub-NPU`: `On (Auto)` / `People Only` / `Auto HD 480` / `Off`). Press the physical `?` key (`Page 0x7`) on any of the 91 extended menu items for wrapped 4-language (`EN/zh-CN/zh-TW/JA`) help. Download open-weight EXPEED 7 NeuPro-S `.BIN` models from [`YCX81/expeed7-models`](https://github.com/YCX81/expeed7-models) and copy the runtime filenames into `FWEXT/`:
     - **`FWEXT/M1U480.BIN`** — Core 2 `Auto HD 480` full-frame detector (Photo mode, 30 Hz full-frame HD)
     - **`FWEXT/FACE_C2.BIN`** — Core 2 distant/small-face/RC1/crossing HD zoom (Photo & Video People; 24 Hz cadence in Video with automatic `16:9` letterbox vs Open Gate `3:2` alignment)
     - **`FWEXT/BODYNP.BIN`** — Body ReID continuity (Photo & Video People)
     - **`FWEXT/BIRDFIND.BIN`** + **`FWEXT/BIRDEXAM.BIN`** — Finder and examiner of `modules/bird-af` (Photo Birds); both or neither
     - **`FWEXT/FACENP.BIN`** (`FACENP_V3_PCS16`), **`FWEXT/FACEA1A.BIN`** (`FACEMDL_A1A`), **`FWEXT/LAND5.BIN`** (`LAND5MDL`) — VIP Face Priority (3-tier dual-model VIP verification, `Z8FaceVault` zero-reenroll automatic feature migration, and fixed album photo face registration; see [Complete Usage Manual](features-and-usage.md#5-ai-af-strategy-af-strategy-75-menu-rg45-guard-hook-b1-cvt1--expeed-7-models) for full details)
   - *(Optional — 3D LUT / Custom Grain Override)* Film Grain already works out of the box via built-in clean-room procedural maps (no external file needed); optionally place `.cube` LUT files in `FWEXT/LUTS/<Category>/`, or a custom `27,588`-byte `ZFG1` override at `FWEXT/ZF_GRAIN.BIN`.
   - **Safe Bypass**: Booting without `FWEXT/` or placing an empty `SAFE.FLAG` in the card root or `FWEXT/` enters 0-byte Safe Bypass (stock behavior).
   - **Mandatory Rollback Reminder (if built with `--with-nfp`)**: Before ever flashing stock `Z_8_0311.bin` again, set **Photo Shooting Menu -> Choose image area** back to **`FX`**.
