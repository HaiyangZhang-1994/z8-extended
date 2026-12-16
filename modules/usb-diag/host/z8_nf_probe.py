#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 YCX81 (z8-extended)
"""Read-Only Nikon Z8 Pure-EL1 (z8-extended) USB Diagnostic Probe.

100% READ-ONLY DRAM/ROM ACCESS ONLY (verified DRAM 0xA00000000..0xA40000000 and
ROM 0x40000000..0x50000000). Never writes camera memory, never reads hardware MMIO.

Works directly over:
  - Windows 10/11 / WinLab: Native WPD MTP extensions (ZERO driver replacement; needs `pip install comtypes`)
  - macOS / Linux:          PyUSB + libusb (needs `pip install pyusb` + libusb; on macOS close Image Capture / killall ptpcamerad)

Usage:
  python z8_nf_probe.py info
  python z8_nf_probe.py snap --count 5 --interval 1.0 --out z8_diag.json
  python z8_nf_probe.py peek 0xA1171B090 112
  python z8_nf_probe.py selftest-ro
"""
from __future__ import annotations

import argparse
import json
import struct
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

from z8_ptp_link import (  # noqa: E402
    BackendError,
    DiagPtpClient as Client,
    PtpError,
    RtosReadMonitor as RtosDebug,
    open_z8_transport as open_transport,
)

# Fixed z8-extended Pure-EL1 Z8 C3.11 ROM & DRAM roots
ADDR_BUILD_ID             = 0x401FE060
ADDR_PANEL_BANK_L0        = 0xA02810470
ADDR_PANEL_BANK_R5        = 0xA0306C4D8
ADDR_XM6_STATE            = 0xA02E7E734
ADDR_XM6_LOADED           = 0xA02E803E8
ADDR_XM6_FAULT            = 0xA02E803EE
ADDR_XM6_MBOX             = 0xA02E7EED0
ADDR_CSL1                 = 0xA1171B000
ADDR_STANDBY_QUIESCE      = 0xA1171B050
ADDR_REGISTRY_ROOT        = 0xA1171B080  # Pure-EL1 FxRegistry*
ADDR_NF_CTRL              = 0xA1171B090  # Pure-EL1 Z8NfControlState (112 B)
ADDR_LIVE_TWIN            = 0xA1171B100
V71R7_DRAM_ANCHOR_VA      = 0xA11640000
V71R7_DRAM_FLIGHT_RING_VA = 0xA11641000
V71R7_DRAM_FLIGHT_HEAD_VA = 0xA11641800
V71R7_DRAM_HEARTBEATS_VA  = 0xA11641808
V71R7_DRAM_WATCHDOG_VA    = 0xA11641908

MAGIC_CTRL    = 0x31464E5A  # "ZNF1"
MAGIC_FXREG   = 0x47525846  # "FXRG"
MAGIC_NPTP    = 0x5054504E  # "NPTP"
MAGIC_ANCHOR  = 0x56373137  # "V717"
MAGIC_LAYER0  = 0x4C305637  # "L0V7"
MAGIC_LUTCORE = 0x4C555437  # "LUT7"
MAGIC_UI      = 0x4C50554B  # "LPUK"
MAGIC_FILMSIM = 0x46535231  # "FSR1"
MAGIC_LIVERT  = 0x4C415231  # "LAR1"
MAGIC_PB      = 0x50425549  # "PBUI"

SIZE_LAYER0   = 11512
SIZE_LUTCORE  = 2816
SIZE_FILMSIM  = 9544
SIZE_LIVERT   = 23904
SIZE_PB       = 9672

FLIGHT_EVENT_NAMES = {
    1: "JPEG_MAIN_ENTER", 2: "JPEG_QUEUE_WAIT", 3: "JPEG_GRADE_START", 4: "JPEG_GRADE_DONE",
    5: "JPEG_ENCODE_START", 6: "JPEG_ENCODE_DONE", 7: "JPEG_FALLBACK", 8: "JPEG_YIELD",
    9: "PREVIEW_ROUTE_SWITCH", 10: "PREVIEW_CAPTURE_ABORT", 11: "PREVIEW_POWER_OFF",
    12: "PACK_FAULT", 13: "PACK_STOP", 14: "STALL", 15: "SMP_QUARANTINE",
    16: "POOL_SUSPEND", 17: "POOL_RESUME", 18: "XM6_SUBMIT", 19: "XM6_TIMEOUT",
    20: "XM6_SPACER", 21: "NEON_SENTINEL_FAIL", 22: "POWER_CANCEL", 23: "L0_WYSIWYG",
    24: "BOOT",
}

BOOT_PHASE_NAMES = {0: "PENDING", 1: "PROBING", 2: "ACTIVE", 3: "BYPASS"}
BYPASS_NAMES = {0: "NONE", 1: "NO_CARD", 2: "SAFE_FLAG"}
TB_STATE_NAMES = {
    0: "FREE", 1: "CPU0_WRITING", 2: "PENDING_RAW", 3: "CPU2_GRADING",
    4: "GRADED_READY", 5: "CPU0_FRONT", 6: "QUARANTINED",
}


def valid_ram(a: int, n: int = 8) -> bool:
    return (a & 3) == 0 and 0xA00000000 <= a and (a + n) <= 0xA40000000


def valid_read_addr(a: int, n: int) -> bool:
    if n <= 0:
        return False
    if 0xA00000000 <= a and (a + n) <= 0xA40000000:
        return True
    if 0x40000000 <= a and (a + n) <= 0x50000000:
        return True
    return False


def cstr(buf: bytes) -> str:
    return buf.split(b"\x00", 1)[0].decode("ascii", errors="replace")


class ReadOnlyReader:
    """Bounded, retried read-only FXP2 memory reader."""

    def __init__(self, client: Client):
        self.client = client
        self.debug = RtosDebug(client)

    def read(self, address: int, count: int) -> bytes:
        if not valid_read_addr(address, count):
            raise ValueError(f"Refused non-DRAM/ROM read: {hex(address)} len={count}")
        out = bytearray()
        while len(out) < count:
            chunk_n = min(1008, count - len(out))
            part = self._read_chunk(address + len(out), chunk_n)
            out.extend(part)
        return bytes(out)

    def _read_chunk(self, address: int, count: int) -> bytes:
        for attempt in range(30):
            try:
                return self.debug.read(address, count)
            except PtpError as exc:
                if exc.code != 0x2019 or attempt == 29:
                    raise
                self.client.pending = None
                time.sleep(0.05)
        raise RuntimeError("unreachable")

    def u32(self, a: int) -> int:
        return struct.unpack("<I", self.read(a, 4))[0]

    def u64(self, a: int) -> int:
        return struct.unpack("<Q", self.read(a, 8))[0]


def decode_nf_ctrl(rm: ReadOnlyReader) -> dict:
    raw = rm.read(ADDR_NF_CTRL, 112)
    u32 = lambda o: struct.unpack_from("<I", raw, o)[0]
    u64 = lambda o: struct.unpack_from("<Q", raw, o)[0]
    magic = u32(0x00)
    bp = u32(0x04)
    br = u32(0x0C)
    drv = u32(0x14)
    return {
        "magic": hex(magic),
        "magic_ok": (magic == MAGIC_CTRL),
        "boot_phase": bp,
        "boot_phase_name": BOOT_PHASE_NAMES.get(bp, str(bp)),
        "safe_bypass": u32(0x08),
        "bypass_reason": br,
        "bypass_reason_name": BYPASS_NAMES.get(br, str(br)),
        "enabled_mask": hex(u32(0x10)),
        "active_drive": "B" if drv == 2 else ("A" if drv == 1 else "NONE"),
        "preferred_drive": u32(0x18),
        "c64_limit": u32(0x1C),
        "c64_used_slots": u32(0x20),
        "c64_head_gen": u32(0x24),
        "c64_commits": u32(0x28),
        "c64_status": u32(0x2C),
        "portrait_on": u32(0x30),
        "save_dirty_mask": hex(u32(0x34)),
        "cfg_saves_ok": u32(0x38),
        "cfg_saves_err": u32(0x3C),
        "xm6_diag_state": u32(0x40),
        "xm6_diag_mask": u32(0x44),
        "card_change_seen": u32(0x48),
        "boot_cfg_loaded": hex(u32(0x4C)),
        "ext_cfg_ctx": hex(u64(0x50)),
        "ext_ui_ctx": hex(u64(0x58)),
        "init_dir_err": u32(0x60),
    }


def resolve_nf_ptrs(rm: ReadOnlyReader) -> dict:
    reg_ptr = rm.u64(ADDR_REGISTRY_ROOT)
    out = {"registry": hex(reg_ptr), "ui": 0, "live_rt": 0, "filmsim": 0, "pb": 0, "nf_ptp": 0}
    if not valid_ram(reg_ptr, 64):
        return out
    reg = rm.read(reg_ptr, 64)
    magic, sz = struct.unpack_from("<II", reg, 0)
    if magic != MAGIC_FXREG:
        return out
    ui_ptr, pb_ptr = struct.unpack_from("<QQ", reg, 8)
    ptp_ptr = struct.unpack_from("<Q", reg, 48)[0]  # spare[2]
    out["ui"] = ui_ptr
    out["pb"] = pb_ptr
    out["nf_ptp"] = ptp_ptr
    if valid_ram(ui_ptr, 38440) and rm.u32(ui_ptr) == MAGIC_UI:
        out["live_rt"] = rm.u64(ui_ptr + 8)
        out["filmsim"] = rm.u64(ui_ptr + 38424)
    return out


def decode_ui_state(rm: ReadOnlyReader, ui_ptr: int) -> dict:
    head = rm.read(ui_ptr, 56)
    u32 = lambda b, o: struct.unpack_from("<I", b, o)[0]
    magic = u32(head, 0)
    if magic != MAGIC_UI:
        return {"magic": hex(magic), "magic_ok": False}
    disp_st = u32(head, 40)
    disp_blk = rm.read(ui_ptr + 12288, 32)
    pres_blk = rm.read(ui_ptr + 0x4810, 40)
    tail_blk = rm.read(ui_ptr + 38424, 24)
    if disp_st == 0xFFFFFFFF:
        badge_label = "DETACHED"
    elif disp_st & 0x8:
        badge_label = "ERR"
    elif disp_st & 0x4:
        badge_label = "BUSY"
    elif disp_st & 0x2:
        badge_label = "READY (LIVE)"
    elif disp_st & 0x10:
        badge_label = "WARM"
    elif disp_st & 0x1:
        badge_label = f"PREROLL ({(disp_st >> 8) & 0xF}/12)"
    else:
        badge_label = hex(disp_st)
    return {
        "magic_ok": True,
        "shutdown": u32(head, 24),
        "save_error": u32(head, 28),
        "loaded": u32(head, 32),
        "display_status": hex(disp_st),
        "badge_label": badge_label,
        "live_ready": bool(disp_st != 0xFFFFFFFF and (disp_st & 0x2)),
        "icon_attached": u32(disp_blk, 8),
        "icon_error": u32(disp_blk, 24),
        "icon_presents": u32(pres_blk, 8),
        "icon_refreshes": u32(pres_blk, 12),
        "icon_present_fail": u32(pres_blk, 16),
        "icon_not_current": u32(pres_blk, 20),
        "usb": u32(pres_blk, 24),
        "usb_events": u32(pres_blk, 28),
        "standby_kept": u32(pres_blk, 32),
        "standby_pause": u32(tail_blk, 8),
        "storage_target": u32(tail_blk, 20),
    }


def decode_pb_runtime(rm: ReadOnlyReader, pb_ptr: int) -> dict:
    b0 = rm.read(pb_ptr, 96)
    magic, sz = struct.unpack_from("<II", b0, 0)
    if magic != MAGIC_PB:
        return {"magic": hex(magic), "magic_ok": False, "size": sz}
    u32 = lambda b, o: struct.unpack_from("<I", b, o)[0]
    paths = rm.read(pb_ptr + 232, 256)
    disp = rm.read(pb_ptr + 2080, 24)
    ui_b = rm.read(pb_ptr + 8196, 48)
    nb_b = rm.read(pb_ptr + 9356, 56)
    return {
        "magic_ok": True,
        "size": sz,
        "size_match": (sz == SIZE_PB),
        "key": u32(b0, 8),
        "shutdown": u32(b0, 16),
        "started": u32(b0, 40),
        "error": u32(b0, 44),
        "polls": u32(b0, 48),
        "current_id": hex(u32(b0, 52)),
        "cache_valid": u32(b0, 56),
        "lookup_count": u32(b0, 64),
        "lookup_error": u32(b0, 68),
        "frames": u32(b0, 72),
        "playing": u32(b0, 76),
        "key_presses": u32(b0, 88),
        "native_path": cstr(paths[352 - 232 : 416 - 232]),
        "directory": cstr(paths[416 - 232 : 480 - 232]),
        "badge_attached": u32(disp, 0),
        "disp_callbacks": u32(disp, 8),
        "disp_error": u32(disp, 16),
        "ui_polls": u32(ui_b, 8),
        "ui_presented": u32(ui_b, 12),
        "ui_detached": u32(ui_b, 16),
        "ui_render_error": u32(ui_b, 20),
        "consumed_rec": u32(ui_b, 28),
        "nb_stage": u32(nb_b, 0),
        "nb_starts": u32(nb_b, 12),
        "nb_returns": u32(nb_b, 16),
        "nb_redirects": u32(nb_b, 20),
        "nb_w": u32(nb_b, 36),
        "nb_h": u32(nb_b, 40),
        "nb_fail": u32(nb_b, 48),
    }


def decode_layer0(rm: ReadOnlyReader, ptr: int) -> dict:
    raw = rm.read(ptr, 464)
    magic, sz = struct.unpack_from("<II", raw, 0)
    if magic != MAGIC_LAYER0:
        return {"magic": hex(magic), "magic_ok": False, "ctx_size": sz}
    m = raw[8 : 8 + 416]
    u32 = lambda o: struct.unpack_from("<I", m, o)[0]
    i32 = lambda o: struct.unpack_from("<i", m, o)[0]
    u64 = lambda o: struct.unpack_from("<Q", m, o)[0]
    tail = rm.read(ptr + 11424, 88)
    evf_ema, evf_slow, evf_fast, evf_pace30, evf_pace_pad, evf_ticket, _ = struct.unpack_from("<IBBBBII", tail, 0)
    (_, _, _, _, _, evf_skips, evf_switches, lag0_tear, lag0_recycled, _) = struct.unpack_from("<QQIIQIIIIQ", tail, 16)
    ar = u32(272)
    return {
        "magic_ok": True,
        "ctx_size": sz,
        "size_match": (sz == SIZE_LAYER0),
        "active_route": ar,
        "route_name": "EVF" if ar == 3 else ("LCD" if ar == 0 else f"route_{ar}"),
        "online": u32(132),
        "enabled": u32(136),
        "display_ready": u32(140),
        "hook_active": u32(148),
        "quarantined": u32(152),
        "surface_bytes": u32(164),
        "fps_milli": u32(288),
        "grades": u32(72),
        "grade_us": u32(76),
        "max_grade_us": u32(80),
        "frame_us": u32(352),
        "max_frame_us": u32(356),
        "overlapped_frames": u32(360),
        "wait_no_bank": u32(332),
        "last_latency_us": u32(96),
        "max_latency_us": u32(100),
        "last_interframe_ms": u32(104),
        "max_interframe_ms": u32(108),
        "disp_calls": u32(16),
        "disp_substituted": u32(20),
        "disp_kept_current": u32(24),
        "disp_stock_pass": u32(28),
        "disp_rejects": u32(32),
        "vsync_ticks": u32(36),
        "lcd_substituted": u32(276),
        "evf_substituted": u32(280),
        "evf_vsync_seq": u64(304),
        "enqueue_seen": u32(44),
        "enqueue_copied": u32(48),
        "last_copy_us": u32(376),
        "last_lut_us": u32(380),
        "last_hdf_us": u32(384),
        "last_grain_us": u32(388),
        "last_clean_us": u32(392),
        "live_reuse_hits": u32(396),
        "live_reuse_misses": u32(400),
        "smp_helpers_online": u32(404),
        "errors": u32(120),
        "last_result": i32(124),
        "pool_result": i32(128),
        "evf_ema_frame_us": evf_ema,
        "evf_slow_streak": evf_slow,
        "evf_fast_streak": evf_fast,
        "evf_src_120hz": bool(evf_fast & 0x80),
        "evf_vsync_120hz": bool(evf_pace_pad & 0x80),
        "evf_pace_30": evf_pace30,
        "evf_pace_ticket": evf_ticket,
        "evf_pace_skips": evf_skips,
        "evf_pace_switches": evf_switches,
        "lag0_tear_drops": lag0_tear,
        "lag0_recycled_skips": lag0_recycled,
    }


def decode_lut_core(rm: ReadOnlyReader, ptr: int) -> dict:
    p0 = rm.read(ptr, 32)
    magic, rw_lock, active, gen, is_1d, xm6_mode = struct.unpack_from("<IIIIiB", p0, 0)
    if magic != MAGIC_LUTCORE:
        return {"magic": hex(magic), "magic_ok": False}
    mid = rm.read(ptr + 1636, 212)
    path = cstr(mid[0:64])
    st = struct.unpack_from("<8I", mid, 1712 - 1636)
    return {
        "magic_ok": True,
        "active": active,
        "generation": gen,
        "xm6_mode": xm6_mode,
        "active_path": path,
        "stats": {
            "prepare_ok": st[0],
            "prepare_fail": st[1],
            "nv16_neon": st[2],
            "nv16_scalar": st[3],
            "nv16_xm6": st[4],
            "nv12_neon": st[5],
            "nv12_scalar": st[6],
        },
    }


def decode_xm6_bridge(rm: ReadOnlyReader, ptr: int) -> dict:
    head = rm.read(ptr, 72)
    hu32 = lambda o: struct.unpack_from("<I", head, o)[0]
    return {
        "xm6_busy": hu32(16),
        "breaker_tripped": hu32(20),
        "diag_ran": hu32(36),
        "diag_passed": hu32(40),
        "last_err": hu32(44),
        "last_dsp_status": hex(hu32(48)),
        "last_still_ms": hu32(52),
        "last_live_us": hu32(56),
        "still_ok": hu32(60),
        "live_ok": hu32(64),
        "fallback_cnt": hu32(68),
    }


def decode_filmsim(rm: ReadOnlyReader, ptr: int) -> dict:
    b0 = rm.read(ptr, 312)
    magic, sz = struct.unpack_from("<II", b0, 0)
    if magic != MAGIC_FILMSIM:
        return {"magic": hex(magic), "magic_ok": False, "size": sz}
    u32 = lambda buf, o: struct.unpack_from("<I", buf, o)[0]
    u64 = lambda buf, o: struct.unpack_from("<Q", buf, o)[0]
    cfg_raw = b0[64:128]
    b_mid = rm.read(ptr + 4020, 100)
    b_tail = rm.read(ptr + 9440, 104)
    tb = u32(b_mid, 4100 - 4020)
    return {
        "magic_ok": True,
        "size": sz,
        "size_match": (sz == SIZE_FILMSIM),
        "stopped": u32(b0, 8),
        "cfg_active": u32(b0, 16),
        "dormant": u32(b0, 20),
        "cfg": {
            "film_style": cfg_raw[16],
            "zf_intensity": cfg_raw[17],
            "zf_size": cfg_raw[18],
            "zf_blur_mode": cfg_raw[19],
            "hdf_level": cfg_raw[25],
            "live_link": cfg_raw[26],
            "apply_mode": cfg_raw[27],
            "xm6_mode": cfg_raw[28],
            "wysiwyg_preview": cfg_raw[29],
        },
        "live_applied": u32(b0, 208),
        "live_skipped": u32(b0, 212),
        "photo0_completed": u32(b_mid, 12),
        "photo0_bypassed": u32(b_mid, 16),
        "photo0_failed": u32(b_mid, 20),
        "pool_suspended": u32(b_mid, 4096 - 4020),
        "lv_tb_slots": [TB_STATE_NAMES.get((tb >> (s * 3)) & 7, "?") for s in range(3)],
        "l0_feed_pushes": u64(b_tail, 9536 - 9440),
    }


def decode_live_runtime(rm: ReadOnlyReader, ptr: int) -> dict:
    hdr = rm.read(ptr, 8)
    magic, sz = struct.unpack_from("<II", hdr, 0)
    if magic != MAGIC_LIVERT:
        return {"magic": hex(magic), "magic_ok": False, "size": sz}
    b_cap = rm.read(ptr + 1620, 340)
    b_str = rm.read(ptr + 12632, 240)
    b_aud = rm.read(ptr + 19216, 24)
    prog12 = rm.u32(ptr + 21936)
    rev_g, rev_d = struct.unpack("<II", rm.read(ptr + 23744, 8))
    cu32 = lambda o: struct.unpack_from("<I", b_cap, o - 1620)[0]
    cu64 = lambda o: struct.unpack_from("<Q", b_cap, o - 1620)[0]
    su32 = lambda o: struct.unpack_from("<I", b_str, o - 12632)[0]
    su64 = lambda o: struct.unpack_from("<Q", b_str, o - 12632)[0]
    return {
        "magic_ok": True,
        "size": sz,
        "size_match": (sz == SIZE_LIVERT),
        "capture_phase": cu32(1620),
        "requested": cu32(1728),
        "task_started": cu32(1732),
        "shutdown": cu32(1740),
        "poll_count": cu64(1752),
        "full_presses": cu64(1760),
        "writer_returns": cu64(1768),
        "last_native_path": cstr(b_cap[1832 - 1620 : 1864 - 1620]),
        "transaction_count": cu32(1952),
        "transaction_error": cu32(1956),
        "width": su32(12632),
        "height": su32(12636),
        "job": su32(12652),
        "encoded": su64(12712),
        "encode_last_us": su64(12736),
        "effective_fps_milli": su64(12760),
        "ring_fill": su64(12768),
        "backlog_dropped": su64(12784),
        "copy_dropped": su64(12792),
        "stream_error": su32(12864),
        "preroll_progress_12": prog12 & 0xF,
        "review_gate": rev_g,
        "review_deferrals": rev_d,
        "audio": dict(zip(("phase", "error", "starts", "tracks", "skipped", "warm"),
                          struct.unpack("<6I", b_aud))),
    }


def decode_flight_ring(rm: ReadOnlyReader) -> dict:
    head = rm.u64(V71R7_DRAM_FLIGHT_HEAD_VA)
    ring = rm.read(V71R7_DRAM_FLIGHT_RING_VA, 64 * 32)
    recs = []
    for i in range(64):
        tick, ev, cf, seq, a, b, c, _ = struct.unpack_from("<QHHIIIII", ring, i * 32)
        if ev == 0 and seq == 0 and tick == 0:
            continue
        recs.append({
            "slot": i, "seq": seq, "tick": tick, "event": ev,
            "event_name": FLIGHT_EVENT_NAMES.get(ev, f"EV_{ev}"),
            "core_flags": hex(cf), "a": a, "b": b, "c": c,
        })
    recs.sort(key=lambda r: (r["seq"], r["tick"]))
    wd = rm.read(V71R7_DRAM_WATCHDOG_VA, 32)
    wd_magic, wd_stalled, wd_dumps, wd_err, wd_tick = struct.unpack_from("<4IQ", wd, 0)
    return {
        "head": head,
        "last_24": recs[-24:],
        "total_nonzero": len(recs),
        "watchdog": {
            "magic": hex(wd_magic), "stalled_slots": wd_stalled,
            "dumps_written": wd_dumps, "last_err": wd_err, "last_dump_tick": wd_tick,
        },
    }


def take_snapshot(rm: ReadOnlyReader, ptrs: dict) -> dict:
    csl_magic, csl_drv = struct.unpack("<II", rm.read(ADDR_CSL1, 8))
    csl_ch = "A" if csl_drv in (1, 65) else ("B" if csl_drv in (2, 66) else str(csl_drv))
    anc = rm.read(V71R7_DRAM_ANCHOR_VA, 72)
    magic, flags, lut_ptr, l0_ptr, menu_ptr, permit, gen, xm6_ptr = struct.unpack_from("<IIQQQIIQ", anc, 0)
    lut_master, lut_mask, xm6_m, lut_set, lut_epoch = struct.unpack_from("<BBBBI", anc, 48)
    snap = {
        "ts": time.time(),
        "mono": time.monotonic(),
        "build_id": hex(rm.u32(ADDR_BUILD_ID)),
        "panel_bank_l0": rm.u32(ADDR_PANEL_BANK_L0),
        "panel_bank_r5": rm.u32(ADDR_PANEL_BANK_R5),
        "standby_quiesce": rm.u32(ADDR_STANDBY_QUIESCE),
        "xm6_hw_state": rm.u32(ADDR_XM6_STATE),
        "xm6_fw_loaded": rm.read(ADDR_XM6_LOADED, 1)[0],
        "xm6_loader_fault": rm.read(ADDR_XM6_FAULT, 1)[0],
        "csl1": {"magic": hex(csl_magic), "raw_drive": csl_drv, "drive": csl_ch},
        "nf_ctrl": decode_nf_ctrl(rm),
        "anchor": {
            "magic": hex(magic), "magic_ok": (magic == MAGIC_ANCHOR),
            "flags": hex(flags), "lut_ctx": hex(lut_ptr), "l0_ctx": hex(l0_ptr),
            "menu_ctx": hex(menu_ptr), "xm6_bridge": hex(xm6_ptr),
            "lut_master_on": lut_master, "lut_stage_mask": lut_mask,
            "xm6_mode": xm6_m, "active_generation": gen,
        },
    }
    if valid_ram(ptrs["ui"], 38440):
        snap["ui_state"] = decode_ui_state(rm, ptrs["ui"])
    if valid_ram(ptrs["live_rt"], SIZE_LIVERT):
        snap["live_rt"] = decode_live_runtime(rm, ptrs["live_rt"])
    if valid_ram(ptrs["pb"], SIZE_PB):
        snap["pb_rt"] = decode_pb_runtime(rm, ptrs["pb"])
    if valid_ram(ptrs["filmsim"], SIZE_FILMSIM):
        snap["filmsim"] = decode_filmsim(rm, ptrs["filmsim"])
    if valid_ram(l0_ptr, SIZE_LAYER0):
        snap["layer0"] = decode_layer0(rm, l0_ptr)
    if valid_ram(lut_ptr, SIZE_LUTCORE):
        snap["lut_core"] = decode_lut_core(rm, lut_ptr)
    if valid_ram(xm6_ptr, 72):
        snap["xm6_bridge"] = decode_xm6_bridge(rm, xm6_ptr)
    return snap


def run_selftest_ro(client: Client, dbg: RtosDebug) -> dict:
    """Verify firmware strictly rejects write, translate, shell, Linux bridge, and MMIO read."""
    results = {}

    def expect_reject(name: str, fn, allowed_codes=(1, 5)):
        try:
            fn()
            raise AssertionError(f"SECURITY FAILURE: {name} was unexpectedly permitted!")
        except BackendError as exc:
            if exc.code not in allowed_codes:
                raise AssertionError(f"{name}: unexpected backend error {exc.code}") from exc
            results[name] = f"REJECTED (backend_err={exc.code})"
        except RuntimeError as exc:
            results[name] = f"BLOCKED_CLIENT ({exc})"

    expect_reject("ram_write_subop3", lambda: dbg.write(ADDR_NF_CTRL, b"\x00\x00\x00\x00"), (5,))
    expect_reject("translate_at_subop1", lambda: dbg.translate(ADDR_NF_CTRL, False), (5,))
    expect_reject("rtos_shell_subop4", lambda: dbg.job_status(), (5,))
    expect_reject("linux_bridge_op6", lambda: client.query(6, b""), (5,))
    expect_reject("mmio_read_0x15431000", lambda: dbg.read(0x15431000, 4), (1,))
    expect_reject("unmapped_read_0xA40000000", lambda: dbg.read(0xA40000000, 4), (1,))
    return results


def main() -> None:
    ap = argparse.ArgumentParser(description="Read-Only Nikon Z8 Pure-EL1 USB Diagnostic Probe")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("info", help="Handshake, identity, status, EL1 regs & root pointers")

    p_snap = sub.add_parser("snap", help="Capture full Pure-EL1 live telemetry snapshot(s)")
    p_snap.add_argument("--count", type=int, default=1, help="Number of snapshots")
    p_snap.add_argument("--interval", type=float, default=1.0, help="Seconds between snapshots")
    p_snap.add_argument("--out", type=Path, default=None, help="Optional JSON output file")

    p_peek = sub.add_parser("peek", help="Read-only bounded DRAM/ROM memory peek")
    p_peek.add_argument("address", type=lambda s: int(s, 0), help="Address in DRAM 0xA00000000..0xA40000000 or ROM 0x40000000..0x50000000")
    p_peek.add_argument("length", type=lambda s: int(s, 0), help="Byte count")
    p_peek.add_argument("--out", type=Path, default=None, help="Optional binary output file")

    sub.add_parser("selftest-ro", help="Verify firmware rejects writes, AT, shell, Linux bridge & MMIO")

    args = ap.parse_args()
    with open_transport() as transport:
        client = Client(transport)
        hello = client.hello()
        rm = ReadOnlyReader(client)

        if args.cmd == "info":
            st_raw = client.query(1)
            st_words = struct.unpack("<8I", st_raw) if len(st_raw) == 32 else ()
            out = {
                "transport_identity": getattr(transport, "identity", None),
                "hello": hello,
                "status": {
                    "firmware_code": st_words[0],
                    "active": st_words[1],
                    "capabilities": hex(st_words[2]),
                    "build_id": hex(st_words[3]),
                    "boot_phase": st_words[4] & 0xFF,
                    "safe_bypass": (st_words[4] >> 8) & 0xFF,
                    "executions": st_words[5],
                    "rejected": st_words[6],
                    "ctrl_magic": hex(st_words[7]),
                } if st_words else st_raw.hex(),
                "el1_registers": rm.debug.registers(),
                "nf_ctrl": decode_nf_ctrl(rm),
                "ptrs": {k: (hex(v) if isinstance(v, int) else v) for k, v in resolve_nf_ptrs(rm).items()},
            }
            print(json.dumps(out, indent=2))
            return

        if args.cmd == "selftest-ro":
            res = run_selftest_ro(client, rm.debug)
            print(json.dumps({"readonly_selftest_passed": True, "checks": res}, indent=2))
            return

        if args.cmd == "peek":
            data = rm.read(args.address, args.length)
            if args.out:
                args.out.write_bytes(data)
                print(json.dumps({"address": hex(args.address), "bytes": len(data), "output": str(args.out.resolve())}, indent=2))
            else:
                for off in range(0, len(data), 16):
                    chunk = data[off : off + 16]
                    hx = " ".join(f"{b:02x}" for b in chunk)
                    asc = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
                    print(f"{args.address + off:010x}: {hx:<47s}  |{asc}|")
            return

        # snap
        ptrs = resolve_nf_ptrs(rm)
        snaps = []
        for i in range(args.count):
            s = take_snapshot(rm, ptrs)
            s["idx"] = i
            snaps.append(s)
            ui = s.get("ui_state") or {}
            rt = s.get("live_rt") or {}
            l0 = s.get("layer0") or {}
            pb = s.get("pb_rt") or {}
            nf = s.get("nf_ctrl") or {}
            print(
                f"[{i+1}/{args.count}] bid={s['build_id']} card={nf.get('active_drive')} "
                f"badge={ui.get('badge_label')}({ui.get('display_status')}) pres={ui.get('icon_presents')}/fail={ui.get('icon_present_fail')} "
                f"live_req={rt.get('requested')} enc={rt.get('encoded')} tx={rt.get('transaction_count')}/{rt.get('transaction_error')} "
                f"pb_rec={pb.get('consumed_rec')} nb={pb.get('nb_starts')} "
                f"route={l0.get('route_name')} fps={l0.get('fps_milli')} grades={l0.get('grades')} sub={l0.get('disp_substituted')} "
                f"xm6={s.get('xm6_hw_state')}",
                flush=True,
            )
            if i + 1 < args.count:
                time.sleep(args.interval)
        flight = decode_flight_ring(rm)
        report = {
            "schema": "z8-extended-usb-probe/v1",
            "transport_identity": getattr(transport, "identity", None),
            "hello": hello,
            "ptrs": {k: (hex(v) if isinstance(v, int) else v) for k, v in ptrs.items()},
            "flight": flight,
            "snaps": snaps,
        }
        if args.out:
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            print(f"SAVED: {args.out}")
        elif args.count == 1:
            print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
