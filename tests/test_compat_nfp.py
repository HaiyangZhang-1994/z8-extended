# SPDX-License-Identifier: GPL-3.0-only
"""Contract tests for the non-fork compat/nfp external compatibility adapter (v0.5.2)."""
from __future__ import annotations

import unittest

from core.pipeline.registry import (
    NFP_V052_UNRELOCATED_BANKS,
    REPO_ROOT,
    audit_bank_overlaps,
    build_plan,
    collect_banks,
    load_nfp_manifest,
    load_registry,
)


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

    def test_bird_af_coexistence_with_nfp_v052(self):
        reg = load_registry()
        man = load_nfp_manifest()

        # Standalone builds keep bird-af's 4 dedicated banks untouched.
        p_standalone = build_plan(profile='full', with_nfp=False)
        self.assertFalse(p_standalone['bird_af_in_lut_banks'])
        bird_spans = [
            (b['name'], int(b['lo'], 16), int(b['hi'], 16))
            for b in p_standalone['banks']
            if b['owner'] == 'module:bird-af'
        ]
        self.assertEqual(bird_spans, [
            ('bird_af', 0x408C0000, 0x408C6000),
            ('bird_af_mid', 0x40974000, 0x40976000),
            ('bird_af_hi', 0x40A20000, 0x40A24000),
            ('bird_af_aux', 0x40A30000, 0x40A32000),
        ])

        # With NFP v0.5.2, those 4 banks belong to NFP prores/anamorphic/quality/video_menu:
        # full (lut-3d + bird-af) must fail fast with actionable guidance.
        with self.assertRaisesRegex(ValueError, '--disable bird-af'):
            build_plan(profile='full', with_nfp=True)

        # Disabling bird-af keeps 3D LUT + full NFP v0.5.2 cleanly.
        p_nfp_lut = build_plan(profile='full', disable=['bird-af'], with_nfp=True)
        self.assertFalse(p_nfp_lut['bird_af_enabled'])
        self.assertFalse(p_nfp_lut['bird_af_in_lut_banks'])

        # Disabling lut-3d (or using core-no-lut / bird-only) folds bird-af into
        # the freed core lut_menu/lut_core banks alongside full NFP v0.5.2.
        for prof, dis in (('bird-only', []), ('core-no-lut', []), ('full', ['lut-3d'])):
            plan = build_plan(profile=prof, disable=dis, with_nfp=True)
            self.assertTrue(plan['bird_af_enabled'])
            self.assertTrue(plan['bird_af_in_lut_banks'])
            self.assertEqual([b for b in plan['banks'] if b['owner'] == 'module:bird-af'], [])
            for b in plan['banks']:
                blo, bhi = int(b['lo'], 16), int(b['hi'], 16)
                for ulabel, ulo, uhi in NFP_V052_UNRELOCATED_BANKS:
                    self.assertFalse(
                        blo < uhi and ulo < bhi,
                        f'{b["owner"]}/{b["name"]} ({blo:#x}..{bhi:#x}) overlaps NFP v0.5.2 {ulabel} ({ulo:#x}..{uhi:#x})',
                    )
                for rel in man['relocations']:
                    if 'new_range' not in rel or rel['id'] == 'str_tables_photo_tight':
                        continue
                    rlo, rhi = int(rel['new_range'][0], 16), int(rel['new_range'][1], 16)
                    if b['owner'] == 'compat:nfp':
                        continue
                    self.assertFalse(
                        blo < rhi and rlo < bhi,
                        f'{b["owner"]}/{b["name"]} overlaps NFP relocation {rel["id"]}',
                    )

        # Standalone bird_af banks remain disjoint from hil_lab, z8area_geom, and diag_d1.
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


if __name__ == '__main__':
    unittest.main()
