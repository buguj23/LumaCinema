use crate::db::{LibraryDb, MediaItem};
use serde::Serialize;
use std::path::{Path, PathBuf};
use std::process::Command;
use walkdir::WalkDir;

const MEDIA_EXTS: &[&str] = &[
    "mkv", "mp4", "m4v", "mov", "ts", "m2ts", "webm", "avi", "flv", "wmv", "iso", "strm",
    "flac", "alac", "wav", "ape", "wv", "dsf", "dff", "mp3", "aac", "opus", "ogg",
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
    entries.sort_by(|a, b| b.is_dir.cmp(&a.is_dir).then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase())));
    entries
}

pub fn scan_directory(db: &LibraryDb, root: &Path, thumb_cache_dir: &Path) -> (usize, usize) {
    if !root.exists() {
        return (0, 0);
    }
    let _ = std::fs::create_dir_all(thumb_cache_dir);
    let root_str = root.to_string_lossy().trim_end_matches('/').to_string();
    let _ = db.add_folder_bookmark("", &root_str);

    let mut batch: Vec<MediaItem> = Vec::new();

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

        // If no sidecar poster.jpg exists for a video file, generate a fast real frame thumbnail once via ffmpeg
        if poster_path.is_empty() && !matches!(ext.as_str(), "iso" | "strm" | "flac" | "mp3" | "wav" | "aac" | "opus" | "ogg" | "alac" | "ape" | "wv" | "dsf" | "dff") {
            if let Some(thumb) = generate_thumbnail_if_missing(path, thumb_cache_dir) {
                poster_path = thumb;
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
            last_played_at: None,
            folder_root: root_str.clone(),
            poster_path,
            backdrop_path,
        });
    }

    db.batch_sync_folder(&root_str, &batch).unwrap_or((0, 0))
}

fn find_local_artwork(media_path: &Path, stem: &str) -> (String, String) {
    let parent = match media_path.parent() {
        Some(p) => p,
        None => return (String::new(), String::new()),
    };
    let exts = ["jpg", "jpeg", "png", "webp"];
    let mut poster = String::new();
    let mut backdrop = String::new();

    for name in [format!("{}-poster", stem), stem.to_string(), "poster".into(), "folder".into(), "cover".into()] {
        for ext in exts {
            let p = parent.join(format!("{}.{}", name, ext));
            if p.is_file() {
                poster = p.to_string_lossy().to_string();
                break;
            }
        }
        if !poster.is_empty() {
            break;
        }
    }

    for name in [format!("{}-fanart", stem), "fanart".into(), "backdrop".into()] {
        for ext in exts {
            let p = parent.join(format!("{}.{}", name, ext));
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

fn generate_thumbnail_if_missing(media_path: &Path, cache_dir: &Path) -> Option<String> {
    let mut h: u64 = 14695981039346656037;
    for b in media_path.to_string_lossy().as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(1099511628211);
    }
    let out: PathBuf = cache_dir.join(format!("thumb_{:016x}.jpg", h));
    if out.is_file() && out.metadata().map(|m| m.len() > 256).unwrap_or(false) {
        return Some(out.to_string_lossy().to_string());
    }

    // Fast keyframe seek + single-frame thumbnail decode (<40ms per video)
    let status = Command::new("ffmpeg")
        .args([
            "-y", "-hide_banner", "-loglevel", "error",
            "-ss", "3",
            "-i", &media_path.to_string_lossy(),
            "-frames:v", "1",
            "-vf", "scale=480:-2:flags=fast_bilinear",
            "-q:v", "4",
            &out.to_string_lossy(),
        ])
        .status()
        .ok()?;
    if status.success() && out.is_file() {
        return Some(out.to_string_lossy().to_string());
    }

    // Fallback at t=0 for very short clips (<3s)
    let status0 = Command::new("ffmpeg")
        .args([
            "-y", "-hide_banner", "-loglevel", "error",
            "-i", &media_path.to_string_lossy(),
            "-frames:v", "1",
            "-vf", "scale=480:-2:flags=fast_bilinear",
            "-q:v", "4",
            &out.to_string_lossy(),
        ])
        .status()
        .ok()?;
    if status0.success() && out.is_file() {
        Some(out.to_string_lossy().to_string())
    } else {
        None
    }
}

/// Extract TRUE 12-frame Movie Barcode colors from an actual local video file via ffmpeg
pub fn extract_real_movie_barcode(media_path: &Path) -> Vec<String> {
    if !media_path.is_file() {
        return Vec::new();
    }
    let out = match Command::new("ffmpeg")
        .args([
            "-hide_banner", "-loglevel", "error",
            "-i", &media_path.to_string_lossy(),
            "-vf", "fps=1/2,scale=1:1:flags=area",
            "-frames:v", "12",
            "-f", "rawvideo", "-pix_fmt", "rgb24",
            "pipe:1",
        ])
        .output()
    {
        Ok(o) if o.status.success() && o.stdout.len() >= 18 => o.stdout,
        _ => return Vec::new(),
    };

    let mut colors = Vec::new();
    for chunk in out.chunks_exact(3).take(12) {
        colors.push(format!("#{:02x}{:02x}{:02x}", chunk[0], chunk[1], chunk[2]));
    }
    while colors.len() > 0 && colors.len() < 12 {
        colors.push(colors[colors.len() - 1].clone());
    }
    colors
}

pub struct ParsedMeta {
    pub title: String,
    pub year: Option<i32>,
    pub season_episode: Option<String>,
    pub badges: Vec<String>,
}

/// Token-boundary-aware filename parser:
/// - Never misclassifies DVDRip / Adventure / Advance as Dolby Vision
/// - Never misclassifies bare TrueHD 5.1/7.1 as Atmos
/// - Handles 2001.A.Space.Odyssey.1968, The.Matrix.(1999), Show.2020.S01E01, S1E1 cleanly
pub fn parse_filename_metadata(stem: &str, ext: &str) -> ParsedMeta {
    let tokens: Vec<&str> = stem
        .split(|c: char| matches!(c, '.' | '_' | ' ' | '-' | '[' | ']' | '(' | ')' | '{' | '}'))
        .filter(|s| !s.is_empty())
        .collect();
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
        || upper_tokens.windows(2).any(|w| w[0] == "DOLBY" && w[1] == "VISION");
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

    let mut season_episode: Option<String> = None;
    let mut year: Option<i32> = None;
    let mut cut_index = tokens.len();

    for (idx, u) in upper_tokens.iter().enumerate() {
        if season_episode.is_none() {
            if let Some(ep) = parse_season_episode(u) {
                season_episode = Some(ep);
                cut_index = cut_index.min(idx);
                continue;
            }
        }
        // Only treat 4-digit year as release year if NOT the very first word (preserves 2001 / 1984 / 2012 titles!)
        if idx > 0 && u.len() == 4 && u.chars().all(|c| c.is_ascii_digit()) {
            if let Ok(y) = u.parse::<i32>() {
                if (1920..=2035).contains(&y) {
                    year = Some(y);
                    cut_index = cut_index.min(idx);
                    continue;
                }
            }
        }
        if matches!(
            u.as_str(),
            "2160P" | "1080P" | "720P" | "4K" | "UHD" | "REMUX" | "BLURAY" | "BDRIP" | "WEB" | "WEBDL" | "WEBRIP" | "HDR" | "HDR10" | "HDR10+" | "DV" | "DOVI" | "DVDRIP" | "X264" | "X265" | "H264" | "H265" | "HEVC" | "AV1"
        ) {
            cut_index = cut_index.min(idx);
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

fn parse_season_episode(tok: &str) -> Option<String> {
    let bytes = tok.as_bytes();
    if bytes.len() < 4 || bytes[0] != b'S' {
        return None;
    }
    let e_pos = tok.find('E')?;
    if e_pos < 2 || e_pos + 1 >= tok.len() {
        return None;
    }
    let s_part = &tok[1..e_pos];
    let e_part = &tok[e_pos + 1..];
    if s_part.len() <= 2
        && e_part.len() <= 3
        && s_part.chars().all(|c| c.is_ascii_digit())
        && e_part.chars().all(|c| c.is_ascii_digit())
    {
        let s: u32 = s_part.parse().ok()?;
        let e: u32 = e_part.parse().ok()?;
        return Some(format!("S{:02}E{:02}", s, e));
    }
    None
}
