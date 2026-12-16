#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the linked HEVC adapter through the stock synchronous service.
Mock the hardware, RTOS and cache maintenance, not the descriptor logic.
"""
import argparse
import struct
import subprocess
from pathlib import Path

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm64_const import (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2,
                                 UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP)


def check(build):
    symbols = {}
    for line in subprocess.check_output(
            ['llvm-nm', '--defined-only', str(build/'stage1/payload.elf')], text=True).splitlines():
        fields = line.split()
        if len(fields) == 3:
            symbols[fields[2]] = int(fields[0], 16)
    cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    main = (build/'main.main').read_bytes()
    cpu.mem_map(0x40160000, (len(main) + 4095) & ~4095)
    cpu.mem_write(0x40160000, main)
    cpu.mem_map(0xa02e8d000, 4096)
    cpu.mem_map(0x20000000, 0x20000)
    stop, src, ring = 0x40000000, 0xa18000000, 1 << 20
    y = src + ring
    uv = y + 2176 * 1088
    calls = []

    def native(uc, pc, size, data):
        args = [uc.reg_read(r) for r in (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2)]
        result = 0
        calls.append(pc)
        if pc == 0x40d2c698:  # acquire
            assert args[1] == 1000
            result = 1
        elif pc == 0x40c5ba24:  # setup
            result = 1
        elif pc == 0x40c5ba4c:  # submit
            params = struct.unpack('<QQH6xQII', uc.mem_read(args[1], 40))
            assert params == (y, uv, 2176, src, ring, 0), params
            result = 1
        elif pc == 0x40c97ad4:  # completion
            result = error
        elif pc == 0x40c5ba54:  # decoded frame metadata
            uc.mem_write(args[1], struct.pack('<2xHH10xBB', width, 1080, 1, 2))
            result = 1
        uc.reg_write(UC_ARM64_REG_X0, result)
        uc.reg_write(UC_ARM64_REG_PC, uc.reg_read(UC_ARM64_REG_LR))

    for address in [symbols['pfr_dma_sync'], 0x40d2c698, 0x40d2c660, 0x40c5b904,
                    0x40c5ba1c, 0x40c5ba24, 0x40c01440, 0x40c5ba4c, 0x40c97ad4,
                    0x40c5ba54, 0x40c5b9f0]:
        cpu.hook_add(UC_HOOK_CODE, native, begin=address, end=address)
    for error, width, expected in [(0, 1620, 1), (4, 1620, 0), (0, 1600, 0)]:
        calls.clear()
        for reg, value in [(UC_ARM64_REG_SP, 0x2001f000), (UC_ARM64_REG_LR, stop),
                           (UC_ARM64_REG_X0, src), (UC_ARM64_REG_X1, ring),
                           (UC_ARM64_REG_X2, 850000)]:
            cpu.reg_write(reg, value)
        cpu.emu_start(symbols['pfr_native_hevc'], stop, count=50000)
        assert cpu.reg_read(UC_ARM64_REG_PC) == stop
        assert calls.count(0x40c5ba4c) == calls.count(0x40d2c660) == 1
        assert cpu.reg_read(UC_ARM64_REG_X0) == expected
    print('PASS: native still decoder dispatch, timeout and dimension checks')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    check(parser.parse_args().build)
