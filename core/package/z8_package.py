# SPDX-License-Identifier: GPL-3.0-only
"""Standalone Nikon Z8 C3.11 update package (.bin) reader, validator, and repacker.

Uses only the Python standard library — zero external archives, zero bundled XOR
tables, and zero proprietary Nikon firmware bytes.

The 24-bit periodic XOR stream is recovered dynamically from the caller's own
local Z_8_0311.bin input (using known zero windows at body-relative 0xB10000 or
fallback 0x11E0000 and the embedded C-table at 0x3FF1F84), and verified against
the package CRC-16/CCITT-XMODEM, outer SHA-1, and fixed non-MAIN module hashes.
"""
from __future__ import annotations

import binascii
import hashlib
import re
import struct
from dataclasses import dataclass
from pathlib import Path

PACKAGE_BYTES = 99_051_117
MAIN_EG_BYTES = 81_807_711
MAIN_BYTES = MAIN_EG_BYTES - 2  # 81,807,709 B (raw MAIN without 2-byte CRC16)
MAIN_BASE_VA = 0x40160000
BUILD_ID_VA = 0x401FE060
BUILD_ID_OFF = BUILD_ID_VA - MAIN_BASE_VA

CODE_VERSION_OFF = 0x00EB29FC   # 12 B: 3 ARM64 mov/movk words for "NN.NN"
RUNTIME_ID_OFF = 0x014EAA90     # 8 B: "NN.NN.tag"
TRAILER_ID_OFF = MAIN_BYTES - 9 # 8 B: "NN.NN.tag" (followed by trailing NUL)

STOCK_PACKAGE_SHA256 = 'd67413c2ede6b9ce8887175f20700bd9fbad2a973a4820968c45503d15d80d96'
STOCK_MAIN_SHA256 = '2b43a31c9de838f84b12416de4348a7004e65be07f853ec56ec2b10f3a8e3853'

OUTER_FIELD = bytes.fromhex('5866cd124269c27e621da226')
AUTH_APPEND = bytes.fromhex('6c12037e6fcec19a')
EMBEDDED_C_OFFSET = 0x3FF1F84
ZERO_WINDOWS = (0x00B10000, 0x011E0000)

# (expected_name_or_None_for_EG, body_offset, byte_length, expected_sha256_or_None)
FIXED_MODULES = (
    ('ex2070_030000.bi', 208, 524_290, '4b7ea2ea40360717ceffd3d8db6fe48f5fae9d5c13b69632dc750bdc41b571c2'),
    ('_tpj01_0210.bin', 524_498, 57_346, '689f80feb0d271d73ac719e0c5872cfc0dac643097e528b6a1b156d4c55efe1a'),
    (None, 581_844, MAIN_EG_BYTES, None),
    ('vr2070_010100.bi', 82_389_555, 838_664, '30e363077655f9936894fdc00104263eac4a33892e621199f84bf8f4cecea3bb'),
    ('li2070_0311b0.bi', 83_228_219, 15_822_850, '804a55508cd6b323336fbba14034810e4b22fcc5fd1030d3a7dc08d62767cc55'),
)

VERSION_RE = re.compile(r'^[0-9]{2}\.[0-9]{2}$')
TAG_RE = re.compile(r'^[a-z][0-9]$')
EG_NAME_RE = re.compile(r'^eg2070_[0-9]{4}[a-z0-9][0-9]\.bi$')


def _need(cond: bool, msg: str) -> None:
    if not cond:
        raise ValueError(msg)


def sha256_bytes(data: bytes | bytearray | memoryview) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def recover_xor_tables(encoded: bytes, zero_window: int = 0x00B10000,
                       embedded_c: int = EMBEDDED_C_OFFSET) -> tuple[bytes, bytes, bytes]:
    """Recover normalized (A, B, C) 256-byte XOR tables from ciphertext."""
    _need(len(encoded) > max(zero_window + 65536, embedded_c + 256),
          'Encoded container body is too short for table recovery')
    z0 = encoded[zero_window]
    a = bytes(encoded[zero_window + x] ^ z0 for x in range(256))
    b = bytes(encoded[zero_window + 256 * y] ^ z0 for y in range(256))
    partial = bytes(
        encoded[embedded_c + x] ^ a[(embedded_c + x) & 0xFF] ^ b[((embedded_c + x) >> 8) & 0xFF]
        for x in range(256)
    )
    shift = partial[(zero_window >> 16) & 0xFF] ^ z0
    c = bytes(v ^ shift for v in partial)
    return a, b, c


def xor_transform(body: bytes, tables: tuple[bytes, bytes, bytes]) -> bytes:
    """Apply the 24-bit periodic XOR stream to body[32:] while preserving body[:32]."""
    a, b, c = tables
    masks = [bytes(x ^ k for x in a) for k in range(256)]
    stream = b''.join(masks[y ^ z] for z in c for y in b)
    period = len(stream)
    out = bytearray()
    for start in range(0, len(body), period):
        block = body[start:start + period]
        val = int.from_bytes(block, 'little') ^ int.from_bytes(stream[:len(block)], 'little')
        out.extend(val.to_bytes(len(block), 'little'))
    out[:32] = body[:32]
    return bytes(out)


def encode_public_version_words(version: str) -> bytes:
    """Encode 'NN.NN' into the 3 ARM64 mov/movk instructions at MAIN+0xEB29FC."""
    _need(bool(VERSION_RE.match(version)), f'Invalid version format {version!r}; expected NN.NN')
    raw = version.encode('ascii')
    return struct.pack(
        '<3I',
        0x52800008 | (int.from_bytes(raw[:2], 'little') << 5),
        0x72A00008 | (int.from_bytes(raw[2:4], 'little') << 5),
        0x52800009 | (raw[4] << 5),
    )


def compute_build_id(main_bytes: bytes | bytearray) -> int:
    """Compute Bootguard build_id: u32_le(sha256(main_with_zeroed_build_id)[:4]) | 0x01000000."""
    _need(len(main_bytes) == MAIN_BYTES, f'Expected {MAIN_BYTES}-byte MAIN image, got {len(main_bytes)}')
    h = hashlib.sha256()
    mv = memoryview(main_bytes)
    h.update(mv[:BUILD_ID_OFF])
    h.update(b'\x00\x00\x00\x00')
    h.update(mv[BUILD_ID_OFF + 4:])
    return struct.unpack_from('<I', h.digest(), 0)[0] | 0x01000000


def stamp_build_id(main_img: bytearray) -> int:
    """Write computed Bootguard build_id into MAIN+0x9E060 and return it."""
    bid = compute_build_id(main_img)
    struct.pack_into('<I', main_img, BUILD_ID_OFF, bid)
    return bid


def stamp_identity(main_img: bytearray, version: str, tag: str) -> int:
    """Stamp NN.NN.tag at all 3 MAIN identity sites and recompute Bootguard build_id."""
    _need(bool(VERSION_RE.match(version)), f'Invalid version {version!r}; expected NN.NN')
    _need(bool(TAG_RE.match(tag)), f'Invalid tag {tag!r}; expected [a-z][0-9]')
    _need(len(main_img) == MAIN_BYTES, f'Expected {MAIN_BYTES}-byte MAIN image')
    ident = f'{version}.{tag}'.encode('ascii')
    main_img[CODE_VERSION_OFF:CODE_VERSION_OFF + 12] = encode_public_version_words(version)
    main_img[RUNTIME_ID_OFF:RUNTIME_ID_OFF + 8] = ident
    main_img[TRAILER_ID_OFF:TRAILER_ID_OFF + 8] = ident
    return stamp_build_id(main_img)


def eg_module_name(version: str, tag: str) -> str:
    """Format EG module directory name, e.g. ('04.16', 'p0') -> 'eg2070_0416p0.bi'."""
    _need(bool(VERSION_RE.match(version)), f'Invalid version {version!r}')
    _need(bool(TAG_RE.match(tag)), f'Invalid tag {tag!r}')
    return f"eg2070_{version.replace('.', '')}{tag}.bi"


def package_filename(version: str) -> str:
    """Format Nikon card update filename, e.g. '04.16' -> 'Z_8_0416.bin'."""
    _need(bool(VERSION_RE.match(version)), f'Invalid version {version!r}')
    return f"Z_8_{version.replace('.', '')}.bin"


def verify_stock_package(path: Path) -> dict:
    """Validate that path is the exact unmodified official Nikon Z8 C3.11 Z_8_0311.bin."""
    p = Path(path)
    _need(p.is_file(), f'Stock package not found: {p}')
    size = p.stat().st_size
    digest = sha256_file(p)
    _need(
        size == PACKAGE_BYTES and digest == STOCK_PACKAGE_SHA256,
        f'Expected official Z_8_0311.bin ({PACKAGE_BYTES} B, sha256={STOCK_PACKAGE_SHA256}), '
        f'got {size} B, sha256={digest}',
    )
    return {'path': str(p), 'bytes': size, 'sha256': digest}


@dataclass(frozen=True)
class ModuleEntry:
    name: str
    offset: int
    size: int
    sha256: str


class Z8Package:
    """Validated reader/writer for equal-size Nikon Z8 C3.11-family .bin update packages."""

    def __init__(self, raw: bytes, *, verify_fixed_hashes: bool = True,
                 expected_modules=FIXED_MODULES,
                 zero_windows: tuple[int, ...] = ZERO_WINDOWS,
                 embedded_c: int = EMBEDDED_C_OFFSET):
        self._expected_modules = expected_modules
        self._zero_windows = zero_windows
        self._embedded_c = embedded_c
        expected_total = 32 + sum(m[2] for m in expected_modules) + expected_modules[0][1] + 16
        _need(len(raw) == expected_total,
              f'Unsupported package length {len(raw)} (expected {expected_total})')
        _need(raw[20:32] == OUTER_FIELD, 'Unsupported outer package field')

        encoded = raw[32:]
        tables = None
        body = None
        for zw in zero_windows:
            cand_tables = recover_xor_tables(encoded, zw, embedded_c)
            cand_body = xor_transform(encoded, cand_tables)
            if (cand_body[:32] == b' ' * 32
                    and struct.unpack_from('>4I', cand_body, 32) == (len(expected_modules), expected_modules[0][1], 0, 0)
                    and cand_body[-14:] == bytes(14)
                    and binascii.crc_hqx(cand_body[:-14], 0) == 0
                    and hashlib.sha1(cand_body + AUTH_APPEND).digest() == raw[:20]):
                tables, body = cand_tables, cand_body
                break

        _need(body is not None and tables is not None,
              'Package body header/CRC/SHA1 validation failed across all zero windows')

        self.tables = tables
        self.body = body
        self.sha256 = sha256_bytes(raw)
        self.modules: list[ModuleEntry] = []

        eg_entry = None
        for idx, (exp_name, start, size, exp_sha) in enumerate(expected_modules):
            name_raw, off, sz, r0, r1 = struct.unpack_from('>16s4I', body, 48 + idx * 32)
            name = name_raw.rstrip(b'\0').decode('ascii')
            _need(name_raw == name.encode('ascii').ljust(16, b'\0'), f'Non-canonical module name at {idx}')
            _need((off, sz, r0, r1) == (start, size, 0, 0), f'Module {idx} layout mismatch')
            if exp_name is None:
                _need(bool(EG_NAME_RE.match(name)), f'Unsupported EG module name: {name!r}')
                eg_entry = (idx, start, size)
            else:
                _need(name == exp_name, f'Module {idx} name mismatch: {name!r} != {exp_name!r}')
            data = body[off:off + sz]
            _need(binascii.crc_hqx(data, 0) == 0, f'{name}: module CRC-16 mismatch')
            digest = sha256_bytes(data)
            if verify_fixed_hashes and exp_sha is not None:
                _need(digest == exp_sha, f'{name}: unexpected module SHA-256 {digest}')
            self.modules.append(ModuleEntry(name=name, offset=off, size=sz, sha256=digest))

        _need(eg_entry is not None, 'No EG module slot defined')
        self._eg_index, self._eg_offset, self._eg_size = eg_entry
        self.eg = body[self._eg_offset:self._eg_offset + self._eg_size]
        self.main = self.eg[:-2]

    @classmethod
    def from_stock_file(cls, path: Path) -> 'Z8Package':
        verify_stock_package(path)
        pkg = cls(Path(path).read_bytes())
        _need(sha256_bytes(pkg.main) == STOCK_MAIN_SHA256,
              f'Extracted stock MAIN SHA-256 mismatch: {sha256_bytes(pkg.main)}')
        return pkg

    def replace_main(self, main_bytes: bytes, eg_name: str,
                     *, verify_fixed_hashes: bool = True) -> tuple[bytes, 'Z8Package']:
        """Replace MAIN payload, recompute module & body CRC-16 and outer SHA-1, and round-trip verify."""
        _need(len(main_bytes) == self._eg_size - 2,
              f'Expected {self._eg_size - 2}-byte MAIN, got {len(main_bytes)}')
        _need(bool(EG_NAME_RE.match(eg_name)), f'Invalid EG module name: {eg_name!r}')

        eg = main_bytes + binascii.crc_hqx(main_bytes, 0).to_bytes(2, 'big')
        _need(binascii.crc_hqx(eg, 0) == 0, 'Constructed EG CRC-16 self-check failed')

        body = bytearray(self.body)
        dir_name_off = 48 + self._eg_index * 32
        body[dir_name_off:dir_name_off + 16] = eg_name.encode('ascii').ljust(16, b'\0')
        body[self._eg_offset:self._eg_offset + self._eg_size] = eg
        body[-16:-14] = binascii.crc_hqx(body[:-16], 0).to_bytes(2, 'big')

        packet = hashlib.sha1(body + AUTH_APPEND).digest() + OUTER_FIELD + xor_transform(bytes(body), self.tables)
        checked = Z8Package(
            packet,
            verify_fixed_hashes=verify_fixed_hashes,
            expected_modules=self._expected_modules,
            zero_windows=self._zero_windows,
            embedded_c=self._embedded_c,
        )
        _need(checked.main == main_bytes, 'Repacked MAIN failed round-trip verification')
        for idx in range(len(self.modules)):
            if idx != self._eg_index:
                _need(checked.modules[idx] == self.modules[idx], f'Non-EG module {idx} unexpectedly modified')
        return packet, checked
