//! Where things go in the window.
use crate::{gfx, keys::*, machine::WIDTH, stats, term};

/// Everything is in terminal cells unless the name says pixels.
#[derive(Clone, Copy, PartialEq)]
pub struct Layout {
    cols: usize,
    rows: usize,
    /// Size of a cell in pixels.
    pub cw: usize,
    pub ch: usize,
    /// Rows per key row, for the function keys and for the number block.
    pitch: (usize, usize),
    pub width: usize,
    pub left: usize,
    pub top: usize,
    pub lcd_h: usize,
    /// In pixels.
    pub lcd_w: usize,
    /// Whether there is room for the stats panel.
    pub stats: bool,
    pub fits: bool,
}
/// Paper around the LCD, in pixels.
const PAD: usize = 10;
/// Columns between the keypad and the stats panel.
pub const GAP: usize = 1;
/// Smallest usable window, in cells.
pub const MIN: (usize, usize) = (42, 25);
impl Layout {
    /// Leaves room for the stats panel if asked to and if the window is wide enough.
    pub fn new(stats: bool) -> Self {
        if stats {
            let l = Self::with(stats::WIDTH + GAP);
            if l.fits {
                return l;
            }
        }
        Self::with(0)
    }
    fn with(side: usize) -> Self {
        let (cols, rows, cw, ch) = term::size();
        // Rows per key row, for the function keys and for the number block. The first row holds the printed labels.
        let at = |pitch: (usize, usize)| {
            // Keys are a third wider than tall, like the real ones, but never too narrow for their labels.
            let (y0, y1) = span(pitch.1, ch);
            let width = ((y1 - y0) * 8 / cw).max(54).min(cols.saturating_sub(side));
            // One row each for indicators, the gap under the LCD, and the help line.
            let keys = 5 * pitch.0 + 4 * pitch.1 + 3;
            let spare = rows.saturating_sub(keys);
            let want = (width * cw).saturating_sub(2 * PAD);
            let lcd_w = want.min((spare * ch).saturating_sub(PAD) * WIDTH / gfx::LCD_ROWS);
            let lcd_h = (gfx::lcd_height(lcd_w) + PAD).div_ceil(ch);
            let used = keys + lcd_h;
            let fits = lcd_w >= WIDTH && width >= MIN.0 && used <= rows;
            Layout {
                cols,
                rows,
                cw,
                ch,
                pitch,
                width,
                left: cols.saturating_sub(width + side) / 2,
                top: rows.saturating_sub(used) / 2,
                lcd_h,
                lcd_w,
                stats: side > 0,
                fits,
            }
        };
        // The largest keys that still let the display fill its panel.
        let options: Vec<Layout> =
            [(6, 6), (4, 4), (3, 4), (3, 3), (2, 2)].into_iter().map(at).filter(|l| l.fits).collect();
        options
            .iter()
            .find(|l| l.lcd_w + 2 * PAD >= l.width * l.cw)
            .or(options.iter().max_by_key(|l| l.lcd_w))
            .copied()
            .unwrap_or(at((2, 2)))
    }
    pub fn keys_top(&self) -> usize {
        self.top + self.lcd_h + 2
    }
    pub fn pitch(&self, k: &Key) -> usize {
        if k.row >= 5 {
            self.pitch.1
        } else {
            self.pitch.0
        }
    }
    /// Pixel rectangle of a key. The number block has five keys across the same width as six,
    /// and the cursor keys form one pad in the middle of the first two rows.
    pub fn key(&self, k: &Key) -> (usize, usize, usize, usize) {
        let n = if k.row >= 5 { 5 } else { 6 };
        let edge = |c: usize, n: usize| self.left * self.cw + c * self.width * self.cw / n;
        let (y0, y1) = span(self.pitch(k), self.ch);
        let top = self.key_row(k) * self.ch + y0;
        let pad = |i: usize| edge(2, 6) + i * (edge(4, 6) - edge(2, 6)) / 3;
        let first = self.keys_top() * self.ch + y0;
        let tall = self.pitch.0 * self.ch + y1 - y0;
        match k.name {
            "LEFT" => (pad(0), first, pad(1) - pad(0), tall),
            "RIGHT" => (pad(2), first, pad(3) - pad(2), tall),
            "UP" | "DOWN" => (pad(1), top, pad(2) - pad(1), y1 - y0),
            _ => {
                let c = k.col as usize;
                (edge(c, n), top, edge(c + 1, n) - edge(c, n), y1 - y0)
            }
        }
    }
    /// Text row of the labels printed above a key.
    pub fn key_row(&self, k: &Key) -> usize {
        let r = k.row as usize;
        self.keys_top() + r.min(5) * self.pitch.0 + r.saturating_sub(5) * self.pitch.1
    }
    /// Text row of a key's main label.
    pub fn label_row(&self, k: &Key) -> usize {
        if matches!(k.name, "LEFT" | "RIGHT") {
            return self.keys_top() + self.pitch.0;
        }
        self.key_row(k) + self.pitch(k) / 2
    }
    pub fn help_row(&self) -> usize {
        self.keys_top() + 5 * self.pitch.0 + 4 * self.pitch.1
    }
    pub fn key_at(&self, x: usize, y: usize) -> Option<usize> {
        KEYS.iter().position(|k| {
            let (l, t, w, h) = self.key(k);
            (l..l + w).contains(&x) && (t..t + h).contains(&y)
        })
    }
}

/// Top and bottom of a key in pixels, from the top of its label row.
fn span(pitch: usize, ch: usize) -> (usize, usize) {
    match pitch {
        2 => (ch, 2 * ch),
        3 => (ch * 4 / 5, ch * 11 / 5),
        p => (ch, p * ch),
    }
}
