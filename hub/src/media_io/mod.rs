//! Media-IO abstractions for `luma-hub`: random-access byte sources, aligned-chunk
//! concurrent HTTP Range read-ahead cache with singleflight deduplication & seek
//! cancellation, and an ephemeral CSPRNG-token loopback HTTP/1.1 streaming proxy.

pub mod http_source;
mod memory_budget;
pub mod range_cache;
pub mod stream_proxy;

use std::future::Future;
use std::pin::Pin;

pub type BoxFuture<'a, T> = Pin<Box<dyn Future<Output = T> + Send + 'a>>;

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

/// Detects whether a remote URL or MIME content-type represents a live / adaptive
/// manifest stream (HLS / DASH / Icecast) that should stay native in mpv/FFmpeg rather
/// than passing through the byte-range proxy.
pub fn detect_is_live_stream(url: &str, content_type: &str) -> bool {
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
            | "application/dash+xml"
    ) {
        return true;
    }

    let path_part = url
        .split(['?', '#'])
        .next()
        .unwrap_or(url)
        .to_ascii_lowercase();
    path_part.ends_with(".m3u8")
        || path_part.ends_with(".m3u")
        || path_part.ends_with(".mpd")
        || path_part.ends_with(".ism/manifest")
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
