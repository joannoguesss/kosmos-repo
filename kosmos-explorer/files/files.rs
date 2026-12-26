//! What is in a directory, and how to say it.

use crate::sys;
use std::collections::HashSet;
use std::ffi::{OsStr, OsString};
use std::fs;
use std::io::Read;
use std::os::unix::ffi::{OsStrExt, OsStringExt};
use std::os::unix::fs::MetadataExt;
use std::path::{Path, PathBuf};

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Kind {
    Folder,
    Program,
    Text,
    Picture,
    Video,
    Audio,
    Pdf,
    Archive,
    Broken,
    Other,
}

impl Kind {
    pub fn name(self) -> &'static str {
        match self {
            Kind::Folder => "folder",
            Kind::Program => "program",
            Kind::Text => "text",
            Kind::Picture => "image",
            Kind::Video => "video",
            Kind::Audio => "audio",
            Kind::Pdf => "pdf",
            Kind::Archive => "archive",
            Kind::Broken => "broken link",
            Kind::Other => "file",
        }
    }
}

#[derive(Clone)]
pub struct Entry {
    pub path: PathBuf,
    pub name: OsString,
    pub kind: Kind,
    pub link: bool,
    pub size: u64,
    pub mtime: i64,
    pub mode: u32,
    pub uid: u32,
}

/// The first bytes of a regular file look like text.
pub fn looks_like_text(path: &Path) -> bool {
    let Ok(meta) = fs::metadata(path) else {
        return false;
    };
    // Never open pipes or devices: reading them could hang.
    if !meta.is_file() {
        return false;
    }
    let mut buf = [0u8; 1024];
    let n = match fs::File::open(path).and_then(|mut f| f.read(&mut buf)) {
        Ok(n) => n,
        Err(_) => return false,
    };
    let data = &buf[..n];
    if data.contains(&0) {
        return false;
    }
    match std::str::from_utf8(data) {
        Ok(_) => true,
        // A character cut in two at the end is fine.
        Err(e) => e.error_len().is_none() && n == buf.len(),
    }
}

fn by_extension(name: &OsStr) -> Option<Kind> {
    let ext = Path::new(name).extension()?.to_str()?.to_ascii_lowercase();
    Some(match ext.as_str() {
        "png" | "jpg" | "jpeg" | "gif" | "webp" | "bmp" | "svg" | "tif" | "tiff" | "heic" => {
            Kind::Picture
        }
        "mp4" | "mkv" | "webm" | "avi" | "mov" | "m4v" => Kind::Video,
        "mp3" | "ogg" | "opus" | "flac" | "wav" | "m4a" | "aac" => Kind::Audio,
        "pdf" => Kind::Pdf,
        "tar" | "gz" | "xz" | "zst" | "bz2" | "zip" | "7z" | "rar" | "tgz" | "iso" => Kind::Archive,
        "txt" | "md" | "conf" | "cfg" | "ini" | "c" | "h" | "rs" | "py" | "sh" | "log" | "json"
        | "toml" | "yaml" | "yml" | "xml" | "html" | "css" | "js" | "csv" => Kind::Text,
        _ => return None,
    })
}

/// Look at one file. `path` may be a symbolic link.
pub fn entry(path: &Path, name: &OsStr) -> Option<Entry> {
    let own = fs::symlink_metadata(path).ok()?;
    let link = own.file_type().is_symlink();
    let meta = if link {
        fs::metadata(path).ok()
    } else {
        Some(own.clone())
    };
    let kind = match &meta {
        None => Kind::Broken,
        Some(m) if m.is_dir() => Kind::Folder,
        Some(m) if !m.is_file() => Kind::Other,
        Some(m) => match by_extension(name) {
            Some(Kind::Text) if m.mode() & 0o111 != 0 => Kind::Program,
            Some(k) => k,
            None if m.mode() & 0o111 != 0 => Kind::Program,
            None if m.len() > 0 && looks_like_text(path) => Kind::Text,
            None => Kind::Other,
        },
    };
    let shown = meta.as_ref().unwrap_or(&own);
    Some(Entry {
        path: path.to_path_buf(),
        name: name.to_os_string(),
        kind,
        link,
        size: shown.len(),
        mtime: shown.mtime(),
        mode: shown.mode(),
        uid: shown.uid(),
    })
}

pub fn list(dir: &Path, hidden: bool) -> std::io::Result<Vec<Entry>> {
    let mut out = Vec::new();
    for item in fs::read_dir(dir)? {
        let Ok(item) = item else { continue };
        let name = item.file_name();
        if !hidden && name.as_bytes().starts_with(b".") {
            continue;
        }
        out.extend(entry(&item.path(), &name));
    }
    Ok(out)
}

pub fn size(n: u64) -> String {
    const UNITS: [&str; 5] = ["B", "KB", "MB", "GB", "TB"];
    let mut v = n as f64;
    let mut u = 0;
    while v >= 1024.0 && u < 4 {
        v /= 1024.0;
        u += 1;
    }
    if u > 0 && v < 10.0 {
        format!("{v:.1} {}", UNITS[u])
    } else {
        format!("{v:.0} {}", UNITS[u])
    }
}

const MONTHS: [&str; 12] = [
    "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
];

/// "26 Dec 13:05" this year, "26 Dec 2025" before.
pub fn date(secs: i64, now: i64) -> String {
    let d = sys::local_time(secs);
    if d.year == sys::local_time(now).year {
        format!("{} {} {:02}:{:02}", d.day, MONTHS[d.month], d.hour, d.min)
    } else {
        format!("{} {} {}", d.day, MONTHS[d.month], d.year)
    }
}

pub fn permissions(mode: u32) -> String {
    let mut s: Vec<u8> = (0..9)
        .map(|i| {
            if mode & (0o400 >> i) != 0 {
                b"rwx"[i % 3]
            } else {
                b'-'
            }
        })
        .collect();
    // Setuid, setgid and sticky, as ls writes them.
    for (bit, at, c) in [(0o4000, 2, b's'), (0o2000, 5, b's'), (0o1000, 8, b't')] {
        if mode & bit != 0 {
            s[at] = if s[at] == b'x' {
                c
            } else {
                c.to_ascii_uppercase()
            };
        }
    }
    String::from_utf8_lossy(&s).into_owned()
}

/// User names, from /etc/passwd.
pub fn users() -> std::collections::HashMap<u32, String> {
    fs::read_to_string("/etc/passwd")
        .unwrap_or_default()
        .lines()
        .filter_map(|l| {
            let mut f = l.split(':');
            let name = f.next()?;
            let uid = f.nth(1)?.parse().ok()?;
            Some((uid, name.to_string()))
        })
        .collect()
}

pub fn home() -> PathBuf {
    std::env::var_os("HOME")
        .map(PathBuf::from)
        .filter(|p| p.is_absolute())
        .unwrap_or_else(|| PathBuf::from("/"))
}

/// Percent encoding of a path, as URIs and the trash files want it.
pub fn encode(path: &Path) -> String {
    let mut out = String::new();
    for &b in path.as_os_str().as_bytes() {
        if b.is_ascii_alphanumeric() || b"/-_.~".contains(&b) {
            out.push(b as char);
        } else {
            out.push_str(&format!("%{b:02X}"));
        }
    }
    out
}

pub fn decode(s: &str) -> PathBuf {
    let b = s.as_bytes();
    let mut out = Vec::new();
    let mut i = 0;
    while i < b.len() {
        let hex = |c: u8| (c as char).to_digit(16);
        if b[i] == b'%' && i + 2 < b.len() {
            if let (Some(h), Some(l)) = (hex(b[i + 1]), hex(b[i + 2])) {
                out.push((h * 16 + l) as u8);
                i += 3;
                continue;
            }
        }
        out.push(b[i]);
        i += 1;
    }
    PathBuf::from(OsString::from_vec(out))
}

/// A name in `dir` that nothing has, starting from `name`.
pub fn free_name(dir: &Path, name: &OsStr, folder: bool, taken: &HashSet<PathBuf>) -> PathBuf {
    let bytes = name.as_bytes();
    // "notes (copy).txt": the extension stays at the end.
    let cut = match bytes.iter().rposition(|&b| b == b'.') {
        Some(i) if i > 0 && !folder => i,
        _ => bytes.len(),
    };
    for n in 1.. {
        let mut new = bytes[..cut].to_vec();
        if n == 1 {
            new.extend_from_slice(b" (copy)");
        } else {
            new.extend_from_slice(format!(" (copy {n})").as_bytes());
        }
        new.extend_from_slice(&bytes[cut..]);
        let path = dir.join(OsString::from_vec(new));
        if path.symlink_metadata().is_err() && !taken.contains(&path) {
            return path;
        }
    }
    unreachable!()
}

/// Whether a name typed in "Create" asks for a file: it does when it has an
/// extension. The dot that hides a name is not one.
pub fn names_a_file(name: &str) -> bool {
    name.trim_start_matches('.')
        .rsplit_once('.')
        .is_some_and(|(stem, ext)| !stem.is_empty() && !ext.is_empty())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_extension_makes_it_a_file() {
        for folder in ["caca", ".caca", "..caca", "caca.", ".caca.", ""] {
            assert!(!names_a_file(folder), "{folder}");
        }
        for file in ["caca.txt", "caca.md", ".caca.md", "a.tar.gz"] {
            assert!(names_a_file(file), "{file}");
        }
    }

    #[test]
    fn sizes_and_permissions() {
        assert_eq!(size(0), "0 B");
        assert_eq!(size(2048), "2.0 KB");
        assert_eq!(size(300 * 1024), "300 KB");
        assert_eq!(permissions(0o100755), "rwxr-xr-x");
        assert_eq!(permissions(0o104755), "rwsr-xr-x");
        assert_eq!(permissions(0o040700), "rwx------");
    }

    #[test]
    fn paths_survive_encoding() {
        let p = PathBuf::from(OsString::from_vec(b"/a b/%41\n\xff/\xc3\xb1".to_vec()));
        assert_eq!(decode(&encode(&p)), p);
    }
}
