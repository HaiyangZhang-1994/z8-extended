#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Phase 2 Photo AF Visual Replay & Diagnostic Tool for Nikon Z8 04.71.d1.

Authoritative specification:
  - docs/usb-debug-and-diagnostics.md (Phase 2 photo-linked AF replay ABI)

Features:
  - Byte-exact parser for SHOTS_00.BIN .. SHOTS_03.BIN ('ZSHF' 32 B file header,
    'ZSHC' 64 B chunk header with IEEE CRC32, 96 B Z8DiagTrkFrame records)
  - 4-file rotation ordering by monotonic file_gen & clean uninitialized/corrupt tail stop
  - Per-boot_seq unified timeline & 20 fps burst overlap deduplication reconstruction
    (recovers each shot's full [window_lo_ms .. window_hi_ms] -1.5 s .. +0.5 s slice)
  - Strict src_valid_mask gating (missing sources are None, never stale values)
  - SHOT_IDX.CSV parser and cross-linking with binary chunks
  - Pure-Python stdlib .JPG (SOF + EXIF orientation) and Nikon .NEF (TIFF/SubIFDs
    JpgFromRaw + safe SOI..EOI fallback) preview extractor — zero third-party deps
  - Self-contained offline interactive HTML player (--html, 0 external URLs):
      * Mode 1 (default, privacy-safe): 8256x5504 sensor & 37x25 PDAF grid canvas
      * Mode 2 (photo overlay): pre-bundled via --image/--photos-dir OR browser
        Drag & Drop of local .JPG/.NEF (pure client-side JS NEF extractor)
"""

from __future__ import annotations

import argparse
import base64
import csv
import html as html_mod
import json
import struct
import sys
import zlib
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

# =============================================================================
# 1. Frozen Binary Wire ABI Constants (Phase 2 Photo AF Replay ABI)
# =============================================================================

MAGIC_ZSHF = b"ZSHF"  # 0x4648535A little-endian
MAGIC_ZSHC = b"ZSHC"  # 0x4348535A little-endian
SHOTS_FILE_VER = 1
SHOT_CHUNK_VER = 1
SHOTS_FILE_MAX_BYTES = 1048576  # 1 MiB

# Z8DiagShotsFileHdr (32 B):
#   +0x00: magic (4s = 'ZSHF')
#   +0x04: version (u16 = 1), file_slot (u16, 0..3)
#   +0x08: file_gen (u32), boot_seq (u32), build_id (u32), res0 (u32), res1 (u32), res2 (u32)
STRUCT_FILE_HDR = struct.Struct("<4sHHIIIIII")

# Z8DiagShotChunkHdr (64 B):
#   +0x00: magic (4s = 'ZSHC'), version (u16 = 1), frame_count (u16)
#   +0x08: shot_seq, boot_seq, shot_ts_ms, anchor_frame_id, window_lo_ms, window_hi_ms (6 * u32)
#   +0x20: dcf_stem (12s)
#   +0x2C: file_id (u32)
#   +0x30: file_mask (u8), integrity_flags (u8)
#   +0x32..+0x37: recipe_pack[6] (6 * u8)
#   +0x38: recipe_flags (u8), film_style (u8)
#   +0x3A: open_dt_ms (u16)
#   +0x3C: payload_crc32 (u32: IEEE CRC32 over hdr[0x08:0x3C] (52 B) + frame_count * 96 B)
STRUCT_CHUNK_HDR = struct.Struct("<4sHHIIIIII12sI10BHI")

# Z8DiagTrkFrame (96 B):
#   0..11  (<IIBBBB):     frame_id, uptime_ms, trk_flags, gyro_state, subj_mode, af_area_low8
#   12..19 (<hhbbh):      stock_gid, final_gid, stock_part, final_part, pri_conf
#   20..43 (<12h):        det(4), trk(4), pred(4)
#   44..59 (<8h):         pre(4), post(4)
#   60..71 (<bbBBBBBBhh): near_bin, far_bin, bin_gap, pos_src_mode, depth_near_sat,
#                         depth_far_sat, det_age, trk_age, bias_x_q8, bias_y_q8
#   72..79 (<4h):         l4_scx, l4_scy, l4_sw, l4_sh
#   80..87 (<bBhHH):      vip_id, bird_c2_pack, vip_score_q15, c2_zoom_q8, c2_conf
#   88..95 (<BBHHH):      src_valid_mask, l4_sel_flags, cv_w, cv_h, b1_ext_flags16
STRUCT_TRK_FRAME = struct.Struct("<IIBBBBhhbbh12h8hbbBBBBBBhh4hbBhHHBBHHH")

assert STRUCT_FILE_HDR.size == 32
assert STRUCT_CHUNK_HDR.size == 64
assert STRUCT_TRK_FRAME.size == 96

# Sensor geometry defaults (Nikon Z8 FX 3:2)
SENSOR_FX_W = 8256
SENSOR_FX_H = 5504
PDAF_GRID_COLS = 37
PDAF_GRID_ROWS = 25
DEFAULT_CV_W = 384
DEFAULT_CV_H = 256

# Bitmasks
FILE_MASK_BITS: List[Tuple[int, str]] = [
    (1 << 0, "JPG"),
    (1 << 1, "NEF"),
    (1 << 2, "HIF"),
    (1 << 3, "CARD_A"),
    (1 << 4, "CARD_B"),
    (1 << 5, "MP02"),
]

INTEGRITY_FLAG_BITS: List[Tuple[int, str]] = [
    (1 << 0, "TRACE_GAP"),
    (1 << 1, "TRACE_LOST"),
    (1 << 2, "MARK_LOST"),
    (1 << 3, "PRESS_FALLBACK"),
    (1 << 4, "UNPAIRED_OPEN"),
]

SHUTTER_FLAG_BITS: List[Tuple[int, str]] = [
    (1 << 0, "IN_FOCUS"),
    (1 << 1, "SW1"),
    (1 << 2, "SW2"),
    (1 << 3, "SILENT"),
]

RECIPE_FLAG_BITS: List[Tuple[int, str]] = [
    (1 << 0, "FS_ON"),
    (1 << 1, "LUT_STILL"),
    (1 << 2, "RAW_APPLY"),
    (1 << 3, "LP_ON"),
    (1 << 4, "MP02"),
    (1 << 5, "XM6"),
]

TRK_FLAG_IN_FOCUS = 1 << 0
TRK_FLAG_MANUAL = 1 << 1
TRK_FLAG_COAST = 1 << 2
TRK_FLAG_PAN = 1 << 3
TRK_FLAG_B1_MUTATED = 1 << 4
TRK_FLAG_DEPTH_SHRUNK = 1 << 5
TRK_FLAG_VIP_BYPASS = 1 << 6
TRK_FLAG_TRACE_GAP = 1 << 7

TRK_FLAG_BITS: List[Tuple[int, str]] = [
    (TRK_FLAG_IN_FOCUS, "IN_FOCUS"),
    (TRK_FLAG_MANUAL, "MANUAL"),
    (TRK_FLAG_COAST, "COAST"),
    (TRK_FLAG_PAN, "PAN"),
    (TRK_FLAG_B1_MUTATED, "B1_MUTATED"),
    (TRK_FLAG_DEPTH_SHRUNK, "DEPTH_SHRUNK"),
    (TRK_FLAG_VIP_BYPASS, "VIP_BYPASS"),
    (TRK_FLAG_TRACE_GAP, "TRACE_GAP"),
]

SRC_VALID_L2T1 = 1 << 0
SRC_VALID_AFT1 = 1 << 1
SRC_VALID_AFX_B1 = 1 << 2
SRC_VALID_AFX_L4 = 1 << 3
SRC_VALID_PDAF_DEPTH = 1 << 4

SRC_VALID_BITS: List[Tuple[int, str]] = [
    (SRC_VALID_L2T1, "L2T1"),
    (SRC_VALID_AFT1, "AFT1"),
    (SRC_VALID_AFX_B1, "AFX_B1"),
    (SRC_VALID_AFX_L4, "AFX_L4"),
    (SRC_VALID_PDAF_DEPTH, "PDAF_DEPTH"),
]

GYRO_STATE_NAMES: Dict[int, str] = {
    0: "OFF",
    1: "PAN",
    2: "SLOW",
    3: "STATIC",
}

POS_SRC_NAMES: Dict[int, str] = {
    0: "TRK",
    1: "DET",
    2: "PRED",
}

FOCUS_MODE_NAMES: Dict[int, str] = {
    0: "MF",
    1: "AF-S",
    2: "AF-C",
}

SUBJ_MODE_NAMES: Dict[int, str] = {
    0: "OFF",
    1: "AUTO",
    2: "PEOPLE",
    3: "ANIMAL",
    4: "VEHICLE",
    5: "BIRD",
    6: "AIRPLANE",
}

AF_AREA_LOW8_NAMES: Dict[int, str] = {
    0x00: "UNSET",
    0x10: "Pinpoint (0x8010)",
    0x11: "Auto-Area AF (0x8011)",
    0x12: "Single-Point (0x8012)",
    0x13: "Dynamic-S (0x8013)",
    0x14: "Dynamic-M (0x8014)",
    0x15: "Dynamic-L (0x8015)",
    0x16: "3D-Tracking (0x8016)",
    0x17: "Wide-S (0x8017)",
    0x18: "Wide-C1 (0x8018)",
    0x19: "Wide-L (0x8019)",
    0x1A: "Wide-C2 (0x801A)",
}

PART_NAMES: Dict[int, str] = {
    -1: "NONE",
    0: "BODY",
    1: "HEAD",
    2: "EYE",
    3: "FACE",
    4: "VEHICLE",
    5: "BIRD_BODY",
    6: "BIRD_HEAD",
    7: "BIRD_EYE",
}

BIRD_FSM_NAMES: Dict[int, str] = {
    0: "SEARCH",
    1: "ACQUIRE",
    2: "TRACK_BODY",
    3: "TRACK_HEAD",
    4: "TRACK_EYE",
    5: "OCCL_HOLD",
    6: "LOCAL_RESEARCH",
}

C2_KIND_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "BIRD_C2",
    2: "FACE_C2",
    3: "M1_AUTO",
    4: "ANI_C2",
}

# Enriched Z8DiagAfxB1.b1_ext_flags bits packed in b1_ext_flags16[15:8]
B1_EXT_VIP_LOCKED = 1 << 0
B1_EXT_L5_EYE = 1 << 1
B1_EXT_BIRD_ASYM = 1 << 2
B1_EXT_C2_ACTIVE = 1 << 3
B1_EXT_C2_ZOOM = 1 << 4
B1_EXT_RESCUE_OR_HOLD = 1 << 5
B1_EXT_POL_GUARD = 1 << 6
B1_EXT_CVT_ACTIVE = 1 << 7

B1_EXT_FLAG_BITS: List[Tuple[int, str]] = [
    (B1_EXT_VIP_LOCKED, "VIP_LOCKED"),
    (B1_EXT_L5_EYE, "L5_EYE"),
    (B1_EXT_BIRD_ASYM, "BIRD_ASYM"),
    (B1_EXT_C2_ACTIVE, "C2_ACTIVE"),
    (B1_EXT_C2_ZOOM, "C2_ZOOM"),
    (B1_EXT_RESCUE_OR_HOLD, "RESCUE_OR_HOLD"),
    (B1_EXT_POL_GUARD, "POL_GUARD"),
    (B1_EXT_CVT_ACTIVE, "CVT_ACTIVE"),
]

_EYE_PART_IDS = frozenset((2, 7))  # EYE, BIRD_EYE
_NON_EYE_PART_IDS = frozenset((0, 1, 3, 4, 5, 6))  # BODY, HEAD, FACE, VEHICLE, BIRD_BODY, BIRD_HEAD
_AF_RISK_TAGS = frozenset((
    "UNFOCUSED_RELEASE",
    "BIMODAL_BG_RISK",
    "SHUTTER_DURING_COAST",
))
_AF_WARN_TAGS = frozenset((
    "PRE_SHUTTER_GID_SWITCH",
    "EYE_DROP_AT_SHUTTER",
    "HIGH_DET_AGE_AT_SHUTTER",
))

HDF_STYLE_NAMES: Dict[int, str] = {
    0: "OFF",
    1: "CLASSIC",
    2: "DREAMY",
    3: "HALATION",
}

GRAIN_SIZE_NAMES: Dict[int, str] = {
    0: "OFF",
    1: "SMALL",
    2: "MEDIUM",
    3: "LARGE",
}

IN_FOCUS_DISCLAIMER = (
    "in_focus comes from Nikon's AFT1 PDAF latch (0x0A037DBED0) — it represents "
    "camera AF judgment, NOT a guarantee that the photo is optically sharp. "
    "(是否合焦取自原厂 AFT1 合焦锁存 0x0A037DBED0，仅代表相机对焦判定，不等于照片一定光学清晰。)"
)

CSV_EXPECTED_COLUMNS: Tuple[str, ...] = (
    "boot_seq",
    "shot_seq",
    "uptime_ms",
    "dcf_stem",
    "files",
    "cards",
    "file_id",
    "open_dt_ms",
    "frame_id",
    "af_area",
    "focus_mode",
    "subj_mode",
    "in_focus",
    "target_src",
    "final_gid",
    "final_part",
    "l4_cx",
    "l4_cy",
    "l4_w",
    "l4_h",
    "l4_mut",
    "pdaf_near",
    "pdaf_far",
    "pdaf_gap",
    "vip_id",
    "vip_score",
    "bird_fsm",
    "c2_zoom_x100",
    "c2_conf",
    "c64_slot",
    "film_style",
    "hdf",
    "grain",
    "lut_on",
    "raw_apply",
    "livephoto",
    "bin_slot",
    "bin_off",
    "trk_frames",
    "status",
)


# =============================================================================
# 2. Formatting & Low-Level Helpers
# =============================================================================


def crc32_ieee(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def decode_mask(mask: int, table: Sequence[Tuple[int, str]]) -> List[str]:
    return [name for bit, name in table if mask & bit]


def decode_b1_ext_flags(b1_ext_flags16: int) -> List[str]:
    """Decode the 8 high-byte Z8_DIAG_B1EXT_* flags from b1_ext_flags16."""
    return decode_mask((b1_ext_flags16 >> 8) & 0xFF, B1_EXT_FLAG_BITS)


def cstr_from_bytes(buf: bytes) -> str:
    nul = buf.find(b"\x00")
    if nul >= 0:
        buf = buf[:nul]
    return buf.decode("ascii", errors="replace").strip()


def format_uptime_ms(uptime_ms: int) -> str:
    """Format millisecond uptime as HH:MM:SS.mmm (supports >95 min cleanly)."""
    ms_val = max(0, int(uptime_ms))
    total_sec, ms = divmod(ms_val, 1000)
    hours, rem = divmod(total_sec, 3600)
    minutes, seconds = divmod(rem, 60)
    return f"{hours:02d}:{minutes:02d}:{seconds:02d}.{ms:03d}"


def af_area_low8_label(low8: int) -> str:
    v = low8 & 0xFF
    return AF_AREA_LOW8_NAMES.get(v, f"0x80{v:02X}")


def part_label(part: int) -> str:
    return PART_NAMES.get(part, f"PART_{part}")


def _make_box(cx: int, cy: int, w: int, h: int) -> Optional[Dict[str, int]]:
    if w <= 0 or h <= 0:
        return None
    return {"cx": cx, "cy": cy, "w": w, "h": h}


def _parse_int_opt(val: Any, default: Optional[int] = None) -> Optional[int]:
    if val is None:
        return default
    s = str(val).strip()
    if not s or s in ("-", "N/A", "NA", "null", "None"):
        return default
    try:
        return int(s, 0)
    except ValueError:
        return default


# =============================================================================
# 3. Binary Parsers: ZSHF / ZSHC / Z8DiagTrkFrame
# =============================================================================


def parse_trk_frame(buf: bytes, offset: int = 0) -> Dict[str, Any]:
    """Decode one 96-byte Z8DiagTrkFrame with strict src_valid_mask gating."""
    vals = STRUCT_TRK_FRAME.unpack_from(buf, offset)
    (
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
        det_cx,
        det_cy,
        det_w,
        det_h,
        trk_cx,
        trk_cy,
        trk_w,
        trk_h,
        pred_cx,
        pred_cy,
        pred_w,
        pred_h,
        pre_cx,
        pre_cy,
        pre_w,
        pre_h,
        post_cx,
        post_cy,
        post_w,
        post_h,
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
        l4_scx,
        l4_scy,
        l4_sw,
        l4_sh,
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
    ) = vals

    has_l2t1 = bool(src_valid_mask & SRC_VALID_L2T1)
    has_aft1 = bool(src_valid_mask & SRC_VALID_AFT1)
    has_afx_b1 = bool(src_valid_mask & SRC_VALID_AFX_B1)
    has_afx_l4 = bool(src_valid_mask & SRC_VALID_AFX_L4)
    has_pdaf = bool(src_valid_mask & SRC_VALID_PDAF_DEPTH)

    bird_fsm = bird_c2_pack & 0x0F
    c2_kind = (bird_c2_pack >> 4) & 0x0F
    l4_sel = l4_sel_flags & 0x0F
    l4_flags = (l4_sel_flags >> 4) & 0x0F
    b1_ext_hi8 = (b1_ext_flags16 >> 8) & 0xFF

    # Only expose source-backed values when the corresponding src_valid_mask bit is 1.
    # Missing sources return None so stale DRAM values are never surfaced or plotted.
    eff_cv_w = cv_w if cv_w > 0 else DEFAULT_CV_W
    eff_cv_h = cv_h if cv_h > 0 else DEFAULT_CV_H

    return {
        "frame_id": frame_id,
        "uptime_ms": uptime_ms,
        "uptime_fmt": format_uptime_ms(uptime_ms),
        "trk_flags": trk_flags,
        "trk_flag_names": decode_mask(trk_flags, TRK_FLAG_BITS),
        "src_valid_mask": src_valid_mask,
        "src_valid_names": decode_mask(src_valid_mask, SRC_VALID_BITS),
        "sources": {
            "l2t1": has_l2t1,
            "aft1": has_aft1,
            "afx_b1": has_afx_b1,
            "afx_l4": has_afx_l4,
            "pdaf_depth": has_pdaf,
        },
        "cv_w": eff_cv_w,
        "cv_h": eff_cv_h,
        # AFT1-gated fields
        "in_focus": bool(trk_flags & TRK_FLAG_IN_FOCUS) if has_aft1 else None,
        "manual": bool(trk_flags & TRK_FLAG_MANUAL) if has_aft1 else None,
        "coast": bool(trk_flags & TRK_FLAG_COAST) if has_aft1 else None,
        "pan": bool(trk_flags & TRK_FLAG_PAN) if has_aft1 else None,
        "subj_mode": subj_mode if has_aft1 else None,
        "subj_mode_name": SUBJ_MODE_NAMES.get(subj_mode, f"SUBJ_{subj_mode}") if has_aft1 else None,
        "af_area_low8": af_area_low8 if has_aft1 else None,
        "af_area_name": af_area_low8_label(af_area_low8) if has_aft1 else None,
        # L2T1-gated fields
        "gyro_state": gyro_state if has_l2t1 else None,
        "gyro_state_name": GYRO_STATE_NAMES.get(gyro_state, f"GYRO_{gyro_state}") if has_l2t1 else None,
        "stock_gid": stock_gid if has_l2t1 else None,
        "final_gid": final_gid if has_l2t1 else None,
        "stock_part": stock_part if has_l2t1 else None,
        "stock_part_name": part_label(stock_part) if has_l2t1 else None,
        "final_part": final_part if has_l2t1 else None,
        "final_part_name": part_label(final_part) if has_l2t1 else None,
        "pri_conf": pri_conf if has_l2t1 else None,
        "det_box": _make_box(det_cx, det_cy, det_w, det_h) if has_l2t1 else None,
        "trk_box": _make_box(trk_cx, trk_cy, trk_w, trk_h) if has_l2t1 else None,
        "pred_box": _make_box(pred_cx, pred_cy, pred_w, pred_h) if has_l2t1 else None,
        "pre_box": _make_box(pre_cx, pre_cy, pre_w, pre_h) if has_l2t1 else None,
        "post_box": _make_box(post_cx, post_cy, post_w, post_h) if has_l2t1 else None,
        "pos_src_mode": pos_src_mode if has_l2t1 else None,
        "pos_src_name": POS_SRC_NAMES.get(pos_src_mode, f"SRC_{pos_src_mode}") if has_l2t1 else None,
        "det_age": det_age if has_l2t1 else None,
        "trk_age": trk_age if has_l2t1 else None,
        "bias_x_q8": bias_x_q8 if has_l2t1 else None,
        "bias_y_q8": bias_y_q8 if has_l2t1 else None,
        "bias_x": round(bias_x_q8 / 256.0, 3) if has_l2t1 else None,
        "bias_y": round(bias_y_q8 / 256.0, 3) if has_l2t1 else None,
        # PDAF depth-gated fields
        "near_bin": near_bin if has_pdaf else None,
        "far_bin": far_bin if has_pdaf else None,
        "bin_gap": bin_gap if has_pdaf else None,
        "depth_near_sat": depth_near_sat if has_pdaf else None,
        "depth_far_sat": depth_far_sat if has_pdaf else None,
        # AFX_L4-gated fields (sensor space 8256x5504)
        "l4_box": _make_box(l4_scx, l4_scy, l4_sw, l4_sh) if has_afx_l4 else None,
        "l4_sel": l4_sel if has_afx_l4 else None,
        "l4_flags": l4_flags if has_afx_l4 else None,
        "b1_mutated": bool(trk_flags & TRK_FLAG_B1_MUTATED),
        "depth_shrunk": bool(trk_flags & TRK_FLAG_DEPTH_SHRUNK),
        "vip_bypass": bool(trk_flags & TRK_FLAG_VIP_BYPASS),
        "trace_gap": bool(trk_flags & TRK_FLAG_TRACE_GAP),
        # AFX_B1-gated fields
        "vip_id": vip_id if has_afx_b1 else None,
        "vip_score_q15": vip_score_q15 if has_afx_b1 else None,
        "vip_score": round(vip_score_q15 / 32768.0, 4) if (has_afx_b1 and vip_id >= 0) else None,
        "bird_fsm": bird_fsm if has_afx_b1 else None,
        "bird_fsm_name": BIRD_FSM_NAMES.get(bird_fsm, f"FSM_{bird_fsm}") if has_afx_b1 else None,
        "c2_kind": c2_kind if has_afx_b1 else None,
        "c2_kind_name": C2_KIND_NAMES.get(c2_kind, f"C2_{c2_kind}") if has_afx_b1 else None,
        "c2_zoom_q8": c2_zoom_q8 if has_afx_b1 else None,
        "c2_zoom": round(c2_zoom_q8 / 256.0, 2) if has_afx_b1 else None,
        "c2_conf": c2_conf if has_afx_b1 else None,
        "b1_ext_flags16": b1_ext_flags16 if has_afx_b1 else None,
        "b1_ext_flags": b1_ext_hi8 if has_afx_b1 else None,
        "b1_ext_flag_names": decode_mask(b1_ext_hi8, B1_EXT_FLAG_BITS) if has_afx_b1 else [],
    }


def _decode_recipe(
    recipe_pack: Sequence[int],
    recipe_flags: int,
    film_style: int,
) -> Dict[str, Any]:
    af_area_low8, focus_subj, shutter_flags, c64_slot, hdf_pack, grain_pack = recipe_pack
    focus_mode = focus_subj & 0x0F
    subj_mode = (focus_subj >> 4) & 0x0F
    hdf_style = (hdf_pack >> 4) & 0x0F
    hdf_level = hdf_pack & 0x0F
    grain_size = (grain_pack >> 6) & 0x03
    grain_intensity = grain_pack & 0x3F

    return {
        "af_area_low8": af_area_low8,
        "af_area_name": af_area_low8_label(af_area_low8),
        "focus_mode": focus_mode,
        "focus_mode_name": FOCUS_MODE_NAMES.get(focus_mode, f"FM_{focus_mode}"),
        "subj_mode": subj_mode,
        "subj_mode_name": SUBJ_MODE_NAMES.get(subj_mode, f"SUBJ_{subj_mode}"),
        "shutter_flags": shutter_flags,
        "shutter_flag_names": decode_mask(shutter_flags, SHUTTER_FLAG_BITS),
        "in_focus": bool(shutter_flags & (1 << 0)),
        "sw1": bool(shutter_flags & (1 << 1)),
        "sw2": bool(shutter_flags & (1 << 2)),
        "silent": bool(shutter_flags & (1 << 3)),
        "c64_slot": c64_slot,
        "hdf_style": hdf_style,
        "hdf_style_name": HDF_STYLE_NAMES.get(hdf_style, f"HDF_{hdf_style}"),
        "hdf_level": hdf_level,
        "hdf_label": "OFF" if (hdf_style == 0 and hdf_level == 0) else f"{HDF_STYLE_NAMES.get(hdf_style, f'S{hdf_style}')} L{hdf_level}",
        "grain_size": grain_size,
        "grain_size_name": GRAIN_SIZE_NAMES.get(grain_size, f"G{grain_size}"),
        "grain_intensity": grain_intensity,
        "grain_label": "OFF" if (grain_size == 0 and grain_intensity == 0) else f"{GRAIN_SIZE_NAMES.get(grain_size, f'S{grain_size}')}/{grain_intensity}",
        "recipe_flags": recipe_flags,
        "recipe_flag_names": decode_mask(recipe_flags, RECIPE_FLAG_BITS),
        "fs_on": bool(recipe_flags & (1 << 0)),
        "lut_still": bool(recipe_flags & (1 << 1)),
        "raw_apply": bool(recipe_flags & (1 << 2)),
        "lp_on": bool(recipe_flags & (1 << 3)),
        "mp02": bool(recipe_flags & (1 << 4)),
        "xm6": bool(recipe_flags & (1 << 5)),
        "film_style": film_style,
    }


def parse_shots_bin_bytes(data: bytes, path: Optional[str] = None) -> Dict[str, Any]:
    """Parse one SHOTS_00..03.BIN file, verifying file header & every chunk CRC32."""
    errors: List[str] = []
    warnings: List[str] = []
    file_info: Dict[str, Any] = {
        "path": path,
        "size": len(data),
        "valid_header": False,
        "header": None,
        "chunks": [],
        "corrupt_chunks": 0,
        "stopped_at_offset": 0,
        "clean_eof": False,
        "errors": errors,
        "warnings": warnings,
    }

    if len(data) < STRUCT_FILE_HDR.size:
        errors.append(f"file too small ({len(data)} B < 32 B ZSHF header)")
        return file_info

    if len(data) > SHOTS_FILE_MAX_BYTES:
        warnings.append(f"file exceeds 1 MiB cap ({len(data)} B > {SHOTS_FILE_MAX_BYTES} B)")

    magic, version, file_slot, file_gen, boot_seq, build_id, res0, res1, res2 = (
        STRUCT_FILE_HDR.unpack_from(data, 0)
    )
    if magic != MAGIC_ZSHF:
        errors.append(f"bad ZSHF magic {magic!r}")
        return file_info
    if version != SHOTS_FILE_VER:
        errors.append(f"unsupported ZSHF version {version} (expected {SHOTS_FILE_VER})")
        return file_info

    file_info["valid_header"] = True
    file_info["header"] = {
        "magic": "ZSHF",
        "version": version,
        "file_slot": file_slot,
        "file_gen": file_gen,
        "boot_seq": boot_seq,
        "build_id": f"0x{build_id:08X}",
        "build_id_raw": build_id,
        "res0": res0,
        "res1": res1,
        "res2": res2,
    }

    off = STRUCT_FILE_HDR.size
    n = len(data)
    clean_eof = True

    while off + STRUCT_CHUNK_HDR.size <= n:
        peek = data[off : off + 4]
        if peek in (b"\x00\x00\x00\x00", b"\xFF\xFF\xFF\xFF"):
            # Uninitialized pre-allocated / zero-padded tail: stop cleanly.
            break
        if peek != MAGIC_ZSHC:
            errors.append(f"corrupt chunk magic {peek!r} at offset 0x{off:X}")
            file_info["corrupt_chunks"] += 1
            clean_eof = False
            break

        unpacked = STRUCT_CHUNK_HDR.unpack_from(data, off)
        (
            _c_magic,
            c_ver,
            frame_count,
            shot_seq,
            c_boot_seq,
            shot_ts_ms,
            anchor_frame_id,
            window_lo_ms,
            window_hi_ms,
            dcf_raw,
            file_id,
            file_mask,
            integrity_flags,
            rp0,
            rp1,
            rp2,
            rp3,
            rp4,
            rp5,
            recipe_flags,
            film_style,
            open_dt_ms,
            stored_crc32,
        ) = unpacked

        if c_ver != SHOT_CHUNK_VER:
            errors.append(
                f"unsupported ZSHC version {c_ver} at offset 0x{off:X} (shot_seq={shot_seq})"
            )
            file_info["corrupt_chunks"] += 1
            clean_eof = False
            break

        payload_bytes = frame_count * STRUCT_TRK_FRAME.size
        chunk_end = off + STRUCT_CHUNK_HDR.size + payload_bytes
        if chunk_end > n:
            errors.append(
                f"truncated chunk at offset 0x{off:X}: needs {chunk_end} B > file {n} B "
                f"(shot_seq={shot_seq}, frame_count={frame_count})"
            )
            file_info["corrupt_chunks"] += 1
            clean_eof = False
            break

        # Frozen CRC32 rule: IEEE CRC32 over hdr[0x08:0x3C] (52 B) + frame_count * 96 B
        crc_buf = data[off + 0x08 : off + 0x3C] + data[off + 0x40 : chunk_end]
        calc_crc32 = crc32_ieee(crc_buf)
        if calc_crc32 != stored_crc32:
            errors.append(
                f"chunk CRC32 mismatch at offset 0x{off:X} (shot_seq={shot_seq}): "
                f"stored=0x{stored_crc32:08X}, calc=0x{calc_crc32:08X}"
            )
            file_info["corrupt_chunks"] += 1
            clean_eof = False
            break

        frames: List[Dict[str, Any]] = []
        f_off = off + STRUCT_CHUNK_HDR.size
        for _ in range(frame_count):
            frames.append(parse_trk_frame(data, f_off))
            f_off += STRUCT_TRK_FRAME.size

        dcf_stem = cstr_from_bytes(dcf_raw)
        file_mask_names = decode_mask(file_mask, FILE_MASK_BITS)
        files_list = [x for x in file_mask_names if x in ("JPG", "NEF", "HIF", "MP02")]
        cards_list = [x.replace("CARD_", "") for x in file_mask_names if x.startswith("CARD_")]
        integrity_names = decode_mask(integrity_flags, INTEGRITY_FLAG_BITS)
        recipe = _decode_recipe((rp0, rp1, rp2, rp3, rp4, rp5), recipe_flags, film_style)

        chunk = {
            "file_slot": file_slot,
            "file_gen": file_gen,
            "bin_offset": off,
            "bin_path": path,
            "version": c_ver,
            "stored_frame_count": frame_count,
            "shot_seq": shot_seq,
            "boot_seq": c_boot_seq,
            "shot_ts_ms": shot_ts_ms,
            "shot_ts_fmt": format_uptime_ms(shot_ts_ms),
            "anchor_frame_id": anchor_frame_id,
            "window_lo_ms": window_lo_ms,
            "window_hi_ms": window_hi_ms,
            "dcf_stem": dcf_stem,
            "file_id": file_id,
            "file_mask": file_mask,
            "files": files_list,
            "cards": cards_list,
            "integrity_flags": integrity_flags,
            "integrity_flag_names": integrity_names,
            "open_dt_ms": open_dt_ms,
            "recipe": recipe,
            "payload_crc32": f"0x{stored_crc32:08X}",
            "crc_ok": True,
            "frames": frames,
        }
        file_info["chunks"].append(chunk)
        off = chunk_end

    file_info["stopped_at_offset"] = off
    file_info["clean_eof"] = clean_eof
    return file_info


def parse_shot_idx_csv(path: Path) -> Dict[str, Any]:
    """Parse SHOT_IDX.CSV produced by firmware Phase 2."""
    rows: List[Dict[str, Any]] = []
    errors: List[str] = []
    header: List[str] = []

    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        return {"path": str(path), "header": [], "rows": [], "errors": [str(exc)]}

    reader = csv.DictReader(text.splitlines())
    if reader.fieldnames:
        header = [h.strip() for h in reader.fieldnames if h is not None]
    for row_idx, raw_row in enumerate(reader, start=2):
        row = {k.strip(): (v.strip() if isinstance(v, str) else v) for k, v in raw_row.items() if k}
        if not any(row.values()):
            continue
        boot_seq = _parse_int_opt(row.get("boot_seq"), 0)
        shot_seq = _parse_int_opt(row.get("shot_seq"), 0)
        uptime_ms = _parse_int_opt(row.get("uptime_ms"), 0)
        entry = {
            "csv_line": row_idx,
            "boot_seq": boot_seq,
            "shot_seq": shot_seq,
            "uptime_ms": uptime_ms,
            "uptime_fmt": format_uptime_ms(uptime_ms or 0),
            "dcf_stem": row.get("dcf_stem", ""),
            "files": row.get("files", ""),
            "cards": row.get("cards", ""),
            "file_id": _parse_int_opt(row.get("file_id"), 0),
            "open_dt_ms": _parse_int_opt(row.get("open_dt_ms"), 0),
            "frame_id": _parse_int_opt(row.get("frame_id"), 0),
            "af_area": row.get("af_area", ""),
            "focus_mode": row.get("focus_mode", ""),
            "subj_mode": row.get("subj_mode", ""),
            "in_focus": _parse_int_opt(row.get("in_focus")),
            "target_src": row.get("target_src", ""),
            "final_gid": _parse_int_opt(row.get("final_gid")),
            "final_part": row.get("final_part", ""),
            "l4_cx": _parse_int_opt(row.get("l4_cx")),
            "l4_cy": _parse_int_opt(row.get("l4_cy")),
            "l4_w": _parse_int_opt(row.get("l4_w")),
            "l4_h": _parse_int_opt(row.get("l4_h")),
            "l4_mut": _parse_int_opt(row.get("l4_mut")),
            "pdaf_near": _parse_int_opt(row.get("pdaf_near")),
            "pdaf_far": _parse_int_opt(row.get("pdaf_far")),
            "pdaf_gap": _parse_int_opt(row.get("pdaf_gap")),
            "vip_id": _parse_int_opt(row.get("vip_id")),
            "vip_score": row.get("vip_score", ""),
            "bird_fsm": row.get("bird_fsm", ""),
            "c2_zoom_x100": _parse_int_opt(row.get("c2_zoom_x100")),
            "c2_conf": _parse_int_opt(row.get("c2_conf")),
            "c64_slot": _parse_int_opt(row.get("c64_slot")),
            "film_style": row.get("film_style", ""),
            "hdf": row.get("hdf", ""),
            "grain": row.get("grain", ""),
            "lut_on": _parse_int_opt(row.get("lut_on")),
            "raw_apply": _parse_int_opt(row.get("raw_apply")),
            "livephoto": _parse_int_opt(row.get("livephoto")),
            "bin_slot": _parse_int_opt(row.get("bin_slot")),
            "bin_off": _parse_int_opt(row.get("bin_off")),
            "trk_frames": _parse_int_opt(row.get("trk_frames")),
            "status": row.get("status", ""),
            "raw": row,
        }
        rows.append(entry)

    return {
        "path": str(path),
        "header": header,
        "rows": rows,
        "errors": errors,
    }


# =============================================================================
# 4. Multi-File Rotation, Burst Deduplication Reconstruction & Dataset Loader
# =============================================================================


def _find_case_insensitive(directory: Path, name_upper: str) -> Optional[Path]:
    if not directory.is_dir():
        return None
    for entry in directory.iterdir():
        if entry.is_file() and entry.name.upper() == name_upper:
            return entry
    return None


def _discover_inputs(target: Path, csv_override: Optional[Path] = None) -> Tuple[List[Path], Optional[Path]]:
    """Locate SHOTS_00..03.BIN and SHOT_IDX.CSV from a file or DIAG/FWEXT directory."""
    bin_paths: List[Path] = []
    csv_path: Optional[Path] = Path(csv_override) if csv_override else None

    if target.is_file():
        if target.suffix.upper() == ".CSV":
            csv_path = csv_path or target
            parent = target.parent
            for slot in range(4):
                p = _find_case_insensitive(parent, f"SHOTS_{slot:02d}.BIN")
                if p:
                    bin_paths.append(p)
        else:
            bin_paths.append(target)
            if csv_path is None:
                cand = _find_case_insensitive(target.parent, "SHOT_IDX.CSV")
                if cand:
                    csv_path = cand
        return bin_paths, csv_path

    # Directory: support both FWEXT/ and FWEXT/DIAG/
    diag_dir = target
    for sub in target.iterdir():
        if sub.is_dir() and sub.name.upper() == "DIAG":
            diag_dir = sub
            break

    for slot in range(4):
        p = _find_case_insensitive(diag_dir, f"SHOTS_{slot:02d}.BIN")
        if p:
            bin_paths.append(p)

    # Also include any non-standard SHOTS_*.BIN not already listed
    seen = {p.resolve() for p in bin_paths}
    for entry in sorted(diag_dir.iterdir(), key=lambda x: x.name.upper()):
        if entry.is_file():
            un = entry.name.upper()
            if un.startswith("SHOTS_") and un.endswith(".BIN") and entry.resolve() not in seen:
                bin_paths.append(entry)
                seen.add(entry.resolve())

    if csv_path is None:
        csv_path = _find_case_insensitive(diag_dir, "SHOT_IDX.CSV")

    return bin_paths, csv_path


def _popcount(x: int) -> int:
    return bin(x & 0xFF).count("1")


def _frame_dt_ms(frame: Dict[str, Any], shot_ts_ms: int) -> int:
    dt = frame.get("dt_ms")
    if dt is not None:
        return int(dt)
    return int(frame.get("uptime_ms", 0)) - int(shot_ts_ms)


def _frame_b1_ext_hi8(frame: Dict[str, Any]) -> int:
    if not frame.get("sources", {}).get("afx_b1"):
        return 0
    hi8 = frame.get("b1_ext_flags")
    if hi8 is not None:
        return int(hi8) & 0xFF
    raw16 = frame.get("b1_ext_flags16")
    return ((int(raw16) >> 8) & 0xFF) if raw16 is not None else 0


def _frame_is_eye_locked(frame: Dict[str, Any]) -> bool:
    srcs = frame.get("sources", {})
    if srcs.get("l2t1") and frame.get("final_part") in _EYE_PART_IDS:
        return True
    if srcs.get("afx_b1") and (_frame_b1_ext_hi8(frame) & B1_EXT_L5_EYE):
        return True
    return False


def _compute_window_area_ratio(frame: Dict[str, Any]) -> Optional[float]:
    """Compute post-B1 / L4 window area relative to pre-B1 CV box area."""
    pre = frame.get("pre_box")
    if not pre or pre["w"] <= 0 or pre["h"] <= 0:
        return None
    cv_w = float(frame.get("cv_w") or DEFAULT_CV_W)
    cv_h = float(frame.get("cv_h") or DEFAULT_CV_H)
    pre_norm = (pre["w"] * pre["h"]) / max(1.0, cv_w * cv_h)
    if pre_norm <= 0.0:
        return None

    l4 = frame.get("l4_box")
    if l4 and l4["w"] > 0 and l4["h"] > 0:
        l4_norm = (l4["w"] * l4["h"]) / float(SENSOR_FX_W * SENSOR_FX_H)
        return round(l4_norm / pre_norm, 3)

    post = frame.get("post_box")
    if post and post["w"] > 0 and post["h"] > 0:
        post_norm = (post["w"] * post["h"]) / max(1.0, cv_w * cv_h)
        return round(post_norm / pre_norm, 3)

    return None


def analyze_shot_af_strategy(shot: Dict[str, Any]) -> Dict[str, Any]:
    """Run automated per-shot AF strategy & dual-model forensics over a shot timeline."""
    frames: List[Dict[str, Any]] = shot.get("frames") or []
    shot_ts = int(shot.get("shot_ts_ms", 0))
    anchor = shot.get("anchor_frame")
    if anchor is None and frames:
        aidx = shot.get("anchor_index")
        if aidx is not None and 0 <= aidx < len(frames):
            anchor = frames[aidx]
        else:
            anchor = min(frames, key=lambda fr: abs(_frame_dt_ms(fr, shot_ts)))

    pre_frames = [fr for fr in frames if _frame_dt_ms(fr, shot_ts) <= 0]
    pre_1s_frames = [fr for fr in frames if -1000 <= _frame_dt_ms(fr, shot_ts) <= 0]
    eval_pre = pre_frames if pre_frames else frames
    anchor_dt = _frame_dt_ms(anchor, shot_ts) if anchor is not None else 0

    # 1. Pre-shutter target stability ([-1000 ms .. 0 ms])
    gid_switches = 0
    prev_gid: Optional[int] = None
    last_switch_dt: Optional[int] = None
    policy_override_frames = 0

    for fr in pre_1s_frames:
        if not fr.get("sources", {}).get("l2t1"):
            continue
        sgid = fr.get("stock_gid")
        fgid = fr.get("final_gid")
        if sgid is not None and fgid is not None and sgid != fgid:
            policy_override_frames += 1
        if fgid is not None and fgid >= 0:
            if prev_gid is not None and fgid != prev_gid:
                gid_switches += 1
                last_switch_dt = _frame_dt_ms(fr, shot_ts)
            prev_gid = fgid

    anchor_l2 = bool(anchor and anchor.get("sources", {}).get("l2t1"))
    anchor_stock_gid = anchor.get("stock_gid") if anchor_l2 else None
    anchor_final_gid = anchor.get("final_gid") if anchor_l2 else None
    policy_override_at_anchor = bool(
        anchor_l2
        and anchor_stock_gid is not None
        and anchor_final_gid is not None
        and anchor_stock_gid != anchor_final_gid
    )

    # 2. Part hierarchy & eye-lock verdict
    pre_before_anchor = [
        fr for fr in pre_frames
        if (anchor is None or fr is not anchor) and _frame_dt_ms(fr, shot_ts) < anchor_dt
    ]
    pre_eye_frames = sum(1 for fr in pre_before_anchor if _frame_is_eye_locked(fr))
    anchor_is_eye = _frame_is_eye_locked(anchor) if anchor is not None else False
    anchor_part = anchor.get("final_part_name") if anchor_l2 else None
    anchor_part_id = anchor.get("final_part") if anchor_l2 else None
    eye_drop_at_shutter = bool(
        pre_eye_frames > 0
        and anchor is not None
        and not anchor_is_eye
        and anchor_l2
        and (anchor_part_id in _NON_EYE_PART_IDS or anchor_part_id == -1)
    )

    b1_mutated_frames = sum(1 for fr in eval_pre if fr.get("b1_mutated"))
    b1_mutated_rate = round(b1_mutated_frames / len(eval_pre), 3) if eval_pre else 0.0

    area_ratio: Optional[float] = None
    if anchor is not None:
        area_ratio = _compute_window_area_ratio(anchor)
    if area_ratio is None:
        ratios = [
            r for fr in eval_pre
            if fr.get("b1_mutated")
            for r in (_compute_window_area_ratio(fr),)
            if r is not None
        ]
        if ratios:
            area_ratio = round(sum(ratios) / len(ratios), 3)

    part_stability = {
        "pre_eye_frames": pre_eye_frames,
        "anchor_part": anchor_part,
        "anchor_is_eye": anchor_is_eye,
        "eye_drop_at_shutter": eye_drop_at_shutter,
        "b1_mutated_frames": b1_mutated_frames,
        "b1_mutated_rate": b1_mutated_rate,
        "l4_window_area_ratio": area_ratio,
    }

    # 3. Tracking source & occlusion coasting mix in pre-shutter window
    mix_counts = {"DET": 0, "TRK": 0, "PRED": 0, "COAST": 0, "MANUAL": 0}
    coast_frames = 0
    manual_frames = 0
    det_ages: List[int] = []

    for fr in eval_pre:
        srcs = fr.get("sources", {})
        is_manual = bool(fr.get("manual"))
        is_coast = bool(fr.get("coast"))
        if is_manual:
            manual_frames += 1
        if is_coast:
            coast_frames += 1
        if is_manual:
            mix_counts["MANUAL"] += 1
        elif is_coast:
            mix_counts["COAST"] += 1
        elif srcs.get("l2t1"):
            ps = fr.get("pos_src_name")
            if ps in mix_counts:
                mix_counts[ps] += 1
        if srcs.get("l2t1") and fr.get("det_age") is not None:
            det_ages.append(int(fr["det_age"]))

    anchor_det_age = int(anchor["det_age"]) if (anchor_l2 and anchor.get("det_age") is not None) else None
    shutter_during_coast = bool(anchor is not None and anchor.get("coast"))
    shutter_high_det_age = bool(anchor_det_age is not None and anchor_det_age >= 6)

    tracking_source_mix = {
        "DET": mix_counts["DET"],
        "TRK": mix_counts["TRK"],
        "PRED": mix_counts["PRED"],
        "COAST": mix_counts["COAST"],
        "MANUAL": mix_counts["MANUAL"],
        "pre_shutter_frames": len(eval_pre),
        "coast_frames": coast_frames,
        "manual_frames": manual_frames,
        "shutter_during_coast": shutter_during_coast,
        "shutter_high_det_age": shutter_high_det_age,
        "anchor_det_age": anchor_det_age,
        "max_det_age_pre_shutter": max(det_ages) if det_ages else None,
    }

    # 4. Dual-Model Core 1 + Core 2 contribution
    c2_kind_counts: Dict[str, int] = {}
    c2_active_frames = 0
    c2_zoom_frames = 0
    peak_c2_zoom_q8 = 0
    c2_confs: List[int] = []
    rescue_or_hold_frames = 0
    pol_guard_frames = 0
    cvt_active_frames = 0
    vip_locked_frames = 0

    for fr in frames:
        if not fr.get("sources", {}).get("afx_b1"):
            continue
        hi8 = _frame_b1_ext_hi8(fr)
        ck = fr.get("c2_kind") or 0
        ck_name = fr.get("c2_kind_name") or C2_KIND_NAMES.get(ck, f"C2_{ck}")
        zq8 = int(fr.get("c2_zoom_q8") or 0)
        conf = int(fr.get("c2_conf") or 0)

        if ck != 0:
            c2_kind_counts[ck_name] = c2_kind_counts.get(ck_name, 0) + 1
        is_c2_act = bool(hi8 & B1_EXT_C2_ACTIVE) or (ck != 0 and (conf > 0 or zq8 > 0))
        if is_c2_act:
            c2_active_frames += 1
            if conf > 0:
                c2_confs.append(conf)
        if bool(hi8 & B1_EXT_C2_ZOOM) or zq8 > 256:
            c2_zoom_frames += 1
        if zq8 > peak_c2_zoom_q8:
            peak_c2_zoom_q8 = zq8
        if hi8 & B1_EXT_RESCUE_OR_HOLD:
            rescue_or_hold_frames += 1
        if hi8 & B1_EXT_POL_GUARD:
            pol_guard_frames += 1
        if hi8 & B1_EXT_CVT_ACTIVE:
            cvt_active_frames += 1
        if (hi8 & B1_EXT_VIP_LOCKED) or (fr.get("vip_id") is not None and fr["vip_id"] >= 0):
            vip_locked_frames += 1

    dominant_c2_kind = (
        max(c2_kind_counts.items(), key=lambda kv: (kv[1], kv[0]))[0]
        if c2_kind_counts
        else "NONE"
    )
    anchor_b1 = bool(anchor and anchor.get("sources", {}).get("afx_b1"))
    dual_model = {
        "dominant_c2_kind": dominant_c2_kind,
        "c2_kind_counts": c2_kind_counts,
        "c2_active_frames": c2_active_frames,
        "c2_zoom_frames": c2_zoom_frames,
        "peak_c2_zoom_x": round(peak_c2_zoom_q8 / 256.0, 2) if peak_c2_zoom_q8 > 0 else 0.0,
        "mean_c2_conf": round(sum(c2_confs) / len(c2_confs), 1) if c2_confs else None,
        "anchor_c2_kind": anchor.get("c2_kind_name") if anchor_b1 else None,
        "anchor_c2_conf": anchor.get("c2_conf") if anchor_b1 else None,
        "anchor_b1_ext_flags": anchor.get("b1_ext_flag_names", []) if anchor_b1 else [],
        "rescue_or_hold_frames": rescue_or_hold_frames,
        "pol_guard_frames": pol_guard_frames,
        "cvt_active_frames": cvt_active_frames,
        "vip_locked_frames": vip_locked_frames,
    }

    # 5. 37x25 PDAF bimodal depth conflict
    pdaf_valid_frames = 0
    bimodal_frames = 0
    depth_shrunk_frames = 0
    bin_gaps: List[int] = []

    for fr in frames:
        if fr.get("depth_shrunk"):
            depth_shrunk_frames += 1
        if fr.get("sources", {}).get("pdaf_depth"):
            pdaf_valid_frames += 1
            bg = fr.get("bin_gap")
            if bg is not None:
                bin_gaps.append(int(bg))
                if int(bg) >= 3:
                    bimodal_frames += 1

    anchor_pdaf = bool(anchor and anchor.get("sources", {}).get("pdaf_depth"))
    anchor_bin_gap = int(anchor["bin_gap"]) if (anchor_pdaf and anchor.get("bin_gap") is not None) else None
    anchor_depth_shrunk = bool(anchor and anchor.get("depth_shrunk"))
    bimodal_bg_risk = bool(
        anchor_bin_gap is not None and anchor_bin_gap >= 4 and not anchor_depth_shrunk
    )

    pdaf_depth = {
        "valid_frames": pdaf_valid_frames,
        "bimodal_frames": bimodal_frames,
        "depth_shrunk_frames": depth_shrunk_frames,
        "max_bin_gap": max(bin_gaps) if bin_gaps else None,
        "anchor_bin_gap": anchor_bin_gap,
        "anchor_depth_shrunk": anchor_depth_shrunk,
        "bimodal_bg_risk": bimodal_bg_risk,
    }

    # 6. Actionable tags, verdict & concise diagnostic notes
    tags: List[str] = []
    notes: List[str] = []

    in_focus_val = (
        anchor.get("in_focus")
        if (anchor is not None and anchor.get("in_focus") is not None)
        else shot.get("recipe", {}).get("in_focus")
    )

    if dual_model["c2_zoom_frames"] > 0 and dominant_c2_kind != "NONE":
        tags.append("DUAL_NPU_ZOOM_LOCK")
        notes.append(
            f"Dual-NPU {dominant_c2_kind} zoom active ({c2_zoom_frames}f, peak {dual_model['peak_c2_zoom_x']:.2f}x"
            + (f", mean conf {dual_model['mean_c2_conf']}" if dual_model["mean_c2_conf"] is not None else "")
            + ")."
        )
    elif c2_active_frames > 0 and dominant_c2_kind != "NONE":
        notes.append(f"Dual-NPU {dominant_c2_kind} active on {c2_active_frames}f (1.0x patrol).")

    if depth_shrunk_frames > 0:
        tags.append("B1_DEPTH_DECOY_TRIMMED")
        notes.append(
            f"Hook B1 trimmed background PDAF bleed on {depth_shrunk_frames}f"
            + (f" (max bin_gap={pdaf_depth['max_bin_gap']})." if pdaf_depth["max_bin_gap"] is not None else ".")
        )

    if policy_override_at_anchor and gid_switches == 0:
        tags.append("POLICY_ANTI_HIJACK_HELD")
        notes.append(
            f"SubjectPolicy/VIP held GID {anchor_final_gid} against stock Nikon GID {anchor_stock_gid} at shutter."
        )

    if eye_drop_at_shutter:
        tags.append("EYE_DROP_AT_SHUTTER")
        notes.append(
            f"Eye/cockpit lock ({pre_eye_frames}f pre-shutter) downgraded to {anchor_part or 'NONE'} at shutter."
        )

    if gid_switches > 0:
        tags.append("PRE_SHUTTER_GID_SWITCH")
        dt_part = f" (last switch at {last_switch_dt} ms)" if last_switch_dt is not None else ""
        notes.append(f"Primary target final_gid switched {gid_switches}x within 1.0 s before shutter{dt_part}.")

    if shutter_during_coast:
        tags.append("SHUTTER_DURING_COAST")
        notes.append(
            f"Shutter released while tracker was COASTING (coast_frames={coast_frames}"
            + (f", anchor det_age={anchor_det_age}" if anchor_det_age is not None else "")
            + ")."
        )
    elif shutter_high_det_age:
        tags.append("HIGH_DET_AGE_AT_SHUTTER")
        notes.append(f"Shutter released with stale detector hit (det_age={anchor_det_age} >= 6 frames).")

    if bimodal_bg_risk:
        tags.append("BIMODAL_BG_RISK")
        notes.append(
            f"Bimodal PDAF depth separation at shutter (bin_gap={anchor_bin_gap} >= 4) without B1 DEPTH_SHRUNK protection."
        )

    if in_focus_val is False:
        tags.append("UNFOCUSED_RELEASE")
        notes.append("AFT1 in_focus latch was 0 (unlocked) at shutter release.")

    if rescue_or_hold_frames > 0:
        notes.append(f"Core 2 IPU rescue / PLN1 rigid cockpit hold active on {rescue_or_hold_frames}f.")
    if pol_guard_frames > 0:
        notes.append(f"ZSP1 anatomical pose lock / depth spike guard active on {pol_guard_frames}f.")
    if cvt_active_frames > 0:
        notes.append(f"CVT1 threshold override / Birds AF-ON low-threshold active on {cvt_active_frames}f.")

    if not frames:
        verdict = "NO_FRAMES"
    elif any(t in _AF_RISK_TAGS for t in tags):
        verdict = "RISK"
    elif any(t in _AF_WARN_TAGS for t in tags):
        verdict = "WARN"
    else:
        verdict = "OK"

    if not notes and frames:
        notes.append("Stable AF tracking across pre-shutter window with no strategy warnings.")

    return {
        "verdict": verdict,
        "tags": tags,
        "notes": notes,
        "gid_switches_pre_shutter": gid_switches,
        "policy_override_at_anchor": policy_override_at_anchor,
        "target_stability": {
            "gid_switches_pre_shutter": gid_switches,
            "policy_override_at_anchor": policy_override_at_anchor,
            "policy_override_frames": policy_override_frames,
            "anchor_stock_gid": anchor_stock_gid,
            "anchor_final_gid": anchor_final_gid,
            "last_gid_switch_dt_ms": last_switch_dt,
        },
        "part_stability": part_stability,
        "tracking_source_mix": tracking_source_mix,
        "dual_model": dual_model,
        "pdaf_depth": pdaf_depth,
    }


def session_af_strategy_summary(shots: Sequence[Dict[str, Any]]) -> Dict[str, Any]:
    """Aggregate per-shot af_diagnosis metrics into a session-level AF strategy summary."""
    verdict_counts: Dict[str, int] = {"OK": 0, "WARN": 0, "RISK": 0, "NO_FRAMES": 0}
    tag_counts: Dict[str, int] = {}
    c2_kind_counts: Dict[str, int] = {}
    shots_analyzed = 0
    peak_zoom_x = 0.0

    for s in shots:
        diag = s.get("af_diagnosis")
        if diag is None:
            diag = analyze_shot_af_strategy(s)
        v = diag["verdict"]
        verdict_counts[v] = verdict_counts.get(v, 0) + 1
        if v != "NO_FRAMES":
            shots_analyzed += 1
        for t in diag["tags"]:
            tag_counts[t] = tag_counts.get(t, 0) + 1
        dm = diag["dual_model"]
        dk = dm["dominant_c2_kind"]
        if dk and dk != "NONE":
            c2_kind_counts[dk] = c2_kind_counts.get(dk, 0) + 1
        if dm["peak_c2_zoom_x"] > peak_zoom_x:
            peak_zoom_x = dm["peak_c2_zoom_x"]

    return {
        "shots_analyzed": shots_analyzed,
        "verdict_counts": verdict_counts,
        "tag_counts": tag_counts,
        "c2_kind_counts": c2_kind_counts,
        "pre_shutter_gid_switch_shots": tag_counts.get("PRE_SHUTTER_GID_SWITCH", 0),
        "eye_drop_at_shutter_shots": tag_counts.get("EYE_DROP_AT_SHUTTER", 0),
        "shutter_during_coast_shots": tag_counts.get("SHUTTER_DURING_COAST", 0),
        "bimodal_bg_risk_shots": tag_counts.get("BIMODAL_BG_RISK", 0),
        "depth_trimmed_shots": tag_counts.get("B1_DEPTH_DECOY_TRIMMED", 0),
        "dual_npu_zoom_shots": tag_counts.get("DUAL_NPU_ZOOM_LOCK", 0),
        "policy_override_shots": tag_counts.get("POLICY_ANTI_HIJACK_HELD", 0),
        "unfocused_release_shots": tag_counts.get("UNFOCUSED_RELEASE", 0),
        "peak_c2_zoom_x": round(peak_zoom_x, 2),
    }


def load_replay_dataset(
    target: Path,
    csv_path: Optional[Path] = None,
) -> Dict[str, Any]:
    """Load SHOTS_00..03.BIN + SHOT_IDX.CSV and reconstruct full burst timelines."""
    target = Path(target)
    if not target.exists():
        raise FileNotFoundError(f"Path does not exist: {target}")

    bin_paths, discovered_csv = _discover_inputs(target, csv_path)
    parsed_files: List[Dict[str, Any]] = []
    all_errors: List[str] = []
    all_warnings: List[str] = []

    for bp in bin_paths:
        pf = parse_shots_bin_bytes(bp.read_bytes(), str(bp))
        parsed_files.append(pf)
        for e in pf["errors"]:
            all_errors.append(f"{bp.name}: {e}")
        for w in pf["warnings"]:
            all_warnings.append(f"{bp.name}: {w}")

    # Order valid files by monotonic (file_gen, file_slot) ascending
    valid_files = [f for f in parsed_files if f["valid_header"]]
    valid_files.sort(key=lambda f: (f["header"]["file_gen"], f["header"]["file_slot"]))

    # Collect chunks in file_gen chronological order & build per-boot_seq unified timeline
    ordered_chunks: List[Dict[str, Any]] = []
    timelines_by_boot: Dict[int, Dict[Tuple[int, int], Dict[str, Any]]] = {}

    for pf in valid_files:
        for ch in pf["chunks"]:
            ordered_chunks.append(ch)
            bseq = ch["boot_seq"]
            tl = timelines_by_boot.setdefault(bseq, {})
            for fr in ch["frames"]:
                key = (fr["uptime_ms"], fr["frame_id"])
                prev = tl.get(key)
                if prev is None or _popcount(fr["src_valid_mask"]) >= _popcount(prev["src_valid_mask"]):
                    tl[key] = fr

    # Sort each boot_seq's unified timeline by (uptime_ms, frame_id)
    sorted_timelines: Dict[int, List[Dict[str, Any]]] = {}
    for bseq, mapping in timelines_by_boot.items():
        sorted_timelines[bseq] = [mapping[k] for k in sorted(mapping.keys())]

    # Parse SHOT_IDX.CSV if present
    csv_info: Optional[Dict[str, Any]] = None
    csv_by_key: Dict[Tuple[int, int], Dict[str, Any]] = {}
    if discovered_csv and discovered_csv.is_file():
        csv_info = parse_shot_idx_csv(discovered_csv)
        all_errors.extend(csv_info["errors"])
        for row in csv_info["rows"]:
            csv_by_key[(row["boot_seq"] or 0, row["shot_seq"] or 0)] = row

    # Reconstruct every shot's full [window_lo_ms .. window_hi_ms] trajectory!
    shots: List[Dict[str, Any]] = []
    seen_shot_keys = set()

    for ch in ordered_chunks:
        bseq = ch["boot_seq"]
        sseq = ch["shot_seq"]
        seen_shot_keys.add((bseq, sseq))

        win_lo = ch["window_lo_ms"]
        win_hi = ch["window_hi_ms"]
        shot_ts = ch["shot_ts_ms"]
        if win_lo == 0 and win_hi == 0 and ch["frames"]:
            win_lo = ch["frames"][0]["uptime_ms"]
            win_hi = ch["frames"][-1]["uptime_ms"]

        tl = sorted_timelines.get(bseq, [])
        reconstructed: List[Dict[str, Any]] = []
        for fr in tl:
            if win_lo <= fr["uptime_ms"] <= win_hi:
                fr_copy = dict(fr)
                fr_copy["dt_ms"] = fr["uptime_ms"] - shot_ts
                reconstructed.append(fr_copy)

        # Fallback if window bounds excluded chunk's own frames
        if not reconstructed and ch["frames"]:
            for fr in ch["frames"]:
                fr_copy = dict(fr)
                fr_copy["dt_ms"] = fr["uptime_ms"] - shot_ts
                reconstructed.append(fr_copy)

        # Find anchor frame index (exact anchor_frame_id preferred, else closest to shot_ts_ms)
        anchor_idx: Optional[int] = None
        if reconstructed:
            for idx, fr in enumerate(reconstructed):
                if fr["frame_id"] == ch["anchor_frame_id"]:
                    anchor_idx = idx
                    break
            if anchor_idx is None:
                anchor_idx = min(
                    range(len(reconstructed)),
                    key=lambda i: abs(reconstructed[i]["dt_ms"]),
                )

        anchor_frame = reconstructed[anchor_idx] if anchor_idx is not None else None
        csv_row = csv_by_key.get((bseq, sseq))

        # Paired status: has DCF stem or file_id and no UNPAIRED_OPEN flag
        unpaired = bool(ch["integrity_flags"] & (1 << 4)) or (
            not ch["dcf_stem"] and ch["file_id"] == 0
        )

        shot_entry = {
            "boot_seq": bseq,
            "shot_seq": sseq,
            "shot_ts_ms": shot_ts,
            "shot_ts_fmt": ch["shot_ts_fmt"],
            "anchor_frame_id": ch["anchor_frame_id"],
            "anchor_index": anchor_idx,
            "window_lo_ms": win_lo,
            "window_hi_ms": win_hi,
            "dcf_stem": ch["dcf_stem"] or (csv_row["dcf_stem"] if csv_row else ""),
            "file_id": ch["file_id"],
            "file_mask": ch["file_mask"],
            "files": ch["files"],
            "cards": ch["cards"],
            "open_dt_ms": ch["open_dt_ms"],
            "integrity_flags": ch["integrity_flags"],
            "integrity_flag_names": ch["integrity_flag_names"],
            "paired": not unpaired,
            "recipe": ch["recipe"],
            "file_slot": ch["file_slot"],
            "file_gen": ch["file_gen"],
            "bin_offset": ch["bin_offset"],
            "payload_crc32": ch["payload_crc32"],
            "stored_frame_count": ch["stored_frame_count"],
            "reconstructed_frame_count": len(reconstructed),
            "reconstructed_from_burst": len(reconstructed) > ch["stored_frame_count"],
            "anchor_frame": anchor_frame,
            "frames": reconstructed,
            "csv_row": csv_row,
            "source": "bin+csv" if csv_row else "bin",
        }
        shots.append(shot_entry)

    # Include CSV-only shots if any exist without a matching binary chunk
    if csv_info:
        for row in csv_info["rows"]:
            key = (row["boot_seq"] or 0, row["shot_seq"] or 0)
            if key in seen_shot_keys:
                continue
            status_str = row.get("status", "")
            unpaired = "UNPAIRED" in status_str.upper() or (
                not row["dcf_stem"] and (row["file_id"] or 0) == 0
            )
            shots.append(
                {
                    "boot_seq": key[0],
                    "shot_seq": key[1],
                    "shot_ts_ms": row["uptime_ms"] or 0,
                    "shot_ts_fmt": row["uptime_fmt"],
                    "anchor_frame_id": row["frame_id"] or 0,
                    "anchor_index": None,
                    "window_lo_ms": max(0, (row["uptime_ms"] or 0) - 1500),
                    "window_hi_ms": (row["uptime_ms"] or 0) + 500,
                    "dcf_stem": row["dcf_stem"],
                    "file_id": row["file_id"] or 0,
                    "file_mask": 0,
                    "files": [x for x in row["files"].split("+") if x] if row["files"] else [],
                    "cards": [x for x in row["cards"].split("+") if x] if row["cards"] else [],
                    "open_dt_ms": row["open_dt_ms"] or 0,
                    "integrity_flags": 0,
                    "integrity_flag_names": [
                        tok for tok in status_str.replace("|", ",").split(",")
                        if tok and tok.upper() != "OK"
                    ],
                    "paired": not unpaired,
                    "recipe": {
                        "af_area_low8": 0,
                        "af_area_name": row["af_area"] or "UNKNOWN",
                        "focus_mode": 0,
                        "focus_mode_name": row["focus_mode"] or "UNKNOWN",
                        "subj_mode": 0,
                        "subj_mode_name": row["subj_mode"] or "UNKNOWN",
                        "shutter_flags": 0,
                        "shutter_flag_names": ["IN_FOCUS"] if row["in_focus"] else [],
                        "in_focus": bool(row["in_focus"]) if row["in_focus"] is not None else False,
                        "sw1": False,
                        "sw2": False,
                        "silent": False,
                        "c64_slot": row["c64_slot"] or 0,
                        "hdf_style": 0,
                        "hdf_style_name": row["hdf"] or "OFF",
                        "hdf_level": 0,
                        "hdf_label": row["hdf"] or "OFF",
                        "grain_size": 0,
                        "grain_size_name": row["grain"] or "OFF",
                        "grain_intensity": 0,
                        "grain_label": row["grain"] or "OFF",
                        "recipe_flags": 0,
                        "recipe_flag_names": [],
                        "fs_on": bool(row["film_style"] and row["film_style"].upper() not in ("0", "OFF")),
                        "lut_still": bool(row["lut_on"]),
                        "raw_apply": bool(row["raw_apply"]),
                        "lp_on": bool(row["livephoto"]),
                        "mp02": "MP02" in (row["files"] or "").upper(),
                        "xm6": False,
                        "film_style": _parse_int_opt(row["film_style"], 0) or 0,
                    },
                    "file_slot": row["bin_slot"],
                    "file_gen": None,
                    "bin_offset": row["bin_off"],
                    "payload_crc32": None,
                    "stored_frame_count": row["trk_frames"] or 0,
                    "reconstructed_frame_count": 0,
                    "reconstructed_from_burst": False,
                    "anchor_frame": None,
                    "frames": [],
                    "csv_row": row,
                    "source": "csv_only",
                }
            )

    shots.sort(key=lambda s: (s["boot_seq"], s["shot_seq"], s["shot_ts_ms"]))

    # Attach automated per-shot AF strategy diagnosis and compute session summary
    for s in shots:
        s["af_diagnosis"] = analyze_shot_af_strategy(s)
    af_strategy_summary = session_af_strategy_summary(shots)

    # Aggregate summary metrics
    flag_counts: Dict[str, int] = {}
    for s in shots:
        for fl in s["integrity_flag_names"]:
            flag_counts[fl] = flag_counts.get(fl, 0) + 1

    chunks_verified = sum(len(f["chunks"]) for f in parsed_files)
    chunks_corrupt = sum(f["corrupt_chunks"] for f in parsed_files)
    total_tl_frames = sum(len(tl) for tl in sorted_timelines.values())

    return {
        "input_path": str(target),
        "disclaimer": IN_FOCUS_DISCLAIMER,
        "csv_path": str(discovered_csv) if discovered_csv else None,
        "shots_files": [
            {
                "path": f["path"],
                "size": f["size"],
                "valid_header": f["valid_header"],
                "file_slot": f["header"]["file_slot"] if f["header"] else None,
                "file_gen": f["header"]["file_gen"] if f["header"] else None,
                "boot_seq": f["header"]["boot_seq"] if f["header"] else None,
                "build_id": f["header"]["build_id"] if f["header"] else None,
                "chunks_verified": len(f["chunks"]),
                "corrupt_chunks": f["corrupt_chunks"],
                "clean_eof": f["clean_eof"],
                "errors": f["errors"],
                "warnings": f["warnings"],
            }
            for f in valid_files
        ]
        + [
            {
                "path": f["path"],
                "size": f["size"],
                "valid_header": False,
                "file_slot": None,
                "file_gen": None,
                "boot_seq": None,
                "build_id": None,
                "chunks_verified": 0,
                "corrupt_chunks": f["corrupt_chunks"],
                "clean_eof": False,
                "errors": f["errors"],
                "warnings": f["warnings"],
            }
            for f in parsed_files
            if not f["valid_header"]
        ],
        "summary": {
            "shot_count": len(shots),
            "paired_count": sum(1 for s in shots if s["paired"]),
            "unpaired_count": sum(1 for s in shots if not s["paired"]),
            "chunks_verified": chunks_verified,
            "chunks_corrupt": chunks_corrupt,
            "total_timeline_frames": total_tl_frames,
            "burst_reconstructed_shots": sum(1 for s in shots if s["reconstructed_from_burst"]),
            "integrity_flag_counts": flag_counts,
            "integrity_ok": (chunks_corrupt == 0 and len(all_errors) == 0),
        },
        "af_strategy_summary": af_strategy_summary,
        "errors": all_errors,
        "warnings": all_warnings,
        "shots": shots,
    }


def summarize_for_diag_decode(target: Path) -> Optional[Dict[str, Any]]:
    """Lightweight summary hook called by z8_diag_decode.py when Phase 2 files exist."""
    bin_paths, csv_path = _discover_inputs(Path(target))
    if not bin_paths and not (csv_path and csv_path.is_file()):
        return None
    ds = load_replay_dataset(Path(target), csv_path)
    summary = dict(ds["summary"])
    summary["present"] = True
    summary["csv_path"] = ds["csv_path"]
    summary["af_strategy_summary"] = ds["af_strategy_summary"]
    summary["shots_files"] = [
        {
            "name": Path(f["path"]).name if f["path"] else None,
            "file_slot": f["file_slot"],
            "file_gen": f["file_gen"],
            "chunks_verified": f["chunks_verified"],
            "corrupt_chunks": f["corrupt_chunks"],
            "clean_eof": f["clean_eof"],
        }
        for f in ds["shots_files"]
    ]
    summary["errors"] = ds["errors"]
    summary["warnings"] = ds["warnings"]
    summary["shots_preview"] = [
        {
            "boot_seq": s["boot_seq"],
            "shot_seq": s["shot_seq"],
            "dcf_stem": s["dcf_stem"],
            "shot_ts_fmt": s["shot_ts_fmt"],
            "paired": s["paired"],
            "in_focus": (
                s["anchor_frame"]["in_focus"]
                if (s["anchor_frame"] and s["anchor_frame"]["in_focus"] is not None)
                else s["recipe"]["in_focus"]
            ),
            "reconstructed_frames": s["reconstructed_frame_count"],
            "stored_frames": s["stored_frame_count"],
            "integrity_flags": s["integrity_flag_names"],
            "af_verdict": s["af_diagnosis"]["verdict"],
            "af_tags": s["af_diagnosis"]["tags"],
        }
        for s in ds["shots"][:32]
    ]
    return summary


# =============================================================================
# 5. Pure-Python .JPG Dimension & Nikon .NEF TIFF-IFD Preview Extractor
# =============================================================================

_SOF_MARKERS = frozenset(
    (0xC0, 0xC1, 0xC2, 0xC3, 0xC5, 0xC6, 0xC7, 0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF)
)


def parse_jpeg_info(data: bytes) -> Dict[str, Any]:
    """Extract (width, height, orientation) from a JPEG stream using pure Python stdlib."""
    n = len(data)
    if n < 4 or data[0:2] != b"\xFF\xD8":
        raise ValueError("Not a valid JPEG (missing SOI FF D8)")

    width = 0
    height = 0
    orientation = 1
    pos = 2

    while pos + 1 < n:
        if data[pos] != 0xFF:
            pos += 1
            continue
        while pos < n and data[pos] == 0xFF:
            pos += 1
        if pos >= n:
            break
        marker = data[pos]
        pos += 1

        if marker == 0xD9 or marker == 0xDA:  # EOI or SOS
            break
        if marker in (0x00, 0x01) or (0xD0 <= marker <= 0xD7):
            continue
        if pos + 2 > n:
            break
        seg_len = (data[pos] << 8) | data[pos + 1]
        if seg_len < 2 or pos + seg_len > n:
            break

        if marker in _SOF_MARKERS and seg_len >= 7:
            height = (data[pos + 3] << 8) | data[pos + 4]
            width = (data[pos + 5] << 8) | data[pos + 6]
        elif marker == 0xE1 and seg_len >= 16 and data[pos + 2 : pos + 8] == b"Exif\x00\x00":
            exif_orient = _parse_tiff_orientation(data[pos + 8 : pos + seg_len])
            if exif_orient is not None:
                orientation = exif_orient

        pos += seg_len

    return {"width": width, "height": height, "orientation": orientation}


def _tiff_endian(data: bytes) -> Optional[str]:
    if len(data) < 8:
        return None
    if data[0:4] == b"II\x2A\x00":
        return "<"
    if data[0:4] == b"MM\x00\x2A":
        return ">"
    return None


def _parse_tiff_orientation(tiff_data: bytes) -> Optional[int]:
    endian = _tiff_endian(tiff_data)
    if not endian:
        return None
    n = len(tiff_data)
    ifd0 = struct.unpack_from(endian + "I", tiff_data, 4)[0]
    if ifd0 + 2 > n:
        return None
    count = struct.unpack_from(endian + "H", tiff_data, ifd0)[0]
    pos = ifd0 + 2
    for _ in range(count):
        if pos + 12 > n:
            break
        tag, typ, cnt = struct.unpack_from(endian + "HHI", tiff_data, pos)
        if tag == 0x0112 and typ == 3 and cnt >= 1:
            val = struct.unpack_from(endian + "H", tiff_data, pos + 8)[0]
            if 1 <= val <= 8:
                return val
        pos += 12
    return None


def _read_tiff_u32_values(data: bytes, endian: str, typ: int, cnt: int, val_off: int) -> List[int]:
    """Read 1 or more unsigned integer values from a TIFF IFD entry."""
    n = len(data)
    if typ == 3:  # SHORT (2 B)
        elem_sz, fmt = 2, endian + "H"
    elif typ in (4, 13):  # LONG / IFD (4 B)
        elem_sz, fmt = 4, endian + "I"
    else:
        return []
    total = elem_sz * cnt
    if total <= 4:
        base = val_off
    else:
        if val_off + 4 > n:
            return []
        base = struct.unpack_from(endian + "I", data, val_off)[0]
    if base + total > n:
        return []
    out: List[int] = []
    for i in range(cnt):
        out.append(struct.unpack_from(fmt, data, base + i * elem_sz)[0])
    return out


def _scan_embedded_jpegs_soi(data: bytes) -> List[bytes]:
    """Safe SOI (FF D8 FF) .. EOI (FF D9) fallback scanner for RAW files."""
    candidates: List[bytes] = []
    n = len(data)
    pos = 0
    while pos < n:
        soi = data.find(b"\xFF\xD8\xFF", pos)
        if soi < 0:
            break
        # Walk JPEG segments to find genuine EOI cleanly
        cur = soi + 2
        found_end: Optional[int] = None
        while cur + 1 < n:
            if data[cur] != 0xFF:
                break
            while cur < n and data[cur] == 0xFF:
                cur += 1
            if cur >= n:
                break
            marker = data[cur]
            cur += 1
            if marker == 0xD9:
                found_end = cur
                break
            if marker == 0xDA:  # Start of Scan -> scan entropy stream for EOI
                eoi = data.find(b"\xFF\xD9", cur)
                if eoi >= 0:
                    found_end = eoi + 2
                break
            if marker in (0x00, 0x01) or (0xD0 <= marker <= 0xD7):
                continue
            if cur + 2 > n:
                break
            seg_len = (data[cur] << 8) | data[cur + 1]
            if seg_len < 2 or cur + seg_len > n:
                break
            cur += seg_len

        if found_end and found_end - soi >= 128:
            candidates.append(data[soi:found_end])
            pos = found_end
        else:
            pos = soi + 3
    return candidates


def extract_preview_jpeg(photo_path: Path) -> Dict[str, Any]:
    """Extract displayable JPEG bytes from a .JPG or Nikon .NEF using pure stdlib."""
    photo_path = Path(photo_path)
    data = photo_path.read_bytes()

    # Case 1: Direct JPEG
    if len(data) >= 3 and data[0:3] == b"\xFF\xD8\xFF":
        info = parse_jpeg_info(data)
        return {
            "path": str(photo_path),
            "source": "jpg",
            "jpeg_bytes": data,
            "width": info["width"],
            "height": info["height"],
            "orientation": info["orientation"],
        }

    # Case 2: TIFF / Nikon NEF -> traverse IFDs + SubIFDs (0x014A) for 0x0201/0x0202
    endian = _tiff_endian(data)
    best_jpeg: Optional[bytes] = None
    root_orientation = 1
    source = "nef_ifd"

    if endian:
        n = len(data)
        ifd0 = struct.unpack_from(endian + "I", data, 4)[0]
        queue: List[int] = [ifd0]
        visited = set()

        while queue:
            ifd_off = queue.pop(0)
            if ifd_off == 0 or ifd_off in visited or ifd_off + 2 > n:
                continue
            visited.add(ifd_off)

            entry_cnt = struct.unpack_from(endian + "H", data, ifd_off)[0]
            pos = ifd_off + 2
            jpg_off: Optional[int] = None
            jpg_len: Optional[int] = None

            for _ in range(entry_cnt):
                if pos + 12 > n:
                    break
                tag, typ, cnt = struct.unpack_from(endian + "HHI", data, pos)
                val_off = pos + 8
                if tag == 0x0112 and ifd_off == ifd0:
                    vals = _read_tiff_u32_values(data, endian, typ, min(cnt, 1), val_off)
                    if vals and 1 <= vals[0] <= 8:
                        root_orientation = vals[0]
                elif tag == 0x014A:  # SubIFDs
                    for sub_off in _read_tiff_u32_values(data, endian, typ, min(cnt, 32), val_off):
                        if sub_off and sub_off not in visited:
                            queue.append(sub_off)
                elif tag == 0x0201:  # JPEGInterchangeFormat
                    vals = _read_tiff_u32_values(data, endian, typ, 1, val_off)
                    if vals:
                        jpg_off = vals[0]
                elif tag == 0x0202:  # JPEGInterchangeFormatLength
                    vals = _read_tiff_u32_values(data, endian, typ, 1, val_off)
                    if vals:
                        jpg_len = vals[0]
                pos += 12

            if jpg_off is not None and jpg_len is not None and jpg_len > 0:
                end = jpg_off + jpg_len
                if end <= n and data[jpg_off : jpg_off + 3] == b"\xFF\xD8\xFF":
                    cand = data[jpg_off:end]
                    if best_jpeg is None or len(cand) > len(best_jpeg):
                        best_jpeg = cand

            # Follow NextIFD pointer
            next_ptr_off = ifd_off + 2 + entry_cnt * 12
            if next_ptr_off + 4 <= n:
                next_ifd = struct.unpack_from(endian + "I", data, next_ptr_off)[0]
                if next_ifd and next_ifd not in visited:
                    queue.append(next_ifd)

    # Fallback: SOI..EOI scanner
    if best_jpeg is None:
        source = "nef_scan"
        cands = _scan_embedded_jpegs_soi(data)
        if cands:
            best_jpeg = max(cands, key=len)

    if best_jpeg is None:
        raise ValueError(f"No embedded JPEG preview found in {photo_path.name}")

    info = parse_jpeg_info(best_jpeg)
    orient = info["orientation"] if info["orientation"] != 1 else root_orientation
    return {
        "path": str(photo_path),
        "source": source,
        "jpeg_bytes": best_jpeg,
        "width": info["width"],
        "height": info["height"],
        "orientation": orient,
    }


def index_photos_dir(photos_dir: Path) -> Dict[str, Path]:
    """Index .JPG/.JPEG/.NEF files by uppercase stem, preferring .JPG over .NEF."""
    index: Dict[str, Path] = {}
    priority = {".JPG": 2, ".JPEG": 2, ".NEF": 1}
    for p in sorted(Path(photos_dir).rglob("*")):
        if not p.is_file():
            continue
        ext = p.suffix.upper()
        if ext not in priority:
            continue
        stem_u = p.stem.upper()
        prev = index.get(stem_u)
        if prev is None or priority[ext] > priority.get(prev.suffix.upper(), 0):
            index[stem_u] = p
    return index


# =============================================================================
# 6. Terminal Summary Table Formatter
# =============================================================================


def format_terminal_table(dataset: Dict[str, Any]) -> str:
    lines: List[str] = []
    sm = dataset["summary"]
    lines.append("=" * 112)
    lines.append("Nikon Z8 Phase 2 Photo AF Replay — SHOTS_00..03.BIN / SHOT_IDX.CSV Summary")
    lines.append(f"Input: {dataset['input_path']} | Shots: {sm['shot_count']} "
                 f"(paired={sm['paired_count']}, unpaired={sm['unpaired_count']}) | "
                 f"Chunks: {sm['chunks_verified']} ok / {sm['chunks_corrupt']} corrupt | "
                 f"Timeline frames: {sm['total_timeline_frames']} | "
                 f"Burst-reconstructed: {sm['burst_reconstructed_shots']}")
    lines.append(f"[NOTE] {IN_FOCUS_DISCLAIMER}")
    af_sum = dataset.get("af_strategy_summary")
    if af_sum and af_sum.get("shots_analyzed", 0) > 0:
        vc = af_sum.get("verdict_counts", {})
        tc = af_sum.get("tag_counts", {})
        tag_str = ", ".join(f"{k}={v}" for k, v in sorted(tc.items())) if tc else "none"
        lines.append(
            f"AF Strategy: analyzed={af_sum['shots_analyzed']} "
            f"(OK={vc.get('OK', 0)}, WARN={vc.get('WARN', 0)}, RISK={vc.get('RISK', 0)}) | "
            f"peak_c2_zoom={af_sum.get('peak_c2_zoom_x', 0.0):.2f}x | tags: {tag_str}"
        )
    lines.append("=" * 112)

    if dataset["errors"]:
        for err in dataset["errors"]:
            lines.append(f"[ERROR] {err}")
    if dataset["warnings"]:
        for warn in dataset["warnings"]:
            lines.append(f"[WARN]  {warn}")

    if not dataset["shots"]:
        lines.append("No shots found.")
        return "\n".join(lines)

    hdr = (
        f"{'Boot':>4} {'Seq':>5} {'Uptime':<12} {'DCF Stem':<10} {'AF':<4} "
        f"{'Src':<4} {'L4 Window (Sensor)':<20} {'PDAF N/F':<8} "
        f"{'VIP/Bird/C2':<22} {'Recipe':<24} {'Frms':>6} {'Flags'}"
    )
    lines.append(hdr)
    lines.append("-" * 112)

    for s in dataset["shots"]:
        af = s["anchor_frame"]
        rec = s["recipe"]
        in_f = af["in_focus"] if (af and af["in_focus"] is not None) else rec["in_focus"]
        af_str = "LOCK" if in_f else "OPEN"
        if af and af["b1_mutated"]:
            af_str = "LK*M" if in_f else "OP*M"

        src_str = (af["pos_src_name"] if (af and af["pos_src_name"]) else "-")[:4]
        if af and af["l4_box"]:
            lb = af["l4_box"]
            l4_str = f"{lb['cx']},{lb['cy']} {lb['w']}x{lb['h']}"
        else:
            l4_str = "-"

        if af and af["sources"]["pdaf_depth"]:
            pdaf_str = f"{af['near_bin']}/{af['far_bin']}"
        else:
            pdaf_str = "-"

        if af and af["sources"]["afx_b1"]:
            vip_s = f"V{af['vip_id']}" if (af["vip_id"] is not None and af["vip_id"] >= 0) else "V-"
            bf_s = (af["bird_fsm_name"] or "-")[:6]
            c2_s = f"{af['c2_zoom']:.1f}x" if af["c2_zoom"] else "-"
            vbc_str = f"{vip_s} {bf_s} {c2_s}"
        else:
            vbc_str = "-"

        rec_parts = []
        if rec["c64_slot"]:
            rec_parts.append(f"C{rec['c64_slot']}")
        if rec["fs_on"]:
            rec_parts.append(f"FS{rec['film_style']}")
        if rec["hdf_label"] != "OFF":
            rec_parts.append(f"HDF:{rec['hdf_label'][:6]}")
        if rec["grain_label"] != "OFF":
            rec_parts.append(f"GR:{rec['grain_label'][:5]}")
        if rec["lut_still"]:
            rec_parts.append("LUT")
        if rec["raw_apply"]:
            rec_parts.append("RAW")
        if rec["lp_on"]:
            rec_parts.append("LP")
        rec_str = " ".join(rec_parts) if rec_parts else "STD"

        frm_str = f"{s['reconstructed_frame_count']}/{s['stored_frame_count']}"
        flags_str = ",".join(s["integrity_flag_names"]) if s["integrity_flag_names"] else "OK"

        lines.append(
            f"{s['boot_seq']:>4} {s['shot_seq']:>5} {s['shot_ts_fmt']:<12} "
            f"{(s['dcf_stem'] or '-'):<10} {af_str:<4} {src_str:<4} {l4_str:<20} "
            f"{pdaf_str:<8} {vbc_str:<22} {rec_str[:24]:<24} {frm_str:>6} {flags_str}"
        )

    return "\n".join(lines)


# =============================================================================
# 7. Self-Contained Zero-Dependency Interactive HTML Player (--html)
# =============================================================================


def _encode_embedded_photo(photo_path: Path) -> Dict[str, Any]:
    prev = extract_preview_jpeg(photo_path)
    b64 = base64.b64encode(prev["jpeg_bytes"]).decode("ascii")
    return {
        "name": photo_path.name,
        "source": prev["source"],
        "width": prev["width"],
        "height": prev["height"],
        "orientation": prev["orientation"],
        "data_url": f"data:image/jpeg;base64,{b64}",
    }


def build_replay_html(
    dataset: Dict[str, Any],
    shots_subset: Optional[List[Dict[str, Any]]] = None,
    embedded_photos: Optional[Dict[str, Dict[str, Any]]] = None,
) -> str:
    """Render a 100% offline, zero-dependency interactive HTML5 Canvas AF replay player."""
    shots = shots_subset if shots_subset is not None else dataset["shots"]
    photos_map = embedded_photos or {}

    payload = {
        "input_path": Path(dataset["input_path"]).name,
        "disclaimer": IN_FOCUS_DISCLAIMER,
        "summary": dataset["summary"],
        "af_strategy_summary": dataset.get("af_strategy_summary") or session_af_strategy_summary(shots),
        "sensor": {"w": SENSOR_FX_W, "h": SENSOR_FX_H, "pdaf_cols": PDAF_GRID_COLS, "pdaf_rows": PDAF_GRID_ROWS},
        "shots": [
            {
                "boot_seq": s["boot_seq"],
                "shot_seq": s["shot_seq"],
                "shot_ts_ms": s["shot_ts_ms"],
                "shot_ts_fmt": s["shot_ts_fmt"],
                "anchor_frame_id": s["anchor_frame_id"],
                "anchor_index": s["anchor_index"],
                "window_lo_ms": s["window_lo_ms"],
                "window_hi_ms": s["window_hi_ms"],
                "dcf_stem": s["dcf_stem"],
                "file_id": s["file_id"],
                "files": s["files"],
                "cards": s["cards"],
                "open_dt_ms": s["open_dt_ms"],
                "paired": s["paired"],
                "integrity_flag_names": s["integrity_flag_names"],
                "stored_frame_count": s["stored_frame_count"],
                "reconstructed_frame_count": s["reconstructed_frame_count"],
                "reconstructed_from_burst": s["reconstructed_from_burst"],
                "recipe": s["recipe"],
                "af_diagnosis": s.get("af_diagnosis") or analyze_shot_af_strategy(s),
                "frames": s["frames"],
                "photo": photos_map.get(f"{s['boot_seq']}:{s['shot_seq']}")
                or photos_map.get((s["dcf_stem"] or "").upper()),
            }
            for s in shots
        ],
    }

    # Prevent </script> breakout in embedded JSON
    safe_json = json.dumps(payload, ensure_ascii=False).replace("</", "<\\/")
    title_str = html_mod.escape(f"Z8 Photo AF Replay ({len(shots)} shots)")
    disclaimer_html = html_mod.escape(IN_FOCUS_DISCLAIMER)

    return f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{title_str}</title>
<style>
:root {{
  --bg: #0f1117;
  --panel: #171a23;
  --panel-alt: #1e2330;
  --border: #2c3345;
  --text: #e6ebf5;
  --muted: #93a0b8;
  --accent: #38bdf8;
  --ok: #22c55e;
  --warn: #f59e0b;
  --err: #ef4444;
}}
* {{ box-sizing: border-box; }}
body {{
  margin: 0;
  font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, Helvetica, Arial, sans-serif;
  background: var(--bg);
  color: var(--text);
  font-size: 13px;
  line-height: 1.4;
}}
.banner {{
  background: #271e0f;
  border-bottom: 1px solid #854d0e;
  color: #fde68a;
  padding: 7px 14px;
  font-size: 12px;
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
}}
.banner strong {{ color: #fbbf24; }}
.layout {{
  display: grid;
  grid-template-columns: 230px minmax(480px, 1fr) 330px;
  height: calc(100vh - 34px);
}}
.sidebar {{
  background: var(--panel);
  border-right: 1px solid var(--border);
  display: flex;
  flex-direction: column;
  overflow: hidden;
}}
.sidebar-hdr {{
  padding: 10px 12px;
  border-bottom: 1px solid var(--border);
  font-weight: 600;
  display: flex;
  justify-content: space-between;
  align-items: center;
}}
.shot-list {{
  overflow-y: auto;
  flex: 1;
}}
.shot-item {{
  padding: 8px 10px;
  border-bottom: 1px solid #202534;
  cursor: pointer;
  display: flex;
  flex-direction: column;
  gap: 2px;
}}
.shot-item:hover {{ background: #1e2433; }}
.shot-item.active {{ background: #1d324d; border-left: 3px solid var(--accent); }}
.shot-top {{ display: flex; justify-content: space-between; align-items: center; font-weight: 600; }}
.shot-sub {{ color: var(--muted); font-size: 11px; display: flex; justify-content: space-between; }}
.dot {{ display: inline-block; width: 8px; height: 8px; border-radius: 50%; margin-right: 5px; }}
.dot.ok {{ background: var(--ok); }}
.dot.warn {{ background: var(--warn); }}
.stage {{
  display: flex;
  flex-direction: column;
  overflow: hidden;
  padding: 10px 14px;
  gap: 8px;
}}
.toolbar {{
  display: flex;
  flex-wrap: wrap;
  gap: 8px;
  align-items: center;
  background: var(--panel);
  border: 1px solid var(--border);
  border-radius: 6px;
  padding: 6px 10px;
}}
.toolbar label {{
  display: inline-flex;
  align-items: center;
  gap: 4px;
  cursor: pointer;
  font-size: 12px;
  user-select: none;
}}
.swatch {{ display: inline-block; width: 10px; height: 10px; border-radius: 2px; }}
.canvas-wrap {{
  position: relative;
  flex: 1;
  min-height: 260px;
  background: #080a0f;
  border: 1px solid var(--border);
  border-radius: 6px;
  display: flex;
  align-items: center;
  justify-content: center;
  overflow: hidden;
}}
.canvas-wrap.dragover {{
  border-color: var(--accent);
  box-shadow: inset 0 0 0 2px var(--accent);
}}
canvas {{
  max-width: 100%;
  max-height: 100%;
  display: block;
}}
.drop-hint {{
  position: absolute;
  bottom: 8px;
  right: 10px;
  background: rgba(15, 17, 23, 0.82);
  border: 1px solid var(--border);
  border-radius: 4px;
  padding: 3px 8px;
  font-size: 11px;
  color: var(--muted);
  pointer-events: none;
}}
.controls {{
  background: var(--panel);
  border: 1px solid var(--border);
  border-radius: 6px;
  padding: 8px 10px;
  display: flex;
  flex-direction: column;
  gap: 6px;
}}
.ctrl-row {{
  display: flex;
  align-items: center;
  gap: 8px;
  flex-wrap: wrap;
}}
button, select {{
  background: var(--panel-alt);
  color: var(--text);
  border: 1px solid var(--border);
  border-radius: 4px;
  padding: 4px 9px;
  cursor: pointer;
  font-size: 12px;
}}
button:hover {{ border-color: var(--accent); }}
.scrubber {{ width: 100%; accent-color: var(--accent); }}
.timeline-bar {{
  height: 10px;
  background: #0b0e14;
  border: 1px solid var(--border);
  border-radius: 3px;
  position: relative;
  overflow: hidden;
}}
.inspector {{
  background: var(--panel);
  border-left: 1px solid var(--border);
  overflow-y: auto;
  padding: 10px 12px;
  display: flex;
  flex-direction: column;
  gap: 10px;
}}
.card {{
  background: var(--panel-alt);
  border: 1px solid var(--border);
  border-radius: 6px;
  padding: 8px 10px;
}}
.card h3 {{
  margin: 0 0 6px 0;
  font-size: 12px;
  text-transform: uppercase;
  letter-spacing: 0.04em;
  color: var(--accent);
  border-bottom: 1px solid var(--border);
  padding-bottom: 4px;
}}
.kv {{
  display: grid;
  grid-template-columns: 112px 1fr;
  gap: 3px 8px;
  font-size: 12px;
}}
.kv .k {{ color: var(--muted); }}
.kv .v {{ font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace; word-break: break-word; }}
.pills {{ display: flex; flex-wrap: wrap; gap: 4px; margin-top: 4px; }}
.pill {{
  font-size: 11px;
  padding: 1px 6px;
  border-radius: 10px;
  border: 1px solid var(--border);
  background: #121620;
  color: var(--muted);
}}
.pill.on {{ border-color: #2563eb; background: #172554; color: #bfdbfe; }}
.pill.ok {{ border-color: #16a34a; background: #052e16; color: #86efac; }}
.pill.warn {{ border-color: #d97706; background: #451a03; color: #fde68a; }}
.pill.err {{ border-color: #dc2626; background: #450a0a; color: #fecaca; }}
.pdaf-bins {{
  display: grid;
  grid-template-columns: repeat(30, 1fr);
  gap: 1px;
  margin-top: 5px;
  height: 16px;
}}
.pdaf-bin {{
  background: #11151f;
  border-radius: 1px;
}}
.pdaf-bin.near {{ background: #22c55e; }}
.pdaf-bin.far {{ background: #f97316; }}
.pdaf-bin.span {{ background: #1e3a5f; }}
.diag-notes {{
  margin: 6px 0 0 0;
  padding-left: 16px;
  color: var(--text);
  font-size: 11.5px;
}}
.diag-notes li {{
  margin-bottom: 3px;
}}
@media (max-width: 1100px) {{
  .layout {{ grid-template-columns: 1fr; height: auto; }}
  .sidebar {{ max-height: 200px; border-right: none; border-bottom: 1px solid var(--border); }}
  .inspector {{ border-left: none; border-top: 1px solid var(--border); }}
}}
</style>
</head>
<body>
<div class="banner">
  <div><strong>AF Judgment Notice (§7.4):</strong> {disclaimer_html}</div>
  <div id="modeBadge" class="pill on">Mode 1: Sensor Grid</div>
</div>

<div class="layout">
  <aside class="sidebar">
    <div class="sidebar-hdr">
      <span>Shots (<span id="shotCount">0</span>)</span>
      <span id="burstBadge" class="pill"></span>
    </div>
    <div id="shotList" class="shot-list"></div>
  </aside>

  <main class="stage">
    <div class="toolbar">
      <label><input type="checkbox" id="ovL4" checked><span class="swatch" style="background:#22c55e"></span>L4 Window</label>
      <label><input type="checkbox" id="ovPost" checked><span class="swatch" style="background:#06b6d4"></span>B1 Post</label>
      <label><input type="checkbox" id="ovPre" checked><span class="swatch" style="background:#a855f7"></span>B1 Pre</label>
      <label><input type="checkbox" id="ovDet" checked><span class="swatch" style="background:#eab308"></span>L1 DET</label>
      <label><input type="checkbox" id="ovTrk" checked><span class="swatch" style="background:#3b82f6"></span>L2 TRK</label>
      <label><input type="checkbox" id="ovPred" checked><span class="swatch" style="background:#ec4899"></span>PRED</label>
      <label><input type="checkbox" id="ovTrail" checked><span class="swatch" style="background:#38bdf8"></span>Trail (-1.5..+0.5s)</label>
      <label><input type="checkbox" id="ovGrid" checked><span class="swatch" style="background:#475569"></span>37x25 PDAF Grid</label>
      <span style="flex:1"></span>
      <select id="cropMode" title="Sensor-to-photo crop mapping">
        <option value="auto">Crop: Auto</option>
        <option value="fx">FX 8256x5504 (3:2)</option>
        <option value="fx_raw">FX Raw 8280x5520</option>
        <option value="dx">DX 5400x3600</option>
        <option value="16x9">16:9 8256x4644</option>
      </select>
      <button id="btnLoadPhoto" type="button">Load JPG/NEF</button>
      <button id="btnClearPhoto" type="button">Mode 1</button>
      <input id="fileInput" type="file" accept=".jpg,.jpeg,.nef,.JPG,.JPEG,.NEF" style="display:none">
    </div>

    <div id="canvasWrap" class="canvas-wrap">
      <canvas id="stageCanvas" width="1200" height="800"></canvas>
      <div id="dropHint" class="drop-hint">Drop local .JPG or .NEF here for Mode 2 photo overlay (100% offline, never uploaded)</div>
    </div>

    <div class="controls">
      <div class="ctrl-row">
        <button id="btnPlay" type="button">Play (Space)</button>
        <button id="btnPrev" type="button">&larr; Prev</button>
        <button id="btnShutter" type="button">Shutter (t=0)</button>
        <button id="btnNext" type="button">Next &rarr;</button>
        <select id="playSpeed">
          <option value="0.25">0.25x</option>
          <option value="0.5">0.5x</option>
          <option value="1" selected>1.0x</option>
        </select>
        <span id="frameReadout" style="font-family:monospace;font-size:12px;margin-left:auto;"></span>
      </div>
      <input id="scrubber" class="scrubber" type="range" min="0" max="0" value="0">
      <canvas id="timelineStrip" class="timeline-bar" width="1000" height="10"></canvas>
    </div>
  </main>

  <aside class="inspector">
    <div class="card">
      <h3>AF Strategy Diagnosis</h3>
      <div id="diagPills" class="pills" style="margin-bottom:6px;"></div>
      <div id="diagKv" class="kv"></div>
      <ul id="diagNotes" class="diag-notes"></ul>
    </div>

    <div class="card">
      <h3>Frame Telemetry</h3>
      <div id="srcPills" class="pills"></div>
      <div id="trkPills" class="pills" style="margin-bottom:6px;"></div>
      <div id="frameKv" class="kv"></div>
    </div>

    <div class="card">
      <h3>PDAF 30-Bin Depth</h3>
      <div id="pdafKv" class="kv"></div>
      <div id="pdafBins" class="pdaf-bins"></div>
    </div>

    <div class="card">
      <h3>Dual-Model / VIP / Bird FSM</h3>
      <div id="b1Pills" class="pills" style="margin-bottom:6px;"></div>
      <div id="b1Kv" class="kv"></div>
    </div>

    <div class="card">
      <h3>Color Recipe &amp; Shot Meta</h3>
      <div id="recipeKv" class="kv"></div>
    </div>
  </aside>
</div>

<script id="replay-data" type="application/json">{safe_json}</script>
<script>
(function() {{
  "use strict";
  const DATA = JSON.parse(document.getElementById("replay-data").textContent);
  const SENSOR_W = DATA.sensor.w || 8256;
  const SENSOR_H = DATA.sensor.h || 5504;
  const PDAF_COLS = DATA.sensor.pdaf_cols || 37;
  const PDAF_ROWS = DATA.sensor.pdaf_rows || 25;

  let curShotIdx = 0;
  let curFrameIdx = 0;
  let playing = false;
  let playTimer = null;
  let loadedPhotos = Object.create(null); // key -> {{ img, w, h, name }}

  const canvas = document.getElementById("stageCanvas");
  const ctx = canvas.getContext("2d");
  const strip = document.getElementById("timelineStrip");
  const sctx = strip.getContext("2d");
  const scrubber = document.getElementById("scrubber");
  const shotListEl = document.getElementById("shotList");
  const modeBadge = document.getElementById("modeBadge");
  const dropHint = document.getElementById("dropHint");

  function shotKey(s) {{ return s.boot_seq + ":" + s.shot_seq; }}

  function fmtVal(v, suffix) {{
    if (v === null || v === undefined || v === "") return "—";
    return suffix ? (String(v) + suffix) : String(v);
  }}

  function fmtBox(b) {{
    if (!b) return "—";
    return b.cx + "," + b.cy + " (" + b.w + "x" + b.h + ")";
  }}

  function setKv(elId, rows) {{
    const el = document.getElementById(elId);
    el.textContent = "";
    for (const [k, v, tip] of rows) {{
      const dk = document.createElement("div");
      dk.className = "k";
      dk.textContent = k;
      const dv = document.createElement("div");
      dv.className = "v";
      dv.textContent = v;
      if (tip) dv.title = tip;
      el.appendChild(dk);
      el.appendChild(dv);
    }}
  }}

  function setPills(elId, items) {{
    const el = document.getElementById(elId);
    el.textContent = "";
    for (const item of items) {{
      const sp = document.createElement("span");
      sp.className = "pill" + (item.cls ? (" " + item.cls) : "");
      sp.textContent = item.label;
      if (item.tip) sp.title = item.tip;
      el.appendChild(sp);
    }}
  }}

  // Pure Client-Side JS Nikon .NEF (TIFF/SubIFD JpgFromRaw) + .JPG Extractor (0 server upload)
  function extractJpegFromArrayBuffer(buf) {{
    const u8 = new Uint8Array(buf);
    if (u8.length >= 3 && u8[0] === 0xFF && u8[1] === 0xD8 && u8[2] === 0xFF) {{
      return new Blob([u8], {{ type: "image/jpeg" }});
    }}
    if (u8.length < 8) return null;
    const dv = new DataView(buf);
    let le = null;
    if (u8[0] === 0x49 && u8[1] === 0x49 && u8[2] === 0x2A && u8[3] === 0x00) le = true;
    else if (u8[0] === 0x4D && u8[1] === 0x4D && u8[2] === 0x00 && u8[3] === 0x2A) le = false;

    function readU32List(typ, cnt, valOff) {{
      const sz = typ === 3 ? 2 : (typ === 4 || typ === 13 ? 4 : 0);
      if (!sz) return [];
      const total = sz * cnt;
      const base = total <= 4 ? valOff : dv.getUint32(valOff, le);
      if (base + total > u8.length) return [];
      const out = [];
      for (let i = 0; i < cnt; i++) {{
        out.push(sz === 2 ? dv.getUint16(base + i * 2, le) : dv.getUint32(base + i * 4, le));
      }}
      return out;
    }}

    let bestStart = -1, bestLen = 0;
    if (le !== null) {{
      const queue = [dv.getUint32(4, le)];
      const seen = new Set();
      while (queue.length > 0) {{
        const off = queue.shift();
        if (!off || seen.has(off) || off + 2 > u8.length) continue;
        seen.add(off);
        const cnt = dv.getUint16(off, le);
        let jOff = null, jLen = null;
        for (let i = 0; i < cnt; i++) {{
          const p = off + 2 + i * 12;
          if (p + 12 > u8.length) break;
          const tag = dv.getUint16(p, le);
          const typ = dv.getUint16(p + 2, le);
          const n = dv.getUint32(p + 4, le);
          if (tag === 0x014A) {{
            for (const sub of readU32List(typ, Math.min(n, 32), p + 8)) {{
              if (sub && !seen.has(sub)) queue.push(sub);
            }}
          }} else if (tag === 0x0201) {{
            const v = readU32List(typ, 1, p + 8);
            if (v.length) jOff = v[0];
          }} else if (tag === 0x0202) {{
            const v = readU32List(typ, 1, p + 8);
            if (v.length) jLen = v[0];
          }}
        }}
        if (jOff !== null && jLen !== null && jLen > bestLen && jOff + jLen <= u8.length) {{
          if (u8[jOff] === 0xFF && u8[jOff + 1] === 0xD8 && u8[jOff + 2] === 0xFF) {{
            bestStart = jOff;
            bestLen = jLen;
          }}
        }}
        const nextPtr = off + 2 + cnt * 12;
        if (nextPtr + 4 <= u8.length) {{
          const nxt = dv.getUint32(nextPtr, le);
          if (nxt && !seen.has(nxt)) queue.push(nxt);
        }}
      }}
    }}
    if (bestStart >= 0 && bestLen > 0) {{
      return new Blob([u8.subarray(bestStart, bestStart + bestLen)], {{ type: "image/jpeg" }});
    }}
    // Safe SOI..EOI fallback
    let pos = 0;
    while (pos + 3 < u8.length) {{
      if (u8[pos] === 0xFF && u8[pos + 1] === 0xD8 && u8[pos + 2] === 0xFF) {{
        let end = -1;
        for (let k = pos + 3; k + 1 < u8.length; k++) {{
          if (u8[k] === 0xFF && u8[k + 1] === 0xD9) {{ end = k + 2; break; }}
        }}
        if (end > pos && end - pos > bestLen) {{ bestStart = pos; bestLen = end - pos; pos = end; continue; }}
      }}
      pos++;
    }}
    if (bestStart >= 0 && bestLen > 0) {{
      return new Blob([u8.subarray(bestStart, bestStart + bestLen)], {{ type: "image/jpeg" }});
    }}
    return null;
  }}

  function preloadEmbeddedPhotos() {{
    for (const s of DATA.shots) {{
      if (s.photo && s.photo.data_url) {{
        const key = shotKey(s);
        const img = new Image();
        img.onload = function() {{
          loadedPhotos[key] = {{ img: img, w: img.naturalWidth, h: img.naturalHeight, name: s.photo.name }};
          renderCurrent();
        }};
        img.src = s.photo.data_url;
      }}
    }}
  }}

  function handleLocalFile(file) {{
    if (!file || !DATA.shots.length) return;
    const reader = new FileReader();
    reader.onload = function(ev) {{
      const blob = extractJpegFromArrayBuffer(ev.target.result);
      if (!blob) {{
        alert("Could not extract JPEG preview from " + file.name);
        return;
      }}
      const url = URL.createObjectURL(blob);
      const img = new Image();
      img.onload = function() {{
        const s = DATA.shots[curShotIdx];
        loadedPhotos[shotKey(s)] = {{ img: img, w: img.naturalWidth, h: img.naturalHeight, name: file.name }};
        renderCurrent();
      }};
      img.src = url;
    }};
    reader.readAsArrayBuffer(file);
  }}

  function getCropRect(photoObj, frame) {{
    const mode = document.getElementById("cropMode").value;
    const cvH = (frame && frame.cv_h) ? frame.cv_h : 256;
    if (mode === "fx_raw") return {{ ox: 0, oy: 0, sw: 8280, sh: 5520, label: "FX Raw" }};
    if (mode === "dx") return {{ ox: 1428, oy: 952, sw: 5400, sh: 3600, label: "DX" }};
    if (mode === "16x9") return {{ ox: 0, oy: 430, sw: 8256, sh: 4644, label: "16:9" }};
    if (mode === "auto") {{
      if (cvH === 216) return {{ ox: 0, oy: 430, sw: 8256, sh: 4644, label: "Auto 16:9" }};
      if (photoObj && photoObj.w > 0 && photoObj.h > 0) {{
        const ar = photoObj.w / photoObj.h;
        if (Math.abs(ar - 16 / 9) < 0.05) return {{ ox: 0, oy: 430, sw: 8256, sh: 4644, label: "Auto 16:9" }};
        if (photoObj.w <= 5500 && photoObj.w >= 5200 && Math.abs(ar - 1.5) < 0.03) {{
          return {{ ox: 1428, oy: 952, sw: 5400, sh: 3600, label: "Auto DX" }};
        }}
      }}
    }}
    return {{ ox: 0, oy: 0, sw: SENSOR_W, sh: SENSOR_H, label: "FX 3:2" }};
  }}

  function renderShotList() {{
    document.getElementById("shotCount").textContent = String(DATA.shots.length);
    const br = DATA.summary.burst_reconstructed_shots || 0;
    const bb = document.getElementById("burstBadge");
    bb.textContent = br > 0 ? (br + " burst") : "single";
    bb.className = "pill" + (br > 0 ? " on" : "");

    shotListEl.textContent = "";
    DATA.shots.forEach(function(s, idx) {{
      const div = document.createElement("div");
      div.className = "shot-item" + (idx === curShotIdx ? " active" : "");
      div.onclick = function() {{ selectShot(idx); }};

      const af = (s.anchor_index !== null && s.frames[s.anchor_index]) ? s.frames[s.anchor_index] : null;
      const inF = (af && af.in_focus !== null) ? af.in_focus : s.recipe.in_focus;

      const top = document.createElement("div");
      top.className = "shot-top";
      const left = document.createElement("span");
      const dot = document.createElement("span");
      dot.className = "dot " + (inF ? "ok" : "warn");
      left.appendChild(dot);
      left.appendChild(document.createTextNode(s.dcf_stem || ("Shot #" + s.shot_seq)));

      const right = document.createElement("span");
      right.style.fontSize = "11px";
      right.style.color = "#93a0b8";
      right.textContent = "#" + s.shot_seq;
      top.appendChild(left);
      top.appendChild(right);

      const sub = document.createElement("div");
      sub.className = "shot-sub";
      const flags = s.integrity_flag_names.length ? s.integrity_flag_names.join(",") : "OK";
      sub.textContent = s.shot_ts_fmt + " | " + s.reconstructed_frame_count + "f | " + flags;

      div.appendChild(top);
      div.appendChild(sub);
      shotListEl.appendChild(div);
    }});
  }}

  function renderTimelineStrip(shot) {{
    const w = strip.width, h = strip.height;
    sctx.clearRect(0, 0, w, h);
    const frames = shot.frames || [];
    if (!frames.length) return;
    const n = frames.length;
    for (let i = 0; i < n; i++) {{
      const f = frames[i];
      const x0 = Math.floor((i / n) * w);
      const x1 = Math.max(x0 + 1, Math.floor(((i + 1) / n) * w));
      if (f.trace_gap) sctx.fillStyle = "#ef4444";
      else if (f.in_focus === true) sctx.fillStyle = f.b1_mutated ? "#06b6d4" : "#22c55e";
      else if (f.in_focus === false) sctx.fillStyle = "#f59e0b";
      else sctx.fillStyle = "#475569";
      sctx.fillRect(x0, 0, x1 - x0, h);
    }}
    if (shot.anchor_index !== null && shot.anchor_index >= 0) {{
      const ax = Math.floor(((shot.anchor_index + 0.5) / n) * w);
      sctx.fillStyle = "#ffffff";
      sctx.fillRect(ax - 1, 0, 3, h);
    }}
  }}

  function drawBox(x, y, bw, bh, color, label, dashed) {{
    ctx.save();
    ctx.strokeStyle = color;
    ctx.lineWidth = 2.2;
    if (dashed) ctx.setLineDash([7, 4]);
    ctx.strokeRect(x, y, bw, bh);
    ctx.setLineDash([]);
    if (label) {{
      ctx.font = "bold 12px monospace";
      const tw = ctx.measureText(label).width + 8;
      const ly = Math.max(15, y - 4);
      ctx.fillStyle = "rgba(8,10,15,0.82)";
      ctx.fillRect(x, ly - 13, tw, 15);
      ctx.fillStyle = color;
      ctx.fillText(label, x + 4, ly - 2);
    }}
    ctx.restore();
  }}

  function renderCanvas(shot, frame) {{
    const photoObj = loadedPhotos[shotKey(shot)] || null;
    const crop = getCropRect(photoObj, frame);
    const targetAr = photoObj ? (photoObj.w / photoObj.h) : (crop.sw / crop.sh);
    const W = 1200;
    const H = Math.round(W / targetAr);
    if (canvas.width !== W || canvas.height !== H) {{
      canvas.width = W;
      canvas.height = H;
    }}
    ctx.clearRect(0, 0, W, H);

    if (photoObj) {{
      ctx.drawImage(photoObj.img, 0, 0, W, H);
      modeBadge.textContent = "Mode 2: Photo Overlay (" + photoObj.name + " | " + crop.label + ")";
      modeBadge.className = "pill ok";
      dropHint.style.display = "none";
    }} else {{
      ctx.fillStyle = "#0b0e14";
      ctx.fillRect(0, 0, W, H);
      modeBadge.textContent = "Mode 1: Sensor Grid (" + crop.sw + "x" + crop.sh + ")";
      modeBadge.className = "pill on";
      dropHint.style.display = "block";
    }}

    // 37x25 PDAF Grid
    if (document.getElementById("ovGrid").checked) {{
      ctx.save();
      ctx.strokeStyle = photoObj ? "rgba(148,163,184,0.22)" : "rgba(148,163,184,0.16)";
      ctx.lineWidth = 1;
      for (let c = 1; c < PDAF_COLS; c++) {{
        const x = (c / PDAF_COLS) * W;
        ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, H); ctx.stroke();
      }}
      for (let r = 1; r < PDAF_ROWS; r++) {{
        const y = (r / PDAF_ROWS) * H;
        ctx.beginPath(); ctx.moveTo(0, y); ctx.lineTo(W, y); ctx.stroke();
      }}
      ctx.strokeStyle = "rgba(148,163,184,0.35)";
      ctx.beginPath();
      ctx.moveTo(W / 2 - 14, H / 2); ctx.lineTo(W / 2 + 14, H / 2);
      ctx.moveTo(W / 2, H / 2 - 14); ctx.lineTo(W / 2, H / 2 + 14);
      ctx.stroke();
      ctx.restore();
    }}

    function cvToCanvas(b, f) {{
      const cw = (f && f.cv_w) ? f.cv_w : 384;
      const ch = (f && f.cv_h) ? f.cv_h : 256;
      const sx = W / cw, sy = H / ch;
      return {{ x: (b.cx - b.w / 2) * sx, y: (b.cy - b.h / 2) * sy, w: b.w * sx, h: b.h * sy, cx: b.cx * sx, cy: b.cy * sy }};
    }}

    function sensorToCanvas(b) {{
      const sx = W / crop.sw, sy = H / crop.sh;
      const cx = (b.cx - crop.ox) * sx;
      const cy = (b.cy - crop.oy) * sy;
      const bw = b.w * sx;
      const bh = b.h * sy;
      return {{ x: cx - bw / 2, y: cy - bh / 2, w: bw, h: bh, cx: cx, cy: cy }};
    }}

    // Motion Trail (-1.5s .. +0.5s)
    if (document.getElementById("ovTrail").checked && shot.frames.length > 1) {{
      const pts = [];
      for (let i = 0; i < shot.frames.length; i++) {{
        const f = shot.frames[i];
        let pt = null;
        if (f.l4_box) {{
          const r = sensorToCanvas(f.l4_box);
          pt = {{ x: r.cx, y: r.cy, dt: f.dt_ms, idx: i }};
        }} else if (f.post_box) {{
          const r = cvToCanvas(f.post_box, f);
          pt = {{ x: r.cx, y: r.cy, dt: f.dt_ms, idx: i }};
        }} else if (f.trk_box) {{
          const r = cvToCanvas(f.trk_box, f);
          pt = {{ x: r.cx, y: r.cy, dt: f.dt_ms, idx: i }};
        }}
        if (pt) pts.push(pt);
      }}
      if (pts.length > 1) {{
        ctx.save();
        ctx.lineWidth = 2;
        for (let i = 1; i < pts.length; i++) {{
          ctx.strokeStyle = pts[i].dt <= 0 ? "rgba(56,189,248,0.75)" : "rgba(251,146,60,0.75)";
          ctx.beginPath();
          ctx.moveTo(pts[i - 1].x, pts[i - 1].y);
          ctx.lineTo(pts[i].x, pts[i].y);
          ctx.stroke();
        }}
        // Shutter release t=0 marker
        const shPt = pts.find(p => p.idx === shot.anchor_index);
        if (shPt) {{
          ctx.fillStyle = "#ffffff";
          ctx.strokeStyle = "#ef4444";
          ctx.lineWidth = 2;
          ctx.beginPath();
          ctx.moveTo(shPt.x, shPt.y - 8);
          ctx.lineTo(shPt.x + 8, shPt.y);
          ctx.lineTo(shPt.x, shPt.y + 8);
          ctx.lineTo(shPt.x - 8, shPt.y);
          ctx.closePath();
          ctx.fill();
          ctx.stroke();
        }}
        // Current frame dot
        const curPt = pts.find(p => p.idx === curFrameIdx);
        if (curPt) {{
          ctx.fillStyle = "#38bdf8";
          ctx.beginPath();
          ctx.arc(curPt.x, curPt.y, 4.5, 0, Math.PI * 2);
          ctx.fill();
        }}
        ctx.restore();
      }}
    }}

    if (!frame) return;

    if (document.getElementById("ovPred").checked && frame.pred_box) {{
      const r = cvToCanvas(frame.pred_box, frame);
      drawBox(r.x, r.y, r.w, r.h, "#ec4899", "PRED", true);
    }}
    if (document.getElementById("ovDet").checked && frame.det_box) {{
      const r = cvToCanvas(frame.det_box, frame);
      drawBox(r.x, r.y, r.w, r.h, "#eab308", "DET", false);
    }}
    if (document.getElementById("ovTrk").checked && frame.trk_box) {{
      const r = cvToCanvas(frame.trk_box, frame);
      drawBox(r.x, r.y, r.w, r.h, "#3b82f6", "TRK", false);
    }}
    if (document.getElementById("ovPre").checked && frame.pre_box) {{
      const r = cvToCanvas(frame.pre_box, frame);
      drawBox(r.x, r.y, r.w, r.h, "#a855f7", "B1-PRE", true);
    }}
    if (document.getElementById("ovPost").checked && frame.post_box) {{
      const r = cvToCanvas(frame.post_box, frame);
      drawBox(r.x, r.y, r.w, r.h, "#06b6d4", "B1-POST", false);
    }}
    if (document.getElementById("ovL4").checked && frame.l4_box) {{
      const r = sensorToCanvas(frame.l4_box);
      const col = frame.in_focus === true ? "#22c55e" : (frame.in_focus === false ? "#f59e0b" : "#ef4444");
      const tag = "L4 " + (frame.in_focus === true ? "LOCK" : (frame.in_focus === false ? "OPEN" : "N/A"))
                + (frame.b1_mutated ? " [B1_MUT]" : " [STOCK]");
      drawBox(r.x, r.y, r.w, r.h, col, tag, frame.b1_mutated);
    }}

    // HUD timestamp overlay
    ctx.save();
    ctx.fillStyle = "rgba(8,10,15,0.78)";
    ctx.fillRect(10, 10, 340, 24);
    ctx.fillStyle = "#e6ebf5";
    ctx.font = "bold 12px monospace";
    const dtSign = frame.dt_ms >= 0 ? "+" : "";
    ctx.fillText((shot.dcf_stem || ("Shot#" + shot.shot_seq)) + " | f=" + frame.frame_id + " | " + dtSign + frame.dt_ms + " ms | " + frame.uptime_fmt, 16, 26);
    ctx.restore();
  }}

  function renderInspector(shot, frame) {{
    const rec = shot.recipe;
    const diag = shot.af_diagnosis || null;
    const diagNotesEl = document.getElementById("diagNotes");
    diagNotesEl.textContent = "";
    if (diag) {{
      const vCls = diag.verdict === "OK" ? "ok" : (diag.verdict === "WARN" ? "warn" : (diag.verdict === "RISK" ? "err" : ""));
      const riskSet = new Set(["UNFOCUSED_RELEASE", "BIMODAL_BG_RISK", "SHUTTER_DURING_COAST"]);
      const warnSet = new Set(["PRE_SHUTTER_GID_SWITCH", "EYE_DROP_AT_SHUTTER", "HIGH_DET_AGE_AT_SHUTTER"]);
      const okSet = new Set(["DUAL_NPU_ZOOM_LOCK", "B1_DEPTH_DECOY_TRIMMED", "POLICY_ANTI_HIJACK_HELD"]);
      const dPills = [{{ label: "VERDICT: " + diag.verdict, cls: vCls, tip: "Per-shot AF strategy verdict" }}];
      for (const t of (diag.tags || [])) {{
        const cls = riskSet.has(t) ? "err" : (warnSet.has(t) ? "warn" : (okSet.has(t) ? "ok" : "on"));
        dPills.push({{ label: t, cls: cls, tip: t }});
      }}
      setPills("diagPills", dPills);
      const dm = diag.dual_model || {{}};
      const ps = diag.part_stability || {{}};
      const tm = diag.tracking_source_mix || {{}};
      const pd = diag.pdaf_depth || {{}};
      setKv("diagKv", [
        ["GID Switches (-1s)", String(diag.gid_switches_pre_shutter || 0) + (diag.policy_override_at_anchor ? " (Policy Override)" : "")],
        ["Part / B1 Mut", fmtVal(ps.anchor_part) + " / " + Math.round((ps.b1_mutated_rate || 0) * 100) + "%" + (ps.l4_window_area_ratio != null ? (" (" + ps.l4_window_area_ratio + "x)") : "")],
        ["Source Mix", "D:" + (tm.DET || 0) + " T:" + (tm.TRK || 0) + " P:" + (tm.PRED || 0) + " C:" + (tm.COAST || 0) + " M:" + (tm.MANUAL || 0)],
        ["Dual-NPU Peak", (dm.dominant_c2_kind || "NONE") + (dm.peak_c2_zoom_x > 0 ? (" " + dm.peak_c2_zoom_x.toFixed(2) + "x") : "") + (dm.rescue_or_hold_frames > 0 ? (" | R/H:" + dm.rescue_or_hold_frames + "f") : "")],
        ["PDAF Bimodal", "bimodal:" + (pd.bimodal_frames || 0) + "f / shrunk:" + (pd.depth_shrunk_frames || 0) + "f" + (pd.anchor_bin_gap != null ? (" (t0 gap=" + pd.anchor_bin_gap + ")") : "")],
      ]);
      for (const note of (diag.notes || [])) {{
        const li = document.createElement("li");
        li.textContent = note;
        diagNotesEl.appendChild(li);
      }}
    }} else {{
      setPills("diagPills", []);
      setKv("diagKv", [["Status", "No AF strategy diagnosis"]]);
    }}

    setKv("recipeKv", [
      ["DCF Stem", fmtVal(shot.dcf_stem)],
      ["File ID / dt", shot.file_id + " / " + shot.open_dt_ms + " ms"],
      ["Files / Cards", (shot.files.join("+") || "—") + " / " + (shot.cards.join("+") || "—")],
      ["AF Area / Focus", rec.af_area_name + " / " + rec.focus_mode_name],
      ["Subject Mode", rec.subj_mode_name],
      ["Shutter Flags", rec.shutter_flag_names.join(", ") || "—"],
      ["C64 Slot", rec.c64_slot ? ("Slot " + rec.c64_slot) : "OFF"],
      ["FilmSim", rec.fs_on ? ("ON (style " + rec.film_style + ")") : "OFF"],
      ["Optical HDF", rec.hdf_label],
      ["Zf Grain", rec.grain_label],
      ["3D LUT / RAW", (rec.lut_still ? "LUT ON" : "LUT OFF") + " / " + (rec.raw_apply ? "RAW APPLY" : "OFF")],
      ["LivePhoto / XM6", (rec.lp_on ? "LP ON" : "OFF") + (rec.mp02 ? " +MP02" : "") + (rec.xm6 ? " / XM6" : "")],
      ["Frames", shot.reconstructed_frame_count + " recon / " + shot.stored_frame_count + " stored"],
      ["Integrity", shot.integrity_flag_names.length ? shot.integrity_flag_names.join(", ") : "OK"],
    ]);

    if (!frame) {{
      setPills("srcPills", []);
      setPills("trkPills", []);
      setPills("b1Pills", []);
      setKv("frameKv", [["Status", "No frames in this shot"]]);
      setKv("pdafKv", [["PDAF Depth", "—"]]);
      setKv("b1Kv", [["VIP / Bird / C2", "—"]]);
      document.getElementById("pdafBins").textContent = "";
      return;
    }}

    const srcs = ["l2t1", "aft1", "afx_b1", "afx_l4", "pdaf_depth"];
    const labels = ["L2T1", "AFT1", "AFX_B1", "AFX_L4", "PDAF_DEPTH"];
    setPills("srcPills", srcs.map((k, i) => ({{
      label: labels[i],
      cls: frame.sources[k] ? "on" : "",
      tip: frame.sources[k] ? (labels[i] + " valid") : (labels[i] + " missing on this frame"),
    }})));

    setPills("trkPills", frame.trk_flag_names.map(fl => ({{
      label: fl,
      cls: fl === "IN_FOCUS" ? "ok" : (fl === "TRACE_GAP" ? "err" : (fl === "B1_MUTATED" ? "warn" : "on")),
      tip: fl === "IN_FOCUS" ? DATA.disclaimer : fl,
    }})));

    setKv("frameKv", [
      ["Frame / Time", frame.frame_id + " @ " + frame.uptime_fmt],
      ["Delta t", (frame.dt_ms >= 0 ? "+" : "") + frame.dt_ms + " ms"],
      ["AFT1 In-Focus", frame.in_focus === null ? "— (AFT1 N/A)" : (frame.in_focus ? "LOCK (1)" : "UNLOCKED (0)"), DATA.disclaimer],
      ["Target Source", fmtVal(frame.pos_src_name)],
      ["GID Stock->Fin", frame.sources.l2t1 ? (frame.stock_gid + " -> " + frame.final_gid) : "—"],
      ["Part Stock->Fin", frame.sources.l2t1 ? (frame.stock_part_name + " -> " + frame.final_part_name) : "—"],
      ["Pri Conf / Gyro", frame.sources.l2t1 ? (frame.pri_conf + " / " + frame.gyro_state_name) : "—"],
      ["Age (det/trk)", frame.sources.l2t1 ? (frame.det_age + " / " + frame.trk_age) : "—"],
      ["Bias (x, y)", frame.sources.l2t1 ? (frame.bias_x + ", " + frame.bias_y) : "—"],
      ["L4 Sensor Box", fmtBox(frame.l4_box)],
      ["L4 Sel / Flags", frame.sources.afx_l4 ? (frame.l4_sel + " / 0x" + frame.l4_flags.toString(16)) : "—"],
    ]);

    // PDAF 30-bin depth bar
    const binsEl = document.getElementById("pdafBins");
    binsEl.textContent = "";
    if (frame.sources.pdaf_depth) {{
      setKv("pdafKv", [
        ["Near / Far Bin", frame.near_bin + " / " + frame.far_bin + " (gap=" + frame.bin_gap + ")"],
        ["Sat (Near/Far)", frame.depth_near_sat + " / " + frame.depth_far_sat],
      ]);
      const nb = frame.near_bin, fb = frame.far_bin;
      const lo = (nb >= 0 && fb >= 0) ? Math.min(nb, fb) : -1;
      const hi = (nb >= 0 && fb >= 0) ? Math.max(nb, fb) : -1;
      for (let b = 0; b < 30; b++) {{
        const d = document.createElement("div");
        d.className = "pdaf-bin";
        if (b === nb) d.className += " near";
        else if (b === fb) d.className += " far";
        else if (lo >= 0 && b > lo && b < hi) d.className += " span";
        d.title = "Bin " + b;
        binsEl.appendChild(d);
      }}
    }} else {{
      setKv("pdafKv", [["PDAF Depth", "— (PDAF_DEPTH bit=0)"]]);
    }}

    if (frame.sources.afx_b1) {{
      const b1Pills = [];
      if (frame.c2_kind_name && frame.c2_kind_name !== "NONE") {{
        const zLbl = frame.c2_zoom && frame.c2_zoom > 0 ? (" " + frame.c2_zoom.toFixed(2) + "x") : "";
        b1Pills.push({{ label: frame.c2_kind_name + zLbl, cls: "ok", tip: "Active Core 2 dual-model engine & crop zoom" }});
      }} else {{
        b1Pills.push({{ label: "C2: NONE", cls: "", tip: "No Core 2 sub-NPU active" }});
      }}
      for (const fl of (frame.b1_ext_flag_names || [])) {{
        const cls = (fl === "RESCUE_OR_HOLD" || fl === "POL_GUARD") ? "warn" : (fl === "C2_ZOOM" || fl === "C2_ACTIVE" || fl === "VIP_LOCKED" || fl === "L5_EYE" ? "on" : "ok");
        b1Pills.push({{ label: fl, cls: cls, tip: "Z8_DIAG_B1EXT_" + fl }});
      }}
      setPills("b1Pills", b1Pills);
      setKv("b1Kv", [
        ["VIP ID / Score", (frame.vip_id >= 0 ? ("VIP #" + frame.vip_id) : "None (-1)") + " / " + fmtVal(frame.vip_score)],
        ["Bird 7-FSM", fmtVal(frame.bird_fsm_name)],
        ["Core 2 Kind", fmtVal(frame.c2_kind_name)],
        ["Core 2 Zoom", fmtVal(frame.c2_zoom, "x")],
        ["Core 2 Conf", fmtVal(frame.c2_conf)],
        ["B1 Ext Flags", "0x" + frame.b1_ext_flags16.toString(16).toUpperCase().padStart(4, "0") + (frame.b1_ext_flag_names && frame.b1_ext_flag_names.length ? (" [" + frame.b1_ext_flag_names.join(",") + "]") : "")],
      ]);
    }} else {{
      setPills("b1Pills", []);
      setKv("b1Kv", [["AFX_B1", "— (AFX_B1 bit=0)"]]);
    }}
  }}

  function renderCurrent() {{
    if (!DATA.shots.length) return;
    const shot = DATA.shots[curShotIdx];
    const frames = shot.frames || [];
    curFrameIdx = Math.max(0, Math.min(curFrameIdx, Math.max(0, frames.length - 1)));
    scrubber.max = String(Math.max(0, frames.length - 1));
    scrubber.value = String(curFrameIdx);

    const frame = frames.length ? frames[curFrameIdx] : null;
    const readout = document.getElementById("frameReadout");
    if (frame) {{
      const sgn = frame.dt_ms >= 0 ? "+" : "";
      readout.textContent = "Frame " + (curFrameIdx + 1) + "/" + frames.length + " | " + sgn + frame.dt_ms + " ms";
    }} else {{
      readout.textContent = "0 frames";
    }}

    renderCanvas(shot, frame);
    renderInspector(shot, frame);
  }}

  function selectShot(idx) {{
    stopPlay();
    curShotIdx = Math.max(0, Math.min(idx, DATA.shots.length - 1));
    const shot = DATA.shots[curShotIdx];
    curFrameIdx = (shot.anchor_index !== null && shot.anchor_index >= 0) ? shot.anchor_index : 0;
    renderShotList();
    renderTimelineStrip(shot);
    renderCurrent();
  }}

  function stopPlay() {{
    playing = false;
    if (playTimer) {{ clearInterval(playTimer); playTimer = null; }}
    document.getElementById("btnPlay").textContent = "Play (Space)";
  }}

  function togglePlay() {{
    if (playing) {{ stopPlay(); return; }}
    const shot = DATA.shots[curShotIdx];
    if (!shot || !shot.frames.length) return;
    playing = true;
    document.getElementById("btnPlay").textContent = "Pause (Space)";
    const spd = parseFloat(document.getElementById("playSpeed").value) || 1.0;
    const intervalMs = Math.max(16, Math.round(33.33 / spd));
    playTimer = setInterval(function() {{
      if (curFrameIdx + 1 >= shot.frames.length) curFrameIdx = 0;
      else curFrameIdx++;
      renderCurrent();
    }}, intervalMs);
  }}

  // Wire controls
  scrubber.addEventListener("input", function() {{
    stopPlay();
    curFrameIdx = parseInt(scrubber.value, 10) || 0;
    renderCurrent();
  }});
  document.getElementById("btnPlay").addEventListener("click", togglePlay);
  document.getElementById("btnPrev").addEventListener("click", function() {{ stopPlay(); curFrameIdx = Math.max(0, curFrameIdx - 1); renderCurrent(); }});
  document.getElementById("btnNext").addEventListener("click", function() {{
    stopPlay();
    const s = DATA.shots[curShotIdx];
    if (s && s.frames.length) curFrameIdx = Math.min(s.frames.length - 1, curFrameIdx + 1);
    renderCurrent();
  }});
  document.getElementById("btnShutter").addEventListener("click", function() {{
    stopPlay();
    const s = DATA.shots[curShotIdx];
    if (s && s.anchor_index !== null) curFrameIdx = s.anchor_index;
    renderCurrent();
  }});
  document.getElementById("playSpeed").addEventListener("change", function() {{
    if (playing) {{ stopPlay(); togglePlay(); }}
  }});
  ["ovL4", "ovPost", "ovPre", "ovDet", "ovTrk", "ovPred", "ovTrail", "ovGrid", "cropMode"].forEach(function(id) {{
    document.getElementById(id).addEventListener("change", renderCurrent);
  }});

  // Photo picker & Drag & Drop
  const fileInput = document.getElementById("fileInput");
  document.getElementById("btnLoadPhoto").addEventListener("click", function() {{ fileInput.click(); }});
  document.getElementById("btnClearPhoto").addEventListener("click", function() {{
    if (!DATA.shots.length) return;
    delete loadedPhotos[shotKey(DATA.shots[curShotIdx])];
    renderCurrent();
  }});
  fileInput.addEventListener("change", function(ev) {{
    if (ev.target.files && ev.target.files[0]) handleLocalFile(ev.target.files[0]);
    fileInput.value = "";
  }});
  const wrap = document.getElementById("canvasWrap");
  wrap.addEventListener("dragover", function(ev) {{ ev.preventDefault(); wrap.classList.add("dragover"); }});
  wrap.addEventListener("dragleave", function() {{ wrap.classList.remove("dragover"); }});
  wrap.addEventListener("drop", function(ev) {{
    ev.preventDefault();
    wrap.classList.remove("dragover");
    if (ev.dataTransfer.files && ev.dataTransfer.files[0]) handleLocalFile(ev.dataTransfer.files[0]);
  }});

  // Keyboard shortcuts
  document.addEventListener("keydown", function(ev) {{
    if (ev.target && (ev.target.tagName === "INPUT" || ev.target.tagName === "SELECT")) return;
    if (ev.code === "Space") {{ ev.preventDefault(); togglePlay(); }}
    else if (ev.key === "ArrowLeft") {{ ev.preventDefault(); stopPlay(); curFrameIdx = Math.max(0, curFrameIdx - 1); renderCurrent(); }}
    else if (ev.key === "ArrowRight") {{
      ev.preventDefault(); stopPlay();
      const s = DATA.shots[curShotIdx];
      if (s && s.frames.length) curFrameIdx = Math.min(s.frames.length - 1, curFrameIdx + 1);
      renderCurrent();
    }}
    else if (ev.key === "0") {{
      ev.preventDefault(); stopPlay();
      const s = DATA.shots[curShotIdx];
      if (s && s.anchor_index !== null) curFrameIdx = s.anchor_index;
      renderCurrent();
    }}
    else if (ev.key === "ArrowUp" && curShotIdx > 0) {{ ev.preventDefault(); selectShot(curShotIdx - 1); }}
    else if (ev.key === "ArrowDown" && curShotIdx + 1 < DATA.shots.length) {{ ev.preventDefault(); selectShot(curShotIdx + 1); }}
  }});

  preloadEmbeddedPhotos();
  if (DATA.shots.length) selectShot(0);
}})();
</script>
</body>
</html>
"""


# =============================================================================
# 8. CLI Entry Point
# =============================================================================


def _filter_shots(
    shots: List[Dict[str, Any]],
    shot_stem: Optional[str] = None,
    seq: Optional[int] = None,
) -> List[Dict[str, Any]]:
    out = shots
    if shot_stem:
        want = Path(shot_stem).stem.upper()
        out = [s for s in out if (s["dcf_stem"] or "").upper() == want]
    if seq is not None:
        out = [s for s in out if s["shot_seq"] == seq]
    return out


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Nikon Z8 Phase 2 Photo AF Visual Replay & Diagnostic Tool"
    )
    parser.add_argument(
        "target",
        help="FWEXT/DIAG directory, FWEXT directory, SHOTS_00..03.BIN, or SHOT_IDX.CSV",
    )
    parser.add_argument("--csv", dest="csv_path", help="Optional explicit SHOT_IDX.CSV path")
    parser.add_argument("--shot", help="Filter by DCF stem (e.g. DSC_9815)")
    parser.add_argument("--seq", type=int, help="Filter by shot_seq number")
    parser.add_argument("--photos-dir", help="Optional DCIM/folder with .JPG/.NEF files for Mode 2 overlay")
    parser.add_argument("--image", help="Optional single .JPG/.NEF image for Mode 2 overlay")
    parser.add_argument("--html", dest="html_out", help="Write self-contained offline HTML replay player")
    parser.add_argument("--json", dest="json_out", help="Write structured JSON output (use '-' for stdout)")
    args = parser.parse_args(argv)

    try:
        dataset = load_replay_dataset(
            Path(args.target),
            Path(args.csv_path) if args.csv_path else None,
        )
    except Exception as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1

    filtered = _filter_shots(dataset["shots"], shot_stem=args.shot, seq=args.seq)
    if args.shot or args.seq is not None:
        view_dataset = dict(
            dataset,
            shots=filtered,
            af_strategy_summary=session_af_strategy_summary(filtered),
        )
    else:
        view_dataset = dataset

    # Bundle photos if requested for Mode 2
    embedded_photos: Dict[str, Dict[str, Any]] = {}
    if args.image:
        img_path = Path(args.image)
        enc = _encode_embedded_photo(img_path)
        embedded_photos[img_path.stem.upper()] = enc
        if len(filtered) == 1:
            s0 = filtered[0]
            embedded_photos[f"{s0['boot_seq']}:{s0['shot_seq']}"] = enc
    if args.photos_dir:
        idx_map = index_photos_dir(Path(args.photos_dir))
        for s in filtered:
            stem_u = (s["dcf_stem"] or "").upper()
            if stem_u and stem_u in idx_map and stem_u not in embedded_photos:
                try:
                    embedded_photos[stem_u] = _encode_embedded_photo(idx_map[stem_u])
                except Exception as exc:
                    print(f"Warning: skipped photo {idx_map[stem_u].name}: {exc}", file=sys.stderr)

    if args.json_out:
        json_text = json.dumps(view_dataset, ensure_ascii=False, indent=2)
        if args.json_out == "-":
            print(json_text)
        else:
            Path(args.json_out).write_text(json_text, encoding="utf-8")
            print(f"Wrote JSON: {args.json_out}")

    if args.html_out:
        html_text = build_replay_html(view_dataset, shots_subset=filtered, embedded_photos=embedded_photos)
        Path(args.html_out).write_text(html_text, encoding="utf-8")
        print(f"Wrote offline HTML replay ({len(filtered)} shots): {args.html_out}")

    if args.json_out != "-":
        print(format_terminal_table(view_dataset))

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
