# Architecture & ROM Bank Layout

`z8-extended` separates firmware responsibilities into three strictly disjoint layers so that every feature can evolve independently without cross-repository coupling or upstream forking:

```text
z8-extended/
├── core/               # Pure-EL1 runtime base, Layer 0 preview, display binding, CJK font, standalone .bin codec
├── modules/            # Self-contained feature modules (with optional compile-time stubbing for lut-3d, bird-af & usb-diag)
└── compat/nfp/         # External non-fork compatibility adapter & packager for upstream XinmiaoZhao/NikonFirmwarePatch v0.5.2
```

## Disjoint ROM Bank Allocation (`MAIN` Base `0x40160000`, `C 4.71` / `04.71.p3`)

Every module and optional external compatibility layer owns strictly non-overlapping ROM caves enforced by `core/pipeline/registry.py`, `core/pipeline/builder.py`, and `verify.py`.

In `C 4.71` (`04.71.p3`), **`+118.75 KiB`** of additional zero-collision ROM capacity is unlocked across **9 `reserve_*` banks** while strictly guarding the NFP Log recording workspace:

- **CJK Font Tail Trim (`reserve_font_a/b`, 44.0 KiB)**: Reclaims unused trailing padding from `cjk_ext_1` (`0x4094B000..0x40951000`, `24.0 KiB`) and `cjk_ext_2` (`0x40BFB000..0x40C00000`, `20.0 KiB`).
- **6 Duplicate Language Table Sharing (`share_tables.py` → `reserve_lang_a/b/c`)**: Deduplicates 6 byte-identical stock language tables (`DUP = 25, 28, 29, 30, 31, 35`) by redirecting their table/data descriptors to language `0` after verifying exact content parity across both stock and NFP builds, reclaiming `reserve_lang_a` (`0x40ACFB00..0x40AD2E00`, `12.75 KiB`), `reserve_lang_b` (`0x40AD9400..0x40ADD000`, `15.0 KiB` inside the `0x40AD9400..0x40AE6000` shared span), and `reserve_lang_c` (`0x40AEF900..0x40AF2C00`, `12.75 KiB`).
- **C64 Slot Padding Reclamation (`reserve_slot_a/b/c/d`, 24.0 KiB)**: Reclaims unused inter-table padding within `0x40B50000..0x40B6B000` into four 4 KiB-aligned caves (`reserve_slot_a` `12.0 KiB`, `reserve_slot_b/c/d` `4.0 KiB` each) while keeping all C64 slot segments strictly contiguous to their live tables.
- **NFP Log Recording Workspace Zero-Guard (`0x40B0E000..0x40B10000`)**: `.auto_hd_aux` is relocated out of `0x40B0F000..0x40B10000` into **`0x401E1000..0x401E2000`** (shrinking `.ext_menu` to `0x401B0000..0x401E1000`), leaving `0x40B0E000..0x40B10000` **100% zero-guarded** and verified zero before and after linking for NFP's Log recording workspace.

| VA Range | Size | Owner | Purpose |
| :--- | ---: | :--- | :--- |
| `0x4018E000..0x40195000` | 28.0 KiB | `modules/ai-af` (`core2_hd`) (+ optional `bird-af`) | Core 2 Slot 36 HD Sub-NPU dispatcher & XM6 probe helpers; worker, hooks and AF packet of `bird-af` |
| `0x40196000..0x4019F020` | 36.0 KiB | `core` (`pb_fix37`) | Playback/key/lifecycle runtime hooks & P0 direct-confirm bridge |
| `0x4019F020..0x4019FF40` | 3.8 KiB | `modules/live-photo` | Shutter prepare/fire/dispatch bank |
| `0x4019FF40..0x401A0000` | 192 B | `modules/portrait-video` | `crop_fix` + NFP-aware `aspect_fix` |
| `0x401A0000..0x401A3000` | 12.0 KiB | `core/display` | Minimal OpenVG/GUI display & memory lib |
| `0x401A3000..0x401B0000` | 52.0 KiB | `modules/face-priority` (`ai_core`) | VIP Face Priority worker, A0/A1 hooks, LAND5 + A1A Re-ID, Plane 3 blue box |
| `0x401B0000..0x401E1000` | 196.0 KiB | `core` + `sq-video` + `c64/slotcard` (+ optional `usb-diag`) | Native Setup Page `0x5D5`, Native S&Q Page `0x551`/`g2`/`g1`, XM6 bridge, optional RO USB PTP (`--enable usb-diag`) |
| `0x401E1000..0x401E2000` | 4.0 KiB | `modules/ai-af` (`auto_hd_aux`) | Relocated Auto HD 480 auxiliary helpers (moved out of `0x40B0F000..0x40B10000` to keep NFP Log workspace zero) |
| `0x401E2000..0x401FCD00` | 107.2 KiB | `modules/live-photo` | Primary Live Photo Wave5/HEVC/HEIF/audio/PAIRQ runtime & HDA1 hooks |
| `0x401FCD00..0x401FD000` | 768 B | `modules/portrait-video` | Stage 2 Portrait playback overlay |
| `0x401FD000..0x401FD218` | 536 B | `modules/live-photo` | `liveplan` / `livefbh` / metadata hooks |
| `0x401FD218..0x401FE000` | 3.5 KiB | `modules/live-photo` | Extra Live Photo cave |
| `0x401FE264..0x401FE2A8` | 68 B | `modules/portrait-video` | `tkhd` rotation & policy gate |
| `0x401FE300..0x401FEF00` | 3.0 KiB | `core` (`cardslot`) | Dual-card A/B active slot router |
| `0x401FEF00..0x401FFF80` | 4.1 KiB | `core/font-cjk` | Stage 3 CJK font dispatch overlay |
| `0x408C6000..0x4094B000` | 532.0 KiB | `core/font-cjk` | `cjk_ext_1.hif` (trimmed 24.0 KiB tail padding) |
| `0x4094B000..0x40951000` | 24.0 KiB | `core` (`reserve_font_a`) | `Z8FaceVault` auto-migration, dual-gated gallery upsert, P0 enrollment planner |
| `0x40952000..0x40953000` | 4.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `Q3_STASH` (`+0x2000`, RW-alias `0xA0FF52000`) |
| `0x40955000..0x40957000` | 8.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R1 heif_base` (`sdr-heif` + `photo_shared`) |
| `0x40958000..0x40960000` | 32.0 KiB | `modules/face-priority` (`face_ux`) | Enrollment guidance HUD card, NV12 crop & backend selector (replaces retired `.enroll_ux`) |
| `0x40965000..0x40966000` | 4.0 KiB | `modules/ai-af` (`core2_hd_aux`) | Core 2 HD stream/bootstrap & Face C2 zoom helpers |
| `0x40968000..0x40969000` | 4.0 KiB | `compat/nfp` *(optional)* | NFP `v0.5.2` `framing-fixes` |
| `0x40969000..0x4096F000` | 24.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R3/R4` `area_geom_pb` + `area_menu` + `area_sizes` |
| `0x40971000..0x40974000` | 12.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R8 area_rawfx` (strictly `< ai_ext`) |
| `0x40976000..0x4097F000` | 36.0 KiB | `modules/ai-af` (`ai_ext`) | SubjectPolicy v2, IPU snap, CVT1 resolvers, BODYNP NEON kernels (**hard ceiling `< 0x4097F000`** to avoid NFP `ap_state` alias `0x0A0FF7F000`) |
| `0x40981000..0x40990000` | 60.0 KiB | `modules/lut-3d` *(optional)* | Bank 2: Photo Menu Row 47 (`Page 0x5D6`) — freed when `--disable lut-3d` |
| `0x40990000..0x4099C000` | 48.0 KiB | `modules/bird-af` *(optional)* | Rules, motion of the picture and focus for birds — free when `--disable bird-af` |
| `0x4099C000..0x409B0000` | 80.0 KiB | `modules/bird-af` *(optional)* | Memory of `bird-af`: zero in the image, asserted after linking |
| `0x409B0000..0x409D8000` | 160.0 KiB | `modules/filmsim-hdf` | 3-Style HDF + Zf Film Grain + HDA1 Async + HIF10 10-bit XM6 + NEON scaler |
| `0x409D9000..0x409DA000` | 4.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R11 area_marks` (chains with `sq-video` at `0x404CC4C8`/`0x404D3128`) |
| `0x409DB000..0x409EC000` | 68.0 KiB | `core/layer0` + `modules/lut-3d` *(optional)* | Bank 1: Layer 0 WYSIWYG + FaceNP NEON stem + 3D LUT core (minimal stub when `--disable lut-3d`) |
| `0x409FC000..0x409FE000` | 8.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R2 heif_retouch` (RW-alias `0xA0FFFDF00`; below NFP `precapture` `FAIL_PAGE` `0x409FE000`) |
| `0x40A06000..0x40A10000` | 40.0 KiB | *(RETIRED & ZEROED)* | Legacy `.enroll_ux` permanently zeroed to eliminate NFP ProRes scratch alias |
| `0x40A11000..0x40A12000` | 4.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R10 area_overlay` (RW-alias `0xA10011F80`) |
| `0x40A14000..0x40A20000` | 48.0 KiB | `modules/face-priority` (`face_vault`) | Voice/chime prompts, Sample Vault, RG45 async loader helpers, Core 2 ARM64 harness |
| `0x40A24000..0x40A2F000` | 44.0 KiB | `modules/ai-af` (`af_aux`) | Route B NeuPro-S hot-loader, All-in-One probe, geometry & auxiliary AF helpers (zero lab/HIL code) |
| `0x40A2F000..0x40A30000` | 4.0 KiB | `core` (`cardslot_paths`) | Dual-card `FWEXT/` & legacy `FENESTRA/` path table |
| `0x40A32000..0x40A40000` | 56.0 KiB | `modules/ai-af` (`af_r113`) | Hook B1 AF-ROI optimizer, `37×25` PDAF depth shrink, async loader, CVT1 runtime |
| `0x40A42000..0x40A50000` | 56.0 KiB | `modules/ai-af` (`birdnp_v2`) (+ optional `bird-af`) | XM6 Core 2 probe & album auto-ROI high-res crop helpers; work on pixels of `bird-af` |
| `0x40A78000..0x40A80000` | 32.0 KiB | `modules/ai-af` (`menu_aux`) | Multi-line `?` help index (`Page 0x7`), zh-TW/JA help strings & menu renderers (capped `< 0x40A7F800` clear of playback icons) |
| `0x40ACFB00..0x40AD2E00` | 12.75 KiB | `core` (`reserve_lang_a`) | P0 Re-ID FSM, body tier classifier & zh-CN `?` help strings (reclaimed via `share_tables.py`) |
| `0x40AD9400..0x40ADD000` | 15.0 KiB | `core` (`reserve_lang_b`) | Auto HD 480 controller helpers (inside `0x40AD9400..0x40AE6000` shared table span) |
| `0x40ADD000..0x40AE0000` | 12.0 KiB | `compat/spaf` *(optional)* | Relocated single-point AF v36-lite core/arena + safe-bypass gates (registered in `modules/registry.json`, alias-audited) |
| `0x40AEF900..0x40AF2C00` | 12.75 KiB | `core` (`reserve_lang_c`) | Body Re-ID FSM step & shared Core 2 / XM6 read-only tables (reclaimed via `share_tables.py`) |
| `0x40AF3000..0x40AF4000` | 4.0 KiB | `modules/ai-af` (`core2_hd_ext`) | Extended Core 2 HD Sub-NPU helpers |
| `0x40AF4000..0x40AFA000` | 24.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R7/R9` `area_p2_quick`, `area_p2_variants`, `area_hlg_develop` (RW-alias `0xA100F9F80`) |
| `0x40AFA000..0x40B00000` | 24.0 KiB | `modules/face-priority` (`face_ux_grid`) | `600×380` Sample Inspector Wall & blue-box direct-confirm helpers |
| `0x40B01000..0x40B08000` | 28.0 KiB | `modules/face-priority` (`face_reid_p0`) | P0 Re-ID state machine & face geometry v2 |
| `0x40B0B000..0x40B0E000` | 12.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R12/R13` `area_retouch`, `area_c120`, trim state (RW-alias `0xA1010D000`) |
| `0x40B0E000..0x40B10000` | 8.0 KiB | *(ZERO-GUARDED)* | Reserved 100% zero for NFP Log recording workspace (enforced pre- and post-link) |
| `0x40B11000..0x40B19000` | 32.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R6 area_af_tables` |
| `0x40B19000..0x40B1B000` | 8.0 KiB | `modules/ai-af` (`auto_hd_dec`) | Auto HD 480 (`M1U480.BIN`) output decoder |
| `0x40B1B000..0x40B20000` | 20.0 KiB | `modules/face-priority` (`face_ux_font`) | 20 px enrollment & grid glyph tables |
| `0x40B20000..0x40B43000` | 140.0 KiB | `modules/bird-af` *(optional)* | Pictures of `bird-af` (motion, patches): zero in the image, asserted after linking. Its copy of the live view (216 KiB) comes from the heap once |
| `0x40B45000..0x40B48000` | 12.0 KiB | `compat/nfp` *(optional)* | Relocated NFP `v0.5.2` `R5 area_icons_wide` |
| `0x40B49000..0x40B50000` | 28.0 KiB | `modules/face-priority` (`face_ux_p0`) | Full-screen 2×4 Avatar Grid, strict single-face gate, enrollment planner & UX bridge |
| `0x40B50000..0x40B55000` | 20.0 KiB | `modules/c64-slots` (`c64_moved`) | Moved C64 slot tables & hooks (segment 1) |
| `0x40B55000..0x40B58000` | 12.0 KiB | `core` (`reserve_slot_a`) | HD crop & NEON NV12→BGR conversion kernels |
| `0x40B58000..0x40B5B000` | 12.0 KiB | `modules/c64-slots` (`c64_moved_a`) | Moved C64 slot tables & hooks (segment 2) |
| `0x40B5B000..0x40B5C000` | 4.0 KiB | `core` (`reserve_slot_b`) | Video Core 2 People (`16:9` / Open Gate `3:2`) menu & dispatch helpers |
| `0x40B5C000..0x40B5E000` | 8.0 KiB | `modules/c64-slots` (`c64_moved_b`) | Moved C64 slot tables & hooks (segment 3) |
| `0x40B5E000..0x40B5F000` | 4.0 KiB | `core` (`reserve_slot_c`) | Core 2 People worker (`Slot 35` VIP + `Slot 36` `FACE_C2` + `BODYNP`) |
| `0x40B5F000..0x40B62000` | 12.0 KiB | `modules/face-priority` (`r463_ext`) | Spatial blue-box, multi-person conflict rejection & C 4.63..4.71 extensions |
| `0x40B62000..0x40B63000` | 4.0 KiB | `modules/c64-slots` (`c64_moved_hi`) | Moved C64 slot tables & hooks (upper segment 1) |
| `0x40B63000..0x40B64000` | 4.0 KiB | `core` (`reserve_slot_d`) | Reserved zero-collision expansion slot |
| `0x40B64000..0x40B6B000` | 28.0 KiB | `modules/c64-slots` (`c64_moved_hi_d`) | Moved C64 slot tables & hooks (upper segment 2) |
| `0x40B6B000..0x40B70000` | 20.0 KiB | `modules/face-priority` (`fp_f2_menu`) | Native Photo `f2` Custom Controls (Page `0x1D1` Grid + Page `0x221` Picker Row 119; relocated out of NFP `precapture` cave) |
| `0x40B8A000..0x40BFB000` | 452.0 KiB | `core/font-cjk` | `cjk_ext_2.hif` (trimmed 20.0 KiB tail padding) |
| `0x40BFB000..0x40C00000` | 20.0 KiB | `core` (`reserve_font_b`) | English `?` help strings (91 items) & HD crop helpers |

## Dual-Mode ROM Physical-Alias Collision Gate (`ALIAS_DELTA = 0x9CF600000`)

On Nikon Z8 `C 3.11`, ROM addresses above `0x40200000` have a writable physical alias at `VA + 0x9CF600000` (and mirrored `0x0E...` alias). Before packaging, `core/pipeline/builder.py` runs `scan_physical_aliases_dual()` to scan both 64-bit literals and ARM64 `MOVZ+MOVK` register materializations across the entire image against all 4 KiB pages of every active custom bank above `0x40200000` (including all 9 `reserve_*` banks) and aborts on any hit. In particular:

- `.ai_ext` is hard-capped strictly **`< 0x4097F000`** (protecting NFP's writable `ap_state` page at `0x4097F000` / `0x0A0FF7F000`).
- `0x40B0E000..0x40B10000` is **100% zero-guarded** before and after linking for NFP's Log recording workspace (`.auto_hd_aux` sits cleanly at `0x401E1000..0x401E2000`).
- Legacy `.enroll_ux` (`0x40A06000..0x40A10000`) is permanently retired and asserted zero.
- `.fp_f2_menu` sits cleanly at `0x40B6B000..0x40B70000` away from NFP `v0.5.2`'s `precapture` + `FAIL_PAGE` + `heif-retouch` range (`0x409FA000..0x409FF200`).

## Why `lut-3d` Is Cleanly Toggleable Without Breaking HDF/Grain

`core/layer0/` owns the shared Display Layer 0 WYSIWYG hook engine, flight recorder, SMP worker pool, and NEON sentinel, while `modules/lut-3d/` owns `.cube` parsing, 3D LUT baking/grading, and Photo Shooting Menu Row 47.

When built with `--profile core-no-lut` or `--disable lut-3d`:
1. `modules/lut-3d/stub/lut_stub.c` replaces `lut_core` + `lut_menu` with scalar no-op stubs.
2. The 2 Photo Shooting Menu Row 47 RAM-init patches are omitted.
3. `core/layer0/` continues driving 3-Style Optical HDF and Dynamic Zf Grain WYSIWYG preview at full speed.
4. Verified continuously under Host C11 ASan+UBSan via `tests/test_lut_stub_host.c`.

## How `bird-af` Runs and How It Is Left Out

`modules/bird-af/` replaces what the stock firmware does with birds in photo mode. It needs no setting: it works while the subject is `Birds`.

| Where | File | What it does |
| :--- | :--- | :--- |
| Recognition, `0x40FE9E8C` | `bird_hooks.c` | takes the hits of the finder and hands the track manager the one bird that the rules hold |
| Recognition, `0x4103C954` | `bird_hooks.c` | sets the window of the finder's next look |
| Worker on CPU 1 | `bird_task.c` | runs the rules and the examiner, about 18 turns per second at 120 pictures per second, a look of the finder every other turn |
| Focus, `0x40E11440` | `bird_hooks.c` | reads the distance from the phase cells layer by layer and orders the lens in its own steps, inside its range; without any distance the stock focus goes on |
| Display, `0x410EDCDC` (Hook B1) | `bird_packet.c` | puts the AF frame on the bird |

**Frame.** The image tracker leads it, and hands its place over at the start of a turn, before the networks look. The networks draw it slowly: their boxes scatter by about 5 % of the bird. A place far off the last one counts when a second look says the same, at once when the tracker has lost the bird. The other eye takes the frame after four looks in a row. A patch without detail is not followed: it fits everywhere.

**Head.** The networks often show two heads on a bird with open wings, the true one and the tip of a wing or the tail. `vote()` in `rules/bird_rules.c` keeps the places on the bird where heads were seen; heads within 0.22 lengths are one place. Where two places compete, a head below 750 of 1000 hardly counts, and the one in front on the way over the ground counts more (`flies()`; the ground is searched up to 44 of 192 px a look). Without a rival a head counts from 600 on, after four looks. A strong head that two looks in a row show elsewhere takes the lead: the bird has turned round. A mark that the picture has carried away from the place that leads is dropped, and while no place is well ahead the frame is on the body.

**Focus.** `bird_focus.c` follows place and speed of the bird, and beside them the slow part of the noise of the phase cells, which holds for a tenth of a second and would pass for motion. It measures both parts of the noise as it goes.

The tasks tell each other what they know through small records with a count before and after (`bird_link.h`); nobody waits and nobody locks. `rules/` is plain C without a call to the firmware.

**Networks.** `FWEXT/BIRDFIND.BIN` (finder, a body of PCNNP 744 for the main path) and `FWEXT/BIRDEXAM.BIN` (examiner, `BC2U` for Core 2) belong together: the header of the examiner names the finder it goes with. The same header says how the examiner is run and read — its parts, its work memory, and place, strides, channels and planes per box of both outputs (`struct bird_net` in `rules/bird.h`, at `0x200`) — so another examiner needs no other firmware. The decoder reads eleven planes of every box. Of the planes behind the boxes the rules use one group, the way to the head (`way`, 0 if the examiner does not have it): a bird does not fly backwards. The rest is left alone. The work memory may take up to 3,335,808 bytes, the file up to 3,735,552 bytes.

**Without it.** A missing or damaged file leaves the focus to the stock firmware. A look that fails or comes late does not: the rules go on with what they know. When built with `--disable bird-af`, `modules/bird-af/stub/bird_af_stub.c` answers 0 to the four calls of the shared code, its three hooks are not installed, its banks stay stock, and birds are entirely those of the stock firmware.
