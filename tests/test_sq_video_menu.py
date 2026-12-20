# SPDX-License-Identifier: GPL-3.0-only
"""Video menu layout and event checks using synthetic C3.11 data."""
import importlib.util
import mmap
import struct
import unittest
from pathlib import Path

SRC = Path(__file__).resolve().parents[1] / "modules/sq-video/src"
spec = importlib.util.spec_from_file_location("sq_tables", SRC / "gen_sq_native_tables.py")
sq = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sq)


class VideoMenuTests(unittest.TestCase):
    DESC = sq.BASE + 0x1000
    ROWS = sq.BASE + 0x2000
    EVENTS = sq.BASE + 0x3000
    PROGRAM = sq.BASE + 0x4000
    NEXT = 0x40A13708  # NFP-only event immediately after N-RAW quality

    def image(self):
        buf = mmap.mmap(-1, sq.INIT_FILE + sq.INIT_BYTES)
        self.addCleanup(buf.close)
        return buf

    def fixture(self, nfp):
        stage, final = self.image(), self.image()
        rows, events, n = sq.VIDEO_NFP if nfp else sq.VIDEO_STOCK
        struct.pack_into("<I4xQQQH", stage, sq.ram_to_file(sq.VIDEO_ORIG_DESC),
                         0x80001003, sq.VIDEO_ORIG_LAYOUT, rows, events, n)
        struct.pack_into("<Q", final, sq.ram_to_file(sq.VIDEO_DESC_PTR), self.DESC)
        struct.pack_into("<QQH", final, self.DESC - sq.BASE + 16,
                         self.ROWS, self.EVENTS, n + 1)
        first = (0x27E, 0x403B1BAC, 0, 1)
        end = (0x3BB, 0, 0, 0x68C)
        template = [first] * (sq.VIDEO_TEMPLATE_ENTRIES - 1) + [end]
        for i, kind in enumerate((0x286, 0x28B, 0x29F, 0x2AE), 1):
            template[i] = (kind, 0x403B1BA8, 0, sq.VIDEO_TEMPLATE_TARGET)
        for i, entry in enumerate(template):
            for buf in (stage, final):
                struct.pack_into("<4Q", buf, sq.VIDEO_TEMPLATE_EVENT - sq.BASE + 32*i, *entry)
        for i in range(n):
            target = self.NEXT if nfp and i == 10 else sq.VIDEO_TEMPLATE_EVENT
            for buf, r, e in ((stage, rows, events), (final, self.ROWS, self.EVENTS)):
                struct.pack_into("<I", buf, r - sq.BASE + sq.ROW_BYTES*i, 100 + i)
                struct.pack_into("<Q", buf, e - sq.BASE + 8*i, target)
        for buf in (stage, final):
            struct.pack_into("<8Q", buf, self.NEXT - sq.BASE, *first, *end)
        for i, entry in enumerate(sq.build_video_parent_event_prog(stage)):
            struct.pack_into("<4Q", final, self.PROGRAM - sq.BASE + 32*i, *entry)
        struct.pack_into("<Q", final, self.EVENTS - sq.BASE + 8*n, self.PROGRAM)
        struct.pack_into("<I", final, self.ROWS - sq.BASE + sq.ROW_BYTES*n + 24, sq.SQ_VIDEO_ITEM)
        return stage, final

    def test_both_profiles_append_one_sq_row(self):
        for nfp in (False, True):
            stage, final = self.fixture(nfp)
            sq.verify_video_parent(final, stage, nfp)
            with self.assertRaisesRegex(ValueError, "disagrees"):
                sq.verify_video_parent(final, stage, not nfp)

    def test_nfp_table_in_plain_image(self):
        stage, _ = self.fixture(False)
        _, wrong = self.fixture(True)
        with self.assertRaisesRegex(ValueError, "46 rows, expected 45"):
            sq.verify_video_parent(wrong, stage, False)

    def test_invalid_event_after_raw_quality(self):
        stage, final = self.fixture(True)
        struct.pack_into("<Q", final, self.NEXT - sq.BASE, 0)
        with self.assertRaisesRegex(ValueError, "row 10: invalid first event"):
            sq.verify_video_parent(final, stage, True)

    def test_stale_pointer_even_if_event_is_valid(self):
        stage, final = self.fixture(False)
        struct.pack_into("<Q", final, self.EVENTS - sq.BASE + 8*10, self.NEXT)
        with self.assertRaisesRegex(ValueError, "event pointers"):
            sq.verify_video_parent(final, stage, False)

    def test_bad_terminator(self):
        stage, final = self.fixture(True)
        struct.pack_into("<Q", final, self.NEXT - sq.BASE + 56, 0)
        with self.assertRaisesRegex(ValueError, "row 10: bad event terminator"):
            sq.verify_video_parent(final, stage, True)
