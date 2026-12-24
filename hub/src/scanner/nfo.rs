use std::path::Path;

#[derive(Debug, Default, Clone, PartialEq)]
pub struct NfoMetadata {
    pub title: Option<String>,
    pub show_title: Option<String>,
    pub episode_title: Option<String>,
    pub is_episode: bool,
    pub overview: String,
    pub year: Option<i32>,
    pub rating: f64,
    pub genres: Vec<String>,
    pub director: String,
    pub studio: String,
    pub actors: Vec<String>,
    pub tmdb_id: String,
    pub imdb_id: String,
}

const MAX_NFO_BYTES: u64 = 256 * 1024;

fn read_nfo_file(path: &Path) -> Option<NfoMetadata> {
    if !path.is_file() {
        return None;
    }
    let meta = std::fs::metadata(path).ok()?;
    if meta.len() == 0 || meta.len() > MAX_NFO_BYTES {
        return None;
    }
    let raw = std::fs::read_to_string(path).ok()?;
    let parsed = parse_nfo_xml(&raw);
    if parsed.title.is_some()
        || parsed.show_title.is_some()
        || parsed.episode_title.is_some()
        || !parsed.overview.is_empty()
        || parsed.year.is_some()
        || parsed.rating > 0.0
    {
        Some(parsed)
    } else {
        None
    }
}

/// Discovers and parses a Kodi / Jellyfin / Emby `.nfo` XML sidecar for a media file.
/// - For `<episodedetails>`, preserves `<showtitle>` (and falls back to `tvshow.nfo` in the same
///   or parent folder for `Show/Season 01/Episode.mkv` layouts) so series grouping is NEVER broken!
/// - Search order: `<stem>.nfo` -> `movie.nfo` -> `tvshow.nfo` (parent & grandparent for non-extras).
pub fn find_and_parse_nfo(media_path: &Path, stem: &str, is_extra: bool) -> NfoMetadata {
    let Some(parent) = media_path.parent() else {
        return NfoMetadata::default();
    };

    let stem_nfo = parent.join(format!("{stem}.nfo"));
    if let Some(mut parsed) = read_nfo_file(&stem_nfo) {
        if parsed.is_episode && !is_extra {
            // Merge series-level tvshow.nfo from current folder or parent folder (e.g. Season 01/..)
            let mut tvshow_cands = vec![parent.join("tvshow.nfo")];
            if let Some(grandparent) = parent.parent() {
                tvshow_cands.push(grandparent.join("tvshow.nfo"));
            }
            for tv_path in tvshow_cands {
                if let Some(tv) = read_nfo_file(&tv_path) {
                    if parsed.show_title.is_none() {
                        parsed.show_title = tv.show_title.or(tv.title);
                    }
                    if parsed.overview.is_empty() && !tv.overview.is_empty() {
                        parsed.overview = tv.overview;
                    }
                    if parsed.year.is_none() {
                        parsed.year = tv.year;
                    }
                    if parsed.rating <= 0.0 && tv.rating > 0.0 {
                        parsed.rating = tv.rating;
                    }
                    break;
                }
            }
        }
        return parsed;
    }

    if !is_extra {
        for cand in [parent.join("movie.nfo"), parent.join("tvshow.nfo")] {
            if let Some(parsed) = read_nfo_file(&cand) {
                return parsed;
            }
        }
        if let Some(grandparent) = parent.parent()
            && let Some(parsed) = read_nfo_file(&grandparent.join("tvshow.nfo"))
        {
            return parsed;
        }
    }

    NfoMetadata::default()
}

pub fn parse_nfo_xml(xml: &str) -> NfoMetadata {
    // Strip UTF-8 BOM and leading junk before `<` (common in Kodi exports)
    let cleaned = xml.trim_start_matches('\u{feff}').trim();
    let Some(start) = cleaned.find('<') else {
        return NfoMetadata::default();
    };
    let Ok(doc) = roxmltree::Document::parse(&cleaned[start..]) else {
        return NfoMetadata::default();
    };

    let root = doc.root_element();
    let root_tag = root.tag_name().name();
    let mut out = NfoMetadata {
        is_episode: root_tag.eq_ignore_ascii_case("episodedetails"),
        ..NfoMetadata::default()
    };

    let direct_text = |tag: &str| -> Option<String> {
        root.children()
            .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case(tag))
            .and_then(|n| n.text())
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .map(str::to_string)
    };

    // Prefer localized <title>, fallback to <originaltitle>
    let raw_title = direct_text("title").or_else(|| direct_text("originaltitle"));
    if out.is_episode {
        out.episode_title = raw_title;
        out.show_title = direct_text("showtitle");
        // For <episodedetails>, `title` is the series showtitle when present (never the episode name!)
        out.title = out.show_title.clone();
    } else if root_tag.eq_ignore_ascii_case("tvshow") {
        out.show_title = raw_title.clone();
        out.title = raw_title;
    } else {
        out.title = raw_title;
    }

    // Plot / overview (collapse redundant whitespace/newlines cleanly)
    if let Some(plot) = direct_text("plot")
        .or_else(|| direct_text("outline"))
        .or_else(|| direct_text("tagline"))
    {
        let collapsed: Vec<&str> = plot.split_whitespace().collect();
        out.overview = collapsed.join(" ");
        if out.overview.chars().count() > 420 {
            out.overview = out.overview.chars().take(419).collect::<String>() + "…";
        }
    }

    // Year from <year> or <premiered> / <aired> (YYYY-MM-DD)
    if let Some(y_str) = direct_text("year")
        .or_else(|| direct_text("premiered"))
        .or_else(|| direct_text("aired"))
        .or_else(|| direct_text("releasedate"))
    {
        let head: String = y_str.chars().take(4).collect();
        if let Ok(y) = head.parse::<i32>()
            && (1900..=2099).contains(&y)
        {
            out.year = Some(y);
        }
    }

    // Rating from <rating> or Kodi v18+ <ratings><rating default="true"><value>8.7</value></rating></ratings>
    if let Some(r_str) = direct_text("rating")
        && let Ok(r) = r_str.parse::<f64>()
        && r.is_finite()
        && r > 0.0
        && r <= 10.0
    {
        out.rating = (r * 10.0).round() / 10.0;
    } else if let Some(ratings_node) = root
        .children()
        .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("ratings"))
    {
        let chosen = ratings_node
            .children()
            .filter(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("rating"))
            .find(|n| n.attribute("default").is_some_and(|v| v.eq_ignore_ascii_case("true")))
            .or_else(|| {
                ratings_node
                    .children()
                    .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("rating"))
            });
        if let Some(r_node) = chosen
            && let Some(val_str) = r_node
                .children()
                .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("value"))
                .and_then(|n| n.text())
                .map(str::trim)
            && let Ok(r) = val_str.parse::<f64>()
            && r.is_finite()
            && r > 0.0
            && r <= 10.0
        {
            out.rating = (r * 10.0).round() / 10.0;
        }
    }

    // Standard Kodi / Jellyfin extended metadata: genres, director, studio, actors, uniqueid
    for node in root.children().filter(|n| n.is_element()) {
        let tag = node.tag_name().name();
        if tag.eq_ignore_ascii_case("genre") {
            if let Some(g) = node.text().map(str::trim).filter(|s| !s.is_empty())
                && !out.genres.iter().any(|x| x.eq_ignore_ascii_case(g))
            {
                out.genres.push(g.to_string());
            }
        } else if tag.eq_ignore_ascii_case("director") && out.director.is_empty() {
            if let Some(d) = node.text().map(str::trim).filter(|s| !s.is_empty()) {
                out.director = d.to_string();
            }
        } else if tag.eq_ignore_ascii_case("studio") && out.studio.is_empty() {
            if let Some(st) = node.text().map(str::trim).filter(|s| !s.is_empty()) {
                out.studio = st.to_string();
            }
        } else if tag.eq_ignore_ascii_case("actor") && out.actors.len() < 8 {
            if let Some(name) = node
                .children()
                .find(|c| c.is_element() && c.tag_name().name().eq_ignore_ascii_case("name"))
                .and_then(|c| c.text())
                .map(str::trim)
                .filter(|s| !s.is_empty())
            {
                out.actors.push(name.to_string());
            }
        } else if tag.eq_ignore_ascii_case("uniqueid")
            && let Some(val) = node.text().map(str::trim).filter(|s| !s.is_empty())
        {
            let kind = node.attribute("type").unwrap_or("").to_ascii_lowercase();
            if kind == "tmdb" && out.tmdb_id.is_empty() {
                out.tmdb_id = val.to_string();
            } else if kind == "imdb" && out.imdb_id.is_empty() {
                out.imdb_id = val.to_string();
            }
        }
    }

    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_kodi_movie_nfo_with_ratings_and_plot() {
        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
        <movie>
            <title>超时空辉夜姬！</title>
            <originaltitle>Chou Kaguya-hime!</originaltitle>
            <premiered>2026-01-22</premiered>
            <ratings>
                <rating name="tmdb" max="10" default="true">
                    <value>8.74</value>
                </rating>
            </ratings>
            <plot>在霓虹闪耀的近未来都市中，少女彩叶与神秘来客辉夜相遇，展开一场跨越时空的音乐物语。</plot>
        </movie>"#;

        let parsed = parse_nfo_xml(xml);
        assert_eq!(parsed.title.as_deref(), Some("超时空辉夜姬！"));
        assert_eq!(parsed.year, Some(2026));
        assert!((parsed.rating - 8.7).abs() < 0.01);
        assert!(parsed.overview.contains("跨越时空的音乐物语"));
    }

    #[test]
    fn parses_legacy_rating_and_survives_malformed_xml() {
        let xml = "<episodedetails><title>第 01 话</title><showtitle>葬送的芙莉莲</showtitle><year>2025</year><rating>9.2</rating><outline>  开篇  序幕  </outline></episodedetails>";
        let parsed = parse_nfo_xml(xml);
        assert!(parsed.is_episode);
        assert_eq!(parsed.show_title.as_deref(), Some("葬送的芙莉莲"));
        assert_eq!(parsed.title.as_deref(), Some("葬送的芙莉莲"));
        assert_eq!(parsed.episode_title.as_deref(), Some("第 01 话"));
        assert_eq!(parsed.year, Some(2025));
        assert!((parsed.rating - 9.2).abs() < 0.01);
        assert_eq!(parsed.overview, "开篇 序幕");

        // Episode NFO without <showtitle> leaves title = None so filename series name stays intact
        let ep_no_show = parse_nfo_xml("<episodedetails><title>The Journey's End</title><plot>Pilot</plot></episodedetails>");
        assert!(ep_no_show.is_episode);
        assert_eq!(ep_no_show.title, None);
        assert_eq!(ep_no_show.episode_title.as_deref(), Some("The Journey's End"));

        let bad = parse_nfo_xml("not xml at all <<<");
        assert_eq!(bad, NfoMetadata::default());
    }

    #[test]
    fn episode_nfo_merges_parent_tvshow_nfo() {
        let base = std::env::temp_dir().join(format!("luma-nfo-tv-{}", std::process::id()));
        let season = base.join("Season 01");
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&season).unwrap();
        std::fs::write(
            base.join("tvshow.nfo"),
            "<tvshow><title>Frieren</title><year>2023</year><rating>9.3</rating></tvshow>",
        )
        .unwrap();
        std::fs::write(
            season.join("Frieren.S01E01.nfo"),
            "<episodedetails><title>The Journey's End</title><plot>After ten years of questing.</plot></episodedetails>",
        )
        .unwrap();

        let media = season.join("Frieren.S01E01.mkv");
        let parsed = find_and_parse_nfo(&media, "Frieren.S01E01", false);
        assert_eq!(parsed.show_title.as_deref(), Some("Frieren"));
        assert_eq!(parsed.episode_title.as_deref(), Some("The Journey's End"));
        assert_eq!(parsed.year, Some(2023));
        assert!((parsed.rating - 9.3).abs() < 0.01);
        assert_eq!(parsed.overview, "After ten years of questing.");

        let _ = std::fs::remove_dir_all(&base);
    }
}
