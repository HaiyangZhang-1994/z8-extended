## Summary

<!-- Briefly describe what this PR changes and why. Link any related issue if applicable. -->

## Change Type

- [ ] Bug fix
- [ ] New native module / feature (`modules/`)
- [ ] External third-party compatibility adapter (`compat/`, non-fork dynamic relocator)
- [ ] Documentation / tooling / tests only

## Firmware Footprint

<!-- Required for any firmware, hook, or build-pipeline change; write N/A for docs/tests-only PRs. -->

- **ROM Banks added/modified (`modules/registry.json`)**: N/A
- **ROM Hook addresses touched**: N/A
- **Fixed DRAM / mailbox / NVM addresses touched**: N/A
- **Native menu pages / rows / custom controls touched**: N/A

## Safety & Repository Checklist

- [ ] Read [CONTRIBUTING.md](CONTRIBUTING.md)
- [ ] All new/modified ROM banks are registered in `modules/registry.json`, built inside `core/pipeline/builder.py`, and checked by `scan_physical_aliases_dual()` (no placement in `.ai_ext >= 0x4097F000`, `0x40A06000..0x40A10000`, or `0x40B0E000..0x40B10000`)
- [ ] No hardcoded cross-module symbol addresses, single-build static preimages, or bundled precompiled binary diffs
- [ ] Respects `FWEXT/` & `SAFE.FLAG` 0-byte Safe Bypass and introduces 0 default USB write/HIL hooks
- [ ] All new source files have `SPDX-License-Identifier: GPL-3.0-only`, LF line endings, and zero proprietary firmware/weights/personal paths
- [ ] Checked build-matrix compatibility across `--profile full`, `--profile core-no-lut`, and `--with-nfp` (or explained N/A below)

## Verification Status

### Offline CI Checks (Required)

- [ ] `python3 -B verify.py --audit-source`
- [ ] `python3 -B build.py --check-paths --profile full` and `--profile core-no-lut`
- [ ] `python3 -B -m unittest discover -s tests -v`
- [ ] `bash tests/run_host_c_tests.sh`

### Firmware / Runtime Checks (Check what applies; note anything still pending)

- [ ] Full `Z_8_0471.bin` build + `verify.py --check-package` (`full` / `core-no-lut` / `--with-nfp`)
- [ ] QEMU 11.1.1 verification (no-card / card-present / `SAFE.FLAG` bypass)
- [ ] Real Nikon Z8 hardware testing (note coexistence with `ai-af`, `face-priority`, `live-photo`, `filmsim-hdf`, `NFP`)

<!-- Additional notes, test logs, or items needing maintainer hardware verification: -->
