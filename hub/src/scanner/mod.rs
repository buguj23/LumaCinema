pub mod nfo;
pub mod subtitles;

use crate::db::{LibraryDb, MediaItem};
use serde::Serialize;
use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::Duration;
use tokio::process::Command as TokioCommand;
use tokio::sync::Semaphore;
use walkdir::WalkDir;

static GLOBAL_THUMB_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static GLOBAL_PREVIEW_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static GLOBAL_BARCODE_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static INFLIGHT_SINGLE_ENRICH: OnceLock<Mutex<HashSet<String>>> = OnceLock::new();
static PENDING_THUMBS: AtomicUsize = AtomicUsize::new(0);
static TMP_FILE_SEQ: AtomicU64 = AtomicU64::new(1);

fn inflight_single_enrich() -> &'static Mutex<HashSet<String>> {
    INFLIGHT_SINGLE_ENRICH.get_or_init(|| Mutex::new(HashSet::new()))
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

struct PendingGuard;
impl Drop for PendingGuard {
    fn drop(&mut self) {
        PENDING_THUMBS.fetch_sub(1, Ordering::AcqRel);
    }
}

const THUMB_CHANNEL_CAPACITY: usize = 64;
const THUMB_WORKER_CONCURRENCY: usize = 4;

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
    "alac", "wav", "ape", "wv", "dsf", "dff", "mp3", "aac", "opus", "ogg",
];

const NON_THUMB_EXTS: &[&str] = &[
    "iso", "strm", "flac", "mp3", "wav", "aac", "opus", "ogg", "alac", "ape", "wv", "dsf", "dff",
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
    for ent in rd.flatten() {
        let p = ent.path();
        let name = ent.file_name().to_string_lossy().to_string();
        if name.starts_with('.') {
            continue;
        }
        // Follow symlinks when browsing local directories so symlinked media drives appear cleanly
        let meta = std::fs::metadata(&p).ok();
        let is_dir = meta.as_ref().map(|m| m.is_dir()).unwrap_or(false);
        let size_bytes = meta.as_ref().map(|m| m.len()).unwrap_or(0);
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
}

/// Instant pure-metadata batch scan (NO synchronous ffmpeg fork inside the scan loop!).
/// Returns `(indexed, pruned, pending_enrichment_jobs)` so both ffprobe stream probing (even for
/// files with local `poster.jpg` or audio-only tracks) and thumbnail generation run asynchronously
/// in a bounded, timeout-protected background worker queue.
pub fn scan_directory(
    db: &LibraryDb,
    root: &Path,
    thumb_cache_dir: &Path,
) -> (usize, usize, Vec<PendingEnrichJob>) {
    if !root.exists() {
        return (0, 0, Vec::new());
    }
    let _ = std::fs::create_dir_all(thumb_cache_dir);
    let root_str = root.to_string_lossy().trim_end_matches('/').to_string();
    let _ = db.add_folder_bookmark("", &root_str);

    let mut batch: Vec<MediaItem> = Vec::new();
    let mut needs_thumb_set: HashSet<String> = HashSet::new();
    let mut dir_cache: HashMap<PathBuf, HashSet<String>> = HashMap::new();

    for entry in WalkDir::new(root)
        .follow_links(false)
        .max_depth(8)
        .into_iter()
        .filter_map(|e| e.ok())
    {
        let path = entry.path();
        if !path.is_file() {
            continue;
        }
        let ext = match path.extension().and_then(|s| s.to_str()) {
            Some(e) => e.to_ascii_lowercase(),
            None => continue,
        };
        if !MEDIA_EXTS.contains(&ext.as_str()) {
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
        let fmeta = entry.metadata().ok();
        let size_bytes = fmeta.as_ref().map(|m| m.len() as i64).unwrap_or(0);
        let mtime_sec = fmeta
            .as_ref()
            .and_then(|m| m.modified().ok())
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

        batch.push(MediaItem {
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
            mtime_sec,
        });
    }

    let (indexed, pruned) = db.batch_sync_folder(&root_str, &batch).unwrap_or((0, 0));
    let _ = db.prune_orphan_thumbnails(thumb_cache_dir);

    // Fast zero-fork sidecar subtitle indexing (.srt/.ass/.ssa/.vtt) for instant Dialogue Jump search
    for item in &batch {
        let sidecars = subtitles::discover_sidecar_subtitles(Path::new(&item.path));
        if !sidecars.is_empty() {
            let mut merged = Vec::new();
            for sub in sidecars.into_iter().take(2) {
                merged.extend(subtitles::parse_subtitle_file(&sub));
                if merged.len() >= 5000 {
                    merged.truncate(5000);
                    break;
                }
            }
            if !merged.is_empty() {
                let _ = db.replace_subtitle_cues(&item.path, &merged);
            }
        }
    }

    // Enqueue background ffprobe + ambient color extraction for ANY media file still missing
    // duration_sec or accent_color (including videos with local poster.jpg and audio-only FLAC/MP3 tracks!).
    let all_paths: Vec<String> = batch.iter().map(|m| m.path.clone()).collect();
    let missing_enrich = db.paths_missing_duration(&all_paths);
    let mut pending_jobs: Vec<PendingEnrichJob> = Vec::new();
    for item in batch {
        let needs_thumb = needs_thumb_set.contains(&item.path);
        if needs_thumb || missing_enrich.contains(&item.path) {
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
            });
        }
    }
    (indexed, pruned, pending_jobs)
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
    let probe = probe_media_info(&job.path).await;
    let mut thumb = if job.needs_thumb {
        generate_thumbnail_with_duration_async(
            &job.path,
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
        thumb = extract_embedded_cover_async(&job.path, &thumb_cache_dir, pic_idx).await;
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
        || probe.duration_sec.is_some()
        || !probe.badges.is_empty()
        || accent.is_some()
    {
        let _ = tokio::task::spawn_blocking(move || {
            db.update_probed_metadata(
                &mp,
                thumb.as_deref(),
                probe.duration_sec,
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
    jobs: Vec<PendingEnrichJob>,
    thumb_cache_dir: PathBuf,
) {
    if jobs.is_empty() {
        return;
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
                    "truehd" => {
                        if profile.contains("atmos") {
                            push_badge("Atmos");
                        } else {
                            push_badge("TrueHD");
                        }
                    }
                    "eac3" if profile.contains("atmos") => push_badge("Atmos"),
                    "dts" if profile.contains("ma") || profile.contains("hd") => {
                        push_badge("DTS-HD")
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
        // Fast CPU linearize + Mobius HDR tone-mapping (output full-range r=pc matching JPEG, ~40ms/frame!)
        let vf_cpu_tm = format!(
            "{thumb_prefix}zscale=t=linear:npl=100,format=gbrpf32le,zscale=p=bt709,tonemap=tonemap=mobius:desat=0,zscale=t=bt709:m=bt709:r=pc,scale={width}:-2:flags=lanczos,format=yuv420p"
        );
        if run_once(vf_cpu_tm).await {
            return true;
        }
    }

    let vf_sdr =
        format!("{thumb_prefix}scale={width}:-2:flags=lanczos:out_range=pc,format=yuv420p");
    run_once(vf_sdr).await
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
    let ss = format!("{target:.2}");
    let smart = safe_ts < 0.5;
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
    if NON_THUMB_EXTS.contains(&ext.as_str()) || !media_path.is_file() {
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
        timestamps.push((i, ts));
    }

    let seed_tag: u32 = if seed == 0 {
        0
    } else {
        ((seed ^ (seed >> 32)) as u32) & 0xffff
    };

    // Extract concurrently (up to 4 ffmpeg workers) so 10 cards appear rapidly
    let sem = std::sync::Arc::new(tokio::sync::Semaphore::new(4));
    let mut handles = Vec::with_capacity(safe_count);
    for (idx, ts) in timestamps {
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
            let ok = if cached {
                true
            } else {
                let ss = format!("{ts:.2}");
                run_ffmpeg_thumb_fast(&mp, &out, Some(&ss), 720, is_hdr).await
            };
            if !ok {
                return None;
            }
            let accent = extract_image_accent_hex(&out)
                .await
                .unwrap_or_else(|| "#d4a853".to_string());
            Some(ForgeFrameCandidate {
                index: idx,
                timestamp_sec: ts,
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

/// Extracts a 120-bin normalized RMS amplitude envelope (0.0..1.0) directly from an audio file
/// via a fast single-pass 4kHz mono PCM pipe so the Ticket Wallet Möbius Visualizer reacts to
/// the movie's authentic soundtrack/dialogue!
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
    let Ok(Ok(out)) = tokio::time::timeout(Duration::from_secs(6), cmd.output()).await else {
        return vec![0.25; n_bins];
    };
    if !out.status.success() || out.stdout.len() < 4 {
        return vec![0.25; n_bins];
    }
    let samples: Vec<f32> = out
        .stdout
        .chunks_exact(2)
        .map(|b| i16::from_le_bytes([b[0], b[1]]) as f32 / 32768.0)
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

/// Extracts a 5–30s fade-in/fade-out audio highlight clip (Opus .ogg with AAC .m4a fallback)
/// from a film at either the ticket's scene timestamp or a fresh random highlight moment,
/// plus its genuine 120-point RMS waveform envelope for beat-reactive Ticket Wallet motion!
pub async fn extract_ticket_audio_clip_async(
    media_path: &Path,
    timestamp_sec: f64,
    random_mode: bool,
    duration_sec: f64,
    cache_dir: &Path,
) -> Result<TicketAudioClip, String> {
    if !media_path.is_file() {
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

    let final_path = if let Some(p) = cached_path {
        p
    } else {
        let input_arg = ffmpeg_input_arg(media_path);
        let ss = format!("{start_ts:.2}");
        let dur_s = format!("{clip_dur:.2}");
        let fade_in = (clip_dur * 0.15).min(0.6);
        let fade_out_dur = (clip_dur * 0.2).min(1.1);
        let fade_out_st = (clip_dur - fade_out_dur).max(0.0);
        let af = format!(
            "afade=t=in:st=0:d={fade_in:.2},afade=t=out:st={fade_out_st:.2}:d={fade_out_dur:.2}"
        );

        let run_encode = |out_p: &Path, codec: &str| {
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
                    "-ss",
                    &ss,
                    "-i",
                    &input_arg,
                    "-t",
                    &dur_s,
                    "-vn",
                    "-sn",
                    "-dn",
                    "-ac",
                    "2",
                    "-ar",
                    "48000",
                    "-af",
                    &af,
                    "-c:a",
                    codec,
                    "-b:a",
                    "128k",
                ])
                .arg(out_p);
            cmd
        };

        let mut opus_cmd = run_encode(&ogg_path, "libopus");
        let opus_ok = matches!(
            tokio::time::timeout(Duration::from_secs(12), opus_cmd.status()).await,
            Ok(Ok(st)) if st.success()
        ) && ogg_path.metadata().map(|m| m.len() > 256).unwrap_or(false);

        if opus_ok {
            ogg_path
        } else {
            let _ = std::fs::remove_file(&ogg_path);
            let mut aac_cmd = run_encode(&m4a_path, "aac");
            let aac_ok = matches!(
                tokio::time::timeout(Duration::from_secs(12), aac_cmd.status()).await,
                Ok(Ok(st)) if st.success()
            ) && m4a_path.metadata().map(|m| m.len() > 256).unwrap_or(false);
            if aac_ok {
                m4a_path
            } else {
                let _ = std::fs::remove_file(&m4a_path);
                return Err("音频片段提取失败，请检查 ffmpeg 编解码支持".to_string());
            }
        }
    };

    let waveform = extract_audio_waveform_bins(&final_path, 120).await;

    // Keep audio cache bounded (max 40 MiB / 32 clips)
    let ad_prune = audio_dir.clone();
    let _ =
        tokio::task::spawn_blocking(move || prune_scrub_cache_dir(&ad_prune, 40 * 1024 * 1024, 32))
            .await;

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
    if key.is_empty() || !media_path.is_file() {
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

        let _ = std::fs::create_dir_all(&thumb_cache_dir);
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
    if out.is_file() && out.metadata().map(|m| m.len() > 256).unwrap_or(false) {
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

/// Fast on-demand scrubber frame preview (cached by 2-second bucket in `cache_dir/scrub/` with LRU cap).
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
    let (_, is_hdr) = probe_duration_and_hdr(media_path).await;
    if run_ffmpeg_thumb(media_path, &out, Some(&ss), 240, false, is_hdr).await {
        let sd_prune = scrub_dir.clone();
        let _ = tokio::task::spawn_blocking(move || {
            let _ = prune_scrub_cache_dir(&sd_prune, 100 * 1024 * 1024, 300);
        })
        .await;
        return Some(out.to_string_lossy().to_string());
    }
    None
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

    for px in rgb.chunks_exact(3) {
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

async fn sample_single_frame_color(
    media_path: &Path,
    timestamp_sec: f64,
    is_hdr: bool,
) -> Option<String> {
    let ts = format!("{timestamp_sec:.2}");
    let run = |vf: &'static str| {
        let mp = media_path.to_path_buf();
        let ts_c = ts.clone();
        async move {
            let input_arg = ffmpeg_input_arg(&mp);
            let mut cmd = TokioCommand::new("ffmpeg");
            cmd.kill_on_drop(true)
                .stdin(Stdio::null())
                .stderr(Stdio::null())
                .args([
                    "-hide_banner",
                    "-loglevel",
                    "error",
                    "-ss",
                    &ts_c,
                    "-i",
                    &input_arg,
                    "-frames:v",
                    "1",
                    "-vf",
                    vf,
                    "-f",
                    "rawvideo",
                    "-pix_fmt",
                    "rgb24",
                    "pipe:1",
                ]);
            let out = tokio::time::timeout(Duration::from_secs(3), cmd.output())
                .await
                .ok()?
                .ok()?;
            if out.status.success() && out.stdout.len() >= 3 {
                return dominant_rgb_hex(&out.stdout);
            }
            None
        }
    };

    if is_hdr {
        // Fast CPU area-downscale + exact linear PQ/HLG -> BT.709 Mobius tone-mapping (~35ms vs 1.6s Vulkan cold-init per subprocess!)
        if let Some(hex) = run(
            "scale=32:18:flags=area,zscale=t=linear:npl=100,format=gbrpf32le,zscale=p=bt709,tonemap=tonemap=mobius:desat=0,zscale=t=bt709:m=bt709:r=pc,format=rgb24",
        )
        .await
        {
            return Some(hex);
        }
    }
    run("scale=16:9:flags=area").await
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

/// Helper: convert Oklab (L, a, b) -> hex "#rrggbb"
fn oklab_to_hex(l_ok: f64, a_ok: f64, b_ok: f64) -> String {
    let l_ = l_ok + 0.3963377774 * a_ok + 0.2158037573 * b_ok;
    let m_ = l_ok - 0.1055613458 * a_ok - 0.0638541728 * b_ok;
    let s_ = l_ok - 0.0894841775 * a_ok - 1.2914855480 * b_ok;
    let l = l_ * l_ * l_;
    let m = m_ * m_ * m_;
    let s = s_ * s_ * s_;
    let r = (4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s).clamp(0.0, 1.0);
    let g = (-1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s).clamp(0.0, 1.0);
    let b = (-0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s).clamp(0.0, 1.0);
    let to_srgb = |c: f64| -> u8 {
        let v = if c <= 0.0031308 {
            12.92 * c
        } else {
            1.055 * c.powf(1.0 / 2.4) - 0.055
        };
        (v.clamp(0.0, 1.0) * 255.0).round() as u8
    };
    format!("#{:02x}{:02x}{:02x}", to_srgb(r), to_srgb(g), to_srgb(b))
}

/// Extracts TRUE full-duration 96-slice HD Movie Barcode by probing duration + HDR transfer,
/// sampling 32 evenly fast-seeking keyframes across `[3%..97%]` (globally bounded parallelism
/// and timeline-preserving gap fill), and perceptually upsampling in Oklab to 96 continuous slices!
pub async fn extract_real_movie_barcode_async(media_path: &Path) -> Vec<String> {
    if !media_path.is_file() {
        return Vec::new();
    }
    const KEYFRAMES: usize = 32;
    const TARGET_SLICES: usize = 96;

    let (dur, is_hdr) = probe_duration_and_hdr(media_path).await;
    let sem = barcode_semaphore();
    let mut tasks = Vec::with_capacity(KEYFRAMES);

    for i in 0..KEYFRAMES {
        let ratio = 0.03 + 0.94 * (i as f64) / ((KEYFRAMES - 1) as f64);
        let ts = (dur * ratio).max(0.0);
        let p = media_path.to_path_buf();
        let sem_c = sem.clone();
        tasks.push(tokio::spawn(async move {
            let _permit = sem_c.acquire_owned().await.ok()?;
            sample_single_frame_color(&p, ts, is_hdr).await
        }));
    }

    let mut slots: Vec<Option<String>> = Vec::with_capacity(KEYFRAMES);
    for t in tasks {
        slots.push(t.await.ok().flatten());
    }
    if slots.iter().all(Option::is_none) {
        return Vec::new();
    }

    // Preserve exact temporal alignment: fill any missed slot from its nearest valid timeline neighbor
    let mut keyframes = Vec::with_capacity(KEYFRAMES);
    for i in 0..KEYFRAMES {
        if let Some(ref c) = slots[i] {
            keyframes.push(c.clone());
        } else {
            let mut found = None;
            for dist in 1..KEYFRAMES {
                if i >= dist
                    && let Some(ref left) = slots[i - dist]
                {
                    found = Some(left.clone());
                    break;
                }
                if i + dist < KEYFRAMES
                    && let Some(ref right) = slots[i + dist]
                {
                    found = Some(right.clone());
                    break;
                }
            }
            keyframes.push(found.unwrap_or_else(|| "#1e293b".into()));
        }
    }

    // Perceptually upsample 32 real keyframe colors -> 96 continuous HD Movie Barcode slices in Oklab
    let ok_keys: Vec<(f64, f64, f64)> = keyframes.iter().map(|h| hex_to_oklab(h)).collect();
    let mut colors = Vec::with_capacity(TARGET_SLICES);
    for idx in 0..TARGET_SLICES {
        let pos = (idx as f64) * ((KEYFRAMES - 1) as f64) / ((TARGET_SLICES - 1) as f64);
        let i0 = (pos.floor() as usize).min(KEYFRAMES - 1);
        let i1 = (i0 + 1).min(KEYFRAMES - 1);
        let t = pos - (i0 as f64);
        if t <= 1e-6 || i0 == i1 {
            colors.push(keyframes[i0].clone());
        } else {
            let (l0, a0, b0) = ok_keys[i0];
            let (l1, a1, b1) = ok_keys[i1];
            colors.push(oklab_to_hex(
                l0 + (l1 - l0) * t,
                a0 + (a1 - a0) * t,
                b0 + (b1 - b0) * t,
            ));
        }
    }
    colors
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

async fn extract_image_accent_hex(image_path: &Path) -> Option<String> {
    if !image_path.is_file() {
        return None;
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

/// Strip leading release group tags `[H-Enc]` and trailing technical parentheticals `(BDRip 1080p HEVC FLAC)`
/// for natural space-separated anime/BDRip filenames while keeping subtitles like `- Reply (かぐや＆彩葉 ver.) MV` intact!
fn clean_natural_title(stem: &str) -> Option<String> {
    // Only engage natural mode when stem already uses spaces (not dot-delimited scene releases like `A.B.C.2020.1080p`)
    if !stem.contains(' ') {
        return None;
    }
    let mut s = stem.trim().to_string();
    // Strip leading [Group] tags
    while s.starts_with('[')
        && let Some(end) = s.find(']')
    {
        s = s[end + 1..].trim_start().to_string();
    }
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
                            "FLAC" | "AAC" | "10BIT" | "MA10P"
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
                            "FLAC" | "AAC" | "10BIT" | "MA10P"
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

/// Token-boundary-aware filename parser:
/// - Preserves intra-word hyphens in titles (`WALL-E`, `Spider-Man`, `Spider-Verse`)
/// - Preserves natural anime subtitles (`Chou Kaguya-hime! - Reply (かぐや＆彩葉 ver.) MV`)
/// - Never misclassifies DVDRip / Adventure / Advance as Dolby Vision
/// - Never misclassifies bare TrueHD 5.1/7.1 as Atmos
/// - Picks the LAST valid release year before technical tags, so titles containing years
///   like `Wonder.Woman.1984.2020`, `Blade.Runner.2022.Black.Out.2017`, `2001.A.Space.Odyssey.1968`
///   preserve the embedded title year accurately!
/// - Recognizes `S01E01`, `S1E1`, `S01E01E02`, `1x05`, `02x12`
pub fn parse_filename_metadata(stem: &str, ext: &str) -> ParsedMeta {
    // Split on common delimiters EXCEPT hyphen so `WALL-E` and `Spider-Man` stay intact;
    // trim leading/trailing hyphens on each token, and split hyphen-attached release tags (e.g. `WEB-DL`, `Title-1080p`).
    let mut tokens: Vec<&str> = Vec::new();
    for raw in stem.split(['.', '_', ' ', '[', ']', '(', ')', '{', '}']) {
        let t = raw.trim_matches('-');
        if t.is_empty() {
            continue;
        }
        if t.contains('-') {
            let upper_whole = t.to_ascii_uppercase();
            if upper_whole == "WEB-DL"
                || upper_whole == "BLU-RAY"
                || upper_whole == "DTS-HD"
                || upper_whole == "DTS-X"
                || upper_whole == "10-BIT"
            {
                tokens.push(t);
                continue;
            }
            // If any hyphen sub-part is a known tech tag, release year, or SxxExx, split on '-'
            let parts: Vec<&str> = t.split('-').filter(|s| !s.is_empty()).collect();
            let has_tech_part = parts.iter().any(|p| {
                let u = p.to_ascii_uppercase();
                is_tech_tag(&u) || parse_season_episode(&u).is_some()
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
    let upper_tokens: Vec<String> = tokens.iter().map(|t| t.to_ascii_uppercase()).collect();

    let mut badges: Vec<String> = Vec::new();
    let has_tok = |target: &str| upper_tokens.iter().any(|t| t == target);

    if has_tok("4320P") || has_tok("8K") {
        badges.push("8K".into());
    } else if has_tok("2160P") || has_tok("4K") || has_tok("UHD") {
        badges.push("4K".into());
    } else if has_tok("1080P") {
        badges.push("1080P".into());
    } else if has_tok("720P") {
        badges.push("720P".into());
    }

    let is_dv = has_tok("DV")
        || has_tok("DOVI")
        || upper_tokens
            .windows(2)
            .any(|w| w[0] == "DOLBY" && w[1] == "VISION");
    if is_dv {
        badges.push("DV".into());
    }

    if has_tok("HDR10+") || has_tok("HDR10PLUS") {
        badges.push("HDR10+".into());
    } else if has_tok("HLG") {
        badges.push("HLG".into());
    } else if has_tok("HDR10") || has_tok("HDR") {
        badges.push("HDR".into());
    }

    if has_tok("HEVC") || has_tok("H265") || has_tok("X265") {
        badges.push("HEVC".into());
    } else if has_tok("AV1") {
        badges.push("AV1".into());
    }

    if has_tok("10BIT") || has_tok("10-BIT") || has_tok("MA10P") || has_tok("HI10P") {
        badges.push("10-bit".into());
    }

    // Non-exclusive audio badges so multi-track releases (e.g. Atmos + FLAC / TrueHD + DTS-HD) keep all tags!
    if has_tok("ATMOS") || has_tok("DDPA") {
        badges.push("Atmos".into());
    } else if has_tok("TRUEHD") {
        badges.push("TrueHD".into());
    }
    if has_tok("FLAC") {
        badges.push("FLAC".into());
    }
    if has_tok("DTS-HD") || has_tok("DTS-X") {
        badges.push("DTS-HD".into());
    }
    if has_tok("REMUX") || ext == "iso" {
        badges.push("Remux".into());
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

    let mut season_episode: Option<String> = None;
    let mut tech_cut = tokens.len();

    for (idx, u) in upper_tokens.iter().enumerate() {
        if season_episode.is_none()
            && let Some(ep) = parse_season_episode(u)
        {
            season_episode = Some(ep);
            tech_cut = tech_cut.min(idx);
            continue;
        }
        if is_tech_tag(u) {
            tech_cut = tech_cut.min(idx);
        }
    }

    // Pick the LAST 4-digit release year token in `1..tech_cut` so years embedded inside
    // movie titles (`Wonder Woman 1984 (2020)`, `Blade Runner 2022 Black Out (2017)`) stay intact!
    let mut year: Option<i32> = None;
    let mut cut_index = tech_cut;
    for (idx, u) in upper_tokens.iter().enumerate().take(tech_cut).skip(1) {
        if u.len() == 4
            && u.chars().all(|c| c.is_ascii_digit())
            && let Ok(y) = u.parse::<i32>()
            && (1900..=2099).contains(&y)
        {
            year = Some(y);
            cut_index = idx;
        }
    }

    let title = if season_episode.is_none()
        && year.is_none()
        && tech_cut == tokens.len()
        && let Some(nat) = clean_natural_title(stem)
    {
        nat
    } else if cut_index == 0 || tokens.is_empty() {
        clean_natural_title(stem).unwrap_or_else(|| stem.replace('.', " "))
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
            | "2160P"
            | "1080P"
            | "720P"
            | "4K"
            | "UHD"
            | "REMUX"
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
            | "DV"
            | "DOVI"
            | "DVDRIP"
            | "X264"
            | "X265"
            | "H264"
            | "H265"
            | "HEVC"
            | "AV1"
            | "10BIT"
            | "10-BIT"
            | "MA10P"
            | "HI10P"
            | "FLAC"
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
                "libx264",
                "-preset",
                "ultrafast",
                &tmp.to_string_lossy(),
            ])
            .status()
            .expect("ffmpeg must be installed");
        assert!(st.success());

        let bars = extract_real_movie_barcode_async(&tmp).await;
        let _ = std::fs::remove_file(&tmp);

        assert_eq!(bars.len(), 96);
        // First bars (t=2s) are black; second-half bars (t>30s) MUST be bright red, proving full-duration 96-slice HD sampling!
        let red_count = bars
            .iter()
            .filter(|hex| {
                u8::from_str_radix(&hex[1..3], 16).unwrap_or(0) > 180
                    && u8::from_str_radix(&hex[3..5], 16).unwrap_or(255) < 40
            })
            .count();
        assert!(
            red_count >= 38,
            "Expected >=38 red bars from second half of 60s clip, got {red_count}"
        );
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
                "libx264",
                "-preset",
                "ultrafast",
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
}
