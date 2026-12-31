#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run C15, C30, C60 and C120 bursts through the final MAIN: the module's hooks and the stock stop test,
choice of the frame, remaining-shots number and sound task, around a model of the buffer and the card.

    python3 -B tests/check_c_burst_arm64.py <build directory>

The build needs --enable c-burst and --with-nfp. The same bursts also run on the image with the stock
instructions back at the hooks. The speed of the card, the sizes of the photos and the length of a sound
are inputs of the model, not measurements. Needs unicorn and llvm-nm.
"""
import argparse
import json
from pathlib import Path
import random
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM64, UC_HOOK_CODE, UC_MODE_ARM
from unicorn import arm64_const as A

sys.path.insert(0, str(Path(__file__).resolve().parent))
from arm64_asm import branch_target, elf_symbols  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
BASE, DATA = 0x40160000, 0x4246B000                     # data of MAIN: file address of 0xA02000000 is 0x2000000 + DATA
RETURN, STACK = 0x10000000, 0x100F0000
FLAGS, FLAG_TABLE, BURST, MESSAGE = 0x10001000, 0x10002000, 0x10003000, 0x10004000
X = [A.UC_ARM64_REG_X0 + i for i in range(29)]
G = 0xA03BC0000
MODE, HALF_PRESS, COUNTED, STOPPED = G + 0x6BC8, G + 0x6B98, G + 0x6BA4, G + 0x6B94
PENDING, PHASE, LATE, FRAME, QUALITY = 0xA03BC5FE8, 0xA03BC2AF4, 0xA03BC2D60, 0xA03BC2CDC, 0xA03D482C8
SOUND_STATE, SOUND_C, LIMIT = 0xA03BC7010, 0xA03BC7009, 0xA0292BB68
EXACT = 0xA0292BB70                                     # the number before it is rounded
# What the stop test, the ready test and the counters use.
LOGIC = (EXACT, 0xA0292BB90, 0xA0292BB9C, G + 0x6BCC, G + 0x6A14, LIMIT, G + 0x6BA0, STOPPED, HALF_PRESS, G + 0x6A10, G + 0x6A12)
STOP_TEST, STOP, NO_STOP, CHOICE, CHOSEN = 0x40F80608, 0x40F80690, 0x40F80720, 0x40F80A20, 0x40F80A30
START_SOUND, STOP_SOUND, SOUND_ENDED = 0x40F9CDA0, 0x40F9D00C, 0x40F9D194
C30, C120, C60, C15 = 3, 4, 5, 6
RATE = {C15: 15, C30: 30, C60: 60, C120: 120}
SENSOR = {**RATE, C15: 30}                              # C15 takes every second frame
SINGLE = (1, 11, 15, 19, 23)                            # the sound of one photo, type A to E
LENGTH = {0: .05, 1: .025, 11: .05, 15: .05, 19: .05, 23: .05, 10: .15, 14: .15, 18: .15, 22: .15}
UNITS = 450                                             # the pool of the C modes
READY, SAFE = 2, 1


class Camera:
    def __init__(self, main, sym, system=READY):
        self.cpu = cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        cpu.mem_map(BASE, (len(main) + 0xFFFF) & ~0xFFFF)
        cpu.mem_write(BASE, main)
        cpu.mem_map(0xA00000000, 0x20000000)
        cpu.mem_write(0xA02000000, main[0x2000000 + DATA - BASE:][:0x1000000])
        cpu.mem_map(RETURN, 0x100000)
        self.poke(sym['g_system'], system)
        self.flags, self.log, self.playing = set(), [], []
        self.free = self.total = self.limit = self.type = 0
        self.card, self.release, self.time, self.shown = 9999, C30, 5.0, None
        zero = lambda: 0

        def state():
            cpu.mem_write(self.x(0), struct.pack('<III', 1, 0, 0))
            return 0

        def fill():
            cpu.mem_write(self.x(0), bytes([self.x(1) & 255]) * self.x(2))

        def card():
            for i in (1, 2):
                self.poke(self.x(i), self.card)

        def show():
            self.shown = self.x(0) & 0xFFFFFFFF

        def clock():
            cpu.mem_write(self.x(0), int(self.time * 1e6).to_bytes(8, 'little'))

        def sound_stops():
            self.log.append((self.time, 'stop', 0))
            self.playing[:] = [self.time + .03]
            return 1

        # The two calls that ask how many units a photo has. NFP may lead them to its own code.
        size = {branch_target(at, self.peek(at)): (lambda: self.units) for at in (0x40F98C4C,)}
        self.units = 7
        self.native = {
            0x4104D264: state, 0x4127AB40: fill, 0x40F97724: zero, 0x40866174: zero, **size,
            0x4104D654: lambda: max(self.free, 0), 0x4104D690: lambda: self.total, 0x40F99880: card, 0x40EC44E4: lambda: self.limit,
            0x40F99AB4: show, 0x40F99620: zero, 0x40C002A0: zero, branch_target(0x40F9A0B4, self.peek(0x40F9A0B4)): lambda: 12,
            FLAGS: lambda: int((self.x(0) & 0xFFFFFFFF) in self.flags),
            0x40E31494: lambda: self.sound(True), 0x40E314D0: lambda: self.sound(True), 0x40E312D8: lambda: self.sound(False),
            0x40E31540: sound_stops, 0x41012C84: lambda: self.type if self.x(0) & 0xFFFFFFFF == 0x2006101 else self.release,
            0x40C7C778: clock, 0x40E31718: lambda: int(LENGTH.get(self.x(0) & 0xFFFFFFFF, .04) * 1000),
            **dict.fromkeys((0x40F9DDD0, 0x40F9DE70, 0x40F9DE20, 0x40D2BC8C, 0x40D2B84C), zero),
        }
        for at, call in self.native.items():
            cpu.hook_add(UC_HOOK_CODE, self.answer, call, at, at)
        self.poke(0xA03BC1E48, FLAG_TABLE, 8)
        self.poke(FLAG_TABLE + 0x20, FLAGS, 8)
        self.poke(FLAG_TABLE + 0x100, BURST, 8)

    def x(self, i):
        return self.cpu.reg_read(X[i])

    def poke(self, at, value, size=4):
        self.cpu.mem_write(at, value.to_bytes(size, 'little'))

    def peek(self, at, size=4):
        return int.from_bytes(self.cpu.mem_read(at, size), 'little')

    def answer(self, cpu, at, size, call):
        value, back = call(), cpu.reg_read(A.UC_ARM64_REG_X30)
        for i in range(1, 18):                          # a call keeps none of these
            cpu.reg_write(X[i], 0xDEAD0000 + i)
        if value is not None:
            cpu.reg_write(X[0], value)
        cpu.reg_write(A.UC_ARM64_REG_PC, back)

    def sound(self, endless):
        kind = self.x(0) & 0xFFFFFFFF
        assert not self.playing, 'two sounds at the same time'
        self.log.append((self.time, 'endless' if endless else 'single', kind))
        if not endless:
            self.playing.append(self.time + LENGTH[kind] + .01)
        return 1

    def call(self, at, x0=0, x1=None):
        """A whole function. It must keep the registers that a call keeps."""
        cpu = self.cpu
        cpu.reg_write(A.UC_ARM64_REG_SP, STACK)
        for i in range(19, 29):
            cpu.reg_write(X[i], 0xC0DE00 + i)
        cpu.reg_write(X[0], x0)
        if x1 is not None:
            cpu.reg_write(X[1], x1)
        cpu.reg_write(A.UC_ARM64_REG_X30, RETURN)
        cpu.emu_start(at, RETURN, count=100000)
        assert cpu.reg_read(A.UC_ARM64_REG_PC) == RETURN and cpu.reg_read(A.UC_ARM64_REG_SP) == STACK
        assert all(self.x(i) == 0xC0DE00 + i for i in range(19, 29))

    def part(self, at):
        """A part of the frame handler, up to one of its known ends."""
        cpu, hit = self.cpu, []
        cpu.reg_write(A.UC_ARM64_REG_SP, STACK)
        cpu.reg_write(X[26], FLAG_TABLE + 0x100)
        cpu.reg_write(X[22], BURST + 0x800)
        hooks = [cpu.hook_add(UC_HOOK_CODE, lambda c, a, *_: (hit.append(a), c.emu_stop()), None, a, a) for a in (STOP, NO_STOP, CHOSEN)]
        cpu.emu_start(at, 0, count=20000)
        for h in hooks:
            cpu.hook_del(h)
        assert hit and cpu.reg_read(A.UC_ARM64_REG_SP) == STACK
        return hit[0]

    def stops(self):
        return self.part(STOP_TEST) == STOP

    def takes_photo(self):
        self.part(CHOICE)
        return not self.x(0) & 1

    def setup(self, mode, units, history, limit=3, card=9999):
        self.limit, self.units, self.total, self.card = limit, units, UNITS // units, card
        self.cpu.mem_write(G + 0x6900, bytes(0x500))
        self.cpu.mem_write(0xA0292BB60, bytes(0x60))
        for at, value, size in ((0x6BD0, 1, 1), (0x6A05, 1, 1), (0x6BC8, mode, 4), (0x6BAC, history, 4), (0x6B4C, 3, 4), (0x6BB5, 1, 1)):
            self.poke(G + at, value, size)
        self.poke(LIMIT, 0x7FFFFFFF if limit > 2 else (limit + 1) * RATE[mode])

    def count(self):
        self.shown = None
        self.call(0x40F98758)
        return self.shown

    def sounds_end(self):
        while self.playing and self.playing[0] <= self.time:
            self.playing.pop(0)
            self.poke(MESSAGE, 0)
            self.call(SOUND_ENDED, 0x4102005, MESSAGE)

    def burst(self, mode, units, history, drain, seconds, quality=1, limit=3, card=9999, silent=False, kind=0, held=0,
              fresh=True, submit=2, late=0, flag_late=0, flag=0x55):
        """`drain`: photos per second that leave the buffer. `submit` and `late`: frames until a photo is
        submitted, and by which the free count is late. `flag_late`: the same for the flag. The pool itself is never late."""
        if fresh:
            self.cpu.mem_write(0xA03BC7000, bytes(0x20))
            self.playing.clear()
            self.poke(LATE, 0, 1)
        self.log, self.type, self.release = [], kind, mode
        self.setup(mode, units, history, limit, card)
        for at, value in ((QUALITY, quality), (PENDING, 0), (PHASE, 1)):
            self.poke(at, value)
        rate = SENSOR[mode]
        self.poke(BURST + 0x3B4, next(i for i in range(10) if self.peek(0xA029C9E40 + 4 * i) == rate))
        self.poke(BURST + 0x48, mode)
        held += history
        free = self.free = self.total
        self.flags = set()
        self.call(0x40F96B70, 1)                        # half-press
        free = self.free = self.total - held
        self.count()
        self.call(0x40F96B70, 2)                        # full press
        self.call(0x40F96CC4, 1)
        out = dict(shots=[], stopped=None, no_place=0, shown=[])
        placed, submitted, counts, written, first, begin = [], [], [], 0.0, None, self.time
        for i in range(int(seconds * rate)):
            self.time = begin + i / rate
            self.poke(FRAME, i)
            self.sounds_end()
            while placed and placed[0] <= i:
                placed.pop(0)
                if free <= 0:
                    out['no_place'] += 1
                else:
                    free, held = free - 1, held + 1
            while submitted and submitted[0] <= i:
                submitted.pop(0)
                self.poke(PENDING, self.peek(PENDING) - 1)
                self.call(0x40F96624, 3)
            if held:
                written += drain / rate
                while written >= 1 and held:
                    written, held, free = written - 1, held - 1, free + 1
            counts.append(free)
            self.free = counts[max(0, len(counts) - 1 - late)]
            self.flags = {flag} if counts[max(0, len(counts) - 1 - flag_late)] <= 0 else set()
            self.card = max(0, card - len(out['shots'])) if card < 9999 else 9999
            out['shown'].append(self.count())
            # As in 0x40F80598 and 0x40F80BD8: the endless sound starts two frames after the first photo.
            if out['shots'] and first is None:
                first = i + 2
            if first is not None and i >= first and self.peek(PHASE) == 1:
                if not silent:
                    if self.peek(SOUND_STATE) == 0:
                        self.call(START_SOUND)
                    else:
                        self.poke(LATE, 1, 1)
                self.poke(PHASE, 0)
            elif self.peek(LATE, 1) == 1 and self.peek(SOUND_STATE) == 0:
                self.call(START_SOUND)
                self.poke(LATE, 0, 1)
            if self.stops():
                out['stopped'] = round(i / rate, 2)
                break
            self.free = free
            if self.takes_photo():
                out['shots'].append(round(self.time - begin, 4))
                self.poke(PENDING, self.peek(PENDING) + 1)
                placed.append(i + 1)
                submitted.append(i + submit)
        self.call(STOP_SOUND)
        self.poke(PHASE, 2)
        end = self.time
        while self.playing:
            self.time += .005
            self.sounds_end()
        assert self.peek(SOUND_STATE) == 0 and self.peek(SOUND_C, 1) == 0, 'the sound does not end'
        self.time, self.held = end, held
        out['sounds'] = [(round(at - begin, 4), what, kind) for at, what, kind in self.log]
        return out


def full_buffer(stock, new):
    """Stock stops. The module goes on, never takes a photo without a place, and the sound follows."""
    for name, mode, units, history, drain, seconds in (
            ('C15 HE*', C15, 7, 8, 8.6, 13), ('C30 HE*', C30, 7, 15, 8.6, 8), ('C30 HE', C30, 4, 15, 14, 11), ('C60 HE*', C60, 3, 30, 20, 8),
            ('C60 HE', C60, 2, 30, 30, 10), ('C120 HE*', C120, 2, 60, 30, 6), ('C120 HE', C120, 1, 60, 40, 9)):
        old = stock.burst(mode, units, history, drain, seconds)
        assert old['stopped'] and [s[1] for s in old['sounds']] == ['endless', 'stop']
        for kind in range(5):
            r = new.burst(mode, units, history, drain, seconds, kind=kind)
            assert r['stopped'] is None and r['no_place'] == 0
            before = len(old['shots']) - 2 * {C120: 4, C60: 2}.get(mode, 1)     # waits a little earlier, at its margin
            assert r['shots'][:before] == old['shots'][:before], 'the part before the buffer is full changed'
            what = [s[1] for s in r['sounds']]
            single = [s[0] for s in r['sounds'] if s[1] == 'single']
            assert what[:2] == ['endless', 'stop'] and set(what[2:-1]) <= {'single'} and what.count('endless') == 1 and len(single) > 3
            assert {s[2] for s in r['sounds'] if s[1] == 'single'} == {SINGLE[kind]}
            assert set(single) <= set(r['shots']), 'a sound without a photo'
            if not kind:
                late = [t for t in r['shots'] if t > seconds - 2]
                gaps = [b - a for a, b in zip(single, single[1:])]
                print(f'{name}: stock stops at {old["stopped"]} s after {len(old["shots"])} photos. The module: {len(r["shots"])} in {seconds} s, '
                      f'{len(late) / 2} per second at the end, r {min(r["shown"][-30:])} to {max(r["shown"][-30:])}, '
                      f'{(len(single) - 1) / (single[-1] - single[0]):.1f} sounds per second, {min(gaps):.3f} to {max(gaps):.3f} s apart')
    for mode, units, history, drain, seconds in ((C15, 7, 8, 8.6, 9), (C30, 7, 15, 8.6, 5), (C60, 3, 30, 20, 6), (C120, 2, 60, 30, 5), (C120, 1, 60, 40, 8)):
        for submit in (2, 3, 5):
            for late in (0, 1, 3):
                r = new.burst(mode, units, history, drain, seconds, submit=submit, late=late)
                assert r['stopped'] is None and r['no_place'] == 0, (mode, submit, late, r['no_place'])
                r = new.burst(mode, units, history, drain, seconds, submit=submit, late=late, flag_late=late or 99)
                assert r['stopped'] is None and r['no_place'] == 0, (mode, submit, late, 'flag', r['no_place'])
    print('full buffer: no photo without a place with a submission 2 to 5 frames, and a count and a flag 0 to 3 frames late')
    for mode, units, history, drain in ((C15, 7, 8, 8.6), (C30, 7, 15, 8.6), (C60, 3, 30, 20), (C120, 2, 60, 30)):
        for flag in (0x55, 0x56):                       # either flag alone: no stop, and no photo
            r = new.burst(mode, units, history, drain, 5, flag=flag)
            assert r['stopped'] is None and r['no_place'] == 0
        new.flags = {0x56}
        assert not new.stops() and not new.takes_photo()


def fast(new):
    """The same with hs-rate: C30 at 40 and C120 at 140 frames per second."""
    for mode, rate, units, history, drain in ((C30, 40, 7, 15, 8.6), (C30, 40, 4, 15, 14), (C120, 140, 2, 60, 30), (C120, 140, 1, 60, 40)):
        table = [new.peek(0xA029C9E40 + 4 * i) for i in range(10)]
        at = 0xA029C9E40 + 4 * table.index(SENSOR[mode])
        old, SENSOR[mode] = SENSOR[mode], rate
        new.poke(at, rate)
        for submit in (2, 3, 5):
            for late in (0, 1, 3):
                r = new.burst(mode, units, history, drain, 7, submit=submit, late=late, flag_late=late)
                assert r['stopped'] is None and r['no_place'] == 0, (mode, rate, submit, late, r['no_place'])
        SENSOR[mode] = old
        new.poke(at, old)
    print('full buffer: the same at 40 and 140 frames per second')


def card_and_buffer_full(new):
    """Both full, and nothing leaves the buffer any more: the burst ends."""
    for mode, units, history in ((C15, 7, 8), (C30, 7, 15), (C60, 3, 30), (C120, 2, 60)):
        waits = len(new.burst(mode, units, history, 0, 9)['shots'])
        for card in range(history + waits - 6, history + waits + 1):
            r = new.burst(mode, units, history, 0, 9, card=card)
            assert r['stopped'] and len(r['shots']) <= waits, (mode, card)
        r = new.burst(mode, units, history, 0, 9, card=history + waits + 9)
        assert r['stopped'] is None and len(r['shots']) == waits, 'the card still has room'
    print('card and buffer full at the same time: stops')


def same_as_stock(stock, new, safe):
    """Everything that ends a burst besides the buffer, and bursts that never fill it."""
    keys = ('shots', 'stopped', 'sounds')
    for mode, units in ((C15, 7), (C30, 7), (C60, 3), (C120, 2), (C120, 1)):
        for case in (dict(seconds=1), dict(seconds=5, quality=3), dict(seconds=5, card=25), dict(seconds=3, limit=0), dict(seconds=3, limit=1),
                     dict(seconds=5, card=25, silent=True)):
            a, b = (c.burst(mode, units, 0, 40, **case) for c in (stock, new))
            assert all(a[k] == b[k] for k in keys), (mode, case)
            assert a['stopped'] or case['seconds'] == 1 or 'quality' in case
        r = new.burst(mode, units, 0, 20, 14, limit=2)
        assert r['stopped'] and r['no_place'] == 0, 'the limit does not end a burst that waited'
        r = new.burst(mode, units, 0, 10, 9, silent=True)
        assert [s for s in r['sounds'] if s[1] != 'stop'] == [], 'a sound although it is off'
        for secs in (1, 7):
            a, b = (c.burst(mode, units, 0, 10, secs) for c in (stock, safe))
            assert a == b, 'not stock with SAFE.FLAG'
    print('same as stock: short bursts, JPEG only, full card, limit after the full press, and everything with SAFE.FLAG')


def next_burst(new):
    """Release with a full buffer and press again: the endless sound is back."""
    for mode, units, history, drain in ((C15, 7, 8, 8.6), (C30, 7, 15, 8.6), (C60, 3, 30, 20), (C120, 2, 60, 30)):
        for rest in (.02, .05, .5, 8):
            new.burst(mode, units, history, drain, 12)
            new.time += rest
            new.sounds_end()
            left = max(0, int(new.held - drain * rest - history - 6))
            r = new.burst(mode, units, history, drain, 1.5 if rest == 8 else 3, held=left, fresh=False)
            assert 'endless' in [s[1] for s in r['sounds']], (mode, rest)
    print('next burst: starts with the stock sound')


def number(stock, new, rounds):
    """Random presses, counts, cards and limits. Only the number on the display changes."""
    rng, compared, exact = random.Random(1), 0, 0
    sizes = ((C30, 7, (0, 9, 15, 30)), (C30, 4, (0, 9, 15, 30)), (C60, 3, (0, 18, 30, 60)), (C60, 2, (0, 18, 30, 60)), (C15, 7, (0, 5, 8, 15)),
             (C120, 1, (0, 36, 60, 120)), (C120, 2, (0, 36, 60, 120)))
    for _ in range(rounds):
        mode, units, histories = rng.choice(sizes)
        history, limit, card, press = rng.choice(histories), rng.randrange(4), rng.choice((9999, rng.randrange(200))), rng.randrange(3)
        steps = [None] + ([(0x40F96B70, 1)] if press else []) + ([(0x40F96B70, 2), (0x40F96CC4, 1)] if press == 2 else [])
        for _ in range(8):
            steps += [None] + ([(0x40F96624, 3)] if press == 2 and rng.random() < .8 else [])
        if rng.random() < .3:
            steps += [(0x40F96DA8, 4), None]
        for c in (stock, new):
            c.setup(mode, units, history, limit, card)
        for n, step in enumerate(steps):
            if step:
                for c in (stock, new):
                    c.call(*step)
                continue
            free = rng.randrange(stock.total + 1) if n else stock.total
            shown = []
            for c in (stock, new):
                c.free = free
                shown.append(c.count())
            assert [stock.peek(a) for a in LOGIC] == [new.peek(a) for a in LOGIC]
            assert (shown[0] == 0) == (shown[1] == 0)
            compared += 1
            if not new.peek(STOPPED) and (new.peek(COUNTED, 1) or not new.peek(HALF_PRESS, 1)):
                assert shown[1] == new.peek(EXACT)
                exact += 1
    print(f'number: {compared} counts, {exact} of them exact by definition, stop and ready tests read the same values')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('build', type=Path)
    ap.add_argument('--rounds', type=int, default=1500)
    args = ap.parse_args()
    if 'c-burst' not in json.loads((args.build / 'zone.json').read_text())['modules']:
        raise SystemExit('c-burst is not in this build')
    image = (args.build / 'main.main').read_bytes()
    old = bytearray(image)
    for h in json.loads((ROOT / 'modules/c-burst/module.json').read_text(encoding='utf-8'))['hooks']:
        at, word = int(h['va'], 16) - BASE, bytes.fromhex(h['stock'])
        assert image[at:at + 4] != word, f'{h["va"]} has no hook'
        old[at:at + 4] = word
    sym = elf_symbols(args.build / 'stage1/payload.elf')
    stock, new, safe = Camera(bytes(old), sym), Camera(image, sym), Camera(image, sym, SAFE)
    full_buffer(stock, new)
    fast(new)
    card_and_buffer_full(new)
    same_as_stock(stock, new, safe)
    next_burst(new)
    number(stock, new, args.rounds)
    print('passed')


if __name__ == '__main__':
    main()
