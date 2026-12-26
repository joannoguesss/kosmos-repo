//! What is remembered between runs, in ~/.config/kosmos-explorer/config.

use crate::files;
use std::path::PathBuf;

#[derive(Default)]
pub struct Config {
    /// Show the files whose name starts with a dot.
    pub hidden: bool,
    /// The program that opens text files without asking.
    pub text_app: String,
}

fn path() -> PathBuf {
    std::env::var_os("XDG_CONFIG_HOME")
        .map(PathBuf::from)
        .filter(|p| p.is_absolute())
        .unwrap_or_else(|| files::home().join(".config"))
        .join("kosmos-explorer/config")
}

impl Config {
    pub fn load() -> Config {
        let mut c = Config::default();
        for line in std::fs::read_to_string(path()).unwrap_or_default().lines() {
            match line.split_once('=') {
                Some(("hidden", v)) => c.hidden = v == "1",
                Some(("text_app", v)) => c.text_app = v.to_string(),
                _ => {}
            }
        }
        c
    }

    pub fn save(&self) {
        let path = path();
        let Some(dir) = path.parent() else { return };
        let text = format!("hidden={}\ntext_app={}\n", self.hidden as u8, self.text_app);
        if let Err(e) = std::fs::create_dir_all(dir).and_then(|()| std::fs::write(&path, text)) {
            eprintln!("kosmos-explorer: {}: {e}", path.display());
        }
    }
}
