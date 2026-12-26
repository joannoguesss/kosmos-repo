//! Kosmos Explorer: a small file manager for Kosmos Linux. A Wayland
//! window, no toolkit, only libc and libxkbcommon.

mod app;
mod config;
mod draw;
mod files;
mod keys;
mod layout;
mod ops;
mod paint;
#[cfg(test)]
mod safety;
mod sys;
mod trash;
mod usb;
mod wayland;

use app::App;
use std::io::Read;
use std::os::fd::AsRawFd;
use std::os::unix::net::UnixStream;
use std::os::unix::process::CommandExt;
use std::path::PathBuf;
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};
use wayland::Event;

const USAGE: &str = "usage: kosmos-explorer [directory]
       kosmos-explorer --trashd   empty the trash as its 30 minutes pass";

/// The program that empties the trash. It does nothing if one is running.
fn start_trash_daemon() {
    let Ok(me) = std::env::current_exe() else {
        return;
    };
    let child = Command::new(me)
        .arg("--trashd")
        .current_dir("/")
        .process_group(0)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .spawn();
    if let Ok(mut child) = child {
        std::thread::spawn(move || child.wait());
    }
}

fn run(start: PathBuf) -> Result<(), String> {
    let font = draw::Font::load()?;
    let text = |e: std::io::Error| e.to_string();
    let mut win = wayland::Window::open("Kosmos Explorer", "kosmos-explorer")
        .map_err(|e| format!("no window: {e}"))?;
    start_trash_daemon();
    let (mut woken, wake) = UnixStream::pair().map_err(text)?;
    let mut watch = sys::Watch::new().map_err(text)?;
    let mut keyboard = keys::Keyboard::new();
    let mut app = App::new(start, wake);
    let mut watched: Option<PathBuf> = None;

    // Held keys: the compositor says how fast, we repeat.
    let (mut rate, mut delay) = (25, 600);
    let mut held: Option<(u32, u32, Instant)> = None;
    let mut ticked = Instant::now();

    while !app.quit {
        while let Some(event) = win.next_event() {
            match event {
                Event::Configure => {
                    app.width = win.width;
                    app.height = win.height;
                    app.scroll = app.scroll.min(app.max_scroll());
                    app.dirty = true;
                }
                Event::Close => app.close(),
                Event::Keymap(fd, size) => keyboard.set_keymap(fd, size),
                Event::KeyboardEnter => app.dirty = true,
                Event::KeyboardLeave => {
                    held = None;
                    // The keys may be released elsewhere.
                    app.mods = keys::Mods::default();
                }
                Event::Modifiers {
                    depressed,
                    latched,
                    locked,
                    group,
                } => {
                    keyboard.set_mods(depressed, latched, locked, group);
                    app.mods = keyboard.mods;
                    app.dirty = true;
                }
                Event::RepeatInfo { rate: r, delay: d } => (rate, delay) = (r, d),
                Event::Key {
                    serial,
                    key,
                    pressed,
                } => {
                    if !pressed {
                        if held.is_some_and(|h| h.0 == key) {
                            held = None;
                        }
                        continue;
                    }
                    if let Some(press) = keyboard.press(key) {
                        app.key(&press, keyboard.mods, &mut win, serial);
                    }
                    held = (rate > 0 && keyboard.repeats(key)).then(|| {
                        let at = Instant::now() + Duration::from_millis(delay.max(0) as u64);
                        (key, serial, at)
                    });
                }
                Event::PointerMove { x, y } => app.motion(x, y),
                Event::PointerLeave => {
                    app.motion(-1, -1);
                    app.dirty = true;
                }
                Event::Button {
                    serial,
                    time,
                    button,
                    pressed,
                } => app.button(button, pressed, time, &mut win, serial),
                Event::Scroll(v) => app.scroll(v),
                Event::ClipboardSend { mime, fd } => app.send_clipboard(&mime, fd),
                Event::ClipboardLost => {}
            }
        }
        app.later();
        if app.dir() != watched.as_deref() {
            watched = app.dir().map(PathBuf::from);
            watch.set(watched.as_deref());
        }
        if app.dirty {
            let drawn = win
                .draw(|pixels, width, height| {
                    let mut canvas = draw::Canvas {
                        pixels,
                        width,
                        height,
                        font: &font,
                    };
                    paint::window(&mut canvas, &app);
                })
                .map_err(text)?;
            if drawn {
                app.dirty = false;
            }
        }
        if app.quit {
            break;
        }

        let mut timeout: u64 = if app.waiting_reload() { 100 } else { 1000 };
        if let Some((_, _, at)) = held {
            let left = at.saturating_duration_since(Instant::now());
            timeout = timeout.min(left.as_millis() as u64 + 1);
        }
        let fds = [win.fd(), watch.fd.as_raw_fd(), woken.as_raw_fd()];
        let ready = sys::wait_readable(&fds, timeout as i32);
        if ready[0] {
            win.read().map_err(text)?;
        }
        if ready[1] && watch.drain() {
            app.changed();
        }
        if ready[2] {
            let mut buf = [0u8; 64];
            let _ = woken.read(&mut buf);
            app.finished();
        }
        if let Some((key, serial, at)) = held {
            if Instant::now() >= at {
                if let Some(press) = keyboard.press(key) {
                    app.key(&press, keyboard.mods, &mut win, serial);
                }
                let next = Duration::from_millis(1000 / rate.max(1) as u64);
                held = Some((key, serial, Instant::now() + next));
            }
        }
        if ticked.elapsed() >= Duration::from_secs(1) {
            ticked = Instant::now();
            app.tick();
        }
    }
    Ok(())
}

fn main() {
    let args: Vec<_> = std::env::args_os().skip(1).collect();
    let result = match args.first() {
        Some(a) if a == "--trashd" => trash::daemon().map_err(|e| e.to_string()),
        Some(a) if a.to_string_lossy().starts_with('-') => {
            println!("{USAGE}");
            return;
        }
        arg => {
            let start = arg
                .and_then(|a| std::fs::canonicalize(a).ok())
                .filter(|p| p.is_dir())
                .unwrap_or_else(files::home);
            run(start)
        }
    };
    if let Err(e) = result {
        eprintln!("kosmos-explorer: {e}");
        std::process::exit(1);
    }
}
