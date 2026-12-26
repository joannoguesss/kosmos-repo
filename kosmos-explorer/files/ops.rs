//! Copying, moving and deleting. Nothing here replaces or removes a file
//! unless it was asked to, and a copy only gets its name once complete.

use crate::{files, sys, trash};
use std::ffi::{OsStr, OsString};
use std::fs;
use std::io::{self, ErrorKind, Read, Write};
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

/// Delete a file or a whole directory. Links are removed, not followed,
/// and it stops at anything mounted inside.
pub fn remove_all(path: &Path) -> io::Result<()> {
    let meta = fs::symlink_metadata(path)?;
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

/// Copy `from` to `to`, which must not exist.
fn copy_into(from: &Path, to: &Path, cancel: &AtomicBool) -> io::Result<()> {
    check(cancel)?;
    let meta = fs::symlink_metadata(from)?;
    let kind = meta.file_type();
    if kind.is_symlink() {
        return symlink(fs::read_link(from)?, to);
    }
    if kind.is_dir() {
        fs::create_dir(to)?;
        for e in fs::read_dir(from)? {
            let e = e?;
            copy_into(&e.path(), &to.join(e.file_name()), cancel)?;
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

/// Put aside what is at `path`: to the trash if it can go there.
fn make_way(path: &Path) -> io::Result<()> {
    if protected(path) {
        return Err(io::Error::other(format!("{} is not touched", show(path))));
    }
    if trash::can_hold(path) {
        trash::put(path, false)
    } else {
        remove_all(path)
    }
}

/// Copy, without the final name appearing until all is there.
fn copy(item: &Item, cancel: &AtomicBool) -> io::Result<()> {
    if !item.replace && item.dst.symlink_metadata().is_ok() {
        return Err(ErrorKind::AlreadyExists.into());
    }
    let temp = part(&item.dst);
    if temp.symlink_metadata().is_ok() {
        remove_all(&temp)?;
    }
    let done = copy_into(&item.src, &temp, cancel).and_then(|()| {
        if item.replace && item.dst.symlink_metadata().is_ok() {
            make_way(&item.dst)?;
        }
        sys::rename_new(&temp, &item.dst)
    });
    if done.is_err() && temp.symlink_metadata().is_ok() {
        let _ = remove_all(&temp);
    }
    done
}

fn movement(item: &Item, cancel: &AtomicBool) -> io::Result<()> {
    let from = fs::symlink_metadata(&item.src)?;
    let dir = item.dst.parent().ok_or(ErrorKind::InvalidInput)?;
    if from.dev() == fs::metadata(dir)?.dev() {
        if item.replace && item.dst.symlink_metadata().is_ok() {
            make_way(&item.dst)?;
        }
        match sys::rename_new(&item.src, &item.dst) {
            // EXDEV: two mounts of the same disk.
            Err(e) if e.raw_os_error() == Some(18) => {}
            other => return other,
        }
    }
    copy(item, cancel)?;
    // Only when the copy is safely on the other disk.
    sys::sync_fs(dir)?;
    remove_all(&item.src).map_err(|e| {
        io::Error::new(e.kind(), format!("copied, but the original is still there: {e}"))
    })
}

fn native(action: Action, item: &Item, cancel: &AtomicBool) -> io::Result<()> {
    match action {
        Action::Copy => copy(item, cancel),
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

fn as_root(action: Action, item: &Item) -> io::Result<()> {
    if item.replace && item.dst.symlink_metadata().is_ok() {
        if protected(&item.dst) {
            return Err(io::Error::other(format!("{} is not touched", show(&item.dst))));
        }
        if trash::can_hold(&item.dst) {
            trash::put(&item.dst, true)?;
        } else {
            command(&["rm", "-rf", "--one-file-system"], &[&item.dst])?;
        }
    }
    match action {
        Action::Copy => command(
            // Without ownership: what root copies belongs to root.
            &[
                "cp",
                "-dR",
                "--preserve=mode,timestamps",
                "--update=none-fail",
                "-T",
            ],
            &[&item.src, &item.dst],
        ),
        Action::Move | Action::Rename => doas_move(&item.src, &item.dst),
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

pub fn run(job: &Job, cancel: &AtomicBool, mut progress: impl FnMut(usize, &Path)) -> Report {
    let mut report = Report::default();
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
        let result = if job.doas {
            as_root(job.action, item)
        } else {
            native(job.action, item, cancel)
        };
        match result {
            Ok(()) => {}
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
