//! Live hardware readout.
use crate::machine::Machine;
use std::time::{Duration, Instant};

pub const WIDTH: usize = 22;
const EVERY: Duration = Duration::from_millis(500);

pub struct Stats {
    since: Instant,
    executed: u64,
    slots: u64,
    rate: f64,
    load: f64,
}
impl Stats {
    pub fn new() -> Self {
        Stats { since: Instant::now(), executed: 0, slots: 0, rate: 0.0, load: 0.0 }
    }
    /// Updates the averages twice a second; returns whether they changed.
    pub fn sample(&mut self, m: &Machine) -> bool {
        let t = self.since.elapsed();
        if t < EVERY {
            return false;
        }
        let (ran, slots) = (m.executed - self.executed, m.slots - self.slots);
        self.rate = ran as f64 / t.as_secs_f64();
        self.load = if slots == 0 { 0.0 } else { ran as f64 * 100.0 / slots as f64 };
        (self.since, self.executed, self.slots) = (Instant::now(), m.executed, m.slots);
        true
    }
    /// Label and value per line. An empty value marks a heading, an empty label a blank line.
    pub fn lines(&self, m: &Machine) -> Vec<(String, String)> {
        let (c, b) = (&m.cpu, &m.bus);
        let hex = |v: u16| format!("{v:04X}");
        let flags =
            "CZSVIH".chars().enumerate().map(|(i, f)| if c.psw & 0x80 >> i != 0 { f } else { '·' }).collect();
        let speed = if self.rate >= 1e6 {
            format!("{:.2} M/s", self.rate / 1e6)
        } else {
            format!("{:.1} k/s", self.rate / 1e3)
        };
        let (count, limit) = b.timer();
        let (ko, ki) = b.key_port();
        let mut v = vec![
            ("CPU", String::new()),
            ("State", if b.stopped { "Stopped" } else { "Running" }.into()),
            ("Load", format!("{:.2} %", self.load)),
            ("Speed", speed),
            ("PC", format!("{:X}:{:04X}", c.csr, c.pc)),
            ("SP", hex(c.sp)),
            ("Stack used", format!("{} B", 0xf000u16.saturating_sub(c.sp))),
            ("Flags", flags),
            ("", String::new()),
            ("Registers", String::new()),
        ];
        const ROWS: [&str; 4] = ["R0–R3", "R4–R7", "R8–R11", "R12–R15"];
        for (name, r) in ROWS.iter().zip(c.r.chunks(4)) {
            v.push((name, r.iter().map(|x| format!("{x:02X}")).collect::<Vec<_>>().join(" ")));
        }
        v.extend([
            ("", String::new()),
            ("Peripherals", String::new()),
            ("Timer", format!("{count}/{limit}")),
            ("Timer events", b.timer_events.to_string()),
            ("Wake-ups", b.wakeups.to_string()),
            ("Key out/in", format!("{ko:02X}/{ki:02X}")),
        ]);
        v.into_iter().map(|(a, b)| (a.to_string(), b)).collect()
    }
}
