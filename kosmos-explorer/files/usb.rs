//! USB sticks, through Kosmos's own `usb` command.

use std::io;
use std::path::PathBuf;
use std::process::{Command, Stdio};

#[derive(Clone, PartialEq, Debug)]
pub struct Drive {
    /// sdb1
    pub name: String,
    pub label: String,
    pub mount: Option<PathBuf>,
}

/// The lines of `usb`: name, size, "GB", type, label, where.
fn parse(out: &str) -> Vec<Drive> {
    out.lines()
        .filter_map(|line| {
            let f: Vec<&str> = line.split_whitespace().collect();
            let name = f.first()?.to_string();
            if f.get(1) == Some(&"unplugged") {
                // Pulled out while mounted: it can still be unmounted.
                return Some(Drive {
                    label: name.clone(),
                    mount: f.get(2).filter(|w| w.starts_with('/')).map(PathBuf::from),
                    name,
                });
            }
            if f.len() < 6 || f[2] != "GB" {
                return None;
            }
            let label = if f[4] == "-" {
                format!("{} {} GB", name, f[1])
            } else {
                f[4].to_string()
            };
            Some(Drive {
                label,
                mount: f[5].starts_with('/').then(|| PathBuf::from(f[5])),
                name,
            })
        })
        .collect()
}

fn usb(args: &[&str]) -> io::Result<String> {
    let out = Command::new("usb")
        .args(args)
        .stdin(Stdio::null())
        .output()?;
    if out.status.success() {
        return Ok(String::from_utf8_lossy(&out.stdout).into_owned());
    }
    Err(io::Error::other(
        String::from_utf8_lossy(&out.stderr).trim().to_string(),
    ))
}

pub fn list() -> Vec<Drive> {
    usb(&[]).map(|o| parse(&o)).unwrap_or_default()
}

pub fn mount(name: &str) -> io::Result<()> {
    usb(&["mount", name]).map(drop)
}

pub fn unmount(name: &str) -> io::Result<()> {
    usb(&["umount", name]).map(drop)
}

/// Changes when something is plugged, pulled out or mounted.
pub fn signature() -> String {
    let mut disks: Vec<String> = std::fs::read_dir("/sys/class/block")
        .map(|d| {
            d.flatten()
                .map(|e| e.file_name().to_string_lossy().into_owned())
                .collect()
        })
        .unwrap_or_default();
    disks.sort();
    let mounts = std::fs::read_to_string("/proc/self/mounts").unwrap_or_default();
    disks.join(" ") + &mounts
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reads_what_usb_prints() {
        let out = "sda1       16 GB  vfat    FOTOS  /media/FOTOS\n\
                   sdb1      4.0 GB  ext4    -  not mounted\n\
                   sdc1    unplugged  /media/x\n";
        let d = parse(out);
        assert_eq!(d.len(), 3);
        assert_eq!(d[0].label, "FOTOS");
        assert_eq!(d[0].mount, Some(PathBuf::from("/media/FOTOS")));
        assert_eq!((d[1].label.as_str(), &d[1].mount), ("sdb1 4.0 GB", &None));
        assert_eq!(d[2].mount, Some(PathBuf::from("/media/x")));
        assert!(parse("no USB drives\n").is_empty());
    }
}
