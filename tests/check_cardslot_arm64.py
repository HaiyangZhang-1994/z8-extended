#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the final MAIN card hooks with mocked native file operations."""
import argparse
from pathlib import Path
import struct
import subprocess

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm64_const import (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2,
                                 UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP)


def check(build):
    symbols = {}
    for line in subprocess.check_output(
            ['llvm-nm', '--defined-only', str(build/'stage0/cardslot/cave.elf')], text=True).splitlines():
        fields = line.split()
        if len(fields) == 3:
            symbols[fields[2]] = int(fields[0], 16)
    cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    main = (build/'main.main').read_bytes()
    cpu.mem_map(0x40160000, (len(main) + 4095) & ~4095)
    cpu.mem_write(0x40160000, main)
    state, regs, buf, stop = 0xa1171b000, 0x17a00000, 0x20000000, 0x40000000
    cpu.mem_map(state, 4096)
    cpu.mem_map(regs, 4096)
    cpu.mem_map(buf, 0x20000)
    calls = []

    def native(uc, pc, size, data):
        result = 0
        if pc in (symbols['o_open'], symbols['o_opendir']):
            path = bytes(uc.mem_read(uc.reg_read(UC_ARM64_REG_X0), 160)).split(b'\0')[0].decode()
            calls.append(path)
            if pc == symbols['o_opendir']:
                result = int(path not in dirs)
                uc.mem_write(uc.reg_read(UC_ARM64_REG_X1), struct.pack('<i', -1 if result else 8))
            else:
                result = 7 if path in files else 0x7fff0000
        uc.reg_write(UC_ARM64_REG_X0, result)
        uc.reg_write(UC_ARM64_REG_PC, uc.reg_read(UC_ARM64_REG_LR))

    for addr in (symbols['o_open'], symbols['o_opendir'], 0x402ddd6c, 0x402dd558):
        cpu.hook_add(UC_HOOK_CODE, native, begin=addr, end=addr)

    def run(path, expected, directory=False):
        calls.clear()
        cpu.mem_write(buf, path.encode() + b'\0')
        for reg, value in [(UC_ARM64_REG_SP, buf + 0x1f000), (UC_ARM64_REG_LR, stop),
                           (UC_ARM64_REG_X0, buf), (UC_ARM64_REG_X1, buf + 512 if directory else 0),
                           (UC_ARM64_REG_X2, 0x20)]:
            cpu.reg_write(reg, value)
        cpu.emu_start(0x402ddc6c if directory else 0x402dd4f8, stop, count=50000)
        assert cpu.reg_read(UC_ARM64_REG_PC) == stop
        assert calls and calls[-1] == expected, (path, expected, calls)

    for card in 'AB':
        cpu.mem_write(state, bytes(4096))
        cpu.mem_write(regs + 0x44, struct.pack('<I', 2 if card == 'A' else 0))
        cpu.mem_write(regs + 0x0c, struct.pack('<I', int(card == 'A')))
        current, old = card + ':\\FWEXT', card + ':\\FENESTRA'
        dirs = {old}
        files = {old + '\\' + name for name in ('FACENP.BIN', 'FACEA1A.BIN', 'LAND5MDL.BIN')}
        run('A:\\FWEXT', old, True)
        run(current + '\\FACECFG1.CFG', old + '\\FACECFG1.CFG')
        cpu.mem_write(state, bytes(4096))
        dirs.add(current)
        files.add(current + '\\FACENP.BIN')
        run('A:\\FWEXT', current, True)
        run(current + '\\FACENP.BIN', old + '\\FACENP.BIN')
        run(current + '\\LAND5MDL.BIN', old + '\\LAND5MDL.BIN')
        assert len(calls) == 1
        run(current + '\\FACECFG1.CFG', current + '\\FACECFG1.CFG')
        run('A:\\FWEXT\\SAFE.FLAG', 'A:\\FENESTRA\\SAFE.FLAG')
    print('PASS: final ARM64 card hooks on A and B')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    check(parser.parse_args().build)
