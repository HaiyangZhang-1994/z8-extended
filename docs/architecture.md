# Architecture & ROM Bank Layout

`z8-extended` separates firmware responsibilities into three strictly disjoint layers so that every feature can evolve independently without cross-repository coupling or upstream forking:

```text
z8-extended/
├── core/               # Pure-EL1 runtime base, Layer 0 preview, display binding, CJK font, standalone .bin codec
├── modules/            # Self-contained feature modules (with optional compile-time stubbing for lut-3d)
└── compat/nfp/         # External non-fork compatibility adapter for upstream XinmiaoZhao/NikonFirmwarePatch
```

## Disjoint ROM Bank Allocation (`MAIN` Base `0x40160000`)

Every module and optional external compatibility layer owns strictly non-overlapping ROM caves enforced by `core/pipeline/registry.py` and `verify.py`:

| VA Range | Size | Owner | Purpose |
| :--- | ---: | :--- | :--- |
| `0x40196000..0x4019F020` | 36.0 KiB | `core` (`pb_fix37`) | Playback/key/lifecycle runtime hooks & Core 2 timing hooks |
| `0x4019F020..0x4019FF40` | 3.8 KiB | `modules/live-photo` | Shutter prepare/fire/dispatch bank |
| `0x4019FF40..0x401A0000` | 192 B | `modules/portrait-video` | `crop_fix` + NFP-aware `aspect_fix` |
| `0x401A0000..0x401A3000` | 12.0 KiB | `core/display` | Minimal OpenVG/GUI display & memory lib |
| `0x401A3000..0x401B0000` | 52.0 KiB | `modules/face-priority` (`ai_core`) | VIP Face Priority worker, A0/A1 hooks, LAND5 + A1A Re-ID, Plane 3 blue box |
| `0x401B0000..0x401E2000` | 200.0 KiB | `core` + `sq-video` + `usb-diag` + `c64/slotcard` | Native Setup Page `0x5D5` (incl. 7+5 AF menu), Native S&Q Page `0x551`/`g2`/`g1`, XM6 bridge, RO USB PTP |
| `0x401E2000..0x401FCD00` | 107.2 KiB | `modules/live-photo` | Primary Live Photo Wave5/HEVC/HEIF/audio/PAIRQ runtime |
| `0x401FCD00..0x401FD000` | 768 B | `modules/portrait-video` | Stage 2 Portrait playback overlay |
| `0x401FD000..0x401FD218` | 536 B | `modules/live-photo` | `liveplan` / `livefbh` / metadata hooks |
| `0x401FD218..0x401FE000` | 3.5 KiB | `modules/live-photo` | Extra Live Photo cave |
| `0x401FE264..0x401FE2A8` | 68 B | `modules/portrait-video` | `tkhd` rotation & policy gate |
| `0x401FE300..0x401FEF00` | 3.0 KiB | `core` (`cardslot`) | Dual-card A/B active slot router |
| `0x401FEF00..0x401FFF80` | 4.1 KiB | `core/font-cjk` | Stage 3 CJK font dispatch overlay |
| `0x408C6000..0x40951000` | 556.0 KiB | `core/font-cjk` | `cjk_ext_1.hif` |
| `0x40952000..0x40953000` | 4.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `Q3_STASH` (`+0x2000` from `0x40950000`) |
| `0x40968000..0x4096F000` | 28.0 KiB | `compat/nfp` *(optional)* | NFP v0.5.1 `framing-fixes` |
| `0x40976000..0x4097F000` | 36.0 KiB | `modules/ai-af` (`ai_ext`) | SubjectPolicy v2, IPU snap, CVT1 resolvers (**hard ceiling `< 0x4097F000`** to avoid NFP `ap_state` alias `0x0A0FF7F000`) |
| `0x40981000..0x40990000` | 60.0 KiB | `modules/lut-3d` *(optional)* | Bank 2: Photo Menu Row 47 (`Page 0x5D6`) — freed when `--disable lut-3d` |
| `0x409B0000..0x409D8000` | 160.0 KiB | `modules/filmsim-hdf` | 3-Style HDF + Zf Film Grain + NEON scaler |
| `0x409DB000..0x409EC000` | 68.0 KiB | `core/layer0` + `modules/lut-3d` *(optional)* | Bank 1: Layer 0 WYSIWYG + FaceNP NEON stem + 3D LUT core (minimal stub when `--disable lut-3d`) |
| `0x40A06000..0x40A10000` | 40.0 KiB | `modules/face-priority` (`enroll_ux`) | Enrollment guidance HUD card (`384×96`) & 20 px glyph table |
| `0x40A14000..0x40A20000` | 48.0 KiB | `modules/face-priority` (`face_vault`) | Voice/chime prompts, Sample Vault, `600×380` Inspector Wall, M1_Unified_384 ARM64 harness |
| `0x40A24000..0x40A30000` | 48.0 KiB | `modules/ai-af` (`hil_ctrl`) | Route B NeuPro-S hot-loader, All-in-One probe, opt-in HIL control responder |
| `0x40A32000..0x40A40000` | 56.0 KiB | `modules/ai-af` (`af_r113`) | Hook B1 AF-ROI optimizer, `37×25` PDAF depth shrink, async loader, CVT1 runtime |
| `0x40A42000..0x40A50000` | 56.0 KiB | `modules/ai-af` (`birdnp_v2`) | BirdNP v2 runtime & album auto-ROI high-res crop helpers |
| `0x40AF0000..0x40AF7000` | 28.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `photo-areas` Part 2 (`-0xA0000`) |
| `0x40AF8000..0x40AFA000` | 8.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `sdr-heif` + `photo_shared` (`-0x78000`) |
| `0x40B12000..0x40B1B000` | 36.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `photo-areas` Part 1 (`-0x6A000`) |
| `0x40B50000..0x40B5F000` | 60.0 KiB | `modules/c64-slots` (`c64_moved`) | Moved C64 slot tables & hooks (lower segment) |
| `0x40B5F000..0x40B62000` | 12.0 KiB | `modules/face-priority` (`r463_ext`) | Spatial blue-box, multi-person conflict rejection & C 4.63/4.64 extensions |
| `0x40B62000..0x40B66000` | 16.0 KiB | `modules/c64-slots` (`c64_moved_hi`) | Moved C64 slot tables & hooks (upper segment) |
| `0x40B8A000..0x40C00000` | 472.0 KiB | `core/font-cjk` | `cjk_ext_2.hif` |

## ROM Physical-Alias Collision Gate (`ALIAS_DELTA = 0x9CF600000`)

On Nikon Z8 `C 3.11`, ROM addresses above `0x40200000` have a writable physical alias at `VA + 0x9CF600000`. Before packaging, `core/pipeline/builder.py` scans every 64-bit literal in `stage0.main` against all 4 KiB pages of every custom bank above `0x40200000` and aborts on any hit. In particular, `.ai_ext` is hard-capped at `0x4097F000` (verified in `tests/test_modules.py`) so it never touches NFP's writable `ap_state` page at `0x4097F000` (`0x0A0FF7F000`).

## Why `lut-3d` Is Cleanly Toggleable Without Breaking HDF/Grain

`core/layer0/` owns the shared Display Layer 0 WYSIWYG hook engine, flight recorder, SMP worker pool, and NEON sentinel, while `modules/lut-3d/` owns `.cube` parsing, 3D LUT baking/grading, and Photo Shooting Menu Row 47.

When built with `--profile core-no-lut` or `--disable lut-3d`:
1. `modules/lut-3d/stub/lut_stub.c` replaces `lut_core` + `lut_menu` with scalar no-op stubs.
2. The 2 Photo Shooting Menu Row 47 RAM-init patches are omitted.
3. `core/layer0/` continues driving 3-Style Optical HDF and Dynamic Zf Grain WYSIWYG preview at full speed.
4. Verified continuously under Host C11 ASan+UBSan via `tests/test_lut_stub_host.c`.
