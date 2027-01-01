//! Native Linux credential storage for `luma-hub`.
//!
//! Uses audited crates (`zbus` for D-Bus v1 + `SCM_RIGHTS` FD passing, `sha2` for SHA-256,
//! and `chacha20poly1305` for RFC 8439 AEAD) to support:
//! 1. Native desktop Secret Service (`org.freedesktop.secrets`, unlocked via `gnome-keyring`,
//!    `kwallet`, `ksecretd`, `keepassxc`, etc.).
//! 2. XDG Desktop Portal Secret (`org.freedesktop.portal.Secret.RetrieveSecret` over
//!    `SCM_RIGHTS` Unix FD passing) + RFC 8439 ChaCha20-Poly1305 AEAD encrypted local vault
//!    (`portal-secrets.v1.enc`, mode `0600`) for Flatpak sandboxes (`/.flatpak-info` /
//!    `FLATPAK_ID`) and as automatic fallback when `org.freedesktop.secrets` is unavailable.
//! 3. Graceful failure diagnostics in headless CI / non-D-Bus sessions so `db/mod.rs`
//!    falls back safely to session-only RAM storage (`MEMORY_SECRET_SENTINEL_PREFIX`),
//!    never silently writing plaintext secrets to SQLite.

use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};

pub const KEYRING_SENTINEL_PREFIX: &str = "__luma_keyring__:";
pub const MEMORY_SECRET_SENTINEL_PREFIX: &str = "__luma_mem__:";

const PORTAL_VAULT_FILE: &str = "portal-secrets.v1.enc";
const PORTAL_VAULT_MAGIC: &[u8; 8] = b"LUMAVLT1";
const PORTAL_VAULT_AAD: &[u8] = b"lumacinema-portal-vault-v1";

/// Returns true when running inside a Flatpak sandbox (`/.flatpak-info` or `FLATPAK_ID`).
#[allow(dead_code)]
pub fn is_flatpak_sandbox() -> bool {
    Path::new("/.flatpak-info").exists()
        || std::env::var("FLATPAK_ID")
            .ok()
            .is_some_and(|v| !v.trim().is_empty())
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

// ============================================================================
// Audited Cryptographic Primitives (`sha2` + `chacha20poly1305`)
// ============================================================================

pub(crate) fn sha256(data: &[u8]) -> [u8; 32] {
    crypto::sha256(data)
}

mod crypto {
    use chacha20poly1305::aead::{AeadInPlace, KeyInit};
    use chacha20poly1305::{ChaCha20Poly1305, Nonce, Tag};
    use sha2::{Digest, Sha256};

    pub fn sha256(data: &[u8]) -> [u8; 32] {
        Sha256::digest(data).into()
    }

    pub fn derive_vault_key(master_secret: &[u8]) -> [u8; 32] {
        let mut hasher = Sha256::new();
        hasher.update(b"lumacinema-portal-vault-key-v1\0");
        hasher.update(master_secret);
        hasher.finalize().into()
    }

    pub fn chacha20_poly1305_encrypt(
        key: &[u8; 32],
        nonce: &[u8; 12],
        aad: &[u8],
        plaintext: &[u8],
    ) -> Result<(Vec<u8>, [u8; 16]), String> {
        let cipher = ChaCha20Poly1305::new(key.into());
        let mut ct = plaintext.to_vec();
        let tag = cipher
            .encrypt_in_place_detached(Nonce::from_slice(nonce), aad, &mut ct)
            .map_err(|_| "ChaCha20-Poly1305 加密失败".to_string())?;
        Ok((ct, tag.into()))
    }

    pub fn chacha20_poly1305_decrypt(
        key: &[u8; 32],
        nonce: &[u8; 12],
        aad: &[u8],
        ciphertext: &[u8],
        expected_tag: &[u8; 16],
    ) -> Result<Vec<u8>, String> {
        let cipher = ChaCha20Poly1305::new(key.into());
        let mut pt = ciphertext.to_vec();
        cipher
            .decrypt_in_place_detached(
                Nonce::from_slice(nonce),
                aad,
                &mut pt,
                Tag::from_slice(expected_tag),
            )
            .map_err(|_| "Portal 密钥保险库认证校验失败（密钥不匹配或文件已损坏）".to_string())?;
        Ok(pt)
    }
}

// ============================================================================
// Session D-Bus Connection Guard (`zbus` + foreign-UID socket rejection)
// ============================================================================

#[cfg(unix)]
mod dbus_session {
    use std::path::{Path, PathBuf};
    use std::time::Duration;
    use zbus::blocking::Connection;
    use zbus::blocking::connection::Builder;

    pub const DBUS_IO_TIMEOUT: Duration = Duration::from_secs(2);

    fn percent_decode(input: &str) -> String {
        let bytes = input.as_bytes();
        let mut out = Vec::with_capacity(bytes.len());
        let mut i = 0;
        while i < bytes.len() {
            if bytes[i] == b'%'
                && i + 2 < bytes.len()
                && let Ok(hex_str) = std::str::from_utf8(&bytes[i + 1..i + 3])
                && let Ok(val) = u8::from_str_radix(hex_str, 16)
            {
                out.push(val);
                i += 3;
                continue;
            }
            out.push(bytes[i]);
            i += 1;
        }
        String::from_utf8_lossy(&out).into_owned()
    }

    fn percent_encode_path(path: &str) -> String {
        let mut out = String::with_capacity(path.len());
        for b in path.bytes() {
            if b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'/' | b'.' | b'\\' | b'*') {
                out.push(b as char);
            } else {
                use std::fmt::Write;
                let _ = write!(&mut out, "%{b:02X}");
            }
        }
        out
    }

    /// Filters a raw `DBUS_SESSION_BUS_ADDRESS` and optional `XDG_RUNTIME_DIR` to reject
    /// filesystem sockets owned by a foreign UID (e.g. root's `/run/user/0/bus` inherited via `su`).
    pub fn resolve_session_bus_addresses(
        env_addr: Option<&str>,
        xdg_runtime_dir: Option<&str>,
        expected_uid: u32,
        mut owner_uid_of: impl FnMut(&Path) -> Option<u32>,
    ) -> Vec<String> {
        let mut candidates = Vec::new();
        if let Some(raw) = env_addr {
            for entry in raw.split(';').map(str::trim).filter(|s| !s.is_empty()) {
                let Some(params) = entry.strip_prefix("unix:") else {
                    continue;
                };
                let mut path_param: Option<PathBuf> = None;
                let mut has_abstract = false;
                for kv in params.split(',') {
                    if let Some((k, v)) = kv.split_once('=') {
                        match k.trim() {
                            "path" => path_param = Some(PathBuf::from(percent_decode(v.trim()))),
                            "abstract" => has_abstract = true,
                            _ => {}
                        }
                    }
                }
                if let Some(p) = path_param {
                    if owner_uid_of(&p) == Some(expected_uid) {
                        candidates.push(entry.to_string());
                    }
                } else if has_abstract {
                    #[cfg(target_os = "linux")]
                    candidates.push(entry.to_string());
                }
            }
        }

        if let Some(xdg) = xdg_runtime_dir
            && !xdg.trim().is_empty()
        {
            let fallback = PathBuf::from(xdg.trim()).join("bus");
            if owner_uid_of(&fallback) == Some(expected_uid) {
                let addr = format!(
                    "unix:path={}",
                    percent_encode_path(&fallback.to_string_lossy())
                );
                if !candidates.iter().any(|c| c == &addr) {
                    candidates.push(addr);
                }
            }
        }

        candidates
    }

    pub fn connect_session() -> Result<Connection, String> {
        use std::os::unix::fs::MetadataExt;
        // SAFETY: `geteuid` is always safe on Unix and has no preconditions.
        let uid = unsafe { libc::geteuid() };
        let env_addr = std::env::var("DBUS_SESSION_BUS_ADDRESS").ok();
        let xdg_dir = std::env::var("XDG_RUNTIME_DIR").ok();
        let addrs =
            resolve_session_bus_addresses(env_addr.as_deref(), xdg_dir.as_deref(), uid, |p| {
                std::fs::metadata(p).ok().map(|m| m.uid())
            });
        if addrs.is_empty() {
            return Err(
                "未找到属于当前用户的 D-Bus 会话总线（DBUS_SESSION_BUS_ADDRESS / XDG_RUNTIME_DIR/bus 缺失或属主不匹配）"
                    .into(),
            );
        }

        let mut last_err = String::from("无法连接到 D-Bus 会话总线");
        for addr in &addrs {
            match Builder::address(addr.as_str())
                .and_then(|b| b.method_timeout(DBUS_IO_TIMEOUT).build())
            {
                Ok(conn) => return Ok(conn),
                Err(e) => last_err = format!("连接 D-Bus 会话总线失败: {e}"),
            }
        }
        Err(last_err)
    }
}

// ============================================================================
// Backend 1: Native Linux Secret Service (`org.freedesktop.secrets`) via `zbus`
// ============================================================================

#[cfg(unix)]
mod secret_service {
    use super::dbus_session;
    use std::collections::HashMap;
    use zbus::blocking::Connection;
    use zbus::zvariant::{ObjectPath, OwnedObjectPath, OwnedValue, Value};

    const DEST: &str = "org.freedesktop.secrets";
    const SERVICE_PATH: &str = "/org/freedesktop/secrets";
    const DEFAULT_COLLECTION: &str = "/org/freedesktop/secrets/aliases/default";
    const IFACE_SERVICE: &str = "org.freedesktop.Secret.Service";
    const IFACE_COLLECTION: &str = "org.freedesktop.Secret.Collection";
    const IFACE_ITEM: &str = "org.freedesktop.Secret.Item";
    const IFACE_SESSION: &str = "org.freedesktop.Secret.Session";

    type SecretTuple<'a> = (ObjectPath<'a>, Vec<u8>, Vec<u8>, &'a str);
    type OwnedSecretTuple = (OwnedObjectPath, Vec<u8>, Vec<u8>, String);

    pub struct SecretServiceClient {
        conn: Connection,
        session_path: OwnedObjectPath,
    }

    impl SecretServiceClient {
        pub fn connect_session() -> Result<Self, String> {
            let conn = dbus_session::connect_session()?;
            Self::from_connection(conn)
        }

        pub fn from_connection(conn: Connection) -> Result<Self, String> {
            let dest = conn.is_bus().then_some(DEST);
            let reply = conn
                .call_method(
                    dest,
                    SERVICE_PATH,
                    Some(IFACE_SERVICE),
                    "OpenSession",
                    &("plain", Value::from("")),
                )
                .map_err(|e| format!("org.freedesktop.secrets.OpenSession 失败: {e}"))?;
            let (_, session_path): (OwnedValue, OwnedObjectPath) = reply
                .body()
                .deserialize()
                .map_err(|e| format!("解析 OpenSession 响应失败: {e}"))?;
            if session_path.as_str().is_empty() || session_path.as_str() == "/" {
                return Err("org.freedesktop.secrets.OpenSession 未返回会话路径".into());
            }
            Ok(Self { conn, session_path })
        }

        fn dest(&self) -> Option<&'static str> {
            self.conn.is_bus().then_some(DEST)
        }

        fn unlock_paths(&self, paths: &[ObjectPath<'_>]) -> Result<Vec<OwnedObjectPath>, String> {
            let reply = self
                .conn
                .call_method(
                    self.dest(),
                    SERVICE_PATH,
                    Some(IFACE_SERVICE),
                    "Unlock",
                    &(paths,),
                )
                .map_err(|e| format!("org.freedesktop.secrets.Unlock 失败: {e}"))?;
            let (unlocked, prompt): (Vec<OwnedObjectPath>, OwnedObjectPath) = reply
                .body()
                .deserialize()
                .map_err(|e| format!("解析 Unlock 响应失败: {e}"))?;
            if prompt.as_str() != "/" {
                return Err(
                    "系统钥匙串已锁定，需要交互式解锁（请先解锁 gnome-keyring / kwallet）".into(),
                );
            }
            Ok(unlocked)
        }

        fn search_items(
            &self,
            key: &str,
        ) -> Result<(Vec<OwnedObjectPath>, Vec<OwnedObjectPath>), String> {
            let attrs = HashMap::from([("app", "lumacinema"), ("key", key)]);
            let reply = self
                .conn
                .call_method(
                    self.dest(),
                    SERVICE_PATH,
                    Some(IFACE_SERVICE),
                    "SearchItems",
                    &(attrs,),
                )
                .map_err(|e| format!("org.freedesktop.secrets.SearchItems 失败: {e}"))?;
            reply
                .body()
                .deserialize()
                .map_err(|e| format!("解析 SearchItems 响应失败: {e}"))
        }

        pub fn store(&self, key: &str, secret: &str) -> Result<(), String> {
            let default_path = ObjectPath::try_from(DEFAULT_COLLECTION)
                .map_err(|e| format!("无效默认集合路径: {e}"))?;
            let _ = self.unlock_paths(std::slice::from_ref(&default_path))?;

            let attrs: HashMap<&str, &str> = HashMap::from([("app", "lumacinema"), ("key", key)]);
            let attrs_val = Value::from(attrs);
            let mut props: HashMap<&str, Value<'_>> = HashMap::new();
            props.insert(
                "org.freedesktop.Secret.Item.Label",
                Value::from("LumaCinema Remote Source Credential"),
            );
            props.insert("org.freedesktop.Secret.Item.Attributes", attrs_val);

            let secret_struct: SecretTuple<'_> = (
                self.session_path.as_ref(),
                Vec::new(),
                secret.as_bytes().to_vec(),
                "text/plain",
            );
            let reply = self
                .conn
                .call_method(
                    self.dest(),
                    default_path,
                    Some(IFACE_COLLECTION),
                    "CreateItem",
                    &(props, secret_struct, true),
                )
                .map_err(|e| format!("org.freedesktop.secrets.CreateItem 失败: {e}"))?;
            let (_, prompt): (OwnedObjectPath, OwnedObjectPath) = reply
                .body()
                .deserialize()
                .map_err(|e| format!("解析 CreateItem 响应失败: {e}"))?;
            if prompt.as_str() != "/" {
                return Err(
                    "系统钥匙串写入需要交互式授权，请先解锁 gnome-keyring / kwallet".into(),
                );
            }
            Ok(())
        }

        pub fn lookup(&self, key: &str) -> Result<Option<String>, String> {
            let (mut unlocked, locked) = self.search_items(key)?;
            if unlocked.is_empty() && !locked.is_empty() {
                let refs: Vec<ObjectPath<'_>> = locked.iter().map(|p| p.as_ref()).collect();
                unlocked = self.unlock_paths(&refs)?;
            }
            let Some(item_path) = unlocked.first() else {
                return Ok(None);
            };
            let item_refs = [item_path.as_ref()];
            let reply = self
                .conn
                .call_method(
                    self.dest(),
                    SERVICE_PATH,
                    Some(IFACE_SERVICE),
                    "GetSecrets",
                    &(item_refs.as_slice(), self.session_path.as_ref()),
                )
                .map_err(|e| format!("org.freedesktop.secrets.GetSecrets 失败: {e}"))?;
            let secrets: HashMap<OwnedObjectPath, OwnedSecretTuple> = reply
                .body()
                .deserialize()
                .map_err(|e| format!("解析 GetSecrets 响应失败: {e}"))?;
            let Some((_, _, raw, _)) = secrets.get(item_path) else {
                return Ok(None);
            };
            let text = String::from_utf8(raw.clone())
                .map_err(|e| format!("Secret Service 返回非 UTF-8 密钥: {e}"))?;
            if text.is_empty() {
                Ok(None)
            } else {
                Ok(Some(text))
            }
        }

        pub fn delete(&self, key: &str) -> Result<(), String> {
            let (mut unlocked, locked) = self.search_items(key)?;
            if !locked.is_empty() {
                let refs: Vec<ObjectPath<'_>> = locked.iter().map(|p| p.as_ref()).collect();
                if let Ok(newly) = self.unlock_paths(&refs) {
                    unlocked.extend(newly);
                }
            }
            for item_path in unlocked {
                let _ = self.conn.call_method(
                    self.dest(),
                    item_path.as_ref(),
                    Some(IFACE_ITEM),
                    "Delete",
                    &(),
                );
            }
            Ok(())
        }
    }

    impl Drop for SecretServiceClient {
        fn drop(&mut self) {
            let _ = self.conn.call_method(
                self.dest(),
                self.session_path.as_ref(),
                Some(IFACE_SESSION),
                "Close",
                &(),
            );
        }
    }
}

// ============================================================================
// Backend 2: XDG Desktop Portal Secret (`org.freedesktop.portal.Secret`)
// + Authenticated ChaCha20-Poly1305 Local Vault (`portal-secrets.v1.enc`)
// ============================================================================

#[cfg(unix)]
mod portal_secret {
    use super::crypto::{chacha20_poly1305_decrypt, chacha20_poly1305_encrypt, derive_vault_key};
    use super::dbus_session;
    use super::{PORTAL_VAULT_AAD, PORTAL_VAULT_FILE, PORTAL_VAULT_MAGIC};
    use std::collections::HashMap;
    use std::io::{Read, Write};
    use std::os::fd::{FromRawFd, OwnedFd};
    use std::path::{Path, PathBuf};
    use std::sync::mpsc;
    use std::time::Instant;
    use zbus::MatchRule;
    use zbus::blocking::{Connection, MessageIterator};
    use zbus::zvariant::{OwnedFd as ZOwnedFd, OwnedObjectPath, OwnedValue, Value};

    const PORTAL_DEST: &str = "org.freedesktop.portal.Desktop";
    const PORTAL_PATH: &str = "/org/freedesktop/portal/desktop";
    const PORTAL_SECRET_IFACE: &str = "org.freedesktop.portal.Secret";
    const PORTAL_REQUEST_IFACE: &str = "org.freedesktop.portal.Request";

    pub fn default_vault_path() -> PathBuf {
        let base = std::env::var("XDG_DATA_HOME")
            .ok()
            .filter(|v| !v.trim().is_empty())
            .map(|d| PathBuf::from(d).join("lumacinema"))
            .unwrap_or_else(|| {
                std::env::var("HOME")
                    .map(|h| PathBuf::from(h).join(".local/share/lumacinema"))
                    .unwrap_or_else(|_| PathBuf::from(".lumacinema"))
            });
        base.join(PORTAL_VAULT_FILE)
    }

    pub fn retrieve_portal_master_secret_from_conn(conn: Connection) -> Result<Vec<u8>, String> {
        let mut token_bytes = [0u8; 8];
        getrandom::fill(&mut token_bytes)
            .map_err(|e| format!("CSPRNG 生成 Portal handle_token 失败: {e}"))?;
        let token_hex: String = token_bytes.iter().map(|b| format!("{b:02x}")).collect();
        let handle_token = format!("luma_{token_hex}");

        let sender_sanitized = conn
            .unique_name()
            .map(|n| n.as_str().trim_start_matches(':').replace('.', "_"))
            .unwrap_or_else(|| "p2p".to_string());
        let predicted_req_path =
            format!("/org/freedesktop/portal/desktop/request/{sender_sanitized}/{handle_token}");

        // Subscribe BEFORE calling RetrieveSecret so an early Response signal arriving before
        // RetrieveSecret's METHOD_RETURN is buffered cleanly by zbus without any race.
        let rule = MatchRule::builder()
            .msg_type(zbus::message::Type::Signal)
            .interface(PORTAL_REQUEST_IFACE)
            .and_then(|b| b.member("Response"))
            .map_err(|e| format!("构造 Portal Response 匹配规则失败: {e}"))?
            .build();
        let mut signals = MessageIterator::for_match_rule(rule, &conn, Some(32))
            .map_err(|e| format!("订阅 Portal Response 信号失败: {e}"))?;

        let (sig_tx, sig_rx) = mpsc::channel::<(String, u32)>();
        std::thread::spawn(move || {
            for item in &mut signals {
                let Ok(msg) = item else { break };
                let path = msg
                    .header()
                    .path()
                    .map(|p| p.as_str().to_string())
                    .unwrap_or_default();
                if let Ok((code, _results)) = msg
                    .body()
                    .deserialize::<(u32, HashMap<String, OwnedValue>)>()
                    && sig_tx.send((path, code)).is_err()
                {
                    break;
                }
            }
        });

        // Create pipe for Portal Secret write-back (RAII OwnedFd closes both ends deterministically)
        let mut pipe_fds = [-1i32; 2];
        // SAFETY: `pipe2` initializes two valid file descriptors on success.
        let rc = unsafe { libc::pipe2(pipe_fds.as_mut_ptr(), libc::O_CLOEXEC) };
        if rc != 0 {
            return Err(format!(
                "创建 Portal Secret 管道失败: {}",
                std::io::Error::last_os_error()
            ));
        }
        // SAFETY: Both descriptors are freshly created by `pipe2` and uniquely owned here.
        let mut read_file = unsafe { std::fs::File::from_raw_fd(pipe_fds[0]) };
        let write_fd = unsafe { OwnedFd::from_raw_fd(pipe_fds[1]) };

        let mut options: HashMap<&str, Value<'_>> = HashMap::new();
        options.insert("handle_token", Value::from(handle_token.as_str()));

        let dest = conn.is_bus().then_some(PORTAL_DEST);
        let call_res = conn.call_method(
            dest,
            PORTAL_PATH,
            Some(PORTAL_SECRET_IFACE),
            "RetrieveSecret",
            &(ZOwnedFd::from(write_fd), options),
        );
        // `write_fd` was moved into `call_method` and dropped once sent, so the portal owns the
        // sole remaining write end and `read_to_end` observes EOF once the portal finishes writing.
        let reply = call_res
            .map_err(|e| format!("org.freedesktop.portal.Secret.RetrieveSecret 失败: {e}"))?;
        let actual_req_path: OwnedObjectPath = reply
            .body()
            .deserialize()
            .map_err(|e| format!("解析 RetrieveSecret 响应路径失败: {e}"))?;

        let deadline = Instant::now() + dbus_session::DBUS_IO_TIMEOUT;
        let resp_code = loop {
            let Some(remaining) = deadline.checked_duration_since(Instant::now()) else {
                drop(conn);
                return Err("等待 D-Bus Portal Response 信号超时".into());
            };
            match sig_rx.recv_timeout(remaining) {
                Ok((path, code))
                    if path == predicted_req_path || path == actual_req_path.as_str() =>
                {
                    break code;
                }
                Ok(_) => continue,
                Err(_) => {
                    drop(conn);
                    return Err("等待 D-Bus Portal Response 信号超时".into());
                }
            }
        };
        drop(conn);

        if resp_code != 0 {
            return Err(format!(
                "org.freedesktop.portal.Secret.RetrieveSecret 返回非零状态 ({resp_code})"
            ));
        }

        let mut secret = Vec::new();
        let mut limited = (&mut read_file).take(512);
        limited
            .read_to_end(&mut secret)
            .map_err(|e| format!("读取 Portal Secret 管道失败: {e}"))?;
        if secret.len() < 16 {
            return Err(format!(
                "Portal Secret 返回密钥长度不足 ({} bytes)",
                secret.len()
            ));
        }
        Ok(secret)
    }

    pub fn retrieve_portal_master_secret() -> Result<Vec<u8>, String> {
        let conn = dbus_session::connect_session()?;
        retrieve_portal_master_secret_from_conn(conn)
    }

    /// Encrypted key-value vault authenticated with RFC 8439 ChaCha20-Poly1305 using the
    /// per-app master secret returned by `org.freedesktop.portal.Secret`.
    pub struct PortalEncryptedVault {
        vault_path: PathBuf,
        key: [u8; 32],
    }

    impl PortalEncryptedVault {
        pub fn new(vault_path: PathBuf, master_secret: &[u8]) -> Self {
            Self {
                vault_path,
                key: derive_vault_key(master_secret),
            }
        }

        pub fn load_map(&self) -> Result<HashMap<String, String>, String> {
            if !self.vault_path.exists() {
                return Ok(HashMap::new());
            }
            let raw = std::fs::read(&self.vault_path)
                .map_err(|e| format!("读取 Portal 密钥保险库失败: {e}"))?;
            // Format: MAGIC(8) || NONCE(12) || TAG(16) || CIPHERTEXT(n)
            if raw.len() < 8 + 12 + 16 || &raw[0..8] != PORTAL_VAULT_MAGIC {
                return Err("Portal 密钥保险库格式无效或版本不匹配".into());
            }
            let nonce: [u8; 12] = raw[8..20]
                .try_into()
                .map_err(|_| "Portal 密钥保险库 Nonce 切片长度无效".to_string())?;
            let tag: [u8; 16] = raw[20..36]
                .try_into()
                .map_err(|_| "Portal 密钥保险库 Tag 切片长度无效".to_string())?;
            let ct = &raw[36..];
            let pt = chacha20_poly1305_decrypt(&self.key, &nonce, PORTAL_VAULT_AAD, ct, &tag)?;
            serde_json::from_slice(&pt).map_err(|e| format!("Portal 密钥保险库 JSON 解析失败: {e}"))
        }

        pub fn save_map(&self, map: &HashMap<String, String>) -> Result<(), String> {
            if let Some(parent) = self.vault_path.parent() {
                std::fs::create_dir_all(parent)
                    .map_err(|e| format!("创建密钥保险库目录失败: {e}"))?;
                use std::os::unix::fs::PermissionsExt;
                let _ = std::fs::set_permissions(parent, std::fs::Permissions::from_mode(0o700));
            }
            let pt = serde_json::to_vec(map)
                .map_err(|e| format!("序列化 Portal 密钥保险库失败: {e}"))?;
            let mut nonce = [0u8; 12];
            getrandom::fill(&mut nonce).map_err(|e| format!("生成随机 Nonce 失败: {e}"))?;
            let (ct, tag) = chacha20_poly1305_encrypt(&self.key, &nonce, PORTAL_VAULT_AAD, &pt)?;

            let mut blob = Vec::with_capacity(8 + 12 + 16 + ct.len());
            blob.extend_from_slice(PORTAL_VAULT_MAGIC);
            blob.extend_from_slice(&nonce);
            blob.extend_from_slice(&tag);
            blob.extend_from_slice(&ct);

            let mut rand_suffix = [0u8; 8];
            getrandom::fill(&mut rand_suffix)
                .map_err(|e| format!("生成临时文件随机后缀失败: {e}"))?;
            let suffix_hex: String = rand_suffix.iter().map(|b| format!("{b:02x}")).collect();
            let tmp_path = self
                .vault_path
                .with_extension(format!("tmp.{}.{suffix_hex}", std::process::id()));
            use std::os::unix::fs::OpenOptionsExt;
            let mut opts = std::fs::OpenOptions::new();
            opts.write(true).create_new(true).mode(0o600);
            let res = opts.open(&tmp_path).and_then(|mut f| {
                f.write_all(&blob)?;
                f.sync_all()?;
                std::fs::rename(&tmp_path, &self.vault_path)
            });
            if let Err(e) = res {
                let _ = std::fs::remove_file(&tmp_path);
                return Err(format!("写入 Portal 密钥保险库失败: {e}"));
            }
            Ok(())
        }

        pub fn store(&self, key: &str, secret: &str) -> Result<(), String> {
            let mut map = self.load_map()?;
            map.insert(key.to_string(), secret.to_string());
            self.save_map(&map)
        }

        pub fn lookup(&self, key: &str) -> Result<Option<String>, String> {
            let map = self.load_map()?;
            Ok(map.get(key).cloned())
        }

        pub fn delete(&self, key: &str) -> Result<(), String> {
            if !self.vault_path.exists() {
                return Ok(());
            }
            let mut map = self.load_map()?;
            if map.remove(key).is_some() {
                self.save_map(&map)?;
            }
            Ok(())
        }

        #[allow(dead_code)]
        pub fn path(&self) -> &Path {
            &self.vault_path
        }
    }
}

// ============================================================================
// Orchestrated SystemSecretStore (Secret Service <-> Portal Secret <-> Graceful Fallback)
// ============================================================================

/// Native Linux credential store using `zbus` (`org.freedesktop.secrets`) and
/// XDG Desktop Portal Secret (`org.freedesktop.portal.Secret` + encrypted vault
/// inside Flatpak or as fallback), with zero `secret-tool` CLI dependency and an
/// in-process read cache.
#[cfg_attr(test, allow(dead_code))]
pub struct SystemSecretStore {
    cache: Mutex<HashMap<String, String>>,
    #[cfg(unix)]
    portal_master_secret: Mutex<Option<Vec<u8>>>,
    #[cfg(unix)]
    vault_io_lock: Mutex<()>,
    vault_path: PathBuf,
}

#[cfg_attr(test, allow(dead_code))]
impl SystemSecretStore {
    pub fn new() -> Self {
        #[cfg(unix)]
        let vault_path = portal_secret::default_vault_path();
        #[cfg(not(unix))]
        let vault_path = PathBuf::from(PORTAL_VAULT_FILE);
        Self {
            cache: Mutex::new(HashMap::new()),
            #[cfg(unix)]
            portal_master_secret: Mutex::new(None),
            #[cfg(unix)]
            vault_io_lock: Mutex::new(()),
            vault_path,
        }
    }

    fn disabled_by_env() -> bool {
        std::env::var("LUMA_DISABLE_KEYRING")
            .is_ok_and(|v| v == "1" || v.eq_ignore_ascii_case("true"))
    }

    #[cfg(unix)]
    fn get_or_fetch_portal_vault(&self) -> Result<portal_secret::PortalEncryptedVault, String> {
        let mut guard = self
            .portal_master_secret
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if let Some(ref master) = *guard {
            return Ok(portal_secret::PortalEncryptedVault::new(
                self.vault_path.clone(),
                master,
            ));
        }
        let master = portal_secret::retrieve_portal_master_secret()?;
        let vault = portal_secret::PortalEncryptedVault::new(self.vault_path.clone(), &master);
        *guard = Some(master);
        Ok(vault)
    }

    #[cfg(unix)]
    fn store_via_native(&self, key: &str, secret: &str) -> Result<(), String> {
        let client = secret_service::SecretServiceClient::connect_session()?;
        client.store(key, secret)
    }

    #[cfg(unix)]
    fn lookup_via_native(&self, key: &str) -> Result<Option<String>, String> {
        let client = secret_service::SecretServiceClient::connect_session()?;
        client.lookup(key)
    }

    #[cfg(unix)]
    fn delete_via_native(&self, key: &str) -> Result<(), String> {
        let client = secret_service::SecretServiceClient::connect_session()?;
        client.delete(key)
    }
}

impl SecretStore for SystemSecretStore {
    fn store(&self, key: &str, secret: &str) -> Result<(), String> {
        if Self::disabled_by_env() {
            return Err("已通过 LUMA_DISABLE_KEYRING 禁用系统钥匙串".into());
        }
        #[cfg(not(unix))]
        {
            let _ = (key, secret);
            return Err("当前平台不支持 Linux D-Bus 钥匙串".into());
        }
        #[cfg(unix)]
        {
            let prefer_portal = is_flatpak_sandbox();
            let res = if prefer_portal {
                let _io = self.vault_io_lock.lock().unwrap_or_else(|e| e.into_inner());
                match self
                    .get_or_fetch_portal_vault()
                    .and_then(|v| v.store(key, secret))
                {
                    Ok(()) => Ok(()),
                    Err(portal_err) => Err(format!(
                        "Flatpak Portal Secret 不可用 ({portal_err})；请确认宿主已运行 xdg-desktop-portal 与 Secret Service"
                    )),
                }
            } else {
                match self.store_via_native(key, secret) {
                    Ok(()) => Ok(()),
                    Err(native_err) => {
                        let _io = self.vault_io_lock.lock().unwrap_or_else(|e| e.into_inner());
                        match self
                            .get_or_fetch_portal_vault()
                            .and_then(|v| v.store(key, secret))
                        {
                            Ok(()) => Ok(()),
                            Err(portal_err) => Err(format!(
                                "原生 D-Bus Secret Service 不可用 ({native_err})，Portal Secret 回退亦失败 ({portal_err})"
                            )),
                        }
                    }
                }
            };
            if res.is_ok() {
                let mut guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
                guard.insert(key.to_string(), secret.to_string());
            }
            res
        }
    }

    fn lookup(&self, key: &str) -> Option<String> {
        {
            let guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
            if let Some(cached) = guard.get(key) {
                return Some(cached.clone());
            }
        }
        if Self::disabled_by_env() {
            return None;
        }
        #[cfg(not(unix))]
        {
            None
        }
        #[cfg(unix)]
        {
            let found = if is_flatpak_sandbox() {
                let _io = self.vault_io_lock.lock().unwrap_or_else(|e| e.into_inner());
                if !self.vault_path.exists() {
                    None
                } else {
                    self.get_or_fetch_portal_vault()
                        .ok()
                        .and_then(|v| v.lookup(key).ok().flatten())
                }
            } else {
                match self.lookup_via_native(key) {
                    Ok(Some(val)) => Some(val),
                    _ => {
                        let _io = self.vault_io_lock.lock().unwrap_or_else(|e| e.into_inner());
                        if !self.vault_path.exists() {
                            None
                        } else {
                            self.get_or_fetch_portal_vault()
                                .ok()
                                .and_then(|v| v.lookup(key).ok().flatten())
                        }
                    }
                }
            };
            if let Some(ref val) = found {
                let mut guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
                guard.insert(key.to_string(), val.clone());
            }
            found
        }
    }

    fn delete(&self, key: &str) -> Result<(), String> {
        {
            let mut guard = self.cache.lock().unwrap_or_else(|e| e.into_inner());
            guard.remove(key);
        }
        if Self::disabled_by_env() {
            return Ok(());
        }
        #[cfg(unix)]
        {
            if is_flatpak_sandbox() {
                let _io = self.vault_io_lock.lock().unwrap_or_else(|e| e.into_inner());
                if self.vault_path.exists()
                    && let Ok(vault) = self.get_or_fetch_portal_vault()
                {
                    let _ = vault.delete(key);
                }
            } else {
                let _ = self.delete_via_native(key);
                let _io = self.vault_io_lock.lock().unwrap_or_else(|e| e.into_inner());
                if self.vault_path.exists()
                    && let Ok(vault) = self.get_or_fetch_portal_vault()
                {
                    let _ = vault.delete(key);
                }
            }
        }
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
        self.entries.lock().unwrap_or_else(|e| e.into_inner()).len()
    }
}

#[cfg(test)]
impl SecretStore for MemorySecretStore {
    fn store(&self, key: &str, secret: &str) -> Result<(), String> {
        self.entries
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .insert(key.to_string(), secret.to_string());
        Ok(())
    }
    fn lookup(&self, key: &str) -> Option<String> {
        self.entries
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .get(key)
            .cloned()
    }
    fn delete(&self, key: &str) -> Result<(), String> {
        self.entries
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .remove(key);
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

#[cfg(test)]
mod tests {
    use super::*;

    fn hex_to_bytes(s: &str) -> Vec<u8> {
        let clean: String = s.chars().filter(|c| !c.is_whitespace()).collect();
        (0..clean.len())
            .step_by(2)
            .map(|i| u8::from_str_radix(&clean[i..i + 2], 16).unwrap())
            .collect()
    }

    fn bytes_to_hex(b: &[u8]) -> String {
        b.iter().map(|x| format!("{x:02x}")).collect()
    }

    #[test]
    fn sha256_matches_nist_test_vectors() {
        assert_eq!(
            bytes_to_hex(&crypto::sha256(b"")),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
        );
        assert_eq!(
            bytes_to_hex(&crypto::sha256(b"abc")),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        );
    }

    #[test]
    fn chacha20_poly1305_matches_rfc8439_section_2_8_2_vector_and_rejects_tamper() {
        let key: [u8; 32] =
            hex_to_bytes("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f")
                .try_into()
                .unwrap();
        let nonce: [u8; 12] = hex_to_bytes("070000004041424344454647").try_into().unwrap();
        let aad = hex_to_bytes("50515253c0c1c2c3c4c5c6c7");
        let plaintext = b"Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";

        let expected_ct = hex_to_bytes(
            "d31a8d34648e60db7b86afbc53ef7ec2\
             a4aded51296e08fea9e2b5a736ee62d6\
             3dbea45e8ca9671282fafb69da92728b\
             1a71de0a9e060b2905d6a5b67ecd3b36\
             92ddbd7f2d778b8c9803aee328091b58\
             fab324e4fad675945585808b4831d7bc\
             3ff4def08e4b7a9de576d26586cec64b\
             6116",
        );
        let expected_tag: [u8; 16] = hex_to_bytes("1ae10b594f09e26a7e902ecbd0600691")
            .try_into()
            .unwrap();

        let (ct, tag) = crypto::chacha20_poly1305_encrypt(&key, &nonce, &aad, plaintext).unwrap();
        assert_eq!(ct, expected_ct);
        assert_eq!(tag, expected_tag);

        let dec = crypto::chacha20_poly1305_decrypt(&key, &nonce, &aad, &ct, &tag).unwrap();
        assert_eq!(dec, plaintext);

        let mut bad_ct = ct.clone();
        bad_ct[0] ^= 0x01;
        assert!(crypto::chacha20_poly1305_decrypt(&key, &nonce, &aad, &bad_ct, &tag).is_err());

        let mut bad_tag = tag;
        bad_tag[15] ^= 0x80;
        assert!(crypto::chacha20_poly1305_decrypt(&key, &nonce, &aad, &ct, &bad_tag).is_err());

        assert!(crypto::chacha20_poly1305_decrypt(&key, &nonce, b"wrong-aad", &ct, &tag).is_err());
    }

    #[cfg(unix)]
    #[test]
    fn dbus_session_address_parser_validates_uid_and_parses_variants() {
        let eps = dbus_session::resolve_session_bus_addresses(
            Some("unix:path=/run/user/1000/bus%20dir/sock,guid=abc"),
            None,
            1000,
            |p| (p == Path::new("/run/user/1000/bus dir/sock")).then_some(1000),
        );
        assert_eq!(
            eps,
            vec!["unix:path=/run/user/1000/bus%20dir/sock,guid=abc".to_string()]
        );

        let foreign = dbus_session::resolve_session_bus_addresses(
            Some("unix:path=/run/user/0/bus"),
            Some("/run/user/1000"),
            1000,
            |p| {
                if p == Path::new("/run/user/0/bus") {
                    Some(0)
                } else {
                    Some(1000)
                }
            },
        );
        assert_eq!(foreign, vec!["unix:path=/run/user/1000/bus".to_string()]);

        #[cfg(target_os = "linux")]
        {
            let abs = dbus_session::resolve_session_bus_addresses(
                Some("unix:abstract=/tmp/dbus-luma123"),
                None,
                1000,
                |_| None,
            );
            assert_eq!(abs, vec!["unix:abstract=/tmp/dbus-luma123".to_string()]);
        }
    }

    #[cfg(unix)]
    #[test]
    fn portal_encrypted_vault_roundtrip_0600_and_no_plaintext() {
        use std::os::unix::fs::PermissionsExt;

        let dir = std::env::temp_dir().join(format!(
            "luma_portal_vault_test_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let vault_path = dir.join(PORTAL_VAULT_FILE);
        let master = b"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        let vault = portal_secret::PortalEncryptedVault::new(vault_path.clone(), master);

        vault.store("src_a", "UltraSecretPassword!99").unwrap();
        vault.store("src_b", "JellyfinToken_XYZ").unwrap();

        let meta = std::fs::metadata(&vault_path).unwrap();
        assert_eq!(meta.permissions().mode() & 0o777, 0o600);
        let disk_bytes = std::fs::read(&vault_path).unwrap();
        assert!(
            !String::from_utf8_lossy(&disk_bytes).contains("UltraSecretPassword"),
            "Plaintext secret leaked into encrypted portal vault!"
        );

        assert_eq!(
            vault.lookup("src_a").unwrap().as_deref(),
            Some("UltraSecretPassword!99")
        );
        assert_eq!(
            vault.lookup("src_b").unwrap().as_deref(),
            Some("JellyfinToken_XYZ")
        );

        let wrong_vault = portal_secret::PortalEncryptedVault::new(
            vault_path.clone(),
            b"different-master-key-000000000000",
        );
        assert!(wrong_vault.lookup("src_a").is_err());

        vault.delete("src_a").unwrap();
        assert_eq!(vault.lookup("src_a").unwrap(), None);
        assert_eq!(
            vault.lookup("src_b").unwrap().as_deref(),
            Some("JellyfinToken_XYZ")
        );

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn zbus_p2p_secret_service_full_store_lookup_delete_roundtrip() {
        use tokio::net::UnixStream;
        use zbus::Guid;
        use zbus::connection::Builder;
        use zbus::interface;
        use zbus::zvariant::{OwnedObjectPath, OwnedValue};

        type OwnedSecret = (OwnedObjectPath, Vec<u8>, Vec<u8>, String);

        struct MockService {
            items: Arc<Mutex<HashMap<String, Vec<u8>>>>,
        }

        #[interface(name = "org.freedesktop.Secret.Service")]
        impl MockService {
            fn open_session(
                &self,
                _algorithm: &str,
                _input: zbus::zvariant::Value<'_>,
            ) -> (OwnedValue, OwnedObjectPath) {
                (
                    OwnedValue::from(zbus::zvariant::Str::from("")),
                    OwnedObjectPath::try_from("/org/freedesktop/secrets/session/s1").unwrap(),
                )
            }

            fn unlock(
                &self,
                objects: Vec<OwnedObjectPath>,
            ) -> (Vec<OwnedObjectPath>, OwnedObjectPath) {
                (objects, OwnedObjectPath::try_from("/").unwrap())
            }

            fn search_items(
                &self,
                attributes: HashMap<String, String>,
            ) -> (Vec<OwnedObjectPath>, Vec<OwnedObjectPath>) {
                let key = attributes.get("key").cloned().unwrap_or_default();
                let path = format!("/org/freedesktop/secrets/collection/default/{key}");
                let found = if self.items.lock().unwrap().contains_key(&path) {
                    vec![OwnedObjectPath::try_from(path).unwrap()]
                } else {
                    Vec::new()
                };
                (found, Vec::new())
            }

            fn get_secrets(
                &self,
                items: Vec<OwnedObjectPath>,
                session: OwnedObjectPath,
            ) -> HashMap<OwnedObjectPath, OwnedSecret> {
                let guard = self.items.lock().unwrap();
                let mut out = HashMap::new();
                for p in items {
                    if let Some(val) = guard.get(p.as_str()) {
                        out.insert(
                            p,
                            (
                                session.clone(),
                                Vec::new(),
                                val.clone(),
                                "text/plain".into(),
                            ),
                        );
                    }
                }
                out
            }
        }

        struct MockCollection {
            items: Arc<Mutex<HashMap<String, Vec<u8>>>>,
        }

        #[interface(name = "org.freedesktop.Secret.Collection")]
        impl MockCollection {
            fn create_item(
                &self,
                properties: HashMap<String, OwnedValue>,
                secret: OwnedSecret,
                _replace: bool,
            ) -> (OwnedObjectPath, OwnedObjectPath) {
                let mut key_attr = String::new();
                if let Some(attrs_val) = properties.get("org.freedesktop.Secret.Item.Attributes")
                    && let Ok(attrs) = HashMap::<String, String>::try_from(attrs_val.clone())
                    && let Some(k) = attrs.get("key")
                {
                    key_attr = k.clone();
                }
                let item_path = format!("/org/freedesktop/secrets/collection/default/{key_attr}");
                self.items
                    .lock()
                    .unwrap()
                    .insert(item_path.clone(), secret.2);
                (
                    OwnedObjectPath::try_from(item_path).unwrap(),
                    OwnedObjectPath::try_from("/").unwrap(),
                )
            }
        }

        struct MockItem {
            path: String,
            items: Arc<Mutex<HashMap<String, Vec<u8>>>>,
        }

        #[interface(name = "org.freedesktop.Secret.Item")]
        impl MockItem {
            fn delete(&self) -> OwnedObjectPath {
                self.items.lock().unwrap().remove(&self.path);
                OwnedObjectPath::try_from("/").unwrap()
            }
        }

        struct MockSession;

        #[interface(name = "org.freedesktop.Secret.Session")]
        impl MockSession {
            fn close(&self) {}
        }

        let (client_sock, server_sock) = UnixStream::pair().unwrap();
        let items = Arc::new(Mutex::new(HashMap::new()));
        let guid = Guid::generate();

        let (server_res, client_res) = tokio::join!(
            Builder::unix_stream(server_sock)
                .server(guid)
                .unwrap()
                .p2p()
                .serve_at(
                    "/org/freedesktop/secrets",
                    MockService {
                        items: items.clone(),
                    },
                )
                .unwrap()
                .serve_at(
                    "/org/freedesktop/secrets/aliases/default",
                    MockCollection {
                        items: items.clone(),
                    },
                )
                .unwrap()
                .serve_at(
                    "/org/freedesktop/secrets/collection/default/src_nas_1",
                    MockItem {
                        path: "/org/freedesktop/secrets/collection/default/src_nas_1".into(),
                        items,
                    },
                )
                .unwrap()
                .serve_at("/org/freedesktop/secrets/session/s1", MockSession)
                .unwrap()
                .build(),
            Builder::unix_stream(client_sock).p2p().build(),
        );
        let _server_conn = server_res.unwrap();
        let client_conn = zbus::blocking::Connection::from(client_res.unwrap());

        tokio::task::spawn_blocking(move || {
            let client = secret_service::SecretServiceClient::from_connection(client_conn).unwrap();
            client.store("src_nas_1", "MyWebDavPass#2026").unwrap();
            assert_eq!(
                client.lookup("src_nas_1").unwrap().as_deref(),
                Some("MyWebDavPass#2026")
            );
            client.store("src_nas_1", "RotatedPass#2027").unwrap();
            assert_eq!(
                client.lookup("src_nas_1").unwrap().as_deref(),
                Some("RotatedPass#2027")
            );
            client.delete("src_nas_1").unwrap();
            assert_eq!(client.lookup("src_nas_1").unwrap(), None);
            drop(client);
        })
        .await
        .unwrap();
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn zbus_p2p_portal_secret_scm_rights_and_early_signal_roundtrip() {
        use std::io::Write;
        use std::os::fd::OwnedFd;
        use tokio::net::UnixStream;
        use zbus::Guid;
        use zbus::connection::Builder;
        use zbus::interface;
        use zbus::object_server::SignalEmitter;
        use zbus::zvariant::{OwnedFd as ZOwnedFd, OwnedObjectPath, OwnedValue};

        struct MockPortal {
            master: Vec<u8>,
            emit_early: bool,
        }

        #[interface(name = "org.freedesktop.portal.Secret")]
        impl MockPortal {
            async fn retrieve_secret(
                &self,
                fd: ZOwnedFd,
                options: HashMap<String, OwnedValue>,
                #[zbus(connection)] conn: &zbus::Connection,
            ) -> zbus::fdo::Result<OwnedObjectPath> {
                let token = options
                    .get("handle_token")
                    .and_then(|v| String::try_from(v.clone()).ok())
                    .unwrap_or_else(|| "fallback".into());
                let req_path = format!("/org/freedesktop/portal/desktop/request/p2p/{token}");

                let std_fd: OwnedFd = fd.into();
                let mut f = std::fs::File::from(std_fd);
                f.write_all(&self.master)
                    .map_err(|e| zbus::fdo::Error::IOError(e.to_string()))?;
                drop(f);

                let obj_path = OwnedObjectPath::try_from(req_path.as_str())
                    .map_err(|e| zbus::fdo::Error::Failed(e.to_string()))?;
                let emitter = SignalEmitter::new(conn, obj_path.as_ref())
                    .map_err(|e| zbus::fdo::Error::Failed(e.to_string()))?;
                let empty: HashMap<String, OwnedValue> = HashMap::new();
                if self.emit_early {
                    emitter
                        .emit("org.freedesktop.portal.Request", "Response", &(0u32, empty))
                        .await
                        .map_err(|e| zbus::fdo::Error::Failed(e.to_string()))?;
                } else {
                    let conn_bg = conn.clone();
                    let obj_bg = obj_path.clone();
                    tokio::spawn(async move {
                        tokio::time::sleep(std::time::Duration::from_millis(15)).await;
                        if let Ok(em) = SignalEmitter::new(&conn_bg, obj_bg.as_ref()) {
                            let empty_bg: HashMap<String, OwnedValue> = HashMap::new();
                            let _ = em
                                .emit(
                                    "org.freedesktop.portal.Request",
                                    "Response",
                                    &(0u32, empty_bg),
                                )
                                .await;
                        }
                    });
                }
                Ok(obj_path)
            }
        }

        for (emit_early, expected) in [
            (
                false,
                b"PORTAL_MASTER_SECRET_64_BYTES_ABCDEFGHIJKLMNOPQRSTUVWXYZ01234567".to_vec(),
            ),
            (
                true,
                b"EARLY_SIGNAL_MASTER_SECRET_0123456789ABCDEF".to_vec(),
            ),
        ] {
            let (client_sock, server_sock) = UnixStream::pair().unwrap();
            let guid = Guid::generate();
            let master_srv = expected.clone();
            let (server_res, client_res) = tokio::join!(
                Builder::unix_stream(server_sock)
                    .server(guid)
                    .unwrap()
                    .p2p()
                    .serve_at(
                        "/org/freedesktop/portal/desktop",
                        MockPortal {
                            master: master_srv,
                            emit_early,
                        },
                    )
                    .unwrap()
                    .build(),
                Builder::unix_stream(client_sock).p2p().build(),
            );
            let _server_conn = server_res.unwrap();
            let client_conn = zbus::blocking::Connection::from(client_res.unwrap());

            let got = tokio::task::spawn_blocking(move || {
                portal_secret::retrieve_portal_master_secret_from_conn(client_conn).unwrap()
            })
            .await
            .unwrap();
            assert_eq!(got, expected);
        }
    }
}
