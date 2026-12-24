//! Catppuccin surfaces: Mocha on dark terminals, Latte on light ones.
pub type Rgb = [u8; 3];
const fn c(v: u32) -> Rgb {
    [(v >> 16) as u8, (v >> 8) as u8, v as u8]
}

pub struct Theme {
    pub panel: Rgb,
    pub raised: Rgb,
    pub raised2: Rgb,
    pub raised3: Rgb,
    pub text: Rgb,
    pub text2: Rgb,
    pub accent: Rgb,
    pub on_accent: Rgb,
    /// Colours printed on the real keypad: Shift, Alpha, and the Base-N and Complex functions.
    pub shift: Rgb,
    pub alpha: Rgb,
    pub mode: Rgb,
}
pub const MOCHA: Theme = Theme {
    panel: c(0x1e1e2e),
    raised: c(0x313244),
    raised2: c(0x45475a),
    raised3: c(0x585b70),
    text: c(0xcdd6f4),
    text2: c(0xa6adc8),
    accent: c(0xb4befe),
    on_accent: c(0x11111b),
    shift: c(0xf9e2af),
    alpha: c(0xf38ba8),
    mode: c(0x89b4fa),
};
/// One step darker than the names suggest, because light terminals often use Latte's panel colour as background.
pub const LATTE: Theme = Theme {
    panel: c(0xccd0da),
    raised: c(0xbcc0cc),
    raised2: c(0xacb0be),
    raised3: c(0x9ca0b0),
    text: c(0x4c4f69),
    text2: c(0x5c5f77),
    accent: c(0x7287fd),
    on_accent: c(0x11111b),
    // Darker than Latte's own yellow, red and blue, which are hard to read on these surfaces.
    shift: c(0x5f4400),
    alpha: c(0x8c0a26),
    mode: c(0x123f9e),
};
