use super::*;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct BrowseEntry {
    pub name: String,
    pub path: String,
    pub is_dir: bool,
    pub is_media: bool,
    pub size_bytes: u64,
}

pub fn browse_local_dir(dir: &Path) -> Vec<BrowseEntry> {
    let mut entries = Vec::new();
    let rd = match std::fs::read_dir(dir) {
        Ok(r) => r,
        Err(_) => return entries,
    };
    // Collect visible entries first, then batch-stat them via io_uring statx
    // (falling back to std::fs::metadata when liburing/kernel support is absent).
    let raw: Vec<(String, PathBuf)> = rd
        .flatten()
        .filter_map(|ent| {
            let name = ent.file_name().to_string_lossy().to_string();
            if name.starts_with('.') {
                return None;
            }
            Some((name, ent.path()))
        })
        .collect();
    let paths: Vec<PathBuf> = raw.iter().map(|(_, p)| p.clone()).collect();
    let batch_stats = uring::statx_batch(&paths);
    for (idx, (name, p)) in raw.into_iter().enumerate() {
        // Follow symlinks when browsing local directories so symlinked media drives appear cleanly
        let (is_dir, size_bytes) = match batch_stats
            .as_ref()
            .and_then(|v| v.get(idx))
            .and_then(|s| s.as_ref())
        {
            Some(st) => (st.is_dir(), st.size),
            None => {
                let meta = std::fs::metadata(&p).ok();
                (
                    meta.as_ref().map(|m| m.is_dir()).unwrap_or(false),
                    meta.as_ref().map(|m| m.len()).unwrap_or(0),
                )
            }
        };
        let is_media = !is_dir
            && p.extension()
                .and_then(|s| s.to_str())
                .map(|e| MEDIA_EXTS.contains(&e.to_ascii_lowercase().as_str()))
                .unwrap_or(false);
        if is_dir || is_media {
            entries.push(BrowseEntry {
                name,
                path: p.to_string_lossy().to_string(),
                is_dir,
                is_media,
                size_bytes,
            });
        }
    }
    entries.sort_by(|a, b| {
        b.is_dir
            .cmp(&a.is_dir)
            .then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase()))
    });
    entries
}

pub fn thumb_cache_path(media_path: &Path, cache_dir: &Path) -> PathBuf {
    let mut h: u64 = 14695981039346656037;
    for b in media_path.to_string_lossy().as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(1099511628211);
    }
    // Mix file size & mtime into cache key so replacing a movie with a 4K/remux upgrade immediately invalidates stale artwork!
    if let Ok(meta) = std::fs::metadata(media_path) {
        for b in meta.len().to_le_bytes() {
            h ^= b as u64;
            h = h.wrapping_mul(1099511628211);
        }
        if let Ok(mt) = meta.modified()
            && let Ok(dur) = mt.duration_since(std::time::UNIX_EPOCH)
        {
            for b in dur.as_secs().to_le_bytes() {
                h ^= b as u64;
                h = h.wrapping_mul(1099511628211);
            }
        }
    }
    cache_dir.join(format!("thumb_{h:016x}.jpg"))
}

#[derive(Debug, Clone)]
pub struct PendingEnrichJob {
    pub path: PathBuf,
    pub needs_thumb: bool,
    pub existing_art_path: Option<PathBuf>,
    pub backing_path: Option<PathBuf>,
    pub clip_start_sec: f64,
    pub clip_end_sec: f64,
}

#[derive(Debug, Clone)]
pub struct ScanReport {
    pub indexed: usize,
    pub pruned: usize,
    pub pending_jobs: Vec<PendingEnrichJob>,
    /// Number of additional items needing enrichment deferred beyond the in-memory queue cap.
    pub pending_jobs_deferred: usize,
    /// Number of bounded DB sync chunks flushed during the scan.
    #[allow(dead_code)]
    pub sync_batches: usize,
    /// False when any subtree/file could not be traversed or stat'ed (e.g. EACCES/IO error)
    /// or when directory traversal hit `MAX_SCAN_DEPTH`.
    pub traversal_complete: bool,
    /// True when directory traversal reached `MAX_SCAN_DEPTH` and skipped deeper entries.
    pub depth_limited: bool,
    /// Number of directories at `MAX_SCAN_DEPTH` whose children were skipped due to the depth cap.
    pub depth_limited_dirs: usize,
    pub errors: Vec<String>,
}

impl ScanReport {
    pub fn is_complete(&self) -> bool {
        self.traversal_complete && !self.depth_limited && self.errors.is_empty()
    }
}

#[derive(Debug)]
pub enum ScanError {
    NotFound(PathBuf),
    Forbidden(PathBuf),
    UnreadableRoot(PathBuf, std::io::Error),
    Db(rusqlite::Error),
}

impl std::fmt::Display for ScanError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            ScanError::NotFound(p) => write!(f, "扫描目录不存在：{}", p.display()),
            ScanError::Forbidden(p) => write!(f, "拒绝扫描受保护目录：{}", p.display()),
            ScanError::UnreadableRoot(p, e) => {
                write!(f, "无法读取扫描目录 {}：{e}", p.display())
            }
            ScanError::Db(e) => write!(f, "数据库写入失败：{e}"),
        }
    }
}

impl std::error::Error for ScanError {}

#[derive(Debug, Default, Clone, Copy)]
pub(super) struct SubtitleIndexStats {
    pub(super) parsed_files: usize,
    #[cfg_attr(not(test), allow(dead_code))]
    pub(super) updated_items: usize,
    #[cfg_attr(not(test), allow(dead_code))]
    pub(super) deleted_items: usize,
    #[cfg_attr(not(test), allow(dead_code))]
    pub(super) indexed_dirs: usize,
}

fn index_batch_sidecar_subtitles(
    db: &LibraryDb,
    batch: &[MediaItem],
    dir_cache: &HashMap<PathBuf, HashSet<String>>,
    subtitle_index: &mut HashMap<PathBuf, Vec<subtitles::IndexedSubtitleEntry>>,
    pending_updates: &mut Vec<SubtitleBatchUpdate>,
    stats: &mut SubtitleIndexStats,
) {
    let candidate_paths: Vec<String> = batch
        .iter()
        .filter(|item| item.backing_path.is_empty())
        .map(|item| item.path.clone())
        .collect();
    if candidate_paths.is_empty() {
        return;
    }

    let existing_fps = db
        .get_subtitle_fingerprints(&candidate_paths)
        .unwrap_or_default();

    for item in batch {
        if !item.backing_path.is_empty() {
            continue;
        }
        let media_path = Path::new(&item.path);
        if let Some(parent) = media_path.parent()
            && !subtitle_index.contains_key(parent)
            && let Some(entries) = dir_cache.get(parent)
        {
            subtitle_index.insert(
                parent.to_path_buf(),
                subtitles::build_parent_subtitle_entries(parent, entries),
            );
            stats.indexed_dirs += 1;
        }
        let sidecars = subtitles::discover_sidecar_subtitles_from_index(media_path, subtitle_index);
        if let Some((fp, selected)) = subtitles::compute_sidecar_fingerprint(&sidecars) {
            if existing_fps.get(&item.path).is_some_and(|prev| prev == &fp) {
                continue;
            }
            let mut merged = Vec::new();
            for sub in selected {
                stats.parsed_files += 1;
                merged.extend(subtitles::parse_subtitle_file(&sub));
                if merged.len() >= subtitles::MAX_CUES_PER_MEDIA {
                    merged.truncate(subtitles::MAX_CUES_PER_MEDIA);
                    break;
                }
            }
            stats.updated_items += 1;
            pending_updates.push(SubtitleBatchUpdate {
                media_path: item.path.clone(),
                fingerprint: Some(fp),
                cues: merged,
            });
        } else if existing_fps.contains_key(&item.path) {
            stats.deleted_items += 1;
            pending_updates.push(SubtitleBatchUpdate {
                media_path: item.path.clone(),
                fingerprint: None,
                cues: Vec::new(),
            });
        }

        if pending_updates.len() >= crate::db::SUBTITLE_BATCH_TX_SIZE {
            let _ = db.replace_subtitle_cues_batch(pending_updates);
            pending_updates.clear();
        }
    }
}

/// Instant pure-metadata batch scan (NO synchronous ffmpeg fork inside the scan loop!).
/// Returns `(indexed, pruned, pending_enrichment_jobs)` so both ffprobe stream probing (even for
/// files with local `poster.jpg` or audio-only tracks) and thumbnail generation run asynchronously
/// in a bounded, timeout-protected background worker queue.
pub fn scan_directory(
    db: &LibraryDb,
    root: &Path,
    thumb_cache_dir: &Path,
) -> Result<ScanReport, ScanError> {
    scan_directory_with_limits_and_subtitle_stats(
        db,
        root,
        thumb_cache_dir,
        MAX_SCAN_DEPTH,
        SCAN_SYNC_CHUNK_SIZE,
        MAX_PENDING_ENRICH_JOBS,
    )
    .map(|(report, _)| report)
}

#[cfg(test)]
pub(super) fn scan_directory_with_subtitle_stats(
    db: &LibraryDb,
    root: &Path,
    thumb_cache_dir: &Path,
) -> Result<(ScanReport, SubtitleIndexStats), ScanError> {
    scan_directory_with_limits_and_subtitle_stats(
        db,
        root,
        thumb_cache_dir,
        MAX_SCAN_DEPTH,
        SCAN_SYNC_CHUNK_SIZE,
        MAX_PENDING_ENRICH_JOBS,
    )
}

#[cfg(test)]
pub(super) fn scan_directory_with_limits(
    db: &LibraryDb,
    root: &Path,
    thumb_cache_dir: &Path,
    max_depth: usize,
    sync_chunk_size: usize,
    max_pending_jobs: usize,
) -> Result<ScanReport, ScanError> {
    scan_directory_with_limits_and_subtitle_stats(
        db,
        root,
        thumb_cache_dir,
        max_depth,
        sync_chunk_size,
        max_pending_jobs,
    )
    .map(|(report, _)| report)
}

fn scan_directory_with_limits_and_subtitle_stats(
    db: &LibraryDb,
    root: &Path,
    thumb_cache_dir: &Path,
    max_depth: usize,
    sync_chunk_size: usize,
    max_pending_jobs: usize,
) -> Result<(ScanReport, SubtitleIndexStats), ScanError> {
    if !root.exists() {
        return Err(ScanError::NotFound(root.to_path_buf()));
    }
    let root_str = root.to_string_lossy().trim_end_matches('/').to_string();
    if crate::db::is_forbidden_scan_root(&root_str) {
        eprintln!("[luma-hub] Refusing to scan forbidden root directory: '{root_str}'");
        return Err(ScanError::Forbidden(root.to_path_buf()));
    }
    if let Err(e) = std::fs::read_dir(root) {
        return Err(ScanError::UnreadableRoot(root.to_path_buf(), e));
    }
    let _ = std::fs::create_dir_all(thumb_cache_dir);
    db.add_folder_bookmark("", &root_str)
        .map_err(ScanError::Db)?;

    // Follow symlinks by default (`scanFollowSymlinks` default "1") with inode/path cycle protection
    // so symlinked NAS/PT media trees scan cleanly without infinite recursion!
    let follow_symlinks = db
        .get_setting("scanFollowSymlinks")
        .map(|v| !(v == "0" || v.eq_ignore_ascii_case("false")))
        .unwrap_or(true);

    let sync_chunk_size = sync_chunk_size.max(1);
    let mut chunk: Vec<MediaItem> = Vec::with_capacity(sync_chunk_size);
    let mut claimed_backing_paths: HashSet<PathBuf> = HashSet::new();
    let mut seen_virtual_paths: HashSet<String> = HashSet::new();
    let mut needs_thumb_set: HashSet<String> = HashSet::new();
    let mut dir_cache: HashMap<PathBuf, HashSet<String>> = HashMap::new();
    let mut nfo_cache = nfo::NfoCache::new();
    let mut subtitle_index: HashMap<PathBuf, Vec<subtitles::IndexedSubtitleEntry>> = HashMap::new();
    let mut pending_subtitle_updates: Vec<SubtitleBatchUpdate> =
        Vec::with_capacity(crate::db::SUBTITLE_BATCH_TX_SIZE);
    let mut subtitle_stats = SubtitleIndexStats::default();
    let mut pending_jobs: Vec<PendingEnrichJob> = Vec::new();
    let mut pending_jobs_deferred = 0usize;
    let mut indexed = 0usize;
    let mut sync_batches = 0usize;
    let mut flushed_audio_hashes: HashSet<u64> = HashSet::new();
    let hash_path_str = |s: &str| -> u64 {
        use std::hash::{Hash, Hasher};
        let mut h = std::collections::hash_map::DefaultHasher::new();
        s.hash(&mut h);
        h.finish()
    };
    #[cfg(unix)]
    let mut visited_dirs: HashSet<(u64, u64)> = HashSet::new();
    #[cfg(not(unix))]
    let mut visited_dirs: HashSet<PathBuf> = HashSet::new();

    #[allow(clippy::too_many_arguments)]
    let flush_chunk =
        |chunk: &mut Vec<MediaItem>,
         needs_thumb_set: &mut HashSet<String>,
         claimed_backing_paths: &HashSet<PathBuf>,
         seen_virtual_paths: &mut HashSet<String>,
         flushed_audio_hashes: Option<&mut HashSet<u64>>,
         dir_cache: &mut HashMap<PathBuf, HashSet<String>>,
         nfo_cache: &mut nfo::NfoCache,
         subtitle_index: &mut HashMap<PathBuf, Vec<subtitles::IndexedSubtitleEntry>>,
         pending_subtitle_updates: &mut Vec<SubtitleBatchUpdate>,
         subtitle_stats: &mut SubtitleIndexStats,
         pending_jobs: &mut Vec<PendingEnrichJob>,
         pending_jobs_deferred: &mut usize,
         indexed: &mut usize,
         sync_batches: &mut usize|
         -> Result<(), ScanError> {
            if chunk.is_empty() {
                return Ok(());
            }
            // Deduplicate backing audio images already claimed by valid CUE sheets.
            if !claimed_backing_paths.is_empty() {
                chunk.retain(|item| {
                    if !item.backing_path.is_empty() {
                        return true;
                    }
                    let p = Path::new(&item.path);
                    if claimed_backing_paths.contains(p) {
                        return false;
                    }
                    if let Ok(canon) = std::fs::canonicalize(p)
                        && claimed_backing_paths.contains(&canon)
                    {
                        return false;
                    }
                    true
                });
            }
            if chunk.is_empty() {
                needs_thumb_set.clear();
                return Ok(());
            }
            for item in chunk.iter() {
                if !item.backing_path.is_empty() {
                    seen_virtual_paths.insert(item.path.clone());
                }
            }
            if let Some(audio_hashes) = flushed_audio_hashes {
                for item in chunk.iter() {
                    if item.backing_path.is_empty()
                        && NON_THUMB_EXTS.contains(&item.container.as_str())
                    {
                        audio_hashes.insert(hash_path_str(&item.path));
                    }
                }
            }
            let upserted = db
                .upsert_media_chunk(&root_str, chunk)
                .map_err(ScanError::Db)?;
            *indexed += upserted;
            *sync_batches += 1;

            // Fast zero-fork sidecar subtitle indexing (.srt/.ass/.ssa/.vtt) for instant Dialogue Jump search,
            // reusing `dir_cache` and a lazy per-parent sorted `subtitle_index`, skipping unchanged files
            // by fingerprint, and batching FTS5 writes.
            index_batch_sidecar_subtitles(
                db,
                chunk,
                dir_cache,
                subtitle_index,
                pending_subtitle_updates,
                subtitle_stats,
            );
            if dir_cache.len() >= DIR_ARTWORK_CACHE_LIMIT {
                dir_cache.clear();
                nfo_cache.clear();
                subtitle_index.clear();
            }

            // Enqueue background ffprobe + ambient color extraction for ANY media file still missing
            // duration_sec or accent_color, bounded to `max_pending_jobs` in memory.
            let chunk_paths: Vec<String> = chunk.iter().map(|m| m.path.clone()).collect();
            let missing_enrich = db.paths_missing_duration(&chunk_paths);
            for item in chunk.drain(..) {
                let needs_thumb = needs_thumb_set.contains(&item.path);
                if needs_thumb || missing_enrich.contains(&item.path) {
                    if pending_jobs.len() < max_pending_jobs {
                        let existing_art_path = if !item.backdrop_path.is_empty() {
                            Some(PathBuf::from(&item.backdrop_path))
                        } else if !item.poster_path.is_empty() {
                            Some(PathBuf::from(&item.poster_path))
                        } else {
                            None
                        };
                        pending_jobs.push(PendingEnrichJob {
                            path: PathBuf::from(item.path),
                            needs_thumb,
                            existing_art_path,
                            backing_path: if item.backing_path.is_empty() {
                                None
                            } else {
                                Some(PathBuf::from(item.backing_path))
                            },
                            clip_start_sec: item.clip_start_sec,
                            clip_end_sec: item.clip_end_sec,
                        });
                    } else {
                        *pending_jobs_deferred += 1;
                    }
                }
            }
            needs_thumb_set.clear();
            Ok(())
        };

    let walker = WalkDir::new(root)
        .follow_links(follow_symlinks)
        .max_depth(max_depth)
        .into_iter()
        .filter_entry(move |entry| {
            if !follow_symlinks && entry.depth() > 0 && entry.path_is_symlink() {
                return false;
            }
            if (entry.file_type().is_dir() || (follow_symlinks && entry.path_is_symlink()))
                && let Ok(meta) = std::fs::metadata(entry.path())
                && meta.is_dir()
            {
                #[cfg(unix)]
                {
                    use std::os::unix::fs::MetadataExt;
                    if !visited_dirs.insert((meta.dev(), meta.ino())) {
                        return false;
                    }
                }
                #[cfg(not(unix))]
                {
                    if let Ok(canon) = std::fs::canonicalize(entry.path())
                        && !visited_dirs.insert(canon)
                    {
                        return false;
                    }
                }
            }
            true
        });

    let mut traversal_errors: Vec<String> = Vec::new();
    let mut depth_limited_dirs = 0usize;
    for entry_res in walker {
        let entry = match entry_res {
            Ok(e) => e,
            Err(err) => {
                let where_path = err
                    .path()
                    .map(|p| p.display().to_string())
                    .unwrap_or_else(|| root_str.clone());
                traversal_errors.push(format!("{where_path}: {err}"));
                continue;
            }
        };
        if !follow_symlinks && entry.path_is_symlink() {
            continue;
        }
        let path = entry.path();
        let fmeta = match std::fs::metadata(path) {
            Ok(m) => m,
            Err(e) => {
                traversal_errors.push(format!("{}: {e}", path.display()));
                continue;
            }
        };
        if fmeta.is_dir() {
            if entry.depth() >= max_depth {
                match std::fs::read_dir(path) {
                    Ok(mut rd) => match rd.next() {
                        Some(Ok(_)) => depth_limited_dirs += 1,
                        Some(Err(e)) => {
                            depth_limited_dirs += 1;
                            traversal_errors.push(format!("{}: {e}", path.display()));
                        }
                        None => {}
                    },
                    Err(e) => {
                        traversal_errors.push(format!("{}: {e}", path.display()));
                    }
                }
            }
            continue;
        }
        if !fmeta.is_file() {
            continue;
        }
        // Skip corrupted 0-byte files so empty/broken MKVs never pollute library or Hero!
        let size_bytes = fmeta.len() as i64;
        if size_bytes <= 0 {
            continue;
        }
        let ext = match path.extension().and_then(|s| s.to_str()) {
            Some(e) => e.to_ascii_lowercase(),
            None => continue,
        };
        if !MEDIA_EXTS.contains(&ext.as_str()) {
            continue;
        }

        if ext == "cue" {
            let Ok((sheet, resolved_tracks)) = cue::parse_cue_file(path) else {
                continue;
            };
            if resolved_tracks.is_empty() {
                continue;
            }
            let cue_stem = path.file_stem().and_then(|s| s.to_str()).unwrap_or("Album");
            let cue_mtime_sec = fmeta
                .modified()
                .ok()
                .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
                .map(|d| d.as_secs() as i64)
                .unwrap_or(0);
            let cue_path_str = path.to_string_lossy().to_string();
            let (poster_path, backdrop_path, clearlogo_path) =
                find_local_artwork_cached(path, cue_stem, &mut dir_cache);
            let album_name = if sheet.title.is_empty() {
                cue_stem.to_string()
            } else {
                sheet.title.clone()
            };
            let genres: Vec<String> = sheet.genre.into_iter().collect();

            for resolved in resolved_tracks {
                claimed_backing_paths.insert(resolved.backing_path.clone());
                if let Ok(canon) = std::fs::canonicalize(&resolved.backing_path) {
                    claimed_backing_paths.insert(canon);
                }
                let backing_meta = std::fs::metadata(&resolved.backing_path).ok();
                let backing_size = backing_meta
                    .as_ref()
                    .map(|m| m.len() as i64)
                    .filter(|&sz| sz > 0)
                    .unwrap_or(size_bytes);
                let backing_mtime = backing_meta
                    .as_ref()
                    .and_then(|m| m.modified().ok())
                    .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
                    .map(|d| d.as_secs() as i64)
                    .unwrap_or(0);
                let backing_ext = resolved
                    .backing_path
                    .extension()
                    .and_then(|s| s.to_str())
                    .map(|s| s.to_ascii_lowercase())
                    .unwrap_or_else(|| "cue".to_string());
                let mut badges = vec!["CUE".to_string()];
                if !backing_ext.is_empty() && backing_ext != "cue" {
                    badges.push(backing_ext.to_ascii_uppercase());
                }
                let clip_start_sec = resolved.track.start_sec.max(0.0);
                let clip_end_sec = resolved.track.end_sec.unwrap_or(0.0).max(0.0);
                let duration_sec = if clip_end_sec > clip_start_sec {
                    clip_end_sec - clip_start_sec
                } else {
                    0.0
                };
                let track_title = if resolved.track.title.is_empty() {
                    format!("{album_name} - Track {:02}", resolved.track.number)
                } else {
                    resolved.track.title.clone()
                };
                let virtual_path = format!("{cue_path_str}#track={:02}", resolved.track.number);
                chunk.push(MediaItem {
                    id: 0,
                    path: virtual_path,
                    title: track_title,
                    year: sheet.year,
                    season_episode: None,
                    container: backing_ext,
                    badges,
                    size_bytes: backing_size,
                    resume_sec: 0.0,
                    duration_sec,
                    progress: 0.0,
                    is_favorite: false,
                    is_watched: false,
                    last_played_at: None,
                    folder_root: root_str.clone(),
                    poster_path: poster_path.clone(),
                    backdrop_path: backdrop_path.clone(),
                    source_id: 0,
                    is_extra: false,
                    overview: String::new(),
                    rating: 0.0,
                    clearlogo_path: clearlogo_path.clone(),
                    accent_color: String::new(),
                    genres: genres.clone(),
                    director: resolved.track.performer,
                    studio: album_name.clone(),
                    actors: Vec::new(),
                    tmdb_id: String::new(),
                    imdb_id: String::new(),
                    clip_start_sec,
                    clip_end_sec,
                    backing_path: resolved.backing_path.to_string_lossy().to_string(),
                    mtime_sec: cue_mtime_sec.max(backing_mtime),
                });
            }
            if chunk.len() >= sync_chunk_size {
                flush_chunk(
                    &mut chunk,
                    &mut needs_thumb_set,
                    &claimed_backing_paths,
                    &mut seen_virtual_paths,
                    Some(&mut flushed_audio_hashes),
                    &mut dir_cache,
                    &mut nfo_cache,
                    &mut subtitle_index,
                    &mut pending_subtitle_updates,
                    &mut subtitle_stats,
                    &mut pending_jobs,
                    &mut pending_jobs_deferred,
                    &mut indexed,
                    &mut sync_batches,
                )?;
            }
            continue;
        }

        let file_name = path
            .file_stem()
            .and_then(|s| s.to_str())
            .unwrap_or("Untitled");
        let is_extra = is_extra_media_path(path, root, file_name);
        let mut meta = parse_filename_metadata(file_name, &ext);
        // For clean BDRip filenames (e.g. `Chou Kaguya-hime!.mkv` inside `[H-Enc] ... (BDRip 1080p HEVC FLAC)`),
        // inherit technical badges from immediate parent folder ONLY for main features (never for Extra/Menu.mkv!)
        if !is_extra
            && meta.badges.is_empty()
            && let Some(parent_name) = path
                .parent()
                .and_then(|p| p.file_name())
                .and_then(|s| s.to_str())
        {
            let parent_meta = parse_filename_metadata(parent_name, &ext);
            for b in parent_meta.badges {
                if !meta.badges.iter().any(|x| x.eq_ignore_ascii_case(&b)) {
                    meta.badges.push(b);
                }
            }
            if meta.year.is_none() {
                meta.year = parent_meta.year;
            }
        }
        let mtime_sec = fmeta
            .modified()
            .ok()
            .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
            .map(|d| d.as_secs() as i64)
            .unwrap_or(0);
        let (mut poster_path, backdrop_path, clearlogo_path) =
            find_local_artwork_cached(path, file_name, &mut dir_cache);
        let nfo_meta = nfo::find_and_parse_nfo_cached(
            path,
            Some(root),
            file_name,
            is_extra,
            &dir_cache,
            &mut nfo_cache,
        );
        // For TV episodes (`SxxExx` or `<episodedetails>`), keep the series title intact
        // (`<showtitle>` / `tvshow.nfo` > parsed filename series name) so MediaLibraryModel
        // groups all episodes of the show cleanly instead of splitting by per-episode title!
        let title = if meta.season_episode.is_some() || nfo_meta.is_episode {
            nfo_meta.show_title.unwrap_or(meta.title)
        } else {
            nfo_meta.title.unwrap_or(meta.title)
        };
        let overview = if let Some(ref ep_title) = nfo_meta.episode_title
            && !ep_title.eq_ignore_ascii_case(&title)
        {
            if nfo_meta.overview.is_empty() {
                ep_title.clone()
            } else {
                format!("{ep_title} — {}", nfo_meta.overview)
            }
        } else {
            nfo_meta.overview
        };
        let year = nfo_meta.year.or(meta.year);

        let path_str = path.to_string_lossy().to_string();
        if poster_path.is_empty() {
            let cached = thumb_cache_path(path, thumb_cache_dir);
            if cached.is_file() && cached.metadata().map(|m| m.len() > 256).unwrap_or(false) {
                poster_path = cached.to_string_lossy().to_string();
            } else if !NON_THUMB_EXTS.contains(&ext.as_str()) {
                needs_thumb_set.insert(path_str.clone());
            }
        }

        chunk.push(MediaItem {
            id: 0,
            path: path_str,
            title,
            year,
            season_episode: meta.season_episode,
            container: ext,
            badges: meta.badges,
            size_bytes,
            resume_sec: 0.0,
            duration_sec: 0.0,
            progress: 0.0,
            is_favorite: false,
            is_watched: false,
            last_played_at: None,
            folder_root: root_str.clone(),
            poster_path,
            backdrop_path,
            source_id: 0,
            is_extra,
            overview,
            rating: nfo_meta.rating,
            clearlogo_path,
            accent_color: String::new(),
            genres: nfo_meta.genres,
            director: nfo_meta.director,
            studio: nfo_meta.studio,
            actors: nfo_meta.actors,
            tmdb_id: nfo_meta.tmdb_id,
            imdb_id: nfo_meta.imdb_id,
            clip_start_sec: 0.0,
            clip_end_sec: 0.0,
            backing_path: String::new(),
            mtime_sec,
        });

        if chunk.len() >= sync_chunk_size {
            flush_chunk(
                &mut chunk,
                &mut needs_thumb_set,
                &claimed_backing_paths,
                &mut seen_virtual_paths,
                Some(&mut flushed_audio_hashes),
                &mut dir_cache,
                &mut nfo_cache,
                &mut subtitle_index,
                &mut pending_subtitle_updates,
                &mut subtitle_stats,
                &mut pending_jobs,
                &mut pending_jobs_deferred,
                &mut indexed,
                &mut sync_batches,
            )?;
        }
    }

    flush_chunk(
        &mut chunk,
        &mut needs_thumb_set,
        &claimed_backing_paths,
        &mut seen_virtual_paths,
        None,
        &mut dir_cache,
        &mut nfo_cache,
        &mut subtitle_index,
        &mut pending_subtitle_updates,
        &mut subtitle_stats,
        &mut pending_jobs,
        &mut pending_jobs_deferred,
        &mut indexed,
        &mut sync_batches,
    )?;

    if !pending_subtitle_updates.is_empty() {
        let _ = db.replace_subtitle_cues_batch(&pending_subtitle_updates);
        pending_subtitle_updates.clear();
    }

    // Deduplicate backing audio images claimed by valid CUE sheets even if the backing file was
    // flushed in an earlier chunk or indexed in a prior scan before its CUE sheet was added.
    let mut pruned_claimed = 0usize;
    if !claimed_backing_paths.is_empty() {
        let mut flushed_this_scan: Vec<String> = Vec::new();
        let mut pre_existing_only: Vec<String> = Vec::new();
        for p in &claimed_backing_paths {
            let s = p.to_string_lossy().to_string();
            if flushed_audio_hashes.contains(&hash_path_str(&s)) {
                flushed_this_scan.push(s);
            } else {
                pre_existing_only.push(s);
            }
        }
        let removed_from_this_scan = db
            .delete_claimed_backing_media(&flushed_this_scan)
            .map_err(ScanError::Db)?;
        indexed = indexed.saturating_sub(removed_from_this_scan);
        pruned_claimed = db
            .delete_claimed_backing_media(&pre_existing_only)
            .map_err(ScanError::Db)?;
        pending_jobs.retain(|job| {
            if claimed_backing_paths.contains(&job.path) {
                return false;
            }
            if let Ok(canon) = std::fs::canonicalize(&job.path)
                && claimed_backing_paths.contains(&canon)
            {
                return false;
            }
            true
        });
    }

    let depth_limited = depth_limited_dirs > 0;
    if depth_limited {
        traversal_errors.push(format!(
            "Scan depth limit ({max_depth}) reached: {depth_limited_dirs} director{} skipped",
            if depth_limited_dirs == 1 { "y" } else { "ies" }
        ));
    }

    // Only prune ghost records when the whole subtree walk was complete; permission/IO errors
    // or depth-limit truncation must never be interpreted as deletion of existing media.
    let mut traversal_complete = traversal_errors.is_empty() && !depth_limited;
    let pruned_ghosts = if traversal_complete {
        db.prune_ghost_media_under_folder(&root_str, &seen_virtual_paths, indexed)
            .map_err(ScanError::Db)?
    } else {
        0
    };
    let pruned = pruned_claimed + pruned_ghosts;
    if traversal_complete && indexed == 0 && pruned == 0 {
        let existing_count = db
            .count_media_under_folder(&root_str)
            .map_err(ScanError::Db)?;
        if existing_count > 0 {
            traversal_complete = false;
            traversal_errors.push(format!(
                "Anti-wipe guard: 0 supported media files found under {root_str} while {existing_count} indexed record(s) remain; skipped pruning to preserve library state"
            ));
        }
    }
    let _ = db.prune_orphan_thumbnails(thumb_cache_dir);

    Ok((
        ScanReport {
            indexed,
            pruned,
            pending_jobs,
            pending_jobs_deferred,
            sync_batches,
            traversal_complete,
            depth_limited,
            depth_limited_dirs,
            errors: traversal_errors,
        },
        subtitle_stats,
    ))
}

/// Cached directory lookup avoiding up to 48 `stat()` syscalls per media file during large folder scans!
fn find_local_artwork_cached(
    media_path: &Path,
    stem: &str,
    dir_cache: &mut HashMap<PathBuf, HashSet<String>>,
) -> (String, String, String) {
    let parent = match media_path.parent() {
        Some(p) => p,
        None => return (String::new(), String::new(), String::new()),
    };
    let entries = dir_cache.entry(parent.to_path_buf()).or_insert_with(|| {
        let mut set = HashSet::new();
        if let Ok(rd) = std::fs::read_dir(parent) {
            for ent in rd.flatten() {
                if ent
                    .file_type()
                    .map(|t| t.is_file() || t.is_symlink())
                    .unwrap_or(false)
                    && let Some(name) = ent.file_name().to_str()
                {
                    set.insert(name.to_string());
                }
            }
        }
        set
    });
    let exts = ["jpg", "jpeg", "png", "webp"];
    let mut poster = String::new();
    let mut backdrop = String::new();
    let mut clearlogo = String::new();

    for name in [
        format!("{stem}-poster"),
        stem.to_string(),
        "poster".into(),
        "folder".into(),
        "cover".into(),
    ] {
        for ext in exts {
            let fname = format!("{name}.{ext}");
            if entries.contains(&fname) {
                poster = parent.join(&fname).to_string_lossy().to_string();
                break;
            }
        }
        if !poster.is_empty() {
            break;
        }
    }

    for name in [format!("{stem}-fanart"), "fanart".into(), "backdrop".into()] {
        for ext in exts {
            let fname = format!("{name}.{ext}");
            if entries.contains(&fname) {
                backdrop = parent.join(&fname).to_string_lossy().to_string();
                break;
            }
        }
        if !backdrop.is_empty() {
            break;
        }
    }

    for name in [
        format!("{stem}-clearlogo"),
        format!("{stem}-logo"),
        "clearlogo".into(),
        "logo".into(),
    ] {
        for ext in ["png", "webp", "svg"] {
            let fname = format!("{name}.{ext}");
            if entries.contains(&fname) {
                clearlogo = parent.join(&fname).to_string_lossy().to_string();
                break;
            }
        }
        if !clearlogo.is_empty() {
            break;
        }
    }

    (poster, backdrop, clearlogo)
}

pub(super) fn is_extra_media_path(path: &Path, root: &Path, stem: &str) -> bool {
    const EXTRA_DIRS: &[&str] = &[
        "extra",
        "extras",
        "sp",
        "sps",
        "special",
        "specials",
        "bonus",
        "ncop",
        "nced",
        "pv",
        "cm",
        "menu",
        "menus",
        "featurettes",
        "trailers",
        "scans",
        "cds",
        "ova",
        "oad",
    ];
    if let Ok(rel) = path.strip_prefix(root)
        && let Some(parent) = rel.parent()
    {
        for comp in parent.components() {
            if let Some(name) = comp.as_os_str().to_str() {
                let low = name.trim().to_ascii_lowercase();
                if EXTRA_DIRS.contains(&low.as_str()) {
                    return true;
                }
            }
        }
    }
    let low_stem = stem.trim().to_ascii_lowercase();
    matches!(
        low_stem.as_str(),
        "menu" | "menus" | "ncop" | "nced" | "pv" | "cm" | "trailer" | "teaser"
    ) || low_stem.starts_with("ncop ")
        || low_stem.starts_with("nced ")
        || low_stem.starts_with("pv ")
        || low_stem.ends_with(" mv")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lazy_subtitle_index_bounds_parent_builds_across_multi_chunk_scans() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let base =
            std::env::temp_dir().join(format!("luma_lazy_sub_idx_{}_{nanos}", std::process::id()));
        let flat_dir = base.join("flat_multi_chunk");
        let nested_dir = base.join("nested_multi_chunk");
        let thumb_dir = base.join("thumbs");
        std::fs::create_dir_all(&flat_dir).unwrap();
        std::fs::create_dir_all(&nested_dir).unwrap();

        // Case 1: Single flat directory with 600 episodes spanning 3 chunks (256 + 256 + 88).
        for i in 0..600 {
            std::fs::write(flat_dir.join(format!("Ep_{i:04}.mkv")), b"mkv").unwrap();
            if i % 10 == 0 {
                std::fs::write(
                    flat_dir.join(format!("Ep_{i:04}.zh.srt")),
                    format!("1\n00:00:01,000 --> 00:00:02,000\nLine for ep {i:04}\n"),
                )
                .unwrap();
            }
        }
        let db1 = LibraryDb::open(&base.join("flat.db")).unwrap();
        let (rep1, stats1) = scan_directory_with_subtitle_stats(&db1, &flat_dir, &thumb_dir)
            .expect("flat multi-chunk scan should succeed");
        assert_eq!(rep1.indexed, 600);
        assert_eq!(rep1.sync_batches, 3);
        assert_eq!(stats1.parsed_files, 60);
        assert_eq!(
            stats1.indexed_dirs, 1,
            "single parent directory spanning 3 chunks must be indexed once"
        );

        // Case 2: 20 nested movie directories scanned with chunk size 4 (5 chunk flushes).
        for i in 0..20 {
            let sub = nested_dir.join(format!("Movie_{i:02}"));
            std::fs::create_dir_all(&sub).unwrap();
            std::fs::write(sub.join(format!("Movie_{i:02}.mkv")), b"mkv").unwrap();
            std::fs::write(
                sub.join(format!("Movie_{i:02}.srt")),
                format!("1\n00:00:01,000 --> 00:00:02,000\nNested quote {i:02}\n"),
            )
            .unwrap();
        }
        let db2 = LibraryDb::open(&base.join("nested.db")).unwrap();
        let (rep2, stats2) = scan_directory_with_limits_and_subtitle_stats(
            &db2,
            &nested_dir,
            &thumb_dir,
            MAX_SCAN_DEPTH,
            4,
            MAX_PENDING_ENRICH_JOBS,
        )
        .expect("nested multi-chunk scan should succeed");
        assert_eq!(rep2.indexed, 20);
        assert_eq!(rep2.sync_batches, 5);
        assert_eq!(stats2.parsed_files, 20);
        assert_eq!(
            stats2.indexed_dirs, 20,
            "each nested directory must be indexed once across 5 chunk flushes (full rebuild would index 60 times)"
        );

        // Case 3: Unreferenced directories in dir_cache are never indexed during index_batch_sidecar_subtitles.
        let mut dir_cache = HashMap::new();
        let active_dir = nested_dir.join("Movie_00");
        let idle_dir_a = base.join("unreferenced_a");
        let idle_dir_b = base.join("unreferenced_b");
        dir_cache.insert(
            active_dir.clone(),
            HashSet::from(["Movie_00.mkv".to_string(), "Movie_00.srt".to_string()]),
        );
        dir_cache.insert(
            idle_dir_a.clone(),
            HashSet::from(["IdleA.mkv".to_string(), "IdleA.srt".to_string()]),
        );
        dir_cache.insert(
            idle_dir_b.clone(),
            HashSet::from(["IdleB.mkv".to_string(), "IdleB.srt".to_string()]),
        );

        let batch = vec![MediaItem {
            id: 0,
            path: active_dir
                .join("Movie_00.mkv")
                .to_string_lossy()
                .to_string(),
            title: "Movie 00".to_string(),
            year: None,
            season_episode: None,
            container: "mkv".to_string(),
            badges: Vec::new(),
            size_bytes: 3,
            resume_sec: 0.0,
            duration_sec: 0.0,
            progress: 0.0,
            is_favorite: false,
            is_watched: false,
            last_played_at: None,
            folder_root: nested_dir.to_string_lossy().to_string(),
            poster_path: String::new(),
            backdrop_path: String::new(),
            source_id: 0,
            is_extra: false,
            overview: String::new(),
            rating: 0.0,
            clearlogo_path: String::new(),
            accent_color: String::new(),
            genres: Vec::new(),
            director: String::new(),
            studio: String::new(),
            actors: Vec::new(),
            tmdb_id: String::new(),
            imdb_id: String::new(),
            clip_start_sec: 0.0,
            clip_end_sec: 0.0,
            backing_path: String::new(),
            mtime_sec: 0,
        }];
        let mut subtitle_index = HashMap::new();
        let mut pending = Vec::new();
        let mut batch_stats = SubtitleIndexStats::default();
        index_batch_sidecar_subtitles(
            &db2,
            &batch,
            &dir_cache,
            &mut subtitle_index,
            &mut pending,
            &mut batch_stats,
        );
        assert_eq!(batch_stats.indexed_dirs, 1);
        assert!(subtitle_index.contains_key(&active_dir));
        assert!(!subtitle_index.contains_key(&idle_dir_a));
        assert!(!subtitle_index.contains_key(&idle_dir_b));

        let _ = std::fs::remove_dir_all(&base);
    }
}
