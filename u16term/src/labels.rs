//! What is printed on and above the keys of the fx-991DE X.
use crate::keys::Key;

/// On the key itself.
pub fn label(name: &'static str) -> &'static str {
    match name {
        "SHIFT" => "Shift",
        "ALPHA" => "Alpha",
        "MENU" => "Menu",
        "ON" => "On",
        "OPTN" => "Optn",
        "CALC" => "Calc",
        "DEL" => "Del",
        "." => ",",
        "UP" => "▲",
        "DOWN" => "▼",
        "LEFT" => "◀",
        "RIGHT" => "▶",
        "INT" => "∫",
        "sqrt" => "√",
        "x^2" => "x²",
        "x^n" => "xⁿ",
        "log_n" => "logₙ",
        "deg" => "°′″",
        "1/x" => "x⁻¹",
        "S<>D" => "S⇔D",
        "x10^" => "×10ⁿ",
        "*" => "×",
        "/" => "÷",
        "-" => "−",
        "(-)" => "(−)",
        _ => name,
    }
}
/// What a key does after Shift or Alpha, as printed above it.
pub fn second(name: &str, shift: bool) -> Option<&'static str> {
    Some(if shift {
        match name {
            "MENU" => "Setup",
            "OPTN" => "QR",
            "CALC" => "Solve",
            "INT" => "d/dx",
            "x" => "Σ",
            "a/b" => "ab/c",
            "sqrt" => "³√",
            "x^2" => "x³",
            "x^n" => "ⁿ√",
            "log_n" => "10ⁿ",
            "ln" => "eⁿ",
            "(-)" => "log",
            "deg" => "Fact",
            "1/x" => "x!",
            "sin" => "sin⁻¹",
            "cos" => "cos⁻¹",
            "tan" => "tan⁻¹",
            "STO" => "Recall",
            "ENG" => "←",
            "(" => "Abs",
            ")" => ";",
            "S<>D" => "ab/c⇔",
            "M+" => "M−",
            "7" => "Const",
            "8" => "Conv",
            "9" => "Reset",
            "DEL" => "Ins",
            "AC" => "Off",
            "*" => "nPr",
            "/" => "nCr",
            "+" => "Pol",
            "-" => "Rec",
            "0" => "Rnd",
            "." => "Ran#",
            "x10^" => "π",
            "Ans" => "%",
            "=" => "≈",
            _ => return None,
        }
    } else {
        match name {
            "CALC" => "=",
            "INT" => ":",
            "(-)" => "A",
            "deg" => "B",
            "1/x" => "C",
            "sin" => "D",
            "cos" => "E",
            "tan" => "F",
            ")" => "x",
            "S<>D" => "y",
            "M+" => "M",
            "DEL" => "Undo",
            "." => "RanInt",
            "x10^" => "e",
            "x" => "Π",
            "a/b" => "÷R",
            "sqrt" => "0.(3)",
            "*" => "GCD",
            "/" => "LCM",
            "+" => "Int",
            "-" => "Intg",
            "0" => "RndFix",
            _ => return None,
        }
    })
}
/// Used where the two labels above a key would not fit side by side.
pub fn short(name: &'static str) -> &'static str {
    match name {
        "RndFix" => "Fix",
        "RanInt" => "Int",
        "0.(3)" => ".(3)",
        _ => name,
    }
}
/// Printed in blue: functions that only exist in the Base-N and Complex modes.
pub fn mode_label(name: &str) -> &'static str {
    match name {
        "x^2" => "DEC",
        "x^n" => "HEX",
        "log_n" => "BIN",
        "ln" => "OCT",
        "ENG" => "i",
        _ => "",
    }
}
/// Shown only where the host key is not obvious from the label.
pub fn hint(k: &Key) -> &'static str {
    match k.host {
        "up" | "down" | "left" | "right" | "backspace" | "enter" | "*" | "/" | "-" => "",
        h if h.eq_ignore_ascii_case(k.name) => "",
        h => h,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::keys::KEYS;
    #[test]
    fn labels_fit() {
        for (k, shift) in KEYS.iter().flat_map(|k| [(k, true), (k, false)]) {
            if let Some(n) = second(k.name, shift) {
                assert!(n.chars().count() <= 6, "{n}")
            }
        }
    }
}
