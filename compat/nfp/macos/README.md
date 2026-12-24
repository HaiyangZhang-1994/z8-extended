<!-- SPDX-License-Identifier: GPL-3.0-only -->
# macOS App & NFP-Compatible Packager (`compat/nfp/macos/`)

**English** | [简体中文](README.zh-CN.md)

This directory provides a **100% original, GPL-3.0-only** native macOS SwiftUI packager (`Z8 Extended Packager.app`) and a non-fork runtime bridge (`nfp_app_bridge.py`) for composing `z8-extended` firmware packages — optionally alongside an external, unmodified local checkout or macOS App build of upstream [XinmiaoZhao/NikonFirmwarePatch](https://github.com/XinmiaoZhao/NikonFirmwarePatch) (`v0.5.2`).

> **Non-Fork Licensing Boundary:** Zero upstream `NikonFirmwarePatch` source files, prebuilt units, catalogs, or macOS app sources are copied or vendored into `z8-extended`. All files in `compat/nfp/` and `compat/nfp/macos/` are authored independently under `GPL-3.0-only` (with attribution requirements documented in `NOTICE.md`); upstream `NikonFirmwarePatch` remains external under its own `GPL-3.0-only` license.

---

## 1. Native macOS Toolchain Setup (Zero Linux VM Needed)

`z8-extended` compiles bare-metal AArch64 EL1 C and assembly payloads using `clang` (version 21), `ld.lld`, `llvm-nm`, `llvm-objcopy`, `llvm-objdump`, and `llvm-readelf`. On Apple Silicon and Intel Macs, install Homebrew LLVM natively so no Linux VM is required:

```bash
# Install native LLVM 21 + lld (clang, ld.lld, llvm-nm, llvm-objcopy, llvm-objdump, llvm-readelf)
brew install llvm@21

# Alternatively, if Xcode 26 (Apple clang 21.0.0) is already installed, Homebrew's latest `llvm`
# formula supplies ld.lld and all llvm-* binutils while packager.py auto-detects Clang 21:
# brew install llvm

# Install Python build dependencies (keystone-engine, capstone, Pillow)
pip3 install -r requirements.txt
```

Verify local toolchain readiness at any time (even before installing LLVM):

```bash
python3 -B compat/nfp/packager.py --probe-toolchain
```

- **Dry-run planning (`--dry-run`)**, stock validation (`--check-stock`), unified catalog inspection (`--list` / `--catalog-json`), and package verification (`--verify`) use the Python standard library only and run on macOS without LLVM installed.
- If you prefer building inside a Linux container on macOS, `packager.py --probe-toolchain` and `nfp_app_bridge.py --probe-toolchain` also auto-detect `docker`, `orb` (OrbStack), `limactl` (Lima), `podman`, and `wsl.exe`.

---

## 2. Build & Launch `Z8 Extended Packager.app`

Requires **macOS 14 or newer** and Swift 5.10+ (Xcode or Command Line Tools). The build script compiles inside a temporary scratch folder so no `.build/` artifacts are ever left inside the repository:

```bash
bash compat/nfp/macos/build_macos_app.sh
open "out/macos/Z8 Extended Packager.app"
```

To output the `.app` bundle to a custom directory (for example `/tmp/z8ext-app`):

```bash
bash compat/nfp/macos/build_macos_app.sh --out /tmp/z8ext-app
```

### App Features

- **Drag-and-Drop Stock Validation:** Drop or browse official Nikon Z8 C 3.11 (`Z_8_0311.bin`, 99,051,117 bytes); verified live via streaming `CryptoKit` SHA-256 (`d67413c2...`).
- **Profile & Optional Toggles (`C 4.71`, default `04.71.p3`):**
  - `Full` (`--profile full`) vs `Core (No 3D LUT · 60fps)` (`--profile core-no-lut`). Both include Core 2 HD Sub-NPU (Photo & Video People, default `On (Auto)`), VIP Face Priority (`Z8FaceVault` auto-migration, portrait registration & album fixes), C64 SHOOT-bank isolation & power-off persistence, dual LiveView HUD badges, and the full multi-line `?` Help Viewer (`Page 0x7`).
  - `Read-only USB Diagnostics (--enable usb-diag)` — **default OFF** (zero USB ROM hooks unless explicitly enabled).
  - `Stage 3 CJK Font Overlay` toggle (uncheck to pass `--skip-fontzh` for English-only camera menus; when enabled, covers all 91 multi-line `?` Help items across 4 languages with 0 missing CJK glyphs) + optional custom `.ttc`/`.ttf` picker (macOS system CJK fonts such as `STHeiti Medium.ttc` / `PingFang.ttc` are auto-detected).
- **External Upstream NFP Composition (Non-Fork):** Toggle external `NikonFirmwarePatch` integration, point to your own unmodified local clone, inspect its `resources/gui-catalog.json` live, and review the `About NFP` Setup Menu Row 0 omission notice plus the `0x40B0E000..0x40B10000` NFP Log workspace protection across the `+118.75 KiB` 9-bank layout.
- **Built-in `FWEXT/` AI Models Checklist:** Quick reference inside the app for copying optional open-weight models (`M1U480.BIN`, `FACE_C2.BIN`, `BODYNP.BIN`, `FACENP.BIN`, `FACEA1A.BIN`, `LAND5.BIN`) from [`YCX81/expeed7-models`](https://github.com/YCX81/expeed7-models).
- **Live Toolchain Status & Streaming Log:** Displays live readiness for Python 3, Clang 21, LLVM binutils, Python packages, and container fallbacks, plus one-click **Dry Run Plan**, **Build Firmware**, **Verify `.bin`**, **Cancel**, and **Reveal in Finder**.

---

## 3. Using `compat/nfp/packager.py` (NFP-Compatible CLI)

`compat/nfp/packager.py` provides an upstream NFP-familiar CLI backed by `build.py` and `core/package/z8_package.py`, dynamically reading `compat/nfp/manifest.json`:

```bash
# List z8-extended profiles & optional modules (plus external upstream NFP catalog when --with-nfp is given)
python3 -B compat/nfp/packager.py --list
python3 -B compat/nfp/packager.py --catalog-json --with-nfp /path/to/NikonFirmwarePatch

# Validate official Nikon Z8 C 3.11 Z_8_0311.bin
python3 -B compat/nfp/packager.py --check-stock /path/to/Z_8_0311.bin

# Dry-run build plan (validates ROM banks, paths, stock, NFP catalog & toolchain without requiring ld.lld)
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output /tmp/Z_8_0471.bin \
  --profile core-no-lut \
  --enable usb-diag \
  --version 04.71 --tag p3 \
  --dry-run

# Compose z8-extended + external unmodified upstream NikonFirmwarePatch v0.5.2
# (use --profile full --disable bird-af for 3D LUT + NFP, or --profile core-no-lut for Bird AF + NFP)
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch
python3 -B compat/nfp/packager.py --patch \
  /path/to/Z_8_0311.bin /tmp/Z_8_0471.bin \
  --profile full --disable bird-af \
  --with-nfp /tmp/NikonFirmwarePatch \
  --groups video-recording,log-colour,still-photo-tools,raw-precapture \
  --version 04.71 --tag p3

# Verify any built or stock Nikon Z8 .bin container (CRC-16, outer SHA-1, fixed modules, identity, build_id)
python3 -B compat/nfp/packager.py --verify /tmp/Z_8_0471.bin
```

> **Note on `About NFP`, NFP Log Guard & Feature Groups:** When composing with upstream `NikonFirmwarePatch`, upstream's `About NFP` Setup Menu entry is cleanly omitted so `z8-extended` keeps Setup Menu Row 0 (`Page 0x5D5`). The `+118.75 KiB` 9-bank layout keeps `.auto_hd_aux` at `0x401E1000..0x401E2000` so the `0x40B0E000..0x40B10000` NFP Log workspace stays 100% zero/protected. `compat/nfp/relocate_nfp.py` composes and audits the full 4-group relocated NFP bundle (`video-recording`, `log-colour`, `still-photo-tools`, `raw-precapture`).

---

## 4. Integrating with an External Upstream NFP macOS App (Non-Fork)

If you already built or downloaded upstream `NikonFirmwarePatch`'s `Z8 Patch Builder.app`, you can create a **bridged copy** wired to `z8-extended` without modifying upstream git or the original `.app` bundle:

```bash
# Use --profile core-no-lut (Bird AF + NFP) or --profile full --disable bird-af (3D LUT + NFP)
bash compat/nfp/macos/build_macos_app.sh \
  --attach-nfp-app "/path/to/Z8 Patch Builder.app" \
  --upstream-nfp /path/to/NikonFirmwarePatch \
  --profile core-no-lut \
  --out /tmp/z8ext-bridged-app
```

You can also run the same workflow from inside **Z8 Extended Packager.app** under **Attach Bridge to Upstream NFP Mac App (Non-Fork)**.

How the non-fork bridge works:
1. Copies the external `Z8 Patch Builder.app` into `<out>/Z8 Patch Builder + z8-extended.app` (leaving the original bundle untouched).
2. Places `nfp_app_bridge.py` and `bridge_config.json` in `Contents/Resources/z8_extended/` (outside `Contents/Resources/toolkit/`).
3. Replaces `Contents/Resources/toolkit/patch.py` and `verify.py` in the copy with thin `GPL-3.0-only` delegation shims and updates only those two file entries in `release-manifest.json` so the app's startup integrity check passes.
4. Re-signs the local copy ad-hoc (`codesign --force --deep --sign -`).
5. During builds, `nfp_app_bridge.py` translates upstream `patch.py` / `verify.py` calls into `compat/nfp/packager.py`, streams build logs to `stderr`, emits pure NFP-compatible JSON to `stdout`, and stages only the 3 expected files (`Z_8_NNNN.bin`, `manifest.json`, `SHA256SUMS.txt`) into the output folder.
