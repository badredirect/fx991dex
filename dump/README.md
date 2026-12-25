# Dumping the ROM of a Casio fx-991DE X

How `rom/fx991dex_real.bin` was read out of a real calculator, packaged so someone
else can do the same. The calculator's on-chip debug interface is bit-banged from a
Raspberry Pi Zero W with [KugelMaster/uEASE-RPi4](https://github.com/KugelMaster/uEASE-RPi4);
two small changes to that tool were needed on the Pi Zero.

This is a **read-only** guide. Reading changes nothing. Writing or erasing can wipe the
calculator in a way that needs the same tool to recover, so those commands are not used
here — see the note on the locked-chip patch below.

Target: Casio fx-991DE X (ClassWiz X, firmware `CY-251 VerF`), LAPIS `ML620Q906`,
nX-U16 core, 256 KiB flash.

## Files

| Path | What |
|---|---|
| `uEASE-RPi4/` | Upstream uEASE source, unmodified (MIT, KugelMaster). |
| `patches/` | The two changes that made it work on a Pi Zero (see below). |
| `scripts/rom_dump.sh` | Resumable dumper for flaky contact: 1 KiB chunks, every chunk read twice and re-tried. |
| `scripts/verify_dump.sh` | Simpler 4 KiB dumper, two agreeing reads per chunk. |
| `scripts/pintest.sh` | One-line connectivity check, loops until the chip answers. |
| `tools/` | Pin-level diagnostics (`pins`, `pulse`, `raw`) plus a register reader (`read_id`). |

## Wiring

The calculator's board has four small pads next to the battery contacts. The battery
is **out** and the solar cell is **covered** while dumping; the Pi's 3.3 V supplies the
chip instead. The debug pads are only driven through the battery terminals.

| Pi header pin | Calculator | Note |
|---|---|---|
| 17 | 3.3 V | to `BT+` (battery +) |
| 29 | GPIO5 | clock → pad `P151` (SCK) |
| 33 | GPIO13 | data → pad `P152` (SDA), 330–470 Ω in series recommended |
| 39 | GND | to `BT-` (battery −) |
| — | pad `P150` (VPP) | **leave unconnected** — only needed for writing |

Rules that matter:

- **Never use the Pi's 5 V pins.** 3.3 V only.
- **Unplug the Pi before moving any wire.**
- Solder or firmly tape the clock and data wires. Our first attempts failed because the
  wires were only hooked through the header holes; poor contact is the usual cause of a
  "connection error".
- Pad layout and the flash unlock ID come from the Casio-Inside guide
  (<https://casio-inside.node33.net/doku.php?id=rom_dump_cw1>); the same guide is what
  made this dump possible.

## Build on the Pi

Alpine or Raspberry Pi OS, as root:

    cp -r uEASE-RPi4 /root/uEASE-RPi4
    cd /root/uEASE-RPi4
    patch -p1 < /path/to/patches/01-rpi-common-sched-syscall.patch
    patch -p1 < /path/to/patches/02-link-gpio-counted-delay.patch
    make

Then, to build the pin diagnostics:

    cd /path/to/tools
    make UEASE=/root/uEASE-RPi4

### Why the two patches

- `01` — the Pi runs musl, which does not implement `sched_setscheduler`. Calling the
  syscall directly keeps the timing-sensitive bit-banging reliable.
- `02` — the stock `p_delay` busy-waits with `clock_gettime`, which costs about 3 µs per
  call on a Pi Zero. The target stops answering if the clock is held low longer than
  about 1 µs, so the delay is a counted loop instead.

## Check the connection first

    ./pins                    # levels with pull-up / pull-down, vs. unused pins
    sh scripts/pintest.sh     # prints OK once the chip answers
    build/uease -b gpio --reset-pin 5 --test-pin 13 probe
    build/uease -b gpio --reset-pin 5 --test-pin 13 info

How to read `pins`: an **unconnected** pin follows both pulls and holds its charge for
tens of ms; a **connected** data line is pulled low within a couple of µs, even against
the Pi's pull-up. If both signal pins look unconnected, re-seat the wires before going on.

`info` should report 16 blocks of 16 384 bytes, external VPP and a lock state.

## Dump

The chip ships locked; the unlock ID goes in `--password`. This is the value published
in the Casio-Inside guide for this model:

    ID=FFFF,FFFF,7379,6771,5961,4753,4143,3137,2329,1719,1113,2307

Read it twice and insist the two files are identical:

    cd /root/uEASE-RPi4
    P="-b gpio --reset-pin 5 --test-pin 13"
    build/uease $P --password $ID read rom1.bin
    build/uease $P --password $ID read rom2.bin
    cmp rom1.bin rom2.bin && echo same

For a flaky rig, `scripts/rom_dump.sh` is the one to use. It reads 1 KiB at a time, reads
each chunk twice, rejects the `00 80` fill pattern a dropped link leaves behind, falls
back to wider aligned reads where a plain 1 KiB request is refused, and keeps accepted
chunks in `/root/chunks/` so a re-run only fetches what is missing. Run it detached:

    nohup sh scripts/rom_dump.sh > /root/rom.log 2>&1 &
    tail -f /root/rom.log

A 256 KiB image is 262 144 bytes. `scripts/verify_dump.sh` does the same job in 4 KiB
chunks if you prefer.

## Do not force the connection

During bring-up the chip sometimes reported **locked** and the tool refused to continue.
We patched `src/uease.c` to carry on anyway; **that change is deliberately not included
here.** On a locked chip `write` erases the whole chip first, so a forced connection plus
a write command can destroy the contents. For reading there is no reason to force it:
supply the unlock ID and let the tool verify the connection honestly.

If a stale `/root/uEASE-RPi4` on your Pi still has that patch, start from a fresh copy.

## If it will not connect

- Re-check the wires (`tools/pins`, `tools/pulse`). This was the cause every time for us.
- Try the alternate clock timings, e.g. `--clk-low-ns 30 --clk-high-ns 300`.
- Try the SPI backend instead of bit-banging: `-b spi`, clock on header pin 23, data on
  pin 19, with `dtparam=spi=on` in the boot config.
- A Raspberry Pi Pico with [Xyzstk/uEASE](https://github.com/Xyzstk/uEASE) is the other
  fallback.

## Credits

- [KugelMaster/uEASE-RPi4](https://github.com/KugelMaster/uEASE-RPi4) — MIT, the tool
  this folder carries and patches.
- [Casio-Inside](https://casio-inside.node33.net/) — pad locations and the unlock ID.

Not affiliated with Casio. Memory images are not included here; see `../rom/`.
