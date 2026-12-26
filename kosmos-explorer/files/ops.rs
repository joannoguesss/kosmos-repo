//! Copying, moving and deleting. Nothing here replaces or removes a file
//! unless it was asked to, and a copy only gets its name once complete.

use crate::{files, sys, trash};
use std::collections::HashSet;
use std::ffi::{OsStr, OsString};
use std::fs;
use std::io::{self, ErrorKind, Read, Write};
use std::os::unix::ffi::{OsStrExt, OsStringExt};
use std::os::unix::fs::{symlink, MetadataExt, OpenOptionsExt, PermissionsExt};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Action {
    Copy,
    Move,
    Trash,
    Delete,
    Restore,
    NewFolder,
    NewFile,
    Rename,
}

#[derive(Clone, Debug)]
pub struct Item {
    pub src: PathBuf,
    pub dst: PathBuf,
    /// What is at `dst` has to make way.
    pub replace: bool,
}

#[derive(Clone, Debug)]
pub struct Job {
    pub action: Action,
    pub items: Vec<Item>,
    /// Do it as the administrator.
    pub doas: bool,
}

#[derive(Default)]
pub struct Report {
    /// Items that need permissions we do not have.
    pub denied: Vec<Item>,
    pub errors: Vec<String>,
}

fn show(p: &Path) -> String {
    p.to_string_lossy().into_owned()
}

/// Directories that Kosmos Explorer never deletes or moves, not even with
/// doas: without them the system does not start.
pub fn protected(path: &Path) -> bool {
    const SYSTEM: [&str; 24] = [
        "/", "/bin", "/boot", "/boot/efi", "/boot/grub", "/dev", "/etc", "/home", "/lib", "/lib64",
        "/media", "/mnt", "/opt", "/proc", "/root", "/run", "/sbin", "/srv", "/sys", "/usr",
        "/usr/bin", "/usr/lib", "/usr/sbin", "/var",
    ];
    // Where its directory really is, without following the last name.
    let real = match (path.parent(), path.file_name()) {
        (Some(d), Some(n)) => fs::canonicalize(d).map_or_else(|_| path.to_path_buf(), |d| d.join(n)),
        _ => path.to_path_buf(),
    };
    let home = files::home();
    [path, real.as_path()].iter().any(|p| {
        SYSTEM.iter().any(|s| *p == Path::new(s))
            || home.starts_with(p)
            || trash::dir().starts_with(p)
            // Without these two the trash cannot empty itself.
            || *p == trash::dir().join("files")
            || *p == trash::dir().join("info")
    })
}

/// `inner` is `outer` or something inside it, links resolved.
pub fn inside(inner: &Path, outer: &Path) -> bool {
    let Ok(o) = fs::symlink_metadata(outer) else {
        return false;
    };
    if o.file_type().is_symlink() {
        return inner == outer;
    }
    // By identity, so that no link or mount can hide it.
    let mut at = Some(fs::canonicalize(inner).unwrap_or_else(|_| inner.to_path_buf()));
    while let Some(p) = at {
        if fs::metadata(&p).is_ok_and(|m| m.dev() == o.dev() && m.ino() == o.ino()) {
            return true;
        }
        at = p.parent().map(Path::to_path_buf);
    }
    inner.starts_with(outer)
}

/// Where `path` really is, without following its last name.
fn real(path: &Path) -> PathBuf {
    match (path.parent(), path.file_name()) {
        (Some(d), Some(n)) => fs::canonicalize(d).map_or_else(|_| path.to_path_buf(), |d| d.join(n)),
        _ => path.to_path_buf(),
    }
}

/// A path as /proc/self/mountinfo writes it: a space is "\040".
fn unescape(text: &[u8]) -> PathBuf {
    let mut out = Vec::new();
    let mut i = 0;
    while i < text.len() {
        let code = text.get(i + 1..i + 4).filter(|_| text[i] == b'\\').and_then(|d| {
            u8::from_str_radix(std::str::from_utf8(d).ok()?, 8).ok()
        });
        match code {
            Some(c) => {
                out.push(c);
                i += 4;
            }
            None => {
                out.push(text[i]);
                i += 1;
            }
        }
    }
    PathBuf::from(OsString::from_vec(out))
}

/// Whether something is mounted on `path` or anywhere inside it. Deleting
/// there would delete what is mounted: another disk, or through a bind
/// mount the very folder it shows, which the device number does not tell.
pub fn mounted_within(path: &Path) -> bool {
    let path = real(path);
    // Without /proc there is no telling: the device check still stands.
    let table = fs::read("/proc/self/mountinfo").unwrap_or_default();
    table
        .split(|&b| b == b'\n')
        .filter_map(|line| line.split(|&b| b == b' ').nth(4))
        .any(|at| unescape(at).starts_with(&path))
}

fn mounted(path: &Path) -> io::Error {
    io::Error::other(format!(
        "something is mounted on or inside {}: eject or unmount it first",
        show(path)
    ))
}

/// Delete a file or a whole directory. Links are removed, not followed,
/// and nothing is touched if something is mounted inside.
pub fn remove_all(path: &Path) -> io::Result<()> {
    let meta = fs::symlink_metadata(path)?;
    if mounted_within(path) {
        return Err(mounted(path));
    }
    remove_on(path, &meta, meta.dev())
}

fn remove_on(path: &Path, meta: &fs::Metadata, dev: u64) -> io::Result<()> {
    if !meta.is_dir() {
        return fs::remove_file(path);
    }
    if meta.dev() != dev {
        return Err(io::Error::other(format!(
            "another disk is mounted on {}",
            show(path)
        )));
    }
    let entries: Vec<_> = fs::read_dir(path)?.collect::<io::Result<_>>()?;
    if !entries.is_empty() && meta.mode() & 0o200 == 0 && meta.uid() == sys::uid() {
        // Our own write protected directory.
        fs::set_permissions(path, fs::Permissions::from_mode(meta.mode() | 0o700))?;
    }
    for e in entries {
        let p = e.path();
        let m = fs::symlink_metadata(&p)?;
        remove_on(&p, &m, dev)?;
    }
    fs::remove_dir(path)
}

fn check(cancel: &AtomicBool) -> io::Result<()> {
    if cancel.load(Ordering::Relaxed) {
        return Err(io::Error::other("cancelled"));
    }
    Ok(())
}

/// What was copied, as it was then, so that a move deletes nothing else.
struct Seen {
    path: PathBuf,
    dir: bool,
    stamp: (u64, u64, i64, i64),
}

/// Not the inode: on a FAT stick it can be another one a moment later.
fn stamp(m: &fs::Metadata) -> (u64, u64, i64, i64) {
    (m.dev(), m.len(), m.mtime(), m.mtime_nsec())
}

/// Copy `from` to `to`, which must not exist.
fn copy_into(
    from: &Path,
    to: &Path,
    cancel: &AtomicBool,
    seen: &mut Vec<Seen>,
) -> io::Result<()> {
    check(cancel)?;
    let meta = fs::symlink_metadata(from)?;
    let kind = meta.file_type();
    seen.push(Seen {
        path: from.to_path_buf(),
        dir: kind.is_dir(),
        stamp: stamp(&meta),
    });
    if kind.is_symlink() {
        return symlink(fs::read_link(from)?, to);
    }
    if kind.is_dir() {
        fs::create_dir(to)?;
        for e in fs::read_dir(from)? {
            let e = e?;
            copy_into(&e.path(), &to.join(e.file_name()), cancel, seen)?;
        }
    } else if kind.is_file() {
        let mut input = fs::File::open(from)?;
        let mut output = fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(to)?;
        let mut buf = vec![0u8; 1 << 20];
        loop {
            check(cancel)?;
            let n = input.read(&mut buf)?;
            if n == 0 {
                break;
            }
            output.write_all(&buf[..n])?;
        }
        if let Ok(t) = meta.modified() {
            let _ = output.set_times(fs::FileTimes::new().set_modified(t));
        }
    } else {
        return Err(io::Error::other(format!(
            "{} is a pipe or a device, not copied",
            show(from)
        )));
    }
    // FAT has no permissions: that is not an error.
    let _ = fs::set_permissions(to, fs::Permissions::from_mode(meta.mode() & 0o7777));
    if kind.is_dir() {
        if let (Ok(t), Ok(d)) = (meta.modified(), fs::File::open(to)) {
            let _ = d.set_times(fs::FileTimes::new().set_modified(t));
        }
    }
    Ok(())
}

/// Where a copy is made before it gets its name.
fn part(dst: &Path) -> PathBuf {
    let mut name = OsString::from(format!(".kx-{}-", std::process::id()));
    let base = dst.file_name().unwrap_or(OsStr::new("x"));
    // Names have a limit of 255 bytes.
    if base.len() < 200 {
        name.push(base);
    }
    dst.with_file_name(name)
}

/// Where the old thing waits while the new one takes its name. A name that
/// can be seen: if something goes wrong it is there to be found.
fn aside(dst: &Path) -> PathBuf {
    let base = dst.file_name().unwrap_or(OsStr::new("x")).as_bytes();
    // Room for the mark in a name of 255 bytes.
    let base = &base[..base.len().min(230)];
    let mut n = 1;
    loop {
        let mut name = base.to_vec();
        if n == 1 {
            name.extend_from_slice(b" (old)");
        } else {
            name.extend_from_slice(format!(" (old {n})").as_bytes());
        }
        let path = dst.with_file_name(OsString::from_vec(name));
        if path.symlink_metadata().is_err() {
            return path;
        }
        n += 1;
    }
}

/// What was replaced: to the trash if it can go there.
fn discard(old: &Path, original: &Path, root: bool) -> io::Result<()> {
    if trash::can_hold(old) {
        trash::put_as(old, original, root)
    } else if root {
        command(&["rm", "-rf", "--one-file-system"], &[old])
    } else {
        remove_all(old)
    }
}

/// Give the name `item.dst` to something new, with `place`. What had that
/// name waits aside and is only discarded once the new thing is there; if
/// that fails it gets its name back.
fn put_in_place(item: &Item, root: bool, place: impl FnOnce() -> io::Result<()>) -> io::Result<()> {
    if !item.replace || item.dst.symlink_metadata().is_err() {
        return place();
    }
    if protected(&item.dst) {
        return Err(io::Error::other(format!("{} is not touched", show(&item.dst))));
    }
    if mounted_within(&item.dst) {
        return Err(mounted(&item.dst));
    }
    let rename = |from: &Path, to: &Path| {
        if root {
            doas_move(from, to)
        } else {
            sys::rename_new(from, to)
        }
    };
    let old = aside(&item.dst);
    rename(&item.dst, &old)?;
    let kept = |e: io::Error| {
        let name = old.file_name().unwrap_or_default().to_string_lossy();
        io::Error::other(format!("{e}; what was there is now called \"{name}\""))
    };
    match place() {
        Ok(()) => discard(&old, &item.dst, root).map_err(kept),
        Err(e) if item.dst.symlink_metadata().is_err() => {
            rename(&old, &item.dst).map_err(kept)?;
            Err(e)
        }
        // Something half done is there: keep both.
        Err(e) => Err(kept(e)),
    }
}

/// Copy, without the final name appearing until all is there.
fn copy(item: &Item, cancel: &AtomicBool, seen: &mut Vec<Seen>) -> io::Result<()> {
    if !item.replace && item.dst.symlink_metadata().is_ok() {
        return Err(ErrorKind::AlreadyExists.into());
    }
    let temp = part(&item.dst);
    if temp.symlink_metadata().is_ok() {
        remove_all(&temp)?;
    }
    let done = copy_into(&item.src, &temp, cancel, seen)
        .and_then(|()| put_in_place(item, false, || sys::rename_new(&temp, &item.dst)));
    if done.is_err() && temp.symlink_metadata().is_ok() {
        let _ = remove_all(&temp);
    }
    done
}

fn partly(why: &str) -> io::Error {
    // Never "permission denied": that would offer to move it again as root,
    // over the copy that is now the only complete one.
    io::Error::other(format!("copied, but {why}"))
}

/// The end of a move to another disk: delete what was copied, as long as it
/// is still what was copied.
fn remove_copied(seen: &[Seen]) -> io::Result<()> {
    // Our own write protected directories.
    for s in seen.iter().filter(|s| s.dir) {
        if let Ok(m) = fs::symlink_metadata(&s.path) {
            if m.mode() & 0o200 == 0 && m.uid() == sys::uid() {
                let mode = fs::Permissions::from_mode(m.mode() | 0o700);
                let _ = fs::set_permissions(&s.path, mode);
            }
        }
    }
    let mut left = false;
    // What is inside a directory comes after it: delete backwards.
    for s in seen.iter().rev() {
        let gone = match fs::symlink_metadata(&s.path) {
            // Its time changes as it is emptied; new files keep it alive.
            Ok(m) if s.dir && m.is_dir() && m.dev() == s.stamp.0 => {
                fs::remove_dir(&s.path).is_ok()
            }
            Ok(m) if !s.dir && stamp(&m) == s.stamp => fs::remove_file(&s.path).is_ok(),
            Ok(_) => false,
            Err(e) => e.kind() == ErrorKind::NotFound,
        };
        left |= !gone;
    }
    if left {
        return Err(partly(
            "some of the original stays: it changed meanwhile or cannot be removed",
        ));
    }
    Ok(())
}

fn movement(item: &Item, cancel: &AtomicBool) -> io::Result<()> {
    let from = fs::symlink_metadata(&item.src)?;
    let dir = item.dst.parent().ok_or(ErrorKind::InvalidInput)?;
    if from.dev() == fs::metadata(dir)?.dev() {
        match put_in_place(item, false, || sys::rename_new(&item.src, &item.dst)) {
            // EXDEV: two mounts of the same disk.
            Err(e) if e.raw_os_error() == Some(18) => {}
            other => return other,
        }
    }
    let mut seen = Vec::new();
    copy(item, cancel, &mut seen)?;
    // Only when the copy is safely on the other disk.
    sys::sync_fs(dir).map_err(|e| partly(&format!("the disk did not confirm it: {e}")))?;
    remove_copied(&seen)
}

fn native(action: Action, item: &Item, cancel: &AtomicBool) -> io::Result<()> {
    match action {
        Action::Copy => copy(item, cancel, &mut Vec::new()),
        Action::Move | Action::Rename => movement(item, cancel),
        Action::Trash => trash::put(&item.src, false),
        Action::Delete => remove_all(&item.src),
        Action::Restore => trash::restore(item, false),
        Action::NewFolder => fs::create_dir(&item.dst),
        // Empty, and never over something that is there.
        Action::NewFile => fs::File::options()
            .write(true)
            .create_new(true)
            .open(&item.dst)
            .map(drop),
    }
}

/// Run a command as root. Without "nopass" in doas.conf, a terminal opens
/// to ask for the password.
pub fn doas(args: &[&OsStr]) -> io::Result<()> {
    let free = Command::new("doas")
        .args(["-n", "true"])
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .status()?
        .success();
    let mut c = if free {
        let mut c = Command::new("doas");
        c.arg("-n");
        c
    } else {
        let mut c = Command::new("foot");
        c.args(["-e", "doas"]);
        c
    };
    let out = c.args(args).stdin(Stdio::null()).output()?;
    if out.status.success() {
        return Ok(());
    }
    let text = String::from_utf8_lossy(&out.stderr).trim().to_string();
    Err(io::Error::other(if text.is_empty() {
        "doas did not do it".to_string()
    } else {
        text
    }))
}

fn command(parts: &[&str], paths: &[&Path]) -> io::Result<()> {
    let mut args: Vec<&OsStr> = parts.iter().map(OsStr::new).collect();
    // After "--" a name that starts with "-" is not an option.
    args.push(OsStr::new("--"));
    args.extend(paths.iter().map(|p| p.as_os_str()));
    doas(&args)
}

/// mv as root that never overwrites.
pub fn doas_move(src: &Path, dst: &Path) -> io::Result<()> {
    command(&["mv", "--update=none-fail", "-T"], &[src, dst])
}

/// Everything under a path as it can be seen without root, with sizes and
/// times: two of these differ if something was changed in between.
fn snapshot(path: &Path) -> Vec<(PathBuf, u64, [i64; 4])> {
    fn look(path: &Path, out: &mut Vec<(PathBuf, u64, [i64; 4])>) {
        let Ok(m) = fs::symlink_metadata(path) else {
            return;
        };
        let times = [m.mtime(), m.mtime_nsec(), m.ctime(), m.ctime_nsec()];
        out.push((path.to_path_buf(), m.len(), times));
        if !m.is_dir() {
            return;
        }
        if let Ok(entries) = fs::read_dir(path) {
            let mut inside: Vec<PathBuf> = entries.flatten().map(|e| e.path()).collect();
            inside.sort();
            for p in inside {
                look(&p, out);
            }
        }
    }
    let mut out = Vec::new();
    look(path, &mut out);
    out
}

/// Copy or move as root. A copy gets its name once it is complete, and a
/// move to another disk deletes the original only after that.
fn root_transfer(action: Action, item: &Item) -> io::Result<()> {
    if !item.replace && item.dst.symlink_metadata().is_ok() {
        return Err(ErrorKind::AlreadyExists.into());
    }
    let dir = item.dst.parent().ok_or(ErrorKind::InvalidInput)?;
    let moving = action != Action::Copy;
    let from = item.src.symlink_metadata().map(|m| m.dev());
    let to = fs::metadata(dir).map(|m| m.dev());
    if moving && matches!((&from, &to), (Ok(a), Ok(b)) if a == b) {
        return put_in_place(item, true, || doas_move(&item.src, &item.dst));
    }
    let temp = part(&item.dst);
    // How the original is before the copy, to know it is still the same.
    let before = if moving { snapshot(&item.src) } else { Vec::new() };
    let clear = || command(&["rm", "-rf", "--one-file-system"], &[&temp]);
    let copy = |keep: &str| {
        clear()?;
        command(&["cp", "-dR", keep, "-T"], &[&item.src, &temp])
    };
    // Without ownership what root copies belongs to root, which is right for
    // a copy. A move keeps the owner where the disk can.
    let plain = "--preserve=mode,timestamps";
    let copied = if moving {
        copy("--preserve=mode,timestamps,ownership").or_else(|_| copy(plain))
    } else {
        copy(plain)
    };
    let done = copied.and_then(|()| put_in_place(item, true, || doas_move(&temp, &item.dst)));
    if let Err(e) = done {
        let _ = clear();
        return Err(e);
    }
    if moving {
        let kept = |e: io::Error| partly(&format!("the original is still there: {e}"));
        command(&["sync", "-f"], &[dir]).map_err(kept)?;
        // Looked at last: the sync to a slow stick can take minutes.
        if snapshot(&item.src) != before {
            return Err(partly("the original stays: it changed meanwhile"));
        }
        command(&["rm", "-rf", "--one-file-system"], &[&item.src]).map_err(kept)?;
    }
    Ok(())
}

fn as_root(action: Action, item: &Item) -> io::Result<()> {
    match action {
        Action::Copy | Action::Move | Action::Rename => root_transfer(action, item),
        Action::Trash => trash::put(&item.src, true),
        Action::Delete => command(&["rm", "-rf", "--one-file-system"], &[&item.src]),
        Action::Restore => trash::restore(item, true),
        Action::NewFolder => command(&["mkdir"], &[&item.dst]),
        // "set -C" makes the shell refuse to write over a file.
        Action::NewFile => doas(&[
            OsStr::new("sh"),
            OsStr::new("-c"),
            OsStr::new("set -C; : > \"$1\""),
            OsStr::new("sh"),
            item.dst.as_os_str(),
        ]),
    }
}

/// Reasons not to even try.
fn refuse(action: Action, item: &Item) -> Option<String> {
    let changes_source = matches!(
        action,
        Action::Move | Action::Rename | Action::Trash | Action::Delete
    );
    if changes_source && protected(&item.src) {
        return Some(format!(
            "{} is not deleted or moved: it is the system's or your home",
            show(&item.src)
        ));
    }
    if changes_source && mounted_within(&item.src) {
        return Some(mounted(&item.src).to_string());
    }
    if matches!(action, Action::Copy | Action::Move) {
        let dir = item.dst.parent().unwrap_or(Path::new("/"));
        let is_dir = item.src.symlink_metadata().is_ok_and(|m| m.is_dir());
        if is_dir && inside(dir, &item.src) {
            return Some(format!("{} can't go inside itself", show(&item.src)));
        }
        if item.replace && inside(&item.src, &item.dst) {
            return Some(format!(
                "{} is inside what it would replace",
                show(&item.src)
            ));
        }
    }
    None
}

/// Where things in the trash go back to: never on top of what is there now,
/// nor two of them to the same name. `back` holds (in the trash, original).
pub fn restore_items(back: Vec<(PathBuf, PathBuf)>) -> Vec<Item> {
    let mut taken = HashSet::new();
    back.into_iter()
        .map(|(src, original)| {
            let mut dst = original;
            if dst.symlink_metadata().is_ok() || taken.contains(&dst) {
                if let (Some(d), Some(n)) = (dst.parent(), dst.file_name()) {
                    dst = files::free_name(d, n, src.is_dir(), &taken);
                }
            }
            taken.insert(dst.clone());
            Item {
                src,
                dst,
                replace: false,
            }
        })
        .collect()
}

pub fn run(job: &Job, cancel: &AtomicBool, mut progress: impl FnMut(usize, &Path)) -> Report {
    let mut report = Report::default();
    // What this job has put somewhere: a second thing of the same name (one
    // from another program's clipboard, or "A" and "a" on a FAT stick) must
    // not replace it.
    let mut written: Vec<PathBuf> = Vec::new();
    let id = |p: &Path| p.symlink_metadata().ok().map(|m| (m.dev(), m.ino()));
    for (i, item) in job.items.iter().enumerate() {
        if check(cancel).is_err() {
            break;
        }
        let what = if item.src.as_os_str().is_empty() {
            &item.dst
        } else {
            &item.src
        };
        progress(i, what);
        if let Some(why) = refuse(job.action, item) {
            report.errors.push(why);
            continue;
        }
        // Both are looked at now: two names of one file give one inode.
        if item.replace
            && id(&item.dst).is_some_and(|d| written.iter().any(|w| id(w) == Some(d)))
        {
            report.errors.push(format!("{}: already exists", show(what)));
            continue;
        }
        let result = if job.doas {
            as_root(job.action, item)
        } else {
            native(job.action, item, cancel)
        };
        match result {
            Ok(()) => written.push(item.dst.clone()),
            Err(e) if e.kind() == ErrorKind::PermissionDenied && !job.doas => {
                report.denied.push(item.clone())
            }
            Err(e) => {
                let why = match e.kind() {
                    ErrorKind::AlreadyExists => "already exists".to_string(),
                    ErrorKind::NotFound => "it is gone".to_string(),
                    ErrorKind::StorageFull => "no space left".to_string(),
                    ErrorKind::ReadOnlyFilesystem => "the disk is read-only".to_string(),
                    _ => e.to_string(),
                };
                report.errors.push(format!("{}: {why}", show(what)));
            }
        }
    }
    report
}

#[cfg(test)]
mod tests {
    use super::*;

    fn scratch(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("kx-test-{}-{name}", std::process::id()));
        let _ = remove_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    fn job(action: Action, src: PathBuf, dst: PathBuf) -> Job {
        Job {
            action,
            items: vec![Item {
                src,
                dst,
                replace: false,
            }],
            doas: false,
        }
    }

    fn go(job: &Job) -> Report {
        run(job, &AtomicBool::new(false), |_, _| {})
    }

    #[test]
    fn copies_a_tree_with_links_and_modes() {
        let d = scratch("copy");
        fs::create_dir_all(d.join("a/sub")).unwrap();
        fs::write(d.join("a/sub/f"), b"hello").unwrap();
        fs::set_permissions(d.join("a/sub/f"), fs::Permissions::from_mode(0o750)).unwrap();
        symlink("/nowhere", d.join("a/link")).unwrap();
        let r = go(&job(Action::Copy, d.join("a"), d.join("b")));
        assert!(r.errors.is_empty() && r.denied.is_empty(), "{:?}", r.errors);
        assert_eq!(fs::read(d.join("b/sub/f")).unwrap(), b"hello");
        assert_eq!(fs::metadata(d.join("b/sub/f")).unwrap().mode() & 0o777, 0o750);
        assert_eq!(fs::read_link(d.join("b/link")).unwrap(), Path::new("/nowhere"));
        assert!(d.join("a/sub/f").exists());
        remove_all(&d).unwrap();
    }

    #[test]
    fn never_overwrites_nor_recurses_into_itself() {
        let d = scratch("guard");
        fs::write(d.join("x"), b"new").unwrap();
        fs::write(d.join("y"), b"old").unwrap();
        for action in [Action::Copy, Action::Move] {
            let r = go(&job(action, d.join("x"), d.join("y")));
            assert_eq!(r.errors.len(), 1);
            assert_eq!(fs::read(d.join("y")).unwrap(), b"old");
            assert!(d.join("x").exists());
        }
        fs::create_dir_all(d.join("dir/sub")).unwrap();
        symlink(d.join("dir"), d.join("door")).unwrap();
        for to in ["dir/sub/dir", "door/dir"] {
            let r = go(&job(Action::Copy, d.join("dir"), d.join(to)));
            assert_eq!(r.errors.len(), 1, "{to}");
        }
        assert_eq!(fs::read_dir(d.join("dir/sub")).unwrap().count(), 0);
        remove_all(&d).unwrap();
    }

    #[test]
    fn a_cancelled_copy_leaves_nothing() {
        let d = scratch("cancel");
        fs::write(d.join("x"), vec![1u8; 4096]).unwrap();
        let r = run(&job(Action::Copy, d.join("x"), d.join("y")), &AtomicBool::new(true), |_, _| {});
        assert!(r.errors.is_empty());
        assert_eq!(fs::read_dir(&d).unwrap().count(), 1);
        remove_all(&d).unwrap();
    }

    #[test]
    fn a_move_deletes_only_what_it_copied() {
        let d = scratch("changed");
        fs::create_dir_all(d.join("from/sub")).unwrap();
        fs::write(d.join("from/kept"), b"one").unwrap();
        fs::write(d.join("from/sub/moved"), b"two").unwrap();
        let mut seen = Vec::new();
        let go_on = AtomicBool::new(false);
        copy_into(&d.join("from"), &d.join("to"), &go_on, &mut seen).unwrap();
        // While the disk was being written, something went on working there.
        fs::write(d.join("from/kept"), b"one, and more").unwrap();
        fs::write(d.join("from/sub/late"), b"three").unwrap();
        assert!(remove_copied(&seen).is_err());
        assert_eq!(fs::read(d.join("from/kept")).unwrap(), b"one, and more");
        assert_eq!(fs::read(d.join("from/sub/late")).unwrap(), b"three");
        assert!(!d.join("from/sub/moved").exists());
        remove_all(&d).unwrap();
    }

    #[test]
    fn a_snapshot_shows_what_changed() {
        let d = scratch("snapshot");
        fs::create_dir_all(d.join("sub")).unwrap();
        fs::write(d.join("sub/f"), b"one").unwrap();
        let before = snapshot(&d);
        assert_eq!(snapshot(&d), before);
        // Reading, which the copy does, is no change.
        fs::read(d.join("sub/f")).unwrap();
        assert_eq!(snapshot(&d), before);
        fs::write(d.join("sub/f"), b"one, and more").unwrap();
        assert_ne!(snapshot(&d), before);
        let again = snapshot(&d);
        fs::write(d.join("sub/late"), b"two").unwrap();
        assert_ne!(snapshot(&d), again);
        remove_all(&d).unwrap();
    }

    #[test]
    fn delete_does_not_follow_links() {
        let d = scratch("delete");
        fs::create_dir_all(d.join("keep")).unwrap();
        fs::write(d.join("keep/f"), b"x").unwrap();
        fs::create_dir_all(d.join("gone")).unwrap();
        symlink(d.join("keep"), d.join("gone/door")).unwrap();
        remove_all(&d.join("gone")).unwrap();
        assert!(d.join("keep/f").exists());
        remove_all(&d).unwrap();
    }

    #[test]
    fn system_directories_are_protected() {
        for p in ["/", "/usr", "/etc", "/home", "/usr/lib"] {
            assert!(protected(Path::new(p)), "{p}");
        }
        assert!(protected(&files::home()));
        assert!(!protected(Path::new("/etc/hosts")));
        assert!(!protected(&files::home().join("notes")));
    }
}
