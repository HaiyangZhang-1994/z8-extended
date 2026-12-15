# Architecture & ROM Bank Layout

`z8-extended` separates firmware responsibilities into three strictly disjoint layers so that every feature can evolve independently without cross-repository coupling or upstream forking:

```text
z8-extended/
├── core/               # Pure-EL1 runtime base, Layer 0 preview, display binding, CJK font, standalone .bin codec
├── modules/            # Self-contained feature modules (with optional compile-time stubbing for lut-3d & usb-diag)
└── compat/nfp/         # External non-fork compatibility adapter & packager for upstream XinmiaoZhao/NikonFirmwarePatch v0.5.2
```

## Disjoint ROM Bank Allocation (`MAIN` Base `0x40160000`)

Every module and optional external compatibility layer owns strictly non-overlapping ROM caves enforced by `core/pipeline/registry.py` and `verify.py`:

| VA Range | Size | Owner | Purpose |
| :--- | ---: | :--- | :--- |
| `0x40196000..0x4019F020` | 36.0 KiB | `core` (`pb_fix37`) | Playback/key/lifecycle runtime hooks & P0 direct-confirm bridge |
| `0x4019F020..0x4019FF40` | 3.8 KiB | `modules/live-photo` | Shutter prepare/fire/dispatch bank |
| `0x4019FF40..0x401A0000` | 192 B | `modules/portrait-video` | `crop_fix` + NFP-aware `aspect_fix` |
| `0x401A0000..0x401A3000` | 12.0 KiB | `core/display` | Minimal OpenVG/GUI display & memory lib |
| `0x401A3000..0x401B0000` | 52.0 KiB | `modules/face-priority` (`ai_core`) | VIP Face Priority worker, A0/A1 hooks, LAND5 + A1A Re-ID, Plane 3 blue box |
| `0x401B0000..0x401E2000` | 200.0 KiB | `core` + `sq-video` + `c64/slotcard` (+ optional `usb-diag`) | Native Setup Page `0x5D5`, Native S&Q Page `0x551`/`g2`/`g1`, XM6 bridge, optional RO USB PTP (`--enable usb-diag`) |
| `0x401E2000..0x401FCD00` | 107.2 KiB | `modules/live-photo` | Primary Live Photo Wave5/HEVC/HEIF/audio/PAIRQ runtime & HDA1 hooks |
| `0x401FCD00..0x401FD000` | 768 B | `modules/portrait-video` | Stage 2 Portrait playback overlay |
| `0x401FD000..0x401FD218` | 536 B | `modules/live-photo` | `liveplan` / `livefbh` / metadata hooks |
| `0x401FD218..0x401FE000` | 3.5 KiB | `modules/live-photo` | Extra Live Photo cave |
| `0x401FE264..0x401FE2A8` | 68 B | `modules/portrait-video` | `tkhd` rotation & policy gate |
| `0x401FE300..0x401FEF00` | 3.0 KiB | `core` (`cardslot`) | Dual-card A/B active slot router |
| `0x401FEF00..0x401FFF80` | 4.1 KiB | `core/font-cjk` | Stage 3 CJK font dispatch overlay |
| `0x408C6000..0x40951000` | 556.0 KiB | `core/font-cjk` | `cjk_ext_1.hif` |
| `0x40952000..0x40953000` | 4.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `Q3_STASH` (`+0x2000`, RW-alias `0xA0FF52000`) |
| `0x40955000..0x40957000` | 8.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R1 heif_base` (`sdr-heif` + `photo_shared`) |
| `0x40958000..0x40960000` | 32.0 KiB | `modules/face-priority` (`face_ux`) | Enrollment guidance HUD card, NV12 crop & backend selector (replaces retired `.enroll_ux`) |
| `0x40968000..0x40969000` | 4.0 KiB | `compat/nfp` *(optional)* | NFP `v0.5.2` `framing-fixes` |
| `0x40969000..0x4096F000` | 24.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R3/R4` `area_geom_pb` + `area_menu` + `area_sizes` |
| `0x40971000..0x40974000` | 12.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R8 area_rawfx` (strictly `< ai_ext`) |
| `0x40976000..0x4097F000` | 36.0 KiB | `modules/ai-af` (`ai_ext`) | SubjectPolicy v2, IPU snap, CVT1 resolvers (**hard ceiling `< 0x4097F000`** to avoid NFP `ap_state` alias `0x0A0FF7F000`) |
| `0x40981000..0x40990000` | 60.0 KiB | `modules/lut-3d` *(optional)* | Bank 2: Photo Menu Row 47 (`Page 0x5D6`) — freed when `--disable lut-3d` |
| `0x409B0000..0x409D8000` | 160.0 KiB | `modules/filmsim-hdf` | 3-Style HDF + Zf Film Grain + HDA1 Async + HIF10 10-bit XM6 + NEON scaler |
| `0x409D9000..0x409DA000` | 4.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R11 area_marks` (chains with `sq-video` at `0x404CC4C8`/`0x404D3128`) |
| `0x409DB000..0x409EC000` | 68.0 KiB | `core/layer0` + `modules/lut-3d` *(optional)* | Bank 1: Layer 0 WYSIWYG + FaceNP NEON stem + 3D LUT core (minimal stub when `--disable lut-3d`) |
| `0x409FC000..0x409FE000` | 8.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R2 heif_retouch` (RW-alias `0xA0FFFDF00`; below NFP `precapture` `FAIL_PAGE` `0x409FE000`) |
| `0x40A06000..0x40A10000` | 40.0 KiB | *(RETIRED & ZEROED)* | Legacy `.enroll_ux` permanently zeroed to eliminate NFP ProRes scratch alias |
| `0x40A11000..0x40A12000` | 4.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R10 area_overlay` (RW-alias `0xA10011F80`) |
| `0x40A14000..0x40A20000` | 48.0 KiB | `modules/face-priority` (`face_vault`) | Voice/chime prompts, Sample Vault, RG45 async loader helpers, M1_Unified_384 ARM64 harness |
| `0x40A24000..0x40A30000` | 48.0 KiB | `modules/ai-af` (`af_aux`) | Route B NeuPro-S hot-loader, All-in-One probe, geometry & auxiliary AF helpers (zero lab/HIL code) |
| `0x40A32000..0x40A40000` | 56.0 KiB | `modules/ai-af` (`af_r113`) | Hook B1 AF-ROI optimizer, `37×25` PDAF depth shrink, async loader, CVT1 runtime |
| `0x40A42000..0x40A50000` | 56.0 KiB | `modules/ai-af` (`birdnp_v2`) | BirdNP v2 runtime, XM6 Core 2 probe & album auto-ROI high-res crop helpers |
| `0x40AF4000..0x40AFA000` | 24.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R7/R9` `area_p2_quick`, `area_p2_variants`, `area_hlg_develop` (RW-alias `0xA100F9F80`) |
| `0x40AFA000..0x40B00000` | 24.0 KiB | `modules/face-priority` (`face_ux_grid`) | `600×380` Sample Inspector Wall & blue-box direct-confirm helpers |
| `0x40B01000..0x40B08000` | 28.0 KiB | `modules/face-priority` (`face_reid_p0`) | P0 Re-ID state machine & face geometry v2 |
| `0x40B0B000..0x40B0E000` | 12.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R12/R13` `area_retouch`, `area_c120`, trim state (RW-alias `0xA1010D000`) |
| `0x40B11000..0x40B19000` | 32.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R6 area_af_tables` |
| `0x40B1B000..0x40B20000` | 20.0 KiB | `modules/face-priority` (`face_ux_font`) | 20 px enrollment & grid glyph tables |
| `0x40B45000..0x40B48000` | 12.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R5 area_icons_wide` |
| `0x40B49000..0x40B50000` | 28.0 KiB | `modules/face-priority` (`face_ux_p0`) | Full-screen 2×4 Avatar Grid, strict single-face gate, enrollment planner & UX bridge |
| `0x40B50000..0x40B5F000` | 60.0 KiB | `modules/c64-slots` (`c64_moved`) | Moved C64 slot tables & hooks (lower segment) |
| `0x40B5F000..0x40B62000` | 12.0 KiB | `modules/face-priority` (`r463_ext`) | Spatial blue-box, multi-person conflict rejection & C 4.63..4.71 extensions |
| `0x40B62000..0x40B6B000` | 36.0 KiB | `modules/c64-slots` (`c64_moved_hi`) | Moved C64 slot tables & hooks (upper segment) |
| `0x40B6B000..0x40B70000` | 20.0 KiB | `modules/face-priority` (`fp_f2_menu`) | Native Photo `f2` Custom Controls (Page `0x1D1` Grid + Page `0x221` Picker Row 119; relocated out of NFP `precapture` cave) |
| `0x40B8A000..0x40C00000` | 472.0 KiB | `core/font-cjk` | `cjk_ext_2.hif` |

## Dual-Mode ROM Physical-Alias Collision Gate (`ALIAS_DELTA = 0x9CF600000`)

On Nikon Z8 `C 3.11`, ROM addresses above `0x40200000` have a writable physical alias at `VA + 0x9CF600000` (and mirrored `0x0E...` alias). Before packaging, `core/pipeline/builder.py` runs `scan_physical_aliases_dual()` to scan both 64-bit literals and ARM64 `MOVZ+MOVK` register materializations across the entire image against all 4 KiB pages of every active custom bank above `0x40200000` and aborts on any hit. In particular, `.ai_ext` is hard-capped strictly `< 0x4097F000` (protecting NFP's writable `ap_state` page at `0x4097F000` / `0x0A0FF7F000`), legacy `.enroll_ux` (`0x40A06000..0x40A10000`) is permanently retired and asserted zero, and `.fp_f2_menu` sits cleanly at `0x40B6B000..0x40B70000` away from NFP `v0.5.2`'s `precapture` + `FAIL_PAGE` + `heif-retouch` range (`0x409FA000..0x409FF200`).

## Why `lut-3d` Is Cleanly Toggleable Without Breaking HDF/Grain

`core/layer0/` owns the shared Display Layer 0 WYSIWYG hook engine, flight recorder, SMP worker pool, and NEON sentinel, while `modules/lut-3d/` owns `.cube` parsing, 3D LUT baking/grading, and Photo Shooting Menu Row 47.

When built with `--profile core-no-lut` or `--disable lut-3d`:
1. `modules/lut-3d/stub/lut_stub.c` replaces `lut_core` + `lut_menu` with scalar no-op stubs.
2. The 2 Photo Shooting Menu Row 47 RAM-init patches are omitted.
3. `core/layer0/` continues driving 3-Style Optical HDF and Dynamic Zf Grain WYSIWYG preview at full speed.
4. Verified continuously under Host C11 ASan+UBSan via `tests/test_lut_stub_host.c`.
