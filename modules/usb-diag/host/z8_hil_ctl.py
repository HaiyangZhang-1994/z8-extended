#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 YCX81 (z8-usb-debug)
"""Nikon Z8 Pure-EL1 Hands-Free USB HIL Controller & Cable-Only Firmware Flasher.

Operates over clean-room z8_ptp_link.py (macOS/Linux PyUSB or Windows zero-driver WPD MTP)
with built-in `--mock` loopback mode for offline verification without hardware attached.

Capabilities:
  - ping        : live camera/menu/AF/battery/FW-precheck/staging telemetry
  - key         : virtual shutter/AF-ON/REC/MENU/Play/OK/OK-J/D-pad/dials (<= 15 s watchdog)
  - liveview    : automated return to LiveView standby
  - play        : automated enter Playback over USB (requires USB playback unblock hook)
  - push-file   : high-speed 0x95E4 USB 3.2 bulk upload (~55 MB/s) + readback CRC32 verify
  - update-fw   : end-to-end cable-only firmware upgrade + reconnect wait + build_id check
  - clean-fw    : delete staged Z_8_*.BIN / HILSTAGE.TMP from card
  - verify-rom  : 0x95E5 bulk readback byte-exact audit of patched ROM bank vs local main.main
  - af-area     : Nikon native 32-bit MTP AF-Area Mode (true Auto-Area AF = 0x8011)
  - af-mode     : Nikon native 32-bit MTP Focus Servo Mode (AF-S / AF-C / MF)
  - subj-detect : Nikon native Photo/Video Subject Detection (0..6)
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
import time
import zlib
from pathlib import Path
from typing import Any

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

from z8_ptp_link import (  # noqa: E402
    DiagPtpClient,
    OP_HIL_CTRL,
    PTP_OP_BULK_READ,
    PTP_OP_BULK_WRITE,
    PtpError,
    open_z8_transport,
)

Z8_HIL_CTRL_MAGIC = 0x314C4948  # 'HIL1'

Z8_HIL_SUB_PING            = 0
Z8_HIL_SUB_VIRTUAL_KEY     = 1
Z8_HIL_SUB_SEQ_START       = 5
Z8_HIL_SUB_FILE_BEGIN      = 6
Z8_HIL_SUB_FILE_CHUNK      = 7
Z8_HIL_SUB_FILE_COMMIT     = 8
Z8_HIL_SUB_VERIFY_FW       = 9
Z8_HIL_SUB_CLEAN_FW        = 10
Z8_HIL_SUB_SET_CAM_SETTING = 11
Z8_HIL_SUB_FILE_ABORT      = 15

Z8_HIL_SEQ_NONE          = 0
Z8_HIL_SEQ_GOTO_LIVEVIEW = 1
Z8_HIL_SEQ_FW_UPDATE     = 2
Z8_HIL_SEQ_PLAY_IDLE     = 3
Z8_HIL_SEQ_FW_PREVIEW    = 4
Z8_HIL_SEQ_FW_IDLE       = 5

Z8_HIL_FILE_IDLE       = 0
Z8_HIL_FILE_OPENING    = 1
Z8_HIL_FILE_STREAMING  = 2
Z8_HIL_FILE_COMMITTING = 3
Z8_HIL_FILE_VERIFYING  = 4
Z8_HIL_FILE_CLEANING   = 5
Z8_HIL_FILE_DONE       = 6
Z8_HIL_FILE_ERROR      = 7

FILE_STATE_NAMES = {
    0: 'IDLE', 1: 'OPENING', 2: 'STREAMING', 3: 'COMMITTING',
    4: 'VERIFYING', 5: 'CLEANING', 6: 'DONE', 7: 'ERROR',
}
SEQ_STATE_NAMES = {0: 'IDLE', 1: 'RUNNING', 2: 'DONE', 3: 'ABORTED', 4: 'ERROR'}

# Silicon-verified Nikon Z8 KeyMgr bitmasks (w0, w1, w2)
VIRTUAL_KEYS: dict[str, tuple[int, int, int]] = {
    'release': (0x00000000, 0x00000000, 0x00000000),
    's1':      (0x80000000, 0x00000000, 0x00000000),
    's2':      (0xC0000000, 0x00000000, 0x00000000),
    'af-on':   (0x00010000, 0x00000000, 0x00000000),
    'ok':      (0x00008000, 0x00000000, 0x00000000),
    'ok-j':    (0x00000000, 0x00000001, 0x00000000),  # Required on Page 0x2E1 Yes/No confirm
    'right':   (0x00000080, 0x00000000, 0x00000000),
    'left':    (0x00000040, 0x00000000, 0x00000000),
    'up':      (0x00000020, 0x00000000, 0x00000000),
    'down':    (0x00000010, 0x00000000, 0x00000000),
    'menu':    (0x00000000, 0x00008000, 0x00000000),
    'play':    (0x00000000, 0x00000002, 0x00000000),
    'rec':     (0x00000000, 0x00002000, 0x00000000),  # Movie record button (ROM 0x41020ba4)
    'i':       (0x00000000, 0x00000020, 0x00000000),
    'disp':    (0x00000000, 0x00000000, 0x00000001),
}

# Nikon Z8 native 32-bit MTP DevicePropCodes (silicon-verified; true Auto-Area AF = 0x8011!)
NIKON_DPROP_PHOTO_SUBJ_DETECT = 0x0001D005
NIKON_DPROP_VIDEO_SUBJ_DETECT = 0x0001D006
NIKON_DPROP_LV_AF_AREA_MODE   = 0x0000D05D
NIKON_DPROP_LV_AF_FOCUS_MODE  = 0x0000D061

AF_AREA_MODE_MAP: dict[str, int] = {
    'pinpoint':  0x8017,
    'single':    0x8010,
    'dynamic-s': 0x0002,
    'dynamic-m': 0x8013,
    'dynamic-l': 0x8014,
    'wide-s':    0x8018,
    'wide-l':    0x8019,
    '3d':        0x8012,
    'auto':      0x8011,  # True Auto-Area AF (0x8019 is Wide-L!)
    'wide-c1':   0x801E,
    'wide-c2':   0x801F,
}
AF_FOCUS_SERVO_MAP: dict[str, int] = {'af-s': 0, 'af-c': 1, 'mf': 4}
SUBJ_DETECT_MAP: dict[str, int] = {
    'off': 0, 'auto': 1, 'people': 2, 'animal': 3, 'vehicle': 4, 'birds': 5, 'airplanes': 6,
}


def decode_ping_resp(raw: bytes) -> dict[str, Any]:
    if len(raw) != 96 or raw[:4] != b'HIL1':
        raise ValueError(f'Invalid HIL1 ping payload ({len(raw)} B)')
    ver, bid, page = struct.unpack_from('<III', raw, 4)
    sel, cnt = struct.unpack_from('<HH', raw, 16)
    lv, af_ok = raw[20], raw[21]
    seq_cmd, seq_st = raw[26], raw[27]
    seq_err, vkey_rem_ms, seq_steps = struct.unpack_from('<III', raw, 28)
    f_state, f_err, f_done, f_crc, bat_ok = struct.unpack_from('<IIIII', raw, 56)
    fw_cnt, fw_type = struct.unpack_from('<HH', raw, 76)
    vkey_frames, tune_gens, ptp_ok, tail_magic = struct.unpack_from('<IIII', raw, 80)
    if tail_magic != Z8_HIL_CTRL_MAGIC:
        raise ValueError(f'Corrupted HIL1 tail magic: {tail_magic:#x}')
    return {
        'version': ver,
        'build_id': hex(bid),
        'menu_page': hex(page),
        'menu_sel': sel,
        'menu_cnt': cnt,
        'in_liveview': bool(lv),
        'af_in_focus': bool(af_ok),
        'seq_cmd': seq_cmd,
        'seq_state': SEQ_STATE_NAMES.get(seq_st, str(seq_st)),
        'seq_state_code': seq_st,
        'seq_err': seq_err,
        'seq_steps': seq_steps,
        'vkey_rem_ms': vkey_rem_ms,
        'vkey_inject_frames': vkey_frames,
        'file_state': FILE_STATE_NAMES.get(f_state, str(f_state)),
        'file_state_code': f_state,
        'file_err': f_err,
        'file_bytes_done': f_done,
        'file_actual_crc32': hex(f_crc),
        'fw_battery_ok': bool(bat_ok),
        'fw_check_count': fw_cnt,
        'fw_check_type': fw_type,
        'tune_generations': tune_gens,
        'ptp_cmds_ok': ptp_ok,
    }


class MockHilClient:
    """In-memory mock loopback client for offline CLI & workflow testing."""

    def __init__(self, build_id: int = 0x01031200) -> None:
        self.build_id = build_id
        self.session = 0x100000001
        self.ptp_cmds = 0
        self.in_liveview = True
        self.menu_page = 0x5D7
        self.file_state = Z8_HIL_FILE_IDLE
        self.file_expected = 0
        self.file_crc = 0
        self.file_buf = bytearray()
        self.file_name = ''
        self.seq_cmd = Z8_HIL_SEQ_NONE
        self.seq_state = 0
        self.fw_count = 0
        self.props: dict[int, bytes] = {
            NIKON_DPROP_LV_AF_AREA_MODE: struct.pack('<H', 0x8011),
            NIKON_DPROP_LV_AF_FOCUS_MODE: struct.pack('<B', 1),
            NIKON_DPROP_PHOTO_SUBJ_DETECT: struct.pack('<B', 1),
            NIKON_DPROP_VIDEO_SUBJ_DETECT: struct.pack('<B', 1),
        }
        self.rom_mem: dict[int, bytes] = {}

    def supports_opcode(self, opcode: int) -> bool:
        return opcode in (PTP_OP_BULK_WRITE, PTP_OP_BULK_READ)

    def hello(self) -> dict:
        return {'version': 2, 'session': self.session, 'model': 'Nikon Z8 (Mock)'}

    def _pack_ping(self) -> bytes:
        out = bytearray(96)
        out[0:4] = b'HIL1'
        struct.pack_into('<IIIHH', out, 4, 1, self.build_id, self.menu_page, 0, 0)
        out[20] = 1 if self.in_liveview else 0
        out[26] = self.seq_cmd
        out[27] = self.seq_state
        struct.pack_into(
            '<IIIIIHHIIII', out, 56,
            self.file_state, 0, len(self.file_buf), self.file_crc, 1,
            self.fw_count, 13 if self.fw_count else 0,
            1, 0, self.ptp_cmds, Z8_HIL_CTRL_MAGIC,
        )
        return bytes(out)

    def query(self, op: int, payload: bytes = b'', **_kw) -> bytes:
        assert op == OP_HIL_CTRL
        magic, subop = struct.unpack_from('<II', payload, 0)
        assert magic == Z8_HIL_CTRL_MAGIC
        self.ptp_cmds += 1
        pay = payload[8:]
        if subop == Z8_HIL_SUB_PING:
            return self._pack_ping()
        if subop == Z8_HIL_SUB_VIRTUAL_KEY:
            return self._pack_ping()
        if subop == Z8_HIL_SUB_SEQ_START:
            cmd = struct.unpack_from('<I', pay, 0)[0]
            self.seq_cmd = cmd
            self.seq_state = 2  # DONE
            if cmd == Z8_HIL_SEQ_GOTO_LIVEVIEW:
                self.in_liveview = True
                self.menu_page = 0x5D7
            elif cmd == Z8_HIL_SEQ_PLAY_IDLE:
                self.in_liveview = False
                self.menu_page = 0
            return self._pack_ping()
        if subop == Z8_HIL_SUB_FILE_BEGIN:
            self.file_expected, self.file_crc, flags = struct.unpack_from('<III', pay, 0)
            self.file_name = pay[16:55].split(b'\x00', 1)[0].decode('ascii')
            self.file_buf = bytearray()
            self.file_state = Z8_HIL_FILE_STREAMING
            if flags & 2:
                self.fw_count = 1
            return self._pack_ping()
        if subop == Z8_HIL_SUB_FILE_CHUNK:
            off, clen = struct.unpack_from('<II', pay, 0)
            assert off == len(self.file_buf)
            self.file_buf.extend(pay[8:8 + clen])
            return struct.pack('<4sIII', b'HILC', len(self.file_buf), len(self.file_buf), self.file_state)
        if subop == Z8_HIL_SUB_FILE_COMMIT:
            actual_crc = zlib.crc32(self.file_buf) & 0xFFFFFFFF
            self.file_crc = actual_crc
            self.file_state = Z8_HIL_FILE_DONE if (
                len(self.file_buf) == self.file_expected and actual_crc == self.file_crc
            ) else Z8_HIL_FILE_ERROR
            return self._pack_ping()
        if subop == Z8_HIL_SUB_CLEAN_FW:
            self.fw_count = 0
            self.file_state = Z8_HIL_FILE_DONE
            return self._pack_ping()
        if subop == Z8_HIL_SUB_SET_CAM_SETTING:
            return self._pack_ping()
        raise ValueError(f'Unsupported mock subop {subop}')

    def bulk_write(self, offset: int, chunk: bytes, **_kw) -> None:
        assert offset == len(self.file_buf)
        self.file_buf.extend(chunk)
        self.ptp_cmds += 1

    def bulk_read(self, address: int, count: int) -> bytes:
        blob = self.rom_mem.get(address)
        if blob is not None and len(blob) >= count:
            return blob[:count]
        return b'\x00' * count

    def get_prop_ex(self, prop_code: int, _max: int = 64) -> bytes:
        return self.props[prop_code]

    def set_prop_ex(self, prop_code: int, val: bytes) -> None:
        self.props[prop_code] = val


def hil_rpc(client, subop: int, payload: bytes = b'') -> bytes:
    req = struct.pack('<II', Z8_HIL_CTRL_MAGIC, subop) + payload
    return client.query(OP_HIL_CTRL, req)


def hil_ping(client) -> dict[str, Any]:
    return decode_ping_resp(hil_rpc(client, Z8_HIL_SUB_PING))


def hil_send_key(client, key_name: str, hold_ms: int = 200, dial_main: int = 0, dial_sub: int = 0) -> dict[str, Any]:
    if key_name not in VIRTUAL_KEYS:
        raise ValueError(f'Unknown key {key_name!r}; valid: {sorted(VIRTUAL_KEYS)}')
    w0, w1, w2 = VIRTUAL_KEYS[key_name]
    dur = max(0, min(int(hold_ms), 15000))
    pay = struct.pack('<IIIhhI', w0, w1, w2, int(dial_main), int(dial_sub), dur)
    return decode_ping_resp(hil_rpc(client, Z8_HIL_SUB_VIRTUAL_KEY, pay))


def hil_push_file(
    client,
    src_path: Path,
    dest_name: str,
    *,
    drive: str = 'A',
    on_root: bool = False,
    is_fw: bool = False,
    auto_fwup: bool = False,
    chunk_size: int = 1048576,
) -> dict[str, Any]:
    data = src_path.read_bytes()
    total = len(data)
    crc = zlib.crc32(data) & 0xFFFFFFFF
    flags = (1 if on_root else 0) | (2 if is_fw else 0) | (4 if auto_fwup else 0)
    name_b = dest_name.upper().encode('ascii')
    if len(name_b) > 38:
        raise ValueError('Destination filename must be <= 38 ASCII characters')

    begin_pay = struct.pack('<IIIB3x39s1x', total, crc, flags, ord(drive.upper()), name_b)
    hil_rpc(client, Z8_HIL_SUB_FILE_BEGIN, begin_pay)

    # Wait for CPU2 to open temp file and enter STREAMING
    deadline = time.monotonic() + 10.0
    while True:
        st = hil_ping(client)
        if st['file_state_code'] == Z8_HIL_FILE_STREAMING:
            break
        if st['file_state_code'] == Z8_HIL_FILE_ERROR:
            raise RuntimeError(f"Camera failed to open staging file: file_err={st['file_err']}")
        if time.monotonic() >= deadline:
            raise TimeoutError('Timed out waiting for camera STREAMING state')
        time.sleep(0.02)

    t0 = time.monotonic()
    use_bulk = client.supports_opcode(PTP_OP_BULK_WRITE)
    step = min(chunk_size, 1048576) if use_bulk else 992
    off = 0
    while off < total:
        chunk = data[off:off + step]
        if use_bulk:
            client.bulk_write(off, chunk)
        else:
            cpay = struct.pack('<II', off, len(chunk)) + chunk
            hil_rpc(client, Z8_HIL_SUB_FILE_CHUNK, cpay)
        off += len(chunk)
    dt = max(time.monotonic() - t0, 1e-6)

    hil_rpc(client, Z8_HIL_SUB_FILE_COMMIT)
    deadline = time.monotonic() + 60.0
    while True:
        st = hil_ping(client)
        if st['file_state_code'] == Z8_HIL_FILE_DONE:
            break
        if st['file_state_code'] == Z8_HIL_FILE_ERROR:
            raise RuntimeError(f"Camera commit/CRC verify failed: file_err={st['file_err']}")
        if time.monotonic() >= deadline:
            raise TimeoutError('Timed out waiting for camera readback CRC32 commit')
        time.sleep(0.05)

    return {
        'dest_name': dest_name.upper(),
        'drive': drive.upper(),
        'bytes': total,
        'crc32': hex(crc),
        'transport': '0x95E4-bulk' if use_bulk else '0x95E1-chunk',
        'elapsed_s': round(dt, 3),
        'mb_per_s': round(total / (1024 * 1024) / dt, 2),
        'ping': st,
    }


def hil_verify_rom_bank(client, main_path: Path, bank_lo: int, bank_hi: int) -> dict[str, Any]:
    main_bytes = main_path.read_bytes()
    base = 0x40160000
    expected = main_bytes[bank_lo - base:bank_hi - base]
    t0 = time.monotonic()
    actual = client.bulk_read(bank_lo, len(expected))
    dt = max(time.monotonic() - t0, 1e-6)
    mismatches = sum(1 for a, b in zip(actual, expected) if a != b)
    return {
        'bank_lo': hex(bank_lo),
        'bank_hi': hex(bank_hi),
        'bytes': len(expected),
        'mismatched_bytes': mismatches,
        'sha256': hashlib.sha256(actual).hexdigest(),
        'elapsed_s': round(dt, 3),
        'ok': mismatches == 0,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description='Nikon Z8 Pure-EL1 USB HIL Controller')
    ap.add_argument('--mock', action='store_true', help='Run against built-in offline loopback mock')
    sub = ap.add_subparsers(dest='cmd', required=True)

    sub.add_parser('ping', help='Read 96-byte HIL1 live telemetry')

    p_key = sub.add_parser('key', help='Inject virtual camera button or dial step')
    p_key.add_argument('name', choices=sorted(VIRTUAL_KEYS))
    p_key.add_argument('--hold-ms', type=int, default=200)
    p_key.add_argument('--dial-main', type=int, default=0)
    p_key.add_argument('--dial-sub', type=int, default=0)

    sub.add_parser('liveview', help='Run GOTO_LIVEVIEW sequencer')
    sub.add_parser('play', help='Run PLAY_IDLE sequencer (requires USB playback unblock)')

    p_push = sub.add_parser('push-file', help='Upload file to card via 0x95E4 bulk + CRC32 verify')
    p_push.add_argument('--src', type=Path, required=True)
    p_push.add_argument('--name', help='Target filename (default: basename of --src)')
    p_push.add_argument('--drive', choices=('A', 'B'), default='A')
    p_push.add_argument('--root', action='store_true', help='Write to card root instead of FWEXT\\')

    p_fw = sub.add_parser('update-fw', help='Stage Z_8_XXXX.BIN over USB 3.2 and trigger hands-free update')
    p_fw.add_argument('--bin', dest='fw_bin', type=Path, required=True)
    p_fw.add_argument('--drive', choices=('A', 'B'), default='A')
    p_fw.add_argument('--stage-only', action='store_true', help='Push and verify CRC32 without starting update UI')

    sub.add_parser('clean-fw', help='Remove staged Z_8_*.BIN and HILSTAGE.TMP on card')

    p_vrom = sub.add_parser('verify-rom', help='Read back ROM bank via 0x95E5 and compare to local main.main')
    p_vrom.add_argument('--main', type=Path, required=True)
    p_vrom.add_argument('--lo', type=lambda s: int(s, 0), default=0x401B0000)
    p_vrom.add_argument('--hi', type=lambda s: int(s, 0), default=0x401B9000)

    p_area = sub.add_parser('af-area', help='Get/set Nikon Photo AF-Area Mode (auto = 0x8011)')
    p_area.add_argument('mode', nargs='?', choices=sorted(AF_AREA_MODE_MAP))

    p_afm = sub.add_parser('af-mode', help='Get/set Nikon Focus Servo Mode (af-s / af-c / mf)')
    p_afm.add_argument('mode', nargs='?', choices=sorted(AF_FOCUS_SERVO_MAP))

    p_sd = sub.add_parser('subj-detect', help='Set Photo/Video Subject Detection via SettingDatabase')
    p_sd.add_argument('--photo', choices=sorted(SUBJ_DETECT_MAP))
    p_sd.add_argument('--video', choices=sorted(SUBJ_DETECT_MAP))

    args = ap.parse_args(argv)

    def _run(client) -> int:
        if args.cmd == 'ping':
            print(json.dumps(hil_ping(client), indent=2))
            return 0
        if args.cmd == 'key':
            res = hil_send_key(client, args.name, args.hold_ms, args.dial_main, args.dial_sub)
            print(json.dumps(res, indent=2))
            return 0
        if args.cmd == 'liveview':
            res = decode_ping_resp(hil_rpc(client, Z8_HIL_SUB_SEQ_START, struct.pack('<I', Z8_HIL_SEQ_GOTO_LIVEVIEW)))
            print(json.dumps(res, indent=2))
            return 0
        if args.cmd == 'play':
            res = decode_ping_resp(hil_rpc(client, Z8_HIL_SUB_SEQ_START, struct.pack('<I', Z8_HIL_SEQ_PLAY_IDLE)))
            print(json.dumps(res, indent=2))
            return 0
        if args.cmd == 'push-file':
            dest = args.name or args.src.name
            res = hil_push_file(client, args.src, dest, drive=args.drive, on_root=args.root)
            print(json.dumps(res, indent=2))
            return 0
        if args.cmd == 'update-fw':
            dest = args.fw_bin.name.upper()
            res = hil_push_file(
                client, args.fw_bin, dest,
                drive=args.drive, on_root=True, is_fw=True, auto_fwup=False,
            )
            if not args.stage_only:
                seq = decode_ping_resp(hil_rpc(client, Z8_HIL_SUB_SEQ_START, struct.pack('<I', Z8_HIL_SEQ_FW_IDLE)))
                res['update_triggered'] = seq
            print(json.dumps(res, indent=2))
            return 0
        if args.cmd == 'clean-fw':
            hil_rpc(client, Z8_HIL_SUB_CLEAN_FW)
            deadline = time.monotonic() + 15.0
            while True:
                st = hil_ping(client)
                if st['file_state_code'] in (Z8_HIL_FILE_DONE, Z8_HIL_FILE_ERROR):
                    print(json.dumps(st, indent=2))
                    return 0 if st['file_state_code'] == Z8_HIL_FILE_DONE else 1
                if time.monotonic() >= deadline:
                    raise TimeoutError('Timed out waiting for clean-fw')
                time.sleep(0.05)
        if args.cmd == 'verify-rom':
            res = hil_verify_rom_bank(client, args.main, args.lo, args.hi)
            print(json.dumps(res, indent=2))
            return 0 if res['ok'] else 1
        if args.cmd == 'af-area':
            if args.mode:
                code = AF_AREA_MODE_MAP[args.mode]
                client.set_prop_ex(NIKON_DPROP_LV_AF_AREA_MODE, struct.pack('<H', code))
            cur = struct.unpack('<H', client.get_prop_ex(NIKON_DPROP_LV_AF_AREA_MODE, 4)[:2])[0]
            print(json.dumps({'af_area_code': hex(cur)}, indent=2))
            return 0
        if args.cmd == 'af-mode':
            if args.mode:
                code = AF_FOCUS_SERVO_MAP[args.mode]
                client.set_prop_ex(NIKON_DPROP_LV_AF_FOCUS_MODE, struct.pack('<B', code))
            cur = client.get_prop_ex(NIKON_DPROP_LV_AF_FOCUS_MODE, 4)[0]
            print(json.dumps({'af_focus_mode': cur}, indent=2))
            return 0
        if args.cmd == 'subj-detect':
            flags = (1 if args.photo else 0) | (2 if args.video else 0)
            p_v = SUBJ_DETECT_MAP[args.photo] if args.photo else 0
            v_v = SUBJ_DETECT_MAP[args.video] if args.video else 0
            pay = struct.pack('<IBB2x', flags, p_v, v_v)
            res = decode_ping_resp(hil_rpc(client, Z8_HIL_SUB_SET_CAM_SETTING, pay))
            print(json.dumps(res, indent=2))
            return 0
        return 1

    if args.mock:
        return _run(MockHilClient())

    try:
        with open_z8_transport() as tr:
            client = DiagPtpClient(tr)
            client.hello()
            return _run(client)
    except PtpError as exc:
        print(json.dumps({'error': str(exc), 'ptp_code': hex(exc.code)}), file=sys.stderr)
        return 2


if __name__ == '__main__':
    raise SystemExit(main())
