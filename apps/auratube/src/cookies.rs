use sha1::{Digest, Sha1};
use std::collections::HashMap;
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::PathBuf;
use std::time::{SystemTime, UNIX_EPOCH};

#[derive(Clone, Debug, Default)]
pub struct CookieStore {
    pub cookies: HashMap<String, String>,
}

pub fn config_dir() -> PathBuf {
    let home = std::env::var("HOME").unwrap_or_else(|_| "/home/aurora".to_string());
    PathBuf::from(home).join(".config").join("auratube")
}

pub fn cookies_path() -> PathBuf {
    config_dir().join("cookies.txt")
}

fn legacy_cookies_path() -> PathBuf {
    let home = std::env::var("HOME").unwrap_or_else(|_| "/home/aurora".to_string());
    PathBuf::from(home)
        .join(".config")
        .join("gta9p-yt")
        .join("cookies.txt")
}

impl CookieStore {
    pub fn load() -> Self {
        let dir = config_dir();
        let _ = fs::create_dir_all(&dir);
        let path = cookies_path();

        if !path.exists() {
            let legacy = legacy_cookies_path();
            if legacy.exists() {
                if fs::copy(&legacy, &path).is_ok() {
                    let _ = fs::set_permissions(&path, fs::Permissions::from_mode(0o600));
                }
            }
        }

        let mut map = HashMap::new();
        if let Ok(text) = fs::read_to_string(&path) {
            for line in text.lines() {
                let line = line.trim();
                if line.is_empty() || line.starts_with('#') {
                    continue;
                }
                let parts: Vec<&str> = line.split('\t').collect();
                if parts.len() >= 7 {
                    let domain = parts[0];
                    if domain.contains("youtube.com") {
                        map.insert(parts[5].to_string(), parts[6].to_string());
                    }
                }
            }
        }
        Self { cookies: map }
    }

    pub fn is_signed_in(&self) -> bool {
        self.sapisid_value().is_some()
    }

    fn sapisid_value(&self) -> Option<&str> {
        self.cookies
            .get("SAPISID")
            .or_else(|| self.cookies.get("__Secure-3PAPISID"))
            .or_else(|| self.cookies.get("__Secure-1PAPISID"))
            .map(|s| s.as_str())
    }

    pub fn cookie_header(&self) -> Option<String> {
        if self.cookies.is_empty() {
            return None;
        }
        let pairs: Vec<String> = self
            .cookies
            .iter()
            .map(|(k, v)| format!("{k}={v}"))
            .collect();
        Some(pairs.join("; "))
    }

    pub fn sapisidhash(&self) -> Option<String> {
        let sapisid = self.sapisid_value()?;
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let input = format!("{ts} {sapisid} https://www.youtube.com");
        let mut hasher = Sha1::new();
        hasher.update(input.as_bytes());
        let digest = hasher.finalize();
        let hex: String = digest.iter().map(|b| format!("{b:02x}")).collect();
        Some(format!("SAPISIDHASH {ts}_{hex}"))
    }

    pub fn sign_out() {
        let _ = fs::remove_file(cookies_path());
    }
}
