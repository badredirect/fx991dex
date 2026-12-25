//! Raw terminal handling, capability detection and input parsing.
use std::{
    io::Write,
    time::{Duration, Instant},
};

pub struct Term {
    saved: libc::termios,
}

pub fn write(s: &str) {
    let mut o = std::io::stdout().lock();
    let _ = o.write_all(s.as_bytes()).and_then(|_| o.flush());
}
impl Term {
    pub fn new() -> std::io::Result<Self> {
        unsafe {
            let mut t: libc::termios = std::mem::zeroed();
            if libc::tcgetattr(0, &mut t) != 0 {
                return Err(std::io::Error::last_os_error());
            }
            let saved = t;
            libc::cfmakeraw(&mut t);
            libc::tcsetattr(0, libc::TCSANOW, &t);
            Ok(Term { saved })
        }
    }
    /// Alternate screen, hidden cursor, mouse, and pastes marked as such, and Kitty keyboard events with releases.
    pub fn enter(&self) {
        write("\x1b[?1049h\x1b[?25l\x1b[?1000h\x1b[?1006h\x1b[?1016h\x1b[?2004h\x1b[>15u")
    }
}
impl Drop for Term {
    fn drop(&mut self) {
        write(
            "\x1b_Ga=d,d=A,q=2\x1b\\\x1b[<u\x1b[?2004l\x1b[?1016l\x1b[?1006l\x1b[?1000l\x1b[?25h\x1b[?1049l",
        );
        unsafe {
            libc::tcsetattr(0, libc::TCSAFLUSH, &self.saved);
        }
    }
}

/// Waits up to `ms` for input. `None` means the terminal is gone.
pub fn read(ms: i32) -> Option<Vec<u8>> {
    let mut p = libc::pollfd { fd: 0, events: libc::POLLIN, revents: 0 };
    let mut b = [0u8; 4096];
    unsafe {
        if libc::poll(&mut p, 1, ms) <= 0 {
            return Some(vec![]);
        }
        let n = libc::read(0, b.as_mut_ptr().cast(), b.len());
        if n <= 0 {
            None
        } else {
            Some(b[..n as usize].to_vec())
        }
    }
}
/// Columns, rows, and cell size in pixels.
pub fn size() -> (usize, usize, usize, usize) {
    let mut w: libc::winsize = unsafe { std::mem::zeroed() };
    unsafe { libc::ioctl(1, libc::TIOCGWINSZ, &mut w) };
    let (c, r) = ((w.ws_col as usize).max(1), (w.ws_row as usize).max(1));
    let (cw, ch) = (w.ws_xpixel as usize / c, w.ws_ypixel as usize / r);
    if cw == 0 || ch == 0 {
        (c, r, 8, 16)
    } else {
        (c, r, cw, ch)
    }
}
pub struct Caps {
    pub graphics: bool,
    pub light: bool,
}
/// Asks for Kitty graphics and the background colour, then for device attributes, which every terminal answers.
pub fn detect() -> Caps {
    write("\x1b_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\x1b\\\x1b]11;?\x1b\\\x1b[c");
    let (mut buf, end) = (Vec::new(), Instant::now() + Duration::from_millis(1000));
    while Instant::now() < end {
        let Some(b) = read(50) else { break };
        buf.extend(b);
        if let Some(c) = parse_caps(&String::from_utf8_lossy(&buf)) {
            return c;
        }
    }
    Caps { graphics: false, light: false }
}
/// `None` until the device attributes reply has arrived.
fn parse_caps(s: &str) -> Option<Caps> {
    s.rsplit_once("\x1b[?")?.1.strip_suffix('c')?;
    let light = s.split_once("]11;rgb:").is_some_and(|(_, c)| {
        let v: Vec<u32> =
            c.splitn(3, '/').filter_map(|p| u32::from_str_radix(p.get(..2)?, 16).ok()).collect();
        v.len() == 3 && v[0] * 3 + v[1] * 6 + v[2] > 1280
    });
    Some(Caps { graphics: s.contains("_Gi=31;OK"), light })
}

#[derive(Debug, PartialEq, Clone)]
pub enum Event {
    /// `id` stays the same between press and release, whatever Shift does in between.
    Press {
        id: u32,
        name: String,
        ctrl: bool,
        tracked: bool,
    },
    Release {
        id: u32,
    },
    /// Position in pixels.
    Mouse {
        button: u8,
        x: usize,
        y: usize,
        down: bool,
    },
    Paste(String),
}
fn key_name(c: u32) -> String {
    match c {
        9 => "tab".into(),
        13 | 10 | 57414 => "enter".into(),
        27 => "esc".into(),
        127 | 8 => "backspace".into(),
        57399..=57408 => (c - 57399).to_string(),
        57409..=57413 => [".", "/", "*", "-", "+"][(c - 57409) as usize].into(),
        57417 => "left".into(),
        57418 => "right".into(),
        57419 => "up".into(),
        57420 => "down".into(),
        _ => char::from_u32(c).map(String::from).unwrap_or_default(),
    }
}
const PASTE: &[u8] = b"\x1b[200~";
const PASTE_END: &[u8] = b"\x1b[201~";
/// Consumes complete events from `buf`; an incomplete sequence stays for the next read.
pub fn parse(buf: &mut Vec<u8>) -> Vec<Event> {
    let mut out = vec![];
    let mut i = 0;
    while i < buf.len() {
        let b = &buf[i..];
        if let Some(text) = b.strip_prefix(PASTE) {
            let Some(n) = text.windows(PASTE_END.len()).position(|w| w == PASTE_END) else { break };
            out.push(Event::Paste(String::from_utf8_lossy(&text[..n]).into_owned()));
            i += PASTE.len() + n + PASTE_END.len();
            continue;
        }
        if b[0] == 0x1b && b.len() > 2 && b[1] == b'O' {
            if let Some(n) = final_name(b[2], 0) {
                out.push(legacy(n, b[2] as u32 + 0x1000))
            }
            i += 3;
        } else if b[0] == 0x1b && b.len() > 1 && b[1] == b'[' {
            let Some(e) = b[2..].iter().position(|c| (0x40..0x7f).contains(c)) else { break };
            let body = String::from_utf8_lossy(&b[2..2 + e]).into_owned();
            out.extend(csi(&body, b[2 + e]));
            i += e + 3;
        } else {
            let len = match b[0] {
                0..=0x7f => 1,
                0xc0..=0xdf => 2,
                0xe0..=0xef => 3,
                0xf0.. => 4,
                _ => 1,
            };
            if b.len() < len {
                break;
            }
            if let Some(c) = std::str::from_utf8(&b[..len]).ok().and_then(|s| s.chars().next()) {
                let ctrl = matches!(c as u32, 1..=26) && !matches!(c as u32, 8 | 9 | 10 | 13);
                let c = if ctrl { c as u32 + 96 } else { c as u32 };
                out.push(Event::Press { id: c, name: key_name(c), ctrl, tracked: false });
            }
            i += len;
        }
    }
    buf.drain(..i);
    out
}
fn legacy(name: &str, id: u32) -> Event {
    Event::Press { id, name: name.into(), ctrl: false, tracked: false }
}
fn final_name(f: u8, num: u32) -> Option<&'static str> {
    Some(match (f, num) {
        (b'A', _) => "up",
        (b'B', _) => "down",
        (b'C', _) => "right",
        (b'D', _) => "left",
        (b'P', _) | (b'~', 11) => "f1",
        (b'Q', _) | (b'~', 12) => "f2",
        (b'R', _) | (b'~', 13) => "f3",
        (b'~', 17) => "f6",
        (b'~', 3) => "backspace",
        _ => return None,
    })
}
fn csi(body: &str, f: u8) -> Option<Event> {
    if let Some(m) = body.strip_prefix('<') {
        let v: Vec<usize> = m.split(';').filter_map(|x| x.parse().ok()).collect();
        let [b, x, y] = v[..] else { return None };
        return (b < 3).then(|| Event::Mouse {
            button: b as u8,
            x: x.saturating_sub(1),
            y: y.saturating_sub(1),
            down: f == b'M',
        });
    }
    let mut parts =
        body.split(';').map(|p| p.split(':').map(|n| n.parse::<u32>().unwrap_or(0)).collect::<Vec<_>>());
    let (key, mods) = (parts.next()?, parts.next());
    let modifiers = mods.as_ref().map_or(0, |m| m[0].saturating_sub(1));
    let kind = mods.as_ref().and_then(|m| m.get(1).copied());
    let (id, name) = if f == b'u' {
        let shown = key.get(1).copied().filter(|&k| modifiers & 1 != 0 && k != 0).unwrap_or(key[0]);
        (key[0], key_name(shown))
    } else {
        (f as u32 + 0x1000 + (key[0] << 16) * (f == b'~') as u32, final_name(f, key[0])?.to_string())
    };
    if kind == Some(3) {
        return Some(Event::Release { id });
    }
    // Only an enhanced terminal reports `u` keys or event types, so only then expect a release.
    Some(Event::Press { id, name, ctrl: modifiers & 4 != 0, tracked: f == b'u' || kind.is_some() })
}

#[cfg(test)]
mod tests {
    use super::*;
    fn one(s: &str) -> Event {
        parse(&mut s.as_bytes().to_vec()).remove(0)
    }
    #[test]
    fn capabilities() {
        let caps = |s| parse_caps(s).map(|c| (c.graphics, c.light));
        assert_eq!(
            caps("\x1b_Gi=31;OK\x1b\\\x1b]11;rgb:0707/0707/0909\x1b\\\x1b[?62;22c"),
            Some((true, false))
        );
        assert_eq!(caps("\x1b]11;rgb:efef/f1f1/f5f5\x07\x1b[?64;22c"), Some((false, true)));
        assert_eq!(caps("\x1b[?64;2"), None);
    }
    #[test]
    fn keys() {
        assert_eq!(
            one("\x1b[56:40;2u"),
            Event::Press { id: 56, name: "(".into(), ctrl: false, tracked: true }
        );
        assert!(matches!(one("\x1b[17~"), Event::Press { name, .. } if name == "f6"));
        assert_eq!(one("\x1b[56;1:3u"), Event::Release { id: 56 });
        assert!(matches!(one("\x1b[A"), Event::Press { name, tracked: false, .. } if name == "up"));
        assert!(matches!(one("\x1b[99;5u"), Event::Press { ctrl: true, .. }));
        assert!(matches!(one("\x03"), Event::Press { name, ctrl: true, .. } if name == "c"));
        assert_eq!(one("\x1b[<0;5;7M"), Event::Mouse { button: 0, x: 4, y: 6, down: true });
        let mut b = b"\x1b[200~UP 1\r\x1b[20".to_vec();
        assert!(parse(&mut b).is_empty());
        b.extend(b"1~2");
        assert!(
            matches!(&parse(&mut b)[..], [Event::Paste(t), Event::Press { name, .. }] if t == "UP 1\r" && name == "2")
        );
        let mut b = b"\x1b[1;1:".to_vec();
        assert!(parse(&mut b).is_empty() && b.len() == 6);
    }
}
