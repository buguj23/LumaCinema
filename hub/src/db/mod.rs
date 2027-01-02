use crate::keyring::{
    KEYRING_SENTINEL_PREFIX, MEMORY_SECRET_SENTINEL_PREFIX, SecretStore, default_store,
    make_source_key,
};
use crate::providers::iptv::EpgProgram;
use chrono::{DateTime, SecondsFormat, Utc};
mod cursor;
use cursor::MEDIA_SELECT_COLUMNS;
pub use cursor::{HistoryCursor, HistoryPageRequest, MediaCursor, MediaPageRequest, MediaSort};
use rusqlite::{Connection, ErrorCode, OpenFlags, params};
use serde::{Deserialize, Serialize};
use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicI64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, MutexGuard, OnceLock};
use std::time::{Duration, Instant, SystemTime};

mod collections;
mod fts;
mod iptv;
mod media;
mod schema;
mod settings;
#[cfg(test)]
mod tests;

pub const MAX_LIBRARY_PAGE_LIMIT: usize = 2000;

#[derive(Debug, Default, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct MediaItem {
    pub id: i64,
    pub path: String,
    pub title: String,
    pub year: Option<i32>,
    pub season_episode: Option<String>,
    pub container: String,
    pub badges: Vec<String>,
    pub size_bytes: i64,
    pub resume_sec: f64,
    pub duration_sec: f64,
    pub progress: f64,
    pub is_favorite: bool,
    pub is_watched: bool,
    pub last_played_at: Option<String>,
    pub folder_root: String,
    pub poster_path: String,
    pub backdrop_path: String,
    pub source_id: i64,
    #[serde(default)]
    pub is_extra: bool,
    #[serde(default)]
    pub overview: String,
    #[serde(default)]
    pub rating: f64,
    #[serde(default)]
    pub clearlogo_path: String,
    #[serde(default)]
    pub accent_color: String,
    #[serde(default)]
    pub genres: Vec<String>,
    #[serde(default)]
    pub director: String,
    #[serde(default)]
    pub studio: String,
    #[serde(default)]
    pub actors: Vec<String>,
    #[serde(default)]
    pub tmdb_id: String,
    #[serde(default)]
    pub imdb_id: String,
    #[serde(default)]
    pub clip_start_sec: f64,
    #[serde(default)]
    pub clip_end_sec: f64,
    #[serde(default)]
    pub backing_path: String,
    #[serde(skip)]
    pub mtime_sec: i64,
}

#[allow(dead_code)]
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AccentCandidate {
    pub id: i64,
    pub path: String,
    pub accent_color: String,
}

#[cfg(test)]
thread_local! {
    static MAP_MEDIA_ROW_CALLS: std::cell::Cell<usize> = const { std::cell::Cell::new(0) };
}

#[cfg(test)]
pub(crate) fn reset_map_media_row_calls() {
    MAP_MEDIA_ROW_CALLS.with(|c| c.set(0));
}

#[cfg(test)]
pub(crate) fn map_media_row_calls() -> usize {
    MAP_MEDIA_ROW_CALLS.with(std::cell::Cell::get)
}

#[derive(Debug, Default, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct MediaSummary {
    pub id: i64,
    pub path: String,
    pub title: String,
    pub year: Option<i32>,
    pub season_episode: Option<String>,
    pub container: String,
    pub badges: Vec<String>,
    pub size_bytes: i64,
    pub resume_sec: f64,
    pub duration_sec: f64,
    pub progress: f64,
    pub is_favorite: bool,
    pub is_watched: bool,
    pub last_played_at: Option<String>,
    pub folder_root: String,
    pub poster_path: String,
    pub backdrop_path: String,
    pub source_id: i64,
    #[serde(default)]
    pub is_extra: bool,
    #[serde(default)]
    pub rating: f64,
    #[serde(default)]
    pub clearlogo_path: String,
    #[serde(default)]
    pub accent_color: String,
    #[serde(default)]
    pub clip_start_sec: f64,
    #[serde(default)]
    pub clip_end_sec: f64,
    #[serde(default)]
    pub backing_path: String,
    #[serde(default)]
    pub details_loaded: bool,
}

impl From<&MediaItem> for MediaSummary {
    fn from(item: &MediaItem) -> Self {
        Self {
            id: item.id,
            path: item.path.clone(),
            title: item.title.clone(),
            year: item.year,
            season_episode: item.season_episode.clone(),
            container: item.container.clone(),
            badges: item.badges.clone(),
            size_bytes: item.size_bytes,
            resume_sec: item.resume_sec,
            duration_sec: item.duration_sec,
            progress: item.progress,
            is_favorite: item.is_favorite,
            is_watched: item.is_watched,
            last_played_at: item.last_played_at.clone(),
            folder_root: item.folder_root.clone(),
            poster_path: item.poster_path.clone(),
            backdrop_path: item.backdrop_path.clone(),
            source_id: item.source_id,
            is_extra: item.is_extra,
            rating: item.rating,
            clearlogo_path: item.clearlogo_path.clone(),
            accent_color: item.accent_color.clone(),
            clip_start_sec: item.clip_start_sec,
            clip_end_sec: item.clip_end_sec,
            backing_path: item.backing_path.clone(),
            details_loaded: false,
        }
    }
}

pub struct NewTicket<'a> {
    pub path: &'a str,
    pub title: &'a str,
    pub rating: i32,
    pub note: &'a str,
    pub specs: &'a str,
    pub barcode: Vec<String>,
    pub source_id: i64,
    pub still_path: &'a str,
    pub material_theme: &'a str,
    pub still_timestamp_sec: f64,
    pub accent_color: &'a str,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct TicketItem {
    pub id: i64,
    pub path: String,
    pub title: String,
    pub rating: i32,
    pub note: String,
    pub watched_at: String,
    pub specs: String,
    pub barcode: Vec<String>,
    pub source_id: i64,
    #[serde(default)]
    pub still_path: String,
    #[serde(default)]
    pub material_theme: String,
    #[serde(default)]
    pub still_timestamp_sec: f64,
    #[serde(default)]
    pub accent_color: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ArtworkPatch {
    pub path: String,
    pub poster_path: String,
    pub backdrop_path: String,
    pub clearlogo_path: String,
    pub accent_color: String,
    pub badges: Vec<String>,
    pub duration_sec: f64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct RemoteSource {
    pub id: i64,
    pub name: String,
    pub protocol: String,
    pub url: String,
    pub username: String,
    #[serde(skip_serializing)]
    pub secret: String,
    pub has_secret: bool,
    /// Where the secret is stored: `"none"`, `"keyring"`, `"memory"` (session-only RAM, never written to SQLite), or `"plaintext_fallback"`.
    pub secret_storage: String,
    pub online: bool,
    pub last_error: String,
}

#[derive(Debug, Clone)]
pub struct SourceAddOutcome {
    pub id: i64,
    pub secret_storage: String,
    pub keyring_warning: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct FolderBookmark {
    pub id: i64,
    pub name: String,
    pub path: String,
    pub item_count: i64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct IptvChannel {
    pub id: i64,
    pub name: String,
    pub group_name: String,
    pub url: String,
    pub is_favorite: bool,
    #[serde(default)]
    pub logo_url: String,
    #[serde(default)]
    pub user_agent: String,
    #[serde(default)]
    pub referrer: String,
    #[serde(default)]
    pub tvg_id: String,
    #[serde(default)]
    pub epg_url: String,
    #[serde(default)]
    pub catchup: String,
    #[serde(default)]
    pub now_title: String,
    #[serde(default)]
    pub now_start: String,
    #[serde(default)]
    pub now_end: String,
    #[serde(default)]
    pub next_title: String,
    #[serde(default)]
    pub next_start: String,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct IptvCursor {
    pub after_fav: bool,
    pub after_id: i64,
}

#[derive(Debug, Clone, Copy)]
pub struct IptvListRequest<'a> {
    pub group: Option<&'a str>,
    pub query: Option<&'a str>,
    pub limit: usize,
    pub offset: usize,
    pub cursor: Option<IptvCursor>,
    pub include_meta: bool,
}

#[derive(Debug, Clone)]
pub struct IptvListPage {
    pub channels: Vec<IptvChannel>,
    pub groups: Option<Vec<String>>,
    pub total: Option<i64>,
    pub has_more: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SubtitleCue {
    pub start_sec: f64,
    pub end_sec: f64,
    pub text: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct DialogueHit {
    pub media_path: String,
    pub title: String,
    pub start_sec: f64,
    pub end_sec: f64,
    pub text: String,
    pub poster_path: String,
    pub source_id: i64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ScrapbookFrame {
    pub id: i64,
    pub media_path: String,
    pub title: String,
    pub timestamp_sec: f64,
    pub subtitle_text: String,
    pub image_path: String,
    pub palette: Vec<String>,
    pub note: String,
    pub created_at: String,
}

pub struct NewScrapbookFrame<'a> {
    pub media_path: &'a str,
    pub title: &'a str,
    pub timestamp_sec: f64,
    pub subtitle_text: &'a str,
    pub image_path: &'a str,
    pub palette: Vec<String>,
    pub note: &'a str,
}

const SPEC_4K: i64 = 1 << 0;
const SPEC_HDR: i64 = 1 << 1;
const SPEC_DV: i64 = 1 << 2;
const SPEC_HIRES: i64 = 1 << 3;

fn compute_spec_flags(badges: &[String]) -> i64 {
    let mut flags = 0i64;
    for b in badges {
        let u = b.to_ascii_uppercase();
        if u == "4K" || u == "4K60" || u == "8K" || u == "2160P" || u == "2160P60" {
            flags |= SPEC_4K;
        }
        if u == "HDR" || u == "HDR10" || u == "HDR10+" || u == "HLG" {
            flags |= SPEC_HDR;
        }
        if u == "DV" || u.contains("DOLBY VISION") {
            flags |= SPEC_DV | SPEC_HDR;
        }
        if u == "HI-RES" || u == "ATMOS" || u == "TRUEHD" || u == "DTS-HD" {
            flags |= SPEC_HIRES;
        }
    }
    flags
}

fn is_res_badge(s: &str) -> bool {
    matches!(
        s.to_ascii_uppercase().as_str(),
        "8K" | "8K60"
            | "4K"
            | "4K60"
            | "2160P"
            | "2160P60"
            | "1080P"
            | "1080P60"
            | "720P"
            | "720P60"
    )
}

fn is_video_codec_badge(s: &str) -> bool {
    matches!(
        s.to_ascii_uppercase().as_str(),
        "HEVC" | "AVC" | "AV1" | "VP9" | "H.265" | "H.264" | "H265" | "H264"
    )
}

fn is_audio_codec_badge(s: &str) -> bool {
    matches!(
        s.to_ascii_uppercase().as_str(),
        "ATMOS"
            | "TRUEHD"
            | "FLAC"
            | "OPUS"
            | "DTS-HD"
            | "DTS"
            | "AAC"
            | "LOSSLESS"
            | "AC3"
            | "EAC3"
    )
}

fn is_bitdepth_badge(s: &str) -> bool {
    matches!(s.to_ascii_uppercase().as_str(), "10-BIT" | "12-BIT")
}

const READ_POOL_SIZE: usize = 2;
const WRITE_CACHE_SIZE_KIB: i64 = -8000; // 8 MiB private page cache for writer
const READ_CACHE_SIZE_KIB: i64 = -4000; // 4 MiB private page cache per reader/slow_reader
const MMAP_SIZE_BYTES: i64 = 33_554_432; // 32 MiB shared OS page cache mmap
const SCHEMA_VERSION: i64 = 13;
const UNINITIALIZED_ITEM_COUNT: i64 = -1;
pub const SUBTITLE_BATCH_TX_SIZE: usize = 50;
pub const IPTV_CHANNEL_BATCH_TX_SIZE: usize = 250;
pub const EPG_PROGRAM_BATCH_TX_SIZE: usize = 1000;

#[derive(Debug, Clone)]
pub struct SubtitleBatchUpdate {
    pub media_path: String,
    /// `Some(fp)` replaces cues and upserts `subtitle_index_state`;
    /// `None` deletes both `subtitle_cues` and `subtitle_index_state` rows.
    pub fingerprint: Option<String>,
    pub cues: Vec<SubtitleCue>,
}

/// Deterministic perceptual Oklab Hue sorting key matching `MediaLibraryModel::oklabSpectrumKey`:
/// - Valid chromatic `#RRGGBB`: hue in `[0.0, 360.0)` (red -> amber -> green -> cyan -> blue -> violet)
/// - Low-chroma / monochrome (`C < 0.028`): `400.0 + (1.0 - L) * 100.0`
/// - Missing / invalid color: `1000.0` (sorted gracefully at the tail)
pub fn oklab_spectrum_key(hex: &str) -> f64 {
    let h = hex.trim();
    if h.len() < 7 || !h.starts_with('#') {
        return 1000.0;
    }
    let Ok(r8) = u8::from_str_radix(&h[1..3], 16) else {
        return 1000.0;
    };
    let Ok(g8) = u8::from_str_radix(&h[3..5], 16) else {
        return 1000.0;
    };
    let Ok(b8) = u8::from_str_radix(&h[5..7], 16) else {
        return 1000.0;
    };
    let to_lin = |c: f64| -> f64 {
        if c <= 0.04045 {
            c / 12.92
        } else {
            ((c + 0.055) / 1.055).powf(2.4)
        }
    };
    let r = to_lin(f64::from(r8) / 255.0);
    let g = to_lin(f64::from(g8) / 255.0);
    let b = to_lin(f64::from(b8) / 255.0);
    let l = (0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b).cbrt();
    let m = (0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b).cbrt();
    let s = (0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b).cbrt();
    let l_ok = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s;
    let a_ok = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s;
    let b_ok = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s;
    let chroma = a_ok.hypot(b_ok);
    if chroma < 0.028 {
        return 400.0 + (1.0 - l_ok) * 100.0;
    }
    let mut hue_deg = b_ok.atan2(a_ok).to_degrees();
    if hue_deg < 0.0 {
        hue_deg += 360.0;
    }
    hue_deg
}

fn compute_is_uhd_hdr(spec_flags: i64) -> i64 {
    if (spec_flags & (SPEC_4K | SPEC_HDR | SPEC_DV)) != 0 {
        1
    } else {
        0
    }
}

fn path_prefix_range(norm_root: &str) -> (String, String) {
    // ASCII '/' is 0x2F and '0' is 0x30: `path >= "{norm}/" AND path < "{norm}0"`
    // matches every child path under `norm` using the exact case-sensitive B-Tree index on `path`!
    (format!("{norm_root}/"), format!("{norm_root}0"))
}

pub fn is_forbidden_scan_root(norm_root: &str) -> bool {
    norm_root.is_empty()
        || norm_root == "/"
        || matches!(
            norm_root,
            "/usr"
                | "/etc"
                | "/var"
                | "/proc"
                | "/sys"
                | "/dev"
                | "/boot"
                | "/lib"
                | "/lib64"
                | "/bin"
                | "/sbin"
                | "/root"
                | "/home"
                | "/tmp"
                | "/mnt"
                | "/media"
                | "/run"
        )
}

#[derive(Clone)]
pub struct LibraryDb {
    db_path: Arc<PathBuf>,
    conn: Arc<Mutex<Connection>>,
    read_pool: Arc<OnceLock<Vec<Mutex<Connection>>>>,
    slow_reader: Arc<OnceLock<Option<Mutex<Connection>>>>,
    read_rr: Arc<AtomicUsize>,
    cached_item_count: Arc<AtomicI64>,
    has_trigram_fts: bool,
    secret_store: Arc<dyn SecretStore>,
    /// Session-only RAM credentials used when Secret Service / `secret-tool` is unavailable (LNX-07).
    /// Prevents silently persisting plaintext passwords into SQLite!
    memory_secrets: Arc<Mutex<HashMap<String, String>>>,
    #[cfg(test)]
    subtitle_write_tx_count: Arc<AtomicUsize>,
    #[cfg(test)]
    iptv_channel_write_tx_count: Arc<AtomicUsize>,
    #[cfg(test)]
    iptv_epg_write_tx_count: Arc<AtomicUsize>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct HistorySnapshot {
    pub path: String,
    pub title: String,
    pub last_played_at: String,
    pub resume_sec: f64,
    pub duration_sec: f64,
    pub is_watched: bool,
    pub source_id: i64,
}

#[derive(Debug, Default)]
pub struct TicketUpdatePatch<'a> {
    pub title: Option<&'a str>,
    pub note: Option<&'a str>,
    pub rating: Option<i32>,
    pub material_theme: Option<&'a str>,
    pub still_path: Option<&'a str>,
    pub still_timestamp_sec: Option<f64>,
    pub accent_color: Option<&'a str>,
}

#[derive(Clone, Copy)]
struct MediaQueryOpts<'a> {
    query: Option<&'a str>,
    filter: Option<&'a str>,
    folder: Option<&'a str>,
    after_id: Option<i64>,
    force_like_fallback: bool,
}

fn recover_poisoned_conn<'a>(
    poisoned: std::sync::PoisonError<MutexGuard<'a, Connection>>,
    role: &str,
) -> MutexGuard<'a, Connection> {
    let guard = poisoned.into_inner();
    if !guard.is_autocommit() {
        eprintln!(
            "[luma-hub] Warning: recovering poisoned SQLite {role} mutex with active transaction; executing ROLLBACK"
        );
        if let Err(err) = guard.execute_batch("ROLLBACK;") {
            eprintln!("[luma-hub] Warning: SQLite {role} ROLLBACK after poison failed: {err}");
        }
    }
    guard
}

fn open_configured_reader(db_path: &Path) -> Option<Mutex<Connection>> {
    if db_path == Path::new(":memory:") {
        return None;
    }
    let ro_flags = OpenFlags::SQLITE_OPEN_READ_ONLY | OpenFlags::SQLITE_OPEN_NO_MUTEX;
    let rconn = Connection::open_with_flags(db_path, ro_flags).ok()?;
    let _ = rconn.pragma_update(None, "query_only", "ON");
    let _ = rconn.pragma_update(None, "busy_timeout", 5000);
    let _ = rconn.pragma_update(None, "temp_store", "MEMORY");
    let _ = rconn.pragma_update(None, "cache_size", READ_CACHE_SIZE_KIB);
    let _ = rconn.pragma_update(None, "mmap_size", MMAP_SIZE_BYTES);
    Some(Mutex::new(rconn))
}

impl LibraryDb {
    fn lock_conn(&self) -> MutexGuard<'_, Connection> {
        self.conn
            .lock()
            .unwrap_or_else(|e| recover_poisoned_conn(e, "writer"))
    }

    fn ensure_read_pool(&self) -> &[Mutex<Connection>] {
        self.read_pool
            .get_or_init(|| {
                let mut readers = Vec::with_capacity(READ_POOL_SIZE);
                if self.db_path.as_path() != Path::new(":memory:") {
                    for _ in 0..READ_POOL_SIZE {
                        if let Some(rconn) = open_configured_reader(&self.db_path) {
                            readers.push(rconn);
                        }
                    }
                }
                readers
            })
            .as_slice()
    }

    fn ensure_slow_reader(&self) -> Option<&Mutex<Connection>> {
        self.slow_reader
            .get_or_init(|| open_configured_reader(&self.db_path))
            .as_ref()
    }

    /// Eagerly initializes the WAL read-only connection pool and isolated slow reader.
    /// Intended for post-bind background warmup or tests that inspect all reader connections.
    pub fn warm_readers(&self) {
        let _ = self.ensure_read_pool();
        let _ = self.ensure_slow_reader();
    }

    fn lock_reader(&self) -> MutexGuard<'_, Connection> {
        let pool = self.ensure_read_pool();
        if pool.is_empty() {
            return self.lock_conn();
        }
        let n = pool.len();
        let start = self.read_rr.fetch_add(1, Ordering::Relaxed) % n;
        // Prefer an uncontended reader connection before blocking behind a slow query
        for step in 0..n {
            match pool[(start + step) % n].try_lock() {
                Ok(guard) => return guard,
                Err(std::sync::TryLockError::Poisoned(p)) => {
                    return recover_poisoned_conn(p, "reader");
                }
                Err(std::sync::TryLockError::WouldBlock) => {}
            }
        }
        pool[start]
            .lock()
            .unwrap_or_else(|e| recover_poisoned_conn(e, "reader"))
    }

    fn lock_slow_reader(&self) -> MutexGuard<'_, Connection> {
        if let Some(sr) = self.ensure_slow_reader() {
            return sr
                .lock()
                .unwrap_or_else(|e| recover_poisoned_conn(e, "slow_reader"));
        }
        self.lock_reader()
    }

    fn refresh_cached_item_count_with(&self, conn: &Connection) -> i64 {
        let count = conn
            .query_row(
                "SELECT COUNT(*) FROM media_items WHERE folder_root != '__remote__'",
                [],
                |r| r.get(0),
            )
            .unwrap_or(0);
        self.cached_item_count.store(count, Ordering::Relaxed);
        count
    }

    pub(super) fn should_fallback_to_like(&self, query: Option<&str>) -> bool {
        let Some(q) = query.map(str::trim).filter(|s| !s.is_empty()) else {
            return false;
        };
        if !self.has_trigram_fts {
            return true;
        }
        // With trigram FTS5, clean alphanumeric >=3 char queries already perform exact substring
        // matching; only fall back to LIKE if punctuation separators (e.g. '-', '.', '_') could
        // differ between the query and normalized title.
        q.chars()
            .any(|c| !c.is_alphanumeric() && !c.is_whitespace())
    }

    pub fn checkpoint_wal(&self) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute_batch("PRAGMA optimize; PRAGMA wal_checkpoint(TRUNCATE);")
    }

    /// Best-effort non-blocking SQLite memory shrink across the write connection, read pool,
    /// and isolated `slow_reader`. Active queries holding a mutex are skipped so foreground
    /// reads and background writes are never stalled.
    pub fn shrink_memory(&self) -> usize {
        let try_shrink = |mutex: &Mutex<Connection>, role: &str| -> bool {
            let guard = match mutex.try_lock() {
                Ok(g) => g,
                Err(std::sync::TryLockError::Poisoned(p)) => recover_poisoned_conn(p, role),
                Err(std::sync::TryLockError::WouldBlock) => return false,
            };
            guard.execute_batch("PRAGMA shrink_memory;").is_ok()
        };

        let mut shrunk = 0usize;
        if try_shrink(&self.conn, "writer") {
            shrunk += 1;
        }
        if let Some(pool) = self.read_pool.get() {
            for reader in pool.iter() {
                if try_shrink(reader, "reader") {
                    shrunk += 1;
                }
            }
        }
        if let Some(Some(sr)) = self.slow_reader.get()
            && try_shrink(sr, "slow_reader")
        {
            shrunk += 1;
        }
        shrunk
    }

    #[cfg(test)]
    pub fn with_secret_store(mut self, store: Arc<dyn SecretStore>) -> Self {
        self.secret_store = store;
        self
    }

    #[cfg(test)]
    pub(crate) fn subtitle_write_tx_count(&self) -> usize {
        self.subtitle_write_tx_count.load(Ordering::Relaxed)
    }

    #[cfg(test)]
    pub(crate) fn reset_subtitle_write_tx_count(&self) {
        self.subtitle_write_tx_count.store(0, Ordering::Relaxed);
    }

    #[cfg(test)]
    pub(crate) fn iptv_channel_write_tx_count(&self) -> usize {
        self.iptv_channel_write_tx_count.load(Ordering::Relaxed)
    }

    #[cfg(test)]
    pub(crate) fn reset_iptv_channel_write_tx_count(&self) {
        self.iptv_channel_write_tx_count.store(0, Ordering::Relaxed);
    }

    #[cfg(test)]
    pub(crate) fn iptv_epg_write_tx_count(&self) -> usize {
        self.iptv_epg_write_tx_count.load(Ordering::Relaxed)
    }

    #[cfg(test)]
    pub(crate) fn reset_iptv_epg_write_tx_count(&self) {
        self.iptv_epg_write_tx_count.store(0, Ordering::Relaxed);
    }

    fn classify_secret_storage(stored: &str) -> String {
        if stored.is_empty() {
            "none".to_string()
        } else if stored.starts_with(KEYRING_SENTINEL_PREFIX) {
            "keyring".to_string()
        } else if stored.starts_with(MEMORY_SECRET_SENTINEL_PREFIX) {
            "memory".to_string()
        } else {
            "plaintext_fallback".to_string()
        }
    }

    fn resolve_stored_secret(&self, stored: &str) -> String {
        if let Some(key) = stored.strip_prefix(KEYRING_SENTINEL_PREFIX) {
            self.secret_store.lookup(key).unwrap_or_default()
        } else if let Some(key) = stored.strip_prefix(MEMORY_SECRET_SENTINEL_PREFIX) {
            self.memory_secrets
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .get(key)
                .cloned()
                .unwrap_or_default()
        } else {
            stored.to_string()
        }
    }

    #[cfg(test)]
    pub fn read_pool_len(&self) -> usize {
        self.read_pool.get().map_or(0, Vec::len)
    }
}

fn escape_like(s: &str) -> String {
    s.replace('\\', "\\\\")
        .replace('%', "\\%")
        .replace('_', "\\_")
}

pub fn is_live_stream_url(raw: &str) -> bool {
    let lower = raw.trim().to_ascii_lowercase();
    if lower.starts_with("rtmp://")
        || lower.starts_with("rtmps://")
        || lower.starts_with("rtsp://")
        || lower.starts_with("rtsps://")
        || lower.starts_with("rtp://")
        || lower.starts_with("udp://")
    {
        return true;
    }
    let without_frag = lower.split('#').next().unwrap_or(&lower);
    let path_only = without_frag.split('?').next().unwrap_or(without_frag);
    path_only.ends_with(".m3u8") || path_only.ends_with(".m3u") || path_only.ends_with(".mpd")
}

pub fn redact_url_credentials(raw: &str) -> String {
    let lower = raw.trim().to_ascii_lowercase();
    let has_url_scheme = lower.starts_with("http://")
        || lower.starts_with("https://")
        || lower.starts_with("rtsp://")
        || lower.starts_with("rtsps://")
        || lower.starts_with("rtmp://")
        || lower.starts_with("rtmps://")
        || lower.starts_with("smb://")
        || lower.starts_with("ftp://")
        || lower.starts_with("ftps://");
    if !has_url_scheme {
        return raw.to_string();
    }
    let Ok(mut parsed) = url::Url::parse(raw) else {
        return raw.to_string();
    };
    let _ = parsed.set_username("");
    let _ = parsed.set_password(None);
    let pairs: Vec<(String, String)> = parsed
        .query_pairs()
        .filter(|(k, _)| {
            let kl = k.to_ascii_lowercase();
            !matches!(
                kl.as_str(),
                "api_key"
                    | "apikey"
                    | "token"
                    | "access_token"
                    | "password"
                    | "passwd"
                    | "pwd"
                    | "secret"
                    | "auth"
                    | "sig"
                    | "signature"
                    | "jwt"
                    | "x-emby-token"
                    | "x-plex-token"
                    | "x-amz-security-token"
                    | "x-amz-signature"
            )
        })
        .map(|(k, v)| (k.into_owned(), v.into_owned()))
        .collect();
    if parsed.query().is_some() {
        if pairs.is_empty() {
            parsed.set_query(None);
        } else {
            let mut serializer = parsed.query_pairs_mut();
            serializer.clear();
            for (k, v) in pairs {
                serializer.append_pair(&k, &v);
            }
        }
    }
    parsed.to_string()
}
