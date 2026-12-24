# u16term

An fx-991DE X in your terminal. It emulates the nX-U16 CPU and the parts of the hardware that the ROM uses,
and runs both the calculator's ROM and the one from Casio's PC emulator.

## Build

Needs Rust and Linux.

    cargo build --release

## Use

You need a 256 KiB ROM image; none is included.

    ./target/release/u16term ROM

The window needs a terminal with the Kitty graphics protocol, such as kitty or Ghostty. `--headless` works anywhere:

    ./target/release/u16term ROM --headless "1 + 2 ="
    ./target/release/u16term ROM --hold "SHIFT 7" --headless "6"

| Option | |
|---|---|
| `--headless "KEYS"` | Presses the keys, then prints the screen |
| `--hold "KEYS"` | Holds keys during start-up |
| `--fuzz SECONDS` | Presses random keys and reports misbehaviour; `--seed N` and `--start "KEYS"` steer it |
| `--bench CASES` | Times a fixed workload and prints a digest of each result |

### Keys

Click the keys, or type. Where the host key is not obvious, it is shown on the calculator key.

| Host key | |
|---|---|
| Tab, `\` | Shift, Alpha |
| `m`, `o`, `c` | Menu, Optn, Calc |
| Enter, Backspace, Esc | =, Del, AC |
| F1 | ON |
| F2 | Self-test (holds SHIFT and 7 through a reset) |
| F3 | Shows or hides the hardware readout |
| Right click | Keeps a key held |
| Ctrl+C | Quits |

### Key sequences

`--headless`, `--start` and pasting into the window all take key names separated by spaces:
`SHIFT 7`, `sqrt 2 =`. `RIGHT*5` repeats a key, and `1+2=` works without spaces.
The names are in the `KEYS` table in `src/keys.rs`. Each key is pressed once the ROM is ready for it.

## How it works

| File | |
|---|---|
| `cpu.rs` | Interpreter, one instruction per call |
| `bus.rs` | Memory map, timer, key matrix, mailbox, interrupts, stop mode |
| `machine.rs` | CPU and bus together, in real time |
| `keys.rs`, `labels.rs` | Keypad, key sequences, printed labels |
| `app.rs`, `layout.rs`, `gfx.rs`, `term.rs`, `theme.rs`, `stats.rs` | The window |
| `fuzz.rs` | Fuzzer |
| `jit.rs` | Translates ROM code to x86-64 for the fuzzer |

**No ROM patches.** The calculator's ROM scans a key matrix; the PC one uses a mailbox. Both are always there,
so nothing has to detect which ROM is loaded.

**Translated code.** The fuzzer translates ROM code to x86-64, which made `--bench` more than ten times faster than
interpreting here. Anything unusual goes back to the interpreter. It needs a CPU with BMI2; set `U16_INTERPRET=1`
to do without. Both ways must give the same digests.

## Tests

    cargo test --release

Put your ROM images in `roms/` as `.bin` files (git ignores them) to include the test that compares translated code
with the interpreter, instruction by instruction. Without them it is skipped.
