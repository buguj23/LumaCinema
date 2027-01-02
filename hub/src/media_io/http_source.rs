//! HTTP/HTTPS random-access `MediaByteSource` backed by `reqwest`.
//!
//! Honors LNX-06 LAN proxy bypass (`should_bypass_proxy`), enforces SSRF-safe redirects,
//! and keeps all upstream authentication headers strictly inside `luma-hub`.

use crate::media_io::{
    BoxFuture, MediaByteSource, StreamMetadata, detect_is_audio_stream, detect_is_live_stream,
};
use crate::providers::{
    SsrfSafeDnsResolver, authenticated_redirect_policy, extract_ssrf_error_message,
    should_bypass_proxy, unauthenticated_ssrf_redirect_policy,
};
use reqwest::header::{HeaderMap, HeaderName, HeaderValue};
use std::sync::{Arc, OnceLock};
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
            .dns_resolver(Arc::new(SsrfSafeDnsResolver))
            .redirect(unauthenticated_ssrf_redirect_policy())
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
            .redirect(unauthenticated_ssrf_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
    })
}

fn stream_authenticated_http_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .connect_timeout(Duration::from_secs(10))
            .timeout(Duration::from_secs(30))
            .pool_max_idle_per_host(8)
            .dns_resolver(Arc::new(SsrfSafeDnsResolver))
            .redirect(authenticated_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
    })
}

fn stream_authenticated_direct_lan_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .no_proxy()
            .connect_timeout(Duration::from_secs(10))
            .timeout(Duration::from_secs(30))
            .pool_max_idle_per_host(8)
            .redirect(authenticated_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
    })
}

fn client_for_stream_url(raw_url: &str, authenticated: bool) -> &'static reqwest::Client {
    let bypass_proxy = Url::parse(raw_url.trim()).is_ok_and(|u| should_bypass_proxy(&u));
    match (authenticated, bypass_proxy) {
        (true, true) => stream_authenticated_direct_lan_client(),
        (true, false) => stream_authenticated_http_client(),
        (false, true) => stream_direct_lan_client(),
        (false, false) => stream_http_client(),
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

#[derive(Debug, PartialEq, Eq)]
struct ContentRange {
    start: u64,
    end: u64,
    total: Option<u64>,
}

fn parse_content_range(value: &str) -> Option<ContentRange> {
    fn decimal(value: &str) -> Option<u64> {
        if value.is_empty() || !value.bytes().all(|byte| byte.is_ascii_digit()) {
            return None;
        }
        value.parse().ok()
    }
    let rest = value.trim().strip_prefix("bytes ")?;
    let (range, total) = rest.split_once('/')?;
    let (start, end) = range.split_once('-')?;
    let start = decimal(start)?;
    let end = decimal(end)?;
    let total = if total == "*" {
        None
    } else {
        Some(decimal(total)?)
    };
    if start > end || total.is_some_and(|size| size <= end) {
        return None;
    }
    Some(ContentRange { start, end, total })
}

fn validate_identity_encoding(resp: &reqwest::Response) -> Result<(), String> {
    if let Some(encoding) = resp.headers().get(reqwest::header::CONTENT_ENCODING)
        && !encoding
            .to_str()
            .is_ok_and(|value| value.trim().eq_ignore_ascii_case("identity"))
    {
        return Err("上游 Range 响应使用了非 identity 内容编码".into());
    }
    Ok(())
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

    fn http_client(&self) -> &'static reqwest::Client {
        client_for_stream_url(&self.url, !self.headers.is_empty())
    }

    async fn probe_metadata(&self) -> Result<StreamMetadata, String> {
        let client = self.http_client();
        self.probe_metadata_with_client(client).await
    }

    async fn probe_metadata_with_client(
        &self,
        client: &reqwest::Client,
    ) -> Result<StreamMetadata, String> {
        // 1. Try lightweight HEAD first
        let mut total_size: Option<u64> = None;
        let mut content_type = String::new();
        let mut supports_ranges = false;
        let mut etag: Option<String> = None;
        let mut need_range_probe = true;

        match client
            .head(&self.url)
            .headers(self.headers.clone())
            .header(reqwest::header::ACCEPT_ENCODING, "identity")
            .send()
            .await
        {
            Ok(resp) => {
                let status = resp.status();
                if status.is_success() {
                    validate_identity_encoding(&resp)?;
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
                } else if status.as_u16() == 401 || status.as_u16() == 403 || status.as_u16() == 404
                {
                    return Err(format!("远程媒体请求失败: HTTP {status}"));
                }
            }
            Err(err) => {
                if let Some(detail) = extract_ssrf_error_message(&err) {
                    return Err(format!("远程媒体安全校验失败: {detail}"));
                }
                let sanitized = err.without_url().to_string();
                if sanitized.contains("SSRF") || sanitized.contains("Blocked redirect") {
                    return Err(format!("远程媒体安全校验失败: {sanitized}"));
                }
            }
        }

        // 2. Probe with `Range: bytes=0-0` when HEAD lacked Accept-Ranges/Content-Length or returned 405
        if need_range_probe {
            let resp = client
                .get(&self.url)
                .headers(self.headers.clone())
                .header(reqwest::header::ACCEPT_ENCODING, "identity")
                .header(reqwest::header::RANGE, "bytes=0-0")
                .send()
                .await
                .map_err(|e| {
                    if let Some(detail) = extract_ssrf_error_message(&e) {
                        format!("远程媒体安全校验失败: {detail}")
                    } else {
                        format!("远程媒体 Range 探测失败: {}", e.without_url())
                    }
                })?;
            let status = resp.status();
            if status.as_u16() == 206 {
                validate_identity_encoding(&resp)?;
                let range = resp
                    .headers()
                    .get(reqwest::header::CONTENT_RANGE)
                    .and_then(|value| value.to_str().ok())
                    .and_then(parse_content_range)
                    .ok_or_else(|| "上游 Range 探测缺少有效 Content-Range".to_string())?;
                if range.start != 0
                    || range.end != 0
                    || total_size.zip(range.total).is_some_and(|(a, b)| a != b)
                {
                    return Err("上游 Range 探测返回了不匹配的字节范围/总长度".into());
                }
                supports_ranges = true;
                if let Some(t) = range.total {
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
                validate_identity_encoding(&resp)?;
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
                // Only an explicit */0 establishes an empty resource. A server
                // rejecting an otherwise valid range must not masquerade as EOF.
                if resp
                    .headers()
                    .get(reqwest::header::CONTENT_RANGE)
                    .and_then(|value| value.to_str().ok())
                    != Some("bytes */0")
                    || total_size.is_some_and(|size| size != 0)
                {
                    return Err("上游拒绝了非空媒体的 Range 探测".into());
                }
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
            if let Some(total) = meta.total_size
                && offset >= total
            {
                return Ok(Vec::new());
            }
            let desired_end = match meta.total_size {
                Some(total) => offset
                    .saturating_add((capped_len - 1) as u64)
                    .min(total.saturating_sub(1)),
                None => offset.saturating_add((capped_len - 1) as u64),
            };
            let max_expected = (desired_end - offset + 1) as usize;
            let range_hdr = format!("bytes={offset}-{desired_end}");
            let client = self.http_client();

            let mut request = client
                .get(&self.url)
                .headers(self.headers.clone())
                .header(reqwest::header::ACCEPT_ENCODING, "identity")
                .header(reqwest::header::RANGE, &range_hdr);
            if let Some(etag) = meta.etag.as_deref().filter(|tag| !tag.starts_with("W/")) {
                request = request.header(reqwest::header::IF_MATCH, etag);
            }
            let mut resp = request.send().await.map_err(|e| {
                if let Some(detail) = extract_ssrf_error_message(&e) {
                    format!("远程媒体安全校验失败: {detail}")
                } else {
                    format!("HTTP Range 请求失败 ({range_hdr}): {}", e.without_url())
                }
            })?;

            let status = resp.status();
            if status.as_u16() == 416 {
                return Err("上游拒绝了元数据范围内的 HTTP Range".into());
            }
            validate_identity_encoding(&resp)?;
            if let Some(expected) = meta.etag.as_deref().filter(|tag| !tag.starts_with("W/"))
                && let Some(actual) = resp.headers().get(reqwest::header::ETAG)
                && actual.to_str().ok() != Some(expected)
            {
                return Err("上游媒体 ETag 已改变，请重新打开媒体".into());
            }
            if status.as_u16() == 206 {
                let range = resp
                    .headers()
                    .get(reqwest::header::CONTENT_RANGE)
                    .and_then(|value| value.to_str().ok())
                    .and_then(parse_content_range)
                    .ok_or_else(|| "上游 206 响应缺少有效 Content-Range".to_string())?;
                if range.start != offset
                    || range.end != desired_end
                    || meta
                        .total_size
                        .zip(range.total)
                        .is_some_and(|(a, b)| a != b)
                    || resp
                        .content_length()
                        .is_some_and(|len| len != max_expected as u64)
                {
                    return Err("上游返回了不匹配的 HTTP 字节范围/长度".into());
                }
                let mut buf = Vec::with_capacity(max_expected.min(2 * 1024 * 1024));
                while let Some(chunk) = resp
                    .chunk()
                    .await
                    .map_err(|e| format!("HTTP Range 读取流错误: {}", e.without_url()))?
                {
                    let remaining = max_expected.saturating_sub(buf.len());
                    if chunk.len() > remaining {
                        return Err("上游 HTTP Range 响应超出请求长度".into());
                    }
                    buf.extend_from_slice(&chunk);
                }
                if buf.len() != max_expected {
                    return Err("上游 HTTP Range 响应提前结束".into());
                }
                return Ok(buf);
            }
            if status.is_success() && offset == 0 {
                // Server ignored Range and sent 200 OK from offset 0: cap strictly to max_expected
                if meta
                    .total_size
                    .zip(resp.content_length())
                    .is_some_and(|(a, b)| a != b)
                {
                    return Err("上游媒体总长度已改变，请重新打开媒体".into());
                }
                let mut buf = Vec::with_capacity(max_expected.min(2 * 1024 * 1024));
                while let Some(chunk) = resp
                    .chunk()
                    .await
                    .map_err(|e| format!("HTTP 200 读取流错误: {}", e.without_url()))?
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
                if meta.total_size.is_some() && buf.len() != max_expected {
                    return Err("上游 HTTP 响应提前结束".into());
                }
                return Ok(buf);
            }

            Err(format!("上游拒绝 HTTP Range ({range_hdr}): HTTP {status}"))
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::providers::ssrf_safe_redirect_policy;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::net::TcpListener;

    const HEAD: &str = "HTTP/1.1 200 OK\r\nContent-Length: 8\r\nAccept-Ranges: bytes\r\nETag: \"v1\"\r\nConnection: close\r\n\r\n";

    async fn upstream(
        head: &str,
        get: &str,
    ) -> (HttpByteSource, tokio::task::JoinHandle<Vec<String>>) {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let url = format!(
            "http://{}/media.mkv?api_key=must-stay-in-hub",
            listener.local_addr().unwrap()
        );
        let responses = [head.to_owned(), get.to_owned()];
        let server = tokio::spawn(async move {
            let mut requests = Vec::new();
            for response in responses {
                let (mut socket, _) =
                    tokio::time::timeout(Duration::from_secs(5), listener.accept())
                        .await
                        .unwrap()
                        .unwrap();
                let mut bytes = Vec::new();
                while !bytes.ends_with(b"\r\n\r\n") {
                    let byte = socket.read_u8().await.unwrap();
                    bytes.push(byte);
                    assert!(bytes.len() < 8192, "Test request header exceeded bound");
                }
                requests.push(String::from_utf8(bytes).unwrap());
                socket.write_all(response.as_bytes()).await.unwrap();
            }
            requests
        });
        (
            HttpByteSource::new(url, &["Accept-Encoding: gzip".into()], false),
            server,
        )
    }

    fn partial(range: &str, extra: &str, body: &str) -> String {
        format!(
            "HTTP/1.1 206 Partial Content\r\nContent-Range: {range}\r\nContent-Length: {}\r\n{extra}Connection: close\r\n\r\n{body}",
            body.len()
        )
    }

    #[test]
    fn content_range_parser_rejects_invalid_and_overflowing_coordinates() {
        assert_eq!(
            parse_content_range("bytes 4-7/8"),
            Some(ContentRange {
                start: 4,
                end: 7,
                total: Some(8)
            })
        );
        assert_eq!(parse_content_range("bytes 4-7/*").unwrap().total, None);
        for invalid in [
            "bytes 7-4/8",
            "bytes 4-8/8",
            "bytes 0-0/0",
            "bytes */8",
            "bytes +0-0/8",
            "bytes 0-0/+8",
            "bytes 0-0/8/9",
            "bytes 0 -0/8",
            "bytes 18446744073709551616-1/8",
            "items 4-7/8",
        ] {
            assert!(parse_content_range(invalid).is_none(), "Accepted {invalid}");
        }
    }

    #[tokio::test]
    async fn http_ranges_preserve_coordinates_and_request_strong_entity_identity() {
        let (source, server) =
            upstream(HEAD, &partial("bytes 4-7/8", "ETag: \"v1\"\r\n", "4567")).await;
        assert_eq!(source.read_range(4, 4).await.unwrap(), b"4567");
        let requests = server.await.unwrap();
        assert!(requests[0].starts_with("HEAD "));
        let get = requests[1].to_ascii_lowercase();
        assert!(get.contains("range: bytes=4-7\r\n"));
        assert!(get.contains("if-match: \"v1\"\r\n"));
        assert!(requests.iter().all(|request| {
            request
                .to_ascii_lowercase()
                .contains("accept-encoding: identity\r\n")
        }));

        let (source, server) = upstream(HEAD, &partial("bytes 6-7/8", "", "67")).await;
        assert_eq!(source.read_range(6, 4).await.unwrap(), b"67");
        server.await.unwrap();
    }

    #[tokio::test]
    async fn http_ranges_reject_corrupt_responses_without_exposing_upstream_credentials() {
        let responses = [
            partial("bytes 0-3/8", "", "0123"),
            partial("bytes 4-6/8", "", "456"),
            partial("bytes 4-7/9", "", "4567"),
            partial("bytes 4-7/8", "", "456"),
            partial("bytes 4-7/8", "ETag: \"v2\"\r\n", "4567"),
            partial("bytes 4-7/8", "Content-Encoding: gzip\r\n", "4567"),
            "HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\nConnection: close\r\n\r\n4567".into(),
            "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 4-7/8\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n2\r\n45\r\n0\r\n\r\n".into(),
            "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 4-7/8\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n5\r\n45678\r\n0\r\n\r\n".into(),
            "HTTP/1.1 200 OK\r\nContent-Length: 8\r\nConnection: close\r\n\r\n01234567".into(),
            "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */8\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".into(),
            "HTTP/1.1 412 Precondition Failed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".into(),
            String::new(), // Real socket EOF exercises reqwest's URL-bearing error.
        ];
        for response in responses {
            let (source, server) = upstream(HEAD, &response).await;
            let error = source.read_range(4, 4).await.unwrap_err();
            assert!(
                !error.contains("must-stay-in-hub") && !error.contains("api_key"),
                "Credential escaped in error"
            );
            server.await.unwrap();
        }
    }

    #[tokio::test]
    async fn ignored_range_at_start_keeps_bounded_prefix_compatibility() {
        let response = "HTTP/1.1 200 OK\r\nContent-Length: 8\r\nConnection: close\r\n\r\n01234567";
        let (source, server) = upstream(HEAD, response).await;
        assert_eq!(source.read_range(0, 4).await.unwrap(), b"0123");
        server.await.unwrap();
    }

    #[tokio::test]
    async fn metadata_probe_distinguishes_empty_media_from_invalid_ranges() {
        let head =
            "HTTP/1.1 405 Method Not Allowed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        let empty = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */0\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        let (source, server) = upstream(head, empty).await;
        assert_eq!(source.metadata().await.unwrap().total_size, Some(0));
        server.await.unwrap();
        for response in [partial("bytes 1-1/8", "", "1"),
            "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */8\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".into()] {
            let (source, server) = upstream(head, &response).await;
            assert!(source.metadata().await.is_err());
            server.await.unwrap();
        }
    }

    #[tokio::test]
    async fn stream_http_client_blocks_connect_time_ssrf_and_reports_unsafe_probe_error() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        let canary = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let canary_port = canary.local_addr().unwrap().port();
        let canary_hits = Arc::new(AtomicUsize::new(0));
        let hits_c = canary_hits.clone();
        let canary_srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = canary.accept().await {
                hits_c.fetch_add(1, Ordering::SeqCst);
                let _ = sock
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ndata")
                    .await;
            }
        });

        let source = HttpByteSource::new(
            format!("http://localhost:{canary_port}/stream.mp4?api_key=StreamSecret777"),
            &[],
            false,
        );
        let err = source
            .probe_metadata_with_client(stream_http_client())
            .await
            .expect_err("stream_http_client must block localhost via SsrfSafeDnsResolver");
        assert!(
            err.contains("SSRF"),
            "Expected SSRF marker so vfs classifies as rejected_unsafe, got: {err}"
        );
        assert!(
            !err.contains("StreamSecret777") && !err.contains("api_key"),
            "Probe error leaked credentials: {err}"
        );
        assert_eq!(
            canary_hits.load(Ordering::SeqCst),
            0,
            "Canary listener must receive 0 connections"
        );
        canary_srv.abort();
    }

    #[tokio::test]
    async fn stream_probe_rejects_dns_rebinding_redirects_as_unsafe_without_hitting_canary() {
        use crate::providers::validate_public_resolved_addrs;
        use std::net::SocketAddr;
        use std::sync::atomic::{AtomicUsize, Ordering};

        struct MockStreamRebindResolver;

        impl reqwest::dns::Resolve for MockStreamRebindResolver {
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
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ndata")
                    .await;
            }
        });

        let origin = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let origin_port = origin.local_addr().unwrap().port();
        let origin_srv = tokio::spawn(async move {
            // 1st case: HEAD immediately redirects to DNS-rebinding canary
            if let Ok((mut sock, _)) = origin.accept().await {
                let mut buf = [0u8; 2048];
                let _ = sock.read(&mut buf).await;
                let resp = format!(
                    "HTTP/1.1 302 Found\r\nLocation: http://rebind-canary.example:{canary_port}/ssrf-canary-stream?token=CanaryTok\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                );
                let _ = sock.write_all(resp.as_bytes()).await;
            }
            // 2nd case: HEAD returns 405, then GET Range: bytes=0-0 redirects to canary
            if let Ok((mut sock, _)) = origin.accept().await {
                let mut buf = [0u8; 2048];
                let _ = sock.read(&mut buf).await;
                let _ = sock
                    .write_all(b"HTTP/1.1 405 Method Not Allowed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                    .await;
            }
            if let Ok((mut sock, _)) = origin.accept().await {
                let mut buf = [0u8; 2048];
                let _ = sock.read(&mut buf).await;
                let resp = format!(
                    "HTTP/1.1 302 Found\r\nLocation: http://rebind-canary.example:{canary_port}/ssrf-canary-stream?token=CanaryTok\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                );
                let _ = sock.write_all(resp.as_bytes()).await;
            }
        });

        let client = reqwest::Client::builder()
            .no_proxy()
            .dns_resolver(Arc::new(MockStreamRebindResolver))
            .redirect(ssrf_safe_redirect_policy())
            .build()
            .unwrap();

        for case_path in ["stream-redirect-head.mp4", "stream-redirect-range.mp4"] {
            let source = HttpByteSource::new(
                format!("http://public-media.example:{origin_port}/{case_path}?api_key=OriginKey"),
                &[],
                false,
            );
            let err = source
                .probe_metadata_with_client(&client)
                .await
                .expect_err("DNS-rebinding redirect in stream probe must be rejected");
            assert!(
                err.contains("SSRF"),
                "Expected SSRF error for {case_path}, got: {err}"
            );
            assert!(
                !err.contains("OriginKey") && !err.contains("CanaryTok"),
                "Stream probe error leaked credentials: {err}"
            );
        }

        assert_eq!(
            canary_hits.load(Ordering::SeqCst),
            0,
            "Canary listener must receive 0 requests on stream DNS-rebinding redirects"
        );
        origin_srv.await.unwrap();
        canary_srv.abort();
    }

    #[tokio::test]
    async fn authenticated_http_source_blocks_cross_origin_redirect_while_allowing_same_origin_and_unauthenticated_cross_origin()
     {
        use std::sync::atomic::{AtomicUsize, Ordering};

        let secret = "STREAM_PLEX_SECRET_4242";
        let cdn = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let cdn_port = cdn.local_addr().unwrap().port();
        let cdn_hits = Arc::new(AtomicUsize::new(0));
        let cdn_hits_c = cdn_hits.clone();
        let cdn_srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = cdn.accept().await else {
                    break;
                };
                cdn_hits_c.fetch_add(1, Ordering::SeqCst);
                let mut buf = [0u8; 4096];
                let n = sock.read(&mut buf).await.unwrap_or(0);
                let req = String::from_utf8_lossy(&buf[..n]);
                assert!(
                    !req.contains("STREAM_PLEX_SECRET_4242"),
                    "Auth header must never reach cross-origin CDN: {req}"
                );
                let resp = if req.starts_with("HEAD ") {
                    "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n"
                } else {
                    "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-3/4\r\nContent-Length: 4\r\nConnection: close\r\n\r\nDATA"
                };
                let _ = sock.write_all(resp.as_bytes()).await;
            }
        });

        let origin = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let origin_port = origin.local_addr().unwrap().port();
        let origin_srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = origin.accept().await else {
                    break;
                };
                tokio::spawn(async move {
                    let mut buf = [0u8; 4096];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    if n == 0 {
                        return;
                    }
                    let req = String::from_utf8_lossy(&buf[..n]);
                    let first_line = req.lines().next().unwrap_or("");
                    let path = first_line.split_whitespace().nth(1).unwrap_or("/");
                    let resp = if path.starts_with("/cross-origin") {
                        format!(
                            "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{cdn_port}/cdn/media.mkv?token=CdnLeak\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                        )
                    } else if path.starts_with("/same-origin") {
                        format!(
                            "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{origin_port}/final.mkv\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                        )
                    } else if path.starts_with("/final.mkv") {
                        assert!(
                            req.lines()
                                .any(|l| l
                                    .eq_ignore_ascii_case("x-plex-token: STREAM_PLEX_SECRET_4242")),
                            "Same-origin stream redirect must keep X-Plex-Token"
                        );
                        if req.starts_with("HEAD ") {
                            "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n"
                                .to_string()
                        } else {
                            "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-3/4\r\nContent-Length: 4\r\nConnection: close\r\n\r\nOKAY"
                                .to_string()
                        }
                    } else {
                        "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            .to_string()
                    };
                    let _ = sock.write_all(resp.as_bytes()).await;
                });
            }
        });

        // 1. Authenticated HttpByteSource rejects cross-origin redirect without hitting CDN.
        let auth_cross = HttpByteSource::new(
            format!("http://127.0.0.1:{origin_port}/cross-origin?api_key=QuerySecret"),
            &[format!("X-Plex-Token: {secret}")],
            false,
        );
        let err = auth_cross
            .metadata()
            .await
            .expect_err("Authenticated HttpByteSource must reject cross-origin redirect");
        assert!(
            err.contains("Blocked redirect"),
            "Expected Blocked redirect error, got: {err}"
        );
        assert!(
            !err.contains(secret) && !err.contains("QuerySecret") && !err.contains("CdnLeak"),
            "Sanitized error leaked credentials: {err}"
        );
        assert_eq!(
            cdn_hits.load(Ordering::SeqCst),
            0,
            "Cross-origin CDN must receive 0 hits for authenticated HttpByteSource"
        );

        // 2. Authenticated HttpByteSource allows same-origin redirect and reads bytes.
        let auth_same = HttpByteSource::new(
            format!("http://127.0.0.1:{origin_port}/same-origin"),
            &[format!("X-Plex-Token: {secret}")],
            false,
        );
        assert_eq!(auth_same.read_range(0, 4).await.unwrap(), b"OKAY");

        // 3. Unauthenticated HttpByteSource (empty headers) allows cross-origin redirect.
        let unauth_cross = HttpByteSource::new(
            format!("http://127.0.0.1:{origin_port}/cross-origin"),
            &[],
            false,
        );
        assert_eq!(unauth_cross.read_range(0, 4).await.unwrap(), b"DATA");
        assert!(
            cdn_hits.load(Ordering::SeqCst) >= 2,
            "Unauthenticated HttpByteSource should follow cross-origin CDN redirect"
        );

        origin_srv.abort();
        cdn_srv.abort();
    }
}
