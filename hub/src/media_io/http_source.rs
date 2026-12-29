//! HTTP/HTTPS random-access `MediaByteSource` backed by `reqwest`.
//!
//! Honors LNX-06 LAN proxy bypass (`should_bypass_proxy`), enforces SSRF-safe redirects,
//! and keeps all upstream authentication headers strictly inside `luma-hub`.

use crate::media_io::{
    BoxFuture, MediaByteSource, StreamMetadata, detect_is_audio_stream, detect_is_live_stream,
};
use crate::providers::{should_bypass_proxy, ssrf_safe_redirect_policy};
use reqwest::header::{HeaderMap, HeaderName, HeaderValue};
use std::sync::OnceLock;
use std::time::Duration;
use tokio::sync::OnceCell;
use url::Url;

const MAX_SINGLE_RANGE_READ_BYTES: usize = 16 * 1024 * 1024; // 16 MiB cap per upstream Range request

fn stream_http_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .connect_timeout(Duration::from_secs(10))
            .timeout(Duration::from_secs(30))
            .pool_max_idle_per_host(8)
            .redirect(ssrf_safe_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
    })
}

fn stream_direct_lan_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .no_proxy()
            .connect_timeout(Duration::from_secs(10))
            .timeout(Duration::from_secs(30))
            .pool_max_idle_per_host(8)
            .redirect(ssrf_safe_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
    })
}

fn client_for_stream_url(raw_url: &str) -> &'static reqwest::Client {
    if Url::parse(raw_url.trim()).is_ok_and(|u| should_bypass_proxy(&u)) {
        stream_direct_lan_client()
    } else {
        stream_http_client()
    }
}

fn parse_header_lines(lines: &[String]) -> HeaderMap {
    let mut map = HeaderMap::new();
    for line in lines {
        if let Some((raw_k, raw_v)) = line.split_once(':') {
            let k = raw_k.trim();
            let v = raw_v.trim();
            if k.is_empty() || v.is_empty() {
                continue;
            }
            if let (Ok(name), Ok(val)) = (
                HeaderName::from_bytes(k.as_bytes()),
                HeaderValue::from_str(v),
            ) {
                map.append(name, val);
            }
        }
    }
    map
}

/// Parses `Content-Range: bytes 0-0/12345` -> `Some(12345)` (or `None` for `bytes 0-0/*`).
pub fn parse_content_range_total(header_val: &str) -> Option<u64> {
    let trimmed = header_val.trim();
    let rest = trimmed.strip_prefix("bytes ")?.trim();
    let (_, total_str) = rest.split_once('/')?;
    let total_str = total_str.trim();
    if total_str == "*" {
        return None;
    }
    total_str.parse::<u64>().ok()
}

pub struct HttpByteSource {
    url: String,
    headers: HeaderMap,
    force_audio: bool,
    cached_meta: OnceCell<StreamMetadata>,
}

impl HttpByteSource {
    pub fn new(url: String, raw_headers: &[String], force_audio: bool) -> Self {
        Self {
            url,
            headers: parse_header_lines(raw_headers),
            force_audio,
            cached_meta: OnceCell::new(),
        }
    }

    async fn probe_metadata(&self) -> Result<StreamMetadata, String> {
        let client = client_for_stream_url(&self.url);

        // 1. Try lightweight HEAD first
        let mut total_size: Option<u64> = None;
        let mut content_type = String::new();
        let mut supports_ranges = false;
        let mut etag: Option<String> = None;
        let mut need_range_probe = true;

        if let Ok(resp) = client
            .head(&self.url)
            .headers(self.headers.clone())
            .send()
            .await
        {
            let status = resp.status();
            if status.is_success() {
                if let Some(cl) = resp
                    .headers()
                    .get(reqwest::header::CONTENT_LENGTH)
                    .and_then(|v| v.to_str().ok())
                    .and_then(|s| s.trim().parse::<u64>().ok())
                {
                    total_size = Some(cl);
                }
                if let Some(ct) = resp
                    .headers()
                    .get(reqwest::header::CONTENT_TYPE)
                    .and_then(|v| v.to_str().ok())
                {
                    content_type = ct.trim().to_string();
                }
                if let Some(ar) = resp
                    .headers()
                    .get(reqwest::header::ACCEPT_RANGES)
                    .and_then(|v| v.to_str().ok())
                {
                    supports_ranges = ar.to_ascii_lowercase().contains("bytes");
                }
                if let Some(et) = resp
                    .headers()
                    .get(reqwest::header::ETAG)
                    .and_then(|v| v.to_str().ok())
                {
                    etag = Some(et.trim().to_string());
                }
                if total_size.is_some() && supports_ranges {
                    need_range_probe = false;
                }
            } else if status.as_u16() == 401 || status.as_u16() == 403 || status.as_u16() == 404 {
                return Err(format!("远程媒体请求失败: HTTP {status}"));
            }
        }

        // 2. Probe with `Range: bytes=0-0` when HEAD lacked Accept-Ranges/Content-Length or returned 405
        if need_range_probe {
            let resp = client
                .get(&self.url)
                .headers(self.headers.clone())
                .header(reqwest::header::RANGE, "bytes=0-0")
                .send()
                .await
                .map_err(|e| format!("远程媒体 Range 探测失败: {e}"))?;
            let status = resp.status();
            if status.as_u16() == 206 {
                supports_ranges = true;
                if let Some(cr) = resp
                    .headers()
                    .get(reqwest::header::CONTENT_RANGE)
                    .and_then(|v| v.to_str().ok())
                    && let Some(t) = parse_content_range_total(cr)
                {
                    total_size = Some(t);
                }
                if content_type.is_empty()
                    && let Some(ct) = resp
                        .headers()
                        .get(reqwest::header::CONTENT_TYPE)
                        .and_then(|v| v.to_str().ok())
                {
                    content_type = ct.trim().to_string();
                }
                if etag.is_none()
                    && let Some(et) = resp
                        .headers()
                        .get(reqwest::header::ETAG)
                        .and_then(|v| v.to_str().ok())
                {
                    etag = Some(et.trim().to_string());
                }
            } else if status.is_success() {
                if total_size.is_none() {
                    total_size = resp.content_length();
                }
                if content_type.is_empty()
                    && let Some(ct) = resp
                        .headers()
                        .get(reqwest::header::CONTENT_TYPE)
                        .and_then(|v| v.to_str().ok())
                {
                    content_type = ct.trim().to_string();
                }
            } else if status.as_u16() == 416 {
                // Empty 0-byte resource
                supports_ranges = true;
                total_size = Some(0);
            } else {
                return Err(format!("远程媒体探测失败: HTTP {status}"));
            }
        }

        if content_type.is_empty() {
            content_type = "application/octet-stream".into();
        }
        let is_live = detect_is_live_stream(&self.url, &content_type) || total_size.is_none();
        let is_audio = self.force_audio || detect_is_audio_stream(&self.url, &content_type);

        Ok(StreamMetadata {
            total_size,
            content_type,
            supports_ranges,
            etag,
            is_live,
            is_audio,
        })
    }
}

impl MediaByteSource for HttpByteSource {
    fn metadata(&self) -> BoxFuture<'_, Result<StreamMetadata, String>> {
        Box::pin(async move {
            self.cached_meta
                .get_or_try_init(|| self.probe_metadata())
                .await
                .cloned()
        })
    }

    fn read_range(&self, offset: u64, len: usize) -> BoxFuture<'_, Result<Vec<u8>, String>> {
        Box::pin(async move {
            if len == 0 {
                return Ok(Vec::new());
            }
            let capped_len = len.min(MAX_SINGLE_RANGE_READ_BYTES);
            let meta = self.metadata().await?;
            if let Some(total) = meta.total_size {
                if offset >= total {
                    return Ok(Vec::new());
                }
            }
            let desired_end = match meta.total_size {
                Some(total) => offset
                    .saturating_add(capped_len as u64)
                    .saturating_sub(1)
                    .min(total.saturating_sub(1)),
                None => offset.saturating_add(capped_len as u64).saturating_sub(1),
            };
            let max_expected = (desired_end - offset + 1) as usize;
            let range_hdr = format!("bytes={offset}-{desired_end}");
            let client = client_for_stream_url(&self.url);

            let mut resp = client
                .get(&self.url)
                .headers(self.headers.clone())
                .header(reqwest::header::RANGE, &range_hdr)
                .send()
                .await
                .map_err(|e| format!("HTTP Range 请求失败 ({range_hdr}): {e}"))?;

            let status = resp.status();
            if status.as_u16() == 416 {
                return Ok(Vec::new());
            }
            if status.as_u16() == 206 {
                let mut buf = Vec::with_capacity(max_expected.min(2 * 1024 * 1024));
                while let Some(chunk) = resp
                    .chunk()
                    .await
                    .map_err(|e| format!("HTTP Range 读取流错误: {e}"))?
                {
                    let remaining = max_expected.saturating_sub(buf.len());
                    if remaining == 0 {
                        break;
                    }
                    let take = chunk.len().min(remaining);
                    buf.extend_from_slice(&chunk[..take]);
                    if buf.len() >= max_expected {
                        break;
                    }
                }
                return Ok(buf);
            }
            if status.is_success() && offset == 0 {
                // Server ignored Range and sent 200 OK from offset 0: cap strictly to max_expected
                let mut buf = Vec::with_capacity(max_expected.min(2 * 1024 * 1024));
                while let Some(chunk) = resp
                    .chunk()
                    .await
                    .map_err(|e| format!("HTTP 200 读取流错误: {e}"))?
                {
                    let remaining = max_expected.saturating_sub(buf.len());
                    if remaining == 0 {
                        break;
                    }
                    let take = chunk.len().min(remaining);
                    buf.extend_from_slice(&chunk[..take]);
                    if buf.len() >= max_expected {
                        break;
                    }
                }
                return Ok(buf);
            }

            Err(format!("上游拒绝 HTTP Range ({range_hdr}): HTTP {status}"))
        })
    }
}
