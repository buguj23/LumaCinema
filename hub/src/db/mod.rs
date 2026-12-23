use rusqlite::{Connection, params};
use serde::{Deserialize, Serialize};
use std::collections::{HashMap, HashSet};
use std::path::Path;
use std::sync::{Arc, Mutex, MutexGuard};

#[derive(Debug, Clone, Serialize, Deserialize)]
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
    pub last_played_at: Option<String>,
    pub folder_root: String,
    pub poster_path: String,
    pub backdrop_path: String,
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
}

#[derive(Clone)]
pub struct LibraryDb {
    conn: Arc<Mutex<Connection>>,
}

impl LibraryDb {
    fn lock_conn(&self) -> MutexGuard<'_, Connection> {
        self.conn.lock().unwrap_or_else(|e| e.into_inner())
    }

    pub fn open(db_path: &Path) -> rusqlite::Result<Self> {
        if let Some(parent) = db_path.parent() {
            let _ = std::fs::create_dir_all(parent);
        }
        let conn = Connection::open(db_path)?;
        conn.pragma_update(None, "journal_mode", "WAL")?;
        conn.pragma_update(None, "synchronous", "NORMAL")?;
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
                last_played_at TEXT,
                folder_root TEXT NOT NULL DEFAULT '',
                poster_path TEXT NOT NULL DEFAULT '',
                backdrop_path TEXT NOT NULL DEFAULT '',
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
                barcode_json TEXT NOT NULL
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

        // Safe migrations for existing v0.1 databases
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN is_favorite INTEGER NOT NULL DEFAULT 0", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN last_played_at TEXT", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN folder_root TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN poster_path TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE media_items ADD COLUMN backdrop_path TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE remote_sources ADD COLUMN username TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE remote_sources ADD COLUMN secret TEXT NOT NULL DEFAULT ''", []);
        let _ = conn.execute("ALTER TABLE remote_sources ADD COLUMN online INTEGER NOT NULL DEFAULT 0", []);
        let _ = conn.execute("ALTER TABLE remote_sources ADD COLUMN last_error TEXT NOT NULL DEFAULT ''", []);

        // Repair & standardize FTS5 table using exact column name badges_json
        // Only trigger FTS updates when searchable metadata columns actually change (NOT on 5s resume_sec updates!)
        let fts_ok = conn.query_row("SELECT badges_json FROM media_fts LIMIT 1", [], |_| Ok(())).is_ok()
            || conn.prepare("SELECT badges_json FROM media_fts LIMIT 0").is_ok();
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
                title, path, badges_json, content='media_items', content_rowid='id', tokenize='unicode61'
            );

            DROP TRIGGER IF EXISTS media_ai;
            DROP TRIGGER IF EXISTS media_au;
            DROP TRIGGER IF EXISTS media_ad;

            CREATE TRIGGER media_ai AFTER INSERT ON media_items BEGIN
                INSERT INTO media_fts(rowid, title, path, badges_json)
                VALUES (new.id, new.title, new.path, new.badges_json);
            END;

            CREATE TRIGGER media_au AFTER UPDATE OF title, path, badges_json ON media_items BEGIN
                INSERT INTO media_fts(media_fts, rowid, title, path, badges_json)
                VALUES('delete', old.id, old.title, old.path, old.badges_json);
                INSERT INTO media_fts(rowid, title, path, badges_json)
                VALUES (new.id, new.title, new.path, new.badges_json);
            END;

            CREATE TRIGGER media_ad AFTER DELETE ON media_items BEGIN
                INSERT INTO media_fts(media_fts, rowid, title, path, badges_json)
                VALUES('delete', old.id, old.title, old.path, old.badges_json);
            END;
            "#,
        )?;

        if !fts_ok {
            let _ = conn.execute("INSERT INTO media_fts(media_fts) VALUES('rebuild')", []);
        }

        Ok(Self {
            conn: Arc::new(Mutex::new(conn)),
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
        })
    }

    /// 100x faster batched scan commit + ghost file pruning in a single SQLite transaction
    pub fn batch_sync_folder(&self, folder_root: &str, items: &[MediaItem]) -> rusqlite::Result<(usize, usize)> {
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();

        let mut seen = HashSet::with_capacity(items.len());
        {
            let mut stmt = tx.prepare_cached(
                r#"
                INSERT INTO media_items (path, title, year, season_episode, container, badges_json, size_bytes, folder_root, poster_path, backdrop_path, updated_at)
                VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)
                ON CONFLICT(path) DO UPDATE SET
                    title = excluded.title,
                    year = excluded.year,
                    season_episode = excluded.season_episode,
                    container = excluded.container,
                    badges_json = excluded.badges_json,
                    size_bytes = excluded.size_bytes,
                    folder_root = CASE WHEN excluded.folder_root != '' THEN excluded.folder_root ELSE media_items.folder_root END,
                    poster_path = CASE WHEN excluded.poster_path != '' THEN excluded.poster_path ELSE media_items.poster_path END,
                    backdrop_path = CASE WHEN excluded.backdrop_path != '' THEN excluded.backdrop_path ELSE media_items.backdrop_path END,
                    updated_at = excluded.updated_at
                "#,
            )?;

            for item in items {
                let badges_json = serde_json::to_string(&item.badges).unwrap_or_else(|_| "[]".into());
                stmt.execute(params![
                    item.path,
                    item.title,
                    item.year,
                    item.season_episode,
                    item.container,
                    badges_json,
                    item.size_bytes,
                    item.folder_root,
                    item.poster_path,
                    item.backdrop_path,
                    now
                ])?;
                seen.insert(item.path.clone());
            }
        }

        // Prune deleted / moved ghost files under this folder_root
        let mut stale_ids: Vec<i64> = Vec::new();
        {
            let mut q = tx.prepare("SELECT id, path FROM media_items WHERE folder_root = ?1")?;
            let rows = q.query_map(params![folder_root], |r| Ok((r.get::<_, i64>(0)?, r.get::<_, String>(1)?)))?;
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

    pub fn list_media(
        &self,
        query: Option<&str>,
        filter: Option<&str>,
        folder: Option<&str>,
        limit: usize,
        offset: usize,
    ) -> rusqlite::Result<Vec<MediaItem>> {
        let conn = self.lock_conn();
        let mut sql = String::from(
            "SELECT m.id, m.path, m.title, m.year, m.season_episode, m.container, m.badges_json, m.size_bytes, m.resume_sec, m.duration_sec, m.is_favorite, m.last_played_at, m.folder_root, m.poster_path, m.backdrop_path FROM media_items m"
        );
        let mut where_clauses: Vec<String> = Vec::new();
        let mut bind_vals: Vec<String> = Vec::new();

        // Use real FTS5 MATCH for ASCII/word queries + escaped LIKE fallback for CJK partial substrings
        if let Some(q) = query.map(str::trim).filter(|s| !s.is_empty()) {
            let fts_tokens: Vec<String> = q
                .split_whitespace()
                .map(|w| w.chars().filter(|c| c.is_alphanumeric()).collect::<String>())
                .filter(|w| !w.is_empty())
                .map(|w| format!("\"{}\"*", w))
                .collect();
            let esc = escape_like(q);
            let like = format!("%{}%", esc);

            if !fts_tokens.is_empty() && q.is_ascii() {
                sql.push_str(" LEFT JOIN media_fts f ON f.rowid = m.id");
                where_clauses.push("(m.id IN (SELECT rowid FROM media_fts WHERE media_fts MATCH ?) OR m.title LIKE ? ESCAPE '\\' OR m.season_episode LIKE ? ESCAPE '\\')".into());
                bind_vals.push(fts_tokens.join(" AND "));
                bind_vals.push(like.clone());
                bind_vals.push(like);
            } else {
                where_clauses.push("(m.title LIKE ? ESCAPE '\\' OR m.path LIKE ? ESCAPE '\\' OR m.badges_json LIKE ? ESCAPE '\\' OR m.season_episode LIKE ? ESCAPE '\\')".into());
                bind_vals.push(like.clone());
                bind_vals.push(like.clone());
                bind_vals.push(like.clone());
                bind_vals.push(like);
            }
        }

        // Safe folder prefix match enforcing trailing '/' boundary (never matches /movies2 for /movies)
        if let Some(f) = folder.map(str::trim).filter(|s| !s.is_empty()) {
            let norm = f.trim_end_matches('/');
            let prefix = format!("{}/%", escape_like(norm));
            where_clauses.push("(m.folder_root = ? OR m.path LIKE ? ESCAPE '\\')".into());
            bind_vals.push(norm.to_string());
            bind_vals.push(prefix);
        }

        match filter.unwrap_or("all") {
            "4k" => where_clauses.push("(m.badges_json LIKE '%\"4K\"%' OR m.badges_json LIKE '%\"HDR\"%' OR m.badges_json LIKE '%\"HDR10+\"%' OR m.badges_json LIKE '%\"DV\"%')".into()),
            "series" => where_clauses.push("(m.season_episode IS NOT NULL AND m.season_episode != '')".into()),
            "favorites" => where_clauses.push("m.is_favorite = 1".into()),
            _ => {}
        }

        if !where_clauses.is_empty() {
            sql.push_str(" WHERE ");
            sql.push_str(&where_clauses.join(" AND "));
        }
        sql.push_str(&format!(" ORDER BY m.updated_at DESC LIMIT {} OFFSET {}", limit.min(2000), offset));

        let mut stmt = conn.prepare(&sql)?;
        let params_refs: Vec<&dyn rusqlite::ToSql> = bind_vals.iter().map(|s| s as &dyn rusqlite::ToSql).collect();
        let rows = stmt.query_map(params_refs.as_slice(), Self::map_media_row)?;
        Ok(rows.flatten().collect())
    }

    pub fn delete_media(&self, path: &str) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute("DELETE FROM media_items WHERE path = ?1", params![path])?;
        Ok(())
    }

    pub fn list_history(&self) -> rusqlite::Result<Vec<MediaItem>> {
        let conn = self.lock_conn();
        let mut stmt = conn.prepare(
            r#"
            SELECT id, path, title, year, season_episode, container, badges_json, size_bytes, resume_sec, duration_sec, is_favorite, last_played_at, folder_root, poster_path, backdrop_path
            FROM media_items
            WHERE last_played_at IS NOT NULL
            ORDER BY last_played_at DESC LIMIT 200
            "#,
        )?;
        let rows = stmt.query_map([], Self::map_media_row)?;
        Ok(rows.flatten().collect())
    }

    pub fn save_progress(&self, path: &str, title: &str, position: f64, duration: f64) -> rusqlite::Result<()> {
        // Never pollute local movie library with live IPTV / infinite streams
        if path.is_empty() || duration <= 1.0 {
            return Ok(());
        }
        let lower = path.to_ascii_lowercase();
        if lower.ends_with(".m3u8") || lower.starts_with("rtmp://") || lower.starts_with("rtsp://") || lower.starts_with("rtp://") || lower.starts_with("udp://") {
            return Ok(());
        }

        let conn = self.lock_conn();
        // Also ignore URLs present in iptv_channels
        let is_iptv: i64 = conn
            .query_row("SELECT COUNT(*) FROM iptv_channels WHERE url = ?1", params![path], |r| r.get(0))
            .unwrap_or(0);
        if is_iptv > 0 {
            return Ok(());
        }

        let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();
        let affected = conn.execute(
            "UPDATE media_items SET resume_sec = ?2, duration_sec = ?3, last_played_at = ?4 WHERE path = ?1",
            params![path, position, duration, now],
        )?;
        if affected == 0 {
            let clean_title = if title.is_empty() {
                Path::new(path).file_stem().and_then(|s| s.to_str()).unwrap_or(path)
            } else {
                title
            };
            let ext = Path::new(path)
                .extension()
                .and_then(|s| s.to_str())
                .unwrap_or("mkv")
                .to_ascii_lowercase();
            let _ = conn.execute(
                r#"
                INSERT INTO media_items (path, title, container, badges_json, size_bytes, resume_sec, duration_sec, last_played_at, folder_root, poster_path, backdrop_path, updated_at)
                VALUES (?1, ?2, ?3, '[]', 0, ?4, ?5, ?6, '', '', '', ?6)
                "#,
                params![path, clean_title, ext, position, duration, now],
            );
        }
        Ok(())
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

    pub fn toggle_favorite(&self, path: &str) -> rusqlite::Result<bool> {
        if path.is_empty() {
            return Ok(false);
        }
        let conn = self.lock_conn();
        let existing: rusqlite::Result<i64> = conn.query_row(
            "SELECT is_favorite FROM media_items WHERE path = ?1",
            params![path],
            |r| r.get(0),
        );
        match existing {
            Ok(cur) => {
                let next = if cur == 0 { 1 } else { 0 };
                conn.execute("UPDATE media_items SET is_favorite = ?2 WHERE path = ?1", params![path, next])?;
                Ok(next != 0)
            }
            Err(_) => {
                // Upsert unscanned local file so favorite never silently fails
                let title = Path::new(path).file_stem().and_then(|s| s.to_str()).unwrap_or(path);
                let ext = Path::new(path).extension().and_then(|s| s.to_str()).unwrap_or("mkv").to_ascii_lowercase();
                let now = chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string();
                conn.execute(
                    r#"
                    INSERT INTO media_items (path, title, container, badges_json, size_bytes, is_favorite, folder_root, poster_path, backdrop_path, updated_at)
                    VALUES (?1, ?2, ?3, '[]', 0, 1, '', '', '', ?4)
                    "#,
                    params![path, title, ext, now],
                )?;
                Ok(true)
            }
        }
    }

    pub fn list_favorites(&self) -> rusqlite::Result<Vec<MediaItem>> {
        self.list_media(None, Some("favorites"), None, 500, 0)
    }

    pub fn item_count(&self) -> i64 {
        let conn = self.lock_conn();
        conn.query_row("SELECT COUNT(*) FROM media_items", [], |r| r.get(0))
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
        let conn = self.lock_conn();
        let mut stmt = conn.prepare(
            r#"
            SELECT fb.id, fb.name, fb.path,
                   (SELECT COUNT(*) FROM media_items m
                    WHERE m.folder_root = fb.path
                       OR m.path LIKE fb.path || '/%')
            FROM folder_bookmarks fb
            ORDER BY fb.id ASC
            "#,
        )?;
        let rows = stmt.query_map([], |row| {
            Ok(FolderBookmark {
                id: row.get(0)?,
                name: row.get(1)?,
                path: row.get(2)?,
                item_count: row.get(3)?,
            })
        })?;
        Ok(rows.flatten().collect())
    }

    // Tickets (accepts real ffmpeg-extracted barcode palette if provided)
    pub fn create_ticket(
        &self,
        path: &str,
        title: &str,
        rating: i32,
        note: &str,
        specs: &str,
        barcode: Vec<String>,
    ) -> rusqlite::Result<TicketItem> {
        let conn = self.lock_conn();
        let watched_at = chrono::Local::now().format("%Y-%m-%d %H:%M").to_string();
        let final_barcode = if barcode.len() >= 6 { barcode } else { fallback_palette(title) };
        let barcode_json = serde_json::to_string(&final_barcode).unwrap_or_else(|_| "[]".into());
        let specs_final = if specs.trim().is_empty() {
            "Linux Wayland HDR · PipeWire · mpv 0.42".to_string()
        } else {
            specs.trim().to_string()
        };

        conn.execute(
            "INSERT INTO tickets (path, title, rating, note, watched_at, specs, barcode_json) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
            params![path, title, rating.clamp(1, 5), note, watched_at, specs_final, barcode_json],
        )?;
        let id = conn.last_insert_rowid();
        Ok(TicketItem {
            id,
            path: path.to_string(),
            title: title.to_string(),
            rating: rating.clamp(1, 5),
            note: note.to_string(),
            watched_at,
            specs: specs_final,
            barcode: final_barcode,
        })
    }

    pub fn delete_ticket(&self, id: i64) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute("DELETE FROM tickets WHERE id = ?1", params![id])?;
        Ok(())
    }

    pub fn list_tickets(&self) -> rusqlite::Result<Vec<TicketItem>> {
        let conn = self.lock_conn();
        let mut stmt = conn.prepare(
            "SELECT id, path, title, rating, note, watched_at, specs, barcode_json FROM tickets ORDER BY id DESC LIMIT 100",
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
            })
        })?;
        Ok(rows.flatten().collect())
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
        let conn = self.lock_conn();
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
        let conn = self.lock_conn();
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

    // IPTV M3U channels (batched transaction, safe comma parsing, real group list & search)
    pub fn import_m3u_content(&self, content: &str) -> rusqlite::Result<usize> {
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        let mut imported = 0usize;
        let mut pending_name = String::new();
        let mut pending_group = String::from("默认分组");

        {
            let mut stmt = tx.prepare_cached(
                "INSERT INTO iptv_channels (name, group_name, url) VALUES (?1, ?2, ?3) ON CONFLICT(url) DO UPDATE SET name = excluded.name, group_name = excluded.group_name"
            )?;

            for raw_line in content.lines() {
                let line = raw_line.trim();
                if line.is_empty() {
                    continue;
                }
                if line.starts_with("#EXTINF:") {
                    pending_group = extract_attr(line, "group-title").unwrap_or_else(|| "默认分组".into());
                    // Safe comma split: find first comma OUTSIDE double quotes so channel names with commas stay intact!
                    if let Some(ch) = extract_extinf_title(line) {
                        pending_name = ch;
                    } else {
                        pending_name = extract_attr(line, "tvg-name").unwrap_or_else(|| "未命名频道".into());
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
                    if stmt.execute(params![ch_name, pending_group, line]).is_ok() {
                        imported += 1;
                    }
                    pending_name.clear();
                }
            }
        }

        tx.commit()?;
        Ok(imported)
    }

    pub fn list_iptv(&self, group: Option<&str>, query: Option<&str>, limit: usize, offset: usize) -> rusqlite::Result<(Vec<IptvChannel>, Vec<String>, i64)> {
        let conn = self.lock_conn();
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

        let mut sql = String::from("SELECT id, name, group_name, url, is_favorite FROM iptv_channels WHERE 1=1");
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

        let count_sql = sql.replacen("SELECT id, name, group_name, url, is_favorite", "SELECT COUNT(*)", 1);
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
        let conn = self.lock_conn();
        let mut map = HashMap::new();
        if let Ok(mut stmt) = conn.prepare("SELECT key, value FROM app_settings") {
            if let Ok(rows) = stmt.query_map([], |r| Ok((r.get::<_, String>(0)?, r.get::<_, String>(1)?))) {
                for (k, v) in rows.flatten() {
                    map.insert(k, v);
                }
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
