# Glitches

Ways to confuse the fx-991DE X with its own keys. No hardware or modified ROM is needed.

Every recipe here was run in [`u16term`](../u16term/) on both ROMs in [`rom/`](../rom/), and the screenshots come from those runs.
"Real" is the ROM read from a calculator, "PC" the one from Casio's PC emulator. They do not always behave the same.
On an actual calculator, only the split constant has been confirmed. One also showed a line much like the garbage line below.

To replay a recipe:

    ./target/release/u16term ROM --headless "KEYS"

`/` is the ÷ key and `sqrt*14` means 14 presses. The other names are in the [emulator's README](../u16term/README.md).
Start in Calculate mode with an empty line. If the calculator hangs, press ON.

## Splitting a constant

    / 1 SHIFT 7 2 3 SHIFT CALC LEFT

That is ÷ 1, the constant *e*, SOLVE, then left. It looks harmless:

![÷(1e)](images/split.png)

*e* is stored as two bytes, `fd 46`: "constant" and its number. A line that starts with ÷ makes the ROM add brackets,
and the way out of the failed SOLVE does not move the cursor along with them. The cursor is now between the two bytes,
and whatever is typed next lands there.

## Reading the ROM as text

After the split, press one more key. Its code takes the place of the constant's number. The ROM does not check that
against the size of its name table, so it prints whatever lies beyond the end. The `E` is the leftover `46`.

| Key | Real | PC |
|---|---|---|
| `sin` | ![](images/read-sin-real.png) | ![](images/read-sin-pc.png) |
| `SHIFT 1/x` | ![](images/read-inv-real.png) | ![](images/read-inv-pc.png) |
| `SHIFT /` | ![](images/read-sdiv-real.png) | ![](images/read-sdiv-pc.png) |
| `/` | ![](images/read-div-real.png) | ![](images/read-div-pc.png) |
| `+` | ![](images/read-plus-real.png) | ![](images/read-plus-pc.png) |
| `ln` | ![](images/read-ln-real.png) | ![](images/read-ln-pc.png) |
| `(` | ![](images/read-par-real.png) | ![](images/read-par-pc.png) |

Most of it is pieces of unit names. The noise in the last two rows is ROM data drawn as characters.

## Reading the ROM as numbers

The false constant also has a value. After the extra key, this removes everything except `1` and the constant, and calculates:

    RIGHT DEL RIGHT DEL UP RIGHT DEL RIGHT DEL =

| Key | Result, same on both ROMs |
|---|---|
| `sin` | 0 |
| `/` | −6.010175×10⁷⁶ |
| `+` | 3.010418×10⁻⁴⁰ |
| `ln` | 4.01098×10⁻⁴² |
| `(` | an empty result line |
| `SHIFT 1/x`, `SHIFT /` | maths error |

![−6.010175×10⁷⁶](images/value-div.png)

Each constant is 10 bytes: 8 of digits, then exponent and sign. Constant *n* is at `0x3288 + 10 × (n − 0x46)` in the
real ROM and at `0x32a2 + …` in the PC one. For `ln`, *n* is `75`, and the bytes there are
`00 00 00 00 04 01 09 80 66 50`: digits that belong to something else.

## Typing characters that have no key

After the split, insert a unit conversion instead of a single key. Conversions are two bytes as well, `fe nn`.
The leftover `fd` pairs up with the `fe`, and `nn` is left as a token of its own.

1. Split: `/ 1 SHIFT 7 2 3 SHIFT CALC LEFT`
2. Insert a conversion from the table
3. Remove the leftovers: `RIGHT DEL RIGHT DEL LEFT DEL DEL DEL DEL RIGHT`

| Step 2 | Token | Shows |
|---|---|---|
| `SHIFT 8 1 2` | `02` | `@` |
| `SHIFT 8 DOWN DOWN 3 8` | `24` | `$` |
| `SHIFT 8 2 6` | `3a` | bold `A` |
| `SHIFT 8 3 DOWN 7` | `51` | `∫(` as plain text |
| `SHIFT 8 DOWN 2 7` | `63` | `R(` |
| `SHIFT 8 DOWN DOWN 3 1` | `19` | an empty box |

Repeat all three steps to add more. Eight times `@`:

![@@@@@@@@](images/ats.png)

All of these look the same on both ROMs.

## Formulas nested too deeply

The ROM can only lay out a formula nested up to a certain depth. Past that it goes back to a saved copy of the line
and tries again, without checking whether the copy can be laid out. It then either draws the line wrongly
or never gets out of the loop. This cause was traced in the PC ROM only.

**Overlapping bars**, the same on both:

    SHIFT ( SHIFT ( SHIFT ( SHIFT ( SHIFT ( SHIFT ( SHIFT ( SHIFT ( SHIFT ( SHIFT ( SHIFT ( 1 / 1 ( 1 / 1 ( 1 1 ( CALC AC LEFT

![Overlapping bars](images/bars.png)

**Spiral of e**, the same on both:

    SHIFT ln SHIFT ln SHIFT ln SHIFT ln SHIFT ln SHIFT ln ln SHIFT ln SHIFT ln SHIFT ln / 1 ( / 1 ( / 1 ( / 1 ( CALC AC LEFT

![A row of shrinking e](images/spiral.png)

**Garbage line** on the real ROM. The PC ROM hangs at its error screen until ON is pressed:

    sqrt*14 DEL 1 / 1 ( 1 / 1 ( 1 / 1 CALC RIGHT

| Real | PC |
|---|---|
| ![](images/flat-real.png) | ![](images/flat-pc.png) |

**Root without its bar** on the PC ROM. Here it is the real one that hangs until ON:

    sqrt sqrt 1 / 1 ( 1 / 1 ( 1 / 1 ( SHIFT + SHIFT + sin*15 CALC RIGHT

| Real | PC |
|---|---|
| ![](images/nobar-real.png) | ![](images/nobar-pc.png) |

**Screen full of lines** on the PC ROM. The real one only shows a small remnant:

    1 a/b*5 sqrt*4 SHIFT ( ( / 1 ( / 1 ( / 1 ( CALC LEFT

| Real | PC |
|---|---|
| ![](images/lines-real.png) | ![](images/lines-pc.png) |

## Can this run code?

Not that we know of. The CPU fetches instructions only from ROM, so nothing typed into memory can run.
The glitches change the formula and what is drawn. None of them was seen to reach the stack.
