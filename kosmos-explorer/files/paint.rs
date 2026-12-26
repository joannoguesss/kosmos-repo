//! Draw the whole window.

use crate::app::{name_of, App, Focus, View};
use crate::draw::*;
use crate::files::{self, Kind};
use crate::layout::{self, Column, Hit, Side, BAR, HEADER, PATH_X, ROW, SIDE, TOP};
use crate::trash;

fn icon(kind: Kind) -> (&'static Icon, u32) {
    match kind {
        Kind::Folder => (&FOLDER, BLUE),
        Kind::Program => (&PROGRAM, GREEN),
        Kind::Text => (&SHEET, WHITE),
        Kind::Picture | Kind::Video | Kind::Audio => (&PICTURE, DIM),
        Kind::Archive => (&PACKAGE, DIM),
        Kind::Broken => (&OTHER, RED),
        Kind::Pdf | Kind::Other => (&OTHER, DIM),
    }
}

fn path_strip(c: &mut Canvas, app: &App, target: Option<&Hit>) {
    c.rect(0, 0, c.width, TOP, STRIP);
    // Dim at "/", where there is nothing above.
    let above = app.dir().is_none_or(|d| d.parent().is_some());
    c.icon(10, 8, &BACK, if above { WHITE } else { FAINT });
    c.rect(PATH_X - 7, 5, 1, TOP - 10, LINE);
    let (text, parts) = layout::path_parts(app);
    c.text(PATH_X, 6, &text, WHITE, text.chars().count());
    if let Some(Hit::Path(p)) = target {
        if let Some(part) = parts.iter().find(|x| x.2 == *p) {
            let x = PATH_X + part.0 as i32 * CHAR_W;
            c.rect(x, 23, (part.1 - part.0) as i32 * CHAR_W, 2, YELLOW);
        }
    }
}

fn sidebar(c: &mut Canvas, app: &App, target: Option<&Hit>) {
    c.rect(SIDE, TOP, 1, c.height - TOP, LINE);
    c.text(10, layout::usb_title_y() + 2, "USB", DIM, 3);
    if app.drives.is_empty() {
        c.text(28, layout::usb_title_y() + ROW + 2, "none", FAINT, 7);
    }
    for (i, (side, y)) in layout::sidebar(app.drives.len()).into_iter().enumerate() {
        let here = match side {
            Side::Home => app.dir() == Some(&files::home()),
            Side::Trash => app.view == View::Trash,
            Side::Drive(n) => {
                let m = app.drives[n].mount.as_deref();
                m.is_some() && app.dir().zip(m).is_some_and(|(d, m)| d.starts_with(m))
            }
        };
        if here {
            c.rect(4, y, SIDE - 8, ROW, DARK_BLUE);
        }
        let dropped = match (target, side) {
            (Some(Hit::Side(s)), side) => *s == side,
            (Some(Hit::Eject(n)), Side::Drive(m)) => *n == m,
            _ => false,
        };
        if dropped {
            c.frame(4, y, SIDE - 8, ROW, YELLOW);
        }
        if app.sidebar_focus == Some(i) {
            c.frame(4, y, SIDE - 8, ROW, WHITE);
        }
        let (picture, color, label) = match side {
            Side::Home => (&HOME, BLUE, "Home".to_string()),
            Side::Trash if app.trash_count > 0 => {
                (&TRASH, WHITE, format!("Blackhole {}", app.trash_count))
            }
            Side::Trash => (&TRASH, DIM, "Blackhole".to_string()),
            Side::Drive(n) => {
                let d = &app.drives[n];
                let color = if d.mount.is_some() { WHITE } else { DIM };
                (&STICK, color, d.label.clone())
            }
        };
        // Blue on the blue highlight is unreadable.
        let color = if here { WHITE } else { color };
        c.icon(10, y + 4, picture, color);
        let mut room = ((SIDE - 36) / CHAR_W) as usize;
        if let Side::Drive(n) = side {
            if app.drives[n].mount.is_some() {
                c.icon(SIDE - 22, y + 4, &EJECT, DIM);
                room -= 3;
            }
        }
        c.text(28, y + 2, &label, color, room);
    }
}

fn list(c: &mut Canvas, app: &App, target: Option<&Hit>) {
    let trash = app.view == View::Trash;
    let columns = layout::columns(c.width, trash);
    for &(column, x, w) in &columns {
        let mut title = column.title(trash).to_string();
        if app.sort.0 == column {
            title.push_str(if app.sort.1 { " ▼" } else { " ▲" });
        }
        c.text(x, TOP + 4, &title, DIM, w + 1);
    }
    c.rect(SIDE + 1, TOP + HEADER - 1, c.width - SIDE - 1, 1, LINE);

    let now = trash::now();
    let shown = app.rows.iter().enumerate().skip(app.scroll);
    for (n, (i, row)) in shown.take(app.visible()).enumerate() {
        let y = layout::row_y(n);
        let e = &row.entry;
        let selected = app.selected[i];
        if selected {
            c.rect(SIDE + 4, y, c.width - SIDE - BAR - 4, ROW, DARK_BLUE);
        }
        if matches!(target, Some(Hit::Row(t)) if *t == i) {
            c.frame(SIDE + 4, y, c.width - SIDE - BAR - 4, ROW, YELLOW);
        } else if i == app.cursor && app.sidebar_focus.is_none() {
            c.frame(SIDE + 4, y, c.width - SIDE - BAR - 4, ROW, FAINT);
        }
        let (picture, color) = icon(e.kind);
        c.icon(SIDE + 10, y + 4, picture, color);
        let dim = if selected { WHITE } else { DIM };
        for &(column, x, w) in &columns {
            let (text, color) = match column {
                Column::Name => {
                    let color = match e.kind {
                        Kind::Folder => BLUE,
                        Kind::Program => GREEN,
                        Kind::Broken => RED,
                        _ => WHITE,
                    };
                    // Blue on blue cannot be read.
                    let color = if selected && color == BLUE {
                        WHITE
                    } else {
                        color
                    };
                    let mut name = e.name.to_string_lossy().into_owned();
                    if e.link {
                        name.push_str(" →");
                    }
                    (name, color)
                }
                Column::Size if e.kind == Kind::Folder => ("-".into(), dim),
                Column::Size => (files::size(e.size), dim),
                Column::Kind => (e.kind.name().into(), dim),
                Column::Date => {
                    let t = row.trashed.as_ref().map_or(e.mtime, |t| t.deleted);
                    (files::date(t, now), dim)
                }
                Column::Perms => (files::permissions(e.mode), dim),
                Column::Owner => (
                    app.users
                        .get(&e.uid)
                        .cloned()
                        .unwrap_or_else(|| e.uid.to_string()),
                    dim,
                ),
                Column::Left => {
                    let left = row
                        .trashed
                        .as_ref()
                        .map_or(0, |t| t.deleted + trash::LIFETIME - now);
                    let color = if left < 5 * 60 { YELLOW } else { dim };
                    (format!("{} min", (left.max(0) + 59) / 60), color)
                }
                Column::Origin => {
                    let from = row.trashed.as_ref().and_then(|t| t.original.parent());
                    (
                        from.map_or_else(String::new, |p| p.to_string_lossy().into_owned()),
                        dim,
                    )
                }
            };
            c.text(x, y + 2, &text, color, w);
        }
    }

    if app.rows.is_empty() {
        let (text, color) = match &app.error {
            Some(e) => (e.as_str(), RED),
            None if trash => ("Nothing here. Deleted files wait in Blackhole for 30 minutes.", FAINT),
            None => ("Empty folder.", FAINT),
        };
        c.text(SIDE + 28, layout::row_y(0) + 8, text, color, 80);
    }

    if app.rows.len() > app.visible() {
        let top = layout::row_y(0);
        let track = c.height - top;
        let all = app.rows.len() as i32;
        let h = (track * app.visible() as i32 / all).max(16);
        let y = top + (track - h) * app.scroll as i32 / app.max_scroll().max(1) as i32;
        c.rect(c.width - BAR + 2, y, BAR - 4, h, FAINT);
    }
}

fn menu(c: &mut Canvas, app: &App) {
    let Some(m) = &app.menu else { return };
    let (w, h) = layout::menu_size(&m.items);
    c.rect(m.x, m.y, w, h, STRIP);
    c.frame(m.x, m.y, w, h, BLUE);
    for (i, (label, _)) in m.items.iter().enumerate() {
        let y = m.y + 4 + i as i32 * ROW;
        if m.hover == Some(i) {
            c.rect(m.x + 2, y, w - 4, ROW, DARK_BLUE);
        }
        c.text(m.x + 16, y + 2, label, WHITE, label.chars().count());
    }
}

fn dialog(c: &mut Canvas, app: &App) {
    let Some(d) = &app.dialog else { return };
    let b = layout::dialog(d, c.width, c.height);
    let (x, y, w, h) = b.all;
    c.rect(x, y, w, h, STRIP);
    c.frame(x, y, w, h, BLUE);
    c.frame(x + 1, y + 1, w - 2, h - 2, BLUE);
    let room = ((w - 32) / CHAR_W) as usize;
    c.text(x + 16, y + 16, &d.title, YELLOW, room);
    for (line_y, line) in &b.lines {
        c.text(x + 16, *line_y, line, WHITE, room);
    }
    if let (Some(r), Some(input)) = (b.input, &d.input) {
        let focused = d.focus == Focus::Input;
        c.rect(r.0, r.1, r.2, r.3, BLACK);
        c.frame(r.0, r.1, r.2, r.3, if focused { WHITE } else { LINE });
        // Show the part around the cursor.
        let fit = ((r.2 - 16) / CHAR_W).max(1) as usize;
        let from = input.pos.saturating_sub(fit);
        let text: String = input.text.iter().skip(from).take(fit).collect();
        c.text(r.0 + 8, r.1 + 4, &text, WHITE, fit);
        if focused {
            let at = r.0 + 8 + (input.pos - from) as i32 * CHAR_W;
            c.rect(at, r.1 + 4, 2, CHAR_H, YELLOW);
        }
    }
    if let (Some(r), Some((label, on))) = (b.check, &d.check) {
        let color = if d.focus == Focus::Check { YELLOW } else { DIM };
        c.text(r.0, r.1 + 2, if *on { "[x]" } else { "[ ]" }, color, 3);
        c.text(r.0 + 32, r.1 + 2, label, color, room.saturating_sub(4));
    }
    for (i, (r, label)) in b.buttons.iter().zip(&d.buttons).enumerate() {
        let focused = d.focus == Focus::Button(i);
        c.rect(r.0, r.1, r.2, r.3, if focused { DARK_BLUE } else { BLACK });
        c.frame(r.0, r.1, r.2, r.3, if focused { WHITE } else { FAINT });
        c.text(r.0 + 8, r.1 + 4, label, WHITE, label.chars().count());
    }
}

pub fn window(c: &mut Canvas, app: &App) {
    c.rect(0, 0, c.width, c.height, BLACK);
    let drop = app
        .drag
        .as_ref()
        .filter(|d| d.active)
        .and_then(|_| app.drop_target());
    let target = drop.as_ref().map(|d| &d.0);
    path_strip(c, app, target);
    sidebar(c, app, target);
    list(c, app, target);

    if let Some(text) = &app.busy {
        c.rect(0, c.height - 24, c.width, 24, STRIP);
        c.rect(0, c.height - 24, c.width, 1, BLUE);
        c.text(10, c.height - 20, text, YELLOW, ((c.width - 20) / CHAR_W) as usize);
    }

    if app.drag.as_ref().is_some_and(|d| d.active) {
        // A small label that follows the pointer.
        let paths = app.selected_paths();
        let what = match paths.as_slice() {
            [one] => name_of(one),
            many => format!("{} items", many.len()),
        };
        let verb = match &drop {
            Some((_, None)) => "Delete",
            Some((_, Some(dir))) if app.drag_copies(dir) => "Copy",
            _ => "Move",
        };
        let text = format!("{verb} {what}");
        let n = text.chars().count().min(32);
        let (x, y) = (app.pointer.0 + 14, app.pointer.1 + 10);
        c.rect(x, y, n as i32 * CHAR_W + 12, ROW, STRIP);
        c.frame(x, y, n as i32 * CHAR_W + 12, ROW, YELLOW);
        c.text(x + 6, y + 2, &text, WHITE, n);
    }

    menu(c, app);
    dialog(c, app);
}
