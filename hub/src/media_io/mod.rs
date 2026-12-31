//! Media-IO abstractions for `luma-hub`: random-access byte sources, aligned-chunk
//! concurrent HTTP Range read-ahead cache with singleflight deduplication & seek
//! cancellation, and an ephemeral CSPRNG-token loopback HTTP/1.1 streaming proxy.

pub mod http_source;
pub mod memory_budget;
pub mod range_cache;
pub mod stream_proxy;

use std::future::Future;
use std::pin::Pin;
use url::Url;

pub type BoxFuture<'a, T> = Pin<Box<dyn Future<Output = T> + Send + 'a>>;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ConfinementMode {
    LoopbackRangeProxy,
    DirectRedactedHeaders,
    RejectedUnsafe,
}

impl ConfinementMode {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::LoopbackRangeProxy => "loopback_range_proxy",
            Self::DirectRedactedHeaders => "direct_redacted_headers",
            Self::RejectedUnsafe => "rejected_unsafe",
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StreamKind {
    Local,
    HttpRange,
    HttpNonRange,
    Hls,
    Dash,
    Live,
}

impl StreamKind {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Local => "local",
            Self::HttpRange => "http-range",
            Self::HttpNonRange => "http-non-range",
            Self::Hls => "hls",
            Self::Dash => "dash",
            Self::Live => "live",
        }
    }
}

#[derive(Debug, Clone)]
pub struct StreamMetadata {
    pub total_size: Option<u64>,
    pub content_type: String,
    pub supports_ranges: bool,
    pub etag: Option<String>,
    pub is_live: bool,
    pub is_audio: bool,
}

/// Async random-access byte source (implemented by `HttpByteSource`; extensible to
/// SFTP, SMB, NFS, or encrypted containers without changing the cache or HTTP proxy).
pub trait MediaByteSource: Send + Sync {
    fn metadata(&self) -> BoxFuture<'_, Result<StreamMetadata, String>>;
    /// Read up to `len` bytes starting at `offset`. Returning an empty `Vec` signals EOF.
    fn read_range(&self, offset: u64, len: usize) -> BoxFuture<'_, Result<Vec<u8>, String>>;
}

pub fn detect_is_hls_stream(url: &str, content_type: &str) -> bool {
    let ct = content_type
        .split(';')
        .next()
        .unwrap_or("")
        .trim()
        .to_ascii_lowercase();
    if matches!(
        ct.as_str(),
        "application/vnd.apple.mpegurl"
            | "application/x-mpegurl"
            | "audio/mpegurl"
            | "audio/x-mpegurl"
    ) {
        return true;
    }

    let path_part = url
        .split(['?', '#'])
        .next()
        .unwrap_or(url)
        .to_ascii_lowercase();
    path_part.ends_with(".m3u8") || path_part.ends_with(".m3u")
}

pub fn detect_is_dash_stream(url: &str, content_type: &str) -> bool {
    let ct = content_type
        .split(';')
        .next()
        .unwrap_or("")
        .trim()
        .to_ascii_lowercase();
    if ct == "application/dash+xml" {
        return true;
    }

    let path_part = url
        .split(['?', '#'])
        .next()
        .unwrap_or(url)
        .to_ascii_lowercase();
    path_part.ends_with(".mpd") || path_part.ends_with(".ism/manifest")
}

/// Detects whether a remote URL or MIME content-type represents a live / adaptive
/// manifest stream (HLS / DASH / Icecast) that should stay native in mpv/FFmpeg rather
/// than passing through the byte-range proxy.
pub fn detect_is_live_stream(url: &str, content_type: &str) -> bool {
    detect_is_hls_stream(url, content_type) || detect_is_dash_stream(url, content_type)
}

/// Returns true if an HTTP/HTTPS URL embeds `user[:pass]@` userinfo.
pub fn url_has_embedded_userinfo(url: &Url) -> bool {
    !url.username().is_empty() || url.password().is_some()
}

/// Returns true if a URL carries credential-bearing query parameters (e.g. `api_key`, `token`,
/// `password`, `secret`, `x-emby-token`) that must never be handed directly to external players
/// or leaked into logs.
pub fn url_has_credential_query(url: &Url) -> bool {
    url.query_pairs().any(|(key, val)| {
        if val.is_empty() {
            return false;
        }
        let lower = key.to_ascii_lowercase();
        matches!(
            lower.as_str(),
            "api_key"
                | "apikey"
                | "api-key"
                | "token"
                | "access_token"
                | "access-token"
                | "auth"
                | "auth_token"
                | "authorization"
                | "password"
                | "passwd"
                | "pass"
                | "pwd"
                | "secret"
                | "session_token"
                | "x-emby-token"
                | "x-mediabrowser-token"
                | "x-plex-token"
        )
    })
}

/// Validates and normalizes in-memory HTTP header lines (`Name: Value`), rejecting CRLF/NUL
/// header smuggling or malformed lines.
pub fn validate_http_headers(headers: &[String]) -> Result<Vec<String>, String> {
    let mut clean = Vec::with_capacity(headers.len());
    for line in headers {
        if line.contains('\r') || line.contains('\n') || line.contains('\0') {
            return Err("HTTP 请求头包含非法控制字符".into());
        }
        let trimmed = line.trim();
        if trimmed.is_empty() {
            continue;
        }
        let Some((name, value)) = trimmed.split_once(':') else {
            return Err("HTTP 请求头格式无效".into());
        };
        let name = name.trim();
        let value = value.trim();
        if name.is_empty()
            || !name
                .bytes()
                .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_'))
        {
            return Err("HTTP 请求头名称非法".into());
        }
        clean.push(format!("{name}: {value}"));
    }
    Ok(clean)
}

/// Returns diagnostic-safe header lines where sensitive credential values are replaced with
/// `<redacted>` so logs/RPC metadata never expose secrets.
pub fn redact_sensitive_headers(headers: &[String]) -> Vec<String> {
    headers
        .iter()
        .filter_map(|line| {
            let (name, value) = line.split_once(':')?;
            let name = name.trim();
            let value = value.trim();
            if name.is_empty() {
                return None;
            }
            let lower = name.to_ascii_lowercase();
            let sensitive = matches!(
                lower.as_str(),
                "authorization"
                    | "proxy-authorization"
                    | "cookie"
                    | "set-cookie"
                    | "x-emby-token"
                    | "x-mediabrowser-token"
                    | "x-plex-token"
                    | "x-api-key"
                    | "api-key"
                    | "x-auth-token"
            );
            if sensitive {
                Some(format!("{name}: <redacted>"))
            } else {
                Some(format!("{name}: {value}"))
            }
        })
        .collect()
}

/// Detects whether a remote URL or MIME content-type is a pure-audio track eligible for
/// bounded RAM preloading and audio-sized chunks.
pub fn detect_is_audio_stream(url: &str, content_type: &str) -> bool {
    let ct = content_type
        .split(';')
        .next()
        .unwrap_or("")
        .trim()
        .to_ascii_lowercase();
    if ct.starts_with("audio/") && !ct.contains("mpegurl") {
        return true;
    }

    let path_part = url
        .split(['?', '#'])
        .next()
        .unwrap_or(url)
        .to_ascii_lowercase();
    [
        ".flac", ".wav", ".aiff", ".aif", ".alac", ".ape", ".wv", ".dsf", ".dff", ".mp3", ".m4a",
        ".aac", ".ogg", ".opus", ".wma",
    ]
    .iter()
    .any(|ext| path_part.ends_with(ext))
}

/// Extracts a safe URL filename hint (e.g. `Movie.mkv` or `Track.flac`) for player
/// container/extension detection when building loopback proxy URLs.
pub fn filename_hint_from_url(url: &str) -> Option<String> {
    let path_part = url.split(['?', '#']).next().unwrap_or(url);
    let last = path_part.rsplit('/').next()?.trim();
    if last.is_empty() || last.len() > 128 {
        return None;
    }
    let decoded = urlencoding::decode(last)
        .map(|c| c.into_owned())
        .unwrap_or_else(|_| last.to_string());
    let clean: String = decoded
        .chars()
        .filter(|c| c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '-'))
        .collect();
    if clean.is_empty() || clean == "." || clean == ".." {
        None
    } else {
        Some(clean)
    }
}
