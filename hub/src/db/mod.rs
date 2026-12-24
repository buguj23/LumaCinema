use rusqlite::{Connection, OpenFlags, params};
use serde::{Deserialize, Serialize};
use std::collections::{HashMap, HashSet};
use std::path::Path;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};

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
}

const SPEC_4K: i64 = 1 << 0;
const SPEC_HDR: i64 = 1 << 1;
const SPEC_DV: i64 = 1 << 2;
const SPEC_HIRES: i64 = 1 << 3;

fn compute_spec_flags(badges: &[String]) -> i64 {
    let mut flags = 0i64;
    for b in badges {
        let u = b.to_ascii_uppercase();
        if u == "4K" || u == "8K" || u == "2160P" {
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

const READ_POOL_SIZE: usize = 4;

#[derive(Clone)]
pub struct LibraryDb {
    conn: Arc<Mutex<Connection>>,
    read_pool: Arc<Vec<Mutex<Connection>>>,
    read_rr: Arc<AtomicUsize>,
}

impl LibraryDb {
    fn lock_conn(&self) -> MutexGuard<'_, Connection> {
        self.conn.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn lock_reader(&self) -> MutexGuard<'_, Connection> {
        if self.read_pool.is_empty() {
            return self.lock_conn();
        }
        let idx = self.read_rr.fetch_add(1, Ordering::Relaxed) % self.read_pool.len();
        self.read_pool[idx].lock().unwrap_or_else(|e| e.into_inner())
    }

    #[cfg(test)]
    pub fn read_pool_len(&self) -> usize {
        self.read_pool.len()
    }

    pub fn open(db_path: &Path) -> rusqlite::Result<Self> {
        if let Some(parent) = db_path.parent() {
            let _ = std::fs::create_dir_all(parent);
        }
        let conn = Connection::open(db_path)?;
        conn.pragma_update(None, "journal_mode", "WAL")?;
        conn.pragma_update(None, "synchronous", "NORMAL")?;
        conn.pragma_update(None, "busy_timeout", 5000)?;
        conn.pragma_update(None, "temp_store", "MEMORY")?;
        conn.pragma_update(None, "cache_size", -32000)?; // 32MB page cache
        conn.pragma_update(None, "mmap_size", 134217728i64)?; // 128MB mmap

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
                size_bytes INTEGER NOT NULL DEFAULT 0,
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
                updated_at TEXT NOT NULL
            );

            CREATE INDEX IF NOT EXISTS idx_media_folder_root ON media_items(folder_root);
            CREATE INDEX IF NOT EXISTS idx_media_last_played ON media_items(last_played_at DESC);
            CREATE INDEX IF NOT EXISTS idx_media_favorite ON media_items(is_favorite);
            CREATE INDEX IF NOT EXISTS idx_media_updated ON media_items(updated_at DESC);

            CREATE TABLE IF NOT EXISTS tickets (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                path TEXT NOT NULL,
                title TEXT NOT NULL,
                rating INTEGER NOT NULL DEFAULT 5,
                note TEXT NOT NULL DEFAULT '',
                watched_at TEXT NOT NULL,
                specs TEXT NOT NULL DEFAULT '',
                barcode_json TEXT NOT NULL,
                source_id INTEGER NOT NULL DEFAULT 0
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
                is_favorite INTEGER NOT NULL DEFAULT 0
            );
            CREATE INDEX IF NOT EXISTS idx_iptv_group ON iptv_channels(group_name);

            CREATE TABLE IF NOT EXISTS app_settings (
                key TEXT PRIMARY KEY,
                value TEXT NOT NULL
            );
            "#,
        )?;

        // Safe migrations for existing v0.1/v0.2 databases
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN is_favorite INTEGER NOT NULL DEFAULT 0", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN is_watched INTEGER NOT NULL DEFAULT 0", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN last_played_at TEXT", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN folder_root TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN poster_path TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN backdrop_path TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN source_id INTEGER NOT NULL DEFAULT 0", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN is_extra INTEGER NOT NULL DEFAULT 0", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN file_name TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN overview TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN rating REAL NOT NULL DEFAULT 0.0", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN clearlogo_path TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN accent_color TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN spec_flags INTEGER NOT NULL DEFAULT 0", []);
        let _ = conn.execute("CREATE INDEX IF NOT EXISTS idx_media_spec_flags ON media_items(spec_flags)", []);
        let _ = conn.execute("ALTER TABLE tickets ADD COLUMN source_id INTEGER NOT NULL DEFAULT 0", []);
        let _ = conn.execute("ALTER TABLE tickets ADD COLUMN still_path TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE remote_sources ADD COLUMN username TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE remote_sources ADD COLUMN secret TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE remote_sources ADD COLUMN online INTEGER NOT NULL DEFAULT 0", []);
        let _ = conn.execute("ALTER TABLE remote_sources ADD COLUMN last_error TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE iptv_channels ADD COLUMN logo_url TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE iptv_channels ADD COLUMN user_agent TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE iptv_channels ADD COLUMN referrer TEXT NOT NULL DEFAULT ''", []);

        // Backfill indexed spec_flags bitmask for migrated databases so 4K/HDR filters run in microseconds
        {
            let mut missing_flags: Vec<(i64, i64)> = Vec::new();
            if let Ok(mut stmt) = conn.prepare("SELECT id, badges_json FROM media_items WHERE spec_flags = 0 AND badges_json != '[]'")
                && let Ok(rows) = stmt.query_map([], |r| Ok((r.get::<_, i64>(0)?, r.get::<_, String>(1)?)))
            {
                for (id, bj) in rows.flatten() {
                    let badges: Vec<String> = serde_json::from_str(&bj).unwrap_or_default();
                    let fl = compute_spec_flags(&badges);
                    if fl != 0 {
                        missing_flags.push((id, fl));
                    }
                }
            }
            if !missing_flags.is_empty()
                && let Ok(mut upd) = conn.prepare("UPDATE media_items SET spec_flags = ?2 WHERE id = ?1")
            {
                for (id, fl) in missing_flags {
                    let _ = upd.execute(params![id, fl]);
                }
            }
        }

        // Backfill file_name for any migrated rows so FTS5 never leaks parent directory tags into unrelated files
        {
            let mut missing: Vec<(i64, String)> = Vec::new();
            if let Ok(mut stmt) = conn.prepare("SELECT id, path FROM media_items WHERE file_name = ''")
                && let Ok(rows) = stmt.query_map([], |r| Ok((r.get::<_, i64>(0)?, r.get::<_, String>(1)?)))
            {
                for row in rows.flatten() {
                    missing.push(row);
                }
            }
            if !missing.is_empty()
                && let Ok(mut upd) = conn.prepare("UPDATE media_items SET file_name = ?2 WHERE id = ?1")
            {
                for (id, p) in missing {
                    let fname = Path::new(&p)
                        .file_name()
                        .and_then(|s| s.to_str())
                        .unwrap_or("")
                        .to_string();
                    let _ = upd.execute(params![id, fname]);
                }
            }
        }

        // Standardize FTS5 table using (title, file_name, badges_json, season_episode) so parent directory
        // folder names never cause Extra/Menu.mkv to falsely match searches for FLAC/HEVC or main film title!
        // Only trigger FTS updates when searchable metadata columns actually change (NOT on 5s resume_sec updates!)
        let fts_ok = conn.prepare("SELECT title, file_name, badges_json, season_episode FROM media_fts LIMIT 0").is_ok();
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
        let _ = conn.execute_batch(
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
        );
        if !tri_existed {
            let _ = conn.execute("INSERT INTO media_fts_trigram(media_fts_trigram) VALUES('rebuild')", []);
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
            is_extra: row.get::<_, i64>(17).unwrap_or(0) != 0,
            overview: row.get::<_, String>(18).unwrap_or_default(),
            rating: row.get::<_, f64>(19).unwrap_or(0.0),
            clearlogo_path: row.get::<_, String>(20).unwrap_or_default(),
            accent_color: row.get::<_, String>(21).unwrap_or_default(),
        })
    }

    /// 100x faster batched scan commit + ghost file pruning in a single SQLite transaction
    pub fn batch_sync_folder(&self, folder_root: &str, items: &[MediaItem]) -> rusqlite::Result<(usize, usize)> {
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();

        let mut seen = HashSet::with_capacity(items.len());
        {
            let mut existing_badges_stmt = tx.prepare_cached(
                "SELECT badges_json FROM media_items WHERE path = ?1",
            )?;
            let mut stmt = tx.prepare_cached(
                r#"
                INSERT INTO media_items (path, title, year, season_episode, container, badges_json, spec_flags, size_bytes, folder_root, poster_path, backdrop_path, is_extra, file_name, overview, rating, clearlogo_path, accent_color, updated_at)
                VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, ?17, ?18)
                ON CONFLICT(path) DO UPDATE SET
                    title = excluded.title,
                    year = excluded.year,
                    season_episode = excluded.season_episode,
                    container = excluded.container,
                    badges_json = CASE WHEN excluded.badges_json != '[]' THEN excluded.badges_json ELSE media_items.badges_json END,
                    spec_flags = CASE WHEN excluded.spec_flags != 0 THEN excluded.spec_flags ELSE media_items.spec_flags END,
                    size_bytes = excluded.size_bytes,
                    folder_root = CASE WHEN excluded.folder_root != '' THEN excluded.folder_root ELSE media_items.folder_root END,
                    poster_path = CASE WHEN excluded.poster_path != '' THEN excluded.poster_path ELSE media_items.poster_path END,
                    backdrop_path = CASE WHEN excluded.backdrop_path != '' THEN excluded.backdrop_path ELSE media_items.backdrop_path END,
                    is_extra = excluded.is_extra,
                    file_name = excluded.file_name,
                    overview = CASE WHEN excluded.overview != '' THEN excluded.overview ELSE media_items.overview END,
                    rating = CASE WHEN excluded.rating > 0.0 THEN excluded.rating ELSE media_items.rating END,
                    clearlogo_path = CASE WHEN excluded.clearlogo_path != '' THEN excluded.clearlogo_path ELSE media_items.clearlogo_path END,
                    accent_color = CASE WHEN excluded.accent_color != '' THEN excluded.accent_color ELSE media_items.accent_color END,
                    updated_at = excluded.updated_at
                "#,
            )?;

            for item in items {
                // Union existing probed badges (e.g. 10-bit / HDR from ffprobe) with freshly parsed
                // filename/parent badges so re-scanning a folder NEVER wipes probed stream metadata!
                let mut merged_badges = item.badges.clone();
                if let Ok(existing_json) = existing_badges_stmt.query_row(params![&item.path], |r| r.get::<_, String>(0))
                    && let Ok(existing) = serde_json::from_str::<Vec<String>>(&existing_json)
                {
                    for b in existing {
                        if !merged_badges.iter().any(|x| x.eq_ignore_ascii_case(&b)) {
                            merged_badges.push(b);
                        }
                    }
                }
                let badges_json = serde_json::to_string(&merged_badges).unwrap_or_else(|_| "[]".into());
                let spec_flags = compute_spec_flags(&merged_badges);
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
                    item.size_bytes,
                    item.folder_root,
                    item.poster_path,
                    item.backdrop_path,
                    if item.is_extra { 1 } else { 0 },
                    fname,
                    item.overview,
                    item.rating,
                    item.clearlogo_path,
                    item.accent_color,
                    now
                ])?;
                seen.insert(item.path.clone());
            }
        }

        // Prune deleted / moved ghost files under this folder_root AND any previously scanned subdirectories
        let norm_root = folder_root.trim_end_matches('/');
        let subdir_prefix = format!("{}/%", escape_like(norm_root));
        let mut stale_ids: Vec<i64> = Vec::new();
        {
            let mut q = tx.prepare(
                "SELECT id, path FROM media_items WHERE folder_root = ?1 OR path LIKE ?2 ESCAPE '\\'",
            )?;
            let rows = q.query_map(params![norm_root, subdir_prefix], |r| {
                Ok((r.get::<_, i64>(0)?, r.get::<_, String>(1)?))
            })?;
            for row in rows.flatten() {
                if !seen.contains(&row.1) && !Path::new(&row.1).exists() {
                    stale_ids.push(row.0);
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
    /// or lacks an ambient accent_color while having artwork, so files with local poster.jpg
    /// or audio-only tracks still get ffprobe metadata & ambient color enrichment.
    pub fn paths_missing_duration(&self, candidates: &[String]) -> HashSet<String> {
        let mut missing = HashSet::new();
        if candidates.is_empty() {
            return missing;
        }
        let conn = self.lock_reader();
        if let Ok(mut stmt) = conn.prepare_cached(
            "SELECT duration_sec, accent_color, poster_path, backdrop_path FROM media_items WHERE path = ?1",
        ) {
            for p in candidates {
                let row: (f64, String, String, String) = stmt
                    .query_row(params![p], |r| {
                        Ok((
                            r.get::<_, f64>(0).unwrap_or(0.0),
                            r.get::<_, String>(1).unwrap_or_default(),
                            r.get::<_, String>(2).unwrap_or_default(),
                            r.get::<_, String>(3).unwrap_or_default(),
                        ))
                    })
                    .unwrap_or((0.0, String::new(), String::new(), String::new()));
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
             WHERE folder_root != '__remote__' AND source_id = 0 \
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
        let row: (String, String, String, String, f64, i64) = conn
            .query_row(
                "SELECT poster_path, backdrop_path, badges_json, accent_color, duration_sec, size_bytes FROM media_items WHERE path = ?1",
                params![&clean],
                |r| {
                    Ok((
                        r.get::<_, String>(0).unwrap_or_default(),
                        r.get::<_, String>(1).unwrap_or_default(),
                        r.get::<_, String>(2).unwrap_or_default(),
                        r.get::<_, String>(3).unwrap_or_default(),
                        r.get::<_, f64>(4).unwrap_or(0.0),
                        r.get::<_, i64>(5).unwrap_or(0),
                    ))
                },
            )
            .unwrap_or_default();
        let poster_ok = !row.0.is_empty() && Path::new(&row.0).is_file();
        let backdrop_ok = !row.1.is_empty() && Path::new(&row.1).is_file();
        !poster_ok || !backdrop_ok || row.2.is_empty() || row.2 == "[]" || row.3.is_empty() || row.4 <= 0.5 || row.5 <= 0
    }

    pub fn set_custom_still(&self, path: &str, still_path: &str, accent_color: Option<&str>) -> rusqlite::Result<()> {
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
            let size_bytes = std::fs::metadata(&clean).map(|m| m.len() as i64).unwrap_or(0);
            let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();
            let _ = conn.execute(
                "INSERT INTO media_items (path, title, container, badges_json, size_bytes, folder_root, poster_path, backdrop_path, accent_color, source_id, is_extra, file_name, updated_at) VALUES (?1, ?2, ?3, '[]', ?4, '', ?5, ?5, ?6, 0, 0, ?7, ?8)",
                params![&clean, title, ext, size_bytes, still_path, accent_color.unwrap_or(""), fname, now],
            );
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
        if path.is_empty() {
            return Ok(());
        }
        let conn = self.lock_conn();
        if let Some(pp) = poster_path.filter(|s| !s.is_empty()) {
            conn.execute(
                "UPDATE media_items SET poster_path = CASE WHEN poster_path = '' OR poster_path IS NULL THEN ?2 ELSE poster_path END, backdrop_path = CASE WHEN backdrop_path = '' OR backdrop_path IS NULL THEN ?2 ELSE backdrop_path END WHERE path = ?1",
                params![path, pp],
            )?;
        }
        if Path::new(path).is_file()
            && let Ok(meta) = std::fs::metadata(path)
        {
            let _ = conn.execute(
                "UPDATE media_items SET size_bytes = CASE WHEN size_bytes <= 0 THEN ?2 ELSE size_bytes END WHERE path = ?1",
                params![path, meta.len() as i64],
            );
        }
        // Clean legacy raw-extension titles (e.g. "Chou Kaguya-hime!.mkv" -> "Chou Kaguya-hime!")
        if let (Some(ext), Some(stem)) = (
            Path::new(path).extension().and_then(|s| s.to_str()),
            Path::new(path).file_stem().and_then(|s| s.to_str()),
        ) && !ext.is_empty() && !stem.is_empty() {
            let raw_name = format!("{stem}.{ext}");
            let _ = conn.execute(
                "UPDATE media_items SET title = ?2 WHERE path = ?1 AND title = ?3",
                params![path, stem, raw_name],
            );
        }
        if let Some(ac) = accent_color.filter(|s| !s.is_empty()) {
            conn.execute(
                "UPDATE media_items SET accent_color = ?2 WHERE path = ?1",
                params![path, ac],
            )?;
        }
        if let Some(dur) = duration_sec.filter(|d| d.is_finite() && *d > 0.5) {
            conn.execute(
                "UPDATE media_items SET duration_sec = CASE WHEN duration_sec <= 0.5 THEN ?2 ELSE duration_sec END WHERE path = ?1",
                params![path, dur],
            )?;
        }
        if !probed_badges.is_empty() {
            let existing_json: String = conn
                .query_row(
                    "SELECT badges_json FROM media_items WHERE path = ?1",
                    params![path],
                    |r| r.get(0),
                )
                .unwrap_or_else(|_| "[]".into());
            let mut merged: Vec<String> = serde_json::from_str(&existing_json).unwrap_or_default();
            let is_res = |s: &str| {
                s.eq_ignore_ascii_case("8K")
                    || s.eq_ignore_ascii_case("4K")
                    || s.eq_ignore_ascii_case("1080P")
                    || s.eq_ignore_ascii_case("720P")
            };
            // If ffprobe discovered the true pixel resolution, replace any conflicting filename-guessed resolution
            if probed_badges.iter().any(|b| is_res(b)) {
                merged.retain(|x| !is_res(x));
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
                conn.execute(
                    "UPDATE media_items SET badges_json = ?2, spec_flags = ?3 WHERE path = ?1",
                    params![path, new_json, spec_flags],
                )?;
            }
        }
        Ok(())
    }

    pub fn prune_orphan_thumbnails(&self, thumb_dir: &Path) -> rusqlite::Result<usize> {
        if !thumb_dir.is_dir() {
            return Ok(0);
        }
        let conn = self.lock_conn();
        let mut active: HashSet<String> = HashSet::new();
        {
            let mut stmt = conn.prepare(
                "SELECT poster_path FROM media_items WHERE poster_path != '' \
                 UNION SELECT backdrop_path FROM media_items WHERE backdrop_path != '' \
                 UNION SELECT still_path FROM tickets WHERE still_path != ''",
            )?;
            let rows = stmt.query_map([], |r| r.get::<_, String>(0))?;
            for p in rows.flatten() {
                active.insert(p);
            }
        }
        let mut removed = 0usize;
        if let Ok(rd) = std::fs::read_dir(thumb_dir) {
            for ent in rd.flatten() {
                let p = ent.path();
                if p.is_file() {
                    let s = p.to_string_lossy().to_string();
                    if !active.contains(&s) && std::fs::remove_file(&p).is_ok() {
                        removed += 1;
                    }
                }
            }
        }
        removed += crate::scanner::prune_scrub_cache_dir(&thumb_dir.join("scrub"), 100 * 1024 * 1024, 300);
        Ok(removed)
    }

    fn build_media_query(
        query: Option<&str>,
        filter: Option<&str>,
        folder: Option<&str>,
        limit: usize,
        offset: usize,
        force_like_fallback: bool,
    ) -> (String, Vec<String>, bool) {
        let mut sql = String::from(
            "SELECT m.id, m.path, m.title, m.year, m.season_episode, m.container, m.badges_json, m.size_bytes, m.resume_sec, m.duration_sec, m.is_favorite, m.last_played_at, m.folder_root, m.poster_path, m.backdrop_path, m.source_id, m.is_watched, m.is_extra, m.overview, m.rating, m.clearlogo_path, m.accent_color FROM media_items m",
        );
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
            // "Spider-Man" -> `"Spider"* AND "Man"*`, "WALL-E" -> `"WALL"* AND "E"*`
            let fts_tokens: Vec<String> = q
                .split(|c: char| !c.is_alphanumeric())
                .filter(|w| !w.is_empty())
                .map(|w| format!("\"{w}\"*"))
                .collect();

            if !force_like_fallback && !fts_tokens.is_empty() {
                let raw_tokens: Vec<&str> = q.split_whitespace().filter(|w| !w.is_empty()).collect();
                let use_trigram = !q.is_ascii()
                    && !raw_tokens.is_empty()
                    && raw_tokens.iter().all(|w| w.chars().count() >= 3);
                if use_trigram {
                    // CJK / multi-byte >=3-char substring query -> O(log N) trigram FTS5 index!
                    sql.push_str(" INNER JOIN media_fts_trigram ft ON ft.rowid = m.id");
                    where_clauses.push("media_fts_trigram MATCH ?".into());
                    let tri_expr: Vec<String> = raw_tokens
                        .iter()
                        .map(|w| format!("\"{}\"", w.replace('"', "")))
                        .collect();
                    bind_vals.push(tri_expr.join(" AND "));
                } else {
                    // Pure FTS5 INNER JOIN: guarantees SQLite uses the FTS5 inverted index (O(log N), zero full scan!)
                    sql.push_str(" INNER JOIN media_fts f ON f.rowid = m.id");
                    where_clauses.push("media_fts MATCH ?".into());
                    bind_vals.push(fts_tokens.join(" AND "));
                }
                used_fts = true;
            } else {
                // Multi-token AND LIKE fallback on title/file_name/badges/season_episode (NOT full parent path!)
                let like_tokens: Vec<&str> = q.split_whitespace().filter(|w| !w.is_empty()).collect();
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
            let prefix = format!("{}/%", escape_like(norm));
            where_clauses.push("(m.folder_root = ? OR m.path LIKE ? ESCAPE '\\')".into());
            bind_vals.push(norm.to_string());
            bind_vals.push(prefix);
        }

        match filter.unwrap_or("all") {
            // Indexed bitmask lookup (SPEC_4K | SPEC_HDR | SPEC_DV = 7) — zero JSON string full-table scan!
            "4k" => where_clauses.push("(m.spec_flags & 7) != 0".into()),
            "series" => where_clauses.push("(m.season_episode IS NOT NULL AND m.season_episode != '')".into()),
            "favorites" => where_clauses.push("m.is_favorite = 1".into()),
            "unwatched" => where_clauses.push("m.is_watched = 0".into()),
            "extras" => where_clauses.push("m.is_extra = 1".into()),
            _ => {}
        }

        if !where_clauses.is_empty() {
            sql.push_str(" WHERE ");
            sql.push_str(&where_clauses.join(" AND "));
        }
        sql.push_str(&format!(
            " ORDER BY m.is_extra ASC, m.updated_at DESC, m.size_bytes DESC LIMIT {} OFFSET {}",
            limit.min(2000),
            offset
        ));
        (sql, bind_vals, used_fts)
    }

    pub fn list_media(
        &self,
        query: Option<&str>,
        filter: Option<&str>,
        folder: Option<&str>,
        limit: usize,
        offset: usize,
    ) -> rusqlite::Result<Vec<MediaItem>> {
        let conn = self.lock_reader();
        let (sql, bind_vals, used_fts) = Self::build_media_query(query, filter, folder, limit, offset, false);
        let mut stmt = conn.prepare(&sql)?;
        let params_refs: Vec<&dyn rusqlite::ToSql> = bind_vals.iter().map(|s| s as &dyn rusqlite::ToSql).collect();
        let items: Vec<MediaItem> = stmt.query_map(params_refs.as_slice(), Self::map_media_row)?.flatten().collect();

        // Fall back to multi-token LIKE when a non-ASCII/CJK mid-word or punctuated query matched 0 FTS5 tokens
        if items.is_empty()
            && used_fts
            && query.is_some_and(|q| !q.is_ascii() || q.chars().any(|c| !c.is_alphanumeric() && !c.is_whitespace()))
        {
            let (fb_sql, fb_vals, _) = Self::build_media_query(query, filter, folder, limit, offset, true);
            let mut fb_stmt = conn.prepare(&fb_sql)?;
            let fb_refs: Vec<&dyn rusqlite::ToSql> = fb_vals.iter().map(|s| s as &dyn rusqlite::ToSql).collect();
            return Ok(fb_stmt.query_map(fb_refs.as_slice(), Self::map_media_row)?.flatten().collect());
        }
        Ok(items)
    }

    #[cfg(test)]
    pub fn explain_search_plan(&self, query: &str) -> rusqlite::Result<Vec<String>> {
        let conn = self.lock_reader();
        let (sql, bind_vals, _) = Self::build_media_query(Some(query), None, None, 50, 0, false);
        let explain = format!("EXPLAIN QUERY PLAN {sql}");
        let mut stmt = conn.prepare(&explain)?;
        let params_refs: Vec<&dyn rusqlite::ToSql> = bind_vals.iter().map(|s| s as &dyn rusqlite::ToSql).collect();
        let rows = stmt.query_map(params_refs.as_slice(), |r| r.get::<_, String>(3))?;
        Ok(rows.flatten().collect())
    }

    pub fn delete_media(&self, path: &str) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute("DELETE FROM media_items WHERE path = ?1", params![path])?;
        Ok(())
    }

    pub fn list_history(&self) -> rusqlite::Result<Vec<MediaItem>> {
        let conn = self.lock_reader();
        let mut stmt = conn.prepare(
            r#"
            SELECT id, path, title, year, season_episode, container, badges_json, size_bytes, resume_sec, duration_sec, is_favorite, last_played_at, folder_root, poster_path, backdrop_path, source_id, is_watched, is_extra, overview, rating, clearlogo_path, accent_color
            FROM media_items
            WHERE last_played_at IS NOT NULL
            ORDER BY last_played_at DESC LIMIT 200
            "#,
        )?;
        let rows = stmt.query_map([], Self::map_media_row)?;
        Ok(rows.flatten().collect())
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
        // Never pollute local movie library with live IPTV / HLS streams (even with ?token=... query params!)
        let clean_path = redact_url_credentials(path);
        if clean_path.is_empty() || duration <= 1.0 || is_live_stream_url(&clean_path) {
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
            params![&clean_path, stored_pos, duration, now, source_id, if finished { 1 } else { 0 }],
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
            let clean_title = if !ext.is_empty() && raw_title.to_ascii_lowercase().ends_with(&ext_suffix) && raw_title.len() > ext_suffix.len() {
                &raw_title[..raw_title.len() - ext_suffix.len()]
            } else {
                raw_title
            };
            let is_remote = source_id > 0
                || clean_path.starts_with("http://")
                || clean_path.starts_with("https://");
            let folder_root = if is_remote { "__remote__" } else { "" };
            let size_bytes = if !is_remote {
                std::fs::metadata(&clean_path).map(|m| m.len() as i64).unwrap_or(0)
            } else {
                0
            };
            let fname = Path::new(clean_path.split('?').next().unwrap_or(&clean_path))
                .file_name()
                .and_then(|s| s.to_str())
                .unwrap_or("")
                .to_string();
            let _ = conn.execute(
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
            );
        }
        Ok(())
    }

    pub fn toggle_watched(&self, path: &str) -> rusqlite::Result<bool> {
        let conn = self.lock_conn();
        let cur: i64 = conn
            .query_row(
                "SELECT is_watched FROM media_items WHERE path = ?1",
                params![path],
                |r| r.get(0),
            )
            .unwrap_or(0);
        let next = if cur == 0 { 1 } else { 0 };
        conn.execute(
            "UPDATE media_items SET is_watched = ?2 WHERE path = ?1",
            params![path, next],
        )?;
        Ok(next != 0)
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
            let mut stmt = tx.prepare_cached("UPDATE media_items SET is_watched = ?2 WHERE path = ?1")?;
            for path in paths {
                if !path.is_empty() {
                    updated += stmt.execute(params![path, val])?;
                }
            }
        }
        tx.commit()?;
        Ok(updated)
    }

    pub fn set_favorite_batch(&self, paths: &[String], favorite: bool, source_id: i64) -> rusqlite::Result<usize> {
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
        let conn = self.lock_conn();
        conn.execute(
            "UPDATE media_items SET last_played_at = NULL, resume_sec = 0.0 WHERE path = ?1",
            params![path],
        )?;
        Ok(())
    }

    pub fn clear_history(&self) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute("UPDATE media_items SET last_played_at = NULL, resume_sec = 0.0", [])?;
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
            Err(_) => {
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
        }
    }

    pub fn list_favorites(&self) -> rusqlite::Result<Vec<MediaItem>> {
        self.list_media(None, Some("favorites"), None, 500, 0)
    }

    pub fn item_count(&self) -> i64 {
        let conn = self.lock_reader();
        conn.query_row("SELECT COUNT(*) FROM media_items WHERE folder_root != '__remote__'", [], |r| r.get(0))
            .unwrap_or(0)
    }

    // Folder bookmarks
    pub fn add_folder_bookmark(&self, name: &str, path: &str) -> rusqlite::Result<()> {
        let norm = path.trim().trim_end_matches('/');
        if norm.is_empty() {
            return Ok(());
        }
        let conn = self.lock_conn();
        let display = if name.trim().is_empty() {
            Path::new(norm).file_name().and_then(|s| s.to_str()).unwrap_or(norm)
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
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        tx.execute("DELETE FROM folder_bookmarks WHERE path = ?1", params![norm])?;
        if delete_items {
            let prefix = format!("{}/%", escape_like(norm));
            tx.execute(
                "DELETE FROM media_items WHERE folder_root = ?1 OR path LIKE ?2 ESCAPE '\\'",
                params![norm, prefix],
            )?;
        }
        tx.commit()?;
        Ok(())
    }

    pub fn list_folder_bookmarks(&self) -> rusqlite::Result<Vec<FolderBookmark>> {
        let conn = self.lock_reader();
        let mut stmt = conn.prepare("SELECT id, name, path FROM folder_bookmarks ORDER BY id ASC")?;
        let raw_bookmarks: Vec<(i64, String, String)> = stmt
            .query_map([], |row| Ok((row.get(0)?, row.get(1)?, row.get(2)?)))?
            .flatten()
            .collect();

        let mut count_stmt = conn.prepare_cached(
            "SELECT COUNT(*) FROM media_items WHERE folder_root = ?1 OR path LIKE ?2 ESCAPE '\\'",
        )?;
        let mut out = Vec::with_capacity(raw_bookmarks.len());
        for (id, name, path) in raw_bookmarks {
            let norm = path.trim_end_matches('/');
            let escaped_prefix = format!("{}/%", escape_like(norm));
            let item_count: i64 = count_stmt
                .query_row(params![norm, escaped_prefix], |r| r.get(0))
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

    // Tickets (accepts real ffmpeg-extracted barcode palette if provided)
    pub fn create_ticket(&self, req: NewTicket<'_>) -> rusqlite::Result<TicketItem> {
        let conn = self.lock_conn();
        let watched_at = chrono::Local::now().format("%Y-%m-%d %H:%M").to_string();
        let final_barcode = if req.barcode.len() >= 6 {
            req.barcode
        } else {
            fallback_palette(req.title)
        };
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
        conn.execute(
            "INSERT INTO tickets (path, title, rating, note, watched_at, specs, barcode_json, source_id, still_path) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)",
            params![&clean_path, req.title, req.rating.clamp(1, 5), req.note, watched_at, specs_final, barcode_json, resolved_sid, &resolved_still],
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
        })
    }

    pub fn delete_ticket(&self, id: i64) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute("DELETE FROM tickets WHERE id = ?1", params![id])?;
        Ok(())
    }

    pub fn list_tickets(&self) -> rusqlite::Result<Vec<TicketItem>> {
        let conn = self.lock_reader();
        let mut stmt = conn.prepare(
            "SELECT t.id, t.path, t.title, t.rating, t.note, t.watched_at, t.specs, t.barcode_json, t.source_id, \
             CASE WHEN t.still_path != '' THEN t.still_path \
                  WHEN COALESCE(m.backdrop_path, '') != '' THEN m.backdrop_path \
                  ELSE COALESCE(m.poster_path, '') END \
             FROM tickets t \
             LEFT JOIN media_items m ON m.path = t.path \
             ORDER BY t.id DESC LIMIT 100",
        )?;
        let rows = stmt.query_map([], |row| {
            let bc_str: String = row.get(7)?;
            Ok(TicketItem {
                id: row.get(0)?,
                path: row.get(1)?,
                title: row.get(2)?,
                rating: row.get(3)?,
                note: row.get(4)?,
                watched_at: row.get(5)?,
                specs: row.get(6)?,
                barcode: serde_json::from_str(&bc_str).unwrap_or_default(),
                source_id: row.get(8)?,
                still_path: row.get::<_, String>(9).unwrap_or_default(),
            })
        })?;
        Ok(rows.flatten().collect())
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

    // Remote sources (real credentials + real online status)
    pub fn add_source(&self, name: &str, protocol: &str, url: &str, username: &str, secret: &str) -> rusqlite::Result<i64> {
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
            params![name, protocol, url, username, secret],
        )?;
        let id: i64 = conn.query_row("SELECT id FROM remote_sources WHERE url = ?1", params![url], |r| r.get(0))?;
        Ok(id)
    }

    pub fn set_source_status(&self, id: i64, online: bool, last_error: &str) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute(
            "UPDATE remote_sources SET online = ?2, last_error = ?3 WHERE id = ?1",
            params![id, if online { 1 } else { 0 }, last_error],
        )?;
        Ok(())
    }

    pub fn get_source(&self, id: i64) -> rusqlite::Result<RemoteSource> {
        let conn = self.lock_reader();
        conn.query_row(
            "SELECT id, name, protocol, url, username, secret, online, last_error FROM remote_sources WHERE id = ?1",
            params![id],
            |row| {
                let sec: String = row.get(5)?;
                Ok(RemoteSource {
                    id: row.get(0)?,
                    name: row.get(1)?,
                    protocol: row.get(2)?,
                    url: row.get(3)?,
                    username: row.get(4)?,
                    has_secret: !sec.is_empty(),
                    secret: sec,
                    online: row.get::<_, i64>(6)? != 0,
                    last_error: row.get(7)?,
                })
            },
        )
    }

    pub fn delete_source(&self, id: i64) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute("DELETE FROM remote_sources WHERE id = ?1", params![id])?;
        Ok(())
    }

    pub fn list_sources(&self) -> rusqlite::Result<Vec<RemoteSource>> {
        let conn = self.lock_reader();
        let mut stmt = conn.prepare("SELECT id, name, protocol, url, username, secret, online, last_error FROM remote_sources ORDER BY id DESC")?;
        let rows = stmt.query_map([], |row| {
            let sec: String = row.get(5)?;
            Ok(RemoteSource {
                id: row.get(0)?,
                name: row.get(1)?,
                protocol: row.get(2)?,
                url: row.get(3)?,
                username: row.get(4)?,
                has_secret: !sec.is_empty(),
                secret: sec,
                online: row.get::<_, i64>(6)? != 0,
                last_error: row.get(7)?,
            })
        })?;
        Ok(rows.flatten().collect())
    }

    // IPTV M3U channels (batched transaction, safe comma parsing, tvg-logo & #EXTVLCOPT UA/Referer support)
    pub fn import_m3u_content(&self, content: &str) -> rusqlite::Result<usize> {
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        let mut imported = 0usize;
        let mut pending_name = String::new();
        let mut pending_group = String::from("默认分组");
        let mut pending_logo = String::new();
        let mut pending_ua = String::new();
        let mut pending_ref = String::new();

        {
            let mut stmt = tx.prepare_cached(
                "INSERT INTO iptv_channels (name, group_name, url, logo_url, user_agent, referrer) \
                 VALUES (?1, ?2, ?3, ?4, ?5, ?6) \
                 ON CONFLICT(url) DO UPDATE SET \
                 name = excluded.name, group_name = excluded.group_name, \
                 logo_url = CASE WHEN excluded.logo_url != '' THEN excluded.logo_url ELSE iptv_channels.logo_url END, \
                 user_agent = excluded.user_agent, referrer = excluded.referrer"
            )?;

            for raw_line in content.lines() {
                let line = raw_line.trim();
                if line.is_empty() {
                    continue;
                }
                if line.starts_with("#EXTINF:") {
                    pending_group = extract_attr(line, "group-title").unwrap_or_else(|| "默认分组".into());
                    pending_logo = extract_attr(line, "tvg-logo").unwrap_or_default();
                    pending_ua.clear();
                    pending_ref.clear();
                    if let Some(ch) = extract_extinf_title(line) {
                        pending_name = ch;
                    } else {
                        pending_name = extract_attr(line, "tvg-name").unwrap_or_else(|| "未命名频道".into());
                    }
                } else if let Some(opt) = line.strip_prefix("#EXTVLCOPT:") {
                    let opt = opt.trim();
                    if let Some(ua) = opt.strip_prefix("http-user-agent=") {
                        pending_ua = ua.trim().to_string();
                    } else if let Some(rf) = opt.strip_prefix("http-referrer=") {
                        pending_ref = rf.trim().to_string();
                    }
                } else if !line.starts_with('#')
                    && (line.starts_with("http://")
                        || line.starts_with("https://")
                        || line.starts_with("rtmp://")
                        || line.starts_with("rtsp://")
                        || line.starts_with("rtp://")
                        || line.starts_with("udp://"))
                {
                    let ch_name = if pending_name.is_empty() {
                        format!("频道 {}", imported + 1)
                    } else {
                        pending_name.clone()
                    };
                    if stmt
                        .execute(params![ch_name, pending_group, line, pending_logo, pending_ua, pending_ref])
                        .is_ok()
                    {
                        imported += 1;
                    }
                    pending_name.clear();
                    pending_logo.clear();
                    pending_ua.clear();
                    pending_ref.clear();
                }
            }
        }

        tx.commit()?;
        Ok(imported)
    }

    pub fn list_iptv(&self, group: Option<&str>, query: Option<&str>, limit: usize, offset: usize) -> rusqlite::Result<(Vec<IptvChannel>, Vec<String>, i64)> {
        let conn = self.lock_reader();
        let mut groups = vec!["全部".to_string()];
        {
            let mut gstmt = conn.prepare("SELECT DISTINCT group_name FROM iptv_channels ORDER BY group_name ASC")?;
            let grows = gstmt.query_map([], |r| r.get::<_, String>(0))?;
            for g in grows.flatten() {
                if !g.is_empty() && g != "全部" {
                    groups.push(g);
                }
            }
        }

        let mut sql = String::from("SELECT id, name, group_name, url, is_favorite, logo_url, user_agent, referrer FROM iptv_channels WHERE 1=1");
        let mut binds: Vec<String> = Vec::new();
        if let Some(g) = group.map(str::trim).filter(|s| !s.is_empty() && *s != "全部") {
            sql.push_str(" AND group_name = ?");
            binds.push(g.to_string());
        }
        if let Some(q) = query.map(str::trim).filter(|s| !s.is_empty()) {
            sql.push_str(" AND (name LIKE ? ESCAPE '\\' OR group_name LIKE ? ESCAPE '\\')");
            let like = format!("%{}%", escape_like(q));
            binds.push(like.clone());
            binds.push(like);
        }

        let count_sql = sql.replacen(
            "SELECT id, name, group_name, url, is_favorite, logo_url, user_agent, referrer",
            "SELECT COUNT(*)",
            1,
        );
        let params_refs: Vec<&dyn rusqlite::ToSql> = binds.iter().map(|s| s as &dyn rusqlite::ToSql).collect();
        let total: i64 = conn.query_row(&count_sql, params_refs.as_slice(), |r| r.get(0)).unwrap_or(0);

        sql.push_str(&format!(" ORDER BY is_favorite DESC, id ASC LIMIT {} OFFSET {}", limit.min(1000), offset));
        let mut stmt = conn.prepare(&sql)?;
        let rows = stmt.query_map(params_refs.as_slice(), |row| {
            Ok(IptvChannel {
                id: row.get(0)?,
                name: row.get(1)?,
                group_name: row.get(2)?,
                url: row.get(3)?,
                is_favorite: row.get::<_, i64>(4)? != 0,
                logo_url: row.get::<_, String>(5).unwrap_or_default(),
                user_agent: row.get::<_, String>(6).unwrap_or_default(),
                referrer: row.get::<_, String>(7).unwrap_or_default(),
            })
        })?;
        Ok((rows.flatten().collect(), groups, total))
    }

    pub fn toggle_iptv_fav(&self, id: i64) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute("UPDATE iptv_channels SET is_favorite = 1 - is_favorite WHERE id = ?1", params![id])?;
        Ok(())
    }

    pub fn clear_iptv(&self) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute("DELETE FROM iptv_channels", [])?;
        Ok(())
    }

    // Settings
    pub fn get_all_settings(&self) -> HashMap<String, String> {
        let conn = self.lock_reader();
        let mut map = HashMap::new();
        if let Ok(mut stmt) = conn.prepare("SELECT key, value FROM app_settings")
            && let Ok(rows) = stmt.query_map([], |r| Ok((r.get::<_, String>(0)?, r.get::<_, String>(1)?)))
        {
            for (k, v) in rows.flatten() {
                map.insert(k, v);
            }
        }
        map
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
    s.replace('\\', "\\\\").replace('%', "\\%").replace('_', "\\_")
}

fn extract_attr(line: &str, attr: &str) -> Option<String> {
    let needle = format!("{}=\"", attr);
    let start = line.find(&needle)? + needle.len();
    let rest = &line[start..];
    let end = rest.find('"')?;
    Some(rest[..end].trim().to_string())
}

fn extract_extinf_title(line: &str) -> Option<String> {
    let mut in_quotes = false;
    for (idx, ch) in line.char_indices() {
        match ch {
            '"' => in_quotes = !in_quotes,
            ',' if !in_quotes => {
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

fn fallback_palette(seed: &str) -> Vec<String> {
    let palette = [
        "#0f172a", "#1e293b", "#1d4ed8", "#0ea5e9", "#10b981", "#f59e0b",
        "#ea580c", "#e11d48", "#7c3aed", "#4f46e5", "#334155", "#64748b",
    ];
    let mut hash: u64 = 14695981039346656037;
    for b in seed.as_bytes() {
        hash ^= *b as u64;
        hash = hash.wrapping_mul(1099511628211);
    }
    (0..12)
        .map(|i| palette[((hash.rotate_left((i * 5) as u32)) as usize) % palette.len()].to_string())
        .collect()
}

pub fn is_live_stream_url(raw: &str) -> bool {
    let lower = raw.trim().to_ascii_lowercase();
    if lower.starts_with("rtmp://")
        || lower.starts_with("rtmps://")
        || lower.starts_with("rtsp://")
        || lower.starts_with("rtp://")
        || lower.starts_with("udp://")
    {
        return true;
    }
    let without_frag = lower.split('#').next().unwrap_or(&lower);
    let path_only = without_frag.split('?').next().unwrap_or(without_frag);
    path_only.ends_with(".m3u8")
        || path_only.ends_with(".m3u")
        || path_only.ends_with(".mpd")
        || ((lower.starts_with("http://") || lower.starts_with("https://"))
            && (path_only.ends_with(".ts") || path_only.ends_with(".flv") || path_only.contains("/live/")))
}

pub fn redact_url_credentials(raw: &str) -> String {
    if !(raw.starts_with("http://") || raw.starts_with("https://")) {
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
            kl != "api_key" && kl != "token" && kl != "access_token" && kl != "password"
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
                season_episode: if i == 8888 { Some("S03E09".into()) } else { None },
                container: "mkv".into(),
                badges: if i == 7777 { vec!["4K".into(), "DV".into()] } else { vec!["1080P".into()] },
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
            joined.contains("VIRTUAL TABLE INDEX") && joined.contains("SEARCH m USING INTEGER PRIMARY KEY"),
            "Expected FTS5 virtual table index scan, got: {joined}"
        );
        assert!(
            !joined.contains("SCAN m"),
            "Unexpected full scan of media_items: {joined}"
        );

        let hits = db.list_media(Some("Interstellar"), None, None, 50, 0).unwrap();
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
        assert_eq!(db.item_count(), 0, "Live stream with ?token polluted media_items!");

        // Natural EOF passes position=0.0 with completed=true -> MUST mark is_watched=true and resume_sec=0.0!
        db.save_progress("/media/film.mkv", "Film", 0.0, 10.0, 0, true).unwrap();
        let hist = db.list_history().unwrap();
        assert_eq!(hist.len(), 1);
        assert_eq!(hist[0].resume_sec, 0.0, "EOF should reset resume_sec to 0.0");
        assert!(hist[0].is_watched, "Natural EOF with completed=true MUST mark watched!");

        // Remote NAS stream appears in history, but NEVER pollutes local library wall / Hero!
        db.save_progress("http://192.168.1.5:5244/dav/RemoteFilm.mkv", "Remote NAS 4K", 120.0, 3600.0, 2, false)
            .unwrap();
        let lib = db.list_media(None, None, None, 50, 0).unwrap();
        assert!(
            !lib.iter().any(|m| m.path.contains("RemoteFilm.mkv")),
            "Remote playback history MUST NOT pollute local library wall!"
        );
        let hist2 = db.list_history().unwrap();
        assert!(hist2.iter().any(|m| m.path.contains("RemoteFilm.mkv")));

        // Credential redaction strips user:pass@ and api_key=
        let cleaned = redact_url_credentials("https://admin:hunter2@nas.local:5244/dav/a.mkv?api_key=abc&static=true");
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
            make("/movies/Spider-Man.Across.the.Spider-Verse.2023.mkv", "Spider-Man Across the Spider-Verse", vec!["4K", "HDR"], false),
            make("/movies/WALL-E.2008.mkv", "WALL-E", vec!["1080P"], false),
            make("/movies/流浪地球2.2023.2160p.HDR.mkv", "流浪地球2", vec!["4K", "HDR"], false),
            make("/movies/[H-Enc] Chou Kaguya-hime! (BDRip 1080p HEVC FLAC)/Chou Kaguya-hime!.mkv", "Chou Kaguya-hime!", vec!["1080P", "HEVC", "FLAC"], false),
            make("/movies/[H-Enc] Chou Kaguya-hime! (BDRip 1080p HEVC FLAC)/Extra/Menu.mkv", "Menu", vec![], true),
        ];
        db.batch_sync_folder("/movies", &items).unwrap();

        assert_eq!(db.list_media(Some("Spider-Man"), None, None, 50, 0).unwrap().len(), 1);
        assert_eq!(db.list_media(Some("WALL-E"), None, None, 50, 0).unwrap().len(), 1);
        assert_eq!(db.list_media(Some("地球 4K"), None, None, 50, 0).unwrap().len(), 1);

        // Searching "FLAC" must hit ONLY the main film, NEVER Extra/Menu.mkv via parent dir name!
        let flac_hits = db.list_media(Some("FLAC"), None, None, 50, 0).unwrap();
        assert_eq!(flac_hits.len(), 1, "Parent directory name leaked into Extra/Menu.mkv search: {flac_hits:?}");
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
        db.batch_sync_folder("/media/100%_movies", &[mk("/media/100%_movies/a.mkv", "/media/100%_movies")]).unwrap();
        db.batch_sync_folder("/media/100_other_movies", &[mk("/media/100_other_movies/b.mkv", "/media/100_other_movies")]).unwrap();
        let bms = db.list_folder_bookmarks().unwrap();
        let pct_bm = bms.iter().find(|b| b.path == "/media/100%_movies").unwrap();
        assert_eq!(pct_bm.item_count, 1, "Unescaped LIKE wildcard matched 100_other_movies!");

        // 2. Nested subdir ghost pruning: scan parent -> scan subdir (overwriting folder_root) -> delete file -> rescan parent
        let root_str = root.to_string_lossy().to_string();
        let sub_str = sub.to_string_lossy().to_string();
        let sf_str = sub_file.to_string_lossy().to_string();
        db.batch_sync_folder(&root_str, &[mk(&sf_str, &root_str)]).unwrap();
        db.batch_sync_folder(&sub_str, &[mk(&sf_str, &sub_str)]).unwrap();
        std::fs::remove_file(&sub_file).unwrap();
        let (_, pruned) = db.batch_sync_folder(&root_str, &[]).unwrap();
        assert_eq!(pruned, 1, "Rescanning parent folder MUST prune deleted file from previously scanned subdir!");

        // 3. Authenticated source_id replay header resolution
        let sid = db.add_source("MyDAV", "webdav", "http://127.0.0.1:5244/dav", "alice", "pw").unwrap();
        db.save_progress("http://127.0.0.1:5244/dav/Film.mkv", "Film", 120.0, 3600.0, sid, false).unwrap();
        let (resolved_sid, hdrs) = db.resolve_headers_for_url("http://127.0.0.1:5244/dav/Film.mkv", 0);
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

        db.update_probed_metadata(p1, None, Some(8575.7), &["10-bit".into()], Some("#2d5a7b")).unwrap();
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
        let hits = db.list_media(Some("10-bit"), Some("all"), None, 20, 0).unwrap();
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
        let path = std::env::temp_dir().join(format!("luma-wal-read-pool-{}.db", std::process::id()));
        cleanup_db(&path);
        let db = LibraryDb::open(&path).unwrap();
        assert_eq!(db.read_pool_len(), READ_POOL_SIZE);

        db.set_setting("themePreference", "dark").unwrap();
        // Hold the writer mutex exclusively; reads via the WAL read pool MUST still succeed immediately!
        let _writer_guard = db.lock_conn();
        let settings = db.get_all_settings();
        assert_eq!(settings.get("themePreference").map(String::as_str), Some("dark"));
        assert_eq!(db.item_count(), 0);
        drop(_writer_guard);

        drop(db);
        cleanup_db(&path);
    }
}
