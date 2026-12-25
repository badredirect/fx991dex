//! Ties CPU and bus together and paces them.
use crate::{
    bus::Bus,
    cpu::Cpu,
    keys::{Key, ON},
};

pub const WIDTH: usize = 192;
pub const HEIGHT: usize = 64; // row 0 holds the status icons
/// Where the Shift and Alpha indicators are in row 0.
pub const ICON_SHIFT: usize = 7;
pub const ICON_ALPHA: usize = 15;
/// Measured: on a real fx-991DE X the cursor blinks 1.024 times a second, once every 8000 ticks.
pub const TICKS_PER_SEC: u32 = 8192;
/// Measured: the sum of x from 0 to 10000 takes 17.5 s on a real fx-991DE X and 19.25 million
/// instructions. An average, as every instruction counts the same here.
pub const INSNS_PER_TICK: u32 = 134;

pub type Row = [u64; WIDTH / 64];

#[derive(Clone)]
pub struct Machine {
    pub cpu: Cpu,
    pub bus: Bus,
    /// Instructions run, and how many could have run at full speed.
    pub executed: u64,
    pub slots: u64,
    /// Time that `run_ms` still has to run, in thousandths of a tick.
    due: u32,
    /// See `remeasured`.
    remeasured: Option<u32>,
}

/// The editor's layout loop: `ADD SP,#4; ST ER0,[FP-10]; MOV ER0,ER0; BNE done; B retry`.
/// When a formula cannot be laid out, the ROM restores the last good one from a backup
/// buffer and tries again, for ever if the backup is just as bad.
const RETRY: [u16; 5] = [0xe104, 0xb0f6, 0xf005, 0xc802, 0xf200];

impl Machine {
    pub fn new(rom: Vec<u8>) -> Self {
        let remeasured = find_remeasured(&rom);
        let mut m = Machine { cpu: Cpu::default(), bus: Bus::new(rom), executed: 0, slots: 0, due: 0, remeasured };
        m.reset();
        m
    }
    pub fn reset(&mut self) {
        self.bus.reset();
        self.cpu.reset(&self.bus);
    }
    /// Where the ROM returns to after measuring the restored backup, whose result it ignores.
    pub fn remeasured(&self) -> Option<u32> {
        self.remeasured
    }
    pub fn run_ms(&mut self, ms: u32) {
        self.due += ms * TICKS_PER_SEC;
        while self.due >= 1000 {
            self.due -= 1000;
            for _ in 0..INSNS_PER_TICK {
                if self.bus.stopped {
                    break;
                }
                self.cpu.interrupt(&mut self.bus);
                self.cpu.step(&mut self.bus);
                self.executed += 1;
            }
            self.slots += INSNS_PER_TICK as u64;
            self.bus.tick();
        }
    }
    /// ON is wired to reset; every other key sits in the matrix.
    pub fn key(&mut self, k: &Key, down: bool) {
        if k.line == ON {
            if down {
                self.reset()
            }
            return;
        }
        let bit = 1 << k.input;
        if down {
            self.bus.keys[k.line] |= bit;
            self.bus.press(bit, 1 << k.line)
        } else {
            self.bus.keys[k.line] &= !bit
        }
        self.bus.poll_keys();
    }
    /// The display with a whole row packed into three words, leftmost dot in the top bit.
    pub fn rows(&self) -> [Row; HEIGHT] {
        let v = self.bus.vram();
        let rows = match self.bus.lcd_mode() {
            5 => HEIGHT,
            6 => 1,
            _ => 0,
        };
        std::array::from_fn(|y| {
            std::array::from_fn(|w| {
                if y < rows {
                    u64::from_be_bytes(v[y * 32 + w * 8..][..8].try_into().unwrap())
                } else {
                    0
                }
            })
        })
    }
    /// The same, one dot per entry.
    pub fn screen(&self) -> Vec<bool> {
        self.rows().iter().flat_map(|r| (0..WIDTH).map(|x| r[x / 64] >> (63 - x % 64) & 1 != 0)).collect()
    }
}

/// Of the calls just before the retry branch, the last draws the formula and the one before it measures.
fn find_remeasured(rom: &[u8]) -> Option<u32> {
    let words: Vec<u16> = rom.as_chunks::<2>().0.iter().map(|w| u16::from_le_bytes([w[0], w[1]])).collect();
    let end = words.windows(RETRY.len()).position(|w| w == RETRY)?;
    let mut returns = (end.saturating_sub(0x180)..=end).rev().filter(|&i| words[i..i + 2] == RETRY[..2]);
    returns.nth(1).map(|i| i as u32 * 2)
}

/// A screen as text, two rows of dots to a line, without the status icons or empty lines at the end.
pub fn half_blocks(screen: &[bool]) -> Vec<String> {
    let dot = |x: usize, y: usize| screen.get(y * WIDTH + x).is_some_and(|&d| d);
    let mut lines: Vec<String> = (1..HEIGHT)
        .step_by(2)
        .map(|y| {
            let line: String = (0..WIDTH)
                .map(|x| match (dot(x, y), dot(x, y + 1)) {
                    (true, true) => '█',
                    (true, false) => '▀',
                    (false, true) => '▄',
                    _ => ' ',
                })
                .collect();
            line.trim_end().to_string()
        })
        .collect();
    while lines.last().is_some_and(|l| l.is_empty()) {
        lines.pop();
    }
    lines
}
