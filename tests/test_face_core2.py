# SPDX-License-Identifier: GPL-3.0-only
"""Core 2 payload integrity and optional stock-image integration checks."""
import hashlib
import os
from pathlib import Path
import unittest

from core.package import Z8Package
from core.pipeline.builder import CORE2, load_mod

core2 = load_mod('test_core2_patch', CORE2)


class FaceCore2Tests(unittest.TestCase):
    def test_payload(self):
        text = core2.TEXT.read_bytes()
        self.assertEqual(len(text), core2.TEXT_SIZE)
        self.assertEqual(hashlib.sha256(text).hexdigest(), core2.TEXT_SHA)
        self.assertLess(core2.ENTRIES[1] - core2.ENTRIES[0], len(text))

    def test_sources_present(self):
        src_dir = core2.TEXT.parent / 'src'
        for name in (
            'xm6_slot33_reid.c',
            'xm6_slot36_m1u384_entry.c',
            'z8_m1_u384_xm6_runtime.h',
            'z8_m1_u384_xm6_runtime.c',
            'z8_elf2_slot35_36.ld',
            'test_m1_u384_mode_b_runtime.c',
        ):
            self.assertTrue((src_dir / name).is_file(), f'Missing Core 2 source: {name}')

    def test_invalid_baseline(self):
        main = bytearray(512)
        with self.assertRaises(ValueError):
            core2.apply(main)
        self.assertFalse(any(main))

    @unittest.skipUnless(os.environ.get('Z8_STOCK_BIN'), 'set Z8_STOCK_BIN to test stock ELF relocation')
    def test_stock_relocation(self):
        stock = Z8Package.from_stock_file(Path(os.environ['Z8_STOCK_BIN'])).main
        main = bytearray(stock)
        core2.apply(main)
        self.assertEqual(core2.verify(main)['slots_35_36'], ['0x42124500', '0x42126000'])
        end = core2.OFFSET + core2.SIZE
        self.assertEqual(main[:core2.OFFSET], stock[:core2.OFFSET])
        self.assertEqual(main[end:], stock[end:])
        for offset in (core2.SLOTS, core2.CODE, core2.PHOFF):
            main[core2.OFFSET + offset] ^= 1
            with self.assertRaises(ValueError):
                core2.verify(main)
            main[core2.OFFSET + offset] ^= 1
