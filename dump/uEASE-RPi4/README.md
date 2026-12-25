# uEASE on Raspberry Pi 4

Read and program the flash of LAPIS (ML610 / ML62Q series) microcontrollers
from a Raspberry Pi 4 through their two-wire on-chip debug interface
(RESET_N + TEST). This is a rewrite of the RP2040 uEASE firmware, which
re-implements the LAPIS uEASE debugger (firmware v3.21), for Linux on the Pi.

There are two ways to use it:

- **`uease`, a command line tool** on the Pi. It reads the ROM into a
  `.bin`/`.hex` file, programs a file into flash and verifies it, and can
  erase, blank-check, identify and restart the target. No PC is needed.
- **`uease-gadget`, a USB gadget daemon.** The Pi's USB-C port enumerates
  as a real uEASE (USB `04B5:800B`), so the official LAPIS tools on a PC
  (DTU8, the flash writer, ...) use the Pi like the original debugger.

Both use the same port of the original command processor (`src/uease.c`).
Only the transport differs.

> **Status:** everything has been tested against a simulated target
> (register-level and pin-level). None of it has been tested on real
> hardware yet. Start with `uease probe` / `uease info` / `uease read`
> before you erase or program anything.

## Hardware

### Wiring (default pins)

| uEASE signal | Pi 4 GPIO (BCM) | Header pin | Notes |
| ------------ | --------------- | ---------- | ----- |
| RESET_N      | GPIO11          | 23         | SPI0 SCLK, the clock of the debug protocol |
| TEST         | GPIO10          | 19         | SPI0 MOSI, bidirectional data. A 330–470 Ω series resistor is recommended |
| VPP          | GPIO25          | 22         | *control signal* for an external VPP switch (see below), optional |
| VSS          | GND             | 25 (any GND) | common ground is required |
| VTref        | –               | –          | not implemented (same as the original) |

You can change the pins with `--reset-pin`, `--test-pin`, `--vpp-pin` and
`--led-pin` (an optional busy LED). The `spi` backend needs RESET_N and TEST
on the SPI0 SCLK/MOSI pins, which are the defaults.

**Voltage levels:** the Pi's GPIOs are 3.3 V and **not 5 V tolerant**. Run
the target at 3.3 V while it is connected, or use a level translator that
handles a bidirectional push-pull line (TEST changes direction during reads).
For anything else, see the official uEASE documentation on connecting to the
target.

**VPP:** some (mostly older ML610) devices need an external programming
voltage for flash writes. The original's README mentions 8 V; check your
device's documentation for the exact value. The Pi cannot supply that.
GPIO25 is driven high (or low with `--vpp-active-low`) while VPP should be
on, so you can drive a transistor or high-side switch that applies your VPP
supply. Devices with internal VPP generation (the target ID reports this,
see `uease info`) do not need it.

### Two backends

| Backend | How it clocks | Use it when |
| ------- | ------------- | ----------- |
| `gpio` (default) | bit-banged through `/dev/gpiomem`, up to about 5 MHz (`--clk-low-ns`, `--clk-high-ns`), real-time priority | any pins; no setup besides group membership |
| `spi` | the SPI0 controller in 3-wire mode 3, `--spi-hz` (default 3 MHz) | you want clock edges that Linux scheduling cannot disturb |

The protocol is synchronous, so a stretched clock does no harm. The one
exception is a clock-low phase that lasts long enough to look like a
RESET_N pulse to the target. The `gpio` backend therefore runs with
SCHED_FIFO priority, pinned to the last CPU, with locked memory, and it
pauses for 1.5 ms every 20 ms so the kernel's real-time throttling never
fires while the clock is low. This needs root (or `CAP_SYS_NICE`); without
it you get a warning and it runs without these protections. For the best
results with `gpio`, isolate that CPU: add `isolcpus=3` to
`/boot/firmware/cmdline.txt`. The `spi` backend doesn't need any of this.

## Setup on the Pi

Raspberry Pi OS (Bookworm or later), 64- or 32-bit. The Pi 5 is not
supported (its GPIOs sit behind the RP1 chip).

```sh
sudo apt install build-essential
make            # builds build/uease and build/uease-gadget
make test       # optional: runs the test suite (needs python3)
sudo make install   # /usr/local/bin, /usr/local/sbin, systemd unit
```

- `gpio` backend: your user must be in the `gpio` group (it is by default).
  For real-time priority, run as root.
- `spi` backend: add `dtparam=spi=on` to `/boot/firmware/config.txt` and
  reboot. Your user must be in the `spi` group.
- USB gadget: add `dtoverlay=dwc2,dr_mode=peripheral` to `config.txt` and
  reboot (see [Using the official LAPIS tools](#using-the-official-lapis-tools)).

## Reading and programming with `uease`

```sh
uease probe                         # connect and print the target ID
uease info                          # flash size, block size, lock state, ...
uease read rom.bin                  # the whole code flash
uease read rom.hex                  # the same as Intel HEX
uease read part.bin -s 0x8000 -n 4k # an address range
uease read df.bin --space dflash -n 2k   # data flash (--space data: RAM/SFRs)

uease write firmware.hex            # erase the touched blocks, program, verify, run
uease write firmware.bin -s 0x1000  # a raw binary placed at 0x1000
uease write fw.hex --chip-erase     # erase the whole chip first
uease verify firmware.hex           # compare flash with a file
uease blank                         # is the code flash erased?
uease erase --block 0x4000          # erase one block (--block can be repeated)
uease erase --chip                  # erase everything
uease run                           # reset the target and let it run
```

Common options:

- `-b spi` selects the SPI backend.
- `-v` / `-q` make the output more / less verbose.
- `--no-run` leaves the target halted instead of restarting it.
- `--no-reset` connects without pulsing RESET_N.
- `-p 1234,ABCD,...` gives the password of a locked device as 16-bit hex
  words. If the device is locked and no password is given, `write` erases
  the whole chip, which also unlocks it.

`uease --help` lists all options. The exit status is 0 on success, 1 on
failure (including verify mismatches) and 2 on usage errors.

How `write` works:
1. It erases only the flash blocks that contain data from the file. With
   `--chip-erase` it erases the whole chip; with `--no-erase` it erases
   nothing.
2. It programs the data, skipping runs of 16 or more `0xFF` bytes.
3. It reads everything back and compares it with the file (`--no-verify`
   skips this step).
4. It restarts the target from its reset vector.

Bytes in an erased block that the file does not cover end up as `0xFF`.

Intel HEX files may use record types 00, 01, 02 and 04 (03 and 05 are
ignored). Any other file is treated as a raw binary.

## Using the official LAPIS tools

The Pi 4 can only act as a USB device on its **USB-C port**, the one that
normally powers it. A Pi 4 can draw more current than a PC port supplies, so
power it through the GPIO header's 5 V pins or a USB-C power/data splitter,
and keep the C port for data.

```sh
# one-off
sudo uease-gadget-setup.sh up
sudo uease-gadget --bind /dev/ffs-uease          # add -b spi, -v as needed

# or at boot
sudo systemctl enable --now uease-gadget         # edit the unit for backend options
```

The PC then sees a "uEASE" with the original's descriptors (full speed,
vendor interface with bulk endpoints 0x01/0x82, the same strings). Install
the LAPIS uEASE driver on the PC as for the real device. The packet framing
and the vendor control request match the original firmware byte for byte.
When the tools ask the debugger to reboot, the daemon re-enumerates (with
`--bind`).

As with the original firmware:
- **Test area writes are enabled.** If you use DTU8, change the test area's
  property in your TRG file to `SC` or `SCT` (the default is `TEST`). Only
  do this if you know what you are doing.
- **DTU8's hardware breakpoint limit** is hard-coded to 1. The original
  README describes a patch to Dtu8.exe 7.2.30 that raises it to 2.

## Testing without hardware

```sh
make test         # unit tests, PIO equivalence check, CLI end-to-end tests
make test-asan    # the same under AddressSanitizer + UndefinedBehaviorSanitizer
```

- `src/sim/` simulates a target's debug unit: the flash controller with NOR
  semantics, block and chip erase, VPP and clock checks, target IDs, the
  password lock, and a small nX-U8 instruction subset.
- The `simpins` backend runs the real bit-bang engine against a pin-level
  wire model. It flags bus contention, protocol errors and accidental
  reset pulses.
- `tests/pio_equiv.py` executes the original RP2040 PIO program
  instruction by instruction. It checks that the bit-bang engine produces
  the same wire sequence.
- `tests/cli_test.py` runs the `uease` binary against the simulator.

You can try the tool on any Linux machine:

```sh
build/uease -b sim --sim-flash /tmp/flash.img info
build/uease -b sim --sim-flash /tmp/flash.img write some.hex
build/uease -b sim --sim-model newid128k info     # a 128 KiB part with the new ID format
```

## Source layout

| Path | What |
| ---- | ---- |
| `src/uease.c` | the command processor, ported from the original `uEASE.c` (same command and function names) |
| `src/session.c` | host side: drives the command processor in-process (connect, read, write, erase) |
| `src/link.h`, `src/bitbang.h` | the SSIO link interface and the bit-bang protocol engine |
| `src/rpi/` | Pi 4 GPIO access and the `gpio` / `spi` backends |
| `src/sim/` | target simulator and the `sim` / `simpins` links |
| `src/cli/` | the `uease` command line tool |
| `src/gadget/` | `uease-gadget`: FunctionFS descriptors, packet reassembly, daemon |
| `src/image.c`, `src/backend.c` | memory images / Intel HEX, backend options |
| `scripts/` | configfs gadget setup script and systemd unit |
| `tests/` | the test suite |

## Differences from the RP2040 firmware

The command processor keeps the original's behaviour, including its quirks
in the USB protocol. It fixes these bugs:

- word-mode flash programming skipped every other word
- ranges crossing a 64 KiB boundary were written to the wrong segment
- byte ranges with odd start or end addresses were over-read or over-written
- word-mode data memory accesses never terminated
- word-mode addresses lost their segment (masked with 0xFFFE)
- MemoryRead could overflow the response buffer
- FlashBlockErase erased block 0 for addresses outside all blocks
- the USB receive path could write past its packet buffer

Timeouts re-check their condition once after expiring, so a Linux process
that was preempted does not report false timeouts.

## License

MIT, see [LICENSE](LICENSE). Based on the uEASE RP2040 firmware.
