//! nX-U16/100 core. One call to `step` runs one instruction, including any DSR prefix.
use crate::{bus::Bus, jit::Ctx};

const C: u8 = 0x80;
const Z: u8 = 0x40;
const S: u8 = 0x20;
const OV: u8 = 0x10;
const MIE: u8 = 0x08;
const HC: u8 = 0x04;

#[derive(Default, Clone, PartialEq, Hash, Debug)]
pub struct Cpu {
    pub r: [u8; 16],
    pub pc: u16,
    pub csr: u8,
    pub sp: u16,
    ea: u16,
    dsr: u8,
    pub psw: u8,
    lr: u16,
    lcsr: u8,
    elr: [u16; 4],
    ecsr: [u8; 4],
    epsw: [u8; 4],
    /// First address at which an unknown opcode or BRK was executed.
    pub fault: Option<(u32, u16)>,
}

impl Cpu {
    pub fn reset(&mut self, bus: &Bus) {
        *self = Cpu { sp: bus.code(0), pc: bus.code(2) & !1, ..Cpu::default() };
    }

    /// Return address in LR.
    pub fn link(&self) -> u32 {
        (self.lcsr as u32) << 16 | self.lr as u32
    }
    /// Same registers, leaving out what only the last interrupt saved.
    pub fn same(&self, o: &Cpu) -> bool {
        (self.r, self.pc, self.csr, self.sp, self.ea, self.dsr, self.psw, self.lr, self.lcsr)
            == (o.r, o.pc, o.csr, o.sp, o.ea, o.dsr, o.psw, o.lr, o.lcsr)
    }
    /// Address of the next instruction.
    pub fn at(&self) -> u32 {
        (self.csr as u32) << 16 | self.pc as u32
    }

    /// Hands the registers to translated code and takes them back.
    pub fn save(&self, c: &mut Ctx) {
        c.er = std::array::from_fn(|i| self.er(2 * i) as u32);
        (c.sp, c.pc, c.ea, c.dsr, c.link) =
            (self.sp as u32, self.at(), self.ea as u32, self.dsr as u32, self.link());
        c.flags = [C, Z, S, OV].map(|f| (self.psw & f != 0) as u8);
        c.hc = if self.psw & HC != 0 { 1 << 12 } else { 0 };
    }
    pub fn restore(&mut self, c: &Ctx) {
        for (i, &v) in c.er.iter().enumerate() {
            self.set_er(2 * i, v as u16)
        }
        (self.sp, self.pc, self.csr, self.ea, self.dsr) =
            (c.sp as u16, c.pc as u16, (c.pc >> 16) as u8, c.ea as u16, c.dsr as u8);
        (self.lr, self.lcsr) = (c.link as u16, (c.link >> 16) as u8);
        let [cy, z, s, ov] = c.flags;
        self.psw = self.psw & 0x0b | cy << 7 | z << 6 | s << 5 | ov << 4 | ((c.hc >> 12 & 1) as u8 * HC);
    }
    /// Decimal adjustment of `a`: result, C, Z, S, HC.
    pub fn decimal_table(a: u8, carry: bool, half: bool, sub: bool) -> (u8, bool, bool, bool, bool) {
        let mut c = Cpu { psw: (carry as u8 * C) | (half as u8 * HC), ..Cpu::default() };
        c.r[0] = a;
        c.decimal(0, sub);
        (c.r[0], c.psw & C != 0, c.psw & Z != 0, c.psw & S != 0, c.psw & HC != 0)
    }

    fn fetch(&mut self, bus: &Bus) -> u16 {
        let v = bus.code((self.csr as u32) << 16 | self.pc as u32);
        self.pc = self.pc.wrapping_add(2);
        v
    }
    fn er(&self, n: usize) -> u16 {
        u16::from_le_bytes([self.r[n & 14], self.r[n | 1]])
    }
    fn set_er(&mut self, n: usize, v: u16) {
        [self.r[n & 14], self.r[n | 1]] = v.to_le_bytes();
    }
    fn flag(&mut self, f: u8, on: bool) {
        if on {
            self.psw |= f
        } else {
            self.psw &= !f
        }
    }
    fn zs8(&mut self, v: u8) {
        self.flag(Z, v == 0);
        self.flag(S, v & 0x80 != 0);
    }
    fn zs16(&mut self, v: u16) {
        self.flag(Z, v == 0);
        self.flag(S, v & 0x8000 != 0);
    }
    /// Adds or subtracts with full flags. `chain` keeps Z only if it was already set.
    fn arith(&mut self, a: u32, b: u32, sub: bool, chain: bool, wide: bool) -> u32 {
        let cin = (chain && self.psw & C != 0) as u32;
        let (mask, sign, half) = if wide { (0xffff, 0x8000, 0xfff) } else { (0xff, 0x80, 0xf) };
        let (full, h) = if sub {
            (a.wrapping_sub(b).wrapping_sub(cin), (a & half) < (b & half) + cin)
        } else {
            (a + b + cin, (a & half) + (b & half) + cin > half)
        };
        let v = full & mask;
        let ov = if sub { (a ^ b) & (a ^ v) } else { !(a ^ b) & (a ^ v) } & sign != 0;
        let z = v == 0 && (!chain || self.psw & Z != 0);
        self.flag(C, full & !mask != 0);
        self.flag(Z, z);
        self.flag(S, v & sign != 0);
        self.flag(OV, ov);
        self.flag(HC, h);
        v
    }
    fn alu(&mut self, op: u16, n: usize, b: u8) -> bool {
        let a = self.r[n];
        let (x, y) = (a as u32, b as u32);
        let v = match op {
            0 => b,
            2 => a & b,
            3 => a | b,
            4 => a ^ b,
            1 => {
                self.r[n] = self.arith(x, y, false, false, false) as u8;
                return true;
            }
            6 => {
                self.r[n] = self.arith(x, y, false, true, false) as u8;
                return true;
            }
            8 => {
                self.r[n] = self.arith(x, y, true, false, false) as u8;
                return true;
            }
            9 => {
                self.r[n] = self.arith(x, y, true, true, false) as u8;
                return true;
            }
            7 => {
                self.arith(x, y, true, false, false);
                return true;
            }
            5 => {
                self.arith(x, y, true, true, false);
                return true;
            }
            10..=14 => {
                self.shift(op - 10, n, b & 7);
                return true;
            }
            _ => return false,
        };
        self.r[n] = v;
        self.zs8(v);
        true
    }
    fn shift(&mut self, op: u16, n: usize, w: u8) {
        if w == 0 {
            return;
        }
        let a = self.r[n];
        let carry_left = (a >> (8 - w)) & 1 != 0;
        let carry_right = (a >> (w - 1)) & 1 != 0;
        let (v, c) = match op {
            0 => (a << w, carry_left),
            1 => (a << w | self.r[(n + 15) & 15] >> (8 - w), carry_left),
            2 => (a >> w, carry_right),
            3 => (a >> w | self.r[(n + 1) & 15] << (8 - w), carry_right),
            _ => (((a as i8) >> w) as u8, carry_right),
        };
        self.r[n] = v;
        self.flag(C, c);
    }
    fn decimal(&mut self, n: usize, sub: bool) {
        let a = self.r[n];
        let mut fix = 0;
        if self.psw & HC != 0 || a & 15 > 9 {
            fix |= 0x06
        }
        let carry = self.psw & C != 0 || a > 0x99;
        if carry {
            fix |= 0x60
        }
        self.flag(HC, if sub { (a & 15) < (fix & 15) } else { (a & 15) + (fix & 15) > 15 });
        let v = if sub { a.wrapping_sub(fix) } else { a.wrapping_add(fix) };
        self.flag(C, carry);
        self.r[n] = v;
        self.zs8(v);
    }
    fn cond(&self, c: u16) -> bool {
        let f = |b| self.psw & b != 0;
        let lts = f(OV) != f(S);
        match c {
            0 => !f(C),
            1 => f(C),
            2 => !f(C) && !f(Z),
            3 => f(C) || f(Z),
            4 => !lts,
            5 => lts,
            6 => !lts && !f(Z),
            7 => lts || f(Z),
            8 => !f(Z),
            9 => f(Z),
            10 => !f(OV),
            11 => f(OV),
            12 => !f(S),
            13 => f(S),
            _ => true,
        }
    }

    fn push(&mut self, bus: &mut Bus, v: u16) {
        self.sp = self.sp.wrapping_sub(2);
        bus.write16(0, self.sp, v);
    }
    fn pop(&mut self, bus: &mut Bus) -> u16 {
        let v = bus.read16(0, self.sp);
        self.sp = self.sp.wrapping_add(2);
        v
    }
    fn load(&mut self, bus: &mut Bus, n: usize, size: usize, seg: u8, addr: u16) {
        if size == 1 {
            self.r[n] = bus.read(seg, addr);
            return self.zs8(self.r[n]);
        }
        let (mut zero, base, addr) = (true, n & !(size - 1), addr & !1);
        for i in 0..size {
            let v = bus.read(seg, addr.wrapping_add(i as u16));
            self.r[base + i] = v;
            zero &= v == 0;
        }
        self.flag(Z, zero);
        self.flag(S, self.r[base + size - 1] & 0x80 != 0);
    }
    fn store(&mut self, bus: &mut Bus, n: usize, size: usize, seg: u8, addr: u16) {
        if size == 1 {
            return bus.write(seg, addr, self.r[n]);
        }
        let (base, addr) = (n & !(size - 1), addr & !1);
        for i in 0..size {
            bus.write(seg, addr.wrapping_add(i as u16), self.r[base + i])
        }
    }
    fn mem(&mut self, bus: &mut Bus, st: bool, n: usize, size: usize, seg: u8, addr: u16) {
        if st {
            self.store(bus, n, size, seg, addr)
        } else {
            self.load(bus, n, size, seg, addr)
        }
    }

    fn enter(&mut self, bus: &Bus, level: usize, vector: u32) {
        self.elr[level] = self.pc;
        self.ecsr[level] = self.csr;
        self.epsw[level] = self.psw;
        self.psw = self.psw & !(3 | if level == 1 { MIE } else { 0 }) | level as u8;
        self.csr = 0;
        self.pc = bus.code(vector) & !1;
    }
    /// Whether `interrupt` would take one now.
    pub fn interruptible(&self, bus: &Bus) -> bool {
        self.psw & MIE != 0 && self.psw & 3 <= 1 && bus.irq_ready()
    }
    pub fn interrupt(&mut self, bus: &mut Bus) {
        if self.psw & MIE == 0 || self.psw & 3 > 1 {
            return;
        }
        if let Some(n) = bus.take_irq() {
            self.enter(bus, 1, 8 + 2 * n)
        }
    }

    pub fn step(&mut self, bus: &mut Bus) {
        let at = self.at();
        let mut x = self.fetch(bus);
        let mut seg = 0;
        loop {
            if x >> 8 == 0xe3 {
                self.dsr = x as u8
            } else if x & 0xff0f == 0x900f {
                self.dsr = self.r[(x >> 4 & 15) as usize]
            } else if x != 0xfe9f {
                break;
            }
            seg = self.dsr;
            x = self.fetch(bus);
        }
        if !self.exec(bus, x, seg) && self.fault.is_none() {
            self.fault = Some((at, x))
        }
    }

    fn exec(&mut self, bus: &mut Bus, x: u16, seg: u8) -> bool {
        let n = (x >> 8 & 15) as usize;
        let m = (x >> 4 & 15) as usize;
        let l = x & 15;
        let imm = x as u8;
        match x >> 12 {
            op @ 0..=7 => return self.alu(op, n, imm),
            8 if l == 15 => match m {
                1 => self.decimal(n, false),
                3 => self.decimal(n, true),
                5 => self.r[n] = self.arith(0, self.r[n] as u32, true, false, false) as u8,
                _ if m & 1 == 0 && n == m + 1 => {
                    self.r[n] = if self.r[m] & 0x80 != 0 { 0xff } else { 0 };
                    let v = self.er(m);
                    self.zs16(v);
                }
                _ => return false,
            },
            8 => return self.alu(l, n, self.r[m]),
            9 => match l {
                10..=14 => self.shift(l - 10, n, m as u8 & 7),
                8 | 9 => {
                    let a = self.fetch(bus).wrapping_add(self.er(m));
                    self.mem(bus, l == 9, n, 1, seg, a);
                }
                0..=7 => {
                    let size = 1usize << (l >> 1);
                    let st = l & 1 != 0;
                    match m {
                        1 if size <= 2 => {
                            let a = self.fetch(bus);
                            self.mem(bus, st, n, size, seg, a)
                        }
                        3 => self.mem(bus, st, n, size, seg, self.ea),
                        5 => {
                            self.mem(bus, st, n, size, seg, self.ea);
                            self.ea = self.ea.wrapping_add(size as u16);
                            if size > 1 {
                                self.ea &= !1
                            }
                        }
                        _ if m & 1 == 0 && size <= 2 => self.mem(bus, st, n, size, seg, self.er(m)),
                        _ => return false,
                    }
                }
                _ => return false,
            },
            10 => match l {
                8 | 9 => {
                    let a = self.fetch(bus).wrapping_add(self.er(m));
                    self.mem(bus, l == 9, n, 2, seg, a);
                }
                0..=2 => {
                    let bit = 1u8 << (m & 7);
                    let addr = if m & 8 != 0 { Some(self.fetch(bus)) } else { None };
                    let v = addr.map_or(self.r[n], |a| bus.read(seg, a));
                    self.flag(Z, v & bit == 0);
                    let new = match l {
                        0 => v | bit,
                        2 => v & !bit,
                        _ => return true,
                    };
                    match addr {
                        Some(a) => bus.write(seg, a, new),
                        None => self.r[n] = new,
                    }
                }
                3 => self.r[n] = self.psw,
                4 => self.r[n] = self.epsw[(self.psw & 3) as usize],
                5 => self.set_er(n, self.elr[(self.psw & 3) as usize]),
                7 => self.r[n] = self.ecsr[(self.psw & 3) as usize],
                10 if m == 1 => self.set_er(n, self.sp),
                10 if n == 1 => self.sp = self.er(m) & !1,
                11 => self.psw = self.r[m],
                12 => self.epsw[(self.psw & 3) as usize] = self.r[m],
                13 => self.elr[(self.psw & 3) as usize] = self.er(m),
                15 => self.ecsr[(self.psw & 3) as usize] = self.r[m],
                _ => return false,
            },
            op @ (11 | 13) => {
                let d = ((x & 0x3f) << 10) as i16 >> 10;
                let base = self.er(if x & 0x40 != 0 { 14 } else { 12 });
                let size = if op == 11 { 2 } else { 1 };
                self.mem(bus, x & 0x80 != 0, n, size, seg, base.wrapping_add(d as u16));
            }
            12 => {
                if n == 15 {
                    return false;
                }
                if self.cond(n as u16) {
                    self.pc = self.pc.wrapping_add((imm as i8 as i16 * 2) as u16)
                }
            }
            14 if n & 1 == 0 => {
                let i = (((x & 0x7f) << 9) as i16 >> 9) as u16;
                if x & 0x80 != 0 {
                    let v = self.arith(self.er(n) as u32, i as u32, false, false, true) as u16;
                    self.set_er(n, v);
                } else {
                    self.set_er(n, i);
                    self.zs16(i);
                }
            }
            14 => match n {
                1 => self.sp = self.sp.wrapping_add(imm as i8 as u16),
                5 => self.enter(bus, 1, 0x80 + 2 * (x as u32 & 63)),
                9 => self.psw = imm,
                11 if imm == 0xf7 || imm == 0x7f => self.psw &= imm,
                13 if imm == 0x08 || imm == 0x80 => self.psw |= imm,
                _ => return false,
            },
            _ => return self.exec_f(bus, x, n, m, l),
        }
        true
    }

    fn exec_f(&mut self, bus: &mut Bus, x: u16, n: usize, m: usize, l: u16) -> bool {
        match x {
            0xfe0f => {
                let e = (self.psw & 3) as usize;
                (self.pc, self.csr, self.psw) = (self.elr[e], self.ecsr[e], self.epsw[e]);
                return true;
            }
            0xfe1f => {
                (self.pc, self.csr) = (self.lr, self.lcsr);
                return true;
            }
            0xfe2f | 0xfe3f => {
                let v = bus.read(0, self.ea) as u32;
                let carry = self.psw & C;
                let v = self.arith(v, 1, x == 0xfe3f, false, false) as u8;
                self.psw = self.psw & !C | carry;
                bus.write(0, self.ea, v);
                return true;
            }
            0xfe8f => return true,
            0xfecf => {
                self.psw ^= C;
                return true;
            }
            0xffff => {
                self.enter(bus, 2, 4);
                return false;
            }
            _ => {}
        }
        match l {
            0 | 1 if m == 0 => {
                let t = self.fetch(bus);
                if l == 1 {
                    (self.lr, self.lcsr) = (self.pc, self.csr)
                }
                (self.pc, self.csr) = (t & !1, n as u8);
            }
            2 | 3 if n == 0 => {
                if l == 3 {
                    (self.lr, self.lcsr) = (self.pc, self.csr)
                }
                self.pc = self.er(m) & !1;
            }
            4 => {
                let v = self.r[n & 14] as u16 * self.r[m] as u16;
                self.set_er(n, v);
                self.flag(Z, v == 0);
            }
            5 => {
                let v = self.er(m);
                self.set_er(n, v);
                self.zs16(v)
            }
            6 => {
                let v = self.arith(self.er(n) as u32, self.er(m) as u32, false, false, true);
                self.set_er(n, v as u16)
            }
            7 => {
                self.arith(self.er(n) as u32, self.er(m) as u32, true, false, true);
            }
            9 => {
                let (a, d) = (self.er(n), self.r[m] as u16);
                self.flag(C, d == 0);
                let (q, rem) = if d == 0 { (0xffff, a as u8) } else { (a / d, (a % d) as u8) };
                self.set_er(n, q);
                self.r[m] = rem;
                self.flag(Z, q == 0);
            }
            10 if n == 0 => self.ea = self.er(m),
            11 if n == 0 => self.ea = self.fetch(bus).wrapping_add(self.er(m)),
            12 if n == 0 => self.ea = self.fetch(bus),
            14 => match m {
                0 => self.r[n] = self.pop(bus) as u8,
                4 => {
                    let v = self.r[n] as u16;
                    self.push(bus, v)
                }
                1..=3 => {
                    for i in 0..(1 << (m - 1)) {
                        let v = self.pop(bus);
                        self.set_er((n & !((1 << m) - 1)) + 2 * i, v)
                    }
                }
                5..=7 => {
                    for i in (0..(1 << (m - 5))).rev() {
                        let v = self.er((n & !((1 << (m - 4)) - 1)) + 2 * i);
                        self.push(bus, v)
                    }
                }
                12 => {
                    let e = (self.psw & 3) as usize;
                    if n & 2 != 0 {
                        self.push(bus, self.ecsr[e] as u16);
                        self.push(bus, self.elr[e])
                    }
                    if n & 4 != 0 {
                        self.push(bus, self.epsw[e] as u16)
                    }
                    if n & 8 != 0 {
                        self.push(bus, self.lcsr as u16);
                        self.push(bus, self.lr)
                    }
                    if n & 1 != 0 {
                        self.push(bus, self.ea)
                    }
                }
                8 => {
                    if n & 1 != 0 {
                        self.ea = self.pop(bus)
                    }
                    if n & 8 != 0 {
                        self.lr = self.pop(bus);
                        self.lcsr = self.pop(bus) as u8 & 15
                    }
                    if n & 4 != 0 {
                        self.psw = self.pop(bus) as u8
                    }
                    if n & 2 != 0 {
                        self.pc = self.pop(bus) & !1;
                        self.csr = self.pop(bus) as u8 & 15
                    }
                }
                _ => return false,
            },
            _ => return false,
        }
        true
    }
}
