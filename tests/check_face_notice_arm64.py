#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the native menu action, dialog descriptor and return paths on a built MAIN."""
import argparse
from pathlib import Path
import struct
import subprocess

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UC_PROT_READ, UC_PROT_EXEC
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP


def check(build):
    symbols = {}
    for line in subprocess.check_output(
            ['llvm-nm', '--defined-only', str(build/'stage1/payload.elf')], text=True).splitlines():
        fields = line.split()
        if len(fields) == 3:
            symbols[fields[2]] = min(symbols.get(fields[2], 1 << 64), int(fields[0], 16))
    cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    main = (build/'main.main').read_bytes()
    cpu.mem_map(0x40160000, (len(main)+4095) & ~4095, UC_PROT_READ | UC_PROT_EXEC)
    cpu.mem_write(0x40160000, main)
    ctx, page, action, stop = 0x20000000, 0x20002000, 0x20003000, 0x40000000
    cpu.mem_map(ctx, 0x20000)
    control, switch, lever, tables = 0xa1171b090, 0xa03bd062c, 0xa03d7c94c, 0xa032b50c8
    for addr in (control, switch, lever, tables):
        cpu.mem_map(addr & ~4095, 4096)

    def put(addr, fmt, *values):
        cpu.mem_write(addr, struct.pack('<'+fmt, *values))

    def read(addr, size=4):
        return int.from_bytes(cpu.mem_read(addr, size), 'little')

    def call(addr, *args):
        cpu.reg_write(UC_ARM64_REG_SP, ctx+0x20000)
        cpu.reg_write(UC_ARM64_REG_LR, stop)
        for i, val in enumerate(args):
            cpu.reg_write(UC_ARM64_REG_X0+i, val)
        cpu.emu_start(addr, stop, count=100000)
        assert cpu.reg_read(UC_ARM64_REG_PC) == stop
        return cpu.reg_read(UC_ARM64_REG_X0)

    # Keep the real dispatch and page construction, stub out camera I/O and list painting.
    calls = []
    linked = birds = False
    own = int('bird_step' in symbols)           # the build has modules/bird-af, and with it one row more at the top
    setters = 'ext_cfg_apply_af_opt', 'ext_cfg_follow_subject', 'ext_cfg_apply_af_c2', 'ext_cfg_bird_af'

    def stub(uc, addr, size, name):
        if name == 'ext_cfg_snapshot':
            snapshot = uc.reg_read(UC_ARM64_REG_X0)
            uc.mem_write(snapshot, bytes(840))
            put(snapshot+776, 'I', int(linked))
            put(snapshot+824, 'I', int(birds))
        calls.append((name, uc.reg_read(UC_ARM64_REG_X0), uc.reg_read(UC_ARM64_REG_X0+1)))
        uc.reg_write(UC_ARM64_REG_X0, 1)
        uc.reg_write(UC_ARM64_REG_PC, uc.reg_read(UC_ARM64_REG_LR))

    for name in ('ext_cfg_snapshot', *setters, 'render_view', 'widgets_lease', 'release_ui',
                 'z8_fp_photo_session', 'exit_lv', 'exit_playback', 'play_allowed'):
        addr = dict(exit_lv=0x403b1c1c, exit_playback=0x403b1bb0,
                    play_allowed=0x403ac964).get(name, symbols.get(name))
        assert addr, name
        cpu.hook_add(UC_HOOK_CODE, stub, name, begin=addr, end=addr)

    put(control+0x58, 'Q', ctx)
    put(ctx, 'I4xQIIII', 0x3155464e, page, 1, 1, 0, 12)
    put(ctx+64, 'IIII', 8, 0, 0, 3)
    put(page+80, 'Q', symbols['v71nf_ext_child_desc'])
    put(page+50, 'H', 1)
    lookup = 0x403db694
    for group in range(7):
        put(tables+8*group, 'Q', 0xa00000000+group*0x100000)
        assert call(lookup, group, 0x105d5) == read(tables+8*group, 8)+96*0x5d5
    assert call(lookup, 7, 1) == 0
    # Native help eligibility and localized text lookup on scrolled AF rows.
    desc = symbols['v71nf_ext_child_desc']
    layout, rows = read(desc+8, 8), read(desc+16, 8)
    assert read(layout+4*68+56) == 0x8e and read(layout+4*68) == 0x3d2
    cpu.hook_add(UC_HOOK_CODE, lambda uc, a, n, _: (
        uc.reg_write(UC_ARM64_REG_X0, 0), uc.reg_write(UC_ARM64_REG_PC, uc.reg_read(UC_ARM64_REG_LR))),
        begin=0x4038d658, end=0x4038d658)
    put(ctx+28, 'I', 10)
    put(ctx+76, 'I', 8)
    for index, phrase in ((2, '主体识别'), (3, '追焦场景'), (4, '追焦风格'), (5, '遮挡')):
        put(page+50, 'H', 1)
        index += own
        put(page+88, 'H', index-1)
        saved = bytes(cpu.mem_read(page, 96))
        row = rows+44*index
        assert call(0x403b41a8, page, read(row+24)) == 1
        call(0x4032e130, 8, read(row+4), action+32, action+40)
        assert phrase in cpu.mem_read(read(action+32, 8), read(action+40)).decode('utf-16le')
        assert saved == bytes(cpu.mem_read(page, 96))
    # Direction pad, OK and both touch activation paths must enforce the lock.
    put(ctx+36, 'I', 2)
    for linked in (True, False):
        for index in (3, 4):
            put(page+88, 'H', own+index-1)
            for event in (0x286, 0x28b, 0x29f, 0x2ae):
                calls.clear()
                put(action, 'QII', page, event, 0x68c)
                call(symbols['ext_menu_activate'], action)
                writes = [c for c in calls if c[0] == 'ext_cfg_apply_af_opt']
                assert len(writes) == int(index == 4 or not linked), (linked, index, event, calls)
    print('Scrolled AF help, locked scene and independent style passed')
    # Birds: the switches and the HD row stay, scene, style and stability do nothing.
    put(ctx+76, 'I', 9+own)
    rows = ['ext_cfg_apply_af_opt', 'ext_cfg_follow_subject', 'scene', 'style', 'coast', 'part', 'ext_cfg_apply_af_c2']
    for birds in (True, False):
        for index, name in enumerate(['ext_cfg_bird_af']*own + rows, 1):
            put(page+88, 'H', index-1)
            calls.clear()
            put(action, 'QII', page, 0x286, 0x68c)
            call(symbols['ext_menu_activate'], action)
            writes = [c[0] for c in calls if c[0] in setters]
            assert writes == ([name] if name in setters else [] if birds else ['ext_cfg_apply_af_opt']), (birds, name, calls)
    print('Rows of birds passed')
    put(page+88, 'H', 0)
    put(ctx+28, 'I', 12)
    put(ctx+76, 'I', 3)
    put(switch, 'I', 1)
    put(lever, 'I', 0)
    for event in (0x286, 0x28b, 0x29f, 0x2ae):
        calls.clear()
        put(action, 'QII', page, event, 0x68c)
        call(symbols['ext_menu_activate'], action)
        assert [c[0] for c in calls] == ['ext_cfg_snapshot'], calls
        target = read(action+12)
        assert 0 < target < 0x68c, f"FACE_NOTICE_PAGE {target:#x} must be < UI_STAY (0x68c)"
        assert call(lookup, 5, target) == read(tables+8*5, 8)+96*target
        dialog = call(lookup, 2, target)
        assert ctx < dialog < page and read(dialog+8, 8) == page
        desc = read(dialog+80, 8)
        assert read(desc) == 0x80000118 and read(desc+32, 2) == 1
        layout, row, events = [read(desc+i, 8) for i in (8, 16, 24)]
        for i in (0, 1, 2, 4):
            assert cpu.mem_read(layout+i*68, 68) == cpu.mem_read(0x43d6c200+i*68, 68)
        assert cpu.mem_read(row, 44) == cpu.mem_read(0x43d6c398, 44)
        call(0x4032e130, 8, read(layout+3*68), action+32, action+40)
        assert cpu.mem_read(read(action+32, 8), read(action+40)).decode('utf-16le') == '请切换至照片模式\n进行实时取景人脸注册'
        handlers = read(events, 8)
        for i in (4, 5, 6, 9, 10, 11, 13):
            put(action, 'QII', dialog, read(handlers+i*32), 0x68c)
            call(read(handlers+i*32+8, 8), action)
            assert read(action+12) == 0x5d5
            put(ctx+16, 'I', 0)
            call(symbols['ext_menu_entry'], page)
            assert read(ctx+28) == 12 and read(ctx+64) == 8
    put(switch, 'I', 0)
    put(lever, 'I', 1)
    calls.clear()
    put(action, 'QII', page, 0x28b, 0x68c)
    call(symbols['ext_menu_activate'], action)
    assert 0 < read(action+12) < 0x68c
    assert [c[0] for c in calls] == ['ext_cfg_snapshot'], calls
    put(lever, 'I', 0)
    for selected in (1, 2):
        calls.clear()
        put(page+50, 'H', selected)
        put(action, 'QII', page, 0x28b, 0x68c)
        call(symbols['ext_menu_activate'], action)
        assert ('z8_fp_photo_session', 0, 2-selected) in calls
        assert calls[-1][0] == ('exit_lv' if selected == 1 else 'exit_playback')
    print('Native notice, 4 activation paths, 7 dismissal paths and both photo sources passed')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    check(parser.parse_args().build)
