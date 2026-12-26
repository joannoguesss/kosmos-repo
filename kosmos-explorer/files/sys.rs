//! The few C library calls that the standard library does not offer.

use std::ffi::{c_char, c_int, c_long, c_uint, c_void, CStr, CString};
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::ffi::OsStrExt;
use std::os::unix::net::UnixStream;
use std::path::Path;

#[repr(C)]
struct IoVec {
    base: *mut c_void,
    len: usize,
}

#[repr(C)]
struct MsgHdr {
    name: *mut c_void,
    namelen: u32,
    iov: *mut IoVec,
    iovlen: usize,
    control: *mut c_void,
    controllen: usize,
    flags: c_int,
}

#[repr(C)]
struct PollFd {
    fd: c_int,
    events: i16,
    revents: i16,
}

#[repr(C)]
struct Tm {
    sec: c_int,
    min: c_int,
    hour: c_int,
    mday: c_int,
    mon: c_int,
    year: c_int,
    wday: c_int,
    yday: c_int,
    isdst: c_int,
    gmtoff: c_long,
    zone: *const c_char,
}

extern "C" {
    fn sendmsg(fd: c_int, msg: *const MsgHdr, flags: c_int) -> isize;
    fn recvmsg(fd: c_int, msg: *mut MsgHdr, flags: c_int) -> isize;
    fn poll(fds: *mut PollFd, n: u64, timeout: c_int) -> c_int;
    fn memfd_create(name: *const c_char, flags: c_uint) -> c_int;
    fn ftruncate(fd: c_int, length: i64) -> c_int;
    fn mmap(addr: *mut c_void, len: usize, prot: c_int, flags: c_int, fd: c_int, off: i64)
        -> *mut c_void;
    fn munmap(addr: *mut c_void, len: usize) -> c_int;
    fn pipe2(fds: *mut c_int, flags: c_int) -> c_int;
    fn inotify_init1(flags: c_int) -> c_int;
    fn inotify_add_watch(fd: c_int, path: *const c_char, mask: u32) -> c_int;
    fn inotify_rm_watch(fd: c_int, wd: c_int) -> c_int;
    fn read(fd: c_int, buf: *mut c_void, n: usize) -> isize;
    fn flock(fd: c_int, op: c_int) -> c_int;
    fn localtime_r(t: *const c_long, tm: *mut Tm) -> *mut Tm;
    fn renameat2(a: c_int, from: *const c_char, b: c_int, to: *const c_char, flags: c_uint)
        -> c_int;
    fn syncfs(fd: c_int) -> c_int;
    fn getuid() -> c_uint;
}

const POLLIN: i16 = 1;
const POLLHUP: i16 = 0x10;
const POLLERR: i16 = 0x8;
const SOL_SOCKET: c_int = 1;
const SCM_RIGHTS: c_int = 1;
const MSG_NOSIGNAL: c_int = 0x4000;
const MSG_CMSG_CLOEXEC: c_int = 0x4000_0000;
const O_CLOEXEC: c_int = 0o2000000;
const O_NONBLOCK: c_int = 0o4000;

pub fn uid() -> u32 {
    unsafe { getuid() }
}

/// Send bytes and, with the first of them, some file descriptors.
pub fn send(sock: &UnixStream, data: &[u8], fds: &[RawFd]) -> io::Result<()> {
    // cmsghdr: size_t len, int level, int type, then the descriptors.
    let mut control = [0u64; 8];
    let mut done = 0;
    while done < data.len() {
        let mut iov = IoVec {
            base: data[done..].as_ptr() as *mut c_void,
            len: data.len() - done,
        };
        let mut msg = MsgHdr {
            name: std::ptr::null_mut(),
            namelen: 0,
            iov: &mut iov,
            iovlen: 1,
            control: std::ptr::null_mut(),
            controllen: 0,
            flags: 0,
        };
        if done == 0 && !fds.is_empty() {
            assert!(fds.len() <= 8);
            control[0] = (16 + 4 * fds.len()) as u64;
            let p = control.as_mut_ptr() as *mut u8;
            unsafe {
                *(p.add(8) as *mut c_int) = SOL_SOCKET;
                *(p.add(12) as *mut c_int) = SCM_RIGHTS;
                std::ptr::copy_nonoverlapping(fds.as_ptr(), p.add(16) as *mut RawFd, fds.len());
            }
            msg.control = p as *mut c_void;
            msg.controllen = (16 + 4 * fds.len() + 7) & !7;
        }
        let n = unsafe { sendmsg(sock.as_raw_fd(), &msg, MSG_NOSIGNAL) };
        if n < 0 {
            let e = io::Error::last_os_error();
            if e.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            return Err(e);
        }
        done += n as usize;
    }
    Ok(())
}

/// Receive bytes; descriptors that come with them are added to `fds`.
pub fn recv(sock: &UnixStream, buf: &mut [u8], fds: &mut Vec<OwnedFd>) -> io::Result<usize> {
    let mut control = [0u64; 32];
    let mut iov = IoVec {
        base: buf.as_mut_ptr() as *mut c_void,
        len: buf.len(),
    };
    let mut msg = MsgHdr {
        name: std::ptr::null_mut(),
        namelen: 0,
        iov: &mut iov,
        iovlen: 1,
        control: control.as_mut_ptr() as *mut c_void,
        controllen: std::mem::size_of_val(&control),
        flags: 0,
    };
    let n = unsafe { recvmsg(sock.as_raw_fd(), &mut msg, MSG_CMSG_CLOEXEC) };
    if n < 0 {
        return Err(io::Error::last_os_error());
    }
    let base = control.as_ptr() as *const u8;
    let mut off = 0;
    while off + 16 <= msg.controllen {
        unsafe {
            let len = *(base.add(off) as *const usize);
            if len < 16 {
                break;
            }
            let level = *(base.add(off + 8) as *const c_int);
            let kind = *(base.add(off + 12) as *const c_int);
            if level == SOL_SOCKET && kind == SCM_RIGHTS {
                for i in 0..(len - 16) / 4 {
                    let fd = *(base.add(off + 16 + 4 * i) as *const RawFd);
                    fds.push(OwnedFd::from_raw_fd(fd));
                }
            }
            off += (len + 7) & !7;
        }
    }
    Ok(n as usize)
}

/// Wait until one of the descriptors has something to read.
pub fn wait_readable(fds: &[RawFd], timeout_ms: i32) -> Vec<bool> {
    let mut p: Vec<PollFd> = fds
        .iter()
        .map(|&fd| PollFd {
            fd,
            events: POLLIN,
            revents: 0,
        })
        .collect();
    let n = unsafe { poll(p.as_mut_ptr(), p.len() as u64, timeout_ms) };
    p.iter()
        .map(|f| n > 0 && f.revents & (POLLIN | POLLHUP | POLLERR) != 0)
        .collect()
}

/// A shared memory area that the compositor can also map.
pub struct Shm {
    pub fd: OwnedFd,
    ptr: *mut u32,
    pub len: usize,
}

impl Shm {
    pub fn new(len: usize) -> io::Result<Shm> {
        const MFD_CLOEXEC: c_uint = 1;
        let name = b"kosmos-explorer\0";
        let fd = unsafe { memfd_create(name.as_ptr() as *const c_char, MFD_CLOEXEC) };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        let fd = unsafe { OwnedFd::from_raw_fd(fd) };
        if unsafe { ftruncate(fd.as_raw_fd(), len as i64) } < 0 {
            return Err(io::Error::last_os_error());
        }
        // PROT_READ | PROT_WRITE, MAP_SHARED
        let ptr = unsafe { mmap(std::ptr::null_mut(), len, 3, 1, fd.as_raw_fd(), 0) };
        if ptr as isize == -1 {
            return Err(io::Error::last_os_error());
        }
        Ok(Shm {
            fd,
            ptr: ptr as *mut u32,
            len,
        })
    }

    pub fn pixels(&mut self) -> &mut [u32] {
        unsafe { std::slice::from_raw_parts_mut(self.ptr, self.len / 4) }
    }
}

impl Drop for Shm {
    fn drop(&mut self) {
        unsafe {
            munmap(self.ptr as *mut c_void, self.len);
        }
    }
}

/// A read end that does not block, and a write end.
pub fn pipe() -> io::Result<(OwnedFd, OwnedFd)> {
    let mut fds = [0 as c_int; 2];
    if unsafe { pipe2(fds.as_mut_ptr(), O_CLOEXEC) } < 0 {
        return Err(io::Error::last_os_error());
    }
    unsafe { Ok((OwnedFd::from_raw_fd(fds[0]), OwnedFd::from_raw_fd(fds[1]))) }
}

fn cstr(path: &Path) -> io::Result<CString> {
    CString::new(path.as_os_str().as_bytes()).map_err(|_| io::ErrorKind::InvalidInput.into())
}

/// Tells when the directory on screen changes.
pub struct Watch {
    pub fd: OwnedFd,
    wd: c_int,
}

impl Watch {
    pub fn new() -> io::Result<Watch> {
        let fd = unsafe { inotify_init1(O_CLOEXEC | O_NONBLOCK) };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(Watch {
            fd: unsafe { OwnedFd::from_raw_fd(fd) },
            wd: -1,
        })
    }

    pub fn set(&mut self, dir: Option<&Path>) {
        // close_write, moved_from, moved_to, create, delete, delete_self, attrib
        const MASK: u32 = 0x8 | 0x40 | 0x80 | 0x100 | 0x200 | 0x400 | 0x4;
        unsafe {
            if self.wd >= 0 {
                inotify_rm_watch(self.fd.as_raw_fd(), self.wd);
                self.wd = -1;
            }
            if let Some(Ok(p)) = dir.map(cstr) {
                self.wd = inotify_add_watch(self.fd.as_raw_fd(), p.as_ptr(), MASK);
            }
        }
    }

    /// Throw away the pending events; true if there were any.
    pub fn drain(&self) -> bool {
        let mut buf = [0u8; 4096];
        let mut any = false;
        loop {
            let n = unsafe {
                read(
                    self.fd.as_raw_fd(),
                    buf.as_mut_ptr() as *mut c_void,
                    buf.len(),
                )
            };
            if n <= 0 {
                return any;
            }
            any = true;
        }
    }
}

/// Take an exclusive lock without waiting; it lasts as long as the file.
pub fn try_lock(file: &std::fs::File) -> bool {
    const LOCK_EX: c_int = 2;
    const LOCK_NB: c_int = 4;
    unsafe { flock(file.as_raw_fd(), LOCK_EX | LOCK_NB) == 0 }
}

/// Wait for an exclusive lock.
pub fn lock(file: &std::fs::File) {
    const LOCK_EX: c_int = 2;
    unsafe {
        flock(file.as_raw_fd(), LOCK_EX);
    }
}

pub struct Date {
    pub year: i32,
    pub month: usize,
    pub day: i32,
    pub hour: i32,
    pub min: i32,
    pub sec: i32,
}

pub fn local_time(secs: i64) -> Date {
    let t = secs as c_long;
    let mut tm: Tm = unsafe { std::mem::zeroed() };
    unsafe {
        localtime_r(&t, &mut tm);
    }
    let _ = (tm.wday, tm.yday, tm.isdst, tm.gmtoff);
    if !tm.zone.is_null() {
        let _ = unsafe { CStr::from_ptr(tm.zone) };
    }
    Date {
        year: tm.year + 1900,
        month: tm.mon as usize % 12,
        day: tm.mday,
        hour: tm.hour,
        min: tm.min,
        sec: tm.sec,
    }
}

/// rename(2) that never replaces what is already there.
pub fn rename_new(from: &Path, to: &Path) -> io::Result<()> {
    const AT_FDCWD: c_int = -100;
    const RENAME_NOREPLACE: c_uint = 1;
    let a = cstr(from)?;
    let b = cstr(to)?;
    if unsafe { renameat2(AT_FDCWD, a.as_ptr(), AT_FDCWD, b.as_ptr(), RENAME_NOREPLACE) } == 0 {
        return Ok(());
    }
    let e = io::Error::last_os_error();
    // EINVAL: the file system does not know the flag.
    if e.raw_os_error() == Some(22) && !to.starts_with(from) {
        if to.symlink_metadata().is_ok() {
            return Err(io::ErrorKind::AlreadyExists.into());
        }
        return std::fs::rename(from, to);
    }
    Err(e)
}

/// Seconds since the computer started, suspended time included.
pub fn since_boot() -> i64 {
    #[repr(C)]
    struct Time {
        sec: c_long,
        nsec: c_long,
    }
    extern "C" {
        fn clock_gettime(id: c_int, t: *mut Time) -> c_int;
    }
    const CLOCK_BOOTTIME: c_int = 7;
    let mut t = Time { sec: 0, nsec: 0 };
    unsafe {
        clock_gettime(CLOCK_BOOTTIME, &mut t);
    }
    t.sec as i64
}

/// Write to the disk all that is pending on the file system of `dir`.
pub fn sync_fs(dir: &Path) -> io::Result<()> {
    let f = std::fs::File::open(dir)?;
    if unsafe { syncfs(f.as_raw_fd()) } < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}
