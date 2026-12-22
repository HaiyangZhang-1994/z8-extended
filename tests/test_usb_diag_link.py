# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 YCX81 (z8-extended)
"""Unit tests for the clean-room read-only USB/PTP host link (modules/usb-diag/host/z8_ptp_link.py)."""
from __future__ import annotations

import struct
import sys
import unittest
import zlib
from pathlib import Path

HOST_DIR = Path(__file__).resolve().parents[1] / 'modules/usb-diag/host'
if str(HOST_DIR) not in sys.path:
    sys.path.insert(0, str(HOST_DIR))

import z8_ptp_link as link  # noqa: E402


def _make_ptp_str(text: str) -> bytes:
    if not text:
        return b'\x00'
    enc = (text + '\x00').encode('utf-16-le')
    return bytes([len(text) + 1]) + enc


class _MockTransport:
    def __init__(self) -> None:
        self.session = 0x0000000100000007
        self.last_frame = b''
        self.busy_once = True

    def read_op(self, opcode: int, params=(), max_bytes: int = link.FXP2_MAX_FRAME) -> bytes:
        link._check_transfer(opcode, tuple(params), b'', max_bytes)
        if opcode == link.PTP_OP_HELLO:
            model = b'Nikon Z8'.ljust(24, b'\x00')
            return b'FXP2' + struct.pack('<IQIIIIII', 2, self.session, 1024, 0x143, 311, 1, 0, 4) + model
        if opcode == link.PTP_OP_FETCH:
            if self.busy_once:
                self.busy_once = False
                raise link.PtpError(link.PTP_RC_DEVICE_BUSY)
            _, _, op, sess, req_id, plen, _, _ = link.FXP2_HDR_STRUCT.unpack_from(self.last_frame, 0)
            req_pl = self.last_frame[32:32 + plen]
            if op == link.OP_ECHO:
                status = link.FXP2_RESP_BIT | 0
                out_pl = req_pl
            elif op == link.OP_RTOS_MONITOR:
                subop = struct.unpack_from('<I', req_pl, 0)[0]
                if subop == 0:
                    status = link.FXP2_RESP_BIT | 0
                    out_pl = b'FXT1' + struct.pack('<III', 1, 1, 0) + struct.pack('<10Q', *range(10))
                elif subop == 2:
                    _, addr, cnt = struct.unpack_from('<IQI', req_pl, 0)
                    status = link.FXP2_RESP_BIT | 0
                    out_pl = bytes([(addr + i) & 0xFF for i in range(cnt)])
                else:
                    status = link.FXP2_RESP_BIT | 5
                    out_pl = b''
            else:
                status = link.FXP2_RESP_BIT | 5
                out_pl = b''
            hdr = link.FXP2_HDR_STRUCT.pack(b'FXP2', 2, op, sess, req_id, len(out_pl), status, 0)
            raw = hdr + out_pl
            crc = zlib.crc32(raw[:28] + b'\x00\x00\x00\x00' + raw[32:]) & 0xFFFFFFFF
            return raw[:28] + struct.pack('<I', crc) + raw[32:]
        raise AssertionError(f'Unexpected opcode 0x{opcode:04X}')

    def write_op(self, opcode: int, payload: bytes, params=()) -> None:
        link._check_transfer(opcode, tuple(params), payload, 0)
        self.last_frame = payload


class UsbDiagLinkTests(unittest.TestCase):
    def test_fxp2_encode_decode_and_crc_check(self) -> None:
        req = link.encode_fxp2_request(0x123456789ABCDEF0, 42, link.OP_ECHO, b'ping')
        self.assertEqual(len(req), 36)
        self.assertEqual(req[:4], b'FXP2')
        # Simulate response frame
        resp = bytearray(req)
        struct.pack_into('<I', resp, 24, link.FXP2_RESP_BIT)
        crc = link._fxp2_crc(bytes(resp))
        struct.pack_into('<I', resp, 28, crc)
        self.assertEqual(link.decode_fxp2_response(bytes(resp), 0x123456789ABCDEF0, 42, link.OP_ECHO), b'ping')
        resp[-1] ^= 0xFF
        with self.assertRaises(ValueError):
            link.decode_fxp2_response(bytes(resp), 0x123456789ABCDEF0, 42, link.OP_ECHO)

    def test_disallowed_ptp_opcode_rejected(self) -> None:
        with self.assertRaises(ValueError):
            link._check_transfer(0x95E6, (), b'x' * 32, 0)
        with self.assertRaises(ValueError):
            link._check_transfer(0x9999, (), b'', 64)

    def test_device_info_parser(self) -> None:
        raw = bytearray(b'\x00' * 8)
        raw += _make_ptp_str('')
        raw += b'\x00\x00'
        raw += struct.pack('<IHH', 2, 0x1001, 0x95E0)
        for _ in range(4):
            raw += struct.pack('<I', 0)
        raw += _make_ptp_str('Nikon Corporation')
        raw += _make_ptp_str('Z 8')
        raw += _make_ptp_str('V4.71')
        raw += _make_ptp_str('0000001')
        info = link.parse_ptp_device_info(bytes(raw))
        self.assertEqual(info['model'], 'Z 8')
        self.assertEqual(info['version'], 'V4.71')
        self.assertIn(0x95E0, info['operations'])
        link._verify_z8_device(info['model'], info['version'])

    def test_client_hello_echo_read_and_write_rejection(self) -> None:
        tr = _MockTransport()
        cli = link.DiagPtpClient(tr)
        hello = cli.hello()
        self.assertEqual(hello['model'], 'Nikon Z8')
        self.assertEqual(cli.query(link.OP_ECHO, b'hello'), b'hello')

        mon = link.RtosReadMonitor(cli)
        regs = mon.registers()
        self.assertEqual(regs['CurrentEL'], '0x0')
        self.assertEqual(regs['CNTFRQ_EL0'], '0x9')
        self.assertEqual(mon.read(0xA00000000, 4), b'\x00\x01\x02\x03')

        with self.assertRaises(link.BackendError) as ctx:
            mon.write(0xA1171B090, b'\x00\x00\x00\x00')
        self.assertEqual(ctx.exception.code, 5)


if __name__ == '__main__':
    unittest.main()
