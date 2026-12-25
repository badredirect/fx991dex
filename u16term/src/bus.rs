//! Memory map and peripherals: timer, key matrix, interrupt flags, stop mode, display RAM.
//!
//! There are two fx-991DE X ROMs, and they read keys differently. The calculator's own scans the
//! key matrix. The one inside Casio's PC emulator asks its host program through a mailbox in data
//! segment 4. Both are always available here, so either ROM runs unchanged.
const RAM: u16 = 0xd000;
const SFR: u16 = 0xf000;
const VRAM: u16 = 0xf800;
/// Key matrix: inputs (active low), inputs that may raise the interrupt, and selected lines.
const KEY_IN: u16 = 0xf040;
const KEY_ENABLE: u16 = 0xf042;
const KEY_OUT: u16 = 0xf046;
/// Mailbox: command, then input and line of the key.
const HOST_CMD: u16 = 0x8e00;
const HOST_KEY: u16 = 0x8e01;
const AC: (u8, u8) = (4, 16);
const IRQ_KEY: u16 = 1 << 1;
const IRQ_TIMER: u16 = 1 << 5;

#[derive(Clone)]
pub struct Bus {
    rom: std::sync::Arc<[u8]>,
    ram: Vec<u8>, // 0xd000..=0xffff, including SFRs and display RAM
    /// Pressed keys: `keys[line]` holds one bit per input.
    pub keys: [u8; 8],
    key_low: bool,
    /// Data segment 4: mailbox shared with the host program.
    host: Vec<u8>,
    queue: std::collections::VecDeque<(u8, u8)>,
    abort: bool,
    /// The host has answered, so the ROM's next wait can end at once.
    answered: bool,
    stop_arm: u8,
    pub stopped: bool,
    /// Last write to ROM or unmapped memory, for the fuzzer to pick up.
    pub wild: Option<(u8, u16)>,
    /// Last address read as data, also for the fuzzer.
    pub load: Option<(u8, u16)>,
    prescale: u32,
    pub timer_events: u64,
    pub wakeups: u64,
}

impl Bus {
    pub fn new(mut rom: Vec<u8>) -> Self {
        rom.resize(0x40000, 0xff);
        Bus {
            rom: rom.into(),
            ram: vec![0; 0x3000],
            keys: [0; 8],
            key_low: false,
            host: vec![0; 0x10000],
            queue: Default::default(),
            abort: false,
            answered: false,
            stop_arm: 0,
            stopped: false,
            wild: None,
            load: None,
            prescale: 0,
            timer_events: 0,
            wakeups: 0,
        }
    }
    /// Reset clears peripherals but keeps RAM, like the ON key.
    pub fn reset(&mut self) {
        self.ram[(SFR - RAM) as usize..(VRAM - RAM) as usize].fill(0);
        self.stopped = false;
        self.stop_arm = 0;
        self.key_low = false;
        self.queue.clear();
        self.abort = false;
        self.answered = false;
        self.host.fill(0);
    }
    /// RAM from 0xd000 on, including SFRs and display RAM.
    pub fn ram(&self) -> &[u8] {
        &self.ram
    }
    pub fn ram_mut(&mut self) -> &mut [u8] {
        &mut self.ram
    }
    pub fn rom(&self) -> &std::sync::Arc<[u8]> {
        &self.rom
    }
    /// How many more ticks will only count, without raising anything.
    pub fn quiet_ticks(&self) -> u64 {
        if self.reg(0xf025) & 1 == 0 {
            return 1 << 20;
        }
        let per = self.reg(0xf024).max(1) as u64;
        let first = per.saturating_sub(self.prescale as u64).max(1);
        let counts = (self.reg16(0xf020) as u64).saturating_sub(self.reg16(0xf022) as u64).max(1);
        first + (counts - 1) * per - 1
    }
    /// Whether the ROM sleeps until the next key press.
    pub fn wants_key(&self) -> bool {
        let mailbox =
            self.host[HOST_CMD as usize] == 1 && self.host[HOST_KEY as usize] == 0 && self.queue.is_empty();
        // The matrix interrupt is only enabled once the previous key is up and has been dealt with.
        let matrix = self.reg(KEY_ENABLE) != 0;
        self.stopped && (mailbox || matrix)
    }
    pub fn code(&self, a: u32) -> u16 {
        let a = a as usize & !1;
        if a < self.rom.len() {
            u16::from_le_bytes([self.rom[a], self.rom[a + 1]])
        } else {
            0xffff
        }
    }
    fn reg(&self, a: u16) -> u8 {
        self.ram[(a - RAM) as usize]
    }
    fn reg16(&self, a: u16) -> u16 {
        u16::from_le_bytes([self.reg(a), self.reg(a + 1)])
    }
    fn set16(&mut self, a: u16, v: u16) {
        let i = (a - RAM) as usize;
        self.ram[i..i + 2].copy_from_slice(&v.to_le_bytes());
    }
    /// The keys have no diodes, so pressed keys join their lines and inputs: with three corners
    /// of a rectangle held, the fourth key is seen too. Checked on a real unit, where holding
    /// SHIFT, ALPHA and 8 opens the self-test like SHIFT and 7.
    fn inputs(&self) -> u8 {
        let mut lines = self.reg(KEY_OUT);
        let mut low = 0;
        loop {
            let (mut l, mut i) = (lines, low);
            for (n, &k) in self.keys.iter().enumerate() {
                if l >> n & 1 != 0 || k & i != 0 {
                    l |= 1 << n;
                    i |= k
                }
            }
            if (l, i) == (lines, low) {
                return !low;
            }
            (lines, low) = (l, i)
        }
    }
    pub fn read(&mut self, seg: u8, a: u16) -> u8 {
        self.load = Some((seg, a));
        match (seg, a) {
            (0, KEY_IN) => self.inputs(),
            (0, RAM..) => self.reg(a),
            (0..=3, _) => self.rom[(seg as usize) << 16 | a as usize],
            (5, _) => self.rom[a as usize], // mirror of bank 0
            (4, _) => self.host[a as usize],
            _ => 0,
        }
    }
    pub fn read16(&mut self, seg: u8, a: u16) -> u16 {
        u16::from_le_bytes([self.read(seg, a & !1), self.read(seg, a | 1)])
    }
    pub fn write16(&mut self, seg: u8, a: u16, v: u16) {
        self.write(seg, a & !1, v as u8);
        self.write(seg, a | 1, (v >> 8) as u8);
    }
    pub fn write(&mut self, seg: u8, a: u16, v: u8) {
        if seg != 0 {
            if seg == 4 {
                self.write_host(a, v)
            } else {
                self.wild = Some((seg, a))
            }
            return;
        }
        if a < RAM {
            self.wild = Some((seg, a));
            return;
        }
        match a {
            0xf008 => {
                self.stop_arm = match (self.stop_arm, v & 0xf0) {
                    (_, 0x50) => 1,
                    (1, 0xa0) => 2,
                    _ => 0,
                }
            }
            0xf009 if v & 2 != 0 && self.stop_arm == 2 => {
                self.stopped = true;
                self.stop_arm = 0;
                if std::mem::take(&mut self.answered) {
                    self.raise(IRQ_TIMER)
                }
                return;
            }
            0xf022 | 0xf023 => return self.set16(0xf022, 0), // any write clears the counter
            KEY_IN => return,
            KEY_OUT if v != 0 => self.queue.clear(), // the ROM is scanning the matrix itself
            _ => {}
        }
        self.ram[(a - RAM) as usize] = v;
        if matches!(a, KEY_ENABLE | KEY_OUT) {
            self.poll_keys()
        }
    }
    /// Raises the key interrupt when an enabled input goes from idle to pressed.
    pub fn poll_keys(&mut self) {
        let low = !self.inputs() & self.reg(KEY_ENABLE) != 0;
        if low && !self.key_low {
            self.raise(IRQ_KEY)
        }
        self.key_low = low;
    }
    /// Mailbox command byte: 1 waits for a key, 0 acknowledges it, 2 asks whether AC was pressed.
    fn write_host(&mut self, a: u16, v: u8) {
        self.host[a as usize] = v;
        if a != HOST_CMD {
            return;
        }
        match v {
            1 => {
                // Asking for the next key means the previous one has been read.
                self.host[HOST_KEY as usize..][..2].fill(0);
                self.abort = false;
                self.deliver();
            }
            2 => {
                if !std::mem::take(&mut self.abort) {
                    self.host[a as usize] = 0
                }
                self.answered = true;
            }
            _ => {}
        }
    }
    fn deliver(&mut self) {
        if self.host[HOST_CMD as usize] != 1 || self.host[HOST_KEY as usize] != 0 {
            return;
        }
        if let Some((input, line)) = self.queue.pop_front() {
            (self.host[HOST_KEY as usize], self.host[HOST_KEY as usize + 1]) = (input, line);
            if self.stopped {
                self.raise(IRQ_TIMER)
            } // end the idle wait early
        }
    }
    /// Queues one key press for the mailbox.
    pub fn press(&mut self, input: u8, line: u8) {
        if (input, line) == AC {
            self.queue.clear();
            self.abort = true
        }
        if self.queue.len() < 16 {
            self.queue.push_back((input, line))
        }
        self.deliver();
    }
    fn raise(&mut self, bit: u16) {
        self.set16(0xf014, self.reg16(0xf014) | bit);
        if self.reg16(0xf010) & bit != 0 && self.stopped {
            self.stopped = false;
            self.wakeups += 1
        }
    }
    pub fn irq_ready(&self) -> bool {
        self.reg16(0xf014) & self.reg16(0xf010) != 0
    }
    pub fn take_irq(&mut self) -> Option<u32> {
        let ready = self.reg16(0xf014) & self.reg16(0xf010);
        if ready == 0 {
            return None;
        }
        let n = ready.trailing_zeros();
        self.set16(0xf014, self.reg16(0xf014) & !(1 << n));
        Some(n)
    }
    /// Advances the timer by one base tick.
    pub fn tick(&mut self) {
        if self.reg(0xf025) & 1 == 0 {
            return;
        }
        self.prescale += 1;
        if self.prescale < self.reg(0xf024).max(1) as u32 {
            return;
        }
        self.prescale = 0;
        let count = self.reg16(0xf022).wrapping_add(1);
        if count >= self.reg16(0xf020) {
            self.set16(0xf022, 0);
            self.timer_events += 1;
            self.raise(IRQ_TIMER);
        } else {
            self.set16(0xf022, count);
        }
    }
    /// Timer counter and limit.
    pub fn timer(&self) -> (u16, u16) {
        (self.reg16(0xf022), self.reg16(0xf020))
    }
    /// Selected matrix lines and the inputs read back (active low).
    pub fn key_port(&self) -> (u8, u8) {
        (self.reg(KEY_OUT), self.inputs())
    }
    /// Display mode: 5 shows everything, 6 only the status icons (used while calculating).
    pub fn lcd_mode(&self) -> u8 {
        self.reg(0xf031) & 7
    }
    pub fn vram(&self) -> &[u8] {
        &self.ram[(VRAM - RAM) as usize..]
    }
}
