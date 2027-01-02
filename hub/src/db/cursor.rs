use super::{LibraryDb, MediaItem, MediaQueryOpts, MediaSummary, escape_like, oklab_spectrum_key};
use rusqlite::Connection;
use serde::{Deserialize, Serialize};

pub(super) const MEDIA_SELECT_COLUMNS: &str = "m.id, m.path, m.title, m.year, m.season_episode, m.container, m.badges_json, m.size_bytes, m.resume_sec, m.duration_sec, m.is_favorite, m.last_played_at, m.folder_root, m.poster_path, m.backdrop_path, m.source_id, m.is_watched, m.is_extra, m.overview, m.rating, m.clearlogo_path, m.accent_color, m.genres_json, m.director, m.studio, m.actors_json, m.tmdb_id, m.imdb_id, m.clip_start_sec, m.clip_end_sec, m.backing_path";

pub(super) const MEDIA_SUMMARY_SELECT_COLUMNS: &str = "m.id, m.path, m.title, m.year, m.season_episode, m.container, m.badges_json, m.size_bytes, m.resume_sec, m.duration_sec, m.is_favorite, m.last_played_at, m.folder_root, m.poster_path, m.backdrop_path, m.source_id, m.is_watched, m.is_extra, m.rating, m.clearlogo_path, m.accent_color, m.clip_start_sec, m.clip_end_sec, m.backing_path";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MediaSort {
    Recent,
    Title,
    Year,
    Rating,
    Size,
    Duration,
    Spectrum,
}

impl MediaSort {
    pub fn parse(value: &str) -> Option<Self> {
        match value.trim() {
            "" | "recent" => Some(Self::Recent),
            "title" => Some(Self::Title),
            "year" => Some(Self::Year),
            "rating" => Some(Self::Rating),
            "size" => Some(Self::Size),
            "duration" => Some(Self::Duration),
            "spectrum" => Some(Self::Spectrum),
            _ => None,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(rename_all = "camelCase")]
pub struct MediaCursor {
    pub id: i64,
    pub is_extra: bool,
    pub updated_at: String,
    pub sort_text: String,
    pub sort_num: f64,
    pub sort_size: i64,
}

pub struct MediaPageRequest<'a> {
    pub query: Option<&'a str>,
    pub filter: Option<&'a str>,
    pub folder: Option<&'a str>,
    pub limit: usize,
    pub offset: usize,
    pub sort: MediaSort,
    pub ascending: bool,
    pub cursor: Option<&'a MediaCursor>,
    pub include_total: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct HistoryCursor {
    pub last_played_at: String,
    pub id: i64,
}

pub struct HistoryPageRequest<'a> {
    pub query: Option<&'a str>,
    pub status: Option<&'a str>,
    pub limit: usize,
    pub offset: usize,
    pub cursor: Option<&'a HistoryCursor>,
    pub include_total: bool,
}

fn build_media_cursor_predicate(
    sort: MediaSort,
    ascending: bool,
    cursor: &MediaCursor,
) -> (String, Vec<rusqlite::types::Value>) {
    use rusqlite::types::Value as SqlValue;
    let row_op = if ascending { ">" } else { "<" };
    let bound_op = if ascending { ">=" } else { "<=" };
    let excl_id_op = if ascending { "<=" } else { ">=" };
    match sort {
        MediaSort::Recent => {
            // Descending recency ties break by size DESC then id ASC; ascending reverses the keys.
            let recent_excl_id_op = if ascending { ">=" } else { "<=" };
            let clause = format!(
                "(m.updated_at, m.size_bytes) {bound_op} (?, ?) AND NOT (m.updated_at = ? AND m.size_bytes = ? AND m.id {recent_excl_id_op} ?)"
            );
            (
                clause,
                vec![
                    SqlValue::Text(cursor.updated_at.clone()),
                    SqlValue::Integer(cursor.sort_size),
                    SqlValue::Text(cursor.updated_at.clone()),
                    SqlValue::Integer(cursor.sort_size),
                    SqlValue::Integer(cursor.id),
                ],
            )
        }
        MediaSort::Title => {
            let clause = format!(
                "m.title COLLATE NOCASE {bound_op} ? AND NOT (m.title COLLATE NOCASE = ? AND m.id {excl_id_op} ?)"
            );
            (
                clause,
                vec![
                    SqlValue::Text(cursor.sort_text.clone()),
                    SqlValue::Text(cursor.sort_text.clone()),
                    SqlValue::Integer(cursor.id),
                ],
            )
        }
        MediaSort::Year => {
            let year_val = SqlValue::Integer(cursor.sort_num as i64);
            let clause = format!(
                "COALESCE(m.year, 0) {bound_op} ? AND NOT (COALESCE(m.year, 0) = ? AND m.id {excl_id_op} ?)"
            );
            (
                clause,
                vec![year_val.clone(), year_val, SqlValue::Integer(cursor.id)],
            )
        }
        MediaSort::Rating => (
            format!("(m.rating, m.id) {row_op} (?, ?)"),
            vec![
                SqlValue::Real(cursor.sort_num),
                SqlValue::Integer(cursor.id),
            ],
        ),
        MediaSort::Size => (
            format!("(m.size_bytes, m.id) {row_op} (?, ?)"),
            vec![
                SqlValue::Integer(cursor.sort_size),
                SqlValue::Integer(cursor.id),
            ],
        ),
        MediaSort::Duration => (
            format!("(m.duration_sec, m.id) {row_op} (?, ?)"),
            vec![
                SqlValue::Real(cursor.sort_num),
                SqlValue::Integer(cursor.id),
            ],
        ),
        MediaSort::Spectrum => (
            format!("(m.oklab_hue, m.id) {row_op} (?, ?)"),
            vec![
                SqlValue::Real(cursor.sort_num),
                SqlValue::Integer(cursor.id),
            ],
        ),
    }
}

#[allow(clippy::too_many_arguments)]
fn build_media_cursor_fields(
    id: i64,
    is_extra: bool,
    updated_at: String,
    title: &str,
    year: Option<i32>,
    rating: f64,
    duration_sec: f64,
    size_bytes: i64,
    accent_color: &str,
    sort: MediaSort,
) -> MediaCursor {
    let sort_num = match sort {
        MediaSort::Year => year.unwrap_or(0) as f64,
        MediaSort::Rating => rating,
        MediaSort::Duration => duration_sec,
        MediaSort::Spectrum => oklab_spectrum_key(accent_color),
        MediaSort::Recent | MediaSort::Title | MediaSort::Size => 0.0,
    };
    MediaCursor {
        id,
        is_extra,
        updated_at,
        sort_text: if sort == MediaSort::Title {
            title.to_string()
        } else {
            String::new()
        },
        sort_num,
        sort_size: size_bytes,
    }
}

fn build_media_cursor_from_item(
    item: &MediaItem,
    updated_at: String,
    sort: MediaSort,
) -> MediaCursor {
    build_media_cursor_fields(
        item.id,
        item.is_extra,
        updated_at,
        &item.title,
        item.year,
        item.rating,
        item.duration_sec,
        item.size_bytes,
        &item.accent_color,
        sort,
    )
}

fn build_media_cursor_from_summary(
    item: &MediaSummary,
    updated_at: String,
    sort: MediaSort,
) -> MediaCursor {
    build_media_cursor_fields(
        item.id,
        item.is_extra,
        updated_at,
        &item.title,
        item.year,
        item.rating,
        item.duration_sec,
        item.size_bytes,
        &item.accent_color,
        sort,
    )
}

impl LibraryDb {
    #[allow(clippy::too_many_arguments)]
    pub(super) fn build_media_cursor_query(
        &self,
        query: Option<&str>,
        filter: Option<&str>,
        folder: Option<&str>,
        sort: MediaSort,
        ascending: bool,
        partition_is_extra: Option<bool>,
        cursor: Option<&MediaCursor>,
        force_like_fallback: bool,
        probe_limit: usize,
        offset: usize,
        select_columns: &str,
    ) -> (String, String, Vec<rusqlite::types::Value>, usize, bool) {
        use rusqlite::types::Value as SqlValue;
        let (from_join, mut where_sql, base_binds, used_fts) =
            self.build_media_query_parts(MediaQueryOpts {
                query,
                filter,
                folder,
                after_id: None,
                force_like_fallback,
            });
        let count_sql = format!("SELECT COUNT(*) {from_join}{where_sql}");
        let mut all_binds: Vec<SqlValue> = base_binds.into_iter().map(SqlValue::Text).collect();
        let count_bind_count = all_binds.len();

        let append_where = |where_sql: &mut String, expr: &str| {
            if where_sql.is_empty() {
                where_sql.push_str(" WHERE ");
            } else {
                where_sql.push_str(" AND ");
            }
            where_sql.push_str(expr);
        };

        if let Some(is_extra) = partition_is_extra {
            append_where(&mut where_sql, "m.is_extra = ?");
            all_binds.push(SqlValue::Integer(i64::from(is_extra)));
        }

        if let Some(cur) = cursor {
            let (clause, mut cursor_binds) = build_media_cursor_predicate(sort, ascending, cur);
            append_where(&mut where_sql, &format!("({clause})"));
            all_binds.append(&mut cursor_binds);
        }

        let asc_sql = if ascending { "ASC" } else { "DESC" };
        let order_clause = match sort {
            MediaSort::Recent => {
                let id_dir = if ascending { "DESC" } else { "ASC" };
                format!(
                    "ORDER BY m.is_extra ASC, m.updated_at {asc_sql}, m.size_bytes {asc_sql}, m.id {id_dir}"
                )
            }
            MediaSort::Title => {
                format!("ORDER BY m.is_extra ASC, m.title COLLATE NOCASE {asc_sql}, m.id {asc_sql}")
            }
            MediaSort::Year => {
                format!("ORDER BY m.is_extra ASC, COALESCE(m.year, 0) {asc_sql}, m.id {asc_sql}")
            }
            MediaSort::Rating => {
                format!("ORDER BY m.is_extra ASC, m.rating {asc_sql}, m.id {asc_sql}")
            }
            MediaSort::Size => {
                format!("ORDER BY m.is_extra ASC, m.size_bytes {asc_sql}, m.id {asc_sql}")
            }
            MediaSort::Duration => {
                format!("ORDER BY m.is_extra ASC, m.duration_sec {asc_sql}, m.id {asc_sql}")
            }
            MediaSort::Spectrum => {
                format!("ORDER BY m.is_extra ASC, m.oklab_hue {asc_sql}, m.id {asc_sql}")
            }
        };
        let offset_sql = if cursor.is_none() && offset > 0 {
            format!(" OFFSET {offset}")
        } else {
            String::new()
        };
        let select_sql = format!(
            "SELECT {select_columns}, m.updated_at {from_join}{where_sql} {order_clause} LIMIT {probe_limit}{offset_sql}"
        );
        (select_sql, count_sql, all_binds, count_bind_count, used_fts)
    }

    fn query_cursor_rows<T, F>(
        &self,
        conn: &Connection,
        sql: &str,
        binds: &[rusqlite::types::Value],
        updated_col: usize,
        map_row: &F,
    ) -> rusqlite::Result<Vec<(T, String)>>
    where
        F: Fn(&rusqlite::Row<'_>) -> rusqlite::Result<T>,
    {
        let params_refs: Vec<&dyn rusqlite::ToSql> =
            binds.iter().map(|v| v as &dyn rusqlite::ToSql).collect();
        let mut stmt = conn.prepare(sql)?;
        let rows = stmt.query_map(params_refs.as_slice(), |row| {
            let item = map_row(row)?;
            let updated_at: String = row.get(updated_col)?;
            Ok((item, updated_at))
        })?;
        rows.collect::<rusqlite::Result<Vec<_>>>()
    }

    fn list_cursor_page<T, F, C>(
        &self,
        req: MediaPageRequest<'_>,
        select_columns: &str,
        updated_col: usize,
        map_row: F,
        make_cursor: C,
    ) -> rusqlite::Result<(Vec<T>, i64, bool, Option<MediaCursor>)>
    where
        F: Fn(&rusqlite::Row<'_>) -> rusqlite::Result<T>,
        C: Fn(&T, String, MediaSort) -> MediaCursor,
    {
        let conn = self.lock_reader();
        if req.limit == 0 {
            if !req.include_total {
                return Ok((Vec::new(), 0, false, None));
            }
            let (_, count_sql, binds, count_bind_count, used_fts) = self.build_media_cursor_query(
                req.query,
                req.filter,
                req.folder,
                req.sort,
                req.ascending,
                None,
                None,
                false,
                1,
                0,
                select_columns,
            );
            let params_refs: Vec<&dyn rusqlite::ToSql> = binds[..count_bind_count]
                .iter()
                .map(|v| v as &dyn rusqlite::ToSql)
                .collect();
            let mut total: i64 =
                conn.query_row(&count_sql, params_refs.as_slice(), |r| r.get(0))?;
            if total == 0 && used_fts && self.should_fallback_to_like(req.query) {
                let (_, fb_count_sql, fb_binds, fb_count_binds, _) = self.build_media_cursor_query(
                    req.query,
                    req.filter,
                    req.folder,
                    req.sort,
                    req.ascending,
                    None,
                    None,
                    true,
                    1,
                    0,
                    select_columns,
                );
                let fb_refs: Vec<&dyn rusqlite::ToSql> = fb_binds[..fb_count_binds]
                    .iter()
                    .map(|v| v as &dyn rusqlite::ToSql)
                    .collect();
                total = conn.query_row(&fb_count_sql, fb_refs.as_slice(), |r| r.get(0))?;
            }
            return Ok((Vec::new(), total, total > 0, None));
        }

        let eff_limit = req.limit.min(super::MAX_LIBRARY_PAGE_LIMIT);
        let probe_limit = eff_limit.saturating_add(1);

        struct CursorPassResult<T> {
            rows: Vec<(T, String)>,
            count_sql: String,
            binds: Vec<rusqlite::types::Value>,
            count_bind_count: usize,
            used_fts: bool,
        }

        let fetch_pass = |force_like_fallback: bool| -> rusqlite::Result<CursorPassResult<T>> {
            if req.cursor.is_none() && req.offset > 0 {
                let (sql, count_sql, binds, count_bind_count, used_fts) = self
                    .build_media_cursor_query(
                        req.query,
                        req.filter,
                        req.folder,
                        req.sort,
                        req.ascending,
                        None,
                        None,
                        force_like_fallback,
                        probe_limit,
                        req.offset,
                        select_columns,
                    );
                let rows = self.query_cursor_rows(&conn, &sql, &binds, updated_col, &map_row)?;
                return Ok(CursorPassResult {
                    rows,
                    count_sql,
                    binds,
                    count_bind_count,
                    used_fts,
                });
            }

            if req.cursor.is_some_and(|c| c.is_extra) || req.filter == Some("extras") {
                let extra_cursor = req.cursor.filter(|c| c.is_extra);
                let (sql, count_sql, binds, count_bind_count, used_fts) = self
                    .build_media_cursor_query(
                        req.query,
                        req.filter,
                        req.folder,
                        req.sort,
                        req.ascending,
                        Some(true),
                        extra_cursor,
                        force_like_fallback,
                        probe_limit,
                        0,
                        select_columns,
                    );
                let rows = self.query_cursor_rows(&conn, &sql, &binds, updated_col, &map_row)?;
                return Ok(CursorPassResult {
                    rows,
                    count_sql,
                    binds,
                    count_bind_count,
                    used_fts,
                });
            }

            let (sql_main, count_sql, binds_main, count_bind_count, used_fts) = self
                .build_media_cursor_query(
                    req.query,
                    req.filter,
                    req.folder,
                    req.sort,
                    req.ascending,
                    Some(false),
                    req.cursor,
                    force_like_fallback,
                    probe_limit,
                    0,
                    select_columns,
                );
            let mut rows =
                self.query_cursor_rows(&conn, &sql_main, &binds_main, updated_col, &map_row)?;
            if rows.len() < probe_limit {
                let remaining_probe = probe_limit - rows.len();
                let (sql_extra, _, binds_extra, _, _) = self.build_media_cursor_query(
                    req.query,
                    req.filter,
                    req.folder,
                    req.sort,
                    req.ascending,
                    Some(true),
                    None,
                    force_like_fallback,
                    remaining_probe,
                    0,
                    select_columns,
                );
                let extra_rows =
                    self.query_cursor_rows(&conn, &sql_extra, &binds_extra, updated_col, &map_row)?;
                rows.extend(extra_rows);
            }
            Ok(CursorPassResult {
                rows,
                count_sql,
                binds: binds_main,
                count_bind_count,
                used_fts,
            })
        };

        let mut pass = fetch_pass(false)?;

        // Fall back to multi-token LIKE only when FTS tokenization could miss punctuation or non-trigram substrings
        if pass.rows.is_empty() && pass.used_fts && self.should_fallback_to_like(req.query) {
            pass = fetch_pass(true)?;
        }

        let total: i64 = if req.include_total {
            let params_refs: Vec<&dyn rusqlite::ToSql> = pass.binds[..pass.count_bind_count]
                .iter()
                .map(|v| v as &dyn rusqlite::ToSql)
                .collect();
            conn.query_row(&pass.count_sql, params_refs.as_slice(), |r| r.get(0))?
        } else {
            0
        };
        let mut rows = pass.rows;
        let has_more = rows.len() > eff_limit;
        rows.truncate(eff_limit);
        let next_cursor = if has_more {
            rows.last()
                .map(|(item, updated_at)| make_cursor(item, updated_at.clone(), req.sort))
        } else {
            None
        };
        Ok((
            rows.into_iter().map(|(item, _)| item).collect(),
            total,
            has_more,
            next_cursor,
        ))
    }

    pub fn list_media_page_cursor(
        &self,
        req: MediaPageRequest<'_>,
    ) -> rusqlite::Result<(Vec<MediaItem>, i64, bool, Option<MediaCursor>)> {
        self.list_cursor_page(
            req,
            MEDIA_SELECT_COLUMNS,
            31,
            Self::map_media_row,
            build_media_cursor_from_item,
        )
    }

    pub fn list_media_summary_page_cursor(
        &self,
        req: MediaPageRequest<'_>,
    ) -> rusqlite::Result<(Vec<MediaSummary>, i64, bool, Option<MediaCursor>)> {
        self.list_cursor_page(
            req,
            MEDIA_SUMMARY_SELECT_COLUMNS,
            24,
            Self::map_media_summary_row,
            build_media_cursor_from_summary,
        )
    }

    #[allow(clippy::too_many_arguments)]
    fn build_history_cursor_query(
        &self,
        query: Option<&str>,
        status: Option<&str>,
        cursor: Option<&HistoryCursor>,
        force_like_fallback: bool,
        limit: usize,
        offset: usize,
        select_columns: &str,
    ) -> (String, String, Vec<rusqlite::types::Value>, usize, bool) {
        use rusqlite::types::Value as SqlValue;
        let mut from_join = String::from("FROM media_items m");
        let mut where_clauses: Vec<String> = vec!["m.last_played_at IS NOT NULL".into()];
        let mut binds: Vec<SqlValue> = Vec::new();
        let mut used_fts = false;

        match status.map(str::trim).unwrap_or("all") {
            "watching" => where_clauses.push("m.is_watched = 0".into()),
            "finished" => where_clauses.push("m.is_watched = 1".into()),
            _ => {}
        }

        if let Some(q) = query.map(str::trim).filter(|s| !s.is_empty()) {
            let fts_tokens: Vec<String> = q
                .split(|c: char| !c.is_alphanumeric())
                .filter(|w| !w.is_empty())
                .map(|w| format!("\"{w}\"*"))
                .collect();
            let raw_tokens: Vec<String> = q
                .split_whitespace()
                .map(|w| w.replace('"', ""))
                .filter(|w| !w.is_empty())
                .collect();
            let long_tokens: Vec<&String> = raw_tokens
                .iter()
                .filter(|w| w.chars().count() >= 3)
                .collect();
            let short_tokens: Vec<&String> = raw_tokens
                .iter()
                .filter(|w| w.chars().count() < 3)
                .collect();

            if !force_like_fallback && self.has_trigram_fts && !long_tokens.is_empty() {
                from_join.push_str(" INNER JOIN media_fts_trigram ft ON ft.rowid = m.id");
                where_clauses.push("media_fts_trigram MATCH ?".into());
                let tri_expr: Vec<String> =
                    long_tokens.iter().map(|w| format!("\"{w}\"")).collect();
                binds.push(SqlValue::Text(tri_expr.join(" AND ")));
                for tok in short_tokens {
                    let like = format!("%{}%", escape_like(tok));
                    where_clauses.push(
                        "(m.title LIKE ? ESCAPE '\\' OR m.file_name LIKE ? ESCAPE '\\' OR m.badges_json LIKE ? ESCAPE '\\' OR m.season_episode LIKE ? ESCAPE '\\')".into(),
                    );
                    binds.push(SqlValue::Text(like.clone()));
                    binds.push(SqlValue::Text(like.clone()));
                    binds.push(SqlValue::Text(like.clone()));
                    binds.push(SqlValue::Text(like));
                }
                used_fts = true;
            } else if !force_like_fallback
                && !self.has_trigram_fts
                && !fts_tokens.is_empty()
                && short_tokens.is_empty()
            {
                from_join.push_str(" INNER JOIN media_fts f ON f.rowid = m.id");
                where_clauses.push("media_fts MATCH ?".into());
                binds.push(SqlValue::Text(fts_tokens.join(" AND ")));
                used_fts = true;
            } else {
                let like_tokens: Vec<&str> =
                    q.split_whitespace().filter(|w| !w.is_empty()).collect();
                for tok in like_tokens {
                    let like = format!("%{}%", escape_like(tok));
                    where_clauses.push(
                        "(m.title LIKE ? ESCAPE '\\' OR m.file_name LIKE ? ESCAPE '\\' OR m.badges_json LIKE ? ESCAPE '\\' OR m.season_episode LIKE ? ESCAPE '\\')".into(),
                    );
                    binds.push(SqlValue::Text(like.clone()));
                    binds.push(SqlValue::Text(like.clone()));
                    binds.push(SqlValue::Text(like.clone()));
                    binds.push(SqlValue::Text(like));
                }
            }
        }

        let base_where = format!(" WHERE {}", where_clauses.join(" AND "));
        let count_sql = format!("SELECT COUNT(*) {from_join}{base_where}");
        let count_bind_count = binds.len();

        let mut full_where = base_where;
        if let Some(cur) = cursor {
            full_where.push_str(" AND (m.last_played_at, m.id) < (?, ?)");
            binds.push(SqlValue::Text(cur.last_played_at.clone()));
            binds.push(SqlValue::Integer(cur.id));
        }

        let probe_limit = limit.saturating_add(1);
        let offset_sql = if cursor.is_none() && offset > 0 {
            format!(" OFFSET {offset}")
        } else {
            String::new()
        };
        let select_sql = format!(
            "SELECT {select_columns} {from_join}{full_where} ORDER BY m.last_played_at DESC, m.id DESC LIMIT {probe_limit}{offset_sql}"
        );
        (select_sql, count_sql, binds, count_bind_count, used_fts)
    }

    fn list_history_cursor_internal<T, F, C>(
        &self,
        req: HistoryPageRequest<'_>,
        select_columns: &str,
        map_row: F,
        make_cursor: C,
    ) -> rusqlite::Result<(Vec<T>, i64, bool, Option<HistoryCursor>)>
    where
        F: Fn(&rusqlite::Row<'_>) -> rusqlite::Result<T>,
        C: Fn(&T) -> Option<HistoryCursor>,
    {
        let conn = self.lock_reader();
        if req.limit == 0 {
            if !req.include_total {
                return Ok((Vec::new(), 0, false, None));
            }
            let (_, count_sql, binds, count_bind_count, used_fts) = self
                .build_history_cursor_query(
                    req.query,
                    req.status,
                    None,
                    false,
                    0,
                    0,
                    select_columns,
                );
            let params_refs: Vec<&dyn rusqlite::ToSql> = binds[..count_bind_count]
                .iter()
                .map(|v| v as &dyn rusqlite::ToSql)
                .collect();
            let mut total: i64 =
                conn.query_row(&count_sql, params_refs.as_slice(), |r| r.get(0))?;
            if total == 0 && used_fts && self.should_fallback_to_like(req.query) {
                let (_, fb_count_sql, fb_binds, fb_count_binds, _) = self
                    .build_history_cursor_query(
                        req.query,
                        req.status,
                        None,
                        true,
                        0,
                        0,
                        select_columns,
                    );
                let fb_refs: Vec<&dyn rusqlite::ToSql> = fb_binds[..fb_count_binds]
                    .iter()
                    .map(|v| v as &dyn rusqlite::ToSql)
                    .collect();
                total = conn.query_row(&fb_count_sql, fb_refs.as_slice(), |r| r.get(0))?;
            }
            return Ok((Vec::new(), total, total > 0, None));
        }

        let eff_limit = req.limit.min(super::MAX_LIBRARY_PAGE_LIMIT);
        let (sql, count_sql, binds, count_bind_count, used_fts) = self.build_history_cursor_query(
            req.query,
            req.status,
            req.cursor,
            false,
            eff_limit,
            req.offset,
            select_columns,
        );
        let run_select =
            |qsql: &str, qbinds: &[rusqlite::types::Value]| -> rusqlite::Result<Vec<T>> {
                let prefs: Vec<&dyn rusqlite::ToSql> =
                    qbinds.iter().map(|v| v as &dyn rusqlite::ToSql).collect();
                let mut stmt = conn.prepare(qsql)?;
                let rows = stmt.query_map(prefs.as_slice(), &map_row)?;
                rows.collect::<rusqlite::Result<Vec<_>>>()
            };

        let mut items = run_select(&sql, &binds)?;
        let mut active_binds = binds;
        let mut active_count_bind_count = count_bind_count;
        let mut active_count_sql = count_sql;

        if items.is_empty() && used_fts && self.should_fallback_to_like(req.query) {
            let (fb_sql, fb_count_sql, fb_binds, fb_count_binds, _) = self
                .build_history_cursor_query(
                    req.query,
                    req.status,
                    req.cursor,
                    true,
                    eff_limit,
                    req.offset,
                    select_columns,
                );
            items = run_select(&fb_sql, &fb_binds)?;
            active_binds = fb_binds;
            active_count_bind_count = fb_count_binds;
            active_count_sql = fb_count_sql;
        }

        let total: i64 = if req.include_total {
            let count_refs: Vec<&dyn rusqlite::ToSql> = active_binds[..active_count_bind_count]
                .iter()
                .map(|v| v as &dyn rusqlite::ToSql)
                .collect();
            conn.query_row(&active_count_sql, count_refs.as_slice(), |r| r.get(0))?
        } else {
            0
        };
        let has_more = items.len() > eff_limit;
        items.truncate(eff_limit);
        let next_cursor = if has_more {
            items.last().and_then(&make_cursor)
        } else {
            None
        };
        Ok((items, total, has_more, next_cursor))
    }

    #[cfg(test)]
    pub(super) fn explain_media_cursor_plan(
        &self,
        sort: MediaSort,
        ascending: bool,
        partition_is_extra: bool,
        cursor: Option<&MediaCursor>,
    ) -> rusqlite::Result<Vec<String>> {
        let conn = self.lock_reader();
        let (sql, _, binds, _, _) = self.build_media_cursor_query(
            None,
            None,
            None,
            sort,
            ascending,
            Some(partition_is_extra),
            cursor,
            false,
            301,
            0,
            MEDIA_SUMMARY_SELECT_COLUMNS,
        );
        let explain_sql = format!("EXPLAIN QUERY PLAN {sql}");
        let params_refs: Vec<&dyn rusqlite::ToSql> =
            binds.iter().map(|v| v as &dyn rusqlite::ToSql).collect();
        let mut stmt = conn.prepare(&explain_sql)?;
        let rows = stmt.query_map(params_refs.as_slice(), |r| r.get::<_, String>(3))?;
        rows.collect()
    }

    #[cfg(test)]
    pub(super) fn explain_history_cursor_plan(
        &self,
        cursor: Option<&HistoryCursor>,
    ) -> rusqlite::Result<Vec<String>> {
        let conn = self.lock_reader();
        let (sql, _, binds, _, _) = self.build_history_cursor_query(
            None,
            None,
            cursor,
            false,
            300,
            0,
            MEDIA_SUMMARY_SELECT_COLUMNS,
        );
        let explain_sql = format!("EXPLAIN QUERY PLAN {sql}");
        let params_refs: Vec<&dyn rusqlite::ToSql> =
            binds.iter().map(|v| v as &dyn rusqlite::ToSql).collect();
        let mut stmt = conn.prepare(&explain_sql)?;
        let rows = stmt.query_map(params_refs.as_slice(), |r| r.get::<_, String>(3))?;
        rows.collect()
    }

    pub fn list_history_page_cursor(
        &self,
        req: HistoryPageRequest<'_>,
    ) -> rusqlite::Result<(Vec<MediaItem>, i64, bool, Option<HistoryCursor>)> {
        self.list_history_cursor_internal(req, MEDIA_SELECT_COLUMNS, Self::map_media_row, |item| {
            item.last_played_at.as_ref().map(|ts| HistoryCursor {
                last_played_at: ts.clone(),
                id: item.id,
            })
        })
    }

    pub fn list_history_summary_page_cursor(
        &self,
        req: HistoryPageRequest<'_>,
    ) -> rusqlite::Result<(Vec<MediaSummary>, i64, bool, Option<HistoryCursor>)> {
        self.list_history_cursor_internal(
            req,
            MEDIA_SUMMARY_SELECT_COLUMNS,
            Self::map_media_summary_row,
            |item| {
                item.last_played_at.as_ref().map(|ts| HistoryCursor {
                    last_played_at: ts.clone(),
                    id: item.id,
                })
            },
        )
    }
}
