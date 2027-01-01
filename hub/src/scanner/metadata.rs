use super::*;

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
