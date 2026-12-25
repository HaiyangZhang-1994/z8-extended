# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for modular registry, profile planning, LUT toggle, and CLI."""
from __future__ import annotations

import json
import re
import struct
import subprocess
import sys
import unittest
from pathlib import Path
from unittest.mock import patch

from core.pipeline.builder import BASE, C20_BANK, _verify_bird_layout, check_paths_for_plan, load_mod
from core.pipeline.registry import REPO_ROOT, audit_bank_overlaps, build_plan, collect_banks, load_registry


class ModuleRegistryTests(unittest.TestCase):
    def test_profiles_valid_and_disjoint(self):
        reg = load_registry()
        self.assertIn('full', reg['profiles'])
        self.assertIn('core-no-lut', reg['profiles'])
        self.assertIn('bird-only', reg['profiles'])

        for prof in reg['profiles']:
            for with_nfp in (False, True):
                plan = build_plan(profile=prof, with_nfp=with_nfp)
                missing = check_paths_for_plan(plan)
                self.assertEqual(missing, [], f'Missing paths for {prof}/nfp={with_nfp}: {missing}')

    def test_lut_toggle_reserves_shared_banks(self):
        p_full = build_plan(profile='full')
        p_nolut = build_plan(profile='full', disable=['lut-3d'])
        p_prof = build_plan(profile='core-no-lut')

        self.assertTrue(p_full['lut_3d_enabled'])
        self.assertFalse(p_nolut['lut_3d_enabled'])
        self.assertEqual(p_nolut['enabled_modules'], p_prof['enabled_modules'])
        # Layer 0, AF and photo helpers still occupy both shared banks.
        self.assertEqual(p_full['banks'], p_nolut['banks'])
        for name in ('lut_menu', 'lut_core'):
            self.assertEqual([b['owner'] for b in p_nolut['banks'] if b['name'] == name], ['core'])

    def test_required_module_cannot_be_disabled(self):
        with self.assertRaises(ValueError):
            build_plan(profile='full', disable=['live-photo'])

    def test_all_banks_strictly_disjoint_with_nfp(self):
        reg = load_registry()
        spans = collect_banks(reg, list(reg['modules']), include_nfp=True)
        self.assertEqual(audit_bank_overlaps(spans), [])
        # Guard hard physical-alias ceiling: .ai_ext must stay strictly <= 0x4097F000
        # so it never collides with NFP v0.50+ writable ap_state page 0x0A0FF7F000.
        ai_ext = [s for s in spans if s.owner == 'module:ai-af' and s.name == 'ai_ext']
        self.assertEqual(len(ai_ext), 1)
        self.assertLessEqual(ai_ext[0].hi, 0x4097F000)
        # Guard retired .enroll_ux (0x40A06000..0x40A10000) stays absent and all P0/f2 + 9 reserve_* banks exist.
        names = {s.name for s in spans}
        self.assertNotIn('enroll_ux', names)
        self.assertNotIn('hil_lab', names)
        for req_bank in (
            'face_ux', 'fp_f2_menu', 'face_ux_grid', 'face_reid_p0', 'face_ux_font', 'face_ux_p0',
            'reserve_font_a', 'reserve_font_b',
            'reserve_lang_a', 'reserve_lang_b', 'reserve_lang_c',
            'reserve_slot_a', 'reserve_slot_b', 'reserve_slot_c', 'reserve_slot_d',
        ):
            self.assertIn(req_bank, names)
        # Guard NFP v0.5.2 upstream reserved code/data/RAM regions have zero overlapping banks.
        nfp_upstream_guards = (
            ('NFP ap_state',            0x4097F000, 0x40980000),
            ('NFP pixelshift',          0x40990000, 0x409B0000),
            ('NFP Log workspace',       0x40B0E000, 0x40B10000),
            ('NFP Log icon table',      0x40B20000, 0x40B45000),
        )
        for s in spans:
            for gname, glo, ghi in nfp_upstream_guards:
                self.assertFalse(
                    s.lo < ghi and s.hi > glo,
                    f'Bank {s.owner}/{s.name} ({s.lo:#x}..{s.hi:#x}) overlaps {gname} ({glo:#x}..{ghi:#x})',
                )
        # The 40 KiB bird_af bank ends at the SPAF boundary. Workspaces live on the heap.
        self.assertNotIn('bird_memory', names)
        self.assertNotIn('bird_pictures', names)
        by_name = {s.name: s for s in spans}
        self.assertEqual((by_name['bird_af'].lo, by_name['bird_af'].hi), (0x4093E000, 0x40948000))
        self.assertEqual((by_name['ext_menu'].lo, by_name['ext_menu'].hi), (0x401B0000, 0x401E1000))
        self.assertEqual((by_name['auto_hd_aux'].lo, by_name['auto_hd_aux'].hi), (0x401E1000, 0x401E2000))
        self.assertEqual((by_name['cjk_ext_1'].lo, by_name['cjk_ext_1'].hi), (0x408C6000, 0x4093E000))
        self.assertEqual((by_name['cjk_ext_2'].lo, by_name['cjk_ext_2'].hi), (0x40B8A000, 0x40BFB000))

    def test_ai_af_and_face_priority_registered(self):
        reg = load_registry()
        self.assertIn('ai-af', reg['modules'])
        self.assertIn('face-priority', reg['modules'])
        p_full = build_plan(profile='full')
        self.assertIn('ai-af', p_full['enabled_modules'])
        self.assertIn('face-priority', p_full['enabled_modules'])

    def test_usb_diag_optional_default_off(self):
        p_full = build_plan(profile='full')
        p_nolut = build_plan(profile='core-no-lut')
        p_diag = build_plan(profile='full', enable=['usb-diag'])
        self.assertFalse(p_full['usb_diag_enabled'])
        self.assertNotIn('usb-diag', p_full['enabled_modules'])
        self.assertFalse(p_nolut['usb_diag_enabled'])
        self.assertTrue(p_diag['usb_diag_enabled'])
        self.assertIn('usb-diag', p_diag['enabled_modules'])
        self.assertEqual(check_paths_for_plan(p_full), [])
        self.assertEqual(check_paths_for_plan(p_diag), [])

    def test_c20_precapture_optional_default_off(self):
        for profile in ('full', 'core-no-lut', 'bird-only'):
            for nfp in (False, True):
                off = build_plan(profile=profile, with_nfp=nfp, with_spaf=True)
                on = build_plan(profile=profile, enable=['c20-precapture'], with_nfp=nfp, with_spaf=True)
                self.assertFalse(off['c20_precapture_enabled'])
                self.assertTrue(on['c20_precapture_enabled'])
                self.assertNotIn('c20_precapture', {b['name'] for b in off['banks']})
                banks = [(int(b['lo'], 16), int(b['hi'], 16)) for b in on['banks'] if b['owner'] == 'module:c20-precapture']
                self.assertEqual(banks, [C20_BANK])
                self.assertEqual(check_paths_for_plan(on), [])

    def test_c20_dram_is_used_by_no_other_module(self):
        """The two DRAM ranges hold no fixed address that another source names."""
        own = REPO_ROOT / 'modules/c20-precapture'
        text = (own / 'c20_fw.h').read_text(encoding='utf-8')
        at = {k: int(v, 16) for k, v in re.findall(r'#define (C20_ST\w+)\s+UINT64_C\((0x\w+)\)', text)}
        ranges = [(at['C20_STATE_VA'], at['C20_STATE_END']), (at['C20_STAMPS_VA'], at['C20_STAMPS_END'])]
        for folder in ('core', 'modules', 'compat'):
            for path in (REPO_ROOT / folder).rglob('*'):
                if path.suffix not in ('.c', '.h', '.S', '.py', '.inc') or own in path.parents:
                    continue
                code = path.read_text(encoding='utf-8', errors='replace')
                code = re.sub(r'/\*.*?\*/|//[^\n]*', '', code, flags=re.S)
                code = re.sub(r'_Static_assert\s*\(.*?;', '', code, flags=re.S)
                for number in re.findall(r'0x0*(A1171[0-9A-F]{4})\b', code, flags=re.I):
                    for lo, hi in ranges:
                        self.assertFalse(lo <= int(number, 16) < hi, f'{path}: 0x{number}')

    def test_c20_patch_checks_every_site(self):
        """A synthetic image: every site is replaced once, and a changed site stops the build."""
        c20 = load_mod('test_c20_patch', REPO_ROOT / 'modules/c20-precapture/c20_patch.py')
        nfp_read = 0x40951228                                       # NFP's hook on the UI's settings read
        image = bytearray(0x44F00000 - BASE)
        put = lambda va, fmt, *v: struct.pack_into(fmt, image, va - BASE, *v)
        for at, stock, _, link in c20.CALLS:
            put(at, '<I', c20._branch(at, stock, link))
        put(c20.UI_READ, '<I', c20._branch(c20.UI_READ, nfp_read, False))
        for at in c20.PICTURE:
            put(at, '<I', c20.LDR_PICTURE)
        for at, gap, reg, stock, _ in c20.ADDRESSES:
            put(at, '<I', c20._mov(False, reg, stock & 0xFFFF))
            put(at + gap, '<I', c20._mov(True, reg, stock >> 16))
        put(c20.SPEED_POINTER[0], '<Q', c20.SPEED_POINTER[1])
        for at, fmt, old, _ in c20.ICONS:
            put(at, fmt, *old)
        for lang in range(c20.LANGUAGES):                           # languages 3 and up share one text
            table, texts = 0x40A80000 + 13056 * lang, 0x40A50000 + 64 * min(lang, 3)
            put(BASE + c20.LABEL_TABLES + 8 * lang, '<Q', table)
            put(BASE + c20.LABEL_TEXTS + 8 * lang, '<Q', texts)
            text = ('\u202bC15\u202c\0' if lang == 1 else 'C15\0').encode('utf-16le')
            put(table + 4 * c20.LABEL, '<2i', 8, 8 + len(text))
            image[texts + 8 - BASE:texts + 8 - BASE + len(text)] = text
        symbols = {name: C20_BANK[0] + 16 * k for k, name in enumerate(c20.ENTRIES)}
        symbols['c20_ui_next'] = c20.ui_read_target(image)
        self.assertEqual(symbols['c20_ui_next'], nfp_read)
        stock = image.copy()
        self.assertEqual(c20.apply(image, symbols)['labels'], 4)
        self.assertEqual(bytes(image[0x40A50000 + 72 - BASE:0x40A50000 + 84 - BASE]).decode('utf-16le'), '\u202bC20\u202c\0')
        self.assertEqual(c20.ui_read_target(image), symbols['c20_ui_entry'])
        sites = [at for at, *_ in c20.CALLS] + [c20.UI_READ, *c20.PICTURE, *(a[0] for a in c20.ADDRESSES)]
        for at in (*sites, c20.SPEED_POINTER[0], c20.ICONS[0][0], 0x40A50000 + 8):
            with self.subTest(site=hex(at)):
                changed = stock.copy()
                changed[at - BASE] ^= 4
                with self.assertRaises(ValueError):
                    c20.apply(changed, symbols)

    def test_bird_af_optional_default_on_and_nfp_clean(self):
        banks = {'bird_af'}
        for profile in ('full', 'core-no-lut', 'bird-only'):
            on, off = build_plan(profile=profile), build_plan(profile=profile, disable=['bird-af'])
            self.assertTrue(on['bird_af_enabled'])
            self.assertFalse(off['bird_af_enabled'])
            bird_banks = {b['name']: (int(b['lo'], 16), int(b['hi'], 16)) for b in on['banks'] if b['owner'] == 'module:bird-af'}
            self.assertEqual(bird_banks, {'bird_af': (0x4093E000, 0x40948000)})
            self.assertFalse(banks & {b['name'] for b in off['banks']})
            self.assertEqual(check_paths_for_plan(on), [])
            self.assertEqual(check_paths_for_plan(off), [])

        # Verify builder.py does not reintroduce static z8_bird_memory/z8_bird_pictures ROM symbols
        # and preserves -mstrict-align for all bird-af compilation units.
        builder_src = (REPO_ROOT / 'core/pipeline/builder.py').read_text(encoding='utf-8')
        self.assertNotIn('z8_bird_memory', builder_src)
        self.assertNotIn('z8_bird_pictures', builder_src)
        self.assertNotIn("'-mstrict-align')", builder_src)

    @patch('core.pipeline.builder.BIRD_AF_HOOKS', ((BASE + 16, '88f8ff97', 'z8_bird_lens', True),))
    def test_bird_layout_survives_later_overlays(self):
        # Compact synthetic ranges, with SPAF immediately after bird_af.
        bounds = {'core2_hd': (BASE, BASE + 4), 'bird_af': (BASE + 4, BASE + 8),
                  'birdnp_v2': (BASE + 12, BASE + 16)}
        linked = bytes(range(20))
        final = bytearray(linked)
        final[8:12] = b'SPAF'
        _verify_bird_layout(bounds, linked, bytes(final))
        for name, (lo, hi) in bounds.items():
            for va in (lo, hi - 1):
                with self.subTest(bank=name, va=va):
                    changed = final.copy()
                    changed[va - BASE] ^= 1
                    with self.assertRaisesRegex(ValueError, name):
                        _verify_bird_layout(bounds, linked, bytes(changed))
        final[16] ^= 1
        with self.assertRaisesRegex(ValueError, 'z8_bird_lens'):
            _verify_bird_layout(bounds, linked, bytes(final))
        del bounds['bird_af']
        _verify_bird_layout(bounds, linked, bytes(final))

    def test_bird_only_profile_resolution(self):
        plan = build_plan(profile='bird-only')
        plan_nfp = build_plan(profile='bird-only', with_nfp=True)
        self.assertTrue(plan['bird_af_enabled'])
        self.assertFalse(plan['lut_3d_enabled'])
        self.assertFalse(plan['usb_diag_enabled'])
        self.assertTrue(plan_nfp['bird_af_enabled'])
        self.assertIn('bird-af', plan['enabled_modules'])
        self.assertIn('lut-3d', plan['disabled_modules'])
        self.assertIn('usb-diag', plan['disabled_modules'])
        self.assertEqual(check_paths_for_plan(plan), [])
        self.assertEqual(check_paths_for_plan(plan_nfp), [])

    def test_cli_plan_and_check_paths(self):
        for extra in (
            ['--profile', 'full'],
            ['--profile', 'core-no-lut'],
            ['--profile', 'bird-only'],
            ['--profile', 'full', '--disable', 'lut-3d'],
            ['--profile', 'full', '--disable', 'bird-af'],
            ['--profile', 'full', '--enable', 'usb-diag'],
        ):
            res = subprocess.run(
                [sys.executable, '-B', str(REPO_ROOT / 'build.py'), '--check-paths', *extra],
                capture_output=True, text=True, check=True,
            )
            payload = json.loads(res.stdout)
            self.assertTrue(payload['ok'])


if __name__ == '__main__':
    unittest.main()
