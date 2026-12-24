//! Translates ROM code to x86-64 for the fuzzer. The ROM cannot change, so translations stay
//! valid. Anything unusual (peripherals, the host mailbox, PSW and interrupt instructions,
//! wild accesses, a stack out of bounds) is left to the interpreter: a trace checks for it
//! before changing anything and "bails", with the state just as it was before that instruction.
//!
//! Host registers: r8..r15 hold ER0..ER14 (zero-extended), rsi SP, rdi the instructions left,
//! rbx the `Ctx`, rbp the RAM (biased so that guest addresses index it), rax/rcx/rdx scratch.
use crate::cpu::Cpu;

pub const STACK_LIMIT: u16 = 0xe3e4;
pub const STACK_TOP: u16 = 0xf000;
pub const READS_RAM: u8 = 1;
pub const READS_ROM: u8 = 2;
const WORDS: usize = 0x20000;

#[repr(C)]
#[derive(Default)]
pub struct Ctx {
    pub er: [u32; 8],
    pub sp: u32,
    pub budget: i32,
    pub pc: u32,
    pub bailed: u32,
    pub ea: u32,
    pub dsr: u32,
    pub link: u32,
    /// C, Z, S, OV as 0 or 1.
    pub flags: [u8; 4],
    /// Half carry in bit 12.
    pub hc: u32,
    /// Outermost call so far, see `Exec::outer_loop`. An SP of `u32::MAX` turns this off.
    pub best_sp: u32,
    pub best_at: u32,
    /// DSR before the current prefix, to go back to when bailing.
    pub old_dsr: u32,
    pub ram: usize,
}
const SP: i32 = 32;
const BUDGET: i32 = 36;
const PC: i32 = 40;
const BAILED: i32 = 44;
const EA: i32 = 48;
const DSR: i32 = 52;
const LINK: i32 = 56;
const FC: i32 = 60;
const FZ: i32 = 61;
const FS: i32 = 62;
const FO: i32 = 63;
const HC: i32 = 64;
const BEST_SP: i32 = 68;
const BEST_AT: i32 = 72;
const OLD_DSR: i32 = 76;
const RAM_PTR: i32 = 80;

// Layout of the mapping.
const TABLE: usize = 0; // code address for each guest instruction word
const MARKS: usize = WORDS * 8; // one byte per way out of a trace
const MAX_MARKS: usize = 1 << 20;
const LEARN: usize = MARKS + MAX_MARKS; // loads seen reading RAM, then ROM
const DECIMAL: usize = LEARN + 2 * WORDS;
const CODE: usize = DECIMAL + 2048 * 8;
const SIZE: usize = CODE + (48 << 20);
const MAX_LEN: usize = 48;

const A: u8 = 0;
const CX: u8 = 1;
const D: u8 = 2;
const BX: u8 = 3;
const BP: u8 = 5;
const SI: u8 = 6;
const DI: u8 = 7;

#[derive(Clone, Copy)]
enum Rm {
    R(u8),
    M(u8, i32),
    X(u8, u8),
    Abs(usize),
}
use Rm::*;

/// Which conditions the host's own flags can answer right after an instruction.
#[derive(Clone, Copy, PartialEq)]
enum Host {
    No,
    All,
    Zs,
}

/// Code to emit after the trace, out of the hot path.
enum Cold {
    Bail { from: usize, k: usize },
    Exit { from: usize, k: usize, to: u32 },
    Load { from: usize, back: usize, done: usize, size: usize, k: usize, i: usize },
    Store { from: usize, back: usize, size: usize, k: usize },
    Far { from: usize, done: usize, size: usize, k: usize, i: usize },
    Best { from: usize, back: usize, at: u32 },
    DivZero { from: usize, back: usize },
}

#[derive(Clone, Copy)]
enum Seg {
    Fixed(u8),
    Dsr,
}

/// One decoded guest instruction.
#[derive(Clone, Copy)]
struct Insn {
    at: u32,
    next: u32,
    x: u16,
    arg: u16,
    seg: Seg,
    set: Option<Set>,
}
#[derive(Clone, Copy)]
enum Set {
    Const(u8),
    Reg(u8),
}

pub struct Trace {
    pub len: u32,
    addrs: Box<[u32]>,
    entry: usize,
    /** Passes the watched PC, so it must be interpreted. */
    pub watched: bool,
}

pub struct Jit {
    base: *mut u8,
    at: usize,
    exit: usize,
    rom: std::sync::Arc<[u8]>,
    /// What loads usually read; `None` while still learning.
    usual: Option<&'static [u8]>,
    /// Left to the interpreter because the caller checks something there.
    special: Option<u32>,
    traces: Vec<Trace>,
    index: Vec<u32>,
    /// For each mark: trace and how many of its instructions ran.
    marks: Vec<(u32, u32)>,
    cold: Vec<Cold>,
    /// PC (in any segment) that translated code must not run through unnoticed.
    watch: Option<u16>,
}
const NONE: u32 = u32::MAX;
const INTERPRET: u32 = u32::MAX - 1;

impl Drop for Jit {
    fn drop(&mut self) {
        unsafe {
            libc::munmap(self.base.cast(), SIZE);
        }
    }
}

impl Jit {
    pub fn supported() -> bool {
        std::arch::is_x86_feature_detected!("bmi2")
    }
    pub fn new(
        rom: std::sync::Arc<[u8]>,
        usual: Option<&'static [u8]>,
        special: Option<u32>,
    ) -> Option<Self> {
        if !Self::supported() || rom.len() != 0x40000 {
            return None;
        }
        let base = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                SIZE,
                libc::PROT_READ | libc::PROT_WRITE | libc::PROT_EXEC,
                libc::MAP_PRIVATE | libc::MAP_ANONYMOUS | libc::MAP_NORESERVE,
                -1,
                0,
            )
        };
        if base == libc::MAP_FAILED {
            return None;
        }
        let mut j = Jit {
            base: base.cast(),
            at: CODE,
            exit: 0,
            rom,
            usual,
            special,
            traces: vec![],
            index: vec![],
            marks: vec![],
            cold: vec![],
            watch: None,
        };
        for i in 0..2048 {
            let (v, c, z, s, h) = Cpu::decimal_table(i as u8, i & 0x100 != 0, i & 0x200 != 0, i & 0x400 != 0);
            let e = [v, 0, c as u8, z as u8, s as u8, 0, 0, (h as u8) << 4];
            unsafe { std::ptr::copy_nonoverlapping(e.as_ptr(), j.base.add(DECIMAL + i * 8), 8) }
        }
        j.flush();
        Some(j)
    }
    pub fn fits(&self, rom: &std::sync::Arc<[u8]>, usual: bool) -> bool {
        std::sync::Arc::ptr_eq(&self.rom, rom) && self.usual.is_some() == usual
    }
    fn flush(&mut self) {
        self.at = CODE;
        self.traces.clear();
        self.marks.clear();
        self.index = vec![NONE; WORDS];
        // Entry: fn(ctx, code)
        for r in [BX, BP] {
            self.b(0x50 + r)
        }
        for r in 4..8 {
            self.bytes(&[0x41, 0x50 + r])
        }
        self.op(true, &[0x89], DI, R(BX));
        self.op(true, &[0x89], SI, R(A));
        self.op(true, &[0x8b], BP, M(BX, RAM_PTR));
        for r in 0..8 {
            self.op(false, &[0x8b], 8 + r, M(BX, r as i32 * 4))
        }
        self.op(false, &[0x8b], SI, M(BX, SP));
        self.op(false, &[0x8b], DI, M(BX, BUDGET));
        self.bytes(&[0xff, 0xe0]); // jmp rax
                                   // Way out, with the next guest address in eax.
        self.exit = self.at;
        self.op(false, &[0x89], A, M(BX, PC));
        for r in 0..8 {
            self.op(false, &[0x89], 8 + r, M(BX, r as i32 * 4))
        }
        self.op(false, &[0x89], SI, M(BX, SP));
        self.op(false, &[0x89], DI, M(BX, BUDGET));
        for r in (4..8).rev() {
            self.bytes(&[0x41, 0x58 + r])
        }
        for r in [BP, BX] {
            self.b(0x58 + r)
        }
        self.b(0xc3);
        let miss = self.base as u64 + self.exit as u64;
        for i in 0..WORDS {
            unsafe { self.base.add(TABLE).cast::<u64>().add(i).write(miss) }
        }
    }

    /// The trace starting at `at`, or `None` if the interpreter has to take this instruction.
    pub fn trace(&mut self, at: u32, seen: &mut [bool]) -> Option<&Trace> {
        if at & 1 != 0 || at >= 0x40000 {
            return None;
        }
        let i = at as usize / 2;
        if self.index[i] == NONE {
            if self.at + 0x10000 > SIZE || self.marks.len() + 2 * MAX_LEN + 2 > MAX_MARKS {
                self.harvest(seen);
                self.flush()
            }
            self.compile(at);
        }
        self.traces.get(self.index[i] as usize)
    }
    /// Keeps translated code from running through `pc`, by unlinking every trace that does.
    pub fn watch(&mut self, pc: Option<u16>) {
        if self.watch == pc {
            return;
        }
        self.watch = pc;
        for i in 0..self.traces.len() {
            let t = &mut self.traces[i];
            let watched = pc.is_some_and(|p| t.addrs.iter().any(|&a| a as u16 == p));
            if std::mem::replace(&mut t.watched, watched) != watched {
                self.link(i)
            }
        }
    }
    /// Points jumps to a trace's address at its code, or at the way out if it is watched.
    fn link(&mut self, i: usize) {
        let t = &self.traces[i];
        let to = self.base as u64 + if t.watched { self.exit } else { t.entry } as u64;
        unsafe { self.base.add(TABLE).cast::<u64>().add(t.addrs[0] as usize / 2).write(to) }
    }
    /// Runs from `ctx.pc`, which must have a trace.
    pub fn enter(&self, ctx: &mut Ctx, ram: &mut [u8]) {
        assert_eq!(ram.len(), 0x3000);
        ctx.ram = (ram.as_mut_ptr() as usize).wrapping_sub(0xd000);
        ctx.bailed = 0;
        // SAFETY: the code only touches `ctx`, this mapping, the ROM and checked RAM offsets.
        unsafe {
            let code = *self.base.cast::<u64>().add(ctx.pc as usize / 2);
            let f: extern "sysv64" fn(*mut Ctx, u64) = std::mem::transmute(self.base.add(CODE));
            f(ctx, code);
        }
    }
    /// Moves the record of what ran into `seen` and clears it.
    pub fn harvest(&mut self, seen: &mut [bool]) {
        let marks = unsafe {
            std::slice::from_raw_parts_mut(self.base.add(MARKS), self.marks.len().next_multiple_of(32))
        };
        for (n, block) in marks.as_chunks_mut::<32>().0.iter_mut().enumerate() {
            if block.iter().fold(0, |a, b| a | b) == 0 {
                continue;
            }
            for (i, m) in block.iter_mut().enumerate() {
                if std::mem::take(m) == 0 {
                    continue;
                }
                let (t, len) = self.marks[n * 32 + i];
                for a in &self.traces[t as usize].addrs[..len as usize] {
                    seen[*a as usize / 2] = true
                }
            }
        }
    }
    /// Loads seen while learning, as flags per instruction word.
    pub fn learned(&self) -> impl Iterator<Item = u8> + '_ {
        let l = unsafe { std::slice::from_raw_parts(self.base.add(LEARN), 2 * WORDS) };
        (0..WORDS).map(move |i| (l[i] * READS_RAM) | (l[WORDS + i] * READS_ROM))
    }

    // --- Assembler ---
    fn b(&mut self, v: u8) {
        unsafe { self.base.add(self.at).write(v) }
        self.at += 1
    }
    fn bytes(&mut self, v: &[u8]) {
        for &x in v {
            self.b(x)
        }
    }
    fn d32(&mut self, v: u32) {
        self.bytes(&v.to_le_bytes())
    }
    /// `tail` is the size of the immediate that follows.
    fn enc(&mut self, w: bool, op: &[u8], reg: u8, rm: Rm, tail: usize) {
        let (x, b) = match rm {
            R(r) | M(r, _) => (0, r),
            X(b, i) => (i, b),
            Abs(_) => (0, 0),
        };
        let mut op = op;
        if op[0] == 0x66 {
            self.b(0x66);
            op = &op[1..]
        }
        let rex = (w as u8) << 3 | (reg >> 3) << 2 | (x >> 3) << 1 | b >> 3;
        if rex != 0 {
            self.b(0x40 | rex)
        }
        self.bytes(op);
        let reg = (reg & 7) << 3;
        match rm {
            R(r) => self.b(0xc0 | reg | r & 7),
            M(r, d) if i8::try_from(d).is_ok() => {
                self.b(0x40 | reg | r & 7);
                if r & 7 == 4 {
                    self.b(0x24)
                }
                self.b(d as u8)
            }
            M(r, d) => {
                self.b(0x80 | reg | r & 7);
                if r & 7 == 4 {
                    self.b(0x24)
                }
                self.d32(d as u32)
            }
            X(b, i) => {
                self.b(0x44 | reg);
                self.b((i & 7) << 3 | b & 7);
                self.b(0)
            }
            Abs(o) => {
                self.b(5 | reg);
                let d = o as i64 - (self.at + 4 + tail) as i64;
                self.d32(d as u32)
            }
        }
    }
    fn op(&mut self, w: bool, op: &[u8], reg: u8, rm: Rm) {
        self.enc(w, op, reg, rm, 0)
    }
    fn mov(&mut self, d: u8, s: u8) {
        self.op(false, &[0x8b], d, R(s))
    }
    fn movi(&mut self, d: u8, v: u32) {
        if d > 7 {
            self.b(0x41)
        }
        self.b(0xb8 + (d & 7));
        self.d32(v)
    }
    fn zx8(&mut self, d: u8, s: Rm) {
        self.op(false, &[0x0f, 0xb6], d, s)
    }
    /// Group 1 with a 32-bit immediate: 0 add, 1 or, 4 and, 5 sub, 6 xor, 7 cmp.
    fn alui(&mut self, op: u8, d: u8, v: u32) {
        if i8::try_from(v as i32).is_ok() {
            self.op(false, &[0x83], op, R(d));
            self.b(v as u8)
        } else {
            self.op(false, &[0x81], op, R(d));
            self.d32(v)
        }
    }
    fn shifti(&mut self, op: u8, d: u8, n: u8) {
        self.op(false, &[0xc1], op, R(d));
        self.b(n)
    }
    fn storeb(&mut self, to: Rm, v: u8) {
        self.enc(false, &[0xc6], 0, to, 1);
        self.b(v)
    }
    fn stored(&mut self, off: i32, v: u32) {
        self.op(false, &[0xc7], 0, M(BX, off));
        self.d32(v)
    }
    fn set(&mut self, cc: u8, off: i32) {
        self.op(false, &[0x0f, 0x90 | cc], 0, M(BX, off))
    }
    fn jcc(&mut self, cc: u8) -> usize {
        self.bytes(&[0x0f, 0x80 | cc]);
        self.d32(0);
        self.at
    }
    fn jmp(&mut self) -> usize {
        self.b(0xe9);
        self.d32(0);
        self.at
    }
    fn patch(&mut self, from: usize, to: usize) {
        unsafe { self.base.add(from - 4).cast::<i32>().write_unaligned(to as i32 - from as i32) }
    }
    fn here(&mut self, from: usize) {
        let at = self.at;
        self.patch(from, at)
    }
    fn jmp_to(&mut self, to: usize) {
        let j = self.jmp();
        self.patch(j, to)
    }

    // --- Guest state ---
    fn get8(&mut self, d: u8, n: usize) {
        let r = 8 + (n >> 1) as u8;
        if n & 1 == 0 {
            self.zx8(d, R(r))
        } else {
            self.mov(d, r);
            self.shifti(5, d, 8)
        }
    }
    /// Keeps the host's flags. `s` must be zero-extended and is lost.
    fn set8(&mut self, n: usize, s: u8) {
        let r = 8 + (n >> 1) as u8;
        if n & 1 == 0 {
            self.op(false, &[0x88], s, R(r));
            return;
        }
        self.rol8(s);
        self.zx8(r, R(r));
        self.lea(r, r, s);
    }
    /// rorx s, s, 24
    fn rol8(&mut self, s: u8) {
        self.bytes(&[0xc4, 0xe3, 0x7b, 0xf0, 0xc0 | s << 3 | s, 24])
    }
    fn lea(&mut self, d: u8, a: u8, b: u8) {
        self.op(false, &[0x8d], d, X(a, b))
    }
    fn lead(&mut self, d: u8, a: u8, v: i32) {
        self.op(false, &[0x8d], d, M(a, v))
    }
    fn er(n: usize) -> u8 {
        8 + (n >> 1) as u8
    }
    fn flag_const(&mut self, z: bool, s: bool) {
        self.op(false, &[0x66, 0xc7], 0, M(BX, FZ));
        self.bytes(&[z as u8, s as u8])
    }
    fn zs(&mut self) {
        self.set(4, FZ);
        self.set(8, FS)
    }
    fn test(&mut self, r: u8, size: usize) {
        match size {
            1 => self.op(false, &[0x84], r, R(r)),
            2 => self.op(false, &[0x66, 0x85], r, R(r)),
            4 => self.op(false, &[0x85], r, R(r)),
            _ => self.op(true, &[0x85], r, R(r)),
        }
    }
    fn bail(&mut self, cc: u8, k: usize) {
        let from = self.jcc(cc);
        self.cold.push(Cold::Bail { from, k })
    }

    /// Ends a path through the trace after `n` instructions.
    fn mark(&mut self, n: usize) {
        if n == 0 {
            return;
        }
        let id = self.marks.len();
        self.marks.push((self.traces.len() as u32, n as u32));
        self.storeb(Abs(MARKS + id), 1);
    }
    fn goto(&mut self, to: u32) {
        self.movi(A, to);
        if to < 0x40000 {
            self.op(false, &[0xff], 4, Abs(TABLE + to as usize * 4))
        } else {
            let e = self.exit;
            self.jmp_to(e)
        }
    }
    /// To the even address in eax.
    fn goto_eax(&mut self) {
        self.alui(7, A, 0x40000);
        let far = self.jcc(3);
        self.patch(far, self.exit);
        self.op(true, &[0x8d], D, Abs(TABLE));
        self.bytes(&[0xff, 0x24, 0x82]); // jmp [rdx+rax*4]
    }

    // --- Data memory ---
    fn note(&mut self, i: usize, kind: u8) {
        if self.usual.is_none() {
            self.storeb(Abs(LEARN + i + if kind == READS_ROM { WORDS } else { 0 }), 1)
        }
    }
    fn rom_ok(&self, i: usize) -> bool {
        self.usual.is_none_or(|u| u[i] != READS_RAM)
    }
    fn fetch(&mut self, size: usize, rm: Rm) {
        match size {
            1 => self.zx8(CX, rm),
            2 => self.op(false, &[0x0f, 0xb7], CX, rm),
            4 => self.op(false, &[0x8b], CX, rm),
            _ => self.op(true, &[0x8b], CX, rm),
        }
    }
    /// The address in eax is outside RAM unless this falls through.
    fn check(&mut self, size: usize) -> usize {
        self.lead(D, A, -0xd000);
        self.alui(7, D, 0x2000 - size as u32);
        self.jcc(7)
    }
    /// Loads from eax into (r/e)cx.
    fn load(&mut self, k: usize, q: &Insn, size: usize) {
        let i = q.at as usize / 2;
        let mut far = vec![];
        match q.seg {
            Seg::Fixed(0) => {}
            Seg::Fixed(_) | Seg::Dsr => {
                self.op(false, &[0x8b], D, M(BX, DSR));
                self.test(D, 4);
                far.push(self.jcc(5));
            }
        }
        let from = self.check(size);
        let back = self.at;
        self.note(i, READS_RAM);
        self.fetch(size, X(BP, A));
        let done = self.at;
        self.cold.push(Cold::Load { from, back, done, size, k, i });
        for from in far {
            self.cold.push(Cold::Far { from, done, size, k, i })
        }
    }
    /// Checks that eax can be written, always in segment 0.
    fn writable(&mut self, k: usize, size: usize) {
        let from = self.check(size);
        let back = self.at;
        self.cold.push(Cold::Store { from, back, size, k });
    }
    fn mem(&mut self, k: usize, q: &Insn, st: bool, n: usize, size: usize) -> Host {
        if size > 1 {
            self.alui(4, A, 0xfffe)
        }
        if st {
            if !matches!(q.seg, Seg::Fixed(0)) {
                self.op(false, &[0x83], 7, M(BX, DSR));
                self.b(0);
                self.bail(5, k);
            }
            self.writable(k, size);
            if size == 1 {
                self.get8(CX, n);
                self.op(false, &[0x88], CX, X(BP, A));
                return Host::No;
            }
            let r = Self::er(n & !(size - 1));
            for j in 0..size as u8 / 2 {
                if j > 0 {
                    self.alui(0, A, 2)
                }
                self.op(false, &[0x66, 0x89], r + j, X(BP, A));
            }
            return Host::No;
        }
        self.load(k, q, size);
        self.test(CX, size);
        self.zs();
        if size == 1 {
            self.set8(n, CX);
            return Host::Zs;
        }
        self.unpack(n & !(size - 1), size);
        if size == 2 {
            Host::Zs
        } else {
            Host::No
        }
    }
    /// Spreads rcx over registers.
    fn unpack(&mut self, n: usize, size: usize) {
        let r = Self::er(n);
        for j in 0..size as u8 / 2 {
            if j > 0 {
                self.op(true, &[0xc1], 5, R(CX));
                self.b(16)
            }
            self.op(false, &[0x0f, 0xb7], r + j, R(CX));
        }
    }

    // --- Decoder ---
    fn word(&self, a: u32) -> u16 {
        u16::from_le_bytes([self.rom[a as usize], self.rom[a as usize + 1]])
    }
    /// `None` for what the interpreter should do.
    fn decode(&self, at: u32) -> Option<Insn> {
        if at >= 0x40000 || at & 0xffff > 0xfff0 || self.special == Some(at) {
            return None;
        }
        let (mut x, mut pc) = (self.word(at), at + 2);
        let (mut seg, mut set) = (Seg::Fixed(0), None);
        if x >> 8 == 0xe3 {
            set = Some(Set::Const(x as u8));
            seg = Seg::Fixed(x as u8)
        } else if x & 0xff0f == 0x900f {
            set = Some(Set::Reg((x >> 4 & 15) as u8));
            seg = Seg::Dsr
        } else if x == 0xfe9f {
            seg = Seg::Dsr
        }
        if x >> 8 == 0xe3 || x & 0xff0f == 0x900f || x == 0xfe9f {
            x = self.word(pc);
            pc += 2
        }
        let (n, m, l) = (x >> 8 & 15, x >> 4 & 15, x & 15);
        let mut arg = false;
        let ok = match x >> 12 {
            0..=7 => true,
            8 => match l {
                15 => matches!(m, 1 | 3 | 5) || m & 1 == 0 && n == m + 1,
                _ => true,
            },
            9 => match l {
                10..=14 => true,
                8 | 9 => {
                    arg = true;
                    true
                }
                0..=7 => match m {
                    1 => {
                        arg = true;
                        l < 4
                    }
                    3 | 5 => true,
                    _ => m & 1 == 0 && l < 4,
                },
                _ => false,
            },
            10 => match l {
                8 | 9 => {
                    arg = true;
                    true
                }
                0..=2 => {
                    arg = m & 8 != 0;
                    true
                }
                10 => m == 1 || n == 1,
                _ => false,
            },
            11 | 13 => true,
            12 => n != 15,
            14 => n & 1 == 0 || n == 1 || x == 0xeb7f || x == 0xed80,
            _ => match x {
                0xfe1f | 0xfe2f | 0xfe3f | 0xfe8f | 0xfecf => true,
                0xfe0f | 0xffff => false,
                _ => match l {
                    0 | 1 => {
                        arg = true;
                        m == 0
                    }
                    2 | 3 | 10 => n == 0,
                    4..=7 | 9 => true,
                    11 | 12 => {
                        arg = true;
                        n == 0
                    }
                    14 => match m {
                        0..=7 => true,
                        12 => n & 6 == 0 && n != 0,
                        8 => n & 4 == 0 && n != 0,
                        _ => false,
                    },
                    _ => false,
                },
            },
        };
        if !ok || matches!(x >> 12, 9 if l == 15) {
            return None;
        }
        let v = if arg {
            pc += 2;
            self.word(pc - 2)
        } else {
            0
        };
        // Peripherals at a fixed address always need the interpreter.
        let fixed = x >> 12 == 9 && l < 8 && m == 1 || x >> 12 == 10 && l < 3 && m & 8 != 0;
        if fixed && (0xefff..0xf800).contains(&v) {
            return None;
        }
        Some(Insn { at, next: pc, x, arg: v, seg, set })
    }
    /// Flags (bits C, Z, S, OV, HC) that an instruction overwrites without looking at any, and
    /// whether it neither reads flags nor can leave the trace. Only for simple ones.
    fn kills(q: &Insn) -> Option<u8> {
        let (x, l) = (q.x, q.x & 15);
        if q.set.is_some() || matches!(q.seg, Seg::Dsr) {
            return None;
        }
        let alu = |op| match op {
            0 | 2 | 3 | 4 => Some(6),
            1 | 7 | 8 => Some(31),
            _ => None,
        };
        match x >> 12 {
            op @ 0..=7 => alu(op),
            8 if l < 9 => alu(l),
            9 if (10..=14).contains(&l) => Some(0),
            14 if x >> 8 & 1 == 0 => Some(if x & 0x80 != 0 { 31 } else { 6 }),
            15 => match l {
                4 => Some(2),
                5 => Some(6),
                6 | 7 => Some(31),
                0 | 1 => Some(0),
                10..=12 if x >> 8 == 0xf0 => Some(0),
                _ => None,
            },
            _ => None,
        }
    }

    fn compile(&mut self, start: u32) {
        // Collect the path first: through jumps, calls, known returns and untaken branches.
        let mut path: Vec<Insn> = vec![];
        let (mut at, mut link) = (start, None);
        while path.len() < MAX_LEN {
            let Some(q) = self.decode(at) else { break };
            path.push(q);
            let (x, seg) = (q.x, q.at & 0xf0000);
            at = q.next;
            if x >> 12 == 15 && x & 0xfe == 0 {
                if x & 1 != 0 {
                    link = Some(q.next)
                }
                at = (x as u32 >> 8 & 15) << 16 | q.arg as u32 & 0xfffe;
            } else if x == 0xfe1f {
                match link {
                    Some(l) => at = l,
                    None => break,
                }
            } else if x >> 12 == 12 {
                let to = Self::target(&q);
                if x >> 8 == 0xce {
                    at = to
                } else if to <= q.at {
                    break;
                }
            } else if x >> 12 == 15
                && (matches!(x & 0xff0f, 0xf002 | 0xf003) || x & 0xf0ff == 0xf08e && x & 0x200 != 0)
            {
                break;
            } else if x & 0xf0ff == 0xf08e && x & 0x800 != 0 {
                link = None
            }
            if at & 0xf0000 != seg && x >> 12 != 15 || at == start {
                break;
            }
        }
        if path.is_empty() {
            self.index[start as usize / 2] = INTERPRET;
            return;
        }
        // Flags nobody can see: overwritten before anything reads them or leaves the trace.
        let mut live = vec![31u8; path.len()];
        let mut l = 31;
        for k in (0..path.len()).rev() {
            live[k] = l;
            l = match Self::kills(&path[k]) {
                Some(f) => l & !f,
                None => 31,
            };
        }

        let entry = self.at;
        self.op(false, &[0x81], 5, R(DI));

        self.d32(path.len() as u32);
        let out = self.jcc(8);
        let mut host = Host::No;
        let mut open = true;
        let mut link = None;
        for (k, q) in path.iter().enumerate() {
            let last = k + 1 == path.len();
            (host, open) = self.insn(k, q, last, host, live[k], &mut link);
        }
        if open {
            let n = path.len();
            self.mark(n);
            self.goto(at)
        }
        self.cold_code(&path);
        self.here(out);
        self.alui(0, DI, path.len() as u32);
        self.movi(A, start);
        let e = self.exit;
        self.jmp_to(e);
        self.index[start as usize / 2] = self.traces.len() as u32;
        let addrs: Box<[u32]> = path.iter().map(|q| q.at).collect();
        let watched = self.watch.is_some_and(|p| addrs.iter().any(|&a| a as u16 == p));
        self.traces.push(Trace { len: path.len() as u32, addrs, entry, watched });
        self.link(self.traces.len() - 1);
    }
    fn target(q: &Insn) -> u32 {
        q.at & 0xf0000 | (q.next as u16).wrapping_add((q.x as u8 as i8 as i16 * 2) as u16) as u32
    }

    fn cold_code(&mut self, path: &[Insn]) {
        let total = path.len();
        let mut bails: Vec<(usize, usize)> = vec![];
        for c in std::mem::take(&mut self.cold) {
            match c {
                Cold::Bail { from, k } => bails.push((k, from)),
                Cold::Exit { from, k, to } => {
                    self.here(from);
                    self.alui(0, DI, (total - k - 1) as u32);
                    self.mark(k + 1);
                    self.goto(to);
                }
                Cold::Load { from, back, done, size, k, i } => {
                    self.here(from);
                    // Display RAM reads like any other.
                    self.alui(7, D, 0x2800);
                    let low = self.jcc(2);
                    self.alui(7, D, 0x3000 - size as u32);
                    let j = self.jcc(6);
                    self.patch(j, back);
                    self.here(low);
                    // Below RAM lies the ROM.
                    self.alui(7, A, 0xd000 - size as u32);
                    bails.push((k, self.jcc(7)));
                    if self.rom_ok(i) {
                        self.rom_load(size, i);
                        self.jmp_to(done)
                    } else {
                        bails.push((k, self.jmp()))
                    }
                }
                Cold::Far { from, done, size, k, i } => {
                    self.here(from);
                    if !self.rom_ok(i) {
                        bails.push((k, self.jmp()));
                        continue;
                    }
                    self.alui(7, D, 3);
                    bails.push((k, self.jcc(7)));
                    self.alui(7, A, 0x10000 - size as u32);
                    bails.push((k, self.jcc(7)));
                    self.shifti(4, D, 16);
                    self.op(false, &[0x09], D, R(A));
                    self.rom_load(size, i);
                    // Everything after a load has finished with the address.
                    self.jmp_to(done);
                }
                Cold::Store { from, back, size, k } => {
                    self.here(from);
                    self.alui(7, D, 0x2800);
                    bails.push((k, self.jcc(2)));
                    self.alui(7, D, 0x3000 - size as u32);
                    let j = self.jcc(6);
                    self.patch(j, back);
                    bails.push((k, self.jmp()));
                }
                Cold::Best { from, back, at } => {
                    self.here(from);
                    let above = self.jcc(7);
                    self.op(false, &[0x81], 7, M(BX, BEST_AT));
                    self.d32(at);
                    let j = self.jcc(6);
                    self.patch(j, back);
                    self.here(above);
                    self.op(false, &[0x89], SI, M(BX, BEST_SP));
                    self.stored(BEST_AT, at);
                    self.jmp_to(back);
                }
                Cold::DivZero { from, back } => {
                    self.here(from);
                    self.zx8(D, R(A));
                    self.movi(A, 0xffff);
                    self.jmp_to(back);
                }
            }
        }
        bails.sort();
        for g in bails.chunk_by(|a, b| a.0 == b.0) {
            let k = g[0].0;
            for &(_, from) in g {
                self.here(from)
            }
            if path[k].set.is_some() {
                self.op(false, &[0x8b], D, M(BX, OLD_DSR));
                self.op(false, &[0x89], D, M(BX, DSR))
            }
            self.alui(0, DI, (total - k) as u32);
            self.mark(k);
            self.stored(BAILED, 1);
            self.movi(A, path[k].at);
            let e = self.exit;
            self.jmp_to(e);
        }
    }
    fn rom_load(&mut self, size: usize, i: usize) {
        self.note(i, READS_ROM);
        self.bytes(&[0x48, 0xba]); // mov rdx, imm64
        let p = self.rom.as_ptr() as u64;
        self.bytes(&p.to_le_bytes());
        self.fetch(size, X(D, A));
    }

    /// Flags after an addition or subtraction that is still in the host's flags.
    fn arith_flags(&mut self, live: u8, chain: bool) {
        if live & 1 != 0 {
            self.set(2, FC)
        }
        if live & 4 != 0 {
            self.set(8, FS)
        }
        if live & 8 != 0 {
            self.set(0, FO)
        }
        if live & 2 != 0 && !chain {
            self.set(4, FZ)
        }
    }
    /// Loads the guest's carry into the host's.
    fn carry_in(&mut self) {
        self.op(false, &[0x0f, 0xba], 4, M(BX, FC));
        self.b(0)
    }
    /// `n` op= ecx or an immediate.
    fn alu(&mut self, op: u16, n: usize, b: Option<u8>, live: u8) -> Host {
        if let 0 = op {
            match b {
                Some(v) => {
                    if n & 1 == 0 {
                        self.bytes(&[0x41, 0xb0 + (n >> 1) as u8, v])
                    } else {
                        self.movi(CX, v as u32);
                        self.set8(n, CX)
                    }
                    if live & 6 != 0 {
                        self.flag_const(v == 0, v & 0x80 != 0)
                    }
                    return Host::No;
                }
                None => {
                    self.test(CX, 1);
                    if live & 6 != 0 {
                        self.zs()
                    }
                    self.set8(n, CX);
                    return Host::Zs;
                }
            }
        }
        self.get8(A, n);
        let chain = matches!(op, 5 | 6 | 9);
        if chain {
            self.carry_in()
        }
        let code = match op {
            1 => 0,
            2 => 4,
            3 => 1,
            4 => 6,
            5 | 9 => 3,
            6 => 2,
            _ => {
                if op == 7 {
                    7
                } else {
                    5
                }
            }
        };
        match b {
            Some(v) => {
                self.op(false, &[0x80], code, R(A));
                self.b(v)
            }
            None => self.op(false, &[code << 3 | 2], A, R(CX)),
        }
        if matches!(op, 2..=4) {
            if live & 6 != 0 {
                self.zs()
            }
            self.set8(n, A);
            return Host::Zs;
        }
        self.arith_flags(live, chain);
        if live & 16 != 0 {
            // lahf puts the half carry in bit 12; keep the result.
            self.mov(D, A);
            self.b(0x9f);
            self.op(false, &[0x89], A, M(BX, HC));
            self.zx8(A, R(D));
        }
        if chain {
            self.set8_unless_compare(op, n);
            self.chain_z();
            return Host::No;
        }
        self.set8_unless_compare(op, n);
        Host::All
    }
    fn set8_unless_compare(&mut self, op: u16, n: usize) {
        if !matches!(op, 5 | 7) {
            self.mov(CX, A);
            self.set8(n, CX)
        }
    }
    /// Z of a chained operation: only ever cleared.
    fn chain_z(&mut self) {
        self.test(A, 1);
        self.op(false, &[0x0f, 0x94], 0, R(A)); // setz al
        self.op(false, &[0x20], A, M(BX, FZ));
    }
    /// 16-bit: `n` op= ecx.
    fn arith16(&mut self, n: usize, sub: bool, keep: bool, live: u8) -> Host {
        let r = Self::er(n);
        if live & 16 != 0 {
            // Carry into bit 12 is a ^ b ^ result.
            if sub {
                self.mov(D, r);
                self.op(false, &[0x2b], D, R(CX))
            } else {
                self.lea(D, r, CX)
            }
            self.op(false, &[0x33], D, R(r));
            self.op(false, &[0x33], D, R(CX));
            self.op(false, &[0x89], D, M(BX, HC));
        }
        self.op(
            false,
            &[
                0x66,
                if !keep {
                    0x3b
                } else if sub {
                    0x2b
                } else {
                    0x03
                },
            ],
            r,
            R(CX),
        );
        self.arith_flags(live, false);
        Host::All
    }

    /// Jumps to a cold exit if the condition holds; returns the jump.
    fn branch(&mut self, c: u16, host: Host) -> usize {
        const DIRECT: [u8; 14] = [3, 2, 7, 6, 13, 12, 15, 14, 5, 4, 1, 0, 9, 8];
        let ok = match host {
            Host::All => true,
            Host::Zs => matches!(c, 8 | 9 | 12 | 13),
            Host::No => false,
        };
        if ok {
            return self.jcc(DIRECT[c as usize]);
        }
        let a = match c {
            0..=3 => FC,
            4..=7 => FO,
            8 | 9 => FZ,
            10 | 11 => FO,
            _ => FS,
        };
        self.zx8(A, M(BX, a));
        if (4..=7).contains(&c) {
            self.op(false, &[0x32], A, M(BX, FS))
        }
        if matches!(c, 2 | 3 | 6 | 7) {
            self.op(false, &[0x0a], A, M(BX, FZ))
        }
        self.test(A, 1);
        self.jcc(if c & 1 != 0 { 5 } else { 4 })
    }

    fn insn(
        &mut self,
        k: usize,
        q: &Insn,
        _last: bool,
        host: Host,
        live: u8,
        link: &mut Option<u32>,
    ) -> (Host, bool) {
        let x = q.x;
        let (n, m, l) = ((x >> 8 & 15) as usize, (x >> 4 & 15) as usize, x & 15);
        let i = q.at as usize / 2;
        if q.set.is_some() {
            self.op(false, &[0x8b], D, M(BX, DSR));
            self.op(false, &[0x89], D, M(BX, OLD_DSR))
        }
        match q.set {
            Some(Set::Const(v)) => self.stored(DSR, v as u32),
            Some(Set::Reg(r)) => {
                self.get8(CX, r as usize);
                self.op(false, &[0x89], CX, M(BX, DSR))
            }
            None => {}
        }
        let mut h = Host::No;
        match x >> 12 {
            op @ 0..=7 => h = self.alu(op, n, Some(x as u8), live),
            8 if l == 15 => match m {
                1 | 3 => {
                    self.zx8(A, M(BX, FC));
                    self.shifti(4, A, 8);
                    self.op(false, &[0x8b], D, M(BX, HC));
                    self.shifti(5, D, 3);
                    self.alui(4, D, 0x200);
                    self.lea(A, A, D);
                    self.get8(CX, n);
                    self.lea(A, A, CX);
                    if m == 3 {
                        self.alui(0, A, 0x400)
                    }
                    self.op(true, &[0x8d], D, Abs(DECIMAL));
                    self.bytes(&[0x48, 0x8b, 0x04, 0xc2]); // mov rax, [rdx+rax*8]
                    self.zx8(CX, R(A));
                    self.set8(n, CX);
                    self.shifti64(A, 16);
                    self.op(false, &[0x66, 0x89], A, M(BX, FC));
                    self.shifti64(A, 16);
                    self.op(false, &[0x88], A, M(BX, FS));
                    self.shifti64(A, 16);
                    self.op(false, &[0x89], A, M(BX, HC));
                }
                5 => {
                    self.get8(CX, n);
                    self.movi(A, 0);
                    self.op(false, &[0x2a], A, R(CX));
                    self.arith_flags(31, false);
                    self.mov(D, A);
                    self.b(0x9f);
                    self.op(false, &[0x89], A, M(BX, HC));
                    self.zx8(A, R(D));
                    self.set8(n, A);
                }
                _ => {
                    let r = Self::er(m);
                    self.op(false, &[0x66, 0x0f, 0xbe], A, R(r)); // movsx ax, r8
                    self.op(false, &[0x0f, 0xb7], r, R(A));
                    self.test(r, 2);
                    self.zs();
                    h = Host::Zs;
                }
            },
            8 if l < 10 => {
                self.get8(CX, m);
                h = self.alu(l, n, None, live)
            }
            8 => self.shift_by(l - 10, n, m),
            9 if (10..=14).contains(&l) => self.shift(l - 10, n, m as u8 & 7),
            9 | 10 if l == 8 || l == 9 => {
                self.lead(A, Self::er(m), q.arg as i16 as i32);
                self.op(false, &[0x0f, 0xb7], A, R(A));
                h = self.mem(k, q, l == 9, n, if x >> 12 == 9 { 1 } else { 2 });
            }
            9 => {
                let size = 1usize << (l >> 1);
                match m {
                    1 => self.movi(A, q.arg as u32),
                    3 | 5 => self.op(false, &[0x8b], A, M(BX, EA)),
                    _ => self.mov(A, Self::er(m)),
                }
                h = self.mem(k, q, l & 1 != 0, n, size);
                if m == 5 {
                    self.op(false, &[0x8b], A, M(BX, EA));
                    self.alui(0, A, size as u32);
                    self.alui(4, A, if size > 1 { 0xfffe } else { 0xffff });
                    self.op(false, &[0x89], A, M(BX, EA));
                    h = Host::No;
                }
            }
            10 if l < 3 => {
                let bit = 1u32 << (m & 7);
                if m & 8 != 0 {
                    self.movi(A, q.arg as u32);
                    self.load(k, q, 1);
                    if l != 1 {
                        // A load from ROM may have replaced the address, and must not write anyway.
                        if !matches!(q.seg, Seg::Fixed(0)) {
                            self.op(false, &[0x83], 7, M(BX, DSR));
                            self.b(0);
                            self.bail(5, k)
                        }
                        self.movi(A, q.arg as u32);
                        self.writable(k, 1);
                    }
                } else {
                    self.get8(CX, n)
                }
                self.bytes(&[0xf6, 0xc1, bit as u8]); // test cl, bit
                self.set(4, FZ);
                if l != 1 {
                    if l == 0 {
                        self.alui(1, CX, bit)
                    } else {
                        self.alui(4, CX, !bit & 0xff)
                    }
                    if m & 8 != 0 {
                        self.op(false, &[0x88], CX, X(BP, A))
                    } else {
                        self.set8(n, CX)
                    }
                }
            }
            10 => {
                if m == 1 {
                    self.mov(Self::er(n), SI)
                } else {
                    self.mov(A, Self::er(m));
                    self.alui(4, A, 0xfffe);
                    self.new_sp(k);
                }
            }
            op @ (11 | 13) => {
                let d = ((x & 0x3f) << 10) as i16 >> 10;
                self.lead(A, Self::er(if x & 0x40 != 0 { 14 } else { 12 }), d as i32);
                self.op(false, &[0x0f, 0xb7], A, R(A));
                h = self.mem(k, q, x & 0x80 != 0, n, if op == 11 { 2 } else { 1 });
            }
            12 => {
                if n == 14 {
                    return (h, true);
                }
                let from = self.branch(n as u16, host);
                let to = Self::target(q);
                self.cold.push(Cold::Exit { from, k, to });
            }
            14 if n & 1 == 0 => {
                let v = (((x & 0x7f) << 9) as i16 >> 9) as u16;
                if x & 0x80 != 0 {
                    self.movi(CX, v as u32);
                    h = self.arith16(n, false, true, live)
                } else {
                    self.movi(Self::er(n), v as u32);
                    if live & 6 != 0 {
                        self.flag_const(v == 0, v & 0x8000 != 0)
                    }
                }
            }
            14 => match n {
                1 => {
                    self.lead(A, SI, x as u8 as i8 as i32);
                    self.new_sp(k)
                }
                _ => self.storeb(M(BX, FC), (n == 13) as u8),
            },
            _ => return self.insn_f(k, q, live, link, n, m, l, i),
        }
        (h, true)
    }
    fn shifti64(&mut self, d: u8, n: u8) {
        self.op(true, &[0xc1], 5, R(d));
        self.b(n)
    }
    /// SP = eax, if that is inside the stack.
    fn new_sp(&mut self, k: usize) {
        self.lead(D, A, -(STACK_LIMIT as i32));
        self.alui(7, D, (STACK_TOP - STACK_LIMIT) as u32);
        self.bail(7, k);
        self.mov(SI, A);
    }
    fn shift(&mut self, op: u16, n: usize, w: u8) {
        if w == 0 {
            return;
        }
        self.get8(A, n);
        if op == 1 {
            self.get8(D, (n + 15) & 15);
            self.shifti(5, D, 8 - w)
        }
        if op == 3 {
            self.get8(D, (n + 1) & 15);
            self.shifti(4, D, 8 - w)
        }
        self.op(false, &[0x0f, 0xba], 4, R(A)); // bt eax, carry
        self.b(if op < 2 { 8 - w } else { w - 1 });
        self.set(2, FC);
        match op {
            0 | 1 => self.shifti(4, A, w),
            2 | 3 => self.shifti(5, A, w),
            _ => {
                self.op(false, &[0x0f, 0xbe], A, R(A));
                self.shifti(7, A, w)
            }
        }
        if op & 1 != 0 {
            self.op(false, &[0x09], D, R(A))
        }
        self.zx8(A, R(A));
        self.set8(n, A);
    }
    /// Shift by a register; a count of zero changes nothing, not even the carry.
    fn shift_by(&mut self, op: u16, n: usize, m: usize) {
        self.get8(CX, m);
        self.alui(4, CX, 7);
        let none = self.jcc(4);
        self.get8(A, n);
        // Put the neighbour next to the value, so that one shift does it all.
        match op {
            0 | 1 => {
                self.shifti(4, A, 8);
                if op == 1 {
                    self.get8(D, (n + 15) & 15);
                    self.op(false, &[0x09], D, R(A))
                }
                self.op(false, &[0xd3], 4, R(A));
                self.op(false, &[0x0f, 0xba], 4, R(A));
                self.b(16);
                self.set(2, FC);
                self.shifti(5, A, 8);
            }
            _ => {
                if op == 3 {
                    self.get8(D, (n + 1) & 15);
                    self.shifti(4, D, 8);
                    self.op(false, &[0x09], D, R(A))
                }
                if op == 4 {
                    self.op(false, &[0x0f, 0xbe], A, R(A))
                }
                self.op(false, &[0xd3], if op == 4 { 7 } else { 5 }, R(A));
                self.set(2, FC);
            }
        }
        self.zx8(A, R(A));
        self.set8(n, A);
        self.here(none);
    }

    #[allow(clippy::too_many_arguments)]
    fn insn_f(
        &mut self,
        k: usize,
        q: &Insn,
        live: u8,
        link: &mut Option<u32>,
        n: usize,
        m: usize,
        l: u16,
        i: usize,
    ) -> (Host, bool) {
        let mut h = Host::No;
        match q.x {
            0xfe8f => return (h, true),
            0xfecf => {
                self.op(false, &[0x80], 6, M(BX, FC));
                self.b(1);
                return (h, true);
            }
            0xfe1f => {
                if link.is_some() {
                    return (h, true);
                }
                self.op(false, &[0x8b], A, M(BX, LINK));
                self.b(0xa9);
                self.d32(0xfffc_0001); // test eax, imm
                self.bail(5, k);
                self.mark(k + 1);
                self.goto_eax();
                return (h, false);
            }
            0xfe2f | 0xfe3f => {
                self.op(false, &[0x8b], A, M(BX, EA));
                self.writable(k, 1);
                self.note(i, READS_RAM);
                self.zx8(CX, X(BP, A));
                self.op(false, &[0x80], if q.x == 0xfe2f { 0 } else { 5 }, R(CX));
                self.b(1);
                self.arith_flags(14, false);
                self.op(false, &[0x88], CX, X(BP, A));
                self.b(0x9f);
                self.op(false, &[0x89], A, M(BX, HC));
                return (h, true);
            }
            _ => {}
        }
        match l {
            0 | 1 => {
                if l == 1 {
                    self.op(false, &[0x3b], SI, M(BX, BEST_SP));
                    let from = self.jcc(3);
                    self.cold.push(Cold::Best { from, back: self.at, at: q.at });
                    self.stored(LINK, q.next);
                    *link = Some(q.next);
                }
            }
            2 | 3 => {
                self.mov(A, Self::er(m));
                self.alui(4, A, 0xfffe);
                self.alui(1, A, q.at & 0xf0000);
                if l == 3 {
                    self.stored(LINK, q.next)
                }
                self.mark(k + 1);
                self.goto_eax();
                return (h, false);
            }
            4 => {
                self.zx8(A, R(Self::er(n)));
                self.get8(CX, m);
                self.op(false, &[0x0f, 0xaf], A, R(CX));
                self.mov(Self::er(n), A);
                if live & 2 != 0 {
                    self.test(A, 4);
                    self.set(4, FZ)
                }
            }
            5 => {
                let (d, s) = (Self::er(n), Self::er(m));
                if d != s {
                    self.mov(d, s)
                }
                self.test(d, 2);
                if live & 6 != 0 {
                    self.zs()
                }
                h = Host::Zs;
            }
            6 | 7 => {
                self.mov(CX, Self::er(m));
                h = self.arith16(n, l == 7, l == 6, live)
            }
            9 => {
                self.get8(CX, m);
                self.mov(A, Self::er(n));
                self.test(CX, 4);
                self.set(4, FC);
                let from = self.jcc(4);
                self.movi(D, 0);
                self.op(false, &[0xf7], 6, R(CX)); // div ecx
                self.cold.push(Cold::DivZero { from, back: self.at });
                self.mov(Self::er(n), A);
                self.test(A, 4);
                self.set(4, FZ);
                self.set8(m, D);
            }
            10 => {
                let r = Self::er(m);
                self.op(false, &[0x89], r, M(BX, EA))
            }
            11 => {
                self.lead(A, Self::er(m), q.arg as i16 as i32);
                self.op(false, &[0x0f, 0xb7], A, R(A));
                self.op(false, &[0x89], A, M(BX, EA));
            }
            12 => self.stored(EA, q.arg as u32),
            _ => return self.stack(k, link, n, m, i),
        }
        (h, true)
    }
    /// PUSH and POP. SP stays inside the stack, so the accesses need no other check.
    fn stack(&mut self, k: usize, link: &mut Option<u32>, n: usize, m: usize, i: usize) -> (Host, bool) {
        let bytes = match m {
            0 | 4 => 2,
            1..=3 => 1 << m,
            5..=7 => 1 << (m - 4),
            _ => (n & 1) * 2 + (n >> 3 & 1) * 4 + (n >> 1 & 1) * 4,
        } as i32;
        if matches!(m, 4..=7 | 12) {
            self.lead(A, SI, -bytes);
            self.alui(7, A, STACK_LIMIT as u32);
            self.bail(2, k);
            self.mov(SI, A);
            self.alui(4, A, 0xfffe);
            match m {
                4 => {
                    self.get8(CX, n);
                    self.op(false, &[0x66, 0x89], CX, M2(A))
                }
                12 => {
                    if n & 1 != 0 {
                        self.op(false, &[0x8b], CX, M(BX, EA));
                        self.op(false, &[0x66, 0x89], CX, M2(A));
                        if n & 8 != 0 {
                            self.alui(0, A, 2)
                        }
                    }
                    if n & 8 != 0 {
                        self.op(false, &[0x8b], CX, M(BX, LINK));
                        self.op(false, &[0x89], CX, M2(A))
                    }
                }
                _ => {
                    let r = Self::er(n & !(bytes as usize - 1));
                    for j in 0..bytes as u8 / 2 {
                        if j > 0 {
                            self.alui(0, A, 2)
                        }
                        self.op(false, &[0x66, 0x89], r + j, M2(A))
                    }
                }
            }
            return (Host::No, true);
        }
        self.lead(D, SI, bytes);
        self.alui(7, D, STACK_TOP as u32);
        self.bail(7, k);
        self.mov(A, SI);
        self.mov(SI, D);
        self.alui(4, A, 0xfffe);
        self.note(i, READS_RAM);
        match m {
            0 => {
                self.fetch(1, M2(A));
                self.set8(n, CX)
            }
            8 => {
                if n & 1 != 0 {
                    self.fetch(2, M2(A));
                    self.op(false, &[0x89], CX, M(BX, EA));
                    self.alui(0, A, 2)
                }
                if n & 8 != 0 {
                    self.fetch(4, M2(A));
                    self.alui(4, CX, 0xfffff);
                    self.op(false, &[0x89], CX, M(BX, LINK));
                    self.alui(0, A, 4);
                    *link = None
                }
                if n & 2 != 0 {
                    self.fetch(4, M2(A));
                    self.alui(4, CX, 0xffffe);
                    self.mov(A, CX);
                    self.mark(k + 1);
                    self.goto_eax();
                    return (Host::No, false);
                }
            }
            _ => {
                self.fetch(bytes as usize, M2(A));
                self.unpack(n & !(bytes as usize - 1), bytes as usize)
            }
        }
        (Host::No, true)
    }
}
/// Guest address in a register, in RAM.
#[allow(non_snake_case)]
fn M2(a: u8) -> Rm {
    X(BP, a)
}
