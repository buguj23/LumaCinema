pub mod cue;
pub mod imgdecode;
pub mod nfo;
pub mod subtitles;

use crate::db::{LibraryDb, MediaItem, SubtitleBatchUpdate};
use chrono::Datelike;
use serde::Serialize;
use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, SystemTime, UNIX_EPOCH};
use tokio::process::Command as TokioCommand;
use tokio::sync::Semaphore;
mod uring;
use walkdir::WalkDir;

static GLOBAL_THUMB_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static GLOBAL_PREVIEW_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static GLOBAL_BARCODE_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static GLOBAL_FORGE_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static INFLIGHT_SINGLE_ENRICH: OnceLock<Mutex<HashSet<String>>> = OnceLock::new();
static PROBE_HDR_CACHE: OnceLock<Mutex<HashMap<PathBuf, (f64, bool)>>> = OnceLock::new();
static LAST_SCRUB_PRUNE_EPOCH: AtomicU64 = AtomicU64::new(0);
static PENDING_THUMBS: AtomicUsize = AtomicUsize::new(0);
static TMP_FILE_SEQ: AtomicU64 = AtomicU64::new(1);

fn inflight_single_enrich() -> &'static Mutex<HashSet<String>> {
    INFLIGHT_SINGLE_ENRICH.get_or_init(|| Mutex::new(HashSet::new()))
}

fn probe_hdr_cache() -> &'static Mutex<HashMap<PathBuf, (f64, bool)>> {
    PROBE_HDR_CACHE.get_or_init(|| Mutex::new(HashMap::new()))
}

fn thumb_semaphore() -> Arc<Semaphore> {
    GLOBAL_THUMB_SEM
        .get_or_init(|| Arc::new(Semaphore::new(2)))
        .clone()
}

fn preview_semaphore() -> Arc<Semaphore> {
    GLOBAL_PREVIEW_SEM
        .get_or_init(|| Arc::new(Semaphore::new(2)))
        .clone()
}

fn barcode_semaphore() -> Arc<Semaphore> {
    GLOBAL_BARCODE_SEM
        .get_or_init(|| Arc::new(Semaphore::new(4)))
        .clone()
}

fn forge_semaphore() -> Arc<Semaphore> {
    GLOBAL_FORGE_SEM
        .get_or_init(|| Arc::new(Semaphore::new(4)))
        .clone()
}

/// Prefix local media paths with `file:` so filenames beginning with `-` or containing protocol-like
/// colons can NEVER inject CLI options or invoke unexpected FFmpeg protocol handlers!
fn ffmpeg_input_arg(path: &Path) -> String {
    let raw = path.to_string_lossy();
    if raw.starts_with("file:") {
        raw.into_owned()
    } else {
        format!("file:{raw}")
    }
}

pub fn pending_thumb_count() -> usize {
    PENDING_THUMBS.load(Ordering::Acquire)
}

/// Async equivalent of `Path::is_file()` that offloads the `stat` syscall off Tokio worker threads
/// while preserving exact regular-file semantics (returns `false` for directories and missing paths).
pub(crate) async fn is_regular_file_async(path: &Path) -> bool {
    tokio::fs::metadata(path)
        .await
        .map(|m| m.is_file())
        .unwrap_or(false)
}

struct PendingGuard;
impl Drop for PendingGuard {
    fn drop(&mut self) {
        PENDING_THUMBS.fetch_sub(1, Ordering::AcqRel);
    }
}

const THUMB_CHANNEL_CAPACITY: usize = 64;
const THUMB_WORKER_CONCURRENCY: usize = 4;
pub const MAX_SCAN_DEPTH: usize = 8;
pub const SCAN_SYNC_CHUNK_SIZE: usize = 256;
pub const MAX_PENDING_ENRICH_JOBS: usize = 512;
const DIR_ARTWORK_CACHE_LIMIT: usize = 512;

struct BatchPendingGuard {
    remaining: usize,
}

impl BatchPendingGuard {
    fn new(count: usize) -> Self {
        PENDING_THUMBS.fetch_add(count, Ordering::AcqRel);
        Self { remaining: count }
    }

    fn take_one(&mut self) -> PendingGuard {
        debug_assert!(self.remaining > 0);
        self.remaining -= 1;
        PendingGuard
    }
}

impl Drop for BatchPendingGuard {
    fn drop(&mut self) {
        if self.remaining > 0 {
            PENDING_THUMBS.fetch_sub(self.remaining, Ordering::AcqRel);
        }
    }
}

const MEDIA_EXTS: &[&str] = &[
    "mkv", "mp4", "m4v", "mov", "ts", "m2ts", "webm", "avi", "flv", "wmv", "iso", "strm", "flac",
    "alac", "wav", "ape", "wv", "dsf", "dff", "mp3", "aac", "opus", "ogg", "cue",
];

const NON_THUMB_EXTS: &[&str] = &[
    "iso", "strm", "flac", "mp3", "wav", "aac", "opus", "ogg", "alac", "ape", "wv", "dsf", "dff",
    "cue",
];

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
struct SubtitleIndexStats {
    parsed_files: usize,
    #[cfg_attr(not(test), allow(dead_code))]
    updated_items: usize,
    #[cfg_attr(not(test), allow(dead_code))]
    deleted_items: usize,
}

fn index_batch_sidecar_subtitles(
    db: &LibraryDb,
    batch: &[MediaItem],
    dir_cache: &HashMap<PathBuf, HashSet<String>>,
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

    let subtitle_index = subtitles::build_subtitle_index(dir_cache);
    let existing_fps = db
        .get_subtitle_fingerprints(&candidate_paths)
        .unwrap_or_default();

    for item in batch {
        if !item.backing_path.is_empty() {
            continue;
        }
        let sidecars = subtitles::discover_sidecar_subtitles_from_index(
            Path::new(&item.path),
            &subtitle_index,
        );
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
fn scan_directory_with_subtitle_stats(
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
fn scan_directory_with_limits(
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
    let flush_chunk = |chunk: &mut Vec<MediaItem>,
                       needs_thumb_set: &mut HashSet<String>,
                       claimed_backing_paths: &HashSet<PathBuf>,
                       seen_virtual_paths: &mut HashSet<String>,
                       flushed_audio_hashes: Option<&mut HashSet<u64>>,
                       dir_cache: &mut HashMap<PathBuf, HashSet<String>>,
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
                if item.backing_path.is_empty() && NON_THUMB_EXTS.contains(&item.container.as_str())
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
        // reusing `dir_cache`, skipping unchanged files by fingerprint, and batching FTS5 writes.
        index_batch_sidecar_subtitles(
            db,
            chunk,
            dir_cache,
            pending_subtitle_updates,
            subtitle_stats,
        );
        if dir_cache.len() >= DIR_ARTWORK_CACHE_LIMIT {
            dir_cache.clear();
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
        let nfo_meta = nfo::find_and_parse_nfo_in_root(path, Some(root), file_name, is_extra);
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

async fn drain_bounded_thumb_jobs_tracked<F, Fut>(
    jobs: Vec<PendingEnrichJob>,
    mut batch_guard: BatchPendingGuard,
    worker_count: usize,
    channel_capacity: usize,
    work: F,
) where
    F: Fn(PendingEnrichJob) -> Fut + Send + Sync + 'static,
    Fut: std::future::Future<Output = ()> + Send + 'static,
{
    if jobs.is_empty() {
        return;
    }
    let worker_total = worker_count.clamp(1, jobs.len());
    let (tx, rx) =
        tokio::sync::mpsc::channel::<(PendingEnrichJob, PendingGuard)>(channel_capacity.max(1));
    let shared_rx = Arc::new(tokio::sync::Mutex::new(rx));
    let work = Arc::new(work);

    let mut workers = Vec::with_capacity(worker_total);
    for _ in 0..worker_total {
        let rx_c = shared_rx.clone();
        let work_c = work.clone();
        workers.push(tokio::spawn(async move {
            loop {
                let next = {
                    let mut guard = rx_c.lock().await;
                    guard.recv().await
                };
                let Some((job, _pending_guard)) = next else {
                    break;
                };
                work_c(job).await;
            }
        }));
    }

    for job in jobs {
        let item_guard = batch_guard.take_one();
        if tx.send((job, item_guard)).await.is_err() {
            break;
        }
    }
    drop(tx);

    for handle in workers {
        let _ = handle.await;
    }
}

async fn enrich_single_job(
    db: LibraryDb,
    job: PendingEnrichJob,
    thumb_cache_dir: PathBuf,
    sem: Arc<Semaphore>,
) {
    let Ok(_permit) = sem.acquire_owned().await else {
        return;
    };
    let probe_target = job.backing_path.as_deref().unwrap_or(&job.path);
    let probe = probe_media_info(probe_target).await;
    let effective_duration = if job.clip_end_sec > job.clip_start_sec {
        Some(job.clip_end_sec - job.clip_start_sec)
    } else if job.clip_start_sec > 0.0 {
        probe
            .duration_sec
            .map(|d| (d - job.clip_start_sec).max(0.0))
            .filter(|&d| d > 0.5)
    } else {
        probe.duration_sec
    };
    let mut thumb = if job.needs_thumb {
        generate_thumbnail_with_duration_async(
            probe_target,
            &thumb_cache_dir,
            probe.duration_sec,
            probe.is_hdr,
        )
        .await
    } else {
        None
    };
    // Extract embedded album art (`attached_pic` stream index) for FLAC/MP3/M4A/MKV when no local poster exists!
    if thumb.is_none()
        && job.existing_art_path.is_none()
        && let Some(pic_idx) = probe.attached_pic_stream_index
    {
        thumb = extract_embedded_cover_async(probe_target, &thumb_cache_dir, pic_idx).await;
    }
    let art_for_accent: Option<PathBuf> = job
        .existing_art_path
        .clone()
        .or_else(|| thumb.as_deref().map(PathBuf::from));
    let accent = match art_for_accent {
        Some(ref ap) => extract_image_accent_hex(ap).await,
        None => None,
    };
    let mp = job.path.to_string_lossy().to_string();
    if thumb.is_some()
        || effective_duration.is_some()
        || !probe.badges.is_empty()
        || accent.is_some()
    {
        let _ = tokio::task::spawn_blocking(move || {
            db.update_probed_metadata(
                &mp,
                thumb.as_deref(),
                effective_duration,
                &probe.badges,
                accent.as_deref(),
            )
        })
        .await;
    } else {
        let _ = tokio::task::spawn_blocking(move || db.mark_enrichment_done(&mp)).await;
    }
}

/// Spawns a bounded background worker pool for thumbnail + ffprobe metadata + embedded cover + ambient color enrichment
/// (O(1) spawned tasks via bounded `mpsc` backpressure, max 2 concurrent FFmpeg/ffprobe jobs globally via
/// `thumb_semaphore()`, atomic `.tmp` rename, duration-proportional seek, and leak-free live pending counter).
pub fn spawn_background_thumbnails(
    db: LibraryDb,
    mut jobs: Vec<PendingEnrichJob>,
    thumb_cache_dir: PathBuf,
) {
    if jobs.is_empty() {
        return;
    }
    if jobs.len() > MAX_PENDING_ENRICH_JOBS {
        jobs.truncate(MAX_PENDING_ENRICH_JOBS);
    }
    let batch_guard = BatchPendingGuard::new(jobs.len());
    tokio::spawn(async move {
        let dir_c = thumb_cache_dir.clone();
        let _ = tokio::task::spawn_blocking(move || std::fs::create_dir_all(&dir_c)).await;
        let sem = thumb_semaphore();
        drain_bounded_thumb_jobs_tracked(
            jobs,
            batch_guard,
            THUMB_WORKER_CONCURRENCY,
            THUMB_CHANNEL_CAPACITY,
            move |job| enrich_single_job(db.clone(), job, thumb_cache_dir.clone(), sem.clone()),
        )
        .await;
    });
}

#[derive(Default)]
struct ProbedMedia {
    duration_sec: Option<f64>,
    badges: Vec<String>,
    attached_pic_stream_index: Option<u32>,
    is_hdr: bool,
    has_audio: bool,
}

async fn probe_media_info(media_path: &Path) -> ProbedMedia {
    let input_arg = ffmpeg_input_arg(media_path);
    let mut cmd = TokioCommand::new("ffprobe");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .args([
            "-v",
            "error",
            "-show_entries",
            "format=duration:stream=index,codec_type,codec_name,width,height,pix_fmt,color_transfer,bits_per_raw_sample,sample_rate,profile:stream_disposition=attached_pic:stream_side_data",
            "-of",
            "json",
            &input_arg,
        ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[media_path], &[]).await;
    let Ok(Ok(out)) = tokio::time::timeout(Duration::from_secs(3), cmd.output()).await else {
        return ProbedMedia::default();
    };
    if !out.status.success() {
        return ProbedMedia::default();
    }
    let Ok(json) = serde_json::from_slice::<serde_json::Value>(&out.stdout) else {
        return ProbedMedia::default();
    };

    let mut info = ProbedMedia::default();
    if let Some(d) = json
        .get("format")
        .and_then(|f| f.get("duration"))
        .and_then(|v| v.as_str())
        .and_then(|s| s.parse::<f64>().ok())
        && d.is_finite()
        && d > 0.5
    {
        info.duration_sec = Some(d);
    }

    let mut push_badge = |b: &str| {
        if !info.badges.iter().any(|x| x.eq_ignore_ascii_case(b)) {
            info.badges.push(b.to_string());
        }
    };

    if let Some(streams) = json.get("streams").and_then(|s| s.as_array()) {
        for s in streams {
            let ctype = s.get("codec_type").and_then(|v| v.as_str()).unwrap_or("");
            let cname = s
                .get("codec_name")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .to_ascii_lowercase();
            let attached_pic = s
                .get("disposition")
                .and_then(|d| d.get("attached_pic"))
                .and_then(|v| v.as_i64())
                .unwrap_or(0)
                != 0;
            if attached_pic && info.attached_pic_stream_index.is_none() {
                info.attached_pic_stream_index =
                    s.get("index").and_then(|v| v.as_u64()).map(|n| n as u32);
            }
            if ctype == "video" && !attached_pic {
                let w = s.get("width").and_then(|v| v.as_u64()).unwrap_or(0);
                let h = s.get("height").and_then(|v| v.as_u64()).unwrap_or(0);
                if w >= 7200 || h >= 4000 {
                    push_badge("8K");
                } else if w >= 3600 || h >= 2000 {
                    push_badge("4K");
                } else if w >= 1800 || h >= 1000 {
                    push_badge("1080P");
                } else if w >= 1200 || h >= 700 {
                    push_badge("720P");
                }

                match cname.as_str() {
                    "hevc" | "h265" => push_badge("HEVC"),
                    "av1" => push_badge("AV1"),
                    "vp9" => push_badge("VP9"),
                    "h264" => push_badge("AVC"),
                    _ => {}
                }

                let pix = s
                    .get("pix_fmt")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_ascii_lowercase();
                let bits = s
                    .get("bits_per_raw_sample")
                    .and_then(|v| v.as_str())
                    .unwrap_or("");
                if pix.contains("12le")
                    || pix.contains("12be")
                    || pix.contains("p012")
                    || bits == "12"
                {
                    push_badge("12-bit");
                } else if pix.contains("10le")
                    || pix.contains("10be")
                    || pix.contains("p010")
                    || bits == "10"
                {
                    push_badge("10-bit");
                }

                let ct = s
                    .get("color_transfer")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_ascii_lowercase();
                if ct == "smpte2084" {
                    info.is_hdr = true;
                    push_badge("HDR");
                } else if ct == "arib-std-b67" {
                    info.is_hdr = true;
                    push_badge("HLG");
                }
                // Inspect true stream side_data_list for Dolby Vision RPU & HDR10+ dynamic metadata!
                if let Some(side_data) = s.get("side_data_list").and_then(|v| v.as_array()) {
                    for sd in side_data {
                        let sd_type = sd
                            .get("side_data_type")
                            .and_then(|v| v.as_str())
                            .unwrap_or("")
                            .to_ascii_lowercase();
                        if sd_type.contains("dovi") || sd_type.contains("dolby vision") {
                            info.is_hdr = true;
                            push_badge("DV");
                        } else if sd_type.contains("2094-40") || sd_type.contains("hdr10+") {
                            info.is_hdr = true;
                            push_badge("HDR10+");
                        }
                    }
                }
            } else if ctype == "audio" {
                info.has_audio = true;
                let profile = s
                    .get("profile")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_ascii_lowercase();
                let sample_rate = s
                    .get("sample_rate")
                    .and_then(|v| v.as_str())
                    .and_then(|v| v.parse::<u32>().ok())
                    .unwrap_or(0);
                let bits_raw = s
                    .get("bits_per_raw_sample")
                    .and_then(|v| v.as_str())
                    .and_then(|v| v.parse::<u32>().ok())
                    .unwrap_or(0);
                let is_lossless_codec = matches!(
                    cname.as_str(),
                    "flac"
                        | "alac"
                        | "ape"
                        | "wavpack"
                        | "dsd_lsbf"
                        | "dsd_msbf"
                        | "dsd_lsbf_planar"
                        | "dsd_msbf_planar"
                ) || cname.starts_with("pcm_");
                // JAS Hi-Res Audio standard: lossless stream with sample_rate > 48 kHz OR bit depth >= 24-bit
                if is_lossless_codec
                    && (sample_rate > 48_000 || bits_raw >= 24 || cname.starts_with("dsd_"))
                {
                    push_badge("Hi-Res");
                }
                match cname.as_str() {
                    "flac" => push_badge("FLAC"),
                    "opus" => push_badge("Opus"),
                    "aac" => push_badge("AAC"),
                    "truehd" => {
                        if profile.contains("atmos") {
                            push_badge("Atmos");
                        } else {
                            push_badge("TrueHD");
                        }
                    }
                    "eac3" if profile.contains("atmos") => push_badge("Atmos"),
                    "dts" => {
                        if profile.contains("ma") || profile.contains("hd") {
                            push_badge("DTS-HD");
                        } else {
                            push_badge("DTS");
                        }
                    }
                    _ => {}
                }
            }
        }
    }
    info
}

async fn run_ffmpeg_thumb(
    media_path: &Path,
    out: &Path,
    seek_sec: Option<&str>,
    width: u32,
    smart_scene: bool,
    is_hdr: bool,
) -> bool {
    run_ffmpeg_thumb_inner(media_path, out, seek_sec, width, smart_scene, is_hdr, false).await
}

async fn run_ffmpeg_thumb_fast(
    media_path: &Path,
    out: &Path,
    seek_sec: Option<&str>,
    width: u32,
    is_hdr: bool,
) -> bool {
    run_ffmpeg_thumb_inner(media_path, out, seek_sec, width, false, is_hdr, true).await
}

async fn run_ffmpeg_thumb_inner(
    media_path: &Path,
    out: &Path,
    seek_sec: Option<&str>,
    width: u32,
    smart_scene: bool,
    is_hdr: bool,
    prefer_cpu_hdr: bool,
) -> bool {
    let run_once = |vf: String| {
        let mp = media_path.to_path_buf();
        let out_p = out.to_path_buf();
        let ss_opt = seek_sec.map(str::to_string);
        async move {
            let seq = TMP_FILE_SEQ.fetch_add(1, Ordering::Relaxed);
            let tmp = out_p.with_extension(format!("tmp.{}.{seq}.jpg", std::process::id()));
            let input_arg = ffmpeg_input_arg(&mp);
            let mut cmd = TokioCommand::new("ffmpeg");
            cmd.kill_on_drop(true)
                .stdin(Stdio::null())
                .stdout(Stdio::null())
                .stderr(Stdio::null())
                .args(["-y", "-hide_banner", "-loglevel", "error"]);
            if let Some(ss) = ss_opt.as_deref() {
                cmd.args(["-ss", ss]);
            }
            cmd.args([
                "-i",
                &input_arg,
                "-frames:v",
                "1",
                "-vf",
                &vf,
                "-color_range",
                "pc",
                "-q:v",
                "3",
                &tmp.to_string_lossy(),
            ]);

            let timeout_secs = if smart_scene { 8 } else { 6 };
            if let Some(out_dir) = out_p.parent() {
                crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[mp.as_path()], &[out_dir])
                    .await;
            } else {
                crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[mp.as_path()], &[]).await;
            }
            let status_ok = matches!(
                tokio::time::timeout(Duration::from_secs(timeout_secs), cmd.status()).await,
                Ok(Ok(st)) if st.success()
            );
            tokio::task::spawn_blocking(move || {
                let valid = status_ok
                    && tmp.is_file()
                    && tmp.metadata().map(|m| m.len() > 256).unwrap_or(false);
                if valid {
                    if std::fs::rename(&tmp, &out_p).is_ok() {
                        return true;
                    }
                    let _ = std::fs::remove_file(&tmp);
                    return out_p.is_file()
                        && out_p.metadata().map(|m| m.len() > 256).unwrap_or(false);
                }
                let _ = std::fs::remove_file(&tmp);
                false
            })
            .await
            .unwrap_or(false)
        }
    };

    let thumb_prefix = if smart_scene { "thumbnail=n=18," } else { "" };
    if is_hdr {
        if !prefer_cpu_hdr {
            // Modern FFmpeg n9.1 libplacebo spline + perceptual gamut tone-mapping (matches mpv 1:1, zero washed-out PQ gray!)
            let vf_placebo = format!(
                "{thumb_prefix}libplacebo=w={width}:h=-2:tonemapping=spline:gamut_mode=perceptual:colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=full,format=yuv420p"
            );
            if run_once(vf_placebo).await {
                return true;
            }
        }
        // Linearize PQ/HLG before spatial downscaling (TM-05), then downscale in linear float
        // before mobius tonemap for fast, ringing-free CPU HDR fallback.
        let vf_cpu_tm = cpu_hdr_tonemap_vf(thumb_prefix, width);
        if run_once(vf_cpu_tm).await {
            return true;
        }
    }

    let scale_flags = if prefer_cpu_hdr && width <= 320 {
        "bilinear"
    } else {
        "lanczos"
    };
    let vf_sdr =
        format!("{thumb_prefix}scale={width}:-2:flags={scale_flags}:out_range=pc,format=yuv420p");
    run_once(vf_sdr).await
}

/// Builds the CPU HDR tonemap fallback video filter graph.
/// Linearizes PQ/HLG input (`zscale=t=linear:npl=100,format=gbrpf32le`) STRICTLY BEFORE
/// spatial downscaling (`scale=...`) to prevent nonlinear PQ downscale ringing (TM-05),
/// while still downscaling in linear float before `tonemap=mobius`.
fn cpu_hdr_tonemap_vf(thumb_prefix: &str, width: u32) -> String {
    format!(
        "{thumb_prefix}zscale=t=linear:npl=100,format=gbrpf32le,scale={width}:-2:flags=bilinear,zscale=p=bt709,tonemap=tonemap=mobius:desat=0,zscale=t=bt709:m=bt709:r=pc,format=yuv420p"
    )
}

fn barcode_hdr_fps_vf(rate: f64, w: usize, h: usize) -> String {
    format!(
        "fps={rate:.6},zscale=t=linear:npl=100,format=gbrpf32le,scale={w}:{h}:flags=fast_bilinear,zscale=p=bt709,tonemap=tonemap=mobius:desat=0,zscale=t=bt709:m=bt709:r=pc,format=rgb24"
    )
}

fn barcode_hdr_concat_filter_complex(n: usize, w: usize, h: usize) -> String {
    let mut fc = String::with_capacity(n * 120 + 256);
    for i in 0..n {
        fc.push_str(&format!(
            "[{i}:v]trim=end_frame=1,setpts=PTS-STARTPTS,zscale=t=linear:npl=100,format=gbrpf32le,scale={w}:{h}:flags=fast_bilinear[v{i}];"
        ));
    }
    for i in 0..n {
        fc.push_str(&format!("[v{i}]"));
    }
    fc.push_str(&format!(
        "concat=n={n}:v=1:a=0,zscale=p=bt709,tonemap=tonemap=mobius:desat=0,zscale=t=bt709:m=bt709:r=pc,format=rgb24[out]"
    ));
    fc
}

/// Computes mean sRGB relative luminance (0.0..1.0) of a decoded small thumbnail in-process.
/// Returns None when decoding is unavailable (callers treat unknown luma as acceptable).
async fn image_mean_luma_async(img_path: &Path) -> Option<f64> {
    let p = img_path.to_path_buf();
    let rgb =
        tokio::task::spawn_blocking(move || imgdecode::decode_image_to_small_rgb24(&p, 32, 18))
            .await
            .ok()??;
    if rgb.is_empty() {
        return None;
    }
    let mut sum = 0.0f64;
    let mut n = 0.0f64;
    for px in rgb.as_chunks::<3>().0 {
        sum += (0.2126 * px[0] as f64 + 0.7152 * px[1] as f64 + 0.0722 * px[2] as f64) / 255.0;
        n += 1.0;
    }
    if n > 0.0 { Some(sum / n) } else { None }
}

/// Pure-black leader/transition frames have mean sRGB luma around 0.0..0.015 (letterbox ~0.02).
const PURE_BLACK_MEAN_LUMA: f64 = 0.032;

fn is_pure_black_luma(luma: Option<f64>) -> bool {
    luma.map(|l| l < PURE_BLACK_MEAN_LUMA).unwrap_or(false)
}

/// Captures a crisp 1280px HD cinema still frame at `timestamp_sec` (or smart scene-selected midpoint if < 0).
/// Used both for 1-click "设为封面剧照" inside the player and for Cinema Ticket still artwork!
pub async fn capture_still_frame_async(
    media_path: &Path,
    timestamp_sec: f64,
    cache_dir: &Path,
    prefix: &str,
) -> Option<String> {
    let mp_check = media_path.to_path_buf();
    let cd_check = cache_dir.to_path_buf();
    let ext = media_path
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    if NON_THUMB_EXTS.contains(&ext.as_str()) {
        return None;
    }
    let safe_ts = if timestamp_sec.is_finite() && timestamp_sec >= 0.0 {
        timestamp_sec.clamp(0.0, 604_800.0)
    } else {
        -1.0
    };
    let mut h: u64 = 14695981039346656037;
    for b in media_path.to_string_lossy().as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(1099511628211);
    }
    let ts_bucket = if safe_ts >= 0.0 {
        (safe_ts * 10.0).round() as u64
    } else {
        0
    };
    let out = cache_dir.join(format!("{prefix}_{h:016x}_{ts_bucket}.jpg"));
    let out_check = out.clone();
    let (exists_media, cached_hit) = tokio::task::spawn_blocking(move || {
        if !mp_check.is_file() {
            return (false, false);
        }
        let _ = std::fs::create_dir_all(&cd_check);
        let hit =
            out_check.is_file() && out_check.metadata().map(|m| m.len() > 512).unwrap_or(false);
        (true, hit)
    })
    .await
    .unwrap_or((false, false));
    if !exists_media {
        return None;
    }
    if cached_hit {
        return Some(out.to_string_lossy().to_string());
    }
    let _permit = preview_semaphore().acquire_owned().await.ok()?;
    let probe = probe_media_info(media_path).await;
    let target = if safe_ts >= 0.5 {
        safe_ts
    } else {
        match probe.duration_sec {
            Some(d) if d >= 120.0 => (d * 0.18).clamp(20.0, 360.0),
            Some(d) if d >= 15.0 => (d * 0.22).clamp(3.0, 25.0),
            Some(d) if d > 2.0 => d * 0.3,
            _ => 3.0,
        }
    };
    let smart = safe_ts < 0.5;
    if smart {
        // Auto-selected stills (Hero poster fallback, smart cover) skip pure-black leader/fade frames.
        // Explicit timestamps (safe_ts >= 0.5) below are always honored verbatim.
        let dur = probe.duration_sec.unwrap_or(60.0).max(4.0);
        let frac_candidates = [0.18f64, 0.28, 0.38, 0.50, 0.62];
        let mut last_ok = false;
        for (attempt, frac) in frac_candidates.iter().enumerate() {
            let cand = (dur * frac).clamp(0.5, (dur - 0.5).max(0.5));
            let ss = format!("{cand:.2}");
            let ok = run_ffmpeg_thumb(media_path, &out, Some(&ss), 1280, true, probe.is_hdr).await
                || run_ffmpeg_thumb(media_path, &out, Some(&ss), 1280, false, probe.is_hdr).await;
            if ok {
                last_ok = true;
                let luma = image_mean_luma_async(&out).await;
                if !is_pure_black_luma(luma) || attempt + 1 == frac_candidates.len() {
                    return Some(out.to_string_lossy().to_string());
                }
            }
        }
        if last_ok {
            return Some(out.to_string_lossy().to_string());
        }
    }
    let ss = format!("{target:.2}");
    if run_ffmpeg_thumb(media_path, &out, Some(&ss), 1280, smart, probe.is_hdr).await {
        return Some(out.to_string_lossy().to_string());
    }
    if smart && run_ffmpeg_thumb(media_path, &out, Some(&ss), 1280, false, probe.is_hdr).await {
        return Some(out.to_string_lossy().to_string());
    }
    if run_ffmpeg_thumb(media_path, &out, Some("3"), 1280, false, probe.is_hdr).await {
        return Some(out.to_string_lossy().to_string());
    }
    None
}

/// Extracts dominant ambient accent hex color from an image file (re-exported for custom stills).
pub async fn extract_still_accent_hex(img_path: &Path) -> Option<String> {
    extract_image_accent_hex(img_path).await
}

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ForgeFrameCandidate {
    pub index: usize,
    pub timestamp_sec: f64,
    pub image_path: String,
    pub accent_hex: String,
}

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct TicketAudioClip {
    pub audio_path: String,
    pub timestamp_sec: f64,
    pub clip_duration_sec: f64,
    pub waveform: Vec<f32>,
}

fn splitmix64_unit(mut x: u64) -> f64 {
    x = x.wrapping_add(0x9e3779b97f4a7c15);
    let mut z = x;
    z = (z ^ (z >> 30)).wrapping_mul(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)).wrapping_mul(0x94d049bb133111eb);
    z ^= z >> 31;
    // Map top 53 bits uniformly into [0.0, 1.0)
    ((z >> 11) as f64) / ((1u64 << 53) as f64)
}

/// Extracts `count` (default 10) HDR-tone-mapped cinematic frame candidates across a video
/// for the Reverse-1999-style Ticket Forging Gacha Ceremony & Visual Timeline Filmstrip.
/// Pass `seed == 0` for fast cached evenly-spaced draw, or a non-zero `seed` for a fresh
/// randomized strata gacha re-draw!
pub async fn extract_forge_frames_async(
    media_path: &Path,
    count: usize,
    seed: u64,
    cache_dir: &Path,
) -> (f64, Vec<ForgeFrameCandidate>) {
    let safe_count = count.clamp(1, 16);
    let ext = media_path
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    if NON_THUMB_EXTS.contains(&ext.as_str()) || !is_regular_file_async(media_path).await {
        return (0.0, Vec::new());
    }

    let forge_dir = cache_dir.join("forge");
    let fd_c = forge_dir.clone();
    let _ = tokio::task::spawn_blocking(move || std::fs::create_dir_all(&fd_c)).await;

    let probe = probe_media_info(media_path).await;
    let duration = probe.duration_sec.unwrap_or(60.0).max(4.0);
    let is_hdr = probe.is_hdr;

    let mut h: u64 = 14695981039346656037;
    for b in media_path.to_string_lossy().as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(1099511628211);
    }

    // Spread frames across 7%..92% of film duration, skipping pure black intro/end credits.
    // When `seed != 0`, jitter each stratum randomly so "重新抽取 10 帧" yields brand-new moments!
    let start_frac = 0.06;
    let end_frac = 0.93;
    let span = end_frac - start_frac;
    let stratum = span / (safe_count as f64);
    let mut timestamps = Vec::with_capacity(safe_count);
    for i in 0..safe_count {
        let t_norm = if seed != 0 {
            let u = splitmix64_unit(
                h ^ seed.wrapping_mul(0x517cc1b727220a95)
                    ^ ((i as u64) + 1).wrapping_mul(0x9e3779b97f4a7c15),
            );
            start_frac + (i as f64) * stratum + (0.12 + 0.76 * u) * stratum
        } else if safe_count <= 1 {
            0.35
        } else {
            0.07 + (0.92 - 0.07) * (i as f64 / (safe_count - 1) as f64)
        };
        let ts = (duration * t_norm).clamp(0.5, (duration - 0.5).max(0.5));
        // Stratum bounds [lo, hi] for pure-black re-rolls, keeping cards distinct across the film
        let str_lo_norm = start_frac + (i as f64) * stratum;
        let str_hi_norm = start_frac + ((i as f64) + 1.0) * stratum;
        let lo = (duration * str_lo_norm).clamp(0.5, (duration - 0.5).max(0.5));
        let hi = (duration * str_hi_norm).clamp(0.5, (duration - 0.5).max(0.5));
        timestamps.push((i, ts, lo, hi));
    }

    let seed_tag: u32 = if seed == 0 {
        0
    } else {
        ((seed ^ (seed >> 32)) as u32) & 0xffff
    };

    // Extract concurrently bounded by process-global semaphore (4 permits across all callers)
    let sem = forge_semaphore();
    let mut handles = Vec::with_capacity(safe_count);
    for (idx, ts, lo, hi) in timestamps {
        let sem_c = sem.clone();
        let mp = media_path.to_path_buf();
        let out = if seed == 0 {
            forge_dir.join(format!("gacha_{h:016x}_{idx:02}.jpg"))
        } else {
            forge_dir.join(format!("gacha_{h:016x}_s{seed_tag:04x}_{idx:02}.jpg"))
        };
        handles.push(tokio::spawn(async move {
            let _permit = sem_c.acquire_owned().await.ok()?;
            let out_check = out.clone();
            let cached = tokio::task::spawn_blocking(move || {
                out_check.is_file() && out_check.metadata().map(|m| m.len() > 512).unwrap_or(false)
            })
            .await
            .unwrap_or(false);
            let mut cur_ts = ts;
            let ok = if cached {
                true
            } else {
                let ss = format!("{cur_ts:.2}");
                run_ffmpeg_thumb_fast(&mp, &out, Some(&ss), 720, is_hdr).await
            };
            if !ok {
                return None;
            }
            // Skip pure-black frames by re-rolling inside this card's stratum (bounded, never drops the card)
            let mut luma = image_mean_luma_async(&out).await;
            for attempt in 1..=5u64 {
                if !is_pure_black_luma(luma) {
                    break;
                }
                // Attempts 1..2 stay inside this card's stratum; 3..5 widen across the whole film body
                // so cards whose stratum falls entirely inside a long black leader can still escape.
                let (search_lo, search_hi) = if attempt <= 2 {
                    (lo, hi)
                } else {
                    (
                        (duration * start_frac).max(0.5),
                        (duration * end_frac)
                            .min((duration - 0.5).max(0.5))
                            .max(1.0),
                    )
                };
                let span = (search_hi - search_lo).max(0.1);
                let u = splitmix64_unit(
                    h ^ seed.wrapping_mul(0x517cc1b727220a95)
                        ^ (attempt.wrapping_mul(0x9e3779b97f4a7c15) ^ ((idx as u64) << 20)),
                );
                let cand_ts = (search_lo + (0.12 + 0.76 * u) * span).clamp(search_lo, search_hi);
                let ss = format!("{cand_ts:.2}");
                if run_ffmpeg_thumb_fast(&mp, &out, Some(&ss), 720, is_hdr).await {
                    cur_ts = cand_ts;
                    luma = image_mean_luma_async(&out).await;
                } else {
                    break;
                }
            }
            let accent = extract_image_accent_hex(&out)
                .await
                .unwrap_or_else(|| "#d4a853".to_string());
            Some(ForgeFrameCandidate {
                index: idx,
                timestamp_sec: cur_ts,
                image_path: out.to_string_lossy().to_string(),
                accent_hex: accent,
            })
        }));
    }

    let mut out_frames = Vec::with_capacity(safe_count);
    for jh in handles {
        if let Ok(Some(f)) = jh.await {
            out_frames.push(f);
        }
    }
    out_frames.sort_by_key(|f| f.index);

    // Keep forge cache bounded (max 120 MiB / 180 frames)
    let fd_prune = forge_dir.clone();
    let _ = tokio::task::spawn_blocking(move || {
        prune_scrub_cache_dir(&fd_prune, 120 * 1024 * 1024, 180)
    })
    .await;

    (duration, out_frames)
}

/// Fast single-frame preview for the Visual Custom Frame Scrubber (zero blind timestamp guessing).
pub async fn extract_custom_frame_async(
    media_path: &Path,
    timestamp_sec: f64,
    cache_dir: &Path,
) -> Option<(String, String)> {
    let forge_dir = cache_dir.join("forge");
    let img =
        capture_still_frame_async(media_path, timestamp_sec.max(0.0), &forge_dir, "custom").await?;
    let accent = extract_image_accent_hex(Path::new(&img))
        .await
        .unwrap_or_else(|| "#d4a853".to_string());
    Some((img, accent))
}

fn compute_waveform_bins_from_s16le(pcm_bytes: &[u8], bins: usize) -> Vec<f32> {
    let n_bins = bins.clamp(16, 256);
    if pcm_bytes.len() < 4 {
        return vec![0.25; n_bins];
    }
    let samples: Vec<f32> = pcm_bytes
        .as_chunks::<2>()
        .0
        .iter()
        .map(|&b| i16::from_le_bytes(b) as f32 / 32768.0)
        .collect();
    if samples.is_empty() {
        return vec![0.25; n_bins];
    }
    let mut rms = Vec::with_capacity(n_bins);
    let mut peak = 0.001_f32;
    for i in 0..n_bins {
        let s0 = (i * samples.len()) / n_bins;
        let s1 = (((i + 1) * samples.len()) / n_bins)
            .max(s0 + 1)
            .min(samples.len());
        let mut sum_sq = 0.0_f64;
        for &v in &samples[s0..s1] {
            sum_sq += (v as f64) * (v as f64);
        }
        let val = (sum_sq / ((s1 - s0).max(1) as f64)).sqrt() as f32;
        if val > peak {
            peak = val;
        }
        rms.push(val);
    }
    // Gentle perceptual dynamic compression (gamma 0.65) so quiet dialogue & swells both read cleanly
    rms.into_iter()
        .map(|v| (v / peak).clamp(0.0, 1.0).powf(0.65))
        .collect()
}

/// Extracts a 120-bin normalized RMS amplitude envelope (0.0..1.0) directly from an already-cached
/// audio clip file when no `.wf` sidecar is present.
async fn extract_audio_waveform_bins(audio_path: &Path, bins: usize) -> Vec<f32> {
    let n_bins = bins.clamp(16, 256);
    let input_arg = ffmpeg_input_arg(audio_path);
    let mut cmd = TokioCommand::new("ffmpeg");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .args([
            "-hide_banner",
            "-loglevel",
            "error",
            "-i",
            &input_arg,
            "-ac",
            "1",
            "-ar",
            "4000",
            "-f",
            "s16le",
            "pipe:1",
        ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[audio_path], &[]).await;
    let Ok(Ok(out)) = tokio::time::timeout(Duration::from_secs(6), cmd.output()).await else {
        return vec![0.25; n_bins];
    };
    if !out.status.success() || out.stdout.len() < 4 {
        return vec![0.25; n_bins];
    }
    compute_waveform_bins_from_s16le(&out.stdout, n_bins)
}

/// Extracts a 5–30s fade-in/fade-out audio highlight clip (Opus .ogg with AAC .m4a fallback)
/// from a film at either the ticket's scene timestamp or a fresh random highlight moment,
/// plus its genuine 120-point RMS waveform envelope in ONE SINGLE `ffmpeg` pass with atomic rename!
pub async fn extract_ticket_audio_clip_async(
    media_path: &Path,
    timestamp_sec: f64,
    random_mode: bool,
    duration_sec: f64,
    cache_dir: &Path,
) -> Result<TicketAudioClip, String> {
    if !is_regular_file_async(media_path).await {
        return Err("影片原文件不存在或已移动".to_string());
    }
    let probe = probe_media_info(media_path).await;
    if !probe.has_audio {
        return Err("该影片未检测到可播放的音轨".to_string());
    }
    let total_dur = probe.duration_sec.unwrap_or(60.0).max(2.0);
    let clip_dur = if duration_sec.is_finite() {
        duration_sec.clamp(5.0, 30.0)
    } else {
        20.0
    }
    .min((total_dur - 0.5).max(1.5));

    let max_start = (total_dur - clip_dur - 0.5).max(0.0);
    let start_ts = if random_mode || !timestamp_sec.is_finite() || timestamp_sec < 0.0 {
        let mut rb = [0u8; 8];
        if getrandom::fill(&mut rb).is_err() {
            let ns = chrono::Local::now().timestamp_nanos_opt().unwrap_or(42) as u64;
            rb = ns.to_le_bytes();
        }
        let u = splitmix64_unit(u64::from_le_bytes(rb));
        if total_dur > clip_dur + 4.0 {
            let lo = (total_dur * 0.10).min(max_start);
            let hi = (total_dur * 0.84).min(max_start).max(lo);
            lo + (hi - lo) * u
        } else {
            (max_start * u).clamp(0.0, max_start)
        }
    } else {
        timestamp_sec.clamp(0.0, max_start)
    };

    let audio_dir = cache_dir.join("ticket_audio");
    let ad_c = audio_dir.clone();
    let _ = tokio::task::spawn_blocking(move || std::fs::create_dir_all(&ad_c)).await;

    let mut h: u64 = 14695981039346656037;
    for b in media_path.to_string_lossy().as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(1099511628211);
    }
    let bucket = (start_ts * 2.0).round() as u64;
    let ogg_path = audio_dir.join(format!("clip_{h:016x}_{bucket}.ogg"));
    let m4a_path = audio_dir.join(format!("clip_{h:016x}_{bucket}.m4a"));

    let cached_path = {
        let o1 = ogg_path.clone();
        let o2 = m4a_path.clone();
        tokio::task::spawn_blocking(move || {
            if o1.is_file() && o1.metadata().map(|m| m.len() > 256).unwrap_or(false) {
                Some(o1)
            } else if o2.is_file() && o2.metadata().map(|m| m.len() > 256).unwrap_or(false) {
                Some(o2)
            } else {
                None
            }
        })
        .await
        .ok()
        .flatten()
    };

    let (final_path, waveform) = if let Some(p) = cached_path {
        let wf_path = p.with_extension("wf.json");
        let cached_wf: Option<Vec<f32>> = tokio::task::spawn_blocking(move || {
            std::fs::read_to_string(&wf_path)
                .ok()
                .and_then(|s| serde_json::from_str::<Vec<f32>>(&s).ok())
                .filter(|v| v.len() == 120)
        })
        .await
        .ok()
        .flatten();
        let wf = match cached_wf {
            Some(v) => v,
            None => extract_audio_waveform_bins(&p, 120).await,
        };
        (p, wf)
    } else {
        let input_arg = ffmpeg_input_arg(media_path);
        let ss = format!("{start_ts:.2}");
        let dur_s = format!("{clip_dur:.2}");
        let fade_in = (clip_dur * 0.15).min(0.6);
        let fade_out_dur = (clip_dur * 0.2).min(1.1);
        let fade_out_st = (clip_dur - fade_out_dur).max(0.0);
        let fc = format!(
            "[0:a:0]afade=t=in:st=0:d={fade_in:.2},afade=t=out:st={fade_out_st:.2}:d={fade_out_dur:.2},asplit=2[aenc][apcm]"
        );

        let run_single_pass =
            |final_p: PathBuf, codec: &'static str, muxer: &'static str, ext: &'static str| {
                let mp = media_path.to_path_buf();
                let ad = audio_dir.clone();
                let input_arg_c = input_arg.clone();
                let ss_c = ss.clone();
                let dur_c = dur_s.clone();
                let fc_c = fc.clone();
                async move {
                    let seq = TMP_FILE_SEQ.fetch_add(1, Ordering::Relaxed);
                    let tmp_p =
                        final_p.with_extension(format!("{ext}.tmp.{}.{seq}", std::process::id()));
                    let mut cmd = TokioCommand::new("ffmpeg");
                    cmd.kill_on_drop(true)
                        .stdin(Stdio::null())
                        .stderr(Stdio::null())
                        .args([
                            "-y",
                            "-hide_banner",
                            "-loglevel",
                            "error",
                            "-ss",
                            &ss_c,
                            "-i",
                            &input_arg_c,
                            "-t",
                            &dur_c,
                            "-filter_complex",
                            &fc_c,
                            "-map",
                            "[aenc]",
                            "-vn",
                            "-sn",
                            "-dn",
                            "-ac",
                            "2",
                            "-ar",
                            "48000",
                            "-c:a",
                            codec,
                            "-b:a",
                            "128k",
                            "-f",
                            muxer,
                        ])
                        .arg(&tmp_p)
                        .args([
                            "-map", "[apcm]", "-vn", "-sn", "-dn", "-ac", "1", "-ar", "4000", "-f",
                            "s16le", "pipe:1",
                        ]);
                    crate::sandbox::configure_ffmpeg_landlock(
                        &mut cmd,
                        &[mp.as_path()],
                        &[ad.as_path()],
                    )
                    .await;
                    let out_res = tokio::time::timeout(Duration::from_secs(12), cmd.output()).await;
                    let Ok(Ok(out)) = out_res else {
                        let _ = tokio::fs::remove_file(&tmp_p).await;
                        return None;
                    };
                    let ok_bytes = out.status.success()
                        && tokio::fs::metadata(&tmp_p)
                            .await
                            .map(|m| m.len() > 256)
                            .unwrap_or(false);
                    if !ok_bytes {
                        let _ = tokio::fs::remove_file(&tmp_p).await;
                        return None;
                    }
                    let wf = compute_waveform_bins_from_s16le(&out.stdout, 120);
                    let final_c = final_p.clone();
                    let wf_c = wf.clone();
                    let renamed = tokio::task::spawn_blocking(move || {
                        if std::fs::rename(&tmp_p, &final_c).is_ok() {
                            let wf_path = final_c.with_extension("wf.json");
                            if let Ok(js) = serde_json::to_string(&wf_c) {
                                let _ = std::fs::write(&wf_path, js);
                            }
                            true
                        } else {
                            let _ = std::fs::remove_file(&tmp_p);
                            false
                        }
                    })
                    .await
                    .unwrap_or(false);
                    if renamed { Some((final_p, wf)) } else { None }
                }
            };

        if let Some(pair) = run_single_pass(ogg_path, "libopus", "ogg", "ogg").await {
            pair
        } else if let Some(pair) = run_single_pass(m4a_path, "aac", "mp4", "m4a").await {
            pair
        } else {
            return Err("音频片段提取失败，请检查 ffmpeg 编解码支持".to_string());
        }
    };

    // Keep audio cache bounded (max 40 MiB / 64 files including .wf.json sidecars)
    let ad_prune = audio_dir.clone();
    tokio::task::spawn_blocking(move || {
        let _ = prune_scrub_cache_dir(&ad_prune, 40 * 1024 * 1024, 64);
    });

    Ok(TicketAudioClip {
        audio_path: final_path.to_string_lossy().to_string(),
        timestamp_sec: start_ts,
        clip_duration_sec: clip_dur,
        waveform,
    })
}

/// Deduplicated background enrichment for a directly-opened local media file (without requiring a full folder scan!).
/// Extracts HD cinema still frame + ffprobe codecs/badges/duration + ambient accent color so Hero, Continue Watching,
/// Poster Wall, and Cinema Tickets immediately display crisp movie artwork instead of blank gradients!
pub fn spawn_single_media_enrichment(
    db: LibraryDb,
    media_path: PathBuf,
    thumb_cache_dir: PathBuf,
) -> bool {
    let key = media_path.to_string_lossy().to_string();
    if key.is_empty() {
        return false;
    }
    {
        let mut set = inflight_single_enrich()
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if !set.insert(key.clone()) {
            return false;
        }
    }
    let ext = media_path
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    let needs_thumb = !NON_THUMB_EXTS.contains(&ext.as_str());
    PENDING_THUMBS.fetch_add(1, Ordering::AcqRel);

    tokio::spawn(async move {
        let _pending_guard = PendingGuard;
        struct InflightGuard(String);
        impl Drop for InflightGuard {
            fn drop(&mut self) {
                let mut set = inflight_single_enrich()
                    .lock()
                    .unwrap_or_else(|e| e.into_inner());
                set.remove(&self.0);
            }
        }
        let _inflight = InflightGuard(key.clone());

        if !is_regular_file_async(&media_path).await {
            return;
        }
        let _ = tokio::fs::create_dir_all(&thumb_cache_dir).await;
        let Ok(_permit) = thumb_semaphore().acquire_owned().await else {
            return;
        };
        let probe = probe_media_info(&media_path).await;
        let mut thumb = if needs_thumb {
            generate_thumbnail_with_duration_async(
                &media_path,
                &thumb_cache_dir,
                probe.duration_sec,
                probe.is_hdr,
            )
            .await
        } else {
            None
        };
        if thumb.is_none()
            && let Some(pic_idx) = probe.attached_pic_stream_index
        {
            thumb = extract_embedded_cover_async(&media_path, &thumb_cache_dir, pic_idx).await;
        }
        let accent = match thumb.as_deref() {
            Some(tp) => extract_image_accent_hex(Path::new(tp)).await,
            None => None,
        };
        let db_sub = db.clone();
        let mp_sub = media_path.clone();
        let _ = subtitles::index_media_subtitles_async(&db_sub, &mp_sub, false).await;

        if thumb.is_some()
            || probe.duration_sec.is_some()
            || !probe.badges.is_empty()
            || accent.is_some()
        {
            let _ = tokio::task::spawn_blocking(move || {
                db.update_probed_metadata(
                    &key,
                    thumb.as_deref(),
                    probe.duration_sec,
                    &probe.badges,
                    accent.as_deref(),
                )
            })
            .await;
        } else {
            let _ = tokio::task::spawn_blocking(move || db.mark_enrichment_done(&key)).await;
        }
    });
    true
}

async fn generate_thumbnail_with_duration_async(
    media_path: &Path,
    cache_dir: &Path,
    duration_sec: Option<f64>,
    is_hdr: bool,
) -> Option<String> {
    let out = thumb_cache_path(media_path, cache_dir);
    if tokio::fs::metadata(&out)
        .await
        .map(|m| m.is_file() && m.len() > 256)
        .unwrap_or(false)
    {
        return Some(out.to_string_lossy().to_string());
    }
    // Duration-proportional seek + smart scene-selection picks a crisp 1280px HD cinema still (avoiding logos/black fades!)
    let target_sec = match duration_sec {
        Some(d) if d >= 120.0 => (d * 0.15).clamp(20.0, 320.0),
        Some(d) if d >= 20.0 => (d * 0.18).clamp(4.0, 22.0),
        Some(d) if d > 2.0 => (d * 0.25).max(1.0),
        _ => 3.0,
    };
    let ss = format!("{target_sec:.1}");
    if run_ffmpeg_thumb(media_path, &out, Some(&ss), 1280, true, is_hdr).await {
        return Some(out.to_string_lossy().to_string());
    }
    if run_ffmpeg_thumb(media_path, &out, Some(&ss), 1280, false, is_hdr).await {
        return Some(out.to_string_lossy().to_string());
    }
    if target_sec > 3.5 && run_ffmpeg_thumb(media_path, &out, Some("3"), 1280, false, is_hdr).await
    {
        return Some(out.to_string_lossy().to_string());
    }
    if run_ffmpeg_thumb(media_path, &out, None, 1280, false, is_hdr).await {
        return Some(out.to_string_lossy().to_string());
    }
    None
}

/// LRU disk cap for `thumbs/scrub/` preview frames (prevents unbounded growth over time).
pub fn prune_scrub_cache_dir(scrub_dir: &Path, max_bytes: u64, max_files: usize) -> usize {
    if !scrub_dir.is_dir() {
        return 0;
    }
    let mut entries: Vec<(PathBuf, u64, std::time::SystemTime)> = Vec::new();
    let mut total_bytes = 0u64;
    if let Ok(rd) = std::fs::read_dir(scrub_dir) {
        for ent in rd.flatten() {
            let p = ent.path();
            if p.is_file()
                && let Ok(meta) = ent.metadata()
            {
                let len = meta.len();
                let mtime = meta.modified().unwrap_or(std::time::UNIX_EPOCH);
                total_bytes = total_bytes.saturating_add(len);
                entries.push((p, len, mtime));
            }
        }
    }
    if entries.len() <= max_files && total_bytes <= max_bytes {
        return 0;
    }
    // Oldest first
    entries.sort_by_key(|(_, _, mt)| *mt);
    let mut removed = 0usize;
    let mut remaining_files = entries.len();
    for (p, len, _) in entries {
        if remaining_files <= max_files && total_bytes <= max_bytes {
            break;
        }
        if std::fs::remove_file(&p).is_ok() {
            removed += 1;
            remaining_files = remaining_files.saturating_sub(1);
            total_bytes = total_bytes.saturating_sub(len);
        }
    }
    removed
}

/// Fast on-demand scrubber frame preview (cached by 2-second bucket in `cache_dir/scrub/` with throttled LRU cap).
/// Uses fast CPU scale (skipping Vulkan `libplacebo` cold-init) and cached HDR probe to keep hover previews instant!
pub async fn generate_scrubber_frame_async(
    media_path: &Path,
    timestamp_sec: f64,
    cache_dir: &Path,
) -> Option<String> {
    let safe_ts = if timestamp_sec.is_finite() {
        timestamp_sec.clamp(0.0, 604_800.0)
    } else {
        0.0
    };
    let bucket = ((safe_ts / 2.0).round() as u64).saturating_mul(2);
    let mut h: u64 = 14695981039346656037;
    for b in media_path.to_string_lossy().as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(1099511628211);
    }
    let scrub_dir = cache_dir.join("scrub");
    let out = scrub_dir.join(format!("scrub_{h:016x}_{bucket}.jpg"));
    let mp_c = media_path.to_path_buf();
    let sd_c = scrub_dir.clone();
    let out_c = out.clone();
    let (exists_media, cached_hit) = tokio::task::spawn_blocking(move || {
        if !mp_c.is_file() {
            return (false, false);
        }
        let _ = std::fs::create_dir_all(&sd_c);
        let hit = out_c.is_file() && out_c.metadata().map(|m| m.len() > 256).unwrap_or(false);
        (true, hit)
    })
    .await
    .unwrap_or((false, false));
    if !exists_media {
        return None;
    }
    if cached_hit {
        return Some(out.to_string_lossy().to_string());
    }
    let _permit = preview_semaphore().acquire_owned().await.ok()?;
    let ss = format!("{bucket}");
    let (_, is_hdr) = probe_duration_and_hdr_cached(media_path).await;
    // Fast CPU scale for tiny 240px hover thumbs (avoids 1.5s Vulkan libplacebo cold-init!)
    if run_ffmpeg_thumb_fast(media_path, &out, Some(&ss), 240, is_hdr).await {
        // Throttle directory pruning to at most once every 60 seconds, off-critical-path on spawn_blocking!
        let now_sec = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let last = LAST_SCRUB_PRUNE_EPOCH.load(Ordering::Relaxed);
        if now_sec.saturating_sub(last) >= 60
            && LAST_SCRUB_PRUNE_EPOCH
                .compare_exchange(last, now_sec, Ordering::AcqRel, Ordering::Relaxed)
                .is_ok()
        {
            let sd_prune = scrub_dir.clone();
            tokio::task::spawn_blocking(move || {
                let _ = prune_scrub_cache_dir(&sd_prune, 100 * 1024 * 1024, 300);
            });
        }
        return Some(out.to_string_lossy().to_string());
    }
    None
}

async fn probe_duration_and_hdr_cached(media_path: &Path) -> (f64, bool) {
    {
        let guard = probe_hdr_cache().lock().unwrap_or_else(|e| e.into_inner());
        if let Some(&pair) = guard.get(media_path) {
            return pair;
        }
    }
    let res = probe_duration_and_hdr(media_path).await;
    {
        let mut guard = probe_hdr_cache().lock().unwrap_or_else(|e| e.into_inner());
        if guard.len() >= 64 {
            guard.clear();
        }
        guard.insert(media_path.to_path_buf(), res);
    }
    res
}

async fn probe_duration_and_hdr(media_path: &Path) -> (f64, bool) {
    let input_arg = ffmpeg_input_arg(media_path);
    let mut cmd = TokioCommand::new("ffprobe");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .args([
            "-v",
            "error",
            "-select_streams",
            "v:0",
            "-show_entries",
            "format=duration:stream=color_transfer:stream_side_data",
            "-of",
            "json",
            &input_arg,
        ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[media_path], &[]).await;
    let Ok(Ok(out)) = tokio::time::timeout(Duration::from_secs(3), cmd.output()).await else {
        return (12.0, false);
    };
    if !out.status.success() {
        return (12.0, false);
    }
    let Ok(json) = serde_json::from_slice::<serde_json::Value>(&out.stdout) else {
        return (12.0, false);
    };
    let mut dur = 12.0f64;
    let mut is_hdr = false;
    if let Some(d) = json
        .get("format")
        .and_then(|f| f.get("duration"))
        .and_then(|v| v.as_str())
        .and_then(|s| s.parse::<f64>().ok())
        && d.is_finite()
        && d > 0.5
    {
        dur = d;
    }
    if let Some(streams) = json.get("streams").and_then(|v| v.as_array()) {
        for s in streams {
            let ct = s
                .get("color_transfer")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .to_ascii_lowercase();
            if ct == "smpte2084" || ct == "arib-std-b67" {
                is_hdr = true;
            }
            if let Some(side_data) = s.get("side_data_list").and_then(|v| v.as_array()) {
                for sd in side_data {
                    let sd_type = sd
                        .get("side_data_type")
                        .and_then(|v| v.as_str())
                        .unwrap_or("")
                        .to_ascii_lowercase();
                    if sd_type.contains("dovi")
                        || sd_type.contains("dolby vision")
                        || sd_type.contains("2094-40")
                        || sd_type.contains("hdr10+")
                    {
                        is_hdr = true;
                    }
                }
            }
        }
    }
    (dur, is_hdr)
}

fn srgb_u8_to_linear(v: u8) -> f64 {
    let s = (v as f64) / 255.0;
    if s <= 0.04045 {
        s / 12.92
    } else {
        ((s + 0.055) / 1.055).powf(2.4)
    }
}

fn linear_to_srgb_u8(l: f64) -> u8 {
    let c = l.clamp(0.0, 1.0);
    let s = if c <= 0.0031308 {
        c * 12.92
    } else {
        1.055 * c.powf(1.0 / 2.4) - 0.055
    };
    (s * 255.0).round().clamp(0.0, 255.0) as u8
}

fn lin_srgb_to_oklab(r: f64, g: f64, b: f64) -> (f64, f64, f64) {
    let l = (0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b)
        .max(0.0)
        .cbrt();
    let m = (0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b)
        .max(0.0)
        .cbrt();
    let s = (0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b)
        .max(0.0)
        .cbrt();
    (
        0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
        1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
        0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s,
    )
}

fn oklab_to_srgb_hex(l_ok: f64, a: f64, b: f64) -> String {
    let l_ = l_ok + 0.3963377774 * a + 0.2158037573 * b;
    let m_ = l_ok - 0.1055613458 * a - 0.0638541728 * b;
    let s_ = l_ok - 0.0894841775 * a - 1.2914855480 * b;
    let l = l_ * l_ * l_;
    let m = m_ * m_ * m_;
    let s = s_ * s_ * s_;
    let r = 4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s;
    let g = -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s;
    let bl = -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s;
    format!(
        "#{:02x}{:02x}{:02x}",
        linear_to_srgb_u8(r),
        linear_to_srgb_u8(g),
        linear_to_srgb_u8(bl)
    )
}

/// Perceptual Oklab/Oklch hue-bucketed dominant color extractor:
/// - Clusters chromatic pixels into 24 Oklch hue bins (15 deg each) so complementary scenes
///   (e.g. cyan + warm amber) NEVER average out into muddy gray!
/// - When `ambient_guardrails` is true (poster/backdrop glow), constrains Oklch L & C to a refined
///   darkroom ambient range; when false (Movie Barcode), preserves faithful scene color.
fn dominant_rgb_hex(rgb: &[u8]) -> Option<String> {
    dominant_oklch_hex(rgb, false)
}

fn dominant_oklch_hex(rgb: &[u8], ambient_guardrails: bool) -> Option<String> {
    if rgb.len() < 3 {
        return None;
    }
    const BINS: usize = 24;
    let mut bin_w = [0.0f64; BINS];
    let mut bin_l = [0.0f64; BINS];
    let mut bin_a = [0.0f64; BINS];
    let mut bin_b = [0.0f64; BINS];

    let mut total_l = 0.0f64;
    let mut total_a = 0.0f64;
    let mut total_b = 0.0f64;
    let mut count = 0.0f64;

    for px in rgb.as_chunks::<3>().0 {
        let lr = srgb_u8_to_linear(px[0]);
        let lg = srgb_u8_to_linear(px[1]);
        let lb = srgb_u8_to_linear(px[2]);
        let (l, a, b) = lin_srgb_to_oklab(lr, lg, lb);
        total_l += l;
        total_a += a;
        total_b += b;
        count += 1.0;

        let c = (a * a + b * b).sqrt();
        if c >= 0.035 {
            let mut hue = b.atan2(a);
            if hue < 0.0 {
                hue += std::f64::consts::TAU;
            }
            let idx = ((hue / std::f64::consts::TAU) * (BINS as f64)).floor() as usize % BINS;
            // Weight mid-to-bright vivid hues while avoiding blown highlights & crushed blacks
            let l_factor = (1.0 - (l - 0.56).abs() * 1.4).clamp(0.15, 1.0);
            let w = (c * c) * l_factor;
            bin_w[idx] += w;
            bin_l[idx] += l * w;
            bin_a[idx] += a * w;
            bin_b[idx] += b * w;
        }
    }
    if count <= 0.0 {
        return None;
    }

    let (best_idx, best_w) = bin_w
        .iter()
        .enumerate()
        .max_by(|a, b| a.1.partial_cmp(b.1).unwrap_or(std::cmp::Ordering::Equal))
        .map(|(i, &w)| (i, w))
        .unwrap_or((0, 0.0));

    let (mut l_out, mut a_out, mut b_out) = if best_w > 1e-4 {
        (
            bin_l[best_idx] / best_w,
            bin_a[best_idx] / best_w,
            bin_b[best_idx] / best_w,
        )
    } else {
        (total_l / count, total_a / count, total_b / count)
    };

    if ambient_guardrails {
        let c = (a_out * a_out + b_out * b_out).sqrt();
        if c > 0.015 {
            let target_c = c.clamp(0.055, 0.145);
            let scale = target_c / c;
            a_out *= scale;
            b_out *= scale;
            l_out = l_out.clamp(0.42, 0.64);
        } else {
            l_out = l_out.clamp(0.32, 0.50);
        }
    }

    Some(oklab_to_srgb_hex(l_out, a_out, b_out))
}

pub(crate) fn rgb_u8_to_oklab(r: u8, g: u8, b: u8) -> (f64, f64, f64) {
    lin_srgb_to_oklab(
        srgb_u8_to_linear(r),
        srgb_u8_to_linear(g),
        srgb_u8_to_linear(b),
    )
}

pub(crate) fn oklab_to_srgb_hex_pub(l_ok: f64, a: f64, b: f64) -> String {
    oklab_to_srgb_hex(l_ok, a, b)
}

pub(crate) fn hex_to_oklab_pub(hex: &str) -> (f64, f64, f64) {
    hex_to_oklab(hex)
}

/// Helper: convert hex "#rrggbb" -> Oklab (L, a, b)
fn hex_to_oklab(hex: &str) -> (f64, f64, f64) {
    let h = hex.trim_start_matches('#');
    if h.len() < 6 {
        return (0.25, 0.0, 0.0);
    }
    let sr = u8::from_str_radix(&h[0..2], 16).unwrap_or(30) as f64 / 255.0;
    let sg = u8::from_str_radix(&h[2..4], 16).unwrap_or(41) as f64 / 255.0;
    let sb = u8::from_str_radix(&h[4..6], 16).unwrap_or(59) as f64 / 255.0;
    let to_lin = |c: f64| {
        if c <= 0.04045 {
            c / 12.92
        } else {
            ((c + 0.055) / 1.055).powf(2.4)
        }
    };
    let (r, g, b) = (to_lin(sr), to_lin(sg), to_lin(sb));
    let l = (0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b).cbrt();
    let m = (0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b).cbrt();
    let s = (0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b).cbrt();
    (
        0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
        1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
        0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s,
    )
}

async fn barcode_single_pass_fps(
    media_path: &Path,
    dur: f64,
    slices: usize,
    is_hdr: bool,
    use_hwaccel: bool,
) -> Option<Vec<String>> {
    let (w, h) = if is_hdr {
        (32usize, 18usize)
    } else {
        (16usize, 9usize)
    };
    let frame_bytes = w * h * 3;
    let safe_dur = dur.max(0.5);
    let rate = (slices as f64) / safe_dur;
    let vf = if is_hdr {
        barcode_hdr_fps_vf(rate, w, h)
    } else {
        format!("fps={rate:.6},scale={w}:{h}:flags=area")
    };
    let input_arg = ffmpeg_input_arg(media_path);
    let mut cmd = TokioCommand::new("ffmpeg");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .args(["-hide_banner", "-loglevel", "error"]);
    if use_hwaccel {
        cmd.args(["-hwaccel", "auto"]);
    }
    let frames_s = slices.to_string();
    cmd.args([
        "-i",
        &input_arg,
        "-vf",
        &vf,
        "-frames:v",
        &frames_s,
        "-f",
        "rawvideo",
        "-pix_fmt",
        "rgb24",
        "pipe:1",
    ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[media_path], &[]).await;
    let out = tokio::time::timeout(Duration::from_secs(12), cmd.output())
        .await
        .ok()?
        .ok()?;
    if !out.status.success() || out.stdout.len() < frame_bytes {
        return None;
    }
    let colors: Vec<String> = out
        .stdout
        .chunks_exact(frame_bytes)
        .filter_map(dominant_rgb_hex)
        .collect();
    if colors.is_empty() {
        None
    } else {
        Some(colors)
    }
}

async fn barcode_batch_seeks(
    media_path: &Path,
    timestamps: &[f64],
    is_hdr: bool,
) -> Option<Vec<String>> {
    if timestamps.is_empty() {
        return None;
    }
    let (w, h) = if is_hdr {
        (32usize, 18usize)
    } else {
        (16usize, 9usize)
    };
    let frame_bytes = w * h * 3;
    let input_arg = ffmpeg_input_arg(media_path);
    let mut cmd = TokioCommand::new("ffmpeg");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .args(["-hide_banner", "-loglevel", "error"]);

    for &ts in timestamps {
        let ts_s = format!("{ts:.2}");
        cmd.args([
            "-skip_frame",
            "nokey",
            "-ss",
            &ts_s,
            "-noaccurate_seek",
            "-i",
            &input_arg,
        ]);
    }
    let n = timestamps.len();
    let fc = if is_hdr {
        barcode_hdr_concat_filter_complex(n, w, h)
    } else {
        let mut s = String::with_capacity(n * 64 + 128);
        for i in 0..n {
            s.push_str(&format!(
                "[{i}:v]trim=end_frame=1,setpts=PTS-STARTPTS,scale={w}:{h}:flags=fast_bilinear[v{i}];"
            ));
        }
        for i in 0..n {
            s.push_str(&format!("[v{i}]"));
        }
        s.push_str(&format!("concat=n={n}:v=1:a=0,format=rgb24[out]"));
        s
    };
    cmd.args([
        "-filter_complex",
        &fc,
        "-map",
        "[out]",
        "-fps_mode",
        "passthrough",
        "-f",
        "rawvideo",
        "-pix_fmt",
        "rgb24",
        "pipe:1",
    ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[media_path], &[]).await;
    let out = tokio::time::timeout(Duration::from_secs(12), cmd.output())
        .await
        .ok()?
        .ok()?;
    if !out.status.success() || out.stdout.len() < frame_bytes {
        return None;
    }
    let colors: Vec<String> = out
        .stdout
        .chunks_exact(frame_bytes)
        .filter_map(dominant_rgb_hex)
        .collect();
    if colors.is_empty() {
        None
    } else {
        Some(colors)
    }
}

fn resample_barcode_slices(raw: Vec<String>, target: usize) -> Vec<String> {
    if raw.is_empty() || target == 0 {
        return Vec::new();
    }
    if raw.len() == target {
        return raw;
    }
    let n = raw.len();
    (0..target)
        .map(|i| {
            let idx = if target <= 1 {
                0
            } else {
                ((i * (n - 1)) + (target - 1) / 2) / (target - 1)
            };
            raw[idx.min(n - 1)].clone()
        })
        .collect()
}

/// Extracts a TRUE full-duration **96-slice** HD Movie Barcode in <1–2s (down from 23.5s / 33 subprocesses!):
/// - Short/medium media (`<= 90s`): SINGLE `ffmpeg` pass with `fps=96/dur` outputting raw RGB24 to stdout.
/// - Feature-length media (`> 90s`): 3 parallel batched multi-input `ffmpeg` keyframe-seek jobs (32 seeks each = 96 slices).
pub async fn extract_real_movie_barcode_async(media_path: &Path) -> Vec<String> {
    if !is_regular_file_async(media_path).await {
        return Vec::new();
    }
    const SLICES: usize = 96;

    let (dur, is_hdr) = probe_duration_and_hdr_cached(media_path).await;

    // Fast path 1: single-pass `fps` decode for clips <= 90s (1 subprocess total!)
    if dur <= 90.0 {
        let _permit = match barcode_semaphore().acquire_owned().await {
            Ok(p) => p,
            Err(_) => return Vec::new(),
        };
        if let Some(cols) = barcode_single_pass_fps(media_path, dur, SLICES, is_hdr, true).await {
            return resample_barcode_slices(cols, SLICES);
        }
        if let Some(cols) = barcode_single_pass_fps(media_path, dur, SLICES, is_hdr, false).await {
            return resample_barcode_slices(cols, SLICES);
        }
    }

    // Fast path 2: 3 parallel batched multi-input keyframe seeks (32 seeks × 3 batches = 96 real slices!)
    let timestamps: Vec<f64> = (0..SLICES)
        .map(|i| {
            let ratio = 0.02 + 0.96 * (i as f64) / ((SLICES - 1) as f64);
            (dur * ratio).max(0.0)
        })
        .collect();
    let sem = barcode_semaphore();
    let mut batch_tasks = Vec::with_capacity(3);
    for chunk in timestamps.chunks(32) {
        let p = media_path.to_path_buf();
        let ts_vec = chunk.to_vec();
        let sem_c = sem.clone();
        batch_tasks.push(tokio::spawn(async move {
            let _permit = sem_c.acquire_owned().await.ok()?;
            barcode_batch_seeks(&p, &ts_vec, is_hdr).await
        }));
    }
    let mut merged: Vec<String> = Vec::with_capacity(SLICES);
    for task in batch_tasks {
        if let Ok(Some(part)) = task.await {
            merged.extend(part);
        }
    }
    if merged.len() >= 16 {
        return resample_barcode_slices(merged, SLICES);
    }

    // Last-resort fallback for exotic containers: single-pass CPU decode
    if let Some(cols) = barcode_single_pass_fps(media_path, dur, SLICES, is_hdr, false).await {
        return resample_barcode_slices(cols, SLICES);
    }
    Vec::new()
}

async fn extract_embedded_cover_async(
    media_path: &Path,
    cache_dir: &Path,
    attached_pic_stream_index: u32,
) -> Option<String> {
    let out = thumb_cache_path(media_path, cache_dir);
    let out_check = out.clone();
    if tokio::task::spawn_blocking(move || {
        out_check.is_file() && out_check.metadata().map(|m| m.len() > 256).unwrap_or(false)
    })
    .await
    .unwrap_or(false)
    {
        return Some(out.to_string_lossy().to_string());
    }
    let seq = TMP_FILE_SEQ.fetch_add(1, Ordering::Relaxed);
    let tmp = out.with_extension(format!("cover.{}.{seq}.jpg", std::process::id()));
    let map_spec = format!("0:{attached_pic_stream_index}");
    let input_arg = ffmpeg_input_arg(media_path);
    let mut cmd = TokioCommand::new("ffmpeg");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .args([
            "-y",
            "-hide_banner",
            "-loglevel",
            "error",
            "-i",
            &input_arg,
            "-an",
            "-map",
            &map_spec,
            "-frames:v",
            "1",
            "-vf",
            "scale=512:-2:flags=lanczos:out_range=pc,format=yuv420p",
            "-color_range",
            "pc",
            "-q:v",
            "3",
            &tmp.to_string_lossy(),
        ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[media_path], &[cache_dir]).await;
    let status_ok = tokio::time::timeout(Duration::from_secs(4), cmd.status())
        .await
        .ok()
        .and_then(Result::ok)
        .map(|s| s.success())
        .unwrap_or(false);
    let out_ret = out.clone();
    let moved = tokio::task::spawn_blocking(move || {
        if status_ok
            && tmp.is_file()
            && tmp.metadata().map(|m| m.len() > 256).unwrap_or(false)
            && std::fs::rename(&tmp, &out).is_ok()
        {
            return true;
        }
        let _ = std::fs::remove_file(&tmp);
        false
    })
    .await
    .unwrap_or(false);
    if moved {
        return Some(out_ret.to_string_lossy().to_string());
    }
    None
}

/// Extracts ambient Oklch accent color from a local image in <1 ms via ZERO-subprocess in-process
/// JPEG/PNG/WebP decoding (`imgdecode`), falling back to Landlocked `ffmpeg` only for exotic formats.
async fn extract_image_accent_hex(image_path: &Path) -> Option<String> {
    if !is_regular_file_async(image_path).await {
        return None;
    }
    let ip_c = image_path.to_path_buf();
    if let Ok(Some(rgb)) =
        tokio::task::spawn_blocking(move || imgdecode::decode_image_to_small_rgb24(&ip_c, 32, 18))
            .await
        && rgb.len() >= 3
    {
        return dominant_oklch_hex(&rgb, true);
    }
    let input_arg = ffmpeg_input_arg(image_path);
    let mut cmd = TokioCommand::new("ffmpeg");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .args([
            "-hide_banner",
            "-loglevel",
            "error",
            "-i",
            &input_arg,
            "-frames:v",
            "1",
            "-vf",
            "scale=16:9:flags=area",
            "-f",
            "rawvideo",
            "-pix_fmt",
            "rgb24",
            "pipe:1",
        ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[image_path], &[]).await;
    let out = tokio::time::timeout(Duration::from_secs(2), cmd.output())
        .await
        .ok()?
        .ok()?;
    if out.status.success() && out.stdout.len() >= 3 {
        return dominant_oklch_hex(&out.stdout, true);
    }
    None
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

fn is_extra_media_path(path: &Path, root: &Path, stem: &str) -> bool {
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

pub struct ParsedMeta {
    pub title: String,
    pub year: Option<i32>,
    pub season_episode: Option<String>,
    pub badges: Vec<String>,
}

/// Normalizes dotted codec tokens (`H.264` -> `H264`, `H.265` -> `H265`) without disturbing title dots.
fn normalize_dotted_codecs(stem: &str) -> String {
    let bytes = stem.as_bytes();
    let mut out = String::with_capacity(stem.len());
    let mut i = 0;
    while i < bytes.len() {
        let boundary_before = i == 0 || !bytes[i - 1].is_ascii_alphanumeric();
        if boundary_before && i + 5 <= bytes.len() {
            let slice5 = &bytes[i..i + 5];
            let boundary_after = i + 5 == bytes.len() || !bytes[i + 5].is_ascii_alphanumeric();
            if boundary_after && slice5.eq_ignore_ascii_case(b"h.264") {
                out.push_str("H264");
                i += 5;
                continue;
            }
            if boundary_after && slice5.eq_ignore_ascii_case(b"h.265") {
                out.push_str("H265");
                i += 5;
                continue;
            }
        }
        if let Some(ch) = stem[i..].chars().next() {
            out.push(ch);
            i += ch.len_utf8();
        } else {
            break;
        }
    }
    out
}

fn parse_anime_ep_number(tok: &str) -> Option<u32> {
    // Accepts 1..=3 ASCII digits optionally followed by version suffix like `01v2`
    let base = if let Some(v_pos) = tok.find(['v', 'V']) {
        let ver = &tok[v_pos + 1..];
        if ver.is_empty() || !ver.chars().all(|c| c.is_ascii_digit()) {
            return None;
        }
        &tok[..v_pos]
    } else {
        tok
    };
    if base.is_empty() || base.len() > 3 || !base.chars().all(|c| c.is_ascii_digit()) {
        return None;
    }
    let n: u32 = base.parse().ok()?;
    if (1..=999).contains(&n) {
        Some(n)
    } else {
        None
    }
}

fn parse_bracket_episode(inner: &str) -> Option<String> {
    let t = inner.trim();
    if t.is_empty() {
        return None;
    }
    let u = t.to_ascii_uppercase();
    if let Some(se) = parse_season_episode(&u) {
        return Some(se);
    }
    if let Some(n) = parse_anime_ep_number(&u) {
        return Some(format!("S01E{n:02}"));
    }
    if let Some(ep) = parse_ep_or_ova_token(&u) {
        return Some(ep);
    }
    if let Some(ep) = parse_cjk_episode_token(t) {
        return Some(ep);
    }
    None
}

fn parse_ep_or_ova_token(u: &str) -> Option<String> {
    if u == "OVA" || u == "OAD" {
        return Some("OVA".to_string());
    }
    if let Some(rest) = u.strip_prefix("OVA")
        && let Some(n) = parse_anime_ep_number(rest)
    {
        return Some(format!("OVA{n:02}"));
    }
    if let Some(rest) = u.strip_prefix("SP")
        && let Some(n) = parse_anime_ep_number(rest)
    {
        return Some(format!("SP{n:02}"));
    }
    if let Some(rest) = u.strip_prefix("EP")
        && let Some(n) = parse_anime_ep_number(rest)
    {
        return Some(format!("S01E{n:02}"));
    }
    if let Some(rest) = u.strip_prefix('E')
        && !rest.is_empty()
        && let Some(n) = parse_anime_ep_number(rest)
    {
        return Some(format!("S01E{n:02}"));
    }
    None
}

fn parse_cjk_episode_token(s: &str) -> Option<String> {
    let rest = s.strip_prefix('第')?;
    let digits_end = rest.bytes().take_while(|b| b.is_ascii_digit()).count();
    if digits_end == 0 || digits_end > 3 {
        return None;
    }
    let suffix = &rest[digits_end..];
    if suffix == "集" || suffix == "话" || suffix == "話" {
        let n: u32 = rest[..digits_end].parse().ok()?;
        if (1..=999).contains(&n) {
            return Some(format!("S01E{n:02}"));
        }
    }
    None
}

/// Strips leading fansub release group tags like `[VCB-Studio]`, `[H-Enc]`, `[SubsPlease]`,
/// `[EMBER]`, `【字幕组】`, while preserving content if stripping would leave an empty string.
fn strip_leading_fansub_groups(s: &str) -> &str {
    let mut cur = s.trim_start();
    loop {
        if cur.starts_with('[')
            && let Some(end) = cur.find(']')
        {
            let inner = &cur[1..end];
            let after = cur[end + 1..].trim_start();
            if !after.is_empty() && parse_bracket_episode(inner).is_none() {
                cur = after;
                continue;
            }
        }
        if cur.starts_with('【')
            && let Some(end) = cur.find('】')
        {
            let after = cur[end + '】'.len_utf8()..].trim_start();
            if !after.is_empty() {
                cur = after;
                continue;
            }
        }
        break;
    }
    cur
}

/// Finds an anime-style episode marker inside `body` (e.g. `[01]`, `[01v2]`, ` - 01`, `[OVA]`,
/// `第01集`, `第01话`) and returns `(cut_byte_offset, normalized_season_episode)`.
fn find_inline_anime_episode(body: &str) -> Option<(usize, String)> {
    let mut best: Option<(usize, String)> = None;
    let mut consider = |pos: usize, ep: String| {
        if pos == 0 {
            return;
        }
        if best.as_ref().is_none_or(|(bp, _)| pos < *bp) {
            best = Some((pos, ep));
        }
    };

    // 1. Bracketed anime episode: `[01]`, `[01v2]`, `[OVA]`, `[SP01]`, `[EP01]`
    let mut scan = 0;
    while let Some(rel_open) = body[scan..].find('[') {
        let open = scan + rel_open;
        if let Some(rel_close) = body[open + 1..].find(']') {
            let close = open + 1 + rel_close;
            let inner = &body[open + 1..close];
            if let Some(ep) = parse_bracket_episode(inner) {
                consider(open, ep);
                break;
            }
            scan = close + 1;
        } else {
            break;
        }
    }

    // 2. Dash-separated anime episode: ` - 01`, ` - 01v2`, ` - 12 (1080p)`, ` - EP01`, ` - OVA`
    let mut dscan = 0;
    while let Some(rel_dash) = body[dscan..].find(" - ") {
        let dash_pos = dscan + rel_dash;
        let after = body[dash_pos + 3..].trim_start();
        let tok_end = after
            .find(|c: char| c.is_whitespace() || matches!(c, '[' | ']' | '(' | ')' | '.' | '_'))
            .unwrap_or(after.len());
        let tok = &after[..tok_end];
        let u = tok.to_ascii_uppercase();
        if let Some(se) = parse_season_episode(&u) {
            consider(dash_pos, se);
            break;
        }
        if let Some(ep) = parse_ep_or_ova_token(&u) {
            consider(dash_pos, ep);
            break;
        }
        if tok.len() >= 2
            && let Some(n) = parse_anime_ep_number(&u)
        {
            consider(dash_pos, format!("S01E{n:02}"));
            break;
        }
        dscan = dash_pos + 3;
    }

    // 3. CJK episode: `第01集`, `第12话`, `第03話`
    let mut cscan = 0;
    while let Some(rel_di) = body[cscan..].find('第') {
        let pos = cscan + rel_di;
        let rest = &body[pos + '第'.len_utf8()..];
        let digits_end = rest.bytes().take_while(|b| b.is_ascii_digit()).count();
        if (1..=3).contains(&digits_end) {
            let after_digits = &rest[digits_end..];
            if (after_digits.starts_with('集')
                || after_digits.starts_with('话')
                || after_digits.starts_with('話'))
                && let Ok(n) = rest[..digits_end].parse::<u32>()
                && (1..=999).contains(&n)
            {
                consider(pos, format!("S01E{n:02}"));
                break;
            }
        }
        cscan = pos + '第'.len_utf8();
    }

    best
}

fn tokenize_for_metadata(input: &str) -> Vec<&str> {
    let mut tokens: Vec<&str> = Vec::new();
    for raw in input.split(['.', '_', ' ', '[', ']', '(', ')', '{', '}', '【', '】']) {
        let t = raw.trim_matches('-');
        if t.is_empty() {
            continue;
        }
        if t.contains('-') {
            let upper_whole = t.to_ascii_uppercase();
            if matches!(
                upper_whole.as_str(),
                "WEB-DL" | "BLU-RAY" | "DTS-HD" | "DTS-X" | "10-BIT" | "12-BIT"
            ) {
                tokens.push(t);
                continue;
            }
            let parts: Vec<&str> = t.split('-').filter(|s| !s.is_empty()).collect();
            let has_tech_part = parts.iter().any(|p| {
                let u = p.to_ascii_uppercase();
                is_tech_tag(&u)
                    || parse_season_episode(&u).is_some()
                    || parse_ep_or_ova_token(&u).is_some()
            });
            if has_tech_part {
                tokens.extend(parts);
            } else {
                tokens.push(t);
            }
        } else {
            tokens.push(t);
        }
    }
    tokens
}

/// Strip leading release group tags `[H-Enc]` and trailing technical parentheticals `(BDRip 1080p HEVC FLAC)`
/// for natural space-separated anime/BDRip filenames while keeping subtitles like `- Reply (かぐや＆彩葉 ver.) MV` intact!
fn clean_natural_title(stem: &str) -> Option<String> {
    // Only engage natural mode when stem already uses spaces (not dot-delimited scene releases like `A.B.C.2020.1080p`)
    if !stem.contains(' ') {
        return None;
    }
    let mut s = strip_leading_fansub_groups(stem).trim().to_string();
    // Strip trailing [CRC]/[Tech] or (Tech...) blocks ONLY if they contain tech tags or 8-hex CRC
    loop {
        let trimmed = s.trim_end();
        if trimmed.ends_with(']')
            && let Some(open) = trimmed.rfind('[')
        {
            let inner = &trimmed[open + 1..trimmed.len() - 1];
            let is_crc = inner.len() == 8 && inner.chars().all(|c| c.is_ascii_hexdigit());
            let has_tech = inner
                .split(|c: char| !c.is_alphanumeric() && c != '-')
                .any(|w| {
                    is_tech_tag(&w.to_ascii_uppercase())
                        || matches!(
                            w.to_ascii_uppercase().as_str(),
                            "FLAC" | "AAC" | "10BIT" | "MA10P" | "OPUS" | "VP9" | "AVC"
                        )
                });
            if is_crc || has_tech {
                s = trimmed[..open].trim_end().to_string();
                continue;
            }
        }
        if trimmed.ends_with(')')
            && let Some(open) = trimmed.rfind('(')
        {
            let inner = &trimmed[open + 1..trimmed.len() - 1];
            let has_tech = inner
                .split(|c: char| !c.is_alphanumeric() && c != '-')
                .any(|w| {
                    is_tech_tag(&w.to_ascii_uppercase())
                        || matches!(
                            w.to_ascii_uppercase().as_str(),
                            "FLAC" | "AAC" | "10BIT" | "MA10P" | "OPUS" | "VP9" | "AVC"
                        )
                });
            if has_tech {
                s = trimmed[..open].trim_end().to_string();
                continue;
            }
        }
        break;
    }
    let final_s = s.trim().to_string();
    if final_s.is_empty() {
        None
    } else {
        Some(final_s)
    }
}

/// Token-boundary-aware & anime/fansub-aware filename parser:
/// - Strips leading/trailing fansub tags (`[VCB-Studio]`, `[H-Enc]`, `[SubsPlease]`, `[EMBER]`)
/// - Recognizes anime episodes (`[01]`, `[01v2]`, `- 01`, `EP01`, `E01`, `第01集`, `第01话`, `OVA`, `SP01`)
///   as well as Western TV (`S01E01`, `S01E01E02`, `1x05`)
/// - Preserves intra-word hyphens (`WALL-E`, `Spider-Man`, `Spider-Verse`) and futuristic years
///   (`Blade Runner 2049`, `Cyberpunk 2077`) via dynamic `1900..=(current_year + 2)` bound
/// - Recognizes modern specs (`4K60`, `1080p60`, `OPUS`, `VP9`, `H.264`, `H.265`, `AVC`, `BDRemux`, `IMAX`, `AV1`, `FLAC`, `10-bit`, `HDR10`, `HDR10+`, `HLG`, `DV`)
pub fn parse_filename_metadata(stem: &str, ext: &str) -> ParsedMeta {
    let norm_full = normalize_dotted_codecs(stem);
    let all_tokens = tokenize_for_metadata(&norm_full);
    let upper_all: Vec<String> = all_tokens.iter().map(|t| t.to_ascii_uppercase()).collect();

    let mut badges: Vec<String> = Vec::new();
    let has_tok = |target: &str| upper_all.iter().any(|t| t == target);

    if has_tok("4320P") || has_tok("8K") || has_tok("8K60") {
        badges.push("8K".into());
    } else if has_tok("4K60") || has_tok("2160P60") {
        badges.push("4K60".into());
    } else if has_tok("2160P") || has_tok("4K") || has_tok("UHD") {
        badges.push("4K".into());
    } else if has_tok("1080P60") {
        badges.push("1080P60".into());
    } else if has_tok("1080P") {
        badges.push("1080P".into());
    } else if has_tok("720P") || has_tok("720P60") {
        badges.push("720P".into());
    }

    let is_dv = has_tok("DV")
        || has_tok("DOVI")
        || upper_all
            .windows(2)
            .any(|w| w[0] == "DOLBY" && w[1] == "VISION");
    if is_dv {
        badges.push("DV".into());
    }

    if has_tok("HDR10+") || has_tok("HDR10PLUS") {
        badges.push("HDR10+".into());
    } else if has_tok("HLG") {
        badges.push("HLG".into());
    } else if has_tok("HDR10") {
        badges.push("HDR10".into());
    } else if has_tok("HDR") {
        badges.push("HDR".into());
    }

    if has_tok("HEVC") || has_tok("H265") || has_tok("X265") {
        badges.push("HEVC".into());
    } else if has_tok("AV1") {
        badges.push("AV1".into());
    } else if has_tok("VP9") {
        badges.push("VP9".into());
    } else if has_tok("AVC") || has_tok("H264") || has_tok("X264") {
        badges.push("AVC".into());
    }

    if has_tok("12BIT") || has_tok("12-BIT") {
        badges.push("12-bit".into());
    } else if has_tok("10BIT") || has_tok("10-BIT") || has_tok("MA10P") || has_tok("HI10P") {
        badges.push("10-bit".into());
    }

    // Non-exclusive audio badges so multi-track releases keep all tags
    if has_tok("ATMOS") || has_tok("DDPA") {
        badges.push("Atmos".into());
    } else if has_tok("TRUEHD") {
        badges.push("TrueHD".into());
    }
    if has_tok("FLAC") {
        badges.push("FLAC".into());
    }
    if has_tok("OPUS") {
        badges.push("Opus".into());
    }
    if has_tok("DTS-HD") || has_tok("DTS-X") {
        badges.push("DTS-HD".into());
    } else if has_tok("DTS") {
        badges.push("DTS".into());
    }
    if has_tok("BDREMUX") {
        badges.push("BDRemux".into());
    } else if has_tok("REMUX") || ext == "iso" {
        badges.push("Remux".into());
    }
    if has_tok("IMAX") {
        badges.push("IMAX".into());
    }
    if matches!(ext, "dsf" | "dff") {
        badges.push("Hi-Res".into());
    } else if ext == "flac" {
        if !badges.iter().any(|b| b.eq_ignore_ascii_case("FLAC")) {
            badges.push("FLAC".into());
        }
    } else if matches!(ext, "alac" | "wav" | "ape" | "wv") {
        badges.push("Lossless".into());
    }

    // Strip leading fansub groups `[VCB-Studio]`, `[H-Enc]`, `[SubsPlease]`, `[EMBER]` before title extraction
    let stripped = strip_leading_fansub_groups(&norm_full);
    let mut season_episode: Option<String> = None;
    let body_slice = if let Some((ep_pos, ep_str)) = find_inline_anime_episode(stripped) {
        season_episode = Some(ep_str);
        stripped[..ep_pos]
            .trim_end_matches(|c: char| c.is_whitespace() || c == '-' || c == '_' || c == '.')
    } else {
        stripped
    };

    let tokens = tokenize_for_metadata(body_slice);
    let upper_tokens: Vec<String> = tokens.iter().map(|t| t.to_ascii_uppercase()).collect();
    let mut tech_cut = tokens.len();

    for (idx, u) in upper_tokens.iter().enumerate() {
        if season_episode.is_none()
            && let Some(ep) = parse_season_episode(u)
                .or_else(|| parse_ep_or_ova_token(u))
                .or_else(|| parse_cjk_episode_token(tokens[idx]))
        {
            season_episode = Some(ep);
            tech_cut = tech_cut.min(idx);
            continue;
        }
        if is_tech_tag(u) {
            tech_cut = tech_cut.min(idx);
        }
    }

    // Pick the LAST 4-digit release year token in `1..tech_cut` bounded by `1900..=(current_year + 2)`
    // so futuristic titles like `Blade Runner 2049` and `Cyberpunk 2077` are NEVER stripped!
    let max_release_year = chrono::Local::now().year() + 2;
    let mut year: Option<i32> = None;
    let mut cut_index = tech_cut;
    for (idx, u) in upper_tokens.iter().enumerate().take(tech_cut).skip(1) {
        if u.len() == 4
            && u.chars().all(|c| c.is_ascii_digit())
            && let Ok(y) = u.parse::<i32>()
            && (1900..=max_release_year).contains(&y)
        {
            year = Some(y);
            cut_index = idx;
        }
    }

    let title = if season_episode.is_none()
        && year.is_none()
        && tech_cut == tokens.len()
        && let Some(nat) = clean_natural_title(stripped)
    {
        nat
    } else if cut_index == 0 || tokens.is_empty() {
        clean_natural_title(stripped).unwrap_or_else(|| stripped.replace('.', " "))
    } else {
        tokens[..cut_index].join(" ")
    };

    ParsedMeta {
        title,
        year,
        season_episode,
        badges,
    }
}

fn is_tech_tag(u: &str) -> bool {
    matches!(
        u,
        "4320P"
            | "8K"
            | "8K60"
            | "2160P"
            | "2160P60"
            | "1080P"
            | "1080P60"
            | "720P"
            | "720P60"
            | "4K"
            | "4K60"
            | "4K120"
            | "UHD"
            | "60FPS"
            | "120FPS"
            | "REMUX"
            | "BDREMUX"
            | "IMAX"
            | "BLURAY"
            | "BLU-RAY"
            | "BDRIP"
            | "WEB"
            | "WEB-DL"
            | "WEBDL"
            | "WEBRIP"
            | "HDR"
            | "HDR10"
            | "HDR10+"
            | "HDR10PLUS"
            | "HLG"
            | "PQ"
            | "BT2020"
            | "DV"
            | "DOVI"
            | "DVDRIP"
            | "X264"
            | "X265"
            | "H264"
            | "H265"
            | "AVC"
            | "HEVC"
            | "AV1"
            | "VP9"
            | "10BIT"
            | "10-BIT"
            | "12BIT"
            | "12-BIT"
            | "MA10P"
            | "HI10P"
            | "FLAC"
            | "OPUS"
            | "AAC"
            | "AC3"
            | "EAC3"
            | "DDP"
            | "ATMOS"
            | "TRUEHD"
            | "DTS"
            | "DTS-HD"
            | "DTS-X"
            | "PROPER"
            | "REPACK"
    )
}

fn parse_season_episode(tok: &str) -> Option<String> {
    let bytes = tok.as_bytes();
    if bytes.len() >= 4
        && bytes[0] == b'S'
        && let Some(e_pos) = tok.find('E')
        && e_pos >= 2
        && e_pos + 1 < tok.len()
    {
        let s_part = &tok[1..e_pos];
        let rest = &tok[e_pos + 1..];
        let e_part = rest.split('E').next().unwrap_or("");
        let rest_valid = rest.split('E').all(|seg| {
            !seg.is_empty() && seg.len() <= 3 && seg.chars().all(|c| c.is_ascii_digit())
        });
        if s_part.len() <= 2
            && !e_part.is_empty()
            && s_part.chars().all(|c| c.is_ascii_digit())
            && rest_valid
        {
            let s: u32 = s_part.parse().ok()?;
            let e: u32 = e_part.parse().ok()?;
            return Some(format!("S{s:02}E{e:02}"));
        }
    }

    if let Some((s_part, e_part)) = tok.split_once('X')
        && !s_part.is_empty()
        && s_part.len() <= 2
        && !e_part.is_empty()
        && e_part.len() <= 3
        && s_part.chars().all(|c| c.is_ascii_digit())
        && e_part.chars().all(|c| c.is_ascii_digit())
    {
        let s: u32 = s_part.parse().ok()?;
        let e: u32 = e_part.parse().ok()?;
        // Reject common display aspect ratios (16x9, 4x3, 21x9, 16x10, 3x2, 5x4) and implausible seasons
        if matches!(
            (s, e),
            (16, 9) | (4, 3) | (21, 9) | (16, 10) | (3, 2) | (5, 4)
        ) || s == 0
            || s > 50
            || e == 0
        {
            return None;
        }
        return Some(format!("S{s:02}E{e:02}"));
    }
    None
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parser_preserves_embedded_title_years_and_multi_episodes() {
        let ww = parse_filename_metadata("Wonder.Woman.1984.2020.2160p.DV.mkv", "mkv");
        assert_eq!(ww.title, "Wonder Woman 1984");
        assert_eq!(ww.year, Some(2020));
        assert!(ww.badges.contains(&"4K".to_string()));
        assert!(ww.badges.contains(&"DV".to_string()));

        let br = parse_filename_metadata("Blade.Runner.2022.Black.Out.2017.1080p", "mkv");
        assert_eq!(br.title, "Blade Runner 2022 Black Out");
        assert_eq!(br.year, Some(2017));

        let od = parse_filename_metadata("2001.A.Space.Odyssey.1968.2160p.HDR10.Atmos", "mkv");
        assert_eq!(od.title, "2001 A Space Odyssey");
        assert_eq!(od.year, Some(1968));

        let adv = parse_filename_metadata("Adventure.Time.DVDRip", "mkv");
        assert_eq!(adv.title, "Adventure Time");
        assert!(!adv.badges.contains(&"DV".to_string()));

        let ep1 = parse_filename_metadata("Show.2020.S01E01E02.1080p.TrueHD", "mkv");
        assert_eq!(ep1.title, "Show");
        assert_eq!(ep1.year, Some(2020));
        assert_eq!(ep1.season_episode.as_deref(), Some("S01E01"));
        assert!(!ep1.badges.contains(&"Atmos".to_string()));

        let ep2 = parse_filename_metadata("Doctor.Who.1x05.720p", "mkv");
        assert_eq!(ep2.title, "Doctor Who");
        assert_eq!(ep2.season_episode.as_deref(), Some("S01E05"));

        // Intra-word hyphens preserved!
        let sm =
            parse_filename_metadata("Spider-Man.Across.the.Spider-Verse.2023.2160p.HDR", "mkv");
        assert_eq!(sm.title, "Spider-Man Across the Spider-Verse");
        assert_eq!(sm.year, Some(2023));

        let we = parse_filename_metadata("WALL-E.2008.1080p", "mkv");
        assert_eq!(we.title, "WALL-E");
        assert_eq!(we.year, Some(2008));

        // Natural anime BDRip subtitle preservation (hyphens, parens, ver.)
        let mv = parse_filename_metadata("Chou Kaguya-hime! - Reply (かぐや＆彩葉 ver.) MV", "mkv");
        assert_eq!(mv.title, "Chou Kaguya-hime! - Reply (かぐや＆彩葉 ver.) MV");

        let bdrip =
            parse_filename_metadata("[H-Enc] Chou Kaguya-hime! (BDRip 1080p HEVC FLAC)", "mkv");
        assert!(bdrip.badges.contains(&"1080P".to_string()));
        assert!(bdrip.badges.contains(&"HEVC".to_string()));
        assert!(bdrip.badges.contains(&"FLAC".to_string()));

        // Extra directory recognition
        let root = Path::new("/anime/[H-Enc] Chou Kaguya-hime! (BDRip 1080p HEVC FLAC)");
        assert!(!is_extra_media_path(
            &root.join("Chou Kaguya-hime!.mkv"),
            root,
            "Chou Kaguya-hime!"
        ));
        assert!(is_extra_media_path(
            &root.join("Extra/Menu.mkv"),
            root,
            "Menu"
        ));
    }

    #[test]
    fn scrub_cache_lru_evicts_oldest_files_over_limit() {
        let dir = std::env::temp_dir().join(format!("luma_scrub_lru_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        for i in 0..6 {
            std::fs::write(dir.join(format!("scrub_{i}.jpg")), vec![0xAB; 1024]).unwrap();
            std::thread::sleep(Duration::from_millis(12));
        }
        let removed = prune_scrub_cache_dir(&dir, 100 * 1024 * 1024, 3);
        assert_eq!(removed, 3);
        let remaining = std::fs::read_dir(&dir).unwrap().count();
        assert_eq!(remaining, 3);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn barcode_samples_entire_duration_not_just_first_24s() {
        // Generate a 60s video: 26s pure black intro + 34s pure red
        let tmp =
            std::env::temp_dir().join(format!("luma_barcode_test_{}.mkv", std::process::id()));
        let st = std::process::Command::new("ffmpeg")
            .args([
                "-y",
                "-hide_banner",
                "-loglevel",
                "error",
                "-f",
                "lavfi",
                "-i",
                "color=c=black:s=160x90:r=5:d=26",
                "-f",
                "lavfi",
                "-i",
                "color=c=red:s=160x90:r=5:d=34",
                "-filter_complex",
                "[0:v][1:v]concat=n=2:v=1:a=0[v]",
                "-map",
                "[v]",
                "-c:v",
                "ffv1",
                &tmp.to_string_lossy(),
            ])
            .status()
            .expect("ffmpeg must be installed");
        assert!(st.success());

        let bars = extract_real_movie_barcode_async(&tmp).await;
        let _ = std::fs::remove_file(&tmp);

        assert_eq!(bars.len(), 96);
        // First bars (t=2s) are black; second-half bars (t>30s) MUST be bright red, proving full-duration 96-slice sampling!
        let red_count = bars
            .iter()
            .filter(|hex| {
                u8::from_str_radix(&hex[1..3], 16).unwrap_or(0) > 180
                    && u8::from_str_radix(&hex[3..5], 16).unwrap_or(255) < 40
            })
            .count();
        assert!(
            red_count >= 36,
            "Expected >=36 red bars out of 96 from second half of 60s clip, got {red_count}"
        );
    }

    #[test]
    fn anime_fansub_parser_strips_groups_parses_episodes_modern_badges_and_futuristic_years() {
        // 1. VCB-Studio bracket episode + special chars
        let frieren = parse_filename_metadata(
            "[VCB-Studio] Sousou no Frieren [01][Ma10p_1080p][x265_flac] & 100% 'Test'",
            "mkv",
        );
        assert_eq!(frieren.title, "Sousou no Frieren");
        assert_eq!(frieren.season_episode.as_deref(), Some("S01E01"));
        assert!(frieren.badges.contains(&"1080P".to_string()));
        assert!(frieren.badges.contains(&"HEVC".to_string()));
        assert!(frieren.badges.contains(&"10-bit".to_string()));
        assert!(frieren.badges.contains(&"FLAC".to_string()));

        // 2. Bracketed v2 revision + SubsPlease dash episode + EMBER SxxExx + CJK + OVA + SP
        let v2 = parse_filename_metadata("[VCB-Studio] Sousou no Frieren [02v2][1080p]", "mkv");
        assert_eq!(v2.title, "Sousou no Frieren");
        assert_eq!(v2.season_episode.as_deref(), Some("S01E02"));

        let sp_ep = parse_filename_metadata("[SubsPlease] Dandadan - 05 (1080p) [A1B2C3D4]", "mkv");
        assert_eq!(sp_ep.title, "Dandadan");
        assert_eq!(sp_ep.season_episode.as_deref(), Some("S01E05"));

        let cjk = parse_filename_metadata("葬送的芙莉莲 第12话 1080p60 AV1 OPUS", "mkv");
        assert_eq!(cjk.title, "葬送的芙莉莲");
        assert_eq!(cjk.season_episode.as_deref(), Some("S01E12"));
        assert!(cjk.badges.contains(&"1080P60".to_string()));
        assert!(cjk.badges.contains(&"AV1".to_string()));
        assert!(cjk.badges.contains(&"Opus".to_string()));

        let ova = parse_filename_metadata("[EMBER] Violet Evergarden [OVA][1080p]", "mkv");
        assert_eq!(ova.title, "Violet Evergarden");
        assert_eq!(ova.season_episode.as_deref(), Some("OVA"));

        let sp = parse_filename_metadata("Anime.Show.SP01.720p.VP9", "mkv");
        assert_eq!(sp.title, "Anime Show");
        assert_eq!(sp.season_episode.as_deref(), Some("SP01"));
        assert!(sp.badges.contains(&"VP9".to_string()));

        let ep = parse_filename_metadata("My.Series.EP07.4K60.HDR10+.H.265", "mkv");
        assert_eq!(ep.title, "My Series");
        assert_eq!(ep.season_episode.as_deref(), Some("S01E07"));
        assert!(ep.badges.contains(&"4K60".to_string()));
        assert!(ep.badges.contains(&"HDR10+".to_string()));
        assert!(ep.badges.contains(&"HEVC".to_string()));

        // 3. Futuristic years (Blade Runner 2049 / Cyberpunk 2077) MUST NOT be stripped as release years!
        let br2049 = parse_filename_metadata("Blade Runner 2049", "mkv");
        assert_eq!(br2049.title, "Blade Runner 2049");
        assert_eq!(br2049.year, None);

        let br2049_full = parse_filename_metadata(
            "Blade.Runner.2049.2017.2160p.IMAX.BDRemux.H.264.HDR10",
            "mkv",
        );
        assert_eq!(br2049_full.title, "Blade Runner 2049");
        assert_eq!(br2049_full.year, Some(2017));
        assert!(br2049_full.badges.contains(&"4K".to_string()));
        assert!(br2049_full.badges.contains(&"IMAX".to_string()));
        assert!(br2049_full.badges.contains(&"BDRemux".to_string()));
        assert!(br2049_full.badges.contains(&"AVC".to_string()));
        assert!(br2049_full.badges.contains(&"HDR10".to_string()));

        let cp2077 = parse_filename_metadata("Cyberpunk 2077", "mkv");
        assert_eq!(cp2077.title, "Cyberpunk 2077");
        assert_eq!(cp2077.year, None);

        // 4. [H-Enc] prefix stripped from title too
        let kaguya =
            parse_filename_metadata("[H-Enc] Chou Kaguya-hime! (BDRip 1080p HEVC FLAC)", "mkv");
        assert_eq!(kaguya.title, "Chou Kaguya-hime!");
    }

    #[test]
    fn scanner_reports_missing_forbidden_and_db_commit_failures_as_errors() {
        let base = std::env::temp_dir().join(format!("luma_scan_errors_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&base).unwrap();
        let td = base.join("thumbs");
        let db = LibraryDb::open(&base.join("test.db")).unwrap();

        let missing = scan_directory(&db, &base.join("does_not_exist"), &td);
        assert!(
            matches!(missing, Err(ScanError::NotFound(_))),
            "missing scan root must return an error, got {missing:?}"
        );

        let root = base.join("library");
        std::fs::create_dir_all(&root).unwrap();
        std::fs::write(root.join("InsertBlocked.2024.mkv"), b"nonempty").unwrap();
        {
            let raw = rusqlite::Connection::open(base.join("test.db")).unwrap();
            raw.execute_batch(
                "CREATE TRIGGER block_media_insert BEFORE INSERT ON media_items \
                 BEGIN SELECT RAISE(ABORT, 'injected scan failure'); END;",
            )
            .unwrap();
        }
        let failed = scan_directory(&db, &root, &td);
        assert!(
            matches!(failed, Err(ScanError::Db(_))),
            "database commit failure must be reported as Err(Db), got {failed:?}"
        );
        assert_eq!(db.item_count(), 0);

        drop(db);
        let _ = std::fs::remove_dir_all(&base);
    }

    #[cfg(unix)]
    #[test]
    fn scanner_incomplete_walk_does_not_prune_unreadable_subtree() {
        use std::os::unix::fs::PermissionsExt;
        let base = std::env::temp_dir().join(format!("luma_scan_partial_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        let root = base.join("library");
        let hidden = root.join("hidden");
        std::fs::create_dir_all(&hidden).unwrap();
        let visible = root.join("Visible.2024.mkv");
        let hidden_file = hidden.join("Hidden.2024.mkv");
        std::fs::write(&visible, b"visible_bytes").unwrap();
        std::fs::write(&hidden_file, b"hidden_bytes").unwrap();
        let td = base.join("thumbs");
        let db = LibraryDb::open(&base.join("test.db")).unwrap();

        let first = scan_directory(&db, &root, &td).expect("initial scan");
        assert!(first.is_complete());
        assert_eq!(first.indexed, 2);
        let hidden_path = hidden_file.to_string_lossy().to_string();
        assert!(db.toggle_favorite(&hidden_path, 0).unwrap());

        std::fs::set_permissions(&hidden, std::fs::Permissions::from_mode(0o000)).unwrap();
        let partial = scan_directory(&db, &root, &td);
        // Restore permissions BEFORE assertions so cleanup always succeeds.
        std::fs::set_permissions(&hidden, std::fs::Permissions::from_mode(0o755)).unwrap();

        let report = partial.expect("partial traversal should return a report with errors");
        assert!(
            !report.is_complete(),
            "unreadable subtree must be marked incomplete"
        );
        assert!(!report.errors.is_empty());
        assert_eq!(report.pruned, 0, "incomplete scan must never prune records");
        assert_eq!(report.indexed, 1);

        let items = db.list_media(None, None, None, 50, 0).unwrap();
        let kept = items
            .iter()
            .find(|m| m.path == hidden_path)
            .expect("unreadable-but-existing media record must be preserved");
        assert!(
            kept.is_favorite,
            "favorite flag must not be lost on partial scan"
        );
        assert!(hidden_file.exists());

        drop(db);
        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn scanner_zero_media_with_non_media_file_preserves_user_state() {
        let base = std::env::temp_dir().join(format!("luma_scan_zero_txt_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        let root = base.join("music");
        std::fs::create_dir_all(&root).unwrap();
        let wav = root.join("A.wav");
        let wav_path = wav.to_string_lossy().to_string();
        std::fs::write(&wav, b"RIFF0000WAVEfmt ").unwrap();
        let td = base.join("thumbs");
        let db = LibraryDb::open(&base.join("test.db")).unwrap();

        let first = scan_directory(&db, &root, &td).expect("initial scan");
        assert!(first.is_complete());
        assert_eq!(first.indexed, 1);
        assert!(db.toggle_favorite(&wav_path, 0).unwrap());
        db.save_progress(&wav_path, "A", 33.5, 90.0, 0, false)
            .unwrap();
        let orig_id = db
            .list_media(None, None, None, 10, 0)
            .unwrap()
            .into_iter()
            .find(|m| m.path == wav_path)
            .unwrap()
            .id;

        std::fs::remove_file(&wav).unwrap();
        std::fs::write(root.join("README.txt"), b"not media").unwrap();
        let empty_scan = scan_directory(&db, &root, &td).expect("zero-media scan");
        assert_eq!(
            empty_scan.pruned, 0,
            "Zero-media scan with README.txt must NOT prune existing media records"
        );
        assert!(
            !empty_scan.is_complete(),
            "Zero-media anti-wipe guard must report incomplete so callers do not assume clean wipe"
        );
        assert!(!empty_scan.errors.is_empty());

        std::fs::write(&wav, b"RIFF0000WAVEfmt ").unwrap();
        let restored = scan_directory(&db, &root, &td).expect("restored scan");
        assert!(restored.is_complete());
        let item = db
            .list_media(None, None, None, 10, 0)
            .unwrap()
            .into_iter()
            .find(|m| m.path == wav_path)
            .unwrap();
        assert_eq!(
            item.id, orig_id,
            "Restored file must keep its original DB id"
        );
        assert!(item.is_favorite, "Favorite flag must be preserved");
        assert!(!item.is_watched, "Watched flag must be preserved");
        assert_eq!(item.resume_sec, 33.5, "Resume position must be preserved");

        drop(db);
        let _ = std::fs::remove_dir_all(&base);
    }

    #[cfg(unix)]
    #[test]
    fn scanner_skips_zero_byte_files_and_scans_symlink_dirs_safely_with_cycle_guard() {
        use std::os::unix::fs::symlink;
        let pid = std::process::id();
        let base = std::env::temp_dir().join(format!("luma_scan_sym_zero_{pid}"));
        let root = base.join("library");
        let nas_target = base.join("nas_mount");
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&root).unwrap();
        std::fs::create_dir_all(&nas_target).unwrap();

        // 1. 0-byte corrupted MKV MUST be skipped
        std::fs::write(root.join("99_Corrupted_ZeroByte.mkv"), b"").unwrap();
        // 2. Real non-empty MKV directly in root
        std::fs::write(root.join("Valid.Movie.2024.1080p.mkv"), b"nonempty_bytes").unwrap();
        // 3. Symlinked NAS folder with real media + intentional self-loop symlink!
        std::fs::write(
            nas_target.join("Symlinked.Film.2025.4K.mkv"),
            b"nas_media_bytes",
        )
        .unwrap();
        symlink(&nas_target, root.join("nas_link")).unwrap();
        symlink(&root, nas_target.join("cycle_back_to_root")).unwrap();

        let db_path = base.join("test.db");
        let td = base.join("thumbs");
        let db = LibraryDb::open(&db_path).unwrap();

        let report = scan_directory(&db, &root, &td).expect("scan succeeds");
        let indexed = report.indexed;
        assert_eq!(
            indexed, 2,
            "Expected 2 valid items (direct + symlinked NAS), skipping 0-byte file and symlink cycle!"
        );
        let items = db.list_media(None, None, None, 50, 0).unwrap();
        assert!(!items.iter().any(|m| m.path.contains("ZeroByte")));
        assert!(items.iter().any(|m| m.path.contains("Valid.Movie")));
        assert!(items.iter().any(|m| m.path.contains("Symlinked.Film")));

        // Verify disabling scanFollowSymlinks skips symlinked NAS dir
        db.set_setting("scanFollowSymlinks", "0").unwrap();
        let report_nosym = scan_directory(&db, &root, &td).expect("scan succeeds");
        assert_eq!(report_nosym.indexed, 1);

        drop(db);
        let _ = std::fs::remove_dir_all(&base);
    }

    #[tokio::test]
    async fn forge_frames_and_ticket_audio_clip_extract_real_media() {
        let base = std::env::temp_dir().join(format!("luma_forge_audio_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&base).unwrap();
        let mkv = base.join("sample_av.mkv");
        let cache = base.join("cache");

        // Synthesize a lightweight 12s color-bars video + 440Hz sine audio clip
        let st = std::process::Command::new("ffmpeg")
            .args([
                "-y",
                "-hide_banner",
                "-loglevel",
                "error",
                "-f",
                "lavfi",
                "-i",
                "testsrc=size=320x180:rate=10:duration=12",
                "-f",
                "lavfi",
                "-i",
                "sine=frequency=440:sample_rate=48000:duration=12",
                "-c:v",
                "ffv1",
                "-c:a",
                "flac",
                &mkv.to_string_lossy(),
            ])
            .status()
            .expect("ffmpeg must be installed");
        assert!(st.success());

        // 1. 10-card deterministic draw vs fresh seeded re-draw
        let (dur0, frames0) = extract_forge_frames_async(&mkv, 10, 0, &cache).await;
        assert!(dur0 >= 11.0);
        assert_eq!(frames0.len(), 10);
        for f in &frames0 {
            assert!(Path::new(&f.image_path).is_file());
        }
        let (_dur1, frames1) = extract_forge_frames_async(&mkv, 10, 777, &cache).await;
        assert_eq!(frames1.len(), 10);
        let diff_ts = frames0
            .iter()
            .zip(frames1.iter())
            .filter(|(a, b)| (a.timestamp_sec - b.timestamp_sec).abs() > 0.05)
            .count();
        assert!(
            diff_ts >= 5,
            "Fresh seeded redraw must sample distinct timestamps (diff={diff_ts})"
        );

        // 2. Real audio clip + 120-bin RMS waveform extraction
        let clip = extract_ticket_audio_clip_async(&mkv, 2.0, false, 6.0, &cache)
            .await
            .expect("Audio clip extraction should succeed on AV sample");
        assert!(Path::new(&clip.audio_path).is_file());
        assert_eq!(clip.waveform.len(), 120);
        let max_energy = clip.waveform.iter().copied().fold(0.0_f32, f32::max);
        assert!(
            max_energy > 0.5,
            "Sine-wave clip should produce clear RMS energy (max={max_energy})"
        );

        // 3. Random mode clip extraction
        let rand_clip = extract_ticket_audio_clip_async(&mkv, -1.0, true, 5.0, &cache)
            .await
            .expect("Random audio clip extraction should succeed");
        assert!(Path::new(&rand_clip.audio_path).is_file());
        assert_eq!(rand_clip.waveform.len(), 120);

        let _ = std::fs::remove_dir_all(&base);
    }

    #[tokio::test]
    async fn bounded_thumbnail_worker_pool_caps_concurrency_and_drains_pending_to_zero() {
        // 1. Verify bounded worker pool concurrency + backpressure across 256 jobs
        let job_count = 256usize;
        let max_workers = 4usize;
        let synth_jobs: Vec<PendingEnrichJob> = (0..job_count)
            .map(|i| PendingEnrichJob {
                path: PathBuf::from(format!("/virtual/movie_{i:04}.mkv")),
                needs_thumb: false,
                existing_art_path: None,
                backing_path: None,
                clip_start_sec: 0.0,
                clip_end_sec: 0.0,
            })
            .collect();

        let active = Arc::new(AtomicUsize::new(0));
        let peak_active = Arc::new(AtomicUsize::new(0));
        let completed = Arc::new(AtomicUsize::new(0));
        let a_c = active.clone();
        let p_c = peak_active.clone();
        let c_c = completed.clone();

        let batch_guard = BatchPendingGuard::new(synth_jobs.len());
        assert_eq!(pending_thumb_count(), job_count);

        drain_bounded_thumb_jobs_tracked(synth_jobs, batch_guard, max_workers, 16, move |_job| {
            let active = a_c.clone();
            let peak = p_c.clone();
            let done = c_c.clone();
            async move {
                let cur = active.fetch_add(1, Ordering::AcqRel) + 1;
                peak.fetch_max(cur, Ordering::AcqRel);
                tokio::time::sleep(Duration::from_millis(1)).await;
                active.fetch_sub(1, Ordering::AcqRel);
                done.fetch_add(1, Ordering::AcqRel);
            }
        })
        .await;

        assert_eq!(completed.load(Ordering::Acquire), job_count);
        assert!(
            peak_active.load(Ordering::Acquire) <= max_workers,
            "Active workers exceeded bounded pool cap: {}",
            peak_active.load(Ordering::Acquire)
        );
        assert_eq!(
            pending_thumb_count(),
            0,
            "PENDING_THUMBS must return to 0 after pool drains"
        );

        // 2. End-to-end spawn_background_thumbnails drains real DB jobs and resets PENDING_THUMBS == 0
        let base = std::env::temp_dir().join(format!("luma_bounded_thumbs_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&base).unwrap();
        let db_path = base.join("test.db");
        let thumb_dir = base.join("thumbs");
        let db = LibraryDb::open(&db_path).unwrap();

        let mut items = Vec::new();
        let mut real_jobs = Vec::new();
        for i in 0..12 {
            let p = base.join(format!("missing_{i:02}.mkv"));
            let p_str = p.to_string_lossy().to_string();
            items.push(MediaItem {
                path: p_str,
                title: format!("Missing {i}"),
                container: "mkv".into(),
                folder_root: base.to_string_lossy().to_string(),
                ..Default::default()
            });
            real_jobs.push(PendingEnrichJob {
                path: p,
                needs_thumb: false,
                existing_art_path: None,
                backing_path: None,
                clip_start_sec: 0.0,
                clip_end_sec: 0.0,
            });
        }
        db.batch_sync_folder(&base.to_string_lossy(), &items)
            .unwrap();

        spawn_background_thumbnails(db.clone(), real_jobs, thumb_dir);
        assert!(pending_thumb_count() <= 12);

        let deadline = tokio::time::Instant::now() + Duration::from_secs(15);
        while pending_thumb_count() > 0 && tokio::time::Instant::now() < deadline {
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
        assert_eq!(
            pending_thumb_count(),
            0,
            "spawn_background_thumbnails must drain PENDING_THUMBS to 0"
        );
        for item in &items {
            assert!(
                !db.needs_media_enrichment(&item.path),
                "Drained job should mark enrichment_done for {}",
                item.path
            );
        }

        drop(db);
        let _ = std::fs::remove_dir_all(&base);
    }

    #[tokio::test]
    async fn forge_and_smart_still_skip_pure_black_frames() {
        let base = std::env::temp_dir().join(format!("luma_black_filter_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&base).unwrap();
        let mkv = base.join("black_head.mkv");
        let cache = base.join("cache");

        // 3s pure black leader followed by 9s bright testsrc -> frames in black region must be re-rolled
        let st = std::process::Command::new("ffmpeg")
            .args([
                "-y",
                "-hide_banner",
                "-loglevel",
                "error",
                "-f",
                "lavfi",
                "-i",
                "color=c=black:size=320x180:rate=10:duration=3",
                "-f",
                "lavfi",
                "-i",
                "testsrc=size=320x180:rate=10:duration=9",
                "-filter_complex",
                "concat=n=2:v=1:a=0,format=yuv420p",
                "-c:v",
                "ffv1",
                &mkv.to_string_lossy(),
            ])
            .status()
            .expect("ffmpeg must be installed");
        assert!(st.success());

        // Smart auto still (timestamp < 0.5) must land on non-black content
        let still = capture_still_frame_async(&mkv, -1.0, &cache, "smartblack")
            .await
            .expect("smart still captured");
        let luma = image_mean_luma_async(Path::new(&still)).await;
        assert!(
            luma.unwrap_or(0.0) >= PURE_BLACK_MEAN_LUMA,
            "smart still should not be pure black (luma={luma:?})"
        );

        // All forge cards should avoid pure black
        let (_dur, frames) = extract_forge_frames_async(&mkv, 8, 0, &cache).await;
        assert!(!frames.is_empty());
        for f in &frames {
            let l = image_mean_luma_async(Path::new(&f.image_path)).await;
            assert!(
                l.unwrap_or(1.0) >= PURE_BLACK_MEAN_LUMA,
                "forge card {} at ts={} is pure black (luma={l:?})",
                f.index,
                f.timestamp_sec
            );
        }
        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn tm_05_cpu_hdr_tonemap_linearizes_before_downscaling() {
        let still_vf = cpu_hdr_tonemap_vf("thumbnail=n=18,", 640);
        let barcode_fps = barcode_hdr_fps_vf(0.5, 32, 18);
        let barcode_concat = barcode_hdr_concat_filter_complex(3, 32, 18);

        for (label, graph) in [
            ("still_vf", &still_vf),
            ("barcode_fps", &barcode_fps),
            ("barcode_concat", &barcode_concat),
        ] {
            let lin_pos = graph
                .find("zscale=t=linear:npl=100")
                .unwrap_or_else(|| panic!("{label} missing linearize stage: {graph}"));
            let float_pos = graph
                .find("format=gbrpf32le")
                .unwrap_or_else(|| panic!("{label} missing gbrpf32le stage: {graph}"));
            let scale_pos = graph
                .find(",scale=")
                .unwrap_or_else(|| panic!("{label} missing scale stage: {graph}"));
            let tonemap_pos = graph
                .find("tonemap=tonemap=mobius")
                .unwrap_or_else(|| panic!("{label} missing tonemap stage: {graph}"));
            assert!(
                lin_pos < float_pos && float_pos < scale_pos && scale_pos < tonemap_pos,
                "{label} must run linearize -> gbrpf32le -> scale -> tonemap (got: {graph})"
            );
            assert!(
                graph.contains("r=pc"),
                "{label} must preserve full-range r=pc output: {graph}"
            );
        }

        // Execute the exact CPU HDR tonemap graph on a real synthetic PQ BT.2020 HDR frame via ffmpeg
        let vf = cpu_hdr_tonemap_vf("", 160);
        let status = std::process::Command::new("ffmpeg")
            .args([
                "-hide_banner",
                "-loglevel",
                "error",
                "-f",
                "lavfi",
                "-i",
                "color=c=white:s=320x180:d=0.1,format=yuv420p10le,setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc:range=tv",
                "-vf",
                &vf,
                "-frames:v",
                "1",
                "-f",
                "null",
                "-",
            ])
            .status()
            .expect("ffmpeg must be installed");
        assert!(
            status.success(),
            "CPU HDR linear-before-scale filter graph failed in ffmpeg"
        );
    }

    #[test]
    fn scan_directory_indexes_cue_virtual_tracks_without_duplicating_backing_flac() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let base = std::env::temp_dir().join(format!(
            "luma_cue_scan_integration_{}_{nanos}",
            std::process::id()
        ));
        let album_dir = base.join("Album");
        let thumb_dir = base.join("thumbs");
        std::fs::create_dir_all(&album_dir).unwrap();

        let flac_path = album_dir.join("Album.flac");
        let cue_path = album_dir.join("Album.cue");
        std::fs::write(&flac_path, b"fLaC0000000000000000").unwrap();
        let cue_text = r#"
REM GENRE Jazz
REM DATE 1959
PERFORMER "Miles Davis"
TITLE "Kind of Blue"
FILE "Album.flac" WAVE
  TRACK 01 AUDIO
    TITLE "So What"
    INDEX 01 00:00:00
  TRACK 02 AUDIO
    TITLE "Freddie Freeloader"
    INDEX 01 09:22:00
  TRACK 03 AUDIO
    TITLE "Blue in Green"
    INDEX 01 19:08:30
"#;
        std::fs::write(&cue_path, cue_text).unwrap();

        let db_path = base.join("library.db");
        let db = LibraryDb::open(&db_path).unwrap();
        let report = scan_directory(&db, &album_dir, &thumb_dir).unwrap();
        assert_eq!(report.indexed, 3);

        let items = db.list_media(None, None, None, 50, 0).unwrap();
        assert_eq!(
            items.len(),
            3,
            "backing Album.flac must NOT be duplicated as a standalone row"
        );
        assert!(
            items
                .iter()
                .all(|it| it.path != flac_path.to_string_lossy()),
            "standalone backing image path must not appear in library"
        );

        let t1 = db
            .get_media_by_path(&format!("{}#track=01", cue_path.to_string_lossy()))
            .unwrap()
            .expect("track 01 row");
        assert_eq!(t1.title, "So What");
        assert_eq!(t1.year, Some(1959));
        assert_eq!(t1.director, "Miles Davis");
        assert_eq!(t1.studio, "Kind of Blue");
        assert_eq!(t1.genres, vec!["Jazz".to_string()]);
        assert_eq!(t1.backing_path, flac_path.to_string_lossy());
        assert_eq!(t1.clip_start_sec, 0.0);
        assert!((t1.clip_end_sec - 562.0).abs() < 1e-6);
        assert!((t1.duration_sec - 562.0).abs() < 1e-6);

        let t2 = db
            .get_media_by_path(&format!("{}#track=02", cue_path.to_string_lossy()))
            .unwrap()
            .expect("track 02 row");
        assert_eq!(t2.title, "Freddie Freeloader");
        assert!((t2.clip_start_sec - 562.0).abs() < 1e-6);
        assert!((t2.clip_end_sec - (19.0 * 60.0 + 8.0 + 30.0 / 75.0)).abs() < 1e-6);

        let t3 = db
            .get_media_by_path(&format!("{}#track=03", cue_path.to_string_lossy()))
            .unwrap()
            .expect("track 03 row");
        assert_eq!(t3.title, "Blue in Green");
        assert!((t3.clip_start_sec - (19.0 * 60.0 + 8.0 + 30.0 / 75.0)).abs() < 1e-6);
        assert_eq!(t3.clip_end_sec, 0.0);

        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn scan_directory_ignores_cue_with_missing_or_traversal_backing_file() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let base = std::env::temp_dir().join(format!(
            "luma_cue_scan_invalid_{}_{nanos}",
            std::process::id()
        ));
        let album_dir = base.join("Album");
        let outside_dir = base.join("Outside");
        let thumb_dir = base.join("thumbs");
        std::fs::create_dir_all(&album_dir).unwrap();
        std::fs::create_dir_all(&outside_dir).unwrap();

        std::fs::write(outside_dir.join("escape.flac"), b"fLaC00000000").unwrap();
        let standalone = album_dir.join("Standalone.flac");
        std::fs::write(&standalone, b"fLaC00000000").unwrap();
        std::fs::write(
            album_dir.join("Broken.cue"),
            "FILE \"../Outside/escape.flac\" WAVE\n  TRACK 01 AUDIO\n    TITLE \"Escaped\"\n    INDEX 01 00:00:00\n",
        )
        .unwrap();

        let db_path = base.join("library.db");
        let db = LibraryDb::open(&db_path).unwrap();
        let report = scan_directory(&db, &album_dir, &thumb_dir).unwrap();
        assert_eq!(report.indexed, 1);

        let items = db.list_media(None, None, None, 50, 0).unwrap();
        assert_eq!(items.len(), 1);
        assert_eq!(items[0].path, standalone.to_string_lossy());
        assert!(items[0].backing_path.is_empty());

        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn scan_directory_cue_rescan_prunes_claimed_backing_and_delete_cleans_linked_tracks() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let base = std::env::temp_dir().join(format!(
            "luma_cue_rescan_delete_{}_{nanos}",
            std::process::id()
        ));
        let album_dir = base.join("Album");
        let thumb_dir = base.join("thumbs");
        std::fs::create_dir_all(&album_dir).unwrap();

        let flac_path = album_dir.join("Album.flac");
        std::fs::write(&flac_path, b"fLaC00000000").unwrap();

        let db_path = base.join("library.db");
        let db = LibraryDb::open(&db_path).unwrap();

        // 1. Initial scan without .cue indexes standalone Album.flac
        let r1 = scan_directory(&db, &album_dir, &thumb_dir).unwrap();
        assert_eq!(r1.indexed, 1);
        assert!(
            db.get_media_by_path(&flac_path.to_string_lossy())
                .unwrap()
                .is_some()
        );

        // 2. Adding Album.cue and rescanning prunes stale standalone Album.flac and indexes tracks
        let cue_path = album_dir.join("Album.cue");
        std::fs::write(
            &cue_path,
            "TITLE \"Rescan Test\"\nFILE \"Album.flac\" WAVE\n  TRACK 01 AUDIO\n    TITLE \"One\"\n    INDEX 01 00:00:00\n  TRACK 02 AUDIO\n    TITLE \"Two\"\n    INDEX 01 02:00:00\n",
        )
        .unwrap();
        let r2 = scan_directory(&db, &album_dir, &thumb_dir).unwrap();
        assert_eq!(r2.indexed, 2);
        assert_eq!(r2.pruned, 1);
        assert!(
            db.get_media_by_path(&flac_path.to_string_lossy())
                .unwrap()
                .is_none()
        );
        assert_eq!(db.list_media(None, None, None, 50, 0).unwrap().len(), 2);

        // 3. delete_media on the backing FLAC path removes all linked virtual CUE tracks
        db.delete_media("").unwrap();
        assert_eq!(db.list_media(None, None, None, 50, 0).unwrap().len(), 2);
        db.delete_media(&flac_path.to_string_lossy()).unwrap();
        assert_eq!(db.list_media(None, None, None, 50, 0).unwrap().len(), 0);

        // 4. Removing Album.cue and rescanning restores standalone Album.flac
        std::fs::remove_file(&cue_path).unwrap();
        let r3 = scan_directory(&db, &album_dir, &thumb_dir).unwrap();
        assert_eq!(r3.indexed, 1);
        assert!(
            db.get_media_by_path(&flac_path.to_string_lossy())
                .unwrap()
                .is_some()
        );

        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn spawn_single_media_enrichment_rejects_directory_and_missing_file_on_two_thread_runtime() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let base = std::env::temp_dir().join(format!(
            "luma_single_enrich_reject_{}_{nanos}",
            std::process::id()
        ));
        let dir_path = base.join("not_a_file_dir");
        let missing_path = base.join("missing.mkv");
        let thumb_dir = base.join("thumbs");
        std::fs::create_dir_all(&dir_path).unwrap();

        let db_path = base.join("library.db");
        let db = LibraryDb::open(&db_path).unwrap();

        let rt = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .unwrap();

        rt.block_on(async {
            // Confirm is_regular_file_async matches Path::is_file semantics exactly
            assert!(!is_regular_file_async(&dir_path).await);
            assert!(!is_regular_file_async(&missing_path).await);

            let dir_key = dir_path.to_string_lossy().to_string();
            let missing_key = missing_path.to_string_lossy().to_string();

            assert!(spawn_single_media_enrichment(
                db.clone(),
                dir_path.clone(),
                thumb_dir.clone()
            ));
            assert!(spawn_single_media_enrichment(
                db.clone(),
                missing_path.clone(),
                thumb_dir.clone()
            ));

            // Wait for both background tasks to reject the invalid paths and release their guards
            let deadline = std::time::Instant::now() + Duration::from_secs(3);
            loop {
                let both_released = {
                    let set = inflight_single_enrich()
                        .lock()
                        .unwrap_or_else(|e| e.into_inner());
                    !set.contains(&dir_key) && !set.contains(&missing_key)
                };
                if both_released && pending_thumb_count() == 0 {
                    break;
                }
                assert!(
                    std::time::Instant::now() < deadline,
                    "INFLIGHT_SINGLE_ENRICH and PENDING_THUMBS guards did not drain cleanly"
                );
                tokio::time::sleep(Duration::from_millis(10)).await;
            }

            // Thumb directory should NOT have been created since neither path was a regular file
            assert!(!thumb_dir.exists());
        });

        drop(db);
        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn scanner_reports_depth_limited_and_incomplete_beyond_max_depth() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let base = std::env::temp_dir().join(format!(
            "luma_scan_depth_over_{}_{nanos}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&base);
        let root = base.join("library");
        // Depth 8 directories (root/d1/.../d8) with children at depth 9
        let depth7 = root.join("d1/d2/d3/d4/d5/d6/d7");
        let depth8_a = depth7.join("d8_a");
        let depth8_b = depth7.join("d8_b");
        std::fs::create_dir_all(depth8_a.join("d9")).unwrap();
        std::fs::create_dir_all(&depth8_b).unwrap();
        std::fs::write(root.join("Shallow.2024.mkv"), b"shallow_bytes").unwrap();
        std::fs::write(depth8_a.join("d9/Deep.2025.mkv"), b"deep_bytes").unwrap();
        std::fs::write(depth8_b.join("HiddenAtDepth9.2025.mkv"), b"hidden_bytes").unwrap();

        let td = base.join("thumbs");
        let db = LibraryDb::open(&base.join("test.db")).unwrap();

        // Seed a pre-existing ghost record under root to confirm truncated scan does NOT prune it.
        db.upsert_media_chunk(
            &root.to_string_lossy(),
            &[MediaItem {
                path: root.join("Ghost.2020.mkv").to_string_lossy().to_string(),
                title: "Ghost".into(),
                container: "mkv".into(),
                folder_root: root.to_string_lossy().to_string(),
                ..Default::default()
            }],
        )
        .unwrap();

        let report = scan_directory(&db, &root, &td).expect("scan should return report");
        assert!(
            report.depth_limited,
            "directory tree deeper than depth 8 must set depth_limited=true"
        );
        assert_eq!(
            report.depth_limited_dirs, 2,
            "both non-empty depth-8 directories must be counted"
        );
        assert!(
            !report.traversal_complete,
            "depth-limited scan must set traversal_complete=false"
        );
        assert!(
            !report.is_complete(),
            "depth-limited scan must never report complete"
        );
        assert!(
            !report.errors.is_empty(),
            "depth-limited scan must include diagnostic error message"
        );
        assert_eq!(report.indexed, 1);
        assert_eq!(
            report.pruned, 0,
            "depth-limited scan must not prune existing records"
        );

        drop(db);
        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn scanner_within_max_depth_reports_not_depth_limited_and_complete() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let base =
            std::env::temp_dir().join(format!("luma_scan_depth_ok_{}_{nanos}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        let root = base.join("library");
        let depth7 = root.join("d1/d2/d3/d4/d5/d6/d7");
        let empty_depth8 = depth7.join("empty_d8");
        std::fs::create_dir_all(&empty_depth8).unwrap();
        // File directly at depth 8 (d1..d7 = 7 dirs + file = depth 8)
        std::fs::write(depth7.join("AtDepth8.2024.mkv"), b"depth8_file_bytes").unwrap();

        let td = base.join("thumbs");
        let db = LibraryDb::open(&base.join("test.db")).unwrap();

        let report = scan_directory(&db, &root, &td).expect("scan should succeed");
        assert!(!report.depth_limited);
        assert_eq!(report.depth_limited_dirs, 0);
        assert!(report.traversal_complete);
        assert!(report.is_complete());
        assert!(report.errors.is_empty());
        assert_eq!(report.indexed, 1);

        drop(db);
        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn scanner_chunks_db_sync_and_bounds_pending_enrichment_queue() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let base = std::env::temp_dir().join(format!(
            "luma_scan_chunk_bound_{}_{nanos}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&base);
        let root = base.join("library");
        std::fs::create_dir_all(&root).unwrap();

        for i in 0..20 {
            std::fs::write(
                root.join(format!("Film_{i:02}.2024.mkv")),
                format!("payload_{i:02}").as_bytes(),
            )
            .unwrap();
        }
        // Include a CUE sheet + backing FLAC to verify deduplication works across chunk boundaries
        let flac_path = root.join("00_Album.flac");
        let cue_path = root.join("zz_Album.cue");
        std::fs::write(&flac_path, b"fLaC000000000000").unwrap();
        std::fs::write(
            &cue_path,
            "TITLE \"Chunked Album\"\nFILE \"00_Album.flac\" WAVE\n  TRACK 01 AUDIO\n    TITLE \"One\"\n    INDEX 01 00:00:00\n  TRACK 02 AUDIO\n    TITLE \"Two\"\n    INDEX 01 03:00:00\n",
        )
        .unwrap();

        let td = base.join("thumbs");
        let db = LibraryDb::open(&base.join("test.db")).unwrap();

        let sync_chunk_size = 4;
        let max_pending_jobs = 5;
        let report = scan_directory_with_limits(
            &db,
            &root,
            &td,
            MAX_SCAN_DEPTH,
            sync_chunk_size,
            max_pending_jobs,
        )
        .expect("chunked scan should succeed");

        assert!(report.is_complete());
        assert!(!report.depth_limited);
        assert!(
            report.sync_batches > 1,
            "expected multiple chunked DB sync batches, got {}",
            report.sync_batches
        );
        assert_eq!(
            report.indexed, 22,
            "expected 20 mkvs + 2 CUE tracks (backing FLAC deduplicated)"
        );
        assert_eq!(db.item_count(), 22);
        assert!(
            report.pending_jobs.len() <= max_pending_jobs,
            "pending_jobs ({}) must not exceed cap ({max_pending_jobs})",
            report.pending_jobs.len()
        );
        assert!(
            report.pending_jobs_deferred > 0,
            "overflow enrichment jobs must be accounted in pending_jobs_deferred"
        );
        assert!(
            db.get_media_by_path(&flac_path.to_string_lossy())
                .unwrap()
                .is_none(),
            "backing FLAC claimed by CUE must not remain in DB after chunked scan"
        );
        assert!(
            report.pending_jobs.iter().all(|j| j.path != flac_path),
            "claimed backing FLAC must not remain in pending_jobs"
        );

        // Delete one media file and confirm ghost pruning works after chunked scan
        std::fs::remove_file(root.join("Film_00.2024.mkv")).unwrap();
        let rescan = scan_directory_with_limits(
            &db,
            &root,
            &td,
            MAX_SCAN_DEPTH,
            sync_chunk_size,
            max_pending_jobs,
        )
        .expect("rescan should succeed");
        assert!(rescan.is_complete());
        assert_eq!(rescan.pruned, 1);
        assert_eq!(db.item_count(), 21);

        drop(db);
        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn scan_directory_skips_unchanged_reindexes_modified_and_clears_deleted_sidecars() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let base = std::env::temp_dir().join(format!(
            "luma_sub_fp_integration_{}_{nanos}",
            std::process::id()
        ));
        let media_dir = base.join("Movies");
        let thumb_dir = base.join("thumbs");
        std::fs::create_dir_all(&media_dir).unwrap();

        let movie_a = media_dir.join("Alpha.mkv");
        let sub_a = media_dir.join("Alpha.zh.srt");
        let movie_b = media_dir.join("Beta.mkv");
        let sub_b = media_dir.join("Beta.srt");
        let movie_c = media_dir.join("Gamma.mkv");
        let sub_c = media_dir.join("Gamma.srt");

        std::fs::write(&movie_a, b"mkv-alpha-0001").unwrap();
        std::fs::write(
            &sub_a,
            "1\n00:00:01,000 --> 00:00:03,000\nAlpha original moonlight dialogue\n",
        )
        .unwrap();
        std::fs::write(&movie_b, b"mkv-beta-0002").unwrap();
        std::fs::write(
            &sub_b,
            "1\n00:00:05,000 --> 00:00:08,000\nBeta starlight quote\n",
        )
        .unwrap();
        std::fs::write(&movie_c, b"mkv-gamma-0003").unwrap();
        std::fs::write(
            &sub_c,
            "1\n00:00:09,000 --> 00:00:12,000\nGamma ephemeral line\n",
        )
        .unwrap();

        let db = LibraryDb::open(&base.join("library.db")).unwrap();

        // 1. Initial scan indexes all 3 sidecars in a single batched write transaction.
        let (rep1, stats1) =
            scan_directory_with_subtitle_stats(&db, &media_dir, &thumb_dir).unwrap();
        assert_eq!(rep1.indexed, 3);
        assert_eq!(stats1.parsed_files, 3);
        assert_eq!(stats1.updated_items, 3);
        assert_eq!(db.subtitle_write_tx_count(), 1);
        assert_eq!(db.search_dialogue("moonlight", 10).unwrap().len(), 1);
        assert_eq!(db.search_dialogue("starlight", 10).unwrap().len(), 1);
        assert_eq!(db.search_dialogue("ephemeral", 10).unwrap().len(), 1);

        // 2. Unchanged rescan parses 0 files and opens 0 subtitle write transactions.
        db.reset_subtitle_write_tx_count();
        let (rep2, stats2) =
            scan_directory_with_subtitle_stats(&db, &media_dir, &thumb_dir).unwrap();
        assert_eq!(rep2.indexed, 3);
        assert_eq!(stats2.parsed_files, 0);
        assert_eq!(stats2.updated_items, 0);
        assert_eq!(stats2.deleted_items, 0);
        assert_eq!(db.subtitle_write_tx_count(), 0);
        assert_eq!(db.search_dialogue("moonlight", 10).unwrap().len(), 1);

        // 3. Modify Alpha.zh.srt and delete Beta.srt, then rescan.
        std::fs::write(
            &sub_a,
            "1\n00:00:01,000 --> 00:00:04,000\nAlpha updated sunrise translation line\n",
        )
        .unwrap();
        std::fs::remove_file(&sub_b).unwrap();

        db.reset_subtitle_write_tx_count();
        let (_rep3, stats3) =
            scan_directory_with_subtitle_stats(&db, &media_dir, &thumb_dir).unwrap();
        assert_eq!(
            stats3.parsed_files, 1,
            "only modified Alpha.zh.srt should be parsed"
        );
        assert_eq!(stats3.updated_items, 1);
        assert_eq!(stats3.deleted_items, 1);
        assert_eq!(db.subtitle_write_tx_count(), 1);
        assert!(db.search_dialogue("moonlight", 10).unwrap().is_empty());
        assert_eq!(db.search_dialogue("sunrise", 10).unwrap().len(), 1);
        assert!(db.search_dialogue("starlight", 10).unwrap().is_empty());
        let fps_after_del = db
            .get_subtitle_fingerprints(&[
                movie_a.to_string_lossy().to_string(),
                movie_b.to_string_lossy().to_string(),
                movie_c.to_string_lossy().to_string(),
            ])
            .unwrap();
        assert!(fps_after_del.contains_key(&movie_a.to_string_lossy().to_string()));
        assert!(!fps_after_del.contains_key(&movie_b.to_string_lossy().to_string()));
        assert!(fps_after_del.contains_key(&movie_c.to_string_lossy().to_string()));

        // 4. Delete Gamma.mkv (and Gamma.srt) -> ghost pruning removes orphaned cues + fingerprint.
        std::fs::remove_file(&movie_c).unwrap();
        std::fs::remove_file(&sub_c).unwrap();
        db.reset_subtitle_write_tx_count();
        let (rep4, stats4) =
            scan_directory_with_subtitle_stats(&db, &media_dir, &thumb_dir).unwrap();
        assert_eq!(rep4.pruned, 1);
        assert_eq!(stats4.parsed_files, 0);
        assert_eq!(db.subtitle_write_tx_count(), 0);
        assert!(db.search_dialogue("ephemeral", 10).unwrap().is_empty());
        let gamma_fps = db
            .get_subtitle_fingerprints(&[movie_c.to_string_lossy().to_string()])
            .unwrap();
        assert!(gamma_fps.is_empty());

        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn benchmark_rescan_500_media_and_500_srt_baseline_vs_fingerprinted_batch() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let base =
            std::env::temp_dir().join(format!("luma_sub_bench_500_{}_{nanos}", std::process::id()));
        let media_dir = base.join("FlatLibrary");
        let thumb_dir = base.join("thumbs");
        std::fs::create_dir_all(&media_dir).unwrap();

        let mut media_paths = Vec::with_capacity(500);
        for i in 0..500 {
            let mp = media_dir.join(format!("Film_{i:04}.mkv"));
            let sp = media_dir.join(format!("Film_{i:04}.zh.srt"));
            std::fs::write(&mp, b"dummy-mkv-payload").unwrap();
            std::fs::write(
                &sp,
                format!(
                    "1\n00:00:01,000 --> 00:00:03,000\nOpening quote for film {i:04}\n\n\
                     2\n00:00:04,000 --> 00:00:06,000\nSecond dialogue line for film {i:04}\n"
                ),
            )
            .unwrap();
            media_paths.push(mp);
        }

        // Baseline: simulate pre-fix unconditional discover_sidecar_subtitles + parse + per-file replace_subtitle_cues.
        let baseline_db = LibraryDb::open(&base.join("baseline.db")).unwrap();
        let _ = scan_directory(&baseline_db, &media_dir, &thumb_dir).unwrap();
        baseline_db.reset_subtitle_write_tx_count();
        let baseline_start = std::time::Instant::now();
        let mut baseline_parsed = 0usize;
        for mp in &media_paths {
            let sidecars = subtitles::discover_sidecar_subtitles(mp);
            if !sidecars.is_empty() {
                let mut merged = Vec::new();
                for sub in sidecars.into_iter().take(2) {
                    baseline_parsed += 1;
                    merged.extend(subtitles::parse_subtitle_file(&sub));
                    if merged.len() >= subtitles::MAX_CUES_PER_MEDIA {
                        merged.truncate(subtitles::MAX_CUES_PER_MEDIA);
                        break;
                    }
                }
                if !merged.is_empty() {
                    let _ = baseline_db.replace_subtitle_cues(&mp.to_string_lossy(), &merged);
                }
            }
        }
        let baseline_elapsed = baseline_start.elapsed();
        let baseline_txs = baseline_db.subtitle_write_tx_count();

        // Post-fix: initial scan (batched) followed by unchanged rescan.
        let postfix_db = LibraryDb::open(&base.join("postfix.db")).unwrap();
        let (init_rep, init_stats) =
            scan_directory_with_subtitle_stats(&postfix_db, &media_dir, &thumb_dir).unwrap();
        assert_eq!(init_rep.indexed, 500);
        assert_eq!(init_stats.parsed_files, 500);
        let initial_txs = postfix_db.subtitle_write_tx_count();
        assert_eq!(
            initial_txs,
            500usize.div_ceil(crate::db::SUBTITLE_BATCH_TX_SIZE)
        );

        postfix_db.reset_subtitle_write_tx_count();
        let postfix_start = std::time::Instant::now();
        let (rescan_rep, rescan_stats) =
            scan_directory_with_subtitle_stats(&postfix_db, &media_dir, &thumb_dir).unwrap();
        let postfix_elapsed = postfix_start.elapsed();
        let postfix_txs = postfix_db.subtitle_write_tx_count();

        eprintln!(
            "[bench-500] baseline_rescan={:.2}ms parsed={} write_txs={} | postfix_rescan={:.2}ms parsed={} write_txs={} (initial_batch_txs={})",
            baseline_elapsed.as_secs_f64() * 1000.0,
            baseline_parsed,
            baseline_txs,
            postfix_elapsed.as_secs_f64() * 1000.0,
            rescan_stats.parsed_files,
            postfix_txs,
            initial_txs
        );

        assert_eq!(baseline_parsed, 500);
        assert_eq!(baseline_txs, 500);
        assert_eq!(rescan_rep.indexed, 500);
        assert_eq!(rescan_stats.parsed_files, 0);
        assert_eq!(postfix_txs, 0);
        assert_eq!(
            postfix_db
                .search_dialogue("Opening quote for film 0499", 5)
                .unwrap()
                .len(),
            1
        );

        let _ = std::fs::remove_dir_all(&base);
    }
}
