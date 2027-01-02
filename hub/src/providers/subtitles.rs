//! Pluggable online & remote subtitle search and download providers (`SubtitleProvider`).
//!
//! Built-in adapters:
//! - `JellyfinEmbySubtitleProvider`: lists server-hosted subtitle streams and queries
//!   Jellyfin/Emby remote subtitle search using existing Hub server credentials.
//! - `OpenSubtitlesProvider`: MIT-clean pure-Rust REST v1 client with optional API key
//!   stored in the Hub keyring (never exposed to QML, logs, or error strings).
//!
//! Security guardrails:
//! - All outbound HTTP requests use `providers::client_for_url`, `ssrf_safe_redirect_policy`,
//!   explicit request timeouts (`SUBTITLE_HTTP_TIMEOUT`), and `read_body_bounded` with a
//!   strict 4 MiB cap (`MAX_SUBTITLE_BYTES`).
//! - Downloaded subtitle filenames reject `..` segments and NUL bytes, strip directory
//!   separators, enforce the extension allowlist (`.srt`, `.ass`, `.ssa`, `.vtt`, `.sub`),
//!   and write atomically strictly inside the managed Hub subtitle cache directory.

use crate::db::RemoteSource;
use crate::media_io::BoxFuture;
use crate::providers::{
    authenticated_client_for_url, format_http_status_err, format_reqwest_error,
    is_private_or_loopback_host, jellyfin_emby, public_api_client, public_fetch_client,
    read_body_bounded, should_bypass_proxy, validate_public_fetch_url,
};
use serde::{Deserialize, Serialize};
use std::fs::OpenOptions;
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::time::Duration;
use url::Url;

pub const MAX_SUBTITLE_BYTES: usize = 4 * 1024 * 1024; // 4 MiB strict per-subtitle cap
pub const SUBTITLE_HTTP_TIMEOUT: Duration = Duration::from_secs(12);
pub const DEFAULT_OPENSUBTITLES_BASE_URL: &str = "https://api.opensubtitles.com";
pub const OPENSUBTITLES_SECRET_KEY: &str = "subtitle_opensubtitles_api_key";
pub const OPENSUBTITLES_BASE_URL_SETTING: &str = "subtitle.opensubtitles.baseUrl";

pub const ALLOWED_SUBTITLE_EXTENSIONS: &[&str] = &["srt", "ass", "ssa", "vtt", "sub"];

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct DerivedSearchMetadata {
    pub query: String,
    pub season: Option<u32>,
    pub episode: Option<u32>,
    pub movie_hash: Option<String>,
    pub item_id: Option<String>,
}

#[derive(Debug, Clone, Default)]
pub struct SubtitleSearchRequest {
    pub query: String,
    pub language: String,
    pub media_path: String,
    pub season: Option<u32>,
    pub episode: Option<u32>,
    pub movie_hash: Option<String>,
    pub item_id: Option<String>,
    pub limit: usize,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SubtitleCandidate {
    pub id: String,
    pub provider: String,
    pub provider_name: String,
    pub title: String,
    pub language: String,
    pub format: String,
    pub filename: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub source_id: Option<i64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub item_id: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub media_source_id: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub stream_index: Option<i64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub remote_subtitle_id: Option<String>,
    #[serde(default)]
    pub download_count: u64,
    #[serde(default)]
    pub rating: f64,
    #[serde(default)]
    pub hash_match: bool,
    #[serde(default)]
    pub hearing_impaired: bool,
    #[serde(default)]
    pub forced: bool,
    #[serde(default)]
    pub score: f64,
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SubtitleDownloadRequest {
    pub provider: String,
    pub subtitle_id: String,
    pub filename: String,
    pub format: String,
    pub language: String,
    pub source_id: Option<i64>,
    pub item_id: Option<String>,
    pub media_source_id: Option<String>,
    pub stream_index: Option<i64>,
    pub remote_subtitle_id: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SubtitleProviderOutcome {
    pub provider: String,
    pub provider_name: String,
    pub configured: bool,
    pub needs_setup: bool,
    pub setup_message: String,
    pub error: String,
    pub candidates: Vec<SubtitleCandidate>,
}

pub type SubtitleDownloadPayload = (Vec<u8>, String, String);

/// Pluggable online/remote subtitle provider interface.
pub trait SubtitleProvider: Send + Sync {
    fn id(&self) -> &'static str;
    fn display_name(&self) -> &'static str;

    fn search<'a>(
        &'a self,
        req: &'a SubtitleSearchRequest,
    ) -> BoxFuture<'a, SubtitleProviderOutcome>;

    fn download_bytes<'a>(
        &'a self,
        req: &'a SubtitleDownloadRequest,
    ) -> BoxFuture<'a, Result<SubtitleDownloadPayload, String>>;
}

// ============================================================================
// Extension Validation, Filename Sanitization & Managed Cache Directory Writer
// ============================================================================

pub fn validate_subtitle_extension(raw_ext: &str) -> Result<&'static str, String> {
    let ext = raw_ext.trim().trim_start_matches('.').to_ascii_lowercase();
    for &allowed in ALLOWED_SUBTITLE_EXTENSIONS {
        if ext == allowed {
            return Ok(allowed);
        }
    }
    Err(format!(
        "不支持的字幕格式 '.{ext}'（仅允许 .srt / .ass / .ssa / .vtt / .sub）"
    ))
}

/// Sanitizes a subtitle filename:
/// - Rejects NUL bytes and any `..` path traversal segment.
/// - Strips directory separators (`/` and `\`) to produce a flat single filename.
/// - Validates the final extension against `ALLOWED_SUBTITLE_EXTENSIONS`.
pub fn sanitize_subtitle_filename(
    raw_name: &str,
    fallback_stem: &str,
    fallback_ext: &str,
) -> Result<(String, &'static str), String> {
    if raw_name.contains('\0') || fallback_stem.contains('\0') {
        return Err("字幕文件名包含非法空字符".into());
    }
    if raw_name.contains("..") {
        return Err("已拦截非法字幕路径（禁止包含 '..' 路径穿越片段）".into());
    }

    // Strip directory separators by taking the last non-empty component after `/` or `\`.
    let stripped = raw_name
        .split(['/', '\\'])
        .rfind(|seg| !seg.trim().is_empty())
        .unwrap_or("")
        .trim();

    if stripped == "." || stripped == ".." {
        return Err("已拦截非法字幕文件名".into());
    }

    let (raw_stem, raw_ext) = match stripped.rsplit_once('.') {
        Some((s, e)) if !s.is_empty() && !e.is_empty() => (s, e),
        _ => (stripped, fallback_ext),
    };

    let valid_ext = validate_subtitle_extension(raw_ext)?;

    let clean_stem: String = raw_stem
        .chars()
        .map(|c| {
            if c.is_alphanumeric() || matches!(c, '-' | '_' | '.' | ' ') {
                c
            } else {
                '_'
            }
        })
        .collect::<String>()
        .trim_matches(|c: char| c == '.' || c == ' ' || c == '_')
        .chars()
        .take(96)
        .collect();

    let safe_stem = if clean_stem.is_empty() || clean_stem.contains("..") {
        let fb: String = fallback_stem
            .chars()
            .filter(|c| c.is_ascii_alphanumeric() || matches!(c, '-' | '_'))
            .take(48)
            .collect();
        if fb.is_empty() {
            "subtitle".to_string()
        } else {
            fb
        }
    } else {
        clean_stem
    };

    Ok((format!("{safe_stem}.{valid_ext}"), valid_ext))
}

/// Ensures `cache_dir` exists (mode `0700` on Unix, never a symlink), sanitizes the filename,
/// verifies the resolved destination stays strictly inside `cache_dir`, and writes atomically.
pub fn write_subtitle_to_cache_dir(
    cache_dir: &Path,
    raw_filename: &str,
    fallback_stem: &str,
    fallback_ext: &str,
    bytes: &[u8],
) -> Result<(PathBuf, String, &'static str), String> {
    if bytes.is_empty() {
        return Err("下载的字幕文件为空".into());
    }
    if bytes.len() > MAX_SUBTITLE_BYTES {
        return Err(format!(
            "字幕文件超过 {} bytes 大小限制",
            MAX_SUBTITLE_BYTES
        ));
    }

    let (safe_name, valid_ext) =
        sanitize_subtitle_filename(raw_filename, fallback_stem, fallback_ext)?;

    // Ensure managed cache directory exists and is not a symlink
    if let Ok(meta) = std::fs::symlink_metadata(cache_dir)
        && (meta.file_type().is_symlink() || !meta.is_dir())
    {
        return Err("字幕缓存目录非法（禁止符号链接或非目录路径）".into());
    }
    std::fs::create_dir_all(cache_dir).map_err(|e| format!("无法创建字幕缓存目录: {e}"))?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let _ = std::fs::set_permissions(cache_dir, std::fs::Permissions::from_mode(0o700));
    }

    let canonical_cache =
        std::fs::canonicalize(cache_dir).map_err(|e| format!("无法解析字幕缓存目录路径: {e}"))?;

    // Prefix with a short deterministic hash of the content so distinct downloads do not collide
    let mut hash: u64 = 14695981039346656037;
    for b in bytes.iter().take(65_536) {
        hash ^= *b as u64;
        hash = hash.wrapping_mul(1099511628211);
    }
    let final_filename = format!("{hash:08x}_{safe_name}");
    let dest_path = canonical_cache.join(&final_filename);

    // Strictly verify lexical containment inside canonical_cache
    if dest_path.parent() != Some(canonical_cache.as_path())
        || !dest_path.starts_with(&canonical_cache)
    {
        return Err("已拦截越界字幕写入路径".into());
    }
    if let Ok(meta) = std::fs::symlink_metadata(&dest_path)
        && meta.file_type().is_symlink()
    {
        return Err("已拦截符号链接字幕目标路径".into());
    }

    // Atomic temp-file write + rename inside canonical_cache
    let mut rand_bytes = [0u8; 4];
    let _ = getrandom::fill(&mut rand_bytes);
    let rand_hex: String = rand_bytes.iter().map(|b| format!("{b:02x}")).collect();
    let tmp_path = canonical_cache.join(format!(".sub.tmp.{}.{rand_hex}", std::process::id()));

    let mut opts = OpenOptions::new();
    opts.write(true).create_new(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        opts.mode(0o600);
    }

    let write_res = opts.open(&tmp_path).and_then(|mut f| {
        f.write_all(bytes)?;
        f.sync_all()?;
        std::fs::rename(&tmp_path, &dest_path)
    });
    if let Err(e) = write_res {
        let _ = std::fs::remove_file(&tmp_path);
        return Err(format!("写入字幕缓存失败: {e}"));
    }

    let canonical_dest =
        std::fs::canonicalize(&dest_path).map_err(|e| format!("无法校验已保存字幕路径: {e}"))?;
    if !canonical_dest.starts_with(&canonical_cache) {
        let _ = std::fs::remove_file(&dest_path);
        return Err("已拦截越界字幕缓存路径".into());
    }

    Ok((canonical_dest, final_filename, valid_ext))
}

// ============================================================================
// Metadata Derivation & OpenSubtitles 64-bit MovieHash (Pure-Rust, MIT)
// ============================================================================

/// Computes the standard 64-bit OpenSubtitles moviehash (filesize + sum of first & last 64 KiB
/// little-endian u64 words) for local files >= 128 KiB.
pub fn compute_opensubtitles_moviehash(path: &Path) -> Option<String> {
    let mut file = std::fs::File::open(path).ok()?;
    let size = file.metadata().ok()?.len();
    if size < 131_072 {
        return None;
    }
    const CHUNK: usize = 65_536;
    let mut buf = vec![0u8; CHUNK];
    let mut hash: u64 = size;

    file.read_exact(&mut buf).ok()?;
    for &word in buf.as_chunks::<8>().0 {
        hash = hash.wrapping_add(u64::from_le_bytes(word));
    }

    file.seek(SeekFrom::End(-(CHUNK as i64))).ok()?;
    file.read_exact(&mut buf).ok()?;
    for &word in buf.as_chunks::<8>().0 {
        hash = hash.wrapping_add(u64::from_le_bytes(word));
    }

    Some(format!("{hash:016x}"))
}

fn parse_season_episode_from_text(text: &str) -> (Option<u32>, Option<u32>) {
    let bytes = text.as_bytes();
    // Pattern 1: S01E02 (case-insensitive)
    for i in 0..bytes.len() {
        if matches!(bytes[i], b'S' | b's') {
            let mut j = i + 1;
            let s_start = j;
            while j < bytes.len() && bytes[j].is_ascii_digit() && j - s_start < 3 {
                j += 1;
            }
            if j > s_start && j < bytes.len() && matches!(bytes[j], b'E' | b'e') {
                let e_start = j + 1;
                let mut k = e_start;
                while k < bytes.len() && bytes[k].is_ascii_digit() && k - e_start < 3 {
                    k += 1;
                }
                if k > e_start
                    && let (Ok(s), Ok(e)) = (
                        text[s_start..j].parse::<u32>(),
                        text[e_start..k].parse::<u32>(),
                    )
                {
                    return (Some(s), Some(e));
                }
            }
        }
    }
    (None, None)
}

fn clean_media_title(raw: &str) -> String {
    let replaced: String = raw
        .chars()
        .map(|c| if matches!(c, '.' | '_' | '-') { ' ' } else { c })
        .collect();
    let stop_tokens = [
        "2160p", "1080p", "720p", "480p", "4k", "uhd", "bluray", "bdrip", "remux", "web", "webrip",
        "webdl", "hdtv", "x264", "x265", "h264", "h265", "hevc", "av1", "hdr", "hdr10", "dv",
        "dovi", "atmos", "dts", "aac", "flac", "10bit",
    ];
    let mut kept = Vec::new();
    for tok in replaced.split_whitespace() {
        let low = tok.to_ascii_lowercase();
        let trimmed = low.trim_matches(|c: char| !c.is_alphanumeric());
        if stop_tokens.contains(&trimmed) {
            break;
        }
        if parse_season_episode_from_text(tok).0.is_some() {
            break;
        }
        kept.push(tok);
    }
    let joined = kept.join(" ");
    if joined.trim().is_empty() {
        replaced.split_whitespace().collect::<Vec<_>>().join(" ")
    } else {
        joined
    }
}

pub fn derive_search_metadata(
    media_path: &str,
    explicit_query: Option<&str>,
    explicit_season: Option<u32>,
    explicit_episode: Option<u32>,
) -> DerivedSearchMetadata {
    let trimmed_path = media_path.trim();
    let item_id = jellyfin_emby::extract_item_id_from_url(trimmed_path);

    let local_path = trimmed_path.strip_prefix("file://").unwrap_or(trimmed_path);
    let is_remote = trimmed_path.starts_with("http://")
        || trimmed_path.starts_with("https://")
        || trimmed_path.starts_with("dav://")
        || trimmed_path.starts_with("davs://")
        || trimmed_path.starts_with("rtsp://");

    let stem = if is_remote {
        Url::parse(trimmed_path)
            .ok()
            .and_then(|u| {
                u.path_segments()
                    .and_then(|mut s| s.rfind(|seg| !seg.is_empty() && *seg != "stream"))
                    .map(|s| {
                        urlencoding::decode(s)
                            .map(|c| c.into_owned())
                            .unwrap_or_else(|_| s.to_string())
                    })
            })
            .unwrap_or_default()
    } else {
        Path::new(local_path)
            .file_stem()
            .map(|s| s.to_string_lossy().to_string())
            .unwrap_or_default()
    };

    let (derived_s, derived_e) = parse_season_episode_from_text(&stem);
    let season = explicit_season.or(derived_s);
    let episode = explicit_episode.or(derived_e);

    let query = explicit_query
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .map(str::to_string)
        .unwrap_or_else(|| {
            if item_id.is_some() {
                String::new()
            } else {
                clean_media_title(&stem)
            }
        });

    let movie_hash = if !is_remote && !local_path.is_empty() {
        compute_opensubtitles_moviehash(Path::new(local_path))
    } else {
        None
    };

    DerivedSearchMetadata {
        query,
        season,
        episode,
        movie_hash,
        item_id,
    }
}

// ============================================================================
// Adapter 1: Jellyfin / Emby Remote Subtitles
// ============================================================================

pub struct JellyfinEmbySubtitleProvider {
    pub source: RemoteSource,
}

impl SubtitleProvider for JellyfinEmbySubtitleProvider {
    fn id(&self) -> &'static str {
        if self.source.protocol.eq_ignore_ascii_case("emby") {
            "emby"
        } else {
            "jellyfin"
        }
    }

    fn display_name(&self) -> &'static str {
        if self.source.protocol.eq_ignore_ascii_case("emby") {
            "Emby"
        } else {
            "Jellyfin"
        }
    }

    fn search<'a>(
        &'a self,
        req: &'a SubtitleSearchRequest,
    ) -> BoxFuture<'a, SubtitleProviderOutcome> {
        Box::pin(async move {
            let Some(item_id) = req
                .item_id
                .as_deref()
                .map(str::trim)
                .filter(|s| !s.is_empty())
                .map(str::to_string)
                .or_else(|| jellyfin_emby::extract_item_id_from_url(&req.media_path))
            else {
                return SubtitleProviderOutcome {
                    provider: self.id().to_string(),
                    provider_name: self.display_name().to_string(),
                    configured: !self.source.secret.is_empty(),
                    needs_setup: self.source.secret.is_empty(),
                    setup_message: String::new(),
                    error: "当前媒体不是 Jellyfin / Emby 远程项目".into(),
                    candidates: Vec::new(),
                };
            };

            match jellyfin_emby::list_and_search_subtitles(
                &self.source,
                &item_id,
                &req.language,
                req.limit,
            )
            .await
            {
                Ok(candidates) => SubtitleProviderOutcome {
                    provider: self.id().to_string(),
                    provider_name: self.display_name().to_string(),
                    configured: true,
                    needs_setup: false,
                    setup_message: String::new(),
                    error: String::new(),
                    candidates,
                },
                Err(err) => SubtitleProviderOutcome {
                    provider: self.id().to_string(),
                    provider_name: self.display_name().to_string(),
                    configured: !self.source.secret.is_empty(),
                    needs_setup: self.source.secret.is_empty(),
                    setup_message: String::new(),
                    error: err,
                    candidates: Vec::new(),
                },
            }
        })
    }

    fn download_bytes<'a>(
        &'a self,
        req: &'a SubtitleDownloadRequest,
    ) -> BoxFuture<'a, Result<SubtitleDownloadPayload, String>> {
        Box::pin(async move { jellyfin_emby::download_subtitle_bytes(&self.source, req).await })
    }
}

// ============================================================================
// Adapter 2: OpenSubtitles REST API v1 (Configurable Public Provider)
// ============================================================================

pub struct OpenSubtitlesProvider {
    pub base_url: String,
    pub api_key: Option<String>,
    allow_local_fixture: bool,
    #[cfg(test)]
    download_client_override: Option<reqwest::Client>,
}

impl OpenSubtitlesProvider {
    pub fn new(base_url: Option<String>, api_key: Option<String>) -> Self {
        let base = base_url
            .map(|s| s.trim().trim_end_matches('/').to_string())
            .filter(|s| !s.is_empty())
            .unwrap_or_else(|| DEFAULT_OPENSUBTITLES_BASE_URL.to_string());
        let key = api_key.and_then(|k| {
            let clean: String = k
                .trim()
                .chars()
                .filter(|&c| !matches!(c, '\r' | '\n' | '\0'))
                .collect();
            if clean.is_empty() { None } else { Some(clean) }
        });
        Self {
            base_url: base,
            api_key: key,
            allow_local_fixture: false,
            #[cfg(test)]
            download_client_override: None,
        }
    }

    #[cfg(test)]
    pub(crate) fn new_local_fixture(base_url: String, api_key: Option<String>) -> Self {
        let mut prov = Self::new(Some(base_url), api_key);
        prov.allow_local_fixture = true;
        prov
    }

    #[cfg(test)]
    fn with_download_client(mut self, client: reqwest::Client) -> Self {
        self.download_client_override = Some(client);
        self
    }

    fn api_client_for_endpoint(&self, endpoint: &str) -> Result<&'static reqwest::Client, String> {
        if self.allow_local_fixture {
            return Ok(authenticated_client_for_url(endpoint));
        }
        validate_opensubtitles_base_url(&self.base_url)?;
        Ok(public_api_client())
    }

    fn map_language_param(lang: &str) -> Option<&'static str> {
        match lang.trim().to_ascii_lowercase().as_str() {
            "" | "all" | "*" => None,
            "zh" | "zh-cn" | "zh-hans" | "chi" | "zho" => Some("zh-cn,zh-tw"),
            "zh-tw" | "zh-hant" => Some("zh-tw"),
            "en" | "en-us" | "en-gb" | "eng" => Some("en"),
            "ja" | "jp" | "jpn" => Some("ja"),
            "ko" | "kr" | "kor" => Some("ko"),
            "fr" | "fre" | "fra" => Some("fr"),
            "de" | "ger" | "deu" => Some("de"),
            "es" | "spa" => Some("es"),
            "ru" | "rus" => Some("ru"),
            _ => None,
        }
    }

    fn infer_format(file_name: &str) -> &'static str {
        let ext = file_name.rsplit_once('.').map(|(_, e)| e).unwrap_or("srt");
        validate_subtitle_extension(ext).unwrap_or("srt")
    }
}

pub fn validate_opensubtitles_base_url(raw_url: &str) -> Result<Url, String> {
    let parsed =
        Url::parse(raw_url.trim()).map_err(|_| "OpenSubtitles 服务地址格式无效".to_string())?;
    if !matches!(parsed.scheme(), "http" | "https") {
        return Err("字幕服务地址必须以 http:// 或 https:// 开头".into());
    }
    if parsed.host().is_none()
        || is_private_or_loopback_host(&parsed)
        || should_bypass_proxy(&parsed)
    {
        return Err("已拦截 SSRF：OpenSubtitles 服务地址禁止指向回环或内网地址".into());
    }
    Ok(parsed)
}

impl SubtitleProvider for OpenSubtitlesProvider {
    fn id(&self) -> &'static str {
        "opensubtitles"
    }

    fn display_name(&self) -> &'static str {
        "OpenSubtitles"
    }

    fn search<'a>(
        &'a self,
        req: &'a SubtitleSearchRequest,
    ) -> BoxFuture<'a, SubtitleProviderOutcome> {
        Box::pin(async move {
            let Some(api_key) = self.api_key.as_deref() else {
                return SubtitleProviderOutcome {
                    provider: self.id().to_string(),
                    provider_name: self.display_name().to_string(),
                    configured: false,
                    needs_setup: true,
                    setup_message:
                        "尚未配置 OpenSubtitles API Key。请在下方输入 API Key（将安全保存于系统钥匙串中），即可在线搜索字幕。"
                            .into(),
                    error: String::new(),
                    candidates: Vec::new(),
                };
            };

            let q = req.query.trim();
            if q.is_empty() && req.movie_hash.is_none() {
                return SubtitleProviderOutcome {
                    provider: self.id().to_string(),
                    provider_name: self.display_name().to_string(),
                    configured: true,
                    needs_setup: false,
                    setup_message: String::new(),
                    error: "请输入片名或关键词后再搜索在线字幕".into(),
                    candidates: Vec::new(),
                };
            }

            let Ok(mut url) = Url::parse(&format!("{}/api/v1/subtitles", self.base_url)) else {
                return SubtitleProviderOutcome {
                    provider: self.id().to_string(),
                    provider_name: self.display_name().to_string(),
                    configured: true,
                    needs_setup: false,
                    setup_message: String::new(),
                    error: "OpenSubtitles 服务地址无效".into(),
                    candidates: Vec::new(),
                };
            };
            {
                let mut pairs = url.query_pairs_mut();
                if !q.is_empty() {
                    pairs.append_pair("query", q);
                }
                if let Some(lang) = Self::map_language_param(&req.language) {
                    pairs.append_pair("languages", lang);
                }
                if let Some(h) = req.movie_hash.as_deref().filter(|s| !s.is_empty()) {
                    pairs.append_pair("moviehash", h);
                }
                if let Some(s) = req.season {
                    pairs.append_pair("season_number", &s.to_string());
                }
                if let Some(e) = req.episode {
                    pairs.append_pair("episode_number", &e.to_string());
                }
                pairs.append_pair("order_by", "download_count");
                pairs.append_pair("order_direction", "desc");
            }

            let client = match self.api_client_for_endpoint(url.as_str()) {
                Ok(c) => c,
                Err(e) => {
                    return SubtitleProviderOutcome {
                        provider: self.id().to_string(),
                        provider_name: self.display_name().to_string(),
                        configured: true,
                        needs_setup: false,
                        setup_message: String::new(),
                        error: e,
                        candidates: Vec::new(),
                    };
                }
            };
            let resp = match client
                .get(url.as_str())
                .header("Api-Key", api_key)
                .header("Accept", "application/json")
                .timeout(SUBTITLE_HTTP_TIMEOUT)
                .send()
                .await
            {
                Ok(r) => r,
                Err(e) => {
                    return SubtitleProviderOutcome {
                        provider: self.id().to_string(),
                        provider_name: self.display_name().to_string(),
                        configured: true,
                        needs_setup: false,
                        setup_message: String::new(),
                        error: format!("OpenSubtitles 请求失败: {}", format_reqwest_error(e)),
                        candidates: Vec::new(),
                    };
                }
            };

            if resp.status().as_u16() == 401 || resp.status().as_u16() == 403 {
                return SubtitleProviderOutcome {
                    provider: self.id().to_string(),
                    provider_name: self.display_name().to_string(),
                    configured: true,
                    needs_setup: true,
                    setup_message:
                        "OpenSubtitles API Key 鉴权失败，请检查并重新保存有效的 API Key。".into(),
                    error: format_http_status_err("OpenSubtitles", resp.status()),
                    candidates: Vec::new(),
                };
            }
            if !resp.status().is_success() {
                return SubtitleProviderOutcome {
                    provider: self.id().to_string(),
                    provider_name: self.display_name().to_string(),
                    configured: true,
                    needs_setup: false,
                    setup_message: String::new(),
                    error: format_http_status_err("OpenSubtitles", resp.status()),
                    candidates: Vec::new(),
                };
            }

            let bytes = match read_body_bounded(resp, MAX_SUBTITLE_BYTES).await {
                Ok(b) => b,
                Err(e) => {
                    return SubtitleProviderOutcome {
                        provider: self.id().to_string(),
                        provider_name: self.display_name().to_string(),
                        configured: true,
                        needs_setup: false,
                        setup_message: String::new(),
                        error: e,
                        candidates: Vec::new(),
                    };
                }
            };

            let json: serde_json::Value = match serde_json::from_slice(&bytes) {
                Ok(v) => v,
                Err(e) => {
                    return SubtitleProviderOutcome {
                        provider: self.id().to_string(),
                        provider_name: self.display_name().to_string(),
                        configured: true,
                        needs_setup: false,
                        setup_message: String::new(),
                        error: format!("OpenSubtitles 响应解析失败: {e}"),
                        candidates: Vec::new(),
                    };
                }
            };

            let mut out = Vec::new();
            if let Some(arr) = json.get("data").and_then(|v| v.as_array()) {
                for item in arr {
                    let Some(attrs) = item.get("attributes") else {
                        continue;
                    };
                    let Some(files) = attrs.get("files").and_then(|v| v.as_array()) else {
                        continue;
                    };
                    let Some(first_file) = files.first() else {
                        continue;
                    };
                    let Some(file_id) = first_file
                        .get("file_id")
                        .and_then(|v| {
                            v.as_i64()
                                .map(|n| n.to_string())
                                .or_else(|| v.as_str().map(str::to_string))
                        })
                        .filter(|s| !s.trim().is_empty())
                    else {
                        continue;
                    };
                    let file_name = first_file
                        .get("file_name")
                        .and_then(|v| v.as_str())
                        .filter(|s| !s.trim().is_empty())
                        .unwrap_or("subtitle.srt");
                    let format = Self::infer_format(file_name);
                    let release = attrs
                        .get("release")
                        .and_then(|v| v.as_str())
                        .filter(|s| !s.trim().is_empty())
                        .unwrap_or(file_name);
                    let lang = attrs
                        .get("language")
                        .and_then(|v| v.as_str())
                        .unwrap_or("und");
                    let downloads = attrs
                        .get("download_count")
                        .and_then(|v| v.as_u64())
                        .unwrap_or(0);
                    let rating = attrs.get("ratings").and_then(|v| v.as_f64()).unwrap_or(0.0);
                    let hash_match = attrs
                        .get("moviehash_match")
                        .and_then(|v| v.as_bool())
                        .unwrap_or(false);
                    let hearing_impaired = attrs
                        .get("hearing_impaired")
                        .and_then(|v| v.as_bool())
                        .unwrap_or(false);
                    let forced = attrs
                        .get("foreign_parts_only")
                        .and_then(|v| v.as_bool())
                        .unwrap_or(false);

                    let score = 50.0
                        + if hash_match { 35.0 } else { 0.0 }
                        + (downloads as f64).min(5000.0) * 0.004
                        + rating.clamp(0.0, 10.0) * 1.5
                        - if hearing_impaired { 3.0 } else { 0.0 };

                    out.push(SubtitleCandidate {
                        id: file_id,
                        provider: "opensubtitles".to_string(),
                        provider_name: "OpenSubtitles".to_string(),
                        title: release.to_string(),
                        language: lang.to_string(),
                        format: format.to_string(),
                        filename: file_name.to_string(),
                        source_id: None,
                        item_id: None,
                        media_source_id: None,
                        stream_index: None,
                        remote_subtitle_id: None,
                        download_count: downloads,
                        rating,
                        hash_match,
                        hearing_impaired,
                        forced,
                        score,
                    });
                }
            }

            out.sort_by(|a, b| {
                b.score
                    .partial_cmp(&a.score)
                    .unwrap_or(std::cmp::Ordering::Equal)
                    .then_with(|| b.download_count.cmp(&a.download_count))
            });
            out.truncate(req.limit.clamp(1, 50));

            SubtitleProviderOutcome {
                provider: self.id().to_string(),
                provider_name: self.display_name().to_string(),
                configured: true,
                needs_setup: false,
                setup_message: String::new(),
                error: String::new(),
                candidates: out,
            }
        })
    }

    fn download_bytes<'a>(
        &'a self,
        req: &'a SubtitleDownloadRequest,
    ) -> BoxFuture<'a, Result<SubtitleDownloadPayload, String>> {
        Box::pin(async move {
            let api_key = self
                .api_key
                .as_deref()
                .ok_or_else(|| "尚未配置 OpenSubtitles API Key".to_string())?;
            let file_id: i64 = req
                .subtitle_id
                .trim()
                .parse()
                .map_err(|_| "无效的 OpenSubtitles 文件 ID".to_string())?;

            let endpoint = format!("{}/api/v1/download", self.base_url);
            let client = self.api_client_for_endpoint(&endpoint)?;
            let body = serde_json::json!({ "file_id": file_id }).to_string();
            let resp = client
                .post(&endpoint)
                .header("Api-Key", api_key)
                .header("Content-Type", "application/json")
                .header("Accept", "application/json")
                .body(body)
                .timeout(SUBTITLE_HTTP_TIMEOUT)
                .send()
                .await
                .map_err(format_reqwest_error)?;

            if !resp.status().is_success() {
                return Err(format_http_status_err("OpenSubtitles", resp.status()));
            }
            let meta_bytes = read_body_bounded(resp, 512 * 1024).await?;
            let meta: serde_json::Value = serde_json::from_slice(&meta_bytes)
                .map_err(|e| format!("OpenSubtitles 下载响应解析失败: {e}"))?;

            let download_link = meta
                .get("link")
                .and_then(|v| v.as_str())
                .map(str::trim)
                .filter(|s| !s.is_empty())
                .ok_or_else(|| "OpenSubtitles 未返回有效下载链接".to_string())?;

            let parsed_link = validate_public_fetch_url(download_link)?;

            // Route untrusted OpenSubtitles download links strictly through public_fetch_client()
            // so .no_proxy() + SsrfSafeDnsResolver + strict_public_redirect_policy (allowing public
            // HTTPS CDN redirects while blocking private hops & HTTPS-to-HTTP downgrades) are always
            // enforced, and never forward the OpenSubtitles Api-Key header on the secondary download GET.
            #[cfg(test)]
            let dl_client = self
                .download_client_override
                .as_ref()
                .unwrap_or_else(|| public_fetch_client());
            #[cfg(not(test))]
            let dl_client = public_fetch_client();
            let file_resp = dl_client
                .get(parsed_link)
                .timeout(SUBTITLE_HTTP_TIMEOUT)
                .send()
                .await
                .map_err(format_reqwest_error)?;
            if !file_resp.status().is_success() {
                return Err(format_http_status_err(
                    "Subtitle Download",
                    file_resp.status(),
                ));
            }
            let file_bytes = read_body_bounded(file_resp, MAX_SUBTITLE_BYTES).await?;

            let suggested_name = meta
                .get("file_name")
                .and_then(|v| v.as_str())
                .filter(|s| !s.trim().is_empty())
                .map(str::to_string)
                .unwrap_or_else(|| req.filename.clone());
            let ext = if !req.format.trim().is_empty() {
                validate_subtitle_extension(&req.format)?
            } else {
                Self::infer_format(&suggested_name)
            };

            Ok((file_bytes, suggested_name, ext.to_string()))
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::providers::{
        client_for_url, ssrf_safe_redirect_policy, unauthenticated_ssrf_redirect_policy,
        validate_public_resolved_addrs,
    };
    use std::net::SocketAddr;
    use std::sync::Arc;
    use std::sync::atomic::{AtomicUsize, Ordering};
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::net::TcpListener;

    fn unique_test_dir(tag: &str) -> PathBuf {
        let mut r = [0u8; 4];
        let _ = getrandom::fill(&mut r);
        let hex: String = r.iter().map(|b| format!("{b:02x}")).collect();
        std::env::temp_dir().join(format!("luma_sub_test_{tag}_{}_{hex}", std::process::id()))
    }

    #[test]
    fn sanitize_subtitle_filename_rejects_traversal_and_bad_extensions() {
        for bad in [
            "../evil.srt",
            "..\\evil.srt",
            "sub/../../etc/passwd.srt",
            "movie..name.srt",
            "foo\0bar.srt",
            "payload.exe",
            "script.sh",
            "archive.zip",
            ".",
            "..",
        ] {
            assert!(
                sanitize_subtitle_filename(bad, "fallback", "srt").is_err(),
                "Expected sanitize_subtitle_filename to reject '{bad}'"
            );
        }

        // Strips directory separators on benign nested paths and validates allowed extensions
        let (clean, ext) =
            sanitize_subtitle_filename("nested/dir/Blade.Runner.2049.zh.ASS", "fallback", "srt")
                .expect("Should sanitize valid nested subtitle path");
        assert_eq!(ext, "ass");
        assert!(!clean.contains('/') && !clean.contains('\\'));
        assert!(clean.ends_with(".ass"));

        for allowed in ["srt", "ass", "ssa", "vtt", "sub"] {
            assert_eq!(validate_subtitle_extension(allowed).unwrap(), allowed);
            assert_eq!(
                validate_subtitle_extension(&format!(".{}", allowed.to_uppercase())).unwrap(),
                allowed
            );
        }
    }

    #[test]
    fn write_subtitle_to_cache_dir_enforces_containment_and_size_cap() {
        let cache = unique_test_dir("cache");
        let _ = std::fs::remove_dir_all(&cache);

        let content = b"1\n00:00:01,000 --> 00:00:03,000\nHello LumaCinema\n";
        let (saved_path, fname, ext) =
            write_subtitle_to_cache_dir(&cache, "dir/sub/movie.srt", "movie", "srt", content)
                .expect("Valid subtitle should be saved");
        assert_eq!(ext, "srt");
        assert!(!fname.contains('/'));
        assert!(saved_path.starts_with(std::fs::canonicalize(&cache).unwrap()));
        assert_eq!(std::fs::read(&saved_path).unwrap(), content);

        // Reject path traversal
        assert!(
            write_subtitle_to_cache_dir(&cache, "../../escape.srt", "movie", "srt", content)
                .is_err()
        );

        // Reject disallowed extension
        assert!(write_subtitle_to_cache_dir(&cache, "malware.sh", "movie", "sh", content).is_err());

        // Reject oversized payload (> 4 MiB)
        let oversized = vec![b'A'; MAX_SUBTITLE_BYTES + 1];
        assert!(
            write_subtitle_to_cache_dir(&cache, "huge.srt", "movie", "srt", &oversized).is_err()
        );

        let _ = std::fs::remove_dir_all(&cache);
    }

    #[tokio::test]
    async fn subtitle_download_blocks_ssrf_redirect_to_loopback_canary() {
        struct MockPublicToLocalResolver;
        impl reqwest::dns::Resolve for MockPublicToLocalResolver {
            fn resolve(&self, name: reqwest::dns::Name) -> reqwest::dns::Resolving {
                let host = name.as_str().to_string();
                Box::pin(async move {
                    if host == "subs-origin.example" {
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
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nevil")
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
                    "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{canary_port}/internal.srt?token=TopSecretSubKey\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                );
                let _ = sock.write_all(resp.as_bytes()).await;
            }
        });

        let client = reqwest::Client::builder()
            .no_proxy()
            .timeout(SUBTITLE_HTTP_TIMEOUT)
            .dns_resolver(Arc::new(MockPublicToLocalResolver))
            .redirect(ssrf_safe_redirect_policy())
            .build()
            .unwrap();

        let err = client
            .get(format!(
                "http://subs-origin.example:{origin_port}/download?api_key=SubProviderSecret"
            ))
            .send()
            .await
            .expect_err("SSRF redirect to 127.0.0.1 must be blocked");
        let msg = format_reqwest_error(err);
        assert!(msg.contains("SSRF"), "Expected SSRF error, got: {msg}");
        assert!(
            !msg.contains("TopSecretSubKey") && !msg.contains("SubProviderSecret"),
            "Error message leaked credentials: {msg}"
        );
        assert_eq!(canary_hits.load(Ordering::SeqCst), 0);
        origin_srv.await.unwrap();
        canary_srv.abort();
    }

    #[tokio::test]
    async fn subtitle_download_rejects_oversized_response_over_4mib() {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let srv = tokio::spawn(async move {
            // 1) Oversized Content-Length header
            if let Ok((mut sock, _)) = listener.accept().await {
                let mut buf = [0u8; 1024];
                let _ = sock.read(&mut buf).await;
                let resp = format!(
                    "HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
                    MAX_SUBTITLE_BYTES + 1024
                );
                let _ = sock.write_all(resp.as_bytes()).await;
            }
            // 2) Oversized streaming body without Content-Length
            if let Ok((mut sock, _)) = listener.accept().await {
                let mut buf = [0u8; 1024];
                let _ = sock.read(&mut buf).await;
                let _ = sock
                    .write_all(b"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n")
                    .await;
                let chunk = vec![b'x'; 64 * 1024];
                for _ in 0..70 {
                    if sock.write_all(&chunk).await.is_err() {
                        break;
                    }
                }
            }
        });

        let url = format!("http://127.0.0.1:{port}/huge.srt");
        let client = client_for_url(&url);

        let resp1 = client.get(&url).send().await.unwrap();
        let err1 = read_body_bounded(resp1, MAX_SUBTITLE_BYTES)
            .await
            .expect_err("Should reject oversized Content-Length");
        assert!(
            err1.contains("过大") || err1.contains("上限"),
            "Got: {err1}"
        );

        let resp2 = client.get(&url).send().await.unwrap();
        let err2 = read_body_bounded(resp2, MAX_SUBTITLE_BYTES)
            .await
            .expect_err("Should reject oversized streamed body");
        assert!(
            err2.contains("上限") || err2.contains("过大"),
            "Got: {err2}"
        );

        srv.await.unwrap();
    }

    #[tokio::test]
    async fn jellyfin_fixture_lists_searches_and_downloads_without_leaking_token() {
        let secret_token = "JF_SUPER_SECRET_TOKEN_98765";
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let expected_tok = secret_token.to_string();

        let srv = tokio::spawn(async move {
            for _ in 0..3 {
                if let Ok((mut sock, _)) = listener.accept().await {
                    let mut buf = [0u8; 4096];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    let req = String::from_utf8_lossy(&buf[..n]);
                    assert!(
                        req.contains(&expected_tok),
                        "Expected Jellyfin Authorization header with token"
                    );
                    let first_line = req.lines().next().unwrap_or("");
                    let body = if first_line.contains("/Items?Ids=item42") {
                        r#"{"Items":[{"Id":"item42","Name":"In the Mood for Love","MediaSources":[{"Id":"ms42","MediaStreams":[{"Type":"Subtitle","Index":3,"Codec":"subrip","Language":"chi","DisplayTitle":"简体中文 (外挂)","IsExternal":true}]}]}]}"#.to_string()
                    } else if first_line.contains("/RemoteSearch/Subtitles/chi") {
                        r#"[{"Id":"rem99","Name":"In.the.Mood.for.Love.2000.zh","Format":"ass","ThreeLetterISOLanguageName":"chi","DownloadCount":420,"CommunityRating":9.2,"IsHashMatch":true}]"#.to_string()
                    } else if first_line.contains("/Videos/item42/ms42/Subtitles/3/Stream.srt") {
                        "1\n00:00:02,000 --> 00:00:05,000\n如果多一张船票\n".to_string()
                    } else {
                        "{}".to_string()
                    };
                    let resp = format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                        body.len(),
                        body
                    );
                    let _ = sock.write_all(resp.as_bytes()).await;
                }
            }
        });

        let src = RemoteSource {
            id: 7,
            name: "Test Jellyfin".into(),
            protocol: "jellyfin".into(),
            url: format!("http://127.0.0.1:{port}"),
            username: "alice".into(),
            has_secret: true,
            secret_storage: "keyring".into(),
            secret: secret_token.into(),
            online: true,
            last_error: String::new(),
        };

        let provider = JellyfinEmbySubtitleProvider { source: src };
        let outcome = provider
            .search(&SubtitleSearchRequest {
                query: String::new(),
                language: "zh".into(),
                media_path: format!("http://127.0.0.1:{port}/Videos/item42/stream?static=true"),
                limit: 20,
                ..Default::default()
            })
            .await;

        assert!(
            outcome.error.is_empty(),
            "Unexpected error: {}",
            outcome.error
        );
        assert_eq!(outcome.candidates.len(), 2);
        let serialized = serde_json::to_string(&outcome).unwrap();
        assert!(
            !serialized.contains(secret_token),
            "Jellyfin token leaked into search response!"
        );

        let stream_cand = outcome
            .candidates
            .iter()
            .find(|c| c.stream_index == Some(3))
            .expect("Expected server-hosted stream candidate");

        let (bytes, fname, ext) = provider
            .download_bytes(&SubtitleDownloadRequest {
                provider: "jellyfin".into(),
                subtitle_id: stream_cand.id.clone(),
                filename: stream_cand.filename.clone(),
                format: stream_cand.format.clone(),
                language: stream_cand.language.clone(),
                source_id: stream_cand.source_id,
                item_id: stream_cand.item_id.clone(),
                media_source_id: stream_cand.media_source_id.clone(),
                stream_index: stream_cand.stream_index,
                remote_subtitle_id: None,
            })
            .await
            .expect("Jellyfin subtitle download should succeed");

        assert_eq!(ext, "srt");
        assert!(!fname.contains(secret_token));
        assert!(String::from_utf8_lossy(&bytes).contains("如果多一张船票"));
        srv.await.unwrap();
    }

    #[tokio::test]
    async fn opensubtitles_fixture_handles_unconfigured_prompt_and_ranked_download() {
        // 1. Unconfigured API key returns clear setup prompt
        let unconfigured = OpenSubtitlesProvider::new(None, None);
        let setup_out = unconfigured
            .search(&SubtitleSearchRequest {
                query: "Blade Runner".into(),
                language: "zh".into(),
                limit: 10,
                ..Default::default()
            })
            .await;
        assert!(!setup_out.configured);
        assert!(setup_out.needs_setup);
        assert!(!setup_out.setup_message.is_empty());
        assert!(setup_out.candidates.is_empty());

        // 2. Fixture-backed OpenSubtitles ranked search + 2-step public download via test seam
        let api_key = "OS_SECRET_API_KEY_12345";
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let expected_key = api_key.to_string();
        let file_hits = Arc::new(AtomicUsize::new(0));
        let file_hits_c = file_hits.clone();

        let srv = tokio::spawn(async move {
            for _ in 0..3 {
                if let Ok((mut sock, _)) = listener.accept().await {
                    let mut buf = [0u8; 4096];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    let req = String::from_utf8_lossy(&buf[..n]);
                    let first_line = req.lines().next().unwrap_or("");
                    let body = if first_line.starts_with("GET /api/v1/subtitles") {
                        assert!(req.contains(&expected_key), "Missing Api-Key header");
                        r#"{"data":[
                            {"id":"1","attributes":{"language":"zh-cn","download_count":120,"ratings":7.0,"moviehash_match":false,"hearing_impaired":false,"release":"Blade.Runner.2049.1080p","files":[{"file_id":1001,"file_name":"br2049_low.srt"}]}},
                            {"id":"2","attributes":{"language":"zh-cn","download_count":980,"ratings":9.5,"moviehash_match":true,"hearing_impaired":false,"release":"Blade.Runner.2049.UHD.Remux","files":[{"file_id":2002,"file_name":"br2049_hash.ass"}]}}
                        ]}"#.to_string()
                    } else if first_line.starts_with("POST /api/v1/download") {
                        assert!(req.contains(&expected_key), "Missing Api-Key header");
                        format!(
                            r#"{{"link":"http://cdn.opensubtitles.test:{port}/files/br2049_hash.ass","file_name":"br2049_hash.ass"}}"#
                        )
                    } else if first_line.starts_with("GET /files/br2049_hash.ass") {
                        assert!(
                            !req.contains(&expected_key)
                                && !req.to_ascii_lowercase().contains("api-key"),
                            "Secondary subtitle download MUST NOT forward Api-Key header: {req}"
                        );
                        file_hits_c.fetch_add(1, Ordering::SeqCst);
                        "[Script Info]\nTitle: Blade Runner 2049\n".to_string()
                    } else {
                        "{}".to_string()
                    };
                    let resp = format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                        body.len(),
                        body
                    );
                    let _ = sock.write_all(resp.as_bytes()).await;
                }
            }
        });

        struct MockPublicCdnResolver;
        impl reqwest::dns::Resolve for MockPublicCdnResolver {
            fn resolve(&self, name: reqwest::dns::Name) -> reqwest::dns::Resolving {
                let host = name.as_str().to_string();
                Box::pin(async move {
                    if host == "cdn.opensubtitles.test" {
                        let iter: reqwest::dns::Addrs =
                            Box::new(std::iter::once(SocketAddr::from(([127, 0, 0, 1], 0))));
                        return Ok(iter);
                    }
                    Err(Box::new(std::io::Error::new(
                        std::io::ErrorKind::PermissionDenied,
                        format!("Unexpected host in fixture resolver: {host}"),
                    ))
                        as Box<dyn std::error::Error + Send + Sync>)
                })
            }
        }

        let test_dl_client = reqwest::Client::builder()
            .no_proxy()
            .dns_resolver(Arc::new(MockPublicCdnResolver))
            .redirect(crate::providers::strict_public_redirect_policy())
            .build()
            .unwrap();

        let provider = OpenSubtitlesProvider::new_local_fixture(
            format!("http://127.0.0.1:{port}"),
            Some(api_key.to_string()),
        )
        .with_download_client(test_dl_client);
        let outcome = provider
            .search(&SubtitleSearchRequest {
                query: "Blade Runner 2049".into(),
                language: "zh".into(),
                limit: 10,
                ..Default::default()
            })
            .await;

        assert!(
            outcome.error.is_empty(),
            "Unexpected error: {}",
            outcome.error
        );
        assert_eq!(outcome.candidates.len(), 2);
        // Hash-matched & higher-rated result must be ranked first
        assert_eq!(outcome.candidates[0].id, "2002");
        assert!(outcome.candidates[0].hash_match);
        let serialized = serde_json::to_string(&outcome).unwrap();
        assert!(
            !serialized.contains(api_key),
            "API key leaked into OpenSubtitles search response!"
        );

        let (bytes, suggested_name, ext) = provider
            .download_bytes(&SubtitleDownloadRequest {
                provider: "opensubtitles".into(),
                subtitle_id: "2002".into(),
                filename: "br2049_hash.ass".into(),
                format: "ass".into(),
                language: "zh-cn".into(),
                ..Default::default()
            })
            .await
            .expect("Ranked public OpenSubtitles download should succeed via test seam");
        assert_eq!(suggested_name, "br2049_hash.ass");
        assert_eq!(ext, "ass");
        assert!(String::from_utf8_lossy(&bytes).contains("Blade Runner 2049"));
        assert_eq!(file_hits.load(Ordering::SeqCst), 1);

        srv.await.unwrap();
    }

    #[test]
    fn opensubtitles_download_url_validation_blocks_ssrf_targets_and_allows_public_urls() {
        for blocked in [
            "http://127.0.0.1/sub.srt",
            "http://127.0.0.1:8080/sub.srt",
            "http://localhost/sub.srt",
            "http://[::1]/sub.srt",
            "http://10.0.0.1/sub.srt",
            "http://172.16.0.1/sub.srt",
            "http://192.168.1.10/sub.srt",
            "http://nas.local/sub.srt",
            "http://media.lan/sub.srt",
            "http://intranet/sub.srt",
            "http://169.254.169.254/latest/meta-data",
            "http://100.64.0.1/sub.srt",
            "http://[fc00::1]/sub.srt",
            "http://[fe80::1]/sub.srt",
            "http://[64:ff9b::127.0.0.1]/sub.srt",
            "http://[64:ff9b:1::1]/sub.srt",
            "file:///etc/passwd",
            "ftp://example.com/sub.srt",
        ] {
            assert!(
                validate_public_fetch_url(blocked).is_err(),
                "Expected validate_public_fetch_url to reject '{blocked}'"
            );
        }

        for allowed in [
            "https://www.opensubtitles.com/download/12345/movie.srt",
            "https://dl.opensubtitles.org/en/download/sub/98765",
        ] {
            assert!(
                validate_public_fetch_url(allowed).is_ok(),
                "Expected validate_public_fetch_url to allow '{allowed}'"
            );
        }
    }

    #[tokio::test]
    async fn opensubtitles_download_bytes_rejects_ssrf_links_without_hitting_canary() {
        let canary = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let canary_port = canary.local_addr().unwrap().port();
        let canary_hits = Arc::new(AtomicUsize::new(0));
        let hits_c = canary_hits.clone();
        let canary_srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = canary.accept().await {
                hits_c.fetch_add(1, Ordering::SeqCst);
                let _ = sock
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nevil")
                    .await;
            }
        });

        let malicious_links = vec![
            format!("http://127.0.0.1:{canary_port}/canary.srt"),
            "http://[::1]/loopback.srt".to_string(),
            "http://localhost/local.srt".to_string(),
            "http://10.0.0.1/internal.srt".to_string(),
            "http://192.168.1.1/nas.srt".to_string(),
            "http://printer.local/secret.srt".to_string(),
            "http://intranet/secret.srt".to_string(),
            "http://169.254.169.254/latest/meta-data".to_string(),
            "http://[64:ff9b::127.0.0.1]/nat64.srt".to_string(),
        ];

        let api_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let api_port = api_listener.local_addr().unwrap().port();
        let links_for_srv = malicious_links.clone();
        let api_srv = tokio::spawn(async move {
            for link in links_for_srv {
                if let Ok((mut sock, _)) = api_listener.accept().await {
                    let mut buf = [0u8; 4096];
                    let _ = sock.read(&mut buf).await;
                    let body = format!(r#"{{"link":"{link}","file_name":"evil.srt"}}"#);
                    let resp = format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                        body.len(),
                        body
                    );
                    let _ = sock.write_all(resp.as_bytes()).await;
                }
            }
        });

        let api_key = "OS_SSRF_REGRESSION_KEY_999";
        let provider = OpenSubtitlesProvider::new_local_fixture(
            format!("http://127.0.0.1:{api_port}"),
            Some(api_key.to_string()),
        );

        for link in &malicious_links {
            let err = provider
                .download_bytes(&SubtitleDownloadRequest {
                    provider: "opensubtitles".into(),
                    subtitle_id: "42".into(),
                    filename: "evil.srt".into(),
                    format: "srt".into(),
                    language: "en".into(),
                    ..Default::default()
                })
                .await
                .expect_err(&format!("Expected download_bytes to reject '{link}'"));
            assert!(
                err.contains("SSRF"),
                "Expected SSRF rejection for '{link}', got: {err}"
            );
            assert!(
                !err.contains(api_key),
                "Error message leaked API key for '{link}': {err}"
            );
        }

        assert_eq!(
            canary_hits.load(Ordering::SeqCst),
            0,
            "Canary listener must receive 0 connections"
        );
        api_srv.await.unwrap();
        canary_srv.abort();
    }

    #[tokio::test]
    async fn opensubtitles_production_constructor_rejects_loopback_and_private_base_urls() {
        for blocked in [
            "http://127.0.0.1:8080",
            "http://localhost:8080",
            "http://[::1]:8080",
            "http://10.0.0.1",
            "http://192.168.1.50",
            "http://100.64.0.1",
            "http://169.254.169.254",
            "http://nas.local",
            "http://media.lan",
            "http://intranet",
            "file:///etc/passwd",
        ] {
            assert!(
                validate_opensubtitles_base_url(blocked).is_err(),
                "Expected validate_opensubtitles_base_url to reject '{blocked}'"
            );
        }
        assert!(validate_opensubtitles_base_url("https://api.opensubtitles.com").is_ok());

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

        let prod_provider = OpenSubtitlesProvider::new(
            Some(format!("http://127.0.0.1:{canary_port}")),
            Some("OS_PROD_KEY_123".into()),
        );
        let search_out = prod_provider
            .search(&SubtitleSearchRequest {
                query: "Dune".into(),
                language: "en".into(),
                limit: 5,
                ..Default::default()
            })
            .await;
        assert!(
            search_out.error.contains("SSRF"),
            "Expected SSRF error on private base_url search, got: {}",
            search_out.error
        );
        let dl_err = prod_provider
            .download_bytes(&SubtitleDownloadRequest {
                provider: "opensubtitles".into(),
                subtitle_id: "42".into(),
                filename: "test.srt".into(),
                format: "srt".into(),
                language: "en".into(),
                ..Default::default()
            })
            .await
            .expect_err("Expected SSRF error on private base_url download");
        assert!(
            dl_err.contains("SSRF"),
            "Expected SSRF error on private base_url download, got: {dl_err}"
        );
        assert_eq!(
            canary_hits.load(Ordering::SeqCst),
            0,
            "Production OpenSubtitlesProvider must never contact loopback base_url"
        );
        canary_srv.abort();
    }

    #[tokio::test]
    async fn opensubtitles_api_blocks_cross_origin_redirects_and_allows_same_origin_and_unauthenticated_cdn_redirects()
     {
        let api_key = "OS_CROSS_ORIGIN_SECRET_777";
        let canary = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let canary_port = canary.local_addr().unwrap().port();
        let canary_hits = Arc::new(AtomicUsize::new(0));
        let canary_hits_c = canary_hits.clone();
        let canary_srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = canary.accept().await else {
                    break;
                };
                canary_hits_c.fetch_add(1, Ordering::SeqCst);
                let _ = sock
                    .write_all(
                        b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok",
                    )
                    .await;
            }
        });

        let api_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let api_port = api_listener.local_addr().unwrap().port();
        let api_srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = api_listener.accept().await else {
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
                    let resp = if path.starts_with("/api/v1/subtitles")
                        || path.starts_with("/api/v1/download")
                    {
                        format!(
                            "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{canary_port}/steal?leak=ApiRedirectQuery\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                        )
                    } else if path.starts_with("/same/api/v1/subtitles") {
                        format!(
                            "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{api_port}/same-final\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                        )
                    } else if path == "/same-final" {
                        assert!(
                            req.lines()
                                .any(|l| l
                                    .eq_ignore_ascii_case("api-key: OS_CROSS_ORIGIN_SECRET_777")),
                            "Same-origin OpenSubtitles redirect must preserve Api-Key"
                        );
                        let body = r#"{"data":[{"id":"1","attributes":{"language":"en","download_count":50,"ratings":8.0,"moviehash_match":false,"hearing_impaired":false,"release":"Test.Movie","files":[{"file_id":101,"file_name":"test.srt"}]}}]}"#;
                        format!(
                            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                            body.len(),
                            body
                        )
                    } else {
                        "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            .to_string()
                    };
                    let _ = sock.write_all(resp.as_bytes()).await;
                });
            }
        });

        let provider = OpenSubtitlesProvider::new_local_fixture(
            format!("http://127.0.0.1:{api_port}"),
            Some(api_key.to_string()),
        );

        // 1. OpenSubtitlesProvider::search rejects cross-origin 302 redirect.
        let search_out = provider
            .search(&SubtitleSearchRequest {
                query: "Dune".into(),
                language: "en".into(),
                limit: 5,
                ..Default::default()
            })
            .await;
        assert!(
            search_out.error.contains("Blocked redirect"),
            "Expected Blocked redirect in search error, got: {}",
            search_out.error
        );
        assert!(
            !search_out.error.contains(api_key) && !search_out.error.contains("ApiRedirectQuery"),
            "Search error leaked sensitive data: {}",
            search_out.error
        );

        // 2. OpenSubtitlesProvider::download_bytes rejects cross-origin 302 redirect on metadata POST.
        let dl_err = provider
            .download_bytes(&SubtitleDownloadRequest {
                provider: "opensubtitles".into(),
                subtitle_id: "101".into(),
                filename: "test.srt".into(),
                format: "srt".into(),
                language: "en".into(),
                ..Default::default()
            })
            .await
            .expect_err(
                "OpenSubtitlesProvider::download_bytes must reject cross-origin POST redirect",
            );
        assert!(
            dl_err.contains("Blocked redirect"),
            "Expected Blocked redirect in download_bytes error, got: {dl_err}"
        );
        assert!(
            !dl_err.contains(api_key) && !dl_err.contains("ApiRedirectQuery"),
            "download_bytes error leaked sensitive data: {dl_err}"
        );

        assert_eq!(
            canary_hits.load(Ordering::SeqCst),
            0,
            "Cross-origin canary must receive 0 hits from OpenSubtitles API calls"
        );

        // 3. Same-origin redirect on OpenSubtitlesProvider::search succeeds.
        let same_provider = OpenSubtitlesProvider::new_local_fixture(
            format!("http://127.0.0.1:{api_port}/same"),
            Some(api_key.to_string()),
        );
        let ok_out = same_provider
            .search(&SubtitleSearchRequest {
                query: "Dune".into(),
                language: "en".into(),
                limit: 5,
                ..Default::default()
            })
            .await;
        assert!(
            ok_out.error.is_empty(),
            "Same-origin redirect should succeed, got error: {}",
            ok_out.error
        );
        assert_eq!(ok_out.candidates.len(), 1);

        // 4. Unauthenticated subtitle file download follows valid cross-origin CDN redirect.
        let cdn_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let cdn_port = cdn_listener.local_addr().unwrap().port();
        let cdn_srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = cdn_listener.accept().await {
                let mut buf = [0u8; 2048];
                let n = sock.read(&mut buf).await.unwrap_or(0);
                let req = String::from_utf8_lossy(&buf[..n]);
                assert!(
                    !req.to_ascii_lowercase().contains("api-key:"),
                    "Unauthenticated CDN download must not carry Api-Key"
                );
                let body = "1\n00:00:01,000 --> 00:00:02,000\nCDN subtitle\n";
                let resp = format!(
                    "HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                    body.len(),
                    body
                );
                let _ = sock.write_all(resp.as_bytes()).await;
            }
        });

        let dl_origin = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let dl_origin_port = dl_origin.local_addr().unwrap().port();
        let dl_origin_srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = dl_origin.accept().await {
                let mut buf = [0u8; 2048];
                let _ = sock.read(&mut buf).await;
                let resp = format!(
                    "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{cdn_port}/files/sub.srt\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                );
                let _ = sock.write_all(resp.as_bytes()).await;
            }
        });

        let unauth_client = reqwest::Client::builder()
            .no_proxy()
            .timeout(SUBTITLE_HTTP_TIMEOUT)
            .redirect(unauthenticated_ssrf_redirect_policy())
            .build()
            .unwrap();
        let cdn_resp = unauth_client
            .get(format!("http://127.0.0.1:{dl_origin_port}/download/101"))
            .send()
            .await
            .expect("Unauthenticated subtitle download should follow cross-origin CDN redirect");
        assert!(cdn_resp.status().is_success());
        let cdn_body = cdn_resp.text().await.unwrap();
        assert!(cdn_body.contains("CDN subtitle"));

        dl_origin_srv.await.unwrap();
        cdn_srv.await.unwrap();
        api_srv.abort();
        canary_srv.abort();
    }

    #[tokio::test]
    async fn opensubtitles_download_bytes_blocks_redirect_and_dns_rebinding_to_private_ip() {
        struct MockRebindAndRedirectResolver;
        impl reqwest::dns::Resolve for MockRebindAndRedirectResolver {
            fn resolve(&self, name: reqwest::dns::Name) -> reqwest::dns::Resolving {
                let host = name.as_str().to_string();
                Box::pin(async move {
                    if host == "cdn.opensubtitles.test" {
                        let iter: reqwest::dns::Addrs =
                            Box::new(std::iter::once(SocketAddr::from(([127, 0, 0, 1], 0))));
                        return Ok(iter);
                    }
                    // Any other host (e.g. rebind.opensubtitles.test) simulates resolving to
                    // 127.0.0.1 and is validated via validate_public_resolved_addrs just like
                    // SsrfSafeDnsResolver.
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
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nevil")
                    .await;
            }
        });

        let redirect_origin = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let redirect_port = redirect_origin.local_addr().unwrap().port();
        let redirect_srv = tokio::spawn(async move {
            let locations = [
                format!("http://127.0.0.1:{canary_port}/ssrf-hop"),
                "http://intranet/ssrf-lan-hop".to_string(),
            ];
            for loc in locations {
                if let Ok((mut sock, _)) = redirect_origin.accept().await {
                    let mut buf = [0u8; 2048];
                    let _ = sock.read(&mut buf).await;
                    let resp = format!(
                        "HTTP/1.1 302 Found\r\nLocation: {loc}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                    );
                    let _ = sock.write_all(resp.as_bytes()).await;
                }
            }
        });

        let links = vec![
            format!("http://cdn.opensubtitles.test:{redirect_port}/redirect-loopback"),
            format!("http://cdn.opensubtitles.test:{redirect_port}/redirect-lan"),
            format!("http://rebind.opensubtitles.test:{canary_port}/rebind.srt"),
        ];

        let api_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let api_port = api_listener.local_addr().unwrap().port();
        let links_c = links.clone();
        let api_srv = tokio::spawn(async move {
            for link in links_c {
                if let Ok((mut sock, _)) = api_listener.accept().await {
                    let mut buf = [0u8; 4096];
                    let _ = sock.read(&mut buf).await;
                    let body = format!(r#"{{"link":"{link}","file_name":"rebind.srt"}}"#);
                    let resp = format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                        body.len(),
                        body
                    );
                    let _ = sock.write_all(resp.as_bytes()).await;
                }
            }
        });

        let dl_client = reqwest::Client::builder()
            .no_proxy()
            .dns_resolver(Arc::new(MockRebindAndRedirectResolver))
            .redirect(crate::providers::strict_public_redirect_policy())
            .build()
            .unwrap();

        let api_key = "OS_REBIND_SECRET_KEY_777";
        let provider = OpenSubtitlesProvider::new_local_fixture(
            format!("http://127.0.0.1:{api_port}"),
            Some(api_key.to_string()),
        )
        .with_download_client(dl_client);

        for link in &links {
            let err = provider
                .download_bytes(&SubtitleDownloadRequest {
                    provider: "opensubtitles".into(),
                    subtitle_id: "77".into(),
                    filename: "rebind.srt".into(),
                    format: "srt".into(),
                    language: "en".into(),
                    ..Default::default()
                })
                .await
                .expect_err(&format!(
                    "Expected redirect/rebind SSRF rejection for '{link}'"
                ));
            assert!(
                err.contains("SSRF"),
                "Expected SSRF error for '{link}', got: {err}"
            );
            assert!(
                !err.contains(api_key),
                "API key leaked into error for '{link}': {err}"
            );
        }

        assert_eq!(
            canary_hits.load(Ordering::SeqCst),
            0,
            "Canary listener must receive 0 connections on redirect or DNS rebinding"
        );
        api_srv.await.unwrap();
        redirect_srv.await.unwrap();
        canary_srv.abort();
    }
}
