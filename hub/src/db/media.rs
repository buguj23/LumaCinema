use super::*;

impl LibraryDb {
    pub(super) fn map_media_row(row: &rusqlite::Row<'_>) -> rusqlite::Result<MediaItem> {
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

    pub(super) fn map_media_summary_row(row: &rusqlite::Row<'_>) -> rusqlite::Result<MediaSummary> {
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

    pub(super) fn prune_ghost_media_under_folder_with_exists<F>(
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
    pub(super) fn batch_sync_folder_with_prune_with_exists<F>(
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

    pub(super) fn build_media_query_parts(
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
            // Indexed boolean column lookup (idx_media_uhd_list) — zero bitmask full-table scan!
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

    pub(super) fn build_media_query(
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
        let paths: Vec<&str> = deleted_paths
            .iter()
            .map(String::as_str)
            .filter(|p| !p.is_empty())
            .collect();
        if paths.is_empty() {
            return Ok(());
        }
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        // Chunked IN (...) keeps <=500-item batches safely below SQLITE_MAX_VARIABLE_NUMBER (999)
        // while the `!= ''` predicates ensure SQLite selects the sparse partial path indexes.
        for chunk in paths.chunks(500) {
            let placeholders = std::iter::repeat_n("?", chunk.len())
                .collect::<Vec<_>>()
                .join(", ");
            let poster_sql = format!(
                "UPDATE media_items SET poster_path = '', enrichment_done = 0 \
                 WHERE poster_path != '' AND poster_path IN ({placeholders})"
            );
            tx.execute(
                &poster_sql,
                rusqlite::params_from_iter(chunk.iter().copied()),
            )?;
            let backdrop_sql = format!(
                "UPDATE media_items SET backdrop_path = '' \
                 WHERE backdrop_path != '' AND backdrop_path IN ({placeholders})"
            );
            tx.execute(
                &backdrop_sql,
                rusqlite::params_from_iter(chunk.iter().copied()),
            )?;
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
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        tx.execute("DELETE FROM media_items WHERE path = ?1", params![&clean])?;
        tx.execute(
            "DELETE FROM media_items WHERE backing_path = ?1 AND backing_path != ''",
            params![&clean],
        )?;
        tx.commit()?;
        self.refresh_cached_item_count_with(&conn);
        Ok(())
    }
}
