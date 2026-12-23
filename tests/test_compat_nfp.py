# SPDX-License-Identifier: GPL-3.0-only
"""Contract tests for the non-fork compat/nfp external compatibility adapter (v0.5.2)."""
from __future__ import annotations

import unittest

from core.pipeline.registry import REPO_ROOT, audit_bank_overlaps, collect_banks, load_nfp_manifest, load_registry


class CompatNfpTests(unittest.TestCase):
    def test_language_interning_preserves_each_offset_and_rejects_overrun(self):
        import struct
        from compat.nfp import apply_nfp as n
        image = bytearray(0x387af58 + 36 * 8)
        cursor = n.STRING_TEXT_LO
        for i in range(36):
            table = n.STRING_TABLES + i * n.STRING_ENTRIES * 4
            blob = n.BASE + 8 * i
            struct.pack_into('<Q', image, 0x311c5a0 + i * 8, table)
            struct.pack_into('<Q', image, 0x387af58 + i * 8, blob)
            offsets = [cursor - blob + 4 * j for j in range(127)]
            struct.pack_into('<127i', image, table - n.BASE + 3137 * 4, *offsets)
            for j in range(126):
                struct.pack_into('<HH', image, cursor - n.BASE, 1 + j + 128 * (i % 2), 0)
                cursor += 4
        image[cursor - n.BASE] = 1
        with self.assertRaises(ValueError):
            n.compact_language_blocks(image)
        image[cursor - n.BASE] = 0
        self.assertEqual(n.compact_language_blocks(image), n.STRING_TEXT_LO + 2 * 504)
        for i in range(36):
            t = n.STRING_TABLES + i * n.STRING_ENTRIES * 4 - n.BASE
            offsets = struct.unpack_from('<127i', image, t + 3137 * 4)
            self.assertEqual(offsets[-1] - offsets[0], 504)
            for j, off in enumerate(offsets[:-1]):
                self.assertEqual(struct.unpack_from('<HH', image, 8 * i + off), (1 + j + 128 * (i % 2), 0))

    def test_share_tables_deduplicates_duplicate_languages_and_zeroes_reserve_spans(self):
        import struct
        from core.pipeline import share_tables as st

        image = bytearray(st.DATA + 36 * 8)
        native_base = 0x43280000
        other_base = 0x43290000
        # Write 2 distinct UTF-16LE blobs (native vs non-duplicate) cleanly outside SPANS
        native_native_blob = b'A\x00\x00\x00'
        native_ext_blob = b'B\x00\x00\x00'
        other_native_blob = b'C\x00\x00\x00'
        other_ext_blob = b'D\x00\x00\x00'
        image[native_base - st.BASE:native_base - st.BASE + 8] = native_native_blob + native_ext_blob
        image[other_base - st.BASE:other_base - st.BASE + 8] = other_native_blob + other_ext_blob

        offsets_native = [0] * 3136 + [4] + [4] * 126 + [8]
        for i in range(36):
            t = 0x40A80000 + 13056 * i
            b = native_base if (i == 0 or i in st.DUP) else other_base
            struct.pack_into('<Q', image, st.TABLE + 8 * i, t)
            struct.pack_into('<Q', image, st.DATA + 8 * i, b)
            struct.pack_into('<3264i', image, t - st.BASE, *offsets_native)

        # Verify mismatch in a DUP language is rejected
        bad = bytearray(image)
        struct.pack_into('<Q', bad, st.DATA + 8 * st.DUP[0], other_base)
        with self.assertRaises(ValueError):
            st.share(bad)

        # Run share() on valid image
        st.share(image)
        t0, b0 = st.pair(image, 0)
        for i in st.DUP:
            self.assertEqual(st.pair(image, i), (t0, b0))
        for lo, hi in st.SPANS:
            self.assertFalse(any(image[lo - st.BASE:hi - st.BASE]))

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

        # Ensure manifest.json, apply_nfp.FORBIDDEN_BANKS, and relocate_nfp.FORBIDDEN_BANKS stay in exact sync
        from compat.nfp import apply_nfp, relocate_nfp
        man_fb = tuple((fb['name'], int(fb['lo'], 16), int(fb['hi'], 16)) for fb in man['forbidden_banks'])
        self.assertEqual(apply_nfp.FORBIDDEN_BANKS, man_fb)
        self.assertEqual(relocate_nfp.FORBIDDEN_BANKS, man_fb)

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

    def test_bird_af_zero_collision_with_nfp_v052_relocated_and_upstream_guards(self):
        from core.pipeline import share_tables as st

        reg = load_registry()
        man = load_nfp_manifest()
        bird_spans = [
            (b['name'], int(b['lo'], 16), int(b['hi'], 16))
            for b in reg['modules']['bird-af']['banks']
        ]
        self.assertEqual(bird_spans, [
            ('bird_af', 0x408C0000, 0x408C6000),
            ('bird_af_mid', 0x40974000, 0x40976000),
            ('bird_af_hi', 0x40A20000, 0x40A24000),
            ('bird_af_aux', 0x40A30000, 0x40A32000),
        ])

        # 0x40B70000..0x40B7C000 is 100% zero in stock ROM, vacated by NFP R1/R2
        # (0x40B70000..0x40B74000 -> 0x40955000 / 0x409FC000), and strictly below z8area (0x40B7C000)
        # and disjoint from feat/usb-debug-diag hil_lab (0x40ADD000..0x40AE6000) & diag_d1 (0x40B7F000..0x40B8A000).
        for bname, blo, bhi in bird_spans:
            for rlabel, rlo, rhi in (
                ('hil_lab',       0x40ADD000, 0x40AE6000),
                ('z8area_geom',   0x40B7C000, 0x40B7E000),
                ('diag_d1',       0x40B7F000, 0x40B8A000),
            ):
                self.assertFalse(
                    blo < rhi and rlo < bhi,
                    f'{bname} ({blo:#x}..{bhi:#x}) overlaps {rlabel} ({rlo:#x}..{rhi:#x})',
                )

        # Must have zero overlap with every NFP v0.5.2 relocated bank (excluding str_tables_photo_tight which share_tables zeroes)
        for rel in man['relocations']:
            if 'new_range' not in rel or rel['id'] == 'str_tables_photo_tight':
                continue
            rlo, rhi = int(rel['new_range'][0], 16), int(rel['new_range'][1], 16)
            for bname, blo, bhi in bird_spans:
                self.assertFalse(
                    blo < rhi and rlo < bhi,
                    f'{bname} ({blo:#x}..{bhi:#x}) overlaps NFP relocation {rel["id"]} ({rlo:#x}..{rhi:#x})',
                )

        # Must have zero overlap with upstream NFP v0.5.2 unrelocated code/data/RAM regions
        upstream_nfp_v052_unrelocated = (
            ('opengate_code',   0x40960000, 0x40968000),
            ('anamorphic_code', 0x40970000, 0x40971000),
            ('ap_state_ram',    0x4097F000, 0x40980000),
            ('pixelshift_code', 0x40990000, 0x409B0000),
            ('pixelshift_af',   0x409D8000, 0x409D9000),
            ('pixelshift_ram',  0x409ED000, 0x409F0000),
            ('precapture_code', 0x409F0000, 0x409FC000),
            ('precapture_ram',  0x409FE000, 0x40A00000),
            ('log_code',        0x40B00000, 0x40B01000),
            ('log_lut_tables',  0x40B08000, 0x40B0B000),
            ('log_workspace',   0x40B0E000, 0x40B10000),
            ('log_submenu',     0x40B10000, 0x40B11000),
            ('log_icon_table',  0x40B20000, 0x40B45000),
            ('log_l2_pngs',     0x40B48000, 0x40B49000),
        )
        for bname, blo, bhi in bird_spans:
            for ulabel, ulo, uhi in upstream_nfp_v052_unrelocated:
                self.assertFalse(
                    blo < uhi and ulo < bhi,
                    f'{bname} ({blo:#x}..{bhi:#x}) overlaps upstream NFP v0.5.2 {ulabel} ({ulo:#x}..{uhi:#x})',
                )


if __name__ == '__main__':
    unittest.main()
