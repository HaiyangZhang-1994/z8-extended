# SPDX-License-Identifier: GPL-3.0-only
"""Windows WPD transport tests against a fake IPortableDevice that only accepts the Windows SDK PIDs."""
from __future__ import annotations

import ctypes
import sys
import types
import unittest
from pathlib import Path
from unittest import mock

HOST_DIR = Path(__file__).resolve().parents[1] / 'modules/usb-diag/host'
if str(HOST_DIR) not in sys.path:
    sys.path.insert(0, str(HOST_DIR))

import z8_ptp_link as link  # noqa: E402

MTP = link.WindowsWpdPtpTransport._WPD_MTP_GUID
COMMON = link.WindowsWpdPtpTransport._WPD_COMMON_GUID


class _Values(dict):
    """IPortableDeviceValues stand-in keyed by (fmtid, pid)."""

    def _set(self, key, value) -> None:
        self[key] = value

    SetGuidValue = SetUnsignedIntegerValue = SetUnsignedLargeIntegerValue = _set
    SetStringValue = SetIPortableDevicePropVariantCollectionValue = _set

    def SetBufferValue(self, key, buf, size) -> None:
        self[key] = bytes(buf)[:size]

    def GetErrorValue(self, key) -> int:
        return self.get(key, 0)

    def GetStringValue(self, key):
        return self[key]

    GetUnsignedIntegerValue = GetStringValue

    def GetBufferValue(self, key):
        self.keep = ctypes.create_string_buffer(self[key], len(self[key]))
        return self.keep, len(self[key])


class _Device:
    """Implements the WpdMtpExtensions.h command flow (12..17)."""

    def __init__(self, data: bytes = b'', response: int = link.PTP_RC_OK, hresult: int = 0) -> None:
        self.data, self.response, self.hresult = data, response, hresult
        self.commands: list[int] = []
        self.received = b''
        self.total = 0

    def SendCommand(self, _flags, vals):
        assert vals[(COMMON, 1001)] == MTP
        cmd = vals[(COMMON, 1002)]
        self.commands.append(cmd)
        res = _Values({(COMMON, 1003): self.hresult})
        if cmd in (12, 13, 14):
            self.opcode, self.params = vals[(MTP, 1001)], vals[(MTP, 1002)]
        if cmd in (13, 14):
            res[(MTP, 1006)] = 'ctx'
        if cmd == 13:
            self.pos = 0
            res[(MTP, 1007)] = len(self.data)
        elif cmd == 14:
            self.total = vals[(MTP, 1007)]
        elif cmd in (15, 16, 17):
            assert vals[(MTP, 1006)] == 'ctx'
        if cmd == 15:
            size = vals[(MTP, 1008)]
            res[(MTP, 1012)] = self.data[self.pos:self.pos + size]
            self.pos += size
        elif cmd == 16:
            assert vals[(MTP, 1010)] == len(vals[(MTP, 1012)])
            self.received += vals[(MTP, 1012)]
        if cmd in (12, 17):
            res[(MTP, 1003)] = self.response
        return res


class _Transport(link.WindowsWpdPtpTransport):
    def __init__(self, device: _Device) -> None:
        self._device = device
        self._com = types.SimpleNamespace(GUID=lambda text: text)

    def _pkey(self, pid, fmtid=MTP):
        return (fmtid, pid)

    def _prop_list(self):
        return _Values()

    def _u32_list(self, vals):
        return tuple(vals)


class WpdTransportTests(unittest.TestCase):
    def setUp(self) -> None:
        ole32 = types.SimpleNamespace(CoTaskMemFree=lambda _ptr: None)
        patcher = mock.patch.object(ctypes, 'windll', types.SimpleNamespace(ole32=ole32), create=True)
        patcher.start()
        self.addCleanup(patcher.stop)

    def test_read_reassembles_chunks(self) -> None:
        data = bytes(range(256)) * 1500
        dev = _Device(data)
        self.assertEqual(_Transport(dev)._wpd_read(0x95E5, (1, 2), len(data)), data)
        self.assertEqual(dev.commands, [13, 15, 15, 17])
        self.assertEqual((dev.opcode, dev.params), (0x95E5, (1, 2)))

    def test_write_sends_total_and_chunks(self) -> None:
        data = b'z8' * 200000
        dev = _Device()
        _Transport(dev)._wpd_write(0x95E4, data, (3,))
        self.assertEqual((dev.received, dev.total), (data, len(data)))
        self.assertEqual(dev.commands, [14, 16, 16, 17])

    def test_command_without_data_phase(self) -> None:
        dev = _Device()
        _Transport(dev)._wpd_command(0x9201, ())
        self.assertEqual(dev.commands, [12])

    def test_ptp_response_code_is_raised(self) -> None:
        for call in (
            lambda t: t._wpd_read(0x95E2, (), 64),
            lambda t: t._wpd_write(0x95E1, b'x', ()),
            lambda t: t._wpd_command(0x9201, ()),
        ):
            with self.assertRaises(link.PtpError) as ctx:
                call(_Transport(_Device(response=link.PTP_RC_DEVICE_BUSY)))
            self.assertEqual(ctx.exception.code, link.PTP_RC_DEVICE_BUSY)

    def test_oversized_read_still_ends_the_transfer(self) -> None:
        dev = _Device(b'x' * 65)
        with self.assertRaises(RuntimeError):
            _Transport(dev)._wpd_read(0x95E2, (), 64)
        self.assertEqual(dev.commands, [13, 17])

    def test_driver_hresult_is_raised(self) -> None:
        with self.assertRaisesRegex(OSError, '0x800701B1'):
            _Transport(_Device(hresult=0x800701B1 - (1 << 32)))._wpd_command(0x9201, ())


if __name__ == '__main__':
    unittest.main()
