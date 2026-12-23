# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for modular registry, profile planning, LUT toggle, and CLI."""
from __future__ import annotations

import json
import subprocess
import sys
import unittest
from pathlib import Path

from core.pipeline.builder import check_paths_for_plan
from core.pipeline.registry import REPO_ROOT, audit_bank_overlaps, build_plan, collect_banks, load_registry


class ModuleRegistryTests(unittest.TestCase):
    def test_profiles_valid_and_disjoint(self):
        reg = load_registry()
        self.assertIn('full', reg['profiles'])
        self.assertIn('core-no-lut', reg['profiles'])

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
        # Guard NFP Log workspace (0x40B0E000..0x40B10000) has zero overlapping banks.
        for s in spans:
            self.assertFalse(
                s.lo < 0x40B10000 and s.hi > 0x40B0E000,
                f'Bank {s.owner}/{s.name} ({s.lo:#x}..{s.hi:#x}) overlaps NFP Log workspace',
            )
        # Guard relocated auto_hd_aux (0x401E1000..0x401E2000) and shrunk ext_menu/cjk ceilings.
        by_name = {s.name: s for s in spans}
        self.assertEqual((by_name['ext_menu'].lo, by_name['ext_menu'].hi), (0x401B0000, 0x401E1000))
        self.assertEqual((by_name['auto_hd_aux'].lo, by_name['auto_hd_aux'].hi), (0x401E1000, 0x401E2000))
        self.assertEqual((by_name['cjk_ext_1'].lo, by_name['cjk_ext_1'].hi), (0x408C6000, 0x4094B000))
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

    def test_bird_af_optional_default_on(self):
        banks = {'bird_af', 'bird_memory', 'bird_pictures'}
        for profile in ('full', 'core-no-lut'):
            on, off = build_plan(profile=profile), build_plan(profile=profile, disable=['bird-af'])
            self.assertTrue(on['bird_af_enabled'])
            self.assertFalse(off['bird_af_enabled'])
            self.assertEqual({b['name'] for b in on['banks'] if b['owner'] == 'module:bird-af'}, banks)
            self.assertFalse(banks & {b['name'] for b in off['banks']})
            self.assertEqual(check_paths_for_plan(on), [])
            self.assertEqual(check_paths_for_plan(off), [])

    def test_cli_plan_and_check_paths(self):
        for extra in (
            ['--profile', 'full'],
            ['--profile', 'core-no-lut'],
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
