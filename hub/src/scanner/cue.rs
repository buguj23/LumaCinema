use std::collections::HashSet;
use std::io::Read;
use std::path::{Component, Path, PathBuf};

/// Maximum CUE sheet file size accepted by `parse_cue_file` (1 MiB).
pub const MAX_CUE_FILE_BYTES: u64 = 1024 * 1024;
/// Maximum number of audio tracks accepted from a single CUE sheet.
pub const MAX_CUE_TRACKS: usize = 256;

/// Parsed CUE sheet metadata and audio tracks.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct CueSheet {
    pub title: String,
    pub performer: String,
    pub date: Option<String>,
    pub year: Option<i32>,
    pub genre: Option<String>,
    pub tracks: Vec<CueTrack>,
}

/// Single audio track parsed from a CUE sheet.
#[derive(Debug, Clone, PartialEq)]
pub struct CueTrack {
    pub number: u32,
    pub title: String,
    pub performer: String,
    pub file: String,
    pub start_sec: f64,
    pub end_sec: Option<f64>,
    pub pregap_sec: f64,
}

/// A parsed CUE track whose backing audio file has been safely resolved inside the CUE directory.
#[derive(Debug, Clone, PartialEq)]
pub struct ResolvedCueTrack {
    pub track: CueTrack,
    pub backing_path: PathBuf,
}

/// Decodes raw CUE sheet bytes supporting UTF-8 (with or without BOM), UTF-16 LE/BE (with BOM),
/// and Windows-1252 / Latin-1 legacy encodings.
pub fn decode_cue_bytes(bytes: &[u8]) -> String {
    if let Some(rest) = bytes.strip_prefix(&[0xEF, 0xBB, 0xBF]) {
        if let Ok(s) = std::str::from_utf8(rest) {
            return s.to_string();
        }
        return decode_windows_1252(rest);
    }
    if let Some(rest) = bytes.strip_prefix(&[0xFF, 0xFE]) {
        let units = rest
            .as_chunks::<2>()
            .0
            .iter()
            .map(|&c| u16::from_le_bytes(c));
        return char::decode_utf16(units)
            .map(|r| r.unwrap_or(char::REPLACEMENT_CHARACTER))
            .collect();
    }
    if let Some(rest) = bytes.strip_prefix(&[0xFE, 0xFF]) {
        let units = rest
            .as_chunks::<2>()
            .0
            .iter()
            .map(|&c| u16::from_be_bytes(c));
        return char::decode_utf16(units)
            .map(|r| r.unwrap_or(char::REPLACEMENT_CHARACTER))
            .collect();
    }
    match std::str::from_utf8(bytes) {
        Ok(s) => s.to_string(),
        Err(_) => decode_windows_1252(bytes),
    }
}

fn decode_windows_1252(bytes: &[u8]) -> String {
    // Windows-1252 C1 control range (0x80..=0x9F) lookup table; all other bytes map 1:1 to Unicode.
    const CP1252_HIGH: [char; 32] = [
        '\u{20AC}', '\u{0081}', '\u{201A}', '\u{0192}', '\u{201E}', '\u{2026}', '\u{2020}',
        '\u{2021}', '\u{02C6}', '\u{2030}', '\u{0160}', '\u{2039}', '\u{0152}', '\u{008D}',
        '\u{017D}', '\u{008F}', '\u{0090}', '\u{2018}', '\u{2019}', '\u{201C}', '\u{201D}',
        '\u{2022}', '\u{2013}', '\u{2014}', '\u{02DC}', '\u{2122}', '\u{0161}', '\u{203A}',
        '\u{0153}', '\u{009D}', '\u{017E}', '\u{0178}',
    ];
    let mut out = String::with_capacity(bytes.len());
    for &b in bytes {
        if (0x80..=0x9F).contains(&b) {
            out.push(CP1252_HIGH[(b - 0x80) as usize]);
        } else {
            out.push(b as char);
        }
    }
    out
}

/// Parses a CUE timestamp (`MM:SS:FF`, 75 frames per second) into seconds.
/// Rejects negative/non-numeric fields, `SS >= 60`, or `FF >= 75`.
pub fn parse_cue_timestamp(raw: &str) -> Option<f64> {
    let mut parts = raw.trim().split(':');
    let mm: u32 = parts.next()?.parse().ok()?;
    let ss: u32 = parts.next()?.parse().ok()?;
    let ff: u32 = parts.next()?.parse().ok()?;
    if parts.next().is_some() || ss >= 60 || ff >= 75 {
        return None;
    }
    Some(f64::from(mm) * 60.0 + f64::from(ss) + f64::from(ff) / 75.0)
}

fn parse_quoted_or_rest(input: &str) -> Option<String> {
    let s = input.trim();
    if s.is_empty() {
        return None;
    }
    if let Some(rest) = s.strip_prefix('"') {
        if let Some(end_quote) = rest.find('"') {
            return Some(rest[..end_quote].to_string());
        }
        return Some(rest.to_string());
    }
    Some(s.to_string())
}

fn parse_file_directive(arg: &str) -> Option<String> {
    let s = arg.trim();
    if s.is_empty() {
        return None;
    }
    if let Some(rest) = s.strip_prefix('"') {
        let end_quote = rest.find('"')?;
        let name = rest[..end_quote].trim();
        if name.is_empty() {
            return None;
        }
        return Some(name.to_string());
    }
    // Unquoted form: `FILE filename.flac WAVE`
    let first = s.split_whitespace().next()?;
    if first.is_empty() {
        None
    } else {
        Some(first.to_string())
    }
}

fn extract_year(raw: &str) -> Option<i32> {
    let bytes = raw.as_bytes();
    if bytes.len() < 4 {
        return None;
    }
    for i in 0..=bytes.len() - 4 {
        if bytes[i..i + 4].iter().all(|b| b.is_ascii_digit())
            && let Ok(y) = raw[i..i + 4].parse::<i32>()
            && (1900..=2100).contains(&y)
        {
            return Some(y);
        }
    }
    None
}

#[derive(Debug, Clone)]
struct PendingTrack {
    number: u32,
    is_audio: bool,
    title: Option<String>,
    performer: Option<String>,
    file: String,
    index01: Option<f64>,
    pregap_sec: f64,
}

/// Parses CUE sheet text into a `CueSheet`.
/// Malformed lines and unsupported directives are safely ignored.
pub fn parse_cue_str(content: &str) -> CueSheet {
    let mut sheet = CueSheet::default();
    let mut current_file: Option<String> = None;
    let mut current_track: Option<PendingTrack> = None;
    let mut pending_tracks: Vec<PendingTrack> = Vec::new();
    let mut seen_track_numbers: HashSet<u32> = HashSet::new();

    let mut flush_track = |cur: &mut Option<PendingTrack>, out: &mut Vec<PendingTrack>| {
        if let Some(t) = cur.take()
            && out.len() < MAX_CUE_TRACKS
            && t.is_audio
            && t.index01.is_some()
            && !t.file.is_empty()
            && seen_track_numbers.insert(t.number)
        {
            out.push(t);
        }
    };

    for raw_line in content.lines() {
        let line = raw_line.trim();
        if line.is_empty() {
            continue;
        }
        let (cmd, rest) = match line.find(char::is_whitespace) {
            Some(idx) => (&line[..idx], line[idx..].trim()),
            None => (line, ""),
        };

        if cmd.eq_ignore_ascii_case("REM") {
            let (rem_key, rem_val) = match rest.find(char::is_whitespace) {
                Some(idx) => (&rest[..idx], rest[idx..].trim()),
                None => (rest, ""),
            };
            if rem_key.eq_ignore_ascii_case("DATE") {
                if let Some(val) = parse_quoted_or_rest(rem_val)
                    && !val.is_empty()
                {
                    if sheet.year.is_none() {
                        sheet.year = extract_year(&val);
                    }
                    sheet.date = Some(val);
                }
            } else if rem_key.eq_ignore_ascii_case("GENRE")
                && let Some(val) = parse_quoted_or_rest(rem_val)
                && !val.is_empty()
            {
                sheet.genre = Some(val);
            }
            continue;
        }

        if cmd.eq_ignore_ascii_case("FILE") {
            let next_file = parse_file_directive(rest);
            // In EAC noncompliant multi-FILE CUE sheets, `TRACK NN AUDIO` + `INDEX 00`
            // can appear before the track's `FILE "..." WAVE` + `INDEX 01 00:00:00`.
            // Preserve the pending track if it has not yet seen `INDEX 01`.
            if current_track
                .as_ref()
                .is_some_and(|tr| tr.index01.is_none())
            {
                current_file = next_file;
                if let Some(ref mut tr) = current_track {
                    tr.file = current_file.clone().unwrap_or_default();
                }
            } else {
                flush_track(&mut current_track, &mut pending_tracks);
                current_file = next_file;
            }
            continue;
        }

        if cmd.eq_ignore_ascii_case("TRACK") {
            flush_track(&mut current_track, &mut pending_tracks);
            let mut tokens = rest.split_whitespace();
            let Some(num_str) = tokens.next() else {
                continue;
            };
            let Some(kind) = tokens.next() else {
                continue;
            };
            let Ok(number) = num_str.parse::<u32>() else {
                continue;
            };
            let is_audio = kind.eq_ignore_ascii_case("AUDIO");
            let file = current_file.clone().unwrap_or_default();
            current_track = Some(PendingTrack {
                number,
                is_audio,
                title: None,
                performer: None,
                file,
                index01: None,
                pregap_sec: 0.0,
            });
            continue;
        }

        if cmd.eq_ignore_ascii_case("TITLE") {
            if let Some(val) = parse_quoted_or_rest(rest) {
                if let Some(ref mut tr) = current_track {
                    tr.title = Some(val);
                } else if sheet.title.is_empty() {
                    sheet.title = val;
                }
            }
            continue;
        }

        if cmd.eq_ignore_ascii_case("PERFORMER") {
            if let Some(val) = parse_quoted_or_rest(rest) {
                if let Some(ref mut tr) = current_track {
                    tr.performer = Some(val);
                } else if sheet.performer.is_empty() {
                    sheet.performer = val;
                }
            }
            continue;
        }

        if cmd.eq_ignore_ascii_case("INDEX") {
            if let Some(ref mut tr) = current_track {
                let mut tokens = rest.split_whitespace();
                let Some(idx_str) = tokens.next() else {
                    continue;
                };
                let Some(ts_str) = tokens.next() else {
                    continue;
                };
                if let Ok(idx_num) = idx_str.parse::<u32>()
                    && idx_num == 1
                    && tr.index01.is_none()
                    && let Some(sec) = parse_cue_timestamp(ts_str)
                {
                    tr.index01 = Some(sec);
                }
            }
            continue;
        }

        if cmd.eq_ignore_ascii_case("PREGAP")
            && let Some(ref mut tr) = current_track
            && let Some(sec) = parse_cue_timestamp(rest)
        {
            tr.pregap_sec = sec;
        }
    }

    flush_track(&mut current_track, &mut pending_tracks);

    let mut tracks: Vec<CueTrack> = pending_tracks
        .into_iter()
        .map(|t| CueTrack {
            number: t.number,
            title: t.title.unwrap_or_default(),
            performer: t.performer.unwrap_or_else(|| sheet.performer.clone()),
            file: t.file,
            start_sec: t.index01.unwrap_or(0.0),
            end_sec: None,
            pregap_sec: t.pregap_sec,
        })
        .collect();

    // Derive track end_sec from the next track's INDEX 01 when both share the same backing FILE.
    for i in 0..tracks.len().saturating_sub(1) {
        if tracks[i].file == tracks[i + 1].file && tracks[i + 1].start_sec > tracks[i].start_sec {
            tracks[i].end_sec = Some(tracks[i + 1].start_sec);
        }
    }

    sheet.tracks = tracks;
    sheet
}

/// Parses raw CUE sheet bytes (handling UTF-8 and legacy encodings).
pub fn parse_cue_bytes(bytes: &[u8]) -> CueSheet {
    let text = decode_cue_bytes(bytes);
    parse_cue_str(&text)
}

/// Safely resolves a `FILE` entry from a CUE sheet strictly within `cue_dir`.
///
/// Rejects empty filenames, null bytes, absolute paths (Unix `/` or Windows drive/UNC),
/// any `..` traversal component, non-existent files, and symlinks pointing outside `cue_dir`.
pub fn resolve_backing_file(cue_dir: &Path, raw_file: &str) -> Option<PathBuf> {
    let trimmed = raw_file.trim();
    if trimmed.is_empty()
        || trimmed.contains('\0')
        || trimmed.starts_with('/')
        || trimmed.starts_with('\\')
        || trimmed.contains(':')
    {
        return None;
    }

    // Normalize Windows separators into relative components and reject any parent-dir traversal.
    let mut rel = PathBuf::new();
    for segment in trimmed.split(['/', '\\']) {
        if segment.is_empty() || segment == "." {
            continue;
        }
        if segment == ".." {
            return None;
        }
        rel.push(segment);
    }

    if rel.as_os_str().is_empty() {
        return None;
    }
    for comp in rel.components() {
        match comp {
            Component::Normal(_) => {}
            _ => return None,
        }
    }

    let candidate = cue_dir.join(&rel);
    if !candidate.is_file() {
        return None;
    }

    // Canonical containment check ensures symlinks cannot escape `cue_dir`.
    let canon_dir = std::fs::canonicalize(cue_dir).ok()?;
    let canon_file = std::fs::canonicalize(&candidate).ok()?;
    if !canon_file.starts_with(&canon_dir) {
        return None;
    }
    Some(candidate)
}

/// Reads and parses a `.cue` file on disk, returning the parsed sheet and only the tracks
/// whose backing audio files safely resolve inside the `.cue` file's parent directory.
pub fn parse_cue_file(cue_path: &Path) -> std::io::Result<(CueSheet, Vec<ResolvedCueTrack>)> {
    let file = std::fs::File::open(cue_path)?;
    if file.metadata()?.len() > MAX_CUE_FILE_BYTES {
        return Err(std::io::Error::new(
            std::io::ErrorKind::InvalidData,
            format!("CUE file exceeds maximum size of {MAX_CUE_FILE_BYTES} bytes"),
        ));
    }
    let mut bytes = Vec::new();
    file.take(MAX_CUE_FILE_BYTES + 1).read_to_end(&mut bytes)?;
    if bytes.len() as u64 > MAX_CUE_FILE_BYTES {
        return Err(std::io::Error::new(
            std::io::ErrorKind::InvalidData,
            format!("CUE file exceeds maximum size of {MAX_CUE_FILE_BYTES} bytes"),
        ));
    }
    let sheet = parse_cue_bytes(&bytes);
    let Some(cue_dir) = cue_path.parent() else {
        return Ok((sheet, Vec::new()));
    };

    let mut resolved = Vec::with_capacity(sheet.tracks.len());
    for track in &sheet.tracks {
        if let Some(backing_path) = resolve_backing_file(cue_dir, &track.file) {
            resolved.push(ResolvedCueTrack {
                track: track.clone(),
                backing_path,
            });
        }
    }
    Ok((sheet, resolved))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::{SystemTime, UNIX_EPOCH};

    fn make_temp_dir(tag: &str) -> PathBuf {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let dir =
            std::env::temp_dir().join(format!("luma_cue_{tag}_{}_{nanos}", std::process::id()));
        let _ = std::fs::create_dir_all(&dir);
        dir
    }

    #[test]
    fn cue_timestamp_math_75fps() {
        assert_eq!(parse_cue_timestamp("00:00:00"), Some(0.0));
        let t = parse_cue_timestamp("04:12:30").unwrap();
        assert!((t - (252.0 + 30.0 / 75.0)).abs() < 1e-9);
        let t2 = parse_cue_timestamp("105:59:74").unwrap();
        assert!((t2 - (105.0 * 60.0 + 59.0 + 74.0 / 75.0)).abs() < 1e-9);

        // Invalid timestamps
        assert_eq!(parse_cue_timestamp("00:60:00"), None);
        assert_eq!(parse_cue_timestamp("00:00:75"), None);
        assert_eq!(parse_cue_timestamp("01:02"), None);
        assert_eq!(parse_cue_timestamp("01:02:03:04"), None);
        assert_eq!(parse_cue_timestamp("xx:00:00"), None);
    }

    #[test]
    fn cue_single_file_album_with_rem_and_pregap() {
        let cue = r#"
REM GENRE "Progressive Rock"
REM DATE 1973
PERFORMER "Pink Floyd"
TITLE "The Dark Side of the Moon"
FILE "Album.flac" WAVE
  TRACK 01 AUDIO
    TITLE "Speak to Me"
    INDEX 01 00:00:00
  TRACK 02 AUDIO
    TITLE "Breathe"
    PERFORMER "Pink Floyd (Live)"
    PREGAP 00:02:00
    INDEX 00 01:05:00
    INDEX 01 01:07:37
  TRACK 03 AUDIO
    TITLE "On the Run"
    INDEX 01 03:57:00
"#;
        let sheet = parse_cue_str(cue);
        assert_eq!(sheet.title, "The Dark Side of the Moon");
        assert_eq!(sheet.performer, "Pink Floyd");
        assert_eq!(sheet.genre.as_deref(), Some("Progressive Rock"));
        assert_eq!(sheet.date.as_deref(), Some("1973"));
        assert_eq!(sheet.year, Some(1973));
        assert_eq!(sheet.tracks.len(), 3);

        assert_eq!(sheet.tracks[0].number, 1);
        assert_eq!(sheet.tracks[0].title, "Speak to Me");
        assert_eq!(sheet.tracks[0].performer, "Pink Floyd");
        assert_eq!(sheet.tracks[0].start_sec, 0.0);
        assert!((sheet.tracks[0].end_sec.unwrap() - (67.0 + 37.0 / 75.0)).abs() < 1e-9);

        assert_eq!(sheet.tracks[1].number, 2);
        assert_eq!(sheet.tracks[1].performer, "Pink Floyd (Live)");
        assert!((sheet.tracks[1].pregap_sec - 2.0).abs() < 1e-9);
        assert!((sheet.tracks[1].start_sec - (67.0 + 37.0 / 75.0)).abs() < 1e-9);
        assert!((sheet.tracks[1].end_sec.unwrap() - 237.0).abs() < 1e-9);

        assert_eq!(sheet.tracks[2].number, 3);
        assert!((sheet.tracks[2].start_sec - 237.0).abs() < 1e-9);
        assert_eq!(sheet.tracks[2].end_sec, None);
    }

    #[test]
    fn cue_multi_file_sheet_computes_per_file_boundaries() {
        let cue = r#"
TITLE "Multi-File Album"
FILE "disc1.flac" WAVE
  TRACK 01 AUDIO
    TITLE "Track One"
    INDEX 01 00:00:00
  TRACK 02 AUDIO
    TITLE "Track Two"
    INDEX 01 03:30:00
FILE "disc2.flac" WAVE
  TRACK 03 AUDIO
    TITLE "Track Three"
    INDEX 01 00:00:00
  TRACK 04 AUDIO
    TITLE "Track Four"
    INDEX 01 02:15:15
"#;
        let sheet = parse_cue_str(cue);
        assert_eq!(sheet.tracks.len(), 4);
        assert_eq!(sheet.tracks[0].file, "disc1.flac");
        assert_eq!(sheet.tracks[0].end_sec, Some(210.0));
        // Last track of disc1 must NOT inherit disc2's INDEX 01 as end_sec
        assert_eq!(sheet.tracks[1].file, "disc1.flac");
        assert_eq!(sheet.tracks[1].end_sec, None);
        assert_eq!(sheet.tracks[2].file, "disc2.flac");
        assert!((sheet.tracks[2].end_sec.unwrap() - (135.0 + 15.0 / 75.0)).abs() < 1e-9);
        assert_eq!(sheet.tracks[3].file, "disc2.flac");
        assert_eq!(sheet.tracks[3].end_sec, None);
    }

    #[test]
    fn cue_legacy_encoding_and_malformed_lines() {
        // Windows-1252 bytes: "Caf\xE9" (Café) and "\x93Quoted\x94" + malformed lines
        let mut raw = Vec::new();
        raw.extend_from_slice(b"GARBAGE_DIRECTIVE ???\r\n");
        raw.extend_from_slice(b"REM DATE invalid-date\r\n");
        raw.extend_from_slice(b"TITLE \"Caf\xE9 \x93Blue\x94\"\r\n");
        raw.extend_from_slice(b"FILE \"album.flac\" WAVE\r\n");
        raw.extend_from_slice(b"  TRACK 01 MODE1/2352\r\n");
        raw.extend_from_slice(b"    INDEX 01 00:00:00\r\n");
        raw.extend_from_slice(b"  TRACK bad AUDIO\r\n");
        raw.extend_from_slice(b"  TRACK 02 AUDIO\r\n");
        raw.extend_from_slice(b"    TITLE \"Nocturne\"\r\n");
        raw.extend_from_slice(b"    INDEX 01 99:99:99\r\n"); // malformed timestamp ignored
        raw.extend_from_slice(b"  TRACK 03 AUDIO\r\n");
        raw.extend_from_slice(b"    TITLE \"Valid Track\"\r\n");
        raw.extend_from_slice(b"    INDEX 01 00:10:00\r\n");

        let sheet = parse_cue_bytes(&raw);
        assert_eq!(sheet.title, "Café \u{201C}Blue\u{201D}");
        assert_eq!(sheet.year, None);
        // Data track (MODE1/2352), malformed track number, and malformed INDEX 01 track are skipped
        assert_eq!(sheet.tracks.len(), 1);
        assert_eq!(sheet.tracks[0].number, 3);
        assert_eq!(sheet.tracks[0].title, "Valid Track");
        assert_eq!(sheet.tracks[0].start_sec, 10.0);
    }

    #[test]
    fn cue_path_containment_and_missing_backing_file() {
        let base = make_temp_dir("containment");
        let album_dir = base.join("album");
        let outside_dir = base.join("outside");
        std::fs::create_dir_all(&album_dir).unwrap();
        std::fs::create_dir_all(&outside_dir).unwrap();

        let valid_audio = album_dir.join("Album.flac");
        let outside_audio = outside_dir.join("secret.flac");
        std::fs::write(&valid_audio, b"fLaC0000").unwrap();
        std::fs::write(&outside_audio, b"fLaC0000").unwrap();

        // Valid relative file in same directory succeeds
        assert_eq!(
            resolve_backing_file(&album_dir, "Album.flac"),
            Some(valid_audio.clone())
        );

        // Missing file rejected
        assert_eq!(resolve_backing_file(&album_dir, "Missing.flac"), None);

        // Relative traversal rejected
        assert_eq!(
            resolve_backing_file(&album_dir, "../outside/secret.flac"),
            None
        );
        assert_eq!(
            resolve_backing_file(&album_dir, "..\\outside\\secret.flac"),
            None
        );

        // Absolute paths (Unix and Windows) rejected
        assert_eq!(
            resolve_backing_file(&album_dir, &outside_audio.to_string_lossy()),
            None
        );
        assert_eq!(
            resolve_backing_file(&album_dir, "C:\\Music\\Album.flac"),
            None
        );
        assert_eq!(
            resolve_backing_file(&album_dir, "\\\\server\\share\\Album.flac"),
            None
        );

        // Symlink escaping album_dir must also be rejected
        #[cfg(unix)]
        {
            let escape_link = album_dir.join("escape.flac");
            std::os::unix::fs::symlink(&outside_audio, &escape_link).unwrap();
            assert_eq!(resolve_backing_file(&album_dir, "escape.flac"), None);
        }

        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn cue_enforces_file_size_and_track_count_caps() {
        let base = make_temp_dir("caps");
        let oversized = base.join("oversized.cue");
        let payload = vec![b'A'; (MAX_CUE_FILE_BYTES as usize) + 64];
        std::fs::write(&oversized, payload).unwrap();
        let err = parse_cue_file(&oversized).unwrap_err();
        assert_eq!(err.kind(), std::io::ErrorKind::InvalidData);
        let _ = std::fs::remove_dir_all(&base);

        // Generate more than MAX_CUE_TRACKS valid audio tracks and verify the cap holds.
        let mut big_cue = String::from("TITLE \"Huge\"\nFILE \"album.flac\" WAVE\n");
        for i in 1..=(MAX_CUE_TRACKS + 32) {
            let total_sec = i * 5;
            let mm = total_sec / 60;
            let ss = total_sec % 60;
            big_cue.push_str(&format!(
                "  TRACK {i:03} AUDIO\n    TITLE \"T{i}\"\n    INDEX 01 {mm:02}:{ss:02}:00\n"
            ));
        }
        let sheet = parse_cue_str(&big_cue);
        assert_eq!(sheet.tracks.len(), MAX_CUE_TRACKS);
        assert_eq!(sheet.tracks.first().unwrap().number, 1);
        assert_eq!(sheet.tracks.last().unwrap().number, MAX_CUE_TRACKS as u32);
    }

    #[test]
    fn cue_handles_eac_multi_file_pregap_and_duplicate_guards() {
        // EAC noncompliant multi-FILE pattern: TRACK 02 + INDEX 00 before FILE "02.flac" + INDEX 01
        // Plus duplicate INDEX 01 on track 01 and duplicate TRACK 02 number.
        let cue = r#"
TITLE "EAC Multi-File"
FILE "01.flac" WAVE
  TRACK 01 AUDIO
    TITLE "Opening"
    INDEX 01 00:00:00
    INDEX 01 00:45:00
  TRACK 02 AUDIO
    TITLE "Second Track"
    INDEX 00 03:58:00
FILE "02.flac" WAVE
    INDEX 01 00:00:00
  TRACK 02 AUDIO
    TITLE "Duplicate Track 02 Ignored"
    INDEX 01 01:00:00
"#;
        let sheet = parse_cue_str(cue);
        assert_eq!(sheet.tracks.len(), 2);
        assert_eq!(sheet.tracks[0].number, 1);
        assert_eq!(sheet.tracks[0].file, "01.flac");
        assert_eq!(sheet.tracks[0].start_sec, 0.0);
        assert_eq!(sheet.tracks[0].end_sec, None);

        assert_eq!(sheet.tracks[1].number, 2);
        assert_eq!(sheet.tracks[1].title, "Second Track");
        assert_eq!(sheet.tracks[1].file, "02.flac");
        assert_eq!(sheet.tracks[1].start_sec, 0.0);
    }
}
