//! Pluggable remote media source providers (`MediaProvider` trait).
//!
//! Decouples WebDAV/OpenList, Jellyfin/Emby, HTTP, and IPTV subscription fetching into
//! clean provider modules while sharing SSRF protection, LNX-06 LAN proxy bypass, and
//! path-scoped credential safety.

pub mod iptv;
pub mod jellyfin_emby;
pub mod webdav;

use crate::db::RemoteSource;
use crate::media_io::BoxFuture;
use serde::Serialize;
use std::net::IpAddr;
use std::sync::OnceLock;
use std::time::Duration;
use url::Url;

pub const MAX_HTTP_RESPONSE_BYTES: usize = 8 * 1024 * 1024; // 8 MiB response body cap

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RemoteEntry {
    pub name: String,
    pub path: String,
    /// Credential-free playback URL (NEVER embeds user:pass@ or ?api_key=!)
    pub play_url: String,
    /// Ephemeral HTTP headers passed strictly in-memory to mpv http-header-fields
    pub http_headers: Vec<String>,
    pub source_id: i64,
    pub is_dir: bool,
    pub size_bytes: u64,
    #[serde(default)]
    pub duration_sec: f64,
    #[serde(default)]
    pub poster_url: String,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct StreamHandle {
    pub source_id: i64,
    pub play_url: String,
    pub http_headers: Vec<String>,
    pub redacted_headers: Vec<String>,
    pub credentials_redacted: bool,
    pub proxied: bool,
    pub confinement_mode: String,
    pub confinement_reason: String,
    pub stream_kind: String,
    pub cache_profile: String,
    pub content_type: String,
    pub total_size: Option<u64>,
    pub supports_ranges: bool,
    pub proxy_token: String,
}

#[derive(Debug, Clone)]
pub struct StreamResolveError {
    pub confinement_mode: String,
    pub confinement_reason: String,
    pub message: String,
}

/// Strips request URL (including any query-string credentials) from `reqwest::Error`
/// before returning or logging provider/media errors.
pub fn format_reqwest_error(err: reqwest::Error) -> String {
    err.without_url().to_string()
}

/// Pluggable remote source provider trait (implemented by WebDAV, Jellyfin/Emby, HTTP;
/// ready for future Plex, OpenSubsonic, SFTP, and SMB providers).
pub trait MediaProvider: Send + Sync {
    #[allow(dead_code)]
    fn protocol(&self) -> &'static str;
    fn test<'a>(&'a self, src: &'a RemoteSource) -> BoxFuture<'a, Result<String, String>>;
    fn browse<'a>(
        &'a self,
        src: &'a RemoteSource,
        subpath: &'a str,
    ) -> BoxFuture<'a, Result<Vec<RemoteEntry>, String>>;
    fn auth_headers(&self, src: &RemoteSource) -> Vec<String>;
}

pub struct HttpProvider;

impl MediaProvider for HttpProvider {
    fn protocol(&self) -> &'static str {
        "http"
    }

    fn test<'a>(&'a self, src: &'a RemoteSource) -> BoxFuture<'a, Result<String, String>> {
        Box::pin(async move {
            let base = src.url.trim_end_matches('/');
            let client = client_for_url(base);
            let resp = client
                .head(base)
                .send()
                .await
                .map_err(format_reqwest_error)?;
            if resp.status().is_success() || resp.status().as_u16() == 405 {
                Ok("HTTP 源可达".into())
            } else {
                Err(format_http_status_err("HTTP", resp.status()))
            }
        })
    }

    fn browse<'a>(
        &'a self,
        _src: &'a RemoteSource,
        _subpath: &'a str,
    ) -> BoxFuture<'a, Result<Vec<RemoteEntry>, String>> {
        Box::pin(async move {
            Err("仅 WebDAV / OpenList 与 Jellyfin / Emby 支持远程目录浏览".into())
        })
    }

    fn auth_headers(&self, _src: &RemoteSource) -> Vec<String> {
        Vec::new()
    }
}

pub fn provider_for_protocol(protocol: &str) -> Option<Box<dyn MediaProvider>> {
    match protocol {
        "webdav" => Some(Box::new(webdav::WebDavProvider)),
        "jellyfin" => Some(Box::new(jellyfin_emby::JellyfinEmbyProvider {
            kind: "jellyfin",
        })),
        "emby" => Some(Box::new(jellyfin_emby::JellyfinEmbyProvider {
            kind: "emby",
        })),
        "http" => Some(Box::new(HttpProvider)),
        _ => None,
    }
}

pub async fn test_source(src: &RemoteSource) -> Result<String, String> {
    match provider_for_protocol(src.protocol.as_str()) {
        Some(p) => p.test(src).await,
        None => Err(format!(
            "协议 {} 请通过本地挂载或 OpenList WebDAV 接入",
            src.protocol.to_uppercase()
        )),
    }
}

pub async fn browse_source(src: &RemoteSource, subpath: &str) -> Result<Vec<RemoteEntry>, String> {
    match provider_for_protocol(src.protocol.as_str()) {
        Some(p) => p.browse(src, subpath).await,
        None => Err("仅 WebDAV / OpenList 与 Jellyfin / Emby 支持远程目录浏览".into()),
    }
}

/// Strictly returns ephemeral auth headers ONLY when `target_url` shares the exact same origin
/// (scheme + host + port) AND stays within the registered source base path prefix.
/// Prevents both cross-origin and same-host sibling-path credential leaks.
pub fn auth_headers_for_source(src: &RemoteSource, target_url: &str) -> Vec<String> {
    let Ok(base_parsed) = Url::parse(&src.url) else {
        return Vec::new();
    };
    let Ok(target_parsed) = Url::parse(target_url) else {
        return Vec::new();
    };
    if base_parsed.origin() != target_parsed.origin() {
        return Vec::new();
    }
    let base_dec = urlencoding::decode(base_parsed.path())
        .map(|c| c.into_owned())
        .unwrap_or_else(|_| base_parsed.path().to_string());
    let target_dec = urlencoding::decode(target_parsed.path())
        .map(|c| c.into_owned())
        .unwrap_or_else(|_| target_parsed.path().to_string());
    let base_norm = normalize_url_path(&base_dec);
    let target_norm = normalize_url_path(&target_dec);
    if !base_norm.is_empty() && !is_path_under_base(&target_norm, &base_norm) {
        return Vec::new();
    }
    provider_for_protocol(src.protocol.as_str())
        .map(|p| p.auth_headers(src))
        .unwrap_or_default()
}

// ============================================================================
// Shared Network Security, LAN Proxy Bypass (LNX-06) & URL Helpers
// ============================================================================

pub fn is_restricted_ip(ip: IpAddr) -> bool {
    match ip {
        IpAddr::V4(v4) => {
            let oct = v4.octets();
            let is_cgnat = oct[0] == 100 && (oct[1] & 0b1100_0000) == 64; // 100.64.0.0/10
            let is_zero_net = oct[0] == 0; // 0.0.0.0/8
            v4.is_loopback()
                || v4.is_private()
                || v4.is_link_local()
                || v4.is_unspecified()
                || v4.is_broadcast()
                || v4.is_multicast()
                || is_cgnat
                || is_zero_net
        }
        IpAddr::V6(v6) => {
            if let Some(mapped) = v6.to_ipv4_mapped() {
                return is_restricted_ip(IpAddr::V4(mapped));
            }
            // Also guard deprecated IPv4-compatible IPv6 addresses (e.g. ::127.0.0.1)
            let segs = v6.segments();
            if segs[0] == 0
                && segs[1] == 0
                && segs[2] == 0
                && segs[3] == 0
                && segs[4] == 0
                && segs[5] == 0
                && !(segs[6] == 0 && (segs[7] == 0 || segs[7] == 1))
            {
                let v4 = std::net::Ipv4Addr::new(
                    (segs[6] >> 8) as u8,
                    (segs[6] & 0xff) as u8,
                    (segs[7] >> 8) as u8,
                    (segs[7] & 0xff) as u8,
                );
                if is_restricted_ip(IpAddr::V4(v4)) {
                    return true;
                }
            }
            let seg0 = segs[0];
            let is_ula = (seg0 & 0xfe00) == 0xfc00; // fc00::/7
            let is_link_local = (seg0 & 0xffc0) == 0xfe80; // fe80::/10
            v6.is_loopback() || v6.is_unspecified() || v6.is_multicast() || is_ula || is_link_local
        }
    }
}

pub fn is_restricted_hostname(host: &str) -> bool {
    let low = host.trim_end_matches('.').to_ascii_lowercase();
    low.is_empty()
        || low == "localhost"
        || low.ends_with(".localhost")
        || low.ends_with(".local")
        || low.ends_with(".internal")
        || low.ends_with(".home.arpa")
}

pub fn is_private_or_loopback_host(url: &Url) -> bool {
    match url.host() {
        Some(url::Host::Domain(d)) => is_restricted_hostname(d),
        Some(url::Host::Ipv4(ip)) => is_restricted_ip(IpAddr::V4(ip)),
        Some(url::Host::Ipv6(ip)) => is_restricted_ip(IpAddr::V6(ip)),
        None => true,
    }
}

fn is_lan_only_domain(host: &str) -> bool {
    let low = host.trim_end_matches('.').to_ascii_lowercase();
    !low.is_empty()
        && (!low.contains('.') || low.ends_with(".lan") || low.ends_with(".localdomain"))
}

/// Returns true for loopback, RFC1918, CGNAT, link-local, ULA, `.local`/`.internal`/
/// `.home.arpa`/`.lan`/`.localdomain`, and single-label LAN hostnames so NAS/WebDAV/
/// Jellyfin/Emby credentials NEVER leak to `HTTP_PROXY` / `HTTPS_PROXY` (LNX-06).
pub fn should_bypass_proxy(url: &Url) -> bool {
    if is_private_or_loopback_host(url) {
        return true;
    }
    matches!(url.host(), Some(url::Host::Domain(d)) if is_lan_only_domain(d))
}

pub fn ssrf_safe_redirect_policy() -> reqwest::redirect::Policy {
    reqwest::redirect::Policy::custom(|attempt| {
        if attempt.previous().len() >= 5 {
            return attempt.error("Too many HTTP redirects");
        }
        let dest = attempt.url();
        if !matches!(dest.scheme(), "http" | "https") {
            return attempt.error("Blocked redirect to unsupported URI scheme");
        }
        let origin_was_private = attempt
            .previous()
            .first()
            .is_some_and(is_private_or_loopback_host);
        if !origin_was_private && is_private_or_loopback_host(dest) {
            return attempt.error("Blocked SSRF redirect to private or loopback address");
        }
        attempt.follow()
    })
}

fn has_proxy_env() -> bool {
    [
        "HTTP_PROXY",
        "http_proxy",
        "HTTPS_PROXY",
        "https_proxy",
        "ALL_PROXY",
        "all_proxy",
    ]
    .iter()
    .any(|k| std::env::var(k).is_ok_and(|v| !v.trim().is_empty()))
}

pub fn format_http_status_err(prefix: &str, status: reqwest::StatusCode) -> String {
    if (status.as_u16() == 502 || status.as_u16() == 407) && has_proxy_env() {
        format!("{prefix} HTTP {status}（检测到系统代理，请检查代理状态或 NO_PROXY 绕过设置）")
    } else {
        format!("{prefix} HTTP {status}")
    }
}

fn shared_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .timeout(Duration::from_secs(12))
            .pool_max_idle_per_host(4)
            .redirect(ssrf_safe_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
    })
}

fn direct_lan_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .no_proxy()
            .timeout(Duration::from_secs(12))
            .pool_max_idle_per_host(4)
            .redirect(ssrf_safe_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
    })
}

pub fn client_for_url(raw_url: &str) -> &'static reqwest::Client {
    if Url::parse(raw_url.trim()).is_ok_and(|u| should_bypass_proxy(&u)) {
        direct_lan_client()
    } else {
        shared_client()
    }
}

pub async fn read_body_bounded(
    mut resp: reqwest::Response,
    max_bytes: usize,
) -> Result<Vec<u8>, String> {
    if let Some(cl) = resp.content_length()
        && cl > max_bytes as u64
    {
        return Err(format!(
            "远程响应体过大 ({cl} bytes > {max_bytes} bytes 限制)"
        ));
    }
    let mut buf = Vec::new();
    while let Some(chunk) = resp.chunk().await.map_err(format_reqwest_error)? {
        if buf.len().saturating_add(chunk.len()) > max_bytes {
            return Err(format!("远程响应体超过 {max_bytes} bytes 上限"));
        }
        buf.extend_from_slice(&chunk);
    }
    Ok(buf)
}

pub fn normalize_url_path(decoded: &str) -> String {
    let mut segs: Vec<&str> = Vec::new();
    for seg in decoded.split('/') {
        match seg {
            "" | "." => {}
            ".." => {
                segs.pop();
            }
            s => segs.push(s),
        }
    }
    segs.join("/")
}

pub fn encode_subpath_segments(subpath: &str) -> String {
    normalize_url_path(subpath)
        .split('/')
        .filter(|s| !s.is_empty())
        .map(|seg| urlencoding::encode(seg).into_owned())
        .collect::<Vec<_>>()
        .join("/")
}

pub fn strip_base_prefix<'a>(decoded_norm: &'a str, base_norm: &str) -> &'a str {
    if base_norm.is_empty() {
        return decoded_norm;
    }
    if decoded_norm == base_norm {
        return "";
    }
    if let Some(rest) = decoded_norm.strip_prefix(base_norm)
        && let Some(after_slash) = rest.strip_prefix('/')
    {
        return after_slash;
    }
    decoded_norm
}

pub fn is_path_under_base(decoded_norm: &str, base_norm: &str) -> bool {
    if base_norm.is_empty() {
        return false;
    }
    decoded_norm == base_norm
        || decoded_norm
            .strip_prefix(base_norm)
            .is_some_and(|r| r.starts_with('/'))
}
