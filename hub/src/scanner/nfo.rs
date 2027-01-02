#[cfg(test)]
use std::cell::Cell;
use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};
use std::sync::Arc;

#[cfg(test)]
thread_local! {
    static READ_NFO_FILE_CALLS: Cell<usize> = const { Cell::new(0) };
    static PARSE_NFO_XML_CALLS: Cell<usize> = const { Cell::new(0) };
}

#[cfg(test)]
pub(super) fn reset_nfo_call_counts() {
    READ_NFO_FILE_CALLS.with(|c| c.set(0));
    PARSE_NFO_XML_CALLS.with(|c| c.set(0));
}

#[cfg(test)]
pub(super) fn read_nfo_file_call_count() -> usize {
    READ_NFO_FILE_CALLS.with(|c| c.get())
}

#[cfg(test)]
pub(super) fn parse_nfo_xml_call_count() -> usize {
    PARSE_NFO_XML_CALLS.with(|c| c.get())
}

/// Scan-scoped cache for shared folder-level NFO files (`tvshow.nfo`, `movie.nfo`),
/// including negative `None` entries for missing, empty, or invalid NFO files.
#[derive(Debug, Default)]
pub struct NfoCache {
    entries: HashMap<PathBuf, Option<Arc<NfoMetadata>>>,
}

impl NfoCache {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn clear(&mut self) {
        self.entries.clear();
    }

    #[cfg(test)]
    fn len(&self) -> usize {
        self.entries.len()
    }

    fn get(&self, path: &Path) -> Option<&Option<Arc<NfoMetadata>>> {
        self.entries.get(path)
    }

    fn insert(&mut self, path: PathBuf, value: Option<Arc<NfoMetadata>>) {
        self.entries.insert(path, value);
    }

    fn get_or_read(&mut self, path: &Path) -> Option<Arc<NfoMetadata>> {
        if let Some(cached) = self.entries.get(path) {
            return cached.clone();
        }
        let parsed = read_nfo_file(path).map(Arc::new);
        self.entries.insert(path.to_path_buf(), parsed.clone());
        parsed
    }
}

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
    #[cfg(test)]
    READ_NFO_FILE_CALLS.with(|c| c.set(c.get() + 1));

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
        || !parsed.genres.is_empty()
        || !parsed.director.is_empty()
        || !parsed.studio.is_empty()
        || !parsed.actors.is_empty()
        || !parsed.tmdb_id.is_empty()
        || !parsed.imdb_id.is_empty()
    {
        Some(parsed)
    } else {
        None
    }
}

fn merge_tvshow_into_episode(ep: &mut NfoMetadata, tv: &NfoMetadata) {
    if ep.show_title.is_none() {
        ep.show_title = tv.show_title.clone().or_else(|| tv.title.clone());
    }
    if ep.title.is_none() {
        ep.title = ep.show_title.clone();
    }
    if ep.overview.is_empty() && !tv.overview.is_empty() {
        ep.overview = tv.overview.clone();
    }
    if ep.year.is_none() {
        ep.year = tv.year;
    }
    if ep.rating <= 0.0 && tv.rating > 0.0 {
        ep.rating = tv.rating;
    }
    if ep.genres.is_empty() && !tv.genres.is_empty() {
        ep.genres = tv.genres.clone();
    }
    if ep.director.is_empty() && !tv.director.is_empty() {
        ep.director = tv.director.clone();
    }
    if ep.studio.is_empty() && !tv.studio.is_empty() {
        ep.studio = tv.studio.clone();
    }
    if ep.actors.is_empty() && !tv.actors.is_empty() {
        ep.actors = tv.actors.clone();
    }
    if ep.tmdb_id.is_empty() && !tv.tmdb_id.is_empty() {
        ep.tmdb_id = tv.tmdb_id.clone();
    }
    if ep.imdb_id.is_empty() && !tv.imdb_id.is_empty() {
        ep.imdb_id = tv.imdb_id.clone();
    }
}

fn lookup_parent_shared_nfo(
    parent: &Path,
    filename: &str,
    dir_cache: &HashMap<PathBuf, HashSet<String>>,
    nfo_cache: &mut NfoCache,
) -> Option<Arc<NfoMetadata>> {
    if let Some(entries) = dir_cache.get(parent)
        && !entries.contains(filename)
    {
        return None;
    }
    nfo_cache.get_or_read(&parent.join(filename))
}

fn lookup_grandparent_tvshow_nfo(
    grandparent: &Path,
    dir_cache: &HashMap<PathBuf, HashSet<String>>,
    nfo_cache: &mut NfoCache,
) -> Option<Arc<NfoMetadata>> {
    let gp_path = grandparent.join("tvshow.nfo");
    if let Some(cached) = nfo_cache.get(&gp_path) {
        return cached.clone();
    }
    if let Some(entries) = dir_cache.get(grandparent)
        && !entries.contains("tvshow.nfo")
    {
        nfo_cache.insert(gp_path, None);
        return None;
    }
    nfo_cache.get_or_read(&gp_path)
}

/// Discovers and parses a Kodi / Jellyfin / Emby `.nfo` XML sidecar for a media file,
/// reusing `dir_cache` to avoid probing absent NFO files and `nfo_cache` to avoid
/// re-reading/re-parsing shared `tvshow.nfo` and `movie.nfo` files.
/// - Preserves exact search order: `<stem>.nfo` -> `parent/movie.nfo` -> `parent/tvshow.nfo`
///   -> bounded `grandparent/tvshow.nfo` (for non-extras).
/// - Does not cache per-episode `<stem>.nfo` entries in `nfo_cache`.
pub fn find_and_parse_nfo_cached(
    media_path: &Path,
    scan_root: Option<&Path>,
    stem: &str,
    is_extra: bool,
    dir_cache: &HashMap<PathBuf, HashSet<String>>,
    nfo_cache: &mut NfoCache,
) -> NfoMetadata {
    let Some(parent) = media_path.parent() else {
        return NfoMetadata::default();
    };
    let allow_dir = |dir: &Path| -> bool {
        match scan_root {
            Some(root) => dir.starts_with(root),
            None => true,
        }
    };

    let stem_name = format!("{stem}.nfo");
    let stem_maybe_present = dir_cache
        .get(parent)
        .is_none_or(|entries| entries.contains(&stem_name));
    if stem_maybe_present && let Some(mut parsed) = read_nfo_file(&parent.join(&stem_name)) {
        if parsed.is_episode && !is_extra {
            if let Some(tv) = lookup_parent_shared_nfo(parent, "tvshow.nfo", dir_cache, nfo_cache) {
                merge_tvshow_into_episode(&mut parsed, &tv);
            } else if let Some(grandparent) = parent.parent()
                && allow_dir(grandparent)
                && let Some(tv) = lookup_grandparent_tvshow_nfo(grandparent, dir_cache, nfo_cache)
            {
                merge_tvshow_into_episode(&mut parsed, &tv);
            }
        }
        return parsed;
    }

    if !is_extra {
        if let Some(parsed) = lookup_parent_shared_nfo(parent, "movie.nfo", dir_cache, nfo_cache) {
            return (*parsed).clone();
        }
        if let Some(parsed) = lookup_parent_shared_nfo(parent, "tvshow.nfo", dir_cache, nfo_cache) {
            return (*parsed).clone();
        }
        if let Some(grandparent) = parent.parent()
            && allow_dir(grandparent)
            && let Some(parsed) = lookup_grandparent_tvshow_nfo(grandparent, dir_cache, nfo_cache)
        {
            return (*parsed).clone();
        }
    }

    NfoMetadata::default()
}

/// Discovers and parses a Kodi / Jellyfin / Emby `.nfo` XML sidecar for a media file.
/// - For `<episodedetails>`, preserves `<showtitle>` (and falls back to `tvshow.nfo` in the same
///   or parent folder within `scan_root` for `Show/Season 01/Episode.mkv` layouts).
/// - Search order: `<stem>.nfo` -> `movie.nfo` -> `tvshow.nfo` (parent & bounded grandparent for non-extras).
#[allow(dead_code)]
pub fn find_and_parse_nfo_in_root(
    media_path: &Path,
    scan_root: Option<&Path>,
    stem: &str,
    is_extra: bool,
) -> NfoMetadata {
    let Some(parent) = media_path.parent() else {
        return NfoMetadata::default();
    };
    let allow_dir = |dir: &Path| -> bool {
        match scan_root {
            Some(root) => dir.starts_with(root),
            None => true,
        }
    };

    let stem_nfo = parent.join(format!("{stem}.nfo"));
    if let Some(mut parsed) = read_nfo_file(&stem_nfo) {
        if parsed.is_episode && !is_extra {
            let mut tvshow_cands = vec![parent.join("tvshow.nfo")];
            if let Some(grandparent) = parent.parent()
                && allow_dir(grandparent)
            {
                tvshow_cands.push(grandparent.join("tvshow.nfo"));
            }
            for tv_path in tvshow_cands {
                if let Some(tv) = read_nfo_file(&tv_path) {
                    merge_tvshow_into_episode(&mut parsed, &tv);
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
            && allow_dir(grandparent)
            && let Some(parsed) = read_nfo_file(&grandparent.join("tvshow.nfo"))
        {
            return parsed;
        }
    }

    NfoMetadata::default()
}

#[cfg(test)]
pub fn find_and_parse_nfo(media_path: &Path, stem: &str, is_extra: bool) -> NfoMetadata {
    find_and_parse_nfo_in_root(media_path, None, stem, is_extra)
}

/// Extracts the XML document slice from a Kodi NFO file, trimming trailing combination-NFO URLs
/// (e.g. `</movie>\nhttps://www.themoviedb.org/movie/12345`) that would otherwise fail XML parsing.
fn slice_nfo_xml_block(raw: &str) -> Option<&str> {
    let cleaned = raw.trim_start_matches('\u{feff}').trim();
    let start = cleaned.find('<')?;
    let body = &cleaned[start..];

    // Skip optional XML declaration `<?xml ...?>` and leading comments `<!-- ... -->` to find root tag name
    let mut scan = body;
    loop {
        scan = scan.trim_start();
        if let Some(rest) = scan.strip_prefix("<?") {
            let end = rest.find("?>")?;
            scan = &rest[end + 2..];
        } else if let Some(rest) = scan.strip_prefix("<!--") {
            let end = rest.find("-->")?;
            scan = &rest[end + 3..];
        } else {
            break;
        }
    }
    let after_lt = scan.strip_prefix('<')?;
    let root_name: String = after_lt
        .chars()
        .take_while(|c| c.is_ascii_alphanumeric() || *c == '_' || *c == '-' || *c == ':')
        .collect();
    if root_name.is_empty() {
        return Some(body);
    }
    let close_tag = format!("</{root_name}>");
    if let Some(pos) = body.rfind(&close_tag) {
        return Some(&body[..pos + close_tag.len()]);
    }
    Some(body)
}

fn collect_element_text(node: roxmltree::Node<'_, '_>) -> Option<String> {
    let mut buf = String::new();
    for child in node.children() {
        if child.is_text()
            && let Some(t) = child.text()
        {
            buf.push_str(t);
        }
    }
    let trimmed = buf.trim();
    if trimmed.is_empty() {
        None
    } else {
        Some(trimmed.to_string())
    }
}

pub fn parse_nfo_xml(xml: &str) -> NfoMetadata {
    #[cfg(test)]
    PARSE_NFO_XML_CALLS.with(|c| c.set(c.get() + 1));

    let Some(xml_slice) = slice_nfo_xml_block(xml) else {
        return NfoMetadata::default();
    };
    let Ok(doc) = roxmltree::Document::parse(xml_slice) else {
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
            .and_then(collect_element_text)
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
            .find(|n| {
                n.attribute("default")
                    .is_some_and(|v| v.eq_ignore_ascii_case("true"))
            })
            .or_else(|| {
                ratings_node
                    .children()
                    .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("rating"))
            });
        if let Some(r_node) = chosen
            && let Some(val_str) = r_node
                .children()
                .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("value"))
                .and_then(collect_element_text)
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
            if let Some(g) = collect_element_text(node)
                && !out.genres.iter().any(|x| x.eq_ignore_ascii_case(&g))
            {
                out.genres.push(g);
            }
        } else if tag.eq_ignore_ascii_case("director") && out.director.is_empty() {
            if let Some(d) = collect_element_text(node) {
                out.director = d;
            }
        } else if tag.eq_ignore_ascii_case("studio") && out.studio.is_empty() {
            if let Some(st) = collect_element_text(node) {
                out.studio = st;
            }
        } else if tag.eq_ignore_ascii_case("actor") && out.actors.len() < 8 {
            if let Some(name) = node
                .children()
                .find(|c| c.is_element() && c.tag_name().name().eq_ignore_ascii_case("name"))
                .and_then(collect_element_text)
            {
                out.actors.push(name);
            }
        } else if tag.eq_ignore_ascii_case("uniqueid")
            && let Some(val) = collect_element_text(node)
        {
            let kind = node.attribute("type").unwrap_or("").to_ascii_lowercase();
            if kind == "tmdb" && out.tmdb_id.is_empty() {
                out.tmdb_id = val;
            } else if kind == "imdb" && out.imdb_id.is_empty() {
                out.imdb_id = val;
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
        let ep_no_show = parse_nfo_xml(
            "<episodedetails><title>The Journey's End</title><plot>Pilot</plot></episodedetails>",
        );
        assert!(ep_no_show.is_episode);
        assert_eq!(ep_no_show.title, None);
        assert_eq!(
            ep_no_show.episode_title.as_deref(),
            Some("The Journey's End")
        );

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

    #[test]
    fn parses_kodi_combination_nfo_cdata_and_merges_extended_tvshow_fields() {
        let combo = r#"<?xml version="1.0" encoding="utf-8"?>
        <movie>
            <title>Dune: Part Two</title>
            <plot><![CDATA[Paul Atreides unites with ]]><!-- comment -->the Fremen.</plot>
            <genre>Sci-Fi</genre>
            <genre>Adventure</genre>
            <director>Denis Villeneuve</director>
            <studio>Legendary Pictures</studio>
            <actor><name>Timothée Chalamet</name></actor>
            <uniqueid type="tmdb">693134</uniqueid>
            <uniqueid type="imdb">tt15239678</uniqueid>
        </movie>
        https://www.themoviedb.org/movie/693134-dune-part-two
        "#;
        let parsed = parse_nfo_xml(combo);
        assert_eq!(parsed.title.as_deref(), Some("Dune: Part Two"));
        assert_eq!(parsed.overview, "Paul Atreides unites with the Fremen.");
        assert_eq!(parsed.genres, vec!["Sci-Fi", "Adventure"]);
        assert_eq!(parsed.director, "Denis Villeneuve");
        assert_eq!(parsed.studio, "Legendary Pictures");
        assert_eq!(parsed.actors, vec!["Timothée Chalamet"]);
        assert_eq!(parsed.tmdb_id, "693134");
        assert_eq!(parsed.imdb_id, "tt15239678");

        // Bounded scan_root prevents escaping above scan root to unrelated parent tvshow.nfo
        let base = std::env::temp_dir().join(format!("luma-nfo-bound-{}", std::process::id()));
        let sub = base.join("Movies");
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&sub).unwrap();
        std::fs::write(
            base.join("tvshow.nfo"),
            "<tvshow><title>WRONG PARENT</title></tvshow>",
        )
        .unwrap();
        let m = sub.join("Film.mkv");
        let bounded = find_and_parse_nfo_in_root(&m, Some(&sub), "Film", false);
        assert_eq!(bounded.title, None);
        let _ = std::fs::remove_dir_all(&base);
    }

    fn populate_dir_cache_for(dir: &Path, dir_cache: &mut HashMap<PathBuf, HashSet<String>>) {
        let mut set = HashSet::new();
        if let Ok(rd) = std::fs::read_dir(dir) {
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
        dir_cache.insert(dir.to_path_buf(), set);
    }

    fn unique_temp_dir(label: &str) -> PathBuf {
        let nanos = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        std::env::temp_dir().join(format!("luma-nfo-{label}-{}-{nanos}", std::process::id()))
    }

    #[test]
    fn shared_tvshow_nfo_is_parsed_once_across_100_episodes() {
        let base = unique_temp_dir("100ep");
        let season = base.join("Show").join("Season 01");
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&season).unwrap();

        let show_dir = base.join("Show");
        std::fs::write(
            show_dir.join("tvshow.nfo"),
            r#"<tvshow>
                <title>Frieren: Beyond Journey's End</title>
                <year>2023</year>
                <rating>9.3</rating>
                <plot>An elven mage reflects on mortality after defeating the Demon King.</plot>
                <genre>Fantasy</genre>
                <studio>Madhouse</studio>
                <uniqueid type="tmdb">209867</uniqueid>
            </tvshow>"#,
        )
        .unwrap();

        let mut episodes = Vec::with_capacity(100);
        for ep in 1..=100 {
            let stem = format!("Frieren.S01E{ep:03}");
            let path = season.join(format!("{stem}.mkv"));
            std::fs::write(&path, b"dummy").unwrap();
            episodes.push((path, stem));
        }

        let mut dir_cache = HashMap::new();
        populate_dir_cache_for(&season, &mut dir_cache);
        let mut nfo_cache = NfoCache::new();

        reset_nfo_call_counts();
        for (path, stem) in &episodes {
            let parsed = find_and_parse_nfo_cached(
                path,
                Some(&base),
                stem,
                false,
                &dir_cache,
                &mut nfo_cache,
            );
            assert_eq!(
                parsed.show_title.as_deref(),
                Some("Frieren: Beyond Journey's End")
            );
            assert_eq!(parsed.year, Some(2023));
            assert!((parsed.rating - 9.3).abs() < 0.01);
            assert_eq!(parsed.studio, "Madhouse");
            assert_eq!(parsed.tmdb_id, "209867");
        }

        assert_eq!(
            parse_nfo_xml_call_count(),
            1,
            "shared tvshow.nfo must be parsed exactly once across 100 episodes"
        );
        assert_eq!(
            read_nfo_file_call_count(),
            1,
            "only grandparent tvshow.nfo should be read; absent stem/parent NFOs must not be probed"
        );
        assert_eq!(nfo_cache.len(), 1);

        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn invalid_and_empty_tvshow_nfo_are_negatively_cached() {
        for (label, content, expected_parses) in [
            ("invalid-xml", "<<< not valid xml >>>", 1usize),
            ("empty-file", "", 0usize),
            ("empty-tags", "<tvshow></tvshow>", 1usize),
        ] {
            let base = unique_temp_dir(label);
            let season = base.join("Show").join("Season 01");
            let _ = std::fs::remove_dir_all(&base);
            std::fs::create_dir_all(&season).unwrap();
            std::fs::write(base.join("Show").join("tvshow.nfo"), content).unwrap();

            let mut episodes = Vec::new();
            for ep in 1..=25 {
                let stem = format!("Show.S01E{ep:02}");
                let path = season.join(format!("{stem}.mkv"));
                std::fs::write(&path, b"dummy").unwrap();
                episodes.push((path, stem));
            }

            let mut dir_cache = HashMap::new();
            populate_dir_cache_for(&season, &mut dir_cache);
            let mut nfo_cache = NfoCache::new();

            reset_nfo_call_counts();
            for (path, stem) in &episodes {
                let parsed = find_and_parse_nfo_cached(
                    path,
                    Some(&base),
                    stem,
                    false,
                    &dir_cache,
                    &mut nfo_cache,
                );
                assert_eq!(parsed, NfoMetadata::default(), "case={label}");
            }

            assert_eq!(
                read_nfo_file_call_count(),
                1,
                "case={label}: invalid/empty tvshow.nfo must be read at most once"
            );
            assert_eq!(
                parse_nfo_xml_call_count(),
                expected_parses,
                "case={label}: invalid/empty tvshow.nfo must not be re-parsed on subsequent episodes"
            );

            let _ = std::fs::remove_dir_all(&base);
        }
    }

    #[test]
    fn missing_nfos_in_cached_dir_trigger_zero_file_probes() {
        let base = unique_temp_dir("no-nfo");
        let movies = base.join("Movies");
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&movies).unwrap();

        let mut files = Vec::new();
        for i in 1..=50 {
            let stem = format!("Clip_{i:03}");
            let path = movies.join(format!("{stem}.mkv"));
            std::fs::write(&path, b"dummy").unwrap();
            files.push((path, stem));
        }

        let mut dir_cache = HashMap::new();
        populate_dir_cache_for(&movies, &mut dir_cache);
        populate_dir_cache_for(&base, &mut dir_cache);
        let mut nfo_cache = NfoCache::new();

        reset_nfo_call_counts();
        for (path, stem) in &files {
            let parsed = find_and_parse_nfo_cached(
                path,
                Some(&base),
                stem,
                false,
                &dir_cache,
                &mut nfo_cache,
            );
            assert_eq!(parsed, NfoMetadata::default());
        }

        assert_eq!(
            read_nfo_file_call_count(),
            0,
            "missing NFOs in cached directories must trigger zero read_nfo_file / is_file probes"
        );
        assert_eq!(parse_nfo_xml_call_count(), 0);

        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn cached_lookup_matches_uncached_across_precedence_extras_and_boundaries() {
        let base = unique_temp_dir("parity");
        let _ = std::fs::remove_dir_all(&base);

        // Above-root tvshow.nfo that must never leak past scan_root
        std::fs::create_dir_all(&base).unwrap();
        std::fs::write(
            base.join("tvshow.nfo"),
            "<tvshow><title>OUTSIDE ROOT</title></tvshow>",
        )
        .unwrap();

        let root = base.join("Library");
        let movie_dir = root.join("Dune");
        let show_dir = root.join("Frieren");
        let season_dir = show_dir.join("Season 01");
        let flat_show_dir = root.join("FlatShow");
        let no_nfo_dir = root.join("NoNfo");
        for d in [&movie_dir, &season_dir, &flat_show_dir, &no_nfo_dir] {
            std::fs::create_dir_all(d).unwrap();
        }

        // Movie with both movie.nfo and <stem>.nfo (stem wins), plus another file falling back to movie.nfo
        std::fs::write(
            movie_dir.join("movie.nfo"),
            "<movie><title>Dune Folder</title><year>2021</year><rating>8.1</rating></movie>",
        )
        .unwrap();
        std::fs::write(
            movie_dir.join("Dune.Stem.nfo"),
            "<movie><title>Dune Stem</title><year>2024</year><rating>8.8</rating></movie>",
        )
        .unwrap();
        let movie_stem = movie_dir.join("Dune.Stem.mkv");
        let movie_fallback = movie_dir.join("Dune.Other.mkv");
        let movie_extra = movie_dir.join("Dune.Trailer.mkv");
        std::fs::write(&movie_stem, b"x").unwrap();
        std::fs::write(&movie_fallback, b"x").unwrap();
        std::fs::write(&movie_extra, b"x").unwrap();

        // Multi-season show: grandparent tvshow.nfo + episode with <stem>.nfo + episode without <stem>.nfo + extra
        std::fs::write(
            show_dir.join("tvshow.nfo"),
            "<tvshow><title>Frieren</title><year>2023</year><rating>9.3</rating><genre>Fantasy</genre><studio>Madhouse</studio><uniqueid type=\"imdb\">tt22248376</uniqueid></tvshow>",
        )
        .unwrap();
        std::fs::write(
            season_dir.join("Ep01.nfo"),
            "<episodedetails><title>The Journey's End</title><plot>Pilot plot.</plot></episodedetails>",
        )
        .unwrap();
        let ep_with_nfo = season_dir.join("Ep01.mkv");
        let ep_without_nfo = season_dir.join("Ep02.mkv");
        let ep_extra = season_dir.join("Ep01.Special.mkv");
        std::fs::write(&ep_with_nfo, b"x").unwrap();
        std::fs::write(&ep_without_nfo, b"x").unwrap();
        std::fs::write(&ep_extra, b"x").unwrap();

        // Flat show: parent tvshow.nfo takes precedence over grandparent, plus per-episode NFO
        std::fs::write(
            flat_show_dir.join("tvshow.nfo"),
            "<tvshow><title>Flat Show</title><year>2020</year></tvshow>",
        )
        .unwrap();
        std::fs::write(
            flat_show_dir.join("Flat01.nfo"),
            "<episodedetails><title>Episode One</title></episodedetails>",
        )
        .unwrap();
        let flat_ep = flat_show_dir.join("Flat01.mkv");
        std::fs::write(&flat_ep, b"x").unwrap();

        // File directly inside root (grandparent is `base`, outside `root`)
        let root_file = root.join("RootFilm.mkv");
        std::fs::write(&root_file, b"x").unwrap();
        let no_nfo_file = no_nfo_dir.join("Plain.mkv");
        std::fs::write(&no_nfo_file, b"x").unwrap();

        let cases: Vec<(&Path, &str, bool)> = vec![
            (&movie_stem, "Dune.Stem", false),
            (&movie_fallback, "Dune.Other", false),
            (&movie_extra, "Dune.Trailer", true),
            (&ep_with_nfo, "Ep01", false),
            (&ep_without_nfo, "Ep02", false),
            (&ep_extra, "Ep01.Special", true),
            (&flat_ep, "Flat01", false),
            (&root_file, "RootFilm", false),
            (&no_nfo_file, "Plain", false),
        ];

        // Test both with populated dir_cache and with empty dir_cache
        for populate in [true, false] {
            let mut dir_cache = HashMap::new();
            if populate {
                for d in [&root, &movie_dir, &season_dir, &flat_show_dir, &no_nfo_dir] {
                    populate_dir_cache_for(d, &mut dir_cache);
                }
            }
            let mut nfo_cache = NfoCache::new();
            for (path, stem, is_extra) in &cases {
                let expected = find_and_parse_nfo_in_root(path, Some(&root), stem, *is_extra);
                let actual = find_and_parse_nfo_cached(
                    path,
                    Some(&root),
                    stem,
                    *is_extra,
                    &dir_cache,
                    &mut nfo_cache,
                );
                assert_eq!(
                    actual,
                    expected,
                    "mismatch for {} (populate_dir_cache={populate})",
                    path.display()
                );
            }
            // Per-episode <stem>.nfo paths must never be inserted into NfoCache
            assert!(
                nfo_cache.get(&season_dir.join("Ep01.nfo")).is_none(),
                "per-episode <stem>.nfo must not be cached in NfoCache"
            );
            assert!(
                nfo_cache.get(&movie_dir.join("Dune.Stem.nfo")).is_none(),
                "per-file <stem>.nfo must not be cached in NfoCache"
            );
        }

        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn benchmark_cached_vs_baseline_nfo_discovery() {
        let base = unique_temp_dir("bench");
        let show_dir = base.join("LongRunningShow");
        let no_nfo_dir = base.join("NoNfoFolder");
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&show_dir).unwrap();
        std::fs::create_dir_all(&no_nfo_dir).unwrap();

        std::fs::write(
            show_dir.join("tvshow.nfo"),
            r#"<?xml version="1.0" encoding="utf-8"?>
            <tvshow>
                <title>Long Running Series</title>
                <originaltitle>Long Running Series</originaltitle>
                <premiered>2016-04-03</premiered>
                <ratings>
                    <rating name="tmdb" max="10" default="true">
                        <value>8.9</value>
                    </rating>
                </ratings>
                <plot>A sprawling ten-season television drama spanning two hundred episodes with rich metadata, multiple genres, directors, studio info, and cast entries.</plot>
                <genre>Drama</genre>
                <genre>Sci-Fi</genre>
                <genre>Mystery</genre>
                <director>Jane Doe</director>
                <studio>Luma Studios</studio>
                <actor><name>Actor One</name></actor>
                <actor><name>Actor Two</name></actor>
                <actor><name>Actor Three</name></actor>
                <uniqueid type="tmdb">123456</uniqueid>
                <uniqueid type="imdb">tt1234567</uniqueid>
            </tvshow>"#,
        )
        .unwrap();

        let mut dir_cache = HashMap::new();
        let mut episodes = Vec::with_capacity(200);
        for season in 1..=10 {
            let sdir = show_dir.join(format!("Season {season:02}"));
            std::fs::create_dir_all(&sdir).unwrap();
            for ep in 1..=20 {
                let stem = format!("LongRunningSeries.S{season:02}E{ep:02}");
                let path = sdir.join(format!("{stem}.mkv"));
                std::fs::write(&path, b"dummy").unwrap();
                episodes.push((path, stem));
            }
            populate_dir_cache_for(&sdir, &mut dir_cache);
        }

        let mut no_nfo_files = Vec::with_capacity(200);
        for i in 1..=200 {
            let stem = format!("Standalone_{i:03}");
            let path = no_nfo_dir.join(format!("{stem}.mkv"));
            std::fs::write(&path, b"dummy").unwrap();
            no_nfo_files.push((path, stem));
        }
        populate_dir_cache_for(&no_nfo_dir, &mut dir_cache);
        populate_dir_cache_for(&base, &mut dir_cache);

        // Baseline: uncached find_and_parse_nfo_in_root
        reset_nfo_call_counts();
        let baseline_start = std::time::Instant::now();
        let mut baseline_ep_results = Vec::with_capacity(episodes.len());
        for (path, stem) in &episodes {
            baseline_ep_results.push(find_and_parse_nfo_in_root(path, Some(&base), stem, false));
        }
        let mut baseline_none_results = Vec::with_capacity(no_nfo_files.len());
        for (path, stem) in &no_nfo_files {
            baseline_none_results.push(find_and_parse_nfo_in_root(path, Some(&base), stem, false));
        }
        let baseline_elapsed = baseline_start.elapsed();
        let baseline_reads = read_nfo_file_call_count();
        let baseline_parses = parse_nfo_xml_call_count();

        // Cached: find_and_parse_nfo_cached with dir_cache + NfoCache
        let mut nfo_cache = NfoCache::new();
        reset_nfo_call_counts();
        let cached_start = std::time::Instant::now();
        let mut cached_ep_results = Vec::with_capacity(episodes.len());
        for (path, stem) in &episodes {
            cached_ep_results.push(find_and_parse_nfo_cached(
                path,
                Some(&base),
                stem,
                false,
                &dir_cache,
                &mut nfo_cache,
            ));
        }
        let ep_reads_after_tv = read_nfo_file_call_count();
        let mut cached_none_results = Vec::with_capacity(no_nfo_files.len());
        for (path, stem) in &no_nfo_files {
            cached_none_results.push(find_and_parse_nfo_cached(
                path,
                Some(&base),
                stem,
                false,
                &dir_cache,
                &mut nfo_cache,
            ));
        }
        let cached_elapsed = cached_start.elapsed();
        let cached_reads = read_nfo_file_call_count();
        let cached_parses = parse_nfo_xml_call_count();

        eprintln!(
            "[bench-nfo-400] baseline={:.2}ms reads={} parses={} | cached={:.2}ms reads={} parses={}",
            baseline_elapsed.as_secs_f64() * 1000.0,
            baseline_reads,
            baseline_parses,
            cached_elapsed.as_secs_f64() * 1000.0,
            cached_reads,
            cached_parses
        );

        assert_eq!(baseline_parses, 200);
        assert_eq!(cached_parses, 1);
        assert_eq!(ep_reads_after_tv, 1);
        assert_eq!(
            cached_reads, 1,
            "200 no-NFO files in cached dir must add zero read_nfo_file calls"
        );
        assert_eq!(cached_ep_results, baseline_ep_results);
        assert_eq!(cached_none_results, baseline_none_results);

        let _ = std::fs::remove_dir_all(&base);
    }
}
