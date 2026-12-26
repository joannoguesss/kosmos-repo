//! What the window shows and what keys and clicks do.

use crate::config::Config;
use crate::files::{self, Entry, Kind};
use crate::keys::{Mods, Press};
use crate::layout::{self, Column, Hit, Side};
use crate::ops::{self, Action, Item, Job};
use crate::trash::{self, Trashed};
use crate::usb;
use crate::wayland::Window;
use std::collections::{HashMap, HashSet};
use std::ffi::OsString;
use std::io::{Read, Write};
use std::os::unix::ffi::{OsStrExt, OsStringExt};
use std::os::unix::fs::MetadataExt;
use std::os::unix::net::UnixStream;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{Receiver, Sender};
use std::sync::Arc;
use std::time::{Duration, Instant};

const LEFT: u32 = 0x110;
const RIGHT: u32 = 0x111;

const KEY_RETURN: u32 = 0xff0d;
const KEY_KP_ENTER: u32 = 0xff8d;
const KEY_ESCAPE: u32 = 0xff1b;
const KEY_BACKSPACE: u32 = 0xff08;
const KEY_DELETE: u32 = 0xffff;
const KEY_HOME: u32 = 0xff50;
const KEY_LEFT: u32 = 0xff51;
const KEY_UP: u32 = 0xff52;
const KEY_RIGHT: u32 = 0xff53;
const KEY_DOWN: u32 = 0xff54;
const KEY_PAGE_UP: u32 = 0xff55;
const KEY_PAGE_DOWN: u32 = 0xff56;
const KEY_END: u32 = 0xff57;
const KEY_TAB: u32 = 0xff09;
const KEY_BACK_TAB: u32 = 0xfe20;
const KEY_F2: u32 = 0xffbf;
const KEY_F5: u32 = 0xffc2;
const KEY_F10: u32 = 0xffc7;
const KEY_MENU: u32 = 0xff67;

const CLIPBOARD_FILES: &str = "x-special/gnome-copied-files";
const URI_LIST: &str = "text/uri-list";
const PLAIN_TEXT: &str = "text/plain;charset=utf-8";

#[derive(Clone, PartialEq)]
pub enum View {
    Dir(PathBuf),
    Trash,
}

pub struct Row {
    pub entry: Entry,
    pub trashed: Option<Trashed>,
}

#[derive(Clone, Copy, PartialEq)]
pub enum Cmd {
    Open,
    OpenWith,
    Cut,
    Copy,
    Paste,
    Rename,
    Delete,
    New,
    ToggleHidden,
    Restore,
    EmptyTrash,
    Eject(usize),
}

pub struct Menu {
    pub x: i32,
    pub y: i32,
    pub items: Vec<(&'static str, Cmd)>,
    pub hover: Option<usize>,
}

pub struct Input {
    pub text: Vec<char>,
    pub pos: usize,
}

impl Input {
    fn new(s: &str) -> Input {
        let text: Vec<char> = s.chars().collect();
        let pos = text.len();
        Input { text, pos }
    }

    fn string(&self) -> String {
        self.text.iter().collect()
    }

    fn key(&mut self, p: &Press, mods: Mods) {
        match p.sym {
            KEY_BACKSPACE if self.pos > 0 => {
                self.pos -= 1;
                self.text.remove(self.pos);
            }
            KEY_DELETE if self.pos < self.text.len() => {
                self.text.remove(self.pos);
            }
            KEY_LEFT => self.pos = self.pos.saturating_sub(1),
            KEY_RIGHT => self.pos = (self.pos + 1).min(self.text.len()),
            KEY_HOME => self.pos = 0,
            KEY_END => self.pos = self.text.len(),
            _ if !mods.ctrl => {
                for c in p.text.chars().filter(|c| !c.is_control()) {
                    self.text.insert(self.pos, c);
                    self.pos += 1;
                }
            }
            _ => {}
        }
    }
}

#[derive(Clone, Copy, PartialEq)]
pub enum Focus {
    Input,
    Check,
    Button(usize),
}

pub enum Purpose {
    Info,
    Rename(PathBuf),
    /// Button 1 creates a folder or an empty file in `dir`. Which of the
    /// two follows from the name until the box is ticked by hand.
    New { dir: PathBuf, chosen: Option<bool> },
    /// Buttons: the programs, then "Other" and "Cancel".
    OpenWith { path: PathBuf, apps: Vec<String> },
    /// The items of the job that find their place taken.
    Conflict { job: Job, taken: Vec<usize> },
    /// Button 1 runs the job.
    Confirm(Job),
    /// Button 1 deletes these from the trash for good.
    Purge(Vec<(OsString, i64)>),
    /// Buttons: cancel, only look, edit with doas.
    System { path: PathBuf, app: Vec<String> },
    Quit,
}

pub struct Dialog {
    pub title: String,
    pub lines: Vec<String>,
    pub input: Option<Input>,
    pub check: Option<(String, bool)>,
    pub buttons: Vec<String>,
    pub focus: Focus,
    pub purpose: Purpose,
}

impl Dialog {
    fn new(title: &str, lines: Vec<String>, buttons: &[&str], purpose: Purpose) -> Dialog {
        Dialog {
            title: title.to_string(),
            lines,
            input: None,
            check: None,
            buttons: buttons.iter().map(|s| s.to_string()).collect(),
            // The first button is always the harmless one.
            focus: Focus::Button(0),
            purpose,
        }
    }

    fn toggle(&mut self) {
        if let Some(c) = &mut self.check {
            c.1 = !c.1;
            if let Purpose::New { chosen, .. } = &mut self.purpose {
                *chosen = Some(c.1);
            }
        }
    }

    /// Say what is going to be created, as the name is typed.
    fn preview(&mut self, hidden_shown: bool) {
        let Purpose::New { chosen, .. } = self.purpose else {
            return;
        };
        let name = self.input.as_ref().map(Input::string).unwrap_or_default();
        let file = chosen.unwrap_or_else(|| files::names_a_file(&name));
        if let Some(c) = &mut self.check {
            c.1 = file;
        }
        let what = if name.is_empty() {
            "With extension, a file; without, a folder.".into()
        } else if name.contains('/') || name == "." || name == ".." {
            "That name won't do.".into()
        } else {
            let hidden = name.starts_with('.');
            let what = match (file, hidden) {
                (false, false) => "a folder",
                (false, true) => "a hidden folder",
                (true, false) => "an empty file",
                (true, true) => "a hidden file",
            };
            let how = if hidden && !hidden_shown {
                " (Ctrl+H)"
            } else {
                ""
            };
            format!("Creates {what}{how}.")
        };
        self.lines = vec!["Name:".into(), what];
    }

    fn cycle(&mut self, back: bool) {
        let mut ring = Vec::new();
        if self.input.is_some() {
            ring.push(Focus::Input);
        }
        if self.check.is_some() {
            ring.push(Focus::Check);
        }
        ring.extend((0..self.buttons.len()).map(Focus::Button));
        let at = ring.iter().position(|f| *f == self.focus).unwrap_or(0);
        let step = if back { ring.len() - 1 } else { 1 };
        self.focus = ring[(at + step) % ring.len()];
    }
}

pub struct Drag {
    pub start: (i32, i32),
    pub active: bool,
    /// The row that was pressed.
    row: usize,
}

pub enum Done {
    Progress(usize, usize, String),
    Job(Job, ops::Report),
    Errors(Vec<String>),
    Mounted(String, std::io::Result<()>),
    Unmounted(std::io::Result<()>),
}

fn lossy(p: &Path) -> String {
    p.to_string_lossy().into_owned()
}

pub fn name_of(p: &Path) -> String {
    p.file_name()
        .map_or_else(|| lossy(p), |n| n.to_string_lossy().into_owned())
}

fn installed(program: &str) -> bool {
    std::env::var_os("PATH")
        .is_some_and(|path| std::env::split_paths(&path).any(|d| d.join(program).is_file()))
}

pub struct App {
    pub width: i32,
    pub height: i32,
    pub dirty: bool,
    pub quit: bool,
    pub view: View,
    pub rows: Vec<Row>,
    pub selected: Vec<bool>,
    pub cursor: usize,
    anchor: usize,
    pub scroll: usize,
    pub sort: (Column, bool),
    pub error: Option<String>,
    pub config: Config,
    pub drives: Vec<usb::Drive>,
    usb_signature: String,
    pub trash_count: usize,
    pub menu: Option<Menu>,
    pub dialog: Option<Dialog>,
    pub drag: Option<Drag>,
    pub sidebar_focus: Option<usize>,
    pub busy: Option<String>,
    pub users: HashMap<u32, String>,
    pub pointer: (i32, i32),
    pub mods: Mods,
    clipboard: Option<(bool, Vec<PathBuf>)>,
    last_click: Option<(usize, u32)>,
    wheel: f64,
    grab_bar: bool,
    tx: Sender<Done>,
    rx: Receiver<Done>,
    wake: UnixStream,
    cancel: Arc<AtomicBool>,
    stale: bool,
    loaded: Instant,
}

impl App {
    pub fn new(start: PathBuf, wake: UnixStream) -> App {
        let (tx, rx) = std::sync::mpsc::channel();
        let mut app = App {
            width: 900,
            height: 600,
            dirty: true,
            quit: false,
            view: View::Dir(start),
            rows: Vec::new(),
            selected: Vec::new(),
            cursor: 0,
            anchor: 0,
            scroll: 0,
            sort: (Column::Name, true),
            error: None,
            config: Config::load(),
            drives: usb::list(),
            usb_signature: usb::signature(),
            trash_count: trash::list().len(),
            menu: None,
            dialog: None,
            drag: None,
            sidebar_focus: None,
            busy: None,
            users: files::users(),
            pointer: (-1, -1),
            mods: Mods::default(),
            clipboard: None,
            last_click: None,
            wheel: 0.0,
            grab_bar: false,
            tx,
            rx,
            wake,
            cancel: Arc::new(AtomicBool::new(false)),
            stale: false,
            loaded: Instant::now(),
        };
        app.reload();
        app.select_only(0);
        app
    }

    pub fn dir(&self) -> Option<&Path> {
        match &self.view {
            View::Dir(d) => Some(d),
            View::Trash => None,
        }
    }

    // ----- the list -----

    pub fn reload(&mut self) {
        let chosen: HashSet<PathBuf> = self.selected_paths().into_iter().collect();
        let at = self.rows.get(self.cursor).map(|r| r.entry.path.clone());
        self.error = None;
        // A folder that has gone: show the nearest one left.
        if let View::Dir(d) = &self.view {
            if !d.is_dir() {
                let up = d.ancestors().find(|a| a.is_dir());
                self.view = View::Dir(up.unwrap_or(Path::new("/")).to_path_buf());
            }
        }
        self.rows = match &self.view {
            View::Dir(d) => match files::list(d, self.config.hidden) {
                Ok(list) => list
                    .into_iter()
                    .map(|entry| Row {
                        entry,
                        trashed: None,
                    })
                    .collect(),
                Err(e) => {
                    self.error = Some(if e.kind() == std::io::ErrorKind::PermissionDenied {
                        "You don't have permission to see this folder.".to_string()
                    } else {
                        e.to_string()
                    });
                    Vec::new()
                }
            },
            View::Trash => trash::list()
                .into_iter()
                .filter_map(|t| {
                    let name = t.original.file_name()?.to_os_string();
                    let entry = files::entry(&t.path(), &name)?;
                    Some(Row {
                        entry,
                        trashed: Some(t),
                    })
                })
                .collect(),
        };
        self.sort_rows();
        self.selected = self
            .rows
            .iter()
            .map(|r| chosen.contains(&r.entry.path))
            .collect();
        let last = self.rows.len().saturating_sub(1);
        self.cursor = at
            .and_then(|p| self.rows.iter().position(|r| r.entry.path == p))
            .unwrap_or(self.cursor.min(last));
        self.anchor = self.anchor.min(last);
        self.scroll = self.scroll.min(self.max_scroll());
        // The rows under a menu or a drag may not be the same.
        self.menu = None;
        self.drag = None;
        self.last_click = None;
        self.loaded = Instant::now();
        self.stale = false;
        self.dirty = true;
    }

    fn sort_rows(&mut self) {
        let (column, up) = self.sort;
        let users = &self.users;
        self.rows.sort_by(|a, b| {
            let (x, y) = (&a.entry, &b.entry);
            let folders = (x.kind != Kind::Folder).cmp(&(y.kind != Kind::Folder));
            let name = |e: &Entry| e.name.to_string_lossy().to_lowercase();
            let time = |r: &Row| r.trashed.as_ref().map_or(r.entry.mtime, |t| t.deleted);
            let origin = |r: &Row| r.trashed.as_ref().map(|t| t.original.clone());
            let by = match column {
                Column::Name => name(x).cmp(&name(y)),
                // Folders show no size, so they stay in name order.
                Column::Size if x.kind == Kind::Folder && y.kind == Kind::Folder => std::cmp::Ordering::Equal,
                Column::Size => x.size.cmp(&y.size),
                Column::Kind => x.kind.name().cmp(y.kind.name()),
                Column::Date | Column::Left => time(a).cmp(&time(b)),
                Column::Perms => (x.mode & 0o7777).cmp(&(y.mode & 0o7777)),
                Column::Owner => users.get(&x.uid).cmp(&users.get(&y.uid)),
                Column::Origin => origin(a).cmp(&origin(b)),
            }
            .then_with(|| name(x).cmp(&name(y)));
            folders.then(if up { by } else { by.reverse() })
        });
    }

    pub fn selected_paths(&self) -> Vec<PathBuf> {
        self.rows
            .iter()
            .zip(&self.selected)
            .filter(|(_, s)| **s)
            .map(|(r, _)| r.entry.path.clone())
            .collect()
    }

    pub fn visible(&self) -> usize {
        layout::rows_that_fit(self.height)
    }

    pub fn max_scroll(&self) -> usize {
        self.rows.len().saturating_sub(self.visible())
    }

    fn reveal(&mut self, row: usize) {
        if row < self.scroll {
            self.scroll = row;
        } else if row >= self.scroll + self.visible() {
            self.scroll = row + 1 - self.visible();
        }
        self.scroll = self.scroll.min(self.max_scroll());
    }

    fn select_only(&mut self, row: usize) {
        self.selected.iter_mut().for_each(|s| *s = false);
        if let Some(s) = self.selected.get_mut(row) {
            *s = true;
            self.cursor = row;
            self.anchor = row;
        }
    }

    fn select_range(&mut self, row: usize) {
        let (a, b) = (self.anchor.min(row), self.anchor.max(row));
        for (i, s) in self.selected.iter_mut().enumerate() {
            *s = i >= a && i <= b;
        }
        self.cursor = row;
    }

    fn select_paths(&mut self, paths: &[PathBuf]) {
        let found: Vec<bool> = self
            .rows
            .iter()
            .map(|r| paths.contains(&r.entry.path))
            .collect();
        if let Some(first) = found.iter().position(|&f| f) {
            self.selected = found;
            self.cursor = first;
            self.anchor = first;
            self.reveal(first);
        }
    }

    // ----- moving around -----

    pub fn go(&mut self, view: View) {
        let from = self.dir().map(Path::to_path_buf);
        self.view = view;
        self.rows.clear();
        self.selected.clear();
        self.scroll = 0;
        self.cursor = 0;
        self.sidebar_focus = None;
        self.reload();
        // Going up, stay on the folder we come from.
        let child = from.and_then(|f| {
            self.rows
                .iter()
                .position(|r| f.starts_with(&r.entry.path))
        });
        self.select_only(child.unwrap_or(0));
        self.reveal(self.cursor);
    }

    fn up(&mut self) {
        match &self.view {
            View::Trash => self.go(View::Dir(files::home())),
            View::Dir(d) => {
                if let Some(p) = d.parent() {
                    self.go(View::Dir(p.to_path_buf()));
                }
            }
        }
    }

    fn side(&mut self, side: Side) {
        match side {
            Side::Home => self.go(View::Dir(files::home())),
            Side::Trash => self.go(View::Trash),
            Side::Drive(i) => {
                let Some(d) = self.drives.get(i).cloned() else {
                    return;
                };
                match d.mount {
                    Some(m) => self.go(View::Dir(m)),
                    None => self.mount(d.name, format!("Mounting {}…", d.label)),
                }
            }
        }
    }

    // ----- dialogs and programs -----

    fn info(&mut self, title: &str, lines: Vec<String>) {
        self.dialog = Some(Dialog::new(title, lines, &["OK"], Purpose::Info));
        self.menu = None;
        self.dirty = true;
    }

    fn open(&mut self, row: usize) {
        let Some(r) = self.rows.get(row) else { return };
        if r.trashed.is_some() {
            self.restore();
            return;
        }
        let e = r.entry.clone();
        match e.kind {
            Kind::Folder => self.go(View::Dir(e.path)),
            Kind::Picture | Kind::Video | Kind::Audio | Kind::Pdf | Kind::Archive => self.info(
                &name_of(&e.path),
                vec!["This kind of file can't be opened yet.".into()],
            ),
            Kind::Broken => self.info(
                &name_of(&e.path),
                vec!["The link points to something that is not there.".into()],
            ),
            _ => {
                // Empty files are text too.
                let text = e.path.metadata().is_ok_and(|m| m.is_file() && m.len() == 0)
                    || files::looks_like_text(&e.path);
                let unreadable = std::fs::File::open(&e.path)
                    .err()
                    .is_some_and(|x| x.kind() == std::io::ErrorKind::PermissionDenied);
                if unreadable && e.path.is_file() {
                    self.edit(&e.path, None);
                } else if text {
                    let app = self.config.text_app.clone();
                    if app.is_empty() || !installed(app.split(' ').next().unwrap_or("")) {
                        self.ask_app(&e.path);
                    } else {
                        self.edit(&e.path, Some(&app));
                    }
                } else if e.kind == Kind::Program {
                    self.info(
                        &name_of(&e.path),
                        vec!["Explorer doesn't run programs.".into()],
                    );
                } else {
                    self.info(&name_of(&e.path), vec!["I don't know how to open this file.".into()]);
                }
            }
        }
    }

    fn ask_app(&mut self, path: &Path) {
        let apps: Vec<String> = ["nano", "vim"]
            .iter()
            .filter(|a| installed(a))
            .map(|a| a.to_string())
            .collect();
        let mut buttons: Vec<&str> = apps.iter().map(String::as_str).collect();
        buttons.extend(["Other", "Cancel"]);
        let mut d = Dialog::new(
            &format!("Open {} with", name_of(path)),
            vec!["Another terminal program:".into()],
            &buttons,
            Purpose::OpenWith {
                path: path.to_path_buf(),
                apps: apps.clone(),
            },
        );
        d.input = Some(Input::new(""));
        d.check = Some(("Always use it for text files".into(), false));
        self.dialog = Some(d);
    }

    /// Open a file in a terminal program. Without an application, ask.
    fn edit(&mut self, path: &Path, app: Option<&str>) {
        let Some(app) = app else {
            let app = self.config.text_app.clone();
            let app = if app.is_empty() { "nano".into() } else { app };
            self.ask_system(path, &app);
            return;
        };
        // A file of the system that we cannot write.
        let denied = std::fs::OpenOptions::new()
            .append(true)
            .open(path)
            .err()
            .is_some_and(|e| e.kind() == std::io::ErrorKind::PermissionDenied);
        if denied {
            self.ask_system(path, app);
        } else {
            let words: Vec<String> = app.split_whitespace().map(str::to_string).collect();
            self.launch(&words, path, false);
        }
    }

    fn ask_system(&mut self, path: &Path, app: &str) {
        self.dialog = Some(Dialog::new(
            "System file",
            vec![
                lossy(path),
                "Changing it needs doas. A mistake here can leave".into(),
                "Kosmos unable to start.".into(),
            ],
            &["Cancel", "Just look", "Edit with doas"],
            Purpose::System {
                path: path.to_path_buf(),
                app: app.split_whitespace().map(str::to_string).collect(),
            },
        ));
    }

    fn launch(&mut self, words: &[String], path: &Path, root: bool) {
        let mut c = Command::new("foot");
        c.arg("-e");
        if root {
            c.arg("doas");
        }
        c.args(words).arg(path);
        // A program left inside a USB stick would stop it from coming out.
        let parent = path.parent().filter(|p| !p.starts_with("/media"));
        c.current_dir(parent.map_or_else(files::home, Path::to_path_buf));
        c.process_group(0)
            .stdin(Stdio::null())
            .stdout(Stdio::null());
        match c.spawn() {
            Ok(mut child) => {
                std::thread::spawn(move || child.wait());
            }
            Err(e) => self.info("Could not open", vec![format!("foot: {e}")]),
        }
    }

    // ----- jobs -----

    fn idle(&mut self) -> bool {
        if self.busy.is_some() {
            self.info("One moment", vec!["Wait for the last task to finish.".into()]);
            return false;
        }
        true
    }

    fn thread(&mut self, text: String, work: impl FnOnce(&dyn Fn(Done), &AtomicBool) + Send + 'static) {
        let Ok(wake) = self.wake.try_clone() else {
            return;
        };
        self.busy = Some(text);
        self.dirty = true;
        self.cancel = Arc::new(AtomicBool::new(false));
        let (tx, cancel) = (self.tx.clone(), self.cancel.clone());
        std::thread::spawn(move || {
            let send = |d: Done| {
                let _ = tx.send(d);
                let _ = (&wake).write(b".");
            };
            work(&send, &cancel);
        });
    }

    fn start(&mut self, job: Job) {
        if job.items.is_empty() || !self.idle() {
            return;
        }
        let text = match job.action {
            Action::Copy => "Copying",
            Action::Move => "Moving",
            Action::Trash => "Moving to Trash",
            Action::Delete => "Deleting",
            Action::Restore => "Restoring",
            Action::NewFolder | Action::NewFile => "Creating",
            Action::Rename => "Renaming",
        };
        self.thread(format!("{text}…"), move |send, cancel| {
            let n = job.items.len();
            let report = ops::run(&job, cancel, |i, p| {
                send(Done::Progress(i + 1, n, format!("{text} {}", name_of(p))))
            });
            send(Done::Job(job, report));
        });
    }

    fn mount(&mut self, name: String, text: String) {
        if self.idle() {
            self.thread(text, move |send, _| {
                let r = usb::mount(&name);
                send(Done::Mounted(name, r));
            });
        }
    }

    fn eject(&mut self, i: usize) {
        let Some(d) = self.drives.get(i).cloned() else {
            return;
        };
        if d.mount.is_none() || !self.idle() {
            return;
        }
        // Do not keep the stick busy ourselves.
        if self.dir().is_some_and(|c| c.starts_with(d.mount.as_ref().unwrap())) {
            self.go(View::Dir(files::home()));
        }
        self.thread(format!("Ejecting {}…", d.label), move |send, _| {
            send(Done::Unmounted(usb::unmount(&d.name)));
        });
    }

    fn purge(&mut self, which: Vec<(OsString, i64)>) {
        if !self.idle() {
            return;
        }
        self.thread("Deleting…".into(), move |send, cancel| {
            let mut errors = Vec::new();
            for t in trash::list() {
                if cancel.load(Ordering::Relaxed) {
                    break;
                }
                if which.iter().any(|(n, d)| *n == t.name && *d == t.deleted) {
                    if let Err(e) = trash::purge(&t) {
                        errors.push(format!("{}: {e}", name_of(&t.original)));
                    }
                }
            }
            send(Done::Errors(errors));
        });
    }

    pub fn finished(&mut self) {
        while let Ok(done) = self.rx.try_recv() {
            self.dirty = true;
            match done {
                Done::Progress(i, n, text) => {
                    self.busy = Some(format!("{text}  ({i} of {n})   Esc: stop"));
                }
                Done::Job(job, report) => self.job_done(job, report),
                Done::Errors(errors) => {
                    self.busy = None;
                    self.refresh();
                    if !errors.is_empty() {
                        self.info("That did not work", errors);
                    }
                }
                Done::Mounted(name, r) => {
                    self.busy = None;
                    self.refresh_drives();
                    match r {
                        Ok(()) => {
                            let found = self.drives.iter().find(|d| d.name == name);
                            if let Some(m) = found.and_then(|d| d.mount.clone()) {
                                self.go(View::Dir(m));
                            }
                        }
                        Err(e) => self.info("Could not mount", vec![e.to_string()]),
                    }
                }
                Done::Unmounted(r) => {
                    self.busy = None;
                    self.refresh_drives();
                    self.refresh();
                    match r {
                        Ok(()) => self.info("USB ejected", vec!["You can unplug it now.".into()]),
                        Err(e) => self.info("Could not eject", vec![e.to_string()]),
                    }
                }
            }
        }
    }

    fn job_done(&mut self, job: Job, report: ops::Report) {
        self.busy = None;
        self.refresh();
        // What was cut and is no longer there cannot be pasted again.
        if let Some((true, paths)) = &self.clipboard {
            if paths.iter().all(|p| p.symlink_metadata().is_err()) {
                self.clipboard = None;
            }
        }
        if matches!(
            job.action,
            Action::Copy
                | Action::Move
                | Action::NewFolder
                | Action::NewFile
                | Action::Rename
                | Action::Restore
        ) {
            let new: Vec<PathBuf> = job.items.iter().map(|i| i.dst.clone()).collect();
            self.select_paths(&new);
        }
        if !report.denied.is_empty() {
            let verb = match job.action {
                Action::Copy => "copy",
                Action::Move => "move",
                Action::Trash => "move to the trash",
                Action::Delete => "delete FOREVER",
                Action::Restore => "restore",
                Action::NewFolder | Action::NewFile => "create",
                Action::Rename => "rename",
            };
            let mut lines = vec![format!("No permission. With doas you can {verb}:")];
            for i in report.denied.iter().take(6) {
                // For a restore, where it goes back matters, not its place in the trash.
                let p = if i.src.as_os_str().is_empty() || job.action == Action::Restore {
                    &i.dst
                } else {
                    &i.src
                };
                lines.push(lossy(p));
            }
            if report.denied.len() > 6 {
                lines.push(format!("… and {} more", report.denied.len() - 6));
            }
            if matches!(job.action, Action::Copy | Action::Move | Action::Rename) {
                if let Some(to) = report.denied[0].dst.parent() {
                    lines.push(format!("To: {}", lossy(to)));
                }
            }
            lines.extend(report.errors);
            self.dialog = Some(Dialog::new(
                "System files",
                lines,
                &["Cancel", "Do it with doas"],
                Purpose::Confirm(Job {
                    action: job.action,
                    items: report.denied,
                    doas: true,
                }),
            ));
        } else if !report.errors.is_empty() {
            self.info("That did not work", report.errors);
        }
    }

    // ----- commands -----

    pub fn run(&mut self, cmd: Cmd, win: &mut Window, serial: u32) {
        self.menu = None;
        self.dirty = true;
        match cmd {
            Cmd::Open => {
                if !self.rows.is_empty() {
                    self.open(self.cursor);
                }
            }
            Cmd::OpenWith => {
                if let Some(r) = self.rows.get(self.cursor) {
                    let p = r.entry.path.clone();
                    if p.is_file() {
                        self.ask_app(&p);
                    }
                }
            }
            Cmd::Copy | Cmd::Cut => {
                let paths = self.selected_paths();
                if !paths.is_empty() && self.dir().is_some() {
                    self.clipboard = Some((cmd == Cmd::Cut, paths));
                    let mimes = [CLIPBOARD_FILES, URI_LIST, PLAIN_TEXT];
                    if let Err(e) = win.offer_clipboard(&mimes, serial) {
                        eprintln!("kosmos-explorer: clipboard: {e}");
                    }
                }
            }
            Cmd::Paste => self.paste(win),
            Cmd::Rename => self.ask_rename(),
            Cmd::Delete => self.delete(),
            Cmd::New => {
                if let Some(d) = self.dir().map(Path::to_path_buf) {
                    let mut ask = Dialog::new(
                        "Create",
                        Vec::new(),
                        &["Cancel", "Create"],
                        Purpose::New {
                            dir: d,
                            chosen: None,
                        },
                    );
                    ask.input = Some(Input::new(""));
                    ask.check = Some(("Create a file".into(), false));
                    ask.preview(self.config.hidden);
                    ask.focus = Focus::Input;
                    self.dialog = Some(ask);
                }
            }
            Cmd::ToggleHidden => {
                self.config.hidden = !self.config.hidden;
                self.config.save();
                self.reload();
                self.reveal(self.cursor);
            }
            Cmd::Restore => self.restore(),
            Cmd::EmptyTrash => {
                let all: Vec<(OsString, i64)> = trash::list()
                    .into_iter()
                    .map(|t| (t.name, t.deleted))
                    .collect();
                if !all.is_empty() {
                    self.dialog = Some(Dialog::new(
                        "Empty the trash",
                        vec![format!(
                            "Deletes {} item(s) forever. This can't be undone.",
                            all.len()
                        )],
                        &["Cancel", "Empty"],
                        Purpose::Purge(all),
                    ));
                }
            }
            Cmd::Eject(i) => self.eject(i),
        }
    }

    fn ask_rename(&mut self) {
        if self.dir().is_none() {
            return;
        }
        let Some(r) = self.rows.get(self.cursor) else {
            return;
        };
        let path = r.entry.path.clone();
        let Some(name) = r.entry.name.to_str() else {
            self.info(
                "Rename",
                vec!["The name is not UTF-8: change it from the terminal.".into()],
            );
            return;
        };
        let mut d = Dialog::new(
            "Rename",
            vec![name.to_string()],
            &["Cancel", "Rename"],
            Purpose::Rename(path),
        );
        let mut input = Input::new(name);
        // Start before the extension.
        if let Some(dot) = input.text.iter().rposition(|&c| c == '.') {
            if dot > 0 && r.entry.kind != Kind::Folder {
                input.pos = dot;
            }
        }
        d.input = Some(input);
        d.focus = Focus::Input;
        self.dialog = Some(d);
    }

    fn delete(&mut self) {
        let paths = self.selected_paths();
        if paths.is_empty() {
            return;
        }
        if self.view == View::Trash {
            let which: Vec<(OsString, i64)> = self
                .rows
                .iter()
                .zip(&self.selected)
                .filter(|(_, s)| **s)
                .filter_map(|(r, _)| r.trashed.as_ref())
                .map(|t| (t.name.clone(), t.deleted))
                .collect();
            self.dialog = Some(Dialog::new(
                "Delete forever",
                vec![format!(
                    "Deletes {} item(s) forever. This can't be undone.",
                    which.len()
                )],
                &["Cancel", "Delete"],
                Purpose::Purge(which),
            ));
            return;
        }
        let can = paths.iter().any(|p| trash::can_hold(p));
        let items: Vec<Item> = paths
            .into_iter()
            .map(|src| Item {
                src,
                dst: PathBuf::new(),
                replace: false,
            })
            .collect();
        // A folder can hold a lot of work, and 30 minutes go by fast: ask.
        // Single files can be taken back without a question.
        let folders = items
            .iter()
            .any(|i| i.src.symlink_metadata().is_ok_and(|m| m.is_dir()));
        if can && !folders {
            self.start(Job {
                action: Action::Trash,
                items,
                doas: false,
            });
        } else if can {
            let mut lines: Vec<String> = items.iter().take(6).map(|i| name_of(&i.src)).collect();
            if items.len() > 6 {
                lines.push(format!("… and {} more", items.len() - 6));
            }
            lines.push("The trash deletes it for good after 30 minutes.".into());
            self.dialog = Some(Dialog::new(
                "Move to Trash?",
                lines,
                &["Cancel", "Move to Trash"],
                Purpose::Confirm(Job {
                    action: Action::Trash,
                    items,
                    doas: false,
                }),
            ));
        } else {
            let mut lines = vec!["This disk has no trash. This can't be undone:".into()];
            lines.extend(items.iter().take(6).map(|i| name_of(&i.src)));
            if items.len() > 6 {
                lines.push(format!("… and {} more", items.len() - 6));
            }
            self.dialog = Some(Dialog::new(
                "Delete forever",
                lines,
                &["Cancel", "Delete"],
                Purpose::Confirm(Job {
                    action: Action::Delete,
                    items,
                    doas: false,
                }),
            ));
        }
    }

    fn restore(&mut self) {
        let mut taken = HashSet::new();
        let items: Vec<Item> = self
            .rows
            .iter()
            .zip(&self.selected)
            .filter(|(_, s)| **s)
            .filter_map(|(r, _)| r.trashed.as_ref())
            .map(|t| {
                let mut dst = t.original.clone();
                // Never on top of what is there now.
                if dst.symlink_metadata().is_ok() || taken.contains(&dst) {
                    if let (Some(d), Some(n)) = (dst.parent(), dst.file_name()) {
                        dst = files::free_name(d, n, t.path().is_dir());
                    }
                }
                taken.insert(dst.clone());
                Item {
                    src: t.path(),
                    dst,
                    replace: false,
                }
            })
            .collect();
        if items.is_empty() {
            return;
        }
        let mut lines: Vec<String> = items.iter().take(6).map(|i| lossy(&i.dst)).collect();
        if items.len() > 6 {
            lines.push(format!("… and {} more", items.len() - 6));
        }
        self.dialog = Some(Dialog::new(
            "Restore",
            lines,
            &["Cancel", "Restore"],
            Purpose::Confirm(Job {
                action: Action::Restore,
                items,
                doas: false,
            }),
        ));
        if let Some(d) = &mut self.dialog {
            d.focus = Focus::Button(1);
        }
    }

    // ----- copy and paste -----

    /// The files on the clipboard and whether they were cut.
    fn clipboard_files(&mut self, win: &mut Window) -> Option<(bool, Vec<PathBuf>)> {
        if win.owns_clipboard() {
            return self.clipboard.clone();
        }
        let mime = [CLIPBOARD_FILES, URI_LIST]
            .into_iter()
            .find(|m| win.clipboard_has(m))?;
        let pipe = win.receive_clipboard(mime).ok()?;
        let mut pipe = std::fs::File::from(pipe);
        let mut data = Vec::new();
        let mut buf = [0u8; 4096];
        // The other program answers at once, or we give up.
        while data.len() < 1 << 20 {
            use std::os::fd::AsRawFd;
            if !crate::sys::wait_readable(&[pipe.as_raw_fd()], 1000)[0] {
                return None;
            }
            match pipe.read(&mut buf) {
                Ok(0) => break,
                Ok(n) => data.extend_from_slice(&buf[..n]),
                Err(_) => return None,
            }
        }
        let text = String::from_utf8_lossy(&data);
        let paths = text
            .lines()
            .filter_map(|l| l.trim_end().strip_prefix("file://"))
            .map(files::decode)
            .filter(|p| p.is_absolute())
            .collect();
        Some((text.starts_with("cut"), paths))
    }

    /// Another program asks for what we copied.
    pub fn send_clipboard(&self, mime: &str, fd: std::os::fd::OwnedFd) {
        let Some((cut, paths)) = &self.clipboard else {
            return;
        };
        let uris = paths.iter().map(|p| format!("file://{}", files::encode(p)));
        let data = match mime {
            CLIPBOARD_FILES => {
                let word = if *cut { "cut" } else { "copy" };
                let mut s = word.to_string();
                uris.for_each(|u| s = format!("{s}\n{u}"));
                s.into_bytes()
            }
            URI_LIST => uris.map(|u| u + "\r\n").collect::<String>().into_bytes(),
            _ => {
                let all: Vec<&[u8]> = paths.iter().map(|p| p.as_os_str().as_bytes()).collect();
                OsString::from_vec(all.join(&b'\n')).into_vec()
            }
        };
        // A slow reader must not freeze the window.
        std::thread::spawn(move || std::fs::File::from(fd).write_all(&data));
    }

    fn paste(&mut self, win: &mut Window) {
        let Some(dir) = self.dir().map(Path::to_path_buf) else {
            return;
        };
        if let Some((cut, paths)) = self.clipboard_files(win) {
            self.transfer(dir, paths, cut);
        }
    }

    /// Copy or move things into a directory, asking if names are taken.
    fn transfer(&mut self, dir: PathBuf, sources: Vec<PathBuf>, moving: bool) {
        if !self.idle() {
            return;
        }
        let here = dir.metadata().ok().map(|m| (m.dev(), m.ino()));
        let mut items = Vec::new();
        let mut taken = Vec::new();
        let mut gone = Vec::new();
        for src in sources {
            let Some(name) = src.file_name() else {
                continue;
            };
            // The clipboard can be older than the files: a cut pasted twice,
            // say. Never touch the destination for something that is gone.
            if src
                .symlink_metadata()
                .is_err_and(|e| e.kind() == std::io::ErrorKind::NotFound)
            {
                gone.push(lossy(&src));
                continue;
            }
            let same = src
                .parent()
                .and_then(|p| p.metadata().ok())
                .is_some_and(|m| Some((m.dev(), m.ino())) == here);
            let mut dst = dir.join(name);
            if same {
                if moving {
                    continue;
                }
                dst = files::free_name(&dir, name, src.is_dir());
            } else if dst.symlink_metadata().is_ok() {
                taken.push(items.len());
            }
            items.push(Item {
                src,
                dst,
                replace: false,
            });
        }
        if items.is_empty() && !gone.is_empty() {
            gone.truncate(6);
            self.info("No longer there", gone);
            return;
        }
        let job = Job {
            action: if moving { Action::Move } else { Action::Copy },
            items,
            doas: false,
        };
        if taken.is_empty() {
            self.start(job);
            return;
        }
        let mut lines: Vec<String> = taken
            .iter()
            .take(6)
            .map(|&i| name_of(&job.items[i].dst))
            .collect();
        if taken.len() > 6 {
            lines.push(format!("… and {} more", taken.len() - 6));
        }
        lines.push(if trash::can_hold(&job.items[taken[0]].dst) {
            "If you replace, the old one goes to the trash.".into()
        } else {
            "If you replace, the old one is deleted FOREVER.".into()
        });
        self.dialog = Some(Dialog::new(
            "Already exists",
            lines,
            &["Cancel", "Keep both", "Skip", "Replace"],
            Purpose::Conflict { job, taken },
        ));
        if let Some(d) = &mut self.dialog {
            d.focus = Focus::Button(1);
        }
    }

    // ----- dialog answers -----

    fn answer(&mut self, button: usize) {
        let Some(mut d) = self.dialog.take() else {
            return;
        };
        self.dirty = true;
        let text = d.input.as_ref().map(Input::string).unwrap_or_default();
        match d.purpose {
            Purpose::Info => {}
            Purpose::Rename(_) | Purpose::New { .. } => {
                if button != 1 {
                    return;
                }
                if text.is_empty() || text.contains('/') || text == "." || text == ".." {
                    d.lines = vec!["That name won't do.".into()];
                    d.focus = Focus::Input;
                    self.dialog = Some(d);
                    return;
                }
                let (action, src, dst) = match &d.purpose {
                    Purpose::Rename(p) => (
                        Action::Rename,
                        p.clone(),
                        p.parent().unwrap_or(Path::new("/")).join(&text),
                    ),
                    Purpose::New { dir, .. } => {
                        let action = if d.check.as_ref().is_some_and(|c| c.1) {
                            Action::NewFile
                        } else {
                            Action::NewFolder
                        };
                        (action, PathBuf::new(), dir.join(&text))
                    }
                    _ => unreachable!(),
                };
                if src != dst {
                    self.start(Job {
                        action,
                        items: vec![Item {
                            src,
                            dst,
                            replace: false,
                        }],
                        doas: false,
                    });
                }
            }
            Purpose::OpenWith { ref path, ref apps } => {
                let app = if button < apps.len() {
                    apps[button].clone()
                } else if button == apps.len() && !text.trim().is_empty() {
                    text.trim().to_string()
                } else {
                    if button == apps.len() {
                        d.focus = Focus::Input;
                        self.dialog = Some(d);
                    }
                    return;
                };
                if !installed(app.split_whitespace().next().unwrap_or("")) {
                    self.info("Open with", vec![format!("I can't find “{app}”.")]);
                    return;
                }
                if d.check.as_ref().is_some_and(|c| c.1) {
                    self.config.text_app = app.clone();
                    self.config.save();
                }
                self.edit(path, Some(&app));
            }
            Purpose::Conflict { mut job, taken } => {
                match button {
                    1 => {
                        for &i in &taken {
                            let item = &mut job.items[i];
                            if let (Some(dir), Some(n)) = (item.dst.parent(), item.src.file_name())
                            {
                                item.dst = files::free_name(dir, n, item.src.is_dir());
                            }
                        }
                    }
                    2 => {
                        for &i in taken.iter().rev() {
                            job.items.remove(i);
                        }
                    }
                    3 => taken.iter().for_each(|&i| job.items[i].replace = true),
                    _ => return,
                }
                self.start(job);
            }
            Purpose::Confirm(job) => {
                if button == 1 {
                    self.start(job);
                }
            }
            Purpose::Purge(which) => {
                if button == 1 {
                    self.purge(which);
                }
            }
            Purpose::System { path, app } => match button {
                1 => self.launch(&app, &path, false),
                2 => self.launch(&app, &path, true),
                _ => {}
            },
            Purpose::Quit => {
                if button == 1 {
                    self.cancel.store(true, Ordering::Relaxed);
                    self.quit = true;
                }
            }
        }
    }

    /// The window is being closed.
    pub fn close(&mut self) {
        if self.busy.is_none() {
            self.quit = true;
            return;
        }
        self.dialog = Some(Dialog::new(
            "A task is not finished",
            vec!["If you close now, it is cut short.".into()],
            &["Carry on", "Close"],
            Purpose::Quit,
        ));
        self.dirty = true;
    }

    // ----- keyboard -----

    pub fn key(&mut self, p: &Press, mods: Mods, win: &mut Window, serial: u32) {
        self.mods = mods;
        self.dirty = true;
        if mods.logo {
            return;
        }
        if self.dialog.is_some() {
            self.dialog_key(p, mods);
            if let Some(d) = &mut self.dialog {
                d.preview(self.config.hidden);
            }
        } else if self.menu.is_some() {
            self.menu_key(p, win, serial);
        } else {
            self.list_key(p, mods, win, serial);
        }
    }

    fn dialog_key(&mut self, p: &Press, mods: Mods) {
        let Some(d) = &mut self.dialog else { return };
        match p.sym {
            KEY_ESCAPE => self.dialog = None,
            KEY_TAB => d.cycle(mods.shift),
            KEY_BACK_TAB => d.cycle(true),
            KEY_UP => d.cycle(true),
            KEY_DOWN => d.cycle(false),
            KEY_RETURN | KEY_KP_ENTER => match d.focus {
                Focus::Button(i) => self.answer(i),
                Focus::Check => {
                    d.toggle();
                }
                // Enter in the text field does the obvious thing.
                Focus::Input => {
                    let i = match &d.purpose {
                        Purpose::OpenWith { apps, .. } => apps.len(),
                        _ => 1,
                    };
                    self.answer(i);
                }
            },
            0x20 if d.focus == Focus::Check => {
                d.toggle();
            }
            _ => match (d.focus, &mut d.input) {
                (Focus::Button(i), input) => {
                    let n = d.buttons.len();
                    match p.sym {
                        KEY_LEFT => d.focus = Focus::Button((i + n - 1) % n),
                        KEY_RIGHT => d.focus = Focus::Button((i + 1) % n),
                        // Typing goes to the text field.
                        _ => {
                            if let Some(input) = input {
                                if !p.text.is_empty() && !p.text.chars().any(char::is_control) {
                                    d.focus = Focus::Input;
                                    input.key(p, mods);
                                }
                            }
                        }
                    }
                }
                (_, Some(input)) => {
                    d.focus = Focus::Input;
                    input.key(p, mods);
                }
                _ => {}
            },
        }
    }

    fn menu_key(&mut self, p: &Press, win: &mut Window, serial: u32) {
        let Some(m) = &mut self.menu else { return };
        let n = m.items.len();
        match p.sym {
            KEY_UP => m.hover = Some(m.hover.map_or(n - 1, |h| (h + n - 1) % n)),
            KEY_DOWN => m.hover = Some(m.hover.map_or(0, |h| (h + 1) % n)),
            KEY_RETURN | KEY_KP_ENTER => {
                if let Some(h) = m.hover {
                    let cmd = m.items[h].1;
                    self.run(cmd, win, serial);
                }
            }
            _ => self.menu = None,
        }
    }

    fn list_key(&mut self, p: &Press, mods: Mods, win: &mut Window, serial: u32) {
        if mods.ctrl {
            let cmd = match p.sym | 0x20 {
                0x63 => Cmd::Copy,          // c
                0x78 => Cmd::Cut,           // x
                0x76 => Cmd::Paste,         // v
                0x68 => Cmd::ToggleHidden,  // h
                0x6e if mods.shift => Cmd::New, // n
                0x72 if mods.shift => Cmd::Delete, // r
                0x61 => {
                    // a
                    self.selected.iter_mut().for_each(|s| *s = true);
                    return;
                }
                _ => return,
            };
            self.run(cmd, win, serial);
            return;
        }
        let page = self.visible().saturating_sub(1).max(1);
        let last = self.rows.len().saturating_sub(1);
        let to = match p.sym {
            KEY_UP if mods.alt => {
                self.up();
                return;
            }
            KEY_UP => Some(self.cursor.saturating_sub(1)),
            KEY_DOWN => Some((self.cursor + 1).min(last)),
            KEY_PAGE_UP => Some(self.cursor.saturating_sub(page)),
            KEY_PAGE_DOWN => Some((self.cursor + page).min(last)),
            KEY_HOME => Some(0),
            KEY_END => Some(last),
            _ => None,
        };
        if let Some(at) = self.sidebar_focus {
            let items = layout::sidebar(self.drives.len());
            match p.sym {
                KEY_UP => self.sidebar_focus = Some(at.saturating_sub(1)),
                KEY_DOWN => self.sidebar_focus = Some((at + 1).min(items.len() - 1)),
                KEY_RETURN | KEY_KP_ENTER => {
                    if let Some(&(side, _)) = items.get(at) {
                        self.side(side);
                    }
                }
                KEY_DELETE => {
                    if let Some(&(Side::Drive(i), _)) = items.get(at) {
                        self.eject(i);
                    }
                }
                KEY_TAB | KEY_BACK_TAB | KEY_ESCAPE | KEY_RIGHT => self.sidebar_focus = None,
                _ => {}
            }
            return;
        }
        if let Some(to) = to {
            if !self.rows.is_empty() {
                if mods.shift {
                    self.select_range(to);
                } else {
                    self.select_only(to);
                }
                self.reveal(to);
            }
            return;
        }
        match p.sym {
            KEY_RETURN | KEY_KP_ENTER => self.run(Cmd::Open, win, serial),
            KEY_BACKSPACE => self.up(),
            KEY_DELETE => self.run(Cmd::Delete, win, serial),
            KEY_F2 => self.run(Cmd::Rename, win, serial),
            KEY_F5 => self.refresh(),
            KEY_TAB | KEY_BACK_TAB => self.sidebar_focus = Some(0),
            KEY_MENU => self.menu_at_cursor(),
            KEY_F10 if mods.shift => self.menu_at_cursor(),
            KEY_ESCAPE => {
                if self.busy.is_some() {
                    self.cancel.store(true, Ordering::Relaxed);
                } else {
                    self.selected.iter_mut().for_each(|s| *s = false);
                }
            }
            0x20 => {
                if let Some(s) = self.selected.get_mut(self.cursor) {
                    *s = !*s;
                }
            }
            _ => {}
        }
    }

    // ----- mouse -----

    fn open_menu(&mut self, items: Vec<(&'static str, Cmd)>, x: i32, y: i32) {
        let (w, h) = layout::menu_size(&items);
        self.menu = Some(Menu {
            x: x.min(self.width - w).max(0),
            y: y.min(self.height - h).max(0),
            items,
            hover: None,
        });
    }

    fn row_menu(&mut self, x: i32, y: i32) {
        let items = if self.view == View::Trash {
            vec![("Restore", Cmd::Restore), ("Delete now", Cmd::Delete)]
        } else {
            let mut items = vec![("Open", Cmd::Open)];
            let file = self
                .rows
                .get(self.cursor)
                .is_some_and(|r| r.entry.kind != Kind::Folder);
            if file {
                items.push(("Open with…", Cmd::OpenWith));
            }
            items.extend([
                ("Cut", Cmd::Cut),
                ("Copy", Cmd::Copy),
                ("Rename", Cmd::Rename),
                ("Delete", Cmd::Delete),
                ("Create…", Cmd::New),
            ]);
            items
        };
        self.open_menu(items, x, y);
    }

    fn background_menu(&mut self, x: i32, y: i32) {
        let items = if self.view == View::Trash {
            vec![("Empty trash", Cmd::EmptyTrash)]
        } else {
            vec![
                ("Paste", Cmd::Paste),
                ("Create…", Cmd::New),
                if self.config.hidden {
                    ("Hide hidden files", Cmd::ToggleHidden)
                } else {
                    ("Show hidden files", Cmd::ToggleHidden)
                },
            ]
        };
        self.open_menu(items, x, y);
    }

    fn menu_at_cursor(&mut self) {
        if self.selected.get(self.cursor) == Some(&true) {
            self.reveal(self.cursor);
            let y = layout::row_y(self.cursor - self.scroll) + layout::ROW;
            self.row_menu(layout::SIDE + 40, y);
        } else {
            self.background_menu(layout::SIDE + 40, layout::row_y(0));
        }
    }

    fn hit(&self) -> Hit {
        layout::hit(self, self.pointer.0, self.pointer.1)
    }

    pub fn motion(&mut self, x: i32, y: i32) {
        self.pointer = (x, y);
        if let Some(m) = &mut self.menu {
            let over = layout::menu_item(m, x, y);
            if over != m.hover {
                m.hover = over;
                self.dirty = true;
            }
        }
        if self.grab_bar {
            self.scroll_to(y);
        }
        if let Some(d) = &mut self.drag {
            if (x - d.start.0).abs() + (y - d.start.1).abs() > 6 {
                d.active = true;
            }
            if d.active {
                self.dirty = true;
            }
        }
    }

    fn scroll_to(&mut self, y: i32) {
        let top = layout::row_y(0);
        let track = (self.height - top).max(1);
        let row = (y - top).max(0) as usize * self.rows.len() / track as usize;
        self.scroll = row.saturating_sub(self.visible() / 2).min(self.max_scroll());
        self.dirty = true;
    }

    pub fn scroll(&mut self, value: f64) {
        if self.dialog.is_some() {
            return;
        }
        self.menu = None;
        self.wheel += value / 5.0;
        let rows = self.wheel.trunc();
        self.wheel -= rows;
        let to = self.scroll as i64 + rows as i64;
        self.scroll = to.clamp(0, self.max_scroll() as i64) as usize;
        self.dirty = true;
    }

    pub fn button(&mut self, button: u32, pressed: bool, time: u32, win: &mut Window, serial: u32) {
        self.dirty = true;
        if !pressed {
            if button == LEFT {
                self.release();
            }
            return;
        }
        if button != LEFT && button != RIGHT {
            return;
        }
        let (x, y) = self.pointer;
        if let Some(d) = &mut self.dialog {
            if button == LEFT {
                if let Some(f) = layout::dialog_at(d, self.width, self.height, x, y) {
                    d.focus = f;
                    match f {
                        Focus::Button(i) => self.answer(i),
                        Focus::Check => {
                            d.toggle();
                        }
                        Focus::Input => {}
                    }
                }
            }
            if let Some(d) = &mut self.dialog {
                d.preview(self.config.hidden);
            }
            return;
        }
        if let Some(m) = &self.menu {
            let chosen = layout::menu_item(m, x, y).map(|i| m.items[i].1);
            self.menu = None;
            if let Some(cmd) = chosen {
                self.run(cmd, win, serial);
                return;
            }
            // A click elsewhere only closes it; a right click moves it.
            if button == LEFT {
                return;
            }
        }
        self.sidebar_focus = None;
        match (self.hit(), button) {
            (Hit::Up, LEFT) => self.up(),
            (Hit::Path(p), LEFT) => self.go(View::Dir(p)),
            (Hit::Side(side), LEFT) => self.side(side),
            (Hit::Eject(i), LEFT) => self.eject(i),
            (Hit::Side(Side::Drive(i)), RIGHT) | (Hit::Eject(i), RIGHT) => {
                if self.drives.get(i).is_some_and(|d| d.mount.is_some()) {
                    self.open_menu(vec![("Eject", Cmd::Eject(i))], x, y);
                }
            }
            (Hit::Side(Side::Trash), RIGHT) => {
                self.open_menu(vec![("Empty trash", Cmd::EmptyTrash)], x, y)
            }
            (Hit::Header(c), LEFT) => {
                self.sort = (c, self.sort.0 != c || !self.sort.1);
                let chosen = self.selected_paths();
                let at = self.rows.get(self.cursor).map(|r| r.entry.path.clone());
                self.sort_rows();
                self.selected = self
                    .rows
                    .iter()
                    .map(|r| chosen.contains(&r.entry.path))
                    .collect();
                self.cursor = self
                    .rows
                    .iter()
                    .position(|r| Some(&r.entry.path) == at.as_ref())
                    .unwrap_or(0);
                self.anchor = self.cursor;
                self.last_click = None;
            }
            (Hit::ScrollBar, LEFT) => {
                self.grab_bar = true;
                self.scroll_to(y);
            }
            (Hit::Row(i), LEFT) => self.press_row(i, time),
            (Hit::Row(i), RIGHT) => {
                if !self.selected[i] {
                    self.select_only(i);
                }
                self.cursor = i;
                self.row_menu(x, y);
            }
            (Hit::Empty, LEFT) => self.selected.iter_mut().for_each(|s| *s = false),
            (Hit::Empty, RIGHT) => {
                self.selected.iter_mut().for_each(|s| *s = false);
                self.background_menu(x, y);
            }
            _ => {}
        }
    }

    fn press_row(&mut self, i: usize, time: u32) {
        if self.mods.ctrl {
            self.selected[i] = !self.selected[i];
            self.cursor = i;
            self.anchor = i;
            self.last_click = None;
            return;
        }
        if self.mods.shift {
            self.select_range(i);
            self.last_click = None;
            return;
        }
        if let Some((row, then)) = self.last_click {
            if row == i && time.wrapping_sub(then) < 400 {
                self.last_click = None;
                self.select_only(i);
                self.open(i);
                return;
            }
        }
        self.last_click = Some((i, time));
        // A press on a selection may be the start of a drag of all of it.
        if !self.selected[i] {
            self.select_only(i);
        }
        self.cursor = i;
        if self.view != View::Trash {
            self.drag = Some(Drag {
                start: self.pointer,
                active: false,
                row: i,
            });
        }
    }

    /// Where the things being dragged would go.
    pub fn drop_target(&self) -> Option<(Hit, Option<PathBuf>)> {
        let hit = self.hit();
        let dir = match &hit {
            Hit::Row(i) if !self.selected[*i] && self.rows[*i].entry.kind == Kind::Folder => {
                Some(self.rows[*i].entry.path.clone())
            }
            Hit::Path(p) if Some(p.as_path()) != self.dir() => Some(p.clone()),
            Hit::Side(Side::Home) => Some(files::home()),
            Hit::Side(Side::Drive(i)) | Hit::Eject(i) => Some(self.drives.get(*i)?.mount.clone()?),
            Hit::Side(Side::Trash) => return Some((hit, None)),
            _ => return None,
        };
        Some((hit, dir))
    }

    /// Dragging copies with Ctrl, and when it goes to another disk.
    pub fn drag_copies(&self, to: &Path) -> bool {
        let dev = |p: &Path| p.metadata().ok().map(|m| m.dev());
        self.mods.ctrl || self.dir().and_then(dev) != dev(to)
    }

    fn release(&mut self) {
        self.grab_bar = false;
        let Some(drag) = self.drag.take() else { return };
        if !drag.active {
            // A plain click on one of several selected leaves only that one.
            if !self.mods.ctrl && !self.mods.shift && drag.row < self.rows.len() {
                self.select_only(drag.row);
            }
            return;
        }
        self.last_click = None;
        match self.drop_target() {
            Some((_, None)) => self.delete(),
            Some((_, Some(dir))) => {
                let copy = self.drag_copies(&dir);
                let paths = self.selected_paths();
                self.transfer(dir, paths, !copy);
            }
            None => {}
        }
    }

    // ----- time passing -----

    fn refresh_drives(&mut self) {
        self.usb_signature = usb::signature();
        let drives = usb::list();
        if drives != self.drives {
            self.drives = drives;
            self.menu = None;
            self.dirty = true;
        }
    }

    fn refresh(&mut self) {
        self.trash_count = trash::list().len();
        self.reload();
    }

    /// The directory on screen changed on disk.
    pub fn changed(&mut self) {
        self.stale = true;
    }

    /// Called often: act on what changed, but not more than a few times
    /// a second.
    pub fn later(&mut self) {
        let idle = self.menu.is_none() && self.drag.is_none();
        if self.stale && idle && self.loaded.elapsed() > Duration::from_millis(300) {
            self.reload();
        }
    }

    pub fn waiting_reload(&self) -> bool {
        self.stale
    }

    /// Called once a second.
    pub fn tick(&mut self) {
        if usb::signature() != self.usb_signature {
            self.refresh_drives();
            self.stale = true;
        }
        let n = trash::list().len();
        if n != self.trash_count {
            self.trash_count = n;
            self.stale |= self.view == View::Trash;
            self.dirty = true;
        }
        // The minutes left go down.
        if self.view == View::Trash {
            self.dirty = true;
        }
    }
}
