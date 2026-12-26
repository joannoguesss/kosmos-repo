//! The trash: what is thrown here is deleted for good after 30 minutes.
//! The layout is the one of freedesktop.org, plus the time in seconds.

use crate::{files, ops, sys};
use std::collections::HashSet;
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
    put_as(src, src, root)
}

/// Throw away `src` as the thing that was at `original`.
pub fn put_as(src: &Path, original: &Path, root: bool) -> io::Result<()> {
    if ops::mounted_within(src) {
        return Err(io::Error::other("something is mounted inside it"));
    }
    if !can_hold(src) {
        return Err(io::Error::other("Blackhole does not reach this disk"));
    }
    let base = original.file_name().ok_or(ErrorKind::InvalidInput)?;
    let t = now();
    let d = sys::local_time(t);
    let text = format!(
        "[Trash Info]\nPath={}\nDeletionDate={:04}-{:02}-{:02}T{:02}:{:02}:{:02}\n{KEY}{t}\n",
        files::encode(original),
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
    Err(io::Error::other("Blackhole is full of equal names"))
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
            if root {
                ops::doas(&["mkdir".as_ref(), "-p".as_ref(), "--".as_ref(), parent.as_os_str()])?;
            } else {
                fs::create_dir_all(parent)?;
            }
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

/// Follows the difference between the clock and the time since start up,
/// which only changes when somebody (NTP, a person) sets the clock. A jump
/// forward must not count as time in the trash.
struct Clock {
    offset: i64,
    /// Jumps the trash does not know about yet.
    owed: Vec<Jump>,
}

struct Jump {
    by: i64,
    /// Thrown away up to here, on the clock of before: to be shifted.
    upto: i64,
    done: HashSet<OsString>,
}

impl Clock {
    fn new(wall: i64, up: i64) -> Clock {
        Clock {
            offset: wall - up,
            owed: Vec::new(),
        }
    }

    /// Look at the clock and bring the trash up to it. While this is false
    /// nothing may be deleted: its time would be counted wrong.
    fn settle(&mut self, wall: i64, up: i64) -> bool {
        let by = wall - up - self.offset;
        if by.abs() >= 60 {
            self.offset = wall - up;
            // A clock set back only makes things wait longer.
            if by > 0 {
                self.owed.push(Jump {
                    by,
                    upto: wall - by,
                    done: HashSet::new(),
                });
            }
        }
        while let Some(j) = self.owed.first_mut() {
            if let Err(e) = shift(j) {
                eprintln!("kosmos-explorer: the clock moved: {e}");
                return false;
            }
            self.owed.remove(0);
        }
        true
    }
}

/// What was thrown away before a jump keeps the minutes it had left.
fn shift(jump: &mut Jump) -> io::Result<()> {
    let _held = lock()?;
    let mut failed = Ok(());
    for t in list() {
        if t.deleted > jump.upto || jump.done.contains(&t.name) {
            continue;
        }
        // One that cannot be written does not stop the others.
        match set_time(&t.name, t.deleted + jump.by) {
            Ok(()) => {
                jump.done.insert(t.name);
            }
            Err(e) => failed = Err(e),
        }
    }
    failed
}

fn set_time(name: &OsStr, deleted: i64) -> io::Result<()> {
    let info = info_path(name);
    let text = fs::read_to_string(&info)?;
    let mut new = String::new();
    for line in text.lines().filter(|l| !l.starts_with(KEY)) {
        new.push_str(line);
        new.push('\n');
    }
    new.push_str(&format!("{KEY}{deleted}\n"));
    // All at once: half a file would lose where the thing was.
    let temp = info.with_extension("new");
    fs::write(&temp, new)?;
    fs::rename(&temp, &info)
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
    let mut clock = Clock::new(now(), sys::since_boot());
    loop {
        let mut wait = 20;
        // With an empty trash too: the next item counts from here.
        if clock.settle(now(), sys::since_boot()) {
            for t in list() {
                // Again before every item: emptying one can take long.
                if !clock.settle(now(), sys::since_boot()) {
                    break;
                }
                if expired(&t, now()) {
                    if let Err(e) = purge(&t) {
                        eprintln!("kosmos-explorer: {}: {e}", t.path().display());
                    }
                } else {
                    wait = wait.min(t.deleted + LIFETIME - now());
                }
            }
        }
        // Short sleeps: the clock that sleep counts stops while the
        // computer is suspended.
        std::thread::sleep(Duration::from_secs(wait.clamp(1, 20) as u64));
    }
}

#[cfg(test)]
mod tests {
    use super::{dir, list, purge, put, Clock};
    use std::fs;
    use std::os::unix::fs::PermissionsExt;
    use std::path::PathBuf;

    #[test]
    fn a_clock_set_back_or_a_suspend_is_no_jump() {
        let mut c = Clock::new(10_000, 100);
        assert!(c.settle(10_020, 120));
        // Suspended for an hour: both went on.
        assert!(c.settle(13_620, 3_720));
        assert_eq!(c.offset, 9_900);
        // Set back.
        assert!(c.settle(10_000, 3_740));
        assert!(c.owed.is_empty());
    }

    #[test]
    #[ignore = "needs the test container: make safety"]
    fn nothing_is_deleted_until_a_jump_of_the_clock_is_written_down() {
        let id = format!("/tmp/kx-shift-{}", std::process::id());
        std::env::set_var("XDG_DATA_HOME", format!("{id}/data"));
        fs::create_dir_all(&id).unwrap();
        let file = PathBuf::from(format!("{id}/f"));
        fs::write(&file, "f").unwrap();
        put(&file, false).unwrap();
        let before = list().pop().unwrap();
        let was = before.deleted;
        // An hour ahead, and the disk does not take the new times.
        let mut c = Clock::new(was + 5, 100);
        let info = dir().join("info");
        fs::set_permissions(&info, fs::Permissions::from_mode(0o500)).unwrap();
        assert!(!c.settle(was + 3_610, 105));
        assert!(!c.settle(was + 3_611, 106));
        fs::set_permissions(&info, fs::Permissions::from_mode(0o700)).unwrap();
        assert!(c.settle(was + 3_612, 107));
        assert!(c.settle(was + 3_613, 108));
        let is = list().pop().unwrap();
        assert_eq!(is.deleted, was + 3_600);
        assert_eq!(is.original, file);
        // What was read before the jump no longer deletes anything.
        purge(&before).unwrap();
        assert!(is.path().exists());
    }
}
