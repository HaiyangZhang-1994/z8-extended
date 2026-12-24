# `compat/spaf` — Single-Point AF Subject Detection (v36-lite) external adapter

> **Experimental / optional.** This adapter composes the South-Bridge single-point AF
> subject detection layer onto a built z8-extended C 4.71 (`04.71.p3`) package. It is
> off by default and is enabled explicitly with `--with-spaf <checkout>`. Flash only
> after reading the safety notes below.

## What it adds

- Subject detection in **Photo Single-point AF**, with the AF point box and the
  detection box coexisting.
- Native menu **A → “a Active subject detection options”** after a16, with
  per-mode checkboxes and immediate redraw on toggle.
- Mask persistence in the stock setting-save gap (the same technique as the
  upstream project and the real-camera-verified K5 port).
- NFP `v0.5.2` coexistence: when the build contains the NFP opengate Q3 hook, its
  site and stub return are detected dynamically and relocated.

## Origin

- Feature/data: [South-Bridge/z8-single-point-subject-detection](https://github.com/South-Bridge/z8-single-point-subject-detection)
  `v36-lite`, GPL-3.0. 1,552-byte menu/UI core and 7,600-byte arena.
- z8-extended adaptation: relocates the core/arena into the registered alias-free
  `spaf_core` bank (`0x40ADD000..0x40AE0000`, declared in
  `modules/registry.json` and covered by `scan_physical_aliases_dual`), rewrites all
  branches/ADR/ADRP into the old unit ranges, moves the title message id from 3137
  to `0xFAD`, dynamically chains the current `live_ui_menu_text` handler, and gates
  the menu-text, producer-S1 and dual-box-S2 entries on z8-extended safe bypass.
- **No upstream source tree, firmware, keys, models or prebuilt byte diffs are
  checked into this repository.** The adapter reads only the unmodified external
  checkout's `data/` directory at build time.

## Usage

```bash
# 1) Unmodified external checkout (only needed at build time)
git clone https://github.com/South-Bridge/z8-single-point-subject-detection.git /tmp/z8-single-point

# 2) normal z8-extended full build with the adapter
python3 -B build.py \
  --stock /path/to/Z_8_0311.bin \
  --output-dir build/z8-extended-full-spaf \
  --profile full \
  --with-spaf /tmp/z8-single-point \
  --version 04.71 --tag p3
```

For a build with NFP `v0.5.2`, add `--with-nfp /path/to/NikonFirmwarePatch` together with
either `--disable bird-af` (keeps 3D LUT + NFP) or `--profile core-no-lut` / `--disable lut-3d`
(folds `bird-af` into the freed LUT banks alongside full NFP `v0.5.2`).
The adapter is applied after the normal build has produced its MAIN and before the
final identity/build-id stamp, then the build id is recomputed. The output package
remains a standard complete-profile package; `verify.py --check-package` and the
package verifier accept it.

Menu path:

**Photo A (focus) → a16 → “a Active subject detection options” → Single-point AF**

## Dynamic compatibility

- The text handler target is decoded from the build's actual `0x4032E130` branch
  (`live_ui_menu_text`), then the SPAF miss block is chained to it; nothing is pinned
  to `0x401EE070`.
- The NFP Q3 site/stub are detected from the built image (not hardcoded to
  `0x40951534`); the relocation happens only when the hook is present.
- Title message id 3137 (claimed elsewhere) is moved to `0xFAD`, which is free in
  both pure and NFP builds.
- The SPAF bank is registered in `modules/registry.json` and audited by
  `audit_bank_overlaps` and the post-apply `scan_physical_aliases_dual` check.
- The menu-text, producer (`0x40DFF688`) and dual-box (`0x403852C4`) entries test
  z8-extended's `Z8NfControlState.magic/safe_bypass`; when `SAFE.FLAG` or no-card
  safe bypass is active they replay the original handler/call/cmp instead.
  Limitation: the upstream spans also rewrite factory tables/AF code in place, so
  safe bypass suppresses the SPAF runtime entries but does not restore every
  byte-level table edit (unlike z8-extended's own native modules).

## Validation status / limitations

- K5 `04.71.k5` port: real-camera validated by the port author (detection box +
  AF point coexistence, checkbox refresh, persistence, NFP retained).
- This z8-extended adapter: static relocation/preimage checks plus application to
  local full and full+NFP `04.71.p3` builds. **Not yet real-camera validated.**
  Coexistence with `modules/ai-af` Hook B1/L4 (`0x40DFF990`), VIP Plane 3 blue box
  (`0x40380A9C`) and NFP v0.5.2 still needs QEMU and real-hardware regression.
- Rebuild with the external checkout when z8-extended changes the relevant AF/menu
  spans; preimage mismatches abort the build instead of silently corrupting code.
- Bootstrap/recovery: keep the official stock update for rollback. Do not combine
  this adapter with the retired `0x40A06000..0x40A10000` window — that region is
  forbidden (legacy movie-hook physical alias).

## License

GPL-3.0-only. Single-point AF data is GPL-3.0 from South-Bridge; this adapter is
GPL-3.0-only. See [NOTICE.md](NOTICE.md).

---

## 中文摘要

`compat/spaf` 是 South-Bridge 单点 AF 主体侦测 `v36-lite` 的 **外部动态适配器**。
仓库不保存任何二进制 diff；通过 `build.py --with-spaf <外部仓库路径>` 读取外部
`data/` 并在完整版构建上动态重定位：

```bash
python3 -B build.py --stock /path/to/Z_8_0311.bin \
  --output-dir build/z8-extended-full-spaf \
  --profile full --with-spaf /tmp/z8-single-point \
  --version 04.71 --tag p3
```

- core/arena 重定位放进注册过的 `spaf_core` bank `0x40ADD000..0x40AE0000`，经过
  `registry` 重叠检查和 `scan_physical_aliases_dual` 物理别名门禁。
- 动态读取当前 `0x4032E130` 的 `live_ui_menu_text` 目标并串联；动态检测 NFP
  `Q3_CODE` 钩子并重定位；标题 message id 从 3137 改到 `0xFAD`。
- 菜单文本、S1 producer、S2 双框入口加入 safe-bypass 门控；但上游原地改写的
  工厂表/AF 代码不会在 safe bypass 下逐字节恢复（限制）。
- K5 版本已真机验证；本 z8-extended 适配层做了静态校验和本地完整版应用，
  **尚未真机验证**，`ai-af`/VIP 蓝框/NFP 共存需 QEMU 和真机回归。
- 严禁再使用 `0x40A06000..0x40A10000`（已退役物理别名禁区）。
