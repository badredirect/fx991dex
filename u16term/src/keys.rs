//! The keypad, the notation for key sequences, and a player that presses them.
use crate::machine::Machine;
use std::collections::VecDeque;

const HOLD_MS: u32 = 60;
const GAP_MS: u32 = 60;
/// Give up waiting for the ROM and press the key anyway. Some screens take several seconds to draw.
const PATIENCE_MS: u32 = 20_000;

/// Stands in for a matrix line: ON is wired to reset.
pub const ON: usize = 99;

/// One key: its name in key sequences, and where it sits in the matrix and on the keypad.
pub struct Key {
    pub name: &'static str,
    /// Host key that presses it; "" means mouse only.
    pub host: &'static str,
    pub line: usize,
    pub input: u8,
    pub row: u16,
    pub col: u16,
}
const fn k(name: &'static str, host: &'static str, line: usize, input: u8, row: u16, col: u16) -> Key {
    Key { name, host, line, input, row, col }
}
pub const KEYS: &[Key] = &[
    k("SHIFT", "tab", 0, 7, 0, 0),
    k("ALPHA", "\\", 1, 7, 0, 1),
    k("UP", "up", 2, 7, 0, 2),
    k("RIGHT", "right", 3, 7, 0, 3),
    k("MENU", "m", 4, 7, 0, 4),
    k("ON", "f1", ON, 0, 0, 5),
    k("OPTN", "o", 0, 6, 1, 0),
    k("CALC", "c", 1, 6, 1, 1),
    k("LEFT", "left", 2, 6, 1, 2),
    k("DOWN", "down", 3, 6, 1, 3),
    k("INT", "i", 4, 6, 1, 4),
    k("x", "x", 5, 6, 1, 5),
    k("a/b", "f", 0, 5, 2, 0),
    k("sqrt", "r", 1, 5, 2, 1),
    k("x^2", "q", 2, 5, 2, 2),
    k("x^n", "^", 3, 5, 2, 3),
    k("log_n", "g", 4, 5, 2, 4),
    k("ln", "l", 5, 5, 2, 5),
    k("(-)", "n", 0, 4, 3, 0),
    k("deg", "d", 1, 4, 3, 1),
    k("1/x", "v", 2, 4, 3, 2),
    k("sin", "s", 3, 4, 3, 3),
    k("cos", "k", 4, 4, 3, 4),
    k("tan", "t", 5, 4, 3, 5),
    k("STO", "w", 0, 3, 4, 0),
    k("ENG", "e", 1, 3, 4, 1),
    k("(", "(", 2, 3, 4, 2),
    k(")", ")", 3, 3, 4, 3),
    k("S<>D", "z", 4, 3, 4, 4),
    k("M+", "p", 5, 3, 4, 5),
    k("7", "7", 0, 2, 5, 0),
    k("8", "8", 1, 2, 5, 1),
    k("9", "9", 2, 2, 5, 2),
    k("DEL", "backspace", 3, 2, 5, 3),
    k("AC", "esc", 4, 2, 5, 4),
    k("4", "4", 0, 1, 6, 0),
    k("5", "5", 1, 1, 6, 1),
    k("6", "6", 2, 1, 6, 2),
    k("*", "*", 3, 1, 6, 3),
    k("/", "/", 4, 1, 6, 4),
    k("1", "1", 0, 0, 7, 0),
    k("2", "2", 1, 0, 7, 1),
    k("3", "3", 2, 0, 7, 2),
    k("+", "+", 3, 0, 7, 3),
    k("-", "-", 4, 0, 7, 4),
    k("0", "0", 6, 4, 8, 0),
    k(".", ".", 6, 3, 8, 1),
    k("x10^", "E", 6, 2, 8, 2),
    k("Ans", "a", 6, 1, 8, 3),
    k("=", "enter", 6, 0, 8, 4),
];

/// Key names separated by spaces or newlines. `RIGHT*14` repeats a key, and `1+2=` may be written without spaces.
pub fn parse(text: &str) -> Result<Vec<usize>, String> {
    let key = |n: &str| {
        let n = match n {
            "÷" => "/",
            "×" => "*",
            "−" => "-",
            _ => n,
        };
        KEYS.iter().position(|k| k.name.eq_ignore_ascii_case(n))
    };
    let mut out = vec![];
    for word in text.split_whitespace().map(|w| w.trim_matches('`')).filter(|w| !w.is_empty()) {
        if let Some(i) = key(word) {
            out.push(i);
            continue;
        }
        if let Some((i, n)) = word
            .rsplit_once(['*', '×'])
            .and_then(|(k, n)| Some((key(k).filter(|_| k.len() > 1)?, n.parse::<usize>().ok()?)))
        {
            if n > 999 {
                return Err(format!("{word}: too many repeats"));
            }
            out.extend(std::iter::repeat_n(i, n));
            continue;
        }
        let each: Option<Vec<usize>> = word.chars().map(|c| key(c.encode_utf8(&mut [0; 4]))).collect();
        out.extend(each.ok_or_else(|| {
            format!("unknown key {}", word.chars().filter(|c| !c.is_control()).take(16).collect::<String>())
        })?);
    }
    Ok(out)
}

/// Presses the keys one after another, each once the ROM is waiting for it.
#[derive(Default)]
pub struct Player {
    queue: VecDeque<usize>,
    down: Option<usize>,
    ms: u32,
    pub total: usize,
}
impl Player {
    pub fn add(&mut self, keys: Vec<usize>) {
        if !self.busy() {
            *self = Player::default()
        }
        self.total += keys.len();
        self.queue.extend(keys);
    }
    pub fn busy(&self) -> bool {
        self.down.is_some() || !self.queue.is_empty()
    }
    pub fn holds(&self, i: usize) -> bool {
        self.down == Some(i)
    }
    pub fn done(&self) -> usize {
        self.total - self.queue.len()
    }
    pub fn cancel(&mut self, m: &mut Machine) {
        if let Some(i) = self.down.take() {
            m.key(&KEYS[i], false)
        }
        self.queue.clear();
    }
    /// Runs the machine for `ms`; true if a key went up or down.
    pub fn run(&mut self, m: &mut Machine, ms: u32) -> bool {
        let mut changed = false;
        for _ in 0..ms {
            self.ms += 1;
            if let Some(i) = self.down {
                if self.ms >= HOLD_MS {
                    m.key(&KEYS[i], false);
                    self.down = None;
                    self.ms = 0;
                    changed = true
                }
            } else if self.ms >= GAP_MS && (m.bus.wants_key() || self.ms >= PATIENCE_MS) {
                if let Some(i) = self.queue.pop_front() {
                    m.key(&KEYS[i], true);
                    self.down = Some(i);
                    self.ms = 0;
                    changed = true
                }
            }
            m.run_ms(1);
        }
        changed
    }
    /// Plays everything that is queued.
    pub fn finish(&mut self, m: &mut Machine) {
        while self.busy() {
            self.run(m, 1);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn names(s: &str) -> Result<String, String> {
        parse(s).map(|v| v.iter().map(|&i| KEYS[i].name).collect::<Vec<_>>().join(" "))
    }
    #[test]
    fn notation() {
        assert_eq!(
            names("`shift 7`\r\n  RIGHT*3 * x^2 1+2="),
            Ok("SHIFT 7 RIGHT RIGHT RIGHT * x^2 1 + 2 =".into())
        );
        assert_eq!(names("2*3 ÷"), Ok("2 * 3 /".into()));
        assert_eq!(names("1 RIHGT 2"), Err("unknown key RIHGT".into()));
        assert_eq!(names(""), Ok("".into()));
    }
}
