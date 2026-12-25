//! Looks for ROM bugs by pressing random keys: coverage-guided, with a bias towards the
//! things that broke before (nesting to the limit, then editing and evaluating).
//! It runs as fast as it can instead of in real time, with translated code where possible.
use crate::{
    cpu::Cpu,
    jit::{Ctx, Jit, READS_RAM, READS_ROM, STACK_LIMIT, STACK_TOP},
    keys::{self, Key, KEYS},
    machine::*,
};
use std::{
    collections::{BTreeMap, HashSet},
    sync::{
        atomic::{AtomicU8, Ordering::Relaxed},
        Mutex, OnceLock,
    },
    time::{Duration, Instant},
};

const TICK: u64 = INSNS_PER_TICK as u64;
/// Instructions one key may take before it counts as stuck. Ordinary keys need under 200k.
/// A few damaged formulas take 20M and then come back.
const LIMIT: u64 = 60_000_000;
/// The same while still learning what is normal.
const LESSON_LIMIT: u64 = 2_000_000;
/// When to start looking for an exact repeat of the machine state.
const SUSPECT: u64 = 400_000;
const MAX_KEYS: usize = 150;
/// How many different garbled pictures to collect.
const PICTURES: usize = 8;

#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash, Debug)]
pub enum Kind {
    Fault,
    Stack,
    Loop,
    Overflow,
    Lasting,
    Persist,
    WildWrite,
    RomName,
    SplitToken,
    LostCursor,
    RomRead,
    BadGlyph,
    Garbled,
    StuckView,
    Slow,
}

impl Kind {
    /// The calculator never comes back from these.
    fn stuck(self) -> bool {
        matches!(self, Kind::Loop | Kind::Slow | Kind::Fault | Kind::Stack)
    }
    fn about(self) -> &'static str {
        match self {
            Kind::Fault => "CPU ran an undefined instruction or BRK",
            Kind::Stack => "stack pointer left the stack",
            Kind::Loop => "endless loop: the machine state repeats exactly",
            Kind::Overflow => "the formula has outgrown its 199-byte buffer",
            Kind::Lasting => "after AC, 1+2= no longer shows what it should",
            Kind::Persist => "stays broken through a soft reset (ON): 1+2= still wrong after the reboot",
            Kind::WildWrite => "wrote to ROM or unmapped memory",
            Kind::RomName => {
                "the line holds a token past the end of its name table: shows ROM contents as text"
            }
            Kind::SplitToken => "the cursor is inside a two-byte token, which DEL or typing will break",
            Kind::LostCursor => "the cursor is beyond the end of the formula",
            Kind::RomRead => "code that works on RAM went on into the ROM and used what it found there",
            Kind::BadGlyph => "shows \"@\", the glyph of undefined tokens",
            Kind::Garbled => "drew a formula it could not lay out, even after going back to its backup",
            Kind::StuckView => "line too complex to lay out: view and cursor stay at the start",
            Kind::Slow => "still busy at the limit; may be a long calculation",
        }
    }
}
/// A kind of bug and where it happens, so that repeats are reported once.
type Bug = (Kind, u32, u32);

#[derive(Clone, Copy)]
struct Timing {
    down: u32,
    up: u32,
}
/// Each key as soon as the ROM is ready for it.
const FAST: Timing = Timing { down: 0, up: 0 };
/// Slow, human-like presses, to check that a find does not depend on the fuzzer's speed.
const HUMAN: Timing = Timing { down: 120, up: 400 };

struct Run {
    bugs: Vec<Bug>,
    /** Keys pressed when the last bug appeared. */
    used: usize,
    end: Machine,
}
impl Run {
    fn stuck(&self) -> bool {
        self.bugs.iter().any(|b| b.0.stuck())
    }
}
/// Keys and the machine after pressing them, so that new runs can carry on from there.
#[derive(Clone)]
struct State {
    keys: Vec<u8>,
    m: Machine,
}
/// How many states to keep besides those that reached new code.
const POOL: usize = 1500;

/// The state that decides what a loop does next: registers, RAM and the live stack.
struct Snapshot {
    cpu: Cpu,
    ram: Vec<u8>,
}
impl Snapshot {
    fn new(m: &Machine) -> Self {
        Snapshot { cpu: m.cpu.clone(), ram: m.bus.ram().to_vec() }
    }
    fn matches(&self, m: &Machine) -> bool {
        let (a, b, sp) = (&self.ram, m.bus.ram(), m.cpu.sp.clamp(STACK_LIMIT, STACK_TOP));
        let at = |a: u16| (a - 0xd000) as usize;
        self.cpu.same(&m.cpu)
            && a[at(sp)..at(STACK_TOP)] == b[at(sp)..at(STACK_TOP)]
            && a[..at(STACK_LIMIT)] == b[..at(STACK_LIMIT)]
    }
}

/// Data addresses below this show the ROM; so do segments 1 to 3 and 5.
const ROM_END: u16 = 0xd000;

/// Filled in until `USUAL` is set, then only `USUAL` is used.
static LEARNED: [AtomicU8; 0x20000] = [const { AtomicU8::new(0) }; 0x20000];
static USUAL: OnceLock<Vec<u8>> = OnceLock::new();

thread_local! {
    /// Translated code, kept between runs. The inner `None` means it is not available here.
    static JIT: std::cell::RefCell<Option<Option<Jit>>> = const { std::cell::RefCell::new(None) };
}
/// Takes this thread's translator; `put_jit` returns it.
fn take_jit(m: &Machine) -> Option<Jit> {
    let usual = USUAL.get();
    match JIT.take() {
        Some(None) => None,
        Some(Some(j)) if j.fits(m.bus.rom(), usual.is_some()) => Some(j),
        old => {
            if let Some(Some(j)) = old {
                keep_lessons(&j)
            }
            if std::env::var_os("U16_INTERPRET").is_some() {
                return None;
            }
            Jit::new(m.bus.rom().clone(), usual.map(|u| &u[..]), m.remeasured())
        }
    }
}
fn put_jit(j: Option<Jit>) {
    JIT.set(Some(j))
}
/// Adds what translated code has learned about loads to `LEARNED`.
fn keep_lessons(j: &Jit) {
    for (a, l) in LEARNED.iter().zip(j.learned()) {
        if l != 0 {
            a.fetch_or(l, Relaxed);
        }
    }
}
/// Ends the learning on this thread.
fn end_lessons() {
    if let Some(Some(j)) = JIT.take() {
        keep_lessons(&j)
    }
}

struct Exec<'a> {
    /** The last layout failed, although the ROM had restored its backup. */
    unmeasured: bool,
    m: Machine,
    seen: &'a mut [bool],
    bugs: Vec<Bug>,
}
impl Exec<'_> {
    fn report(&mut self, b: Bug) {
        if !self.bugs.contains(&b) {
            self.bugs.push(b)
        }
    }
    fn step(&mut self) {
        let m = &mut self.m;
        let at = m.cpu.at();
        self.seen[(at >> 1) as usize & 0x1ffff] = true;
        if m.remeasured() == Some(at) && m.cpu.r[0] | m.cpu.r[1] == 0 {
            self.unmeasured = true
        }
        m.cpu.interrupt(&mut m.bus);
        m.cpu.step(&mut m.bus);
        if let Some((seg, a)) = m.bus.load.take() {
            let i = (at >> 1) as usize & 0x1ffff;
            let kind = if seg == 0 && a >= ROM_END {
                READS_RAM
            } else if seg == 4 {
                0
            } else {
                READS_ROM
            };
            match USUAL.get() {
                None => {
                    LEARNED[i].fetch_or(kind, Relaxed);
                }
                Some(u) => {
                    if kind == READS_ROM && u[i] == READS_RAM {
                        self.report((Kind::RomRead, at, 0))
                    }
                }
            }
        }
        let m = &mut self.m;
        if m.bus.wild.take().is_some() {
            let lr = self.m.cpu.link();
            self.report((Kind::WildWrite, at, lr))
        }
        if let Some((at, _)) = self.m.cpu.fault {
            self.report((Kind::Fault, at, 0))
        }
        if !(STACK_LIMIT..=STACK_TOP).contains(&self.m.cpu.sp) {
            self.report((Kind::Stack, at, 0))
        }
    }
    fn dead(&self) -> bool {
        self.bugs.iter().any(|b| b.0.stuck())
    }
    /// Runs translated code for at most `most` instructions. Returns how many ran
    /// and whether the next one is for the interpreter.
    fn translated(&mut self, j: &mut Jit, c: &mut Ctx, most: u64) -> (u64, bool) {
        let m = &mut self.m;
        if !(STACK_LIMIT..=STACK_TOP).contains(&m.cpu.sp) {
            return (0, true);
        }
        let Some(len) = j.trace(m.cpu.at(), self.seen).filter(|t| !t.watched).map(|t| t.len) else {
            return (0, true);
        };
        if len as u64 > most {
            return (0, true);
        }
        let budget = most.min(1 << 30) as i32;
        m.cpu.save(c);
        c.budget = budget;
        loop {
            j.enter(c, m.bus.ram_mut());
            // Carry on through code that only had to be translated first.
            if c.bailed != 0 {
                break;
            }
            match j.trace(c.pc, self.seen) {
                Some(t) if !t.watched && t.len as i32 <= c.budget => {}
                _ => break,
            }
        }
        m.cpu.restore(c);
        ((budget - c.budget) as u64, c.bailed != 0)
    }
    /// Runs until the ROM waits for a key, at least `ms`. Returns false if it got stuck.
    fn settle(&mut self, ms: u32) -> bool {
        let mut j = take_jit(&self.m);
        let ok = self.settle_with(&mut j, ms);
        if let Some(j) = &mut j {
            j.watch(None)
        }
        put_jit(j);
        ok
    }
    fn settle_with(&mut self, j: &mut Option<Jit>, ms: u32) -> bool {
        let (mut busy, mut idle, mut ticks) = (0u64, 0, 0);
        let mut snap: Option<Snapshot> = None;
        let mut next = SUSPECT;
        let limit = if USUAL.get().is_some() { LIMIT } else { LESSON_LIMIT };
        let mut ctx = Ctx { best_sp: u32::MAX, ..Ctx::default() };
        // Instructions since the last tick, and how many to interpret before translating again.
        let (mut pos, mut interpret) = (0u64, 0u32);
        loop {
            while !self.m.bus.stopped {
                let mut ran = 0;
                if interpret == 0 && self.m.cpu.interruptible(&self.m.bus) {
                    interpret = 1
                }
                if let (Some(j), 0) = (&mut *j, interpret) {
                    // Ticks that only count can wait, because translated code never sees the timer.
                    let most =
                        (TICK - pos + TICK * self.m.bus.quiet_ticks()).min(next - busy).min(limit - busy);
                    // A trace through the snapshot's PC goes step by step, to compare there.
                    let around = if snap.is_some() {
                        j.trace(self.m.cpu.at(), self.seen).filter(|t| t.watched).map(|t| t.len)
                    } else {
                        None
                    };
                    if let Some(len) = around {
                        interpret = len
                    } else {
                        let (n, stop) = self.translated(j, &mut ctx, most);
                        ran = n;
                        if n == 0 || stop {
                            interpret = 1
                        }
                        pos += n;
                        while pos > TICK {
                            pos -= TICK;
                            ticks += 1;
                            idle = 0;
                            self.m.bus.tick()
                        }
                    }
                }
                if ran == 0 {
                    self.step();
                    if self.dead() {
                        return false;
                    }
                    interpret = interpret.saturating_sub(1);
                    ran = 1;
                    pos += 1;
                }
                busy += ran;
                if busy == next {
                    snap = Some(Snapshot::new(&self.m));
                    if let Some(j) = j {
                        j.watch(Some(self.m.cpu.pc))
                    }
                    next *= 2;
                } else if snap.as_ref().is_some_and(|s| s.cpu.pc == self.m.cpu.pc && s.matches(&self.m)) {
                    let at = self.outer_loop(j, &mut ctx);
                    self.report((Kind::Loop, at, 0));
                    return false;
                }
                if busy >= limit {
                    let lr = self.outer_loop(j, &mut ctx);
                    self.report((Kind::Slow, lr, 0));
                    return false;
                }
                if pos == TICK {
                    break;
                }
            }
            pos = 0;
            if self.m.bus.stopped {
                idle += 1
            } else {
                idle = 0
            }
            ticks += 1;
            if ticks >= ms * TICKS_PER_SEC / 1000 && (self.m.bus.wants_key() || idle >= 1000) {
                return true;
            }
            self.m.bus.tick();
        }
    }
    /// Names a loop by its outermost code: the lowest call made with the least stack in use.
    fn outer_loop(&mut self, j: &mut Option<Jit>, c: &mut Ctx) -> u32 {
        // This is not part of the run, so it does not count as reaching new code.
        if let Some(j) = j {
            j.harvest(self.seen);
            j.watch(None)
        }
        (c.best_sp, c.best_at) = (0, u32::MAX);
        let (mut left, mut pos, mut interpret) = (400_000u64, 0u64, false);
        self.m.bus.tick();
        while left > 0 {
            let mut ran = 0;
            interpret |= self.m.cpu.interruptible(&self.m.bus);
            if let (Some(j), false) = (&mut *j, interpret) {
                let most = (TICK - pos + TICK * self.m.bus.quiet_ticks()).min(left);
                (ran, interpret) = self.translated(j, c, most);
            }
            if ran == 0 {
                let (sp, at) = (self.m.cpu.sp as u32, self.m.cpu.at());
                let call = matches!(self.m.bus.code(at) & 0xf0ff, 0xf001);
                if call && (sp > c.best_sp || sp == c.best_sp && at < c.best_at) {
                    (c.best_sp, c.best_at) = (sp, at)
                }
                self.m.cpu.interrupt(&mut self.m.bus);
                self.m.cpu.step(&mut self.m.bus);
                (ran, interpret) = (1, false);
            }
            (left, pos) = (left - ran, pos + ran);
            // The last tick only comes with the instruction after it.
            while pos > TICK || pos == TICK && left > 0 {
                pos -= TICK;
                self.m.bus.tick()
            }
        }
        if let Some(j) = j {
            j.harvest(&mut vec![false; 0x20000])
        }
        if c.best_at == u32::MAX {
            self.m.cpu.at() & !0xff
        } else {
            c.best_at
        }
    }
    /// Completes `seen`.
    fn finish(&mut self) {
        let mut j = take_jit(&self.m);
        if let Some(j) = &mut j {
            j.harvest(self.seen)
        }
        put_jit(j);
    }
    fn press(&mut self, k: &Key, t: Timing) -> bool {
        self.m.key(k, true);
        let ok = self.settle(t.down);
        self.m.key(k, false);
        ok && self.settle(t.up)
    }
}

fn run(start: &Machine, keys: &[u8], t: Timing, seen: &mut [bool]) -> Run {
    let mut e = Exec { unmeasured: false, m: start.clone(), seen, bugs: vec![] };
    let mut used = 0;
    for (i, &k) in keys.iter().enumerate() {
        let before = e.bugs.len();
        e.unmeasured = false;
        let ok = e.press(&KEYS[k as usize], t);
        if ok && e.unmeasured {
            // Each picture counts as its own find.
            let hash = e.m.screen()[WIDTH..]
                .iter()
                .fold(0x811c_9dc5u32, |h, &b| (h ^ b as u32).wrapping_mul(0x0100_0193));
            // Without boxes (0x1a opens one) the line itself still looks right.
            let boxes = e.m.bus.ram()[0x180..].iter().take_while(|&&b| b != 0).any(|&b| b == 0x1a);
            e.report(if boxes { (Kind::Garbled, 0, hash) } else { (Kind::StuckView, 0, 0) });
        }
        if ok {
            for kind in line_state(&e.m) {
                let mode = e.m.bus.ram()[0x111];
                e.report((kind, 0, mode as u32))
            }
        }
        if ok && at_sign(&e.m.rows()) {
            e.report((Kind::BadGlyph, 0, 0))
        }
        if e.bugs.len() > before {
            used = i + 1
        }
        if !ok {
            break;
        }
    }
    e.finish();
    Run { bugs: e.bugs, used, end: e.m }
}

/// Looks for damage to the tokens of the formula. Lead bytes 0xf0 and up take a second byte,
/// the index into a table of names. The ROM does not check it against the table's length.
fn line_state(m: &Machine) -> Vec<Kind> {
    let (line, cursor) = (&m.bus.ram()[0x180..0x180 + 199], m.bus.ram()[0x155] as usize);
    let (mut v, mut i) = (vec![], 0);
    while i < line.len() && line[i] != 0 {
        if line[i] < 0xf0 {
            i += 1;
            continue;
        }
        let next = line.get(i + 1).copied().unwrap_or(0);
        if match line[i] {
            0xfa => next > 0x40,
            0xfb => next > 0x3f,
            0xfd => next > 0x5e,
            0xfe => next > 0xef,
            _ => true,
        } || next == 0
        {
            v.push(Kind::RomName)
        }
        if cursor == i + 1 {
            v.push(Kind::SplitToken)
        }
        i += 2;
    }
    if cursor > i {
        v.push(Kind::LostCursor)
    }
    v
}

/// Whether the keys stay in the calculation mode and leave the settings alone, so that the
/// line buffer and a simple sum should behave as they do after start-up.
fn plain_mode(keys: &[u8]) -> bool {
    let id = |n| KEYS.iter().position(|k| k.name == n).unwrap() as u8;
    let (menu, optn, shift, nine) = (id("MENU"), id("OPTN"), id("SHIFT"), id("9"));
    !keys.iter().any(|&k| k == menu || k == optn) && !keys.windows(2).any(|w| w == [shift, nine])
}
/// Follow-up checks on a run that did not get stuck: bugs that do not show at once.
fn aftermath(m: &Machine, (booted, warm): &(bool, Machine), clean: &Clean, seen: &mut [bool]) -> Vec<Bug> {
    let mut v = vec![];
    if !m.bus.ram()[0x180..0x180 + 200].contains(&0) {
        v.push((Kind::Overflow, 0, 0))
    }
    // Row 0 holds the status icons, which may rightly differ.
    let sum_fails = |m: &Machine, seen: &mut [bool]| {
        // SHIFT and then AC would switch the calculator off, so take a pending SHIFT back first.
        let shifted = m.rows()[0][0] >> (63 - ICON_SHIFT) & 1 != 0;
        let keys =
            parse(if shifted { "SHIFT" } else { "" }).into_iter().chain(parse(SUM)).collect::<Vec<_>>();
        let r = run(m, &keys, FAST, seen);
        r.stuck() || r.end.rows()[1..] != clean.sum[1..]
    };
    if sum_fails(m, seen) {
        v.push((Kind::Lasting, 0, 0))
    }
    // Does the damage survive a soft reset? ON keeps the battery-backed RAM (0xd000..0xf000)
    // and re-enters the ROM at its reset vector, like switching off and on again.
    let sum_fails = sum_fails(warm, seen);
    if !booted || warm.rows()[1..] != clean.home[1..] || sum_fails {
        v.push((Kind::Persist, 0, 0))
    }
    v
}
/// Follow-up checks after `keys`, unless they got the machine stuck.
fn check_later(r: &mut Run, keys: &[u8], clean: &Clean, seen: &mut [bool]) {
    if r.stuck() {
        return;
    }
    let boot = warm_boot(&r.end);
    if plain_mode(keys) {
        r.bugs.extend(aftermath(&r.end, &boot, clean, seen))
    }
    // Whatever the mode was, a soft reset must come up with a usable screen.
    let (ok, warm) = boot;
    if !ok || at_sign(&warm.rows()) {
        r.bugs.push((Kind::Persist, 1, 0))
    }
}
/// What an undamaged machine shows, to compare with.
struct Clean {
    /** After `SUM`. */
    sum: [Row; HEIGHT],
    /** After a soft reset. */
    home: [Row; HEIGHT],
}
impl Clean {
    fn new(m: &Machine, seen: &mut [bool]) -> Self {
        Clean { sum: run(m, &parse(SUM), FAST, seen).end.rows(), home: warm_boot(m).1.rows() }
    }
}
/// Soft-resets a copy and lets the ROM warm-boot. Returns whether it came up cleanly
/// (no stuck state) and the booted machine.
fn warm_boot(m: &Machine) -> (bool, Machine) {
    let seen = &mut vec![false; 0x20000];
    let mut e = Exec { unmeasured: false, m: m.clone(), seen, bugs: vec![] };
    e.m.reset();
    let ok = e.settle(50);
    e.finish();
    (ok && !e.dead(), e.m)
}
const SUM: &str = "AC AC AC 1 + 2 =";

/// The "@" that the ROM draws for tokens it does not know. No key types it.
const AT: [&[u8; 10]; 12] = [
    b"...####...",
    b".###..###.",
    b".#......##",
    b"##..##.#.#",
    b"#..##.##.#",
    b"#.##..##.#",
    b"#.##.##..#",
    b"#.##.##.##",
    b"##.##.###.",
    b".#.......#",
    b".###...###",
    b"...#####..",
];
/// Looks at all positions of a row at once, one per bit.
fn at_sign(s: &[Row; HEIGHT]) -> bool {
    let shift = |r: &Row, n: usize| -> Row {
        if n == 0 {
            *r
        } else {
            [r[0] << n | r[1] >> (64 - n), r[1] << n | r[2] >> (64 - n), r[2] << n]
        }
    };
    (1..HEIGHT - AT.len()).any(|y| {
        let mut fits: Row = [!0, !0, !0 << 10];
        // The middle rows go first, since an empty display rules them out at once.
        for r in [2, 9, 3, 4, 5, 6, 7, 8, 1, 10, 0, 11] {
            for (c, &p) in AT[r].iter().enumerate() {
                let dots = shift(&s[y + r], c);
                for (f, d) in fits.iter_mut().zip(dots) {
                    *f &= if p == b'#' { d } else { !d }
                }
            }
            if fits == [0; 3] {
                return false;
            }
        }
        true
    })
}

/// xorshift64*
struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 >> 12;
        self.0 ^= self.0 << 25;
        self.0 ^= self.0 >> 27;
        self.0.wrapping_mul(0x2545_f491_4f6c_dd1d)
    }
    fn below(&mut self, n: usize) -> usize {
        ((self.next() >> 33) as usize) % n.max(1)
    }
    fn chance(&mut self, percent: usize) -> bool {
        self.below(100) < percent
    }
    fn pick<'a, T: ?Sized>(&mut self, v: &[&'a T]) -> &'a T {
        v[self.below(v.len())]
    }
}
/// For the sequences in this file.
fn parse(s: &str) -> Vec<u8> {
    read_keys(s).expect("key name")
}
fn read_keys(s: &str) -> Result<Vec<u8>, String> {
    Ok(keys::parse(s)?.into_iter().map(|i| i as u8).collect())
}
fn show(keys: &[u8]) -> String {
    keys.iter().map(|&k| KEYS[k as usize].name).collect::<Vec<_>>().join(" ")
}

/// Things that open a nested box or bracket.
const NEST: &[&str] = &[
    "sqrt",
    "a/b",
    "x^n",
    "log_n",
    "INT",
    "(",
    "SHIFT sqrt",
    "SHIFT x^n",
    "SHIFT ln",
    "SHIFT log_n",
    "SHIFT INT",
    "SHIFT x",
    "ALPHA x",
    "SHIFT (",
    "sin",
    "SHIFT a/b",
    "1 / 1 (",
    "2 x^n",
    "1 a/b",
    "SHIFT +",
    "ALPHA -",
    "ALPHA +",
];
const ATOM: &[&str] = &[
    "1",
    "2",
    "0",
    ".",
    "x",
    "Ans",
    "1 / 1",
    "1 / 1 (",
    "2 (",
    "x (",
    "+",
    "-",
    "*",
    "/",
    ")",
    "x^2",
    "1/x",
    "(-)",
    "deg",
    "x10^",
    "SHIFT x10^",
    "SHIFT 1/x",
    "ALPHA CALC",
    "ALPHA INT",
    "SHIFT )",
    "SHIFT Ans",
    "ALPHA .",
    "SHIFT .",
    "SHIFT .",
    "SHIFT 7 1 1",
    "SHIFT 7 2 3",
    "SHIFT 8 1 1",
    "SHIFT 8 2 2",
    "SHIFT *",
    "SHIFT /",
    "ALPHA a/b",
    "ALPHA (-)",
    "ENG",
];
const MOVE: &[&str] = &["LEFT", "RIGHT", "UP", "DOWN"];
const EDIT: &[&str] = &["DEL", "DEL", "SHIFT DEL", "ALPHA DEL"];
const EXEC: &[&str] = &["CALC", "=", "SHIFT CALC", "SHIFT =", "S<>D", "STO", "M+", "SHIFT OPTN"];
const MODE: &[&str] = &[
    "MENU 1",
    "MENU 2",
    "MENU 3",
    "MENU 4",
    "MENU 5",
    "MENU 6",
    "MENU 7",
    "MENU 8",
    "MENU 9",
    "MENU (-)",
    "MENU deg",
    "MENU 1/x",
    "OPTN",
    "OPTN 1",
    "OPTN 2",
    "OPTN 3",
    "OPTN DOWN 1",
    "SHIFT MENU 1",
    "SHIFT 7",
    "SHIFT 8",
    "MENU",
];

/// Evaluating a damaged formula and going back to it is what shows most bugs, so this is
/// tried from every state.
const PROBES: &[&str] = &[
    "CALC RIGHT",
    "CALC LEFT",
    "= LEFT",
    "= RIGHT",
    "SHIFT CALC RIGHT",
    "SHIFT = LEFT",
    "CALC AC UP",
    "= AC UP LEFT",
    "DEL CALC LEFT",
    "ALPHA DEL",
    "= UP DOWN",
    "SHIFT DEL sqrt",
];

fn block(r: &mut Rng, out: &mut Vec<u8>) {
    let (set, most) = match r.below(100) {
        0..=27 => (NEST, if r.chance(40) { 26 } else { 4 }),
        28..=57 => (ATOM, 4),
        58..=69 => (MOVE, if r.chance(20) { 20 } else { 3 }),
        70..=81 => (EDIT, 3),
        82..=95 => (EXEC, 1),
        _ => (MODE, 1),
    };
    let keys = parse(r.pick(set));
    for _ in 0..1 + r.below(most) {
        out.extend(&keys)
    }
}
/// Tokens of two bytes, which take two or more keys.
const WIDE: &[&str] = &["SHIFT .", "SHIFT 7 1 1", "SHIFT 7 2 3", "SHIFT 8 1 1", "SHIFT 8 2 2"];
/// Keeps editing a line with two-byte tokens after the layout has broken, or when it is full.
fn aimed(r: &mut Rng) -> Vec<u8> {
    let mut v = vec![];
    let mut add = |r: &mut Rng, sets: &[&[&str]], n: usize| {
        for _ in 0..n {
            let set = sets[r.below(sets.len())];
            v.extend(parse(r.pick(set)))
        }
    };
    let wide = r.below(8);
    add(r, &[WIDE], wide);
    if r.chance(50) {
        let keys = [r.pick(NEST)];
        let n = 7 + r.below(12);
        add(r, &[&keys], n);
    } else {
        // INT takes the most bytes, so this fills the line.
        let n = 5 + r.below(9);
        add(r, &[&["INT"]], n);
        let n = r.below(20);
        add(r, &[&["RIGHT", "INT", "SHIFT ."]], n);
    }
    let n = r.below(3);
    add(r, &[EDIT], n);
    let n = 1 + r.below(8);
    add(r, &[WIDE, &["1 / 1 (", "/ 1 ("]], n);
    for _ in 0..1 + r.below(3) {
        add(r, &[&["CALC", "=", "SHIFT CALC", "AC"]], 1);
        add(r, &[MOVE], 1);
        let n = 1 + r.below(8);
        add(r, &[WIDE, EDIT, MOVE, NEST, ATOM], n);
    }
    v
}
fn fresh(r: &mut Rng) -> Vec<u8> {
    let mut v = vec![];
    if r.chance(15) {
        v.extend(parse(r.pick(MODE)))
    }
    if r.chance(50) {
        // Fill the line with one kind of box, then disturb it.
        let keys = parse(r.pick(NEST));
        for _ in 0..8 + r.below(18) {
            v.extend(&keys)
        }
        if r.chance(70) {
            v.extend(parse(r.pick(EDIT)))
        }
    }
    for _ in 0..2 + r.below(6) {
        block(r, &mut v)
    }
    v.extend(parse(r.pick(EXEC)));
    v.extend(parse(r.pick(MOVE)));
    v
}
fn mutate(r: &mut Rng, base: &[u8], other: &[u8]) -> Vec<u8> {
    let mut v = base.to_vec();
    for _ in 0..1 + r.below(3) {
        let i = r.below(v.len() + 1);
        let j = (i + 1 + r.below(6)).min(v.len());
        match r.below(6) {
            0 => {
                v.drain(i.min(j)..j);
            }
            1 | 2 => {
                let mut b = vec![];
                block(r, &mut b);
                v.splice(i..i, b);
            }
            3 => {
                let b = v[i.min(j)..j].repeat(1 + r.below(8));
                v.splice(i..i, b);
            }
            4 => {
                v.truncate(i);
                v.extend(&other[r.below(other.len() + 1)..])
            }
            _ => {
                v.extend(parse(r.pick(EXEC)));
                v.extend(parse(r.pick(MOVE)))
            }
        }
    }
    v
}
/// A set of keys, in the proportions of ordinary use.
fn everyday(r: &mut Rng) -> &'static [&'static str] {
    match r.below(10) {
        0..=4 => ATOM,
        5 => NEST,
        6 => MOVE,
        7 => EDIT,
        8 => MODE,
        _ => EXEC,
    }
}
/// Drops combinations that switch the calculator off.
fn tidy(v: &mut Vec<u8>) {
    let (shift, ac) = (parse("SHIFT")[0], parse("AC")[0]);
    while let Some(i) = v.windows(2).position(|w| w == [shift, ac]) {
        v.remove(i);
    }
    v.truncate(MAX_KEYS);
}

struct Find {
    keys: Vec<u8>,
    screen: Vec<bool>,
    human: bool,
}
struct Shared {
    corpus: Vec<State>,
    normal: HashSet<Bug>,
    seen: Vec<bool>,
    finds: BTreeMap<Bug, Find>,
    claimed: HashSet<Bug>,
    runs: u64,
}

fn later(b: Bug) -> bool {
    matches!(b.0, Kind::Overflow | Kind::Lasting | Kind::Persist)
}
fn replay(start: &Machine, keys: &[u8], t: Timing, clean: &Clean) -> Run {
    let seen = &mut vec![false; 0x20000];
    let mut r = run(start, keys, t, seen);
    check_later(&mut r, keys, clean, seen);
    r
}
/// Removes keys for as long as the same bug still appears.
fn shrink(start: &Machine, bug: Bug, mut keys: Vec<u8>, clean: &Clean, until: Instant) -> Vec<u8> {
    let mut size = keys.len() / 2;
    while size > 0 {
        let (mut i, mut cut) = (0, false);
        while i < keys.len() && Instant::now() < until {
            let mut v = keys.clone();
            v.drain(i..(i + size).min(v.len()));
            let r = replay(start, &v, FAST, clean);
            if r.bugs.contains(&bug) {
                if !later(bug) {
                    v.truncate(r.used)
                }
                keys = v;
                cut = true
            } else {
                i += size
            }
        }
        if !cut || size > 1 {
            size /= 2
        }
        if Instant::now() >= until {
            break;
        }
    }
    keys
}

fn threads() -> usize {
    (std::thread::available_parallelism().map_or(4, |n| n.get()) * 3 / 4).max(1)
}
/// Random everyday key sequences per thread to learn from before the hunt.
const LESSONS: usize = 250;

pub fn fuzz(mut start: Machine, secs: u64, seed: u64, extra: Option<&str>) -> Result<(), String> {
    start.run_ms(1700);
    let plain: Vec<Vec<u8>> = [
        "1 + 2 =",
        "a/b 1 DOWN 2 =",
        "x x^2 CALC 3 =",
        "sqrt 2 DEL 3 =",
        "( x^n 2 RIGHT ) LEFT LEFT DEL AC",
        "INT x RIGHT 0 UP 1 =",
        "1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 LEFT RIGHT = LEFT",
        "MENU 8 1 = AC",
        "MENU 9 x = = = =",
    ]
    .iter()
    .map(|s| parse(s))
    .collect();
    // What the ROM does in everyday use is not a bug, whatever it looks like.
    let mut seen = vec![false; 0x20000];
    let mut normal = HashSet::new();
    let mut corpus = vec![State { keys: vec![], m: start.clone() }];
    for keys in plain {
        let r = run(&start, &keys, FAST, &mut seen);
        normal.extend(r.bugs);
        corpus.push(State { keys, m: r.end });
    }
    let usual_bugs = Mutex::new(vec![]);
    // The more ordinary use this has seen, the fewer harmless reads look like finds.
    std::thread::scope(|s| {
        for t in 0..threads() as u64 {
            let (start, usual_bugs) = (&start, &usual_bugs);
            s.spawn(move || {
                let mut r = Rng(t + 1);
                let mut seen = vec![false; 0x20000];
                for _ in 0..LESSONS {
                    let mut v = if r.chance(60) { parse(r.pick(MODE)) } else { vec![] };
                    for _ in 0..3 + r.below(14) {
                        let set = everyday(&mut r);
                        v.extend(parse(r.pick(set)));
                    }
                    tidy(&mut v);
                    let found = run(start, &v, FAST, &mut seen).bugs;
                    usual_bugs.lock().unwrap().extend(
                        found
                            .into_iter()
                            .filter(|b| matches!(b.0, Kind::RomName | Kind::SplitToken | Kind::LostCursor)),
                    );
                }
                end_lessons();
            });
        }
    });
    end_lessons();
    let usual_bugs = usual_bugs.into_inner().unwrap();
    println!("normal in everyday use: {:x?}", usual_bugs.iter().collect::<HashSet<_>>());
    normal.extend(usual_bugs);
    let _ = USUAL.set(LEARNED.iter().map(|a| a.load(Relaxed)).collect());
    let clean = Clean::new(&start, &mut seen);
    let mut first = vec![];
    if let Some(s) = extra {
        first.push(read_keys(s)?)
    }
    let queue = Mutex::new(first);
    let shared =
        Mutex::new(Shared { corpus, normal, seen, finds: BTreeMap::new(), claimed: HashSet::new(), runs: 0 });
    let begin = Instant::now();
    let end = begin + Duration::from_secs(secs);
    let threads = threads();
    println!("fuzzing for {secs} s on {threads} threads, seed {seed}");
    std::thread::scope(|s| {
        for t in 0..threads as u64 {
            let (start, shared, queue, clean) = (&start, &shared, &queue, &clean);
            s.spawn(move || {
                let mut r = Rng((seed.wrapping_add(1)).wrapping_mul(0x9e37_79b9_7f4a_7c15)
                    ^ (t + 1).wrapping_mul(0xbf58_476d_1ce4_e5b9)
                    | 1);
                let mut seen = vec![false; 0x20000];
                while Instant::now() < end {
                    let given = queue.lock().unwrap().pop();
                    let pick = |r: &mut Rng| {
                        let g = shared.lock().unwrap();
                        g.corpus[r.below(g.corpus.len())].clone()
                    };
                    let origin = State { keys: vec![], m: start.clone() };
                    let (from, mut more) = match given {
                        Some(k) => (origin, k),
                        None if r.chance(25) => (origin, aimed(&mut r)),
                        None if r.chance(20) => (origin, fresh(&mut r)),
                        None if r.chance(15) => {
                            let (a, b) = (pick(&mut r), pick(&mut r));
                            (origin, mutate(&mut r, &a.keys, &b.keys))
                        }
                        None => {
                            let s = pick(&mut r);
                            let mut v = vec![];
                            for _ in 0..1 + r.below(4) {
                                block(&mut r, &mut v)
                            }
                            (s, v)
                        }
                    };
                    tidy(&mut more);
                    let mut keys = from.keys;
                    keys.extend(&more);
                    if keys.len() > MAX_KEYS {
                        continue;
                    }
                    let mut mine = vec![];
                    let mut end = None;
                    // The run itself, then a few endings from where it stopped.
                    for n in 0..4 {
                        let probe = if n == 0 { vec![] } else { parse(r.pick(PROBES)) };
                        let keys: Vec<u8> = keys.iter().chain(&probe).copied().collect();
                        seen.fill(false);
                        let mut res = match &end {
                            None => run(&from.m, &more, FAST, &mut seen),
                            Some(m) => run(m, &probe, FAST, &mut seen),
                        };
                        check_later(&mut res, &keys, clean, &mut seen);
                        let stuck = res.stuck();
                        let mut g = shared.lock().unwrap();
                        g.runs += 1;
                        let new = seen.iter().zip(&g.seen).any(|(a, b)| *a && !*b);
                        for (a, b) in g.seen.iter_mut().zip(&seen) {
                            *a |= b
                        }
                        // A stuck run is a dead end to build on.
                        if !stuck && keys.len() < MAX_KEYS {
                            let state = State { keys: keys.clone(), m: res.end.clone() };
                            if new || n == 0 && g.corpus.len() < POOL {
                                g.corpus.push(state)
                            } else if n == 0 && r.chance(20) {
                                let i = r.below(g.corpus.len());
                                if i > 0 {
                                    g.corpus[i] = state
                                }
                            }
                        }
                        for b in res.bugs {
                            if !g.normal.contains(&b)
                                && (b.0 != Kind::Garbled
                                    || g.claimed.iter().filter(|c| c.0 == Kind::Garbled).count() < PICTURES)
                                && g.claimed.insert(b)
                            {
                                mine.push((b, keys.clone()))
                            }
                        }
                        if n == 0 {
                            if stuck {
                                break;
                            }
                            end = Some(res.end)
                        }
                    }
                    for (bug, keys) in mine {
                        // Finish what was found near the end, but do not take for ever.
                        let keys = shrink(start, bug, keys, clean, Instant::now() + Duration::from_secs(8));
                        let slow = replay(start, &keys, HUMAN, clean);
                        let quick = replay(start, &keys, FAST, clean);
                        let human = slow.bugs.iter().any(|b| b.0 == bug.0);
                        eprintln!(
                            "[{:>4} s] {:?} at {:05x}: {}",
                            begin.elapsed().as_secs(),
                            bug.0,
                            bug.1,
                            show(&keys)
                        );
                        shared
                            .lock()
                            .unwrap()
                            .finds
                            .insert(bug, Find { keys, screen: quick.end.screen(), human });
                    }
                }
            });
        }
    });
    let g = shared.into_inner().unwrap();
    println!(
        "\n{} runs, {} code addresses reached, {} finds",
        g.runs,
        g.seen.iter().filter(|s| **s).count(),
        g.finds.len()
    );
    for (i, (bug, f)) in g.finds.iter().enumerate() {
        println!("\n#{} {:?}: {}", i + 1, bug.0, bug.0.about());
        if bug.1 != 0 {
            println!(
                "   at {:05x}{}",
                bug.1,
                if bug.2 != 0 { format!(", called from {:05x}", bug.2) } else { String::new() }
            )
        }
        println!("   keys: {}", show(&f.keys));
        if !f.human {
            println!("   only with very fast key presses")
        }
        for line in half_blocks(&f.screen) {
            println!("   |{line}")
        }
    }
    Ok(())
}
/// Fixed workload for `--bench`: same cases every time, with a digest of everything they did.
pub fn bench(mut start: Machine, cases: u64) {
    use std::hash::{DefaultHasher, Hash, Hasher};
    start.run_ms(1700);
    let mut seen = vec![false; 0x20000];
    let mut r = Rng(1);
    for _ in 0..60 {
        let mut v = vec![];
        for _ in 0..3 + r.below(14) {
            let set = everyday(&mut r);
            v.extend(parse(r.pick(set)))
        }
        tidy(&mut v);
        run(&start, &v, FAST, &mut seen);
    }
    end_lessons();
    let _ = USUAL.set(LEARNED.iter().map(|a| a.load(Relaxed)).collect());
    let clean = Clean::new(&start, &mut seen);
    let begin = Instant::now();
    let mut all = DefaultHasher::new();
    for case in 0..cases {
        let mut r = Rng((case + 1).wrapping_mul(0x9e37_79b9_7f4a_7c15));
        let mut keys = if r.chance(50) { aimed(&mut r) } else { fresh(&mut r) };
        tidy(&mut keys);
        seen.fill(false);
        let t = Instant::now();
        let mut res = run(&start, &keys, FAST, &mut seen);
        check_later(&mut res, &keys, &clean, &mut seen);
        let mut h = DefaultHasher::new();
        (&res.bugs, res.used, &res.end.cpu, res.end.bus.ram(), &seen, res.end.screen()).hash(&mut h);
        println!("{case} {:016x} {:?}", h.finish(), res.bugs);
        eprintln!("{case} {:.1} ms stuck={}", t.elapsed().as_secs_f64() * 1e3, res.stuck());
        h.finish().hash(&mut all);
    }
    eprintln!("BENCH {cases} cases {:.3} s digest {:016x}", begin.elapsed().as_secs_f64(), all.finish());
}

#[cfg(test)]
mod tests {
    use super::*;
    /// The packed search finds "@" at every position, and nothing when one dot is off.
    #[test]
    fn at_sign_everywhere() {
        for y in 1..HEIGHT - AT.len() {
            for x in 0..WIDTH - 10 {
                let mut s = [[0u64; 3]; HEIGHT];
                for (r, row) in AT.iter().enumerate() {
                    for (c, &p) in row.iter().enumerate() {
                        if p == b'#' {
                            s[y + r][(x + c) / 64] |= 1 << (63 - (x + c) % 64)
                        }
                    }
                }
                assert!(at_sign(&s), "{x} {y}");
                let (r, c) = ((x + y) % 12, x + (x * 7 + y) % 10);
                s[y + r][c / 64] ^= 1 << (63 - c % 64);
                assert!(!at_sign(&s), "{x} {y}");
            }
        }
    }
    /// Every trace must do exactly what the interpreter does.
    #[test]
    fn translation_matches_interpreter() {
        for (rom, data) in crate::roms() {
            let mut start = Machine::new(data);
            start.run_ms(1700);
            let (rom, start) = (rom.as_str(), &start);
            std::thread::scope(|s| {
                for t in 0..4 {
                    s.spawn(move || {
                        for case in 0..3 {
                            lockstep(rom, start, 100 * t + case)
                        }
                    });
                }
            });
        }
    }
    fn lockstep(rom: &str, start: &Machine, case: u64) {
        let Some(mut j) = Jit::new(start.bus.rom().clone(), None, None) else { return };
        let mut r = Rng(case + 1);
        let mut keys = if case.is_multiple_of(2) { aimed(&mut r) } else { fresh(&mut r) };
        tidy(&mut keys);
        let mut seen = vec![false; 0x20000];
        let mut c = Ctx { best_sp: u32::MAX, ..Ctx::default() };
        let mut m = start.clone();
        let (mut total, mut ram, mut ticked) = (0u64, vec![0; 0x3000], true);
        for &k in &keys {
            for down in [true, false] {
                m.key(&KEYS[k as usize], down);
                let mut stale = true;
                let mut idle = 0;
                let mut spent = 0u64;
                while idle < 30 && spent < 400_000 {
                    let mut pos = 0;
                    while pos < TICK as i32 && !m.bus.stopped {
                        let sp = m.cpu.sp;
                        m.cpu.interrupt(&mut m.bus);
                        stale |= sp != m.cpu.sp || ticked;
                        ticked = false;
                        let at = m.cpu.at();
                        let inside = (STACK_LIMIT..=STACK_TOP).contains(&m.cpu.sp);
                        if let Some(len) = j.trace(at, &mut seen).map(|t| t.len).filter(|_| inside) {
                            let mut n = m.cpu.clone();
                            n.save(&mut c);
                            c.budget = len as i32;
                            if stale {
                                ram.copy_from_slice(m.bus.ram());
                                stale = false
                            }
                            j.enter(&mut c, &mut ram);
                            n.restore(&c);
                            let ran = len as i32 - c.budget;
                            let mut path = vec![];
                            for _ in 0..ran {
                                path.push(m.cpu.at());
                                m.cpu.step(&mut m.bus)
                            }
                            pos += ran;
                            total += ran as u64;
                            let show = || {
                                path.iter()
                                    .map(|&a| format!("{a:05x}:{:04x}", m.bus.code(a)))
                                    .collect::<Vec<_>>()
                                    .join(" ")
                            };
                            assert!(n == m.cpu, "{rom} {case}: {}\n jit {n:x?}\n int {:x?}", show(), m.cpu);
                            if ram != m.bus.ram() {
                                let i = (0..ram.len()).find(|&i| ram[i] != m.bus.ram()[i]).unwrap();
                                panic!("{rom} {case}: RAM {:x}: {}", i + 0xd000, show())
                            }
                            if c.bailed == 0 {
                                continue;
                            }
                        }
                        m.cpu.step(&mut m.bus);
                        stale = true;
                        pos += 1;
                        total += 1;
                    }
                    spent += pos as u64;
                    if m.bus.stopped {
                        idle += 1
                    }
                    m.bus.tick();
                    ticked = true;
                }
            }
            if m.cpu.fault.is_some() {
                break;
            }
        }
        println!("{rom} {case}: {total} instructions agree");
    }
}
