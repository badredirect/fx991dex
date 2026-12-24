//! An fx-991DE X in the terminal, and a fuzzer for its ROM.
mod app;
mod bus;
mod cpu;
mod fuzz;
mod gfx;
mod jit;
mod keys;
mod labels;
mod layout;
mod machine;
mod stats;
mod term;
mod theme;
use machine::Machine;

const USAGE: &str = "usage: u16term ROM
       u16term ROM --headless \"KEYS\" [--hold \"KEYS\"]
       u16term ROM --fuzz SECONDS [--seed N] [--start \"KEYS\"]
       u16term ROM --bench CASES
ROM is a 256 KiB image of the fx-991DE X, from the calculator or from Casio's PC emulator.
--headless presses the keys, then prints the screen; --hold holds keys during startup.
--fuzz presses random keys and reports hangs, crashes and broken displays; --start adds a sequence to vary.
--bench times a fixed set of fuzzing cases on one thread and prints a digest of each result;
with U16_INTERPRET set it uses the interpreter only, which must give the same digests.
Pasting KEYS into the window presses them too; NAME*5 repeats a key and Esc stops.";
const ROM_SIZE: usize = 0x40000;

fn main() {
    if let Err(e) = run() {
        eprintln!("u16term: {e}");
        std::process::exit(1)
    }
}

fn run() -> Result<(), String> {
    let (mut rom, mut keys, mut hold) = (None, None, String::new());
    let (mut fuzz, mut seed, mut start, mut bench) = (None, None, None, None);
    let number = |s: String| s.parse::<u64>().map_err(|_| format!("{s} is not a number\n{USAGE}"));
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        let mut value = || args.next().ok_or(format!("{a} needs a value\n{USAGE}"));
        match a.as_str() {
            "--headless" => keys = Some(value()?),
            "--hold" => hold = value()?,
            "--fuzz" => fuzz = Some(number(value()?)?),
            "--bench" => bench = Some(number(value()?)?),
            "--seed" => seed = Some(number(value()?)?),
            "--start" => start = Some(value()?),
            "-h" | "--help" => {
                println!("{USAGE}");
                return Ok(());
            }
            _ if a.starts_with('-') => return Err(format!("unknown option {a}\n{USAGE}")),
            _ if rom.is_some() => return Err(format!("more than one ROM given\n{USAGE}")),
            _ => rom = Some(a),
        }
    }
    let path = rom.ok_or(format!("no ROM given\n{USAGE}"))?;
    let data = std::fs::read(&path).map_err(|e| format!("{path}: {e}"))?;
    if data.len() != ROM_SIZE {
        return Err(format!("{path}: expected a ROM image of {ROM_SIZE} bytes, got {}", data.len()));
    }
    let mut m = Machine::new(data);
    if let Some(n) = bench {
        fuzz::bench(m, n);
        return Ok(());
    }
    if let Some(secs) = fuzz {
        let seed = seed.unwrap_or_else(|| std::time::UNIX_EPOCH.elapsed().map_or(1, |d| d.as_secs()));
        return fuzz::fuzz(m, secs, seed, start.as_deref());
    }
    if let Some(k) = keys {
        return headless(&mut m, &k, &hold);
    }

    let t = term::Term::new().map_err(|e| format!("not a terminal: {e}"))?;
    let caps = term::detect();
    if !caps.graphics {
        drop(t);
        return Err(
            "this terminal does not support the Kitty graphics protocol (Ghostty and kitty do)".into()
        );
    }
    t.enter();
    app::App::new(m, caps.light).run();
    Ok(())
}

/// Presses `keys` one by one, each once the ROM is ready for it, and prints the screen.
fn headless(m: &mut Machine, keys: &str, hold: &str) -> Result<(), String> {
    let (keys, hold) = (keys::parse(keys)?, keys::parse(hold)?);
    for &i in &hold {
        m.key(&keys::KEYS[i], true)
    }
    if !hold.is_empty() {
        m.reset()
    }
    m.run_ms(700);
    for &i in &hold {
        m.key(&keys::KEYS[i], false)
    }
    m.run_ms(1000);
    let mut player = keys::Player::default();
    player.add(keys);
    player.finish(m);
    // Long calculations and some screens take several seconds.
    for _ in 0..350 {
        m.run_ms(100);
        if m.bus.wants_key() {
            break;
        }
    }
    if !m.bus.wants_key() {
        eprintln!("still busy")
    }
    let s = m.screen();
    for line in machine::half_blocks(&s) {
        println!("{line}")
    }
    println!("icons: {:?}", (0..machine::WIDTH).filter(|&x| s[x]).collect::<Vec<_>>());
    m.cpu.fault.map_or(Ok(()), |(at, op)| Err(format!("bad opcode {op:04x} at {at:05x}")))
}

/// The ROM images in `roms/`, for tests. They are Casio's, so they are not part of this repository.
#[cfg(test)]
fn roms() -> Vec<(String, Vec<u8>)> {
    let files = std::fs::read_dir("roms").into_iter().flatten().filter_map(|f| Some(f.ok()?.path()));
    let v: Vec<_> = files
        .filter(|p| p.extension().is_some_and(|e| e == "bin"))
        .map(|p| (p.display().to_string(), std::fs::read(p).unwrap()))
        .collect();
    if v.is_empty() {
        eprintln!("no ROM images in roms/, skipped")
    }
    v
}
