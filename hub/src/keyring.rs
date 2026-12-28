use std::collections::HashMap;
use std::io::Write;
use std::process::{Command, Stdio};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

pub const KEYRING_SENTINEL_PREFIX: &str = "__luma_keyring__:";
pub const MEMORY_SECRET_SENTINEL_PREFIX: &str = "__luma_mem__:";

/// Checks whether the `secret-tool` binary is executable somewhere on `PATH`.
/// On Debian/Ubuntu `libsecret-1-0` does NOT include `secret-tool` (it lives in `libsecret-tools`).
pub fn has_secret_tool() -> bool {
    let Some(paths) = std::env::var_os("PATH") else {
        return false;
    };
    for dir in std::env::split_paths(&paths) {
        let candidate = dir.join("secret-tool");
        if let Ok(meta) = std::fs::metadata(&candidate)
            && meta.is_file()
        {
            #[cfg(unix)]
            {
                use std::os::unix::fs::PermissionsExt;
                if (meta.permissions().mode() & 0o111) != 0 {
                    return true;
                }
            }
            #[cfg(not(unix))]
            {
                return true;
            }
        }
    }
    false
}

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

    fn availability_diagnostic() -> Result<(), String> {
        if std::env::var("LUMA_DISABLE_KEYRING")
            .is_ok_and(|v| v == "1" || v.eq_ignore_ascii_case("true"))
        {
            return Err("已通过 LUMA_DISABLE_KEYRING 禁用系统钥匙串".into());
        }
        let has_dbus_env = std::env::var("DBUS_SESSION_BUS_ADDRESS")
            .ok()
            .filter(|v| !v.trim().is_empty())
            .is_some_and(|addr| {
                // Guard against stale unix:path=/run/user/0/bus inherited via `su`
                if let Some(rest) = addr.strip_prefix("unix:path=") {
                    let sock_path = rest.split(',').next().unwrap_or(rest);
                    std::fs::metadata(sock_path).is_ok()
                } else {
                    true
                }
            });
        let has_runtime_bus = std::env::var("XDG_RUNTIME_DIR")
            .ok()
            .filter(|v| !v.trim().is_empty())
            .is_some_and(|r| {
                let bus = std::path::Path::new(&r).join("bus");
                #[cfg(unix)]
                {
                    use std::os::unix::fs::MetadataExt;
                    // Reject foreign-owned bus socket (e.g. root's /run/user/0/bus)
                    std::fs::metadata(&bus).is_ok_and(|m| m.uid() == unsafe { libc::geteuid() })
                }
                #[cfg(not(unix))]
                {
                    bus.exists()
                }
            });
        if !has_dbus_env && !has_runtime_bus {
            return Err("当前会话无可用的 D-Bus Session Bus（轻量桌面或 headless 会话未启动 Secret Service）".into());
        }
        if !has_secret_tool() {
            return Err(
                "未找到 secret-tool（Debian/Ubuntu 请安装 libsecret-tools，Arch/Fedora 请安装 libsecret 并启动 gnome-keyring 或 kwallet）"
                    .into(),
            );
        }
        Ok(())
    }

    fn is_environment_eligible() -> bool {
        Self::availability_diagnostic().is_ok()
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
        Self::availability_diagnostic()?;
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
            .stderr(Stdio::piped())
            .spawn()
            .map_err(|e| format!("无法启动 secret-tool（请确认已安装 libsecret-tools）: {e}"))?;

        if let Some(mut stdin) = child.stdin.take() {
            stdin
                .write_all(secret.as_bytes())
                .map_err(|e| format!("secret-tool stdin 写入失败: {e}"))?;
        }
        let mut stderr = child.stderr.take();
        let status = Self::wait_child_bounded(&mut child, Duration::from_millis(1800))?;
        if status.success() {
            let mut guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
            guard.insert(key.to_string(), secret.to_string());
            Ok(())
        } else {
            let mut err_buf = Vec::new();
            if let Some(ref mut se) = stderr {
                let _ = std::io::Read::read_to_end(se, &mut err_buf);
            }
            let detail = String::from_utf8_lossy(&err_buf).trim().to_string();
            if detail.is_empty() {
                Err(format!(
                    "secret-tool 写入失败 ({status})，请确认已启动并解锁 Secret Service（gnome-keyring / kwallet / keepassxc）"
                ))
            } else {
                Err(format!(
                    "secret-tool 写入失败 ({status}: {detail})，请确认已启动并解锁 Secret Service"
                ))
            }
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
