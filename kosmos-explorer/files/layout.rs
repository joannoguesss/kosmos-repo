//! Where everything is. Painting and clicking both ask here.

use crate::app::{App, Cmd, Dialog, Focus, Menu, View};
use crate::draw::CHAR_W;
use std::path::PathBuf;

/// The strip with the path.
pub const TOP: i32 = 28;
/// Where the path starts; the arrow that goes up is left of it.
pub const PATH_X: i32 = 38;
/// The column on the left.
pub const SIDE: i32 = 168;
/// The names of the columns.
pub const HEADER: i32 = 24;
pub const ROW: i32 = 20;
pub const BAR: i32 = 10;

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Column {
    Name,
    Size,
    Kind,
    Date,
    Perms,
    Owner,
    /// In the trash: the minutes left.
    Left,
    /// In the trash: the folder it was in.
    Origin,
}

impl Column {
    pub fn title(self, trash: bool) -> &'static str {
        match self {
            Column::Name => "Name",
            Column::Size => "Size",
            Column::Kind => "Kind",
            Column::Date if trash => "Deleted",
            Column::Date => "Date",
            Column::Perms => "Permissions",
            Column::Owner => "Owner",
            Column::Left => "Deletes in",
            Column::Origin => "Was in",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Side {
    Home,
    Trash,
    Drive(usize),
}

#[derive(Clone, PartialEq, Debug)]
pub enum Hit {
    /// The arrow: to the folder above.
    Up,
    Path(PathBuf),
    Side(Side),
    Eject(usize),
    Header(Column),
    Row(usize),
    ScrollBar,
    Empty,
    Nothing,
}

/// The sidebar entries and their positions.
pub fn sidebar(drives: usize) -> Vec<(Side, i32)> {
    let first = TOP + 8;
    let mut out = vec![(Side::Home, first), (Side::Trash, first + ROW)];
    out.extend((0..drives).map(|i| (Side::Drive(i), usb_title_y() + ROW * (i as i32 + 1))));
    out
}

pub fn usb_title_y() -> i32 {
    TOP + 8 + 2 * ROW + 8
}

/// The columns that fit: what, where, and how many characters.
pub fn columns(width: i32, trash: bool) -> Vec<(Column, i32, usize)> {
    let start = SIDE + 28;
    let room = ((width - start - BAR - 8) / CHAR_W).max(1) as usize;
    let mut fixed: Vec<(Column, usize)> = vec![
        (Column::Size, 8),
        (Column::Kind, 11),
        (Column::Date, 12),
    ];
    if trash {
        fixed.extend([(Column::Left, 12), (Column::Origin, 28)]);
    } else {
        fixed.extend([(Column::Perms, 12), (Column::Owner, 8)]);
    }
    // In a narrow window the last columns go first.
    let used = |f: &[(Column, usize)]| f.iter().map(|c| c.1 + 2).sum::<usize>();
    while !fixed.is_empty() && used(&fixed) + 20 > room {
        fixed.pop();
    }
    let name = room.saturating_sub(used(&fixed)).max(1);
    let mut out = vec![(Column::Name, start, name)];
    let mut x = start + (name as i32 + 2) * CHAR_W;
    for (c, w) in fixed {
        out.push((c, x, w));
        x += (w as i32 + 2) * CHAR_W;
    }
    out
}

pub fn row_y(n: usize) -> i32 {
    TOP + HEADER + n as i32 * ROW
}

pub fn rows_that_fit(height: i32) -> usize {
    ((height - TOP - HEADER) / ROW).max(1) as usize
}

/// The parts of the path shown at the top: from which character to which,
/// and the directory each one stands for.
pub fn path_parts(app: &App) -> (String, Vec<(usize, usize, PathBuf)>) {
    let Some(dir) = app.dir() else {
        return ("Blackhole: deleted files".into(), Vec::new());
    };
    let mut text = String::from("/");
    let mut parts = vec![(0, 1, PathBuf::from("/"))];
    let mut at = PathBuf::from("/");
    for name in dir.components().skip(1) {
        at.push(name);
        if !text.ends_with('/') {
            text.push('/');
        }
        let from = text.chars().count();
        text.push_str(&name.as_os_str().to_string_lossy());
        parts.push((from, text.chars().count(), at.clone()));
    }
    // Too long: cut at the start.
    let room = ((app.width - PATH_X - 10) / CHAR_W).max(8) as usize;
    let len = text.chars().count();
    if len > room {
        let cut = len - room + 1;
        text = format!("…{}", text.chars().skip(cut).collect::<String>());
        parts = parts
            .into_iter()
            .filter(|p| p.1 > cut)
            .map(|(a, b, p)| (a.max(cut) - cut + 1, b - cut + 1, p))
            .collect();
    }
    (text, parts)
}

pub fn hit(app: &App, x: i32, y: i32) -> Hit {
    if x < 0 || y < 0 || x >= app.width || y >= app.height {
        return Hit::Nothing;
    }
    if y < TOP {
        if x < PATH_X - 6 {
            return Hit::Up;
        }
        let at = ((x - PATH_X).max(-1) / CHAR_W) as usize;
        let (_, parts) = path_parts(app);
        return parts
            .into_iter()
            .find(|p| x >= PATH_X && at >= p.0 && at < p.1)
            .map_or(Hit::Nothing, |p| Hit::Path(p.2));
    }
    if x < SIDE {
        for (side, top) in sidebar(app.drives.len()) {
            if y >= top && y < top + ROW {
                if let Side::Drive(i) = side {
                    if x >= SIDE - 28 && app.drives[i].mount.is_some() {
                        return Hit::Eject(i);
                    }
                }
                return Hit::Side(side);
            }
        }
        return Hit::Nothing;
    }
    let trash = app.view == View::Trash;
    if y < TOP + HEADER {
        let columns = columns(app.width, trash);
        return columns
            .iter()
            .rev()
            .find(|c| x >= c.1 - 8)
            .map_or(Hit::Header(Column::Name), |c| Hit::Header(c.0));
    }
    if x >= app.width - BAR && app.rows.len() > app.visible() {
        return Hit::ScrollBar;
    }
    let row = app.scroll + ((y - row_y(0)) / ROW) as usize;
    if row < app.rows.len() && row < app.scroll + app.visible() {
        Hit::Row(row)
    } else {
        Hit::Empty
    }
}

pub fn menu_size(items: &[(&str, Cmd)]) -> (i32, i32) {
    let longest = items.iter().map(|i| i.0.chars().count()).max().unwrap_or(0);
    (longest as i32 * CHAR_W + 32, items.len() as i32 * ROW + 8)
}

pub fn menu_item(m: &Menu, x: i32, y: i32) -> Option<usize> {
    let (w, h) = menu_size(&m.items);
    let inside = x >= m.x && x < m.x + w && y >= m.y + 4 && y < m.y + h - 4;
    inside.then(|| ((y - m.y - 4) / ROW) as usize)
}

/// A rectangle: x, y, width, height.
pub type Rect = (i32, i32, i32, i32);

pub struct Boxes {
    pub all: Rect,
    /// Where each line of text goes.
    pub lines: Vec<(i32, String)>,
    pub input: Option<Rect>,
    pub check: Option<Rect>,
    pub buttons: Vec<Rect>,
}

fn wrap(s: &str, width: usize) -> Vec<String> {
    let chars: Vec<char> = s.chars().collect();
    if chars.is_empty() {
        return vec![String::new()];
    }
    chars
        .chunks(width.max(1))
        .map(|c| c.iter().collect())
        .collect()
}

pub fn dialog(d: &Dialog, width: i32, height: i32) -> Boxes {
    let button_w = |b: &String| (b.chars().count() as i32 + 2) * CHAR_W;
    let buttons_w: i32 = d.buttons.iter().map(|b| button_w(b) + 8).sum::<i32>() - 8;
    let longest = d
        .lines
        .iter()
        .chain(std::iter::once(&d.title))
        .map(|l| l.chars().count() as i32 * CHAR_W)
        .max()
        .unwrap_or(0);
    let w = (longest.max(buttons_w).max(44 * CHAR_W) + 32).min(width - 16);
    let chars = ((w - 32) / CHAR_W).max(8) as usize;
    let lines: Vec<String> = d.lines.iter().flat_map(|l| wrap(l, chars)).collect();
    let mut h = 16 + 16 + 12 + lines.len() as i32 * 18 + 8 + 24 + 16;
    h += if d.input.is_some() { 32 } else { 0 };
    h += if d.check.is_some() { 28 } else { 0 };
    let x = (width - w) / 2;
    let y = ((height - h) / 2).max(0);
    let mut at = y + 16 + 16 + 12;
    let lines = lines
        .into_iter()
        .map(|l| {
            at += 18;
            (at - 18, l)
        })
        .collect();
    at += 8;
    let input = d.input.as_ref().map(|_| {
        at += 32;
        (x + 16, at - 32, w - 32, 24)
    });
    let check = d.check.as_ref().map(|_| {
        at += 28;
        (x + 16, at - 28, w - 32, 20)
    });
    let mut left = x + w - 16 - buttons_w;
    let buttons = d
        .buttons
        .iter()
        .map(|b| {
            let r = (left, at, button_w(b), 24);
            left += button_w(b) + 8;
            r
        })
        .collect();
    Boxes {
        all: (x, y, w, h),
        lines,
        input,
        check,
        buttons,
    }
}

pub fn dialog_at(d: &Dialog, width: i32, height: i32, x: i32, y: i32) -> Option<Focus> {
    let b = dialog(d, width, height);
    let on = |r: Rect| x >= r.0 && x < r.0 + r.2 && y >= r.1 && y < r.1 + r.3;
    if b.input.is_some_and(on) {
        return Some(Focus::Input);
    }
    if b.check.is_some_and(on) {
        return Some(Focus::Check);
    }
    b.buttons.iter().position(|&r| on(r)).map(Focus::Button)
}
