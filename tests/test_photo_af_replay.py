#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Comprehensive pytest suite for Phase 2 z8_photo_af_replay.py and z8_diag_decode.py integration."""

from __future__ import annotations

import csv
import json
import re
import struct
import subprocess
import sys
import zlib
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

import pytest

REPO_ROOT = Path(__file__).resolve().parents[1]
TOOLS_DIR = REPO_ROOT / "tools"
sys.path.insert(0, str(TOOLS_DIR))

import z8_diag_decode as dec  # noqa: E402
import z8_photo_af_replay as rep  # noqa: E402


# =============================================================================
# Synthetic Binary / CSV / JPEG / Nikon NEF Builders
# =============================================================================


def pack_file_hdr(
    file_slot: int,
    file_gen: int,
    boot_seq: int = 1,
    build_id: int = 0x05BDE1A3,
    magic: bytes = b"ZSHF",
    version: int = 1,
) -> bytes:
    return rep.STRUCT_FILE_HDR.pack(magic, version, file_slot, file_gen, boot_seq, build_id, 0, 0, 0)


def pack_trk_frame(
    frame_id: int,
    uptime_ms: int,
    *,
    trk_flags: int = rep.TRK_FLAG_IN_FOCUS,
    gyro_state: int = 3,
    subj_mode: int = 5,
    af_area_low8: int = 0x11,
    stock_gid: int = 10,
    final_gid: int = 12,
    stock_part: int = 5,
    final_part: int = 7,
    pri_conf: int = 920,
    det: Tuple[int, int, int, int] = (192, 128, 60, 48),
    trk: Tuple[int, int, int, int] = (193, 127, 58, 46),
    pred: Tuple[int, int, int, int] = (195, 126, 58, 46),
    pre: Tuple[int, int, int, int] = (192, 128, 60, 48),
    post: Tuple[int, int, int, int] = (194, 125, 42, 36),
    near_bin: int = 8,
    far_bin: int = 21,
    bin_gap: int = 13,
    pos_src_mode: int = 0,
    depth_near_sat: int = 2,
    depth_far_sat: int = 0,
    det_age: int = 0,
    trk_age: int = 4,
    bias_x_q8: int = 64,
    bias_y_q8: int = -32,
    l4: Tuple[int, int, int, int] = (4160, 2700, 900, 760),
    vip_id: int = 2,
    bird_fsm: int = 4,
    c2_kind: int = 1,
    vip_score_q15: int = 24576,
    c2_zoom_q8: int = 512,
    c2_conf: int = 880,
    src_valid_mask: int = 0x1F,
    l4_sel: int = 1,
    l4_flags: int = 2,
    cv_w: int = 384,
    cv_h: int = 256,
    b1_ext_flags16: int = 0x0045,
) -> bytes:
    bird_c2_pack = (bird_fsm & 0x0F) | ((c2_kind & 0x0F) << 4)
    l4_sel_flags = (l4_sel & 0x0F) | ((l4_flags & 0x0F) << 4)
    raw = rep.STRUCT_TRK_FRAME.pack(
        frame_id,
        uptime_ms,
        trk_flags,
        gyro_state,
        subj_mode,
        af_area_low8,
        stock_gid,
        final_gid,
        stock_part,
        final_part,
        pri_conf,
        *det,
        *trk,
        *pred,
        *pre,
        *post,
        near_bin,
        far_bin,
        bin_gap,
        pos_src_mode,
        depth_near_sat,
        depth_far_sat,
        det_age,
        trk_age,
        bias_x_q8,
        bias_y_q8,
        *l4,
        vip_id,
        bird_c2_pack,
        vip_score_q15,
        c2_zoom_q8,
        c2_conf,
        src_valid_mask,
        l4_sel_flags,
        cv_w,
        cv_h,
        b1_ext_flags16,
    )
    assert len(raw) == 96
    return raw


def pack_chunk(
    shot_seq: int,
    boot_seq: int,
    shot_ts_ms: int,
    anchor_frame_id: int,
    window_lo_ms: int,
    window_hi_ms: int,
    dcf_stem: str,
    frames_bytes: Sequence[bytes],
    *,
    file_id: int = 1001,
    file_mask: int = 0x0B,  # JPG + NEF + CARD_A
    integrity_flags: int = 0,
    af_area_low8: int = 0x11,
    focus_mode: int = 2,
    subj_mode: int = 5,
    shutter_flags: int = 0x07,  # in_focus + sw1 + sw2
    c64_slot: int = 12,
    hdf_style: int = 1,
    hdf_level: int = 2,
    grain_size: int = 2,
    grain_intensity: int = 5,
    recipe_flags: int = 0x2F,  # fs_on, lut_still, raw_apply, lp_on, xm6
    film_style: int = 3,
    open_dt_ms: int = 42,
) -> bytes:
    dcf_b = dcf_stem.encode("ascii")[:12].ljust(12, b"\x00")
    focus_subj = (focus_mode & 0x0F) | ((subj_mode & 0x0F) << 4)
    hdf_pack = ((hdf_style & 0x0F) << 4) | (hdf_level & 0x0F)
    grain_pack = ((grain_size & 0x03) << 6) | (grain_intensity & 0x3F)
    payload = b"".join(frames_bytes)

    hdr_no_crc = rep.STRUCT_CHUNK_HDR.pack(
        b"ZSHC",
        1,
        len(frames_bytes),
        shot_seq,
        boot_seq,
        shot_ts_ms,
        anchor_frame_id,
        window_lo_ms,
        window_hi_ms,
        dcf_b,
        file_id,
        file_mask,
        integrity_flags,
        af_area_low8,
        focus_subj,
        shutter_flags,
        c64_slot,
        hdf_pack,
        grain_pack,
        recipe_flags,
        film_style,
        open_dt_ms,
        0,
    )
    crc = zlib.crc32(hdr_no_crc[0x08:0x3C] + payload) & 0xFFFFFFFF
    hdr = hdr_no_crc[:0x3C] + struct.pack("<I", crc)
    assert len(hdr) == 64
    return hdr + payload


def make_synthetic_jpeg(width: int, height: int, orientation: int = 1, pad_bytes: int = 64) -> bytes:
    """Build a minimal valid JPEG byte stream with EXIF orientation + SOF0 + SOS + EOI."""
    # APP1 Exif TIFF header (little-endian) with 1 tag: Orientation (0x0112)
    tiff = (
        b"II\x2A\x00"
        + struct.pack("<I", 8)
        + struct.pack("<H", 1)
        + struct.pack("<HHII", 0x0112, 3, 1, orientation)
        + struct.pack("<I", 0)
    )
    app1_body = b"Exif\x00\x00" + tiff
    app1 = b"\xFF\xE1" + struct.pack(">H", len(app1_body) + 2) + app1_body

    # SOF0: precision(1)=8, height(2), width(2), components(1)=3, 3*3 component bytes
    sof0_body = struct.pack(">BHHB", 8, height, width, 3) + b"\x01\x11\x00\x02\x11\x01\x03\x11\x01"
    sof0 = b"\xFF\xC0" + struct.pack(">H", len(sof0_body) + 2) + sof0_body

    # SOS + entropy payload + EOI
    sos_body = b"\x03\x01\x00\x02\x11\x03\x11\x00\x3F\x00"
    sos = b"\xFF\xDA" + struct.pack(">H", len(sos_body) + 2) + sos_body
    entropy = bytes([0xAA] * pad_bytes)
    return b"\xFF\xD8" + app1 + sof0 + sos + entropy + b"\xFF\xD9"


def make_synthetic_nef(
    thumb_jpeg: bytes,
    full_jpeg: bytes,
    endian: str = "<",
    orientation: int = 6,
) -> bytes:
    """Build a minimal synthetic Nikon .NEF (TIFF with IFD0 -> SubIFDs[0,1] JpgFromRaw)."""
    magic = b"II\x2A\x00" if endian == "<" else b"MM\x00\x2A"
    # Layout:
    #   0x000: TIFF header (8 B), ifd0 @ 8
    #   0x008: IFD0 (2 + 2*12 + 4 = 30 B): Orientation(0x0112), SubIFDs(0x014A, count=2 -> array @ 0x030)
    #   0x030: SubIFDs array (8 B): [sub0_off=0x040, sub1_off=0x070]
    #   0x040: SubIFD0 (2 + 2*12 + 4 = 30 B): small thumbnail (0x0201, 0x0202)
    #   0x070: SubIFD1 (2 + 2*12 + 4 = 30 B): full JpgFromRaw (0x0201, 0x0202)
    #   0x100: thumb_jpeg
    #   aligned after thumb: full_jpeg
    sub_arr_off = 0x30
    sub0_off = 0x40
    sub1_off = 0x70
    thumb_off = 0x100
    full_off = thumb_off + len(thumb_jpeg) + 16

    buf = bytearray(full_off + len(full_jpeg))
    buf[0:4] = magic
    struct.pack_into(endian + "I", buf, 4, 8)

    # IFD0: 2 entries
    struct.pack_into(endian + "H", buf, 8, 2)
    # Entry 0: Orientation (0x0112, SHORT=3, cnt=1, value inline)
    struct.pack_into(endian + "HHI", buf, 10, 0x0112, 3, 1)
    struct.pack_into(endian + "H", buf, 18, orientation)
    # Entry 1: SubIFDs (0x014A, LONG=4, cnt=2, offset=sub_arr_off)
    struct.pack_into(endian + "HHII", buf, 22, 0x014A, 4, 2, sub_arr_off)
    struct.pack_into(endian + "I", buf, 34, 0)  # NextIFD = 0

    struct.pack_into(endian + "II", buf, sub_arr_off, sub0_off, sub1_off)

    def write_jpg_ifd(off: int, j_off: int, j_len: int) -> None:
        struct.pack_into(endian + "H", buf, off, 2)
        struct.pack_into(endian + "HHII", buf, off + 2, 0x0201, 4, 1, j_off)
        struct.pack_into(endian + "HHII", buf, off + 14, 0x0202, 4, 1, j_len)
        struct.pack_into(endian + "I", buf, off + 26, 0)

    write_jpg_ifd(sub0_off, thumb_off, len(thumb_jpeg))
    write_jpg_ifd(sub1_off, full_off, len(full_jpeg))

    buf[thumb_off : thumb_off + len(thumb_jpeg)] = thumb_jpeg
    buf[full_off : full_off + len(full_jpeg)] = full_jpeg
    return bytes(buf)


# =============================================================================
# 1. Binary Parsing, Zero-Padded Tail, CRC32 & Truncation Tests
# =============================================================================


def test_binary_parse_exact_fields_and_zero_tail() -> None:
    fr = pack_trk_frame(
        frame_id=500,
        uptime_ms=123456,
        trk_flags=rep.TRK_FLAG_IN_FOCUS | rep.TRK_FLAG_B1_MUTATED | rep.TRK_FLAG_DEPTH_SHRUNK,
        gyro_state=2,
        subj_mode=5,
        af_area_low8=0x11,
        stock_gid=3,
        final_gid=7,
        stock_part=5,
        final_part=7,
        pri_conf=985,
        near_bin=6,
        far_bin=19,
        bin_gap=13,
        pos_src_mode=1,
        l4=(4128, 2752, 820, 640),
        vip_id=1,
        bird_fsm=4,
        c2_kind=1,
        vip_score_q15=16384,
        c2_zoom_q8=384,
        c2_conf=777,
        src_valid_mask=0x1F,
        l4_sel=2,
        l4_flags=5,
        cv_w=384,
        cv_h=256,
        b1_ext_flags16=0x1234,
    )
    chunk = pack_chunk(
        shot_seq=1,
        boot_seq=4,
        shot_ts_ms=123456,
        anchor_frame_id=500,
        window_lo_ms=121956,
        window_hi_ms=123956,
        dcf_stem="DSC_9815",
        frames_bytes=[fr],
        file_id=9815,
        file_mask=0x2B,  # JPG + NEF + CARD_A + MP02
        integrity_flags=0x01,  # TRACE_GAP
        c64_slot=14,
        hdf_style=2,
        hdf_level=3,
        grain_size=3,
        grain_intensity=12,
        recipe_flags=0x3F,
        film_style=5,
        open_dt_ms=37,
    )
    # Pad with zero tail up to 4096 B (simulating partially filled 1 MiB file)
    raw = pack_file_hdr(file_slot=0, file_gen=1, boot_seq=4) + chunk + b"\x00" * 4096

    pf = rep.parse_shots_bin_bytes(raw, "SHOTS_00.BIN")
    assert pf["valid_header"] is True
    assert pf["clean_eof"] is True
    assert pf["corrupt_chunks"] == 0
    assert pf["errors"] == []
    assert len(pf["chunks"]) == 1

    ch = pf["chunks"][0]
    assert ch["dcf_stem"] == "DSC_9815"
    assert ch["file_id"] == 9815
    assert ch["files"] == ["JPG", "NEF", "MP02"]
    assert ch["cards"] == ["A"]
    assert ch["integrity_flag_names"] == ["TRACE_GAP"]
    assert ch["open_dt_ms"] == 37
    assert ch["recipe"]["af_area_low8"] == 0x11
    assert ch["recipe"]["focus_mode_name"] == "AF-C"
    assert ch["recipe"]["subj_mode_name"] == "BIRD"
    assert ch["recipe"]["c64_slot"] == 14
    assert ch["recipe"]["hdf_style_name"] == "DREAMY"
    assert ch["recipe"]["hdf_level"] == 3
    assert ch["recipe"]["grain_size_name"] == "LARGE"
    assert ch["recipe"]["grain_intensity"] == 12
    assert ch["recipe"]["fs_on"] is True and ch["recipe"]["lut_still"] is True
    assert ch["recipe"]["raw_apply"] is True and ch["recipe"]["lp_on"] is True
    assert ch["recipe"]["mp02"] is True and ch["recipe"]["xm6"] is True

    f0 = ch["frames"][0]
    assert f0["frame_id"] == 500
    assert f0["in_focus"] is True
    assert f0["b1_mutated"] is True
    assert f0["depth_shrunk"] is True
    assert f0["pos_src_name"] == "DET"
    assert f0["l4_box"] == {"cx": 4128, "cy": 2752, "w": 820, "h": 640}
    assert f0["near_bin"] == 6 and f0["far_bin"] == 19 and f0["bin_gap"] == 13
    assert f0["vip_id"] == 1 and f0["vip_score"] == 0.5
    assert f0["bird_fsm_name"] == "TRACK_EYE"
    assert f0["c2_zoom"] == 1.5 and f0["c2_conf"] == 777
    assert f0["l4_sel"] == 2 and f0["l4_flags"] == 5
    assert f0["b1_ext_flags16"] == 0x1234


def test_crc32_corruption_in_header_and_payload() -> None:
    fr1 = pack_trk_frame(10, 10000)
    fr2 = pack_trk_frame(20, 20000)
    c1 = pack_chunk(1, 1, 10000, 10, 8500, 10500, "DSC_0001", [fr1])
    c2 = bytearray(pack_chunk(2, 1, 20000, 20, 18500, 20500, "DSC_0002", [fr2]))

    # Case A: Flip a bit in chunk 2's header [0x08:0x3C] (e.g. dcf_stem @ +0x20)
    c2_hdr_bad = bytearray(c2)
    c2_hdr_bad[0x22] ^= 0x01
    raw_a = pack_file_hdr(0, 1) + c1 + bytes(c2_hdr_bad)
    pa = rep.parse_shots_bin_bytes(raw_a, "SHOTS_00.BIN")
    assert len(pa["chunks"]) == 1  # chunk 1 preserved!
    assert pa["chunks"][0]["dcf_stem"] == "DSC_0001"
    assert pa["corrupt_chunks"] == 1
    assert pa["clean_eof"] is False
    assert any("CRC32 mismatch" in e for e in pa["errors"])

    # Case B: Flip a bit inside chunk 2's 96-byte frame payload
    c2_pay_bad = bytearray(c2)
    c2_pay_bad[64 + 24] ^= 0x80
    raw_b = pack_file_hdr(0, 1) + c1 + bytes(c2_pay_bad)
    pb = rep.parse_shots_bin_bytes(raw_b, "SHOTS_00.BIN")
    assert len(pb["chunks"]) == 1
    assert pb["corrupt_chunks"] == 1
    assert any("CRC32 mismatch" in e for e in pb["errors"])

    # Case C: Truncated chunk
    raw_c = pack_file_hdr(0, 1) + c1 + bytes(c2[:-10])
    pc = rep.parse_shots_bin_bytes(raw_c, "SHOTS_00.BIN")
    assert len(pc["chunks"]) == 1
    assert pc["corrupt_chunks"] == 1
    assert any("truncated" in e for e in pc["errors"])


# =============================================================================
# 2. 4-File file_gen Rotation Ordering & 20 fps Burst Reconstruction
# =============================================================================


def test_four_file_rotation_and_20fps_burst_reconstruction(tmp_path: Path) -> None:
    """Verify 4-file file_gen ordering AND 20 fps 10-shot burst deduplication reconstruction.

    At 30 Hz (~33.33 ms/frame), a 2.0 s window [-1500..+500 ms] has 60 frames.
    In a 20 fps burst (+50 ms per shot):
      - Shot 1 stores all 60 frames in [t0-1500 .. t0+500].
      - Shots 2..10 ONLY store the 1-2 newly arrived frames beyond previous window_hi_ms!
      - The burst spans across rotated files SHOTS_03.BIN (gen=4) -> SHOTS_00.BIN (gen=5).
      - Also verify SHOTS_01.BIN (gen=2) and SHOTS_02.BIN (gen=3) from an earlier boot_seq
        with overlapping uptime_ms do NOT contaminate boot_seq=2's burst!
    """
    diag_dir = tmp_path / "FWEXT" / "DIAG"
    diag_dir.mkdir(parents=True)

    # Earlier boot_seq=1 in SHOTS_01 (gen=2) and SHOTS_02 (gen=3) with same uptime range!
    old_fr1 = pack_trk_frame(1, 10000, l4=(1000, 1000, 200, 200))
    old_c1 = pack_chunk(1, 1, 10000, 1, 8500, 10500, "DSC_0100", [old_fr1])
    (diag_dir / "SHOTS_01.BIN").write_bytes(pack_file_hdr(1, file_gen=2, boot_seq=1) + old_c1)

    old_fr2 = pack_trk_frame(2, 12000, l4=(1200, 1200, 220, 220))
    old_c2 = pack_chunk(2, 1, 12000, 2, 10500, 12500, "DSC_0101", [old_fr2])
    (diag_dir / "SHOTS_02.BIN").write_bytes(pack_file_hdr(2, file_gen=3, boot_seq=1) + old_c2)

    # Generate continuous 30 Hz timeline for boot_seq=2 spanning 8500..11500 ms:
    # Exact 60 frames per 2000 ms window using step_ms = 2000 / 60 (~33.333 ms)
    t_start = 8500
    all_frames: List[Tuple[int, int, bytes]] = []  # (frame_id, uptime_ms, bytes)
    for idx in range(90):
        fid = 1000 + idx
        # Use exact integer millisecond timestamps every ~33.333 ms (3 frames per 100 ms -> exact 60 frames per 2000 ms!)
        ts = t_start + (idx * 100) // 3
        cx = 100 + idx
        fr_b = pack_trk_frame(
            frame_id=fid,
            uptime_ms=ts,
            det=(cx, 128, 40, 40),
            trk=(cx, 128, 40, 40),
            l4=(cx * 20, 2752, 600, 600),
        )
        all_frames.append((fid, ts, fr_b))

    # Build 10 shots at 20 fps (50 ms spacing): shot_ts_ms = 10000, 10050, ..., 10450
    # Window for shot k: [shot_ts - 1500 .. shot_ts + 499] -> spans exactly 2000 ms -> 60 frames!
    chunks_gen4: List[bytes] = []
    chunks_gen5: List[bytes] = []
    last_written_ts = -1

    for k in range(1, 11):
        shot_ts = 10000 + (k - 1) * 50
        win_lo = shot_ts - 1500
        win_hi = shot_ts + 499
        window_frames = [(fid, ts, fb) for (fid, ts, fb) in all_frames if win_lo <= ts <= win_hi]
        assert len(window_frames) == 60, f"expected 60 frames in window for shot {k}, got {len(window_frames)}"

        # Anchor is closest frame to shot_ts
        anchor_fid = min(window_frames, key=lambda x: abs(x[1] - shot_ts))[0]

        # Firmware burst deduplication: only write frames strictly newer than last_written_ts!
        new_frames = [fb for (_fid, ts, fb) in window_frames if ts > last_written_ts]
        last_written_ts = window_frames[-1][1]
        if k == 1:
            assert len(new_frames) == 60
        else:
            assert 1 <= len(new_frames) <= 2  # ~1.5 frames per 50 ms at 30 Hz!

        ch = pack_chunk(
            shot_seq=k,
            boot_seq=2,
            shot_ts_ms=shot_ts,
            anchor_frame_id=anchor_fid,
            window_lo_ms=win_lo,
            window_hi_ms=win_hi,
            dcf_stem=f"DSC_{9800 + k}",
            frames_bytes=new_frames,
            file_id=9800 + k,
        )
        if k <= 5:
            chunks_gen4.append(ch)
        else:
            chunks_gen5.append(ch)

    # Write rotated slots: SHOTS_03.BIN has gen=4, SHOTS_00.BIN wraps around with gen=5!
    (diag_dir / "SHOTS_03.BIN").write_bytes(pack_file_hdr(3, file_gen=4, boot_seq=2) + b"".join(chunks_gen4))
    (diag_dir / "SHOTS_00.BIN").write_bytes(pack_file_hdr(0, file_gen=5, boot_seq=2) + b"".join(chunks_gen5))

    ds = rep.load_replay_dataset(diag_dir)
    assert ds["summary"]["integrity_ok"] is True
    assert ds["summary"]["chunks_verified"] == 12
    assert ds["summary"]["chunks_corrupt"] == 0

    # Verify strict 4-file rotation ordering by file_gen (2, 3, 4, 5 -> slots 1, 2, 3, 0)
    gens = [(f["file_gen"], f["file_slot"]) for f in ds["shots_files"]]
    assert gens == [(2, 1), (3, 2), (4, 3), (5, 0)]

    # Verify boot_seq=2 Shots 1..10 EACH reconstruct their full 60-frame trajectory!
    boot2_shots = [s for s in ds["shots"] if s["boot_seq"] == 2]
    assert len(boot2_shots) == 10
    assert ds["summary"]["burst_reconstructed_shots"] == 9  # Shots 2..10

    for idx, s in enumerate(boot2_shots, start=1):
        assert s["dcf_stem"] == f"DSC_{9800 + idx}"
        assert s["reconstructed_frame_count"] == 60
        if idx == 1:
            assert s["stored_frame_count"] == 60
            assert s["reconstructed_from_burst"] is False
        else:
            assert 1 <= s["stored_frame_count"] <= 2
            assert s["reconstructed_from_burst"] is True
        # Ensure boot_seq=1's frame (frame_id=1) never leaked into boot_seq=2!
        assert all(fr["frame_id"] >= 1000 for fr in s["frames"])
        # Ensure timestamps are strictly monotonic and span ~[-1500..+500]
        dts = [fr["dt_ms"] for fr in s["frames"]]
        assert dts == sorted(dts)
        assert dts[0] <= -1460 and dts[-1] >= 460
        assert s["anchor_frame"]["frame_id"] == s["anchor_frame_id"]


# =============================================================================
# 3. Strict src_valid_mask Gating (Zero Stale Values)
# =============================================================================


def test_src_valid_mask_missing_sources_no_stale_values() -> None:
    # Pack non-zero values into EVERY field, then test src_valid_mask == 0x00 and individual bits
    raw_zero = pack_trk_frame(
        frame_id=42,
        uptime_ms=5000,
        trk_flags=0xFF,
        src_valid_mask=0x00,
    )
    f0 = rep.parse_trk_frame(raw_zero)
    assert f0["src_valid_names"] == []
    # AFT1 gated
    assert f0["in_focus"] is None
    assert f0["subj_mode"] is None
    assert f0["af_area_low8"] is None
    # L2T1 gated
    assert f0["det_box"] is None
    assert f0["trk_box"] is None
    assert f0["pred_box"] is None
    assert f0["pre_box"] is None
    assert f0["post_box"] is None
    assert f0["pos_src_mode"] is None
    assert f0["stock_gid"] is None and f0["final_gid"] is None
    assert f0["gyro_state"] is None
    # AFX_B1 gated
    assert f0["vip_id"] is None and f0["vip_score"] is None
    assert f0["bird_fsm"] is None and f0["c2_zoom"] is None and f0["c2_conf"] is None
    # AFX_L4 gated
    assert f0["l4_box"] is None and f0["l4_sel"] is None
    # PDAF_DEPTH gated
    assert f0["near_bin"] is None and f0["far_bin"] is None and f0["bin_gap"] is None

    # Now enable ONLY AFX_L4 + AFT1 -> L4 and in_focus appear, L2T1/B1/PDAF remain None!
    raw_partial = pack_trk_frame(
        frame_id=43,
        uptime_ms=5033,
        trk_flags=rep.TRK_FLAG_IN_FOCUS,
        src_valid_mask=rep.SRC_VALID_AFT1 | rep.SRC_VALID_AFX_L4,
    )
    fp = rep.parse_trk_frame(raw_partial)
    assert fp["in_focus"] is True
    assert fp["l4_box"] == {"cx": 4160, "cy": 2700, "w": 900, "h": 760}
    assert fp["det_box"] is None
    assert fp["vip_id"] is None
    assert fp["near_bin"] is None


# =============================================================================
# 4. 95-Minute+ Uptime Formatting & Long-Session Delta Math
# =============================================================================


def test_long_uptime_95_minutes_plus() -> None:
    uptime_95m = 95 * 60 * 1000 + 12345  # 5,712,345 ms = 01:35:12.345
    assert rep.format_uptime_ms(uptime_95m) == "01:35:12.345"
    assert rep.format_uptime_ms(100 * 3600 * 1000 + 7) == "100:00:00.007"

    fr_pre = pack_trk_frame(9001, uptime_95m - 1500)
    fr_at = pack_trk_frame(9046, uptime_95m)
    fr_post = pack_trk_frame(9061, uptime_95m + 500)
    ch = pack_chunk(
        shot_seq=77,
        boot_seq=1,
        shot_ts_ms=uptime_95m,
        anchor_frame_id=9046,
        window_lo_ms=uptime_95m - 1500,
        window_hi_ms=uptime_95m + 500,
        dcf_stem="DSC_9995",
        frames_bytes=[fr_pre, fr_at, fr_post],
    )
    raw = pack_file_hdr(0, 1) + ch
    pf = rep.parse_shots_bin_bytes(raw)
    assert pf["chunks"][0]["shot_ts_fmt"] == "01:35:12.345"
    assert pf["chunks"][0]["frames"][0]["uptime_fmt"] == "01:35:10.845"
    assert pf["chunks"][0]["frames"][2]["uptime_fmt"] == "01:35:12.845"


# =============================================================================
# 5. Pure-Python .JPG & Nikon .NEF Embedded Preview Extraction
# =============================================================================


@pytest.mark.parametrize("endian", ["<", ">"])
def test_pure_python_nef_tiff_ifd_preview_extraction(tmp_path: Path, endian: str) -> None:
    thumb = make_synthetic_jpeg(160, 120, orientation=1, pad_bytes=32)
    full = make_synthetic_jpeg(8256, 5504, orientation=1, pad_bytes=512)
    assert len(full) > len(thumb)

    nef_bytes = make_synthetic_nef(thumb, full, endian=endian, orientation=6)
    nef_path = tmp_path / f"DSC_9815_{'le' if endian == '<' else 'be'}.NEF"
    nef_path.write_bytes(nef_bytes)

    res = rep.extract_preview_jpeg(nef_path)
    assert res["source"] == "nef_ifd"
    assert res["jpeg_bytes"] == full
    assert res["width"] == 8256
    assert res["height"] == 5504
    assert res["orientation"] == 6

    # Direct JPG test
    jpg_path = tmp_path / "DSC_9815.JPG"
    jpg_path.write_bytes(make_synthetic_jpeg(5400, 3600, orientation=8, pad_bytes=128))
    jres = rep.extract_preview_jpeg(jpg_path)
    assert jres["source"] == "jpg"
    assert jres["width"] == 5400 and jres["height"] == 3600 and jres["orientation"] == 8


def test_nef_soi_fallback_when_no_ifd_tags(tmp_path: Path) -> None:
    small = make_synthetic_jpeg(320, 240, pad_bytes=128)
    big = make_synthetic_jpeg(1620, 1080, pad_bytes=400)
    blob = b"NON_TIFF_RAW_WRAPPER" + b"\x00" * 32 + small + b"\x11" * 24 + big + b"\x00" * 16
    p = tmp_path / "FALLBACK.NEF"
    p.write_bytes(blob)

    res = rep.extract_preview_jpeg(p)
    assert res["source"] == "nef_scan"
    assert res["jpeg_bytes"] == big
    assert res["width"] == 1620 and res["height"] == 1080


# =============================================================================
# 6. Offline HTML Generation (0 External URLs, Valid JSON, Disclaimer, Mode 2)
# =============================================================================


def test_html_generation_offline_json_disclaimer_and_mode2(tmp_path: Path) -> None:
    diag_dir = tmp_path / "FWEXT" / "DIAG"
    photos_dir = tmp_path / "DCIM" / "100NCZ_8"
    diag_dir.mkdir(parents=True)
    photos_dir.mkdir(parents=True)

    # Create a synthetic .NEF photo matching DSC_9815
    full_jpg = make_synthetic_jpeg(8256, 5504, pad_bytes=300)
    thumb_jpg = make_synthetic_jpeg(160, 120, pad_bytes=40)
    (photos_dir / "DSC_9815.NEF").write_bytes(make_synthetic_nef(thumb_jpg, full_jpg))

    fr1 = pack_trk_frame(100, 50000 - 33, trk_flags=rep.TRK_FLAG_IN_FOCUS)
    fr2 = pack_trk_frame(101, 50000, trk_flags=rep.TRK_FLAG_IN_FOCUS | rep.TRK_FLAG_B1_MUTATED)
    # Include a second shot with </script> attempt in stem to verify safe JSON escaping
    ch1 = pack_chunk(1, 1, 50000, 101, 48500, 50500, "DSC_9815", [fr1, fr2])
    ch2 = pack_chunk(2, 1, 51000, 101, 49500, 51500, "</script>X", [fr2])
    (diag_dir / "SHOTS_00.BIN").write_bytes(pack_file_hdr(0, 1) + ch1 + ch2)

    out_html = tmp_path / "replay.html"
    out_json = tmp_path / "replay.json"
    proc = subprocess.run(
        [
            sys.executable,
            str(TOOLS_DIR / "z8_photo_af_replay.py"),
            str(diag_dir),
            "--photos-dir",
            str(photos_dir),
            "--html",
            str(out_html),
            "--json",
            str(out_json),
        ],
        capture_output=True,
        text=True,
    )
    assert proc.returncode == 0, proc.stderr
    assert "DSC_9815" in proc.stdout

    html_text = out_html.read_text(encoding="utf-8")
    # 0 external URLs!
    assert "http://" not in html_text
    assert "https://" not in html_text
    # Optical/focus disclaimer present!
    assert "0x0A037DBED0" in html_text
    assert "AFT1" in html_text
    assert "NOT a guarantee" in html_text

    # Extract and parse embedded JSON cleanly
    m = re.search(
        r'<script id="replay-data" type="application/json">(.*?)</script>',
        html_text,
        flags=re.DOTALL,
    )
    assert m is not None
    embedded = json.loads(m.group(1))
    assert len(embedded["shots"]) == 2
    assert embedded["shots"][0]["dcf_stem"] == "DSC_9815"
    assert embedded["shots"][0]["photo"] is not None
    assert embedded["shots"][0]["photo"]["data_url"].startswith("data:image/jpeg;base64,")
    assert embedded["shots"][0]["photo"]["source"] == "nef_ifd"
    assert embedded["shots"][1]["dcf_stem"] == "</script>X"

    # Also validate --json output file
    parsed_json = json.loads(out_json.read_text(encoding="utf-8"))
    assert parsed_json["summary"]["shot_count"] == 2


# =============================================================================
# 7. SHOT_IDX.CSV & z8_diag_decode.py Integration + Header/Privacy Hygiene
# =============================================================================


def test_shot_idx_csv_and_z8_diag_decode_integration(tmp_path: Path) -> None:
    diag_dir = tmp_path / "FWEXT" / "DIAG"
    diag_dir.mkdir(parents=True)

    fr1 = pack_trk_frame(200, 30000)
    fr2 = pack_trk_frame(201, 30033)
    ch1 = pack_chunk(1, 3, 30000, 200, 28500, 30500, "DSC_4001", [fr1, fr2], integrity_flags=0)
    ch2 = pack_chunk(
        2,
        3,
        30050,
        201,
        28550,
        30550,
        "",
        [pack_trk_frame(202, 30540)],
        file_id=0,
        integrity_flags=0x11,  # TRACE_GAP | UNPAIRED_OPEN
    )
    (diag_dir / "SHOTS_00.BIN").write_bytes(pack_file_hdr(0, 1, boot_seq=3) + ch1 + ch2)

    csv_path = diag_dir / "SHOT_IDX.CSV"
    with csv_path.open("w", encoding="utf-8", newline="") as fp:
        writer = csv.writer(fp)
        writer.writerow(rep.CSV_EXPECTED_COLUMNS)
        writer.writerow([
            3, 1, 30000, "DSC_4001", "JPG+NEF", "A", 4001, 35, 200,
            "0x8011", "AF-C", "BIRD", 1, "TRK", 12, "BIRD_EYE",
            4160, 2700, 900, 760, 0, 8, 21, 13, 2, "0.750", "TRACK_EYE",
            200, 880, 12, 3, "CLASSIC:2", "MEDIUM:5", 1, 1, 1, 0, 32, 2, "OK",
        ])
        writer.writerow([
            3, 2, 30050, "", "", "", 0, 0, 201,
            "0x8011", "AF-C", "BIRD", 1, "TRK", 12, "BIRD_EYE",
            4160, 2700, 900, 760, 0, 8, 21, 13, -1, "", "TRACK_EYE",
            200, 880, 12, 3, "OFF", "OFF", 0, 0, 0, 0, 288, 1, "TRACE_GAP|UNPAIRED_OPEN",
        ])

    # Run z8_diag_decode.analyze_path on parent FWEXT directory
    report = dec.analyze_path(tmp_path / "FWEXT")
    pr = report["photo_replay"]
    assert pr is not None
    assert pr["present"] is True
    assert pr["shot_count"] == 2
    assert pr["paired_count"] == 1
    assert pr["unpaired_count"] == 1
    assert pr["chunks_verified"] == 2
    assert pr["chunks_corrupt"] == 0
    assert pr["burst_reconstructed_shots"] == 1
    assert pr["integrity_flag_counts"]["TRACE_GAP"] == 1
    assert pr["integrity_flag_counts"]["UNPAIRED_OPEN"] == 1

    txt = dec.format_text_report(report)
    assert "照片联动轨迹摘要" in txt
    assert "已配对=1, 未配对=1" in txt
    assert "TRACE_GAP=1" in txt


def test_c2_kind_ani_c2_and_b1_ext_flags_all_8_bits() -> None:
    expected_kinds = {0: "NONE", 1: "BIRD_C2", 2: "FACE_C2", 3: "M1_AUTO", 4: "ANI_C2"}
    for kind_id, kind_name in expected_kinds.items():
        raw = pack_trk_frame(100 + kind_id, 1000 + kind_id * 33, c2_kind=kind_id)
        fr = rep.parse_trk_frame(raw)
        assert fr["c2_kind"] == kind_id
        assert fr["c2_kind_name"] == kind_name

    # Verify each of the 8 high-byte Z8_DIAG_B1EXT_* bits individually (including new bits 4..7)
    bit_names = [
        (0, "VIP_LOCKED"),
        (1, "L5_EYE"),
        (2, "BIRD_ASYM"),
        (3, "C2_ACTIVE"),
        (4, "C2_ZOOM"),
        (5, "RESCUE_OR_HOLD"),
        (6, "POL_GUARD"),
        (7, "CVT_ACTIVE"),
    ]
    for bit, name in bit_names:
        flags16 = ((1 << bit) << 8) | 0x005A
        raw = pack_trk_frame(200 + bit, 2000 + bit * 33, c2_kind=4, b1_ext_flags16=flags16)
        fr = rep.parse_trk_frame(raw)
        assert fr["b1_ext_flags16"] == flags16
        assert fr["b1_ext_flags"] == (1 << bit)
        assert fr["b1_ext_flag_names"] == [name]
        assert rep.decode_b1_ext_flags(flags16) == [name]

    # All 8 high-byte bits set simultaneously
    raw_all = pack_trk_frame(300, 3000, c2_kind=4, b1_ext_flags16=0xFF12)
    fr_all = rep.parse_trk_frame(raw_all)
    assert fr_all["c2_kind_name"] == "ANI_C2"
    assert fr_all["b1_ext_flags"] == 0xFF
    assert fr_all["b1_ext_flag_names"] == [name for _, name in bit_names]

    # Strict src_valid_mask gating when AFX_B1 is absent
    raw_no_b1 = pack_trk_frame(
        301,
        3033,
        c2_kind=4,
        b1_ext_flags16=0xFF12,
        src_valid_mask=rep.SRC_VALID_L2T1 | rep.SRC_VALID_AFT1,
    )
    fr_no_b1 = rep.parse_trk_frame(raw_no_b1)
    assert fr_no_b1["b1_ext_flags16"] is None
    assert fr_no_b1["b1_ext_flags"] is None
    assert fr_no_b1["b1_ext_flag_names"] == []


def test_af_strategy_diagnosis_dual_npu_zoom_policy_and_depth_trimmed(tmp_path: Path) -> None:
    diag_dir = tmp_path / "FWEXT" / "DIAG"
    diag_dir.mkdir(parents=True)

    ext_hi = (
        rep.B1_EXT_C2_ACTIVE
        | rep.B1_EXT_C2_ZOOM
        | rep.B1_EXT_RESCUE_OR_HOLD
        | rep.B1_EXT_POL_GUARD
        | rep.B1_EXT_CVT_ACTIVE
    )
    b1_flags16 = (ext_hi << 8) | 0x0007
    frames_b = []
    for i in range(6):
        ts = 20000 - (5 - i) * 100
        frames_b.append(
            pack_trk_frame(
                frame_id=500 + i,
                uptime_ms=ts,
                trk_flags=rep.TRK_FLAG_IN_FOCUS | rep.TRK_FLAG_B1_MUTATED | rep.TRK_FLAG_DEPTH_SHRUNK,
                subj_mode=3,  # ANIMAL
                stock_gid=5,
                final_gid=12,
                stock_part=1,
                final_part=2,  # EYE
                pre=(192, 128, 80, 60),
                post=(192, 128, 40, 30),
                l4=(4128, 2752, 860, 645),
                near_bin=7,
                far_bin=16,
                bin_gap=9,
                pos_src_mode=1 if i < 2 else 0,
                c2_kind=4,  # ANI_C2
                c2_zoom_q8=512 if i >= 2 else 256,  # 2.00x peak
                c2_conf=890,
                b1_ext_flags16=b1_flags16,
            )
        )

    ch = pack_chunk(1, 1, 20000, 505, 18500, 20500, "DSC_7001", frames_b, subj_mode=3)
    (diag_dir / "SHOTS_00.BIN").write_bytes(pack_file_hdr(0, 1) + ch)

    ds = rep.load_replay_dataset(diag_dir)
    shot = ds["shots"][0]
    diag = shot["af_diagnosis"]

    assert diag["verdict"] == "OK"
    assert diag["gid_switches_pre_shutter"] == 0
    assert diag["policy_override_at_anchor"] is True
    assert "DUAL_NPU_ZOOM_LOCK" in diag["tags"]
    assert "B1_DEPTH_DECOY_TRIMMED" in diag["tags"]
    assert "POLICY_ANTI_HIJACK_HELD" in diag["tags"]
    assert "BIMODAL_BG_RISK" not in diag["tags"]

    dm = diag["dual_model"]
    assert dm["dominant_c2_kind"] == "ANI_C2"
    assert dm["c2_active_frames"] == 6
    assert dm["c2_zoom_frames"] == 6
    assert dm["peak_c2_zoom_x"] == 2.0
    assert dm["mean_c2_conf"] == 890.0
    assert dm["anchor_c2_conf"] == 890
    assert dm["rescue_or_hold_frames"] == 6
    assert dm["pol_guard_frames"] == 6
    assert dm["cvt_active_frames"] == 6

    ps = diag["part_stability"]
    assert ps["eye_drop_at_shutter"] is False
    assert ps["b1_mutated_rate"] == 1.0
    assert ps["l4_window_area_ratio"] is not None and ps["l4_window_area_ratio"] < 0.5

    pd = diag["pdaf_depth"]
    assert pd["bimodal_frames"] == 6
    assert pd["depth_shrunk_frames"] == 6
    assert pd["bimodal_bg_risk"] is False


def test_af_strategy_diagnosis_gid_switch_and_eye_drop(tmp_path: Path) -> None:
    diag_dir = tmp_path / "FWEXT" / "DIAG"
    diag_dir.mkdir(parents=True)

    frames_b = [
        pack_trk_frame(600, 29200, stock_gid=10, final_gid=10, final_part=7, bin_gap=1),  # BIRD_EYE
        pack_trk_frame(601, 29500, stock_gid=12, final_gid=12, final_part=7, bin_gap=1),  # switch #1
        pack_trk_frame(602, 29800, stock_gid=15, final_gid=15, final_part=7, bin_gap=1),  # switch #2
        pack_trk_frame(603, 30000, stock_gid=15, final_gid=15, final_part=5, bin_gap=1),  # dropped to BIRD_BODY
    ]
    ch = pack_chunk(1, 1, 30000, 603, 28500, 30500, "DSC_7002", frames_b)
    (diag_dir / "SHOTS_00.BIN").write_bytes(pack_file_hdr(0, 1) + ch)

    ds = rep.load_replay_dataset(diag_dir)
    diag = ds["shots"][0]["af_diagnosis"]

    assert diag["verdict"] == "WARN"
    assert diag["gid_switches_pre_shutter"] == 2
    assert diag["target_stability"]["last_gid_switch_dt_ms"] == -200
    assert diag["part_stability"]["pre_eye_frames"] == 3
    assert diag["part_stability"]["eye_drop_at_shutter"] is True
    assert diag["part_stability"]["anchor_part"] == "BIRD_BODY"
    assert "PRE_SHUTTER_GID_SWITCH" in diag["tags"]
    assert "EYE_DROP_AT_SHUTTER" in diag["tags"]


def test_af_strategy_diagnosis_coast_bimodal_bg_risk_and_unfocused(tmp_path: Path) -> None:
    diag_dir = tmp_path / "FWEXT" / "DIAG"
    diag_dir.mkdir(parents=True)

    frames_b = [
        pack_trk_frame(
            700,
            39600,
            trk_flags=rep.TRK_FLAG_IN_FOCUS,
            pos_src_mode=1,
            det_age=0,
            bin_gap=2,
            c2_kind=0,
            c2_zoom_q8=0,
            c2_conf=0,
            b1_ext_flags16=0,
        ),
        pack_trk_frame(
            701,
            39800,
            trk_flags=rep.TRK_FLAG_COAST,
            pos_src_mode=2,
            det_age=5,
            bin_gap=5,
            c2_kind=0,
            c2_zoom_q8=0,
            c2_conf=0,
            b1_ext_flags16=0,
        ),
        pack_trk_frame(
            702,
            40000,
            trk_flags=rep.TRK_FLAG_COAST,  # not IN_FOCUS, not DEPTH_SHRUNK
            pos_src_mode=2,
            det_age=8,
            near_bin=4,
            far_bin=10,
            bin_gap=6,
            c2_kind=0,
            c2_zoom_q8=0,
            c2_conf=0,
            b1_ext_flags16=0,
        ),
    ]
    ch = pack_chunk(1, 1, 40000, 702, 38500, 40500, "DSC_7003", frames_b, shutter_flags=0x06)
    (diag_dir / "SHOTS_00.BIN").write_bytes(pack_file_hdr(0, 1) + ch)

    ds = rep.load_replay_dataset(diag_dir)
    diag = ds["shots"][0]["af_diagnosis"]

    assert diag["verdict"] == "RISK"
    assert diag["tracking_source_mix"]["DET"] == 1
    assert diag["tracking_source_mix"]["COAST"] == 2
    assert diag["tracking_source_mix"]["shutter_during_coast"] is True
    assert diag["tracking_source_mix"]["shutter_high_det_age"] is True
    assert diag["tracking_source_mix"]["anchor_det_age"] == 8
    assert diag["pdaf_depth"]["bimodal_frames"] == 2
    assert diag["pdaf_depth"]["depth_shrunk_frames"] == 0
    assert diag["pdaf_depth"]["bimodal_bg_risk"] is True
    assert "SHUTTER_DURING_COAST" in diag["tags"]
    assert "BIMODAL_BG_RISK" in diag["tags"]
    assert "UNFOCUSED_RELEASE" in diag["tags"]


def test_session_af_strategy_summary_and_html_inspector_rendering(tmp_path: Path) -> None:
    diag_dir = tmp_path / "FWEXT" / "DIAG"
    diag_dir.mkdir(parents=True)

    f_ok = pack_trk_frame(
        800,
        50000,
        trk_flags=rep.TRK_FLAG_IN_FOCUS | rep.TRK_FLAG_DEPTH_SHRUNK,
        stock_gid=1,
        final_gid=2,
        bin_gap=5,
        c2_kind=4,  # ANI_C2
        c2_zoom_q8=640,  # 2.50x
        c2_conf=910,
        b1_ext_flags16=((rep.B1_EXT_C2_ACTIVE | rep.B1_EXT_C2_ZOOM | rep.B1_EXT_POL_GUARD) << 8),
    )
    f_risk = pack_trk_frame(
        900,
        60000,
        trk_flags=rep.TRK_FLAG_COAST,
        stock_gid=3,
        final_gid=3,
        det_age=7,
        bin_gap=7,
        c2_kind=0,
        c2_zoom_q8=0,
        c2_conf=0,
        b1_ext_flags16=0,
    )
    c1 = pack_chunk(1, 1, 50000, 800, 48500, 50500, "DSC_8001", [f_ok])
    c2 = pack_chunk(2, 1, 60000, 900, 58500, 60500, "DSC_8002", [f_risk], shutter_flags=0x06)
    (diag_dir / "SHOTS_00.BIN").write_bytes(pack_file_hdr(0, 1) + c1 + c2)

    ds = rep.load_replay_dataset(diag_dir)
    af_sum = ds["af_strategy_summary"]
    assert af_sum["shots_analyzed"] == 2
    assert af_sum["verdict_counts"]["OK"] == 1
    assert af_sum["verdict_counts"]["RISK"] == 1
    assert af_sum["c2_kind_counts"]["ANI_C2"] == 1
    assert af_sum["dual_npu_zoom_shots"] == 1
    assert af_sum["depth_trimmed_shots"] == 1
    assert af_sum["policy_override_shots"] == 1
    assert af_sum["bimodal_bg_risk_shots"] == 1
    assert af_sum["shutter_during_coast_shots"] == 1
    assert af_sum["unfocused_release_shots"] == 1
    assert af_sum["peak_c2_zoom_x"] == 2.5

    # Verify summarize_for_diag_decode exposes af_strategy_summary cleanly
    dec_sum = rep.summarize_for_diag_decode(diag_dir)
    assert dec_sum is not None
    assert dec_sum["af_strategy_summary"]["shots_analyzed"] == 2
    assert dec_sum["af_strategy_summary"]["peak_c2_zoom_x"] == 2.5
    assert dec_sum["shots_preview"][0]["af_verdict"] == "OK"
    assert "DUAL_NPU_ZOOM_LOCK" in dec_sum["shots_preview"][0]["af_tags"]
    assert dec_sum["shots_preview"][1]["af_verdict"] == "RISK"

    # Verify HTML5 player rendering (0 external URLs + diagnosis panel + dual-model pills)
    html_text = rep.build_replay_html(ds)
    assert "http://" not in html_text
    assert "https://" not in html_text
    assert "AF Strategy Diagnosis" in html_text
    assert "Dual-Model / VIP / Bird FSM" in html_text
    assert 'id="diagPills"' in html_text
    assert 'id="diagNotes"' in html_text
    assert 'id="b1Pills"' in html_text

    m = re.search(
        r'<script id="replay-data" type="application/json">(.*?)</script>',
        html_text,
        flags=re.DOTALL,
    )
    assert m is not None
    embedded = json.loads(m.group(1))
    assert embedded["af_strategy_summary"]["c2_kind_counts"]["ANI_C2"] == 1
    assert embedded["shots"][0]["af_diagnosis"]["verdict"] == "OK"
    assert "POL_GUARD" in embedded["shots"][0]["frames"][0]["b1_ext_flag_names"]
    assert embedded["shots"][1]["af_diagnosis"]["verdict"] == "RISK"


def test_license_headers_and_zero_personal_paths() -> None:
    forbidden_mac = "/" + "Users/"
    forbidden_lin = "/" + "home/"
    for path in (TOOLS_DIR / "z8_photo_af_replay.py", Path(__file__).resolve()):
        fname = path.name
        text = path.read_text(encoding="utf-8")
        lines = text.splitlines()
        assert lines[0] == "#!/usr/bin/env python3", fname
        assert lines[1] == "# SPDX-License-Identifier: GPL-3.0-only", fname
        assert forbidden_mac not in text, f"personal path found in {fname}"
        assert forbidden_lin not in text, f"personal path found in {fname}"
