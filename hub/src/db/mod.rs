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
use std::path::Path;
use std::sync::atomic::{AtomicI64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::{Duration, Instant, SystemTime};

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
const SCHEMA_VERSION: i64 = 11;
pub const SUBTITLE_BATCH_TX_SIZE: usize = 50;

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
    conn: Arc<Mutex<Connection>>,
    read_pool: Arc<Vec<Mutex<Connection>>>,
    slow_reader: Arc<Option<Mutex<Connection>>>,
    read_rr: Arc<AtomicUsize>,
    cached_item_count: Arc<AtomicI64>,
    has_trigram_fts: bool,
    secret_store: Arc<dyn SecretStore>,
    /// Session-only RAM credentials used when Secret Service / `secret-tool` is unavailable (LNX-07).
    /// Prevents silently persisting plaintext passwords into SQLite!
    memory_secrets: Arc<Mutex<HashMap<String, String>>>,
    #[cfg(test)]
    subtitle_write_tx_count: Arc<AtomicUsize>,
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

impl LibraryDb {
    fn lock_conn(&self) -> MutexGuard<'_, Connection> {
        self.conn
            .lock()
            .unwrap_or_else(|e| recover_poisoned_conn(e, "writer"))
    }

    fn lock_reader(&self) -> MutexGuard<'_, Connection> {
        if self.read_pool.is_empty() {
            return self.lock_conn();
        }
        let n = self.read_pool.len();
        let start = self.read_rr.fetch_add(1, Ordering::Relaxed) % n;
        // Prefer an uncontended reader connection before blocking behind a slow query
        for step in 0..n {
            match self.read_pool[(start + step) % n].try_lock() {
                Ok(guard) => return guard,
                Err(std::sync::TryLockError::Poisoned(p)) => {
                    return recover_poisoned_conn(p, "reader");
                }
                Err(std::sync::TryLockError::WouldBlock) => {}
            }
        }
        self.read_pool[start]
            .lock()
            .unwrap_or_else(|e| recover_poisoned_conn(e, "reader"))
    }

    fn lock_slow_reader(&self) -> MutexGuard<'_, Connection> {
        if let Some(sr) = self.slow_reader.as_ref() {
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
        for reader in self.read_pool.iter() {
            if try_shrink(reader, "reader") {
                shrunk += 1;
            }
        }
        if let Some(sr) = self.slow_reader.as_ref()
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
        self.read_pool.len()
    }

    pub fn open(db_path: &Path) -> rusqlite::Result<Self> {
        if let Some(parent) = db_path.parent() {
            let _ = std::fs::create_dir_all(parent);
            #[cfg(unix)]
            {
                use std::os::unix::fs::PermissionsExt;
                let _ = std::fs::set_permissions(parent, std::fs::Permissions::from_mode(0o700));
            }
        }
        let mut conn = Connection::open(db_path)?;
        // Read-only guard BEFORE any PRAGMA/DDL mutation: reject unknown future config schema
        // versions cleanly without modifying a single row or header byte in SQLite.
        check_future_config_schema_version(&conn)?;
        conn.pragma_update(None, "foreign_keys", "ON")?;
        conn.pragma_update(None, "journal_mode", "WAL")?;
        conn.pragma_update(None, "journal_size_limit", 67108864i64)?; // 64 MiB WAL cap
        conn.pragma_update(None, "synchronous", "NORMAL")?;
        conn.pragma_update(None, "busy_timeout", 5000)?;
        conn.pragma_update(None, "temp_store", "MEMORY")?;
        conn.pragma_update(None, "cache_size", WRITE_CACHE_SIZE_KIB)?;
        conn.pragma_update(None, "mmap_size", MMAP_SIZE_BYTES)?;

        #[cfg(unix)]
        if db_path != Path::new(":memory:") {
            use std::os::unix::fs::PermissionsExt;
            let p_str = db_path.to_string_lossy();
            for f in [
                p_str.to_string(),
                format!("{p_str}-wal"),
                format!("{p_str}-shm"),
            ] {
                if Path::new(&f).exists() {
                    let _ = std::fs::set_permissions(&f, std::fs::Permissions::from_mode(0o600));
                }
            }
        }

        conn.execute_batch(
            r#"
            CREATE TABLE IF NOT EXISTS media_items (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                path TEXT NOT NULL UNIQUE,
                title TEXT NOT NULL,
                year INTEGER,
                season_episode TEXT,
                container TEXT NOT NULL,
                badges_json TEXT NOT NULL,
                spec_flags INTEGER NOT NULL DEFAULT 0,
                is_uhd_hdr INTEGER NOT NULL DEFAULT 0,
                size_bytes INTEGER NOT NULL DEFAULT 0,
                mtime_sec INTEGER NOT NULL DEFAULT 0,
                resume_sec REAL NOT NULL DEFAULT 0.0,
                duration_sec REAL NOT NULL DEFAULT 0.0,
                is_favorite INTEGER NOT NULL DEFAULT 0,
                is_watched INTEGER NOT NULL DEFAULT 0,
                last_played_at TEXT,
                folder_root TEXT NOT NULL DEFAULT '',
                poster_path TEXT NOT NULL DEFAULT '',
                backdrop_path TEXT NOT NULL DEFAULT '',
                source_id INTEGER NOT NULL DEFAULT 0,
                is_extra INTEGER NOT NULL DEFAULT 0,
                file_name TEXT NOT NULL DEFAULT '',
                overview TEXT NOT NULL DEFAULT '',
                rating REAL NOT NULL DEFAULT 0.0,
                clearlogo_path TEXT NOT NULL DEFAULT '',
                accent_color TEXT NOT NULL DEFAULT '',
                oklab_hue REAL NOT NULL DEFAULT 1000.0,
                genres_json TEXT NOT NULL DEFAULT '[]',
                director TEXT NOT NULL DEFAULT '',
                studio TEXT NOT NULL DEFAULT '',
                actors_json TEXT NOT NULL DEFAULT '[]',
                tmdb_id TEXT NOT NULL DEFAULT '',
                imdb_id TEXT NOT NULL DEFAULT '',
                clip_start_sec REAL NOT NULL DEFAULT 0.0,
                clip_end_sec REAL NOT NULL DEFAULT 0.0,
                backing_path TEXT NOT NULL DEFAULT '',
                enrichment_done INTEGER NOT NULL DEFAULT 0,
                updated_at TEXT NOT NULL
            );

            CREATE TABLE IF NOT EXISTS tickets (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                path TEXT NOT NULL,
                title TEXT NOT NULL,
                rating INTEGER NOT NULL DEFAULT 5,
                note TEXT NOT NULL DEFAULT '',
                watched_at TEXT NOT NULL,
                specs TEXT NOT NULL DEFAULT '',
                barcode_json TEXT NOT NULL,
                source_id INTEGER NOT NULL DEFAULT 0,
                still_path TEXT NOT NULL DEFAULT '',
                material_theme TEXT NOT NULL DEFAULT 'classic',
                still_timestamp_sec REAL NOT NULL DEFAULT -1.0,
                accent_color TEXT NOT NULL DEFAULT ''
            );

            CREATE TABLE IF NOT EXISTS remote_sources (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                name TEXT NOT NULL,
                protocol TEXT NOT NULL,
                url TEXT NOT NULL UNIQUE,
                username TEXT NOT NULL DEFAULT '',
                secret TEXT NOT NULL DEFAULT '',
                online INTEGER NOT NULL DEFAULT 0,
                last_error TEXT NOT NULL DEFAULT ''
            );

            CREATE TABLE IF NOT EXISTS folder_bookmarks (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                name TEXT NOT NULL,
                path TEXT NOT NULL UNIQUE
            );

            CREATE TABLE IF NOT EXISTS iptv_channels (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                name TEXT NOT NULL,
                group_name TEXT NOT NULL DEFAULT '默认分组',
                url TEXT NOT NULL UNIQUE,
                is_favorite INTEGER NOT NULL DEFAULT 0,
                logo_url TEXT NOT NULL DEFAULT '',
                user_agent TEXT NOT NULL DEFAULT '',
                referrer TEXT NOT NULL DEFAULT '',
                tvg_id TEXT NOT NULL DEFAULT '',
                epg_url TEXT NOT NULL DEFAULT '',
                catchup TEXT NOT NULL DEFAULT ''
            );
            CREATE INDEX IF NOT EXISTS idx_iptv_group ON iptv_channels(group_name);
            CREATE INDEX IF NOT EXISTS idx_iptv_fav_id ON iptv_channels(is_favorite DESC, id ASC);
            CREATE INDEX IF NOT EXISTS idx_iptv_group_fav_id ON iptv_channels(group_name, is_favorite DESC, id ASC);

            CREATE TABLE IF NOT EXISTS iptv_epg_programs (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                tvg_id TEXT NOT NULL,
                start_utc INTEGER NOT NULL,
                end_utc INTEGER NOT NULL,
                title TEXT NOT NULL,
                description TEXT NOT NULL DEFAULT '',
                source_url TEXT NOT NULL DEFAULT '',
                UNIQUE(tvg_id, start_utc, end_utc)
            );
            CREATE INDEX IF NOT EXISTS idx_iptv_epg_lookup
                ON iptv_epg_programs(tvg_id, start_utc, end_utc);
            CREATE INDEX IF NOT EXISTS idx_iptv_epg_end
                ON iptv_epg_programs(end_utc);

            CREATE TABLE IF NOT EXISTS app_settings (
                key TEXT PRIMARY KEY,
                value TEXT NOT NULL
            );

            CREATE TABLE IF NOT EXISTS config_meta (
                key TEXT PRIMARY KEY,
                value TEXT NOT NULL
            );

            CREATE TABLE IF NOT EXISTS extension_statuses (
                extension_id TEXT PRIMARY KEY,
                manifest_file TEXT NOT NULL DEFAULT '',
                status TEXT NOT NULL,
                reason TEXT NOT NULL DEFAULT '',
                compile_log TEXT NOT NULL DEFAULT '',
                shader_file TEXT NOT NULL DEFAULT '',
                updated_at TEXT NOT NULL
            );

            CREATE TABLE IF NOT EXISTS subtitle_cues (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                media_path TEXT NOT NULL,
                start_sec REAL NOT NULL,
                end_sec REAL NOT NULL,
                text TEXT NOT NULL
            );
            CREATE INDEX IF NOT EXISTS idx_sub_cues_path ON subtitle_cues(media_path);

            CREATE TABLE IF NOT EXISTS subtitle_index_state (
                media_path TEXT PRIMARY KEY,
                fingerprint TEXT NOT NULL,
                updated_at TEXT NOT NULL
            );

            CREATE TABLE IF NOT EXISTS scrapbook_frames (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                media_path TEXT NOT NULL,
                title TEXT NOT NULL,
                timestamp_sec REAL NOT NULL,
                subtitle_text TEXT NOT NULL DEFAULT '',
                image_path TEXT NOT NULL DEFAULT '',
                palette_json TEXT NOT NULL DEFAULT '[]',
                note TEXT NOT NULL DEFAULT '',
                created_at TEXT NOT NULL
            );
            CREATE INDEX IF NOT EXISTS idx_scrapbook_path ON scrapbook_frames(media_path);
            "#,
        )?;

        // Versioned schema migrations for existing v0.1..v0.4 databases (skips redundant ALTERs once up to date!)
        let cur_ver: i64 = conn
            .pragma_query_value(None, "user_version", |r| r.get(0))
            .unwrap_or(0);
        if cur_ver < SCHEMA_VERSION {
            let tx = conn.transaction()?;
            for ddl in [
                "ALTER TABLE media_items ADD COLUMN is_favorite INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE media_items ADD COLUMN is_watched INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE media_items ADD COLUMN last_played_at TEXT",
                "ALTER TABLE media_items ADD COLUMN folder_root TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN poster_path TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN backdrop_path TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN source_id INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE media_items ADD COLUMN is_extra INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE media_items ADD COLUMN file_name TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN overview TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN rating REAL NOT NULL DEFAULT 0.0",
                "ALTER TABLE media_items ADD COLUMN clearlogo_path TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN accent_color TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN oklab_hue REAL NOT NULL DEFAULT 1000.0",
                "ALTER TABLE media_items ADD COLUMN spec_flags INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE media_items ADD COLUMN is_uhd_hdr INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE media_items ADD COLUMN mtime_sec INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE media_items ADD COLUMN genres_json TEXT NOT NULL DEFAULT '[]'",
                "ALTER TABLE media_items ADD COLUMN director TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN studio TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN actors_json TEXT NOT NULL DEFAULT '[]'",
                "ALTER TABLE media_items ADD COLUMN tmdb_id TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN imdb_id TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN clip_start_sec REAL NOT NULL DEFAULT 0.0",
                "ALTER TABLE media_items ADD COLUMN clip_end_sec REAL NOT NULL DEFAULT 0.0",
                "ALTER TABLE media_items ADD COLUMN backing_path TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN enrichment_done INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE tickets ADD COLUMN source_id INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE tickets ADD COLUMN still_path TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE remote_sources ADD COLUMN username TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE remote_sources ADD COLUMN secret TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE remote_sources ADD COLUMN online INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE remote_sources ADD COLUMN last_error TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE iptv_channels ADD COLUMN logo_url TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE iptv_channels ADD COLUMN user_agent TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE iptv_channels ADD COLUMN referrer TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE iptv_channels ADD COLUMN tvg_id TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE iptv_channels ADD COLUMN epg_url TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE iptv_channels ADD COLUMN catchup TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE tickets ADD COLUMN material_theme TEXT NOT NULL DEFAULT 'classic'",
                "ALTER TABLE tickets ADD COLUMN still_timestamp_sec REAL NOT NULL DEFAULT -1.0",
                "ALTER TABLE tickets ADD COLUMN accent_color TEXT NOT NULL DEFAULT ''",
            ] {
                if let Err(e) = tx.execute(ddl, []) {
                    // Re-running migrations on a partially upgraded DB can legitimately hit
                    // "duplicate column name"; every other SQLite error (I/O, busy, corruption,
                    // disk full) must abort before user_version advances.
                    let msg = e.to_string().to_ascii_lowercase();
                    if !msg.contains("duplicate column name") {
                        return Err(e);
                    }
                }
            }

            // Backfill indexed spec_flags & is_uhd_hdr bitmask for migrated databases
            let mut missing_flags: Vec<(i64, i64, i64)> = Vec::new();
            if let Ok(mut stmt) = tx.prepare(
                "SELECT id, badges_json FROM media_items WHERE (spec_flags = 0 AND badges_json != '[]') OR (is_uhd_hdr = 0 AND (spec_flags & 7) != 0)",
            ) && let Ok(rows) = stmt.query_map([], |r| Ok((r.get::<_, i64>(0)?, r.get::<_, String>(1)?)))
            {
                for (id, bj) in rows.flatten() {
                    let badges: Vec<String> = serde_json::from_str(&bj).unwrap_or_default();
                    let fl = compute_spec_flags(&badges);
                    let uhd = compute_is_uhd_hdr(fl);
                    if fl != 0 {
                        missing_flags.push((id, fl, uhd));
                    }
                }
            }
            if !missing_flags.is_empty()
                && let Ok(mut upd) = tx.prepare(
                    "UPDATE media_items SET spec_flags = ?2, is_uhd_hdr = ?3 WHERE id = ?1",
                )
            {
                for (id, fl, uhd) in missing_flags {
                    upd.execute(params![id, fl, uhd])?;
                }
            }

            // Backfill file_name for migrated rows
            let mut missing_fn: Vec<(i64, String)> = Vec::new();
            if let Ok(mut stmt) =
                tx.prepare("SELECT id, path FROM media_items WHERE file_name = ''")
                && let Ok(rows) =
                    stmt.query_map([], |r| Ok((r.get::<_, i64>(0)?, r.get::<_, String>(1)?)))
            {
                for row in rows.flatten() {
                    missing_fn.push(row);
                }
            }
            if !missing_fn.is_empty()
                && let Ok(mut upd) =
                    tx.prepare("UPDATE media_items SET file_name = ?2 WHERE id = ?1")
            {
                for (id, p) in missing_fn {
                    let fname = Path::new(&p)
                        .file_name()
                        .and_then(|s| s.to_str())
                        .unwrap_or("")
                        .to_string();
                    upd.execute(params![id, fname])?;
                }
            }
            // Backfill oklab_hue for migrated rows with existing accent_color (P2-03)
            let mut missing_hue: Vec<(i64, f64)> = Vec::new();
            if let Ok(mut stmt) = tx.prepare(
                "SELECT id, accent_color FROM media_items WHERE accent_color != '' AND oklab_hue >= 999.5",
            ) && let Ok(rows) =
                stmt.query_map([], |r| Ok((r.get::<_, i64>(0)?, r.get::<_, String>(1)?)))
            {
                for (id, ac) in rows.flatten() {
                    let hue = oklab_spectrum_key(&ac);
                    if hue < 999.5 {
                        missing_hue.push((id, hue));
                    }
                }
            }
            if !missing_hue.is_empty()
                && let Ok(mut upd) =
                    tx.prepare("UPDATE media_items SET oklab_hue = ?2 WHERE id = ?1")
            {
                for (id, hue) in missing_hue {
                    upd.execute(params![id, hue])?;
                }
            }

            if cur_ver < 11 {
                tx.execute_batch(
                    r#"
                    DROP INDEX IF EXISTS idx_media_list_order;
                    DROP INDEX IF EXISTS idx_media_last_played;
                    "#,
                )?;
            }

            tx.pragma_update(None, "user_version", SCHEMA_VERSION)?;
            tx.commit()?;
        }

        migrate_config_schema_on_conn(&mut conn)?;

        // Create all media_items indexes AFTER versioned ALTER TABLE migrations so legacy v0.1..v0.4 DBs upgrade cleanly!
        conn.execute_batch(
            r#"
            CREATE INDEX IF NOT EXISTS idx_media_folder_root ON media_items(folder_root);
            CREATE INDEX IF NOT EXISTS idx_media_last_played ON media_items(last_played_at DESC, id DESC);
            CREATE INDEX IF NOT EXISTS idx_media_favorite ON media_items(is_favorite);
            CREATE INDEX IF NOT EXISTS idx_media_updated ON media_items(updated_at DESC);
            CREATE INDEX IF NOT EXISTS idx_media_spec_flags ON media_items(spec_flags);
            CREATE INDEX IF NOT EXISTS idx_media_uhd_hdr ON media_items(is_uhd_hdr);
            CREATE INDEX IF NOT EXISTS idx_media_oklab_hue ON media_items(is_extra ASC, oklab_hue ASC, id ASC);
            CREATE INDEX IF NOT EXISTS idx_media_list_order ON media_items(is_extra ASC, updated_at DESC, size_bytes DESC, id ASC);
            CREATE INDEX IF NOT EXISTS idx_media_title_order ON media_items(is_extra ASC, title COLLATE NOCASE ASC, id ASC);
            CREATE INDEX IF NOT EXISTS idx_media_year_order ON media_items(is_extra ASC, COALESCE(year, 0) DESC, id DESC);
            CREATE INDEX IF NOT EXISTS idx_media_rating_order ON media_items(is_extra ASC, rating DESC, id DESC);
            CREATE INDEX IF NOT EXISTS idx_media_size_order ON media_items(is_extra ASC, size_bytes DESC, id DESC);
            CREATE INDEX IF NOT EXISTS idx_media_duration_order ON media_items(is_extra ASC, duration_sec DESC, id DESC);
            CREATE INDEX IF NOT EXISTS idx_media_accent_candidates
                ON media_items(is_extra ASC, id DESC, accent_color, path, folder_root)
                WHERE folder_root != '__remote__' AND accent_color != '';
            "#,
        )?;

        // Standardize FTS5 table using (title, file_name, badges_json, season_episode) so parent directory
        // folder names never cause Extra/Menu.mkv to falsely match searches for FLAC/HEVC or main film title!
        // Only trigger FTS updates when searchable metadata columns actually change (NOT on 5s resume_sec updates!)
        let fts_ok = conn
            .prepare("SELECT title, file_name, badges_json, season_episode FROM media_fts LIMIT 0")
            .is_ok();
        if !fts_ok {
            conn.execute_batch(
                r#"
                DROP TRIGGER IF EXISTS media_ai;
                DROP TRIGGER IF EXISTS media_au;
                DROP TRIGGER IF EXISTS media_ad;
                DROP TABLE IF EXISTS media_fts;
                "#,
            )?;
        }

        conn.execute_batch(
            r#"
            CREATE VIRTUAL TABLE IF NOT EXISTS media_fts USING fts5(
                title, file_name, badges_json, season_episode, content='media_items', content_rowid='id', tokenize='unicode61'
            );

            DROP TRIGGER IF EXISTS media_ai;
            DROP TRIGGER IF EXISTS media_au;
            DROP TRIGGER IF EXISTS media_ad;

            CREATE TRIGGER media_ai AFTER INSERT ON media_items BEGIN
                INSERT INTO media_fts(rowid, title, file_name, badges_json, season_episode)
                VALUES (new.id, new.title, new.file_name, new.badges_json, COALESCE(new.season_episode, ''));
            END;

            CREATE TRIGGER media_au AFTER UPDATE OF title, file_name, badges_json, season_episode ON media_items BEGIN
                INSERT INTO media_fts(media_fts, rowid, title, file_name, badges_json, season_episode)
                VALUES('delete', old.id, old.title, old.file_name, old.badges_json, COALESCE(old.season_episode, ''));
                INSERT INTO media_fts(rowid, title, file_name, badges_json, season_episode)
                VALUES (new.id, new.title, new.file_name, new.badges_json, COALESCE(new.season_episode, ''));
            END;

            CREATE TRIGGER media_ad AFTER DELETE ON media_items BEGIN
                INSERT INTO media_fts(media_fts, rowid, title, file_name, badges_json, season_episode)
                VALUES('delete', old.id, old.title, old.file_name, old.badges_json, COALESCE(old.season_episode, ''));
            END;
            "#,
        )?;

        if !fts_ok {
            let _ = conn.execute("INSERT INTO media_fts(media_fts) VALUES('rebuild')", []);
        }

        // Secondary trigram FTS5 index for O(log N) CJK & ASCII substring search (e.g. "超时空", "nter", "S03E09")
        let tri_ok = conn
            .prepare("SELECT season_episode FROM media_fts_trigram LIMIT 0")
            .is_ok();
        if !tri_ok {
            let _ = conn.execute_batch(
                r#"
                DROP TRIGGER IF EXISTS media_tri_ai;
                DROP TRIGGER IF EXISTS media_tri_au;
                DROP TRIGGER IF EXISTS media_tri_ad;
                DROP TABLE IF EXISTS media_fts_trigram;
                "#,
            );
        }
        let tri_setup_ok = conn.execute_batch(
            r#"
            CREATE VIRTUAL TABLE IF NOT EXISTS media_fts_trigram USING fts5(
                title, file_name, badges_json, season_episode, content='media_items', content_rowid='id', tokenize='trigram'
            );

            DROP TRIGGER IF EXISTS media_tri_ai;
            DROP TRIGGER IF EXISTS media_tri_au;
            DROP TRIGGER IF EXISTS media_tri_ad;

            CREATE TRIGGER media_tri_ai AFTER INSERT ON media_items BEGIN
                INSERT INTO media_fts_trigram(rowid, title, file_name, badges_json, season_episode)
                VALUES (new.id, new.title, new.file_name, new.badges_json, COALESCE(new.season_episode, ''));
            END;

            CREATE TRIGGER media_tri_au AFTER UPDATE OF title, file_name, badges_json, season_episode ON media_items BEGIN
                INSERT INTO media_fts_trigram(media_fts_trigram, rowid, title, file_name, badges_json, season_episode)
                VALUES('delete', old.id, old.title, old.file_name, old.badges_json, COALESCE(old.season_episode, ''));
                INSERT INTO media_fts_trigram(rowid, title, file_name, badges_json, season_episode)
                VALUES (new.id, new.title, new.file_name, new.badges_json, COALESCE(new.season_episode, ''));
            END;

            CREATE TRIGGER media_tri_ad AFTER DELETE ON media_items BEGIN
                INSERT INTO media_fts_trigram(media_fts_trigram, rowid, title, file_name, badges_json, season_episode)
                VALUES('delete', old.id, old.title, old.file_name, old.badges_json, COALESCE(old.season_episode, ''));
            END;
            "#,
        ).is_ok();
        let has_trigram_fts = tri_setup_ok
            && conn
                .prepare("SELECT season_episode FROM media_fts_trigram LIMIT 0")
                .is_ok();
        if has_trigram_fts && !tri_ok {
            let _ = conn.execute(
                "INSERT INTO media_fts_trigram(media_fts_trigram) VALUES('rebuild')",
                [],
            );
        }

        // Subtitle Dialogue Jump FTS5 index (trigram when available, unicode61 fallback; includes UPDATE trigger!)
        let sub_fts_sql = if has_trigram_fts {
            r#"
            CREATE VIRTUAL TABLE IF NOT EXISTS subtitle_cues_fts USING fts5(
                text, content='subtitle_cues', content_rowid='id', tokenize='trigram'
            );
            DROP TRIGGER IF EXISTS sub_cues_ai;
            DROP TRIGGER IF EXISTS sub_cues_au;
            DROP TRIGGER IF EXISTS sub_cues_ad;
            CREATE TRIGGER sub_cues_ai AFTER INSERT ON subtitle_cues BEGIN
                INSERT INTO subtitle_cues_fts(rowid, text) VALUES (new.id, new.text);
            END;
            CREATE TRIGGER sub_cues_au AFTER UPDATE OF text ON subtitle_cues BEGIN
                INSERT INTO subtitle_cues_fts(subtitle_cues_fts, rowid, text) VALUES('delete', old.id, old.text);
                INSERT INTO subtitle_cues_fts(rowid, text) VALUES (new.id, new.text);
            END;
            CREATE TRIGGER sub_cues_ad AFTER DELETE ON subtitle_cues BEGIN
                INSERT INTO subtitle_cues_fts(subtitle_cues_fts, rowid, text) VALUES('delete', old.id, old.text);
            END;
            "#
        } else {
            r#"
            CREATE VIRTUAL TABLE IF NOT EXISTS subtitle_cues_fts USING fts5(
                text, content='subtitle_cues', content_rowid='id', tokenize='unicode61'
            );
            DROP TRIGGER IF EXISTS sub_cues_ai;
            DROP TRIGGER IF EXISTS sub_cues_au;
            DROP TRIGGER IF EXISTS sub_cues_ad;
            CREATE TRIGGER sub_cues_ai AFTER INSERT ON subtitle_cues BEGIN
                INSERT INTO subtitle_cues_fts(rowid, text) VALUES (new.id, new.text);
            END;
            CREATE TRIGGER sub_cues_au AFTER UPDATE OF text ON subtitle_cues BEGIN
                INSERT INTO subtitle_cues_fts(subtitle_cues_fts, rowid, text) VALUES('delete', old.id, old.text);
                INSERT INTO subtitle_cues_fts(rowid, text) VALUES (new.id, new.text);
            END;
            CREATE TRIGGER sub_cues_ad AFTER DELETE ON subtitle_cues BEGIN
                INSERT INTO subtitle_cues_fts(subtitle_cues_fts, rowid, text) VALUES('delete', old.id, old.text);
            END;
            "#
        };
        let _ = conn.execute_batch(sub_fts_sql);

        // IPTV Channels FTS5 index (eliminates full-table LIKE scans across 5,000+ channels!)
        let iptv_fts_existed = conn
            .prepare("SELECT name, group_name, tvg_id FROM iptv_channels_fts LIMIT 0")
            .is_ok();
        if !iptv_fts_existed {
            let _ = conn.execute_batch(
                "DROP TRIGGER IF EXISTS iptv_fts_ai; DROP TRIGGER IF EXISTS iptv_fts_au; DROP TRIGGER IF EXISTS iptv_fts_ad; DROP TABLE IF EXISTS iptv_channels_fts;",
            );
        }
        let iptv_fts_tok = if has_trigram_fts {
            "trigram"
        } else {
            "unicode61"
        };
        let iptv_fts_sql = format!(
            r#"
            CREATE VIRTUAL TABLE IF NOT EXISTS iptv_channels_fts USING fts5(
                name, group_name, tvg_id, content='iptv_channels', content_rowid='id', tokenize='{iptv_fts_tok}'
            );
            DROP TRIGGER IF EXISTS iptv_fts_ai;
            DROP TRIGGER IF EXISTS iptv_fts_au;
            DROP TRIGGER IF EXISTS iptv_fts_ad;
            CREATE TRIGGER iptv_fts_ai AFTER INSERT ON iptv_channels BEGIN
                INSERT INTO iptv_channels_fts(rowid, name, group_name, tvg_id)
                VALUES (new.id, new.name, new.group_name, new.tvg_id);
            END;
            CREATE TRIGGER iptv_fts_au AFTER UPDATE OF name, group_name, tvg_id ON iptv_channels BEGIN
                INSERT INTO iptv_channels_fts(iptv_channels_fts, rowid, name, group_name, tvg_id)
                VALUES('delete', old.id, old.name, old.group_name, old.tvg_id);
                INSERT INTO iptv_channels_fts(rowid, name, group_name, tvg_id)
                VALUES (new.id, new.name, new.group_name, new.tvg_id);
            END;
            CREATE TRIGGER iptv_fts_ad AFTER DELETE ON iptv_channels BEGIN
                INSERT INTO iptv_channels_fts(iptv_channels_fts, rowid, name, group_name, tvg_id)
                VALUES('delete', old.id, old.name, old.group_name, old.tvg_id);
            END;
            "#
        );
        let _ = conn.execute_batch(&iptv_fts_sql);
        if !iptv_fts_existed {
            let _ = conn.execute(
                "INSERT INTO iptv_channels_fts(iptv_channels_fts) VALUES('rebuild')",
                [],
            );
        }

        // Open dedicated WAL read-only connection pool so concurrent UI/MCP reads never block
        // behind background scan writes or progress updates, plus one isolated slow_reader for
        // bounded LIKE fallback queries so they can never starve fast list/history reads.
        let mut readers = Vec::with_capacity(READ_POOL_SIZE);
        let mut slow_reader = None;
        if db_path != Path::new(":memory:") {
            let ro_flags = OpenFlags::SQLITE_OPEN_READ_ONLY | OpenFlags::SQLITE_OPEN_NO_MUTEX;
            let configure_reader = |rconn: &Connection| {
                let _ = rconn.pragma_update(None, "query_only", "ON");
                let _ = rconn.pragma_update(None, "busy_timeout", 5000);
                let _ = rconn.pragma_update(None, "temp_store", "MEMORY");
                let _ = rconn.pragma_update(None, "cache_size", READ_CACHE_SIZE_KIB);
                let _ = rconn.pragma_update(None, "mmap_size", MMAP_SIZE_BYTES);
            };
            for _ in 0..READ_POOL_SIZE {
                if let Ok(rconn) = Connection::open_with_flags(db_path, ro_flags) {
                    configure_reader(&rconn);
                    readers.push(Mutex::new(rconn));
                }
            }
            if let Ok(sconn) = Connection::open_with_flags(db_path, ro_flags) {
                configure_reader(&sconn);
                slow_reader = Some(Mutex::new(sconn));
            }
        }

        let initial_item_count: i64 = conn
            .query_row(
                "SELECT COUNT(*) FROM media_items WHERE folder_root != '__remote__'",
                [],
                |r| r.get(0),
            )
            .unwrap_or(0);

        Ok(Self {
            conn: Arc::new(Mutex::new(conn)),
            read_pool: Arc::new(readers),
            slow_reader: Arc::new(slow_reader),
            read_rr: Arc::new(AtomicUsize::new(0)),
            cached_item_count: Arc::new(AtomicI64::new(initial_item_count)),
            has_trigram_fts,
            secret_store: default_store(),
            memory_secrets: Arc::new(Mutex::new(HashMap::new())),
            #[cfg(test)]
            subtitle_write_tx_count: Arc::new(AtomicUsize::new(0)),
        })
    }

    fn map_media_row(row: &rusqlite::Row<'_>) -> rusqlite::Result<MediaItem> {
        #[cfg(test)]
        MAP_MEDIA_ROW_CALLS.with(|c| c.set(c.get() + 1));
        let badges_str: String = row.get(6)?;
        let badges: Vec<String> = serde_json::from_str(&badges_str).unwrap_or_default();
        let resume_sec: f64 = row.get(8)?;
        let duration_sec: f64 = row.get(9)?;
        let progress = if duration_sec > 1.0 {
            (resume_sec / duration_sec).clamp(0.0, 1.0)
        } else {
            0.0
        };
        let genres_str: String = row.get::<_, Option<String>>(22)?.unwrap_or_default();
        let actors_str: String = row.get::<_, Option<String>>(25)?.unwrap_or_default();
        Ok(MediaItem {
            id: row.get(0)?,
            path: row.get(1)?,
            title: row.get(2)?,
            year: row.get(3)?,
            season_episode: row.get(4)?,
            container: row.get(5)?,
            badges,
            size_bytes: row.get(7)?,
            resume_sec,
            duration_sec,
            progress,
            is_favorite: row.get::<_, i64>(10)? != 0,
            last_played_at: row.get(11)?,
            folder_root: row.get(12)?,
            poster_path: row.get(13)?,
            backdrop_path: row.get(14)?,
            source_id: row.get(15)?,
            is_watched: row.get::<_, i64>(16)? != 0,
            is_extra: row.get::<_, Option<i64>>(17)?.unwrap_or(0) != 0,
            overview: row.get::<_, Option<String>>(18)?.unwrap_or_default(),
            rating: row.get::<_, Option<f64>>(19)?.unwrap_or(0.0),
            clearlogo_path: row.get::<_, Option<String>>(20)?.unwrap_or_default(),
            accent_color: row.get::<_, Option<String>>(21)?.unwrap_or_default(),
            genres: serde_json::from_str(&genres_str).unwrap_or_default(),
            director: row.get::<_, Option<String>>(23)?.unwrap_or_default(),
            studio: row.get::<_, Option<String>>(24)?.unwrap_or_default(),
            actors: serde_json::from_str(&actors_str).unwrap_or_default(),
            tmdb_id: row.get::<_, Option<String>>(26)?.unwrap_or_default(),
            imdb_id: row.get::<_, Option<String>>(27)?.unwrap_or_default(),
            clip_start_sec: row.get::<_, Option<f64>>(28)?.unwrap_or(0.0),
            clip_end_sec: row.get::<_, Option<f64>>(29)?.unwrap_or(0.0),
            backing_path: row.get::<_, Option<String>>(30)?.unwrap_or_default(),
            mtime_sec: 0,
        })
    }

    fn map_media_summary_row(row: &rusqlite::Row<'_>) -> rusqlite::Result<MediaSummary> {
        let badges_str: String = row.get(6)?;
        let badges: Vec<String> = serde_json::from_str(&badges_str).unwrap_or_default();
        let resume_sec: f64 = row.get(8)?;
        let duration_sec: f64 = row.get(9)?;
        let progress = if duration_sec > 1.0 {
            (resume_sec / duration_sec).clamp(0.0, 1.0)
        } else {
            0.0
        };
        Ok(MediaSummary {
            id: row.get(0)?,
            path: row.get(1)?,
            title: row.get(2)?,
            year: row.get(3)?,
            season_episode: row.get(4)?,
            container: row.get(5)?,
            badges,
            size_bytes: row.get(7)?,
            resume_sec,
            duration_sec,
            progress,
            is_favorite: row.get::<_, i64>(10)? != 0,
            last_played_at: row.get(11)?,
            folder_root: row.get(12)?,
            poster_path: row.get(13)?,
            backdrop_path: row.get(14)?,
            source_id: row.get(15)?,
            is_watched: row.get::<_, i64>(16)? != 0,
            is_extra: row.get::<_, Option<i64>>(17)?.unwrap_or(0) != 0,
            rating: row.get::<_, Option<f64>>(18)?.unwrap_or(0.0),
            clearlogo_path: row.get::<_, Option<String>>(19)?.unwrap_or_default(),
            accent_color: row.get::<_, Option<String>>(20)?.unwrap_or_default(),
            clip_start_sec: row.get::<_, Option<f64>>(21)?.unwrap_or(0.0),
            clip_end_sec: row.get::<_, Option<f64>>(22)?.unwrap_or(0.0),
            backing_path: row.get::<_, Option<String>>(23)?.unwrap_or_default(),
            details_loaded: false,
        })
    }

    /// 100x faster batched scan commit + safe ghost file pruning (with unmounted-drive anti-wipe guard!)
    #[cfg(test)]
    pub fn batch_sync_folder(
        &self,
        folder_root: &str,
        items: &[MediaItem],
    ) -> rusqlite::Result<(usize, usize)> {
        self.batch_sync_folder_with_prune(folder_root, items, true)
    }

    fn upsert_media_items_tx(
        tx: &rusqlite::Transaction<'_>,
        norm_root: &str,
        items: &[MediaItem],
    ) -> rusqlite::Result<HashSet<String>> {
        let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();
        let mut seen = HashSet::with_capacity(items.len());
        let mut existing_stmt = tx.prepare_cached(
            "SELECT badges_json, size_bytes, mtime_sec, enrichment_done FROM media_items WHERE path = ?1",
        )?;
        let mut stmt = tx.prepare_cached(
            r#"
                INSERT INTO media_items (
                    path, title, year, season_episode, container, badges_json, spec_flags, is_uhd_hdr,
                    size_bytes, mtime_sec, duration_sec, folder_root, poster_path, backdrop_path, is_extra, file_name,
                    overview, rating, clearlogo_path, accent_color, oklab_hue,
                    genres_json, director, studio, actors_json, tmdb_id, imdb_id,
                    clip_start_sec, clip_end_sec, backing_path,
                    enrichment_done, updated_at
                )
                VALUES (
                    ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8,
                    ?9, ?10, ?29, ?11, ?12, ?13, ?14, ?15,
                    ?16, ?17, ?18, ?19, ?28,
                    ?20, ?21, ?22, ?23, ?24, ?25,
                    ?30, ?31, ?32,
                    0, ?26
                )
                ON CONFLICT(path) DO UPDATE SET
                    title = excluded.title,
                    year = excluded.year,
                    season_episode = excluded.season_episode,
                    container = excluded.container,
                    badges_json = CASE WHEN ?27 = 1 OR excluded.badges_json != '[]' THEN excluded.badges_json ELSE media_items.badges_json END,
                    spec_flags = CASE WHEN ?27 = 1 OR excluded.spec_flags != 0 THEN excluded.spec_flags ELSE media_items.spec_flags END,
                    is_uhd_hdr = CASE WHEN ?27 = 1 OR excluded.spec_flags != 0 THEN excluded.is_uhd_hdr ELSE media_items.is_uhd_hdr END,
                    size_bytes = excluded.size_bytes,
                    mtime_sec = CASE WHEN excluded.mtime_sec > 0 THEN excluded.mtime_sec ELSE media_items.mtime_sec END,
                    duration_sec = CASE WHEN excluded.duration_sec > 0.0 THEN excluded.duration_sec WHEN ?27 = 1 THEN 0.0 ELSE media_items.duration_sec END,
                    enrichment_done = CASE WHEN ?27 = 1 THEN 0 ELSE media_items.enrichment_done END,
                    folder_root = CASE WHEN excluded.folder_root != '' THEN excluded.folder_root ELSE media_items.folder_root END,
                    poster_path = CASE WHEN ?27 = 1 THEN excluded.poster_path WHEN excluded.poster_path != '' THEN excluded.poster_path ELSE media_items.poster_path END,
                    backdrop_path = CASE WHEN ?27 = 1 THEN excluded.backdrop_path WHEN excluded.backdrop_path != '' THEN excluded.backdrop_path ELSE media_items.backdrop_path END,
                    is_extra = excluded.is_extra,
                    file_name = excluded.file_name,
                    overview = CASE WHEN excluded.overview != '' THEN excluded.overview ELSE media_items.overview END,
                    rating = CASE WHEN excluded.rating > 0.0 THEN excluded.rating ELSE media_items.rating END,
                    clearlogo_path = CASE WHEN excluded.clearlogo_path != '' THEN excluded.clearlogo_path ELSE media_items.clearlogo_path END,
                    accent_color = CASE WHEN ?27 = 1 THEN excluded.accent_color WHEN excluded.accent_color != '' THEN excluded.accent_color ELSE media_items.accent_color END,
                    oklab_hue = CASE WHEN ?27 = 1 THEN excluded.oklab_hue WHEN excluded.accent_color != '' THEN excluded.oklab_hue ELSE media_items.oklab_hue END,
                    genres_json = CASE WHEN excluded.genres_json != '[]' THEN excluded.genres_json ELSE media_items.genres_json END,
                    director = CASE WHEN excluded.director != '' THEN excluded.director ELSE media_items.director END,
                    studio = CASE WHEN excluded.studio != '' THEN excluded.studio ELSE media_items.studio END,
                    actors_json = CASE WHEN excluded.actors_json != '[]' THEN excluded.actors_json ELSE media_items.actors_json END,
                    tmdb_id = CASE WHEN excluded.tmdb_id != '' THEN excluded.tmdb_id ELSE media_items.tmdb_id END,
                    imdb_id = CASE WHEN excluded.imdb_id != '' THEN excluded.imdb_id ELSE media_items.imdb_id END,
                    clip_start_sec = excluded.clip_start_sec,
                    clip_end_sec = excluded.clip_end_sec,
                    backing_path = excluded.backing_path,
                    updated_at = excluded.updated_at
                "#,
        )?;

        for item in items {
            let mut merged_badges = item.badges.clone();
            let mut file_replaced = false;
            if let Ok((existing_json, old_size, old_mtime, enriched)) =
                existing_stmt.query_row(params![&item.path], |r| {
                    Ok((
                        r.get::<_, String>(0)?,
                        r.get::<_, i64>(1)?,
                        r.get::<_, i64>(2)?,
                        r.get::<_, i64>(3).unwrap_or(0),
                    ))
                })
            {
                let size_changed =
                    old_size > 0 && item.size_bytes > 0 && old_size != item.size_bytes;
                let mtime_changed =
                    old_mtime > 0 && item.mtime_sec > 0 && old_mtime != item.mtime_sec;
                file_replaced = size_changed || mtime_changed;
                // Preserve real probed badges when underlying media file has NOT been replaced in-place;
                // if already ffprobe-enriched, let probed category badges override conflicting filename guesses!
                if !file_replaced
                    && let Ok(existing) = serde_json::from_str::<Vec<String>>(&existing_json)
                {
                    if enriched != 0 {
                        if existing.iter().any(|b| is_res_badge(b)) {
                            merged_badges.retain(|x| !is_res_badge(x));
                        }
                        if existing.iter().any(|b| is_video_codec_badge(b)) {
                            merged_badges.retain(|x| !is_video_codec_badge(x));
                        }
                        if existing.iter().any(|b| is_audio_codec_badge(b)) {
                            merged_badges.retain(|x| !is_audio_codec_badge(x));
                        }
                        if existing.iter().any(|b| is_bitdepth_badge(b)) {
                            merged_badges.retain(|x| !is_bitdepth_badge(x));
                        }
                    }
                    for b in existing {
                        if !merged_badges.iter().any(|x| x.eq_ignore_ascii_case(&b)) {
                            merged_badges.push(b);
                        }
                    }
                }
            }
            let badges_json = serde_json::to_string(&merged_badges).unwrap_or_else(|_| "[]".into());
            let spec_flags = compute_spec_flags(&merged_badges);
            let is_uhd_hdr = compute_is_uhd_hdr(spec_flags);
            let genres_json = serde_json::to_string(&item.genres).unwrap_or_else(|_| "[]".into());
            let actors_json = serde_json::to_string(&item.actors).unwrap_or_else(|_| "[]".into());
            let fname = Path::new(&item.path)
                .file_name()
                .and_then(|s| s.to_str())
                .unwrap_or("")
                .to_string();
            let oklab_hue = oklab_spectrum_key(&item.accent_color);
            stmt.execute(params![
                item.path,
                item.title,
                item.year,
                item.season_episode,
                item.container,
                badges_json,
                spec_flags,
                is_uhd_hdr,
                item.size_bytes,
                item.mtime_sec,
                norm_root,
                item.poster_path,
                item.backdrop_path,
                if item.is_extra { 1 } else { 0 },
                fname,
                item.overview,
                item.rating,
                item.clearlogo_path,
                item.accent_color,
                genres_json,
                item.director,
                item.studio,
                actors_json,
                item.tmdb_id,
                item.imdb_id,
                now,
                if file_replaced { 1 } else { 0 },
                oklab_hue,
                item.duration_sec,
                item.clip_start_sec,
                item.clip_end_sec,
                item.backing_path
            ])?;
            seen.insert(item.path.clone());
        }
        Ok(seen)
    }

    /// Upsert a bounded chunk of scanned media items without pruning ghost records.
    pub fn upsert_media_chunk(
        &self,
        folder_root: &str,
        items: &[MediaItem],
    ) -> rusqlite::Result<usize> {
        if items.is_empty() {
            return Ok(0);
        }
        let norm_root = folder_root.trim().trim_end_matches('/');
        if is_forbidden_scan_root(norm_root) {
            eprintln!("[luma-hub] Refusing to sync forbidden or empty scan root: '{folder_root}'");
            return Ok(0);
        }
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        Self::upsert_media_items_tx(&tx, norm_root, items)?;
        tx.commit()?;
        self.refresh_cached_item_count_with(&conn);
        Ok(items.len())
    }

    /// Remove standalone audio rows (`backing_path = ''`) that were later claimed by a valid CUE sheet.
    pub fn delete_claimed_backing_media(&self, paths: &[String]) -> rusqlite::Result<usize> {
        if paths.is_empty() {
            return Ok(0);
        }
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        let mut deleted = 0usize;
        {
            let mut stmt =
                tx.prepare_cached("DELETE FROM media_items WHERE path = ?1 AND backing_path = ''")?;
            for path in paths {
                deleted += stmt.execute(params![path])?;
            }
        }
        tx.commit()?;
        if deleted > 0 {
            self.refresh_cached_item_count_with(&conn);
        }
        Ok(deleted)
    }

    /// Phase 3 (short writer lock): delete only confirmed stale rows whose `updated_at`
    /// has not advanced since Phase 1, and clean up orphaned subtitle rows for deleted items.
    fn delete_confirmed_stale_media(
        &self,
        stale_items: &[(i64, String, String)],
    ) -> rusqlite::Result<usize> {
        if stale_items.is_empty() {
            return Ok(0);
        }
        let mut pruned = 0usize;
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        {
            let mut del_media =
                tx.prepare_cached("DELETE FROM media_items WHERE id = ?1 AND updated_at <= ?2")?;
            let mut del_cues =
                tx.prepare_cached("DELETE FROM subtitle_cues WHERE media_path = ?1")?;
            let mut del_state =
                tx.prepare_cached("DELETE FROM subtitle_index_state WHERE media_path = ?1")?;
            for (id, path, snapshot_updated_at) in stale_items {
                let deleted = del_media.execute(params![id, snapshot_updated_at])?;
                if deleted > 0 {
                    pruned += deleted;
                    del_cues.execute(params![path])?;
                    del_state.execute(params![path])?;
                }
            }
        }
        tx.commit()?;
        if pruned > 0 {
            self.refresh_cached_item_count_with(&conn);
        }
        Ok(pruned)
    }

    /// Prune deleted ghost records under `folder_root` after a complete chunked scan,
    /// preserving virtual CUE track paths in `seen_virtual_paths` and enforcing the zero-media anti-wipe guard.
    pub fn prune_ghost_media_under_folder(
        &self,
        folder_root: &str,
        seen_virtual_paths: &HashSet<String>,
        discovered_count: usize,
    ) -> rusqlite::Result<usize> {
        self.prune_ghost_media_under_folder_with_exists(
            folder_root,
            seen_virtual_paths,
            discovered_count,
            |p| p.exists(),
        )
    }

    fn prune_ghost_media_under_folder_with_exists<F>(
        &self,
        folder_root: &str,
        seen_virtual_paths: &HashSet<String>,
        discovered_count: usize,
        mut path_exists: F,
    ) -> rusqlite::Result<usize>
    where
        F: FnMut(&Path) -> bool,
    {
        let norm_root = folder_root.trim().trim_end_matches('/');
        if is_forbidden_scan_root(norm_root) {
            return Ok(0);
        }

        // Phase 1 (short writer lock): snapshot candidate `(id, path, updated_at)` rows under
        // `folder_root`, then release `lock_conn` BEFORE any filesystem existence checks.
        let (total_candidates, unseen_candidates) = {
            let conn = self.lock_conn();
            let (prefix_lo, prefix_hi) = path_prefix_range(norm_root);
            let mut total_candidates = 0usize;
            let mut unseen_candidates: Vec<(i64, String, String)> = Vec::new();
            let mut q = conn.prepare(
                "SELECT id, path, updated_at FROM media_items WHERE folder_root = ?1 OR (path >= ?2 AND path < ?3)",
            )?;
            let rows = q.query_map(params![norm_root, prefix_lo, prefix_hi], |r| {
                Ok((
                    r.get::<_, i64>(0)?,
                    r.get::<_, String>(1)?,
                    r.get::<_, String>(2)?,
                ))
            })?;
            for row in rows {
                let (id, path, updated_at) = row?;
                total_candidates += 1;
                if !seen_virtual_paths.contains(&path) {
                    unseen_candidates.push((id, path, updated_at));
                }
            }
            (total_candidates, unseen_candidates)
        };

        // Phase 2 (off-lock): run BE-01 anti-wipe guard and check filesystem existence without holding `lock_conn`.
        if total_candidates == 0 {
            return Ok(0);
        }

        if discovered_count == 0 && total_candidates > 0 {
            eprintln!(
                "[luma-hub] Refusing to prune {} items from {} when 0 supported media files were discovered (preserving library and user state)",
                total_candidates, norm_root
            );
            return Ok(0);
        }

        let mut stale_items: Vec<(i64, String, String)> = Vec::new();
        for (id, path, updated_at) in unseen_candidates {
            if !path_exists(Path::new(&path)) {
                stale_items.push((id, path, updated_at));
            }
        }

        // Phase 3 (short writer lock): delete only confirmed stale rows whose `updated_at` has not advanced.
        self.delete_confirmed_stale_media(&stale_items)
    }

    /// Like `batch_sync_folder`, but callers can disable ghost pruning when directory traversal
    /// was incomplete (permission/IO errors) so unseen-but-existing media is never deleted.
    #[cfg(test)]
    pub fn batch_sync_folder_with_prune(
        &self,
        folder_root: &str,
        items: &[MediaItem],
        allow_prune_ghosts: bool,
    ) -> rusqlite::Result<(usize, usize)> {
        self.batch_sync_folder_with_prune_with_exists(folder_root, items, allow_prune_ghosts, |p| {
            p.exists()
        })
    }

    #[cfg(test)]
    fn batch_sync_folder_with_prune_with_exists<F>(
        &self,
        folder_root: &str,
        items: &[MediaItem],
        allow_prune_ghosts: bool,
        mut path_exists: F,
    ) -> rusqlite::Result<(usize, usize)>
    where
        F: FnMut(&Path) -> bool,
    {
        let norm_root = folder_root.trim().trim_end_matches('/');
        if is_forbidden_scan_root(norm_root) {
            eprintln!("[luma-hub] Refusing to sync forbidden or empty scan root: '{folder_root}'");
            return Ok((0, 0));
        }

        // Phase 1 (short writer lock): upsert discovered items and snapshot unseen prune candidates
        // with their `updated_at` timestamps, then commit and release `lock_conn` BEFORE any disk I/O.
        let (total_candidates, unseen_candidates) = {
            let mut conn = self.lock_conn();
            let tx = conn.transaction()?;
            let seen = Self::upsert_media_items_tx(&tx, norm_root, items)?;

            let mut total_candidates = 0usize;
            let mut unseen_candidates: Vec<(i64, String, String)> = Vec::new();
            if allow_prune_ghosts {
                // Prune deleted / moved ghost files under this folder_root AND any previously scanned
                // subdirectories using index-backed binary range `path >= "{norm}/" AND path < "{norm}0"`.
                let (prefix_lo, prefix_hi) = path_prefix_range(norm_root);
                let mut q = tx.prepare(
                    "SELECT id, path, updated_at FROM media_items WHERE folder_root = ?1 OR (path >= ?2 AND path < ?3)",
                )?;
                let rows = q.query_map(params![norm_root, prefix_lo, prefix_hi], |r| {
                    Ok((
                        r.get::<_, i64>(0)?,
                        r.get::<_, String>(1)?,
                        r.get::<_, String>(2)?,
                    ))
                })?;
                for row in rows {
                    let (id, path, updated_at) = row?;
                    total_candidates += 1;
                    if !seen.contains(&path) {
                        unseen_candidates.push((id, path, updated_at));
                    }
                }
            }

            tx.commit()?;
            self.refresh_cached_item_count_with(&conn);
            (total_candidates, unseen_candidates)
        };

        // Phase 2 (off-lock): run BE-01 anti-wipe guard and check filesystem existence without holding `lock_conn`.
        if !allow_prune_ghosts || total_candidates == 0 {
            return Ok((items.len(), 0));
        }

        // Anti-wipe guard (BE-01): refuse to wipe a previously populated library whenever 0 supported
        // media files are discovered — whether the root is unmounted/missing, completely empty, or
        // contains only non-media files (e.g. README.txt, .nomedia) or empty nested mountpoints.
        if items.is_empty() && total_candidates > 0 {
            eprintln!(
                "[luma-hub] Refusing to prune {} items from {} when 0 supported media files were discovered (preserving library and user state)",
                total_candidates, norm_root
            );
            return Ok((0, 0));
        }

        let claimed_backing: HashSet<&str> = items
            .iter()
            .filter(|i| !i.backing_path.is_empty())
            .map(|i| i.backing_path.as_str())
            .collect();
        let mut stale_items: Vec<(i64, String, String)> = Vec::new();
        for (id, path, updated_at) in unseen_candidates {
            if claimed_backing.contains(path.as_str()) || !path_exists(Path::new(&path)) {
                stale_items.push((id, path, updated_at));
            }
        }

        // Phase 3 (short writer lock): delete only confirmed stale rows whose `updated_at`
        // has not advanced since Phase 1, and clean up orphaned subtitle rows for deleted items.
        let pruned = self.delete_confirmed_stale_media(&stale_items)?;
        Ok((items.len(), pruned))
    }

    /// Counts indexed media items rooted under `folder_root` (including nested subdirectories).
    pub fn count_media_under_folder(&self, folder_root: &str) -> rusqlite::Result<usize> {
        let norm_root = folder_root.trim_end_matches('/');
        if norm_root.is_empty() {
            return Ok(0);
        }
        let (prefix_lo, prefix_hi) = path_prefix_range(norm_root);
        let conn = self.lock_reader();
        let count: i64 = conn.query_row(
            "SELECT COUNT(*) FROM media_items WHERE folder_root = ?1 OR (path >= ?2 AND path < ?3)",
            params![norm_root, prefix_lo, prefix_hi],
            |r| r.get(0),
        )?;
        Ok(usize::try_from(count.max(0)).unwrap_or(0))
    }

    /// Returns paths among `candidates` whose DB row still lacks probed duration (<= 0.5s)
    /// or lacks an ambient accent_color while having artwork, skipping already-enriched rows.
    pub fn paths_missing_duration(&self, candidates: &[String]) -> HashSet<String> {
        let mut missing = HashSet::new();
        if candidates.is_empty() {
            return missing;
        }
        let conn = self.lock_reader();
        if let Ok(mut stmt) = conn.prepare_cached(
            "SELECT duration_sec, accent_color, poster_path, backdrop_path, enrichment_done FROM media_items WHERE path = ?1",
        ) {
            for p in candidates {
                let row: (f64, String, String, String, i64) = stmt
                    .query_row(params![p], |r| {
                        Ok((
                            r.get::<_, f64>(0).unwrap_or(0.0),
                            r.get::<_, String>(1).unwrap_or_default(),
                            r.get::<_, String>(2).unwrap_or_default(),
                            r.get::<_, String>(3).unwrap_or_default(),
                            r.get::<_, i64>(4).unwrap_or(0),
                        ))
                    })
                    .unwrap_or((0.0, String::new(), String::new(), String::new(), 0));
                if row.4 != 0 {
                    continue;
                }
                let has_art = !row.2.is_empty() || !row.3.is_empty();
                if row.0 <= 0.5 || (has_art && row.1.is_empty()) {
                    missing.insert(p.clone());
                }
            }
        }
        missing
    }

    pub fn list_local_paths_missing_artwork(&self, limit: usize) -> Vec<String> {
        let conn = self.lock_reader();
        let mut out = Vec::new();
        if let Ok(mut stmt) = conn.prepare(
            "SELECT path FROM media_items \
             WHERE folder_root != '__remote__' AND source_id = 0 AND enrichment_done = 0 \
             AND (poster_path = '' OR backdrop_path = '' OR badges_json = '[]' OR accent_color = '' OR size_bytes <= 0) \
             ORDER BY updated_at DESC LIMIT ?1",
        ) && let Ok(rows) = stmt.query_map(params![limit as i64], |r| r.get::<_, String>(0))
        {
            for p in rows.flatten() {
                if !p.starts_with("http://") && !p.starts_with("https://") && Path::new(&p).is_file() {
                    out.push(p);
                }
            }
        }
        out
    }

    pub fn needs_media_enrichment(&self, path: &str) -> bool {
        if path.is_empty() {
            return false;
        }
        let clean = redact_url_credentials(path);
        let conn = self.lock_reader();
        let row: (String, String, String, String, f64, i64, i64) = conn
            .query_row(
                "SELECT poster_path, backdrop_path, badges_json, accent_color, duration_sec, size_bytes, enrichment_done FROM media_items WHERE path = ?1",
                params![&clean],
                |r| {
                    Ok((
                        r.get::<_, String>(0).unwrap_or_default(),
                        r.get::<_, String>(1).unwrap_or_default(),
                        r.get::<_, String>(2).unwrap_or_default(),
                        r.get::<_, String>(3).unwrap_or_default(),
                        r.get::<_, f64>(4).unwrap_or(0.0),
                        r.get::<_, i64>(5).unwrap_or(0),
                        r.get::<_, i64>(6).unwrap_or(0),
                    ))
                },
            )
            .unwrap_or_default();
        // Once enrichment has completed for this file version (e.g. coverless FLAC or unreadable codec),
        // NEVER re-spawn ffprobe/ffmpeg every 5 seconds on progress saves!
        if row.6 != 0 {
            let poster_gone = !row.0.is_empty() && !Path::new(&row.0).is_file();
            return poster_gone;
        }
        let poster_ok = !row.0.is_empty() && Path::new(&row.0).is_file();
        let backdrop_ok = !row.1.is_empty() && Path::new(&row.1).is_file();
        !poster_ok
            || !backdrop_ok
            || row.2.is_empty()
            || row.2 == "[]"
            || row.3.is_empty()
            || row.4 <= 0.5
            || row.5 <= 0
    }

    pub fn mark_enrichment_done(&self, path: &str) -> rusqlite::Result<()> {
        let clean = redact_url_credentials(path);
        if clean.is_empty() {
            return Ok(());
        }
        let conn = self.lock_conn();
        conn.execute(
            "UPDATE media_items SET enrichment_done = 1 WHERE path = ?1",
            params![&clean],
        )?;
        Ok(())
    }

    pub fn set_custom_still(
        &self,
        path: &str,
        still_path: &str,
        accent_color: Option<&str>,
    ) -> rusqlite::Result<()> {
        let clean = redact_url_credentials(path);
        if clean.is_empty() || still_path.is_empty() {
            return Ok(());
        }
        let ac_str = accent_color.unwrap_or("");
        let hue = oklab_spectrum_key(ac_str);
        // Fast path: update existing row under a short writer lock with zero filesystem syscalls.
        let affected = {
            let conn = self.lock_conn();
            conn.execute(
                "UPDATE media_items SET poster_path = ?2, backdrop_path = ?2, accent_color = CASE WHEN ?3 != '' THEN ?3 ELSE accent_color END, oklab_hue = CASE WHEN ?3 != '' THEN ?4 ELSE oklab_hue END WHERE path = ?1",
                params![&clean, still_path, ac_str, hue],
            )?
        };
        if affected > 0 {
            return Ok(());
        }

        // Unscanned local file path: run filesystem checks off-lock before re-acquiring `lock_conn`.
        if !Path::new(&clean).is_file() {
            return Ok(());
        }
        let title = Path::new(&clean)
            .file_stem()
            .and_then(|s| s.to_str())
            .unwrap_or(&clean);
        let ext = Path::new(&clean)
            .extension()
            .and_then(|s| s.to_str())
            .unwrap_or("mkv")
            .to_ascii_lowercase();
        let fname = Path::new(&clean)
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or("")
            .to_string();
        let size_bytes = std::fs::metadata(&clean)
            .map(|m| m.len() as i64)
            .unwrap_or(0);
        let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();

        let conn = self.lock_conn();
        conn.execute(
            r#"
            INSERT INTO media_items (path, title, container, badges_json, size_bytes, folder_root, poster_path, backdrop_path, accent_color, oklab_hue, source_id, is_extra, file_name, updated_at)
            VALUES (?1, ?2, ?3, '[]', ?4, '', ?5, ?5, ?6, ?9, 0, 0, ?7, ?8)
            ON CONFLICT(path) DO UPDATE SET
                poster_path = excluded.poster_path,
                backdrop_path = excluded.backdrop_path,
                accent_color = CASE WHEN excluded.accent_color != '' THEN excluded.accent_color ELSE media_items.accent_color END,
                oklab_hue = CASE WHEN excluded.accent_color != '' THEN excluded.oklab_hue ELSE media_items.oklab_hue END
            "#,
            params![&clean, title, ext, size_bytes, still_path, ac_str, fname, now, hue],
        )?;
        Ok(())
    }

    /// Lightweight batch lookup of artwork/metadata fields by path (P2-01):
    /// lets clients patch newly generated thumbnails in-place without collapsing paged scroll windows!
    pub fn get_artwork_by_paths(&self, paths: &[String]) -> rusqlite::Result<Vec<ArtworkPatch>> {
        if paths.is_empty() {
            return Ok(Vec::new());
        }
        let conn = self.lock_reader();
        let mut out = Vec::with_capacity(paths.len().min(4000));
        for chunk in paths.chunks(400) {
            let placeholders = std::iter::repeat_n("?", chunk.len())
                .collect::<Vec<_>>()
                .join(",");
            let sql = format!(
                "SELECT path, poster_path, backdrop_path, clearlogo_path, accent_color, badges_json, duration_sec \
                 FROM media_items WHERE path IN ({placeholders})"
            );
            let mut stmt = conn.prepare(&sql)?;
            let params_vec: Vec<&dyn rusqlite::ToSql> =
                chunk.iter().map(|p| p as &dyn rusqlite::ToSql).collect();
            let rows = stmt.query_map(params_vec.as_slice(), |row| {
                let badges_json: String = row.get(5)?;
                let badges: Vec<String> = serde_json::from_str(&badges_json).unwrap_or_default();
                Ok(ArtworkPatch {
                    path: row.get(0)?,
                    poster_path: row.get(1)?,
                    backdrop_path: row.get(2)?,
                    clearlogo_path: row.get(3)?,
                    accent_color: row.get(4)?,
                    badges,
                    duration_sec: row.get(6)?,
                })
            })?;
            for row in rows {
                out.push(row?);
            }
        }
        Ok(out)
    }

    pub fn update_probed_metadata(
        &self,
        path: &str,
        poster_path: Option<&str>,
        duration_sec: Option<f64>,
        probed_badges: &[String],
        accent_color: Option<&str>,
    ) -> rusqlite::Result<()> {
        let clean = redact_url_credentials(path);
        if clean.is_empty() {
            return Ok(());
        }
        // Read file size and mtime off-lock before acquiring `lock_conn`.
        let file_meta = if Path::new(&clean).is_file() {
            std::fs::metadata(&clean).ok().map(|meta| {
                let mtime_sec = meta
                    .modified()
                    .ok()
                    .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
                    .map(|d| d.as_secs() as i64)
                    .unwrap_or(0);
                (meta.len() as i64, mtime_sec)
            })
        } else {
            None
        };
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        if let Some(pp) = poster_path.filter(|s| !s.is_empty()) {
            tx.execute(
                "UPDATE media_items SET poster_path = CASE WHEN poster_path = '' OR poster_path IS NULL THEN ?2 ELSE poster_path END, backdrop_path = CASE WHEN backdrop_path = '' OR backdrop_path IS NULL THEN ?2 ELSE backdrop_path END WHERE path = ?1",
                params![&clean, pp],
            )?;
        }
        if let Some((size_bytes, mtime_sec)) = file_meta {
            let _ = tx.execute(
                "UPDATE media_items SET size_bytes = CASE WHEN size_bytes <= 0 THEN ?2 ELSE size_bytes END, mtime_sec = CASE WHEN mtime_sec <= 0 THEN ?3 ELSE mtime_sec END WHERE path = ?1",
                params![&clean, size_bytes, mtime_sec],
            );
        }
        // Clean legacy raw-extension titles (e.g. "Chou Kaguya-hime!.mkv" -> "Chou Kaguya-hime!")
        if let (Some(ext), Some(stem)) = (
            Path::new(&clean).extension().and_then(|s| s.to_str()),
            Path::new(&clean).file_stem().and_then(|s| s.to_str()),
        ) && !ext.is_empty()
            && !stem.is_empty()
        {
            let raw_name = format!("{stem}.{ext}");
            let _ = tx.execute(
                "UPDATE media_items SET title = ?2 WHERE path = ?1 AND title = ?3",
                params![&clean, stem, raw_name],
            );
        }
        if let Some(ac) = accent_color.filter(|s| !s.is_empty()) {
            let hue = oklab_spectrum_key(ac);
            tx.execute(
                "UPDATE media_items SET accent_color = ?2, oklab_hue = ?3 WHERE path = ?1",
                params![&clean, ac, hue],
            )?;
        }
        if let Some(dur) = duration_sec.filter(|d| d.is_finite() && *d > 0.5) {
            tx.execute(
                "UPDATE media_items SET duration_sec = CASE WHEN duration_sec <= 0.5 THEN ?2 ELSE duration_sec END WHERE path = ?1",
                params![&clean, dur],
            )?;
        }
        if !probed_badges.is_empty() {
            let existing_json: String = tx
                .query_row(
                    "SELECT badges_json FROM media_items WHERE path = ?1",
                    params![&clean],
                    |r| r.get(0),
                )
                .unwrap_or_else(|_| "[]".into());
            let mut merged: Vec<String> = serde_json::from_str(&existing_json).unwrap_or_default();
            // Resolve conflicts by category whenever ffprobe discovered true stream properties:
            // never keep contradictory filename-guessed badges (e.g. HEVC + AVC on the same file)!
            if probed_badges.iter().any(|b| is_res_badge(b)) {
                merged.retain(|x| !is_res_badge(x));
            }
            if probed_badges.iter().any(|b| is_video_codec_badge(b)) {
                merged.retain(|x| !is_video_codec_badge(x));
            }
            if probed_badges.iter().any(|b| is_audio_codec_badge(b)) {
                merged.retain(|x| !is_audio_codec_badge(x));
            }
            if probed_badges.iter().any(|b| is_bitdepth_badge(b)) {
                merged.retain(|x| !is_bitdepth_badge(x));
            }
            for b in probed_badges {
                if !merged.iter().any(|x| x.eq_ignore_ascii_case(b)) {
                    merged.push(b.clone());
                }
            }
            if let Ok(new_json) = serde_json::to_string(&merged)
                && new_json != existing_json
            {
                let spec_flags = compute_spec_flags(&merged);
                let is_uhd_hdr = compute_is_uhd_hdr(spec_flags);
                tx.execute(
                    "UPDATE media_items SET badges_json = ?2, spec_flags = ?3, is_uhd_hdr = ?4 WHERE path = ?1",
                    params![&clean, new_json, spec_flags, is_uhd_hdr],
                )?;
            }
        }
        tx.execute(
            "UPDATE media_items SET enrichment_done = 1 WHERE path = ?1",
            params![&clean],
        )?;
        tx.commit()?;
        Ok(())
    }

    pub fn prune_orphan_thumbnails(&self, thumb_dir: &Path) -> rusqlite::Result<usize> {
        if !thumb_dir.is_dir() {
            return Ok(0);
        }
        // Snapshot active artwork paths under a short read lock, then release the lock BEFORE doing disk I/O!
        let active: HashSet<String> = {
            let conn = self.lock_reader();
            let mut set = HashSet::new();
            let mut stmt = conn.prepare(
                "SELECT poster_path FROM media_items WHERE poster_path != '' \
                 UNION SELECT backdrop_path FROM media_items WHERE backdrop_path != '' \
                 UNION SELECT still_path FROM tickets WHERE still_path != '' \
                 UNION SELECT image_path FROM scrapbook_frames WHERE image_path != ''",
            )?;
            let rows = stmt.query_map([], |r| r.get::<_, String>(0))?;
            for p in rows {
                set.insert(p?);
            }
            set
        };
        let now = SystemTime::now();
        let mut removed = 0usize;
        if let Ok(rd) = std::fs::read_dir(thumb_dir) {
            for ent in rd.flatten() {
                let p = ent.path();
                if !p.is_file() {
                    continue;
                }
                let fname = ent.file_name().to_string_lossy().to_string();
                // Skip in-flight atomic temp files or freshly written artwork (< 60s grace window)
                if fname.contains(".tmp.") || fname.contains(".cover.") {
                    continue;
                }
                if let Ok(meta) = ent.metadata()
                    && let Ok(mt) = meta.modified()
                    && now.duration_since(mt).unwrap_or(Duration::ZERO) < Duration::from_secs(60)
                {
                    continue;
                }
                let s = p.to_string_lossy().to_string();
                if !active.contains(&s) && std::fs::remove_file(&p).is_ok() {
                    removed += 1;
                }
            }
        }
        removed +=
            crate::scanner::prune_scrub_cache_dir(&thumb_dir.join("scrub"), 100 * 1024 * 1024, 300);
        removed +=
            crate::scanner::prune_scrub_cache_dir(&thumb_dir.join("forge"), 120 * 1024 * 1024, 180);
        removed += crate::scanner::prune_scrub_cache_dir(
            &thumb_dir.join("ticket_audio"),
            40 * 1024 * 1024,
            32,
        );
        Ok(removed)
    }

    fn build_media_query_parts(
        &self,
        opts: MediaQueryOpts<'_>,
    ) -> (String, String, Vec<String>, bool) {
        let MediaQueryOpts {
            query,
            filter,
            folder,
            after_id,
            force_like_fallback,
        } = opts;
        let mut from_join = String::from("FROM media_items m");
        let mut where_clauses: Vec<String> = Vec::new();
        let mut bind_vals: Vec<String> = Vec::new();
        let mut used_fts = false;

        // Isolate ephemeral remote stream playback records from polluting local library wall & Hero!
        // Remote items remain visible in History (`list_history`) and Favorites (`filter == "favorites"`).
        if filter != Some("favorites") {
            where_clauses.push("m.folder_root != '__remote__'".into());
        }

        if let Some(q) = query.map(str::trim).filter(|s| !s.is_empty()) {
            // Split on whitespace for trigram/LIKE tokens, and on non-alphanumeric for legacy unicode61 FTS5.
            let fts_tokens: Vec<String> = q
                .split(|c: char| !c.is_alphanumeric())
                .filter(|w| !w.is_empty())
                .map(|w| format!("\"{w}\"*"))
                .collect();

            let raw_tokens: Vec<String> = q
                .split_whitespace()
                .map(|w| w.replace('"', ""))
                .filter(|w| !w.is_empty())
                .collect();
            let long_tokens: Vec<&String> = raw_tokens
                .iter()
                .filter(|w| w.chars().count() >= 3)
                .collect();
            let short_tokens: Vec<&String> = raw_tokens
                .iter()
                .filter(|w| w.chars().count() < 3)
                .collect();

            // Hybrid trigram + short-token LIKE strategy (P1-01):
            // - When trigram FTS5 is available and at least one token has >= 3 chars, anchor on
            //   media_fts_trigram (O(log N) exact substring match for BOTH ASCII and CJK: "nter",
            //   "ste", "kaguya", "Spider-Man", "S03E09", "超时空") and filter any remaining 1-2 char
            //   tokens (e.g. "4K", "地球") via LIKE on the tiny FTS candidate set.
            // - When all tokens are 1-2 chars (e.g. "ar", "地球"), use multi-token LIKE directly
            //   so mid-word substrings are never masked by prefix-only unicode61 hits.
            if !force_like_fallback && self.has_trigram_fts && !long_tokens.is_empty() {
                from_join.push_str(" INNER JOIN media_fts_trigram ft ON ft.rowid = m.id");
                where_clauses.push("media_fts_trigram MATCH ?".into());
                let tri_expr: Vec<String> =
                    long_tokens.iter().map(|w| format!("\"{w}\"")).collect();
                bind_vals.push(tri_expr.join(" AND "));
                for tok in short_tokens {
                    let like = format!("%{}%", escape_like(tok));
                    where_clauses.push(
                        "(m.title LIKE ? ESCAPE '\\' OR m.file_name LIKE ? ESCAPE '\\' OR m.badges_json LIKE ? ESCAPE '\\' OR m.season_episode LIKE ? ESCAPE '\\')".into(),
                    );
                    bind_vals.push(like.clone());
                    bind_vals.push(like.clone());
                    bind_vals.push(like.clone());
                    bind_vals.push(like);
                }
                used_fts = true;
            } else if !force_like_fallback
                && !self.has_trigram_fts
                && !fts_tokens.is_empty()
                && short_tokens.is_empty()
            {
                from_join.push_str(" INNER JOIN media_fts f ON f.rowid = m.id");
                where_clauses.push("media_fts MATCH ?".into());
                bind_vals.push(fts_tokens.join(" AND "));
                used_fts = true;
            } else {
                // Multi-token AND LIKE fallback on title/file_name/badges/season_episode (NOT full parent path!)
                let like_tokens: Vec<&str> =
                    q.split_whitespace().filter(|w| !w.is_empty()).collect();
                for tok in like_tokens {
                    let like = format!("%{}%", escape_like(tok));
                    where_clauses.push(
                        "(m.title LIKE ? ESCAPE '\\' OR m.file_name LIKE ? ESCAPE '\\' OR m.badges_json LIKE ? ESCAPE '\\' OR m.season_episode LIKE ? ESCAPE '\\')".into(),
                    );
                    bind_vals.push(like.clone());
                    bind_vals.push(like.clone());
                    bind_vals.push(like.clone());
                    bind_vals.push(like);
                }
            }
        }

        if let Some(f) = folder.map(str::trim).filter(|s| !s.is_empty()) {
            let norm = f.trim_end_matches('/');
            let (lo, hi) = path_prefix_range(norm);
            where_clauses.push("(m.folder_root = ? OR (m.path >= ? AND m.path < ?))".into());
            bind_vals.push(norm.to_string());
            bind_vals.push(lo);
            bind_vals.push(hi);
        }

        match filter.unwrap_or("all") {
            // Indexed boolean column lookup (idx_media_uhd_hdr) — zero bitmask full-table scan!
            "4k" => where_clauses.push("m.is_uhd_hdr = 1".into()),
            "series" => where_clauses
                .push("(m.season_episode IS NOT NULL AND m.season_episode != '')".into()),
            "favorites" => where_clauses.push("m.is_favorite = 1".into()),
            "unwatched" => where_clauses.push("m.is_watched = 0".into()),
            "extras" => where_clauses.push("m.is_extra = 1".into()),
            _ => {}
        }

        if let Some(aid) = after_id.filter(|&v| v > 0) {
            where_clauses.push(format!("m.id > {aid}"));
        }

        let where_sql = if where_clauses.is_empty() {
            String::new()
        } else {
            format!(" WHERE {}", where_clauses.join(" AND "))
        };
        (from_join, where_sql, bind_vals, used_fts)
    }

    fn build_media_query(
        &self,
        opts: MediaQueryOpts<'_>,
        limit: usize,
        offset: usize,
    ) -> (String, String, Vec<String>, bool) {
        let MediaQueryOpts {
            after_id,
            force_like_fallback,
            ..
        } = opts;
        let (from_join, where_sql, bind_vals, used_fts) = self.build_media_query_parts(opts);
        let eff_limit = limit.min(MAX_LIBRARY_PAGE_LIMIT);
        // Fetch one extra row as a cheap exact "has more" probe (fixes false hasMore on exact-tail pages).
        let probe_limit = eff_limit + 1;
        let order_clause = if after_id.is_some_and(|v| v > 0) {
            format!(" ORDER BY m.id ASC LIMIT {probe_limit}")
        } else {
            format!(
                " ORDER BY m.is_extra ASC, m.updated_at DESC, m.size_bytes DESC, m.id ASC LIMIT {probe_limit} OFFSET {offset}"
            )
        };
        let select_sql =
            format!("SELECT {MEDIA_SELECT_COLUMNS} {from_join}{where_sql}{order_clause}");
        // Count total across the full filtered set (excluding keyset `after_id` cursor)
        let count_sql = if after_id.is_some_and(|v| v > 0) {
            let (cf, cw, _, _) = self.build_media_query_parts(MediaQueryOpts {
                query: opts.query,
                filter: opts.filter,
                folder: opts.folder,
                after_id: None,
                force_like_fallback,
            });
            format!("SELECT COUNT(*) {cf}{cw}")
        } else {
            format!("SELECT COUNT(*) {from_join}{where_sql}")
        };
        (select_sql, count_sql, bind_vals, used_fts)
    }

    pub fn list_media_page(
        &self,
        query: Option<&str>,
        filter: Option<&str>,
        folder: Option<&str>,
        limit: usize,
        offset: usize,
        after_id: Option<i64>,
    ) -> rusqlite::Result<(Vec<MediaItem>, i64, bool)> {
        let conn = self.lock_reader();
        let opts = MediaQueryOpts {
            query,
            filter,
            folder,
            after_id,
            force_like_fallback: false,
        };
        if limit == 0 {
            let (_, count_sql, bind_vals, used_fts) = self.build_media_query(opts, 0, 0);
            let params_refs: Vec<&dyn rusqlite::ToSql> = bind_vals
                .iter()
                .map(|s| s as &dyn rusqlite::ToSql)
                .collect();
            let mut total: i64 =
                conn.query_row(&count_sql, params_refs.as_slice(), |r| r.get(0))?;
            if total == 0 && used_fts && self.should_fallback_to_like(query) {
                let (_, fb_count_sql, fb_vals, _) = self.build_media_query(
                    MediaQueryOpts {
                        force_like_fallback: true,
                        ..opts
                    },
                    0,
                    0,
                );
                let fb_refs: Vec<&dyn rusqlite::ToSql> =
                    fb_vals.iter().map(|s| s as &dyn rusqlite::ToSql).collect();
                total = conn.query_row(&fb_count_sql, fb_refs.as_slice(), |r| r.get(0))?;
            }
            return Ok((Vec::new(), total, total > 0));
        }

        let eff_limit = limit.min(MAX_LIBRARY_PAGE_LIMIT);
        let (sql, count_sql, bind_vals, used_fts) = self.build_media_query(opts, eff_limit, offset);
        let params_refs: Vec<&dyn rusqlite::ToSql> = bind_vals
            .iter()
            .map(|s| s as &dyn rusqlite::ToSql)
            .collect();
        let mut stmt = conn.prepare(&sql)?;
        let mut items: Vec<MediaItem> = stmt
            .query_map(params_refs.as_slice(), Self::map_media_row)?
            .collect::<rusqlite::Result<Vec<_>>>()?;

        // Fall back to multi-token LIKE only when FTS tokenization could miss punctuation or non-trigram substrings
        if items.is_empty() && used_fts && self.should_fallback_to_like(query) {
            let (fb_sql, fb_count_sql, fb_vals, _) = self.build_media_query(
                MediaQueryOpts {
                    force_like_fallback: true,
                    ..opts
                },
                eff_limit,
                offset,
            );
            let fb_refs: Vec<&dyn rusqlite::ToSql> =
                fb_vals.iter().map(|s| s as &dyn rusqlite::ToSql).collect();
            let mut fb_stmt = conn.prepare(&fb_sql)?;
            let mut fb_items = fb_stmt
                .query_map(fb_refs.as_slice(), Self::map_media_row)?
                .collect::<rusqlite::Result<Vec<_>>>()?;
            let total: i64 = conn.query_row(&fb_count_sql, fb_refs.as_slice(), |r| r.get(0))?;
            let has_more = fb_items.len() > eff_limit;
            fb_items.truncate(eff_limit);
            return Ok((fb_items, total, has_more));
        }

        let total: i64 = conn.query_row(&count_sql, params_refs.as_slice(), |r| r.get(0))?;
        let has_more = items.len() > eff_limit;
        items.truncate(eff_limit);
        Ok((items, total, has_more))
    }

    pub fn get_media_by_path(&self, path: &str) -> rusqlite::Result<Option<MediaItem>> {
        let clean = redact_url_credentials(path);
        if clean.is_empty() {
            return Ok(None);
        }
        let conn = self.lock_reader();
        let sql =
            format!("SELECT {MEDIA_SELECT_COLUMNS} FROM media_items m WHERE m.path = ?1 LIMIT 1");
        let mut stmt = conn.prepare(&sql)?;
        let mut rows = stmt.query_map(params![clean], Self::map_media_row)?;
        match rows.next() {
            Some(row) => Ok(Some(row?)),
            None => Ok(None),
        }
    }

    pub fn list_media(
        &self,
        query: Option<&str>,
        filter: Option<&str>,
        folder: Option<&str>,
        limit: usize,
        offset: usize,
    ) -> rusqlite::Result<Vec<MediaItem>> {
        let (items, _, _) = self.list_media_page(query, filter, folder, limit, offset, None)?;
        Ok(items)
    }

    /// Scans ALL local media items with a valid `accent_color` (no 1000-row cap!)
    /// so perceptual Oklab color similarity NEVER misses exact matches in large libraries.
    #[allow(dead_code)]
    pub fn list_media_with_accent(&self) -> rusqlite::Result<Vec<MediaItem>> {
        let conn = self.lock_reader();
        let sql = format!(
            "SELECT {MEDIA_SELECT_COLUMNS} \
             FROM media_items m \
             WHERE m.folder_root != '__remote__' AND m.accent_color LIKE '#______%' \
             ORDER BY m.is_extra ASC, m.id DESC"
        );
        let mut stmt = conn.prepare(&sql)?;
        let rows = stmt.query_map([], Self::map_media_row)?;
        rows.collect::<rusqlite::Result<Vec<_>>>()
    }

    /// Streams narrow `(id, path, accent_color)` tuples for local accented items
    /// directly from `idx_media_accent_candidates` in `is_extra ASC, id DESC` order
    /// without hydrating wide rows or parsing JSON columns.
    pub fn for_each_accent_candidate<F>(&self, mut visit: F) -> rusqlite::Result<()>
    where
        F: FnMut(i64, &str, &str),
    {
        let conn = self.lock_reader();
        let mut stmt = conn.prepare_cached(
            "SELECT id, path, accent_color \
             FROM media_items \
             WHERE folder_root != '__remote__' AND accent_color != '' AND accent_color LIKE '#______%' \
             ORDER BY is_extra ASC, id DESC",
        )?;
        let mut rows = stmt.query([])?;
        while let Some(row) = rows.next()? {
            let id: i64 = row.get(0)?;
            let path = row.get_ref(1)?.as_str().map_err(|e| {
                rusqlite::Error::FromSqlConversionFailure(
                    1,
                    rusqlite::types::Type::Text,
                    Box::new(e),
                )
            })?;
            let accent = row.get_ref(2)?.as_str().map_err(|e| {
                rusqlite::Error::FromSqlConversionFailure(
                    2,
                    rusqlite::types::Type::Text,
                    Box::new(e),
                )
            })?;
            visit(id, path, accent);
        }
        Ok(())
    }

    /// Narrow projection of local accented items (`id`, `path`, `accent_color`)
    /// avoiding `map_media_row` and its JSON parses on discarded rows.
    #[allow(dead_code)]
    pub fn list_accent_candidates(&self) -> rusqlite::Result<Vec<AccentCandidate>> {
        let mut out = Vec::new();
        self.for_each_accent_candidate(|id, path, accent_color| {
            out.push(AccentCandidate {
                id,
                path: path.to_string(),
                accent_color: accent_color.to_string(),
            });
        })?;
        Ok(out)
    }

    /// Hydrates full `MediaItem` records for the given primary-key `ids` via `map_media_row`
    /// and restores the exact order of `ids`.
    pub fn hydrate_media_by_ids(&self, ids: &[i64]) -> rusqlite::Result<Vec<MediaItem>> {
        if ids.is_empty() {
            return Ok(Vec::new());
        }
        let conn = self.lock_reader();
        let mut by_id: HashMap<i64, MediaItem> = HashMap::with_capacity(ids.len());
        for chunk in ids.chunks(500) {
            let placeholders = vec!["?"; chunk.len()].join(", ");
            let sql = format!(
                "SELECT {MEDIA_SELECT_COLUMNS} \
                 FROM media_items m \
                 WHERE m.id IN ({placeholders})"
            );
            let mut stmt = conn.prepare(&sql)?;
            let rows = stmt.query_map(
                rusqlite::params_from_iter(chunk.iter()),
                Self::map_media_row,
            )?;
            for item in rows {
                let item = item?;
                by_id.insert(item.id, item);
            }
        }
        let mut ordered = Vec::with_capacity(ids.len());
        for id in ids {
            if let Some(item) = by_id.remove(id) {
                ordered.push(item);
            }
        }
        Ok(ordered)
    }

    pub fn get_media_accent_by_path(&self, path: &str) -> Option<String> {
        let clean = redact_url_credentials(path);
        if clean.is_empty() {
            return None;
        }
        let conn = self.lock_reader();
        conn.query_row(
            "SELECT accent_color FROM media_items WHERE path = ?1",
            params![&clean],
            |r| r.get::<_, String>(0),
        )
        .ok()
        .filter(|s| s.starts_with('#') && s.len() >= 7)
    }

    pub fn clear_deleted_thumb_refs(
        &self,
        deleted_paths: &HashSet<String>,
    ) -> rusqlite::Result<()> {
        if deleted_paths.is_empty() {
            return Ok(());
        }
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        {
            let mut stmt_p = tx.prepare_cached(
                "UPDATE media_items SET poster_path = '', enrichment_done = 0 WHERE poster_path = ?1",
            )?;
            let mut stmt_b = tx.prepare_cached(
                "UPDATE media_items SET backdrop_path = '' WHERE backdrop_path = ?1",
            )?;
            for p in deleted_paths {
                let _ = stmt_p.execute(params![p]);
                let _ = stmt_b.execute(params![p]);
            }
        }
        tx.commit()?;
        Ok(())
    }

    #[cfg(test)]
    pub fn explain_search_plan(&self, query: &str) -> rusqlite::Result<Vec<String>> {
        let conn = self.lock_reader();
        let (sql, _, bind_vals, _) = self.build_media_query(
            MediaQueryOpts {
                query: Some(query),
                filter: None,
                folder: None,
                after_id: None,
                force_like_fallback: false,
            },
            50,
            0,
        );
        let explain = format!("EXPLAIN QUERY PLAN {sql}");
        let mut stmt = conn.prepare(&explain)?;
        let params_refs: Vec<&dyn rusqlite::ToSql> = bind_vals
            .iter()
            .map(|s| s as &dyn rusqlite::ToSql)
            .collect();
        let rows = stmt.query_map(params_refs.as_slice(), |r| r.get::<_, String>(3))?;
        rows.collect::<rusqlite::Result<Vec<_>>>()
    }

    pub fn delete_media(&self, path: &str) -> rusqlite::Result<()> {
        let clean = redact_url_credentials(path);
        if clean.is_empty() {
            return Ok(());
        }
        let conn = self.lock_conn();
        conn.execute(
            "DELETE FROM media_items WHERE path = ?1 OR backing_path = ?1",
            params![&clean],
        )?;
        self.refresh_cached_item_count_with(&conn);
        Ok(())
    }

    #[cfg(test)]
    pub fn list_history(&self) -> rusqlite::Result<Vec<MediaItem>> {
        self.list_history_paged(500, 0)
    }

    #[cfg(test)]
    pub fn list_history_paged(
        &self,
        limit: usize,
        offset: usize,
    ) -> rusqlite::Result<Vec<MediaItem>> {
        if limit == 0 {
            return Ok(Vec::new());
        }
        let eff_limit = limit.min(MAX_LIBRARY_PAGE_LIMIT) as i64;
        let conn = self.lock_reader();
        let sql = format!(
            "SELECT {MEDIA_SELECT_COLUMNS} \
             FROM media_items m \
             WHERE m.last_played_at IS NOT NULL \
             ORDER BY m.last_played_at DESC LIMIT ?1 OFFSET ?2"
        );
        let mut stmt = conn.prepare(&sql)?;
        let rows = stmt.query_map(params![eff_limit, offset as i64], Self::map_media_row)?;
        rows.collect::<rusqlite::Result<Vec<_>>>()
    }

    pub fn save_progress(
        &self,
        path: &str,
        title: &str,
        position: f64,
        duration: f64,
        source_id: i64,
        completed: bool,
    ) -> rusqlite::Result<()> {
        // Never pollute local movie library with live IPTV / HLS streams or non-finite timestamps!
        let clean_path = redact_url_credentials(path);
        if clean_path.is_empty()
            || !duration.is_finite()
            || !position.is_finite()
            || duration <= 1.0
            || is_live_stream_url(&clean_path)
        {
            return Ok(());
        }

        // Periodic progress saves never auto-mark watched; only real EOF (completed=true)
        // or explicit watched actions flip is_watched. Clamp resume_sec to 0.0 only at
        // completed EOF or within the final 1% AND final 1.0s of playback.
        let finished = completed;
        let near_eof =
            duration > 1.0 && position >= duration * 0.99 && (duration - position) <= 1.0;
        let stored_pos = if finished || near_eof {
            0.0
        } else {
            position.max(0.0)
        };
        let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();

        // Fast path: check IPTV and update existing row under a short writer lock with zero FS syscalls.
        let affected = {
            let conn = self.lock_conn();
            let is_iptv: i64 = conn
                .query_row(
                    "SELECT COUNT(*) FROM iptv_channels WHERE url = ?1 OR url = ?2",
                    params![path, &clean_path],
                    |r| r.get(0),
                )
                .unwrap_or(0);
            if is_iptv > 0 {
                return Ok(());
            }

            conn.execute(
                r#"
            UPDATE media_items
            SET resume_sec = ?2,
                duration_sec = ?3,
                last_played_at = ?4,
                source_id = CASE WHEN ?5 > 0 THEN ?5 ELSE source_id END,
                is_watched = CASE WHEN ?6 = 1 THEN 1 ELSE is_watched END
            WHERE path = ?1
            "#,
                params![
                    &clean_path,
                    stored_pos,
                    duration,
                    &now,
                    source_id,
                    if finished { 1 } else { 0 }
                ],
            )?
        };
        if affected > 0 {
            return Ok(());
        }

        // Unscanned item: inspect local file metadata off-lock before re-acquiring `lock_conn`.
        let ext = Path::new(clean_path.split('?').next().unwrap_or(&clean_path))
            .extension()
            .and_then(|s| s.to_str())
            .unwrap_or("mkv")
            .to_ascii_lowercase();
        let raw_title = if title.is_empty() {
            Path::new(&clean_path)
                .file_stem()
                .and_then(|s| s.to_str())
                .unwrap_or(&clean_path)
        } else {
            title
        };
        // Strip raw file extension (e.g. "Chou Kaguya-hime!.mkv" -> "Chou Kaguya-hime!") for clean Hero & cards
        let ext_suffix = format!(".{ext}");
        let clean_title = if !ext.is_empty()
            && raw_title.to_ascii_lowercase().ends_with(&ext_suffix)
            && raw_title.len() > ext_suffix.len()
        {
            &raw_title[..raw_title.len() - ext_suffix.len()]
        } else {
            raw_title
        };
        let is_remote = source_id > 0
            || clean_path.starts_with("http://")
            || clean_path.starts_with("https://");
        let folder_root = if is_remote { "__remote__" } else { "" };
        let size_bytes = if !is_remote {
            std::fs::metadata(&clean_path)
                .map(|m| m.len() as i64)
                .unwrap_or(0)
        } else {
            0
        };
        let fname = Path::new(clean_path.split('?').next().unwrap_or(&clean_path))
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or("")
            .to_string();

        let conn = self.lock_conn();
        let existed: bool = conn
            .query_row(
                "SELECT 1 FROM media_items WHERE path = ?1 LIMIT 1",
                params![&clean_path],
                |_| Ok(true),
            )
            .unwrap_or(false);
        conn.execute(
            r#"
            INSERT INTO media_items (path, title, container, badges_json, size_bytes, resume_sec, duration_sec, is_watched, last_played_at, folder_root, poster_path, backdrop_path, source_id, is_extra, file_name, updated_at)
            VALUES (?1, ?2, ?3, '[]', ?4, ?5, ?6, ?7, ?8, ?9, '', '', ?10, 0, ?11, ?8)
            ON CONFLICT(path) DO UPDATE SET
                resume_sec = excluded.resume_sec,
                duration_sec = excluded.duration_sec,
                last_played_at = excluded.last_played_at,
                source_id = CASE WHEN excluded.source_id > 0 THEN excluded.source_id ELSE media_items.source_id END,
                is_watched = CASE WHEN excluded.is_watched = 1 THEN 1 ELSE media_items.is_watched END
            "#,
            params![
                &clean_path,
                clean_title,
                ext,
                size_bytes,
                stored_pos,
                duration,
                if finished { 1 } else { 0 },
                &now,
                folder_root,
                source_id,
                fname
            ],
        )?;
        if !existed && !is_remote {
            self.cached_item_count.fetch_add(1, Ordering::Relaxed);
        }
        Ok(())
    }

    pub fn toggle_watched(&self, path: &str) -> rusqlite::Result<bool> {
        let clean = redact_url_credentials(path);
        if clean.is_empty() {
            return Ok(false);
        }
        let conn = self.lock_conn();
        let cur = match conn.query_row(
            "SELECT is_watched FROM media_items WHERE path = ?1",
            params![&clean],
            |r| r.get::<_, i64>(0),
        ) {
            Ok(v) => v,
            Err(rusqlite::Error::QueryReturnedNoRows) => return Ok(false),
            Err(e) => return Err(e),
        };
        let next = if cur == 0 { 1 } else { 0 };
        let affected = conn.execute(
            "UPDATE media_items SET is_watched = ?2 WHERE path = ?1",
            params![&clean, next],
        )?;
        Ok(affected > 0 && next != 0)
    }

    pub fn set_watched_batch(&self, paths: &[String], watched: bool) -> rusqlite::Result<usize> {
        if paths.is_empty() {
            return Ok(0);
        }
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        let val = if watched { 1 } else { 0 };
        let mut updated = 0usize;
        {
            let mut stmt =
                tx.prepare_cached("UPDATE media_items SET is_watched = ?2 WHERE path = ?1")?;
            for path in paths {
                let clean = redact_url_credentials(path);
                if !clean.is_empty() {
                    updated += stmt.execute(params![&clean, val])?;
                }
            }
        }
        tx.commit()?;
        Ok(updated)
    }

    pub fn set_favorite_batch(
        &self,
        paths: &[String],
        favorite: bool,
        source_id: i64,
    ) -> rusqlite::Result<usize> {
        if paths.is_empty() {
            return Ok(0);
        }
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        let val = if favorite { 1 } else { 0 };
        let mut updated = 0usize;
        {
            let mut stmt = tx.prepare_cached(
                "UPDATE media_items SET is_favorite = ?2, source_id = CASE WHEN ?3 > 0 THEN ?3 ELSE source_id END WHERE path = ?1",
            )?;
            for path in paths {
                let clean_path = redact_url_credentials(path);
                if !clean_path.is_empty() {
                    updated += stmt.execute(params![&clean_path, val, source_id])?;
                }
            }
        }
        tx.commit()?;
        Ok(updated)
    }

    pub fn remove_history_item_with_snapshot(
        &self,
        path: &str,
    ) -> rusqlite::Result<Option<HistorySnapshot>> {
        let clean = redact_url_credentials(path);
        if clean.is_empty() {
            return Ok(None);
        }
        let conn = self.lock_conn();
        let snapshot = match conn.query_row(
            "SELECT path, title, last_played_at, resume_sec, duration_sec, is_watched, source_id \
             FROM media_items WHERE path = ?1 AND last_played_at IS NOT NULL",
            params![&clean],
            |r| {
                Ok(HistorySnapshot {
                    path: r.get(0)?,
                    title: r.get(1)?,
                    last_played_at: r.get(2)?,
                    resume_sec: r.get(3)?,
                    duration_sec: r.get(4)?,
                    is_watched: r.get::<_, i64>(5)? != 0,
                    source_id: r.get(6)?,
                })
            },
        ) {
            Ok(snap) => Some(snap),
            Err(rusqlite::Error::QueryReturnedNoRows) => None,
            Err(e) => return Err(e),
        };
        conn.execute(
            "UPDATE media_items SET last_played_at = NULL, resume_sec = 0.0 WHERE path = ?1",
            params![&clean],
        )?;
        Ok(snapshot)
    }

    /// Restores a previously removed history record with its EXACT original `last_played_at`,
    /// `resume_sec`, `duration_sec`, `is_watched`, and `source_id` (P1-09: never overwrites
    /// timestamp with `now` or distorts timeline rank!).
    pub fn restore_history_item(
        &self,
        path: &str,
        last_played_at: &str,
        resume_sec: f64,
        duration_sec: f64,
        is_watched: bool,
        source_id: i64,
    ) -> rusqlite::Result<bool> {
        let clean = redact_url_credentials(path);
        let ts = last_played_at.trim();
        if clean.is_empty() || ts.is_empty() || !resume_sec.is_finite() || !duration_sec.is_finite()
        {
            return Ok(false);
        }
        let conn = self.lock_conn();
        let affected = conn.execute(
            "UPDATE media_items \
             SET last_played_at = ?2, \
                 resume_sec = ?3, \
                 duration_sec = CASE WHEN ?4 > 1.0 THEN ?4 ELSE duration_sec END, \
                 is_watched = ?5, \
                 source_id = CASE WHEN ?6 > 0 THEN ?6 ELSE source_id END \
             WHERE path = ?1",
            params![
                &clean,
                ts,
                resume_sec.max(0.0),
                duration_sec,
                if is_watched { 1 } else { 0 },
                source_id
            ],
        )?;
        Ok(affected > 0)
    }

    pub fn clear_history(&self) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute(
            "UPDATE media_items SET last_played_at = NULL, resume_sec = 0.0",
            [],
        )?;
        Ok(())
    }

    pub fn toggle_favorite(&self, path: &str, source_id: i64) -> rusqlite::Result<bool> {
        if path.is_empty() {
            return Ok(false);
        }
        let clean_path = redact_url_credentials(path);
        let conn = self.lock_conn();
        let existing: rusqlite::Result<i64> = conn.query_row(
            "SELECT is_favorite FROM media_items WHERE path = ?1",
            params![&clean_path],
            |r| r.get(0),
        );
        match existing {
            Ok(cur) => {
                let next = if cur == 0 { 1 } else { 0 };
                conn.execute(
                    "UPDATE media_items SET is_favorite = ?2, source_id = CASE WHEN ?3 > 0 THEN ?3 ELSE source_id END WHERE path = ?1",
                    params![&clean_path, next, source_id],
                )?;
                Ok(next != 0)
            }
            Err(rusqlite::Error::QueryReturnedNoRows) => {
                // Upsert unscanned local/remote file so favorite never silently fails
                let title = Path::new(&clean_path)
                    .file_stem()
                    .and_then(|s| s.to_str())
                    .unwrap_or(&clean_path);
                let ext = Path::new(clean_path.split('?').next().unwrap_or(&clean_path))
                    .extension()
                    .and_then(|s| s.to_str())
                    .unwrap_or("mkv")
                    .to_ascii_lowercase();
                let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();
                let is_remote = source_id > 0
                    || clean_path.starts_with("http://")
                    || clean_path.starts_with("https://");
                let folder_root = if is_remote { "__remote__" } else { "" };
                let fname = Path::new(clean_path.split('?').next().unwrap_or(&clean_path))
                    .file_name()
                    .and_then(|s| s.to_str())
                    .unwrap_or("")
                    .to_string();
                conn.execute(
                    r#"
                    INSERT INTO media_items (path, title, container, badges_json, size_bytes, is_favorite, folder_root, poster_path, backdrop_path, source_id, is_extra, file_name, updated_at)
                    VALUES (?1, ?2, ?3, '[]', 0, 1, ?4, '', '', ?5, 0, ?6, ?7)
                    "#,
                    params![&clean_path, title, ext, folder_root, source_id, fname, now],
                )?;
                Ok(true)
            }
            Err(e) => Err(e),
        }
    }

    #[cfg(test)]
    pub fn list_favorites(&self) -> rusqlite::Result<Vec<MediaItem>> {
        self.list_favorites_paged(2000, 0)
    }

    pub fn list_favorites_paged(
        &self,
        limit: usize,
        offset: usize,
    ) -> rusqlite::Result<Vec<MediaItem>> {
        if limit == 0 {
            return Ok(Vec::new());
        }
        let eff = limit.min(MAX_LIBRARY_PAGE_LIMIT);
        self.list_media(None, Some("favorites"), None, eff, offset)
    }

    pub fn list_favorites_summary_paged(
        &self,
        limit: usize,
        offset: usize,
    ) -> rusqlite::Result<Vec<MediaSummary>> {
        if limit == 0 {
            return Ok(Vec::new());
        }
        let eff = limit.min(MAX_LIBRARY_PAGE_LIMIT);
        let (items, _, _, _) = self.list_media_summary_page_cursor(MediaPageRequest {
            query: None,
            filter: Some("favorites"),
            folder: None,
            limit: eff,
            offset,
            sort: MediaSort::Recent,
            ascending: false,
            cursor: None,
            include_total: false,
        })?;
        Ok(items)
    }

    pub fn item_count(&self) -> i64 {
        let conn = self.lock_reader();
        self.refresh_cached_item_count_with(&conn)
    }

    /// Non-blocking health-check item count: uses an immediately free read_pool connection
    /// when idle, otherwise returns the cached atomic count without contending on SQLite locks.
    pub fn item_count_fast(&self) -> i64 {
        if !self.read_pool.is_empty() {
            let n = self.read_pool.len();
            let start = self.read_rr.fetch_add(1, Ordering::Relaxed) % n;
            for step in 0..n {
                if let Ok(guard) = self.read_pool[(start + step) % n].try_lock() {
                    return self.refresh_cached_item_count_with(&guard);
                }
            }
            return self.cached_item_count.load(Ordering::Relaxed);
        }
        if let Ok(guard) = self.conn.try_lock() {
            return self.refresh_cached_item_count_with(&guard);
        }
        self.cached_item_count.load(Ordering::Relaxed)
    }

    pub fn library_stats(&self) -> serde_json::Value {
        let conn = self.lock_reader();
        let q_cnt =
            |sql: &str| -> i64 { conn.query_row(sql, [], |r| r.get::<_, i64>(0)).unwrap_or(0) };
        serde_json::json!({
            "itemCount": q_cnt("SELECT COUNT(*) FROM media_items WHERE folder_root != '__remote__'"),
            "uhdHdrCount": q_cnt("SELECT COUNT(*) FROM media_items WHERE folder_root != '__remote__' AND is_uhd_hdr = 1"),
            "favoritesCount": q_cnt("SELECT COUNT(*) FROM media_items WHERE is_favorite = 1"),
            "watchedCount": q_cnt("SELECT COUNT(*) FROM media_items WHERE folder_root != '__remote__' AND is_watched = 1"),
            "ticketsCount": q_cnt("SELECT COUNT(*) FROM tickets"),
            "scrapbookCount": q_cnt("SELECT COUNT(*) FROM scrapbook_frames"),
            "iptvChannelCount": q_cnt("SELECT COUNT(*) FROM iptv_channels"),
            "foldersCount": q_cnt("SELECT COUNT(*) FROM folder_bookmarks"),
            "subtitleCueCount": q_cnt("SELECT COUNT(*) FROM subtitle_cues"),
            "remoteSourcesCount": q_cnt("SELECT COUNT(*) FROM remote_sources"),
        })
    }

    // Folder bookmarks
    pub fn add_folder_bookmark(&self, name: &str, path: &str) -> rusqlite::Result<()> {
        let norm = path.trim().trim_end_matches('/');
        if is_forbidden_scan_root(norm) {
            return Ok(());
        }
        let conn = self.lock_conn();
        let display = if name.trim().is_empty() {
            Path::new(norm)
                .file_name()
                .and_then(|s| s.to_str())
                .unwrap_or(norm)
        } else {
            name.trim()
        };
        conn.execute(
            "INSERT INTO folder_bookmarks (name, path) VALUES (?1, ?2) ON CONFLICT(path) DO UPDATE SET name = excluded.name",
            params![display, norm],
        )?;
        Ok(())
    }

    pub fn remove_folder_bookmark(&self, path: &str, delete_items: bool) -> rusqlite::Result<()> {
        let norm = path.trim().trim_end_matches('/');
        if is_forbidden_scan_root(norm) {
            return Ok(());
        }
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        tx.execute(
            "DELETE FROM folder_bookmarks WHERE path = ?1",
            params![norm],
        )?;
        if delete_items {
            let (lo, hi) = path_prefix_range(norm);
            tx.execute(
                "DELETE FROM media_items WHERE folder_root = ?1 OR (path >= ?2 AND path < ?3)",
                params![norm, lo, hi],
            )?;
        }
        tx.commit()?;
        Ok(())
    }

    pub fn list_folder_bookmarks(&self) -> rusqlite::Result<Vec<FolderBookmark>> {
        let conn = self.lock_reader();
        let mut stmt =
            conn.prepare("SELECT id, name, path FROM folder_bookmarks ORDER BY id ASC")?;
        let raw_bookmarks: Vec<(i64, String, String)> = stmt
            .query_map([], |row| Ok((row.get(0)?, row.get(1)?, row.get(2)?)))?
            .collect::<rusqlite::Result<Vec<_>>>()?;

        let mut count_stmt = conn.prepare_cached(
            "SELECT COUNT(*) FROM media_items WHERE folder_root = ?1 OR (path >= ?2 AND path < ?3)",
        )?;
        let mut out = Vec::with_capacity(raw_bookmarks.len());
        for (id, name, path) in raw_bookmarks {
            let norm = path.trim_end_matches('/');
            let (lo, hi) = path_prefix_range(norm);
            let item_count: i64 = count_stmt
                .query_row(params![norm, lo, hi], |r| r.get(0))
                .unwrap_or(0);
            out.push(FolderBookmark {
                id,
                name,
                path,
                item_count,
            });
        }
        Ok(out)
    }

    // Tickets (accepts real ffmpeg-extracted 96-slice barcode palette; never fabricates fake rainbow colors!)
    pub fn create_ticket(&self, req: NewTicket<'_>) -> rusqlite::Result<TicketItem> {
        let conn = self.lock_conn();
        let watched_at = chrono::Local::now().format("%Y-%m-%d %H:%M").to_string();
        let final_barcode = req.barcode;
        let barcode_json = serde_json::to_string(&final_barcode).unwrap_or_else(|_| "[]".into());
        let specs_final = if req.specs.trim().is_empty() {
            "LumaCinema".to_string()
        } else {
            req.specs.trim().to_string()
        };

        let clean_path = redact_url_credentials(req.path);
        // Inherit source_id from media_items if not passed explicitly
        let resolved_sid = if req.source_id > 0 {
            req.source_id
        } else {
            conn.query_row(
                "SELECT source_id FROM media_items WHERE path = ?1",
                params![&clean_path],
                |r| r.get::<_, i64>(0),
            )
            .unwrap_or(0)
        };
        // Inherit movie backdrop/poster still if no dedicated ticket still was passed
        let resolved_still = if !req.still_path.trim().is_empty() {
            req.still_path.trim().to_string()
        } else {
            conn.query_row(
                "SELECT CASE WHEN backdrop_path != '' THEN backdrop_path ELSE poster_path END FROM media_items WHERE path = ?1",
                params![&clean_path],
                |r| r.get::<_, String>(0),
            )
            .unwrap_or_default()
        };
        let resolved_accent = if !req.accent_color.trim().is_empty() {
            req.accent_color.trim().to_string()
        } else {
            let db_accent = conn
                .query_row(
                    "SELECT accent_color FROM media_items WHERE path = ?1",
                    params![&clean_path],
                    |r| r.get::<_, String>(0),
                )
                .unwrap_or_default();
            if !db_accent.is_empty() {
                db_accent
            } else if !final_barcode.is_empty() {
                final_barcode[final_barcode.len() / 2].clone()
            } else {
                String::new()
            }
        };
        let material_clean = match req.material_theme.trim() {
            "swiss" | "film" | "hanken" | "holo" | "velvet" => {
                req.material_theme.trim().to_string()
            }
            "obsidian" => "velvet".to_string(),
            _ => "classic".to_string(),
        };
        let ts_clean = if req.still_timestamp_sec.is_finite() && req.still_timestamp_sec >= 0.0 {
            req.still_timestamp_sec
        } else {
            -1.0
        };
        conn.execute(
            "INSERT INTO tickets (path, title, rating, note, watched_at, specs, barcode_json, source_id, still_path, material_theme, still_timestamp_sec, accent_color) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)",
            params![&clean_path, req.title, req.rating.clamp(1, 5), req.note, watched_at, specs_final, barcode_json, resolved_sid, &resolved_still, &material_clean, ts_clean, &resolved_accent],
        )?;
        let id = conn.last_insert_rowid();
        Ok(TicketItem {
            id,
            path: clean_path,
            title: req.title.to_string(),
            rating: req.rating.clamp(1, 5),
            note: req.note.to_string(),
            watched_at,
            specs: specs_final,
            barcode: final_barcode,
            source_id: resolved_sid,
            still_path: resolved_still,
            material_theme: material_clean,
            still_timestamp_sec: ts_clean,
            accent_color: resolved_accent,
        })
    }

    pub fn update_ticket(&self, id: i64, patch: TicketUpdatePatch<'_>) -> rusqlite::Result<bool> {
        let mut set_clauses: Vec<&str> = Vec::new();
        let mut bind_vals: Vec<rusqlite::types::Value> = Vec::new();

        if let Some(t) = patch.title.map(str::trim).filter(|s| !s.is_empty()) {
            set_clauses.push("title = ?");
            bind_vals.push(rusqlite::types::Value::Text(t.to_string()));
        }
        if let Some(n) = patch.note {
            set_clauses.push("note = ?");
            bind_vals.push(rusqlite::types::Value::Text(n.to_string()));
        }
        if let Some(r) = patch.rating {
            set_clauses.push("rating = ?");
            bind_vals.push(rusqlite::types::Value::Integer(r.clamp(1, 5) as i64));
        }
        if let Some(m) = patch.material_theme.map(str::trim) {
            let valid = match m {
                "classic" | "swiss" | "film" | "hanken" | "holo" | "velvet" => m,
                "obsidian" => "velvet",
                _ => "classic",
            };
            set_clauses.push("material_theme = ?");
            bind_vals.push(rusqlite::types::Value::Text(valid.to_string()));
        }
        if let Some(sp) = patch.still_path.map(str::trim).filter(|s| !s.is_empty()) {
            set_clauses.push("still_path = ?");
            bind_vals.push(rusqlite::types::Value::Text(sp.to_string()));
        }
        if let Some(ts) = patch
            .still_timestamp_sec
            .filter(|v| v.is_finite() && *v >= 0.0)
        {
            set_clauses.push("still_timestamp_sec = ?");
            bind_vals.push(rusqlite::types::Value::Real(ts));
        }
        if let Some(ac) = patch.accent_color.map(str::trim).filter(|s| !s.is_empty()) {
            set_clauses.push("accent_color = ?");
            bind_vals.push(rusqlite::types::Value::Text(ac.to_string()));
        }

        if set_clauses.is_empty() {
            return Ok(false);
        }

        let sql = format!("UPDATE tickets SET {} WHERE id = ?", set_clauses.join(", "));
        bind_vals.push(rusqlite::types::Value::Integer(id));

        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        let affected = tx.execute(&sql, rusqlite::params_from_iter(bind_vals))?;
        tx.commit()?;
        Ok(affected > 0)
    }

    pub fn set_ticket_accent_color(&self, id: i64, accent_color: &str) -> rusqlite::Result<()> {
        if accent_color.trim().is_empty() {
            return Ok(());
        }
        let conn = self.lock_conn();
        conn.execute(
            "UPDATE tickets SET accent_color = ?2 WHERE id = ?1",
            params![id, accent_color.trim()],
        )?;
        Ok(())
    }

    /// Deletes a ticket and returns `(deleted, orphan_still_path)` where `orphan_still_path` is `Some`
    /// ONLY if no other ticket or media item still references that still image.
    pub fn delete_ticket_returning_orphan_still(
        &self,
        id: i64,
    ) -> rusqlite::Result<(bool, Option<String>)> {
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        let still: Option<String> = tx
            .query_row(
                "SELECT still_path FROM tickets WHERE id = ?1",
                params![id],
                |r| r.get::<_, String>(0),
            )
            .ok()
            .filter(|s| !s.is_empty());
        let affected = tx.execute("DELETE FROM tickets WHERE id = ?1", params![id])?;
        let orphan = if affected > 0
            && let Some(sp) = still
        {
            let refs_tickets: i64 = tx
                .query_row(
                    "SELECT COUNT(*) FROM tickets WHERE still_path = ?1",
                    params![&sp],
                    |r| r.get(0),
                )
                .unwrap_or(0);
            let refs_media: i64 = tx
                .query_row(
                    "SELECT COUNT(*) FROM media_items WHERE poster_path = ?1 OR backdrop_path = ?1",
                    params![&sp],
                    |r| r.get(0),
                )
                .unwrap_or(0);
            if refs_tickets == 0 && refs_media == 0 {
                Some(sp)
            } else {
                None
            }
        } else {
            None
        };
        tx.commit()?;
        Ok((affected > 0, orphan))
    }

    #[cfg(test)]
    pub fn list_tickets(&self) -> rusqlite::Result<Vec<TicketItem>> {
        self.list_tickets_paged(500, 0)
    }

    pub fn list_tickets_paged(
        &self,
        limit: usize,
        offset: usize,
    ) -> rusqlite::Result<Vec<TicketItem>> {
        let eff_limit = if limit == 0 { 5000 } else { limit.min(5000) } as i64;
        let conn = self.lock_reader();
        let mut stmt = conn.prepare(
            "SELECT t.id, t.path, t.title, t.rating, t.note, t.watched_at, t.specs, t.barcode_json, t.source_id, \
             CASE WHEN t.still_path != '' THEN t.still_path \
                  WHEN COALESCE(m.backdrop_path, '') != '' THEN m.backdrop_path \
                  ELSE COALESCE(m.poster_path, '') END, \
             COALESCE(t.material_theme, 'classic'), \
             COALESCE(t.still_timestamp_sec, -1.0), \
             COALESCE(NULLIF(t.accent_color, ''), NULLIF(m.accent_color, ''), '') \
             FROM tickets t \
             LEFT JOIN media_items m ON m.path = t.path \
             ORDER BY t.id DESC LIMIT ?1 OFFSET ?2",
        )?;
        let rows = stmt.query_map(params![eff_limit, offset as i64], |row| {
            let bc_str: String = row.get(7)?;
            let barcode: Vec<String> = serde_json::from_str(&bc_str).unwrap_or_default();
            let mut accent_color = row.get::<_, Option<String>>(12)?.unwrap_or_default();
            if accent_color.is_empty() && !barcode.is_empty() {
                accent_color = barcode[barcode.len() / 2].clone();
            }
            Ok(TicketItem {
                id: row.get(0)?,
                path: row.get(1)?,
                title: row.get(2)?,
                rating: row.get(3)?,
                note: row.get(4)?,
                watched_at: row.get(5)?,
                specs: row.get(6)?,
                barcode,
                source_id: row.get(8)?,
                still_path: row.get::<_, Option<String>>(9)?.unwrap_or_default(),
                material_theme: row
                    .get::<_, Option<String>>(10)?
                    .unwrap_or_else(|| "classic".into()),
                still_timestamp_sec: row.get::<_, Option<f64>>(11)?.unwrap_or(-1.0),
                accent_color,
            })
        })?;
        rows.collect::<rusqlite::Result<Vec<_>>>()
    }

    pub fn list_subtitle_cues(
        &self,
        media_path: &str,
        limit: usize,
    ) -> rusqlite::Result<Vec<SubtitleCue>> {
        let clean = redact_url_credentials(media_path);
        if clean.is_empty() {
            return Ok(Vec::new());
        }
        let conn = self.lock_reader();
        let mut stmt = conn.prepare(
            "SELECT start_sec, end_sec, text FROM subtitle_cues WHERE media_path = ?1 ORDER BY start_sec ASC LIMIT ?2",
        )?;
        let rows = stmt.query_map(params![&clean, limit.clamp(1, 2000) as i64], |r| {
            Ok(SubtitleCue {
                start_sec: r.get(0)?,
                end_sec: r.get(1)?,
                text: r.get(2)?,
            })
        })?;
        rows.collect::<rusqlite::Result<Vec<_>>>()
    }

    // =========================================================================
    // DIALOGUE JUMP (SQLite FTS5 Subtitle Indexing & Sub-second Quote Search)
    // =========================================================================
    pub fn get_subtitle_fingerprints(
        &self,
        media_paths: &[String],
    ) -> rusqlite::Result<HashMap<String, String>> {
        let mut out = HashMap::new();
        if media_paths.is_empty() {
            return Ok(out);
        }
        let conn = self.lock_reader();
        // Chunked IN (...) keeps <=500-item batches to a single SQLite read query while staying
        // safely below SQLITE_MAX_VARIABLE_NUMBER (999) on very large libraries.
        for chunk in media_paths.chunks(500) {
            let placeholders = std::iter::repeat_n("?", chunk.len())
                .collect::<Vec<_>>()
                .join(", ");
            let sql = format!(
                "SELECT media_path, fingerprint FROM subtitle_index_state WHERE media_path IN ({placeholders})"
            );
            let mut stmt = conn.prepare(&sql)?;
            let rows = stmt.query_map(
                rusqlite::params_from_iter(chunk.iter().map(|s| s.as_str())),
                |r| Ok((r.get::<_, String>(0)?, r.get::<_, String>(1)?)),
            )?;
            for row in rows {
                let (path, fp) = row?;
                out.insert(path, fp);
            }
        }
        Ok(out)
    }

    pub fn replace_subtitle_cues(
        &self,
        media_path: &str,
        cues: &[SubtitleCue],
    ) -> rusqlite::Result<usize> {
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        tx.execute(
            "DELETE FROM subtitle_cues WHERE media_path = ?1",
            params![media_path],
        )?;
        let mut inserted = 0usize;
        {
            let mut stmt = tx.prepare(
                "INSERT INTO subtitle_cues (media_path, start_sec, end_sec, text) VALUES (?1, ?2, ?3, ?4)",
            )?;
            for cue in cues {
                let clean = cue.text.trim();
                if clean.is_empty() {
                    continue;
                }
                stmt.execute(params![
                    media_path,
                    cue.start_sec.max(0.0),
                    cue.end_sec.max(cue.start_sec),
                    clean
                ])?;
                inserted += 1;
            }
        }
        tx.commit()?;
        #[cfg(test)]
        self.subtitle_write_tx_count.fetch_add(1, Ordering::Relaxed);
        Ok(inserted)
    }

    pub fn replace_subtitle_cues_batch(
        &self,
        updates: &[SubtitleBatchUpdate],
    ) -> rusqlite::Result<usize> {
        if updates.is_empty() {
            return Ok(0);
        }
        let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();
        let mut total_inserted = 0usize;

        for chunk in updates.chunks(SUBTITLE_BATCH_TX_SIZE) {
            let mut conn = self.lock_conn();
            let tx = conn.transaction()?;
            {
                let mut del_cues =
                    tx.prepare_cached("DELETE FROM subtitle_cues WHERE media_path = ?1")?;
                let mut ins_cue = tx.prepare_cached(
                    "INSERT INTO subtitle_cues (media_path, start_sec, end_sec, text) VALUES (?1, ?2, ?3, ?4)",
                )?;
                let mut upsert_state = tx.prepare_cached(
                    "INSERT INTO subtitle_index_state (media_path, fingerprint, updated_at) \
                     VALUES (?1, ?2, ?3) \
                     ON CONFLICT(media_path) DO UPDATE SET \
                         fingerprint = excluded.fingerprint, \
                         updated_at = excluded.updated_at",
                )?;
                let mut del_state =
                    tx.prepare_cached("DELETE FROM subtitle_index_state WHERE media_path = ?1")?;

                for update in chunk {
                    del_cues.execute(params![&update.media_path])?;
                    if let Some(ref fp) = update.fingerprint {
                        for cue in &update.cues {
                            let clean = cue.text.trim();
                            if clean.is_empty() {
                                continue;
                            }
                            ins_cue.execute(params![
                                &update.media_path,
                                cue.start_sec.max(0.0),
                                cue.end_sec.max(cue.start_sec),
                                clean
                            ])?;
                            total_inserted += 1;
                        }
                        upsert_state.execute(params![&update.media_path, fp, &now])?;
                    } else {
                        del_state.execute(params![&update.media_path])?;
                    }
                }
            }
            tx.commit()?;
            #[cfg(test)]
            self.subtitle_write_tx_count.fetch_add(1, Ordering::Relaxed);
        }

        Ok(total_inserted)
    }

    pub fn search_dialogue(&self, query: &str, limit: usize) -> rusqlite::Result<Vec<DialogueHit>> {
        let q = query.trim();
        let char_len = q.chars().count();
        if char_len < 2 {
            return Ok(Vec::new());
        }
        let lim = limit.clamp(1, 60) as i64;

        // 1. Trigram FTS5 for >= 3-char queries (O(log N) across 1M+ subtitle lines).
        //    Trigram FTS5 is exact case-insensitive substring matching, so 0 hits is authoritative
        //    and MUST NOT fall through to a 1M-row full-table LIKE scan!
        if self.has_trigram_fts && char_len >= 3 {
            let conn = self.lock_reader();
            let escaped = q.replace('"', "\"\"");
            let fts_expr = format!("\"{escaped}\"");
            let mut stmt = conn.prepare(
                "SELECT c.media_path, COALESCE(m.title, c.media_path), c.start_sec, c.end_sec, c.text, \
                 COALESCE(m.poster_path, ''), COALESCE(m.source_id, 0) \
                 FROM subtitle_cues_fts f \
                 JOIN subtitle_cues c ON c.id = f.rowid \
                 LEFT JOIN media_items m ON m.path = c.media_path \
                 WHERE subtitle_cues_fts MATCH ?1 \
                 LIMIT ?2",
            )?;
            let rows = stmt.query_map(params![fts_expr, lim], |row| {
                Ok(DialogueHit {
                    media_path: row.get(0)?,
                    title: row.get(1)?,
                    start_sec: row.get(2)?,
                    end_sec: row.get(3)?,
                    text: row.get(4)?,
                    poster_path: row.get(5)?,
                    source_id: row.get(6)?,
                })
            })?;
            return rows.collect::<rusqlite::Result<Vec<_>>>();
        }

        // 2. Legacy unicode61 FTS5 fallback when SQLite lacks trigram tokenizer.
        if !self.has_trigram_fts {
            let tokens: Vec<String> = q
                .split(|c: char| !c.is_alphanumeric())
                .filter(|w| !w.is_empty())
                .map(|w| format!("\"{w}\"*"))
                .collect();
            if !tokens.is_empty() {
                let conn = self.lock_reader();
                let fts_expr = tokens.join(" AND ");
                if let Ok(mut stmt) = conn.prepare(
                    "SELECT c.media_path, COALESCE(m.title, c.media_path), c.start_sec, c.end_sec, c.text, \
                     COALESCE(m.poster_path, ''), COALESCE(m.source_id, 0) \
                     FROM subtitle_cues_fts f \
                     JOIN subtitle_cues c ON c.id = f.rowid \
                     LEFT JOIN media_items m ON m.path = c.media_path \
                     WHERE subtitle_cues_fts MATCH ?1 \
                     LIMIT ?2",
                ) {
                    let rows = stmt.query_map(params![fts_expr, lim], |row| {
                        Ok(DialogueHit {
                            media_path: row.get(0)?,
                            title: row.get(1)?,
                            start_sec: row.get(2)?,
                            end_sec: row.get(3)?,
                            text: row.get(4)?,
                            poster_path: row.get(5)?,
                            source_id: row.get(6)?,
                        })
                    })?;
                    let out: Vec<DialogueHit> = rows.collect::<rusqlite::Result<Vec<_>>>()?;
                    if !out.is_empty() {
                        return Ok(out);
                    }
                }
            }
        }

        // 3. 2-char pure-ASCII queries (e.g. "In", "to") have negligible signal and should never
        //    trigger a full-table subtitle scan while typing.
        if char_len < 3 && q.is_ascii() {
            return Ok(Vec::new());
        }

        // 4. Isolated, time-bounded LIKE scan for 2-char CJK/non-ASCII queries:
        //    runs on the dedicated `slow_reader` connection (never occupying the 4-connection
        //    fast read_pool) with a 150ms SQLite progress_handler budget.
        let conn = self.lock_slow_reader();
        let deadline = Instant::now() + Duration::from_millis(150);
        conn.progress_handler(4096, Some(move || Instant::now() >= deadline));
        let like_pat = format!(
            "%{}%",
            q.replace('\\', "\\\\")
                .replace('%', "\\%")
                .replace('_', "\\_")
        );
        let res = (|| -> rusqlite::Result<Vec<DialogueHit>> {
            let mut stmt = conn.prepare(
                "SELECT c.media_path, COALESCE(m.title, c.media_path), c.start_sec, c.end_sec, c.text, \
                 COALESCE(m.poster_path, ''), COALESCE(m.source_id, 0) \
                 FROM subtitle_cues c \
                 LEFT JOIN media_items m ON m.path = c.media_path \
                 WHERE c.text LIKE ?1 ESCAPE '\\' \
                 LIMIT ?2",
            )?;
            let rows = stmt.query_map(params![like_pat, lim], |row| {
                Ok(DialogueHit {
                    media_path: row.get(0)?,
                    title: row.get(1)?,
                    start_sec: row.get(2)?,
                    end_sec: row.get(3)?,
                    text: row.get(4)?,
                    poster_path: row.get(5)?,
                    source_id: row.get(6)?,
                })
            })?;
            rows.collect::<rusqlite::Result<Vec<_>>>()
        })();
        conn.progress_handler(0, None::<fn() -> bool>);

        match res {
            Ok(hits) => Ok(hits),
            Err(rusqlite::Error::SqliteFailure(err, _))
                if err.code == ErrorCode::OperationInterrupted =>
            {
                Ok(Vec::new())
            }
            Err(e) => Err(e),
        }
    }

    // =========================================================================
    // FRAME SCRAPBOOK (名场面分镜本 & Multi-Panel Subtitle Stitcher)
    // =========================================================================
    pub fn create_scrapbook_frame(
        &self,
        req: NewScrapbookFrame<'_>,
    ) -> rusqlite::Result<ScrapbookFrame> {
        let conn = self.lock_conn();
        let created_at = chrono::Local::now().format("%Y-%m-%d %H:%M").to_string();
        let clean_path = redact_url_credentials(req.media_path);
        let pal_json = serde_json::to_string(&req.palette).unwrap_or_else(|_| "[]".into());
        conn.execute(
            "INSERT INTO scrapbook_frames (media_path, title, timestamp_sec, subtitle_text, image_path, palette_json, note, created_at) \
             VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)",
            params![
                &clean_path,
                req.title,
                req.timestamp_sec.max(0.0),
                req.subtitle_text,
                req.image_path,
                pal_json,
                req.note,
                created_at
            ],
        )?;
        let id = conn.last_insert_rowid();
        Ok(ScrapbookFrame {
            id,
            media_path: clean_path,
            title: req.title.to_string(),
            timestamp_sec: req.timestamp_sec.max(0.0),
            subtitle_text: req.subtitle_text.to_string(),
            image_path: req.image_path.to_string(),
            palette: req.palette,
            note: req.note.to_string(),
            created_at,
        })
    }

    pub fn list_scrapbook_frames(
        &self,
        media_path_filter: Option<&str>,
    ) -> rusqlite::Result<Vec<ScrapbookFrame>> {
        self.list_scrapbook_frames_paged(media_path_filter, 1000, 0)
    }

    pub fn list_scrapbook_frames_paged(
        &self,
        media_path_filter: Option<&str>,
        limit: usize,
        offset: usize,
    ) -> rusqlite::Result<Vec<ScrapbookFrame>> {
        let eff_limit = if limit == 0 { 5000 } else { limit.min(5000) } as i64;
        let conn = self.lock_reader();
        if let Some(mp) = media_path_filter
            && !mp.trim().is_empty()
        {
            let clean = redact_url_credentials(mp);
            let mut stmt = conn.prepare(
                "SELECT id, media_path, title, timestamp_sec, subtitle_text, image_path, palette_json, note, created_at \
                 FROM scrapbook_frames WHERE media_path = ?1 ORDER BY timestamp_sec ASC, id DESC LIMIT ?2 OFFSET ?3",
            )?;
            let rows = stmt.query_map(params![clean, eff_limit, offset as i64], |row| {
                let pal_str: String = row.get(6)?;
                Ok(ScrapbookFrame {
                    id: row.get(0)?,
                    media_path: row.get(1)?,
                    title: row.get(2)?,
                    timestamp_sec: row.get(3)?,
                    subtitle_text: row.get(4)?,
                    image_path: row.get(5)?,
                    palette: serde_json::from_str(&pal_str).unwrap_or_default(),
                    note: row.get(7)?,
                    created_at: row.get(8)?,
                })
            })?;
            rows.collect::<rusqlite::Result<Vec<_>>>()
        } else {
            let mut stmt = conn.prepare(
                "SELECT id, media_path, title, timestamp_sec, subtitle_text, image_path, palette_json, note, created_at \
                 FROM scrapbook_frames ORDER BY id DESC LIMIT ?1 OFFSET ?2",
            )?;
            let rows = stmt.query_map(params![eff_limit, offset as i64], |row| {
                let pal_str: String = row.get(6)?;
                Ok(ScrapbookFrame {
                    id: row.get(0)?,
                    media_path: row.get(1)?,
                    title: row.get(2)?,
                    timestamp_sec: row.get(3)?,
                    subtitle_text: row.get(4)?,
                    image_path: row.get(5)?,
                    palette: serde_json::from_str(&pal_str).unwrap_or_default(),
                    note: row.get(7)?,
                    created_at: row.get(8)?,
                })
            })?;
            rows.collect::<rusqlite::Result<Vec<_>>>()
        }
    }

    pub fn delete_scrapbook_frame(&self, id: i64) -> rusqlite::Result<bool> {
        let conn = self.lock_conn();
        let n = conn.execute("DELETE FROM scrapbook_frames WHERE id = ?1", params![id])?;
        Ok(n > 0)
    }

    pub fn get_scrapbook_frames_by_ids(
        &self,
        ids: &[i64],
    ) -> rusqlite::Result<Vec<ScrapbookFrame>> {
        if ids.is_empty() {
            return Ok(Vec::new());
        }
        let conn = self.lock_reader();
        let mut out = Vec::with_capacity(ids.len());
        let mut stmt = conn.prepare(
            "SELECT id, media_path, title, timestamp_sec, subtitle_text, image_path, palette_json, note, created_at \
             FROM scrapbook_frames WHERE id = ?1",
        )?;
        for &id in ids {
            match stmt.query_row(params![id], |row| {
                let pal_str: String = row.get(6)?;
                Ok(ScrapbookFrame {
                    id: row.get(0)?,
                    media_path: row.get(1)?,
                    title: row.get(2)?,
                    timestamp_sec: row.get(3)?,
                    subtitle_text: row.get(4)?,
                    image_path: row.get(5)?,
                    palette: serde_json::from_str(&pal_str).unwrap_or_default(),
                    note: row.get(7)?,
                    created_at: row.get(8)?,
                })
            }) {
                Ok(frame) => out.push(frame),
                Err(rusqlite::Error::QueryReturnedNoRows) => {}
                Err(e) => return Err(e),
            }
        }
        Ok(out)
    }

    /// Resolves ephemeral auth headers strictly for a matching registered source & origin so
    /// remote WebDAV/Jellyfin streams replay cleanly from History, Favorites, Tickets, or Queue.
    pub fn resolve_headers_for_url(&self, target_url: &str, source_id: i64) -> (i64, Vec<String>) {
        if !(target_url.starts_with("http://") || target_url.starts_with("https://")) {
            return (0, Vec::new());
        }
        if source_id > 0
            && let Ok(src) = self.get_source(source_id)
        {
            let hdrs = crate::vfs::auth_headers_for_source(&src, target_url);
            if !hdrs.is_empty() {
                return (src.id, hdrs);
            }
        }
        // Fallback: check media_items.source_id or match by exact registered origin & URL prefix
        let stored_sid: i64 = {
            let conn = self.lock_reader();
            conn.query_row(
                "SELECT source_id FROM media_items WHERE path = ?1",
                params![redact_url_credentials(target_url)],
                |r| r.get(0),
            )
            .unwrap_or(0)
        };
        if stored_sid > 0
            && stored_sid != source_id
            && let Ok(src) = self.get_source(stored_sid)
        {
            let hdrs = crate::vfs::auth_headers_for_source(&src, target_url);
            if !hdrs.is_empty() {
                return (src.id, hdrs);
            }
        }
        if let Ok(sources) = self.list_sources() {
            for src in sources {
                let hdrs = crate::vfs::auth_headers_for_source(&src, target_url);
                if !hdrs.is_empty() {
                    return (src.id, hdrs);
                }
            }
        }
        (0, Vec::new())
    }

    // Remote sources (Linux Secret Service keyring with safe session-only RAM fallback — NEVER
    // silently writes plaintext passwords to SQLite when keyring is unavailable; LNX-07)
    pub fn add_source_ex(
        &self,
        name: &str,
        protocol: &str,
        url: &str,
        username: &str,
        secret: &str,
        allow_plaintext_fallback: bool,
    ) -> rusqlite::Result<SourceAddOutcome> {
        let mut secret_storage = "none".to_string();
        let mut keyring_warning: Option<String> = None;
        let db_secret = if secret.is_empty() {
            String::new()
        } else {
            let key = make_source_key(url);
            match self.secret_store.store(&key, secret) {
                Ok(()) => {
                    self.memory_secrets
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .remove(&key);
                    secret_storage = "keyring".to_string();
                    format!("{KEYRING_SENTINEL_PREFIX}{key}")
                }
                Err(reason) => {
                    if allow_plaintext_fallback {
                        self.memory_secrets
                            .lock()
                            .unwrap_or_else(|e| e.into_inner())
                            .remove(&key);
                        secret_storage = "plaintext_fallback".to_string();
                        keyring_warning = Some(format!(
                            "系统钥匙串不可用（{reason}），已按用户显式授权回退至本地数据库存储"
                        ));
                        secret.to_string()
                    } else {
                        // Safe default (LNX-07): keep credential ONLY in session RAM, store opaque sentinel in SQLite
                        self.memory_secrets
                            .lock()
                            .unwrap_or_else(|e| e.into_inner())
                            .insert(key.clone(), secret.to_string());
                        secret_storage = "memory".to_string();
                        keyring_warning = Some(format!(
                            "系统钥匙串不可用（{reason}）：凭据仅在当前会话内存中保留，未明文写入磁盘；重启后需重新输入"
                        ));
                        format!("{MEMORY_SECRET_SENTINEL_PREFIX}{key}")
                    }
                }
            }
        };
        let conn = self.lock_conn();
        conn.execute(
            r#"
            INSERT INTO remote_sources (name, protocol, url, username, secret, online, last_error)
            VALUES (?1, ?2, ?3, ?4, ?5, 0, '')
            ON CONFLICT(url) DO UPDATE SET
                name = excluded.name,
                protocol = excluded.protocol,
                username = excluded.username,
                secret = CASE WHEN excluded.secret != '' THEN excluded.secret ELSE remote_sources.secret END
            "#,
            params![name, protocol, url, username, db_secret],
        )?;
        let (id, persisted_secret): (i64, String) = conn.query_row(
            "SELECT id, secret FROM remote_sources WHERE url = ?1",
            params![url],
            |r| Ok((r.get(0)?, r.get(1)?)),
        )?;
        if secret.is_empty() {
            secret_storage = Self::classify_secret_storage(&persisted_secret);
        }
        Ok(SourceAddOutcome {
            id,
            secret_storage,
            keyring_warning,
        })
    }

    #[cfg_attr(not(test), allow(dead_code))]
    pub fn add_source(
        &self,
        name: &str,
        protocol: &str,
        url: &str,
        username: &str,
        secret: &str,
    ) -> rusqlite::Result<i64> {
        self.add_source_ex(name, protocol, url, username, secret, false)
            .map(|o| o.id)
    }

    pub fn set_source_status(
        &self,
        id: i64,
        online: bool,
        last_error: &str,
    ) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute(
            "UPDATE remote_sources SET online = ?2, last_error = ?3 WHERE id = ?1",
            params![id, if online { 1 } else { 0 }, last_error],
        )?;
        Ok(())
    }

    pub fn get_source(&self, id: i64) -> rusqlite::Result<RemoteSource> {
        let raw_row = {
            let conn = self.lock_reader();
            conn.query_row(
                "SELECT id, name, protocol, url, username, secret, online, last_error FROM remote_sources WHERE id = ?1",
                params![id],
                |row| {
                    Ok((
                        row.get::<_, i64>(0)?,
                        row.get::<_, String>(1)?,
                        row.get::<_, String>(2)?,
                        row.get::<_, String>(3)?,
                        row.get::<_, String>(4)?,
                        row.get::<_, String>(5)?,
                        row.get::<_, i64>(6)? != 0,
                        row.get::<_, String>(7)?,
                    ))
                },
            )?
        };
        let storage = Self::classify_secret_storage(&raw_row.5);
        let resolved = self.resolve_stored_secret(&raw_row.5);
        let has_secret = !raw_row.5.is_empty()
            && (!raw_row.5.starts_with(MEMORY_SECRET_SENTINEL_PREFIX) || !resolved.is_empty());
        Ok(RemoteSource {
            id: raw_row.0,
            name: raw_row.1,
            protocol: raw_row.2,
            url: raw_row.3,
            username: raw_row.4,
            has_secret,
            secret_storage: storage,
            secret: resolved,
            online: raw_row.6,
            last_error: raw_row.7,
        })
    }

    pub fn delete_source(&self, id: i64) -> rusqlite::Result<()> {
        let stored_sec: Option<String> = {
            let conn = self.lock_conn();
            let sec = conn
                .query_row(
                    "SELECT secret FROM remote_sources WHERE id = ?1",
                    params![id],
                    |r| r.get::<_, String>(0),
                )
                .ok();
            conn.execute("DELETE FROM remote_sources WHERE id = ?1", params![id])?;
            sec
        };
        if let Some(sec) = stored_sec {
            if let Some(key) = sec.strip_prefix(KEYRING_SENTINEL_PREFIX) {
                let _ = self.secret_store.delete(key);
            } else if let Some(key) = sec.strip_prefix(MEMORY_SECRET_SENTINEL_PREFIX) {
                self.memory_secrets
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .remove(key);
            }
        }
        Ok(())
    }

    pub fn list_sources(&self) -> rusqlite::Result<Vec<RemoteSource>> {
        type RawSourceRow = (i64, String, String, String, String, String, bool, String);
        let raw_rows: Vec<RawSourceRow> = {
            let conn = self.lock_reader();
            let mut stmt = conn.prepare(
                "SELECT id, name, protocol, url, username, secret, online, last_error FROM remote_sources ORDER BY id DESC",
            )?;
            let rows = stmt.query_map([], |row| {
                Ok((
                    row.get::<_, i64>(0)?,
                    row.get::<_, String>(1)?,
                    row.get::<_, String>(2)?,
                    row.get::<_, String>(3)?,
                    row.get::<_, String>(4)?,
                    row.get::<_, String>(5)?,
                    row.get::<_, i64>(6)? != 0,
                    row.get::<_, String>(7)?,
                ))
            })?;
            rows.collect::<rusqlite::Result<Vec<_>>>()?
        };
        Ok(raw_rows
            .into_iter()
            .map(|r| {
                let storage = Self::classify_secret_storage(&r.5);
                let resolved = self.resolve_stored_secret(&r.5);
                let has_secret = !r.5.is_empty()
                    && (!r.5.starts_with(MEMORY_SECRET_SENTINEL_PREFIX) || !resolved.is_empty());
                RemoteSource {
                    id: r.0,
                    name: r.1,
                    protocol: r.2,
                    url: r.3,
                    username: r.4,
                    has_secret,
                    secret_storage: storage,
                    secret: resolved,
                    online: r.6,
                    last_error: r.7,
                }
            })
            .collect())
    }

    // IPTV M3U channels (batched transaction, safe comma parsing, tvg-logo, EPG tvg-id/x-tvg-url/catchup, #EXTGRP/#KODIPROP/#EXTVLCOPT support)
    pub fn import_m3u_content(&self, content: &str) -> rusqlite::Result<usize> {
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        let mut imported = 0usize;
        let mut playlist_epg_url = String::new();
        let mut pending_name = String::new();
        let mut pending_group = String::from("默认分组");
        let mut pending_logo = String::new();
        let mut pending_ua = String::new();
        let mut pending_ref = String::new();
        let mut pending_tvg_id = String::new();
        let mut pending_epg_url = String::new();
        let mut pending_catchup = String::new();

        {
            let mut stmt = tx.prepare_cached(
                "INSERT INTO iptv_channels (name, group_name, url, logo_url, user_agent, referrer, tvg_id, epg_url, catchup) \
                 VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9) \
                 ON CONFLICT(url) DO UPDATE SET \
                 name = excluded.name, group_name = excluded.group_name, \
                 logo_url = CASE WHEN excluded.logo_url != '' THEN excluded.logo_url ELSE iptv_channels.logo_url END, \
                 user_agent = excluded.user_agent, referrer = excluded.referrer, \
                 tvg_id = CASE WHEN excluded.tvg_id != '' THEN excluded.tvg_id ELSE iptv_channels.tvg_id END, \
                 epg_url = CASE WHEN excluded.epg_url != '' THEN excluded.epg_url ELSE iptv_channels.epg_url END, \
                 catchup = CASE WHEN excluded.catchup != '' THEN excluded.catchup ELSE iptv_channels.catchup END"
            )?;

            for raw_line in content.lines() {
                let line = raw_line.trim().trim_start_matches('\u{feff}');
                if line.is_empty() {
                    continue;
                }
                if line.starts_with("#EXTM3U") {
                    if let Some(epg) =
                        extract_attr(line, "x-tvg-url").or_else(|| extract_attr(line, "url-tvg"))
                        && (epg.starts_with("http://") || epg.starts_with("https://"))
                    {
                        playlist_epg_url = epg;
                    }
                    continue;
                }
                if line.starts_with("#EXTINF:") {
                    pending_group =
                        extract_attr(line, "group-title").unwrap_or_else(|| "默认分组".into());
                    let raw_logo = extract_attr(line, "tvg-logo").unwrap_or_default();
                    // Block file:// or non-HTTP schemes in M3U logos (prevents local file probing from untrusted playlists)
                    pending_logo =
                        if raw_logo.starts_with("http://") || raw_logo.starts_with("https://") {
                            raw_logo
                        } else {
                            String::new()
                        };
                    pending_tvg_id = extract_attr(line, "tvg-id").unwrap_or_default();
                    let raw_epg = extract_attr(line, "x-tvg-url")
                        .or_else(|| extract_attr(line, "url-tvg"))
                        .unwrap_or_default();
                    pending_epg_url =
                        if raw_epg.starts_with("http://") || raw_epg.starts_with("https://") {
                            raw_epg
                        } else {
                            playlist_epg_url.clone()
                        };
                    pending_catchup = extract_attr(line, "catchup").unwrap_or_default();
                    pending_ua.clear();
                    pending_ref.clear();
                    if let Some(ch) = extract_extinf_title(line) {
                        pending_name = ch;
                    } else {
                        pending_name =
                            extract_attr(line, "tvg-name").unwrap_or_else(|| "未命名频道".into());
                    }
                } else if let Some(grp) = line.strip_prefix("#EXTGRP:") {
                    let g = grp.trim();
                    if !g.is_empty() {
                        pending_group = g.to_string();
                    }
                } else if let Some(opt) = line.strip_prefix("#EXTVLCOPT:") {
                    let opt = opt.trim();
                    if let Some(ua) = opt.strip_prefix("http-user-agent=") {
                        pending_ua = ua.trim().to_string();
                    } else if let Some(rf) = opt.strip_prefix("http-referrer=") {
                        pending_ref = rf.trim().to_string();
                    } else if let Some(orig) = opt.strip_prefix("http-origin=")
                        && pending_ref.is_empty()
                    {
                        pending_ref = orig.trim().to_string();
                    }
                } else if let Some(kodi) = line.strip_prefix("#KODIPROP:") {
                    let kodi = kodi.trim();
                    if let Some(hdrs) = kodi.strip_prefix("inputstream.adaptive.stream_headers=") {
                        for kv in hdrs.split('&') {
                            if let Some((k, v)) = kv.split_once('=') {
                                let kl = k.trim().to_ascii_lowercase();
                                let dec = urlencoding::decode(v.trim())
                                    .map(|c| c.into_owned())
                                    .unwrap_or_else(|_| v.trim().to_string());
                                if kl == "user-agent" && pending_ua.is_empty() {
                                    pending_ua = dec;
                                } else if kl == "referer" && pending_ref.is_empty() {
                                    pending_ref = dec;
                                }
                            }
                        }
                    }
                } else if !line.starts_with('#')
                    && (line.starts_with("http://")
                        || line.starts_with("https://")
                        || line.starts_with("rtmp://")
                        || line.starts_with("rtmps://")
                        || line.starts_with("rtsp://")
                        || line.starts_with("rtp://")
                        || line.starts_with("udp://"))
                {
                    let ch_name = if pending_name.is_empty() {
                        format!("频道 {}", imported + 1)
                    } else {
                        pending_name.clone()
                    };
                    let eff_epg = if pending_epg_url.is_empty() {
                        &playlist_epg_url
                    } else {
                        &pending_epg_url
                    };
                    stmt.execute(params![
                        ch_name,
                        pending_group,
                        line,
                        pending_logo,
                        pending_ua,
                        pending_ref,
                        pending_tvg_id,
                        eff_epg,
                        pending_catchup
                    ])?;
                    imported += 1;
                    // Reset ALL pending channel metadata (including pending_group!) so next bare URL cannot inherit prior group
                    pending_name.clear();
                    pending_group = "默认分组".into();
                    pending_logo.clear();
                    pending_ua.clear();
                    pending_ref.clear();
                    pending_tvg_id.clear();
                    pending_epg_url.clear();
                    pending_catchup.clear();
                }
            }
        }

        tx.commit()?;
        Ok(imported)
    }

    fn run_iptv_query(
        &self,
        conn: &Connection,
        req: IptvListRequest<'_>,
        use_fts: bool,
    ) -> rusqlite::Result<(Vec<IptvChannel>, Option<i64>, bool)> {
        let mut from_join = String::from("FROM iptv_channels c");
        let mut wheres: Vec<String> = Vec::new();
        let mut binds: Vec<rusqlite::types::Value> = Vec::new();

        if let Some(g) = req
            .group
            .map(str::trim)
            .filter(|s| !s.is_empty() && *s != "全部")
        {
            wheres.push("c.group_name = ?".into());
            binds.push(rusqlite::types::Value::Text(g.to_string()));
        }
        if let Some(q) = req.query.map(str::trim).filter(|s| !s.is_empty()) {
            if use_fts {
                from_join.push_str(" INNER JOIN iptv_channels_fts f ON f.rowid = c.id");
                wheres.push("iptv_channels_fts MATCH ?".into());
                if self.has_trigram_fts {
                    let escaped = q.replace('"', "\"\"");
                    binds.push(rusqlite::types::Value::Text(format!("\"{escaped}\"")));
                } else {
                    let toks: Vec<String> = q
                        .split(|ch: char| !ch.is_alphanumeric())
                        .filter(|w| !w.is_empty())
                        .map(|w| format!("\"{w}\"*"))
                        .collect();
                    binds.push(rusqlite::types::Value::Text(toks.join(" AND ")));
                }
            } else {
                wheres.push(
                    "(c.name LIKE ? ESCAPE '\\' OR c.group_name LIKE ? ESCAPE '\\' OR c.tvg_id LIKE ? ESCAPE '\\')".into(),
                );
                let like = format!("%{}%", escape_like(q));
                binds.push(rusqlite::types::Value::Text(like.clone()));
                binds.push(rusqlite::types::Value::Text(like.clone()));
                binds.push(rusqlite::types::Value::Text(like));
            }
        }

        if let Some(cursor) = req.cursor {
            if cursor.after_fav {
                wheres.push("(c.is_favorite < 1 OR (c.is_favorite = 1 AND c.id > ?))".into());
            } else {
                wheres.push("c.is_favorite = 0 AND c.id > ?".into());
            }
            binds.push(rusqlite::types::Value::Integer(cursor.after_id));
        }

        let where_sql = if wheres.is_empty() {
            String::new()
        } else {
            format!(" WHERE {}", wheres.join(" AND "))
        };
        let params_refs: Vec<&dyn rusqlite::ToSql> =
            binds.iter().map(|v| v as &dyn rusqlite::ToSql).collect();
        let offset_clause = if req.cursor.is_none() && req.offset > 0 {
            format!(" OFFSET {}", req.offset)
        } else {
            String::new()
        };

        if req.limit == 0 {
            if req.include_meta {
                let count_sql = format!("SELECT COUNT(*) {from_join}{where_sql}");
                let total: i64 =
                    conn.query_row(&count_sql, params_refs.as_slice(), |r| r.get(0))?;
                let has_more = (req.offset as i64) < total;
                return Ok((Vec::new(), Some(total), has_more));
            }
            let probe_sql = format!(
                "SELECT 1 {from_join}{where_sql} ORDER BY c.is_favorite DESC, c.id ASC LIMIT 1{offset_clause}"
            );
            let has_more = match conn.query_row(&probe_sql, params_refs.as_slice(), |_| Ok(())) {
                Ok(()) => true,
                Err(rusqlite::Error::QueryReturnedNoRows) => false,
                Err(e) => return Err(e),
            };
            return Ok((Vec::new(), None, has_more));
        }

        let eff_limit = req.limit.min(10_000);
        let probe_limit = eff_limit + 1;
        let total = if req.include_meta {
            let count_sql = format!("SELECT COUNT(*) {from_join}{where_sql}");
            Some(conn.query_row(&count_sql, params_refs.as_slice(), |r| r.get(0))?)
        } else {
            None
        };
        let select_sql = format!(
            "SELECT c.id, c.name, c.group_name, c.url, c.is_favorite, c.logo_url, c.user_agent, c.referrer, c.tvg_id, c.epg_url, c.catchup \
             {from_join}{where_sql} ORDER BY c.is_favorite DESC, c.id ASC LIMIT {probe_limit}{offset_clause}"
        );
        let mut stmt = conn.prepare(&select_sql)?;
        let rows = stmt.query_map(params_refs.as_slice(), |row| {
            Ok(IptvChannel {
                id: row.get(0)?,
                name: row.get(1)?,
                group_name: row.get(2)?,
                url: row.get(3)?,
                is_favorite: row.get::<_, i64>(4)? != 0,
                logo_url: row.get::<_, Option<String>>(5)?.unwrap_or_default(),
                user_agent: row.get::<_, Option<String>>(6)?.unwrap_or_default(),
                referrer: row.get::<_, Option<String>>(7)?.unwrap_or_default(),
                tvg_id: row.get::<_, Option<String>>(8)?.unwrap_or_default(),
                epg_url: row.get::<_, Option<String>>(9)?.unwrap_or_default(),
                catchup: row.get::<_, Option<String>>(10)?.unwrap_or_default(),
                now_title: String::new(),
                now_start: String::new(),
                now_end: String::new(),
                next_title: String::new(),
                next_start: String::new(),
            })
        })?;
        let mut channels = rows.collect::<rusqlite::Result<Vec<_>>>()?;
        let has_more = channels.len() > eff_limit;
        if has_more {
            channels.truncate(eff_limit);
        }
        Ok((channels, total, has_more))
    }

    fn format_utc_rfc3339(ts: i64) -> String {
        DateTime::<Utc>::from_timestamp(ts, 0)
            .map(|dt| dt.to_rfc3339_opts(SecondsFormat::Secs, true))
            .unwrap_or_default()
    }

    fn enrich_iptv_now_next(
        conn: &Connection,
        channels: &mut [IptvChannel],
        now_utc: i64,
    ) -> rusqlite::Result<()> {
        let mut distinct_ids: Vec<String> = Vec::new();
        let mut seen: HashSet<String> = HashSet::new();
        for ch in channels.iter() {
            let id = ch.tvg_id.trim();
            if !id.is_empty() && seen.insert(id.to_string()) {
                distinct_ids.push(id.to_string());
            }
        }
        if distinct_ids.is_empty() {
            return Ok(());
        }

        let mut now_stmt = conn.prepare_cached(
            "SELECT title, start_utc, end_utc FROM iptv_epg_programs \
             WHERE tvg_id = ?1 AND start_utc <= ?2 AND end_utc > ?2 \
             ORDER BY start_utc DESC LIMIT 1",
        )?;
        let mut next_stmt = conn.prepare_cached(
            "SELECT title, start_utc FROM iptv_epg_programs \
             WHERE tvg_id = ?1 AND start_utc >= ?2 AND end_utc > ?2 \
             ORDER BY start_utc ASC LIMIT 1",
        )?;

        type NowNextMeta = (String, String, String, String, String);
        let mut lookup: HashMap<String, NowNextMeta> = HashMap::with_capacity(distinct_ids.len());
        for tvg_id in distinct_ids {
            let now_row: Option<(String, i64, i64)> = match now_stmt
                .query_row(params![&tvg_id, now_utc], |r| {
                    Ok((r.get(0)?, r.get(1)?, r.get(2)?))
                }) {
                Ok(v) => Some(v),
                Err(rusqlite::Error::QueryReturnedNoRows) => None,
                Err(e) => return Err(e),
            };
            let next_floor = now_row
                .as_ref()
                .map(|(_, _, end)| *end)
                .unwrap_or_else(|| now_utc.saturating_add(1));
            let next_row: Option<(String, i64)> = match next_stmt
                .query_row(params![&tvg_id, next_floor], |r| Ok((r.get(0)?, r.get(1)?)))
            {
                Ok(v) => Some(v),
                Err(rusqlite::Error::QueryReturnedNoRows) => None,
                Err(e) => return Err(e),
            };
            let (now_title, now_start, now_end) = match now_row {
                Some((t, s, e)) => (t, Self::format_utc_rfc3339(s), Self::format_utc_rfc3339(e)),
                None => (String::new(), String::new(), String::new()),
            };
            let (next_title, next_start) = match next_row {
                Some((t, s)) => (t, Self::format_utc_rfc3339(s)),
                None => (String::new(), String::new()),
            };
            lookup.insert(
                tvg_id,
                (now_title, now_start, now_end, next_title, next_start),
            );
        }

        for ch in channels.iter_mut() {
            if let Some((nt, ns, ne, xt, xs)) = lookup.get(ch.tvg_id.trim()) {
                ch.now_title = nt.clone();
                ch.now_start = ns.clone();
                ch.now_end = ne.clone();
                ch.next_title = xt.clone();
                ch.next_start = xs.clone();
            }
        }
        Ok(())
    }

    #[cfg(test)]
    pub fn list_iptv(
        &self,
        group: Option<&str>,
        query: Option<&str>,
        limit: usize,
        offset: usize,
    ) -> rusqlite::Result<(Vec<IptvChannel>, Vec<String>, i64)> {
        self.list_iptv_at(group, query, limit, offset, Utc::now().timestamp())
    }

    #[cfg(test)]
    pub fn list_iptv_at(
        &self,
        group: Option<&str>,
        query: Option<&str>,
        limit: usize,
        offset: usize,
        now_utc: i64,
    ) -> rusqlite::Result<(Vec<IptvChannel>, Vec<String>, i64)> {
        let page = self.list_iptv_page_at(
            IptvListRequest {
                group,
                query,
                limit,
                offset,
                cursor: None,
                include_meta: true,
            },
            now_utc,
        )?;
        Ok((
            page.channels,
            page.groups.unwrap_or_else(|| vec!["全部".to_string()]),
            page.total.unwrap_or(0),
        ))
    }

    pub fn list_iptv_page(&self, req: IptvListRequest<'_>) -> rusqlite::Result<IptvListPage> {
        self.list_iptv_page_at(req, Utc::now().timestamp())
    }

    pub fn list_iptv_page_at(
        &self,
        req: IptvListRequest<'_>,
        now_utc: i64,
    ) -> rusqlite::Result<IptvListPage> {
        let conn = self.lock_reader();
        let eff_include_meta = req.include_meta && req.cursor.is_none() && req.offset == 0;
        let groups = if eff_include_meta {
            let mut groups = vec!["全部".to_string()];
            let mut gstmt = conn
                .prepare("SELECT DISTINCT group_name FROM iptv_channels ORDER BY group_name ASC")?;
            let grows = gstmt.query_map([], |r| r.get::<_, String>(0))?;
            for g in grows {
                let g = g?;
                if !g.is_empty() && g != "全部" {
                    groups.push(g);
                }
            }
            Some(groups)
        } else {
            None
        };

        let trimmed_q = req.query.map(str::trim).filter(|s| !s.is_empty());
        let eff_req = IptvListRequest {
            query: trimmed_q,
            include_meta: eff_include_meta,
            ..req
        };
        let can_use_fts = trimmed_q.is_some_and(|q| {
            if self.has_trigram_fts {
                q.chars().count() >= 3
            } else {
                q.chars().any(char::is_alphanumeric)
            }
        });

        if can_use_fts
            && let Ok((mut channels, total, has_more)) = self.run_iptv_query(&conn, eff_req, true)
            && (total.unwrap_or(0) > 0
                || !channels.is_empty()
                || trimmed_q.is_some_and(|q| q.chars().all(char::is_alphanumeric)))
        {
            Self::enrich_iptv_now_next(&conn, &mut channels, now_utc)?;
            return Ok(IptvListPage {
                channels,
                groups,
                total,
                has_more,
            });
        }

        let (mut channels, total, has_more) = self.run_iptv_query(&conn, eff_req, false)?;
        Self::enrich_iptv_now_next(&conn, &mut channels, now_utc)?;
        Ok(IptvListPage {
            channels,
            groups,
            total,
            has_more,
        })
    }

    pub fn list_distinct_iptv_epg_urls(&self) -> rusqlite::Result<Vec<String>> {
        let conn = self.lock_reader();
        let mut stmt = conn.prepare(
            "SELECT DISTINCT epg_url FROM iptv_channels WHERE epg_url != '' ORDER BY epg_url ASC",
        )?;
        let rows = stmt.query_map([], |r| r.get::<_, String>(0))?;
        let mut urls = Vec::new();
        let mut seen = HashSet::new();
        for row in rows {
            let raw = row?;
            for part in raw.split(',') {
                let u = part.trim();
                if (u.starts_with("http://") || u.starts_with("https://"))
                    && seen.insert(u.to_string())
                {
                    urls.push(u.to_string());
                }
            }
        }
        Ok(urls)
    }

    pub fn replace_iptv_epg_programs(
        &self,
        source_url: &str,
        programs: &[EpgProgram],
        now_utc: i64,
    ) -> rusqlite::Result<usize> {
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        tx.execute(
            "DELETE FROM iptv_epg_programs WHERE end_utc <= ?1",
            params![now_utc],
        )?;
        tx.execute(
            "DELETE FROM iptv_epg_programs WHERE source_url = ?1",
            params![source_url],
        )?;
        let mut inserted = 0usize;
        {
            let mut stmt = tx.prepare_cached(
                "INSERT OR REPLACE INTO iptv_epg_programs \
                 (tvg_id, start_utc, end_utc, title, description, source_url) \
                 VALUES (?1, ?2, ?3, ?4, ?5, ?6)",
            )?;
            for prog in programs {
                if prog.end_utc <= now_utc || prog.end_utc <= prog.start_utc {
                    continue;
                }
                stmt.execute(params![
                    prog.tvg_id,
                    prog.start_utc,
                    prog.end_utc,
                    prog.title,
                    prog.description,
                    source_url
                ])?;
                inserted += 1;
            }
        }
        tx.commit()?;
        Ok(inserted)
    }

    pub fn prune_expired_iptv_epg(&self, now_utc: i64) -> rusqlite::Result<usize> {
        let conn = self.lock_conn();
        conn.execute(
            "DELETE FROM iptv_epg_programs WHERE end_utc <= ?1",
            params![now_utc],
        )
    }

    #[cfg(test)]
    pub fn explain_iptv_search_plan(&self, query: &str) -> rusqlite::Result<Vec<String>> {
        let conn = self.lock_reader();
        let escaped = query.replace('"', "\"\"");
        let fts_expr = if self.has_trigram_fts {
            format!("\"{escaped}\"")
        } else {
            format!("\"{escaped}\"*")
        };
        let mut stmt = conn.prepare(
            "EXPLAIN QUERY PLAN SELECT c.id FROM iptv_channels c INNER JOIN iptv_channels_fts f ON f.rowid = c.id WHERE iptv_channels_fts MATCH ?1",
        )?;
        let rows = stmt.query_map(params![fts_expr], |r| r.get::<_, String>(3))?;
        rows.collect::<rusqlite::Result<Vec<_>>>()
    }

    pub fn toggle_iptv_fav(&self, id: i64) -> rusqlite::Result<bool> {
        let conn = self.lock_conn();
        let updated: i64 = conn.query_row(
            "UPDATE iptv_channels SET is_favorite = 1 - is_favorite WHERE id = ?1 RETURNING is_favorite",
            params![id],
            |r| r.get(0),
        )?;
        Ok(updated != 0)
    }

    pub fn clear_iptv(&self) -> rusqlite::Result<()> {
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        tx.execute("DELETE FROM iptv_channels", [])?;
        tx.execute("DELETE FROM iptv_epg_programs", [])?;
        tx.commit()?;
        Ok(())
    }

    // Settings
    pub fn try_get_setting(&self, key: &str) -> rusqlite::Result<Option<String>> {
        let conn = self.lock_reader();
        match conn.query_row(
            "SELECT value FROM app_settings WHERE key = ?1",
            params![key],
            |r| r.get(0),
        ) {
            Ok(v) => Ok(Some(v)),
            Err(rusqlite::Error::QueryReturnedNoRows) => Ok(None),
            Err(e) => Err(e),
        }
    }

    pub fn get_setting(&self, key: &str) -> Option<String> {
        self.try_get_setting(key).ok().flatten()
    }

    pub fn try_get_all_settings(&self) -> rusqlite::Result<HashMap<String, String>> {
        let conn = self.lock_reader();
        let mut stmt = conn.prepare("SELECT key, value FROM app_settings")?;
        let rows = stmt.query_map([], |r| Ok((r.get::<_, String>(0)?, r.get::<_, String>(1)?)))?;
        let mut map = HashMap::new();
        for row in rows {
            let (k, v) = row?;
            if k == crate::config::CONFIG_SCHEMA_VERSION_KEY || k.starts_with("_secret_ref:") {
                continue;
            }
            map.insert(k, v);
        }
        Ok(map)
    }

    pub fn set_provider_secret(
        &self,
        secret_key: &str,
        secret: &str,
    ) -> rusqlite::Result<(String, Option<String>)> {
        let setting_key = format!("_secret_ref:{secret_key}");
        let trimmed = secret.trim();
        if trimmed.is_empty() {
            let _ = self.secret_store.delete(secret_key);
            self.memory_secrets
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .remove(secret_key);
            let conn = self.lock_conn();
            conn.execute(
                "DELETE FROM app_settings WHERE key = ?1",
                params![setting_key],
            )?;
            return Ok(("none".to_string(), None));
        }

        let (sentinel, storage, warning) = match self.secret_store.store(secret_key, trimmed) {
            Ok(()) => {
                self.memory_secrets
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .remove(secret_key);
                (
                    format!("{KEYRING_SENTINEL_PREFIX}{secret_key}"),
                    "keyring".to_string(),
                    None,
                )
            }
            Err(reason) => {
                self.memory_secrets
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .insert(secret_key.to_string(), trimmed.to_string());
                (
                    format!("{MEMORY_SECRET_SENTINEL_PREFIX}{secret_key}"),
                    "memory".to_string(),
                    Some(format!(
                        "系统钥匙串不可用（{reason}）：API Key 仅在当前会话内存中保留，未明文写入磁盘"
                    )),
                )
            }
        };

        self.set_setting(&setting_key, &sentinel)?;
        Ok((storage, warning))
    }

    pub fn get_provider_secret(&self, secret_key: &str) -> Option<String> {
        let setting_key = format!("_secret_ref:{secret_key}");
        let stored = self.get_setting(&setting_key)?;
        let resolved = self.resolve_stored_secret(&stored);
        if resolved.trim().is_empty() {
            None
        } else {
            Some(resolved)
        }
    }

    pub fn provider_secret_status(&self, secret_key: &str) -> (bool, String) {
        let setting_key = format!("_secret_ref:{secret_key}");
        let Some(stored) = self.get_setting(&setting_key) else {
            return (false, "none".to_string());
        };
        let storage = Self::classify_secret_storage(&stored);
        let resolved = self.resolve_stored_secret(&stored);
        let configured = !resolved.trim().is_empty();
        (
            configured,
            if configured {
                storage
            } else {
                "none".to_string()
            },
        )
    }

    pub fn get_all_settings(&self) -> HashMap<String, String> {
        self.try_get_all_settings().unwrap_or_default()
    }

    pub fn set_setting(&self, key: &str, value: &str) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute(
            "INSERT INTO app_settings (key, value) VALUES (?1, ?2) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
            params![key, value],
        )?;
        Ok(())
    }

    pub fn reset_settings(&self) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute("DELETE FROM app_settings", [])?;
        Ok(())
    }

    pub fn apply_settings(&self, values: &[(String, String)]) -> rusqlite::Result<()> {
        self.replace_all_settings(values, false)
    }

    pub fn replace_all_settings(
        &self,
        values: &[(String, String)],
        clear_existing: bool,
    ) -> rusqlite::Result<()> {
        let mut conn = self.lock_conn();
        let transaction = conn.transaction()?;
        if clear_existing {
            transaction.execute("DELETE FROM app_settings", [])?;
        }
        {
            let mut statement = transaction.prepare_cached(
                "INSERT INTO app_settings (key, value) VALUES (?1, ?2) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
            )?;
            for (key, value) in values {
                statement.execute(params![key, value])?;
            }
        }
        transaction.execute(
            "INSERT INTO config_meta (key, value) VALUES ('schema_version', ?1) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
            params![crate::config::SCHEMA_VERSION.to_string()],
        )?;
        transaction.commit()
    }

    pub fn config_migration_info(&self) -> rusqlite::Result<crate::config::ConfigMigrationInfo> {
        let conn = self.lock_reader();
        let schema_version = conn
            .query_row(
                "SELECT value FROM config_meta WHERE key = 'schema_version'",
                [],
                |r| r.get::<_, String>(0),
            )
            .ok()
            .and_then(|s| s.trim().parse::<u64>().ok())
            .unwrap_or(crate::config::SCHEMA_VERSION);
        let migrated_from = conn
            .query_row(
                "SELECT value FROM config_meta WHERE key = 'migrated_from'",
                [],
                |r| r.get::<_, String>(0),
            )
            .ok()
            .and_then(|s| s.trim().parse::<u64>().ok())
            .unwrap_or(schema_version);
        let warnings = conn
            .query_row(
                "SELECT value FROM config_meta WHERE key = 'migration_warnings'",
                [],
                |r| r.get::<_, String>(0),
            )
            .ok()
            .and_then(|raw| serde_json::from_str::<Vec<String>>(&raw).ok())
            .unwrap_or_default();
        Ok(crate::config::ConfigMigrationInfo {
            schema_version,
            migrated_from,
            warnings,
        })
    }

    pub fn upsert_extension_status(
        &self,
        rec: &crate::config::ExtensionStatusRecord,
    ) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute(
            r#"
            INSERT INTO extension_statuses
                (extension_id, manifest_file, status, reason, compile_log, shader_file, updated_at)
            VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)
            ON CONFLICT(extension_id) DO UPDATE SET
                manifest_file = CASE WHEN excluded.manifest_file != '' THEN excluded.manifest_file ELSE extension_statuses.manifest_file END,
                status = excluded.status,
                reason = excluded.reason,
                compile_log = excluded.compile_log,
                shader_file = excluded.shader_file,
                updated_at = excluded.updated_at
            "#,
            params![
                rec.id,
                rec.manifest_file,
                rec.status,
                rec.reason,
                rec.compile_log,
                rec.shader_file,
                rec.updated_at
            ],
        )?;
        Ok(())
    }

    pub fn get_extension_status(
        &self,
        extension_id: &str,
    ) -> rusqlite::Result<Option<crate::config::ExtensionStatusRecord>> {
        let conn = self.lock_reader();
        match conn.query_row(
            "SELECT extension_id, manifest_file, status, reason, compile_log, shader_file, updated_at FROM extension_statuses WHERE extension_id = ?1",
            params![extension_id],
            |r| {
                Ok(crate::config::ExtensionStatusRecord {
                    id: r.get(0)?,
                    manifest_file: r.get(1)?,
                    status: r.get(2)?,
                    reason: r.get(3)?,
                    compile_log: r.get(4)?,
                    shader_file: r.get(5)?,
                    updated_at: r.get(6)?,
                })
            },
        ) {
            Ok(rec) => Ok(Some(rec)),
            Err(rusqlite::Error::QueryReturnedNoRows) => Ok(None),
            Err(e) => Err(e),
        }
    }

    pub fn list_extension_statuses(
        &self,
    ) -> rusqlite::Result<HashMap<String, crate::config::ExtensionStatusRecord>> {
        let conn = self.lock_reader();
        let mut stmt = conn.prepare(
            "SELECT extension_id, manifest_file, status, reason, compile_log, shader_file, updated_at FROM extension_statuses",
        )?;
        let rows = stmt.query_map([], |r| {
            Ok(crate::config::ExtensionStatusRecord {
                id: r.get(0)?,
                manifest_file: r.get(1)?,
                status: r.get(2)?,
                reason: r.get(3)?,
                compile_log: r.get(4)?,
                shader_file: r.get(5)?,
                updated_at: r.get(6)?,
            })
        })?;
        let mut map = HashMap::new();
        for row in rows {
            let rec = row?;
            map.insert(rec.id.clone(), rec);
        }
        Ok(map)
    }
}

fn sqlite_table_exists(conn: &Connection, table: &str) -> bool {
    conn.query_row(
        "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?1 LIMIT 1",
        params![table],
        |_| Ok(()),
    )
    .is_ok()
}

fn config_schema_error(msg: String) -> rusqlite::Error {
    rusqlite::Error::ToSqlConversionFailure(Box::new(std::io::Error::new(
        std::io::ErrorKind::InvalidData,
        msg,
    )))
}

fn check_future_config_schema_version(conn: &Connection) -> rusqlite::Result<()> {
    if sqlite_table_exists(conn, "config_meta")
        && let Ok(raw) = conn.query_row(
            "SELECT value FROM config_meta WHERE key = 'schema_version'",
            [],
            |r| r.get::<_, String>(0),
        )
    {
        crate::config::validate_stored_schema_version(&raw).map_err(config_schema_error)?;
    }
    if sqlite_table_exists(conn, "app_settings")
        && let Ok(raw) = conn.query_row(
            "SELECT value FROM app_settings WHERE key = ?1",
            params![crate::config::CONFIG_SCHEMA_VERSION_KEY],
            |r| r.get::<_, String>(0),
        )
    {
        crate::config::validate_stored_schema_version(&raw).map_err(config_schema_error)?;
    }
    Ok(())
}

fn migrate_config_schema_on_conn(conn: &mut Connection) -> rusqlite::Result<()> {
    let meta_ver = conn
        .query_row(
            "SELECT value FROM config_meta WHERE key = 'schema_version'",
            [],
            |r| r.get::<_, String>(0),
        )
        .ok();
    let legacy_ver = conn
        .query_row(
            "SELECT value FROM app_settings WHERE key = ?1",
            params![crate::config::CONFIG_SCHEMA_VERSION_KEY],
            |r| r.get::<_, String>(0),
        )
        .ok();

    let mut current_ver: Option<u64> = None;
    for raw in [meta_ver.as_deref(), legacy_ver.as_deref()]
        .into_iter()
        .flatten()
    {
        let parsed =
            crate::config::validate_stored_schema_version(raw).map_err(config_schema_error)?;
        current_ver = Some(current_ver.map_or(parsed, |prev| prev.max(parsed)));
    }

    if current_ver == Some(crate::config::SCHEMA_VERSION)
        && meta_ver.is_some()
        && legacy_ver.is_none()
    {
        return Ok(());
    }

    let from_ver = current_ver.unwrap_or(0);
    let tx = conn.transaction()?;
    let mut warnings = Vec::new();
    if from_ver < crate::config::SCHEMA_VERSION {
        let mut raw_map = HashMap::new();
        {
            let mut stmt = tx.prepare("SELECT key, value FROM app_settings")?;
            let rows =
                stmt.query_map([], |r| Ok((r.get::<_, String>(0)?, r.get::<_, String>(1)?)))?;
            for row in rows {
                let (k, v) = row?;
                if k != crate::config::CONFIG_SCHEMA_VERSION_KEY {
                    raw_map.insert(k, v);
                }
            }
        }
        let outcome = crate::config::migrate_stored_v0_to_v1(&raw_map);
        if !outcome.updated.is_empty() {
            let mut upd = tx.prepare(
                "INSERT INTO app_settings (key, value) VALUES (?1, ?2) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
            )?;
            for (k, v) in &outcome.updated {
                upd.execute(params![k, v])?;
            }
        }
        warnings = outcome.warnings;
    }
    if legacy_ver.is_some() {
        tx.execute(
            "DELETE FROM app_settings WHERE key = ?1",
            params![crate::config::CONFIG_SCHEMA_VERSION_KEY],
        )?;
    }
    let warnings_json = serde_json::to_string(&warnings).unwrap_or_else(|_| "[]".into());
    tx.execute(
        "INSERT INTO config_meta (key, value) VALUES ('schema_version', ?1) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
        params![crate::config::SCHEMA_VERSION.to_string()],
    )?;
    tx.execute(
        "INSERT INTO config_meta (key, value) VALUES ('migrated_from', ?1) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
        params![from_ver.to_string()],
    )?;
    tx.execute(
        "INSERT INTO config_meta (key, value) VALUES ('migration_warnings', ?1) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
        params![warnings_json],
    )?;
    tx.commit()
}

fn escape_like(s: &str) -> String {
    s.replace('\\', "\\\\")
        .replace('%', "\\%")
        .replace('_', "\\_")
}

fn extract_attr(line: &str, attr: &str) -> Option<String> {
    // Only scan the attribute header before the first unquoted comma (never bleed into channel title!)
    let mut in_q: Option<char> = None;
    let mut header_end = line.len();
    for (idx, ch) in line.char_indices() {
        match in_q {
            Some(q) if ch == q => in_q = None,
            None if ch == '"' || ch == '\'' => in_q = Some(ch),
            None if ch == ',' => {
                header_end = idx;
                break;
            }
            _ => {}
        }
    }
    let header = &line[..header_end];
    let lower_hdr = header.to_ascii_lowercase();
    let lower_attr = attr.to_ascii_lowercase();
    let bytes = lower_hdr.as_bytes();
    let mut offset = 0usize;
    while let Some(pos) = lower_hdr[offset..].find(&lower_attr) {
        let abs = offset + pos;
        let boundary_ok = abs == 0 || matches!(bytes[abs - 1], b' ' | b'\t' | b':' | b';');
        let after_key = abs + lower_attr.len();
        if boundary_ok && after_key < header.len() && bytes[after_key] == b'=' {
            let val_slice = &header[after_key + 1..];
            if let Some(first_ch) = val_slice.chars().next()
                && (first_ch == '"' || first_ch == '\'')
            {
                let inner = &val_slice[1..];
                if let Some(end) = inner.find(first_ch) {
                    let v = inner[..end].trim();
                    if !v.is_empty() {
                        return Some(v.to_string());
                    }
                    return None;
                }
            }
        }
        offset = after_key;
    }
    None
}

fn extract_extinf_title(line: &str) -> Option<String> {
    let mut in_q: Option<char> = None;
    for (idx, ch) in line.char_indices() {
        match in_q {
            Some(q) if ch == q => in_q = None,
            None if ch == '"' || ch == '\'' => in_q = Some(ch),
            None if ch == ',' => {
                let title = line[idx + 1..].trim();
                if !title.is_empty() {
                    return Some(title.to_string());
                }
            }
            _ => {}
        }
    }
    None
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

#[cfg(test)]
mod tests {
    use super::*;

    fn cleanup_db(p: &std::path::Path) {
        let _ = std::fs::remove_file(p);
        let s = p.to_string_lossy();
        let _ = std::fs::remove_file(format!("{s}-wal"));
        let _ = std::fs::remove_file(format!("{s}-shm"));
    }

    fn temp_db(tag: &str) -> (LibraryDb, std::path::PathBuf) {
        let p = std::env::temp_dir().join(format!("luma_db_test_{tag}_{}.db", std::process::id()));
        cleanup_db(&p);
        let db = LibraryDb::open(&p).expect("open db");
        (db, p)
    }

    #[test]
    fn fts5_10k_rows_uses_virtual_table_index_not_full_scan() {
        let (db, path) = temp_db("fts10k");
        let mut items = Vec::with_capacity(10_000);
        for i in 0..10_000 {
            items.push(MediaItem {
                id: 0,
                path: format!("/media/movies/Movie_{i:05}.mkv"),
                title: if i == 7777 {
                    "Interstellar Quantum Odyssey".into()
                } else {
                    format!("Sample Film Number {i}")
                },
                year: Some(2020),
                season_episode: if i == 8888 {
                    Some("S03E09".into())
                } else {
                    None
                },
                container: "mkv".into(),
                badges: if i == 7777 {
                    vec!["4K".into(), "DV".into()]
                } else {
                    vec!["1080P".into()]
                },
                size_bytes: 1000,
                resume_sec: 0.0,
                duration_sec: 7200.0,
                progress: 0.0,
                is_favorite: false,
                is_watched: false,
                last_played_at: None,
                folder_root: "/media/movies".into(),
                poster_path: String::new(),
                backdrop_path: String::new(),
                source_id: 0,
                is_extra: false,
                ..Default::default()
            });
        }
        db.batch_sync_folder("/media/movies", &items).unwrap();

        let plan = db.explain_search_plan("Interstellar").unwrap();
        let joined = plan.join(" | ");
        assert!(
            joined.contains("VIRTUAL TABLE INDEX")
                && joined.contains("SEARCH m USING INTEGER PRIMARY KEY"),
            "Expected FTS5 virtual table index scan, got: {joined}"
        );
        assert!(
            !joined.contains("SCAN m"),
            "Unexpected full scan of media_items: {joined}"
        );

        let hits = db
            .list_media(Some("Interstellar"), None, None, 50, 0)
            .unwrap();
        assert_eq!(hits.len(), 1);
        assert_eq!(hits[0].title, "Interstellar Quantum Odyssey");

        let ep_hits = db.list_media(Some("S03E09"), None, None, 50, 0).unwrap();
        assert_eq!(ep_hits.len(), 1);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn live_stream_with_query_params_blocked_and_eof_resets_resume() {
        let (db, path) = temp_db("live_eof");
        db.save_progress(
            "http://iptv.test/live/ch1.m3u8?token=xyz999",
            "Live CH1",
            45.0,
            3600.0,
            0,
            false,
        )
        .unwrap();
        assert_eq!(
            db.item_count(),
            0,
            "Live stream with ?token polluted media_items!"
        );

        // Natural EOF passes position=0.0 with completed=true -> MUST mark is_watched=true and resume_sec=0.0!
        db.save_progress("/media/film.mkv", "Film", 0.0, 10.0, 0, true)
            .unwrap();
        let hist = db.list_history().unwrap();
        assert_eq!(hist.len(), 1);
        assert_eq!(
            hist[0].resume_sec, 0.0,
            "EOF should reset resume_sec to 0.0"
        );
        assert!(
            hist[0].is_watched,
            "Natural EOF with completed=true MUST mark watched!"
        );

        // Remote NAS stream appears in history, but NEVER pollutes local library wall / Hero!
        db.save_progress(
            "http://192.168.1.5:5244/dav/RemoteFilm.mkv",
            "Remote NAS 4K",
            120.0,
            3600.0,
            2,
            false,
        )
        .unwrap();
        let lib = db.list_media(None, None, None, 50, 0).unwrap();
        assert!(
            !lib.iter().any(|m| m.path.contains("RemoteFilm.mkv")),
            "Remote playback history MUST NOT pollute local library wall!"
        );
        let hist2 = db.list_history().unwrap();
        assert!(hist2.iter().any(|m| m.path.contains("RemoteFilm.mkv")));

        // Credential redaction strips user:pass@ and api_key=
        let cleaned = redact_url_credentials(
            "https://admin:hunter2@nas.local:5244/dav/a.mkv?api_key=abc&static=true",
        );
        assert_eq!(cleaned, "https://nas.local:5244/dav/a.mkv?static=true");

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn fts5_hyphenated_and_mixed_cjk_badge_queries_hit_without_parent_dir_leak() {
        let (db, path) = temp_db("fts_hyphen_cjk");
        let make = |p: &str, t: &str, badges: Vec<&str>, extra: bool| MediaItem {
            id: 0,
            path: p.into(),
            title: t.into(),
            year: Some(2023),
            season_episode: None,
            container: "mkv".into(),
            badges: badges.into_iter().map(str::to_string).collect(),
            size_bytes: 100,
            resume_sec: 0.0,
            duration_sec: 120.0,
            progress: 0.0,
            is_favorite: false,
            is_watched: false,
            last_played_at: None,
            folder_root: "/movies".into(),
            poster_path: String::new(),
            backdrop_path: String::new(),
            source_id: 0,
            is_extra: extra,
            ..Default::default()
        };
        let items = vec![
            make(
                "/movies/Spider-Man.Across.the.Spider-Verse.2023.mkv",
                "Spider-Man Across the Spider-Verse",
                vec!["4K", "HDR"],
                false,
            ),
            make("/movies/WALL-E.2008.mkv", "WALL-E", vec!["1080P"], false),
            make(
                "/movies/流浪地球2.2023.2160p.HDR.mkv",
                "流浪地球2",
                vec!["4K", "HDR"],
                false,
            ),
            make(
                "/movies/[H-Enc] Chou Kaguya-hime! (BDRip 1080p HEVC FLAC)/Chou Kaguya-hime!.mkv",
                "Chou Kaguya-hime!",
                vec!["1080P", "HEVC", "FLAC"],
                false,
            ),
            make(
                "/movies/[H-Enc] Chou Kaguya-hime! (BDRip 1080p HEVC FLAC)/Extra/Menu.mkv",
                "Menu",
                vec![],
                true,
            ),
        ];
        db.batch_sync_folder("/movies", &items).unwrap();

        assert_eq!(
            db.list_media(Some("Spider-Man"), None, None, 50, 0)
                .unwrap()
                .len(),
            1
        );
        assert_eq!(
            db.list_media(Some("WALL-E"), None, None, 50, 0)
                .unwrap()
                .len(),
            1
        );
        assert_eq!(
            db.list_media(Some("地球 4K"), None, None, 50, 0)
                .unwrap()
                .len(),
            1
        );

        // Searching "FLAC" must hit ONLY the main film, NEVER Extra/Menu.mkv via parent dir name!
        let flac_hits = db.list_media(Some("FLAC"), None, None, 50, 0).unwrap();
        assert_eq!(
            flac_hits.len(),
            1,
            "Parent directory name leaked into Extra/Menu.mkv search: {flac_hits:?}"
        );
        assert_eq!(flac_hits[0].title, "Chou Kaguya-hime!");

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn folder_bookmark_escapes_wildcards_and_parent_scan_prunes_nested_ghosts() {
        let (db, path) = temp_db("wildcards_prune");
        let root = std::env::temp_dir().join(format!("luma_prune_dir_{}", std::process::id()));
        let sub = root.join("action");
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&sub).unwrap();
        let sub_file = sub.join("SubFilm.mkv");
        std::fs::write(&sub_file, b"demo").unwrap();

        let mk = |p: &str, fr: &str| MediaItem {
            id: 0,
            path: p.into(),
            title: "Film".into(),
            year: Some(2024),
            season_episode: None,
            container: "mkv".into(),
            badges: vec![],
            size_bytes: 4,
            resume_sec: 0.0,
            duration_sec: 0.0,
            progress: 0.0,
            is_favorite: false,
            is_watched: false,
            last_played_at: None,
            folder_root: fr.into(),
            poster_path: String::new(),
            backdrop_path: String::new(),
            source_id: 0,
            is_extra: false,
            ..Default::default()
        };

        // 1. Folder bookmark wildcard escaping: 100%_movies must NOT match 100_other_movies
        db.add_folder_bookmark("Pct", "/media/100%_movies").unwrap();
        db.batch_sync_folder(
            "/media/100%_movies",
            &[mk("/media/100%_movies/a.mkv", "/media/100%_movies")],
        )
        .unwrap();
        db.batch_sync_folder(
            "/media/100_other_movies",
            &[mk(
                "/media/100_other_movies/b.mkv",
                "/media/100_other_movies",
            )],
        )
        .unwrap();
        let bms = db.list_folder_bookmarks().unwrap();
        let pct_bm = bms.iter().find(|b| b.path == "/media/100%_movies").unwrap();
        assert_eq!(
            pct_bm.item_count, 1,
            "Unescaped LIKE wildcard matched 100_other_movies!"
        );

        // 2. Nested subdir ghost pruning & zero-media anti-wipe guard:
        //    - When rescanning parent discovers 0 media items (e.g. empty subdir mountpoint or README.txt only),
        //      NEVER silently prune indexed rows or lose user state.
        //    - When rescanning parent still discovers sibling media, deleted nested files MUST be pruned.
        let root_str = root.to_string_lossy().to_string();
        let sub_str = sub.to_string_lossy().to_string();
        let sf_str = sub_file.to_string_lossy().to_string();
        db.batch_sync_folder(&root_str, &[mk(&sf_str, &root_str)])
            .unwrap();
        db.batch_sync_folder(&sub_str, &[mk(&sf_str, &sub_str)])
            .unwrap();
        std::fs::remove_file(&sub_file).unwrap();
        let (_, zero_pruned) = db.batch_sync_folder(&root_str, &[]).unwrap();
        assert_eq!(
            zero_pruned, 0,
            "Zero-media parent rescan MUST NOT silently prune existing records (empty subdir may be unmounted)"
        );
        let sibling = root.join("keep.mkv");
        std::fs::write(&sibling, b"keep").unwrap();
        let sib_str = sibling.to_string_lossy().to_string();
        let (_, pruned) = db
            .batch_sync_folder(&root_str, &[mk(&sib_str, &root_str)])
            .unwrap();
        assert_eq!(
            pruned, 1,
            "Rescanning parent folder with live sibling media MUST prune deleted file from previously scanned subdir!"
        );
        let _ = std::fs::remove_file(&sibling);

        // 3. Authenticated source_id replay header resolution
        let sid = db
            .add_source(
                "MyDAV",
                "webdav",
                "http://127.0.0.1:5244/dav",
                "alice",
                "pw",
            )
            .unwrap();
        db.save_progress(
            "http://127.0.0.1:5244/dav/Film.mkv",
            "Film",
            120.0,
            3600.0,
            sid,
            false,
        )
        .unwrap();
        let (resolved_sid, hdrs) =
            db.resolve_headers_for_url("http://127.0.0.1:5244/dav/Film.mkv", 0);
        assert_eq!(resolved_sid, sid);
        assert_eq!(hdrs.len(), 1);
        assert!(hdrs[0].starts_with("Authorization: Basic "));
        // Cross-origin URL must NEVER get headers even if source_id passed
        let (_, bad_hdrs) = db.resolve_headers_for_url("http://evil.host:9999/dav/Film.mkv", sid);
        assert!(bad_hdrs.is_empty());

        let _ = std::fs::remove_dir_all(&root);
        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn rescan_preserves_probed_badges_and_batch_ops_work() {
        let (db, path) = temp_db("rescan_badges_batch");
        let mk = |p: &str, title: &str, badges: Vec<&str>| MediaItem {
            id: 0,
            path: p.into(),
            title: title.into(),
            year: Some(2026),
            season_episode: Some("S01E01".into()),
            container: "mkv".into(),
            badges: badges.into_iter().map(str::to_string).collect(),
            size_bytes: 1024,
            resume_sec: 0.0,
            duration_sec: 0.0,
            progress: 0.0,
            is_favorite: false,
            is_watched: false,
            last_played_at: None,
            folder_root: "/anime".into(),
            poster_path: String::new(),
            backdrop_path: String::new(),
            source_id: 0,
            is_extra: false,
            ..Default::default()
        };

        // 1. Initial scan + background ffprobe adds 10-bit & duration
        let p1 = "/anime/Chou Kaguya-hime!.mkv";
        let p2 = "/anime/Chou Kaguya-hime! Ep2.mkv";
        db.batch_sync_folder(
            "/anime",
            &[
                mk(p1, "Chou Kaguya-hime!", vec!["1080P", "HEVC", "FLAC"]),
                mk(p2, "Chou Kaguya-hime! Ep2", vec!["1080P", "HEVC"]),
            ],
        )
        .unwrap();
        let missing_before = db.paths_missing_duration(&[p1.into(), p2.into()]);
        assert_eq!(missing_before.len(), 2);

        db.update_probed_metadata(p1, None, Some(8575.7), &["10-bit".into()], Some("#2d5a7b"))
            .unwrap();
        let missing_after = db.paths_missing_duration(&[p1.into(), p2.into()]);
        assert!(!missing_after.contains(p1));
        assert!(missing_after.contains(p2));

        // 2. Second scan of same directory MUST NOT erase probed 10-bit badge or FTS5 match!
        db.batch_sync_folder(
            "/anime",
            &[
                mk(p1, "Chou Kaguya-hime!", vec!["1080P", "HEVC", "FLAC"]),
                mk(p2, "Chou Kaguya-hime! Ep2", vec!["1080P", "HEVC"]),
            ],
        )
        .unwrap();
        let hits = db
            .list_media(Some("10-bit"), Some("all"), None, 20, 0)
            .unwrap();
        assert_eq!(hits.len(), 1);
        assert_eq!(hits[0].path, p1);
        assert!(hits[0].badges.iter().any(|b| b == "10-bit"));

        // 3. Batch favorite & watched update all episodes in one transaction
        let ep_paths = vec![p1.to_string(), p2.to_string()];
        assert_eq!(db.set_favorite_batch(&ep_paths, true, 0).unwrap(), 2);
        assert_eq!(db.set_watched_batch(&ep_paths, true).unwrap(), 2);
        let favs = db.list_favorites().unwrap();
        assert_eq!(favs.len(), 2);
        let all = db.list_media(None, Some("all"), None, 20, 0).unwrap();
        assert!(all.iter().all(|m| m.is_favorite && m.is_watched));

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn wal_read_pool_serves_reads_without_blocking_on_writer_lock() {
        let path =
            std::env::temp_dir().join(format!("luma-wal-read-pool-{}.db", std::process::id()));
        cleanup_db(&path);
        let db = LibraryDb::open(&path).unwrap();
        assert_eq!(READ_POOL_SIZE, 2);
        assert_eq!(db.read_pool_len(), READ_POOL_SIZE);

        // Verify bounded per-connection cache_size and mmap_size pragmas
        {
            let wconn = db.lock_conn();
            let w_cache: i64 = wconn
                .pragma_query_value(None, "cache_size", |r| r.get(0))
                .unwrap();
            let w_mmap: i64 = wconn
                .pragma_query_value(None, "mmap_size", |r| r.get(0))
                .unwrap();
            assert_eq!(w_cache, WRITE_CACHE_SIZE_KIB);
            assert_eq!(w_mmap, MMAP_SIZE_BYTES);
        }
        {
            let rconn = db.lock_reader();
            let r_cache: i64 = rconn
                .pragma_query_value(None, "cache_size", |r| r.get(0))
                .unwrap();
            let r_mmap: i64 = rconn
                .pragma_query_value(None, "mmap_size", |r| r.get(0))
                .unwrap();
            assert_eq!(r_cache, READ_CACHE_SIZE_KIB);
            assert_eq!(r_mmap, MMAP_SIZE_BYTES);
        }

        db.set_setting("themePreference", "dark").unwrap();
        // Hold the writer mutex exclusively; reads via the WAL read pool MUST still succeed immediately!
        let _writer_guard = db.lock_conn();
        let settings = db.get_all_settings();
        assert_eq!(
            settings.get("themePreference").map(String::as_str),
            Some("dark")
        );
        assert_eq!(db.item_count(), 0);
        drop(_writer_guard);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn shrink_memory_sweeps_idle_connections_and_skips_contended_locks() {
        let (db, path) = temp_db("shrink_memory_nonblocking");
        // File-backed DB has 1 writer + READ_POOL_SIZE (2) readers + 1 slow_reader = 4 connections
        assert_eq!(db.shrink_memory(), 1 + READ_POOL_SIZE + 1);

        // Hold the writer lock: shrink_memory must NOT block and should still shrink all 3 readers
        let _writer_guard = db.lock_conn();
        assert_eq!(db.shrink_memory(), READ_POOL_SIZE + 1);
        drop(_writer_guard);

        // Hold slow_reader as well: writer + fast readers still shrink without blocking
        let _slow_guard = db.lock_slow_reader();
        assert_eq!(db.shrink_memory(), 1 + READ_POOL_SIZE);
        drop(_slow_guard);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn empty_custom_mount_preserves_even_one_media_record_and_progress() {
        for item_count in [1, 2] {
            let (db, database_path) = temp_db(&format!("small_empty_mount_{item_count}"));
            let root = std::env::temp_dir().join(format!(
                "luma_small_mount_{}_{item_count}",
                std::process::id()
            ));
            std::fs::create_dir_all(&root).unwrap();
            let root_string = root.to_string_lossy().to_string();
            let items: Vec<_> = (0..item_count)
                .map(|index| MediaItem {
                    path: root
                        .join(format!("movie_{index}.mkv"))
                        .to_string_lossy()
                        .to_string(),
                    title: format!("Movie {index}"),
                    container: "mkv".into(),
                    size_bytes: 4096,
                    folder_root: root_string.clone(),
                    ..Default::default()
                })
                .collect();
            db.batch_sync_folder(&root_string, &items).unwrap();
            db.save_progress(&items[0].path, &items[0].title, 120.0, 1200.0, 0, false)
                .unwrap();
            assert!(db.toggle_favorite(&items[0].path, 0).unwrap());
            let (_, pruned) = db.batch_sync_folder(&root_string, &[]).unwrap();
            assert_eq!(pruned, 0);
            let remaining = db
                .list_media(None, None, Some(&root_string), 10, 0)
                .unwrap();
            assert_eq!(remaining.len(), item_count);
            let saved = remaining
                .iter()
                .find(|item| item.path == items[0].path)
                .unwrap();
            assert_eq!(saved.resume_sec, 120.0);
            assert!(saved.is_favorite);
            db.delete_media(&items[0].path).unwrap();
            assert_eq!(db.item_count(), i64::try_from(item_count - 1).unwrap());
            drop(db);
            cleanup_db(&database_path);
            std::fs::remove_dir(&root).unwrap();
        }
    }

    #[test]
    fn anti_wipe_m3u_group_reset_enrichment_done_and_cjk_recall() {
        let (db, path) = temp_db("hardening_v05");

        // 1. Unmounted / empty directory anti-wipe guard (BE-01)
        let mount_dir =
            std::env::temp_dir().join(format!("luma_empty_mount_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&mount_dir);
        std::fs::create_dir_all(&mount_dir).unwrap();
        let mount_str = mount_dir.to_string_lossy().to_string();
        let seed_items: Vec<MediaItem> = (0..4)
            .map(|i| MediaItem {
                path: format!("{mount_str}/Movie_{i}.mkv"),
                title: format!("Movie {i}"),
                container: "mkv".into(),
                badges: if i == 0 {
                    vec!["4K".into(), "HDR".into()]
                } else {
                    vec!["1080P".into()]
                },
                size_bytes: 1000,
                mtime_sec: 100,
                folder_root: mount_str.clone(),
                ..Default::default()
            })
            .collect();
        db.batch_sync_folder(&mount_str, &seed_items).unwrap();
        assert_eq!(db.item_count(), 4);
        // Directory is completely empty (simulating unmounted NAS) -> MUST refuse to wipe!
        let (_, pruned) = db.batch_sync_folder(&mount_str, &[]).unwrap();
        assert_eq!(
            pruned, 0,
            "Empty mountpoint scan MUST NOT wipe existing library!"
        );
        assert_eq!(db.item_count(), 4);
        // Forbidden root "/" rejected cleanly
        assert_eq!(db.batch_sync_folder("/", &[]).unwrap(), (0, 0));

        // 2. Indexed is_uhd_hdr filter hits 4K/HDR item
        let uhd = db.list_media(None, Some("4k"), None, 50, 0).unwrap();
        assert_eq!(uhd.len(), 1);
        assert_eq!(uhd[0].title, "Movie 0");

        // 3. enrichment_done prevents infinite re-enrichment loop; size/mtime change resets it!
        let p0 = format!("{mount_str}/Movie_0.mkv");
        db.mark_enrichment_done(&p0).unwrap();
        assert!(!db.needs_media_enrichment(&p0));
        let mut upgraded = seed_items[0].clone();
        upgraded.size_bytes = 5000;
        upgraded.mtime_sec = 200;
        db.batch_sync_folder(&mount_str, &[upgraded]).unwrap();
        assert!(
            db.needs_media_enrichment(&p0),
            "Replaced file MUST invalidate enrichment_done!"
        );

        // 4. Non-empty folder containing only non-media files (README.txt) MUST also refuse zero-media wipe
        let txt_dir = std::env::temp_dir().join(format!("luma_readme_only_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&txt_dir);
        std::fs::create_dir_all(&txt_dir).unwrap();
        let txt_str = txt_dir.to_string_lossy().to_string();
        let song_path = format!("{txt_str}/A.wav");
        db.batch_sync_folder(
            &txt_str,
            &[MediaItem {
                path: song_path.clone(),
                title: "Track A".into(),
                container: "wav".into(),
                size_bytes: 1024,
                mtime_sec: 10,
                folder_root: txt_str.clone(),
                ..Default::default()
            }],
        )
        .unwrap();
        assert!(db.toggle_favorite(&song_path, 0).unwrap());
        db.save_progress(&song_path, "Track A", 42.0, 120.0, 0, false)
            .unwrap();
        std::fs::write(txt_dir.join("README.txt"), b"not media").unwrap();
        let (_, readme_pruned) = db.batch_sync_folder(&txt_str, &[]).unwrap();
        assert_eq!(
            readme_pruned, 0,
            "Folder containing only non-media files MUST NOT wipe existing media records!"
        );
        let kept = db.list_media(None, None, Some(&txt_str), 10, 0).unwrap();
        assert_eq!(kept.len(), 1);
        assert!(kept[0].is_favorite);
        assert_eq!(kept[0].resume_sec, 42.0);
        assert!(!kept[0].is_watched);
        assert_eq!(db.count_media_under_folder(&txt_str).unwrap(), 1);
        let _ = std::fs::remove_dir_all(&txt_dir);

        // 4. M3U resets pending_group, supports #EXTGRP, blocks file:// logo, strips credentials
        let m3u = "#EXTM3U\n\
            #EXTINF:-1 group-title='Sports' tvg-logo=\"file:///etc/passwd\",ESPN\n\
            http://iptv.test/espn.m3u8\n\
            http://iptv.test/bare.m3u8\n\
            #EXTINF:-1,News HD\n\
            #EXTGRP:News\n\
            #EXTVLCOPT:http-origin=https://origin.example\n\
            http://iptv.test/news.m3u8\n";
        assert_eq!(db.import_m3u_content(m3u).unwrap(), 3);
        let (chs, _, _) = db.list_iptv(None, None, 50, 0).unwrap();
        let espn = chs.iter().find(|c| c.name == "ESPN").unwrap();
        assert_eq!(espn.group_name, "Sports");
        assert!(espn.logo_url.is_empty(), "file:// logo MUST be stripped!");
        let bare = chs.iter().find(|c| c.url.ends_with("bare.m3u8")).unwrap();
        assert_eq!(
            bare.group_name, "默认分组",
            "Bare URL MUST NOT inherit previous group!"
        );
        let news = chs.iter().find(|c| c.name == "News HD").unwrap();
        assert_eq!(news.group_name, "News");
        assert_eq!(news.referrer, "https://origin.example");

        // 5. WebDAV/HTTP .ts VOD & /Concerts/Live/Show.mkv are NOT falsely blocked as live streams
        assert!(!is_live_stream_url(
            "https://nas.local/dav/Concerts/Live/Show.mkv"
        ));
        assert!(!is_live_stream_url("https://nas.local/dav/BDMV/00001.ts"));
        assert!(is_live_stream_url("http://iptv.test/ch1.m3u8?token=abc"));
        assert_eq!(
            redact_url_credentials(
                "rtsp://user:secret@cam.local/live?apikey=123&x-emby-token=456&v=1"
            ),
            "rtsp://cam.local/live?v=1"
        );

        // 6. Short 2-char CJK substring recall (mid-word hit not masked by unrelated prefix hit)
        let cjk_items = vec![
            MediaItem {
                path: "/cjk/1.mkv".into(),
                title: "地球脉动".into(),
                container: "mkv".into(),
                folder_root: "/cjk".into(),
                ..Default::default()
            },
            MediaItem {
                path: "/cjk/2.mkv".into(),
                title: "流浪地球2".into(),
                container: "mkv".into(),
                folder_root: "/cjk".into(),
                ..Default::default()
            },
        ];
        db.batch_sync_folder("/cjk", &cjk_items).unwrap();
        let cjk_hits = db.list_media(Some("地球"), None, None, 20, 0).unwrap();
        assert_eq!(
            cjk_hits.len(),
            2,
            "2-char CJK query MUST match both prefix and mid-word titles!"
        );

        let _ = std::fs::remove_dir_all(&mount_dir);
        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn legacy_v04_schema_upgrades_cleanly_to_v05() {
        let path =
            std::env::temp_dir().join(format!("luma-legacy-v04-upgrade-{}.db", std::process::id()));
        cleanup_db(&path);
        // Seed a minimal legacy v0.4 table WITHOUT is_uhd_hdr, mtime_sec, enrichment_done, etc.
        {
            let raw = Connection::open(&path).unwrap();
            raw.execute_batch(
                r#"
                CREATE TABLE media_items (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    path TEXT NOT NULL UNIQUE,
                    title TEXT NOT NULL,
                    year INTEGER,
                    season_episode TEXT,
                    container TEXT NOT NULL,
                    badges_json TEXT NOT NULL,
                    size_bytes INTEGER NOT NULL DEFAULT 0,
                    resume_sec REAL NOT NULL DEFAULT 0.0,
                    duration_sec REAL NOT NULL DEFAULT 0.0,
                    updated_at TEXT NOT NULL
                );
                INSERT INTO media_items (path, title, container, badges_json, updated_at)
                VALUES ('/legacy/movie.mkv', 'Legacy 4K', 'mkv', '["4K","HDR"]', '2026-01-01 00:00:00');
                "#,
            )
            .unwrap();
        }
        let db = LibraryDb::open(&path).expect("Legacy v0.4 DB must upgrade cleanly to v0.5");
        let hits = db.list_media(None, Some("4k"), None, 10, 0).unwrap();
        assert_eq!(
            hits.len(),
            1,
            "Migrated legacy 4K/HDR item must be backfilled into is_uhd_hdr index!"
        );
        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn keyset_cursor_tail_reports_has_more_false_on_exact_page() {
        let (db, path) = temp_db("keyset_tail");
        let items: Vec<MediaItem> = (1..=7)
            .map(|i| MediaItem {
                path: format!("/movies/Tail_{i:02}.mkv"),
                title: format!("Tail {i}"),
                container: "mkv".into(),
                folder_root: "/movies".into(),
                ..Default::default()
            })
            .collect();
        db.batch_sync_folder("/movies", &items).unwrap();
        let ids: Vec<i64> = db
            .list_media(None, None, None, 20, 0)
            .unwrap()
            .into_iter()
            .map(|m| m.id)
            .collect();
        assert_eq!(ids.len(), 7);

        // Page after cursor 3 with limit=4 returns exactly 4 remaining rows -> NO next page.
        let (page, total, has_more) = db
            .list_media_page(None, None, None, 4, 0, Some(ids[2]))
            .unwrap();
        assert_eq!(page.len(), 4);
        assert_eq!(total, 7);
        assert!(
            !has_more,
            "exact-tail keyset page must report hasMore=false"
        );

        // Same cursor with limit=3 has 4 rows available -> next page exists.
        let (page, _, has_more) = db
            .list_media_page(None, None, None, 3, 0, Some(ids[2]))
            .unwrap();
        assert_eq!(page.len(), 3);
        assert!(has_more, "non-tail keyset page must report hasMore=true");

        // Exact-tail offset paging also reports hasMore=false.
        let (page, _, has_more) = db.list_media_page(None, None, None, 4, 3, None).unwrap();
        assert_eq!(page.len(), 4);
        assert!(
            !has_more,
            "exact-tail offset page must report hasMore=false"
        );

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn cursor_pagination_covers_all_rows_for_every_sort_and_fetches_details() {
        let (db, path) = temp_db("cursor_sorts");
        let items: Vec<MediaItem> = (0..23)
            .map(|i| MediaItem {
                path: format!("/cursor/film_{i:02}.mkv"),
                title: format!("Title {:02}", (i * 7) % 23),
                year: Some(2000 + ((i * 5) % 7)),
                rating: ((i * 13) % 10) as f64 / 2.0,
                size_bytes: 1000 + i64::from(((i * 11) % 17) * 100),
                duration_sec: 60.0 + f64::from((i * 3) % 11) * 30.0,
                container: "mkv".into(),
                folder_root: "/cursor".into(),
                genres: vec!["Drama".into()],
                actors: vec!["Actor A".into()],
                ..Default::default()
            })
            .collect();
        let synced = db.batch_sync_folder("/cursor", &items).unwrap();
        assert_eq!(synced.0, 23);

        let legacy_ids: Vec<i64> = db
            .list_media_page(None, None, None, 50, 0, None)
            .unwrap()
            .0
            .into_iter()
            .map(|m| m.id)
            .collect();

        for sort in [
            MediaSort::Recent,
            MediaSort::Title,
            MediaSort::Year,
            MediaSort::Rating,
            MediaSort::Size,
            MediaSort::Duration,
        ] {
            for ascending in [false, true] {
                let full = db
                    .list_media_page_cursor(MediaPageRequest {
                        query: None,
                        filter: None,
                        folder: None,
                        limit: 50,
                        offset: 0,
                        sort,
                        ascending,
                        cursor: None,
                        include_total: true,
                    })
                    .unwrap();
                assert_eq!(full.0.len(), 23, "full page row count for {sort:?}");
                let full_ids: Vec<i64> = full.0.iter().map(|m| m.id).collect();
                if sort == MediaSort::Recent && !ascending {
                    assert_eq!(
                        full_ids, legacy_ids,
                        "recent descending matches legacy order"
                    );
                }

                let mut collected = Vec::new();
                let mut cursor: Option<MediaCursor> = None;
                loop {
                    let (page, total, has_more, next_cursor) = db
                        .list_media_page_cursor(MediaPageRequest {
                            query: None,
                            filter: None,
                            folder: None,
                            limit: 5,
                            offset: 0,
                            sort,
                            ascending,
                            cursor: cursor.as_ref(),
                            include_total: true,
                        })
                        .unwrap();
                    assert_eq!(total, 23);
                    assert!(page.len() <= 5);
                    collected.extend(page.into_iter().map(|m| m.id));
                    if !has_more {
                        assert!(next_cursor.is_none(), "tail page has no next cursor");
                        break;
                    }
                    cursor = Some(next_cursor.expect("non-tail page must provide a cursor"));
                }
                assert_eq!(
                    collected, full_ids,
                    "cursor pagination walks every row once for {sort:?} asc={ascending}"
                );
            }
        }

        let full_item = db
            .get_media_by_path("/cursor/film_00.mkv")
            .unwrap()
            .expect("existing media item is returned for details view");
        assert_eq!(full_item.title, "Title 00");
        assert_eq!(full_item.actors, vec!["Actor A".to_string()]);
        assert!(
            db.get_media_by_path("/cursor/missing.mkv")
                .unwrap()
                .is_none()
        );

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn failed_migration_aborts_without_advancing_user_version() {
        let path =
            std::env::temp_dir().join(format!("luma-migration-fail-{}.db", std::process::id()));
        cleanup_db(&path);
        {
            let raw = Connection::open(&path).unwrap();
            raw.execute_batch(
                r#"
                CREATE TABLE media_items (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    path TEXT NOT NULL UNIQUE,
                    title TEXT NOT NULL,
                    year INTEGER,
                    season_episode TEXT,
                    container TEXT NOT NULL,
                    badges_json TEXT NOT NULL,
                    size_bytes INTEGER NOT NULL DEFAULT 0,
                    resume_sec REAL NOT NULL DEFAULT 0.0,
                    duration_sec REAL NOT NULL DEFAULT 0.0,
                    updated_at TEXT NOT NULL
                );
                CREATE VIEW remote_sources AS SELECT 1 AS id;
                PRAGMA user_version = 0;
                "#,
            )
            .unwrap();
        }
        let err = match LibraryDb::open(&path) {
            Ok(_) => panic!("ALTER on view must fail migration"),
            Err(e) => e,
        };
        assert!(
            err.to_string().contains("view") || err.to_string().contains("column"),
            "unexpected migration error: {err}"
        );
        let raw = Connection::open(&path).unwrap();
        let ver: i64 = raw
            .pragma_query_value(None, "user_version", |r| r.get(0))
            .unwrap();
        assert_eq!(ver, 0, "failed migration must not advance user_version");
        drop(raw);
        cleanup_db(&path);
    }

    #[test]
    fn ticket_material_themes_and_update_persist_cleanly() {
        let path =
            std::env::temp_dir().join(format!("luma-ticket-mat-test-{}.db", std::process::id()));
        cleanup_db(&path);
        let db = LibraryDb::open(&path).unwrap();

        let t1 = db
            .create_ticket(NewTicket {
                path: "/cinema/kaguya.mkv",
                title: "Chou Kaguya-hime!",
                rating: 5,
                note: "竹林月光",
                specs: "1080P · HEVC · 10-bit",
                barcode: vec!["#121622".into(), "#e5b864".into()],
                source_id: 0,
                still_path: "/tmp/still_a.jpg",
                material_theme: "holo",
                still_timestamp_sec: 123.5,
                accent_color: "#e5b864",
            })
            .unwrap();
        assert_eq!(t1.material_theme, "holo");
        assert_eq!(t1.accent_color, "#e5b864");
        assert!((t1.still_timestamp_sec - 123.5).abs() < 0.01);

        let t2 = db
            .create_ticket(NewTicket {
                path: "/cinema/legacy_obs.mkv",
                title: "Obsidian Legacy",
                rating: 4,
                note: "",
                specs: "",
                barcode: vec![],
                source_id: 0,
                still_path: "",
                material_theme: "obsidian",
                still_timestamp_sec: -1.0,
                accent_color: "",
            })
            .unwrap();
        assert_eq!(
            t2.material_theme, "velvet",
            "Legacy 'obsidian' should normalize seamlessly to 'velvet'"
        );
        assert!(
            t2.barcode.is_empty(),
            "Empty barcode must stay empty [] (never fabricate fake Tailwind rainbow!)"
        );

        let updated = db
            .update_ticket(
                t1.id,
                TicketUpdatePatch {
                    title: Some("超时空辉夜姬！"),
                    note: Some("终章满月"),
                    rating: Some(5),
                    material_theme: Some("velvet"),
                    still_path: Some("/tmp/still_b.jpg"),
                    still_timestamp_sec: Some(456.25),
                    accent_color: Some("#336699"),
                },
            )
            .unwrap();
        assert!(updated);

        // Ghost / non-existent ticket ID MUST return updated = false!
        let ghost_updated = db
            .update_ticket(
                999_999,
                TicketUpdatePatch {
                    title: Some("Ghost"),
                    ..Default::default()
                },
            )
            .unwrap();
        assert!(
            !ghost_updated,
            "Updating non-existent ghost ticket ID MUST return false!"
        );

        let list = db.list_tickets().unwrap();
        let found = list.iter().find(|t| t.id == t1.id).unwrap();
        assert_eq!(found.title, "超时空辉夜姬！");
        assert_eq!(found.note, "终章满月");
        assert_eq!(found.material_theme, "velvet");
        assert_eq!(found.still_path, "/tmp/still_b.jpg");
        assert_eq!(found.accent_color, "#336699");
        assert!((found.still_timestamp_sec - 456.25).abs() < 0.01);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn keyring_sentinel_hides_plaintext_secret_in_sqlite_and_resolves_transparently() {
        let (mut db, path) = temp_db("keyring_sentinel");
        let mem = Arc::new(crate::keyring::MemorySecretStore::new());
        db = db.with_secret_store(mem.clone());

        let sid = db
            .add_source(
                "Private NAS",
                "webdav",
                "https://nas.example.com/dav",
                "alice",
                "UltraSecretToken!99",
            )
            .unwrap();
        assert_eq!(mem.len(), 1);

        // Inspect raw SQLite column directly — plaintext password MUST NOT exist on disk!
        {
            let raw_conn = Connection::open(&path).unwrap();
            let stored: String = raw_conn
                .query_row(
                    "SELECT secret FROM remote_sources WHERE id = ?1",
                    params![sid],
                    |r| r.get(0),
                )
                .unwrap();
            assert!(
                stored.starts_with(KEYRING_SENTINEL_PREFIX),
                "Expected keyring sentinel in SQLite, got: {stored}"
            );
            assert!(!stored.contains("UltraSecretToken"));
        }

        // get_source & resolve_headers_for_url transparently resolve the real secret
        let src = db.get_source(sid).unwrap();
        assert!(src.has_secret);
        assert_eq!(src.secret, "UltraSecretToken!99");
        let (_, hdrs) = db.resolve_headers_for_url("https://nas.example.com/dav/Film.mkv", sid);
        assert_eq!(hdrs.len(), 1);
        assert!(hdrs[0].starts_with("Authorization: Basic "));

        // delete_source cleans up keyring entry too!
        db.delete_source(sid).unwrap();
        assert_eq!(mem.len(), 0);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn iptv_fts5_epg_fields_and_large_scale_pagination_work() {
        let (db, path) = temp_db("iptv_fts_epg");
        let mut m3u = String::from("#EXTM3U x-tvg-url=\"https://epg.example.com/guide.xml\"\n");
        for i in 0..1200 {
            m3u.push_str(&format!(
                "#EXTINF:-1 tvg-id=\"ch_{i:04}\" catchup=\"default\" group-title=\"Group{}\",Channel {} HD\nhttp://tv.example/live/{i}.m3u8\n",
                i % 10,
                if i == 1111 { "银河影院4K".to_string() } else { format!("Test{i:04}") }
            ));
        }
        assert_eq!(db.import_m3u_content(&m3u).unwrap(), 1200);

        // Verify FTS5 virtual table index is used for IPTV queries!
        let plan = db.explain_iptv_search_plan("银河影院").unwrap();
        let joined = plan.join(" | ");
        assert!(
            joined.contains("VIRTUAL TABLE INDEX"),
            "Expected iptv_channels_fts FTS5 virtual table index scan, got: {joined}"
        );

        let (hits, _, total) = db.list_iptv(None, Some("银河影院"), 100, 0).unwrap();
        assert_eq!(total, 1);
        assert_eq!(hits.len(), 1);
        assert_eq!(hits[0].tvg_id, "ch_1111");
        assert_eq!(hits[0].epg_url, "https://epg.example.com/guide.xml");
        assert_eq!(hits[0].catchup, "default");

        // Verify >1000 channels can be retrieved without hitting old 1000 cap
        let (all_ch, _, total_all) = db.list_iptv(None, None, 2000, 0).unwrap();
        assert_eq!(total_all, 1200);
        assert_eq!(all_ch.len(), 1200);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn iptv_epg_persistence_pruning_clear_and_now_next_enrichment() {
        let (db, path) = temp_db("iptv_epg_now_next");
        let m3u = "#EXTM3U x-tvg-url=\"https://epg.example.com/guide.xml.gz\"\n\
                   #EXTINF:-1 tvg-id=\"cctv1\" group-title=\"News\",CCTV-1\n\
                   http://tv.example/cctv1.m3u8\n\
                   #EXTINF:-1 tvg-id=\"unmatched\" group-title=\"Other\",Unmatched Ch\n\
                   http://tv.example/unmatched.m3u8\n\
                   #EXTINF:-1 group-title=\"Other\",No TvgId Ch\n\
                   http://tv.example/notvg.m3u8\n";
        assert_eq!(db.import_m3u_content(m3u).unwrap(), 3);
        assert_eq!(
            db.list_distinct_iptv_epg_urls().unwrap(),
            vec!["https://epg.example.com/guide.xml.gz".to_string()]
        );

        let now_utc =
            crate::providers::iptv::parse_xmltv_timestamp("20261231103000 +0000").unwrap();
        let xml = r#"<tv>
          <programme start="20261231080000 +0000" stop="20261231090000 +0000" channel="cctv1">
            <title>Already Expired</title>
          </programme>
          <programme start="20261231180000 +0800" stop="20261231190000 +0800" channel="cctv1">
            <title>Morning News</title>
          </programme>
          <programme start="20261231190000 +0800" stop="20261231203000 +0800" channel="cctv1">
            <title>Cinema Special</title>
          </programme>
        </tv>"#;
        let programs = crate::providers::iptv::parse_xmltv_programs(xml, now_utc).unwrap();
        assert_eq!(programs.len(), 2);

        let stored = db
            .replace_iptv_epg_programs("https://epg.example.com/guide.xml.gz", &programs, now_utc)
            .unwrap();
        assert_eq!(stored, 2);

        // Matched channel gets Now & Next; unmatched channels get empty strings
        let (chs, _, total) = db.list_iptv_at(None, None, 50, 0, now_utc).unwrap();
        assert_eq!(total, 3);
        assert_eq!(chs[0].name, "CCTV-1");
        assert_eq!(chs[0].now_title, "Morning News");
        assert_eq!(chs[0].now_start, "2026-12-31T10:00:00Z");
        assert_eq!(chs[0].now_end, "2026-12-31T11:00:00Z");
        assert_eq!(chs[0].next_title, "Cinema Special");
        assert_eq!(chs[0].next_start, "2026-12-31T11:00:00Z");

        assert_eq!(chs[1].now_title, "");
        assert_eq!(chs[1].now_start, "");
        assert_eq!(chs[1].now_end, "");
        assert_eq!(chs[1].next_title, "");
        assert_eq!(chs[1].next_start, "");
        assert_eq!(chs[2].now_title, "");
        assert_eq!(chs[2].next_title, "");

        // Pruning expired rows after Morning News ends removes 1 row
        let after_first =
            crate::providers::iptv::parse_xmltv_timestamp("20261231110500 +0000").unwrap();
        let pruned = db.prune_expired_iptv_epg(after_first).unwrap();
        assert_eq!(pruned, 1);

        let (chs_later, _, _) = db.list_iptv_at(None, None, 50, 0, after_first).unwrap();
        assert_eq!(chs_later[0].now_title, "Cinema Special");
        assert_eq!(chs_later[0].next_title, "");

        // clear_iptv purges both iptv_channels and iptv_epg_programs
        db.clear_iptv().unwrap();
        let remaining_epg: i64 = db
            .lock_reader()
            .query_row("SELECT COUNT(*) FROM iptv_epg_programs", [], |r| r.get(0))
            .unwrap();
        assert_eq!(remaining_epg, 0);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn similar_color_scans_beyond_1000_rows_and_probed_badges_resolve_conflicts() {
        let (db, path) = temp_db("color_1200_badges");
        let mut items = Vec::with_capacity(1200);
        for i in 0..1200 {
            items.push(MediaItem {
                path: format!("/movies/film_{i:04}.mkv"),
                title: format!("Film {i:04}"),
                container: "mkv".into(),
                badges: if i == 5 {
                    vec!["1080P".into(), "HEVC".into(), "FLAC".into()]
                } else {
                    vec!["1080P".into()]
                },
                size_bytes: 1024,
                folder_root: "/movies".into(),
                accent_color: if i == 5 {
                    "#d4a853".into()
                } else {
                    "#112233".into()
                },
                ..Default::default()
            });
        }
        db.batch_sync_folder("/movies", &items).unwrap();

        // list_media_with_accent MUST return all 1200 rows including index 5!
        let accented = db.list_media_with_accent().unwrap();
        assert_eq!(accented.len(), 1200);
        assert!(
            accented
                .iter()
                .any(|m| m.path == "/movies/film_0005.mkv" && m.accent_color == "#d4a853")
        );

        // Verify ffprobe conflict resolution: filename guessed 1080P + HEVC + FLAC,
        // real ffprobe reports 720P + AVC + Opus -> NO conflicting HEVC+AVC or 1080P+720P!
        db.update_probed_metadata(
            "/movies/film_0005.mkv",
            None,
            Some(120.0),
            &["720P".into(), "AVC".into(), "Opus".into()],
            None,
        )
        .unwrap();
        let after = db.list_media(Some("Film 0005"), None, None, 10, 0).unwrap();
        assert_eq!(after.len(), 1);
        let b = &after[0].badges;
        assert!(
            b.contains(&"720P".to_string()) && !b.contains(&"1080P".to_string()),
            "Got {b:?}"
        );
        assert!(
            b.contains(&"AVC".to_string()) && !b.contains(&"HEVC".to_string()),
            "Got {b:?}"
        );
        assert!(
            b.contains(&"Opus".to_string()) && !b.contains(&"FLAC".to_string()),
            "Got {b:?}"
        );

        // Forbidden top-level bare roots rejected while subdirs allowed
        for bad in [
            "/", "/home", "/tmp", "/mnt", "/media", "/run", "/root", "/etc",
        ] {
            assert!(
                is_forbidden_scan_root(bad),
                "Expected forbidden root: {bad}"
            );
        }
        for ok in [
            "/tmp/luma_sandbox",
            "/home/user/Videos",
            "/mnt/nas/movies",
            "/media/usb/films",
        ] {
            assert!(
                !is_forbidden_scan_root(ok),
                "Subdirectory should be allowed: {ok}"
            );
        }

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn row_decode_error_propagates_instead_of_silently_dropping_corrupted_rows() {
        let (db, path) = temp_db("row_decode_err");
        let items = vec![
            MediaItem {
                path: "/corrupt/good.mkv".into(),
                title: "Valid Film".into(),
                container: "mkv".into(),
                size_bytes: 1024,
                folder_root: "/corrupt".into(),
                ..Default::default()
            },
            MediaItem {
                path: "/corrupt/bad.mkv".into(),
                title: "坏掉测试片".into(),
                container: "mkv".into(),
                size_bytes: 2048,
                folder_root: "/corrupt".into(),
                ..Default::default()
            },
        ];
        db.batch_sync_folder("/corrupt", &items).unwrap();
        db.replace_subtitle_cues(
            "/corrupt/bad.mkv",
            &[SubtitleCue {
                start_sec: 12.5,
                end_sec: 15.0,
                text: "这是一段坏掉测试台词".into(),
            }],
        )
        .unwrap();

        // Inject invalid column types via SQLite dynamic typing (TEXT in INTEGER/REAL columns)
        {
            let conn = db.lock_conn();
            conn.execute(
                "UPDATE media_items SET size_bytes = 'CORRUPT_INT' WHERE path = '/corrupt/bad.mkv'",
                [],
            )
            .unwrap();
            conn.execute(
                "UPDATE subtitle_cues SET start_sec = 'CORRUPT_REAL' WHERE media_path = '/corrupt/bad.mkv'",
                [],
            )
            .unwrap();
        }

        // Primary list_media MUST return Err instead of silently dropping /corrupt/bad.mkv!
        let list_err = db.list_media(None, None, None, 50, 0);
        assert!(
            list_err.is_err(),
            "Expected decode error on corrupted size_bytes column, got: {list_err:?}"
        );

        // 2-char CJK LIKE fallback path MUST also propagate row decode errors!
        let like_err = db.list_media(Some("坏掉"), None, None, 50, 0);
        assert!(
            like_err.is_err(),
            "Expected decode error on LIKE fallback query, got: {like_err:?}"
        );

        // search_dialogue (both FTS5 >=3 chars and LIKE 2 chars) MUST propagate decode errors!
        let fts_sub_err = db.search_dialogue("坏掉测试", 10);
        assert!(
            fts_sub_err.is_err(),
            "Expected decode error on FTS5 search_dialogue, got: {fts_sub_err:?}"
        );
        let like_sub_err = db.search_dialogue("坏掉", 10);
        assert!(
            like_sub_err.is_err(),
            "Expected decode error on LIKE search_dialogue, got: {like_sub_err:?}"
        );

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn save_progress_thresholds_preserve_resume_and_require_eof_for_watched() {
        let (db, path) = temp_db("progress_thresholds");

        // Parameterized matrix: periodic progress saves (completed=false) at 50%..96%
        // across short clips (11s) to 2-hour features (7200s) must preserve exact resume_sec
        // and NEVER prematurely flip is_watched = true.
        let durations = [11.0_f64, 15.0, 30.0, 120.0, 1500.0, 7200.0];
        let ratios = [0.50_f64, 0.80, 0.85, 0.90, 0.94, 0.95, 0.96];
        for (di, &dur) in durations.iter().enumerate() {
            for (ri, &ratio) in ratios.iter().enumerate() {
                let p = format!("/media/matrix_{di}_{ri}.mkv");
                let pos = dur * ratio;
                db.save_progress(&p, "Matrix Clip", pos, dur, 0, false)
                    .unwrap();
                let item = db.get_media_by_path(&p).unwrap().expect("saved item");
                assert!(
                    !item.is_watched,
                    "Periodic save dur={dur} ratio={ratio} (pos={pos}) must NOT mark watched!"
                );
                assert!(
                    (item.resume_sec - pos).abs() < 1e-6,
                    "Periodic save dur={dur} ratio={ratio} lost resume_sec: expected {pos}, got {}",
                    item.resume_sec
                );
            }
        }

        // Regression 1: 12s short clip paused at 10.1s (84.2%) must NOT be wiped by a <=2s rule.
        db.save_progress("/media/short12.mkv", "Short 12s", 10.1, 12.0, 0, false)
            .unwrap();
        let short12 = db.get_media_by_path("/media/short12.mkv").unwrap().unwrap();
        assert!(!short12.is_watched);
        assert!((short12.resume_sec - 10.1).abs() < 1e-6);

        // Regression 2: 2h feature paused at 95.83% (credits / post-credits scene) stays resumable.
        db.save_progress("/media/epic2h.mkv", "Epic 2h", 6900.0, 7200.0, 0, false)
            .unwrap();
        let epic = db.get_media_by_path("/media/epic2h.mkv").unwrap().unwrap();
        assert!(!epic.is_watched);
        assert!((epic.resume_sec - 6900.0).abs() < 1e-6);

        // Near-EOF clamp (>=99% AND <=1.0s remaining): resets resume_sec to 0 without auto-watching.
        db.save_progress("/media/neareof.mkv", "Near EOF", 7199.2, 7200.0, 0, false)
            .unwrap();
        let near = db.get_media_by_path("/media/neareof.mkv").unwrap().unwrap();
        assert!(!near.is_watched);
        assert_eq!(near.resume_sec, 0.0);

        // Real EOF (completed=true): marks watched and resets resume_sec to 0.
        db.save_progress("/media/epic2h.mkv", "Epic 2h", 7200.0, 7200.0, 0, true)
            .unwrap();
        let epic_done = db.get_media_by_path("/media/epic2h.mkv").unwrap().unwrap();
        assert!(epic_done.is_watched);
        assert_eq!(epic_done.resume_sec, 0.0);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn p1_01_ascii_midword_substring_recall_and_trigram_plan() {
        let (db, path) = temp_db("p1_01_midword");
        let mut items = Vec::with_capacity(610);
        for i in 0..100 {
            items.push(MediaItem {
                path: format!("/movies/Interstellar_{i:04}.mkv"),
                title: format!("Interstellar {i:04}"),
                year: Some(2014),
                container: "mkv".into(),
                badges: vec!["4K".into(), "HDR".into()],
                size_bytes: 10_000 + i as i64,
                folder_root: "/movies".into(),
                ..Default::default()
            });
        }
        for i in 0..500 {
            items.push(MediaItem {
                path: format!("/movies/Generic_{i:04}.mkv"),
                title: format!("Generic Film {i:04}"),
                year: Some(2020),
                container: "mkv".into(),
                badges: vec!["1080P".into()],
                size_bytes: 5_000 + i as i64,
                folder_root: "/movies".into(),
                ..Default::default()
            });
        }
        items.push(MediaItem {
            path: "/movies/ChouKaguya.mkv".into(),
            title: "ChouKaguya".into(),
            year: Some(2025),
            container: "mkv".into(),
            badges: vec!["1080P".into()],
            folder_root: "/movies".into(),
            ..Default::default()
        });
        items.push(MediaItem {
            path: "/movies/Film0042.mkv".into(),
            title: "Film0042".into(),
            year: Some(2021),
            container: "mkv".into(),
            badges: vec!["1080P".into()],
            folder_root: "/movies".into(),
            ..Default::default()
        });
        items.push(MediaItem {
            path: "/movies/Starlight_S01E02.mkv".into(),
            title: "Starlight".into(),
            year: Some(2024),
            season_episode: Some("S01E02".into()),
            container: "mkv".into(),
            badges: vec!["4K".into()],
            folder_root: "/movies".into(),
            ..Default::default()
        });
        items.push(MediaItem {
            path: "/movies/流浪地球2.mkv".into(),
            title: "流浪地球2".into(),
            year: Some(2023),
            container: "mkv".into(),
            badges: vec!["4K".into(), "HDR".into()],
            folder_root: "/movies".into(),
            ..Default::default()
        });

        db.batch_sync_folder("/movies", &items).unwrap();

        // >= 3-char Latin mid-word substrings use trigram FTS5 virtual table index (NO SCAN m)
        let plan_nter = db.explain_search_plan("nter").unwrap().join(" | ");
        assert!(
            plan_nter.contains("VIRTUAL TABLE INDEX") && !plan_nter.contains("SCAN m"),
            "Expected trigram FTS index for mid-word 'nter', got: {plan_nter}"
        );

        let (_, total_nter, _, _) = db
            .list_media_summary_page_cursor(MediaPageRequest {
                query: Some("nter"),
                filter: None,
                folder: None,
                limit: 300,
                offset: 0,
                sort: MediaSort::Recent,
                ascending: false,
                cursor: None,
                include_total: true,
            })
            .unwrap();
        assert_eq!(
            total_nter, 100,
            "'nter' must recall all 100 Interstellar rows"
        );

        let (_, total_ste, _, _) = db
            .list_media_summary_page_cursor(MediaPageRequest {
                query: Some("ste"),
                filter: None,
                folder: None,
                limit: 300,
                offset: 0,
                sort: MediaSort::Recent,
                ascending: false,
                cursor: None,
                include_total: true,
            })
            .unwrap();
        assert_eq!(
            total_ste, 100,
            "'ste' must recall all 100 Interstellar rows"
        );

        assert_eq!(
            db.list_media(Some("kaguya"), None, None, 50, 0)
                .unwrap()
                .len(),
            1
        );
        assert_eq!(
            db.list_media(Some("0042"), None, None, 50, 0)
                .unwrap()
                .len(),
            3
        ); // Interstellar_0042, Generic_0042, Film0042
        assert_eq!(
            db.list_media(Some("S01E02"), None, None, 50, 0)
                .unwrap()
                .len(),
            1
        );
        assert_eq!(
            db.list_media(Some("地球 HDR"), None, None, 50, 0)
                .unwrap()
                .len(),
            1
        );

        // 2-char Latin mid-word query "ar" recalls all 100 Interstellar + Starlight with exact cursor pagination
        let mut cursor: Option<MediaCursor> = None;
        let mut seen = HashSet::new();
        let mut expected_total;
        loop {
            let (page, total, has_more, next_cur) = db
                .list_media_summary_page_cursor(MediaPageRequest {
                    query: Some("ar"),
                    filter: None,
                    folder: None,
                    limit: 30,
                    offset: 0,
                    sort: MediaSort::Title,
                    ascending: true,
                    cursor: cursor.as_ref(),
                    include_total: true,
                })
                .unwrap();
            expected_total = total;
            for item in page {
                assert!(
                    seen.insert(item.id),
                    "duplicate id {} in 'ar' cursor pagination",
                    item.id
                );
            }
            if !has_more {
                break;
            }
            cursor = next_cur;
        }
        assert!(
            expected_total >= 101,
            "'ar' expected >=101 matches, got {expected_total}"
        );
        assert_eq!(seen.len() as i64, expected_total);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn settings_batch_rolls_back_on_database_error() {
        let (db, path) = temp_db("settings_transaction");
        db.set_setting("localCacheMB", "64").unwrap();
        db.lock_conn().execute_batch(
            "CREATE TRIGGER reject_setting BEFORE INSERT ON app_settings WHEN NEW.key = 'reject' BEGIN SELECT RAISE(ABORT, 'rejected setting'); END;",
        ).unwrap();
        assert!(
            db.apply_settings(&[
                ("localCacheMB".into(), "32".into()),
                ("reject".into(), "value".into())
            ])
            .is_err()
        );
        assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("64"));
        assert_eq!(db.get_setting("reject"), None);

        // Replace mode must also roll back its DELETE + INSERTs atomically on DB error!
        assert!(
            db.replace_all_settings(
                &[
                    ("localCacheMB".into(), "128".into()),
                    ("reject".into(), "boom".into())
                ],
                true
            )
            .is_err()
        );
        assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("64"));
        assert_eq!(db.get_setting("reject"), None);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn config_schema_migrates_v0_to_v1_and_rejects_unknown_future_versions_without_corruption() {
        let path = std::env::temp_dir().join(format!(
            "luma-cfg-migrate-{}-{}.db",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        cleanup_db(&path);

        // 1. Seed a legacy unversioned (v0) DB with legacy shader alias, string bool, and custom key
        {
            let raw = Connection::open(&path).unwrap();
            raw.execute_batch(
                r#"
                CREATE TABLE app_settings (key TEXT PRIMARY KEY, value TEXT NOT NULL);
                INSERT INTO app_settings (key, value) VALUES
                    ('shaderPreset', 'cfl'),
                    ('nightMode', 'True'),
                    ('localCacheMB', '064'),
                    ('homeShell', 'legacy');
                "#,
            )
            .unwrap();
        }
        let db = LibraryDb::open(&path).unwrap();
        assert_eq!(db.get_setting("shaderPreset").as_deref(), Some("chroma"));
        assert_eq!(db.get_setting("nightMode").as_deref(), Some("1"));
        assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("64"));
        assert_eq!(db.get_setting("homeShell").as_deref(), Some("legacy"));
        let info = db.config_migration_info().unwrap();
        assert_eq!(info.schema_version, crate::config::SCHEMA_VERSION);
        assert_eq!(info.migrated_from, 0);
        assert!(info.warnings.is_empty());
        drop(db);

        // 2. Simulate a future schemaVersion (99) written to config_meta -> open MUST fail without
        //    mutating ANY existing setting or metadata!
        {
            let raw = Connection::open(&path).unwrap();
            raw.execute(
                "UPDATE config_meta SET value = '99' WHERE key = 'schema_version'",
                [],
            )
            .unwrap();
            raw.execute(
                "INSERT OR REPLACE INTO app_settings (key, value) VALUES ('futureFeature', 'enabled')",
                [],
            )
            .unwrap();
        }
        let err = match LibraryDb::open(&path) {
            Ok(_) => panic!("Future config schemaVersion 99 MUST be rejected"),
            Err(e) => e,
        };
        assert!(
            err.to_string().contains("99") || err.to_string().contains("future"),
            "unexpected error: {err}"
        );
        // Verify SQLite state is 100% untouched after rejected open
        {
            let raw = Connection::open(&path).unwrap();
            let ver: String = raw
                .query_row(
                    "SELECT value FROM config_meta WHERE key = 'schema_version'",
                    [],
                    |r| r.get(0),
                )
                .unwrap();
            let feat: String = raw
                .query_row(
                    "SELECT value FROM app_settings WHERE key = 'futureFeature'",
                    [],
                    |r| r.get(0),
                )
                .unwrap();
            assert_eq!(ver, "99");
            assert_eq!(feat, "enabled");
        }
        cleanup_db(&path);

        // 3. Also test legacy `_config_schema_version` future marker in app_settings
        let path2 =
            std::env::temp_dir().join(format!("luma-cfg-future-legacy-{}.db", std::process::id()));
        cleanup_db(&path2);
        {
            let raw = Connection::open(&path2).unwrap();
            raw.execute_batch(
                r#"
                CREATE TABLE app_settings (key TEXT PRIMARY KEY, value TEXT NOT NULL);
                INSERT INTO app_settings (key, value) VALUES
                    ('_config_schema_version', '2'),
                    ('localCacheMB', '128');
                "#,
            )
            .unwrap();
        }
        assert!(LibraryDb::open(&path2).is_err());
        let raw = Connection::open(&path2).unwrap();
        let val: String = raw
            .query_row(
                "SELECT value FROM app_settings WHERE key = 'localCacheMB'",
                [],
                |r| r.get(0),
            )
            .unwrap();
        assert_eq!(val, "128");
        drop(raw);
        cleanup_db(&path2);

        // 4. Failed v0->v1 migration mid-transaction MUST roll back without advancing config_meta
        let path3 =
            std::env::temp_dir().join(format!("luma-cfg-migrate-abort-{}.db", std::process::id()));
        cleanup_db(&path3);
        {
            let raw = Connection::open(&path3).unwrap();
            raw.execute_batch(
                r#"
                CREATE TABLE app_settings (key TEXT PRIMARY KEY, value TEXT NOT NULL);
                INSERT INTO app_settings (key, value) VALUES
                    ('shaderPreset', 'cfl'),
                    ('nightMode', 'True');
                CREATE TRIGGER abort_cfg_upgrade BEFORE UPDATE ON app_settings
                    WHEN NEW.key = 'shaderPreset'
                    BEGIN SELECT RAISE(ABORT, 'simulated disk error'); END;
                "#,
            )
            .unwrap();
        }
        assert!(LibraryDb::open(&path3).is_err());
        {
            let raw = Connection::open(&path3).unwrap();
            let preset: String = raw
                .query_row(
                    "SELECT value FROM app_settings WHERE key = 'shaderPreset'",
                    [],
                    |r| r.get(0),
                )
                .unwrap();
            let night: String = raw
                .query_row(
                    "SELECT value FROM app_settings WHERE key = 'nightMode'",
                    [],
                    |r| r.get(0),
                )
                .unwrap();
            let meta_count: i64 = raw
                .query_row("SELECT COUNT(*) FROM config_meta", [], |r| r.get(0))
                .unwrap();
            assert_eq!(preset, "cfl");
            assert_eq!(night, "True");
            assert_eq!(
                meta_count, 0,
                "failed config migration must not commit config_meta.schema_version"
            );
        }
        cleanup_db(&path3);
    }

    #[test]
    fn p1_03_dialogue_trigram_zero_hit_and_2char_ascii_guard() {
        let (db, path) = temp_db("p1_03_dialogue");
        db.batch_sync_folder(
            "/subs",
            &[MediaItem {
                path: "/subs/movie.mkv".into(),
                title: "Sub Movie".into(),
                container: "mkv".into(),
                folder_root: "/subs".into(),
                ..Default::default()
            }],
        )
        .unwrap();
        db.replace_subtitle_cues(
            "/subs/movie.mkv",
            &[
                SubtitleCue {
                    start_sec: 10.0,
                    end_sec: 12.0,
                    text: "In the beginning there was only interstellar dust".into(),
                },
                SubtitleCue {
                    start_sec: 20.0,
                    end_sec: 22.0,
                    text: "满天星尘与灰尘一起落下".into(),
                },
            ],
        )
        .unwrap();

        // 2-char pure ASCII must be skipped without scanning
        assert!(db.search_dialogue("In", 10).unwrap().is_empty());
        // 3+ char ASCII/CJK hits via trigram FTS
        assert_eq!(db.search_dialogue("interstellar", 10).unwrap().len(), 1);
        assert_eq!(db.search_dialogue("星尘与", 10).unwrap().len(), 1);
        // 3+ char 0-hit returns empty directly via FTS without fallback
        assert!(db.search_dialogue("月亮船", 10).unwrap().is_empty());
        assert!(db.search_dialogue("海边放映", 10).unwrap().is_empty());
        // 2-char CJK still hits via isolated slow_reader
        assert_eq!(db.search_dialogue("灰尘", 10).unwrap().len(), 1);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn be_12_poisoned_mutex_recovery_rolls_back_uncommitted_transaction() {
        let (db, path) = temp_db("be12_poison_rollback");
        db.set_setting("localCacheMB", "64").unwrap();

        // Simulate a thread panicking mid-transaction on the writer mutex while leaving
        // SQLite out of autocommit mode (!is_autocommit()).
        let db_writer = db.clone();
        let writer_panic = std::thread::spawn(move || {
            let conn = db_writer.lock_conn();
            conn.execute_batch(
                "BEGIN IMMEDIATE; INSERT INTO app_settings (key, value) VALUES ('uncommitted_leak', 'bad');",
            )
            .unwrap();
            assert!(!conn.is_autocommit());
            panic!("simulated panic inside uncommitted SQLite transaction");
        })
        .join();
        assert!(writer_panic.is_err());

        // Next transactional write MUST recover cleanly via ROLLBACK instead of failing with
        // "cannot start a transaction within a transaction"!
        db.apply_settings(&[("localCacheMB".into(), "128".into())])
            .expect("subsequent transaction must succeed after poisoned-mutex rollback");
        assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("128"));
        assert_eq!(
            db.get_setting("uncommitted_leak"),
            None,
            "uncommitted row from panicked transaction must have been rolled back"
        );

        // Also simulate a panic while holding a read transaction on a reader connection
        if !db.read_pool.is_empty() {
            let db_reader = db.clone();
            let reader_panic = std::thread::spawn(move || {
                let conn = db_reader.read_pool[0].lock().unwrap();
                conn.execute_batch("BEGIN DEFERRED;").unwrap();
                let _: i64 = conn
                    .query_row("SELECT COUNT(*) FROM app_settings", [], |r| r.get(0))
                    .unwrap();
                assert!(!conn.is_autocommit());
                panic!("simulated reader panic inside read transaction");
            })
            .join();
            assert!(reader_panic.is_err());

            for _ in 0..db.read_pool.len().max(1) {
                let settings = db.try_get_all_settings().unwrap();
                assert_eq!(
                    settings.get("localCacheMB").map(String::as_str),
                    Some("128")
                );
            }
            assert!(
                db.read_pool[0]
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .is_autocommit()
            );
        }

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn migration_adds_cue_clip_columns_with_backward_compatible_defaults() {
        let nanos = SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let path = std::env::temp_dir().join(format!(
            "luma_cue_clip_migration_{}_{nanos}.db",
            std::process::id()
        ));
        {
            let conn = Connection::open(&path).unwrap();
            conn.execute_batch(
                r#"
                CREATE TABLE media_items (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    path TEXT NOT NULL UNIQUE,
                    title TEXT NOT NULL,
                    year INTEGER,
                    season_episode TEXT,
                    container TEXT NOT NULL,
                    badges_json TEXT NOT NULL,
                    size_bytes INTEGER NOT NULL DEFAULT 0,
                    resume_sec REAL NOT NULL DEFAULT 0.0,
                    duration_sec REAL NOT NULL DEFAULT 0.0,
                    updated_at TEXT NOT NULL
                );
                INSERT INTO media_items (path, title, container, badges_json, updated_at)
                VALUES ('/music/legacy.flac', 'Legacy Song', 'flac', '[]', '2026-01-01 00:00:00');
                PRAGMA user_version = 8;
                "#,
            )
            .unwrap();
        }

        let db = LibraryDb::open(&path).unwrap();
        let item = db
            .get_media_by_path("/music/legacy.flac")
            .unwrap()
            .expect("legacy row preserved after migration");
        assert_eq!(item.clip_start_sec, 0.0);
        assert_eq!(item.clip_end_sec, 0.0);
        assert!(item.backing_path.is_empty());

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn accent_candidates_uses_covering_index_without_hydrating_rows() {
        let nanos = SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let path = std::env::temp_dir().join(format!(
            "luma_accent_covering_idx_{}_{nanos}.db",
            std::process::id()
        ));
        let db = LibraryDb::open(&path).unwrap();

        let mut items = Vec::new();
        for i in 0..20 {
            items.push(MediaItem {
                path: format!("/films/movie_{i:02}.mkv"),
                title: format!("Movie {i:02}"),
                container: "mkv".into(),
                badges: vec!["4K".into(), "HDR".into()],
                genres: vec!["Drama".into(), "Sci-Fi".into()],
                actors: vec!["Actor A".into(), "Actor B".into()],
                folder_root: "/films".into(),
                is_extra: i % 5 == 0,
                accent_color: if i == 19 {
                    "".into()
                } else {
                    format!("#{:02x}{:02x}{:02x}", (i * 11) % 255, (i * 23) % 255, 0x80)
                },
                ..Default::default()
            });
        }
        db.batch_sync_folder("/films", &items).unwrap();
        // Remote accented row should be excluded from local accent candidates
        db.batch_sync_folder(
            "__remote__",
            &[MediaItem {
                path: "http://remote.local/film.mkv".into(),
                title: "Remote Film".into(),
                container: "mkv".into(),
                folder_root: "__remote__".into(),
                accent_color: "#d4a853".into(),
                ..Default::default()
            }],
        )
        .unwrap();

        // Confirm SQLite uses the covering partial index with no temp B-tree sort.
        {
            let conn = db.lock_reader();
            let mut stmt = conn
                .prepare(
                    "EXPLAIN QUERY PLAN \
                     SELECT id, path, accent_color \
                     FROM media_items \
                     WHERE folder_root != '__remote__' AND accent_color != '' AND accent_color LIKE '#______%' \
                     ORDER BY is_extra ASC, id DESC",
                )
                .unwrap();
            let plans: Vec<String> = stmt
                .query_map([], |r| r.get::<_, String>(3))
                .unwrap()
                .collect::<rusqlite::Result<Vec<_>>>()
                .unwrap();
            let joined = plans.join(" | ");
            assert!(
                joined.contains("COVERING INDEX idx_media_accent_candidates"),
                "expected covering index scan, got: {joined}"
            );
            assert!(
                !joined.contains("USE TEMP B-TREE"),
                "expected no temp B-tree sort, got: {joined}"
            );
        }

        reset_map_media_row_calls();
        let candidates = db.list_accent_candidates().unwrap();
        assert_eq!(candidates.len(), 19);
        assert_eq!(
            map_media_row_calls(),
            0,
            "narrow accent candidate scan must never invoke map_media_row"
        );
        assert!(
            !candidates
                .iter()
                .any(|c| c.path == "http://remote.local/film.mkv")
        );

        let full = db.list_media_with_accent().unwrap();
        let full_ids: Vec<i64> = full.iter().map(|m| m.id).collect();
        let cand_ids: Vec<i64> = candidates.iter().map(|c| c.id).collect();
        assert_eq!(
            cand_ids, full_ids,
            "narrow scan must preserve exact is_extra ASC, id DESC order"
        );

        // Hydrate a custom out-of-order subset and verify exact order restoration & minimal hydration
        let wanted = vec![candidates[10].id, candidates[2].id, candidates[17].id];
        reset_map_media_row_calls();
        let hydrated = db.hydrate_media_by_ids(&wanted).unwrap();
        assert_eq!(
            map_media_row_calls(),
            wanted.len(),
            "hydrate_media_by_ids must only map the requested IDs"
        );
        let hydrated_ids: Vec<i64> = hydrated.iter().map(|m| m.id).collect();
        assert_eq!(hydrated_ids, wanted);
        assert_eq!(hydrated[0].genres, vec!["Drama", "Sci-Fi"]);
        assert_eq!(hydrated[0].actors, vec!["Actor A", "Actor B"]);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn iptv_composite_indexes_avoid_temp_btree_sort() {
        let (db, path) = temp_db("iptv_composite_idx_plan");
        let mut m3u = String::from("#EXTM3U\n");
        for i in 0..40 {
            let grp = if i % 2 == 0 { "News" } else { "Sports" };
            m3u.push_str(&format!(
                "#EXTINF:-1 group-title=\"{grp}\",Channel {i}\nhttp://tv.example/ch_{i}.m3u8\n"
            ));
        }
        assert_eq!(db.import_m3u_content(&m3u).unwrap(), 40);

        let conn = db.lock_reader();
        let explain = |sql: &str| -> String {
            let mut stmt = conn.prepare(&format!("EXPLAIN QUERY PLAN {sql}")).unwrap();
            let rows = stmt
                .query_map([], |r| r.get::<_, String>(3))
                .unwrap()
                .collect::<rusqlite::Result<Vec<_>>>()
                .unwrap();
            rows.join(" | ")
        };

        let unfiltered_page0 = explain(
            "SELECT c.id FROM iptv_channels c ORDER BY c.is_favorite DESC, c.id ASC LIMIT 21",
        );
        assert!(
            unfiltered_page0.contains("idx_iptv_fav_id"),
            "expected idx_iptv_fav_id for unfiltered page 0, got: {unfiltered_page0}"
        );
        assert!(
            !unfiltered_page0.contains("USE TEMP B-TREE FOR ORDER BY"),
            "unexpected temp B-tree sort for unfiltered page 0: {unfiltered_page0}"
        );

        let unfiltered_cursor_nonfav = explain(
            "SELECT c.id FROM iptv_channels c WHERE c.is_favorite = 0 AND c.id > 10 ORDER BY c.is_favorite DESC, c.id ASC LIMIT 21",
        );
        assert!(
            unfiltered_cursor_nonfav.contains("idx_iptv_fav_id"),
            "expected idx_iptv_fav_id for unfiltered non-fav cursor, got: {unfiltered_cursor_nonfav}"
        );
        assert!(
            !unfiltered_cursor_nonfav.contains("USE TEMP B-TREE FOR ORDER BY"),
            "unexpected temp B-tree sort for unfiltered non-fav cursor: {unfiltered_cursor_nonfav}"
        );

        let unfiltered_cursor_fav = explain(
            "SELECT c.id FROM iptv_channels c WHERE (c.is_favorite < 1 OR (c.is_favorite = 1 AND c.id > 10)) ORDER BY c.is_favorite DESC, c.id ASC LIMIT 21",
        );
        assert!(
            unfiltered_cursor_fav.contains("idx_iptv_fav_id"),
            "expected idx_iptv_fav_id for unfiltered fav cursor, got: {unfiltered_cursor_fav}"
        );
        assert!(
            !unfiltered_cursor_fav.contains("USE TEMP B-TREE FOR ORDER BY"),
            "unexpected temp B-tree sort for unfiltered fav cursor: {unfiltered_cursor_fav}"
        );

        let group_page0 = explain(
            "SELECT c.id FROM iptv_channels c WHERE c.group_name = 'News' ORDER BY c.is_favorite DESC, c.id ASC LIMIT 21",
        );
        assert!(
            group_page0.contains("idx_iptv_group_fav_id"),
            "expected idx_iptv_group_fav_id for group page 0, got: {group_page0}"
        );
        assert!(
            !group_page0.contains("USE TEMP B-TREE FOR ORDER BY"),
            "unexpected temp B-tree sort for group page 0: {group_page0}"
        );

        let group_cursor_nonfav = explain(
            "SELECT c.id FROM iptv_channels c WHERE c.group_name = 'News' AND c.is_favorite = 0 AND c.id > 10 ORDER BY c.is_favorite DESC, c.id ASC LIMIT 21",
        );
        assert!(
            group_cursor_nonfav.contains("idx_iptv_group_fav_id"),
            "expected idx_iptv_group_fav_id for group non-fav cursor, got: {group_cursor_nonfav}"
        );
        assert!(
            !group_cursor_nonfav.contains("USE TEMP B-TREE FOR ORDER BY"),
            "unexpected temp B-tree sort for group non-fav cursor: {group_cursor_nonfav}"
        );

        let group_cursor_fav = explain(
            "SELECT c.id FROM iptv_channels c WHERE c.group_name = 'News' AND (c.is_favorite < 1 OR (c.is_favorite = 1 AND c.id > 10)) ORDER BY c.is_favorite DESC, c.id ASC LIMIT 21",
        );
        assert!(
            group_cursor_fav.contains("idx_iptv_group_fav_id"),
            "expected idx_iptv_group_fav_id for group fav cursor, got: {group_cursor_fav}"
        );
        assert!(
            !group_cursor_fav.contains("USE TEMP B-TREE FOR ORDER BY"),
            "unexpected temp B-tree sort for group fav cursor: {group_cursor_fav}"
        );

        drop(conn);
        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn iptv_keyset_pagination_matches_offset_across_fav_boundary_and_filters() {
        let (db, path) = temp_db("iptv_keyset_equiv");
        let mut m3u = String::from("#EXTM3U\n");
        let groups = ["News", "Sports", "Cinema"];
        for i in 0..60 {
            let grp = groups[i % 3];
            let tag = if i % 4 == 0 {
                "AlphaLive"
            } else {
                "BetaStream"
            };
            m3u.push_str(&format!(
                "#EXTINF:-1 group-title=\"{grp}\",{tag} CH {i:02}\nhttp://tv.example/s_{i}.m3u8\n"
            ));
        }
        assert_eq!(db.import_m3u_content(&m3u).unwrap(), 60);

        let (initial, _, _) = db.list_iptv(None, None, 100, 0).unwrap();
        // Favorite scattered IDs (high, middle, low) across all groups so fav->non-fav transition
        // has both higher and lower non-favorite IDs.
        for idx in [2usize, 7, 12, 19, 24, 33, 45, 58] {
            assert!(db.toggle_iptv_fav(initial[idx].id).unwrap());
        }

        let assert_keyset_matches_offset =
            |group: Option<&str>, query: Option<&str>, page_size: usize| {
                // Collect via offset pagination
                let mut expected: Vec<(i64, bool)> = Vec::new();
                let mut offset = 0usize;
                loop {
                    let page = db
                        .list_iptv_page(IptvListRequest {
                            group,
                            query,
                            limit: page_size,
                            offset,
                            cursor: None,
                            include_meta: offset == 0,
                        })
                        .unwrap();
                    for ch in &page.channels {
                        expected.push((ch.id, ch.is_favorite));
                    }
                    if !page.has_more {
                        break;
                    }
                    offset += page.channels.len();
                }

                // Collect via keyset cursor pagination
                let mut actual: Vec<(i64, bool)> = Vec::new();
                let mut cursor: Option<IptvCursor> = None;
                loop {
                    let page = db
                        .list_iptv_page(IptvListRequest {
                            group,
                            query,
                            limit: page_size,
                            offset: 0,
                            cursor,
                            include_meta: cursor.is_none(),
                        })
                        .unwrap();
                    if cursor.is_some() {
                        assert!(page.groups.is_none());
                        assert!(page.total.is_none());
                    } else {
                        assert!(page.groups.is_some());
                        assert_eq!(page.total, Some(expected.len() as i64));
                    }
                    for ch in &page.channels {
                        actual.push((ch.id, ch.is_favorite));
                    }
                    if !page.has_more {
                        break;
                    }
                    let last = page
                        .channels
                        .last()
                        .expect("non-empty page when has_more=true");
                    cursor = Some(IptvCursor {
                        after_fav: last.is_favorite,
                        after_id: last.id,
                    });
                }

                assert_eq!(
                    actual, expected,
                    "keyset mismatch for group={group:?} query={query:?} page_size={page_size}"
                );
            };

        // Page size 4 splits exactly on the 8-favorite boundary; page size 5 spans across it.
        assert_keyset_matches_offset(None, None, 4);
        assert_keyset_matches_offset(None, None, 5);
        assert_keyset_matches_offset(Some("News"), None, 3);
        assert_keyset_matches_offset(Some("Sports"), None, 4);
        // FTS5 search (>= 3 chars)
        assert_keyset_matches_offset(None, Some("AlphaLive"), 3);
        assert_keyset_matches_offset(Some("News"), Some("AlphaLive"), 2);
        // Short LIKE fallback (< 3 chars)
        assert_keyset_matches_offset(None, Some("CH"), 7);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn iptv_include_meta_false_executes_single_select_and_accurate_has_more() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        let (db, path) = temp_db("iptv_single_select");
        let mut m3u = String::from("#EXTM3U\n");
        for i in 0..10 {
            m3u.push_str(&format!(
                "#EXTINF:-1 group-title=\"Grp{}\",Ch {i}\nhttp://tv.example/single_{i}.m3u8\n",
                i % 3
            ));
        }
        assert_eq!(db.import_m3u_content(&m3u).unwrap(), 10);

        let select_count = Arc::new(AtomicUsize::new(0));
        let install_counter = |conn: &Connection, counter: Arc<AtomicUsize>| {
            conn.authorizer(Some(move |ctx: rusqlite::hooks::AuthContext<'_>| {
                if matches!(ctx.action, rusqlite::hooks::AuthAction::Select) {
                    counter.fetch_add(1, Ordering::SeqCst);
                }
                rusqlite::hooks::Authorization::Allow
            }));
        };
        for r in db.read_pool.iter() {
            let conn = r.lock().unwrap();
            install_counter(&conn, Arc::clone(&select_count));
        }

        // Page 0 with include_meta = true runs 3 SELECTs (DISTINCT groups, COUNT(*), page rows)
        select_count.store(0, Ordering::SeqCst);
        let p0 = db
            .list_iptv_page(IptvListRequest {
                group: None,
                query: None,
                limit: 4,
                offset: 0,
                cursor: None,
                include_meta: true,
            })
            .unwrap();
        assert_eq!(p0.channels.len(), 4);
        assert_eq!(p0.total, Some(10));
        assert!(p0.groups.is_some());
        assert!(p0.has_more);
        assert_eq!(select_count.load(Ordering::SeqCst), 3);

        // Page 1 with cursor + include_meta = false runs ONLY 1 SELECT!
        let last0 = p0.channels.last().unwrap();
        select_count.store(0, Ordering::SeqCst);
        let p1 = db
            .list_iptv_page(IptvListRequest {
                group: None,
                query: None,
                limit: 4,
                offset: 0,
                cursor: Some(IptvCursor {
                    after_fav: last0.is_favorite,
                    after_id: last0.id,
                }),
                include_meta: false,
            })
            .unwrap();
        assert_eq!(select_count.load(Ordering::SeqCst), 1);
        assert_eq!(p1.channels.len(), 4);
        assert!(p1.groups.is_none());
        assert!(p1.total.is_none());
        assert!(p1.has_more);

        // Final page (2 remaining rows) runs ONLY 1 SELECT and has_more = false
        let last1 = p1.channels.last().unwrap();
        select_count.store(0, Ordering::SeqCst);
        let p2 = db
            .list_iptv_page(IptvListRequest {
                group: None,
                query: None,
                limit: 4,
                offset: 0,
                cursor: Some(IptvCursor {
                    after_fav: last1.is_favorite,
                    after_id: last1.id,
                }),
                include_meta: false,
            })
            .unwrap();
        assert_eq!(select_count.load(Ordering::SeqCst), 1);
        assert_eq!(p2.channels.len(), 2);
        assert!(!p2.has_more);

        // Exact-tail page (limit = 2 on 2 remaining rows) returns has_more = false
        select_count.store(0, Ordering::SeqCst);
        let p2_exact = db
            .list_iptv_page(IptvListRequest {
                group: None,
                query: None,
                limit: 2,
                offset: 0,
                cursor: Some(IptvCursor {
                    after_fav: last1.is_favorite,
                    after_id: last1.id,
                }),
                include_meta: false,
            })
            .unwrap();
        assert_eq!(select_count.load(Ordering::SeqCst), 1);
        assert_eq!(p2_exact.channels.len(), 2);
        assert!(!p2_exact.has_more);

        // limit = 0 count-only returns 0 channels with exact total and has_more = true
        let count_only = db
            .list_iptv_page(IptvListRequest {
                group: None,
                query: None,
                limit: 0,
                offset: 0,
                cursor: None,
                include_meta: true,
            })
            .unwrap();
        assert!(count_only.channels.is_empty());
        assert_eq!(count_only.total, Some(10));
        assert!(count_only.has_more);

        for r in db.read_pool.iter() {
            let conn = r.lock().unwrap();
            conn.authorizer(
                None::<fn(rusqlite::hooks::AuthContext<'_>) -> rusqlite::hooks::Authorization>,
            );
        }

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn iptv_toggle_fav_returns_updated_boolean_state() {
        let (db, path) = temp_db("iptv_toggle_fav_ret");
        let m3u = "#EXTM3U\n#EXTINF:-1 group-title=\"News\",News 1\nhttp://tv.example/1.m3u8\n";
        assert_eq!(db.import_m3u_content(m3u).unwrap(), 1);
        let (chs, _, _) = db.list_iptv(None, None, 10, 0).unwrap();
        let id = chs[0].id;
        assert!(!chs[0].is_favorite);

        assert!(db.toggle_iptv_fav(id).unwrap());
        assert!(!db.toggle_iptv_fav(id).unwrap());
        assert!(db.toggle_iptv_fav(id).unwrap());

        assert!(matches!(
            db.toggle_iptv_fav(id + 9999),
            Err(rusqlite::Error::QueryReturnedNoRows)
        ));

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn subtitle_index_state_migration_batch_tx_bounds_and_orphan_prune() {
        let nanos = SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let path = std::env::temp_dir().join(format!(
            "luma_sub_state_migration_{}_{nanos}.db",
            std::process::id()
        ));
        {
            let conn = Connection::open(&path).unwrap();
            conn.execute_batch(
                r#"
                CREATE TABLE media_items (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    path TEXT NOT NULL UNIQUE,
                    title TEXT NOT NULL,
                    year INTEGER,
                    season_episode TEXT,
                    container TEXT NOT NULL,
                    badges_json TEXT NOT NULL,
                    size_bytes INTEGER NOT NULL DEFAULT 0,
                    resume_sec REAL NOT NULL DEFAULT 0.0,
                    duration_sec REAL NOT NULL DEFAULT 0.0,
                    updated_at TEXT NOT NULL
                );
                PRAGMA user_version = 9;
                "#,
            )
            .unwrap();
        }

        let db = LibraryDb::open(&path).unwrap();
        let ver: i64 = db
            .lock_reader()
            .pragma_query_value(None, "user_version", |r| r.get(0))
            .unwrap();
        assert_eq!(ver, SCHEMA_VERSION);

        // 55 updates should take 2 bounded write transactions (50 + 5).
        let mut updates = Vec::with_capacity(SUBTITLE_BATCH_TX_SIZE + 5);
        let mut paths = Vec::with_capacity(SUBTITLE_BATCH_TX_SIZE + 5);
        for i in 0..(SUBTITLE_BATCH_TX_SIZE + 5) {
            let mp = format!("/vault/sub_test_{i:03}.mkv");
            paths.push(mp.clone());
            updates.push(SubtitleBatchUpdate {
                media_path: mp,
                fingerprint: Some(format!("v1|sub_{i:03}.srt:123:1000.0")),
                cues: vec![SubtitleCue {
                    start_sec: 1.0,
                    end_sec: 3.0,
                    text: format!("Batch dialogue number {i:03}"),
                }],
            });
        }
        db.reset_subtitle_write_tx_count();
        let inserted = db.replace_subtitle_cues_batch(&updates).unwrap();
        assert_eq!(inserted, SUBTITLE_BATCH_TX_SIZE + 5);
        assert_eq!(db.subtitle_write_tx_count(), 2);

        let fps = db.get_subtitle_fingerprints(&paths).unwrap();
        assert_eq!(fps.len(), SUBTITLE_BATCH_TX_SIZE + 5);
        assert_eq!(
            fps.get("/vault/sub_test_000.mkv").map(String::as_str),
            Some("v1|sub_000.srt:123:1000.0")
        );

        // Empty batch must perform 0 write transactions.
        db.reset_subtitle_write_tx_count();
        assert_eq!(db.replace_subtitle_cues_batch(&[]).unwrap(), 0);
        assert_eq!(db.subtitle_write_tx_count(), 0);

        // Prune a ghost media item and confirm both subtitle_cues and subtitle_index_state are removed.
        let ghost_path = "/vault/sub_test_000.mkv";
        let kept_path = "/vault/sub_test_001.mkv";
        let mk_item = |p: &str| MediaItem {
            path: p.to_string(),
            title: "Test".to_string(),
            container: "mkv".to_string(),
            size_bytes: 100,
            folder_root: "/vault".to_string(),
            ..Default::default()
        };
        db.batch_sync_folder("/vault", &[mk_item(ghost_path), mk_item(kept_path)])
            .unwrap();
        let (_indexed, pruned) = db
            .batch_sync_folder("/vault", &[mk_item(kept_path)])
            .unwrap();
        assert_eq!(pruned, 1);
        assert!(db.list_subtitle_cues(ghost_path, 10).unwrap().is_empty());
        assert!(
            !db.get_subtitle_fingerprints(&[ghost_path.to_string()])
                .unwrap()
                .contains_key(ghost_path)
        );
        assert_eq!(db.list_subtitle_cues(kept_path, 10).unwrap().len(), 1);
        assert!(
            db.get_subtitle_fingerprints(&[kept_path.to_string()])
                .unwrap()
                .contains_key(kept_path)
        );

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    #[ignore = "benchmark harness for writer lock contention during batch_sync_folder"]
    fn bench_batch_sync_folder_writer_lock_contention() {
        use std::sync::atomic::AtomicBool;
        use std::time::{Duration, Instant};

        let (db, db_path) = temp_db("bench_off_lock");
        let root = std::env::temp_dir().join(format!("luma_bench_off_lock_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&root).unwrap();
        let root_str = root.to_string_lossy().to_string();

        // Seed 2,000 real files so Path::exists() runs 2,000 real stat() syscalls per sync
        // without pruning them across iterations.
        let kept_path = root.join("kept_anchor.mkv");
        std::fs::write(&kept_path, b"anchor").unwrap();
        let kept_str = kept_path.to_string_lossy().to_string();

        let mut seed_items = Vec::with_capacity(2001);
        seed_items.push(MediaItem {
            path: kept_str.clone(),
            title: "Anchor".into(),
            container: "mkv".into(),
            size_bytes: 6,
            folder_root: root_str.clone(),
            ..Default::default()
        });
        for i in 0..2000 {
            let p = root.join(format!("unseen_{i:04}.mkv"));
            std::fs::write(&p, b"x").unwrap();
            seed_items.push(MediaItem {
                path: p.to_string_lossy().to_string(),
                title: format!("Unseen {i}"),
                container: "mkv".into(),
                size_bytes: 1,
                folder_root: root_str.clone(),
                ..Default::default()
            });
        }
        db.batch_sync_folder(&root_str, &seed_items).unwrap();

        let anchor_only = vec![seed_items[0].clone()];
        let stop = Arc::new(AtomicBool::new(false));
        let db_writer = db.clone();
        let stop_writer = stop.clone();
        let kept_for_writer = kept_str.clone();

        let writer_handle = std::thread::spawn(move || {
            let mut latencies_us = Vec::with_capacity(4096);
            let mut pos = 10.0;
            while !stop_writer.load(Ordering::Relaxed) {
                let t0 = Instant::now();
                db_writer
                    .save_progress(&kept_for_writer, "Anchor", pos, 3600.0, 0, false)
                    .unwrap();
                latencies_us.push(t0.elapsed().as_micros() as u64);
                pos += 1.0;
                std::thread::sleep(Duration::from_micros(200));
            }
            latencies_us
        });

        // Give writer thread a moment to warm up
        std::thread::sleep(Duration::from_millis(5));

        let mut sync_durations_us = Vec::with_capacity(15);
        for _ in 0..15 {
            let t0 = Instant::now();
            let (_synced, pruned) = db.batch_sync_folder(&root_str, &anchor_only).unwrap();
            sync_durations_us.push(t0.elapsed().as_micros() as u64);
            assert_eq!(pruned, 0);
        }

        stop.store(true, Ordering::Relaxed);
        let mut writer_latencies = writer_handle.join().unwrap();
        writer_latencies.sort_unstable();
        sync_durations_us.sort_unstable();

        let pct = |v: &[u64], p: f64| -> u64 {
            if v.is_empty() {
                return 0;
            }
            let idx = ((v.len() as f64 - 1.0) * p).round() as usize;
            v[idx.min(v.len() - 1)]
        };

        eprintln!(
            "BENCH_RESULT samples={} sync_p50_us={} sync_p95_us={} save_progress_p50_us={} save_progress_p95_us={} save_progress_max_us={}",
            writer_latencies.len(),
            pct(&sync_durations_us, 0.50),
            pct(&sync_durations_us, 0.95),
            pct(&writer_latencies, 0.50),
            pct(&writer_latencies, 0.95),
            writer_latencies.last().copied().unwrap_or(0),
        );

        let _ = std::fs::remove_dir_all(&root);
        drop(db);
        cleanup_db(&db_path);
    }

    #[test]
    fn batch_sync_folder_releases_writer_lock_during_slow_fs_checks() {
        use std::sync::mpsc;
        use std::time::{Duration, Instant};

        let (db, path) = temp_db("off_lock_sync_concurrency");
        let root = "/vault_slow_nas";
        let kept_path = format!("{root}/kept.mkv");
        let unseen_path = format!("{root}/unseen.mkv");
        let mk_item = |p: &str, title: &str| MediaItem {
            path: p.to_string(),
            title: title.to_string(),
            container: "mkv".to_string(),
            size_bytes: 1024,
            folder_root: root.to_string(),
            ..Default::default()
        };
        db.batch_sync_folder(
            root,
            &[mk_item(&kept_path, "Kept"), mk_item(&unseen_path, "Unseen")],
        )
        .unwrap();

        let (entered_tx, entered_rx) = mpsc::channel::<()>();
        let (release_tx, release_rx) = mpsc::channel::<()>();
        let db_sync = db.clone();
        let kept_clone = kept_path.clone();

        let sync_thread = std::thread::spawn(move || {
            let mut signaled = false;
            db_sync.batch_sync_folder_with_prune_with_exists(
                root,
                &[mk_item(&kept_clone, "Kept")],
                true,
                |_p| {
                    if !signaled {
                        signaled = true;
                        let _ = entered_tx.send(());
                        // Simulate a slow filesystem / NAS stat() call until the main thread
                        // completes concurrent DB writes and releases us.
                        release_rx
                            .recv_timeout(Duration::from_secs(5))
                            .expect("Phase 2 FS check should be released after concurrent writes");
                    }
                    true
                },
            )
        });

        entered_rx
            .recv_timeout(Duration::from_secs(5))
            .expect("batch_sync_folder should reach Phase 2 off-lock FS checks");

        // While Phase 2 is blocked in simulated slow FS I/O, concurrent user writes MUST NOT stall.
        let t0 = Instant::now();
        db.save_progress(&kept_path, "Kept", 123.0, 1200.0, 0, false)
            .unwrap();
        let fav = db.toggle_favorite(&kept_path, 0).unwrap();
        let elapsed = t0.elapsed();

        assert!(fav, "toggle_favorite should succeed during Phase 2 FS I/O");
        assert!(
            elapsed < Duration::from_secs(2),
            "concurrent user writes should not stall behind Phase 2 FS checks (took {elapsed:?})"
        );

        release_tx.send(()).unwrap();
        let (synced, pruned) = sync_thread.join().unwrap().unwrap();
        assert_eq!(synced, 1);
        assert_eq!(pruned, 0);

        let rows = db.list_media(None, None, Some(root), 10, 0).unwrap();
        let kept_row = rows.iter().find(|r| r.path == kept_path).unwrap();
        assert_eq!(kept_row.resume_sec, 123.0);
        assert!(kept_row.is_favorite);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn batch_sync_folder_phase3_skips_rows_updated_during_phase2() {
        let (db, path) = temp_db("phase3_updated_at_guard");
        let root = "/vault_phase3_guard";
        let kept_path = format!("{root}/kept.mkv");
        let revived_path = format!("{root}/revived.mkv");
        let stale_path = format!("{root}/stale.mkv");
        let mk_item = |p: &str, title: &str| MediaItem {
            path: p.to_string(),
            title: title.to_string(),
            container: "mkv".to_string(),
            size_bytes: 2048,
            folder_root: root.to_string(),
            ..Default::default()
        };

        db.batch_sync_folder(
            root,
            &[
                mk_item(&kept_path, "Kept"),
                mk_item(&revived_path, "Revived"),
                mk_item(&stale_path, "Stale"),
            ],
        )
        .unwrap();

        // Seed subtitle cues + index state for both unseen candidates so we verify PR #42 cleanup
        // only removes orphaned subtitle rows for actually-deleted media items.
        db.replace_subtitle_cues_batch(&[
            SubtitleBatchUpdate {
                media_path: revived_path.clone(),
                fingerprint: Some("fp-revived".into()),
                cues: vec![SubtitleCue {
                    start_sec: 1.0,
                    end_sec: 2.0,
                    text: "Revived line".into(),
                }],
            },
            SubtitleBatchUpdate {
                media_path: stale_path.clone(),
                fingerprint: Some("fp-stale".into()),
                cues: vec![SubtitleCue {
                    start_sec: 1.0,
                    end_sec: 2.0,
                    text: "Stale line".into(),
                }],
            },
        ])
        .unwrap();

        // Backdate `updated_at` so a concurrent Phase 2 update deterministically advances it.
        {
            let conn = db.lock_conn();
            conn.execute(
                "UPDATE media_items SET updated_at = '2026-01-01 00:00:00' WHERE path IN (?1, ?2)",
                params![&revived_path, &stale_path],
            )
            .unwrap();
        }

        let db_phase2 = db.clone();
        let revived_for_cb = revived_path.clone();
        let (synced, pruned) = db
            .batch_sync_folder_with_prune_with_exists(
                root,
                &[mk_item(&kept_path, "Kept")],
                true,
                |p| {
                    if p == Path::new(&revived_for_cb) {
                        // Simulate a concurrent scan/write advancing `updated_at` during Phase 2.
                        db_phase2
                            .batch_sync_folder_with_prune(
                                root,
                                &[mk_item(&revived_for_cb, "Revived Updated")],
                                false,
                            )
                            .unwrap();
                    }
                    // Report both candidates missing so Phase 3 must rely on the `updated_at` guard.
                    false
                },
            )
            .unwrap();

        assert_eq!(synced, 1);
        assert_eq!(
            pruned, 1,
            "Only the stale row should be pruned; the row updated in Phase 2 must be preserved"
        );
        assert_eq!(db.item_count(), 2);

        let rows = db.list_media(None, None, Some(root), 10, 0).unwrap();
        assert!(
            rows.iter()
                .any(|r| r.path == revived_path && r.title == "Revived Updated"),
            "Row updated during Phase 2 must survive Phase 3 pruning"
        );
        assert!(
            !rows.iter().any(|r| r.path == stale_path),
            "Unmodified stale row must be deleted"
        );
        assert_eq!(db.list_subtitle_cues(&revived_path, 10).unwrap().len(), 1);
        assert!(
            db.get_subtitle_fingerprints(std::slice::from_ref(&revived_path))
                .unwrap()
                .contains_key(&revived_path)
        );
        assert!(db.list_subtitle_cues(&stale_path, 10).unwrap().is_empty());
        assert!(
            !db.get_subtitle_fingerprints(std::slice::from_ref(&stale_path))
                .unwrap()
                .contains_key(&stale_path)
        );

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn concurrent_unscanned_inserts_in_set_custom_still_and_save_progress_are_conflict_safe() {
        use std::sync::Barrier;

        let (db, db_path) = temp_db("concurrent_unscanned_upserts");
        let tmp_dir =
            std::env::temp_dir().join(format!("luma_concurrent_upsert_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&tmp_dir);
        std::fs::create_dir_all(&tmp_dir).unwrap();

        let still_media = tmp_dir.join("unscanned_still.mkv");
        let prog_media = tmp_dir.join("unscanned_progress.mkv");
        let thumb_file = tmp_dir.join("custom_still.jpg");
        std::fs::write(&still_media, b"0123456789").unwrap();
        std::fs::write(&prog_media, b"0123456789abcdef").unwrap();
        std::fs::write(&thumb_file, b"jpg").unwrap();

        let still_str = still_media.to_string_lossy().to_string();
        let prog_str = prog_media.to_string_lossy().to_string();
        let thumb_str = thumb_file.to_string_lossy().to_string();

        // 1. Concurrent unscanned inserts via set_custom_still MUST NOT fail with UNIQUE constraint error.
        let threads = 8usize;
        let barrier = Arc::new(Barrier::new(threads));
        let mut handles = Vec::with_capacity(threads);
        for _ in 0..threads {
            let db_c = db.clone();
            let b = barrier.clone();
            let p = still_str.clone();
            let t = thumb_str.clone();
            handles.push(std::thread::spawn(move || {
                b.wait();
                db_c.set_custom_still(&p, &t, Some("#336699"))
            }));
        }
        for h in handles {
            h.join()
                .unwrap()
                .expect("concurrent set_custom_still must not fail on UNIQUE(path)");
        }

        // Verify update_probed_metadata reads file metadata off-lock and populates mtime_sec/size_bytes.
        db.update_probed_metadata(&still_str, None, Some(120.0), &["1080P".into()], None)
            .unwrap();

        // 2. Concurrent unscanned inserts via save_progress MUST NOT fail or double-increment cached_item_count.
        let before_count = db.item_count();
        let barrier2 = Arc::new(Barrier::new(threads));
        let mut handles2 = Vec::with_capacity(threads);
        for i in 0..threads {
            let db_c = db.clone();
            let b = barrier2.clone();
            let p = prog_str.clone();
            handles2.push(std::thread::spawn(move || {
                b.wait();
                db_c.save_progress(&p, "Unscanned Progress", 60.0 + i as f64, 3600.0, 0, false)
            }));
        }
        for h in handles2 {
            h.join()
                .unwrap()
                .expect("concurrent save_progress must not fail on UNIQUE(path)");
        }

        assert_eq!(
            db.item_count(),
            before_count + 1,
            "cached_item_count must increment exactly once for concurrent unscanned local save_progress"
        );

        let all = db.list_media(None, None, None, 20, 0).unwrap();
        let still_row = all.iter().find(|r| r.path == still_str).unwrap();
        assert_eq!(still_row.poster_path, thumb_str);
        assert_eq!(still_row.accent_color, "#336699");
        assert_eq!(still_row.size_bytes, 10);

        let prog_row = all.iter().find(|r| r.path == prog_str).unwrap();
        assert_eq!(prog_row.size_bytes, 16);
        assert!(prog_row.resume_sec >= 60.0);

        let _ = std::fs::remove_dir_all(&tmp_dir);
        drop(db);
        cleanup_db(&db_path);
    }

    #[test]
    fn prune_ghost_media_under_folder_releases_writer_lock_and_guards_phase3() {
        use std::sync::mpsc;

        let (db, path) = temp_db("prune_ghost_off_lock_and_guard");
        let root = "/vault_prune_off_lock";
        let kept_path = format!("{root}/kept.mkv");
        let revived_path = format!("{root}/revived.mkv");
        let stale_path = format!("{root}/stale.mkv");
        let mk_item = |p: &str, title: &str| MediaItem {
            path: p.to_string(),
            title: title.to_string(),
            container: "mkv".to_string(),
            size_bytes: 2048,
            folder_root: root.to_string(),
            ..Default::default()
        };

        db.upsert_media_chunk(
            root,
            &[
                mk_item(&kept_path, "Kept"),
                mk_item(&revived_path, "Revived"),
                mk_item(&stale_path, "Stale"),
            ],
        )
        .unwrap();

        {
            let conn = db.lock_conn();
            conn.execute(
                "UPDATE media_items SET updated_at = '2026-01-01 00:00:00' WHERE path IN (?1, ?2)",
                params![&revived_path, &stale_path],
            )
            .unwrap();
        }

        let (entered_tx, entered_rx) = mpsc::channel();
        let (release_tx, release_rx) = mpsc::channel();
        let db_prune = db.clone();
        let kept_for_cb = kept_path.clone();
        let revived_for_cb = revived_path.clone();
        let prune_handle = std::thread::spawn(move || {
            let mut signaled = false;
            db_prune
                .prune_ghost_media_under_folder_with_exists(root, &HashSet::new(), 1, |p| {
                    if p == Path::new(&kept_for_cb) {
                        return true;
                    }
                    if !signaled {
                        signaled = true;
                        let _ = entered_tx.send(());
                        let _ = release_rx.recv_timeout(std::time::Duration::from_secs(5));
                    }
                    // Report both revived and stale missing so Phase 3 relies on the updated_at guard.
                    let _ = &revived_for_cb;
                    false
                })
                .unwrap()
        });

        entered_rx
            .recv_timeout(std::time::Duration::from_secs(5))
            .expect("prune_ghost_media_under_folder should reach Phase 2 off-lock FS checks");

        // While Phase 2 is blocked, concurrent user writes AND a concurrent upsert on revived_path
        // MUST complete immediately without stalling behind `lock_conn`.
        let write_start = std::time::Instant::now();
        db.save_progress(&kept_path, "Kept", 120.0, 3600.0, 0, false)
            .unwrap();
        db.upsert_media_chunk(root, &[mk_item(&revived_path, "Revived Updated")])
            .unwrap();
        assert!(
            write_start.elapsed() < std::time::Duration::from_secs(1),
            "Concurrent writes stalled while prune_ghost_media_under_folder was in Phase 2"
        );

        let _ = release_tx.send(());
        let pruned = prune_handle.join().unwrap();
        assert_eq!(pruned, 1, "Only the unmodified stale row should be pruned");
        assert_eq!(db.item_count(), 2);

        let rows = db.list_media(None, None, Some(root), 10, 0).unwrap();
        assert!(
            rows.iter()
                .any(|r| r.path == revived_path && r.title == "Revived Updated")
        );
        assert!(!rows.iter().any(|r| r.path == stale_path));

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn cursor_pagination_spectrum_boundaries_and_include_total() {
        let path =
            std::env::temp_dir().join(format!("luma-cursor-bounds-{}.db", std::process::id()));
        cleanup_db(&path);
        let db = LibraryDb::open(&path).unwrap();

        let colors = [
            "#e63946", "#f4a261", "#2a9d8f", "#457b9d", "#9b5de5", "#d9d9d9", "",
        ];
        // 6 non-extras + 4 extras = 10 items with deliberate ties on year, rating, size, duration, updated_at, hue
        {
            let conn = db.lock_conn();
            for i in 0..10usize {
                let is_extra = i64::from(i >= 6);
                let title = if i % 3 == 0 {
                    "Shared Title".to_string()
                } else {
                    format!("Film {:02}", 9 - i)
                };
                let year: Option<i32> = match i % 4 {
                    0 => None,
                    1 => Some(2020),
                    2 => Some(2020),
                    _ => Some(2024),
                };
                let ac = colors[i % colors.len()];
                let hue = oklab_spectrum_key(ac);
                let updated_at = format!("2026-03-0{} 12:00:00", 1 + (i % 3));
                let last_played_at = format!("2026-03-0{} 18:00:00", 1 + (i % 3));
                conn.execute(
                    r#"INSERT INTO media_items (
                        path, title, year, container, badges_json, size_bytes, duration_sec,
                        is_extra, rating, accent_color, oklab_hue, updated_at, last_played_at
                    ) VALUES (?1, ?2, ?3, 'mkv', '[]', ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)"#,
                    params![
                        format!("/bounds/item_{i:02}.mkv"),
                        title,
                        year,
                        1000 + (i as i64 % 3) * 500,
                        3600.0 + (i % 3) as f64 * 600.0,
                        is_extra,
                        7.0 + (i % 3) as f64 * 0.5,
                        ac,
                        hue,
                        updated_at,
                        last_played_at
                    ],
                )
                .unwrap();
            }
        }

        let all_sorts = [
            MediaSort::Recent,
            MediaSort::Title,
            MediaSort::Year,
            MediaSort::Rating,
            MediaSort::Size,
            MediaSort::Duration,
            MediaSort::Spectrum,
        ];

        for sort in all_sorts {
            for ascending in [false, true] {
                let (full_items, full_total, full_has_more, _) = db
                    .list_media_page_cursor(MediaPageRequest {
                        query: None,
                        filter: None,
                        folder: None,
                        limit: 50,
                        offset: 0,
                        sort,
                        ascending,
                        cursor: None,
                        include_total: true,
                    })
                    .unwrap();
                assert_eq!(full_total, 10);
                assert!(!full_has_more);
                let full_ids: Vec<i64> = full_items.iter().map(|m| m.id).collect();

                // Verify is_extra = 0 strictly precedes is_extra = 1
                assert!(full_items[..6].iter().all(|m| !m.is_extra));
                assert!(full_items[6..].iter().all(|m| m.is_extra));

                // Test page_size = 3 (exact is_extra = 0 -> 1 boundary at page 2->3)
                // and page_size = 4 (straddling is_extra = 0 -> 1 boundary within page 2)
                for page_size in [3usize, 4usize] {
                    let mut collected = Vec::new();
                    let mut cursor: Option<MediaCursor> = None;
                    let mut page_idx = 0usize;
                    loop {
                        let include_total = page_idx == 0;
                        let (page, total, has_more, next_cursor) = db
                            .list_media_page_cursor(MediaPageRequest {
                                query: None,
                                filter: None,
                                folder: None,
                                limit: page_size,
                                offset: 0,
                                sort,
                                ascending,
                                cursor: cursor.as_ref(),
                                include_total,
                            })
                            .unwrap();
                        if include_total {
                            assert_eq!(total, 10);
                        } else {
                            assert_eq!(total, 0, "include_total=false skips count");
                        }
                        collected.extend(page.into_iter().map(|m| m.id));
                        if !has_more {
                            assert!(next_cursor.is_none());
                            break;
                        }
                        cursor = Some(next_cursor.expect("has_more implies next_cursor"));
                        page_idx += 1;
                    }
                    assert_eq!(
                        collected, full_ids,
                        "cursor walk parity failed for {sort:?} asc={ascending} page_size={page_size}"
                    );
                }

                // Offset pagination parity when cursor is None and offset > 0
                let (off_page, off_total, off_more, _) = db
                    .list_media_page_cursor(MediaPageRequest {
                        query: None,
                        filter: None,
                        folder: None,
                        limit: 4,
                        offset: 4,
                        sort,
                        ascending,
                        cursor: None,
                        include_total: true,
                    })
                    .unwrap();
                assert_eq!(off_total, 10);
                assert!(off_more);
                let off_ids: Vec<i64> = off_page.iter().map(|m| m.id).collect();
                assert_eq!(
                    off_ids,
                    full_ids[4..8],
                    "offset pagination parity failed for {sort:?} asc={ascending}"
                );
            }
        }

        // Extras filter cursor walk
        let (extras_page, extras_total, extras_more, _) = db
            .list_media_page_cursor(MediaPageRequest {
                query: None,
                filter: Some("extras"),
                folder: None,
                limit: 10,
                offset: 0,
                sort: MediaSort::Spectrum,
                ascending: true,
                cursor: None,
                include_total: true,
            })
            .unwrap();
        assert_eq!(extras_total, 4);
        assert!(!extras_more);
        assert_eq!(extras_page.len(), 4);
        assert!(extras_page.iter().all(|m| m.is_extra));

        // History cursor walk with include_total = false on append pages
        let (h_full, h_total, _, _) = db
            .list_history_page_cursor(HistoryPageRequest {
                query: None,
                status: None,
                limit: 50,
                offset: 0,
                cursor: None,
                include_total: true,
            })
            .unwrap();
        assert_eq!(h_total, 10);
        let h_full_ids: Vec<i64> = h_full.iter().map(|m| m.id).collect();
        let mut h_collected = Vec::new();
        let mut h_cur: Option<HistoryCursor> = None;
        let mut h_page_idx = 0usize;
        loop {
            let include_total = h_page_idx == 0;
            let (page, total, has_more, next_cur) = db
                .list_history_page_cursor(HistoryPageRequest {
                    query: None,
                    status: None,
                    limit: 3,
                    offset: 0,
                    cursor: h_cur.as_ref(),
                    include_total,
                })
                .unwrap();
            assert_eq!(total, if include_total { 10 } else { 0 });
            h_collected.extend(page.into_iter().map(|m| m.id));
            if !has_more {
                assert!(next_cur.is_none());
                break;
            }
            h_cur = Some(next_cur.expect("history has_more implies next_cursor"));
            h_page_idx += 1;
        }
        assert_eq!(h_collected, h_full_ids);

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn cursor_pagination_explain_query_plan_uses_indexes() {
        let path = std::env::temp_dir().join(format!("luma-cursor-eqp-{}.db", std::process::id()));
        cleanup_db(&path);
        let db = LibraryDb::open(&path).unwrap();

        let sample_cursor = MediaCursor {
            id: 42,
            is_extra: false,
            updated_at: "2026-03-01 12:00:00".to_string(),
            sort_text: "Interstellar".to_string(),
            sort_num: 2014.0,
            sort_size: 8_000_000_000,
        };
        let all_sorts = [
            MediaSort::Recent,
            MediaSort::Title,
            MediaSort::Year,
            MediaSort::Rating,
            MediaSort::Size,
            MediaSort::Duration,
            MediaSort::Spectrum,
        ];

        for sort in all_sorts {
            for ascending in [false, true] {
                for partition_is_extra in [false, true] {
                    for cursor in [None, Some(&sample_cursor)] {
                        let plan = db
                            .explain_media_cursor_plan(sort, ascending, partition_is_extra, cursor)
                            .unwrap()
                            .join(" | ");
                        assert!(
                            plan.contains("SEARCH m USING INDEX"),
                            "Expected SEARCH m USING INDEX for {sort:?} asc={ascending} extra={partition_is_extra} cursor={}: {plan}",
                            cursor.is_some()
                        );
                        assert!(
                            !plan.contains("USE TEMP B-TREE FOR ORDER BY"),
                            "Unexpected TEMP B-TREE FOR ORDER BY for {sort:?} asc={ascending} extra={partition_is_extra} cursor={}: {plan}",
                            cursor.is_some()
                        );
                    }
                }
            }
        }

        let sample_hcur = HistoryCursor {
            last_played_at: "2026-03-01 18:00:00".to_string(),
            id: 42,
        };
        for hcur in [None, Some(&sample_hcur)] {
            let plan = db.explain_history_cursor_plan(hcur).unwrap().join(" | ");
            assert!(
                plan.contains("SEARCH m USING INDEX idx_media_last_played"),
                "Expected SEARCH m USING INDEX idx_media_last_played for history cursor={}: {plan}",
                hcur.is_some()
            );
            assert!(
                !plan.contains("USE TEMP B-TREE FOR ORDER BY"),
                "Unexpected TEMP B-TREE FOR ORDER BY for history cursor={}: {plan}",
                hcur.is_some()
            );
        }

        drop(db);
        cleanup_db(&path);
    }

    #[test]
    fn migration_v10_to_v11_recreates_and_creates_composite_sort_indexes() {
        let path = std::env::temp_dir().join(format!("luma-mig-v10-v11-{}.db", std::process::id()));
        cleanup_db(&path);

        // Build a v10 database with the old indexes (without trailing id) and subtitle_index_state
        {
            let db_init = LibraryDb::open(&path).unwrap();
            let conn = db_init.lock_conn();
            conn.execute_batch(
                r#"
                INSERT INTO subtitle_index_state (media_path, fingerprint, updated_at)
                VALUES ('/vault/keep.mkv', 'v1|fp', '2026-03-01 00:00:00');
                DROP INDEX IF EXISTS idx_media_list_order;
                DROP INDEX IF EXISTS idx_media_last_played;
                DROP INDEX IF EXISTS idx_media_title_order;
                DROP INDEX IF EXISTS idx_media_year_order;
                DROP INDEX IF EXISTS idx_media_rating_order;
                DROP INDEX IF EXISTS idx_media_size_order;
                DROP INDEX IF EXISTS idx_media_duration_order;
                CREATE INDEX idx_media_list_order ON media_items(is_extra ASC, updated_at DESC, size_bytes DESC);
                CREATE INDEX idx_media_last_played ON media_items(last_played_at DESC);
                PRAGMA user_version = 10;
                "#,
            )
            .unwrap();
        }

        let db = LibraryDb::open(&path).unwrap();
        let conn = db.lock_reader();
        let ver: i64 = conn
            .pragma_query_value(None, "user_version", |r| r.get(0))
            .unwrap();
        assert_eq!(ver, SCHEMA_VERSION);

        // subtitle_index_state row must be preserved
        let fp: String = conn
            .query_row(
                "SELECT fingerprint FROM subtitle_index_state WHERE media_path = '/vault/keep.mkv'",
                [],
                |r| r.get(0),
            )
            .unwrap();
        assert_eq!(fp, "v1|fp");

        // Verify all composite sort indexes exist with expected definitions
        for (name, expected_fragment) in [
            (
                "idx_media_list_order",
                "(is_extra ASC, updated_at DESC, size_bytes DESC, id ASC)",
            ),
            ("idx_media_last_played", "(last_played_at DESC, id DESC)"),
            (
                "idx_media_title_order",
                "(is_extra ASC, title COLLATE NOCASE ASC, id ASC)",
            ),
            (
                "idx_media_year_order",
                "(is_extra ASC, COALESCE(year, 0) DESC, id DESC)",
            ),
            (
                "idx_media_rating_order",
                "(is_extra ASC, rating DESC, id DESC)",
            ),
            (
                "idx_media_size_order",
                "(is_extra ASC, size_bytes DESC, id DESC)",
            ),
            (
                "idx_media_duration_order",
                "(is_extra ASC, duration_sec DESC, id DESC)",
            ),
        ] {
            let sql: String = conn
                .query_row(
                    "SELECT sql FROM sqlite_master WHERE type = 'index' AND name = ?1",
                    params![name],
                    |r| r.get(0),
                )
                .unwrap_or_else(|e| panic!("missing index {name}: {e}"));
            assert!(
                sql.contains(expected_fragment),
                "index {name} has unexpected DDL: {sql}"
            );
        }

        drop(conn);
        drop(db);
        cleanup_db(&path);
    }
}
