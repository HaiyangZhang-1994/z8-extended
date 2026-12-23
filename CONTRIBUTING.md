# Contributing to `z8-extended`

**English** | [简体中文](CONTRIBUTING.zh-CN.md)

Thank you for your interest in contributing to `z8-extended`! Because this repository patches a live camera firmware image with tightly packed ROM banks, shared hook chains, and hardware physical-alias constraints, please read these short guidelines before opening a PR so your work merges smoothly without unnecessary rework.

---

## 1. Coordinate Before Writing Firmware Code

Before implementing a feature that adds or changes any of the following, please open a **GitHub Issue** or **Draft PR** first so I can help verify address safety and avoid collisions with in-flight work:

- Any new or resized **ROM bank**
- Any new or shared **ROM hook address**
- Any fixed **DRAM scratch / mailbox / NVM** address
- Any native **menu page, menu row, or custom control (`f2` / `g1` / `g2`)** slot

See [docs/architecture.md](docs/architecture.md) and [modules/registry.json](modules/registry.json) for the current ROM bank map.

---

## 2. Choose the Right Integration Path

- **Native source modules (`modules/<name>/`)**
  - Use this for clean-room C/ASM features authored in source form and compiled directly by `core/pipeline/builder.py`.
  - If a module is optional, provide a zero-overhead stub (see `modules/lut-3d/stub/` and `modules/usb-diag/stub/` for examples) and register it in `modules/registry.json`.
- **External third-party compatibility adapters (`compat/<name>/`)**
  - When integrating an external firmware patch or third-party project, follow the **non-fork external dynamic relocator** pattern used by `compat/nfp/` (e.g., `--with-<name> /path/to/upstream`).
  - Do **not** commit precompiled binaries, vendored upstream dumps, or encoded binary diffs (such as zlib/base64 blobs wrapped in `.json`) into this repository.

---

## 3. Non-Negotiable Safety & Repository Rules

1. **ROM Bank Registration & Physical-Alias Gate (`ALIAS_DELTA = 0x9CF600000`)**
   - Every custom ROM bank must be declared in `modules/registry.json`, linked inside `core/pipeline/builder.py` (not injected post-build), and scanned by `scan_physical_aliases_dual()`.
   - Never place code or data in reserved/forbidden regions:
     - `.ai_ext` must remain strictly **`< 0x4097F000`** (protects NFP writable `ap_state` alias `0x0A0FF7F000`).
     - **`0x40A06000..0x40A10000`** is permanently retired and asserted zero (`movie_hook.c` writable scratch alias `0xA10006000`).
     - **`0x40B0E000..0x40B10000`** is 100% zero-guarded for the NFP Log recording workspace.
2. **No Hardcoded Cross-Module Symbols or Static Preimages**
   - Never hardcode compiled addresses of another module's functions or single-build static preimages. Chain shared hooks dynamically at build time.
   - Account for all supported build combinations: **`--profile full`**, **`--profile core-no-lut`**, and **`--with-nfp`** (including language-table relocation differences when `share_tables.py` runs).
3. **0-Byte Safe Bypass & Zero Default USB Write/HIL Hooks**
   - New runtime hooks and features must honor `FWEXT/` (and legacy `FENESTRA/`) activation and **`SAFE.FLAG`** 0-byte Safe Bypass, leaving stock camera behavior untouched when bypassed.
   - Default public builds must keep **0 USB PTP write/HIL hooks**. Read-only USB diagnostics remain opt-in under `--enable usb-diag`.
4. **License & Clean-Room Hygiene (`GPL-3.0-only`)**
   - Every source file (`.c`, `.h`, `.S`, `.py`, `.sh`, `.swift`) must begin with `SPDX-License-Identifier: GPL-3.0-only`.
   - Never commit proprietary Nikon firmware (`.bin` / `.main`), encryption keys, model weights (hosted separately in [`YCX81/expeed7-models`](https://github.com/YCX81/expeed7-models)), personal filesystem paths, or tokens.
5. **LF Line Endings & Focused Diffs**
   - All text files must use **LF (`\n`)** line endings (CRLF is rejected by `verify.py`).
   - Keep PR diffs focused on relevant files. For user-facing changes, update `README.md` / `README.zh-CN.md` or `docs/features-and-usage*.md` as appropriate.

---

## 4. Verification Before Opening a PR

### Required Offline Checks (Also Run in GitHub Actions CI)

Every PR must pass all of the following without requiring a stock firmware file:

```bash
python3 -B verify.py --audit-source
python3 -B build.py --check-paths --profile full
python3 -B build.py --check-paths --profile core-no-lut
python3 -B -m unittest discover -s tests -v
bash tests/run_host_c_tests.sh
```

Add focused unit tests (`tests/test_*.py` or Host C11 ASan/UBSan/TSan tests wired into `tests/run_host_c_tests.sh`) for new logic or bug fixes whenever practical.

### Additional Checks for Firmware / Hook Changes

If your PR modifies firmware code, ROM placement, or build pipelines, please also report your validation status transparently in the PR checklist:

- **Full package build & verification**: Build with your own stock `Z_8_0311.bin` and verify with `python3 -B verify.py --check-package <output.bin>` across `full`, `core-no-lut`, and `--with-nfp` (where applicable).
- **QEMU 11.1.1 boot & bypass check**: Verify no-card, card-present, reboot, and `SAFE.FLAG` bypass using [`YCX81/z8-qemu`](https://github.com/YCX81/z8-qemu).
- **Real Nikon Z8 coexistence testing**: Note what was tested on hardware (especially interactions with `ai-af`, `face-priority`, `live-photo`, `filmsim-hdf`, and `NFP`). If you do not have a camera setup to test a specific coexistence scenario, state it clearly in the PR—I am happy to help run hardware verification once the QEMU checks pass.
