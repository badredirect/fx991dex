//! Draws the LCD and key faces with the Kitty graphics protocol.
use crate::machine::{HEIGHT, WIDTH};
use std::fmt::Write;

const PAPER: [u8; 3] = [214, 224, 205];
const INK: [u8; 3] = [24, 34, 44];
/// Row 0 of display RAM holds icon flags, not pixels.
pub const LCD_ROWS: usize = HEIGHT - 1;

/// The LCD, `lw` pixels wide, centred on a paper-coloured block of `w` x `h` pixels.
/// Any width works: each output pixel blends the LCD dots it covers.
pub fn lcd(screen: &[bool], lw: usize, w: usize, h: usize) -> String {
    let lh = lcd_height(lw);
    let (left, top) = ((w - lw) / 2, (h - lh) / 2);
    // For each output pixel: the first dot, and its share of the pixel. The rest belongs to the next dot.
    let spans = |out: usize, dots: usize| -> Vec<(usize, f32)> {
        let step = dots as f32 / out as f32;
        (0..out)
            .map(|i| {
                let a = i as f32 * step;
                let dot = (a as usize).min(dots - 1);
                let share = if dot + 1 == dots { 1.0 } else { ((dot as f32 + 1.0 - a) / step).min(1.0) };
                (dot, share)
            })
            .collect()
    };
    let (xs, ys) = (spans(lw, WIDTH), spans(lh, LCD_ROWS));
    let dot = |x: usize, y: usize| (x < WIDTH && y < LCD_ROWS && screen[(y + 1) * WIDTH + x]) as u8 as f32;
    let mut rgb = PAPER.repeat(w * h);
    for (oy, &(y, fy)) in ys.iter().enumerate() {
        for (ox, &(x, fx)) in xs.iter().enumerate() {
            let row = |y| dot(x, y) * fx + dot(x + 1, y) * (1.0 - fx);
            let ink = row(y) * fy + row(y + 1) * (1.0 - fy);
            if ink > 0.0 {
                let i = ((top + oy) * w + left + ox) * 3;
                for c in 0..3 {
                    rgb[i + c] = (PAPER[c] as f32 + (INK[c] as f32 - PAPER[c] as f32) * ink).round() as u8
                }
            }
        }
    }
    image(1, w, h, &rgb, "")
}
pub fn lcd_height(lw: usize) -> usize {
    lw * LCD_ROWS / WIDTH
}
/// A flat block behind the text, offset by `x`, `y` pixels from the cursor's cell.
pub fn block(id: usize, x: usize, y: usize, w: usize, h: usize, color: [u8; 3]) -> String {
    image(id, w, h, &color.repeat(w * h), &format!(",X={x},Y={y},z=-1"))
}
fn image(id: usize, w: usize, h: usize, rgb: &[u8], extra: &str) -> String {
    let data = base64(rgb);
    let mut out = String::with_capacity(data.len() + data.len() / 200);
    let count = data.len().div_ceil(4096);
    for (i, chunk) in data.as_bytes().chunks(4096).enumerate() {
        let more = (i + 1 < count) as u8;
        if i == 0 {
            write!(out, "\x1b_Ga=T,f=24,s={w},v={h},i={id},p=1,q=2,C=1{extra},m={more};").unwrap()
        } else {
            write!(out, "\x1b_Gq=2,m={more};").unwrap()
        }
        out.push_str(std::str::from_utf8(chunk).unwrap());
        out.push_str("\x1b\\");
    }
    out
}

fn base64(data: &[u8]) -> String {
    const T: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(data.len().div_ceil(3) * 4);
    for c in data.chunks(3) {
        let v = (c[0] as u32) << 16 | (*c.get(1).unwrap_or(&0) as u32) << 8 | *c.get(2).unwrap_or(&0) as u32;
        for i in 0..4 {
            out.push(if i <= c.len() { T[(v >> (18 - 6 * i) & 63) as usize] as char } else { '=' });
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn base64_padding() {
        assert_eq!([&b"M"[..], b"Ma", b"Man"].map(base64), ["TQ==", "TWE=", "TWFu"]);
    }
}
