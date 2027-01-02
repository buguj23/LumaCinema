use super::*;

impl LibraryDb {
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
            let mut cur = self.cached_item_count.load(Ordering::Relaxed);
            while cur >= 0 {
                match self.cached_item_count.compare_exchange_weak(
                    cur,
                    cur + 1,
                    Ordering::Relaxed,
                    Ordering::Relaxed,
                ) {
                    Ok(_) => break,
                    Err(next) => cur = next,
                }
            }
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
        let pool = self.ensure_read_pool();
        if !pool.is_empty() {
            let n = pool.len();
            let start = self.read_rr.fetch_add(1, Ordering::Relaxed) % n;
            for step in 0..n {
                if let Ok(guard) = pool[(start + step) % n].try_lock() {
                    return self.refresh_cached_item_count_with(&guard);
                }
            }
            return self.cached_item_count.load(Ordering::Relaxed).max(0);
        }
        if let Ok(guard) = self.conn.try_lock() {
            return self.refresh_cached_item_count_with(&guard);
        }
        self.cached_item_count.load(Ordering::Relaxed).max(0)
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
            let has_ticket_ref = tx.query_row(
                "SELECT EXISTS(SELECT 1 FROM tickets WHERE still_path = ?1 AND still_path != '')",
                params![&sp],
                |r| r.get::<_, i64>(0),
            )? != 0;
            let has_poster_ref = !has_ticket_ref
                && tx.query_row(
                    "SELECT EXISTS(SELECT 1 FROM media_items WHERE poster_path = ?1 AND poster_path != '')",
                    params![&sp],
                    |r| r.get::<_, i64>(0),
                )? != 0;
            let has_backdrop_ref = !has_ticket_ref
                && !has_poster_ref
                && tx.query_row(
                    "SELECT EXISTS(SELECT 1 FROM media_items WHERE backdrop_path = ?1 AND backdrop_path != '')",
                    params![&sp],
                    |r| r.get::<_, i64>(0),
                )? != 0;
            if !has_ticket_ref && !has_poster_ref && !has_backdrop_ref {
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
}
