//! Pixels: rectangles, text in the IBM VGA 8x16 font, and small icons.

use std::collections::HashMap;

pub const CHAR_W: i32 = 8;
pub const CHAR_H: i32 = 16;

pub const BLACK: u32 = 0x000000;
pub const WHITE: u32 = 0xffffff;
pub const DIM: u32 = 0xaaaaaa;
pub const FAINT: u32 = 0x555555;
pub const LINE: u32 = 0x333333;
pub const STRIP: u32 = 0x161616;
pub const BLUE: u32 = 0x5555ff;
pub const DARK_BLUE: u32 = 0x0000aa;
pub const GREEN: u32 = 0x55ff55;
pub const YELLOW: u32 = 0xffff55;
pub const RED: u32 = 0xff5555;

/// Where the font package puts the font, and a way to say another place.
const FONT: &str = "/usr/share/fonts/ibm-vga/BmPlus_IBM_VGA_8x16.otb";

struct Glyph {
    x: i32,
    top: i32,
    width: u32,
    rows: Vec<u32>,
}

pub struct Font {
    glyphs: HashMap<char, Glyph>,
}

fn be16(d: &[u8], at: usize) -> u32 {
    d.get(at..at + 2)
        .map_or(0, |b| u16::from_be_bytes([b[0], b[1]]) as u32)
}

fn be32(d: &[u8], at: usize) -> u32 {
    d.get(at..at + 4)
        .map_or(0, |b| u32::from_be_bytes([b[0], b[1], b[2], b[3]]))
}

fn byte(d: &[u8], at: usize) -> u8 {
    d.get(at).copied().unwrap_or(0)
}

/// Characters and their glyph numbers, from a cmap table (formats 4, 12).
fn char_map(d: &[u8], cmap: usize) -> Vec<(char, u32)> {
    let tables: Vec<usize> = (0..be16(d, cmap + 2) as usize)
        .map(|i| cmap + be32(d, cmap + 8 + 8 * i) as usize)
        .collect();
    let mut out = Vec::new();
    if let Some(&t) = tables.iter().find(|&&t| be16(d, t) == 12) {
        for g in 0..be32(d, t + 12) as usize {
            let at = t + 16 + 12 * g;
            let (first, last, glyph) = (be32(d, at), be32(d, at + 4), be32(d, at + 8));
            for c in first..=last.min(first + 0xffff) {
                if let Some(c) = char::from_u32(c) {
                    out.push((c, glyph + (c as u32 - first)));
                }
            }
        }
    } else if let Some(&t) = tables.iter().find(|&&t| be16(d, t) == 4) {
        let n = be16(d, t + 6) as usize / 2;
        for s in 0..n {
            let end = be16(d, t + 14 + 2 * s);
            let start = be16(d, t + 16 + 2 * n + 2 * s);
            let delta = be16(d, t + 16 + 4 * n + 2 * s);
            let range_at = t + 16 + 6 * n + 2 * s;
            let range = be16(d, range_at);
            for c in start..=end.min(0xfffe) {
                let glyph = if range == 0 {
                    (c + delta) & 0xffff
                } else {
                    let g = be16(d, range_at + range as usize + 2 * (c - start) as usize);
                    if g == 0 {
                        0
                    } else {
                        (g + delta) & 0xffff
                    }
                };
                if let (true, Some(c)) = (glyph != 0, char::from_u32(c)) {
                    out.push((c, glyph));
                }
            }
        }
    }
    out
}

/// Read an OpenType bitmap font (.otb): the glyphs of its first size.
fn read_otb(d: &[u8]) -> Option<HashMap<char, Glyph>> {
    let table = |tag: &[u8]| {
        (0..be16(d, 4) as usize)
            .map(|i| 12 + 16 * i)
            .find(|&at| d.get(at..at + 4) == Some(tag))
            .map(|at| be32(d, at + 8) as usize)
    };
    let (eblc, ebdt, cmap) = (table(b"EBLC")?, table(b"EBDT")?, table(b"cmap")?);
    let size = eblc + 8;
    let array = eblc + be32(d, size) as usize;
    let ascent = byte(d, size + 16) as i8 as i32;

    // Glyph number -> (metrics, position of its bits).
    let mut places: HashMap<u32, (i32, i32, u32, u32, usize)> = HashMap::new();
    for i in 0..be32(d, size + 8) as usize {
        let (first, last) = (be16(d, array + 8 * i), be16(d, array + 8 * i + 2));
        let sub = array + be32(d, array + 8 * i + 4) as usize;
        let (index, image) = (be16(d, sub), be16(d, sub + 2));
        let data = ebdt + be32(d, sub + 4) as usize;
        for g in first..=last {
            let n = (g - first) as usize;
            let at = match index {
                1 => data + be32(d, sub + 8 + 4 * n) as usize,
                2 => data + n * be32(d, sub + 8) as usize,
                3 => data + be16(d, sub + 8 + 2 * n) as usize,
                _ => return None,
            };
            let (h, w, x, y, bits) = match image {
                1 | 2 => (byte(d, at), byte(d, at + 1), byte(d, at + 2), byte(d, at + 3), at + 5),
                5 => (
                    byte(d, sub + 12),
                    byte(d, sub + 13),
                    byte(d, sub + 14),
                    byte(d, sub + 15),
                    at,
                ),
                _ => return None,
            };
            let top = ascent - (y as i8 as i32);
            let x = x as i8 as i32;
            // Image format 1 pads every row to a whole byte.
            places.insert(g, (x, top, (w as u32).min(32), h as u32 | image << 8, bits));
        }
    }

    let mut out = HashMap::new();
    for (c, g) in char_map(d, cmap) {
        let Some(&(x, top, width, hi, at)) = places.get(&g) else {
            continue;
        };
        let (height, image) = (hi & 0xff, hi >> 8);
        let stride = if image == 1 { (width + 7) / 8 * 8 } else { width };
        let rows = (0..height)
            .map(|r| {
                (0..width).fold(0u32, |row, col| {
                    let bit = (r * stride + col) as usize;
                    let on = byte(d, at + bit / 8) & (0x80 >> (bit % 8)) != 0;
                    row | (on as u32) << col
                })
            })
            .collect();
        out.insert(c, Glyph { x, top, width, rows });
    }
    Some(out)
}

impl Font {
    pub fn load() -> Result<Font, String> {
        let path = std::env::var("KOSMOS_EXPLORER_FONT").unwrap_or_else(|_| FONT.into());
        let data = std::fs::read(&path).map_err(|e| format!("{path}: {e}"))?;
        match read_otb(&data) {
            Some(glyphs) if glyphs.contains_key(&'A') => Ok(Font { glyphs }),
            _ => Err(format!("{path}: not a bitmap font that I can read")),
        }
    }
}

/// Icons of 12x12 squares, in the blocky style of the logo.
pub type Icon = [&'static str; 12];

pub const FOLDER: Icon = [
    "............",
    "............",
    "#####.......",
    "######......",
    "############",
    "############",
    "############",
    "############",
    "############",
    "############",
    "............",
    "............",
];
pub const PROGRAM: Icon = [
    "............",
    "..##........",
    "..####......",
    "..######....",
    "..########..",
    "..##########",
    "..##########",
    "..########..",
    "..######....",
    "..####......",
    "..##........",
    "............",
];
pub const SHEET: Icon = [
    ".#######....",
    ".#.....##...",
    ".#.....#.#..",
    ".#.....####.",
    ".#........#.",
    ".#.######.#.",
    ".#........#.",
    ".#.######.#.",
    ".#........#.",
    ".#.####...#.",
    ".#........#.",
    ".##########.",
];
pub const OTHER: Icon = [
    ".#######....",
    ".#.....##...",
    ".#.....#.#..",
    ".#.....####.",
    ".#........#.",
    ".#........#.",
    ".#........#.",
    ".#........#.",
    ".#........#.",
    ".#........#.",
    ".#........#.",
    ".##########.",
];
pub const PICTURE: Icon = [
    "............",
    "############",
    "#..........#",
    "#.##.......#",
    "#.##.......#",
    "#......#...#",
    "#.....###..#",
    "#..#.#####.#",
    "#.###.######",
    "############",
    "############",
    "............",
];
pub const PACKAGE: Icon = [
    "............",
    "############",
    "#....##....#",
    "############",
    ".#...##...#.",
    ".#...##...#.",
    ".#...##...#.",
    ".#...##...#.",
    ".#...##...#.",
    ".#........#.",
    ".##########.",
    "............",
];
pub const BACK: Icon = [
    "............",
    "............",
    "....##......",
    "...##.......",
    "..##........",
    ".###########",
    ".###########",
    "..##........",
    "...##.......",
    "....##......",
    "............",
    "............",
];
pub const HOME: Icon = [
    "............",
    ".....##.....",
    "....####....",
    "...######...",
    "..########..",
    ".##########.",
    "############",
    "..########..",
    "..###..###..",
    "..###..###..",
    "..###..###..",
    "............",
];
pub const TRASH: Icon = [
    "....####....",
    "....#..#....",
    "############",
    "############",
    "............",
    ".#.#.##.#.#.",
    ".#.#.##.#.#.",
    ".#.#.##.#.#.",
    ".#.#.##.#.#.",
    ".#.#.##.#.#.",
    ".##########.",
    "............",
];
pub const STICK: Icon = [
    "....####....",
    "....#..#....",
    "....####....",
    "..########..",
    "..########..",
    "..########..",
    "..########..",
    "..########..",
    "..########..",
    "..########..",
    "..########..",
    "............",
];
pub const EJECT: Icon = [
    "............",
    ".....##.....",
    "....####....",
    "...######...",
    "..########..",
    ".##########.",
    "############",
    "............",
    "............",
    "############",
    "############",
    "............",
];

pub struct Canvas<'a> {
    pub pixels: &'a mut [u32],
    pub width: i32,
    pub height: i32,
    pub font: &'a Font,
}

impl Canvas<'_> {
    pub fn rect(&mut self, x: i32, y: i32, w: i32, h: i32, color: u32) {
        let (x0, x1) = (x.clamp(0, self.width), (x + w).clamp(0, self.width));
        for row in y.clamp(0, self.height)..(y + h).clamp(0, self.height) {
            let start = row as usize * self.width as usize;
            self.pixels[start + x0 as usize..start + x1 as usize].fill(color);
        }
    }

    pub fn frame(&mut self, x: i32, y: i32, w: i32, h: i32, color: u32) {
        self.rect(x, y, w, 1, color);
        self.rect(x, y + h - 1, w, 1, color);
        self.rect(x, y, 1, h, color);
        self.rect(x + w - 1, y, 1, h, color);
    }

    fn glyph(&mut self, x: i32, y: i32, c: char, color: u32) {
        let font = self.font;
        let Some(g) = font.glyphs.get(&c) else {
            self.frame(x + 1, y + 3, CHAR_W - 2, 10, color);
            return;
        };
        for (r, bits) in g.rows.iter().enumerate() {
            for col in 0..g.width {
                if bits & (1 << col) != 0 {
                    self.rect(x + g.x + col as i32, y + g.top + r as i32, 1, 1, color);
                }
            }
        }
    }

    /// Text in at most `max` characters; what does not fit ends in "…".
    /// Returns the width used.
    pub fn text(&mut self, x: i32, y: i32, s: &str, color: u32, max: usize) -> i32 {
        let len = s.chars().count();
        let mut n = 0;
        for c in s.chars() {
            if n >= max {
                break;
            }
            let c = if n + 1 == max && len > max { '…' } else { c };
            // Control characters in a file name must still be seen.
            let c = if c.is_control() { '·' } else { c };
            self.glyph(x + n as i32 * CHAR_W, y, c, color);
            n += 1;
        }
        n as i32 * CHAR_W
    }

    pub fn icon(&mut self, x: i32, y: i32, icon: &Icon, color: u32) {
        for (r, line) in icon.iter().enumerate() {
            for (c, p) in line.bytes().enumerate() {
                if p == b'#' {
                    self.rect(x + c as i32, y + r as i32, 1, 1, color);
                }
            }
        }
    }
}
