//! The trash: what is thrown here is deleted for good after 30 minutes.
//! The layout is the one of freedesktop.org, plus the time in seconds.

use crate::{files, ops, sys};
use std::ffi::{OsStr, OsString};
use std::fs;
use std::io::{self, ErrorKind, Write};
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::{DirBuilderExt, MetadataExt};
use std::path::{Path, PathBuf};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

pub const LIFETIME: i64 = 30 * 60;
const KEY: &str = "X-Kosmos-Deleted=";

pub fn now() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |d| d.as_secs() as i64)
}

pub fn dir() -> PathBuf {
    std::env::var_os("XDG_DATA_HOME")
        .map(PathBuf::from)
        .filter(|p| p.is_absolute())
        .unwrap_or_else(|| files::home().join(".local/share"))
        .join("Trash")
}

fn make_dirs() -> io::Result<()> {
    for sub in ["files", "info"] {
        fs::DirBuilder::new()
            .recursive(true)
            .mode(0o700)
            .create(dir().join(sub))?;
    }
    Ok(())
}

fn info_path(name: &OsStr) -> PathBuf {
    let mut n = name.to_os_string();
    n.push(".trashinfo");
    dir().join("info").join(n)
}

pub struct Trashed {
    /// The name inside the trash.
    pub name: OsString,
    pub original: PathBuf,
    pub deleted: i64,
}

impl Trashed {
    pub fn path(&self) -> PathBuf {
        dir().join("files").join(&self.name)
    }
}

/// The trash only takes what is on its own disk: moving there must be
/// instant. Anything else is deleted for good, after asking.
pub fn can_hold(path: &Path) -> bool {
    if make_dirs().is_err() {
        return false;
    }
    let (Ok(a), Ok(b)) = (fs::symlink_metadata(path), fs::metadata(dir().join("files"))) else {
        return false;
    };
    a.dev() == b.dev()
}

pub fn put(src: &Path, root: bool) -> io::Result<()> {
    if !can_hold(src) {
        return Err(io::Error::other("this disk has no trash"));
    }
    let base = src.file_name().ok_or(ErrorKind::InvalidInput)?;
    let t = now();
    let d = sys::local_time(t);
    let text = format!(
        "[Trash Info]\nPath={}\nDeletionDate={:04}-{:02}-{:02}T{:02}:{:02}:{:02}\n{KEY}{t}\n",
        files::encode(src),
        d.year,
        d.month + 1,
        d.day,
        d.hour,
        d.min,
        d.sec
    );
    for n in 1..10000 {
        let mut name = base.to_os_string();
        if n > 1 {
            // Keep room for ".trashinfo" in a name of 255 bytes.
            let cut = base.len().min(230);
            name = OsStr::from_bytes(&base.as_bytes()[..cut]).to_os_string();
            name.push(format!(".{n}"));
        } else if base.len() > 240 {
            continue;
        }
        let target = dir().join("files").join(&name);
        if target.symlink_metadata().is_ok() {
            continue;
        }
        // Creating the info file reserves the name.
        let info = info_path(&name);
        let mut f = match fs::OpenOptions::new().write(true).create_new(true).open(&info) {
            Ok(f) => f,
            Err(e) if e.kind() == ErrorKind::AlreadyExists => continue,
            Err(e) => return Err(e),
        };
        let moved = f.write_all(text.as_bytes()).and_then(|()| {
            if root {
                ops::doas_move(src, &target)
            } else {
                sys::rename_new(src, &target)
            }
        });
        if moved.is_err() {
            let _ = fs::remove_file(&info);
        }
        return moved;
    }
    Err(io::Error::other("the trash is full of equal names"))
}

pub fn list() -> Vec<Trashed> {
    let Ok(infos) = fs::read_dir(dir().join("info")) else {
        return Vec::new();
    };
    let mut out = Vec::new();
    for e in infos.flatten() {
        let file = e.file_name();
        let Some(name) = file.as_bytes().strip_suffix(b".trashinfo") else {
            continue;
        };
        // These three would mean the trash itself or its parent.
        if matches!(name, b"" | b"." | b"..") {
            continue;
        }
        let name = OsStr::from_bytes(name).to_os_string();
        let text = fs::read_to_string(e.path()).unwrap_or_default();
        let value = |key: &str| text.lines().find_map(|l| l.strip_prefix(key));
        let Some(original) = value("Path=").map(files::decode) else {
            continue;
        };
        let deleted = value(KEY)
            .and_then(|v| v.parse().ok())
            .or_else(|| e.metadata().ok().map(|m| m.mtime()))
            .unwrap_or_else(now);
        out.push(Trashed {
            name,
            original,
            deleted,
        });
    }
    out
}

/// Taken while something leaves the trash, so that the clock does not
/// delete what is being restored.
fn lock() -> io::Result<fs::File> {
    make_dirs()?;
    let f = fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(dir().join(".lock"))?;
    sys::lock(&f);
    Ok(f)
}

/// Take `item.src`, inside the trash, back to `item.dst`.
pub fn restore(item: &ops::Item, root: bool) -> io::Result<()> {
    let name = item.src.file_name().ok_or(ErrorKind::InvalidInput)?;
    let _held = lock()?;
    if let Some(parent) = item.dst.parent() {
        // The folder it was in may be gone too.
        if parent.symlink_metadata().is_err() {
            fs::create_dir_all(parent)?;
        }
    }
    if root {
        ops::doas_move(&item.src, &item.dst)?;
    } else {
        sys::rename_new(&item.src, &item.dst)?;
    }
    fs::remove_file(info_path(name))
}

/// Delete for good one thing in the trash. What root owned before may
/// need doas.
pub fn purge(t: &Trashed) -> io::Result<()> {
    let _held = lock()?;
    // Under the lock, look again: it may have been restored, and another
    // thing thrown away under the same name.
    if !list()
        .iter()
        .any(|n| n.name == t.name && n.deleted == t.deleted && n.original == t.original)
    {
        return Ok(());
    }
    let path = t.path();
    match ops::remove_all(&path) {
        Ok(()) => {}
        Err(e) if e.kind() == ErrorKind::NotFound && path.symlink_metadata().is_err() => {}
        Err(e) if e.kind() == ErrorKind::PermissionDenied => {
            // Only ever with -n: nobody is there to type a password.
            let ok = std::process::Command::new("doas")
                .args(["-n", "rm", "-rf", "--one-file-system", "--"])
                .arg(&path)
                .stderr(std::process::Stdio::null())
                .status()?
                .success();
            if !ok {
                return Err(e);
            }
        }
        Err(e) => return Err(e),
    }
    fs::remove_file(info_path(&t.name))
}

pub fn expired(t: &Trashed, at: i64) -> bool {
    at - t.deleted >= LIFETIME
}

/// The small program behind: delete what has had its 30 minutes. Only one
/// runs at a time.
pub fn daemon() -> io::Result<()> {
    make_dirs()?;
    let held = fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(dir().join(".daemon"))?;
    if !sys::try_lock(&held) {
        return Ok(());
    }
    loop {
        let mut wait = 20;
        for t in list() {
            if expired(&t, now()) {
                if let Err(e) = purge(&t) {
                    eprintln!("kosmos-explorer: {}: {e}", t.path().display());
                }
            } else {
                wait = wait.min(t.deleted + LIFETIME - now());
            }
        }
        // Short sleeps: the clock that sleep counts stops while the
        // computer is suspended.
        std::thread::sleep(Duration::from_secs(wait.clamp(1, 20) as u64));
    }
}
