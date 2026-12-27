#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run modules/burst-focus through the call sites of the final MAIN, with mocked kernel calls.

    python3 -B tests/check_burst_focus_arm64.py <build directory>
"""
import argparse
from pathlib import Path
import struct
import subprocess

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_MEM_UNMAPPED
from unicorn import arm64_const as A

BASE = 0x40160000
STACK, FRAMES_AT = 0x20108000, 0x120
HALF, MODE, KIND, VIDEO, SUBJECT = 0xA03BD055C, 0xA03D47ADC, 0xA03D47AE4, 0xA03D7C94C, 0xA03D48520
CTRL, STANDBY, BIRD = 0xA1171B090, 0xA1171B050, 0xA1171D380
BUSY, MUTEX, STATE, STATE_END = 0xA037567D4, 0xA03751380, 0xA1171E880, 0xA1171E8C0
TASK_COUNT, TASK_PARTS = 0xA03870C40, 0xA038FD6F0 + 0xB0          # what the autofocus task is given
DETECTION, ARRIVAL, DONE, LINES = 0x410FA1BC, 0x40DABAA0, 0x40E2B594, 0x40DAEF80
CL, CH = 0, 1
KEPT = [A.UC_ARM64_REG_X18, *range(A.UC_ARM64_REG_X19, A.UC_ARM64_REG_X28 + 1), A.UC_ARM64_REG_X29, A.UC_ARM64_REG_SP]


class Camera:
    def __init__(self, build):
        self.sym = {}
        for line in subprocess.check_output(['llvm-nm', '--defined-only', str(build / 'stage1/payload.elf')], text=True).splitlines():
            value, _, name = line.split()
            self.sym[name] = int(value, 16)
        main = (build / 'main.main').read_bytes()
        self.cpu = cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        cpu.ctl_set_cpu_model(A.UC_CPU_ARM64_A53)
        cpu.mem_map(BASE, (len(main) + 4095) & ~4095)
        cpu.mem_write(BASE, main)
        cpu.mem_map(STACK - 0x8000, 0x10000)
        cpu.hook_add(UC_HOOK_MEM_UNMAPPED, self.unmapped)
        self.us, self.locked, self.events, self.state, self.inside = 5_000_000, False, 0, 0x206, None
        self.stock = {}
        for at, call in {0x40D2C674: self.lock, 0x40D2C660: self.unlock, 0x40D2BC8C: self.event, 0x410F9EC4: lambda *a: self.state,
                         0x40C7C778: self.reached('time'), 0x40E2BB00: self.reached('lines')}.items():
            cpu.hook_add(UC_HOOK_CODE, self.native, call, at, at)
        # the module's clock
        for at in range(0x40AE2000, 0x40AE3000, 4):
            w = struct.unpack_from('<I', main, at - BASE)[0]
            if w & ~31 == 0xD53BE040:                   # mrs Xt, cntvct_el0
                cpu.hook_add(UC_HOOK_CODE, self.clock, (w & 31, 24), at, at)
            if w & ~31 == 0xD53BE000:                   # mrs Xt, cntfrq_el0
                cpu.hook_add(UC_HOOK_CODE, self.clock, (w & 31, 0), at, at)
        self.poke(CTRL, 0x31464E5A)
        self.poke(HALF, 1)
        self.poke(MODE, 1)
        self.poke(KIND, CH)

    def unmapped(self, cpu, access, address, size, value, data):
        if not 0xA00000000 <= address < 0xB00000000:
            print(f'unexpected access {address:#x} at {cpu.reg_read(A.UC_ARM64_REG_PC):#x}')
            return False
        cpu.mem_map(address & ~0xFFFF, 0x10000)
        return True

    def clock(self, cpu, pc, size, what):
        reg, ticks = what
        cpu.reg_write(A.UC_ARM64_REG_X0 + reg, self.us * ticks if ticks else 24_000_000)
        cpu.reg_write(A.UC_ARM64_REG_PC, pc + 4)

    def native(self, cpu, pc, size, call):
        r = call(*(cpu.reg_read(A.UC_ARM64_REG_X0 + k) for k in range(2)))
        for k in range(1, 18):
            cpu.reg_write(A.UC_ARM64_REG_X0 + k, 0xDEAD0000 + k)      # what a call may destroy
        cpu.reg_write(A.UC_ARM64_REG_X0, r)
        cpu.reg_write(A.UC_ARM64_REG_PC, cpu.reg_read(A.UC_ARM64_REG_LR))

    def lock(self, mutex, _):
        assert mutex == MUTEX and not self.locked
        if self.inside:                                 # another task was faster
            other, self.inside = self.inside, None
            other()
        self.locked = True
        return 1

    def unlock(self, mutex, _):
        assert mutex == MUTEX and self.locked
        self.locked = False
        return 0

    def event(self, flag, bits):
        assert (flag, bits) == (0xA038FD790, 1) and not self.locked
        self.events += 1
        return 0

    def reached(self, name):
        def call(*_):
            self.stock[name] = [self.cpu.reg_read(A.UC_ARM64_REG_X0 + k) for k in range(16)]
            return 0
        return call

    def write(self, at, data):
        try:
            self.cpu.mem_write(at, data)
        except Exception:
            self.cpu.mem_map(at & ~0xFFFF, 0x10000)
            self.cpu.mem_write(at, data)

    def poke(self, at, v):
        self.write(at, struct.pack('<I', v))

    def peek(self, at, fmt='<I'):
        return struct.unpack(fmt, self.cpu.mem_read(at, struct.calcsize(fmt)))[0]

    def run(self, site, x0=0, x21=0):
        """The branch at `site`, as the stock code reaches it."""
        w, stop = self.peek(site), site + 4
        cpu = self.cpu
        args = [x0, *range(0x1001, 0x1010)]
        for k, v in enumerate(args):
            cpu.reg_write(A.UC_ARM64_REG_X0 + k, v)
        for k, r in enumerate(KEPT[:-2]):
            cpu.reg_write(r, 0x7700 + k)
        cpu.reg_write(A.UC_ARM64_REG_X21, x21)
        cpu.reg_write(A.UC_ARM64_REG_X29, 0x7800)
        cpu.reg_write(A.UC_ARM64_REG_SP, STACK)
        if w >> 26 == 5:                                # a tail call returns to the caller of its function
            stop = 0x40E2B9FC                           # any address of the image that is not run
            cpu.reg_write(A.UC_ARM64_REG_LR, stop)
        kept = [cpu.reg_read(r) for r in KEPT]
        cpu.emu_start(site, stop, count=4000)
        assert cpu.reg_read(A.UC_ARM64_REG_PC) == stop, hex(cpu.reg_read(A.UC_ARM64_REG_PC))
        assert [cpu.reg_read(r) for r in KEPT] == kept and not self.locked
        return args, cpu.reg_read(A.UC_ARM64_REG_X0)

    # ---- what the camera does ----
    def detect(self, state):
        self.state = state
        return self.run(DETECTION, 0xA00100000)[1]

    def arrive(self, *parts):
        """A frame; True: the caller gives it to the task."""
        self.write(STACK + FRAMES_AT, struct.pack(f'<{len(parts)}Q', *parts))
        busy = self.run(ARRIVAL, x21=0xABC0000 | len(parts))[1]
        if not busy:
            self.poke(BUSY, 1)
        return not busy

    def lines(self):
        args, _ = self.run(LINES, 0x55)
        assert self.stock.pop('lines') == args

    def done(self):
        """End of a round; the parts that the task is given, or None."""
        self.poke(BUSY, 0)
        return self.asleep()

    def asleep(self):
        before = self.events
        args, _ = self.run(DONE, STACK + 0x10)
        assert self.stock.pop('time') == args
        if self.events == before:
            return None
        assert self.events == before + 1 and self.peek(BUSY) == 1
        return tuple(self.peek(TASK_PARTS + 8 * k, '<Q') for k in range(self.peek(TASK_COUNT, '<H')))


def bird_leads(c, on):
    mem, now = 0xA20000000, c.us // 1000
    c.write(mem, bytes(0x1000))
    c.poke(SUBJECT, 5)
    # struct bird_target: { seq, run, beat, ... }; its place is read from the code that uses it
    c.write(mem, struct.pack('<1024I', *[now if on else 0] * 1024))
    c.write(BIRD, struct.pack('<IIQ', 0x31464142, 0, mem))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('build', type=Path)
    build = ap.parse_args().build
    new = lambda: Camera(build)

    # detection
    c = new()
    for state in range(0x200, 0x222):
        assert c.detect(state) == (0x208 if state in (0x206, 0x20B, 0x20C) else state)

    # everything that leaves the camera stock
    def quiet(c, why):
        c.poke(BUSY, 2)
        assert c.detect(0x206) == 0x206, why
        assert not c.arrive(0xA1000) and c.done() is None, why
        assert c.arrive(0xA2000), why

    for at, value, why in ((HALF, 0, 'released'), (MODE, 0, 'S'), (KIND, 3, 'C30'), (KIND, 4, 'C120'), (KIND, 5, 'C60'), (KIND, 6, 'C15'),
                           (VIDEO, 1, 'video'), (CTRL, 0, 'cards not searched yet'), (CTRL + 8, 1, 'SAFE.FLAG'), (STANDBY, 1, 'standby')):
        c = new()
        c.poke(at, value)
        quiet(c, why)
    if 'z8_bird_hits' in c.sym:
        c = new()
        for on in (True, False):                        # with and without its files: the same
            bird_leads(c, on)
            assert c.detect(0x206) == 0x208, 'bird-af'
            c.poke(BUSY, 1)
            assert not c.arrive(0xA1000) and c.done() == (0xA1000,), 'bird-af'
    c = new()
    c.poke(KIND, CL)
    assert c.detect(0x206) == 0x208, 'CL'

    # a dropped frame comes back, once
    c = new()
    c.lines(); assert c.arrive(0xA1000, 0xA1008) and c.done() is None
    assert c.arrive(0xA1000)
    c.us += 8300; c.lines(); assert not c.arrive(0xA2000, 0xA2008)
    c.us += 3000; assert c.done() == (0xA2000, 0xA2008) and c.done() is None
    for n in (1, 3, 4):                                 # up to four parts
        parts = tuple(0xB0000 + 8 * k for k in range(n))
        c.poke(BUSY, 1); assert not c.arrive(*parts)
        assert c.done() == parts
    c.poke(BUSY, 1); assert not c.arrive(1, 2, 3, 4, 5) and c.done() is None
    # the newest one counts
    c.poke(BUSY, 1); c.arrive(0xA3000); c.arrive(0xA4000); assert c.done() == (0xA4000,)
    # a newer one went the stock way
    c.poke(BUSY, 1); c.arrive(0xA5000); c.poke(BUSY, 0); assert c.arrive(0xA6000) and c.done() is None
    # the camera has given the task one already
    c.poke(BUSY, 1); c.arrive(0xA5000); assert c.asleep() is None and c.done() == (0xA5000,)
    # too old, and its lines gone; lines that begin just after the frame are its own
    c.poke(BUSY, 1); c.arrive(0xA5000); c.us += 7000; assert c.done() is None and c.done() is None
    c.poke(BUSY, 1); c.arrive(0xA5000); c.us += 2000; c.lines(); assert c.done() is None
    c.poke(BUSY, 1); c.arrive(0xA5000); c.us += 200; c.lines(); assert c.done() == (0xA5000,)
    # released meanwhile, pressed again later
    c.poke(BUSY, 1); c.arrive(0xA5000); c.poke(HALF, 0); assert c.done() is None
    c.us += 3_000_000; c.poke(HALF, 1); assert c.done() is None
    # the clock of 32 bits runs over
    c.us = (1 << 32) - 1000; c.lines(); c.poke(BUSY, 1); c.arrive(0xA7000); c.us += 2000; assert c.done() == (0xA7000,)

    # two tasks at once: the other is through just before the lock
    c = new()
    c.lines(); c.poke(BUSY, 1); assert not c.arrive(0xA1000)
    c.poke(BUSY, 0)
    c.inside = lambda: (c.poke(STATE, 0), c.poke(BUSY, 1))         # the sensor's task gives a newer frame
    assert c.asleep() is None and c.peek(BUSY) == 1
    c = new()
    c.inside = lambda: c.poke(BUSY, 1)                             # the autofocus task has just taken the waiting one
    assert not c.arrive(0xA2000) and c.done() == (0xA2000,)

    print(f'burst-focus: detection, waiting frames and all stock cases pass ({build.name})')


if __name__ == '__main__':
    main()
