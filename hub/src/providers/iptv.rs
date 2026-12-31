//! SSRF-hardened IPTV M3U / public playlist fetcher with DNS-rebinding defense.

use crate::providers::{
    MAX_HTTP_RESPONSE_BYTES, SsrfSafeDnsResolver, format_reqwest_error,
    is_private_or_loopback_host, read_body_bounded,
};
use std::sync::{Arc, OnceLock};
use std::time::Duration;
use url::Url;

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
