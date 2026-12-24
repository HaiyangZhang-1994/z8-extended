#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Static checks for the optional compat/spaf external adapter."""
from __future__ import annotations

import json
import struct
import tempfile
import unittest
from pathlib import Path

from compat.spaf import relocate_spaf as spaf_mod
from core.pipeline.registry import build_plan, collect_banks, load_registry

ROOT = Path(__file__).resolve().parents[1]
SPAF = ROOT / 'compat' / 'spaf'


class SpafAdapterTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.reg = load_registry()

    def test_adapter_files_present(self):
        self.assertTrue((SPAF / 'relocate_spaf.py').is_file())
        self.assertTrue((SPAF / 'README.md').is_file())
        self.assertTrue((SPAF / 'NOTICE.md').is_file())
        for forbidden in ('overlay.json', 'apply_spaf.py', 'core_lite.bin', 'arena_v35.bin'):
            self.assertFalse((SPAF / forbidden).exists(), f'unexpected checked-in artifact: {forbidden}')

    def test_registry_bank_and_plan(self):
        spaf = self.reg['compat_adapters']['spaf']
        self.assertEqual(spaf['upstream_tag'], 'v36-lite')
        self.assertEqual(spaf['upstream_license'], 'GPL-3.0-only')
        self.assertFalse(spaf['default_enabled'])
        banks = spaf['relocated_banks']
        self.assertEqual(len(banks), 1)
        self.assertEqual((banks[0]['lo'], banks[0]['hi']), ('0x40948000', '0x4094B000'))

        # Coexists cleanly with full profile (including explicit usb-diag + bird-af + lut-3d + NFP)!
        plan = build_plan(profile='full', enable=['usb-diag'], with_nfp=True, with_spaf=True)
        self.assertTrue(plan['compat_spaf_enabled'])
        self.assertTrue(plan['usb_diag_enabled'])
        names = {b['name'] for b in plan['banks']}
        self.assertIn('spaf_core', names)
        self.assertIn('bird_af', names)

        plain = build_plan(profile='full')
        self.assertFalse(plain['compat_spaf_enabled'])
        self.assertNotIn('spaf_core', {b['name'] for b in plain['banks']})

    def test_bank_disjoint_from_all_banks(self):
        mods = list(self.reg['modules'])
        spans = collect_banks(self.reg, mods, include_nfp=True, include_spaf=True)
        spaf = [s for s in spans if s.owner == 'compat:spaf']
        self.assertEqual(len(spaf), 1)
        s = spaf[0]
        self.assertEqual((s.lo, s.hi), (0x40948000, 0x4094B000))
        for other in spans:
            if other is s:
                continue
            self.assertFalse(other.lo < s.hi and s.lo < other.hi,
                             f'spaf bank overlaps {other.owner}/{other.name}')

    def test_retired_window_not_reused(self):
        src = (SPAF / 'relocate_spaf.py').read_text(encoding='utf-8')
        self.assertNotIn('0x40A06000', src)
        self.assertNotIn('0x40A10000', src)
        self.assertIn('0x40948000', src)
        self.assertIn('0x4094B000', src)

    def test_dynamic_hooks(self):
        src = (SPAF / 'relocate_spaf.py').read_text(encoding='utf-8')
        self.assertIn('live_ui_menu_text', src)
        self.assertIn('_detect_nfp_q3', src)
        self.assertIn('SAFE_CTRL_VA', src)
        self.assertIn('0x0FAD', src)

    def test_s1_gate_tail_call_and_ip0_ip1_only(self):
        blob = spaf_mod._s1_gate()
        words = list(struct.unpack(f'<{len(blob) // 4}I', blob))
        # Must never emit broken mov x16/x30, xzr or ret
        self.assertNotIn(0xAA1F03F0, words)
        self.assertNotIn(0xAA1F03FE, words)
        self.assertNotIn(0xD65F03C0, words)
        # Must not clobber w15/x15 in _safe_test (IP0/IP1 x16/x17 only)
        for w in words:
            if (w & 0x7F800000) in (0x52800000, 0x72800000):  # MOVZ / MOVK
                self.assertIn(w & 0x1F, (16, 17))
        # Active branch -> ARENA_VA; bypass tail-call -> S1_ORIGINAL_VA
        active_idx = len(words) - 2
        bypass_idx = len(words) - 1
        self.assertEqual(
            spaf_mod._branch_target(words[active_idx], spaf_mod.GATE_S1 + active_idx * 4),
            spaf_mod.ARENA_VA,
        )
        self.assertEqual(words[bypass_idx] >> 26, 0x05)  # unconditional B (not BL)
        self.assertEqual(
            spaf_mod._branch_target(words[bypass_idx], spaf_mod.GATE_S1 + bypass_idx * 4),
            spaf_mod.S1_ORIGINAL_VA,
        )
        # Verify cbnz and b.ne both target bypass_idx
        cbnz_idxs = [i for i, w in enumerate(words) if (w & 0xFF00001F) == 0x35000011]
        bne_idxs = [i for i, w in enumerate(words) if (w & 0xFF00001F) == 0x54000001]
        self.assertEqual(len(cbnz_idxs), 1)
        self.assertEqual(len(bne_idxs), 1)
        for idx in (cbnz_idxs[0], bne_idxs[0]):
            imm19 = (words[idx] >> 5) & 0x7FFFF
            self.assertEqual(idx + imm19, bypass_idx)

    def test_lang35_ptr_conditional_apply(self):
        off = spaf_mod.LANG35_PTR_VA - spaf_mod.BASE
        stock_ptr = struct.pack('<Q', 0x43279498)
        lang0_ptr = struct.pack('<Q', 0x4320E10C)
        nfp_ptr = struct.pack('<Q', 0x40AE8000)

        with tempfile.TemporaryDirectory() as td:
            data_dir = Path(td) / 'data'
            data_dir.mkdir()
            (data_dir / 'af0447-spans-lite.json').write_text(json.dumps({
                'spans': [{
                    'va': hex(spaf_mod.LANG35_PTR_VA),
                    'file_offset': hex(off),
                    'bytes': lang0_ptr.hex(),
                }]
            }), encoding='utf-8')
            (data_dir / 'patches-lite.json').write_text(json.dumps({'patches': []}), encoding='utf-8')
            (data_dir / 'core_lite.bin').write_bytes(b'\x00' * 1552)
            (data_dir / 'arena_v35.bin').write_bytes(b'\x00' * 7600)

            stock = bytearray(spaf_mod.MAIN_BYTES)
            stock[off:off + 8] = stock_ptr

            # Pure build (cur == old): span MUST be applied (redirect lang 35 -> lang 0)
            pure_img = bytearray(stock)
            struct.pack_into('<I', pure_img, spaf_mod.TEXT_HOOK_VA - spaf_mod.BASE,
                             spaf_mod._encode_b(spaf_mod.TEXT_HOOK_VA, 0x401EE060))
            rec_pure = spaf_mod.apply_spaf(pure_img, bytes(stock), Path(td))
            self.assertEqual(rec_pure['spans_applied'], 1)
            self.assertEqual(bytes(pure_img[off:off + 8]), lang0_ptr)

            # NFP build (cur != old): span MUST be skipped (preserve NFP lang 35 pointer)
            nfp_img = bytearray(stock)
            nfp_img[off:off + 8] = nfp_ptr
            struct.pack_into('<I', nfp_img, spaf_mod.TEXT_HOOK_VA - spaf_mod.BASE,
                             spaf_mod._encode_b(spaf_mod.TEXT_HOOK_VA, 0x401EE060))
            rec_nfp = spaf_mod.apply_spaf(nfp_img, bytes(stock), Path(td))
            self.assertEqual(rec_nfp['spans_applied'], 0)
            self.assertEqual(bytes(nfp_img[off:off + 8]), nfp_ptr)

    def test_relocate_unit_rewrites_external_branches_and_adrp(self):
        # Regression guard: external B/BL/ADRP targeting stock ROM (target unchanged, pc moved)
        # MUST be re-encoded relative to pc_new so they still reach the exact stock ROM target.
        old_va = spaf_mod.ARENA_OLD_VA
        new_va = spaf_mod.ARENA_VA
        stock_b_target = 0x40E236B0
        stock_bl_target = 0x4050A5F8
        stock_adrp_page = 0x41000000
        imm_pg = (stock_adrp_page - (old_va & ~0xFFF)) >> 12
        val = imm_pg & 0x1FFFFF
        adrp_word = 0x90000000 | ((val >> 2) << 5) | ((val & 3) << 29)  # adrp x0, stock_adrp_page
        raw = struct.pack(
            '<3I',
            spaf_mod._encode_b(old_va + 0, stock_b_target, link=False),
            spaf_mod._encode_b(old_va + 4, stock_bl_target, link=True),
            adrp_word,
        )
        mappings = [(old_va, old_va + len(raw), new_va)]
        reloc = spaf_mod._relocate_unit(raw, old_va, new_va, mappings)
        w0, w1, w2 = struct.unpack('<3I', reloc)
        self.assertEqual(spaf_mod._branch_target(w0, new_va + 0), stock_b_target)
        self.assertEqual(spaf_mod._branch_target(w1, new_va + 4), stock_bl_target)
        imm2 = (((w2 >> 5) & 0x7FFFF) << 2) | ((w2 >> 29) & 3)
        if imm2 & 0x200000:
            imm2 -= 0x400000
        self.assertEqual(((new_va + 8) & ~0xFFF) + (imm2 << 12), stock_adrp_page)


if __name__ == '__main__':
    unittest.main()
