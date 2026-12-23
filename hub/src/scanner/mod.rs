use crate::db::{LibraryDb, MediaItem};
use serde::Serialize;
use std::path::{Path, PathBuf};
use std::sync::{Arc, OnceLock};
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::time::Duration;
use tokio::process::Command as TokioCommand;
use tokio::sync::Semaphore;
use walkdir::WalkDir;

static GLOBAL_THUMB_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static GLOBAL_PREVIEW_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static PENDING_THUMBS: AtomicUsize = AtomicUsize::new(0);
static TMP_FILE_SEQ: AtomicU64 = AtomicU64::new(1);

fn thumb_semaphore() -> Arc<Semaphore> {
    GLOBAL_THUMB_SEM.get_or_init(|| Arc::new(Semaphore::new(2))).clone()
}

fn preview_semaphore() -> Arc<Semaphore> {
    GLOBAL_PREVIEW_SEM.get_or_init(|| Arc::new(Semaphore::new(2))).clone()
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

const MEDIA_EXTS: &[&str] = &[
    "mkv", "mp4", "m4v", "mov", "ts", "m2ts", "webm", "avi", "flv", "wmv", "iso", "strm",
    "flac", "alac", "wav", "ape", "wv", "dsf", "dff", "mp3", "aac", "opus", "ogg",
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
        let meta = ent.metadata().ok();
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
    cache_dir.join(format!("thumb_{h:016x}.jpg"))
}

/// Instant pure-metadata batch scan (NO synchronous ffmpeg fork inside the scan loop!).
/// Returns `(indexed, pruned, missing_thumbnail_paths)` so thumbnails are generated
/// asynchronously in a bounded, timeout-protected background worker queue.
pub fn scan_directory(db: &LibraryDb, root: &Path, thumb_cache_dir: &Path) -> (usize, usize, Vec<PathBuf>) {
    if !root.exists() {
        return (0, 0, Vec::new());
    }
    let _ = std::fs::create_dir_all(thumb_cache_dir);
    let root_str = root.to_string_lossy().trim_end_matches('/').to_string();
    let _ = db.add_folder_bookmark("", &root_str);

    let mut batch: Vec<MediaItem> = Vec::new();
    let mut pending_thumbs: Vec<PathBuf> = Vec::new();

    for entry in WalkDir::new(root)
        .follow_links(true)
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

        let file_name = path.file_stem().and_then(|s| s.to_str()).unwrap_or("Untitled");
        let meta = parse_filename_metadata(file_name, &ext);
        let size_bytes = entry.metadata().map(|m| m.len() as i64).unwrap_or(0);
        let (mut poster_path, backdrop_path) = find_local_artwork(path, file_name);

        if poster_path.is_empty() && !NON_THUMB_EXTS.contains(&ext.as_str()) {
            let cached = thumb_cache_path(path, thumb_cache_dir);
            if cached.is_file() && cached.metadata().map(|m| m.len() > 256).unwrap_or(false) {
                poster_path = cached.to_string_lossy().to_string();
            } else {
                pending_thumbs.push(path.to_path_buf());
            }
        }

        batch.push(MediaItem {
            id: 0,
            path: path.to_string_lossy().to_string(),
            title: meta.title,
            year: meta.year,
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
        });
    }

    let (indexed, pruned) = db.batch_sync_folder(&root_str, &batch).unwrap_or((0, 0));
    if pruned > 0 {
        let _ = db.prune_orphan_thumbnails(thumb_cache_dir);
    }
    (indexed, pruned, pending_thumbs)
}

/// Spawns globally bounded background thumbnail generation (max 2 concurrent ffmpeg workers
/// across ALL scans, atomic `.tmp` rename, 5s hard timeout each, live pending counter).
pub fn spawn_background_thumbnails(db: LibraryDb, paths: Vec<PathBuf>, thumb_cache_dir: PathBuf) {
    if paths.is_empty() {
        return;
    }
    PENDING_THUMBS.fetch_add(paths.len(), Ordering::AcqRel);
    tokio::spawn(async move {
        let _ = std::fs::create_dir_all(&thumb_cache_dir);
        let sem = thumb_semaphore();
        let mut handles = Vec::with_capacity(paths.len());

        for media_path in paths {
            let db_c = db.clone();
            let cache_c = thumb_cache_dir.clone();
            let sem_c = sem.clone();
            handles.push(tokio::spawn(async move {
                let _pending_guard = PendingGuard;
                let Ok(_permit) = sem_c.acquire_owned().await else {
                    return;
                };
                if let Some(thumb) = generate_thumbnail_async(&media_path, &cache_c).await {
                    let mp = media_path.to_string_lossy().to_string();
                    let _ = tokio::task::spawn_blocking(move || db_c.update_poster_path(&mp, &thumb)).await;
                }
            }));
        }

        for h in handles {
            let _ = h.await;
        }
    });
}

async fn run_ffmpeg_thumb(media_path: &Path, out: &Path, seek_sec: Option<&str>, width: u32) -> bool {
    let seq = TMP_FILE_SEQ.fetch_add(1, Ordering::Relaxed);
    let tmp = out.with_extension(format!("tmp.{}.{seq}.jpg", std::process::id()));
    let vf = format!("scale={width}:-2:flags=fast_bilinear,format=yuvj420p");

    let mut cmd = TokioCommand::new("ffmpeg");
    cmd.kill_on_drop(true)
        .args(["-y", "-hide_banner", "-loglevel", "error"]);
    if let Some(ss) = seek_sec {
        cmd.args(["-ss", ss]);
    }
    cmd.args([
        "-i",
        &media_path.to_string_lossy(),
        "-frames:v",
        "1",
        "-vf",
        &vf,
        "-q:v",
        "4",
        &tmp.to_string_lossy(),
    ]);

    let ok = match tokio::time::timeout(Duration::from_secs(5), cmd.status()).await {
        Ok(Ok(st)) => st.success() && tmp.is_file() && tmp.metadata().map(|m| m.len() > 256).unwrap_or(false),
        _ => false,
    };
    if ok {
        if std::fs::rename(&tmp, out).is_ok() {
            return true;
        }
        // Fallback if target already appeared concurrently from another worker
        let _ = std::fs::remove_file(&tmp);
        return out.is_file() && out.metadata().map(|m| m.len() > 256).unwrap_or(false);
    }
    let _ = std::fs::remove_file(&tmp);
    false
}

pub async fn generate_thumbnail_async(media_path: &Path, cache_dir: &Path) -> Option<String> {
    let out = thumb_cache_path(media_path, cache_dir);
    if out.is_file() && out.metadata().map(|m| m.len() > 256).unwrap_or(false) {
        return Some(out.to_string_lossy().to_string());
    }
    if run_ffmpeg_thumb(media_path, &out, Some("3"), 480).await {
        return Some(out.to_string_lossy().to_string());
    }
    if run_ffmpeg_thumb(media_path, &out, None, 480).await {
        return Some(out.to_string_lossy().to_string());
    }
    None
}

/// Fast on-demand scrubber frame preview (cached by 2-second bucket in `cache_dir/scrub/`).
pub async fn generate_scrubber_frame_async(media_path: &Path, timestamp_sec: f64, cache_dir: &Path) -> Option<String> {
    if !media_path.is_file() {
        return None;
    }
    let scrub_dir = cache_dir.join("scrub");
    let _ = std::fs::create_dir_all(&scrub_dir);
    let bucket = ((timestamp_sec.max(0.0) / 2.0).round() as u64) * 2;
    let mut h: u64 = 14695981039346656037;
    for b in media_path.to_string_lossy().as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(1099511628211);
    }
    let out = scrub_dir.join(format!("scrub_{h:016x}_{bucket}.jpg"));
    if out.is_file() && out.metadata().map(|m| m.len() > 256).unwrap_or(false) {
        return Some(out.to_string_lossy().to_string());
    }
    let _permit = preview_semaphore().acquire_owned().await.ok()?;
    let ss = format!("{bucket}");
    if run_ffmpeg_thumb(media_path, &out, Some(&ss), 240).await {
        return Some(out.to_string_lossy().to_string());
    }
    None
}

async fn probe_duration_and_hdr(media_path: &Path) -> (f64, bool) {
    let mut cmd = TokioCommand::new("ffprobe");
    cmd.kill_on_drop(true).args([
        "-v",
        "error",
        "-select_streams",
        "v:0",
        "-show_entries",
        "format=duration:stream=color_transfer",
        "-of",
        "default=noprint_wrappers=1",
        &media_path.to_string_lossy(),
    ]);
    let Ok(Ok(out)) = tokio::time::timeout(Duration::from_secs(3), cmd.output()).await else {
        return (12.0, false);
    };
    if !out.status.success() {
        return (12.0, false);
    }
    let s = String::from_utf8_lossy(&out.stdout);
    let mut dur = 12.0f64;
    let mut is_hdr = false;
    for line in s.lines() {
        let trimmed = line.trim();
        if let Some(v) = trimmed.strip_prefix("duration=") {
            if let Ok(d) = v.trim().parse::<f64>()
                && d.is_finite()
                && d > 0.5
            {
                dur = d;
            }
        } else if let Some(v) = trimmed.strip_prefix("color_transfer=") {
            let ct = v.trim().to_ascii_lowercase();
            if ct == "smpte2084" || ct == "arib-std-b67" {
                is_hdr = true;
            }
        }
    }
    (dur, is_hdr)
}

async fn sample_single_frame_color(media_path: &Path, timestamp_sec: f64, is_hdr: bool) -> Option<String> {
    let ts = format!("{timestamp_sec:.2}");
    let run = |vf: &'static str| {
        let mp = media_path.to_path_buf();
        let ts_c = ts.clone();
        async move {
            let mut cmd = TokioCommand::new("ffmpeg");
            cmd.kill_on_drop(true).args([
                "-hide_banner",
                "-loglevel",
                "error",
                "-ss",
                &ts_c,
                "-i",
                &mp.to_string_lossy(),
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
                return Some(format!("#{:02x}{:02x}{:02x}", out.stdout[0], out.stdout[1], out.stdout[2]));
            }
            None
        }
    };

    if is_hdr {
        // Tone-map PQ/HLG to SDR Rec.709 before averaging so HDR barcodes aren't washed-out gray
        if let Some(hex) = run(
            "zscale=t=linear:npl=100,format=gbrpf32le,zscale=p=bt709,tonemap=tonemap=hable:desat=0,zscale=t=bt709:m=bt709:r=tv,format=rgb24,scale=1:1:flags=area",
        )
        .await
        {
            return Some(hex);
        }
    }
    run("scale=1:1:flags=area").await
}

/// Extracts TRUE full-duration 12-point Movie Barcode by probing duration + HDR transfer
/// and evenly fast-seeking across `[5%..95%]` of the entire film (bounded parallelism & timeouts).
pub async fn extract_real_movie_barcode_async(media_path: &Path) -> Vec<String> {
    if !media_path.is_file() {
        return Vec::new();
    }
    let (dur, is_hdr) = probe_duration_and_hdr(media_path).await;
    let sem = Arc::new(Semaphore::new(4));
    let mut tasks = Vec::with_capacity(12);

    for i in 0..12 {
        let ratio = 0.05 + 0.90 * (i as f64) / 11.0;
        let ts = (dur * ratio).max(0.0);
        let p = media_path.to_path_buf();
        let sem_c = sem.clone();
        tasks.push(tokio::spawn(async move {
            let _permit = sem_c.acquire_owned().await.ok()?;
            sample_single_frame_color(&p, ts, is_hdr).await
        }));
    }

    let mut colors = Vec::with_capacity(12);
    for t in tasks {
        if let Ok(Some(hex)) = t.await {
            colors.push(hex);
        }
    }
    if colors.is_empty() {
        return Vec::new();
    }
    while colors.len() < 12 {
        let last = colors[colors.len() - 1].clone();
        colors.push(last);
    }
    colors
}

fn find_local_artwork(media_path: &Path, stem: &str) -> (String, String) {
    let parent = match media_path.parent() {
        Some(p) => p,
        None => return (String::new(), String::new()),
    };
    let exts = ["jpg", "jpeg", "png", "webp"];
    let mut poster = String::new();
    let mut backdrop = String::new();

    for name in [
        format!("{stem}-poster"),
        stem.to_string(),
        "poster".into(),
        "folder".into(),
        "cover".into(),
    ] {
        for ext in exts {
            let p = parent.join(format!("{name}.{ext}"));
            if p.is_file() {
                poster = p.to_string_lossy().to_string();
                break;
            }
        }
        if !poster.is_empty() {
            break;
        }
    }

    for name in [format!("{stem}-fanart"), "fanart".into(), "backdrop".into()] {
        for ext in exts {
            let p = parent.join(format!("{name}.{ext}"));
            if p.is_file() {
                backdrop = p.to_string_lossy().to_string();
                break;
            }
        }
        if !backdrop.is_empty() {
            break;
        }
    }

    (poster, backdrop)
}

pub struct ParsedMeta {
    pub title: String,
    pub year: Option<i32>,
    pub season_episode: Option<String>,
    pub badges: Vec<String>,
}

/// Token-boundary-aware filename parser:
/// - Preserves intra-word hyphens in titles (`WALL-E`, `Spider-Man`, `Spider-Verse`)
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
            if upper_whole == "WEB-DL" || upper_whole == "BLU-RAY" || upper_whole == "DTS-HD" || upper_whole == "DTS-X" {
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

    let mut badges = Vec::new();
    let has_tok = |target: &str| upper_tokens.iter().any(|t| t == target);

    if has_tok("2160P") || has_tok("4K") || has_tok("UHD") {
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
    } else if has_tok("HDR10") || has_tok("HDR") || has_tok("HLG") {
        badges.push("HDR".into());
    }

    if has_tok("ATMOS") || has_tok("DDPA") {
        badges.push("Atmos".into());
    }
    if has_tok("REMUX") || ext == "iso" {
        badges.push("Remux".into());
    }
    if matches!(ext, "flac" | "alac" | "wav" | "ape" | "wv" | "dsf" | "dff") {
        badges.push("Hi-Res".into());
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
            && (1920..=2035).contains(&y)
        {
            year = Some(y);
            cut_index = idx;
        }
    }

    let title = if cut_index == 0 || tokens.is_empty() {
        stem.replace('.', " ")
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
        "2160P"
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
            | "DV"
            | "DOVI"
            | "DVDRIP"
            | "X264"
            | "X265"
            | "H264"
            | "H265"
            | "HEVC"
            | "AV1"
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
        let rest_valid = rest
            .split('E')
            .all(|seg| !seg.is_empty() && seg.len() <= 3 && seg.chars().all(|c| c.is_ascii_digit()));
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
        let sm = parse_filename_metadata("Spider-Man.Across.the.Spider-Verse.2023.2160p.HDR", "mkv");
        assert_eq!(sm.title, "Spider-Man Across the Spider-Verse");
        assert_eq!(sm.year, Some(2023));

        let we = parse_filename_metadata("WALL-E.2008.1080p", "mkv");
        assert_eq!(we.title, "WALL-E");
        assert_eq!(we.year, Some(2008));
    }

    #[tokio::test]
    async fn barcode_samples_entire_duration_not_just_first_24s() {
        // Generate a 60s video: 26s pure black intro + 34s pure red
        let tmp = std::env::temp_dir().join(format!("luma_barcode_test_{}.mkv", std::process::id()));
        let st = std::process::Command::new("ffmpeg")
            .args([
                "-y", "-hide_banner", "-loglevel", "error",
                "-f", "lavfi", "-i", "color=c=black:s=160x90:r=5:d=26",
                "-f", "lavfi", "-i", "color=c=red:s=160x90:r=5:d=34",
                "-filter_complex", "[0:v][1:v]concat=n=2:v=1:a=0[v]",
                "-map", "[v]", "-c:v", "libx264", "-preset", "ultrafast",
                &tmp.to_string_lossy(),
            ])
            .status()
            .expect("ffmpeg must be installed");
        assert!(st.success());

        let bars = extract_real_movie_barcode_async(&tmp).await;
        let _ = std::fs::remove_file(&tmp);

        assert_eq!(bars.len(), 12);
        // First bar (t=3s) is black; last bars (t>30s) MUST be bright red, proving full-duration sampling!
        let red_count = bars
            .iter()
            .filter(|hex| {
                u8::from_str_radix(&hex[1..3], 16).unwrap_or(0) > 180
                    && u8::from_str_radix(&hex[3..5], 16).unwrap_or(255) < 40
            })
            .count();
        assert!(red_count >= 5, "Expected >=5 red bars from second half of 60s clip, got {bars:?}");
    }
}
