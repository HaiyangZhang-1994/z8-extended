#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Static checks for the optional compat/spaf external adapter."""
from __future__ import annotations

import unittest
from pathlib import Path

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
        self.assertEqual((banks[0]['lo'], banks[0]['hi']), ('0x40ADD000', '0x40AE0000'))

        plan = build_plan(profile='full', with_spaf=True)
        self.assertTrue(plan['compat_spaf_enabled'])
        names = {b['name'] for b in plan['banks']}
        self.assertIn('spaf_core', names)

        plain = build_plan(profile='full')
        self.assertFalse(plain['compat_spaf_enabled'])
        self.assertNotIn('spaf_core', {b['name'] for b in plain['banks']})

    def test_bank_disjoint_from_all_banks(self):
        spans = collect_banks(self.reg, list(self.reg['modules']), include_nfp=True, include_spaf=True)
        spaf = [s for s in spans if s.owner == 'compat:spaf']
        self.assertEqual(len(spaf), 1)
        s = spaf[0]
        self.assertEqual((s.lo, s.hi), (0x40ADD000, 0x40AE0000))
        for other in spans:
            if other is s:
                continue
            self.assertFalse(other.lo < s.hi and s.lo < other.hi,
                             f'spaf bank overlaps {other.owner}/{other.name}')

    def test_retired_window_not_reused(self):
        src = (SPAF / 'relocate_spaf.py').read_text(encoding='utf-8')
        self.assertNotIn('0x40A06000', src)
        self.assertNotIn('0x40A10000', src)
        self.assertIn('0x40ADD000', src)
        self.assertIn('0x40AE0000', src)

    def test_dynamic_hooks(self):
        src = (SPAF / 'relocate_spaf.py').read_text(encoding='utf-8')
        self.assertIn('live_ui_menu_text', src)
        self.assertIn('_detect_nfp_q3', src)
        self.assertIn('SAFE_CTRL_VA', src)
        self.assertIn('0x0FAD', src)


if __name__ == '__main__':
    unittest.main()
