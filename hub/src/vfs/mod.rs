use crate::db::RemoteSource;
use base64::Engine;
use reqwest::Method;
use serde::Serialize;
use std::net::{IpAddr, SocketAddr};
use std::sync::{Arc, OnceLock};
use std::time::Duration;
use url::Url;

const MAX_HTTP_RESPONSE_BYTES: usize = 8 * 1024 * 1024; // 8 MiB response body cap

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

fn is_restricted_ip(ip: IpAddr) -> bool {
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

fn is_restricted_hostname(host: &str) -> bool {
    let low = host.trim_end_matches('.').to_ascii_lowercase();
    low.is_empty()
        || low == "localhost"
        || low.ends_with(".localhost")
        || low.ends_with(".local")
        || low.ends_with(".internal")
        || low.ends_with(".home.arpa")
}

fn is_private_or_loopback_host(url: &Url) -> bool {
    match url.host() {
        Some(url::Host::Domain(d)) => is_restricted_hostname(d),
        Some(url::Host::Ipv4(ip)) => is_restricted_ip(IpAddr::V4(ip)),
        Some(url::Host::Ipv6(ip)) => is_restricted_ip(IpAddr::V6(ip)),
        None => true,
    }
}

fn validate_public_resolved_addrs(host: &str, addrs: &[SocketAddr]) -> Result<(), String> {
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

/// Custom DNS resolver for public URL fetches (`fetch_text_url` / IPTV M3U subscriptions).
/// Resolves via `tokio::net::lookup_host` at connect time and rejects ANY restricted/private/
/// loopback/link-local/CGNAT/ULA/IPv4-mapped IP — completely defeating DNS rebinding
/// (e.g. `127.0.0.1.nip.io`) and redirect-to-private SSRF!
struct SsrfSafeDnsResolver;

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
            if let Ok(ip) = host.parse::<IpAddr>() {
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

fn ssrf_safe_redirect_policy() -> reqwest::redirect::Policy {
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
        // Block SSRF redirects from public URLs into loopback / RFC1918 / CGNAT / link-local / ULA
        if !origin_was_private && is_private_or_loopback_host(dest) {
            return attempt.error("Blocked SSRF redirect to private or loopback address");
        }
        attempt.follow()
    })
}

fn strict_public_redirect_policy() -> reqwest::redirect::Policy {
    reqwest::redirect::Policy::custom(|attempt| {
        if attempt.previous().len() >= 5 {
            return attempt.error("Too many HTTP redirects");
        }
        let dest = attempt.url();
        if !matches!(dest.scheme(), "http" | "https") {
            return attempt.error("Blocked redirect to unsupported URI scheme");
        }
        if is_private_or_loopback_host(dest) {
            return attempt.error("Blocked SSRF redirect to private or loopback address");
        }
        attempt.follow()
    })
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

fn format_http_status_err(prefix: &str, status: reqwest::StatusCode) -> String {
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

fn client_for_url(raw_url: &str) -> &'static reqwest::Client {
    if Url::parse(raw_url.trim()).is_ok_and(|u| should_bypass_proxy(&u)) {
        direct_lan_client()
    } else {
        shared_client()
    }
}

fn public_fetch_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .timeout(Duration::from_secs(12))
            .pool_max_idle_per_host(4)
            .dns_resolver(Arc::new(SsrfSafeDnsResolver))
            .redirect(strict_public_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
    })
}

pub fn validate_public_fetch_url(url: &str) -> Result<Url, String> {
    let parsed = Url::parse(url.trim()).map_err(|e| format!("无效远程 URL: {e}"))?;
    if !matches!(parsed.scheme(), "http" | "https") {
        return Err(format!(
            "已拦截不支持的协议 '{}'（仅允许 http / https）",
            parsed.scheme()
        ));
    }
    if parsed.host().is_none() || is_private_or_loopback_host(&parsed) {
        return Err("已拦截对本机回环或内网保留地址的 SSRF 请求".into());
    }
    Ok(parsed)
}

async fn read_body_bounded(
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
    while let Some(chunk) = resp.chunk().await.map_err(|e| e.to_string())? {
        if buf.len().saturating_add(chunk.len()) > max_bytes {
            return Err(format!("远程响应体超过 {max_bytes} bytes 上限"));
        }
        buf.extend_from_slice(&chunk);
    }
    Ok(buf)
}

fn normalize_url_path(decoded: &str) -> String {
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

fn encode_subpath_segments(subpath: &str) -> String {
    normalize_url_path(subpath)
        .split('/')
        .filter(|s| !s.is_empty())
        .map(|seg| urlencoding::encode(seg).into_owned())
        .collect::<Vec<_>>()
        .join("/")
}

fn webdav_auth_headers(user: &str, pass: &str) -> Vec<String> {
    if user.is_empty() && pass.is_empty() {
        return Vec::new();
    }
    let clean_user = user.replace(['\r', '\n'], "");
    let clean_pass = pass.replace(['\r', '\n'], "");
    let encoded =
        base64::engine::general_purpose::STANDARD.encode(format!("{clean_user}:{clean_pass}"));
    vec![format!("Authorization: Basic {encoded}")]
}

fn sanitize_header_token(raw: &str) -> String {
    raw.chars()
        .filter(|&c| !matches!(c, '\r' | '\n' | '"' | '\0'))
        .collect()
}

fn jellyfin_auth_header_value(secret: &str) -> String {
    let clean_secret = sanitize_header_token(secret);
    format!(
        "MediaBrowser Client=\"LumaCinema\", Device=\"Linux\", DeviceId=\"lumacinema-desktop\", Version=\"{}\", Token=\"{clean_secret}\"",
        env!("CARGO_PKG_VERSION")
    )
}

fn jellyfin_auth_headers(secret: &str) -> Vec<String> {
    if secret.is_empty() {
        return Vec::new();
    }
    vec![format!(
        "Authorization: {}",
        jellyfin_auth_header_value(secret)
    )]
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
    match src.protocol.as_str() {
        "webdav" => webdav_auth_headers(&src.username, &src.secret),
        "jellyfin" | "emby" => jellyfin_auth_headers(&src.secret),
        _ => Vec::new(),
    }
}

pub async fn test_source(src: &RemoteSource) -> Result<String, String> {
    let base = src.url.trim_end_matches('/');
    let client = client_for_url(base);

    match src.protocol.as_str() {
        "webdav" => {
            let propfind = Method::from_bytes(b"PROPFIND").map_err(|e| e.to_string())?;
            let mut req = client
                .request(propfind, format!("{base}/"))
                .header("Depth", "0");
            if !src.username.is_empty() || !src.secret.is_empty() {
                req = req.basic_auth(&src.username, Some(&src.secret));
            }
            let resp = req.send().await.map_err(|e| e.to_string())?;
            if resp.status().is_success() || resp.status().as_u16() == 207 {
                Ok("WebDAV 连接正常 (207 Multi-Status)".into())
            } else {
                Err(format_http_status_err("WebDAV", resp.status()))
            }
        }
        "jellyfin" | "emby" => {
            if src.secret.is_empty() {
                return Err("请填写 Jellyfin / Emby API Key 或 Access Token".into());
            }
            // Validate credentials against authenticated endpoint (NEVER /System/Info/Public which ignores invalid tokens!)
            let auth = jellyfin_auth_header_value(&src.secret);
            let me_resp = client
                .get(format!("{base}/Users/Me"))
                .header("Authorization", &auth)
                .send()
                .await
                .map_err(|e| e.to_string())?;
            if me_resp.status().is_success() {
                return Ok(format!(
                    "{} 鉴权通过，服务器在线",
                    src.protocol.to_uppercase()
                ));
            }
            if me_resp.status().as_u16() == 401 || me_resp.status().as_u16() == 403 {
                return Err(format!(
                    "{} 鉴权失败 (HTTP {})：请检查 Token / API Key",
                    src.protocol.to_uppercase(),
                    me_resp.status()
                ));
            }
            // Server-level API Keys (non-user-bound) may return 400/404 on /Users/Me -> verify /System/Info with auth
            let info_resp = client
                .get(format!("{base}/System/Info"))
                .header("Authorization", &auth)
                .send()
                .await
                .map_err(|e| e.to_string())?;
            if info_resp.status().is_success() {
                Ok(format!(
                    "{} 鉴权通过，服务器在线",
                    src.protocol.to_uppercase()
                ))
            } else {
                Err(format_http_status_err(
                    &src.protocol.to_uppercase(),
                    info_resp.status(),
                ))
            }
        }
        "http" => {
            let resp = client.head(base).send().await.map_err(|e| e.to_string())?;
            if resp.status().is_success() || resp.status().as_u16() == 405 {
                Ok("HTTP 源可达".into())
            } else {
                Err(format_http_status_err("HTTP", resp.status()))
            }
        }
        other => Err(format!(
            "协议 {} 请通过本地挂载或 OpenList WebDAV 接入",
            other.to_uppercase()
        )),
    }
}

async fn discover_jellyfin_user_id(
    client: &reqwest::Client,
    base: &str,
    token: &str,
    preferred_user: &str,
) -> Option<String> {
    let auth = jellyfin_auth_header_value(token);
    // Prefer /Users/Me first so non-admin user tokens work cleanly without requiring /Users admin listing
    if let Ok(me_resp) = client
        .get(format!("{base}/Users/Me"))
        .header("Authorization", &auth)
        .send()
        .await
        && me_resp.status().is_success()
        && let Ok(bytes) = read_body_bounded(me_resp, MAX_HTTP_RESPONSE_BYTES).await
        && let Ok(me) = serde_json::from_slice::<serde_json::Value>(&bytes)
        && let Some(id) = me
            .get("Id")
            .and_then(|v| v.as_str())
            .filter(|s| !s.is_empty())
    {
        return Some(id.to_string());
    }

    let resp = client
        .get(format!("{base}/Users"))
        .header("Authorization", &auth)
        .send()
        .await
        .ok()?;
    if !resp.status().is_success() {
        return None;
    }
    let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES)
        .await
        .ok()?;
    let users: serde_json::Value = serde_json::from_slice(&bytes).ok()?;
    let arr = users.as_array()?;
    if !preferred_user.is_empty() {
        for u in arr {
            let name = u.get("Name").and_then(|v| v.as_str()).unwrap_or("");
            if name.eq_ignore_ascii_case(preferred_user)
                && let Some(id) = u.get("Id").and_then(|v| v.as_str())
            {
                return Some(id.to_string());
            }
        }
    }
    arr.first()
        .and_then(|u| u.get("Id"))
        .and_then(|v| v.as_str())
        .map(str::to_string)
}

pub async fn browse_source(src: &RemoteSource, subpath: &str) -> Result<Vec<RemoteEntry>, String> {
    let base = src.url.trim_end_matches('/');
    let client = client_for_url(base);

    match src.protocol.as_str() {
        "webdav" => {
            let clean_sub = subpath.trim_matches('/');
            let encoded_sub = encode_subpath_segments(clean_sub);
            let target = if encoded_sub.is_empty() {
                format!("{base}/")
            } else {
                format!("{base}/{encoded_sub}/")
            };
            let propfind = Method::from_bytes(b"PROPFIND").map_err(|e| e.to_string())?;
            let mut req = client.request(propfind, &target).header("Depth", "1");
            if !src.username.is_empty() || !src.secret.is_empty() {
                req = req.basic_auth(&src.username, Some(&src.secret));
            }
            let resp = req.send().await.map_err(|e| e.to_string())?;
            if !resp.status().is_success() && resp.status().as_u16() != 207 {
                return Err(format_http_status_err(
                    "WebDAV PROPFIND failed:",
                    resp.status(),
                ));
            }
            let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES).await?;
            let xml =
                String::from_utf8(bytes).map_err(|e| format!("WebDAV UTF-8 解码失败: {e}"))?;
            parse_webdav_multistatus(&xml, base, clean_sub, &src.username, &src.secret, src.id)
        }
        "jellyfin" | "emby" => {
            if src.secret.is_empty() {
                return Err("请在添加服务器时填写 API Key / Access Token".into());
            }
            let user_id = discover_jellyfin_user_id(client, base, &src.secret, &src.username).await;
            let parent_q = if subpath.trim().is_empty() {
                String::new()
            } else {
                format!("&ParentId={}", urlencoding::encode(subpath.trim()))
            };

            let headers = jellyfin_auth_headers(&src.secret);
            let mut out = Vec::new();
            let page_size: usize = 200;
            let max_items: usize = 2000;
            let mut start_index: usize = 0;

            while start_index < max_items {
                // Modern Jellyfin 10.9+/10.10+ /Items?userId=... API with MediaSources & artwork fields
                let user_q = match &user_id {
                    Some(uid) => format!("&userId={}", urlencoding::encode(uid)),
                    None => String::new(),
                };
                let endpoint = format!(
                    "{base}/Items?Recursive=false&Fields=MediaSources,PrimaryImageAspectRatio&IncludeItemTypes=Folder,CollectionFolder,BoxSet,Movie,Series,Season,Episode,MusicAlbum,Audio{user_q}{parent_q}&StartIndex={start_index}&Limit={page_size}"
                );
                let resp = client
                    .get(&endpoint)
                    .header("Authorization", jellyfin_auth_header_value(&src.secret))
                    .send()
                    .await
                    .map_err(|e| e.to_string())?;
                if !resp.status().is_success() {
                    return Err(format!("Jellyfin/Emby HTTP {}", resp.status()));
                }
                let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES).await?;
                let json: serde_json::Value =
                    serde_json::from_slice(&bytes).map_err(|e| e.to_string())?;
                let total_records = json
                    .get("TotalRecordCount")
                    .and_then(|v| v.as_u64())
                    .unwrap_or(0) as usize;
                let arr = match json.get("Items").and_then(|v| v.as_array()) {
                    Some(a) if !a.is_empty() => a,
                    _ => break,
                };
                for item in arr {
                    let id = item.get("Id").and_then(|v| v.as_str()).unwrap_or("");
                    let name = item
                        .get("Name")
                        .and_then(|v| v.as_str())
                        .unwrap_or("Untitled");
                    let item_type = item.get("Type").and_then(|v| v.as_str()).unwrap_or("");
                    let is_folder = item
                        .get("IsFolder")
                        .and_then(|v| v.as_bool())
                        .unwrap_or(false)
                        || matches!(
                            item_type,
                            "BoxSet"
                                | "MusicAlbum"
                                | "Folder"
                                | "CollectionFolder"
                                | "Series"
                                | "Season"
                        );
                    let enc_id = urlencoding::encode(id);
                    let play_url = if is_folder || id.is_empty() {
                        String::new()
                    } else if item_type == "Audio" {
                        format!("{base}/Audio/{enc_id}/stream?static=true")
                    } else {
                        format!("{base}/Videos/{enc_id}/stream?static=true")
                    };
                    let size_bytes = item
                        .get("MediaSources")
                        .and_then(|ms| ms.as_array())
                        .and_then(|a| a.first())
                        .and_then(|s| s.get("Size"))
                        .and_then(|v| v.as_u64())
                        .unwrap_or(0);
                    let duration_sec = item
                        .get("RunTimeTicks")
                        .and_then(|v| v.as_u64())
                        .map(|t| (t as f64) / 10_000_000.0)
                        .unwrap_or(0.0);
                    let primary_tag = item
                        .get("ImageTags")
                        .and_then(|t| t.get("Primary"))
                        .and_then(|v| v.as_str())
                        .unwrap_or("");
                    let poster_url = if !primary_tag.is_empty() && !id.is_empty() {
                        format!(
                            "{base}/Items/{enc_id}/Images/Primary?fillWidth=320&quality=88&tag={}",
                            urlencoding::encode(primary_tag)
                        )
                    } else {
                        String::new()
                    };
                    out.push(RemoteEntry {
                        name: name.to_string(),
                        path: id.to_string(),
                        play_url,
                        http_headers: if is_folder {
                            Vec::new()
                        } else {
                            headers.clone()
                        },
                        source_id: src.id,
                        is_dir: is_folder,
                        size_bytes,
                        duration_sec,
                        poster_url,
                    });
                }
                start_index += arr.len();
                if arr.len() < page_size || (total_records > 0 && start_index >= total_records) {
                    break;
                }
            }

            out.sort_by(|a, b| {
                b.is_dir
                    .cmp(&a.is_dir)
                    .then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase()))
            });
            Ok(out)
        }
        _ => Err("仅 WebDAV / OpenList 与 Jellyfin / Emby 支持远程目录浏览".into()),
    }
}

pub async fn fetch_text_url(url: &str) -> Result<String, String> {
    let parsed = validate_public_fetch_url(url)?;
    let client = public_fetch_client();
    let resp = client.get(parsed).send().await.map_err(|e| e.to_string())?;
    if !resp.status().is_success() {
        return Err(format!("HTTP {}", resp.status()));
    }
    let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES).await?;
    String::from_utf8(bytes).map_err(|e| format!("响应 UTF-8 编码错误: {e}"))
}

fn strip_base_prefix<'a>(decoded_norm: &'a str, base_norm: &str) -> &'a str {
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

fn is_path_under_base(decoded_norm: &str, base_norm: &str) -> bool {
    if base_norm.is_empty() {
        return false;
    }
    decoded_norm == base_norm
        || decoded_norm
            .strip_prefix(base_norm)
            .is_some_and(|r| r.starts_with('/'))
}

/// Namespace-agnostic, UTF-8-safe WebDAV PROPFIND multistatus parser built on `roxmltree`.
/// Security & correctness invariants:
/// - Handles any XML namespace prefix (`D:`, `d:`, `lp1:`, `ns0:`, default `DAV:`)
/// - Decodes XML entities (`&amp;`, `&lt;`, etc.) cleanly and normalizes `..` path traversal segments
/// - Rejects non-`http`/`https` absolute `<href>` schemes and honors `<propstat><status>` 200 OK filtering
/// - Strict `/` segment boundary in `strip_base_prefix` (`/dav` never truncates `/dav2/...`)
/// - NEVER attaches `Authorization: Basic` to any origin different from `base_url`'s origin (blocks SSRF/credential theft!)
/// - Rewrites reverse-proxy internal loopback/RFC1918 backend hrefs back to `base_url`'s origin cleanly
pub fn parse_webdav_multistatus(
    xml: &str,
    base_url: &str,
    current_sub: &str,
    user: &str,
    pass: &str,
    source_id: i64,
) -> Result<Vec<RemoteEntry>, String> {
    let doc = roxmltree::Document::parse(xml).map_err(|e| format!("WebDAV XML 解析失败: {e}"))?;
    let base_parsed = Url::parse(base_url).map_err(|e| format!("无效 WebDAV URL: {e}"))?;
    let origin = base_parsed.origin().ascii_serialization();
    let base_path_decoded = urlencoding::decode(base_parsed.path())
        .map(|c| c.into_owned())
        .unwrap_or_else(|_| base_parsed.path().to_string());
    let base_norm_owned = normalize_url_path(&base_path_decoded);
    let base_norm = base_norm_owned.as_str();
    let sub_norm_owned = normalize_url_path(current_sub);
    let sub_norm = sub_norm_owned.as_str();
    let self_norm = match (base_norm.is_empty(), sub_norm.is_empty()) {
        (true, true) => String::new(),
        (false, true) => base_norm.to_string(),
        (true, false) => sub_norm.to_string(),
        (false, false) => format!("{base_norm}/{sub_norm}"),
    };

    let headers = webdav_auth_headers(user, pass);
    let mut entries = Vec::new();

    for resp_node in doc
        .descendants()
        .filter(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("response"))
    {
        let href_raw = match resp_node
            .descendants()
            .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("href"))
            .and_then(|n| n.text())
        {
            Some(t) => t.trim(),
            None => continue,
        };
        if href_raw.is_empty() {
            continue;
        }

        // Inspect <propstat><status> if present: collect only 2xx propstats (or all if server omitted <status>)
        let propstats: Vec<_> = resp_node
            .children()
            .filter(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("propstat"))
            .collect();
        let ok_propstats: Vec<_> = if propstats.is_empty() {
            vec![resp_node]
        } else {
            let mut ok_list = Vec::new();
            let mut saw_any_status = false;
            for ps in &propstats {
                let status_txt = ps
                    .children()
                    .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("status"))
                    .and_then(|n| n.text())
                    .map(str::trim);
                match status_txt {
                    Some(st) => {
                        saw_any_status = true;
                        if st.contains(" 200 ") || st.contains(" 207 ") || st.ends_with(" 200") {
                            ok_list.push(*ps);
                        }
                    }
                    None => ok_list.push(*ps),
                }
            }
            if saw_any_status && ok_list.is_empty() {
                continue;
            }
            ok_list
        };

        // Inspect absolute vs relative <href> with strict scheme & origin boundary enforcement
        let parsed_abs = Url::parse(href_raw).ok();
        if let Some(ref abs) = parsed_abs
            && !matches!(abs.scheme(), "http" | "https")
        {
            continue;
        }
        let href_path_raw = match &parsed_abs {
            Some(abs) => abs.path().to_string(),
            None => href_raw.to_string(),
        };

        let decoded_path = urlencoding::decode(&href_path_raw)
            .map(|c| c.into_owned())
            .unwrap_or_else(|_| href_path_raw.clone());
        let decoded_norm_owned = normalize_url_path(&decoded_path);
        let decoded_norm = decoded_norm_owned.as_str();

        // Skip the directory itself (prevents infinite self-nesting even with absolute href!)
        if decoded_norm == self_norm || decoded_norm.is_empty() {
            continue;
        }

        let has_collection = ok_propstats.iter().any(|ps| {
            ps.descendants()
                .any(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("collection"))
        });
        let is_dir = has_collection || href_path_raw.ends_with('/');

        let display_name = ok_propstats.iter().find_map(|ps| {
            ps.descendants()
                .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("displayname"))
                .and_then(|n| n.text())
                .map(str::trim)
                .filter(|s| !s.is_empty())
                .map(str::to_string)
        });

        let fallback_name = decoded_norm
            .rsplit('/')
            .next()
            .unwrap_or("")
            .trim()
            .to_string();
        let name = display_name.unwrap_or(fallback_name);
        if name.is_empty() {
            continue;
        }

        let rel_path = strip_base_prefix(decoded_norm, base_norm).to_string();

        let encoded_full_path = decoded_norm
            .split('/')
            .filter(|s| !s.is_empty())
            .map(|seg| urlencoding::encode(seg).into_owned())
            .collect::<Vec<_>>()
            .join("/");

        // Cross-origin & reverse-proxy origin decision:
        // 1. Relative href or same origin (within base_norm) -> use `origin`, allow auth headers
        // 2. Different origin that looks like a reverse-proxy backend (private/loopback backend
        //    under same `base_norm` or same hostname with http<->https) -> rewrite to `origin`, allow auth headers
        // 3. Untrusted third-party origin (e.g. `http://attacker.evil:9999/steal.mkv`) -> NEVER attach auth headers!
        let under_base = base_norm.is_empty() || is_path_under_base(decoded_norm, base_norm);
        let (effective_origin, allow_auth_headers) = match &parsed_abs {
            None => (origin.clone(), under_base),
            Some(abs) => {
                let mut clean_abs = abs.clone();
                let _ = clean_abs.set_username("");
                let _ = clean_abs.set_password(None);
                let abs_origin = clean_abs.origin().ascii_serialization();
                if abs_origin == origin {
                    (origin.clone(), under_base)
                } else {
                    let same_host =
                        abs.host_str().is_some() && abs.host_str() == base_parsed.host_str();
                    let reverse_proxy_backend = (same_host && under_base)
                        || (is_private_or_loopback_host(abs)
                            && is_path_under_base(decoded_norm, base_norm));
                    if reverse_proxy_backend {
                        (origin.clone(), true)
                    } else {
                        (abs_origin, false)
                    }
                }
            }
        };

        let play_url = if is_dir {
            String::new()
        } else {
            format!("{effective_origin}/{encoded_full_path}")
        };

        let entry_headers = if is_dir || !allow_auth_headers {
            Vec::new()
        } else {
            headers.clone()
        };

        let size_bytes = ok_propstats
            .iter()
            .find_map(|ps| {
                ps.descendants()
                    .find(|n| {
                        n.is_element()
                            && n.tag_name().name().eq_ignore_ascii_case("getcontentlength")
                    })
                    .and_then(|n| n.text())
                    .and_then(|s| s.trim().parse::<u64>().ok())
            })
            .unwrap_or(0);

        entries.push(RemoteEntry {
            name,
            path: rel_path,
            play_url,
            http_headers: entry_headers,
            source_id: if allow_auth_headers { source_id } else { 0 },
            is_dir,
            size_bytes,
            duration_sec: 0.0,
            poster_url: String::new(),
        });
    }

    entries.sort_by(|a, b| {
        b.is_dir
            .cmp(&a.is_dir)
            .then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase()))
    });
    Ok(entries)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn webdav_utf8_no_panic_after_short_response_tag() {
        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
<multistatus xmlns="DAV:"><response><href>/dav/</href><propstat><prop><resourcetype><collection/></resourcetype></prop></propstat></response><!--中文注释--><response><href>/dav/%E4%B8%AD%E6%96%87%E7%94%B5%E5%BD%B1.mkv</href><propstat><prop><getcontentlength>12345</getcontentlength></prop></propstat></response></multistatus>"#;
        let res =
            parse_webdav_multistatus(xml, "http://127.0.0.1:5244/dav", "", "alice", "s3cr3t", 42)
                .unwrap();
        assert_eq!(res.len(), 1);
        assert_eq!(res[0].name, "中文电影.mkv");
        assert_eq!(res[0].size_bytes, 12345);
        assert_eq!(res[0].source_id, 42);
        assert!(
            !res[0].play_url.contains("s3cr3t"),
            "Credentials leaked into play_url!"
        );
        assert!(
            !res[0].play_url.contains("alice"),
            "Username leaked into play_url!"
        );
        assert_eq!(res[0].http_headers.len(), 1);
        assert!(res[0].http_headers[0].starts_with("Authorization: Basic "));
    }

    #[test]
    fn webdav_absolute_href_entities_and_lp1_namespace() {
        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
<D:multistatus xmlns:D="DAV:" xmlns:lp1="DAV:" xmlns:ns0="DAV:">
  <D:response>
    <D:href>http://127.0.0.1:8080/abs/</D:href>
    <D:propstat><D:prop><lp1:resourcetype><ns0:collection/></lp1:resourcetype></D:prop></D:propstat>
  </D:response>
  <D:response>
    <D:href>http://127.0.0.1:8080/abs/Movie%20&amp;%202.mkv</D:href>
    <D:propstat><D:prop><lp1:getcontentlength>999999</lp1:getcontentlength><lp1:resourcetype/></D:prop></D:propstat>
  </D:response>
</D:multistatus>"#;
        let res =
            parse_webdav_multistatus(xml, "http://127.0.0.1:8080/abs", "", "u", "p", 7).unwrap();
        assert_eq!(res.len(), 1);
        assert_eq!(res[0].name, "Movie & 2.mkv");
        assert_eq!(res[0].size_bytes, 999999);
        assert_eq!(
            res[0].play_url,
            "http://127.0.0.1:8080/abs/Movie%20%26%202.mkv"
        );
        assert_eq!(res[0].http_headers.len(), 1);
    }

    #[test]
    fn webdav_blocks_cross_origin_auth_leak_and_prefix_collision() {
        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
<D:multistatus xmlns:D="DAV:">
  <D:response>
    <D:href>http://attacker.evil:9999/steal.mkv</D:href>
    <D:propstat><D:prop><D:getcontentlength>100</D:getcontentlength></D:prop></D:propstat>
  </D:response>
  <D:response>
    <D:href>/dav2/sub/film.mkv</D:href>
    <D:propstat><D:prop><D:getcontentlength>200</D:getcontentlength></D:prop></D:propstat>
  </D:response>
</D:multistatus>"#;
        let res = parse_webdav_multistatus(
            xml,
            "http://127.0.0.1:5244/dav",
            "",
            "alice",
            "SuperSecret123",
            9,
        )
        .unwrap();
        let evil = res
            .iter()
            .find(|e| e.name == "steal.mkv")
            .expect("steal.mkv present");
        assert!(
            evil.http_headers.is_empty(),
            "Cross-origin href MUST NOT receive Authorization headers! Got {:?}",
            evil.http_headers
        );
        assert_eq!(evil.source_id, 0);

        let dav2 = res
            .iter()
            .find(|e| e.name == "film.mkv")
            .expect("film.mkv present");
        assert_eq!(
            dav2.path, "dav2/sub/film.mkv",
            "Prefix /dav must NOT strip /dav2 into 2/sub/film.mkv!"
        );
    }

    #[test]
    fn webdav_rewrites_reverse_proxy_internal_origin_safely() {
        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
<D:multistatus xmlns:D="DAV:">
  <D:response>
    <D:href>http://127.0.0.1:8080/dav/Movies/Dune.mkv</D:href>
    <D:propstat><D:prop><D:getcontentlength>500</D:getcontentlength></D:prop></D:propstat>
  </D:response>
</D:multistatus>"#;
        let res =
            parse_webdav_multistatus(xml, "https://nas.example.com/dav", "", "alice", "pw", 3)
                .unwrap();
        assert_eq!(res.len(), 1);
        assert_eq!(
            res[0].play_url,
            "https://nas.example.com/dav/Movies/Dune.mkv"
        );
        assert_eq!(res[0].http_headers.len(), 1);
        assert_eq!(res[0].source_id, 3);

        // LAN / localhost reverse proxy (e.g. 192.168.1.10/dav or localhost:8081/dav proxying 127.0.0.1:8080/dav)
        let lan_res =
            parse_webdav_multistatus(xml, "http://192.168.1.10:8081/dav", "", "alice", "pw", 4)
                .unwrap();
        assert_eq!(lan_res.len(), 1);
        assert_eq!(
            lan_res[0].play_url,
            "http://192.168.1.10:8081/dav/Movies/Dune.mkv"
        );
        assert_eq!(lan_res[0].http_headers.len(), 1);
        assert_eq!(lan_res[0].source_id, 4);
    }

    #[test]
    fn vfs_security_hardening_headers_ssrf_and_propstat() {
        // 1. Header injection stripped in Jellyfin token
        let hdr = jellyfin_auth_header_value("tok\"\r\nX-Injected: 1");
        assert!(!hdr.contains('\r') && !hdr.contains('\n'));
        assert!(hdr.contains("Token=\"tokX-Injected: 1\""));

        // 2. Path-prefix auth scoping prevents sibling path credential leak
        let src = RemoteSource {
            id: 1,
            name: "NAS".into(),
            protocol: "webdav".into(),
            url: "https://nas.example.com/dav".into(),
            username: "u".into(),
            secret: "p".into(),
            has_secret: true,
            secret_storage: "keyring".into(),
            online: true,
            last_error: String::new(),
        };
        assert_eq!(
            auth_headers_for_source(&src, "https://nas.example.com/dav/Movie.mkv").len(),
            1
        );
        assert!(auth_headers_for_source(&src, "https://nas.example.com/dav2/Other.mkv").is_empty());
        assert!(
            auth_headers_for_source(&src, "https://nas.example.com/dav/../admin/secret.mkv")
                .is_empty()
        );

        // 3. Restricted IP detection covers CGNAT, zero-net, ULA, link-local, IPv4-mapped IPv6
        for addr in [
            "http://100.64.0.1/x",
            "http://0.0.0.0/x",
            "http://[fd12::1]/x",
            "http://[fe80::1]/x",
            "http://[::ffff:127.0.0.1]/x",
        ] {
            assert!(
                is_private_or_loopback_host(&Url::parse(addr).unwrap()),
                "Expected restricted host for {addr}"
            );
        }
        assert!(!is_private_or_loopback_host(
            &Url::parse("https://8.8.8.8/x").unwrap()
        ));

        // 4. WebDAV skips non-http schemes and 404-only propstats
        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
<D:multistatus xmlns:D="DAV:">
  <D:response>
    <D:href>file:///etc/passwd</D:href>
    <D:propstat><D:prop><D:getcontentlength>10</D:getcontentlength></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>
  </D:response>
  <D:response>
    <D:href>/dav/missing.mkv</D:href>
    <D:propstat><D:prop><D:getcontentlength>10</D:getcontentlength></D:prop><D:status>HTTP/1.1 404 Not Found</D:status></D:propstat>
  </D:response>
  <D:response>
    <D:href>/dav/good.mkv</D:href>
    <D:propstat><D:prop><D:getcontentlength>777</D:getcontentlength></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>
  </D:response>
</D:multistatus>"#;
        let res =
            parse_webdav_multistatus(xml, "https://nas.example.com/dav", "", "u", "p", 1).unwrap();
        assert_eq!(res.len(), 1);
        assert_eq!(res[0].name, "good.mkv");
        assert_eq!(res[0].size_bytes, 777);
    }

    #[tokio::test]
    async fn fetch_text_url_blocks_loopback_ssrf_and_dns_rebinding() {
        use std::sync::atomic::{AtomicUsize, Ordering};
        use tokio::io::AsyncWriteExt;

        // Spawn a real loopback HTTP trap server — fetch_text_url MUST reject BEFORE connecting!
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let hits = Arc::new(AtomicUsize::new(0));
        let hits_c = hits.clone();
        let srv = tokio::spawn(async move {
            if let Ok((mut s, _)) = listener.accept().await {
                hits_c.fetch_add(1, Ordering::SeqCst);
                let _ = s
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 7\r\n\r\n#EXTM3U")
                    .await;
            }
        });

        let trap_url = format!("http://127.0.0.1:{}/internal.m3u", addr.port());
        let err = fetch_text_url(&trap_url)
            .await
            .expect_err("Loopback SSRF MUST be blocked before connecting!");
        assert!(
            err.contains("SSRF") || err.contains("拦截"),
            "Unexpected err: {err}"
        );
        assert_eq!(
            hits.load(Ordering::SeqCst),
            0,
            "Trap loopback server MUST NOT receive any TCP connection!"
        );
        srv.abort();

        // Block all private, link-local, CGNAT, ULA, IPv4-mapped IPv6, and non-http schemes
        for blocked in [
            "http://localhost/playlist.m3u",
            "http://sub.localhost/playlist.m3u",
            "http://nas.local/playlist.m3u",
            "http://127.1/playlist.m3u",
            "http://[::1]/playlist.m3u",
            "http://169.254.169.254/latest/meta-data/",
            "http://10.0.0.1/m3u",
            "http://172.16.5.4/m3u",
            "http://192.168.1.1/m3u",
            "http://100.64.0.1/m3u",
            "http://[fc00::1]/m3u",
            "http://[fd12:3456::1]/m3u",
            "http://[fe80::1]/m3u",
            "http://[::ffff:127.0.0.1]/m3u",
            "http://[::ffff:10.0.0.1]/m3u",
            "http://0.0.0.0/m3u",
            "file:///etc/passwd",
            "gopher://127.0.0.1:6379/_INFO",
        ] {
            assert!(
                validate_public_fetch_url(blocked).is_err(),
                "Expected SSRF rejection for {blocked}"
            );
        }

        // Public URL passes initial lexical validation
        assert!(validate_public_fetch_url("https://93.184.216.34/playlist.m3u").is_ok());

        // DNS Rebinding check: validate_public_resolved_addrs rejects ANY private/loopback IP
        // (including dual-A-record rebinding attacks mixing public + loopback IPs!)
        assert!(
            validate_public_resolved_addrs(
                "127.0.0.1.nip.io",
                &[SocketAddr::from(([127, 0, 0, 1], 0))]
            )
            .is_err()
        );
        assert!(
            validate_public_resolved_addrs(
                "rebind.attacker.test",
                &[
                    SocketAddr::from(([93, 184, 216, 34], 0)),
                    SocketAddr::from(([127, 0, 0, 1], 0))
                ]
            )
            .is_err()
        );
        assert!(
            validate_public_resolved_addrs(
                "cgnat.attacker.test",
                &[SocketAddr::from(([100, 64, 1, 2], 0))]
            )
            .is_err()
        );
        assert!(
            validate_public_resolved_addrs(
                "ula.attacker.test",
                &["[fd00::42]:0".parse::<SocketAddr>().unwrap()]
            )
            .is_err()
        );
        assert!(
            validate_public_resolved_addrs(
                "v4mapped.attacker.test",
                &["[::ffff:192.168.1.5]:0".parse::<SocketAddr>().unwrap()]
            )
            .is_err()
        );
        assert!(
            validate_public_resolved_addrs(
                "public.example.com",
                &[SocketAddr::from(([93, 184, 216, 34], 0))]
            )
            .is_ok()
        );
    }

    #[tokio::test]
    async fn lnx_06_lan_urls_bypass_proxy_and_connect_directly() {
        for lan in [
            "http://192.168.123.46:5005/webdav/",
            "http://10.0.0.5:8096/",
            "http://172.16.4.2:5244/dav",
            "http://127.0.0.1:8080/dav",
            "http://169.254.1.10/dav",
            "http://100.64.0.2:8096/",
            "http://[::1]:5244/dav",
            "http://[fd00::42]:8096/",
            "http://localhost:5244/dav",
            "http://nas.local:5005/webdav",
            "http://jellyfin.lan:8096/",
            "http://mynas:5005/webdav",
        ] {
            let u = Url::parse(lan).unwrap();
            assert!(
                should_bypass_proxy(&u),
                "LNX-06: LAN URL must bypass system proxy: {lan}"
            );
        }
        for public in [
            "https://webdav.example.com/dav",
            "https://93.184.216.34:8443/dav",
            "https://media.cloud-provider.org/jellyfin",
        ] {
            let u = Url::parse(public).unwrap();
            assert!(
                !should_bypass_proxy(&u),
                "LNX-06: Public URL should respect system proxy: {public}"
            );
        }

        // Real direct-LAN WebDAV PROPFIND against loopback mock server (must succeed with 207
        // directly even if the host environment has HTTP_PROXY/HTTPS_PROXY set!)
        use tokio::io::{AsyncReadExt, AsyncWriteExt};
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = listener.accept().await {
                let mut buf = [0u8; 2048];
                let n = sock.read(&mut buf).await.unwrap_or(0);
                let req = String::from_utf8_lossy(&buf[..n]).to_string();
                let resp =
                    "HTTP/1.1 207 Multi-Status\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                let _ = sock.write_all(resp.as_bytes()).await;
                return req;
            }
            String::new()
        });

        let src = RemoteSource {
            id: 7,
            name: "LAN NAS".into(),
            protocol: "webdav".into(),
            url: format!("http://{addr}/webdav"),
            username: "nasuser".into(),
            secret: "LanSecretPass999".into(),
            has_secret: true,
            secret_storage: "memory".into(),
            online: false,
            last_error: String::new(),
        };
        let res = test_source(&src).await;
        assert!(
            res.is_ok(),
            "Direct LAN WebDAV probe should bypass any env HTTP_PROXY: {res:?}"
        );
        let raw_req = srv.await.unwrap();
        assert!(
            raw_req.starts_with("PROPFIND /webdav/ HTTP/"),
            "Expected origin-form direct PROPFIND request, got: {raw_req}"
        );
    }
}
