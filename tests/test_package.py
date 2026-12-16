# SPDX-License-Identifier: GPL-3.0-only
"""Synthetic container round-trip & tamper tests for core/package/z8_package.py."""
from __future__ import annotations

import binascii
import hashlib
import struct
import unittest

from core.package.z8_package import (
    AUTH_APPEND,
    BUILD_ID_OFF,
    CODE_VERSION_OFF,
    MAIN_BYTES,
    OUTER_FIELD,
    RUNTIME_ID_OFF,
    TRAILER_ID_OFF,
    Z8Package,
    compute_build_id,
    encode_public_version_words,
    stamp_identity,
    xor_transform,
)


def _make_synthetic_package(zero_window: int = 0x20000, *, poison_primary_zero: bool = False):
    """Build a small self-consistent Nikon-style 5-module container for stdlib testing."""
    a = bytes((i * 37 + 11) & 0xFF for i in range(256))
    b = bytes((i * 73 + 5) & 0xFF for i in range(256))
    c = bytes((i * 19 + 3) & 0xFF for i in range(256))
    tables = (a, b, c)

    mod_specs = [
        ('ex2070_030000.bi', 208, 64),
        ('_tpj01_0210.bin', 272, 64),
        (None, 336, 0x90000),  # synthetic EG slot
        ('vr2070_010100.bi', 336 + 0x90000, 64),
        ('li2070_0311b0.bi', 336 + 0x90000 + 64, 64),
    ]
    embedded_c = 0x80100
    body_len = 336 + 0x90000 + 128 + 16
    body = bytearray(body_len)
    body[:32] = b' ' * 32
    struct.pack_into('>4I', body, 32, len(mod_specs), 208, 0, 0)

    expected_modules = []
    for idx, (mname, off, sz) in enumerate(mod_specs):
        actual_name = mname or 'eg2070_031100.bi'
        struct.pack_into('>16s4I', body, 48 + idx * 32, actual_name.encode('ascii').ljust(16, b'\0'), off, sz, 0, 0)
        payload = bytearray(sz - 2)
        if mname is None:
            # Fill non-zero pattern outside zero windows, then place embedded C table
            for i in range(0, 0x10000):
                payload[i] = (i * 13 + 7) & 0xFF
            if poison_primary_zero:
                payload[0x20000 - off] = 0xAA  # force fallback to secondary zero window
            # Put zero-bytes at embedded_c relative to body (plaintext 0x00 yields C-table in ciphertext)
            c_rel = embedded_c - off
            payload[c_rel:c_rel + 256] = bytes(256)
        else:
            for i in range(len(payload)):
                payload[i] = ((idx + 1) * 29 + i) & 0xFF
        crc = binascii.crc_hqx(payload, 0).to_bytes(2, 'big')
        mod_bytes = bytes(payload) + crc
        body[off:off + sz] = mod_bytes
        exp_sha = None if mname is None else hashlib.sha256(mod_bytes).hexdigest()
        expected_modules.append((mname, off, sz, exp_sha))

    body[-16:-14] = binascii.crc_hqx(body[:-16], 0).to_bytes(2, 'big')
    raw_body = bytes(body)
    # Build ciphertext using the real 3-table XOR stream for body[32:]
    cipher = xor_transform(raw_body, tables)
    # Embed true C-table XOR pattern at embedded_c (simulating Nikon's embedded table)
    # Note: since plaintext at embedded_c is 0, cipher[embedded_c + x] == a[...] ^ b[...] ^ c[...].
    # For recover_xor_tables(), embedded_c must hold C[x] ^ a[...] ^ b[...] -> set plaintext[embedded_c+x] = c[x] ^ c[(embedded_c+x)>>16]!
    body2 = bytearray(raw_body)
    eg_off, eg_sz = mod_specs[2][1], mod_specs[2][2]
    for x in range(256):
        pos = embedded_c + x
        body2[pos] = c[x] ^ c[(pos >> 16) & 0xFF]
    eg_plain = bytes(body2[eg_off:eg_off + eg_sz - 2])
    body2[eg_off + eg_sz - 2:eg_off + eg_sz] = binascii.crc_hqx(eg_plain, 0).to_bytes(2, 'big')
    body2[-16:-14] = binascii.crc_hqx(body2[:-16], 0).to_bytes(2, 'big')
    raw_body2 = bytes(body2)
    packet = hashlib.sha1(raw_body2 + AUTH_APPEND).digest() + OUTER_FIELD + xor_transform(raw_body2, tables)
    return packet, tuple(expected_modules), embedded_c


class PackageCodecTests(unittest.TestCase):
    def test_roundtrip_primary_and_fallback_zero_window(self):
        for poison in (False, True):
            packet, exp_mods, emb_c = _make_synthetic_package(poison_primary_zero=poison)
            pkg = Z8Package(
                packet,
                expected_modules=exp_mods,
                zero_windows=(0x20000, 0x40000),
                embedded_c=emb_c,
            )
            self.assertEqual(pkg.modules[2].name, 'eg2070_031100.bi')
            new_main = bytearray(pkg.main)
            new_main[0:16] = b'Z8EXTENDED_TEST!'
            repacked, checked = pkg.replace_main(bytes(new_main), 'eg2070_0416p0.bi')
            self.assertEqual(len(repacked), len(packet))
            self.assertEqual(checked.modules[2].name, 'eg2070_0416p0.bi')
            self.assertEqual(checked.main, bytes(new_main))

    def test_tampered_package_rejected(self):
        packet, exp_mods, emb_c = _make_synthetic_package()
        bad = bytearray(packet)
        bad[500] ^= 0xFF
        with self.assertRaises(ValueError):
            Z8Package(bytes(bad), expected_modules=exp_mods, zero_windows=(0x20000, 0x40000), embedded_c=emb_c)

    def test_version_words_and_identity_stamp(self):
        # Verify exact match with pinned V71.7-r31 (04.16) ARM64 mov/movk words
        words = encode_public_version_words('04.16')
        self.assertEqual(words, struct.pack('<3I', 0x52868608, 0x72A625C8, 0x528006C9))

        dummy = bytearray(MAIN_BYTES)
        bid = stamp_identity(dummy, '04.16', 'p0')
        self.assertEqual(dummy[CODE_VERSION_OFF:CODE_VERSION_OFF + 12], words)
        self.assertEqual(dummy[RUNTIME_ID_OFF:RUNTIME_ID_OFF + 8], b'04.16.p0')
        self.assertEqual(dummy[TRAILER_ID_OFF:TRAILER_ID_OFF + 8], b'04.16.p0')
        self.assertEqual(struct.unpack_from('<I', dummy, BUILD_ID_OFF)[0], bid)
        self.assertEqual(compute_build_id(dummy), bid)
        self.assertTrue((bid & 0x01000000) != 0)


if __name__ == '__main__':
    unittest.main()
