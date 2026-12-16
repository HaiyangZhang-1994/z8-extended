#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compare a pre-fix MAIN and rebuilt C64 handlers. No card or device I/O."""
import argparse
from pathlib import Path
import struct
import sys
import zlib

from unicorn import UC_HOOK_CODE

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'modules/c64-slots/tools'))
from z8_picture_control import BASE
from z8_slots_core import NativeSlots, Layout
from z8_slots_image import compose


class Moved(Layout):
    for key in 'core_code main_code media_code label_code imenu_code code_base boot_init'.split():
        locals()[key] = getattr(Layout, key) + 0x50000


class Fixture(Layout):
    # NativeSlots maps its own helper region outside MAIN.
    core_code = code_base = 0x45010000


def expected(blob):
    fields = {}
    at = 4
    while at + 8 <= len(blob):
        tag, length = struct.unpack_from('>II', blob, at)
        at += 8
        fields[tag] = blob[at:at+length]
        at += length
    curve = fields[2]
    assert len(curve) == 578 and any(curve)
    return fields[512], curve[:64] + struct.pack('<257H', *struct.unpack('>257H', curve[64:]))


def exercise(stock, image, files, fixed, transient=False):
    g = NativeSlots(stock, Fixture(64))
    u, r, layout = g.uc, g.r, g.layout
    u.mem_write(BASE, image)
    u.mem_map(0xA03379000, 4096)
    u.mem_write(0xA033791F8, struct.pack('<I', 8))
    u.mem_write(0xA03379214, struct.pack('<I', 200))
    failures = 0

    def services(cpu, pc, size, data):
        nonlocal failures
        # Mock notification/transaction services, never the settings copy,
        # parser, buffer ownership, slot registration or cache operations.
        if pc == 0x40B54100 and failures:
            failures -= 1
        elif pc not in (0x41014524, 0x4101438C, 0x410143B8, 0x410145BC,
                        0x410134B8, 0x40ED2A04):
            return
        cpu.reg_write(r.UC_ARM64_REG_X0, int(pc == 0x41014524))
        cpu.reg_write(r.UC_ARM64_REG_PC, cpu.reg_read(r.UC_ARM64_REG_LR))

    u.hook_add(UC_HOOK_CODE, services)

    def copy(slot, blob, overwrite=False, faults=0):
        nonlocal failures
        size = g._input(blob)
        parsed = layout.address('parsed')
        u.mem_write(layout.address('params'), struct.pack('<QQ', layout.address('input'), size))
        # Use the native card parser and in-memory file service. Do not call
        # import_np3, which clears the ownership byte before every import.
        assert g.call(0x410ADC64, 0, parsed, layout.address('scratch')) == 1
        failures = faults
        u.reg_write(r.UC_ARM64_REG_X19, layout.selector(slot, 0))
        u.reg_write(r.UC_ARM64_REG_X20, parsed)
        u.reg_write(r.UC_ARM64_REG_SP, 0x460F0000)
        start, end, error = ((0x405E88FC, 0x405E8954, 0x405E89BC) if overwrite
                             else (0x405E82B8, 0x405E8318, 0x405E8350))
        try:
            u.emu_start(start, error if faults == 2 else end, count=500000)
        except Exception:
            print([hex(a) for a in g.last_trace[-12:]])
            raise
        assert u.reg_read(r.UC_ARM64_REG_PC) == (error if faults == 2 else end)
        assert not failures
        if faults == 2:
            assert u.reg_read(r.UC_ARM64_REG_X0) == 0xCF
        u.mem_write(layout.address('params'), bytes(16))

    def check(slot, blob):
        name, curve = expected(blob)
        rec = g.record(slot, 0)
        cache = layout.address('cache') + (slot-1)*0x248
        assert rec[:4] == struct.pack('<I', 1) and rec[16:36] == name
        good = rec[0x124:0x366] == curve
        print(f'C{slot} {name.rstrip(bytes(1)).decode()} crc={zlib.crc32(rec[0x124:0x366]):08x}'
              f' busy={u.mem_read(0xA0471074A, 1)[0]} match={good}')
        if fixed or slot == 10:
            assert good and u.mem_read(cache, 578) == curve
            assert any(u.mem_read(cache+0x244, 4))
        else:
            assert not any(rec[0x124:0x366])

    try:
        for slot, blob in enumerate(files, 10):
            copy(slot, blob, faults=int(transient))
            check(slot, blob)
        if fixed:
            for slot, blob in enumerate(files, 10):
                rec = g.select(slot)
                selector, current = g.current_selection()
                assert selector == layout.selector(slot, 0)
                assert current[:0x114] == rec[16:0x124]
                assert current[0x12c:] == rec[0x370:0x39c]
                assert g.uc.mem_read(struct.unpack_from('<Q', current, 0x120)[0], 578) == expected(blob)[1]
            before = g.records(), u.mem_read(layout.address('cache'), 128*0x248)
            copy(13, files[0], faults=2)
            copy(11, files[0], overwrite=True, faults=2)
            assert before == (g.records(), u.mem_read(layout.address('cache'), 128*0x248))
            copy(11, files[0], overwrite=True)
            check(11, files[0])
            assert g.guards_intact()
    finally:
        g.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('stock', type=Path)
    parser.add_argument('baseline', type=Path)
    parser.add_argument('np3', nargs=3, type=Path)
    args = parser.parse_args()
    stock, old = args.stock.read_bytes(), args.baseline.read_bytes()
    files = [p.read_bytes() for p in args.np3]
    assert len({expected(blob)[1] for blob in files}) == 3, 'Supply three distinct curves'
    new = compose(stock, Moved(64))['image']
    candidate = bytearray(old)
    # Only replace the rebuilt functions and two card event branches.
    for address, length in ((0x40B52C00, 0x300), (0x40B5A300, 0x200),
                            (0x405E82CC, 4), (0x405E8910, 4)):
        pos = address - BASE
        if address != 0x40B52C00:
            assert old[pos:pos+length] == stock[pos:pos+length]
        candidate[pos:pos+length] = new[pos:pos+length]
    print('baseline')
    exercise(stock, old, files[:1]*3, False)
    print('full C64 composition')
    exercise(stock, new, files, True)
    for sequence, retry in ((files[:1]*3, False), (files, False), (files, True)):
        print('patched, transient failure:', retry)
        exercise(stock, bytes(candidate), sequence, True, retry)
    print('PASS')


if __name__ == '__main__':
    main()
