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
        self.assertIn('bird-only', reg['profiles'])

        for prof in reg['profiles']:
            prof_mods = reg['profiles'][prof]['modules']
            for with_nfp in (False, True):
                if with_nfp and 'lut-3d' in prof_mods and 'bird-af' in prof_mods:
                    with self.assertRaises(ValueError):
                        build_plan(profile=prof, with_nfp=True)
                    plan = build_plan(profile=prof, disable=['bird-af'], with_nfp=True)
                else:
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
        # Guard retired .enroll_ux (0x40A06000..0x40A10000) stays absent and all P0/f2 + diag/HIL + 9 reserve_* banks exist.
        names = {s.name for s in spans}
        self.assertNotIn('enroll_ux', names)
        for req_bank in (
            'hil_lab', 'diag_d1', 'diag_p2_fzh', 'diag_p2_csp',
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
        # Guard relocated bird_af (0x40B70000..0x40B7C000, 48 KiB) and removal of static bird_memory/bird_pictures ROM banks.
        self.assertNotIn('bird_memory', names)
        self.assertNotIn('bird_pictures', names)
        by_name = {s.name: s for s in spans}
        self.assertEqual((by_name['bird_af'].lo, by_name['bird_af'].hi), (0x408C0000, 0x408C6000))
        self.assertEqual((by_name['bird_af_mid'].lo, by_name['bird_af_mid'].hi), (0x40974000, 0x40976000))
        self.assertEqual((by_name['bird_af_hi'].lo, by_name['bird_af_hi'].hi), (0x40A20000, 0x40A24000))
        self.assertEqual((by_name['bird_af_aux'].lo, by_name['bird_af_aux'].hi), (0x40A30000, 0x40A32000))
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

    def test_usb_diag_default_on_and_disableable(self):
        p_full = build_plan(profile='full')
        p_nolut = build_plan(profile='core-no-lut')
        p_diag = build_plan(profile='diag')
        p_nousb = build_plan(profile='full', disable=['usb-diag'])
        self.assertTrue(p_full['usb_diag_enabled'])
        self.assertIn('usb-diag', p_full['enabled_modules'])
        self.assertTrue(p_nolut['usb_diag_enabled'])
        self.assertTrue(p_diag['usb_diag_enabled'])
        self.assertFalse(p_nousb['usb_diag_enabled'])
        self.assertNotIn('usb-diag', p_nousb['enabled_modules'])
        self.assertIn('hil_lab', {b['name'] for b in p_full['banks']})
        self.assertNotIn('hil_lab', {b['name'] for b in p_nousb['banks']})
        self.assertEqual(check_paths_for_plan(p_full), [])
        self.assertEqual(check_paths_for_plan(p_nousb), [])

    def test_bird_af_optional_default_on_and_nfp_clean(self):
        banks = {'bird_af', 'bird_af_mid', 'bird_af_hi', 'bird_af_aux'}
        for profile in ('full', 'core-no-lut', 'bird-only'):
            on, off = build_plan(profile=profile), build_plan(profile=profile, disable=['bird-af'])
            self.assertTrue(on['bird_af_enabled'])
            self.assertFalse(off['bird_af_enabled'])
            bird_banks = {b['name']: (int(b['lo'], 16), int(b['hi'], 16)) for b in on['banks'] if b['owner'] == 'module:bird-af'}
            self.assertEqual(bird_banks, {'bird_af': (0x408C0000, 0x408C6000), 'bird_af_mid': (0x40974000, 0x40976000), 'bird_af_hi': (0x40A20000, 0x40A24000), 'bird_af_aux': (0x40A30000, 0x40A32000)})
            self.assertFalse(banks & {b['name'] for b in off['banks']})
            self.assertEqual(check_paths_for_plan(on), [])
            self.assertEqual(check_paths_for_plan(off), [])

        # Verify builder.py does not reintroduce static z8_bird_memory/z8_bird_pictures ROM symbols
        # and preserves -mstrict-align for all bird-af compilation units.
        builder_src = (REPO_ROOT / 'core/pipeline/builder.py').read_text(encoding='utf-8')
        self.assertNotIn('z8_bird_memory', builder_src)
        self.assertNotIn('z8_bird_pictures', builder_src)
        self.assertNotIn("'-mstrict-align')", builder_src)

    def test_bird_only_profile_resolution(self):
        plan = build_plan(profile='bird-only')
        plan_nfp = build_plan(profile='bird-only', with_nfp=True)
        plan_nousb = build_plan(profile='bird-only', disable=['usb-diag'])
        self.assertTrue(plan['bird_af_enabled'])
        self.assertFalse(plan['bird_af_in_lut_banks'])
        self.assertFalse(plan['lut_3d_enabled'])
        self.assertTrue(plan['usb_diag_enabled'])
        self.assertFalse(plan_nousb['usb_diag_enabled'])
        self.assertTrue(plan_nfp['bird_af_enabled'])
        self.assertTrue(plan_nfp['bird_af_in_lut_banks'])
        self.assertIn('bird-af', plan['enabled_modules'])
        self.assertIn('usb-diag', plan['enabled_modules'])
        self.assertIn('lut-3d', plan['disabled_modules'])
        self.assertIn('usb-diag', plan_nousb['disabled_modules'])
        self.assertEqual(check_paths_for_plan(plan), [])
        self.assertEqual(check_paths_for_plan(plan_nfp), [])
        self.assertEqual(check_paths_for_plan(plan_nousb), [])

    def test_cli_plan_and_check_paths(self):
        for extra in (
            ['--profile', 'full'],
            ['--profile', 'core-no-lut'],
            ['--profile', 'diag'],
            ['--profile', 'bird-only'],
            ['--profile', 'full', '--disable', 'lut-3d'],
            ['--profile', 'full', '--disable', 'bird-af'],
            ['--profile', 'full', '--disable', 'usb-diag'],
        ):
            res = subprocess.run(
                [sys.executable, '-B', str(REPO_ROOT / 'build.py'), '--check-paths', *extra],
                capture_output=True, text=True, check=True,
            )
            payload = json.loads(res.stdout)
            self.assertTrue(payload['ok'])


if __name__ == '__main__':
    unittest.main()
