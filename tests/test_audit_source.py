# SPDX-License-Identifier: GPL-3.0-only
"""Source tree cleanliness, secret guard, and cross-repo decoupling audit test."""
from __future__ import annotations

import unittest

from verify import audit_source_tree


class SourceAuditTests(unittest.TestCase):
    def test_source_tree_clean(self):
        res = audit_source_tree()
        self.assertTrue(res['passed'], f"Audit violations: {res['violations']}")
        self.assertGreater(res['files_audited'], 100)


if __name__ == '__main__':
    unittest.main()
