use crate::keyring::{KEYRING_SENTINEL_PREFIX, SecretStore, default_store, make_source_key};
use rusqlite::{Connection, OpenFlags, params};
use serde::{Deserialize, Serialize};
use std::collections::{HashMap, HashSet};
use std::path::Path;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::{Duration, SystemTime};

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
    #[serde(skip)]
    pub mtime_sec: i64,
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
    pub overview: String,
    #[serde(default)]
    pub rating: f64,
    #[serde(default)]
    pub clearlogo_path: String,
    #[serde(default)]
    pub accent_color: String,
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
            overview: item.overview.clone(),
            rating: item.rating,
            clearlogo_path: item.clearlogo_path.clone(),
            accent_color: item.accent_color.clone(),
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
pub struct RemoteSource {
    pub id: i64,
    pub name: String,
    pub protocol: String,
    pub url: String,
    pub username: String,
    #[serde(skip_serializing)]
    pub secret: String,
    pub has_secret: bool,
    pub online: bool,
    pub last_error: String,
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

const READ_POOL_SIZE: usize = 4;
const SCHEMA_VERSION: i64 = 7;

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
    read_rr: Arc<AtomicUsize>,
    has_trigram_fts: bool,
    secret_store: Arc<dyn SecretStore>,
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

const MEDIA_SELECT_COLUMNS: &str = "m.id, m.path, m.title, m.year, m.season_episode, m.container, m.badges_json, m.size_bytes, m.resume_sec, m.duration_sec, m.is_favorite, m.last_played_at, m.folder_root, m.poster_path, m.backdrop_path, m.source_id, m.is_watched, m.is_extra, m.overview, m.rating, m.clearlogo_path, m.accent_color, m.genres_json, m.director, m.studio, m.actors_json, m.tmdb_id, m.imdb_id";

const MEDIA_SUMMARY_SELECT_COLUMNS: &str = "m.id, m.path, m.title, m.year, m.season_episode, m.container, m.badges_json, m.size_bytes, m.resume_sec, m.duration_sec, m.is_favorite, m.last_played_at, m.folder_root, m.poster_path, m.backdrop_path, m.source_id, m.is_watched, m.is_extra, m.overview, m.rating, m.clearlogo_path, m.accent_color";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MediaSort {
    Recent,
    Title,
    Year,
    Rating,
    Size,
    Duration,
}

impl MediaSort {
    pub fn parse(value: &str) -> Option<Self> {
        match value.trim() {
            "" | "recent" => Some(Self::Recent),
            "title" => Some(Self::Title),
            "year" => Some(Self::Year),
            "rating" => Some(Self::Rating),
            "size" => Some(Self::Size),
            "duration" => Some(Self::Duration),
            _ => None,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(rename_all = "camelCase")]
pub struct MediaCursor {
    pub id: i64,
    pub is_extra: bool,
    pub updated_at: String,
    pub sort_text: String,
    pub sort_num: f64,
    pub sort_size: i64,
}

pub struct MediaPageRequest<'a> {
    pub query: Option<&'a str>,
    pub filter: Option<&'a str>,
    pub folder: Option<&'a str>,
    pub limit: usize,
    pub offset: usize,
    pub sort: MediaSort,
    pub ascending: bool,
    pub cursor: Option<&'a MediaCursor>,
}

fn build_media_cursor_predicate(
    sort: MediaSort,
    ascending: bool,
    cursor: &MediaCursor,
) -> (String, Vec<rusqlite::types::Value>) {
    use rusqlite::types::Value as SqlValue;
    let key_op = if ascending { ">" } else { "<" };
    let id_op = if ascending { ">" } else { "<" };
    let extra = SqlValue::Integer(i64::from(cursor.is_extra));
    match sort {
        MediaSort::Recent => {
            // Descending recency ties break by size DESC then id ASC; ascending reverses the keys.
            let text_op = key_op;
            let size_op = key_op;
            let recent_id_op = if ascending { "<" } else { ">" };
            let clause = format!(
                "m.is_extra > ? OR (m.is_extra = ? AND (m.updated_at {text_op} ? OR (m.updated_at = ? AND (m.size_bytes {size_op} ? OR (m.size_bytes = ? AND m.id {recent_id_op} ?)))))"
            );
            (
                clause,
                vec![
                    extra.clone(),
                    extra,
                    SqlValue::Text(cursor.updated_at.clone()),
                    SqlValue::Text(cursor.updated_at.clone()),
                    SqlValue::Integer(cursor.sort_size),
                    SqlValue::Integer(cursor.sort_size),
                    SqlValue::Integer(cursor.id),
                ],
            )
        }
        MediaSort::Title => {
            let clause = format!(
                "m.is_extra > ? OR (m.is_extra = ? AND (m.title COLLATE NOCASE {key_op} ? OR (m.title COLLATE NOCASE = ? AND m.id {id_op} ?)))"
            );
            (
                clause,
                vec![
                    extra.clone(),
                    extra,
                    SqlValue::Text(cursor.sort_text.clone()),
                    SqlValue::Text(cursor.sort_text.clone()),
                    SqlValue::Integer(cursor.id),
                ],
            )
        }
        MediaSort::Year | MediaSort::Rating | MediaSort::Size | MediaSort::Duration => {
            let (expr, value) = match sort {
                MediaSort::Year => (
                    "CAST(COALESCE(m.year, 0) AS REAL)",
                    SqlValue::Real(cursor.sort_num),
                ),
                MediaSort::Rating => ("COALESCE(m.rating, 0.0)", SqlValue::Real(cursor.sort_num)),
                MediaSort::Size => (
                    "CAST(m.size_bytes AS REAL)",
                    SqlValue::Real(cursor.sort_size as f64),
                ),
                MediaSort::Duration => (
                    "COALESCE(m.duration_sec, 0.0)",
                    SqlValue::Real(cursor.sort_num),
                ),
                MediaSort::Recent | MediaSort::Title => unreachable!(),
            };
            let clause = format!(
                "m.is_extra > ? OR (m.is_extra = ? AND ({expr} {key_op} ? OR ({expr} = ? AND m.id {id_op} ?)))"
            );
            (
                clause,
                vec![
                    extra.clone(),
                    extra,
                    value.clone(),
                    value,
                    SqlValue::Integer(cursor.id),
                ],
            )
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn build_media_cursor_fields(
    id: i64,
    is_extra: bool,
    updated_at: String,
    title: &str,
    year: Option<i32>,
    rating: f64,
    duration_sec: f64,
    size_bytes: i64,
    sort: MediaSort,
) -> MediaCursor {
    let sort_num = match sort {
        MediaSort::Year => year.unwrap_or(0) as f64,
        MediaSort::Rating => rating,
        MediaSort::Duration => duration_sec,
        MediaSort::Recent | MediaSort::Title | MediaSort::Size => 0.0,
    };
    MediaCursor {
        id,
        is_extra,
        updated_at,
        sort_text: if sort == MediaSort::Title {
            title.to_string()
        } else {
            String::new()
        },
        sort_num,
        sort_size: size_bytes,
    }
}

fn build_media_cursor_from_item(
    item: &MediaItem,
    updated_at: String,
    sort: MediaSort,
) -> MediaCursor {
    build_media_cursor_fields(
        item.id,
        item.is_extra,
        updated_at,
        &item.title,
        item.year,
        item.rating,
        item.duration_sec,
        item.size_bytes,
        sort,
    )
}

fn build_media_cursor_from_summary(
    item: &MediaSummary,
    updated_at: String,
    sort: MediaSort,
) -> MediaCursor {
    build_media_cursor_fields(
        item.id,
        item.is_extra,
        updated_at,
        &item.title,
        item.year,
        item.rating,
        item.duration_sec,
        item.size_bytes,
        sort,
    )
}

impl LibraryDb {
    fn lock_conn(&self) -> MutexGuard<'_, Connection> {
        self.conn.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn lock_reader(&self) -> MutexGuard<'_, Connection> {
        if self.read_pool.is_empty() {
            return self.lock_conn();
        }
        let n = self.read_pool.len();
        let start = self.read_rr.fetch_add(1, Ordering::Relaxed) % n;
        // Prefer an uncontended reader connection before blocking behind a slow query
        for step in 0..n {
            if let Ok(guard) = self.read_pool[(start + step) % n].try_lock() {
                return guard;
            }
        }
        self.read_pool[start]
            .lock()
            .unwrap_or_else(|e| e.into_inner())
    }

    pub fn checkpoint_wal(&self) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute_batch("PRAGMA optimize; PRAGMA wal_checkpoint(TRUNCATE);")
    }

    #[cfg(test)]
    pub fn with_secret_store(mut self, store: Arc<dyn SecretStore>) -> Self {
        self.secret_store = store;
        self
    }

    fn resolve_stored_secret(&self, stored: &str) -> String {
        if let Some(key) = stored.strip_prefix(KEYRING_SENTINEL_PREFIX) {
            self.secret_store.lookup(key).unwrap_or_default()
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
        conn.pragma_update(None, "foreign_keys", "ON")?;
        conn.pragma_update(None, "journal_mode", "WAL")?;
        conn.pragma_update(None, "journal_size_limit", 67108864i64)?; // 64 MiB WAL cap
        conn.pragma_update(None, "synchronous", "NORMAL")?;
        conn.pragma_update(None, "busy_timeout", 5000)?;
        conn.pragma_update(None, "temp_store", "MEMORY")?;
        conn.pragma_update(None, "cache_size", -32000)?; // 32MB page cache
        conn.pragma_update(None, "mmap_size", 134217728i64)?; // 128MB mmap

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
                genres_json TEXT NOT NULL DEFAULT '[]',
                director TEXT NOT NULL DEFAULT '',
                studio TEXT NOT NULL DEFAULT '',
                actors_json TEXT NOT NULL DEFAULT '[]',
                tmdb_id TEXT NOT NULL DEFAULT '',
                imdb_id TEXT NOT NULL DEFAULT '',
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

            CREATE TABLE IF NOT EXISTS app_settings (
                key TEXT PRIMARY KEY,
                value TEXT NOT NULL
            );

            CREATE TABLE IF NOT EXISTS subtitle_cues (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                media_path TEXT NOT NULL,
                start_sec REAL NOT NULL,
                end_sec REAL NOT NULL,
                text TEXT NOT NULL
            );
            CREATE INDEX IF NOT EXISTS idx_sub_cues_path ON subtitle_cues(media_path);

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
                "ALTER TABLE media_items ADD COLUMN spec_flags INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE media_items ADD COLUMN is_uhd_hdr INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE media_items ADD COLUMN mtime_sec INTEGER NOT NULL DEFAULT 0",
                "ALTER TABLE media_items ADD COLUMN genres_json TEXT NOT NULL DEFAULT '[]'",
                "ALTER TABLE media_items ADD COLUMN director TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN studio TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN actors_json TEXT NOT NULL DEFAULT '[]'",
                "ALTER TABLE media_items ADD COLUMN tmdb_id TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE media_items ADD COLUMN imdb_id TEXT NOT NULL DEFAULT ''",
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
            tx.pragma_update(None, "user_version", SCHEMA_VERSION)?;
            tx.commit()?;
        }

        // Create all media_items indexes AFTER versioned ALTER TABLE migrations so legacy v0.1..v0.4 DBs upgrade cleanly!
        conn.execute_batch(
            r#"
            CREATE INDEX IF NOT EXISTS idx_media_folder_root ON media_items(folder_root);
            CREATE INDEX IF NOT EXISTS idx_media_last_played ON media_items(last_played_at DESC);
            CREATE INDEX IF NOT EXISTS idx_media_favorite ON media_items(is_favorite);
            CREATE INDEX IF NOT EXISTS idx_media_updated ON media_items(updated_at DESC);
            CREATE INDEX IF NOT EXISTS idx_media_spec_flags ON media_items(spec_flags);
            CREATE INDEX IF NOT EXISTS idx_media_uhd_hdr ON media_items(is_uhd_hdr);
            CREATE INDEX IF NOT EXISTS idx_media_list_order ON media_items(is_extra ASC, updated_at DESC, size_bytes DESC);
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

        // Secondary trigram FTS5 index for O(log N) CJK / substring search (e.g. "超时空", "かぐや")
        let tri_existed = conn
            .prepare("SELECT title FROM media_fts_trigram LIMIT 0")
            .is_ok();
        let tri_setup_ok = conn.execute_batch(
            r#"
            CREATE VIRTUAL TABLE IF NOT EXISTS media_fts_trigram USING fts5(
                title, file_name, badges_json, content='media_items', content_rowid='id', tokenize='trigram'
            );

            DROP TRIGGER IF EXISTS media_tri_ai;
            DROP TRIGGER IF EXISTS media_tri_au;
            DROP TRIGGER IF EXISTS media_tri_ad;

            CREATE TRIGGER media_tri_ai AFTER INSERT ON media_items BEGIN
                INSERT INTO media_fts_trigram(rowid, title, file_name, badges_json)
                VALUES (new.id, new.title, new.file_name, new.badges_json);
            END;

            CREATE TRIGGER media_tri_au AFTER UPDATE OF title, file_name, badges_json ON media_items BEGIN
                INSERT INTO media_fts_trigram(media_fts_trigram, rowid, title, file_name, badges_json)
                VALUES('delete', old.id, old.title, old.file_name, old.badges_json);
                INSERT INTO media_fts_trigram(rowid, title, file_name, badges_json)
                VALUES (new.id, new.title, new.file_name, new.badges_json);
            END;

            CREATE TRIGGER media_tri_ad AFTER DELETE ON media_items BEGIN
                INSERT INTO media_fts_trigram(media_fts_trigram, rowid, title, file_name, badges_json)
                VALUES('delete', old.id, old.title, old.file_name, old.badges_json);
            END;
            "#,
        ).is_ok();
        let has_trigram_fts = tri_setup_ok
            && conn
                .prepare("SELECT title FROM media_fts_trigram LIMIT 0")
                .is_ok();
        if has_trigram_fts && !tri_existed {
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
        // behind background scan writes or progress updates.
        let mut readers = Vec::with_capacity(READ_POOL_SIZE);
        if db_path != Path::new(":memory:") {
            let ro_flags = OpenFlags::SQLITE_OPEN_READ_ONLY | OpenFlags::SQLITE_OPEN_NO_MUTEX;
            for _ in 0..READ_POOL_SIZE {
                if let Ok(rconn) = Connection::open_with_flags(db_path, ro_flags) {
                    let _ = rconn.pragma_update(None, "query_only", "ON");
                    let _ = rconn.pragma_update(None, "busy_timeout", 5000);
                    let _ = rconn.pragma_update(None, "temp_store", "MEMORY");
                    let _ = rconn.pragma_update(None, "cache_size", -16000);
                    let _ = rconn.pragma_update(None, "mmap_size", 134217728i64);
                    readers.push(Mutex::new(rconn));
                }
            }
        }

        Ok(Self {
            conn: Arc::new(Mutex::new(conn)),
            read_pool: Arc::new(readers),
            read_rr: Arc::new(AtomicUsize::new(0)),
            has_trigram_fts,
            secret_store: default_store(),
        })
    }

    fn map_media_row(row: &rusqlite::Row<'_>) -> rusqlite::Result<MediaItem> {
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
            overview: row.get::<_, Option<String>>(18)?.unwrap_or_default(),
            rating: row.get::<_, Option<f64>>(19)?.unwrap_or(0.0),
            clearlogo_path: row.get::<_, Option<String>>(20)?.unwrap_or_default(),
            accent_color: row.get::<_, Option<String>>(21)?.unwrap_or_default(),
            details_loaded: false,
        })
    }

    /// 100x faster batched scan commit + safe ghost file pruning (with unmounted-drive anti-wipe guard!)
    pub fn batch_sync_folder(
        &self,
        folder_root: &str,
        items: &[MediaItem],
    ) -> rusqlite::Result<(usize, usize)> {
        self.batch_sync_folder_with_prune(folder_root, items, true)
    }

    /// Like `batch_sync_folder`, but callers can disable ghost pruning when directory traversal
    /// was incomplete (permission/IO errors) so unseen-but-existing media is never deleted.
    pub fn batch_sync_folder_with_prune(
        &self,
        folder_root: &str,
        items: &[MediaItem],
        allow_prune_ghosts: bool,
    ) -> rusqlite::Result<(usize, usize)> {
        let norm_root = folder_root.trim().trim_end_matches('/');
        if is_forbidden_scan_root(norm_root) {
            eprintln!("[luma-hub] Refusing to sync forbidden or empty scan root: '{folder_root}'");
            return Ok((0, 0));
        }

        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();

        let mut seen = HashSet::with_capacity(items.len());
        {
            let mut existing_stmt = tx.prepare_cached(
                "SELECT badges_json, size_bytes, mtime_sec, enrichment_done FROM media_items WHERE path = ?1",
            )?;
            let mut stmt = tx.prepare_cached(
                r#"
                INSERT INTO media_items (
                    path, title, year, season_episode, container, badges_json, spec_flags, is_uhd_hdr,
                    size_bytes, mtime_sec, folder_root, poster_path, backdrop_path, is_extra, file_name,
                    overview, rating, clearlogo_path, accent_color,
                    genres_json, director, studio, actors_json, tmdb_id, imdb_id,
                    enrichment_done, updated_at
                )
                VALUES (
                    ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8,
                    ?9, ?10, ?11, ?12, ?13, ?14, ?15,
                    ?16, ?17, ?18, ?19,
                    ?20, ?21, ?22, ?23, ?24, ?25,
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
                    duration_sec = CASE WHEN ?27 = 1 THEN 0.0 ELSE media_items.duration_sec END,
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
                    genres_json = CASE WHEN excluded.genres_json != '[]' THEN excluded.genres_json ELSE media_items.genres_json END,
                    director = CASE WHEN excluded.director != '' THEN excluded.director ELSE media_items.director END,
                    studio = CASE WHEN excluded.studio != '' THEN excluded.studio ELSE media_items.studio END,
                    actors_json = CASE WHEN excluded.actors_json != '[]' THEN excluded.actors_json ELSE media_items.actors_json END,
                    tmdb_id = CASE WHEN excluded.tmdb_id != '' THEN excluded.tmdb_id ELSE media_items.tmdb_id END,
                    imdb_id = CASE WHEN excluded.imdb_id != '' THEN excluded.imdb_id ELSE media_items.imdb_id END,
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
                let badges_json =
                    serde_json::to_string(&merged_badges).unwrap_or_else(|_| "[]".into());
                let spec_flags = compute_spec_flags(&merged_badges);
                let is_uhd_hdr = compute_is_uhd_hdr(spec_flags);
                let genres_json =
                    serde_json::to_string(&item.genres).unwrap_or_else(|_| "[]".into());
                let actors_json =
                    serde_json::to_string(&item.actors).unwrap_or_else(|_| "[]".into());
                let fname = Path::new(&item.path)
                    .file_name()
                    .and_then(|s| s.to_str())
                    .unwrap_or("")
                    .to_string();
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
                    if file_replaced { 1 } else { 0 }
                ])?;
                seen.insert(item.path.clone());
            }
        }

        let mut stale_ids: Vec<i64> = Vec::new();
        if allow_prune_ghosts {
            // Prune deleted / moved ghost files under this folder_root AND any previously scanned
            // subdirectories using index-backed binary range `path >= "{norm}/" AND path < "{norm}0"`.
            let (prefix_lo, prefix_hi) = path_prefix_range(norm_root);
            let mut candidates: Vec<(i64, String)> = Vec::new();
            {
                let mut q = tx.prepare(
                    "SELECT id, path FROM media_items WHERE folder_root = ?1 OR (path >= ?2 AND path < ?3)",
                )?;
                let rows = q.query_map(params![norm_root, prefix_lo, prefix_hi], |r| {
                    Ok((r.get::<_, i64>(0)?, r.get::<_, String>(1)?))
                })?;
                for row in rows {
                    candidates.push(row?);
                }
            }

            // Anti-wipe guard (BE-01): refuse to wipe a previously populated library when an external/NAS mountpoint
            // is disconnected or completely empty!
            let allow_prune = if items.is_empty() && !candidates.is_empty() {
                let root_path = Path::new(norm_root);
                if !root_path.is_dir() {
                    eprintln!(
                        "[luma-hub] Refusing to prune {} items: root {} is not accessible (possible unmounted drive)",
                        candidates.len(),
                        norm_root
                    );
                    false
                } else {
                    let dir_is_completely_empty = std::fs::read_dir(root_path)
                        .map(|mut rd| rd.next().is_none())
                        .unwrap_or(true);
                    let is_mount_path = norm_root.starts_with("/mnt/")
                        || norm_root.starts_with("/media/")
                        || norm_root.starts_with("/run/media/");
                    if dir_is_completely_empty && (is_mount_path || candidates.len() >= 3) {
                        eprintln!(
                            "[luma-hub] Refusing to prune {} items from completely empty folder {} (possible unmounted NAS/drive)",
                            candidates.len(),
                            norm_root
                        );
                        false
                    } else {
                        true
                    }
                }
            } else {
                true
            };

            if allow_prune {
                for (id, path) in candidates {
                    if !seen.contains(&path) && !Path::new(&path).exists() {
                        stale_ids.push(id);
                    }
                }
            }
        }
        let pruned = stale_ids.len();
        if !stale_ids.is_empty() {
            let mut del = tx.prepare_cached("DELETE FROM media_items WHERE id = ?1")?;
            for id in stale_ids {
                del.execute(params![id])?;
            }
        }

        tx.commit()?;
        Ok((items.len(), pruned))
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
        let conn = self.lock_conn();
        let affected = conn.execute(
            "UPDATE media_items SET poster_path = ?2, backdrop_path = ?2, accent_color = CASE WHEN ?3 != '' THEN ?3 ELSE accent_color END WHERE path = ?1",
            params![&clean, still_path, accent_color.unwrap_or("")],
        )?;
        if affected == 0 && Path::new(&clean).is_file() {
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
            conn.execute(
                "INSERT INTO media_items (path, title, container, badges_json, size_bytes, folder_root, poster_path, backdrop_path, accent_color, source_id, is_extra, file_name, updated_at) VALUES (?1, ?2, ?3, '[]', ?4, '', ?5, ?5, ?6, 0, 0, ?7, ?8)",
                params![&clean, title, ext, size_bytes, still_path, accent_color.unwrap_or(""), fname, now],
            )?;
        }
        Ok(())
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
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        if let Some(pp) = poster_path.filter(|s| !s.is_empty()) {
            tx.execute(
                "UPDATE media_items SET poster_path = CASE WHEN poster_path = '' OR poster_path IS NULL THEN ?2 ELSE poster_path END, backdrop_path = CASE WHEN backdrop_path = '' OR backdrop_path IS NULL THEN ?2 ELSE backdrop_path END WHERE path = ?1",
                params![&clean, pp],
            )?;
        }
        if Path::new(&clean).is_file()
            && let Ok(meta) = std::fs::metadata(&clean)
        {
            let mtime_sec = meta
                .modified()
                .ok()
                .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
                .map(|d| d.as_secs() as i64)
                .unwrap_or(0);
            let _ = tx.execute(
                "UPDATE media_items SET size_bytes = CASE WHEN size_bytes <= 0 THEN ?2 ELSE size_bytes END, mtime_sec = CASE WHEN mtime_sec <= 0 THEN ?3 ELSE mtime_sec END WHERE path = ?1",
                params![&clean, meta.len() as i64, mtime_sec],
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
            tx.execute(
                "UPDATE media_items SET accent_color = ?2 WHERE path = ?1",
                params![&clean, ac],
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
            // Split on ANY non-alphanumeric separator (e.g. '-', '.', '_') to match SQLite FTS5 unicode61 tokenization!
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
            let has_short_non_ascii = !q.is_ascii()
                && raw_tokens
                    .iter()
                    .any(|w| !w.is_ascii() && w.chars().count() < 3);

            // For 1-2 char non-ASCII/CJK substrings (e.g. "地球", "辉夜"), use multi-token LIKE directly
            // so mid-word CJK hits are NEVER masked when unicode61 hits a single unrelated prefix!
            if !force_like_fallback && !fts_tokens.is_empty() && !has_short_non_ascii {
                let use_trigram = self.has_trigram_fts
                    && !q.is_ascii()
                    && !raw_tokens.is_empty()
                    && raw_tokens.iter().all(|w| w.chars().count() >= 3);
                if use_trigram {
                    from_join.push_str(" INNER JOIN media_fts_trigram ft ON ft.rowid = m.id");
                    where_clauses.push("media_fts_trigram MATCH ?".into());
                    let tri_expr: Vec<String> =
                        raw_tokens.iter().map(|w| format!("\"{w}\"")).collect();
                    bind_vals.push(tri_expr.join(" AND "));
                } else {
                    from_join.push_str(" INNER JOIN media_fts f ON f.rowid = m.id");
                    where_clauses.push("media_fts MATCH ?".into());
                    bind_vals.push(fts_tokens.join(" AND "));
                }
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
        let eff_limit = if limit == 0 {
            10_000
        } else {
            limit.min(10_000)
        };
        // Fetch one extra row as a cheap exact "has more" probe (fixes false hasMore on exact-tail pages).
        let probe_limit = eff_limit + 1;
        let order_clause = if after_id.is_some_and(|v| v > 0) {
            format!(" ORDER BY m.id ASC LIMIT {probe_limit}")
        } else {
            format!(
                " ORDER BY m.is_extra ASC, m.updated_at DESC, m.size_bytes DESC, m.id ASC LIMIT {probe_limit} OFFSET {offset}"
            )
        };
        let select_sql = format!(
            "SELECT m.id, m.path, m.title, m.year, m.season_episode, m.container, m.badges_json, m.size_bytes, m.resume_sec, m.duration_sec, m.is_favorite, m.last_played_at, m.folder_root, m.poster_path, m.backdrop_path, m.source_id, m.is_watched, m.is_extra, m.overview, m.rating, m.clearlogo_path, m.accent_color, m.genres_json, m.director, m.studio, m.actors_json, m.tmdb_id, m.imdb_id {from_join}{where_sql}{order_clause}"
        );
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
        let eff_limit = if limit == 0 {
            10_000
        } else {
            limit.min(10_000)
        };
        let opts = MediaQueryOpts {
            query,
            filter,
            folder,
            after_id,
            force_like_fallback: false,
        };
        let (sql, count_sql, bind_vals, used_fts) = self.build_media_query(opts, limit, offset);
        let params_refs: Vec<&dyn rusqlite::ToSql> = bind_vals
            .iter()
            .map(|s| s as &dyn rusqlite::ToSql)
            .collect();
        let mut stmt = conn.prepare(&sql)?;
        let mut items: Vec<MediaItem> = stmt
            .query_map(params_refs.as_slice(), Self::map_media_row)?
            .collect::<rusqlite::Result<Vec<_>>>()?;

        // Fall back to multi-token LIKE when a non-ASCII/CJK mid-word or punctuated query matched 0 FTS5 tokens
        if items.is_empty()
            && used_fts
            && query.is_some_and(|q| {
                !q.is_ascii()
                    || q.chars()
                        .any(|c| !c.is_alphanumeric() && !c.is_whitespace())
            })
        {
            let (fb_sql, fb_count_sql, fb_vals, _) = self.build_media_query(
                MediaQueryOpts {
                    force_like_fallback: true,
                    ..opts
                },
                limit,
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

    #[allow(clippy::too_many_arguments)]
    fn build_media_cursor_query(
        &self,
        query: Option<&str>,
        filter: Option<&str>,
        folder: Option<&str>,
        sort: MediaSort,
        ascending: bool,
        cursor: Option<&MediaCursor>,
        force_like_fallback: bool,
        limit: usize,
        offset: usize,
        select_columns: &str,
    ) -> (String, String, Vec<rusqlite::types::Value>, usize, bool) {
        use rusqlite::types::Value as SqlValue;
        let (from_join, mut where_sql, base_binds, used_fts) =
            self.build_media_query_parts(MediaQueryOpts {
                query,
                filter,
                folder,
                after_id: None,
                force_like_fallback,
            });
        let count_sql = format!("SELECT COUNT(*) {from_join}{where_sql}");
        let mut all_binds: Vec<SqlValue> = base_binds.into_iter().map(SqlValue::Text).collect();
        let count_bind_count = all_binds.len();

        if let Some(cur) = cursor {
            let (clause, mut cursor_binds) = build_media_cursor_predicate(sort, ascending, cur);
            if where_sql.is_empty() {
                where_sql.push_str(" WHERE (");
            } else {
                where_sql.push_str(" AND (");
            }
            where_sql.push_str(&clause);
            where_sql.push(')');
            all_binds.append(&mut cursor_binds);
        }

        let asc_sql = if ascending { "ASC" } else { "DESC" };
        let order_clause = match sort {
            MediaSort::Recent => {
                let id_dir = if ascending { "DESC" } else { "ASC" };
                format!(
                    "ORDER BY m.is_extra ASC, m.updated_at {asc_sql}, m.size_bytes {asc_sql}, m.id {id_dir}"
                )
            }
            MediaSort::Title => {
                format!("ORDER BY m.is_extra ASC, m.title COLLATE NOCASE {asc_sql}, m.id {asc_sql}")
            }
            MediaSort::Year => {
                format!("ORDER BY m.is_extra ASC, COALESCE(m.year, 0) {asc_sql}, m.id {asc_sql}")
            }
            MediaSort::Rating => format!(
                "ORDER BY m.is_extra ASC, COALESCE(m.rating, 0.0) {asc_sql}, m.id {asc_sql}"
            ),
            MediaSort::Size => {
                format!("ORDER BY m.is_extra ASC, m.size_bytes {asc_sql}, m.id {asc_sql}")
            }
            MediaSort::Duration => format!(
                "ORDER BY m.is_extra ASC, COALESCE(m.duration_sec, 0.0) {asc_sql}, m.id {asc_sql}"
            ),
        };
        let probe_limit = limit.saturating_add(1);
        let offset_sql = if cursor.is_none() && offset > 0 {
            format!(" OFFSET {offset}")
        } else {
            String::new()
        };
        let select_sql = format!(
            "SELECT {select_columns}, m.updated_at {from_join}{where_sql} {order_clause} LIMIT {probe_limit}{offset_sql}"
        );
        (select_sql, count_sql, all_binds, count_bind_count, used_fts)
    }

    fn query_cursor_rows<T, F>(
        &self,
        conn: &Connection,
        sql: &str,
        binds: &[rusqlite::types::Value],
        updated_col: usize,
        map_row: &F,
    ) -> rusqlite::Result<Vec<(T, String)>>
    where
        F: Fn(&rusqlite::Row<'_>) -> rusqlite::Result<T>,
    {
        let params_refs: Vec<&dyn rusqlite::ToSql> =
            binds.iter().map(|v| v as &dyn rusqlite::ToSql).collect();
        let mut stmt = conn.prepare(sql)?;
        let rows = stmt.query_map(params_refs.as_slice(), |row| {
            let item = map_row(row)?;
            let updated_at: String = row.get(updated_col)?;
            Ok((item, updated_at))
        })?;
        rows.collect::<rusqlite::Result<Vec<_>>>()
    }

    fn list_cursor_page<T, F, C>(
        &self,
        req: MediaPageRequest<'_>,
        select_columns: &str,
        updated_col: usize,
        map_row: F,
        make_cursor: C,
    ) -> rusqlite::Result<(Vec<T>, i64, bool, Option<MediaCursor>)>
    where
        F: Fn(&rusqlite::Row<'_>) -> rusqlite::Result<T>,
        C: Fn(&T, String, MediaSort) -> MediaCursor,
    {
        let conn = self.lock_reader();
        let eff_limit = if req.limit == 0 {
            10_000
        } else {
            req.limit.min(10_000)
        };
        let (sql, count_sql, binds, count_bind_count, used_fts) = self.build_media_cursor_query(
            req.query,
            req.filter,
            req.folder,
            req.sort,
            req.ascending,
            req.cursor,
            false,
            eff_limit,
            req.offset,
            select_columns,
        );
        let mut rows = self.query_cursor_rows(&conn, &sql, &binds, updated_col, &map_row)?;
        let mut active_binds = binds;
        let mut active_count_bind_count = count_bind_count;
        let mut active_count_sql = count_sql;

        // Fall back to multi-token LIKE when a non-ASCII/CJK mid-word or punctuated query matched 0 FTS5 tokens
        if rows.is_empty()
            && used_fts
            && req.query.is_some_and(|q| {
                !q.is_ascii()
                    || q.chars()
                        .any(|c| !c.is_alphanumeric() && !c.is_whitespace())
            })
        {
            let (fb_sql, fb_count_sql, fb_binds, fb_count_binds, _) = self
                .build_media_cursor_query(
                    req.query,
                    req.filter,
                    req.folder,
                    req.sort,
                    req.ascending,
                    req.cursor,
                    true,
                    eff_limit,
                    req.offset,
                    select_columns,
                );
            rows = self.query_cursor_rows(&conn, &fb_sql, &fb_binds, updated_col, &map_row)?;
            active_binds = fb_binds;
            active_count_bind_count = fb_count_binds;
            active_count_sql = fb_count_sql;
        }

        let params_refs: Vec<&dyn rusqlite::ToSql> = active_binds[..active_count_bind_count]
            .iter()
            .map(|v| v as &dyn rusqlite::ToSql)
            .collect();
        let total: i64 = conn.query_row(&active_count_sql, params_refs.as_slice(), |r| r.get(0))?;
        let has_more = rows.len() > eff_limit;
        rows.truncate(eff_limit);
        let next_cursor = if has_more {
            rows.last()
                .map(|(item, updated_at)| make_cursor(item, updated_at.clone(), req.sort))
        } else {
            None
        };
        Ok((
            rows.into_iter().map(|(item, _)| item).collect(),
            total,
            has_more,
            next_cursor,
        ))
    }

    pub fn list_media_page_cursor(
        &self,
        req: MediaPageRequest<'_>,
    ) -> rusqlite::Result<(Vec<MediaItem>, i64, bool, Option<MediaCursor>)> {
        self.list_cursor_page(
            req,
            MEDIA_SELECT_COLUMNS,
            28,
            Self::map_media_row,
            build_media_cursor_from_item,
        )
    }

    pub fn list_media_summary_page_cursor(
        &self,
        req: MediaPageRequest<'_>,
    ) -> rusqlite::Result<(Vec<MediaSummary>, i64, bool, Option<MediaCursor>)> {
        self.list_cursor_page(
            req,
            MEDIA_SUMMARY_SELECT_COLUMNS,
            22,
            Self::map_media_summary_row,
            build_media_cursor_from_summary,
        )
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
    pub fn list_media_with_accent(&self) -> rusqlite::Result<Vec<MediaItem>> {
        let conn = self.lock_reader();
        let mut stmt = conn.prepare(
            "SELECT m.id, m.path, m.title, m.year, m.season_episode, m.container, m.badges_json, m.size_bytes, m.resume_sec, m.duration_sec, m.is_favorite, m.last_played_at, m.folder_root, m.poster_path, m.backdrop_path, m.source_id, m.is_watched, m.is_extra, m.overview, m.rating, m.clearlogo_path, m.accent_color, m.genres_json, m.director, m.studio, m.actors_json, m.tmdb_id, m.imdb_id \
             FROM media_items m \
             WHERE m.folder_root != '__remote__' AND m.accent_color LIKE '#______%' \
             ORDER BY m.is_extra ASC, m.id DESC",
        )?;
        let rows = stmt.query_map([], Self::map_media_row)?;
        rows.collect::<rusqlite::Result<Vec<_>>>()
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
        let conn = self.lock_conn();
        conn.execute("DELETE FROM media_items WHERE path = ?1", params![&clean])?;
        Ok(())
    }

    #[cfg(test)]
    pub fn list_history(&self) -> rusqlite::Result<Vec<MediaItem>> {
        self.list_history_paged(500, 0)
    }

    pub fn list_history_paged(
        &self,
        limit: usize,
        offset: usize,
    ) -> rusqlite::Result<Vec<MediaItem>> {
        let eff_limit = if limit == 0 { 5000 } else { limit.min(5000) } as i64;
        let conn = self.lock_reader();
        let mut stmt = conn.prepare(
            r#"
            SELECT id, path, title, year, season_episode, container, badges_json, size_bytes, resume_sec, duration_sec, is_favorite, last_played_at, folder_root, poster_path, backdrop_path, source_id, is_watched, is_extra, overview, rating, clearlogo_path, accent_color, genres_json, director, studio, actors_json, tmdb_id, imdb_id
            FROM media_items
            WHERE last_played_at IS NOT NULL
            ORDER BY last_played_at DESC LIMIT ?1 OFFSET ?2
            "#,
        )?;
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

        // Clamp completed/EOF playback to resume_sec = 0.0 and mark watched!
        let finished = completed
            || (duration > 10.0 && (position >= duration * 0.95 || (duration - position) <= 2.0));
        let stored_pos = if finished
            || (duration > 10.0 && (position >= duration * 0.98 || (duration - position) <= 2.0))
        {
            0.0
        } else {
            position.max(0.0)
        };

        let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();
        let affected = conn.execute(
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
                now,
                source_id,
                if finished { 1 } else { 0 }
            ],
        )?;
        if affected == 0 {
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
            conn.execute(
                r#"
                INSERT INTO media_items (path, title, container, badges_json, size_bytes, resume_sec, duration_sec, is_watched, last_played_at, folder_root, poster_path, backdrop_path, source_id, is_extra, file_name, updated_at)
                VALUES (?1, ?2, ?3, '[]', ?4, ?5, ?6, ?7, ?8, ?9, '', '', ?10, 0, ?11, ?8)
                "#,
                params![
                    &clean_path,
                    clean_title,
                    ext,
                    size_bytes,
                    stored_pos,
                    duration,
                    if finished { 1 } else { 0 },
                    now,
                    folder_root,
                    source_id,
                    fname
                ],
            )?;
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

    pub fn remove_history_item(&self, path: &str) -> rusqlite::Result<()> {
        let clean = redact_url_credentials(path);
        let conn = self.lock_conn();
        conn.execute(
            "UPDATE media_items SET last_played_at = NULL, resume_sec = 0.0 WHERE path = ?1",
            params![&clean],
        )?;
        Ok(())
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
        let eff = if limit == 0 {
            10_000
        } else {
            limit.min(10_000)
        };
        self.list_media(None, Some("favorites"), None, eff, offset)
    }

    pub fn item_count(&self) -> i64 {
        let conn = self.lock_reader();
        conn.query_row(
            "SELECT COUNT(*) FROM media_items WHERE folder_root != '__remote__'",
            [],
            |r| r.get(0),
        )
        .unwrap_or(0)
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
        Ok(inserted)
    }

    pub fn search_dialogue(&self, query: &str, limit: usize) -> rusqlite::Result<Vec<DialogueHit>> {
        let q = query.trim();
        if q.chars().count() < 2 {
            return Ok(Vec::new());
        }
        let lim = limit.clamp(1, 60) as i64;
        let conn = self.lock_reader();

        // Use FTS5 trigram MATCH for queries >= 3 chars (O(log N) across 500k+ subtitle lines),
        // or unicode61 FTS5 token prefix MATCH when trigram tokenizer is unavailable,
        // falling back to escaped LIKE for 2-char CJK substrings.
        let fts_query_opt: Option<String> = if self.has_trigram_fts && q.chars().count() >= 3 {
            let escaped = q.replace('"', "\"\"");
            Some(format!("\"{escaped}\""))
        } else if !self.has_trigram_fts {
            let tokens: Vec<String> = q
                .split(|c: char| !c.is_alphanumeric())
                .filter(|w| !w.is_empty())
                .map(|w| format!("\"{w}\"*"))
                .collect();
            if tokens.is_empty() {
                None
            } else {
                Some(tokens.join(" AND "))
            }
        } else {
            None
        };

        if let Some(fts_expr) = fts_query_opt
            && let Ok(mut stmt) = conn.prepare(
                "SELECT c.media_path, COALESCE(m.title, c.media_path), c.start_sec, c.end_sec, c.text, \
                 COALESCE(m.poster_path, ''), COALESCE(m.source_id, 0) \
                 FROM subtitle_cues_fts f \
                 JOIN subtitle_cues c ON c.id = f.rowid \
                 LEFT JOIN media_items m ON m.path = c.media_path \
                 WHERE subtitle_cues_fts MATCH ?1 \
                 LIMIT ?2",
            )
        {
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

        let like_pat = format!(
            "%{}%",
            q.replace('\\', "\\\\")
                .replace('%', "\\%")
                .replace('_', "\\_")
        );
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

    // Remote sources (Linux Secret Service keyring with transparent SQLite fallback in headless sandboxes)
    pub fn add_source(
        &self,
        name: &str,
        protocol: &str,
        url: &str,
        username: &str,
        secret: &str,
    ) -> rusqlite::Result<i64> {
        let db_secret = if secret.is_empty() {
            String::new()
        } else {
            let key = make_source_key(url);
            if self.secret_store.store(&key, secret).is_ok() {
                format!("{KEYRING_SENTINEL_PREFIX}{key}")
            } else {
                // Transparent fallback when Secret Service daemon is unavailable (e.g. headless CI)
                secret.to_string()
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
        let id: i64 = conn.query_row(
            "SELECT id FROM remote_sources WHERE url = ?1",
            params![url],
            |r| r.get(0),
        )?;
        Ok(id)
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
        let resolved = self.resolve_stored_secret(&raw_row.5);
        Ok(RemoteSource {
            id: raw_row.0,
            name: raw_row.1,
            protocol: raw_row.2,
            url: raw_row.3,
            username: raw_row.4,
            has_secret: !raw_row.5.is_empty(),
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
        if let Some(sec) = stored_sec
            && let Some(key) = sec.strip_prefix(KEYRING_SENTINEL_PREFIX)
        {
            let _ = self.secret_store.delete(key);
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
                let resolved = self.resolve_stored_secret(&r.5);
                RemoteSource {
                    id: r.0,
                    name: r.1,
                    protocol: r.2,
                    url: r.3,
                    username: r.4,
                    has_secret: !r.5.is_empty(),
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
        group: Option<&str>,
        query: Option<&str>,
        limit: usize,
        offset: usize,
        use_fts: bool,
    ) -> rusqlite::Result<(Vec<IptvChannel>, i64)> {
        let mut from_join = String::from("FROM iptv_channels c");
        let mut wheres: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();

        if let Some(g) = group
            .map(str::trim)
            .filter(|s| !s.is_empty() && *s != "全部")
        {
            wheres.push("c.group_name = ?".into());
            binds.push(g.to_string());
        }
        if let Some(q) = query.map(str::trim).filter(|s| !s.is_empty()) {
            if use_fts {
                from_join.push_str(" INNER JOIN iptv_channels_fts f ON f.rowid = c.id");
                wheres.push("iptv_channels_fts MATCH ?".into());
                if self.has_trigram_fts {
                    let escaped = q.replace('"', "\"\"");
                    binds.push(format!("\"{escaped}\""));
                } else {
                    let toks: Vec<String> = q
                        .split(|ch: char| !ch.is_alphanumeric())
                        .filter(|w| !w.is_empty())
                        .map(|w| format!("\"{w}\"*"))
                        .collect();
                    binds.push(toks.join(" AND "));
                }
            } else {
                wheres.push(
                    "(c.name LIKE ? ESCAPE '\\' OR c.group_name LIKE ? ESCAPE '\\' OR c.tvg_id LIKE ? ESCAPE '\\')".into(),
                );
                let like = format!("%{}%", escape_like(q));
                binds.push(like.clone());
                binds.push(like.clone());
                binds.push(like);
            }
        }

        let where_sql = if wheres.is_empty() {
            String::new()
        } else {
            format!(" WHERE {}", wheres.join(" AND "))
        };
        let eff_limit = if limit == 0 {
            10_000
        } else {
            limit.min(10_000)
        };
        let count_sql = format!("SELECT COUNT(*) {from_join}{where_sql}");
        let select_sql = format!(
            "SELECT c.id, c.name, c.group_name, c.url, c.is_favorite, c.logo_url, c.user_agent, c.referrer, c.tvg_id, c.epg_url, c.catchup \
             {from_join}{where_sql} ORDER BY c.is_favorite DESC, c.id ASC LIMIT {eff_limit} OFFSET {offset}"
        );
        let params_refs: Vec<&dyn rusqlite::ToSql> =
            binds.iter().map(|s| s as &dyn rusqlite::ToSql).collect();
        let total: i64 = conn.query_row(&count_sql, params_refs.as_slice(), |r| r.get(0))?;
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
            })
        })?;
        let channels = rows.collect::<rusqlite::Result<Vec<_>>>()?;
        Ok((channels, total))
    }

    pub fn list_iptv(
        &self,
        group: Option<&str>,
        query: Option<&str>,
        limit: usize,
        offset: usize,
    ) -> rusqlite::Result<(Vec<IptvChannel>, Vec<String>, i64)> {
        let conn = self.lock_reader();
        let mut groups = vec!["全部".to_string()];
        {
            let mut gstmt = conn
                .prepare("SELECT DISTINCT group_name FROM iptv_channels ORDER BY group_name ASC")?;
            let grows = gstmt.query_map([], |r| r.get::<_, String>(0))?;
            for g in grows {
                let g = g?;
                if !g.is_empty() && g != "全部" {
                    groups.push(g);
                }
            }
        }

        let trimmed_q = query.map(str::trim).filter(|s| !s.is_empty());
        let can_use_fts = trimmed_q.is_some_and(|q| {
            if self.has_trigram_fts {
                q.chars().count() >= 3
            } else {
                q.chars().any(char::is_alphanumeric)
            }
        });

        if can_use_fts
            && let Ok((channels, total)) =
                self.run_iptv_query(&conn, group, trimmed_q, limit, offset, true)
            && (total > 0 || trimmed_q.is_some_and(|q| q.chars().all(char::is_alphanumeric)))
        {
            return Ok((channels, groups, total));
        }

        let (channels, total) =
            self.run_iptv_query(&conn, group, trimmed_q, limit, offset, false)?;
        Ok((channels, groups, total))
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

    pub fn toggle_iptv_fav(&self, id: i64) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute(
            "UPDATE iptv_channels SET is_favorite = 1 - is_favorite WHERE id = ?1",
            params![id],
        )?;
        Ok(())
    }

    pub fn clear_iptv(&self) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute("DELETE FROM iptv_channels", [])?;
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
            map.insert(k, v);
        }
        Ok(map)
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

        // 2. Nested subdir ghost pruning: scan parent -> scan subdir (overwriting folder_root) -> delete file -> rescan parent
        let root_str = root.to_string_lossy().to_string();
        let sub_str = sub.to_string_lossy().to_string();
        let sf_str = sub_file.to_string_lossy().to_string();
        db.batch_sync_folder(&root_str, &[mk(&sf_str, &root_str)])
            .unwrap();
        db.batch_sync_folder(&sub_str, &[mk(&sf_str, &sub_str)])
            .unwrap();
        std::fs::remove_file(&sub_file).unwrap();
        let (_, pruned) = db.batch_sync_folder(&root_str, &[]).unwrap();
        assert_eq!(
            pruned, 1,
            "Rescanning parent folder MUST prune deleted file from previously scanned subdir!"
        );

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
        assert_eq!(db.read_pool_len(), READ_POOL_SIZE);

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
}
