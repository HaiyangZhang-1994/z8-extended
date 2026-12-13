# Upstream `NikonFirmwarePatch` Compatibility Adapter (Non-Fork)

This directory is an **external compatibility module**, **not a fork** of
[XinmiaoZhao/NikonFirmwarePatch](https://github.com/XinmiaoZhao/NikonFirmwarePatch).

`z8-extended` does **not** vendor, fork, or redistribute upstream `NikonFirmwarePatch`
source files, prebuilt units, or toolkit ZIP archives. Instead, this adapter defines:

1. **4 safe address relocations** (`manifest.json`) so upstream NFP `v0.5.1`
   (`video-recording`, `log-colour`, `still-photo-tools`, `raw-precapture`) sits
   strictly below `0x40B50000` with zero byte collisions against `z8-extended`
   banks (`pb_fix37`, `ai_core`, `ext_menu`, `live-photo`, `ai_ext` strictly `< 0x4097F000`,
   `filmsim-hdf`, `lut-3d`, `enroll_ux`, `face_vault`, `hil_ctrl`, `af_r113`,
   `birdnp_v2`, `c64-slots`, `r463_ext`, `portrait-video`, `font-cjk`):
   - Region A (`sdr-heif` + `photo_shared`): `0x40B70000..0x40B72000` -> `0x40AF8000..0x40AFA000` (`-0x78000`)
   - Region B (`photo-areas` Part 1): `0x40B7C000..0x40B85000` -> `0x40B12000..0x40B1B000` (`-0x6A000`)
   - Region C (`photo-areas` Part 2): `0x40B90000..0x40B97000` -> `0x40AF0000..0x40AF7000` (`-0xA0000`)
   - Region D (`Q3_STASH` RW-alias): `0x40950000` (`0xA0FF50000`) -> `0x40952000` (`0xA0FF52000`) (`+0x2000`)
2. **3 commutative / superset hook coordination points**:
   - `0x407138D0` (`PLAYBACK_FIT`): preserves `portrait-video` `aspect_fix` when enabled.
   - `0x40CF4620` (`MOVS Pool #6`): preserves `z8-extended` `0x001C2000` (`1280×960×1.5`) superset; never downgrades to `0x0018D800`.
   - `0x41184D8C` (`loader_copy_end`): floor `0x40B50000`, preserves higher `C64` (`0x40B8A000`) and `CJK` (`0x40C00000`) boundaries.

## Usage

### Option 1: Build pure `z8-extended` (without NFP)

```bash
python3 build.py --stock /path/to/Z_8_0311.bin --output-dir build/pure-z8-extended
```

### Option 2: Compose `z8-extended` + external upstream NFP `v0.5.1`

Clone the official upstream repository separately (read-only input), then pass `--with-nfp`:

```bash
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch

# Build a relocated local bundle from the unmodified upstream clone
python3 compat/nfp/relocate_nfp.py \
  --upstream-nfp /tmp/NikonFirmwarePatch \
  --stock /path/to/Z_8_0311.bin \
  --output /tmp/nfp-v051-relocated

# Or let build.py invoke it automatically while building z8-extended
python3 build.py \
  --stock /path/to/Z_8_0311.bin \
  --with-nfp /tmp/NikonFirmwarePatch \
  --output-dir build/z8-extended-plus-nfp
```

## Licensing Boundary

- The adapter scripts in `compat/nfp/` are authored for `z8-extended`.
- Upstream [XinmiaoZhao/NikonFirmwarePatch](https://github.com/XinmiaoZhao/NikonFirmwarePatch)
  remains strictly separate and is governed by its own `GPL-3.0-only` license.
