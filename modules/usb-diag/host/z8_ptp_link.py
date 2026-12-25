# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 YCX81 (z8-usb-debug)
"""Clean-room cross-platform USB/PTP transport & FXP2 client for Nikon Z8 (C 3.11+).

Supports:
  - macOS / Linux via PyUSB + libusb (USB Still Imaging Class 6/1/1, Nikon VID 0x04B0)
  - Windows via native WPD MTP Extensions (comtypes; zero driver replacement)

Vendor opcodes supported:
  - 0x95E0 HELLO      : session & capability handshake
  - 0x95E1 SUBMIT     : framed CRC32 RPC submission (<= 1024 B payload)
  - 0x95E2 FETCH      : framed RPC response fetch
  - 0x95E3 CONTROL    : out-of-band job control (status/cancel/release)
  - 0x95E4 BULK_WRITE : 1 MiB USB 3.2 DMA bulk card-staging write (~55 MB/s)
  - 0x95E5 BULK_READ  : 1 MiB USB 3.2 read-only DRAM/ROM bulk read
  - Standard Nikon 32-bit MTP DeviceProp opcodes (0x943A/0x943B/0x943C) & AF Drive (0x90C1)
"""
from __future__ import annotations

import ctypes
import os
import re
import secrets
import struct
import sys
import time
import zlib
from pathlib import Path
from typing import Iterable

NIKON_USB_VID = 0x04B0

PTP_OP_GET_DEVICE_INFO = 0x1001
PTP_OP_OPEN_SESSION    = 0x1002
PTP_OP_CLOSE_SESSION   = 0x1003

# Standard Nikon vendor MTP opcodes
NIKON_OP_AF_DRIVE         = 0x90C1
NIKON_OP_START_LIVEVIEW   = 0x9201
NIKON_OP_END_LIVEVIEW     = 0x9202
NIKON_OP_GET_PROP_DESC_EX = 0x943A
NIKON_OP_GET_PROP_VAL_EX  = 0x943B
NIKON_OP_SET_PROP_VAL_EX  = 0x943C

# z8-usb-debug vendor PTP opcodes
PTP_OP_HELLO      = 0x95E0
PTP_OP_SUBMIT     = 0x95E1
PTP_OP_FETCH      = 0x95E2
PTP_OP_CONTROL    = 0x95E3
PTP_OP_BULK_WRITE = 0x95E4
PTP_OP_BULK_READ  = 0x95E5

PTP_RC_OK              = 0x2001
PTP_RC_DEVICE_BUSY     = 0x2019
PTP_RC_SESSION_ALREADY = 0x201E

PTP_TYPE_COMMAND  = 1
PTP_TYPE_DATA     = 2
PTP_TYPE_RESPONSE = 3

FXP2_MAGIC       = b'FXP2'
FXP2_VERSION     = 2
FXP2_HDR_STRUCT  = struct.Struct('<4sHHQIIII')
FXP2_HDR_BYTES   = 32
FXP2_MAX_PAYLOAD = 1024
FXP2_MAX_FRAME   = FXP2_HDR_BYTES + FXP2_MAX_PAYLOAD
FXP2_RESP_BIT    = 0x80000000
PTP_BULK_MAX     = 1048576  # 1 MiB single USB 3.2 DMA burst

PTP_CONTAINER_HDR = struct.Struct('<IHHI')

OP_STATUS       = 1
OP_ECHO         = 2
OP_RTOS_MONITOR = 7
OP_IDENTITY     = 9
OP_HIL_CTRL     = 10

CTL_STATUS  = 0
CTL_CANCEL  = 1
CTL_RELEASE = 2


class PtpError(RuntimeError):
    """Non-OK PTP response code returned by the camera."""

    def __init__(self, code: int) -> None:
        self.code = int(code)
        super().__init__(f'PTP response 0x{self.code:04X}')


class BackendError(RuntimeError):
    """Non-zero FXP2 backend status returned by z8_nf_ptp / z8_hil_ctrl."""

    def __init__(self, code: int) -> None:
        self.code = int(code)
        super().__init__(f'FXP2 backend error {self.code}')


def normalize_dram_va(address: int) -> int:
    """Normalize 40-bit cached DRAM pointers (0x0E...) to uncached (0x0A...)."""
    addr = int(address)
    if (addr >> 32) == 0x0E:
        return addr - 0x400000000
    return addr


def _check_transfer(opcode: int, params: tuple[int, ...], payload: bytes, max_read: int) -> None:
    allowed = (
        PTP_OP_HELLO, PTP_OP_SUBMIT, PTP_OP_FETCH, PTP_OP_CONTROL,
        PTP_OP_BULK_WRITE, PTP_OP_BULK_READ,
        NIKON_OP_AF_DRIVE, NIKON_OP_START_LIVEVIEW, NIKON_OP_END_LIVEVIEW,
        NIKON_OP_GET_PROP_DESC_EX, NIKON_OP_GET_PROP_VAL_EX, NIKON_OP_SET_PROP_VAL_EX,
    )
    if opcode not in allowed:
        raise ValueError(f'Disallowed PTP opcode: 0x{opcode:04X}')
    if len(params) > 5 or any(not isinstance(p, int) or p < 0 or p > 0xFFFFFFFF for p in params):
        raise ValueError('Invalid PTP parameter list')
    if opcode == PTP_OP_SUBMIT:
        if params or not (FXP2_HDR_BYTES <= len(payload) <= FXP2_MAX_FRAME) or max_read != 0:
            raise ValueError('Invalid FXP2 SUBMIT frame')
    elif opcode == PTP_OP_BULK_WRITE:
        if len(params) != 5 or not (1 <= len(payload) <= PTP_BULK_MAX) or max_read != 0:
            raise ValueError('Invalid 0x95E4 BULK_WRITE request')
    elif opcode == PTP_OP_BULK_READ:
        if len(params) != 5 or payload or not (1 <= max_read <= PTP_BULK_MAX):
            raise ValueError('Invalid 0x95E5 BULK_READ request')
    elif opcode in (PTP_OP_HELLO, PTP_OP_FETCH, PTP_OP_CONTROL):
        if payload or not (1 <= max_read <= FXP2_MAX_FRAME):
            raise ValueError('Invalid FXP2 read bounds')
        expected_params = {PTP_OP_HELLO: 0, PTP_OP_FETCH: 5, PTP_OP_CONTROL: 4}[opcode]
        if len(params) != expected_params:
            raise ValueError(f'Unexpected param count for 0x{opcode:04X}: {len(params)}')


def _fxp2_crc(frame: bytes) -> int:
    zeroed = frame[:28] + b'\x00\x00\x00\x00' + frame[32:]
    return zlib.crc32(zeroed) & 0xFFFFFFFF


def encode_fxp2_request(session: int, req_id: int, op: int, payload: bytes = b'') -> bytes:
    if not (0 < session < (1 << 64)) or not (0 < req_id < (1 << 32)):
        raise ValueError('Invalid FXP2 session or request_id')
    if not (0 <= op <= 0xFFFF) or len(payload) > FXP2_MAX_PAYLOAD:
        raise ValueError('Invalid FXP2 operation or payload length')
    hdr = FXP2_HDR_STRUCT.pack(FXP2_MAGIC, FXP2_VERSION, op, session, req_id, len(payload), 0, 0)
    raw = hdr + payload
    crc = _fxp2_crc(raw)
    return raw[:28] + struct.pack('<I', crc) + raw[32:]


def decode_fxp2_response(raw: bytes, expected_session: int, expected_req_id: int, expected_op: int) -> bytes:
    if len(raw) < FXP2_HDR_BYTES or len(raw) > FXP2_MAX_FRAME:
        raise ValueError(f'Malformed FXP2 response length: {len(raw)}')
    magic, ver, op, sess, req_id, plen, status, crc = FXP2_HDR_STRUCT.unpack_from(raw, 0)
    if magic != FXP2_MAGIC or ver != FXP2_VERSION:
        raise ValueError('Invalid FXP2 response magic/version')
    if _fxp2_crc(raw) != crc:
        raise ValueError('FXP2 response CRC32 mismatch')
    if sess != expected_session or req_id != expected_req_id or op != expected_op:
        raise ValueError('FXP2 response session/id/op mismatch')
    if len(raw) != FXP2_HDR_BYTES + plen:
        raise ValueError('FXP2 payload length mismatch')
    if (status & FXP2_RESP_BIT) == 0:
        raise ValueError('Missing FXP2 response marker bit')
    code = status & 0x7FFFFFFF
    if code != 0:
        raise BackendError(code)
    return raw[FXP2_HDR_BYTES:]


def parse_ptp_device_info(raw: bytes) -> dict:
    pos = 0

    def take(n: int) -> bytes:
        nonlocal pos
        if n < 0 or pos + n > len(raw):
            raise ValueError('Truncated PTP DeviceInfo')
        chunk = raw[pos:pos + n]
        pos += n
        return chunk

    def take_ptp_str() -> str:
        nchars = take(1)[0]
        if nchars == 0:
            return ''
        buf = take(nchars * 2)
        if not buf.endswith(b'\x00\x00'):
            raise ValueError('Unterminated PTP string')
        return buf[:-2].decode('utf-16-le')

    take(8)
    take_ptp_str()
    take(2)
    arrays = []
    for _ in range(5):
        cnt = struct.unpack('<I', take(4))[0]
        if cnt > 4096:
            raise ValueError('Oversized PTP DeviceInfo array')
        arrays.append(struct.unpack('<' + 'H' * cnt, take(cnt * 2)))
    manufacturer = take_ptp_str()
    model = take_ptp_str()
    version = take_ptp_str()
    serial = take_ptp_str()
    return {
        'manufacturer': manufacturer,
        'model': model,
        'version': version,
        'serial': serial,
        'operations': arrays[0],
    }


def _verify_z8_device(model: str, version: str) -> None:
    if model not in ('Z 8', 'Z8'):
        raise ValueError(f'Connected camera is not a Nikon Z8: model={model!r} version={version!r}')
    if not re.match(r'^V?[34]\.\d{2}$', version):
        raise ValueError(f'Unexpected Nikon Z8 firmware version string: {version!r}')


class PyUsbPtpTransport:
    """Direct USB Still-Imaging Class PTP transport using PyUSB + libusb."""

    def __init__(self, timeout_ms: int = 8000) -> None:
        self._timeout_ms = timeout_ms
        self._dev = None
        self._intf_num = None
        self._ep_in = None
        self._ep_out = None
        self._tx_id = 0
        self._session_open = False
        self.device_info: dict = {}
        self.identity: dict = {}

    def __enter__(self) -> 'PyUsbPtpTransport':
        import usb.core
        import usb.util

        dev = None
        for cand in usb.core.find(find_all=True, idVendor=NIKON_USB_VID) or ():
            cfg = cand.get_active_configuration()
            for intf in cfg:
                if (intf.bInterfaceClass, intf.bInterfaceSubClass, intf.bInterfaceProtocol) == (6, 1, 1):
                    dev = cand
                    self._intf_num = intf.bInterfaceNumber
                    for ep in intf:
                        if usb.util.endpoint_type(ep.bmAttributes) == usb.util.ENDPOINT_TYPE_BULK:
                            if usb.util.endpoint_direction(ep.bEndpointAddress) == usb.util.ENDPOINT_IN:
                                self._ep_in = ep
                            else:
                                self._ep_out = ep
                    break
            if dev is not None:
                break
        if dev is None or self._ep_in is None or self._ep_out is None:
            raise RuntimeError(
                'No Nikon Z8 USB PTP interface found (on macOS run `killall -9 PTPCamera ptpcamerad` first)'
            )

        self._dev = dev
        usb.util.claim_interface(dev, self._intf_num)
        try:
            raw_info = self._raw_transact(PTP_OP_GET_DEVICE_INFO, (), b'', read_data=True)
            self.device_info = parse_ptp_device_info(raw_info)
            _verify_z8_device(self.device_info['model'], self.device_info['version'])
            self.identity = {
                'model': self.device_info['model'],
                'version': self.device_info['version'],
                'serial': self.device_info['serial'],
                'bcdDevice': hex(getattr(dev, 'bcdDevice', 0)),
            }
            sess_id = secrets.randbelow(0xFFFFFFFE) + 1
            try:
                self._raw_transact(PTP_OP_OPEN_SESSION, (sess_id,), b'', read_data=False)
                self._session_open = True
            except PtpError as exc:
                if exc.code != PTP_RC_SESSION_ALREADY:
                    raise
        except Exception:
            self.close()
            raise
        return self

    def __exit__(self, *_exc) -> None:
        self.close()

    def close(self) -> None:
        if self._dev is None:
            return
        import usb.util
        try:
            if self._session_open:
                try:
                    self._raw_transact(PTP_OP_CLOSE_SESSION, (), b'', read_data=False)
                except Exception:
                    pass
                self._session_open = False
        finally:
            try:
                usb.util.release_interface(self._dev, self._intf_num)
            except Exception:
                pass
            try:
                usb.util.dispose_resources(self._dev)
            except Exception:
                pass
            self._dev = None

    def _next_tx(self) -> int:
        self._tx_id = (self._tx_id + 1) & 0xFFFFFFFF
        if self._tx_id == 0:
            self._tx_id = 1
        return self._tx_id

    def _read_container(self) -> tuple[int, int, int, bytes]:
        pkt_sz = max(int(self._ep_in.wMaxPacketSize), 512)
        first = bytes(self._ep_in.read(max(pkt_sz, 16384), timeout=self._timeout_ms))
        if len(first) < 12:
            raise RuntimeError('Short PTP USB container header')
        total_len, ctype, code, tx_id = PTP_CONTAINER_HDR.unpack_from(first, 0)
        if total_len < 12 or total_len > 12 + PTP_BULK_MAX:
            raise RuntimeError(f'Invalid PTP container length: {total_len}')
        buf = bytearray(first)
        while len(buf) < total_len:
            need = max(total_len - len(buf), pkt_sz)
            chunk = bytes(self._ep_in.read(min(need, 262144), timeout=self._timeout_ms))
            if not chunk:
                raise RuntimeError('Unexpected EOF during PTP bulk read')
            buf.extend(chunk)
        return ctype, code, tx_id, bytes(buf[12:total_len])

    def _raw_transact(self, opcode: int, params: tuple[int, ...], data_out: bytes, *, read_data: bool) -> bytes:
        tx_id = self._next_tx()
        param_bytes = b''.join(struct.pack('<I', p) for p in params)
        cmd_pkt = PTP_CONTAINER_HDR.pack(12 + len(param_bytes), PTP_TYPE_COMMAND, opcode, tx_id) + param_bytes
        self._ep_out.write(cmd_pkt, timeout=self._timeout_ms)

        if data_out:
            data_pkt = PTP_CONTAINER_HDR.pack(12 + len(data_out), PTP_TYPE_DATA, opcode, tx_id) + data_out
            self._ep_out.write(data_pkt, timeout=self._timeout_ms)
            pkt_sz = int(self._ep_out.wMaxPacketSize)
            if pkt_sz > 0 and (len(data_pkt) % pkt_sz) == 0:
                self._ep_out.write(b'', timeout=self._timeout_ms)

        payload = b''
        ctype, code, rx_tx, body = self._read_container()
        if ctype == PTP_TYPE_DATA:
            if rx_tx != tx_id:
                raise RuntimeError('PTP data transaction ID mismatch')
            payload = body
            ctype, code, rx_tx, _ = self._read_container()
        if ctype != PTP_TYPE_RESPONSE or rx_tx != tx_id:
            raise RuntimeError(f'Unexpected PTP container type={ctype} tx={rx_tx} expected={tx_id}')
        if code != PTP_RC_OK:
            raise PtpError(code)
        return payload if read_data else b''

    def read_op(self, opcode: int, params: Iterable[int] = (), max_bytes: int = FXP2_MAX_FRAME) -> bytes:
        pt = tuple(params)
        _check_transfer(opcode, pt, b'', max_bytes)
        data = self._raw_transact(opcode, pt, b'', read_data=True)
        if len(data) > max_bytes:
            raise RuntimeError(f'PTP reply {len(data)} B exceeded limit {max_bytes} B')
        return data

    def write_op(self, opcode: int, payload: bytes, params: Iterable[int] = ()) -> None:
        pt = tuple(params)
        _check_transfer(opcode, pt, payload, 0)
        self._raw_transact(opcode, pt, payload, read_data=False)

    def command_op(self, opcode: int, params: Iterable[int] = ()) -> None:
        pt = tuple(params)
        _check_transfer(opcode, pt, b'', 0)
        self._raw_transact(opcode, pt, b'', read_data=False)


class WindowsWpdPtpTransport:
    """Windows native WPD MTP Extensions transport (zero driver replacement)."""

    _WPD_COMMON_GUID = '{F0422A9C-5DC8-4440-B5BD-5DF28835658A}'
    _WPD_MTP_GUID    = '{4D545058-1A2E-4106-A357-771E0819FC56}'

    # PIDs from the Windows SDK: PortableDevice.h (common) and WpdMtpExtensions.h (MTP)
    _COMMON_COMMAND_CATEGORY = 1001
    _COMMON_COMMAND_ID       = 1002
    _COMMON_HRESULT          = 1003

    _CMD_EXECUTE_NO_DATA    = 12
    _CMD_EXECUTE_DATA_READ  = 13
    _CMD_EXECUTE_DATA_WRITE = 14
    _CMD_READ_DATA          = 15
    _CMD_WRITE_DATA         = 16
    _CMD_END_DATA_TRANSFER  = 17

    _MTP_OPERATION_CODE     = 1001
    _MTP_OPERATION_PARAMS   = 1002
    _MTP_RESPONSE_CODE      = 1003
    _MTP_TRANSFER_CONTEXT   = 1006
    _MTP_TOTAL_DATA_SIZE    = 1007
    _MTP_NUM_BYTES_TO_READ  = 1008
    _MTP_NUM_BYTES_TO_WRITE = 1010
    _MTP_TRANSFER_DATA      = 1012

    def __init__(self) -> None:
        import comtypes
        import comtypes.client
        import comtypes.gen

        self._com = comtypes
        self._client = comtypes.client
        gen_dir = Path(__file__).resolve().parent / '.comtypes_gen'
        gen_dir.mkdir(parents=True, exist_ok=True)
        comtypes.client.gen_dir = str(gen_dir)
        comtypes.gen.__path__ = [str(gen_dir)]
        sys_root = Path(os.environ['SystemRoot'])
        comtypes.client.GetModule(str(sys_root / 'System32/PortableDeviceApi.dll'))
        comtypes.client.GetModule(str(sys_root / 'System32/PortableDeviceTypes.dll'))
        from comtypes.gen import PortableDeviceApiLib as api, PortableDeviceTypesLib as types
        self._api = api
        self._types = types
        self._device = None
        self.device_info: dict = {}
        self.identity: dict = {}

    def _pkey(self, pid: int, fmtid: str = _WPD_MTP_GUID):
        k = self._api._tagpropertykey()
        k.fmtid = self._com.GUID(fmtid)
        k.pid = pid
        return k

    def _prop_list(self):
        return self._client.CreateObject(
            self._types.PortableDeviceValues, interface=self._api.IPortableDeviceValues
        )

    def _u32_list(self, vals: tuple[int, ...]):
        col = self._client.CreateObject(
            self._types.PortableDevicePropVariantCollection,
            interface=self._api.IPortableDevicePropVariantCollection,
        )
        for v in vals:
            pv = self._api.tag_inner_PROPVARIANT()
            # VT_UI4 at offset 0, ulVal at offset 8 (the union's generated field name is not stable)
            raw = struct.pack('<HHHHI', 19, 0, 0, 0, int(v))
            ctypes.memmove(ctypes.byref(pv), raw, len(raw))
            col.Add(pv)
        return col

    def __enter__(self) -> 'WindowsWpdPtpTransport':
        mgr = self._client.CreateObject(
            self._api.PortableDeviceManager, interface=self._api.IPortableDeviceManager
        )
        mgr.RefreshDeviceList()
        cnt = ctypes.c_ulong(0)
        # [in, out] arguments: comtypes needs pointer(), it raises TypeError on byref()
        mgr.GetDevices(ctypes.POINTER(ctypes.c_wchar_p)(), ctypes.pointer(cnt))
        if cnt.value == 0:
            raise RuntimeError('No WPD portable devices detected')
        arr = (ctypes.c_wchar_p * cnt.value)()
        mgr.GetDevices(arr, ctypes.pointer(cnt))
        nikon_pat = re.compile(r'VID_04B0&PID_[0-9A-F]{4}', re.I)
        candidates = [d for d in arr if d and nikon_pat.search(d)]
        if not candidates:
            raise RuntimeError('No Nikon WPD device found')

        for dev_id in candidates:
            dev = self._client.CreateObject(
                self._api.PortableDevice, interface=self._api.IPortableDevice
            )
            dev.Open(dev_id, self._prop_list())
            try:
                self._device = dev
                raw = self._wpd_read(PTP_OP_GET_DEVICE_INFO, (), 65536)
                info = parse_ptp_device_info(raw)
                _verify_z8_device(info['model'], info['version'])
                self.device_info = info
                self.identity = {
                    'model': info['model'],
                    'version': info['version'],
                    'serial': info['serial'],
                }
                return self
            except Exception:
                try:
                    dev.Close()
                except Exception:
                    pass
                self._device = None
        raise RuntimeError('No Nikon Z8 WPD device responded cleanly')

    def __exit__(self, *_exc) -> None:
        if self._device is not None:
            try:
                self._device.Close()
            finally:
                self._device = None

    def _wpd_values(self, command: int, context: str | None = None):
        vals = self._prop_list()
        vals.SetGuidValue(
            self._pkey(self._COMMON_COMMAND_CATEGORY, self._WPD_COMMON_GUID), self._com.GUID(self._WPD_MTP_GUID)
        )
        vals.SetUnsignedIntegerValue(self._pkey(self._COMMON_COMMAND_ID, self._WPD_COMMON_GUID), command)
        if context is not None:
            vals.SetStringValue(self._pkey(self._MTP_TRANSFER_CONTEXT), context)
        return vals

    def _wpd_execute(self, command: int, opcode: int, params: tuple[int, ...]):
        vals = self._wpd_values(command)
        vals.SetUnsignedIntegerValue(self._pkey(self._MTP_OPERATION_CODE), opcode)
        vals.SetIPortableDevicePropVariantCollectionValue(
            self._pkey(self._MTP_OPERATION_PARAMS), self._u32_list(params)
        )
        return vals

    def _wpd_send(self, vals):
        res = self._device.SendCommand(0, vals)
        hr = res.GetErrorValue(self._pkey(self._COMMON_HRESULT, self._WPD_COMMON_GUID))
        if hr != 0:
            raise OSError(f'WPD driver error 0x{hr & 0xFFFFFFFF:08X}')
        return res

    def _wpd_check_response(self, res) -> None:
        rc = res.GetUnsignedIntegerValue(self._pkey(self._MTP_RESPONSE_CODE))
        if rc != PTP_RC_OK:
            raise PtpError(rc)

    def _wpd_read(self, opcode: int, params: tuple[int, ...], max_bytes: int) -> bytes:
        res = self._wpd_send(self._wpd_execute(self._CMD_EXECUTE_DATA_READ, opcode, params))
        ctx = res.GetStringValue(self._pkey(self._MTP_TRANSFER_CONTEXT))
        out = bytearray()
        try:
            total = res.GetUnsignedIntegerValue(self._pkey(self._MTP_TOTAL_DATA_SIZE))
            if total > max_bytes:
                raise RuntimeError(f'WPD read {total} B exceeds limit {max_bytes} B')
            while len(out) < total:
                want = min(total - len(out), 262144)
                step = self._wpd_values(self._CMD_READ_DATA, ctx)
                step.SetBufferValue(self._pkey(self._MTP_TRANSFER_DATA), (ctypes.c_ubyte * want)(), want)
                step.SetUnsignedIntegerValue(self._pkey(self._MTP_NUM_BYTES_TO_READ), want)
                buf_ptr, got = self._wpd_send(step).GetBufferValue(self._pkey(self._MTP_TRANSFER_DATA))
                if not got:
                    break
                out.extend(ctypes.string_at(buf_ptr, got))
                ctypes.windll.ole32.CoTaskMemFree(ctypes.cast(buf_ptr, ctypes.c_void_p))
        finally:
            # Always close the transfer, or the next command on this device fails
            end = self._wpd_send(self._wpd_values(self._CMD_END_DATA_TRANSFER, ctx))
        self._wpd_check_response(end)
        return bytes(out)

    def _wpd_write(self, opcode: int, payload: bytes, params: tuple[int, ...]) -> None:
        cmd = self._wpd_execute(self._CMD_EXECUTE_DATA_WRITE, opcode, params)
        cmd.SetUnsignedLargeIntegerValue(self._pkey(self._MTP_TOTAL_DATA_SIZE), len(payload))
        ctx = self._wpd_send(cmd).GetStringValue(self._pkey(self._MTP_TRANSFER_CONTEXT))
        try:
            for pos in range(0, len(payload), 262144):
                chunk = payload[pos:pos + 262144]
                step = self._wpd_values(self._CMD_WRITE_DATA, ctx)
                raw_arr = (ctypes.c_ubyte * len(chunk)).from_buffer_copy(chunk)
                step.SetBufferValue(self._pkey(self._MTP_TRANSFER_DATA), raw_arr, len(chunk))
                step.SetUnsignedIntegerValue(self._pkey(self._MTP_NUM_BYTES_TO_WRITE), len(chunk))
                self._wpd_send(step)
        finally:
            end = self._wpd_send(self._wpd_values(self._CMD_END_DATA_TRANSFER, ctx))
        self._wpd_check_response(end)

    def _wpd_command(self, opcode: int, params: tuple[int, ...]) -> None:
        self._wpd_check_response(self._wpd_send(self._wpd_execute(self._CMD_EXECUTE_NO_DATA, opcode, params)))

    def read_op(self, opcode: int, params: Iterable[int] = (), max_bytes: int = FXP2_MAX_FRAME) -> bytes:
        pt = tuple(params)
        _check_transfer(opcode, pt, b'', max_bytes)
        return self._wpd_read(opcode, pt, max_bytes)

    def write_op(self, opcode: int, payload: bytes, params: Iterable[int] = ()) -> None:
        pt = tuple(params)
        _check_transfer(opcode, pt, payload, 0)
        self._wpd_write(opcode, payload, pt)

    def command_op(self, opcode: int, params: Iterable[int] = ()) -> None:
        pt = tuple(params)
        _check_transfer(opcode, pt, b'', 0)
        self._wpd_command(opcode, pt)


def open_z8_transport():
    """Open the appropriate native USB PTP transport for the host OS."""
    if os.name == 'nt':
        return WindowsWpdPtpTransport()
    if sys.platform in ('darwin', 'linux'):
        return PyUsbPtpTransport()
    raise RuntimeError(f'Unsupported host OS for USB diagnostics: {sys.platform}')


class DiagPtpClient:
    """High-level FXP2 & 1 MiB USB 3.2 Bulk session client over a PTP transport."""

    def __init__(self, transport) -> None:
        self.transport = transport
        self.session: int = 0
        self.next_id: int = 1
        self.pending: tuple[int, int] | None = None
        self.hello_info: dict = {}

    def supports_opcode(self, opcode: int) -> bool:
        ops = getattr(self.transport, 'device_info', {}).get('operations', ())
        return int(opcode) in ops

    def hello(self) -> dict:
        raw = self.transport.read_op(PTP_OP_HELLO, (), 64)
        if len(raw) != 64 or raw[:4] != FXP2_MAGIC:
            raise ValueError('Not a z8-usb-debug FXP2 diagnostic endpoint')
        ver, sess, max_pl, caps, fw_code, jobs, linux_flag, flags = struct.unpack_from('<IQIIIIII', raw, 4)
        if ver != FXP2_VERSION or sess == 0:
            raise ValueError(f'Unsupported FXP2 HELLO version={ver} session={sess}')
        model = raw[40:64].split(b'\x00', 1)[0].decode('utf-8', errors='replace')
        self.session = sess
        self.next_id = 1
        self.pending = None
        self.hello_info = {
            'version': ver,
            'session': sess,
            'max_payload': max_pl,
            'capabilities': caps,
            'firmware_code': fw_code,
            'jobs': jobs,
            'linux_backend': linux_flag,
            'flags': flags,
            'model': model,
        }
        return self.hello_info

    def query(self, op: int, payload: bytes = b'', *, timeout_s: float = 5.0) -> bytes:
        if self.session == 0:
            self.hello()
        req_id = self.next_id
        self.next_id += 1
        frame = encode_fxp2_request(self.session, req_id, op, payload)
        self.transport.write_op(PTP_OP_SUBMIT, frame)
        self.pending = (req_id, op)

        sess_lo = self.session & 0xFFFFFFFF
        sess_hi = (self.session >> 32) & 0xFFFFFFFF
        deadline = time.monotonic() + timeout_s
        while True:
            try:
                reply = self.transport.read_op(
                    PTP_OP_FETCH, (sess_lo, sess_hi, req_id, 0, FXP2_MAX_FRAME), FXP2_MAX_FRAME
                )
                break
            except PtpError as exc:
                if exc.code == PTP_RC_DEVICE_BUSY and time.monotonic() < deadline:
                    time.sleep(0.01)
                    continue
                raise
        self.pending = None
        return decode_fxp2_response(reply, self.session, req_id, op)

    def bulk_write(self, offset: int, chunk: bytes, *, timeout_s: float = 10.0) -> None:
        """Send up to 1 MiB chunk over USB 3.2 0x95E4 BULK_WRITE with CRC32 verify."""
        if self.session == 0:
            self.hello()
        if not (1 <= len(chunk) <= PTP_BULK_MAX):
            raise ValueError(f'Invalid bulk write chunk size: {len(chunk)}')
        sess_lo = self.session & 0xFFFFFFFF
        sess_hi = (self.session >> 32) & 0xFFFFFFFF
        crc = zlib.crc32(chunk) & 0xFFFFFFFF
        params = (sess_lo, sess_hi, int(offset) & 0xFFFFFFFF, len(chunk), crc)
        deadline = time.monotonic() + timeout_s
        while True:
            try:
                self.transport.write_op(PTP_OP_BULK_WRITE, chunk, params)
                return
            except PtpError as exc:
                if exc.code == PTP_RC_DEVICE_BUSY and time.monotonic() < deadline:
                    time.sleep(0.002)
                    continue
                raise

    def bulk_read(self, address: int, count: int) -> bytes:
        """Read-only high-speed DRAM/ROM dump over USB 3.2 0x95E5 BULK_READ."""
        if self.session == 0:
            self.hello()
        addr = normalize_dram_va(address)
        out = bytearray()
        sess_lo = self.session & 0xFFFFFFFF
        sess_hi = (self.session >> 32) & 0xFFFFFFFF
        remaining = int(count)
        cur = addr
        while remaining > 0:
            take = min(remaining, PTP_BULK_MAX)
            params = (sess_lo, sess_hi, cur & 0xFFFFFFFF, (cur >> 32) & 0xFFFFFFFF, take)
            chunk = self.transport.read_op(PTP_OP_BULK_READ, params, take)
            if len(chunk) != take:
                raise RuntimeError(f'Short bulk read at {cur:#x}: got {len(chunk)} expected {take}')
            out.extend(chunk)
            cur += take
            remaining -= take
        return bytes(out)

    def get_prop_ex(self, prop_code: int, max_bytes: int = 64) -> bytes:
        return self.transport.read_op(NIKON_OP_GET_PROP_VAL_EX, (int(prop_code),), max_bytes)

    def set_prop_ex(self, prop_code: int, value_bytes: bytes) -> None:
        self.transport.write_op(NIKON_OP_SET_PROP_VAL_EX, value_bytes, (int(prop_code),))


class RtosReadMonitor:
    """Read-only DRAM/ROM peek and EL1 sysreg monitor client (op 7 + 0x95E5)."""

    def __init__(self, client: DiagPtpClient) -> None:
        self.client = client

    def registers(self) -> dict:
        raw = self.client.query(OP_RTOS_MONITOR, struct.pack('<I', 0))
        if len(raw) != 96 or raw[:4] != b'FXT1':
            raise ValueError(f'Invalid FXT1 register snapshot ({len(raw)} B)')
        ver, flags = struct.unpack_from('<II', raw, 4)
        vals = struct.unpack_from('<10Q', raw, 16)
        names = (
            'CurrentEL', 'DAIF', 'TTBR0_EL1', 'TTBR1_EL1', 'TCR_EL1',
            'MAIR_EL1', 'VBAR_EL1', 'TPIDRRO_EL0', 'CNTPCT_EL0', 'CNTFRQ_EL0',
        )
        out = {'version': ver, 'flags': flags}
        for name, val in zip(names, vals):
            out[name] = hex(val)
        return out

    def read(self, address: int, count: int) -> bytes:
        addr = normalize_dram_va(address)
        out = bytearray()
        cur = addr
        rem = int(count)
        while rem > 0:
            take = min(rem, 1008)
            req = struct.pack('<IQI', 2, cur, take)
            out.extend(self.client.query(OP_RTOS_MONITOR, req))
            cur += take
            rem -= take
        return bytes(out)

    def write(self, address: int, data: bytes) -> bytes:
        """Probes write subop (3) solely for selftest-ro to verify camera rejection."""
        req = struct.pack('<IQI', 3, normalize_dram_va(address), len(data)) + bytes(data)
        return self.client.query(OP_RTOS_MONITOR, req)

    def translate(self, address: int, write_perm: bool = False) -> bytes:
        """Probes AT subop (1) solely for selftest-ro to verify camera rejection."""
        req = struct.pack('<IQI', 1, normalize_dram_va(address), 1 if write_perm else 0)
        return self.client.query(OP_RTOS_MONITOR, req)

    def job_status(self) -> bytes:
        """Probes shell subop (4) solely for selftest-ro to verify camera rejection."""
        return self.client.query(OP_RTOS_MONITOR, struct.pack('<I', 4))
