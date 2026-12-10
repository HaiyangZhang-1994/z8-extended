# SPDX-License-Identifier: MIT
"""Contract tests for the non-fork compat/nfp external compatibility adapter."""
from __future__ import annotations

import unittest

from core.pipeline.registry import REPO_ROOT, audit_bank_overlaps, collect_banks, load_nfp_manifest, load_registry


class CompatNfpTests(unittest.TestCase):
    def test_no_vendored_upstream_nfp_tree(self):
        # Guarantee z8-extended is NOT a fork of NikonFirmwarePatch
        for upstream_pkg in ('z8opengate', 'z8prores', 'z8heif', 'z8area', 'z8pixelshift', 'z8precapture', 'z8log'):
            self.assertFalse((REPO_ROOT / upstream_pkg).exists(), f'Unexpected vendored NFP dir: {upstream_pkg}')
            self.assertFalse((REPO_ROOT / 'compat/nfp' / upstream_pkg).exists())

    def test_nfp_relocations_strictly_below_c64_and_disjoint(self):
        man = load_nfp_manifest()
        self.assertEqual(man['upstream']['distribution_policy'], 'external-only (not forked or vendored in z8-extended)')
        self.assertEqual(len(man['relocations']), 4)
        self.assertEqual(len(man['special_sites']), 3)

        reg = load_registry()
        all_spans = collect_banks(reg, list(reg['modules']), include_nfp=True)
        self.assertEqual(audit_bank_overlaps(all_spans), [])

        for rel in man['relocations']:
            if 'new_range' in rel:
                lo = int(rel['new_range'][0], 16)
                hi = int(rel['new_range'][1], 16)
                self.assertLess(lo, hi)
                self.assertLessEqual(hi, 0x40B50000, f"{rel['id']} must stay below C64 0x40B50000")


if __name__ == '__main__':
    unittest.main()
