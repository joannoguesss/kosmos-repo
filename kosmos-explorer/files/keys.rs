//! Keyboard layout and dead keys, through libxkbcommon.

use std::ffi::{c_char, c_int, c_void, CString};
use std::os::unix::fs::FileExt;
use std::os::fd::OwnedFd;

type Ptr = *mut c_void;

#[link(name = "xkbcommon")]
extern "C" {
    fn xkb_context_new(flags: c_int) -> Ptr;
    fn xkb_keymap_new_from_string(ctx: Ptr, s: *const c_char, format: c_int, flags: c_int) -> Ptr;
    fn xkb_keymap_unref(keymap: Ptr);
    fn xkb_keymap_key_repeats(keymap: Ptr, key: u32) -> c_int;
    fn xkb_state_new(keymap: Ptr) -> Ptr;
    fn xkb_state_unref(state: Ptr);
    fn xkb_state_update_mask(
        state: Ptr,
        depressed: u32,
        latched: u32,
        locked: u32,
        d: u32,
        l: u32,
        group: u32,
    ) -> c_int;
    fn xkb_state_key_get_one_sym(state: Ptr, key: u32) -> u32;
    fn xkb_state_key_get_utf8(state: Ptr, key: u32, buf: *mut u8, size: usize) -> c_int;
    fn xkb_state_mod_name_is_active(state: Ptr, name: *const c_char, kind: c_int) -> c_int;
    fn xkb_compose_table_new_from_locale(ctx: Ptr, locale: *const c_char, flags: c_int) -> Ptr;
    fn xkb_compose_state_new(table: Ptr, flags: c_int) -> Ptr;
    fn xkb_compose_state_feed(state: Ptr, sym: u32) -> c_int;
    fn xkb_compose_state_get_status(state: Ptr) -> c_int;
    fn xkb_compose_state_get_utf8(state: Ptr, buf: *mut u8, size: usize) -> c_int;
    fn xkb_compose_state_reset(state: Ptr);
}

#[derive(Clone, Copy, Default)]
pub struct Mods {
    pub ctrl: bool,
    pub shift: bool,
    pub alt: bool,
    pub logo: bool,
}

/// One key press: what key it was and what it writes.
pub struct Press {
    pub sym: u32,
    pub text: String,
}

pub struct Keyboard {
    ctx: Ptr,
    keymap: Ptr,
    state: Ptr,
    compose: Ptr,
    pub mods: Mods,
}

fn utf8(mut get: impl FnMut(*mut u8, usize) -> c_int) -> String {
    let mut buf = [0u8; 64];
    let n = get(buf.as_mut_ptr(), buf.len()).clamp(0, buf.len() as c_int - 1);
    String::from_utf8_lossy(&buf[..n as usize]).into_owned()
}

impl Keyboard {
    pub fn new() -> Keyboard {
        let ctx = unsafe { xkb_context_new(0) };
        let locale = ["LC_ALL", "LC_CTYPE", "LANG"]
            .iter()
            .find_map(|v| std::env::var(v).ok().filter(|s| !s.is_empty()))
            .unwrap_or_else(|| "C.UTF-8".into());
        let locale = CString::new(locale).unwrap_or_default();
        let compose = unsafe {
            let table = xkb_compose_table_new_from_locale(ctx, locale.as_ptr(), 0);
            if table.is_null() {
                std::ptr::null_mut()
            } else {
                xkb_compose_state_new(table, 0)
            }
        };
        Keyboard {
            ctx,
            keymap: std::ptr::null_mut(),
            state: std::ptr::null_mut(),
            compose,
            mods: Mods::default(),
        }
    }

    pub fn set_keymap(&mut self, fd: OwnedFd, size: u32) {
        // Read at offset 0: the compositor hands every window the same open
        // file, so plain reads would move the position for the next one.
        let mut data = vec![0; size as usize];
        if std::fs::File::from(fd).read_exact_at(&mut data, 0).is_err() {
            return;
        }
        while data.last() == Some(&0) {
            data.pop();
        }
        let Ok(text) = CString::new(data) else { return };
        unsafe {
            let keymap = xkb_keymap_new_from_string(self.ctx, text.as_ptr(), 1, 0);
            if keymap.is_null() {
                return;
            }
            if !self.state.is_null() {
                xkb_state_unref(self.state);
                xkb_keymap_unref(self.keymap);
            }
            self.keymap = keymap;
            self.state = xkb_state_new(keymap);
        }
    }

    pub fn set_mods(&mut self, depressed: u32, latched: u32, locked: u32, group: u32) {
        if self.state.is_null() {
            return;
        }
        let state = self.state;
        let on = |name: &[u8]| unsafe {
            // 8: the effective modifiers.
            xkb_state_mod_name_is_active(state, name.as_ptr() as *const c_char, 8) > 0
        };
        unsafe {
            xkb_state_update_mask(state, depressed, latched, locked, 0, 0, group);
        }
        self.mods = Mods {
            ctrl: on(b"Control\0"),
            shift: on(b"Shift\0"),
            alt: on(b"Mod1\0"),
            logo: on(b"Mod4\0"),
        };
    }

    /// `key` is the code that Wayland sends. None while composing.
    pub fn press(&mut self, key: u32) -> Option<Press> {
        if self.state.is_null() {
            return None;
        }
        let code = key + 8;
        let sym = unsafe { xkb_state_key_get_one_sym(self.state, code) };
        let mut text = utf8(|b, n| unsafe { xkb_state_key_get_utf8(self.state, code, b, n) });
        if !self.compose.is_null() && !self.mods.ctrl {
            unsafe {
                xkb_compose_state_feed(self.compose, sym);
                match xkb_compose_state_get_status(self.compose) {
                    1 => return None,
                    2 => {
                        text = utf8(|b, n| xkb_compose_state_get_utf8(self.compose, b, n));
                        xkb_compose_state_reset(self.compose);
                    }
                    3 => {
                        xkb_compose_state_reset(self.compose);
                        return None;
                    }
                    _ => {}
                }
            }
        }
        Some(Press { sym, text })
    }

    pub fn repeats(&self, key: u32) -> bool {
        !self.keymap.is_null() && unsafe { xkb_keymap_key_repeats(self.keymap, key + 8) } != 0
    }
}
