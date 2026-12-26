#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run half-presses in CL and CH through the final MAIN: the module's hooks and the stock
still-pipeline engine, ready function and abort check, with mocked kernel calls.

    python3 -B tests/check_burst_precapture_arm64.py <build directory> [--seconds 3600]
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
TIMER = 0xA032B4860 + 0x2E * 32
VIEW, PAGES, PLAYBACK = 0xA032280C8, 0xA032B5160, 0xA03F31A6C
LIVE_VIEW, I_MENU = 0x5D7, 0x5D8                        # pages
STOCK, BURST = [(0x3B, 1)], [(0x3B, 1), (0x3C, 1)]      # the lines after a half-press
HALF, FULL = 0x3B, 0x3C
MS = 24000                                              # cntvct ticks
D3 = {1: 300, 2: 500, 3: 1000}
JOB_SIZE, JOB_COUNT = 0x4000, 200                       # a job's memory is used again, as in the camera


class Camera:
    def __init__(self, build, pre, speed=20, kind=1):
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
        self.speed, self.frame = speed, 1000 // speed
        self.settings = {0x2200: 1, 0x06000108: 1, 0x0600010A: kind, 0x02001C11: pre, 0x040021BE: speed - 1, 0x06000305: 0,
                         0x04002B01: 0, 0x212B: 0, 0x0700050E: 0, 0x07000685: 0, 0x06006200: 0, 0x06001722: 200}
        self.shutter = (24, 240)                        # 1/1000 s
        self.settings_hook = None
        lo = 0x40AE0000
        code = main[lo - BASE:lo - BASE + 0x2000]
        for at in range(0, len(code), 4):
            w = struct.unpack_from('<I', code, at)[0]
            if w & ~31 == 0xD53BE040:                   # mrs Xt, cntvct_el0
                cpu.hook_add(UC_HOOK_CODE, self.clock, w & 31, lo + at, lo + at)
        for at, call in {
            0x40D2C674: lambda *a: 0, 0x40D2C660: lambda *a: 0,              # mutex
            0x40D2BC8C: self.set_event, 0x403D7084: self.start_timer, 0x40FD9350: self.line,
            0x41012C84: lambda *a: (self.settings_hook or self.setting)(*a), 0x41012D68: self.block, 0x40D17514: self.queue_stage, FINISHED: self.finished,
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
        self.half = self.full = 0
        self.write(CTRL, struct.pack('<4I', 0x31464E5A, 2, 0, 0))            # cards searched, no SAFE.FLAG
        self.write(VIEW, struct.pack('<Q', 0xA02842828))
        self.write(PAGES, struct.pack('<Q', 0xA02850000))                    # the stack of pages, one deep
        self.write(0xA02850000, struct.pack('<I4xI4xQ', 8, 1, 0xA02850100))
        self.write(0xA02850100, struct.pack('<Q', 0xA02850200))
        self.screen()

    def screen(self, view=3, page=LIVE_VIEW, ready=1, playback=0):
        self.poke(0xA02842828 + 0x54, view)
        self.poke(0xA02842828 + 0xD0, ready)
        self.poke(0xA02850200, page << 16)
        self.poke(PLAYBACK, playback)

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
        assert (slot & 0xFF, ms & 0xFFFF, callback) == (0x2E, 50, self.sym['bp_tick_entry'])
        self.timer = True
        self.write(TIMER, b'\1')
        return 1

    def line(self, pin, level, _):
        self.lines.append((pin & 0xFF, level & 1))
        self.poke(CSC_HALF if pin & 0xFF == HALF else CSC_FULL, level & 1)
        return 0

    def setting(self, ident, _a, _b):
        return self.settings[ident & 0xFFFFFFFF]

    def block(self, ident, to, size):
        assert (ident & 0xFFFFFFFF, size & 0xFFFFFFFF) == (0x2108, 8)
        self.write(to, struct.pack('<2i', *self.shutter))
        return 0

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
        cpu.emu_start(self.sym['bp_event_entry'], 0x40FA884C, count=3000000)
        assert cpu.reg_read(A.UC_ARM64_REG_PC) == 0x40FA884C and cpu.reg_read(A.UC_ARM64_REG_X0) == ident

    def half_line(self, level):
        self.half = level
        self.poke(LINES, level << 4)
        self.poke(CONTACTS, level << 31)
        before = self.peek(CSC_HALF)
        self.call(self.sym['bp_line_entry'], HALF, level)
        if level and not before:
            self.event(0x0408001A)

    def full_line(self, level):
        self.full = level
        self.call(self.sym['bp_line_entry'], FULL, level)

    def tick(self):
        if self.timer:
            self.timer = False
            self.write(TIMER, b'\0')
            self.call(self.sym['bp_tick_entry'])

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
        self.call(self.sym['bp_submit_entry'], base)


def window(cam):
    pre = 500 if cam.speed > 15 and D3[cam.pre] == 1000 else D3[cam.pre]
    return max(pre, cam.frame + 50)


def half_press(cam, seconds, presses, seed=1, first=0):
    """Photos at the camera's speed; `presses` = [(ms down, ms up)].  Returns what the photos had to become."""
    rng, start, n, most, rounds = random.Random(seed), cam.time, first, 0, 0
    at = lambda ms: start + int(ms * MS)
    todo = [(at(d), 1) for d, _ in presses] + [(at(u), 0) for _, u in presses]
    todo += [(at(ms), 2) for ms in range(80, seconds * 1000, cam.frame)]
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
    pre = window(cam)
    want = {k for k, t in shots if any(at(d) / MS - pre <= t < at(u) / MS + 1 for d, u in presses)}
    return {k for k, _ in shots}, want, most, rounds


def long_and_short(build, seconds, d3, speed, kind):
    cam = Camera(build, d3, speed, kind)
    pre, name = window(cam), f"{('CL', 'CH')[kind]} {speed}/s, d3 {D3[d3]} ms"
    everything, want, most, rounds = half_press(cam, seconds, [])
    assert not want and set(cam.dropped) == everything and not cam.developed and not cam.registered
    assert most <= pre / cam.frame + 2 and most <= 17, most
    assert rounds < 5 * len(everything) + 25 * seconds, 'the engine is asked too often'
    assert cam.lines[-2:] == [(FULL, 0), (HALF, 0)], cam.lines
    assert not cam.timer, 'the tick outlives the session'
    print(f'{name}: {pre} ms are kept; {len(everything)} photos of a half-press dropped before the image processing, '
          f'{most} waiting at most, {rounds / len(everything):.1f} engine rounds per photo')

    rng = random.Random(d3)
    first = max(everything) + 1
    for seed in range(4):
        cam.time += rng.randrange(1000, 90000) * MS
        cam.developed.clear(); cam.dropped.clear()
        presses, ms = [], rng.randrange(1200, 4000)
        while ms < 19000:
            up = ms + rng.randrange(30, 3000)
            presses.append((ms, min(up, 19900)))
            ms = up + rng.randrange(150, 4000)
        everything, want, most, _ = half_press(cam, 20, presses, seed, first)
        first = max(everything) + 1
        assert want and cam.developed == sorted(want), 'wrong photos, or out of order'
        assert cam.dropped == sorted(everything - want) and not cam.registered


def run(cam, ms):
    for _ in range(ms // 50):
        cam.time += 50 * MS
        cam.tick()


def started(cam, ms):
    """Holds the half-press for up to `ms`; the time after which the burst has started, or None."""
    for at in range(0, ms + 1, 50):
        if at:
            run(cam, 50)
        if cam.lines != STOCK:
            assert cam.lines == BURST, cam.lines
            return at
    return None


def release(cam):
    cam.half_line(0)
    run(cam, 3000)
    assert cam.lines[-2:] in ([(FULL, 0), (HALF, 0)], [(HALF, 1), (HALF, 0)]) and not cam.timer
    cam.lines.clear()


def contact(build):
    """The half-press line falls, but its contact opens later than any normal release."""
    for held in (200, 1000, 20000):
        cam = Camera(build, 2)
        cam.half_line(1)
        cam.poke(LINES, 0)
        cam.call(cam.sym['bp_line_entry'], HALF, 0)
        run(cam, held)
        assert cam.lines == BURST                       # contact still closed: not a release
        cam.poke(CONTACTS, 0)
        run(cam, 100)
        assert cam.lines == BURST + [(FULL, 0), (HALF, 0)], cam.lines
        run(cam, 3000)
        assert not cam.timer
    # The line falls while the session is starting: its interrupt still finds no session.
    cam = Camera(build, 2)
    reads = []
    def falls(ident, *a):
        reads.append(ident & 0xFFFFFFFF)
        if reads.count(0x040021BE) == 2 and reads[-1] == 0x040021BE:         # the look of start(), behind its check of the line
            cam.poke(LINES, 0)
            cam.poke(CONTACTS, 0)
            cam.line(HALF, 0, 0)
        return cam.setting(ident, *a)
    cam.settings_hook = falls
    cam.half_line(1)
    run(cam, 3000)
    assert cam.lines == [(HALF, 1), (HALF, 0), (FULL, 1), (FULL, 0), (HALF, 0)] and not cam.timer, cam.lines
    print('a release without its edge, or with a late contact, ends the session')


def shutter(build):
    """The limit at 20 frames per second, and an exposure that is unknown or changes."""
    for value in (72, 96, 104, 108, 112, 119, 120, 240):    # 1/8, 1/16, 1/20, 1/22, 1/25, 1/30, 1/30, 1/1000 s
        cam = Camera(build, 3)
        cam.shutter = (24, value)
        assert cam.call(cam.sym['bp_pre_ms'], 0) == 500, value
        _, _, most, _ = half_press(cam, 5, [])
        assert most <= 12, (value, most)
    for unmetered in ((0, 0), (0, 112)):
        cam = Camera(build, 3)
        cam.shutter = unmetered
        cam.half_line(1)
        assert started(cam, 600) is None and cam.call(cam.sym['bp_pre_ms'], 0) == 0
        cam.shutter = (24, 240)
        assert started(cam, 600) is not None
        release(cam)
        cam.shutter = unmetered
        cam.half_line(1)
        run(cam, 300)
        cam.shutter = (24, 48)                          # 1/4 s
        assert started(cam, 3000) is None
        release(cam)
    # It gets dark during the half-press: the last exposure of a press is still kept.
    cam = Camera(build, 2, 8)
    cam.half_line(1)
    run(cam, 1000)
    cam.shutter = (24, 72)
    run(cam, 100)
    cam.full_line(1)
    run(cam, 100)
    cam.full_line(0)
    cam.time += 100 * MS                                # its exposure began 25 ms before the release or earlier
    cam.tick(); cam.shoot(0, 0); cam.engine()
    cam.time += 150 * MS
    cam.tick(); cam.shoot(1, 1); cam.engine()
    run(cam, 600)
    cam.engine()
    assert cam.developed == [0] and cam.dropped == [1], (cam.developed, cam.dropped)
    print('0.5 s at 20 frames per second for every shutter speed; nothing starts before the exposure is metered')


def screens(build):
    """What a half-press closes: an overlay on the live view, the review of a photo, a view that changes."""
    def begin(**screen):
        cam = Camera(build, 2)
        cam.screen(**screen)
        cam.half_line(1)
        return cam
    cam = begin(page=I_MENU)
    assert started(cam, 50) is None
    cam.screen()
    assert started(cam, 1000) == 350
    assert started(begin(page=0x123), 1000) == 400       # an overlay that stays: the live view runs behind it
    for screen in ({'view': 2, 'page': 0}, {'view': 0, 'ready': 4}, {'view': 3, 'ready': 4}):
        cam = begin(**screen)
        assert started(cam, 300) is None
        cam.screen()
        assert started(cam, 1000) == 350 or started(cam, 0) == 0, screen
        assert 1000 <= started(begin(**screen), 2000) <= 1450, screen     # never without end
    for screen in ({'view': 1}, {'view': 2, 'playback': 1}):
        assert started(begin(**screen), 5000) is None, screen
    cam = begin(page=I_MENU)                             # a full press in between is the stock one
    cam.full_line(1)
    run(cam, 1000)
    assert cam.lines == BURST and cam.peek(STATE) == 0
    print('i menu, overlays, review: the burst waits for the live view')


def power_on(build):
    """Until the cards have been searched for SAFE.FLAG nothing starts; the half-press may be held meanwhile."""
    for safe in (0, 1):
        cam = Camera(build, 2)
        cam.write(CTRL, bytes(16))
        assert cam.call(cam.sym['bp_pre_ms'], 0) == 0
        cam.half_line(1)
        assert started(cam, 2000) is None
        cam.write(CTRL, struct.pack('<4I', 0x31464E5A, 3 if safe else 2, safe, 0))
        assert (started(cam, 3000) is None) == bool(safe)
        assert not (safe and cam.timer)
        release(cam)
    print('power-on: nothing before the search for SAFE.FLAG')


def one_start(build):
    """While one task starts the session, the other one leaves it alone."""
    cam = Camera(build, 2)
    cam.poke(STATE, 0x5354)
    cam.half_line(1)
    assert cam.lines == STOCK and not cam.timer and cam.peek(STATE) == 0x5354


def picture(build):
    """bp_picture_entry: stock until the first session, then a picture without data is none."""
    cam = Camera(build, 2)
    owner, data = 0xA02860000, 0xA02861000
    def ask(at, x8):
        cam.write(owner + 0x90, struct.pack('<Q', at))
        cpu = cam.cpu
        cpu.reg_write(A.UC_ARM64_REG_X19, owner)
        cpu.reg_write(A.UC_ARM64_REG_LR, STOP)
        cpu.emu_start(cam.sym['bp_picture_entry'], STOP, count=100)
        assert cpu.reg_read(A.UC_ARM64_REG_X8) == x8, hex(at)
    for session in (0, 1):
        cam.write(data, struct.pack('<2Q', 0, 0x1234))
        ask(data, data)
        ask(0, 0)
        cam.write(data, bytes(16))
        ask(data, 0 if session else data)
        if not session:
            cam.half_line(1)
            assert cam.lines == BURST
    main = (build / 'main.main').read_bytes()
    for at in (0x4103A75C, 0x4103B2D8):
        w = struct.unpack_from('<I', main, at - BASE)[0]
        assert w >> 26 == 0x25 and at + ((w & 0x3FFFFFF) - ((w & 0x2000000) << 1)) * 4 == cam.sym['bp_picture_entry']
    print('picture without data: stock before the first session')


def surface(build):
    """bp_ui.c: sound, release indicator, PRE icon, buttons, AF area."""
    STOCK_SOUND, SILENT, END, NONE = range(4)
    cam = Camera(build, 2)
    ui = lambda name, *a: cam.call(cam.sym[name], *a) & 0xFFFFFFFF
    answers = {0x40F7AFEC: 0, 0x40FDE5EC: 1}             # stock PRE icon, stock 'a burst is running'
    freeze = []
    for at in answers:
        cam.cpu.hook_add(UC_HOOK_CODE, cam.native, lambda *_, at=at: answers[at], at, at)
    cam.cpu.hook_add(UC_HOOK_CODE, cam.native, lambda v, *_: freeze.append(v) or 0, 0x40ECFCFC, 0x40ECFCFC)
    assert (ui('bp_shot_sound'), ui('bp_shot_dark'), ui('bp_icon'), ui('bp_end_sound', 0)) == (STOCK_SOUND, 0, 2, 0)
    assert [ui('bp_button', a, 0x29) for a in (0, 1)] == [0, 1] and ui('bp_area_busy', 0x40FB960C) == 1
    cam.half_line(1)
    assert (ui('bp_shot_sound'), ui('bp_shot_dark'), ui('bp_icon')) == (SILENT, 1, 3)
    assert [ui('bp_button', 0, f) for f in (0x28, 0x29, 0x2A, 0x2B)] == [2, 1, 1, 2]
    assert ui('bp_area_busy', 0x40FB960C) == 0 and ui('bp_area_busy', 0x40FB9610) == 1
    cam.poke(0xA03B9921C, 1); cam.poke(0xA03B99224, 0)
    for _ in range(11):
        ui('bp_photo_end')
    assert freeze == [0, 0]                              # at once, and again after ten photos
    cam.full_line(1)
    assert (ui('bp_shot_sound'), ui('bp_shot_dark'), ui('bp_icon')) == (STOCK_SOUND, 0, 0)
    assert ui('bp_area_busy', 0x40FB960C) == 1 and ui('bp_button', 0, 0x29) == 2
    cam.full_line(0)
    assert [ui('bp_shot_sound') for _ in range(3)] == [END, NONE, NONE] and ui('bp_shot_dark') == 1
    cam.half_line(0)
    run(cam, 200)
    assert (ui('bp_shot_sound'), ui('bp_shot_dark')) == (NONE, 1)
    # The burst never reached its end sound, and an ordinary shot follows at once.
    cam.settings[0x02001C11] = 0
    cam.half_line(1)
    cam.full_line(1)
    assert (ui('bp_shot_sound'), ui('bp_shot_dark')) == (STOCK_SOUND, 0)
    answers[0x40F7AFEC] = 1
    assert ui('bp_icon') == 1
    print('sound, release indicator, icon, buttons: ok')


def check(build, seconds):
    for part in (contact, shutter, screens, power_on, one_start, picture, surface):
        part(build)
    for d3 in D3:
        long_and_short(build, seconds if d3 == 2 else 60, d3, 20, 1)
    for speed, kind in ((1, 0), (3, 0), (5, 0), (10, 0), (10, 1), (15, 1)):
        for d3 in D3:
            long_and_short(build, 60, d3, speed, kind)
    print('half-presses with full presses kept the right photos, in order')

    # No session, the pipeline is stock.
    def on(ident, value=1): return lambda c: c.settings.__setitem__(ident, value)
    for name, setup in (('d3 off', on(0x02001C11, 0)), ('C30', on(0x0600010A, 3)), ('C15', on(0x0600010A, 6)), ('S', on(0x06000108, 0)),
                        ('video', on(0x2200, 0)), ('flash', on(0x04002B01)), ('bracketing', on(0x212B)), ('multiple exposure', on(0x0700050E)),
                        ('HDR', on(0x07000685)), ('pixel shift', on(0x06006200)), ('bulb', on(0x06000305, 2)), ('time', on(0x06000305, 3)),
                        ('1/6 s', lambda c: setattr(c, 'shutter', (24, 64))), ('30 s', lambda c: setattr(c, 'shutter', (6, -30))),
                        ('interval timer', lambda c: c.poke(0xA03BC7628, 2)), ('focus shift', lambda c: c.poke(0xA03BC8060, 1)),
                        ('time-lapse', lambda c: c.poke(0xA03BC7818, 1)),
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
        assert cam.call(cam.sym['bp_max_shots_entry'], 0x06001722, 0, 0) == 200
        print(f'{name}: stock lines, 20 photos developed at once')

    # From the menu or the playback the burst starts once the shooting screen is back.
    for view in (1, 2):
        cam = Camera(build, 2)
        for held in (100, 2000):
            cam.screen(view, playback=view == 2)
            cam.lines.clear()
            start = cam.time
            cam.half_line(1)
            for ms in range(50, held, 50):
                cam.time = start + ms * MS
                if ms == 500:
                    cam.screen()
                cam.tick()
                assert (cam.lines == [(HALF, 1)]) == (ms < 850), (ms, cam.lines)
            cam.half_line(0)
            for _ in range(60):
                cam.time += 50 * MS
                cam.tick()
            assert cam.lines == [(HALF, 1), (FULL, 1), (FULL, 0), (HALF, 0)][::1 if held > 500 else 3] and not cam.timer
    print('from the menu and the playback: starts when the shooting screen is back')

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
    cam.settings[0x02001C11] = 0
    cam.half_line(1)
    cam.full_line(1)
    cam.shoot(first + 3, 3)
    cam.engine()
    assert cam.developed == [3] and not cam.registered
    print('photos submitted after the release: dropped until the next press')

    # 1/8 s: the photo that is being exposed when the button is let go is kept.
    cam = Camera(build, 2, 8)
    cam.shutter = (24, 72)
    cam.half_line(1)
    start = cam.time
    for ms, what in ((1000, 'down'), (1100, 'shoot'), (1200, 'up'), (1300, 'shoot'), (1450, 'shoot'), (3000, 'release')):
        while cam.time < start + ms * MS:
            cam.time += 25 * MS
            cam.tick()
            cam.engine()
        if what == 'shoot':
            cam.shoot(ms, ms)
        elif what == 'release':
            cam.half_line(0)
        else:
            cam.full_line(what == 'down')
        cam.engine()
    assert cam.developed == [1100, 1300] and cam.dropped == [1450]
    print('1/8 s: the last exposure of a press is kept')

    # Bouncing half-press line with the contact closed: the session goes on; a dead tick ends it.
    cam = Camera(build, 2)
    cam.half_line(1)
    cam.poke(LINES, 0)
    cam.call(cam.sym['bp_line_entry'], HALF, 0)
    for _ in range(6):
        cam.time += 50 * MS
        cam.tick()
    assert cam.lines == [(HALF, 1), (FULL, 1)]
    assert cam.call(cam.sym['bp_max_shots_entry'], 0x06001722, 0, 0) == 0x7FFFFFFF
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
