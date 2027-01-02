use super::*;

impl LibraryDb {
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

        // Versioned schema creation & migrations: skip all table/index/FTS5 trigger DDL once up to date!
        let cur_ver: i64 = conn
            .pragma_query_value(None, "user_version", |r| r.get(0))
            .unwrap_or(0);
        if cur_ver < SCHEMA_VERSION {
            let tx = conn.transaction()?;
            tx.execute_batch(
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
                CREATE INDEX IF NOT EXISTS idx_iptv_epg_source_url
                    ON iptv_epg_programs(source_url);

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
                CREATE INDEX IF NOT EXISTS idx_sub_cues_path_start
                    ON subtitle_cues(media_path, start_sec ASC);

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
                CREATE INDEX IF NOT EXISTS idx_scrapbook_path_ts
                    ON scrapbook_frames(media_path, timestamp_sec ASC, id DESC);
                "#,
            )?;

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

            if cur_ver < 13 {
                tx.execute_batch(
                    r#"
                    DROP INDEX IF EXISTS idx_media_uhd_hdr;
                    DROP INDEX IF EXISTS idx_media_favorite;
                    DROP INDEX IF EXISTS idx_sub_cues_path;
                    DROP INDEX IF EXISTS idx_scrapbook_path;
                    "#,
                )?;
            }

            if cur_ver < 14 {
                let mut dirty_iptv: Vec<(i64, String, String)> = Vec::new();
                if let Ok(mut stmt) = tx.prepare(
                    "SELECT id, user_agent, referrer FROM iptv_channels WHERE user_agent != '' OR referrer != ''",
                ) && let Ok(rows) = stmt.query_map([], |r| {
                    Ok((
                        r.get::<_, i64>(0)?,
                        r.get::<_, String>(1)?,
                        r.get::<_, String>(2)?,
                    ))
                }) {
                    for (id, ua, rf) in rows.flatten() {
                        let clean_ua = iptv::sanitize_iptv_header_value(&ua);
                        let clean_rf = iptv::sanitize_iptv_header_value(&rf);
                        if clean_ua != ua || clean_rf != rf {
                            dirty_iptv.push((id, clean_ua, clean_rf));
                        }
                    }
                }
                if !dirty_iptv.is_empty() {
                    let mut upd = tx.prepare(
                        "UPDATE iptv_channels SET user_agent = ?2, referrer = ?3 WHERE id = ?1",
                    )?;
                    for (id, clean_ua, clean_rf) in dirty_iptv {
                        upd.execute(params![id, clean_ua, clean_rf])?;
                    }
                }
            }

            // Create all media_items indexes AFTER versioned ALTER TABLE migrations so legacy v0.1..v0.4 DBs upgrade cleanly!
            tx.execute_batch(
                r#"
                CREATE INDEX IF NOT EXISTS idx_media_folder_root ON media_items(folder_root);
                CREATE INDEX IF NOT EXISTS idx_media_last_played ON media_items(last_played_at DESC, id DESC);
                CREATE INDEX IF NOT EXISTS idx_media_fav_list ON media_items(is_favorite, is_extra ASC, updated_at DESC, size_bytes DESC, id ASC);
                CREATE INDEX IF NOT EXISTS idx_media_updated ON media_items(updated_at DESC);
                CREATE INDEX IF NOT EXISTS idx_media_spec_flags ON media_items(spec_flags);
                CREATE INDEX IF NOT EXISTS idx_media_uhd_list ON media_items(is_uhd_hdr, is_extra ASC, updated_at DESC, size_bytes DESC, id ASC);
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
                CREATE INDEX IF NOT EXISTS idx_media_poster_path
                    ON media_items(poster_path)
                    WHERE poster_path != '';
                CREATE INDEX IF NOT EXISTS idx_media_backdrop_path
                    ON media_items(backdrop_path)
                    WHERE backdrop_path != '';
                CREATE INDEX IF NOT EXISTS idx_media_backing_path
                    ON media_items(backing_path)
                    WHERE backing_path != '';
                CREATE INDEX IF NOT EXISTS idx_tickets_still_path
                    ON tickets(still_path)
                    WHERE still_path != '';
                "#,
            )?;

            // Standardize FTS5 table using (title, file_name, badges_json, season_episode) so parent directory
            // folder names never cause Extra/Menu.mkv to falsely match searches for FLAC/HEVC or main film title!
            // Only trigger FTS updates when searchable metadata columns actually change (NOT on 5s resume_sec updates!)
            let fts_ok = tx
                .prepare(
                    "SELECT title, file_name, badges_json, season_episode FROM media_fts LIMIT 0",
                )
                .is_ok();
            if !fts_ok {
                tx.execute_batch(
                    r#"
                    DROP TRIGGER IF EXISTS media_ai;
                    DROP TRIGGER IF EXISTS media_au;
                    DROP TRIGGER IF EXISTS media_ad;
                    DROP TABLE IF EXISTS media_fts;
                    "#,
                )?;
            }

            tx.execute_batch(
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
                let _ = tx.execute("INSERT INTO media_fts(media_fts) VALUES('rebuild')", []);
            }

            // Secondary trigram FTS5 index for O(log N) CJK & ASCII substring search (e.g. "超时空", "nter", "S03E09")
            let tri_ok = tx
                .prepare("SELECT season_episode FROM media_fts_trigram LIMIT 0")
                .is_ok();
            if !tri_ok {
                let _ = tx.execute_batch(
                    r#"
                    DROP TRIGGER IF EXISTS media_tri_ai;
                    DROP TRIGGER IF EXISTS media_tri_au;
                    DROP TRIGGER IF EXISTS media_tri_ad;
                    DROP TABLE IF EXISTS media_fts_trigram;
                    "#,
                );
            }
            let tri_setup_ok = tx
                .execute_batch(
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
                )
                .is_ok();
            let tx_has_trigram_fts = tri_setup_ok
                && tx
                    .prepare("SELECT season_episode FROM media_fts_trigram LIMIT 0")
                    .is_ok();
            if tx_has_trigram_fts && !tri_ok {
                let _ = tx.execute(
                    "INSERT INTO media_fts_trigram(media_fts_trigram) VALUES('rebuild')",
                    [],
                );
            }

            // Subtitle Dialogue Jump FTS5 index (trigram when available, unicode61 fallback; includes UPDATE trigger!)
            let sub_fts_sql = if tx_has_trigram_fts {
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
            let _ = tx.execute_batch(sub_fts_sql);

            // IPTV Channels FTS5 index (eliminates full-table LIKE scans across 5,000+ channels!)
            let iptv_fts_existed = tx
                .prepare("SELECT name, group_name, tvg_id FROM iptv_channels_fts LIMIT 0")
                .is_ok();
            if !iptv_fts_existed {
                let _ = tx.execute_batch(
                    "DROP TRIGGER IF EXISTS iptv_fts_ai; DROP TRIGGER IF EXISTS iptv_fts_au; DROP TRIGGER IF EXISTS iptv_fts_ad; DROP TABLE IF EXISTS iptv_channels_fts;",
                );
            }
            let iptv_fts_tok = if tx_has_trigram_fts {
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
            let _ = tx.execute_batch(&iptv_fts_sql);
            if !iptv_fts_existed {
                let _ = tx.execute(
                    "INSERT INTO iptv_channels_fts(iptv_channels_fts) VALUES('rebuild')",
                    [],
                );
            }
            tx.pragma_update(None, "user_version", SCHEMA_VERSION)?;
            tx.commit()?;
        }

        migrate_config_schema_on_conn(&mut conn)?;

        // Fast read-only probe for trigram FTS5 availability on steady-state startup (zero WAL writes).
        let has_trigram_fts = conn
            .prepare("SELECT season_episode FROM media_fts_trigram LIMIT 0")
            .is_ok();

        Ok(Self {
            db_path: Arc::new(db_path.to_path_buf()),
            conn: Arc::new(Mutex::new(conn)),
            read_pool: Arc::new(OnceLock::new()),
            slow_reader: Arc::new(OnceLock::new()),
            read_rr: Arc::new(AtomicUsize::new(0)),
            cached_item_count: Arc::new(AtomicI64::new(UNINITIALIZED_ITEM_COUNT)),
            has_trigram_fts,
            secret_store: default_store(),
            memory_secrets: Arc::new(Mutex::new(HashMap::new())),
            #[cfg(test)]
            subtitle_write_tx_count: Arc::new(AtomicUsize::new(0)),
            #[cfg(test)]
            iptv_channel_write_tx_count: Arc::new(AtomicUsize::new(0)),
            #[cfg(test)]
            iptv_epg_write_tx_count: Arc::new(AtomicUsize::new(0)),
        })
    }
}

pub(super) fn sqlite_table_exists(conn: &Connection, table: &str) -> bool {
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

pub(super) fn check_future_config_schema_version(conn: &Connection) -> rusqlite::Result<()> {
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

pub(super) fn migrate_config_schema_on_conn(conn: &mut Connection) -> rusqlite::Result<()> {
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
