//! SSRF-hardened IPTV M3U / public playlist fetcher with DNS-rebinding defense.

use crate::providers::{
    MAX_HTTP_RESPONSE_BYTES, format_reqwest_error, is_private_or_loopback_host,
    is_restricted_hostname, is_restricted_ip, read_body_bounded,
};
use std::net::{IpAddr, SocketAddr};
use std::sync::{Arc, OnceLock};
use std::time::Duration;
use url::Url;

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

pub async fn fetch_text_url(url: &str) -> Result<String, String> {
    let parsed = validate_public_fetch_url(url)?;
    let client = public_fetch_client();
    let resp = client
        .get(parsed)
        .send()
        .await
        .map_err(format_reqwest_error)?;
    if !resp.status().is_success() {
        return Err(format!("HTTP {}", resp.status()));
    }
    let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES).await?;
    String::from_utf8(bytes).map_err(|e| format!("响应 UTF-8 编码错误: {e}"))
}
