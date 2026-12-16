# SPDX-License-Identifier: GPL-3.0-only
"""Install the face inference kernels in the stock Z8 C3.11 XM6 Core 2 ELF."""
import hashlib
from pathlib import Path
import struct

OFFSET = 0x1635120
SIZE = 0x57BD08
STOCK = 'c7787ceda602a291dea500b778aefa682a20a7c6345363d33a3b24fa3bfd041f'
PATCHED = '855441e1bb97cc200383278c397af77179761b4c2f7f83fafa9e9fb2e315f531'
TEXT = Path(__file__).with_name('text_z8c2reid_0x42124500.bin')
TEXT_SHA = '650451b3cd77a8388dd6be9e95afd1a87a667a3b6fec242f9f7d834d76cf2937'
TEXT_SIZE = 17920
PHOFF = 0x48BFE0
CODE = PHOFF + 12 * 32
SLOTS = 0x468EB4
ENTRIES = (0x42124500, 0x42126000)


def verify(main, enabled=True):
    elf = main[OFFSET:OFFSET + SIZE]
    digest = hashlib.sha256(elf).hexdigest()
    if digest != (PATCHED if enabled else STOCK):
        raise ValueError(f'Unexpected XM6 Core 2 ELF digest: {digest}')
    slots = struct.unpack_from('<II', elf, SLOTS)
    if slots != (ENTRIES if enabled else (0x41D19080,) * 2):
        raise ValueError('Unexpected Core 2 slots 35/36')
    return {'sha256': digest, 'slots_35_36': list(map(hex, slots))}


def apply(main):
    verify(main, False)
    text = TEXT.read_bytes()
    if len(text) != TEXT_SIZE or hashlib.sha256(text).hexdigest() != TEXT_SHA:
        raise ValueError('Invalid Core 2 face inference payload')
    elf = main[OFFSET:OFFSET + SIZE]
    # Relocate the eleven original ELF32 program headers to make room for
    # one additional RX segment. The loader does not need section headers.
    elf[PHOFF:CODE - 32] = elf[52:404]
    elf[52:404] = bytes(352)
    struct.pack_into('<8I', elf, CODE - 32, 1, CODE, ENTRIES[0], ENTRIES[0],
                     TEXT_SIZE, TEXT_SIZE, 5, 32)
    struct.pack_into('<II', elf, 28, PHOFF, 0)
    struct.pack_into('<H', elf, 44, 12)
    struct.pack_into('<HH', elf, 48, 0, 0)
    struct.pack_into('<II', elf, SLOTS, *ENTRIES)
    elf[CODE:CODE + TEXT_SIZE] = text
    if hashlib.sha256(elf).hexdigest() != PATCHED:
        raise ValueError('Core 2 relocation failed validation')
    main[OFFSET:OFFSET + SIZE] = elf
