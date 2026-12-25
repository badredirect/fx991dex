#!/usr/bin/env python3
"""End-to-end tests of the uease command line tool against the simulated
target (--backend sim / simpins with a persistent flash file).

usage: cli_test.py path/to/uease
"""
import os
import random
import subprocess
import sys
import tempfile

UEASE = os.path.abspath(sys.argv[1])
failures = 0
checks = 0


def run(*args, flash=None, model="ml610411", backend="sim"):
    cmd = [UEASE, "-b", backend, "--sim-model", model]
    if flash:
        cmd += ["--sim-flash", flash]
    p = subprocess.run(cmd + list(args), capture_output=True, text=True, timeout=600)
    return p.returncode, p.stdout + p.stderr


def check(cond, what, out=""):
    global failures, checks
    checks += 1
    if not cond:
        failures += 1
        print(f"FAIL: {what}\n{out}")


def expect(rc_want, *args, **kw):
    rc, out = run(*args, **kw)
    check(rc == rc_want, f"uease {' '.join(args)}: exit {rc}, expected {rc_want}", out)
    return out


def flash_bytes(flash, size):
    with open(flash, "rb") as f:
        return f.read(size)


def write_hex(path, chunks):
    """chunks: list of (addr, bytes)"""
    with open(path, "w") as f:
        upper = -1
        for addr, data in chunks:
            for i in range(0, len(data), 16):
                a = addr + i
                if a >> 16 != upper:
                    upper = a >> 16
                    rec = [2, 0, 0, 4, upper >> 8, upper & 0xFF]
                    f.write(":" + "".join(f"{b:02X}" for b in rec) + f"{(-sum(rec)) & 0xFF:02X}\n")
                d = data[i:i + 16]
                rec = [len(d), (a >> 8) & 0xFF, a & 0xFF, 0] + list(d)
                f.write(":" + "".join(f"{b:02X}" for b in rec) + f"{(-sum(rec)) & 0xFF:02X}\n")
        f.write(":00000001FF\n")


def read_hex(path):
    mem, upper = {}, 0
    for line in open(path):
        line = line.strip()
        if not line:
            continue
        b = bytes.fromhex(line[1:])
        assert sum(b) & 0xFF == 0, "checksum"
        n, a, t = b[0], b[1] << 8 | b[2], b[3]
        if t == 0:
            for i in range(n):
                mem[upper + a + i] = b[4 + i]
        elif t == 4:
            upper = (b[4] << 8 | b[5]) << 16
        elif t == 1:
            break
    return mem


def main():
    rnd = random.Random(1234)
    with tempfile.TemporaryDirectory() as d:
        p = lambda name: os.path.join(d, name)

        # --- usage errors -------------------------------------------------
        expect(2, "bogus")
        expect(2, "read")
        expect(2, "info", "extra")
        expect(2, "--start", "nope", "info")
        expect(2, "erase")
        expect(2, "--chip-erase", "--no-erase", "write", "x.bin")
        expect(2, "--backend", "nope", "info")
        expect(2, "--sim-model", "nope", "info")
        expect(2, "--reset-pin", "99", "info")
        expect(1, "write", p("missing.bin"))
        rc, out = run("--version")
        check(rc == 0 and "uease" in out, "--version", out)

        # --- info / probe ---------------------------------------------------
        out = expect(0, "info")
        check("code flash:     16384 bytes, 1 blocks of 16384 bytes" in out, "info ml610411", out)
        check("test area:      0x03E00, 512 bytes" in out, "info test area", out)
        out = expect(0, "info", model="newid128k")
        check("code flash:     131072 bytes, 64 blocks of 2048 bytes" in out, "info newid128k", out)
        check("(new format)" in out, "new ID format detected", out)
        out = expect(0, "info", "--id-format", "old", model="ml610411")
        check("(old format)" in out, "forced old format", out)
        out = expect(0, "probe", "--count", "5", backend="simpins")
        check("5/5 probes succeeded" in out, "probe count", out)

        # --- whole-flash write/read round trip (ml610411, 16 KiB, VPP) ------
        fl = p("ml.flash")
        fw = bytearray(rnd.getrandbits(8) for _ in range(0x3000))
        fw[0x1234] = 0x12  # bit 6 clear: the corruption below sets it
        fw = bytes(fw)
        open(p("fw.bin"), "wb").write(fw)
        out = expect(0, "write", p("fw.bin"), flash=fl)
        check("verified 12288 bytes" in out, "write verified", out)
        check(flash_bytes(fl, 0x3000) == fw, "flash contents after write")
        check(flash_bytes(fl, 0x4000)[0x3000:] == b"\xff" * 0x1000, "rest of the block erased")
        expect(0, "verify", p("fw.bin"), flash=fl)
        expect(0, "read", p("back.bin"), flash=fl)
        back = open(p("back.bin"), "rb").read()
        check(len(back) == 0x4000 and back[:0x3000] == fw, "read whole flash (bin)")
        expect(0, "read", p("back.hex"), "--start", "0x100", "--size", "0x123", flash=fl)
        mem = read_hex(p("back.hex"))
        check(sorted(mem) == list(range(0x100, 0x223)), "hex read address range")
        check(bytes(mem[a] for a in range(0x100, 0x223)) == fw[0x100:0x223], "hex read data")
        expect(1, "blank", flash=fl)

        # mismatch is reported
        bad = bytearray(fw)
        bad[0x1234] |= 0x40  # setting a bit needs an erase
        open(p("bad.bin"), "wb").write(bad)
        out = expect(1, "verify", p("bad.bin"), flash=fl)
        check("mismatch at 0x01234" in out, "mismatch address reported", out)

        # programming without erasing cannot set bits: verify must catch it
        out = expect(1, "write", "--no-erase", p("bad.bin"), flash=fl)
        check("verify FAILED" in out or "flash verify failure" in out, "no-erase write over data fails verify", out)

        # image larger than the flash
        open(p("big.bin"), "wb").write(b"\x00" * 0x4001)
        out = expect(1, "write", p("big.bin"), flash=fl)
        check("beyond the code flash" in out, "too large image rejected", out)

        # chip erase, blank check
        expect(0, "erase", "--chip", flash=fl)
        expect(0, "blank", flash=fl)
        check(flash_bytes(fl, 0x4000) == b"\xff" * 0x4000, "flash erased")

        # hex write through the pin-level wire model
        write_hex(p("prog.hex"), [(0x0000, fw[:0x200]), (0x2000, fw[0x2000:0x2100])])
        out = expect(0, "-v", "write", p("prog.hex"), flash=fl, backend="simpins")
        img = flash_bytes(fl, 0x4000)
        check(img[:0x200] == fw[:0x200] and img[0x2000:0x2100] == fw[0x2000:0x2100], "hex write (simpins)")
        check(img[0x200:0x2000] == b"\xff" * 0x1E00, "gap stays erased")

        # --- block-wise erase on a 64-block part ----------------------------
        fl = p("new.flash")
        base = bytes(rnd.getrandbits(8) for _ in range(0x8000))
        open(p("base.bin"), "wb").write(base)
        expect(0, "write", p("base.bin"), flash=fl, model="newid128k")
        # patch spanning the end of block 2 and the start of block 3, with
        # long 0xFF runs inside (skipped while programming)
        patch = bytes(rnd.getrandbits(8) for _ in range(0x100)) + b"\xff" * 0x300 + \
            bytes(rnd.getrandbits(8) for _ in range(0x100)) + b"\xff\xff\x00\xff" + b"\xff" * 0x20
        write_hex(p("patch.hex"), [(0x1700, patch)])
        out = expect(0, "-v", "write", p("patch.hex"), flash=fl, model="newid128k")
        check(out.count("erasing block") == 2, "only touched blocks erased", out)
        check("erasing block 0x01000-0x017FF" in out and "erasing block 0x01800-0x01FFF" in out,
              "the right blocks erased", out)
        check("skipped" in out and "skipped 0 " not in out, "0xFF runs skipped", out)
        img = flash_bytes(fl, 0x8000)
        want = bytearray(base)
        want[0x1000:0x2000] = b"\xff" * 0x1000
        want[0x1700:0x1700 + len(patch)] = patch
        check(img == bytes(want), "block erase + patch result")
        expect(0, "verify", p("patch.hex"), flash=fl, model="newid128k")

        # erase a single block
        expect(0, "erase", "--block", "0x4321", flash=fl, model="newid128k")
        img = flash_bytes(fl, 0x8000)
        want[0x4000:0x4800] = b"\xff" * 0x800
        check(img == bytes(want), "erase --block")

        # far memory: data above 64 KiB, binary with --start
        far = bytes(rnd.getrandbits(8) for _ in range(0x900))
        open(p("far.bin"), "wb").write(far)
        expect(0, "write", "--start", "0x1F700", p("far.bin"), flash=fl, model="newid128k")
        expect(0, "read", "-s", "0x1F700", "-n", "0x900", p("farback.bin"), flash=fl, model="newid128k")
        check(open(p("farback.bin"), "rb").read() == far, "far flash round trip")
        check(flash_bytes(fl, 0x8000) == bytes(want), "near flash untouched by the far write")

        # data memory and data flash reads need a size
        expect(2, "read", "--space", "data", p("ram.bin"), model="newid128k")
        expect(0, "read", "--space", "data", "-s", "0xE000", "-n", "64", p("ram.bin"), model="newid128k")
        check(os.path.getsize(p("ram.bin")) == 64, "data memory read size")

        expect(0, "run", flash=fl, model="newid128k")
        expect(0, "--no-run", "info", flash=fl, model="newid128k")

    print(f"cli_test: {checks} checks, {failures} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
