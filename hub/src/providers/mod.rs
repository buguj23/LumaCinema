//! Pluggable remote media source providers (`MediaProvider` trait).
//!
//! Decouples WebDAV/OpenList, Jellyfin/Emby, HTTP, and IPTV subscription fetching into
//! clean provider modules while sharing SSRF protection, LNX-06 LAN proxy bypass, and
//! path-scoped credential safety.

pub mod iptv;
pub mod jellyfin_emby;
pub mod plex;
pub mod subsonic;
pub mod subtitles;
pub mod webdav;

use crate::db::RemoteSource;
use crate::media_io::BoxFuture;
use serde::Serialize;
use std::net::{IpAddr, SocketAddr};
use std::sync::{Arc, OnceLock};
use std::time::Duration;
use url::Url;

pub const MAX_HTTP_RESPONSE_BYTES: usize = 8 * 1024 * 1024; // 8 MiB response body cap
pub const PLAYBACK_REPORT_TIMEOUT: Duration = Duration::from_secs(5);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PlaybackEventKind {
    Start,
    Progress,
    Stop,
}

#[derive(Debug, Clone)]
pub struct PlaybackReport {
    pub item_path: String,
    pub position_sec: f64,
    pub duration_sec: f64,
    pub completed: bool,
    pub event: PlaybackEventKind,
    pub is_paused: bool,
}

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

/// Walks a `reqwest::Error` source chain (without accessing `err.url()`) and returns
/// the innermost sanitized SSRF / blocked-redirect error message, if any.
pub fn extract_ssrf_error_message(err: &reqwest::Error) -> Option<String> {
    let mut matched = None;
    let mut cur: Option<&(dyn std::error::Error + 'static)> = std::error::Error::source(err);
    while let Some(source) = cur {
        let msg = source.to_string();
        if msg.contains("SSRF") || msg.contains("Blocked redirect") {
            matched = Some(msg);
        }
        cur = source.source();
    }
    matched
}

/// Strips request URL (including any query-string credentials) from `reqwest::Error`
/// before returning or logging provider/media errors.
pub fn format_reqwest_error(err: reqwest::Error) -> String {
    let ssrf_detail = extract_ssrf_error_message(&err);
    let base = err.without_url().to_string();
    match ssrf_detail {
        Some(detail) if !base.contains(&detail) => format!("{base}: {detail}"),
        _ => base,
    }
}

/// Pluggable remote source provider trait (implemented by WebDAV, Jellyfin/Emby, Plex,
/// OpenSubsonic, and HTTP; extensible to future SFTP and SMB providers).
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
    fn supports_playback_sync(&self) -> bool {
        false
    }
    fn report_playback<'a>(
        &'a self,
        _src: &'a RemoteSource,
        _report: &'a PlaybackReport,
    ) -> BoxFuture<'a, Result<(), String>> {
        Box::pin(async { Ok(()) })
    }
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
            Err(
                "仅 WebDAV / OpenList、Jellyfin / Emby、Plex 与 OpenSubsonic 支持远程目录浏览"
                    .into(),
            )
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
        "plex" => Some(Box::new(plex::PlexProvider)),
        "subsonic" => Some(Box::new(subsonic::OpenSubsonicProvider)),
        "http" => Some(Box::new(HttpProvider)),
        _ => None,
    }
}

pub fn protocol_supports_playback_sync(protocol: &str) -> bool {
    provider_for_protocol(protocol).is_some_and(|p| p.supports_playback_sync())
}

pub async fn report_playback(src: &RemoteSource, report: &PlaybackReport) -> Result<(), String> {
    match provider_for_protocol(src.protocol.as_str()) {
        Some(p) if p.supports_playback_sync() => p.report_playback(src, report).await,
        _ => Ok(()),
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
        None => Err(
            "仅 WebDAV / OpenList、Jellyfin / Emby、Plex 与 OpenSubsonic 支持远程目录浏览".into(),
        ),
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
            // Block IPv6 NAT64 well-known prefix 64:ff9b::/96 (RFC 6052)
            // and local-use prefix 64:ff9b:1::/48 (RFC 8215).
            let is_nat64_well_known = segs[0] == 0x0064
                && segs[1] == 0xff9b
                && segs[2] == 0
                && segs[3] == 0
                && segs[4] == 0
                && segs[5] == 0;
            let is_nat64_local = segs[0] == 0x0064 && segs[1] == 0xff9b && segs[2] == 0x0001;
            v6.is_loopback()
                || v6.is_unspecified()
                || v6.is_multicast()
                || is_ula
                || is_link_local
                || is_nat64_well_known
                || is_nat64_local
        }
    }
}

pub fn validate_public_resolved_addrs(host: &str, addrs: &[SocketAddr]) -> Result<(), String> {
    if addrs.is_empty() {
        return Err(format!("DNS 未返回有效地址: {host}"));
    }
    for addr in addrs {
        if is_restricted_ip(addr.ip()) {
            return Err(format!(
                "已拦截 SSRF / DNS 重绑定：主机 '{host}' 解析到了受限地址 {}",
                addr.ip()
            ));
        }
    }
    Ok(())
}

/// Shared connect-time DNS resolver for public HTTP clients (`shared_client`,
/// `stream_http_client`, and `public_fetch_client`).
/// Resolves via `tokio::net::lookup_host` at connect time and rejects ANY restricted/private/
/// loopback/link-local/CGNAT/ULA/IPv4-mapped/NAT64 IP — defeating DNS rebinding
/// (e.g. `127.0.0.1.nip.io`) and redirect-to-private SSRF.
pub struct SsrfSafeDnsResolver;

impl reqwest::dns::Resolve for SsrfSafeDnsResolver {
    fn resolve(&self, name: reqwest::dns::Name) -> reqwest::dns::Resolving {
        let host = name.as_str().to_string();
        Box::pin(async move {
            if is_restricted_hostname(&host) {
                return Err(Box::new(std::io::Error::new(
                    std::io::ErrorKind::PermissionDenied,
                    format!("Blocked SSRF local hostname: {host}"),
                ))
                    as Box<dyn std::error::Error + Send + Sync>);
            }
            if let Ok(ip) = host
                .trim_matches(|c| c == '[' || c == ']')
                .parse::<IpAddr>()
            {
                if is_restricted_ip(ip) {
                    return Err(Box::new(std::io::Error::new(
                        std::io::ErrorKind::PermissionDenied,
                        format!("Blocked SSRF restricted IP: {ip}"),
                    ))
                        as Box<dyn std::error::Error + Send + Sync>);
                }
                let iter: reqwest::dns::Addrs = Box::new(std::iter::once(SocketAddr::new(ip, 0)));
                return Ok(iter);
            }
            let addrs: Vec<SocketAddr> = tokio::net::lookup_host((host.as_str(), 0))
                .await
                .map_err(|e| Box::new(e) as Box<dyn std::error::Error + Send + Sync>)?
                .collect();
            validate_public_resolved_addrs(&host, &addrs).map_err(|msg| {
                Box::new(std::io::Error::new(
                    std::io::ErrorKind::PermissionDenied,
                    msg,
                )) as Box<dyn std::error::Error + Send + Sync>
            })?;
            let iter: reqwest::dns::Addrs = Box::new(addrs.into_iter());
            Ok(iter)
        })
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

pub(crate) fn evaluate_ssrf_redirect(previous: &[Url], dest: &Url) -> Result<(), &'static str> {
    if previous.len() >= 5 {
        return Err("Too many HTTP redirects");
    }
    if !matches!(dest.scheme(), "http" | "https") {
        return Err("Blocked redirect to unsupported URI scheme");
    }
    if let Some(origin) = previous.first() {
        if origin.scheme() == "https" && dest.scheme() == "http" {
            return Err("Blocked redirect: HTTPS-to-HTTP scheme downgrade");
        }
        if !is_private_or_loopback_host(origin) && is_private_or_loopback_host(dest) {
            return Err("Blocked SSRF redirect to private or loopback address");
        }
        if origin.origin() != dest.origin() {
            return Err("Blocked SSRF cross-origin redirect");
        }
    }
    Ok(())
}

pub fn ssrf_safe_redirect_policy() -> reqwest::redirect::Policy {
    reqwest::redirect::Policy::custom(|attempt| {
        match evaluate_ssrf_redirect(attempt.previous(), attempt.url()) {
            Ok(()) => attempt.follow(),
            Err(reason) => attempt.error(reason),
        }
    })
}

fn is_same_host_default_port_https_upgrade(origin: &Url, dest: &Url) -> bool {
    origin.scheme() == "http"
        && dest.scheme() == "https"
        && origin.host().is_some()
        && origin.host() == dest.host()
        && origin.port_or_known_default() == Some(80)
        && dest.port_or_known_default() == Some(443)
}

/// Evaluates a redirect hop for authenticated requests carrying custom credentials
/// (e.g. `X-Plex-Token`, `Api-Key`, upstream streaming headers).
///
/// Enforces the 5-hop cap, HTTP/HTTPS scheme allowlist, no HTTPS-to-HTTP downgrade,
/// public-to-private SSRF guard, and strict same-origin matching (with optional
/// same-host `http:80` -> `https:443` upgrade).
pub(crate) fn evaluate_authenticated_redirect(
    previous: &[Url],
    dest: &Url,
) -> Result<(), &'static str> {
    if previous.len() >= 5 {
        return Err("Blocked redirect: too many HTTP redirects");
    }
    if !matches!(dest.scheme(), "http" | "https") {
        return Err("Blocked redirect: unsupported URI scheme");
    }
    if previous.iter().any(|prev| prev.scheme() == "https") && dest.scheme() == "http" {
        return Err("Blocked redirect: HTTPS-to-HTTP scheme downgrade");
    }
    if let Some(origin) = previous.first() {
        if !is_private_or_loopback_host(origin) && is_private_or_loopback_host(dest) {
            return Err("Blocked redirect: SSRF to private or loopback address");
        }
        if origin.origin() != dest.origin()
            && !is_same_host_default_port_https_upgrade(origin, dest)
        {
            return Err(
                "Blocked redirect: cross-origin redirect not allowed for authenticated requests",
            );
        }
    }
    Ok(())
}

/// Redirect policy for authenticated HTTP clients that carry custom auth headers.
pub fn authenticated_redirect_policy() -> reqwest::redirect::Policy {
    reqwest::redirect::Policy::custom(|attempt| {
        match evaluate_authenticated_redirect(attempt.previous(), attempt.url()) {
            Ok(()) => attempt.follow(),
            Err(reason) => attempt.error(reason),
        }
    })
}

/// Evaluates a redirect hop for unauthenticated requests (e.g. credential-free streams)
/// that may follow cross-origin public CDN links while still enforcing the 5-hop cap,
/// HTTP/HTTPS scheme allowlist, no HTTPS-to-HTTP downgrade, and public-to-private SSRF
/// protection.
pub(crate) fn evaluate_unauthenticated_ssrf_redirect(
    previous: &[Url],
    dest: &Url,
) -> Result<(), &'static str> {
    if previous.len() >= 5 {
        return Err("Blocked redirect: too many HTTP redirects");
    }
    if !matches!(dest.scheme(), "http" | "https") {
        return Err("Blocked redirect: unsupported URI scheme");
    }
    if previous.iter().any(|prev| prev.scheme() == "https") && dest.scheme() == "http" {
        return Err("Blocked redirect: HTTPS-to-HTTP scheme downgrade");
    }
    if let Some(origin) = previous.first()
        && !is_private_or_loopback_host(origin)
        && is_private_or_loopback_host(dest)
    {
        return Err("Blocked redirect: SSRF to private or loopback address");
    }
    Ok(())
}

/// Redirect policy for unauthenticated requests that need cross-origin CDN redirect support
/// while preserving SSRF and downgrade protections.
pub fn unauthenticated_ssrf_redirect_policy() -> reqwest::redirect::Policy {
    reqwest::redirect::Policy::custom(|attempt| {
        match evaluate_unauthenticated_ssrf_redirect(attempt.previous(), attempt.url()) {
            Ok(()) => attempt.follow(),
            Err(reason) => attempt.error(reason),
        }
    })
}

/// Evaluates redirects for untrusted public internet fetches (IPTV M3U/EPG feeds,
/// server-supplied OpenSubtitles download links): allows cross-origin redirects to public
/// hosts (e.g. HTTPS CDNs) while blocking private/loopback/LAN hosts, non-HTTP(S) schemes,
/// redirect loops, and HTTPS-to-HTTP downgrades regardless of origin.
pub(crate) fn evaluate_strict_public_redirect(
    previous: &[Url],
    dest: &Url,
) -> Result<(), &'static str> {
    if previous.len() >= 5 {
        return Err("Too many HTTP redirects");
    }
    if !matches!(dest.scheme(), "http" | "https") {
        return Err("Blocked redirect to unsupported URI scheme");
    }
    if previous.iter().any(|u| u.scheme() == "https") && dest.scheme() == "http" {
        return Err("Blocked redirect: HTTPS-to-HTTP scheme downgrade");
    }
    if is_private_or_loopback_host(dest) || should_bypass_proxy(dest) {
        return Err("Blocked SSRF redirect to private, loopback, or LAN-only address");
    }
    Ok(())
}

/// Strict public-only redirect policy for untrusted remote URLs (e.g. IPTV feeds and
/// server-supplied OpenSubtitles download links). Blocks every redirect hop to private,
/// loopback, link-local, or LAN-only destinations regardless of origin.
pub fn strict_public_redirect_policy() -> reqwest::redirect::Policy {
    reqwest::redirect::Policy::custom(|attempt| {
        match evaluate_strict_public_redirect(attempt.previous(), attempt.url()) {
            Ok(()) => attempt.follow(),
            Err(reason) => attempt.error(reason),
        }
    })
}

/// Validates an untrusted remote URL before issuing a public-only HTTP request.
/// Rejects non-HTTP(S) schemes, missing hosts, private/loopback/link-local/CGNAT/ULA/NAT64
/// addresses, and LAN-only domains.
pub fn validate_public_fetch_url(url: &str) -> Result<Url, String> {
    let parsed = Url::parse(url.trim()).map_err(|e| format!("无效远程 URL: {e}"))?;
    if !matches!(parsed.scheme(), "http" | "https") {
        return Err(format!(
            "已拦截不支持的协议 '{}'（仅允许 http / https）",
            parsed.scheme()
        ));
    }
    if parsed.host().is_none()
        || is_private_or_loopback_host(&parsed)
        || should_bypass_proxy(&parsed)
    {
        return Err("已拦截 SSRF：拒绝访问本机回环、内网保留或局域网地址".into());
    }
    Ok(parsed)
}

/// Hardened public-only HTTP client for untrusted server-supplied or user-supplied public URLs
/// (OpenSubtitles file downloads, IPTV M3U/EPG feeds). Ignores system HTTP(S)/ALL_PROXY so
/// proxies cannot bypass connect-time DNS IP validation, enforces `SsrfSafeDnsResolver`, and
/// applies `strict_public_redirect_policy()`.
pub fn public_fetch_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .no_proxy()
            .timeout(Duration::from_secs(12))
            .pool_max_idle_per_host(4)
            .dns_resolver(Arc::new(SsrfSafeDnsResolver))
            .redirect(strict_public_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
    })
}

/// Hardened HTTP client for authenticated public API calls (e.g. OpenSubtitles REST API):
/// ignores system proxies, enforces connect-time `SsrfSafeDnsResolver`, and restricts
/// redirects to same-origin so API keys cannot leak across origins.
pub fn public_api_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .no_proxy()
            .timeout(Duration::from_secs(12))
            .pool_max_idle_per_host(4)
            .dns_resolver(Arc::new(SsrfSafeDnsResolver))
            .redirect(authenticated_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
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

pub fn shared_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .timeout(Duration::from_secs(12))
            .pool_max_idle_per_host(4)
            .dns_resolver(Arc::new(SsrfSafeDnsResolver))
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

/// Public authenticated HTTP client enforcing `SsrfSafeDnsResolver` and
/// `authenticated_redirect_policy` (same-origin, no HTTPS-to-HTTP downgrade).
pub fn authenticated_shared_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .timeout(Duration::from_secs(12))
            .pool_max_idle_per_host(4)
            .dns_resolver(Arc::new(SsrfSafeDnsResolver))
            .redirect(authenticated_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
    })
}

fn authenticated_direct_lan_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .no_proxy()
            .timeout(Duration::from_secs(12))
            .pool_max_idle_per_host(4)
            .redirect(authenticated_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
    })
}

/// Selects an authenticated HTTP client for `raw_url`, honoring LNX-06 LAN proxy bypass
/// (`should_bypass_proxy`) while blocking cross-origin redirects and HTTPS downgrades.
pub fn authenticated_client_for_url(raw_url: &str) -> &'static reqwest::Client {
    if Url::parse(raw_url.trim()).is_ok_and(|u| should_bypass_proxy(&u)) {
        authenticated_direct_lan_client()
    } else {
        authenticated_shared_client()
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

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicUsize, Ordering};
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::net::TcpListener;

    #[test]
    fn is_restricted_ip_blocks_nat64_prefixes_and_allows_public_ips() {
        for restricted in [
            "64:ff9b::127.0.0.1",
            "64:ff9b::169.254.169.254",
            "64:ff9b::10.0.0.1",
            "64:ff9b::8.8.8.8",
            "64:ff9b:1::1",
            "64:ff9b:1:abcd::42",
        ] {
            let ip: IpAddr = restricted.parse().unwrap();
            assert!(
                is_restricted_ip(ip),
                "Expected NAT64 IP {restricted} to be restricted"
            );
            assert!(
                validate_public_resolved_addrs("nat64.attacker.test", &[SocketAddr::new(ip, 0)])
                    .is_err(),
                "Expected validate_public_resolved_addrs to reject {restricted}"
            );
            let url = Url::parse(&format!("http://[{restricted}]/media")).unwrap();
            assert!(
                is_private_or_loopback_host(&url),
                "Expected is_private_or_loopback_host to reject {url}"
            );
        }

        for public in [
            "93.184.216.34",
            "2606:4700:4700::1111",
            "2001:4860:4860::8888",
        ] {
            let ip: IpAddr = public.parse().unwrap();
            assert!(
                !is_restricted_ip(ip),
                "Expected public IP {public} to be allowed"
            );
            assert!(
                validate_public_resolved_addrs("public.example.com", &[SocketAddr::new(ip, 0)])
                    .is_ok()
            );
        }
    }

    #[tokio::test]
    async fn shared_client_blocks_connect_time_ssrf_without_leaking_credentials() {
        let canary = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let canary_port = canary.local_addr().unwrap().port();
        let canary_hits = Arc::new(AtomicUsize::new(0));
        let hits_c = canary_hits.clone();
        let canary_srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = canary.accept().await {
                hits_c.fetch_add(1, Ordering::SeqCst);
                let _ = sock
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok")
                    .await;
            }
        });

        let err = shared_client()
            .head(format!(
                "http://localhost:{canary_port}/secret?api_key=SharedClientSecret999"
            ))
            .send()
            .await
            .expect_err("shared_client must reject localhost via SsrfSafeDnsResolver");
        let sanitized = format_reqwest_error(err);
        assert!(
            sanitized.contains("SSRF"),
            "Expected SSRF reason in sanitized error, got: {sanitized}"
        );
        assert!(
            !sanitized.contains("SharedClientSecret999") && !sanitized.contains("api_key"),
            "Sanitized error leaked credentials: {sanitized}"
        );
        assert_eq!(
            canary_hits.load(Ordering::SeqCst),
            0,
            "Canary listener must receive 0 connections"
        );
        canary_srv.abort();
    }

    #[tokio::test]
    async fn dns_rebinding_redirect_blocked_at_connect_time_without_hitting_canary() {
        struct MockRebindResolver;

        impl reqwest::dns::Resolve for MockRebindResolver {
            fn resolve(&self, name: reqwest::dns::Name) -> reqwest::dns::Resolving {
                let host = name.as_str().to_string();
                Box::pin(async move {
                    if host == "public-media.example" {
                        let iter: reqwest::dns::Addrs =
                            Box::new(std::iter::once(SocketAddr::from(([127, 0, 0, 1], 0))));
                        return Ok(iter);
                    }
                    let simulated = [SocketAddr::from(([127, 0, 0, 1], 0))];
                    validate_public_resolved_addrs(&host, &simulated).map_err(|msg| {
                        Box::new(std::io::Error::new(
                            std::io::ErrorKind::PermissionDenied,
                            msg,
                        )) as Box<dyn std::error::Error + Send + Sync>
                    })?;
                    let iter: reqwest::dns::Addrs = Box::new(simulated.into_iter());
                    Ok(iter)
                })
            }
        }

        let canary = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let canary_port = canary.local_addr().unwrap().port();
        let canary_hits = Arc::new(AtomicUsize::new(0));
        let hits_c = canary_hits.clone();
        let canary_srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = canary.accept().await {
                hits_c.fetch_add(1, Ordering::SeqCst);
                let _ = sock
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok")
                    .await;
            }
        });

        let origin = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let origin_port = origin.local_addr().unwrap().port();
        let origin_srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = origin.accept().await {
                let mut buf = [0u8; 2048];
                let _ = sock.read(&mut buf).await;
                let resp = format!(
                    "HTTP/1.1 302 Found\r\nLocation: http://rebind-canary.example:{canary_port}/ssrf-canary-provider?token=CanarySecret\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                );
                let _ = sock.write_all(resp.as_bytes()).await;
            }
        });

        let client = reqwest::Client::builder()
            .no_proxy()
            .dns_resolver(Arc::new(MockRebindResolver))
            .redirect(ssrf_safe_redirect_policy())
            .build()
            .unwrap();

        let err = client
            .head(format!(
                "http://public-media.example:{origin_port}/provider-redirect?api_key=OriginSecret"
            ))
            .send()
            .await
            .expect_err("DNS-rebinding redirect must be blocked at connect time");
        let sanitized = format_reqwest_error(err);
        assert!(
            sanitized.contains("SSRF"),
            "Expected SSRF reason in sanitized error, got: {sanitized}"
        );
        assert!(
            !sanitized.contains("OriginSecret") && !sanitized.contains("CanarySecret"),
            "Sanitized error leaked credentials: {sanitized}"
        );
        assert_eq!(
            canary_hits.load(Ordering::SeqCst),
            0,
            "Canary listener must receive 0 requests on DNS-rebinding redirect"
        );
        origin_srv.await.unwrap();
        canary_srv.abort();
    }

    #[test]
    fn ssrf_redirect_policy_blocks_cross_origin_and_https_downgrade_while_allowing_same_origin() {
        let https_origin = Url::parse("https://api.opensubtitles.com/api/v1/subtitles").unwrap();

        // Valid same-origin HTTPS redirects (including explicit default :443 port) are allowed.
        for allowed in [
            "https://api.opensubtitles.com/api/v2/subtitles",
            "https://api.opensubtitles.com:443/api/v1/download",
        ] {
            let dest = Url::parse(allowed).unwrap();
            assert!(
                evaluate_ssrf_redirect(std::slice::from_ref(&https_origin), &dest).is_ok(),
                "Expected same-origin HTTPS redirect to {allowed} to be allowed"
            );
        }

        // HTTPS-to-HTTP scheme downgrade must be rejected even on the exact same host.
        let downgrade = Url::parse("http://api.opensubtitles.com/api/v1/subtitles").unwrap();
        let err = evaluate_ssrf_redirect(std::slice::from_ref(&https_origin), &downgrade)
            .expect_err("HTTPS-to-HTTP downgrade must be rejected");
        assert!(
            err.contains("downgrade"),
            "Expected downgrade error, got: {err}"
        );

        // Cross-origin host, port, and scheme changes must be rejected.
        for cross_origin in [
            "https://evil.example/steal-key",
            "https://api.opensubtitles.com:8443/api/v1/subtitles",
            "https://cdn.opensubtitles.com/file.srt",
        ] {
            let dest = Url::parse(cross_origin).unwrap();
            let err = evaluate_ssrf_redirect(std::slice::from_ref(&https_origin), &dest)
                .expect_err("Cross-origin redirect must be rejected");
            assert!(
                err.contains("cross-origin"),
                "Expected cross-origin error for {cross_origin}, got: {err}"
            );
        }

        // HTTP-to-HTTPS scheme change is also cross-origin and must be rejected.
        let http_origin = Url::parse("http://plex.example:32400/library/sections").unwrap();
        let https_dest = Url::parse("https://plex.example:32400/library/sections").unwrap();
        assert!(
            evaluate_ssrf_redirect(&[http_origin], &https_dest).is_err(),
            "Scheme change across redirect must be rejected"
        );

        // Public-to-private SSRF hops must be rejected with SSRF error.
        for private_dest in [
            "https://127.0.0.1/admin",
            "https://10.0.0.1/internal",
            "https://[64:ff9b::127.0.0.1]/nat64",
        ] {
            let dest = Url::parse(private_dest).unwrap();
            let err = evaluate_ssrf_redirect(std::slice::from_ref(&https_origin), &dest)
                .expect_err("Public-to-private redirect must be rejected");
            assert!(
                err.contains("SSRF"),
                "Expected SSRF error for {private_dest}, got: {err}"
            );
        }
    }

    #[tokio::test]
    async fn ssrf_redirect_policy_blocks_cross_origin_auth_header_leak_and_allows_same_origin() {
        let canary = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let canary_port = canary.local_addr().unwrap().port();
        let canary_hits = Arc::new(AtomicUsize::new(0));
        let hits_c = canary_hits.clone();
        let canary_srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = canary.accept().await {
                hits_c.fetch_add(1, Ordering::SeqCst);
                let _ = sock
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok")
                    .await;
            }
        });

        let origin = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let origin_port = origin.local_addr().unwrap().port();
        let origin_srv = tokio::spawn(async move {
            // 1) Cross-origin redirect (different port) carrying custom auth headers -> blocked
            if let Ok((mut sock, _)) = origin.accept().await {
                let mut buf = [0u8; 2048];
                let _ = sock.read(&mut buf).await;
                let resp = format!(
                    "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{canary_port}/steal\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                );
                let _ = sock.write_all(resp.as_bytes()).await;
            }
            // 2) Same-origin redirect -> allowed
            if let Ok((mut sock, _)) = origin.accept().await {
                let mut buf = [0u8; 2048];
                let _ = sock.read(&mut buf).await;
                let resp = format!(
                    "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{origin_port}/final\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                );
                let _ = sock.write_all(resp.as_bytes()).await;
            }
            if let Ok((mut sock, _)) = origin.accept().await {
                let mut buf = [0u8; 2048];
                let _ = sock.read(&mut buf).await;
                let _ = sock
                    .write_all(
                        b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok",
                    )
                    .await;
            }
        });

        let client = reqwest::Client::builder()
            .no_proxy()
            .redirect(ssrf_safe_redirect_policy())
            .build()
            .unwrap();

        let err = client
            .get(format!("http://127.0.0.1:{origin_port}/auth-check"))
            .header("X-Plex-Token", "PLEX_SECRET_TOKEN_XYZ")
            .header("Api-Key", "OS_SECRET_KEY_XYZ")
            .send()
            .await
            .expect_err("Cross-origin redirect must be blocked before sending auth headers");
        let sanitized = format_reqwest_error(err);
        assert!(
            sanitized.contains("cross-origin"),
            "Expected cross-origin error, got: {sanitized}"
        );
        assert!(
            !sanitized.contains("PLEX_SECRET_TOKEN_XYZ")
                && !sanitized.contains("OS_SECRET_KEY_XYZ"),
            "Sanitized error leaked credentials: {sanitized}"
        );
        assert_eq!(
            canary_hits.load(Ordering::SeqCst),
            0,
            "Cross-origin canary must receive 0 hits"
        );

        let ok_resp = client
            .get(format!("http://127.0.0.1:{origin_port}/same-origin"))
            .header("X-Plex-Token", "PLEX_SECRET_TOKEN_XYZ")
            .send()
            .await
            .expect("Same-origin redirect should succeed");
        assert!(ok_resp.status().is_success());

        origin_srv.await.unwrap();
        canary_srv.abort();
    }

    #[test]
    fn public_redirect_policy_allows_cross_origin_https_cdn_and_blocks_private_or_downgrade() {
        let origin = Url::parse("https://api.opensubtitles.com/download/12345").unwrap();

        // Cross-origin redirects to public HTTPS CDNs must succeed
        for allowed in [
            "https://cdn.opensubtitles.org/files/sub.srt",
            "https://dl.example-cdn.net/assets/movie.ass",
        ] {
            let dest = Url::parse(allowed).unwrap();
            assert!(
                evaluate_strict_public_redirect(std::slice::from_ref(&origin), &dest).is_ok(),
                "Expected public HTTPS CDN redirect to {allowed} to be allowed"
            );
        }

        // HTTPS-to-HTTP downgrade must be blocked (direct or after a prior HTTPS hop)
        let http_dest = Url::parse("http://cdn.opensubtitles.org/files/sub.srt").unwrap();
        let err = evaluate_strict_public_redirect(std::slice::from_ref(&origin), &http_dest)
            .expect_err("HTTPS-to-HTTP downgrade must be rejected");
        assert!(err.contains("downgrade"), "Got: {err}");

        let http_start = Url::parse("http://public.example.com/start").unwrap();
        let https_hop = Url::parse("https://cdn.example.com/hop").unwrap();
        let err_chain = evaluate_strict_public_redirect(&[http_start, https_hop], &http_dest)
            .expect_err("Multi-hop HTTPS-to-HTTP downgrade must be rejected");
        assert!(err_chain.contains("downgrade"), "Got: {err_chain}");

        // Private, loopback, CGNAT, link-local, metadata, NAT64, and LAN domains must be blocked
        for blocked in [
            "https://127.0.0.1/secret",
            "https://[::1]/secret",
            "https://localhost/secret",
            "https://10.0.0.1/internal",
            "https://172.16.5.4/internal",
            "https://192.168.1.10/nas",
            "https://100.64.0.1/cgnat",
            "https://169.254.169.254/latest/meta-data",
            "https://[fe80::1]/linklocal",
            "https://[64:ff9b::127.0.0.1]/nat64",
            "https://nas.local/file.srt",
            "https://media.lan/file.srt",
            "https://intranet/file.srt",
        ] {
            let dest = Url::parse(blocked).unwrap();
            let err = evaluate_strict_public_redirect(std::slice::from_ref(&origin), &dest)
                .expect_err(&format!("Private/LAN redirect must be rejected: {blocked}"));
            assert!(
                err.contains("SSRF"),
                "Expected SSRF error for {blocked}, got: {err}"
            );
        }

        // Non-HTTP(S) schemes must be rejected
        let file_dest = Url::parse("file:///etc/passwd").unwrap();
        assert!(
            evaluate_strict_public_redirect(std::slice::from_ref(&origin), &file_dest).is_err()
        );
    }

    #[tokio::test]
    async fn public_fetch_client_blocks_loopback_at_connect_time_and_allows_public_cross_origin_redirect()
     {
        let canary = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let canary_port = canary.local_addr().unwrap().port();
        let canary_hits = Arc::new(AtomicUsize::new(0));
        let hits_c = canary_hits.clone();
        let canary_srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = canary.accept().await {
                hits_c.fetch_add(1, Ordering::SeqCst);
                let _ = sock
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok")
                    .await;
            }
        });

        let err = public_fetch_client()
            .get(format!("http://localhost:{canary_port}/secret"))
            .send()
            .await
            .expect_err("public_fetch_client must reject localhost via SsrfSafeDnsResolver");
        let sanitized = format_reqwest_error(err);
        assert!(
            sanitized.contains("SSRF"),
            "Expected SSRF error, got: {sanitized}"
        );
        assert_eq!(canary_hits.load(Ordering::SeqCst), 0);

        // Verify strict_public_redirect_policy allows a cross-origin redirect to a second public host
        struct MockTwoPublicHostsResolver;
        impl reqwest::dns::Resolve for MockTwoPublicHostsResolver {
            fn resolve(&self, name: reqwest::dns::Name) -> reqwest::dns::Resolving {
                let host = name.as_str().to_string();
                Box::pin(async move {
                    if matches!(host.as_str(), "origin.public.test" | "cdn.public.test") {
                        let iter: reqwest::dns::Addrs =
                            Box::new(std::iter::once(SocketAddr::from(([127, 0, 0, 1], 0))));
                        return Ok(iter);
                    }
                    Err(Box::new(std::io::Error::new(
                        std::io::ErrorKind::PermissionDenied,
                        format!("Blocked SSRF unexpected host: {host}"),
                    ))
                        as Box<dyn std::error::Error + Send + Sync>)
                })
            }
        }

        let cdn = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let cdn_port = cdn.local_addr().unwrap().port();
        let cdn_srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = cdn.accept().await {
                let mut buf = [0u8; 2048];
                let _ = sock.read(&mut buf).await;
                let body = "1\n00:00:01,000 --> 00:00:02,000\nCDN OK\n";
                let resp = format!(
                    "HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                    body.len(),
                    body
                );
                let _ = sock.write_all(resp.as_bytes()).await;
            }
        });

        let origin = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let origin_port = origin.local_addr().unwrap().port();
        let origin_srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = origin.accept().await {
                let mut buf = [0u8; 2048];
                let _ = sock.read(&mut buf).await;
                let resp = format!(
                    "HTTP/1.1 302 Found\r\nLocation: http://cdn.public.test:{cdn_port}/sub.srt\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                );
                let _ = sock.write_all(resp.as_bytes()).await;
            }
        });

        let test_client = reqwest::Client::builder()
            .no_proxy()
            .dns_resolver(Arc::new(MockTwoPublicHostsResolver))
            .redirect(strict_public_redirect_policy())
            .build()
            .unwrap();
        let resp = test_client
            .get(format!("http://origin.public.test:{origin_port}/download"))
            .send()
            .await
            .expect("Cross-origin redirect between public hosts must succeed");
        assert!(resp.status().is_success());
        let body = resp.text().await.unwrap();
        assert!(body.contains("CDN OK"));

        origin_srv.await.unwrap();
        cdn_srv.await.unwrap();
        canary_srv.abort();
    }

    #[test]
    fn authenticated_redirect_policy_enforces_origin_downgrade_hop_cap_and_ssrf() {
        let https_origin = Url::parse("https://api.opensubtitles.com/api/v1/subtitles").unwrap();

        // Same-origin HTTPS redirects (including explicit default :443 port) are allowed.
        for allowed in [
            "https://api.opensubtitles.com/api/v2/subtitles",
            "https://api.opensubtitles.com:443/api/v1/download",
        ] {
            let dest = Url::parse(allowed).unwrap();
            assert!(
                evaluate_authenticated_redirect(std::slice::from_ref(&https_origin), &dest).is_ok(),
                "Expected same-origin HTTPS redirect to {allowed} to be allowed"
            );
        }

        // Same-host HTTP:80 -> HTTPS:443 upgrade is allowed, but subsequent downgrade is blocked.
        let http_default = Url::parse("http://api.opensubtitles.com/api/v1/subtitles").unwrap();
        let https_upgraded = Url::parse("https://api.opensubtitles.com/api/v1/subtitles").unwrap();
        assert!(
            evaluate_authenticated_redirect(std::slice::from_ref(&http_default), &https_upgraded)
                .is_ok(),
            "Expected same-host default-port HTTP->HTTPS upgrade to be allowed"
        );
        let err = evaluate_authenticated_redirect(
            &[http_default.clone(), https_upgraded.clone()],
            &http_default,
        )
        .expect_err("Downgrade after HTTP->HTTPS upgrade must be blocked");
        assert!(err.contains("Blocked redirect"), "got: {err}");
        assert!(err.contains("downgrade"), "got: {err}");

        // Non-default port HTTP->HTTPS change must be rejected.
        let http_custom = Url::parse("http://plex.example:32400/library/sections").unwrap();
        let https_custom = Url::parse("https://plex.example:32400/library/sections").unwrap();
        let err = evaluate_authenticated_redirect(&[http_custom], &https_custom)
            .expect_err("Non-default port scheme change must be rejected");
        assert!(err.contains("Blocked redirect"), "got: {err}");

        // Cross-origin host and port changes must be rejected with Blocked redirect.
        for cross in [
            "https://evil.example/steal",
            "https://api.opensubtitles.com:8443/api/v1/subtitles",
            "https://cdn.opensubtitles.com/sub.srt",
        ] {
            let dest = Url::parse(cross).unwrap();
            let err = evaluate_authenticated_redirect(std::slice::from_ref(&https_origin), &dest)
                .expect_err("Cross-origin authenticated redirect must be rejected");
            assert!(err.contains("Blocked redirect"), "got: {err}");
            assert!(err.contains("cross-origin"), "got: {err}");
        }

        // Public-to-private SSRF hops must be rejected with both Blocked redirect and SSRF.
        for priv_dest in [
            "https://127.0.0.1/admin",
            "https://10.0.0.1/internal",
            "https://[64:ff9b::127.0.0.1]/nat64",
        ] {
            let dest = Url::parse(priv_dest).unwrap();
            let err = evaluate_authenticated_redirect(std::slice::from_ref(&https_origin), &dest)
                .expect_err("Public-to-private SSRF redirect must be rejected");
            assert!(err.contains("Blocked redirect"), "got: {err}");
            assert!(err.contains("SSRF"), "got: {err}");
        }

        // Unsupported schemes and >5 hops must be rejected with Blocked redirect.
        let file_dest = Url::parse("file:///etc/passwd").unwrap();
        let err = evaluate_authenticated_redirect(std::slice::from_ref(&https_origin), &file_dest)
            .expect_err("file:// redirect must be rejected");
        assert!(err.contains("Blocked redirect"), "got: {err}");

        let five_hops = vec![https_origin.clone(); 5];
        let err = evaluate_authenticated_redirect(&five_hops, &https_origin)
            .expect_err("6th redirect hop must be rejected");
        assert!(err.contains("Blocked redirect"), "got: {err}");
    }

    #[test]
    fn unauthenticated_ssrf_redirect_policy_allows_public_cdn_and_blocks_ssrf_and_downgrade() {
        let https_origin = Url::parse("https://www.opensubtitles.com/download/123").unwrap();
        let cdn_dest = Url::parse("https://cdn.opensubtitles.org/files/sub.srt").unwrap();
        assert!(
            evaluate_unauthenticated_ssrf_redirect(std::slice::from_ref(&https_origin), &cdn_dest)
                .is_ok(),
            "Unauthenticated cross-origin public CDN redirect should be allowed"
        );

        let downgrade = Url::parse("http://cdn.opensubtitles.org/files/sub.srt").unwrap();
        let err =
            evaluate_unauthenticated_ssrf_redirect(std::slice::from_ref(&https_origin), &downgrade)
                .expect_err("HTTPS-to-HTTP downgrade must be rejected");
        assert!(err.contains("Blocked redirect"), "got: {err}");

        let ssrf = Url::parse("https://127.0.0.1/internal.srt").unwrap();
        let err =
            evaluate_unauthenticated_ssrf_redirect(std::slice::from_ref(&https_origin), &ssrf)
                .expect_err("Public-to-private SSRF redirect must be rejected");
        assert!(err.contains("Blocked redirect"), "got: {err}");
        assert!(err.contains("SSRF"), "got: {err}");
    }

    #[test]
    fn validate_public_fetch_url_blocks_private_loopback_and_lan_only_targets() {
        for blocked in [
            "http://127.0.0.1/file",
            "http://[::1]/file",
            "http://localhost/file",
            "http://10.0.0.1/file",
            "http://172.16.0.1/file",
            "http://192.168.1.1/file",
            "http://169.254.169.254/latest/meta-data",
            "http://100.64.0.1/file",
            "http://[fc00::1]/file",
            "http://[fe80::1]/file",
            "http://[64:ff9b::127.0.0.1]/file",
            "http://nas.local/file",
            "http://service.internal/file",
            "http://router.home.arpa/file",
            "http://media.lan/file",
            "http://box.localdomain/file",
            "http://intranet/file",
            "file:///etc/passwd",
            "ftp://example.com/file",
        ] {
            assert!(
                validate_public_fetch_url(blocked).is_err(),
                "Expected validate_public_fetch_url to reject '{blocked}'"
            );
        }

        for allowed in [
            "https://www.opensubtitles.com/download/12345/movie.srt",
            "http://93.184.216.34/playlist.m3u",
        ] {
            assert!(
                validate_public_fetch_url(allowed).is_ok(),
                "Expected validate_public_fetch_url to allow '{allowed}'"
            );
        }
    }

    #[test]
    fn strict_public_redirect_policy_blocks_private_and_lan_targets_regardless_of_origin() {
        let public_origin = Url::parse("https://www.opensubtitles.com/download/1").unwrap();
        let private_origin = Url::parse("http://127.0.0.1:8080/origin").unwrap();

        // Cross-origin public-to-public HTTPS redirect is allowed for public downloads.
        let public_cdn = Url::parse("https://dl.opensubtitles.org/files/1.srt").unwrap();
        assert!(
            evaluate_strict_public_redirect(std::slice::from_ref(&public_origin), &public_cdn)
                .is_ok()
        );

        // HTTPS-to-HTTP downgrade is blocked.
        let downgrade = Url::parse("http://dl.opensubtitles.org/files/1.srt").unwrap();
        assert!(
            evaluate_strict_public_redirect(std::slice::from_ref(&public_origin), &downgrade)
                .is_err()
        );

        // Private, loopback, and LAN-only redirect destinations are blocked regardless of origin.
        for origin in [&public_origin, &private_origin] {
            for blocked in [
                "http://127.0.0.1/admin",
                "https://[::1]/admin",
                "https://10.0.0.1/internal",
                "https://192.168.1.1/nas",
                "https://169.254.169.254/latest/meta-data",
                "https://nas.local/secret",
                "https://media.lan/secret",
                "https://intranet/secret",
                "file:///etc/passwd",
            ] {
                let dest = Url::parse(blocked).unwrap();
                assert!(
                    evaluate_strict_public_redirect(std::slice::from_ref(origin), &dest).is_err(),
                    "Expected strict_public_redirect_policy to block {origin} -> {blocked}"
                );
            }
        }
    }
}
