# SPDX-License-Identifier: GPL-3.0-only
"""Contract tests for the non-fork compat/nfp external compatibility adapter (v0.5.2)."""
from __future__ import annotations

import unittest

from core.pipeline.registry import REPO_ROOT, audit_bank_overlaps, collect_banks, load_nfp_manifest, load_registry


class CompatNfpTests(unittest.TestCase):
    def test_no_vendored_upstream_nfp_tree(self):
        # Guarantee z8-extended is NOT a fork of NikonFirmwarePatch
        for upstream_pkg in (
            'patches',
            'z8opengate',
            'z8prores',
            'z8heif',
            'z8area',
            'z8pixelshift',
            'z8precapture',
            'z8log',
        ):
            self.assertFalse((REPO_ROOT / upstream_pkg).exists(), f'Unexpected vendored NFP dir: {upstream_pkg}')
            self.assertFalse((REPO_ROOT / 'compat/nfp' / upstream_pkg).exists())

    def test_nfp_v052_relocations_strictly_below_c64_and_disjoint(self):
        man = load_nfp_manifest()
        self.assertEqual(man['upstream']['distribution_policy'], 'external-only (not forked or vendored in z8-extended)')
        self.assertEqual(man['upstream']['tag'], 'v0.5.2')
        self.assertEqual(man['upstream']['commit'], 'b01d1a6')
        self.assertTrue(man['upstream'].get('about_nfp_omitted', False))
        self.assertEqual(len(man['relocations']), 17)
        self.assertEqual(len(man['special_sites']), 6)
        self.assertEqual(len(man['forbidden_banks']), 19)

        reg = load_registry()
        self.assertEqual(reg['compat_adapters']['nfp']['upstream_tag'], 'v0.5.2')
        all_spans = collect_banks(reg, list(reg['modules']), include_nfp=True)
        self.assertEqual(audit_bank_overlaps(all_spans), [])

        for rel in man['relocations']:
            if 'new_range' in rel:
                lo = int(rel['new_range'][0], 16)
                hi = int(rel['new_range'][1], 16)
                self.assertLess(lo, hi)
                self.assertLessEqual(hi, 0x40B50000, f"{rel['id']} must stay below C64 0x40B50000")
            for fb in man['forbidden_banks']:
                f_lo = int(fb['lo'], 16)
                f_hi = int(fb['hi'], 16)
                if 'new_range' in rel:
                    self.assertFalse(
                        lo < f_hi and f_lo < hi,
                        f"Relocation {rel['id']} ({lo:#x}..{hi:#x}) overlaps forbidden bank {fb['name']} ({f_lo:#x}..{f_hi:#x})",
                    )


if __name__ == '__main__':
    unittest.main()
