#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 YCX81 (z8-usb-debug)
"""Read-only USB DRAM/ROM memory probe & telemetry inspector for Nikon Z8 (C 3.11+).

Works over:
  - Windows native WPD MTP Extensions (comtypes; zero driver replacement)
  - macOS / Linux PyUSB + libusb

Commands:
  info                             Handshake, identity, EL1 sysregs & ZNF1/HIL1 headers
  peek <addr> <len> [--hex|--u32]  Bounded read-only DRAM/ROM peek (auto 0x0E -> 0x0A)
  bulk-read <addr> <len> --out F   High-speed USB 3.2 0x95E5 bulk dump to file
  selftest-ro                      Verify raw write / AT / shell / MMIO are rejected
"""
from __future__ import annotations

import argparse
import json
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

from z8_ptp_link import (  # noqa: E402
    BackendError,
    DiagPtpClient,
    OP_IDENTITY,
    OP_STATUS,
    PTP_OP_BULK_READ,
    RtosReadMonitor,
    normalize_dram_va,
    open_z8_transport,
)

Z8_NF_CTRL_VA = 0x0A1171B090
Z8_HIL_CTRL_VA = 0x0A11724400
Z8_BUILD_ID_VA = 0x401FE060


def parse_identity(raw: bytes) -> dict:
    if len(raw) < 256 or raw[:4] != b'FXI1':
        raise ValueError(f'Unexpected FXI1 identity payload ({len(raw)} B)')
    vals = struct.unpack_from('<10I', raw, 4)
    build_id = struct.unpack_from('<I', raw, 128)[0]
    model = raw[160:208].split(b'\x00', 1)[0].decode('utf-8', errors='replace')
    fw = raw[208:240].split(b'\x00', 1)[0].decode('utf-8', errors='replace')
    return {
        'schema': vals[0],
        'protocol': vals[2],
        'capabilities': hex(vals[6]),
        'rom_base': vals[7],
        'flags': hex(vals[9]),
        'build_id': hex(build_id),
        'model': model,
        'firmware': fw,
    }


def decode_znf1(raw: bytes) -> dict:
    if len(raw) < 112:
        return {'error': 'short'}
    words = struct.unpack_from('<20I', raw, 0)
    return {
        'magic': raw[0:4].decode('ascii', errors='replace'),
        'boot_phase': words[1],
        'safe_bypass': words[2],
        'bypass_reason': words[3],
        'enabled_mask': hex(words[4]),
        'active_drive': {0: 'none', 1: 'A', 2: 'B'}.get(words[5], str(words[5])),
        'card_change_seen': words[18],
        'worker_state': words[19],
    }


def cmd_info(client: DiagPtpClient, mon: RtosReadMonitor) -> dict:
    hello = client.hello()
    ident = parse_identity(client.query(OP_IDENTITY))
    st_raw = client.query(OP_STATUS)
    st_w = struct.unpack_from('<8I', st_raw, 0)
    regs = mon.registers()
    znf1 = decode_znf1(mon.read(Z8_NF_CTRL_VA, 112))
    rom_bid = struct.unpack('<I', mon.read(Z8_BUILD_ID_VA, 4))[0]
    return {
        'transport': getattr(client.transport, 'identity', {}),
        'hello': hello,
        'identity': ident,
        'status': {
            'rom_base': st_w[0],
            'active': st_w[1],
            'capabilities': hex(st_w[2]),
            'build_id': hex(st_w[3]),
            'executions': st_w[5],
            'rejected': st_w[6],
        },
        'rom_build_id': hex(rom_bid),
        'sysregs': regs,
        'znf1': znf1,
        'bulk_read_supported': client.supports_opcode(PTP_OP_BULK_READ),
    }


def cmd_selftest_ro(client: DiagPtpClient, mon: RtosReadMonitor) -> dict:
    client.hello()
    checks = {}

    # 1. Raw RAM write (subop 3) must be rejected
    try:
        mon.write(0x0A11724400, b'\x00\x00\x00\x00')
        checks['reject_ram_write'] = {'ok': False, 'detail': 'UNEXPECTEDLY ACCEPTED'}
    except BackendError as exc:
        checks['reject_ram_write'] = {'ok': exc.code == 5, 'code': exc.code}

    # 2. AT translate (subop 1) must be rejected
    try:
        mon.translate(0x0A11724400, False)
        checks['reject_at_translate'] = {'ok': False, 'detail': 'UNEXPECTEDLY ACCEPTED'}
    except BackendError as exc:
        checks['reject_at_translate'] = {'ok': exc.code == 5, 'code': exc.code}

    # 3. Shell / job status (subop 4) must be rejected
    try:
        mon.job_status()
        checks['reject_shell'] = {'ok': False, 'detail': 'UNEXPECTEDLY ACCEPTED'}
    except BackendError as exc:
        checks['reject_shell'] = {'ok': exc.code == 5, 'code': exc.code}

    # 4. Out-of-bounds MMIO read must be rejected
    try:
        mon.read(0x20000000, 4)
        checks['reject_mmio_read'] = {'ok': False, 'detail': 'UNEXPECTEDLY ACCEPTED'}
    except BackendError as exc:
        checks['reject_mmio_read'] = {'ok': exc.code == 1, 'code': exc.code}

    # 5. Valid ROM build_id read must succeed
    bid = struct.unpack('<I', mon.read(Z8_BUILD_ID_VA, 4))[0]
    checks['valid_rom_read'] = {'ok': True, 'build_id': hex(bid)}

    all_ok = all(c['ok'] for c in checks.values())
    return {'passed': all_ok, 'checks': checks}


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description='Nikon Z8 read-only USB DRAM/ROM probe')
    sub = ap.add_subparsers(dest='cmd', required=True)

    sub.add_parser('info', help='Handshake, identity, EL1 sysregs & ZNF1 state')
    sub.add_parser('selftest-ro', help='Verify write/AT/shell/MMIO boundaries are enforced')

    p_peek = sub.add_parser('peek', help='Read-only DRAM/ROM memory peek (auto 0x0E -> 0x0A)')
    p_peek.add_argument('addr', type=lambda s: int(s, 0), help='Virtual address (hex or dec)')
    p_peek.add_argument('length', type=lambda s: int(s, 0), help='Byte count')
    p_peek.add_argument('--u32', action='store_true', help='Decode output as little-endian u32 words')
    p_peek.add_argument('--u64', action='store_true', help='Decode output as little-endian u64 words')
    p_peek.add_argument('--out', type=Path, help='Write raw bytes to file')

    p_bulk = sub.add_parser('bulk-read', help='High-speed USB 3.2 0x95E5 bulk read to file')
    p_bulk.add_argument('addr', type=lambda s: int(s, 0), help='Virtual address (hex or dec)')
    p_bulk.add_argument('length', type=lambda s: int(s, 0), help='Byte count')
    p_bulk.add_argument('--out', type=Path, required=True, help='Output file path')

    args = ap.parse_args(argv)
    with open_z8_transport() as tr:
        client = DiagPtpClient(tr)
        mon = RtosReadMonitor(client)
        if args.cmd == 'info':
            print(json.dumps(cmd_info(client, mon), indent=2))
            return 0
        if args.cmd == 'selftest-ro':
            res = cmd_selftest_ro(client, mon)
            print(json.dumps(res, indent=2))
            return 0 if res['passed'] else 1
        if args.cmd == 'peek':
            norm = normalize_dram_va(args.addr)
            data = mon.read(norm, args.length)
            if args.out:
                args.out.write_bytes(data)
                print(json.dumps({'address': hex(norm), 'bytes': len(data), 'out': str(args.out)}))
            elif args.u32:
                words = [hex(struct.unpack_from('<I', data, i)[0]) for i in range(0, len(data) - 3, 4)]
                print(json.dumps({'address': hex(norm), 'u32': words}, indent=2))
            elif args.u64:
                words = [hex(struct.unpack_from('<Q', data, i)[0]) for i in range(0, len(data) - 7, 8)]
                print(json.dumps({'address': hex(norm), 'u64': words}, indent=2))
            else:
                print(json.dumps({'address': hex(norm), 'bytes': len(data), 'hex': data.hex()}, indent=2))
            return 0
        if args.cmd == 'bulk-read':
            norm = normalize_dram_va(args.addr)
            data = client.bulk_read(norm, args.length)
            args.out.write_bytes(data)
            print(json.dumps({'address': hex(norm), 'bytes': len(data), 'out': str(args.out)}, indent=2))
            return 0
    return 1


if __name__ == '__main__':
    raise SystemExit(main())
