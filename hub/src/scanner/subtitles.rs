use crate::db::{LibraryDb, SubtitleCue};
use std::collections::{HashMap, HashSet};
use std::io::{BufRead, BufReader, Read};
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::time::{Duration, UNIX_EPOCH};
use tokio::process::Command as TokioCommand;

pub(crate) const MAX_SUBTITLE_FILE_BYTES: u64 = 32 * 1024 * 1024;
pub(crate) const MAX_CUES_PER_MEDIA: usize = 5000;
const SUB_EXTS: &[&str] = &["srt", "ass", "ssa", "vtt"];

/// Pre-filtered subtitle entry built once per parent directory from `dir_cache`.
#[derive(Debug, Clone)]
pub struct IndexedSubtitleEntry {
    pub path: PathBuf,
    pub stem_lower: String,
    pub ext_lower: String,
}

fn has_ass_drawing_tag(raw: &str) -> bool {
    let bytes = raw.as_bytes();
    let mut i = 0;
    while i + 2 < bytes.len() {
        if bytes[i] == b'\\' && (bytes[i + 1] == b'p' || bytes[i + 1] == b'P') {
            let d = bytes[i + 2];
            if (b'1'..=b'9').contains(&d) {
                // Ensure it is not a longer tag name (e.g. only digits/tag terminator after \pN)
                let next_ok = i + 3 >= bytes.len() || !bytes[i + 3].is_ascii_alphabetic();
                if next_ok {
                    return true;
                }
            }
        }
        i += 1;
    }
    false
}

fn strip_markup(raw: &str) -> String {
    let mut out = String::with_capacity(raw.len());
    let mut in_brace = false;
    let mut in_angle = false;
    let chars: Vec<char> = raw.chars().collect();
    let mut i = 0;
    while i < chars.len() {
        let ch = chars[i];
        if ch == '{' {
            in_brace = true;
            i += 1;
            continue;
        }
        if in_brace {
            if ch == '}' {
                in_brace = false;
            }
            i += 1;
            continue;
        }
        if ch == '<' {
            in_angle = true;
            i += 1;
            continue;
        }
        if in_angle {
            if ch == '>' {
                in_angle = false;
            }
            i += 1;
            continue;
        }
        // Handle ASS soft/hard line breaks (\N, \n, \h)
        if ch == '\\' && i + 1 < chars.len() {
            let nxt = chars[i + 1];
            if nxt == 'N' || nxt == 'n' || nxt == 'h' {
                out.push(' ');
                i += 2;
                continue;
            }
        }
        if ch == '\r' || ch == '\n' || ch == '\t' {
            out.push(' ');
        } else {
            out.push(ch);
        }
        i += 1;
    }
    // Collapse consecutive spaces
    let mut clean = String::with_capacity(out.len());
    let mut prev_space = true;
    for ch in out.chars() {
        if ch.is_whitespace() {
            if !prev_space {
                clean.push(' ');
                prev_space = true;
            }
        } else {
            clean.push(ch);
            prev_space = false;
        }
    }
    clean.trim().to_string()
}

fn parse_timestamp_sec(raw: &str) -> Option<f64> {
    let token = raw.split_whitespace().next()?;
    let norm = token.replace(',', ".");
    let parts: Vec<&str> = norm.split(':').collect();
    match parts.len() {
        3 => {
            let h = parts[0].trim().parse::<f64>().ok()?;
            let m = parts[1].trim().parse::<f64>().ok()?;
            let s = parts[2].trim().parse::<f64>().ok()?;
            if h.is_finite() && m.is_finite() && s.is_finite() && h >= 0.0 && m >= 0.0 && s >= 0.0 {
                Some(h * 3600.0 + m * 60.0 + s)
            } else {
                None
            }
        }
        2 => {
            let m = parts[0].trim().parse::<f64>().ok()?;
            let s = parts[1].trim().parse::<f64>().ok()?;
            if m.is_finite() && s.is_finite() && m >= 0.0 && s >= 0.0 {
                Some(m * 60.0 + s)
            } else {
                None
            }
        }
        _ => None,
    }
}

/// Parses `.srt` and `.vtt` subtitle text into clean dialogue cues.
pub fn parse_srt_or_vtt(content: &str) -> Vec<SubtitleCue> {
    let text = content.strip_prefix('\u{feff}').unwrap_or(content);
    let mut cues: Vec<SubtitleCue> = Vec::new();
    let mut lines = text.lines().peekable();

    while let Some(line) = lines.next() {
        let trimmed = line.trim();
        if !trimmed.contains("-->") {
            continue;
        }
        let Some((lhs, rhs)) = trimmed.split_once("-->") else {
            continue;
        };
        let (Some(start_sec), Some(end_sec)) = (parse_timestamp_sec(lhs), parse_timestamp_sec(rhs))
        else {
            continue;
        };

        let mut body = String::new();
        for b_line in lines.by_ref() {
            let bt = b_line.trim();
            if bt.is_empty() {
                break;
            }
            if !body.is_empty() {
                body.push(' ');
            }
            body.push_str(bt);
        }
        let clean = strip_markup(&body);
        if clean.chars().count() < 2 {
            continue;
        }
        if let Some(last) = cues.last()
            && last.text == clean
            && (start_sec - last.start_sec).abs() < 1.0
        {
            continue;
        }
        cues.push(SubtitleCue {
            start_sec,
            end_sec: end_sec.max(start_sec),
            text: clean,
        });
        if cues.len() >= MAX_CUES_PER_MEDIA {
            break;
        }
    }
    cues
}

/// Parses `.ass` / `.ssa` subtitle lines from a streaming reader (low memory even on 32 MiB effects ASS!).
fn parse_ass_lines<I, S>(lines: I) -> Vec<SubtitleCue>
where
    I: Iterator<Item = S>,
    S: AsRef<str>,
{
    let mut in_events = false;
    let mut start_col = 1usize;
    let mut end_col = 2usize;
    let mut text_col = 9usize;
    let mut cues: Vec<SubtitleCue> = Vec::new();
    let mut first_line = true;

    for raw_item in lines {
        let mut line_str = raw_item.as_ref();
        if first_line {
            line_str = line_str.strip_prefix('\u{feff}').unwrap_or(line_str);
            first_line = false;
        }
        let line = line_str.trim();
        if line.is_empty() {
            continue;
        }
        if line.starts_with('[') && line.ends_with(']') {
            in_events = line.eq_ignore_ascii_case("[Events]");
            continue;
        }
        if !in_events {
            continue;
        }
        if let Some(fmt) = line
            .strip_prefix("Format:")
            .or_else(|| line.strip_prefix("format:"))
        {
            for (idx, field) in fmt.split(',').enumerate() {
                let f = field.trim().to_ascii_lowercase();
                match f.as_str() {
                    "start" => start_col = idx,
                    "end" => end_col = idx,
                    "text" => text_col = idx,
                    _ => {}
                }
            }
            continue;
        }
        let Some(rest) = line
            .strip_prefix("Dialogue:")
            .or_else(|| line.strip_prefix("dialogue:"))
        else {
            continue;
        };
        let fields: Vec<&str> = rest.splitn(text_col + 1, ',').collect();
        if fields.len() <= text_col || fields.len() <= start_col || fields.len() <= end_col {
            continue;
        }
        let raw_text = fields[text_col];
        // Skip ASS vector drawing paths (\p1..\p9) immediately before allocating/stripping markup
        if has_ass_drawing_tag(raw_text) {
            continue;
        }
        let (Some(start_sec), Some(end_sec)) = (
            parse_timestamp_sec(fields[start_col]),
            parse_timestamp_sec(fields[end_col]),
        ) else {
            continue;
        };
        let clean = strip_markup(raw_text);
        if clean.chars().count() < 2 {
            continue;
        }
        if let Some(last) = cues.last()
            && last.text == clean
            && (start_sec - last.start_sec).abs() < 1.0
        {
            continue;
        }
        cues.push(SubtitleCue {
            start_sec,
            end_sec: end_sec.max(start_sec),
            text: clean,
        });
        if cues.len() >= MAX_CUES_PER_MEDIA {
            break;
        }
    }
    cues
}

/// Parses `.ass` / `.ssa` subtitle text into clean dialogue cues (ignores vector drawing lines).
pub fn parse_ass(content: &str) -> Vec<SubtitleCue> {
    parse_ass_lines(content.lines())
}

fn parse_ass_file_streaming(path: &Path) -> Option<Vec<SubtitleCue>> {
    let mut file = std::fs::File::open(path).ok()?;
    let mut bom = [0u8; 2];
    let n = file.read(&mut bom).ok()?;
    if n >= 2 && (bom == [0xFF, 0xFE] || bom == [0xFE, 0xFF]) {
        return None; // Let UTF-16 path handle BOM decoding
    }
    drop(file);
    let file = std::fs::File::open(path).ok()?;
    let mut reader = BufReader::with_capacity(64 * 1024, file);
    let mut buf = Vec::with_capacity(512);
    let mut in_events = false;
    let mut start_col = 1usize;
    let mut end_col = 2usize;
    let mut text_col = 9usize;
    let mut cues: Vec<SubtitleCue> = Vec::new();
    let mut first_line = true;

    loop {
        buf.clear();
        let read_n = reader.read_until(b'\n', &mut buf).ok()?;
        if read_n == 0 {
            break;
        }
        // Fast raw-byte reject of huge vector-drawing lines before UTF-8 validation/allocation!
        if in_events
            && buf.len() > 256
            && buf.windows(3).any(|w| {
                w[0] == b'\\' && (w[1] == b'p' || w[1] == b'P') && (b'1'..=b'9').contains(&w[2])
            })
        {
            continue;
        }
        let line_cow = String::from_utf8_lossy(&buf);
        let mut line_str = line_cow.as_ref();
        if first_line {
            line_str = line_str.strip_prefix('\u{feff}').unwrap_or(line_str);
            first_line = false;
        }
        let line = line_str.trim();
        if line.is_empty() {
            continue;
        }
        if line.starts_with('[') && line.ends_with(']') {
            in_events = line.eq_ignore_ascii_case("[Events]");
            continue;
        }
        if !in_events {
            continue;
        }
        if let Some(fmt) = line
            .strip_prefix("Format:")
            .or_else(|| line.strip_prefix("format:"))
        {
            for (idx, field) in fmt.split(',').enumerate() {
                let f = field.trim().to_ascii_lowercase();
                match f.as_str() {
                    "start" => start_col = idx,
                    "end" => end_col = idx,
                    "text" => text_col = idx,
                    _ => {}
                }
            }
            continue;
        }
        let Some(rest) = line
            .strip_prefix("Dialogue:")
            .or_else(|| line.strip_prefix("dialogue:"))
        else {
            continue;
        };
        let fields: Vec<&str> = rest.splitn(text_col + 1, ',').collect();
        if fields.len() <= text_col || fields.len() <= start_col || fields.len() <= end_col {
            continue;
        }
        let raw_text = fields[text_col];
        if has_ass_drawing_tag(raw_text) {
            continue;
        }
        let (Some(start_sec), Some(end_sec)) = (
            parse_timestamp_sec(fields[start_col]),
            parse_timestamp_sec(fields[end_col]),
        ) else {
            continue;
        };
        let clean = strip_markup(raw_text);
        if clean.chars().count() < 2 {
            continue;
        }
        if let Some(last) = cues.last()
            && last.text == clean
            && (start_sec - last.start_sec).abs() < 1.0
        {
            continue;
        }
        cues.push(SubtitleCue {
            start_sec,
            end_sec: end_sec.max(start_sec),
            text: clean,
        });
        if cues.len() >= MAX_CUES_PER_MEDIA {
            break;
        }
    }
    Some(cues)
}

pub fn parse_subtitle_file(path: &Path) -> Vec<SubtitleCue> {
    let Ok(meta) = std::fs::metadata(path) else {
        return Vec::new();
    };
    if !meta.is_file() || meta.len() == 0 || meta.len() > MAX_SUBTITLE_FILE_BYTES {
        return Vec::new();
    }
    let ext = path
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    if (ext == "ass" || ext == "ssa")
        && let Some(cues) = parse_ass_file_streaming(path)
    {
        return cues;
    }
    let Ok(bytes) = std::fs::read(path) else {
        return Vec::new();
    };
    // Support UTF-8 and UTF-16LE/BE (common for Windows-exported .srt/.ass files)
    let content = if bytes.starts_with(&[0xFF, 0xFE]) && bytes.len() >= 4 {
        let u16s: Vec<u16> = bytes[2..]
            .as_chunks::<2>()
            .0
            .iter()
            .map(|&c| u16::from_le_bytes(c))
            .collect();
        String::from_utf16_lossy(&u16s)
    } else if bytes.starts_with(&[0xFE, 0xFF]) && bytes.len() >= 4 {
        let u16s: Vec<u16> = bytes[2..]
            .as_chunks::<2>()
            .0
            .iter()
            .map(|&c| u16::from_be_bytes(c))
            .collect();
        String::from_utf16_lossy(&u16s)
    } else {
        String::from_utf8_lossy(&bytes).into_owned()
    };

    if ext == "ass" || ext == "ssa" {
        parse_ass(&content)
    } else {
        parse_srt_or_vtt(&content)
    }
}

fn match_and_score_subtitle(
    media_stem_lower: &str,
    sub_stem_lower: &str,
    sub_ext_lower: &str,
) -> Option<i32> {
    let is_match = sub_stem_lower
        .strip_prefix(media_stem_lower)
        .is_some_and(|rest| {
            rest.is_empty()
                || rest.starts_with('.')
                || rest.starts_with('_')
                || rest.starts_with('-')
        });
    if !is_match {
        return None;
    }
    // Rank Chinese / bilingual tracks ahead of generic tracks
    let mut score = 0i32;
    if sub_stem_lower.contains("zh")
        || sub_stem_lower.contains("chs")
        || sub_stem_lower.contains("cht")
        || sub_stem_lower.contains("sc")
        || sub_stem_lower.contains("tc")
        || sub_stem_lower.contains("cn")
    {
        score += 10;
    }
    if sub_ext_lower == "ass" || sub_ext_lower == "srt" {
        score += 2;
    }
    Some(score)
}

/// Filters a single parent directory's cached filenames to `SUB_EXTS` with precomputed
/// lowercase stems and extensions, sorted by `stem_lower` for binary-search prefix lookup.
pub fn build_parent_subtitle_entries(
    parent: &Path,
    entries: &HashSet<String>,
) -> Vec<IndexedSubtitleEntry> {
    let mut subs = Vec::new();
    for name in entries {
        let p = Path::new(name);
        let Some(ext) = p.extension().and_then(|s| s.to_str()) else {
            continue;
        };
        let Some(&ext_lower) = SUB_EXTS.iter().find(|&&s| ext.eq_ignore_ascii_case(s)) else {
            continue;
        };
        let stem_lower = p
            .file_stem()
            .and_then(|s| s.to_str())
            .unwrap_or("")
            .to_ascii_lowercase();
        subs.push(IndexedSubtitleEntry {
            path: parent.join(name),
            stem_lower,
            ext_lower: ext_lower.to_string(),
        });
    }
    subs.sort_unstable_by(|a, b| a.stem_lower.cmp(&b.stem_lower));
    subs
}

/// Builds a per-parent subtitle index from `dir_cache`, filtering filenames to `SUB_EXTS`
/// once per parent directory with precomputed lowercase stems and extensions sorted by `stem_lower`.
#[allow(dead_code)]
pub fn build_subtitle_index(
    dir_cache: &HashMap<PathBuf, HashSet<String>>,
) -> HashMap<PathBuf, Vec<IndexedSubtitleEntry>> {
    let mut index = HashMap::with_capacity(dir_cache.len());
    for (parent, entries) in dir_cache {
        let subs = build_parent_subtitle_entries(parent, entries);
        if !subs.is_empty() {
            index.insert(parent.clone(), subs);
        }
    }
    index
}

/// Discovers matching sidecar subtitle files alongside a media file using a prebuilt
/// per-parent subtitle index sorted by `stem_lower` (zero `read_dir` or `stat()` syscalls).
pub fn discover_sidecar_subtitles_from_index(
    media_path: &Path,
    subtitle_index: &HashMap<PathBuf, Vec<IndexedSubtitleEntry>>,
) -> Vec<PathBuf> {
    let Some(parent) = media_path.parent() else {
        return Vec::new();
    };
    let Some(entries) = subtitle_index.get(parent) else {
        return Vec::new();
    };
    let Some(stem) = media_path.file_stem().and_then(|s| s.to_str()) else {
        return Vec::new();
    };
    let stem_lower: std::borrow::Cow<'_, str> = if stem.bytes().any(|b| b.is_ascii_uppercase()) {
        std::borrow::Cow::Owned(stem.to_ascii_lowercase())
    } else {
        std::borrow::Cow::Borrowed(stem)
    };
    let start = entries.partition_point(|entry| entry.stem_lower.as_str() < stem_lower.as_ref());
    let mut matches: Vec<(i32, PathBuf)> = Vec::new();
    for entry in &entries[start..] {
        if !entry.stem_lower.starts_with(stem_lower.as_ref()) {
            break;
        }
        if let Some(score) =
            match_and_score_subtitle(stem_lower.as_ref(), &entry.stem_lower, &entry.ext_lower)
        {
            matches.push((score, entry.path.clone()));
        }
    }
    if matches.len() > 1 {
        matches.sort_by(|a, b| b.0.cmp(&a.0).then_with(|| a.1.cmp(&b.1)));
    }
    matches.into_iter().map(|(_, p)| p).collect()
}

/// Computes a deterministic fingerprint for up to the top-2 valid regular sidecar files
/// from their filename, byte length, and modification timestamp (`std::fs::metadata`).
/// Returns `None` when no valid sidecar files exist.
pub fn compute_sidecar_fingerprint(sidecars: &[PathBuf]) -> Option<(String, Vec<PathBuf>)> {
    let mut selected: Vec<PathBuf> = Vec::with_capacity(2);
    let mut fp = String::new();
    for sub in sidecars {
        if selected.len() >= 2 {
            break;
        }
        let Ok(meta) = std::fs::metadata(sub) else {
            continue;
        };
        if !meta.is_file() {
            continue;
        }
        let fname = sub.file_name().and_then(|s| s.to_str()).unwrap_or("");
        let len = meta.len();
        let (mtime_sec, mtime_nanos) = meta
            .modified()
            .ok()
            .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
            .map(|d| (d.as_secs(), d.subsec_nanos()))
            .unwrap_or((0, 0));
        if fp.is_empty() {
            fp.push_str("v1");
        }
        fp.push('|');
        fp.push_str(fname);
        fp.push(':');
        fp.push_str(&len.to_string());
        fp.push(':');
        fp.push_str(&mtime_sec.to_string());
        fp.push('.');
        fp.push_str(&mtime_nanos.to_string());
        selected.push(sub.clone());
    }
    if selected.is_empty() {
        None
    } else {
        Some((fp, selected))
    }
}

/// Discovers matching sidecar subtitle files alongside a media file (e.g. `Movie.zh.srt`, `Movie.ass`).
pub fn discover_sidecar_subtitles(media_path: &Path) -> Vec<PathBuf> {
    let Some(parent) = media_path.parent() else {
        return Vec::new();
    };
    let Some(stem) = media_path.file_stem().and_then(|s| s.to_str()) else {
        return Vec::new();
    };
    let stem_lower = stem.to_ascii_lowercase();
    let Ok(rd) = std::fs::read_dir(parent) else {
        return Vec::new();
    };
    let mut matches: Vec<(i32, PathBuf)> = Vec::new();
    for ent in rd.flatten() {
        let p = ent.path();
        if !p.is_file() {
            continue;
        }
        let ext = p
            .extension()
            .and_then(|s| s.to_str())
            .unwrap_or("")
            .to_ascii_lowercase();
        if !SUB_EXTS.contains(&ext.as_str()) {
            continue;
        }
        let s_stem = p
            .file_stem()
            .and_then(|s| s.to_str())
            .unwrap_or("")
            .to_ascii_lowercase();
        if let Some(score) = match_and_score_subtitle(&stem_lower, &s_stem, &ext) {
            matches.push((score, p));
        }
    }
    matches.sort_by(|a, b| b.0.cmp(&a.0).then_with(|| a.1.cmp(&b.1)));
    matches.into_iter().map(|(_, p)| p).collect()
}

/// Extracts the first text subtitle track embedded inside an MKV/MP4 via `ffmpeg` (strict 6s timeout).
async fn extract_embedded_subtitles_async(media_path: &Path) -> Vec<SubtitleCue> {
    if !super::is_regular_file_async(media_path).await {
        return Vec::new();
    }
    let raw = media_path.to_string_lossy();
    let input_arg = if raw.starts_with("file:") {
        raw.into_owned()
    } else {
        format!("file:{raw}")
    };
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
            "-map",
            "0:s:0",
            "-c:s",
            "srt",
            "-f",
            "srt",
            "pipe:1",
        ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[media_path], &[]).await;
    let Ok(Ok(out)) = tokio::time::timeout(Duration::from_secs(6), cmd.output()).await else {
        return Vec::new();
    };
    if !out.status.success() || out.stdout.is_empty() || out.stdout.len() > 4 * 1024 * 1024 {
        return Vec::new();
    }
    let text = String::from_utf8_lossy(&out.stdout);
    parse_srt_or_vtt(&text)
}

/// Indexes sidecar (or embedded fallback) subtitles for a single media file into `subtitle_cues_fts`.
pub async fn index_media_subtitles_async(
    db: &LibraryDb,
    media_path: &Path,
    allow_embedded_probe: bool,
) -> usize {
    let mp = media_path.to_path_buf();
    let sidecar_cues = tokio::task::spawn_blocking(move || {
        let sidecars = discover_sidecar_subtitles(&mp);
        let mut merged: Vec<SubtitleCue> = Vec::new();
        // Index up to 2 best sidecar files (e.g. Chinese + English) so bilingual search works seamlessly!
        for sub in sidecars.into_iter().take(2) {
            let parsed = parse_subtitle_file(&sub);
            merged.extend(parsed);
            if merged.len() >= MAX_CUES_PER_MEDIA {
                merged.truncate(MAX_CUES_PER_MEDIA);
                break;
            }
        }
        merged
    })
    .await
    .unwrap_or_default();

    let cues = if !sidecar_cues.is_empty() {
        sidecar_cues
    } else if allow_embedded_probe {
        extract_embedded_subtitles_async(media_path).await
    } else {
        Vec::new()
    };

    if cues.is_empty() {
        return 0;
    }
    let db_c = db.clone();
    let path_str = media_path.to_string_lossy().to_string();
    tokio::task::spawn_blocking(move || db_c.replace_subtitle_cues(&path_str, &cues).unwrap_or(0))
        .await
        .unwrap_or(0)
}

/// Extracts a curated 5-color perceptual Oklab palette from a still image (sorted dark → light).
/// Uses zero-subprocess in-process JPEG/PNG/WebP decoding (<1 ms), with Landlocked ffmpeg fallback.
pub async fn extract_frame_palette_5_async(img_path: &Path) -> Vec<String> {
    if !super::is_regular_file_async(img_path).await {
        return Vec::new();
    }
    let ip_c = img_path.to_path_buf();
    if let Ok(Some(rgb)) = tokio::task::spawn_blocking(move || {
        super::imgdecode::decode_image_to_small_rgb24(&ip_c, 32, 18)
    })
    .await
        && rgb.len() >= 15
    {
        return extract_palette_5_from_rgb(&rgb);
    }
    let raw = img_path.to_string_lossy();
    let input_arg = if raw.starts_with("file:") {
        raw.into_owned()
    } else {
        format!("file:{raw}")
    };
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
            "scale=32:18:flags=area",
            "-f",
            "rawvideo",
            "-pix_fmt",
            "rgb24",
            "pipe:1",
        ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[img_path], &[]).await;
    let Ok(Ok(out)) = tokio::time::timeout(Duration::from_secs(3), cmd.output()).await else {
        return Vec::new();
    };
    if !out.status.success() || out.stdout.len() < 15 {
        return Vec::new();
    }
    extract_palette_5_from_rgb(&out.stdout)
}

pub fn extract_palette_5_from_rgb(rgb: &[u8]) -> Vec<String> {
    if rgb.len() < 3 {
        return Vec::new();
    }
    // Bucket pixels into 12 hue slices × 3 lightness bands (+ 3 neutral bands) = 39 Oklab cells
    const CELLS: usize = 39;
    let mut w = [0.0f64; CELLS];
    let mut sl = [0.0f64; CELLS];
    let mut sa = [0.0f64; CELLS];
    let mut sb = [0.0f64; CELLS];

    for px in rgb.as_chunks::<3>().0 {
        let (l, a, b) = super::rgb_u8_to_oklab(px[0], px[1], px[2]);
        let chroma = (a * a + b * b).sqrt();
        let l_band = if l < 0.36 {
            0
        } else if l < 0.68 {
            1
        } else {
            2
        };
        let cell = if chroma < 0.035 {
            36 + l_band
        } else {
            let mut hue = b.atan2(a);
            if hue < 0.0 {
                hue += std::f64::consts::TAU;
            }
            let h_bin = ((hue / std::f64::consts::TAU) * 12.0).floor() as usize % 12;
            h_bin * 3 + l_band
        };
        // Mildly boost chromatic pixels so vivid cinema accents are preserved alongside shadows
        let weight = 1.0 + chroma * 6.0;
        w[cell] += weight;
        sl[cell] += l * weight;
        sa[cell] += a * weight;
        sb[cell] += b * weight;
    }

    let mut candidates: Vec<(f64, f64, f64, f64)> = Vec::new();
    for i in 0..CELLS {
        if w[i] > 0.0 {
            candidates.push((w[i], sl[i] / w[i], sa[i] / w[i], sb[i] / w[i]));
        }
    }
    candidates.sort_by(|a, b| b.0.partial_cmp(&a.0).unwrap_or(std::cmp::Ordering::Equal));

    // Greedy perceptual diversity selection (Oklab Euclidean distance >= 0.11, relaxing if needed)
    let mut chosen: Vec<(f64, f64, f64)> = Vec::with_capacity(5);
    for min_dist in [0.14f64, 0.09, 0.04, 0.0] {
        for &(_, l, a, b) in &candidates {
            if chosen.len() >= 5 {
                break;
            }
            let too_close = chosen.iter().any(|&(cl, ca, cb)| {
                let d = ((l - cl).powi(2) + (a - ca).powi(2) + (b - cb).powi(2)).sqrt();
                d < min_dist
            });
            if !too_close {
                chosen.push((l, a, b));
            }
        }
        if chosen.len() >= 5 {
            break;
        }
    }
    // Sort from shadow -> highlight for gallery-grade color card strip
    chosen.sort_by(|a, b| a.0.partial_cmp(&b.0).unwrap_or(std::cmp::Ordering::Equal));
    chosen
        .into_iter()
        .map(|(l, a, b)| super::oklab_to_srgb_hex_pub(l, a, b))
        .collect()
}

/// Squared perceptual Oklab Euclidean distance from a precomputed seed `(L, a, b)`
/// to a candidate `#rrggbb` hex color. Avoids re-parsing the invariant seed color
/// per row and omits the monotonic `sqrt` when only relative ranking is needed.
pub fn oklab_distance_sq_from_seed(seed: (f64, f64, f64), candidate_hex: &str) -> f64 {
    let (l2, a2, b2) = super::hex_to_oklab_pub(candidate_hex);
    let dl = seed.0 - l2;
    let da = seed.1 - a2;
    let db = seed.2 - b2;
    dl * dl + da * da + db * db
}

/// Perceptual Oklab Euclidean distance between two `#rrggbb` hex colors.
#[allow(dead_code)]
pub fn oklab_distance_hex(hex1: &str, hex2: &str) -> f64 {
    let seed = super::hex_to_oklab_pub(hex1);
    oklab_distance_sq_from_seed(seed, hex2).sqrt()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_srt_and_strips_markup() {
        let sample = "\u{feff}1\r\n00:01:02,500 --> 00:01:05,250\r\n<i>Hello</i> world!\r\nSecond line\r\n\r\n2\r\n00:02:10,000 --> 00:02:13,000\r\n{\\an8}花样年华的秘密\r\n";
        let cues = parse_srt_or_vtt(sample);
        assert_eq!(cues.len(), 2);
        assert!((cues[0].start_sec - 62.5).abs() < 1e-6);
        assert_eq!(cues[0].text, "Hello world! Second line");
        assert!((cues[1].start_sec - 130.0).abs() < 1e-6);
        assert_eq!(cues[1].text, "花样年华的秘密");
    }

    #[test]
    fn parses_ass_dialogues_and_skips_drawings() {
        let sample = "[Script Info]\nTitle: Test\n[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\nDialogue: 0,0:00:12.40,0:00:15.80,Default,,0,0,0,,{\\pos(640,500)\\fad(200,200)}如果有多一张船票\\N你会不会跟我走\nDialogue: 0,0:00:16.00,0:00:18.00,Draw,,0,0,0,,{\\p1}m 0 0 l 100 100\nDialogue: 0,0:00:18.00,0:00:20.00,Draw2,,0,0,0,,{\\an7\\p3}m 0 0 l 50 50\n";
        let cues = parse_ass(sample);
        assert_eq!(cues.len(), 1);
        assert!((cues[0].start_sec - 12.4).abs() < 1e-6);
        assert_eq!(cues[0].text, "如果有多一张船票 你会不会跟我走");
    }

    #[test]
    fn parses_large_10mb_effects_ass_file_streaming_without_dropping_dialogues() {
        use std::io::Write;
        let path = std::env::temp_dir().join(format!("luma_large_ass_{}.ass", std::process::id()));
        {
            let f = std::fs::File::create(&path).unwrap();
            let mut w = std::io::BufWriter::new(f);
            writeln!(w, "[Script Info]\nTitle: Heavy FX\n[Events]").unwrap();
            writeln!(
                w,
                "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text"
            )
            .unwrap();
            writeln!(w, "Dialogue: 0,0:00:10.00,0:00:14.00,Default,,0,0,0,,{{\\pos(960,980)}}芙莉莲的千年之旅开始了").unwrap();
            // Write ~9.6 MiB of \p1 vector drawing curves (exceeding old 8 MiB hard cap!)
            let draw_payload = "m 0 0 b 10 20 30 40 50 60 ".repeat(40);
            for i in 0..9500 {
                writeln!(
                    w,
                    "Dialogue: 0,0:01:00.{:02},0:01:01.{:02},FX,,0,0,0,,{{\\p1}}{}",
                    i % 100,
                    (i + 1) % 100,
                    draw_payload
                )
                .unwrap();
            }
            writeln!(
                w,
                "Dialogue: 0,0:21:30.50,0:21:34.00,Default,,0,0,0,,葬送的芙莉莲终章台词"
            )
            .unwrap();
        }
        let sz = std::fs::metadata(&path).unwrap().len();
        assert!(
            sz > 9 * 1024 * 1024,
            "Expected >9 MiB ASS test fixture, got {sz}"
        );

        let cues = parse_subtitle_file(&path);
        let _ = std::fs::remove_file(&path);
        assert_eq!(
            cues.len(),
            2,
            "Expected 2 dialogue cues skipping all \\p1 drawings"
        );
        assert_eq!(cues[0].text, "芙莉莲的千年之旅开始了");
        assert_eq!(cues[1].text, "葬送的芙莉莲终章台词");
    }

    #[test]
    fn extracts_five_distinct_oklab_palette_colors() {
        let mut rgb = Vec::new();
        for _ in 0..40 {
            rgb.extend_from_slice(&[18, 22, 34]); // deep shadow
            rgb.extend_from_slice(&[198, 62, 42]); // crimson
            rgb.extend_from_slice(&[235, 184, 72]); // amber gold
            rgb.extend_from_slice(&[42, 138, 156]); // teal
            rgb.extend_from_slice(&[240, 236, 224]); // ivory highlight
        }
        let pal = extract_palette_5_from_rgb(&rgb);
        assert_eq!(pal.len(), 5);
        assert!(pal.iter().all(|c| c.starts_with('#') && c.len() == 7));
        assert!(oklab_distance_hex(&pal[0], &pal[4]) > 0.3);
    }

    #[test]
    fn oklab_distance_sq_from_seed_matches_squared_oklab_distance_hex() {
        let seed_hex = "#d4a853";
        let seed = super::super::hex_to_oklab_pub(seed_hex);
        for candidate in [
            "#d4a853", "#d5a954", "#112233", "#ff0055", "#000000", "#ffffff",
        ] {
            let d_sq = oklab_distance_sq_from_seed(seed, candidate);
            let d = oklab_distance_hex(seed_hex, candidate);
            assert!(
                (d_sq.sqrt() - d).abs() < 1e-12,
                "mismatch for {candidate}: d_sq.sqrt()={} vs d={}",
                d_sq.sqrt(),
                d
            );
        }
    }

    #[test]
    fn cached_subtitle_discovery_matches_filesystem_discovery_exact_order() {
        let nanos = std::time::SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!(
            "luma_sub_index_parity_{}_{nanos}",
            std::process::id()
        ));
        std::fs::create_dir_all(&dir).unwrap();

        let media_path = dir.join("In.The.Mood.mkv");
        let files = [
            "In.The.Mood.mkv",
            "In.The.Mood.srt",
            "In.The.Mood.en.vtt",
            "In.The.Mood.zh.ass",
            "In.The.Mood_chs.srt",
            "In.The.Mood-cht.ssa",
            "In.The.Mood.sc.vtt",
            "In.The.Mood.tc.ass",
            "In.The.Mood-cn.srt",
            "In.The.Mood.fr.ssa",
            "In.The.Mood.jp.ass",
            "In.The.Mood2.zh.srt", // must NOT match (no separator after stem)
            "In.The.Mood.nfo",     // non-subtitle extension
            "poster.jpg",          // artwork
            "Other.Movie.zh.srt",  // unrelated media
        ];
        let mut cached_names = HashSet::new();
        for name in files {
            std::fs::write(dir.join(name), b"dummy").unwrap();
            cached_names.insert(name.to_string());
        }

        let mut dir_cache = HashMap::new();
        dir_cache.insert(dir.clone(), cached_names);
        let subtitle_index = build_subtitle_index(&dir_cache);

        let direct = discover_sidecar_subtitles(&media_path);
        let cached = discover_sidecar_subtitles_from_index(&media_path, &subtitle_index);
        assert_eq!(cached, direct);
        assert_eq!(cached.len(), 10);
        // Bilingual .ass/.srt (+12) must rank ahead of bilingual .ssa/.vtt (+10),
        // which must rank ahead of generic .ass/.srt (+2), then generic .ssa/.vtt (0),
        // with lexicographical path tie-breaking within each score tier.
        assert_eq!(
            cached[0].file_name().unwrap().to_string_lossy(),
            "In.The.Mood-cn.srt"
        );
        assert_eq!(
            cached[1].file_name().unwrap().to_string_lossy(),
            "In.The.Mood.tc.ass"
        );

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn prefix_range_lookup_handles_delimiters_case_and_rejects_non_delimiter_extensions() {
        let nanos = std::time::SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!(
            "luma_sub_prefix_range_{}_{nanos}",
            std::process::id()
        ));
        std::fs::create_dir_all(&dir).unwrap();

        let files = [
            // Media files
            "Ep1.mkv",
            "My.Show_S01-E01.mkv",
            // Exact, delimiter-suffixed, and case-varied matches for Ep1
            "ep1.srt",
            "EP1.zh.srt",
            "ep1-en.ass",
            "ep1_sc.vtt", // ASCII '_' (95) sorts AFTER '0' (48), so ep10 sits between ep1. and ep1_
            "Ep1_CHT.ASS",
            // Non-delimiter extensions for Ep1 that MUST be rejected
            "ep10.srt",
            "ep10.zh.srt",
            "ep10_chs.ass",
            "ep1a.srt",
            "ep1b.zh.ass",
            // Surrounding unrelated stems
            "ep0.srt",
            "ep2.zh.srt",
            "aaa.srt",
            "zzz.ass",
            // Stems that themselves contain '.', '_', '-'
            "My.Show_S01-E01.srt",
            "my.show_s01-e01.zh.ass",
            "MY.SHOW_S01-E01_en.srt",
            "My.Show_S01-E01-chs.vtt",
            // Non-delimiter extensions for My.Show_S01-E01 that MUST be rejected
            "My.Show_S01-E010.srt",
            "My.Show_S01-E01x.zh.ass",
        ];

        let mut cached_names = HashSet::new();
        for name in files {
            std::fs::write(dir.join(name), b"dummy").unwrap();
            cached_names.insert(name.to_string());
        }

        let mut dir_cache = HashMap::new();
        dir_cache.insert(dir.clone(), cached_names);
        let subtitle_index = build_subtitle_index(&dir_cache);

        // Verify the indexed entries are sorted by stem_lower.
        let indexed = subtitle_index.get(&dir).unwrap();
        assert!(
            indexed
                .windows(2)
                .all(|w| w[0].stem_lower <= w[1].stem_lower),
            "build_subtitle_index must return entries sorted by stem_lower"
        );

        let ep1_path = dir.join("Ep1.mkv");
        let ep1_direct = discover_sidecar_subtitles(&ep1_path);
        let ep1_cached = discover_sidecar_subtitles_from_index(&ep1_path, &subtitle_index);
        assert_eq!(ep1_cached, ep1_direct);
        let ep1_names: Vec<String> = ep1_cached
            .iter()
            .map(|p| p.file_name().unwrap().to_string_lossy().to_string())
            .collect();
        assert_eq!(ep1_names.len(), 5);
        assert!(ep1_names.contains(&"ep1.srt".to_string()));
        assert!(ep1_names.contains(&"EP1.zh.srt".to_string()));
        assert!(ep1_names.contains(&"ep1-en.ass".to_string()));
        assert!(ep1_names.contains(&"ep1_sc.vtt".to_string()));
        assert!(ep1_names.contains(&"Ep1_CHT.ASS".to_string()));
        assert!(!ep1_names.iter().any(|n| n.starts_with("ep10")));
        assert!(!ep1_names.iter().any(|n| n.starts_with("ep1a")));
        assert!(!ep1_names.iter().any(|n| n.starts_with("ep1b")));

        let delim_path = dir.join("My.Show_S01-E01.mkv");
        let delim_direct = discover_sidecar_subtitles(&delim_path);
        let delim_cached = discover_sidecar_subtitles_from_index(&delim_path, &subtitle_index);
        assert_eq!(delim_cached, delim_direct);
        assert_eq!(delim_cached.len(), 4);
        assert!(!delim_cached.iter().any(|p| {
            p.file_name().unwrap().to_string_lossy().contains("E010")
                || p.file_name().unwrap().to_string_lossy().contains("E01x")
        }));

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn benchmark_1000_media_2000_subtitles_sorted_binary_search_vs_linear_rebuild() {
        let run_bench = |media_count: usize| -> (
            std::time::Duration,
            std::time::Duration,
            std::time::Duration,
            std::time::Duration,
            usize,
        ) {
            let dir = PathBuf::from(format!("/virtual/anime_flat_{media_count}"));
            let chunk_size = super::super::SCAN_SYNC_CHUNK_SIZE;

            let mut cached_names = HashSet::with_capacity(media_count * 3);
            let mut media_paths = Vec::with_capacity(media_count);
            for i in 0..media_count {
                let stem = format!(
                    "[SubGroup] Frieren Beyond Journeys End - S01E{i:04} (BDRip 1080p HEVC FLAC)"
                );
                let media_name = format!("{stem}.mkv");
                let sub_zh = format!("{stem}.zh.ass");
                let sub_en = format!("{stem}.en.srt");
                media_paths.push(dir.join(&media_name));
                cached_names.insert(media_name);
                cached_names.insert(sub_zh);
                cached_names.insert(sub_en);
            }

            let mut dir_cache = HashMap::new();
            dir_cache.insert(dir.clone(), cached_names);

            // Baseline: simulate pre-fix chunked scan rebuilding unsorted index per 256-item chunk
            // and linearly scanning all 2*media_count subtitle entries for each media item.
            let baseline_start = std::time::Instant::now();
            let mut baseline_lookup_elapsed = std::time::Duration::ZERO;
            let mut baseline_results: Vec<Vec<PathBuf>> = Vec::with_capacity(media_count);
            for chunk in media_paths.chunks(chunk_size) {
                let mut unsorted_index: HashMap<PathBuf, Vec<IndexedSubtitleEntry>> =
                    HashMap::with_capacity(dir_cache.len());
                for (parent, entries) in &dir_cache {
                    let mut subs = Vec::new();
                    for name in entries {
                        let p = Path::new(name);
                        let ext_lower = p
                            .extension()
                            .and_then(|s| s.to_str())
                            .unwrap_or("")
                            .to_ascii_lowercase();
                        if !SUB_EXTS.contains(&ext_lower.as_str()) {
                            continue;
                        }
                        let stem_lower = p
                            .file_stem()
                            .and_then(|s| s.to_str())
                            .unwrap_or("")
                            .to_ascii_lowercase();
                        subs.push(IndexedSubtitleEntry {
                            path: parent.join(name),
                            stem_lower,
                            ext_lower,
                        });
                    }
                    if !subs.is_empty() {
                        unsorted_index.insert(parent.clone(), subs);
                    }
                }

                let lookup_start = std::time::Instant::now();
                for mp in chunk {
                    let stem_lower = mp
                        .file_stem()
                        .and_then(|s| s.to_str())
                        .unwrap()
                        .to_ascii_lowercase();
                    let entries = unsorted_index.get(mp.parent().unwrap()).unwrap();
                    let mut matches: Vec<(i32, PathBuf)> = Vec::new();
                    for entry in entries {
                        if let Some(score) = match_and_score_subtitle(
                            &stem_lower,
                            &entry.stem_lower,
                            &entry.ext_lower,
                        ) {
                            matches.push((score, entry.path.clone()));
                        }
                    }
                    matches.sort_by(|a, b| b.0.cmp(&a.0).then_with(|| a.1.cmp(&b.1)));
                    baseline_results.push(matches.into_iter().map(|(_, p)| p).collect());
                }
                baseline_lookup_elapsed += lookup_start.elapsed();
            }
            let baseline_elapsed = baseline_start.elapsed();

            // Post-fix: lazy per-parent sorted index built once across chunks + binary-search lookup.
            let postfix_start = std::time::Instant::now();
            let mut postfix_lookup_elapsed = std::time::Duration::ZERO;
            let mut subtitle_index: HashMap<PathBuf, Vec<IndexedSubtitleEntry>> = HashMap::new();
            let mut postfix_results: Vec<Vec<PathBuf>> = Vec::with_capacity(media_count);
            let mut index_builds = 0usize;
            for chunk in media_paths.chunks(chunk_size) {
                for mp in chunk {
                    if let Some(parent) = mp.parent()
                        && !subtitle_index.contains_key(parent)
                        && let Some(entries) = dir_cache.get(parent)
                    {
                        subtitle_index.insert(
                            parent.to_path_buf(),
                            build_parent_subtitle_entries(parent, entries),
                        );
                        index_builds += 1;
                    }
                    let lookup_start = std::time::Instant::now();
                    postfix_results
                        .push(discover_sidecar_subtitles_from_index(mp, &subtitle_index));
                    postfix_lookup_elapsed += lookup_start.elapsed();
                }
            }
            let postfix_elapsed = postfix_start.elapsed();

            assert_eq!(postfix_results.len(), media_count);
            assert_eq!(postfix_results, baseline_results);
            assert!(postfix_results.iter().all(|v| v.len() == 2));

            (
                baseline_elapsed,
                postfix_elapsed,
                baseline_lookup_elapsed,
                postfix_lookup_elapsed,
                index_builds,
            )
        };

        let (base_250, post_250, _, _, builds_250) = run_bench(250);
        let (base_1000, post_1000, base_lookup_1000, post_lookup_1000, builds_1000) =
            run_bench(1000);

        let total_speedup = base_1000.as_secs_f64() / post_1000.as_secs_f64().max(1e-9);
        let lookup_speedup =
            base_lookup_1000.as_secs_f64() / post_lookup_1000.as_secs_f64().max(1e-9);
        let base_growth = base_1000.as_secs_f64() / base_250.as_secs_f64().max(1e-9);
        let post_growth = post_1000.as_secs_f64() / post_250.as_secs_f64().max(1e-9);

        eprintln!(
            "[bench-1000x2000] total: baseline={:.2}ms vs postfix={:.2}ms ({:.1}x) | \
             lookup: baseline={:.2}ms vs postfix={:.2}ms ({:.1}x) | \
             4x-size growth: baseline={:.1}x vs postfix={:.1}x | builds={}",
            base_1000.as_secs_f64() * 1000.0,
            post_1000.as_secs_f64() * 1000.0,
            total_speedup,
            base_lookup_1000.as_secs_f64() * 1000.0,
            post_lookup_1000.as_secs_f64() * 1000.0,
            lookup_speedup,
            base_growth,
            post_growth,
            builds_1000
        );

        assert_eq!(builds_250, 1);
        assert_eq!(builds_1000, 1);
        assert!(
            post_1000 < base_1000,
            "expected post-fix 1000x2000 runtime ({post_1000:?}) to beat baseline ({base_1000:?})"
        );
    }
}
