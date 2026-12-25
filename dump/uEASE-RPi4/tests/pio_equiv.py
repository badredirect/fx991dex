#!/usr/bin/env python3
"""
Checks that the bit-bang engine produces the same wire protocol as the PIO
state machine of the original RP2040 uEASE firmware.

The PIO program below is the assembled ssio.pio from that firmware (17
instruction words, wrap 5..16), configured as in its IOInit():
  out/in/set/jmp pin = TEST, side-set (1 bit, optional) = RESET_N,
  OSR shifts left (MSB first), ISR shifts left with autopush at 16 bits.

A small PIO interpreter runs the program cycle by cycle against a model of
the target and records a canonical trace; build/bb_trace does the same for
the C engine. The traces and the values read back must be identical.

usage: pio_equiv.py path/to/bb_trace
"""
import random
import subprocess
import sys

PROGRAM = [
    0xF080,  # 0: set pindirs, 0  side 0        (read:)
    0x5801,  # 1: in pins, 1      side 1        (read_loop:)
    0x1081,  # 2: jmp y--, 1      side 0
    0x5801,  # 3: in pins, 1      side 1
    0xE081,  # 4: set pindirs, 1
    0x98A0,  # 5: pull block      side 1        (.wrap_target)
    0x7001,  # 6: out pins, 1     side 0
    0xF824,  # 7: set x, 4        side 1
    0x7001,  # 8: out pins, 1     side 0
    0xF84E,  # 9: set y, 14       side 1
    0x7001,  # 10: out pins, 1    side 0        (addr_loop:)
    0x184A,  # 11: jmp x--, 10    side 1
    0x7001,  # 12: out pins, 1    side 0
    0x18C0,  # 13: jmp pin, 0     side 1
    0x7001,  # 14: out pins, 1    side 0        (write_loop:)
    0x188E,  # 15: jmp y--, 14    side 1
    0x7001,  # 16: out pins, 1    side 0
]
WRAP_TARGET, WRAP = 5, 16


def target_value(reg):
    return (0x1357 ^ (reg * 0x0101)) & 0xFFFF


class Wire:
    """Target model plus trace recorder, identical to the one in bb_trace.c."""

    def __init__(self):
        self.clk, self.dir, self.val = 1, 1, 0
        self.tgt_drive = self.tgt_val = 0
        self.phase = self.nbits = self.shift = self.rdval = 0
        self.trace = []

    def pin(self):
        if self.tgt_drive:
            return self.tgt_val
        return self.val if self.dir else 0

    def set_clk(self, level):
        if level == self.clk:
            return
        self.clk = level
        if not level:
            if self.phase == 2:
                self.tgt_drive = 1
                self.tgt_val = (self.rdval >> (15 - self.nbits)) & 1
            return
        self.trace.append(f"W{self.val}" if self.dir else "Z")
        if self.phase == 0:
            self.shift = (self.shift << 1) | self.val
            self.nbits += 1
            if self.nbits == 8:
                reg = self.shift >> 1
                self.phase = 2 if self.shift & 1 else 1
                self.rdval = target_value(reg)
                self.nbits = self.shift = 0
        elif self.phase == 1:
            self.nbits += 1
            if self.nbits == 16:
                self.phase = self.nbits = 0
        else:
            self.nbits += 1
            if self.nbits == 16:
                self.phase = self.nbits = 0
                self.tgt_drive = 0

    def set_dir(self, d):
        self.dir = d
        self.trace.append(f"D{d}@{self.clk}")

    def sample(self):
        v = self.pin()
        self.trace.append(f"I{v}@{self.clk}")
        return v


def run_pio(transactions):
    w = Wire()
    txfifo = []
    for t in transactions:
        if t[0] == "w":
            txfifo.append((t[1] << 25) | (t[2] << 8))
        else:
            txfifo.append((t[1] << 25) | (1 << 24))
    rx = []
    pc, x, y = WRAP_TARGET, 0, 0
    osr, isr, isr_count = 0, 0, 0
    for _ in range(1_000_000):
        ins = PROGRAM[pc]
        op = ins >> 13
        ds = (ins >> 8) & 0x1F
        side = ((ds >> 3) & 1) if ds & 0x10 else None
        if op == 0b100 and (ins & 0x80) and not txfifo:  # pull block, stalled
            if side is not None:
                w.set_clk(side)
            break
        falling = side == 0 and w.clk == 1
        if side is not None and falling:
            w.set_clk(0)  # data changes at the falling edge
        nxt = pc + 1 if pc != WRAP else WRAP_TARGET
        if op == 0b000:  # JMP
            cond, addr = (ins >> 5) & 7, ins & 0x1F
            take = {0: True, 1: x == 0, 2: x != 0, 3: y == 0, 4: y != 0,
                    5: x != y, 6: bool(w.pin())}[cond]
            if cond == 2:
                x = (x - 1) & 0xFFFFFFFF
            if cond == 4:
                y = (y - 1) & 0xFFFFFFFF
            if take:
                nxt = addr
        elif op == 0b010:  # IN pins
            assert (ins >> 5) & 7 == 0 and ins & 0x1F == 1
            isr = ((isr << 1) | w.sample()) & 0xFFFFFFFF
            isr_count += 1
            if isr_count == 16:  # autopush
                rx.append(isr & 0xFFFF)
                isr, isr_count = 0, 0
        elif op == 0b011:  # OUT pins
            assert (ins >> 5) & 7 == 0 and ins & 0x1F == 1
            w.val = (osr >> 31) & 1
            osr = (osr << 1) & 0xFFFFFFFF
        elif op == 0b100:  # PULL block
            osr = txfifo.pop(0)
        elif op == 0b111:  # SET
            dest, data = (ins >> 5) & 7, ins & 0x1F
            if dest == 1:
                x = data
            elif dest == 2:
                y = data
            elif dest == 4:
                w.set_dir(data & 1)
            else:
                raise AssertionError("unexpected SET destination")
        else:
            raise AssertionError(f"unexpected opcode {ins:04X}")
        if side is not None and not falling:
            w.set_clk(side)  # sampled before the rising edge
        pc = nxt
    else:
        raise AssertionError("PIO program did not stall")
    return w.trace, rx


def run_c(binary, transactions):
    args = [binary]
    for t in transactions:
        args.append(f"w:{t[1]:X}:{t[2]:X}" if t[0] == "w" else f"r:{t[1]:X}")
    out = subprocess.run(args, check=True, capture_output=True, text=True).stdout.split("\n")
    return out[0].split(), [int(v, 16) for v in out[1].split()]


def main():
    binary = sys.argv[1]
    rnd = random.Random(1234)
    suites = [
        [("w", 0x00, 0xAAFE), ("r", 0x00)],
        [("r", 0x7F), ("w", 0x7F, 0xFFFF), ("r", 0x01), ("w", 0x01, 0x0000)],
        [("w", 0x65, 0x1234), ("w", 0x61, 4), ("r", 0x61), ("r", 0x62), ("r", 0x66)],
        [(("w", rnd.randrange(128), rnd.randrange(65536)) if rnd.random() < 0.5
          else ("r", rnd.randrange(128))) for _ in range(300)],
    ]
    failed = 0
    for n, suite in enumerate(suites):
        pio_trace, pio_rx = run_pio(suite)
        c_trace, c_rx = run_c(binary, suite)
        expect_rx = [target_value(t[1]) for t in suite if t[0] == "r"]
        ok = pio_trace == c_trace and pio_rx == c_rx == expect_rx
        print(f"pio_equiv suite {n}: {len(suite)} transactions, {len(pio_trace)} wire events: "
              f"{'ok' if ok else 'MISMATCH'}")
        if not ok:
            failed += 1
            for i, (a, b) in enumerate(zip(pio_trace, c_trace)):
                if a != b:
                    print(f"  first difference at event {i}: pio={a} c={b}")
                    print(f"  pio: {' '.join(pio_trace[max(0, i - 8):i + 8])}")
                    print(f"  c:   {' '.join(c_trace[max(0, i - 8):i + 8])}")
                    break
            else:
                print(f"  trace lengths pio={len(pio_trace)} c={len(c_trace)}")
            print(f"  rx pio={pio_rx[:8]} c={c_rx[:8]} expected={expect_rx[:8]}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
