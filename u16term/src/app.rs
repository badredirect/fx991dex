//! The interactive window.
use crate::{
    gfx,
    keys::{self, *},
    labels::*,
    layout::*,
    machine::*,
    stats,
    term::{self, Event},
    theme::{self, Rgb, Theme},
};
use std::{fmt::Write, time::{Duration, Instant}};

/// How long a key stays down if the terminal does not report its release.
const TAP_MS: u32 = 120;
/// How long F2 holds SHIFT and 7 after the reset.
const COMBO_MS: u32 = 700;
/// Pixels between a block and its cell edge; neighbouring keys end up twice this apart.
const SEAM: usize = 2;

pub struct App {
    m: Machine,
    theme: Theme,
    /// Block colour and Shift/Alpha state last drawn for each key, so only changes are sent again.
    faces: Vec<(Rgb, bool, bool)>,
    held: Vec<(u32, usize)>, // host key id, key index
    latched: Vec<usize>,
    timed: Vec<(usize, u32)>, // key index, ms left
    player: Player,
    /// What went wrong with the last paste.
    note: String,
    screen: Vec<bool>,
    /// Set while the window shows how slowly the real LCD follows.
    fade: Option<gfx::Fade>,
    /// The dots last drawn, and when.
    ink: Vec<f32>,
    drawn: Instant,
    layout: Layout,
    dirty: bool,
    stats: stats::Stats,
    show_stats: bool,
}
const MOUSE: u32 = u32::MAX;
/// While keys are being pasted, the calculator runs as fast as it can for this long between redraws.
const PASTE_SLICE: Duration = Duration::from_millis(12);
/// A fading LCD changes all the time, so it is only sent this often.
const FADE_REDRAW: Duration = Duration::from_millis(30);
/// How often a fading LCD looks at the display RAM.
const FADE_MS: u32 = 4;
impl App {
    pub fn new(m: Machine, light: bool) -> Self {
        App {
            m,
            theme: if light { theme::LATTE } else { theme::MOCHA },
            faces: vec![],
            held: vec![],
            latched: vec![],
            timed: vec![],
            player: Player::default(),
            note: String::new(),
            screen: vec![],
            fade: None,
            ink: vec![],
            drawn: Instant::now(),
            layout: Layout::new(true),
            dirty: true,
            stats: stats::Stats::new(),
            show_stats: true,
        }
    }
    fn down(&self, i: usize) -> bool {
        self.held.iter().any(|h| h.1 == i)
            || self.latched.contains(&i)
            || self.player.holds(i)
            || self.timed.iter().any(|t| t.0 == i)
    }
    fn press(&mut self, i: usize) {
        self.m.key(&KEYS[i], true);
        self.dirty = true
    }
    /// Lets go of a key unless something else still holds it.
    fn settle(&mut self, i: usize) {
        if !self.down(i) {
            self.m.key(&KEYS[i], false)
        }
        self.dirty = true;
    }
    /// Returns false to quit.
    fn event(&mut self, e: Event) -> bool {
        match e {
            Event::Press { name, ctrl: true, .. } => return !matches!(name.as_str(), "c" | "q"),
            Event::Paste(text) => {
                self.note.clear();
                match keys::parse(&text) {
                    Ok(keys) => self.player.add(keys),
                    Err(e) => self.note = format!("Not pasted: {e}"),
                }
                self.dirty = true;
            }
            Event::Press { name, .. } if self.player.busy() && name != "f3" && name != "f6" => {
                // Other keys would end up in the middle of the sequence.
                if name == "esc" {
                    self.player.cancel(&mut self.m);
                    self.note = "Paste stopped".into();
                    self.dirty = true
                }
            }
            Event::Mouse { .. } if self.player.busy() => {}
            Event::Press { name, .. } if name == "f2" => {
                self.timed = ["SHIFT", "7"]
                    .iter()
                    .filter_map(|n| KEYS.iter().position(|k| k.name == *n))
                    .map(|i| (i, COMBO_MS))
                    .collect();
                for i in self.timed.iter().map(|t| t.0).collect::<Vec<_>>() {
                    self.press(i)
                }
                self.m.reset();
            }
            Event::Press { name, .. } if name == "f3" => self.show_stats = !self.show_stats,
            Event::Press { name, .. } if name == "f6" => {
                self.fade = match self.fade {
                    None => Some(gfx::Fade::new(&self.m.screen())),
                    Some(_) => None,
                };
                self.note = format!("Slow LCD {}", if self.fade.is_some() { "on" } else { "off" });
                self.dirty = true;
            }
            Event::Press { id, name, tracked, .. } => {
                let Some(i) = KEYS.iter().position(|k| k.host == name || (k.name == "*" && name == "×"))
                else {
                    return true;
                };
                if !tracked {
                    self.timed.retain(|t| t.0 != i);
                    self.timed.push((i, TAP_MS))
                } else if !self.held.iter().any(|h| h.0 == id) {
                    self.held.push((id, i))
                }
                self.note.clear();
                self.press(i);
            }
            Event::Release { id } => self.release(id),
            Event::Mouse { button, x, y, down } => match (button, down, self.layout.key_at(x, y)) {
                (0, true, Some(i)) => {
                    self.held.push((MOUSE, i));
                    self.press(i)
                }
                (0, false, _) => self.release(MOUSE),
                (2, true, Some(i)) => {
                    if let Some(p) = self.latched.iter().position(|&l| l == i) {
                        self.latched.remove(p);
                        self.settle(i)
                    } else if KEYS[i].line != ON {
                        self.latched.push(i);
                        self.press(i)
                    }
                }
                _ => {}
            },
        }
        true
    }
    fn release(&mut self, id: u32) {
        if let Some(p) = self.held.iter().position(|h| h.0 == id) {
            let i = self.held.remove(p).1;
            self.settle(i)
        }
    }
    pub fn run(mut self) {
        let (mut last, mut buf, mut clear) = (Instant::now(), vec![], true);
        loop {
            let Some(b) = term::read(8) else { return };
            buf.extend(b);
            for e in term::parse(&mut buf) {
                if !self.event(e) {
                    return;
                }
            }
            let ms = last.elapsed().as_millis() as u32;
            if ms == 0 {
                continue;
            }
            last += Duration::from_millis(ms as u64);
            if self.player.busy() {
                let start = Instant::now();
                while self.player.busy() && start.elapsed() < PASTE_SLICE {
                    self.dirty |= self.player.run(&mut self.m, 5);
                    self.follow(5)
                }
            } else if self.fade.is_some() {
                let mut left = ms.min(50);
                while left > 0 {
                    let step = left.min(FADE_MS);
                    self.m.run_ms(step);
                    self.follow(step);
                    left -= step
                }
            } else {
                self.m.run_ms(ms.min(50))
            }
            let expired: Vec<usize> = self.timed.iter().filter(|t| t.1 <= ms).map(|t| t.0).collect();
            self.timed.retain_mut(|t| {
                t.1 = t.1.saturating_sub(ms);
                t.1 > 0
            });
            for i in expired {
                self.settle(i)
            }
            let l = Layout::new(self.show_stats);
            if l != self.layout {
                clear = true
            }
            self.layout = l;
            self.draw(std::mem::take(&mut clear));
        }
    }
    /// Lets a slow LCD follow the display RAM for `ms`.
    fn follow(&mut self, ms: u32) {
        if let Some(f) = &mut self.fade {
            f.step(&self.m.screen(), ms)
        }
    }
    /// Block colour and text colour.
    fn face(&self, i: usize, screen: &[bool]) -> (Rgb, Rgb) {
        let (t, k) = (&self.theme, &KEYS[i]);
        let base = match k.name {
            "DEL" | "AC" => return if self.down(i) { (t.raised3, t.text) } else { (t.accent, t.on_accent) },
            "SHIFT" if screen[ICON_SHIFT] => t.raised3,
            "ALPHA" if screen[ICON_ALPHA] => t.raised3,
            _ if k.row >= 5 => t.raised2,
            // The silver keys: Shift, Alpha, Menu, On and the cursor pad.
            _ if k.row == 0 || ["LEFT", "DOWN"].contains(&k.name) => t.raised,
            _ => t.panel,
        };
        (if self.down(i) { t.raised3 } else { base }, t.text)
    }
    fn draw(&mut self, clear: bool) {
        let l = self.layout;
        let s = self.m.screen();
        let changed = clear || s != self.screen;
        let sampled = self.stats.sample(&self.m) && l.stats;
        let ink = self.fade.as_ref().map_or_else(|| gfx::solid(&s), |f| f.0.clone());
        let redraw =
            clear || ink != self.ink && (self.fade.is_none() || self.drawn.elapsed() >= FADE_REDRAW);
        if !(changed || redraw || self.dirty || sampled) {
            return;
        }
        let mut o = String::from("\x1b[?2026h");
        if clear {
            o.push_str("\x1b[0m\x1b[2J\x1b_Ga=d,d=A,q=2\x1b\\");
            self.faces.clear()
        }
        if !l.fits {
            if clear {
                write!(o, "\x1b[HThe window is too small. It needs about {} × {} cells.", MIN.0, MIN.1)
                    .unwrap()
            }
        } else {
            let fg = |c: Rgb| format!("\x1b[38;2;{};{};{}m", c[0], c[1], c[2]);
            if changed {
                // Indicator flags live in display RAM row 0; the arrows mean there is more to scroll to.
                let on: String = [
                    (ICON_SHIFT, "Shift"),
                    (ICON_ALPHA, "Alpha"),
                    (47, "D"),
                    (55, "Math"),
                    (143, "▼"),
                    (151, "▲"),
                ]
                .iter()
                .filter(|i| s[i.0])
                .map(|i| format!("{}  ", i.1))
                .collect();
                write!(
                    o,
                    "\x1b[{};{}H{}{on:w$}\x1b[0m",
                    l.top + 1,
                    l.left + 1,
                    fg(self.theme.text2),
                    w = l.width
                )
                .unwrap();
            }
            if redraw {
                write!(
                    o,
                    "\x1b[{};{}H{}",
                    l.top + 2,
                    l.left + 1,
                    gfx::lcd(&ink, l.lcd_w, l.width * l.cw, l.lcd_h * l.ch)
                )
                .unwrap();
            }
            for (i, k) in KEYS.iter().enumerate() {
                let (color, text) = self.face(i, &s);
                let (on_shift, on_alpha) = (s[ICON_SHIFT], s[ICON_ALPHA]);
                let old = self.faces.get(i).copied();
                let new = (color, on_shift, on_alpha);
                if old == Some(new) {
                    continue;
                }
                if i < self.faces.len() {
                    self.faces[i] = new
                } else {
                    self.faces.push(new)
                }
                let (x, y, w, h) = l.key(k);
                let (bx, by) = (x + SEAM, y + SEAM);
                if old.map(|f| f.0) != Some(color) {
                    write!(
                        o,
                        "\x1b[{};{}H{}",
                        by / l.ch + 1,
                        bx / l.cw + 1,
                        gfx::block(100 + i, bx % l.cw, by % l.ch, w - 2 * SEAM, h - 2 * SEAM, color)
                    )
                    .unwrap();
                }
                // Whole cells inside the key; blanking them removes the previous label.
                let (first, end) = (x.div_ceil(l.cw), (x + w) / l.cw);
                let mut put = |row: usize, parts: &[(&str, Rgb, bool)]| {
                    let len: usize = parts.iter().map(|p| p.0.chars().count()).sum();
                    let space = (2 * x + w).saturating_sub(len * l.cw);
                    let col = space.div_ceil(2 * l.cw);
                    // Round the other way if the label would touch the right edge.
                    let col =
                        if (col + len) * l.cw + 2 * SEAM > x + w - SEAM { space / (2 * l.cw) } else { col };
                    write!(
                        o,
                        "\x1b[{};{}H{:n$}\x1b[{};{}H",
                        row + 1,
                        first + 1,
                        "",
                        row + 1,
                        col + 1,
                        n = end - first
                    )
                    .unwrap();
                    for (t, c, bold) in parts {
                        write!(o, "{}{}{t}\x1b[0m", if *bold { "\x1b[1m" } else { "" }, fg(*c)).unwrap()
                    }
                };
                let t = &self.theme;
                let (row, cells) = (l.label_row(k), end - first);
                let name = label(k.name);
                let shift = second(k.name, true).unwrap_or("");
                let alpha = second(k.name, false).unwrap_or("");
                let tint = |c: Rgb| if color == t.accent { t.on_accent } else { c };
                let len = |p: &(&str, Rgb, bool)| p.0.chars().count();
                let gap = (" ", text, false);

                // Main label, with the host key below it or, on low keys, beside it.
                let pad = ["UP", "DOWN", "LEFT", "RIGHT"].contains(&k.name);
                let main = match k.name {
                    "SHIFT" => t.shift,
                    "ALPHA" => t.alpha,
                    _ if (on_shift || on_alpha) && k.name != "ON" && !pad => tint(t.text2),
                    _ => text,
                };
                let main = (name, main, k.row >= 5 && !(on_shift || on_alpha));
                let tip = (hint(k), tint(t.text2), false);
                if l.pitch(k) > 3 {
                    put(row, &[main]);
                    if !pad {
                        put(row + 1, &[tip])
                    }
                } else if len(&tip) > 0 && len(&main) + len(&tip) + 2 <= cells {
                    put(row, &[main, gap, tip])
                } else {
                    put(row, &[main])
                }

                // Labels above the key: Shift on the left, Alpha or a mode function on the right, a single one centred.
                if !pad {
                    let above = l.key_row(k);
                    let blue = if on_shift || on_alpha { t.text2 } else { t.mode };
                    let shift = (shift, if on_alpha { t.text2 } else { t.shift }, on_shift);
                    let mut right = if alpha.is_empty() {
                        (mode_label(k.name), blue, false)
                    } else {
                        (alpha, if on_shift { t.text2 } else { t.alpha }, on_alpha)
                    };
                    if len(&shift) + len(&right) + 2 > cells {
                        right.0 = short(right.0)
                    }
                    if k.name == "ENG" {
                        put(above, &[("∠", blue, false), gap, shift, gap, right])
                    } else if len(&shift) == 0 || len(&right) == 0 {
                        put(above, &[shift, right])
                    } else {
                        let fill = " ".repeat(cells.saturating_sub(len(&shift) + len(&right) + 1));
                        put(above, &[shift, (&fill, text, false), right]);
                    }
                }
            }
            if l.stats && (clear || sampled) {
                let (x, y) = (l.left + l.width + GAP, l.top + 1);
                let mut lines = self.stats.lines(&self.m);
                lines.truncate(l.help_row() - y);
                if clear {
                    write!(
                        o,
                        "\x1b[{};{}H{}",
                        y + 1,
                        x + 1,
                        gfx::block(2, 0, 0, stats::WIDTH * l.cw, lines.len() * l.ch, self.theme.panel)
                    )
                    .unwrap();
                }
                for (i, (name, value)) in lines.iter().enumerate() {
                    write!(o, "\x1b[{};{}H", y + i + 1, x + 2).unwrap();
                    let w = stats::WIDTH - 2;
                    if value.is_empty() {
                        write!(o, "\x1b[1m{}{name:w$}\x1b[0m", fg(self.theme.text)).unwrap()
                    } else {
                        write!(
                            o,
                            "{}{name}{}{value:>w$}\x1b[0m",
                            fg(self.theme.text2),
                            fg(self.theme.text),
                            w = w - name.chars().count()
                        )
                        .unwrap()
                    }
                }
            }
            if clear || self.dirty {
                let status = self.m.cpu.fault.map_or_else(
                    || match &self.note {
                        _ if self.player.busy() => {
                            format!("Pasting {}/{}  Esc stops", self.player.done(), self.player.total)
                        }
                        n if n.is_empty() => "F3 stats  F6 slow LCD  Right-click holds".into(),
                        n => n.clone(),
                    },
                    |f| format!("CPU fault at {:05x}. F1 resets", f.0),
                );
                let quit = "Ctrl+C quits";
                let status: String = status.chars().take(l.width.saturating_sub(quit.len() + 1)).collect();
                write!(
                    o,
                    "\x1b[{};{}H{}{status:w$}{quit}\x1b[0m",
                    l.help_row() + 1,
                    l.left + 1,
                    fg(self.theme.text2),
                    w = l.width - quit.len()
                )
                .unwrap();
            }
        }
        term::write(&(o + "\x1b[?2026l"));
        self.dirty = false;
        self.screen = s;
        if redraw {
            self.ink = ink;
            self.drawn = Instant::now()
        }
    }
}
