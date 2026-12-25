#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run half-presses in C20 through the final MAIN: the module's hooks and the stock
still-pipeline engine, ready function and abort check, with mocked kernel calls.

    python3 -B tests/check_c20_precapture_arm64.py <build directory> [--seconds 3600]
"""
import argparse
from pathlib import Path
import random
import struct
import subprocess
import sys

from unicorn import (Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_MEM_UNMAPPED)
from unicorn import arm64_const as A

BASE = 0x40160000
STOP, FINISHED = 0x30000000, 0x30000800
STACK, ENGINE, TABLE, JOBS = 0x20100000, 0x21000000, 0x21010000, 0xA50000000
STATE, STAMPS, CTRL = 0xA1171D080, 0xA1171D3A0, 0xA1171B090
LINES, CONTACTS, CSC_FULL, CSC_HALF = 0x0D15100C, 0xA0320169C, 0xA03BD0560, 0xA03BD055C
SAVED, TIMER = 0xA03D732A5, 0xA032B4860 + 0x2E * 32
HALF, FULL = 0x3B, 0x3C
MS = 24000                                              # cntvct ticks
PRE = {1: 300, 2: 500, 3: 1000}
JOB_SIZE, JOB_COUNT = 0x4000, 200                       # a job's memory is used again, as in the camera


class Camera:
    def __init__(self, build, pre):
        self.sym = {}
        nm = subprocess.check_output(['llvm-nm', '--defined-only', str(build / 'stage1/payload.elf')], text=True)
        for line in nm.splitlines():
            value, _, name = line.split()
            self.sym[name] = int(value, 16)
        main = (build / 'main.main').read_bytes()
        self.cpu = cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        cpu.ctl_set_cpu_model(A.UC_CPU_ARM64_A53)
        cpu.mem_map(BASE, (len(main) + 4095) & ~4095)
        cpu.mem_write(BASE, main)
        cpu.mem_map(STACK - 0x10000, 0x20000)
        cpu.mem_map(STOP, 4096)
        cpu.hook_add(UC_HOOK_MEM_UNMAPPED, self.unmapped)
        cpu.reg_write(A.UC_ARM64_REG_CPACR_EL1, 3 << 20)
        self.pre, self.time, self.events, self.lines, self.timer, self.calls = pre, 0x7000000000, 0, [], False, 0
        self.developed, self.dropped, self.registered, self.work = [], [], {}, []
        self.mode, self.kind = 1, 1
        lo = self.sym['c20_chosen']
        code = main[lo - BASE:lo - BASE + 0x2000]
        for at in range(0, len(code), 4):
            w = struct.unpack_from('<I', code, at)[0]
            if w & ~31 == 0xD53BE040:                   # mrs Xt, cntvct_el0
                cpu.hook_add(UC_HOOK_CODE, self.clock, w & 31, lo + at, lo + at)
        for at, call in {
            0x40D2C674: lambda *a: 0, 0x40D2C660: lambda *a: 0,              # mutex
            0x40D2BC8C: self.set_event, 0x403D7084: self.start_timer, 0x40FD9350: self.line,
            0x41012C84: self.setting, 0x40D17514: self.queue_stage, FINISHED: self.finished,
            0x40D162B0: lambda *a: 1, 0x40D15E2C: lambda *a: 1,              # hardware units are free
        }.items():
            cpu.hook_add(UC_HOOK_CODE, self.native, call, at, at)
        # An engine with empty lists, and a pipeline of two stages: an empty one, and the
        # stock one in front of the development.
        self.write(ENGINE, bytes(0x600))
        for at in [*range(0x58, 0x58 + 11 * 24, 24), *range(0x160, 0x160 + 11 * 24, 24), *range(0x370, 0x370 + 12 * 24, 24)]:
            self.call(0x40C7A888, ENGINE + at)
        self.write(TABLE, bytes(0x1000) + struct.pack('<20Q', 1, 0, 0, 0, 0, 0, 0, 0, 0, 1,
                                                      1, 0, 0, 0, 0x40EA97C4, 0, 0, 0, 0, 0))
        self.write(TABLE, struct.pack('<2Q', TABLE + 0x1000, TABLE + 0x1050))
        self.poke(LINES, 0)
        self.write(SAVED, bytes([0xC0]))                # C20 chosen
        self.half = self.full = 0

    def unmapped(self, cpu, access, address, size, value, data):
        if not (0xA00000000 <= address < 0xB00000000 or 0x0D000000 <= address < 0x0E000000 or 0x21000000 <= address < 0x22000000):
            print(f'unexpected access {address:#x} at {cpu.reg_read(A.UC_ARM64_REG_PC):#x}', file=sys.stderr)
            return False
        cpu.mem_map(address & ~0xFFFF, 0x10000)
        return True

    def clock(self, cpu, pc, size, reg):
        cpu.reg_write(A.UC_ARM64_REG_X0 + reg if reg < 29 else A.UC_ARM64_REG_X29, self.time)
        cpu.reg_write(A.UC_ARM64_REG_PC, pc + 4)

    def native(self, cpu, pc, size, call):
        r = call(*(cpu.reg_read(A.UC_ARM64_REG_X0 + k) for k in range(3)))
        cpu.reg_write(A.UC_ARM64_REG_X0, r)
        for k in range(1, 16):
            cpu.reg_write(A.UC_ARM64_REG_X0 + k, 0xDEAD0000 + k)      # what a call may destroy
        cpu.reg_write(A.UC_ARM64_REG_PC, cpu.reg_read(A.UC_ARM64_REG_LR))

    def ensure(self, at, size):
        for page in range(at & ~0xFFFF, at + size, 0x10000):
            try:
                self.cpu.mem_read(page, 1)
            except Exception:
                self.cpu.mem_map(page, 0x10000)

    def write(self, at, data):
        self.ensure(at, len(data))
        self.cpu.mem_write(at, data)

    def poke(self, at, value): self.write(at, struct.pack('<I', value))

    def peek(self, at):
        self.ensure(at, 4)
        return struct.unpack('<I', self.cpu.mem_read(at, 4))[0]

    def call(self, at, *args):
        cpu = self.cpu
        keep = {A.UC_ARM64_REG_X18: 0x1818, **{A.UC_ARM64_REG_X19 + k: 0x1900 + k for k in range(10)}}
        for reg, value in keep.items():
            cpu.reg_write(reg, value)
        for k, value in enumerate(args):
            cpu.reg_write(A.UC_ARM64_REG_X0 + k, value)
        cpu.reg_write(A.UC_ARM64_REG_SP, STACK)
        cpu.reg_write(A.UC_ARM64_REG_LR, STOP)
        self.calls += 1
        cpu.emu_start(at, STOP, count=3000000)
        assert cpu.reg_read(A.UC_ARM64_REG_PC) == STOP, f'{at:#x} did not return'
        assert cpu.reg_read(A.UC_ARM64_REG_SP) == STACK
        for reg, value in keep.items():
            assert cpu.reg_read(reg) == value, 'a kept register has changed'
        return cpu.reg_read(A.UC_ARM64_REG_X0)

    # ---- stock calls ----
    def set_event(self, flag, bits, _):
        assert flag == ENGINE + 0x38 and bits & 0xFFFFFFFF == 1
        self.events += 1
        return 0

    def start_timer(self, slot, ms, callback):
        assert (slot & 0xFF, ms & 0xFFFF, callback) == (0x2E, 50, self.sym['c20_tick_entry'])
        self.timer = True
        self.write(TIMER, b'\1')
        return 1

    def line(self, pin, level, _):
        self.lines.append((pin & 0xFF, level & 1))
        self.poke(CSC_HALF if pin & 0xFF == HALF else CSC_FULL, level & 1)
        return 0

    def setting(self, ident, _a, _b):
        return {0x06000108: self.mode, 0x0600010A: self.kind, 0x02001C11: self.pre}[ident & 0xFFFFFFFF]

    def queue_stage(self, resource, item, _):
        self.work.append(item)
        return 0

    def finished(self, event, job, _):
        assert event == 0x430D0001
        ctx = struct.unpack('<Q', self.cpu.mem_read(job, 8))[0]
        photo = self.registered.pop(ctx)
        (self.dropped if self.cpu.mem_read(ctx + 4, 1)[0] else self.developed).append(photo)
        return 0

    # ---- the camera ----
    def event(self, ident):
        # The stock handler behind ours is not run: stop at its first instruction.
        cpu = self.cpu
        cpu.reg_write(A.UC_ARM64_REG_X0, ident)
        cpu.reg_write(A.UC_ARM64_REG_SP, STACK)
        cpu.reg_write(A.UC_ARM64_REG_LR, STOP)
        cpu.emu_start(self.sym['c20_event_entry'], 0x40FA884C, count=3000000)
        assert cpu.reg_read(A.UC_ARM64_REG_PC) == 0x40FA884C and cpu.reg_read(A.UC_ARM64_REG_X0) == ident

    def half_line(self, level):
        self.half = level
        self.poke(LINES, level << 4)
        self.poke(CONTACTS, level << 31)
        before = self.peek(CSC_HALF)
        self.call(self.sym['c20_line_entry'], HALF, level)
        if level and not before:
            self.event(0x0408001A)

    def full_line(self, level):
        self.full = level
        self.call(self.sym['c20_line_entry'], FULL, level)

    def tick(self):
        if self.timer:
            self.timer = False
            self.write(TIMER, b'\0')
            self.call(self.sym['c20_tick_entry'])

    def engine(self):
        """The engine and its workers until they sleep.  Returns the rounds it took."""
        rounds = 0
        while self.events or self.work:
            if self.work:                               # a worker has done the steps of a stage
                item = self.work.pop(0)
                done, job, code = (*struct.unpack('<Q16xQ', self.cpu.mem_read(item + 0x18, 32)), self.peek(item + 0x3C))
                self.call(done, code, job)
            else:
                self.events = 0
                self.call(0x40D16D30, ENGINE, 0)
            rounds += 1
            assert rounds < 50, 'the engine spins'
        return rounds

    def shoot(self, number, photo):
        base = JOBS + number % JOB_COUNT * JOB_SIZE
        ctx, record, info = base + 0x800, base + 0xA00, base + 0x1800
        assert ctx not in self.registered, 'more photos under way than the camera has memory for'
        self.write(base, struct.pack('<2Q', ctx, TABLE) + bytes(0x7F0))
        self.write(base + 0x4E0, struct.pack('<Q', FINISHED))
        self.write(ctx, struct.pack('<4Q', 0, ENGINE, 0, record) + bytes(0x100))
        self.write(record, bytes(0xA00))
        self.write(info, bytes(0x2700))
        self.write(record + 0x790, struct.pack('<Q', info))
        self.registered[ctx] = photo
        self.call(self.sym['c20_submit_entry'], base)


def half_press(cam, seconds, presses, seed=1, first=0):
    """Photos every 50 ms; `presses` = [(ms down, ms up)].  Returns what the photos had to become."""
    rng, start, n, most, rounds = random.Random(seed), cam.time, first, 0, 0
    at = lambda ms: start + int(ms * MS)
    todo = [(at(d), 1) for d, _ in presses] + [(at(u), 0) for _, u in presses]
    todo += [(at(ms), 2) for ms in range(80, seconds * 1000, 50)]
    todo += [(at(ms + rng.uniform(0, 8)), 3) for ms in range(50, seconds * 1000 + 3500, 50)]
    todo += [(at(seconds * 1000), 4)]
    cam.half_line(1)
    assert cam.lines[-1] == (FULL, 1), 'the burst has not started'
    shots = []
    for cam.time, what in sorted(todo):
        if what < 2: cam.full_line(what)
        elif what == 2:
            shots.append((n, cam.time / MS - 75))
            cam.shoot(n, n)
            n += 1
        elif what == 3: cam.tick()
        else: cam.half_line(0)
        r = cam.engine()
        rounds += r
        most = max(most, len(cam.registered))
    pre = PRE[cam.pre]
    want = {k for k, t in shots if any(at(d) / MS - pre <= t < at(u) / MS for d, u in presses)}
    return {k for k, _ in shots}, want, most, rounds


def check(build, seconds):
    for pre in PRE:
        cam = Camera(build, pre)
        everything, want, most, rounds = half_press(cam, seconds if pre == 2 else 60, [])
        assert not want and set(cam.dropped) == everything and not cam.developed and not cam.registered
        assert most <= (PRE[pre] - 75) / 50 + 2, most
        assert rounds < 5 * len(everything), 'the engine is asked too often'
        assert cam.lines[-2:] == [(FULL, 0), (HALF, 0)], cam.lines
        assert not cam.timer, 'the tick outlives the session'
        print(f'd3 {PRE[pre]} ms: {len(everything)} photos of a half-press dropped before the image processing, '
              f'{most} waiting at most, {rounds / len(everything):.1f} engine rounds per photo')

        rng = random.Random(pre)
        first = max(everything) + 1
        for seed in range(6):
            cam.time += rng.randrange(1000, 90000) * MS
            cam.developed.clear(); cam.dropped.clear()
            presses, ms = [], rng.randrange(100, 4000)
            while ms < 19000:
                up = ms + rng.randrange(30, 3000)
                presses.append((ms, min(up, 19900)))
                ms = up + rng.randrange(150, 4000)
            everything, want, most, _ = half_press(cam, 20, presses, seed, first)
            first = max(everything) + 1
            assert cam.developed == sorted(want), 'wrong photos, or out of order'
            assert cam.dropped == sorted(everything - want) and not cam.registered
        print(f'd3 {PRE[pre]} ms: 6 half-presses with full presses kept the right photos, in order')

    # CH, C20 without d3, and SAFE.FLAG: no session, the pipeline is stock.
    for name, setup in (('CH', lambda c: c.write(SAVED, bytes([0x80]))), ('d3 off', lambda c: setattr(c, 'pre', 0)),
                        ('SAFE.FLAG', lambda c: c.write(CTRL, struct.pack('<4I', 0x31464E5A, 3, 1, 2)))):
        cam = Camera(build, 2)
        setup(cam)
        cam.half_line(1)
        cam.full_line(1)
        for k in range(20):
            cam.time += 50 * MS
            cam.shoot(k, k)
            cam.engine()
        cam.full_line(0)
        cam.half_line(0)
        assert cam.lines == [(HALF, 1), (FULL, 1), (FULL, 0), (HALF, 0)] and not cam.timer
        assert cam.developed == list(range(20)) and not cam.dropped
        print(f'{name}: stock lines, 20 photos developed at once')

    # Photos submitted late, after the release, are dropped too; after the next press they are new ones.
    cam = Camera(build, 2)
    half_press(cam, 5, [])
    end = struct.unpack('<Q', cam.cpu.mem_read(STATE + 0x20, 8))[0] * 16
    first = len(cam.dropped)
    cam.dropped.clear()
    for k, ms in enumerate((100, 700, 1500)):
        cam.time = end + ms * MS
        cam.shoot(first + k, k)
        cam.engine()
    assert cam.dropped == [0, 1, 2] and not cam.developed and not cam.registered
    cam.pre = 0
    cam.half_line(1)
    cam.full_line(1)
    cam.shoot(first + 3, 3)
    cam.engine()
    assert cam.developed == [3] and not cam.registered
    print('photos submitted after the release: dropped until the next press')

    # Bouncing half-press line with the contact closed: the session goes on; a dead tick ends it.
    cam = Camera(build, 2)
    cam.half_line(1)
    cam.poke(LINES, 0)
    cam.call(cam.sym['c20_line_entry'], HALF, 0)
    for _ in range(6):
        cam.time += 50 * MS
        cam.tick()
    assert cam.lines == [(HALF, 1), (FULL, 1)]
    cam.time += 2500 * MS
    cam.full_line(1)
    assert cam.lines == [(HALF, 1), (FULL, 1), (FULL, 0), (HALF, 0), (FULL, 1)]
    # The counter starts again after a standby: the old state is not taken for ours.
    cam = Camera(build, 2)
    cam.half_line(1)
    cam.time = 1000 * MS
    cam.poke(CSC_FULL, 0); cam.poke(CSC_HALF, 0)
    cam.lines.clear()
    half_press(cam, 10, [(5000, 6000)])
    assert len(cam.developed) == 30 and not cam.registered
    print('bounce, lost tick, standby: ok')


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('build', type=Path)
    ap.add_argument('--seconds', type=int, default=120, help='length of the long half-press')
    args = ap.parse_args()
    check(args.build, args.seconds)
