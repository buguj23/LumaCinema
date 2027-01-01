use super::*;

impl LibraryDb {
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
}
