# SPDX-License-Identifier: GPL-3.0-only
"""Source tree cleanliness, secret guard, and cross-repo decoupling audit test."""
from __future__ import annotations

import unittest

from verify import audit_source_tree, audit_text_file_bytes


class SourceAuditTests(unittest.TestCase):
    def test_source_tree_clean(self):
        res = audit_source_tree()
        self.assertTrue(res['passed'], f"Audit violations: {res['violations']}")
        self.assertGreater(res['files_audited'], 100)

    def test_crlf_rejected_and_lf_allowed(self):
        self.assertEqual(audit_text_file_bytes('README.md', '.md', b'line1\nline2\n'), [])
        bad = audit_text_file_bytes('README.md', '.md', b'line1\r\nline2\r\n')
        self.assertTrue(any('CRLF' in v for v in bad), f"Expected CRLF violation, got {bad}")


if __name__ == '__main__':
    unittest.main()
