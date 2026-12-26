//! A small Wayland client: just what one window needs, spoken directly on
//! the socket. See the protocol XML files for the numbers used here.

use crate::sys::{self, Shm};
use std::collections::{HashMap, VecDeque};
use std::io;
use std::os::fd::{AsRawFd, OwnedFd, RawFd};
use std::os::unix::net::UnixStream;
use std::path::PathBuf;

/// One argument of a request.
pub enum Arg<'a> {
    U(u32),
    I(i32),
    S(&'a str),
    Fd(RawFd),
}
use Arg::{Fd, I, S, U};

/// A message from the compositor.
pub struct Msg {
    pub object: u32,
    pub opcode: u16,
    body: Vec<u8>,
    pos: usize,
}

impl Msg {
    pub fn u(&mut self) -> u32 {
        let mut b = [0; 4];
        if let Some(s) = self.body.get(self.pos..self.pos + 4) {
            b.copy_from_slice(s);
        }
        self.pos += 4;
        u32::from_ne_bytes(b)
    }

    pub fn i(&mut self) -> i32 {
        self.u() as i32
    }

    /// A 24.8 fixed point number.
    pub fn fixed(&mut self) -> f64 {
        self.i() as f64 / 256.0
    }

    pub fn s(&mut self) -> String {
        let n = self.u() as usize;
        let end = (self.pos + n.saturating_sub(1)).min(self.body.len());
        let s = String::from_utf8_lossy(&self.body[self.pos.min(end)..end]).into_owned();
        self.pos += (n + 3) & !3;
        s
    }
}

/// What the program is told about.
pub enum Event {
    Configure,
    Close,
    Keymap(OwnedFd, u32),
    KeyboardEnter,
    KeyboardLeave,
    Key { serial: u32, key: u32, pressed: bool },
    Modifiers { depressed: u32, latched: u32, locked: u32, group: u32 },
    RepeatInfo { rate: i32, delay: i32 },
    PointerMove { x: i32, y: i32 },
    PointerLeave,
    Button { serial: u32, time: u32, button: u32, pressed: bool },
    Scroll(f64),
    /// Another program asks for what we put on the clipboard.
    ClipboardSend { mime: String, fd: OwnedFd },
    ClipboardLost,
}

struct Buffer {
    id: u32,
    shm: Shm,
    busy: bool,
    width: i32,
    height: i32,
}

#[derive(Default)]
struct Ids {
    registry: u32,
    compositor: u32,
    shm: u32,
    wm_base: u32,
    seat: u32,
    pointer: u32,
    keyboard: u32,
    surface: u32,
    xdg_surface: u32,
    toplevel: u32,
    decoration_manager: u32,
    decoration: u32,
    data_manager: u32,
    data_device: u32,
    data_source: u32,
    shape_manager: u32,
    shape_device: u32,
    frame: u32,
}

pub struct Window {
    sock: UnixStream,
    next_id: u32,
    free_ids: Vec<u32>,
    input: Vec<u8>,
    fds: VecDeque<OwnedFd>,
    events: VecDeque<Event>,
    ids: Ids,
    buffers: Vec<Buffer>,
    /// Buffers of an old size, waiting for the compositor to let them go.
    retired: Vec<Buffer>,
    pub width: i32,
    pub height: i32,
    pending_size: (i32, i32),
    configured: bool,
    /// The callback that roundtrip waits for.
    waiting: u32,
    /// The mime types of every offer we have been told about.
    offers: HashMap<u32, Vec<String>>,
    selection: u32,
}

impl Window {
    pub fn open(title: &str, app_id: &str) -> io::Result<Window> {
        let name = std::env::var_os("WAYLAND_DISPLAY").unwrap_or_else(|| "wayland-0".into());
        let mut path = PathBuf::from(name);
        if path.is_relative() {
            let run = std::env::var_os("XDG_RUNTIME_DIR")
                .ok_or_else(|| io::Error::other("XDG_RUNTIME_DIR is not set"))?;
            path = PathBuf::from(run).join(path);
        }
        let mut w = Window {
            sock: UnixStream::connect(path)?,
            next_id: 2,
            free_ids: Vec::new(),
            input: Vec::new(),
            fds: VecDeque::new(),
            events: VecDeque::new(),
            ids: Ids::default(),
            buffers: Vec::new(),
            retired: Vec::new(),
            width: 0,
            height: 0,
            pending_size: (0, 0),
            configured: false,
            waiting: 0,
            offers: HashMap::new(),
            selection: 0,
        };
        w.ids.registry = w.new_id();
        w.request(1, 1, &[U(w.ids.registry)])?;
        w.roundtrip()?;
        if w.ids.compositor == 0 || w.ids.shm == 0 || w.ids.wm_base == 0 || w.ids.seat == 0 {
            return Err(io::Error::other("the compositor lacks something needed"));
        }

        w.ids.surface = w.new_id();
        w.request(w.ids.compositor, 0, &[U(w.ids.surface)])?;
        w.ids.xdg_surface = w.new_id();
        w.request(w.ids.wm_base, 2, &[U(w.ids.xdg_surface), U(w.ids.surface)])?;
        w.ids.toplevel = w.new_id();
        w.request(w.ids.xdg_surface, 1, &[U(w.ids.toplevel)])?;
        w.request(w.ids.toplevel, 2, &[S(title)])?;
        w.request(w.ids.toplevel, 3, &[S(app_id)])?;
        if w.ids.decoration_manager != 0 {
            // Ask the compositor to draw the border: server side.
            w.ids.decoration = w.new_id();
            w.request(
                w.ids.decoration_manager,
                1,
                &[U(w.ids.decoration), U(w.ids.toplevel)],
            )?;
            w.request(w.ids.decoration, 1, &[U(2)])?;
        }
        if w.ids.data_manager != 0 {
            w.ids.data_device = w.new_id();
            w.request(w.ids.data_manager, 1, &[U(w.ids.data_device), U(w.ids.seat)])?;
        }
        w.request(w.ids.surface, 6, &[])?;
        while !w.configured {
            w.roundtrip()?;
        }
        Ok(w)
    }

    fn new_id(&mut self) -> u32 {
        self.free_ids.pop().unwrap_or_else(|| {
            self.next_id += 1;
            self.next_id - 1
        })
    }

    fn request(&mut self, object: u32, opcode: u16, args: &[Arg]) -> io::Result<()> {
        let mut out = vec![0u8; 8];
        let mut fds = Vec::new();
        for a in args {
            match a {
                U(v) => out.extend_from_slice(&v.to_ne_bytes()),
                I(v) => out.extend_from_slice(&v.to_ne_bytes()),
                S(s) => {
                    out.extend_from_slice(&(s.len() as u32 + 1).to_ne_bytes());
                    out.extend_from_slice(s.as_bytes());
                    out.push(0);
                    while out.len() % 4 != 0 {
                        out.push(0);
                    }
                }
                Fd(fd) => fds.push(*fd),
            }
        }
        let size = out.len() as u32;
        out[0..4].copy_from_slice(&object.to_ne_bytes());
        out[4..8].copy_from_slice(&(size << 16 | opcode as u32).to_ne_bytes());
        sys::send(&self.sock, &out, &fds)
    }

    pub fn fd(&self) -> RawFd {
        self.sock.as_raw_fd()
    }

    /// Read what has arrived (blocking if nothing has) and handle it.
    pub fn read(&mut self) -> io::Result<()> {
        let mut buf = [0u8; 8192];
        let mut fds = Vec::new();
        let n = sys::recv(&self.sock, &mut buf, &mut fds)?;
        if n == 0 {
            return Err(io::Error::other("the compositor has gone"));
        }
        self.fds.extend(fds);
        self.input.extend_from_slice(&buf[..n]);
        let mut at = 0;
        while self.input.len() - at >= 8 {
            let object = u32::from_ne_bytes(self.input[at..at + 4].try_into().unwrap());
            let word = u32::from_ne_bytes(self.input[at + 4..at + 8].try_into().unwrap());
            let size = (word >> 16) as usize;
            if size < 8 || self.input.len() - at < size {
                break;
            }
            let msg = Msg {
                object,
                opcode: word as u16,
                body: self.input[at + 8..at + size].to_vec(),
                pos: 0,
            };
            at += size;
            self.dispatch(msg)?;
        }
        self.input.drain(..at);
        Ok(())
    }

    /// Wait until the compositor has handled all that was sent.
    fn roundtrip(&mut self) -> io::Result<()> {
        let callback = self.new_id();
        self.request(1, 0, &[U(callback)])?;
        self.waiting = callback;
        while self.waiting != 0 {
            self.read()?;
        }
        Ok(())
    }

    pub fn next_event(&mut self) -> Option<Event> {
        self.events.pop_front()
    }

    fn bind(&mut self, name: u32, interface: &str, version: u32) -> io::Result<u32> {
        let id = self.new_id();
        let registry = self.ids.registry;
        self.request(registry, 0, &[U(name), S(interface), U(version), U(id)])?;
        Ok(id)
    }

    fn dispatch(&mut self, mut m: Msg) -> io::Result<()> {
        let o = m.object;
        if o == 1 {
            match m.opcode {
                0 => {
                    let (object, code, text) = (m.u(), m.u(), m.s());
                    return Err(io::Error::other(format!(
                        "protocol error {code} on object {object}: {text}"
                    )));
                }
                1 => {
                    let id = m.u();
                    if id == self.waiting {
                        self.waiting = 0;
                    }
                    self.free_ids.push(id);
                }
                _ => {}
            }
        } else if o == self.ids.registry && m.opcode == 0 {
            let (name, interface, version) = (m.u(), m.s(), m.u());
            match interface.as_str() {
                "wl_compositor" => self.ids.compositor = self.bind(name, &interface, 4.min(version))?,
                "wl_shm" => self.ids.shm = self.bind(name, &interface, 1)?,
                "xdg_wm_base" => self.ids.wm_base = self.bind(name, &interface, 1)?,
                "wl_seat" if self.ids.seat == 0 => {
                    self.ids.seat = self.bind(name, &interface, 5.min(version))?
                }
                "wl_data_device_manager" => {
                    self.ids.data_manager = self.bind(name, &interface, 3.min(version))?
                }
                "zxdg_decoration_manager_v1" => {
                    self.ids.decoration_manager = self.bind(name, &interface, 1)?
                }
                "wp_cursor_shape_manager_v1" => {
                    self.ids.shape_manager = self.bind(name, &interface, 1)?
                }
                _ => {}
            }
        } else if o == self.ids.wm_base && m.opcode == 0 {
            let serial = m.u();
            self.request(o, 3, &[U(serial)])?;
        } else if o == self.ids.toplevel {
            match m.opcode {
                0 => self.pending_size = (m.i(), m.i()),
                1 => self.events.push_back(Event::Close),
                _ => {}
            }
        } else if o == self.ids.xdg_surface && m.opcode == 0 {
            let serial = m.u();
            self.request(o, 4, &[U(serial)])?;
            let (w, h) = self.pending_size;
            self.width = if w > 0 { w } else if self.width > 0 { self.width } else { 900 };
            self.height = if h > 0 { h } else if self.height > 0 { self.height } else { 600 };
            self.configured = true;
            self.events.push_back(Event::Configure);
        } else if o == self.ids.seat && m.opcode == 0 {
            self.seat_capabilities(m.u())?;
        } else if o == self.ids.pointer {
            self.pointer_event(m)?;
        } else if o == self.ids.keyboard {
            self.keyboard_event(m);
        } else if o == self.ids.data_device {
            match m.opcode {
                0 => {
                    let offer = m.u();
                    self.offers.insert(offer, Vec::new());
                }
                5 => {
                    let new = m.u();
                    let old = self.selection;
                    self.selection = new;
                    if old != 0 && old != new && self.offers.remove(&old).is_some() {
                        self.request(old, 2, &[])?;
                    }
                }
                _ => {}
            }
        } else if o == self.ids.data_source {
            match m.opcode {
                1 => {
                    let mime = m.s();
                    if let Some(fd) = self.fds.pop_front() {
                        self.events.push_back(Event::ClipboardSend { mime, fd });
                    }
                }
                2 => {
                    self.request(o, 1, &[])?;
                    self.ids.data_source = 0;
                    self.events.push_back(Event::ClipboardLost);
                }
                _ => {}
            }
        } else if let Some(mimes) = self.offers.get_mut(&o) {
            if m.opcode == 0 {
                mimes.push(m.s());
            }
        } else if o == self.ids.frame && m.opcode == 0 {
            self.ids.frame = 0;
        } else if m.opcode == 0 {
            if let Some(b) = self.buffers.iter_mut().find(|b| b.id == o) {
                b.busy = false;
            } else if let Some(i) = self.retired.iter().position(|b| b.id == o) {
                self.request(o, 0, &[])?;
                self.retired.remove(i);
            }
        }
        Ok(())
    }

    fn seat_capabilities(&mut self, caps: u32) -> io::Result<()> {
        let seat = self.ids.seat;
        // A device that goes takes its object with it.
        if caps & 1 == 0 && self.ids.pointer != 0 {
            if self.ids.shape_device != 0 {
                self.request(self.ids.shape_device, 0, &[])?;
                self.ids.shape_device = 0;
            }
            self.request(self.ids.pointer, 1, &[])?;
            self.ids.pointer = 0;
        }
        if caps & 2 == 0 && self.ids.keyboard != 0 {
            self.request(self.ids.keyboard, 0, &[])?;
            self.ids.keyboard = 0;
        }
        if caps & 1 != 0 && self.ids.pointer == 0 {
            self.ids.pointer = self.new_id();
            self.request(seat, 0, &[U(self.ids.pointer)])?;
            if self.ids.shape_manager != 0 {
                self.ids.shape_device = self.new_id();
                self.request(
                    self.ids.shape_manager,
                    1,
                    &[U(self.ids.shape_device), U(self.ids.pointer)],
                )?;
            }
        }
        if caps & 2 != 0 && self.ids.keyboard == 0 {
            self.ids.keyboard = self.new_id();
            self.request(seat, 1, &[U(self.ids.keyboard)])?;
        }
        Ok(())
    }

    fn pointer_event(&mut self, mut m: Msg) -> io::Result<()> {
        match m.opcode {
            0 => {
                let serial = m.u();
                m.u();
                let (x, y) = (m.fixed() as i32, m.fixed() as i32);
                if self.ids.shape_device != 0 {
                    // The arrow of the compositor.
                    self.request(self.ids.shape_device, 1, &[U(serial), U(1)])?;
                }
                self.events.push_back(Event::PointerMove { x, y });
            }
            1 => self.events.push_back(Event::PointerLeave),
            2 => {
                m.u();
                let (x, y) = (m.fixed() as i32, m.fixed() as i32);
                self.events.push_back(Event::PointerMove { x, y });
            }
            3 => {
                let (serial, time, button, state) = (m.u(), m.u(), m.u(), m.u());
                self.events.push_back(Event::Button {
                    serial,
                    time,
                    button,
                    pressed: state == 1,
                });
            }
            4 => {
                m.u();
                if m.u() == 0 {
                    self.events.push_back(Event::Scroll(m.fixed()));
                }
            }
            _ => {}
        }
        Ok(())
    }

    fn keyboard_event(&mut self, mut m: Msg) {
        match m.opcode {
            0 => {
                let (_format, size) = (m.u(), m.u());
                if let Some(fd) = self.fds.pop_front() {
                    self.events.push_back(Event::Keymap(fd, size));
                }
            }
            1 => self.events.push_back(Event::KeyboardEnter),
            2 => self.events.push_back(Event::KeyboardLeave),
            3 => {
                let (serial, _time, key, state) = (m.u(), m.u(), m.u(), m.u());
                self.events.push_back(Event::Key {
                    serial,
                    key,
                    pressed: state == 1,
                });
            }
            4 => {
                m.u();
                let (depressed, latched, locked, group) = (m.u(), m.u(), m.u(), m.u());
                self.events.push_back(Event::Modifiers {
                    depressed,
                    latched,
                    locked,
                    group,
                });
            }
            5 => {
                let (rate, delay) = (m.i(), m.i());
                self.events.push_back(Event::RepeatInfo { rate, delay });
            }
            _ => {}
        }
    }

    /// Draw and show a frame. Returns false if it has to be tried later,
    /// when the compositor is done with the previous ones.
    pub fn draw(&mut self, paint: impl FnOnce(&mut [u32], i32, i32)) -> io::Result<bool> {
        if self.ids.frame != 0 {
            return Ok(false);
        }
        let (w, h) = (self.width, self.height);
        let mut keep = Vec::new();
        for b in std::mem::take(&mut self.buffers) {
            if b.width == w && b.height == h {
                keep.push(b);
            } else if b.busy {
                self.retired.push(b);
            } else {
                self.request(b.id, 0, &[])?;
            }
        }
        self.buffers = keep;
        let free = self.buffers.iter().position(|b| !b.busy);
        let i = match free {
            Some(i) => i,
            None if self.buffers.len() >= 3 => return Ok(false),
            None => {
                let len = w as usize * h as usize * 4;
                let shm = Shm::new(len)?;
                let pool = self.new_id();
                self.request(
                    self.ids.shm,
                    0,
                    &[U(pool), Fd(shm.fd.as_raw_fd()), I(len as i32)],
                )?;
                let id = self.new_id();
                // Offset 0, format XRGB8888.
                self.request(pool, 0, &[U(id), I(0), I(w), I(h), I(w * 4), U(1)])?;
                self.request(pool, 1, &[])?;
                self.buffers.push(Buffer {
                    id,
                    shm,
                    busy: false,
                    width: w,
                    height: h,
                });
                self.buffers.len() - 1
            }
        };
        paint(self.buffers[i].shm.pixels(), w, h);
        self.buffers[i].busy = true;
        let (id, surface) = (self.buffers[i].id, self.ids.surface);
        self.request(surface, 1, &[U(id), I(0), I(0)])?;
        self.request(surface, 9, &[I(0), I(0), I(w), I(h)])?;
        self.ids.frame = self.new_id();
        let frame = self.ids.frame;
        self.request(surface, 3, &[U(frame)])?;
        self.request(surface, 6, &[])?;
        Ok(true)
    }

    /// Say that we have something to paste, in these formats.
    pub fn offer_clipboard(&mut self, mimes: &[&str], serial: u32) -> io::Result<()> {
        if self.ids.data_manager == 0 {
            return Ok(());
        }
        if self.ids.data_source != 0 {
            self.request(self.ids.data_source, 1, &[])?;
        }
        let source = self.new_id();
        self.ids.data_source = source;
        self.request(self.ids.data_manager, 0, &[U(source)])?;
        for m in mimes {
            self.request(source, 0, &[S(m)])?;
        }
        self.request(self.ids.data_device, 1, &[U(source), U(serial)])
    }

    /// True if the clipboard still holds what we put there.
    pub fn owns_clipboard(&self) -> bool {
        self.ids.data_source != 0
    }

    pub fn clipboard_has(&self, mime: &str) -> bool {
        self.offers
            .get(&self.selection)
            .is_some_and(|m| m.iter().any(|x| x == mime))
    }

    /// Ask the owner of the clipboard to write it into a pipe.
    pub fn receive_clipboard(&mut self, mime: &str) -> io::Result<OwnedFd> {
        let (read, write) = sys::pipe()?;
        let selection = self.selection;
        self.request(selection, 1, &[S(mime), Fd(write.as_raw_fd())])?;
        Ok(read)
    }
}
