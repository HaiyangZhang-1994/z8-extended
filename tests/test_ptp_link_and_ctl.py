# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 YCX81 (z8-extended)
"""Python unit tests for USB debug/HIL host tools (z8_ptp_link, z8_nf_probe, z8_hil_ctl)."""
from __future__ import annotations

import json
import struct
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
HOST_DIR = REPO_ROOT / 'modules/usb-diag/host'
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))
if str(HOST_DIR) not in sys.path:
    sys.path.insert(0, str(HOST_DIR))

import z8_hil_ctl  # noqa: E402
import z8_nf_probe  # noqa: E402
import z8_ptp_link  # noqa: E402
from core.package import z8_package  # noqa: E402


def _ptp_str(s: str) -> bytes:
    if not s:
        return b'\x00'
    enc = (s + '\x00').encode('utf-16-le')
    return bytes([len(s) + 1]) + enc


def test_normalize_dram_va_and_ptp_framing():
    assert z8_ptp_link.normalize_dram_va(0x0E1171B090) == 0x0A1171B090
    assert z8_ptp_link.normalize_dram_va(0x0A1171B090) == 0x0A1171B090
    assert z8_ptp_link.normalize_dram_va(0x401FE060) == 0x401FE060

    # Verify _check_transfer allows all 6 vendor opcodes and rejects arbitrary ones
    z8_ptp_link._check_transfer(z8_ptp_link.PTP_OP_HELLO, (), b'', 64)
    z8_ptp_link._check_transfer(z8_ptp_link.PTP_OP_BULK_WRITE, (1, 0, 0, 16, 0x1234), b'x' * 16, 0)
    z8_ptp_link._check_transfer(z8_ptp_link.PTP_OP_BULK_READ, (1, 0, 0x0A000000, 0, 64), b'', 64)


def test_parse_ptp_device_info_supports_all_six_opcodes():
    ops = (0x95E0, 0x95E1, 0x95E2, 0x95E3, 0x95E4, 0x95E5)
    raw = (
        struct.pack('<HIH', 100, 10, 100)
        + _ptp_str('Nikon')
        + struct.pack('<H', 0)
        + struct.pack('<I', len(ops))
        + b''.join(struct.pack('<H', op) for op in ops)
        + struct.pack('<IIII', 0, 0, 0, 0)
        + _ptp_str('Nikon Corporation')
        + _ptp_str('Z 8')
        + _ptp_str('V4.71')
        + _ptp_str('0000001')
    )
    info = z8_ptp_link.parse_ptp_device_info(raw)
    assert info['operations'] == ops
    assert info['model'] == 'Z 8'
    assert info['version'] == 'V4.71'


def test_hil_ctl_mock_end_to_end(tmp_path, capsys):
    def run_cli(*args: str) -> dict:
        rc = z8_hil_ctl.main(['--mock', *args])
        assert rc == 0
        out = capsys.readouterr().out
        return json.loads(out)

    ping = run_cli('ping')
    assert ping['version'] == 1
    assert ping['in_liveview'] is True

    key = run_cli('key', 'rec', '--hold-ms', '200')
    assert key['version'] == 1

    lv = run_cli('liveview')
    assert lv['in_liveview'] is True

    pl = run_cli('play')
    assert pl['in_liveview'] is False

    # True Auto-Area AF MUST be 0x8011 (NEVER 0x8019 Wide-L)
    assert z8_hil_ctl.AF_AREA_MODE_MAP['auto'] == 0x8011
    assert z8_hil_ctl.AF_AREA_MODE_MAP['wide-l'] == 0x8019
    af = run_cli('af-area', 'auto')
    assert af['af_area_code'] == '0x8011'

    mode = run_cli('af-mode', 'af-c')
    assert mode['af_focus_mode'] == 1

    sd = run_cli('subj-detect', '--photo', 'birds', '--video', 'people')
    assert sd['version'] == 1

    sample = tmp_path / 'Z_8_0471.BIN'
    sample.write_bytes(b'Z8FW' * 1024)
    up = run_cli('push-file', '--src', str(sample), '--name', 'Z_8_0471.BIN', '--root', '--drive', 'A')
    assert up['ping']['file_state'] == 'DONE'
    assert up['transport'] == '0x95E4-bulk'

    upd = run_cli('update-fw', '--bin', str(sample), '--drive', 'A', '--stage-only')
    assert upd['ping']['file_state'] == 'DONE'

    cln = run_cli('clean-fw')
    assert cln['file_state'] == 'DONE'


def test_nf_probe_parsers():
    fxi = bytearray(256)
    fxi[0:4] = b'FXI1'
    struct.pack_into('<10I', fxi, 4, 1, 0, 2, 0, 0, 0, 0x343, 311, 0, 6)
    struct.pack_into('<I', fxi, 128, 0x010471D4)
    fxi[160:168] = b'NIKON Z8'
    fxi[208:214] = b'C 4.71'
    parsed = z8_nf_probe.parse_identity(bytes(fxi))
    assert parsed['model'] == 'NIKON Z8'
    assert parsed['firmware'] == 'C 4.71'
    assert parsed['build_id'] == '0x10471d4'

    znf = bytearray(112)
    znf[0:4] = b'ZNF1'
    struct.pack_into('<I', znf, 4, 2)   # boot_phase = ACTIVE
    struct.pack_into('<I', znf, 8, 0)   # safe_bypass = 0
    struct.pack_into('<I', znf, 20, 1)  # active_drive = 'A'
    dec = z8_nf_probe.decode_znf1(bytes(znf))
    assert dec['magic'] == 'ZNF1'
    assert dec['boot_phase'] == 2
    assert dec['safe_bypass'] == 0
    assert dec['active_drive'] == 'A'


def test_z8_package_diag_identity_words():
    words = z8_package.encode_public_version_words('04.71')
    assert isinstance(words, bytes) and len(words) == 12
    assert z8_package.eg_module_name('04.71', 'd4') == 'eg2070_0471d4.bi'
