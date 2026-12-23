# Upstream `NikonFirmwarePatch` Compatibility Adapter (Non-Fork, `v0.5.2`)

This directory is an **external compatibility module**, **not a fork** of
[XinmiaoZhao/NikonFirmwarePatch](https://github.com/XinmiaoZhao/NikonFirmwarePatch).

`z8-extended` does **not** vendor, fork, or redistribute upstream `NikonFirmwarePatch`
source files, prebuilt units, or toolkit ZIP archives. Instead, this adapter defines:

1. **Zero-collision relocation of full 4-group upstream NFP `v0.5.2` (`b01d1a6`)**
   (`video-recording`, `log-colour`, `still-photo-tools`, `raw-precapture`, omitting
   the shadowed `About NFP` Setup Menu row so `z8-extended` keeps Setup Menu Row 0
   Page `0x5D5`) strictly below `0x40B50000` with zero byte collisions and zero
   physical-alias collisions against all `z8-extended` `C 4.71` (`04.71.p3`) banks
   (including the `+118.75 KiB` 9-bank `reserve_*` expansion and 6 shared language
   tables):
   - `R1  heif_base` (`sdr-heif` + `photo_shared`): `0x40B70000..0x40B72000` -> `0x40955000..0x40957000` (`-0x21B000`)
   - `R2  heif_retouch`: `0x40B72000..0x40B74000` -> `0x409FC000..0x409FE000` (`-0x176000`; RW-alias `0xA0FFFDF00`)
   - `R3  area_geom_pb` (`area-formula`, geom, pb, resize): `0x40B7C000..0x40B80000` -> `0x40969000..0x4096D000` (`-0x213000`)
   - `R4a area_menu`: `0x40B80000..0x40B80684` -> `0x4096D000..0x4096D684` (`-0x213000`)
   - `R4b area_sizes`: `0x40B82000..0x40B82190` -> `0x4096E000..0x4096E190` (`-0x214000`)
   - `R5  area_icons_wide`: `0x40B84000..0x40B866A0` -> `0x40B45000..0x40B48000` (`-0x03F000`)
   - `R6  area_af_tables`: `0x40B88000..0x40B8F200` -> `0x40B11000..0x40B18200` (`-0x077000`)
   - `R7a area_p2_quick`: `0x40B90000..0x40B92F20` -> `0x40AF4000..0x40AF6F20` (`-0x09C000`)
   - `R7b area_p2_variants`: `0x40B95000..0x40B97000` -> `0x40AF7000..0x40AF9000` (`-0x09E000`)
   - `R8  area_rawfx`: `0x40B98000..0x40B9A2A8` -> `0x40971000..0x409732A8` (`-0x227000`)
   - `R9  area_hlg_develop`: `0x40B9A400..0x40B9AF98` -> `0x40AF9400..0x40AF9F98` (`-0x0A1000`; RW-alias `0xA100F9F80`)
   - `R10 area_overlay`: `0x40B9B000..0x40B9BF98` -> `0x40A11000..0x40A11F98` (`-0x18A000`; RW-alias `0xA10011F80`)
   - `R11 area_marks`: `0x40B9C000..0x40B9CE20` -> `0x409D9000..0x409D9E20` (`-0x1C3000`)
   - `R12 area_retouch`: `0x40B9D000..0x40B9EE3C` -> `0x40B0B000..0x40B0CE3C` (`-0x092000`)
   - `R13 area_c120_trim`: `0x40B9F000..0x40B9FD38` -> `0x40B0D000..0x40B0DD38` (`-0x092000`; RW-alias `0xA1010D000`)
   - `R14 q3_stash_ram`: `0x40950000` (`0xA0FF50000`) -> `0x40952000` (`0xA0FF52000`) (`+0x2000`)
   - `STR tables_photo`: `0x40A88000` -> `0x40A80000` (`3264` entries/lang, ends `0x40AF2C00`, `29.0 KiB` below `.face_ux_grid`)
   - Native `.fp_f2_menu` sits at `0x40B6B000..0x40B70000` so `0x409FA000..0x409FF200` remains cleanly available for NFP `precapture` + `FAIL_PAGE` + `heif-retouch`.
   - **NFP Log Workspace Guard (`0x40B0E000..0x40B10000`)**: `.auto_hd_aux` is relocated to `0x401E1000..0x401E2000`, keeping the entire `0x40B0E000..0x40B10000` NFP Log workspace 100% zero/protected across all `04.71.p3` builds.
   - **`+118.75 KiB` 9-Bank Zero-Collision Expansion**: All 9 `reserve_*` expansion banks and 6 shared language tables (`share_tables.py`) for Core 2 HD Sub-NPU (Photo & Video People) and the full multi-line `?` Help Viewer (`Page 0x7`) avoid every relocated NFP span and RW-alias RAM page.

2. **6 coordinated hook / superset sites**:
   - `0x407138D0` (`PLAYBACK_FIT`): preserves `portrait-video` `aspect_fix` when enabled; else `v0.5.2` `evf_fit_hook`.
   - `0x40CF4620` (`MOVS Pool #6`): preserves `z8-extended` `0x001C2000` (`1280×960×1.5`) superset; never downgrades to `0x0018D800`.
   - `0x41184D8C` (`loader_copy_end`): floor `0x40B50000`, preserves higher `C64` (`0x40B8A000`) and `CJK` (`0x40C00000`) boundaries.
   - `0x404CC4C8` (`i-menu` tile 0): `sq-video` chains non-S&Q tiles into relocated NFP `area-marks` `marks_i_cell` (`0x409D92EC`) when present.
   - `0x404D3128` (`i-menu` banner): `sq-video` chains banner refresh into relocated NFP `area-marks` `marks_i_refresh` (`0x409D9448`) when present.
   - `0x40EA3638` (`live_old_writer`): `live-photo` dynamically decodes the existing `BL` target (`0x406CC134` stock, `0x409F262C` NFP `v0.5.1`, or `0x409F32AC` NFP `v0.5.2`).

## Usage

### Option 1: Build pure `z8-extended` (without NFP)

```bash
python3 build.py --stock /path/to/Z_8_0311.bin --output-dir build/pure-z8-extended
```

### Option 2: Compose `z8-extended` + external upstream NFP `v0.5.2`

Clone the official upstream repository separately (read-only input), then pass `--with-nfp`:

```bash
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch

# Build a relocated local bundle from the unmodified upstream clone (or a v0.5.2 release tarball)
python3 compat/nfp/relocate_nfp.py \
  --upstream-nfp /tmp/NikonFirmwarePatch \
  --stock /path/to/Z_8_0311.bin \
  --output /tmp/nfp-v052-relocated

# Or let build.py / compat/nfp/packager.py invoke it automatically while building z8-extended:
# (a) 3D LUT + full NFP v0.5.2 (disables bird-af whose 4 standalone banks are used by NFP v0.5.2)
python3 build.py \
  --stock /path/to/Z_8_0311.bin \
  --disable bird-af \
  --with-nfp /tmp/NikonFirmwarePatch \
  --output-dir build/z8-extended-lut-plus-nfp

# (b) Bird AF + full NFP v0.5.2 (folds bird-af into the freed lut_menu/lut_core banks)
python3 build.py \
  --stock /path/to/Z_8_0311.bin \
  --profile core-no-lut \
  --with-nfp /tmp/NikonFirmwarePatch \
  --output-dir build/z8-extended-bird-plus-nfp
```

*(Note: Upstream NFP `v0.5.2` occupies `0x408C0000`, `0x40974000`, `0x40A20000`, and `0x40A30000` with unrelocated ProRes / Anamorphic / Quality / Video-menu regions. Pure `z8-extended` builds without `--with-nfp` keep both 3D LUT and Bird AF enabled together; with `--with-nfp`, pick either `--disable bird-af` or `--disable lut-3d` / `--profile core-no-lut` / `--profile bird-only`.)*

*(Note: Upstream NFP `v0.5.2`'s own `patches/` modules require `capstone` in the Python environment when running `relocate_nfp.py`; `z8-extended`'s own auditor uses a zero-dependency pure-Python ARM64 decoder.)*

## Licensing Boundary

- The adapter scripts in `compat/nfp/` are authored independently for `z8-extended` under `GPL-3.0-only` (see [NOTICE.md](../../NOTICE.md)).
- Upstream [XinmiaoZhao/NikonFirmwarePatch](https://github.com/XinmiaoZhao/NikonFirmwarePatch)
  remains strictly separate and is governed by its own `GPL-3.0-only` license.
