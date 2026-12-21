#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the linked registration renderer in Unicorn, using the final MAIN's HIF data."""
import argparse
from pathlib import Path
import struct
import subprocess

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_PROT_READ, UC_PROT_EXEC
from unicorn.arm64_const import (UC_ARM64_REG_X0, UC_ARM64_REG_LR, UC_ARM64_REG_PC,
                                 UC_ARM64_REG_SP)


def check(build, reference=None):
    symbols = {}
    lines = subprocess.check_output(
        ['llvm-nm', '--defined-only', str(build / 'stage1/payload.elf')], text=True)
    for line in lines.splitlines():
        fields = line.split()
        if len(fields) == 3:
            symbols[fields[2]] = int(fields[0], 16)
    main = (build / 'main.main').read_bytes()
    cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    base, stop = 0x40160000, 0x40000000
    cpu.mem_map(base, (len(main)+4095) & ~4095, UC_PROT_READ | UC_PROT_EXEC)
    cpu.mem_write(base, main)
    sp, buf, text = 0x20008000, 0x20101000, 0x20300000
    cpu.mem_map(sp-0x8000, 0x9000)
    cpu.mem_map(buf-4096, 0x160000)
    cpu.mem_map(text, 0x10000)

    def call(name, *args):
        cpu.reg_write(UC_ARM64_REG_SP, sp)
        cpu.reg_write(UC_ARM64_REG_LR, stop)
        for i, val in enumerate(args[:8]):
            cpu.reg_write(UC_ARM64_REG_X0+i, val)
        for i, val in enumerate(args[8:]):
            cpu.mem_write(sp+i*8, struct.pack('<Q', val))
        cpu.emu_start(symbols[name], stop, count=60000000)
        assert cpu.reg_read(UC_ARM64_REG_PC) == stop, name
        assert cpu.reg_read(UC_ARM64_REG_SP) == sp

    # Render every indexed glyph. Check nonempty ink and use more than 4 levels.
    table = symbols['k_z8_enroll_font20_table']
    for i in range(282):
        cp, advance, _, _, width = struct.unpack('<H4B', cpu.mem_read(table+10*i, 6))
        cpu.mem_write(text, chr(cp).encode()+b'\0')
        cpu.mem_write(buf, bytes(4096))
        call('z8_face_text', buf, 32, 32, 0, 0, 32, text, 32, 255)
        alpha = cpu.mem_read(buf, 4096)[3::4]
        assert bool(max(alpha)) == bool(width), (i, chr(cp), advance)
        if chr(cp) in '确认保存人脸':
            assert len(set(alpha)) > 10, chr(cp)
    for w, h in ((720,480),(480,720),(672,504),(504,672),(600,380)):
        n = 4*w*h
        canary = bytes([0xa5])*64
        cpu.mem_write(buf-64, canary)
        cpu.mem_write(buf+n, canary)
        for name, args in [
                ('guide', (0, 0)), ('ready', (1, 0)), ('confirm', (2, 0, 1, 4096 if w == 600 else 0, 1)),
                ('supplement', (2, 0, 1, 1, 1)), ('error', (5, 0, 1, 0, 0))]:
            if len(args) == 2:
                call('z8_p0_guide_render_rgba', buf, w, h, *args)
                assert cpu.mem_read(buf+4*(h//2*w+w//2)+3, 1) == b'\0'
            else:
                call('z8_p0_direct_confirm_render_rgba', buf, w, h, *args, 0, 0, 0, 0)
            assert cpu.mem_read(buf-64, 64) == cpu.mem_read(buf+n, 64) == canary
            if reference and name == 'confirm':
                assert cpu.mem_read(buf,n) == (reference / f'{w}x{h}.rgba').read_bytes()
        print(f'{w}x{h} passed')
    # The cursor and picker target may differ. Use a non-anchor core photo
    # and a separate new portrait to make wrong-person selections visible.
    state, slots, vault = text+512, text+1024, 0x20400000
    cpu.mem_map(vault, 0x90000)
    cpu.mem_write(vault, struct.pack('<I', 0x5646385A))
    entry = vault+64+(8+2)*8256
    cpu.mem_write(entry, bytes([1]))
    cpu.mem_write(entry+64, struct.pack('<H', 0xf800)*4096)
    cpu.mem_write(slots+24, bytes([1,1,1,0,0,1]))
    n=600*380*4
    cpu.mem_write(buf+n,canary)
    for mode, cursor, source in [(1,1,0), (2,0,0), (2,0,1)]:
        cpu.mem_write(state, bytes([1,mode,cursor,0,source,0,0,0,1])+bytes(15))
        call('p0_face_grid_render_rgba',state,vault,slots,0,buf)
        assert cpu.mem_read(buf+4*(150*600+110),4)==bytes([255,0,0,255])
        row=67 if mode==1 else 133+source*66
        assert cpu.mem_read(buf+4*((row+20)*600+550),4)==bytes([251,214,36,255])
        assert cpu.mem_read(buf+n,64)==canary
    cpu.mem_write(text+2048,struct.pack('<H',0x07e0)*4096)
    for flags in (2<<4,4096|(2<<4),1):
        call('z8_p0_direct_confirm_render_rgba',buf,600,380,2,0,2 if flags==1 else 0,
             flags,1,text+2048,64,64,vault)
        assert cpu.mem_read(buf+4*(140*600+210),4)==bytes([255,0,0,255])
        assert cpu.mem_read(buf+4*(140*600+390),4)==bytes([0,255,0,255])
        assert cpu.mem_read(buf+n,64)==canary
    print('282 glyphs, 25 registration scenes and 6 supplement scenes passed')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('--reference', type=Path)
    args = parser.parse_args()
    check(args.build, args.reference)
