use std::collections::HashMap;
use std::io::Write;
use std::process::{Command, Stdio};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

pub const KEYRING_SENTINEL_PREFIX: &str = "__luma_keyring__:";

/// Derives a deterministic, URL-safe key identifier for a remote source URL (128-bit FNV-1a pair).
pub fn make_source_key(url: &str) -> String {
    let mut h1: u64 = 14695981039346656037;
    let mut h2: u64 = 0x9e3779b97f4a7c15;
    for b in url.as_bytes() {
        h1 ^= *b as u64;
        h1 = h1.wrapping_mul(1099511628211);
        h2 ^= (*b as u64).rotate_left(13);
        h2 = h2.wrapping_mul(0xbf58476d1ce4e5b9);
    }
    format!("src_{h1:016x}{h2:016x}")
}

pub trait SecretStore: Send + Sync {
    fn store(&self, key: &str, secret: &str) -> Result<(), String>;
    fn lookup(&self, key: &str) -> Option<String>;
    fn delete(&self, key: &str) -> Result<(), String>;
}

/// Linux Secret Service (`libsecret-1` via `secret-tool`) backend with strict non-blocking timeouts,
/// stdin-only secret transfer (never on CLI argv), in-process read cache, and transparent fallback
/// when running headless / without a D-Bus Secret Service daemon.
#[cfg_attr(test, allow(dead_code))]
pub struct SystemSecretStore {
    cache: Mutex<HashMap<String, String>>,
}

#[cfg_attr(test, allow(dead_code))]
impl SystemSecretStore {
    pub fn new() -> Self {
        Self {
            cache: Mutex::new(HashMap::new()),
        }
    }

    fn is_environment_eligible() -> bool {
        if std::env::var("LUMA_DISABLE_KEYRING")
            .is_ok_and(|v| v == "1" || v.eq_ignore_ascii_case("true"))
        {
            return false;
        }
        let has_dbus = std::env::var("DBUS_SESSION_BUS_ADDRESS")
            .is_ok_and(|v| !v.trim().is_empty())
            || std::env::var("XDG_RUNTIME_DIR")
                .ok()
                .is_some_and(|r| std::path::Path::new(&r).join("bus").exists());
        has_dbus
    }

    fn wait_child_bounded(
        child: &mut std::process::Child,
        timeout: Duration,
    ) -> Result<std::process::ExitStatus, String> {
        let start = Instant::now();
        loop {
            match child.try_wait() {
                Ok(Some(status)) => return Ok(status),
                Ok(None) => {
                    if start.elapsed() >= timeout {
                        let _ = child.kill();
                        let _ = child.wait();
                        return Err("secret-tool timed out".into());
                    }
                    std::thread::sleep(Duration::from_millis(10));
                }
                Err(e) => return Err(e.to_string()),
            }
        }
    }
}

impl SecretStore for SystemSecretStore {
    fn store(&self, key: &str, secret: &str) -> Result<(), String> {
        if !Self::is_environment_eligible() {
            return Err("Secret Service unavailable in headless session".into());
        }
        let mut child = Command::new("secret-tool")
            .args([
                "store",
                "--label=LumaCinema Remote Source Credential",
                "app",
                "lumacinema",
                "key",
                key,
            ])
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
            .map_err(|e| format!("secret-tool spawn failed: {e}"))?;

        if let Some(mut stdin) = child.stdin.take() {
            stdin
                .write_all(secret.as_bytes())
                .map_err(|e| format!("secret-tool stdin write failed: {e}"))?;
        }
        let status = Self::wait_child_bounded(&mut child, Duration::from_millis(1800))?;
        if status.success() {
            let mut guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
            guard.insert(key.to_string(), secret.to_string());
            Ok(())
        } else {
            Err(format!("secret-tool store exited with {status}"))
        }
    }

    fn lookup(&self, key: &str) -> Option<String> {
        {
            let guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
            if let Some(cached) = guard.get(key) {
                return Some(cached.clone());
            }
        }
        if !Self::is_environment_eligible() {
            return None;
        }
        let mut child = Command::new("secret-tool")
            .args(["lookup", "app", "lumacinema", "key", key])
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .spawn()
            .ok()?;

        let mut stdout = child.stdout.take();
        let status = Self::wait_child_bounded(&mut child, Duration::from_millis(1800)).ok()?;
        if !status.success() {
            return None;
        }
        let mut buf = Vec::new();
        if let Some(ref mut out) = stdout {
            let _ = std::io::Read::read_to_end(out, &mut buf);
        }
        let raw = String::from_utf8(buf).ok()?;
        let cleaned = raw
            .strip_suffix('\n')
            .unwrap_or(&raw)
            .strip_suffix('\r')
            .unwrap_or_else(|| raw.strip_suffix('\n').unwrap_or(&raw))
            .to_string();
        if !cleaned.is_empty() {
            let mut guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
            guard.insert(key.to_string(), cleaned.clone());
            Some(cleaned)
        } else {
            None
        }
    }

    fn delete(&self, key: &str) -> Result<(), String> {
        {
            let mut guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
            guard.remove(key);
        }
        if !Self::is_environment_eligible() {
            return Ok(());
        }
        let mut child = Command::new("secret-tool")
            .args(["clear", "app", "lumacinema", "key", key])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
            .map_err(|e| format!("secret-tool spawn failed: {e}"))?;
        let _ = Self::wait_child_bounded(&mut child, Duration::from_millis(1500));
        Ok(())
    }
}

/// Fallback store used in isolated unit tests (avoids polluting user desktop keyring).
#[cfg(test)]
pub struct DisabledSecretStore;

#[cfg(test)]
impl SecretStore for DisabledSecretStore {
    fn store(&self, _key: &str, _secret: &str) -> Result<(), String> {
        Err("keyring disabled".into())
    }
    fn lookup(&self, _key: &str) -> Option<String> {
        None
    }
    fn delete(&self, _key: &str) -> Result<(), String> {
        Ok(())
    }
}

#[cfg(test)]
pub struct MemorySecretStore {
    entries: Mutex<HashMap<String, String>>,
}

#[cfg(test)]
impl MemorySecretStore {
    pub fn new() -> Self {
        Self {
            entries: Mutex::new(HashMap::new()),
        }
    }

    pub fn len(&self) -> usize {
        self.entries.lock().unwrap().len()
    }
}

#[cfg(test)]
impl SecretStore for MemorySecretStore {
    fn store(&self, key: &str, secret: &str) -> Result<(), String> {
        self.entries
            .lock()
            .unwrap()
            .insert(key.to_string(), secret.to_string());
        Ok(())
    }
    fn lookup(&self, key: &str) -> Option<String> {
        self.entries.lock().unwrap().get(key).cloned()
    }
    fn delete(&self, key: &str) -> Result<(), String> {
        self.entries.lock().unwrap().remove(key);
        Ok(())
    }
}

pub fn default_store() -> Arc<dyn SecretStore> {
    #[cfg(test)]
    {
        Arc::new(DisabledSecretStore)
    }
    #[cfg(not(test))]
    {
        Arc::new(SystemSecretStore::new())
    }
}
