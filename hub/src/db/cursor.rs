use super::{LibraryDb, MediaItem, MediaQueryOpts, MediaSummary};
use rusqlite::Connection;
use serde::{Deserialize, Serialize};

pub(super) const MEDIA_SELECT_COLUMNS: &str = "m.id, m.path, m.title, m.year, m.season_episode, m.container, m.badges_json, m.size_bytes, m.resume_sec, m.duration_sec, m.is_favorite, m.last_played_at, m.folder_root, m.poster_path, m.backdrop_path, m.source_id, m.is_watched, m.is_extra, m.overview, m.rating, m.clearlogo_path, m.accent_color, m.genres_json, m.director, m.studio, m.actors_json, m.tmdb_id, m.imdb_id";

const MEDIA_SUMMARY_SELECT_COLUMNS: &str = "m.id, m.path, m.title, m.year, m.season_episode, m.container, m.badges_json, m.size_bytes, m.resume_sec, m.duration_sec, m.is_favorite, m.last_played_at, m.folder_root, m.poster_path, m.backdrop_path, m.source_id, m.is_watched, m.is_extra, m.overview, m.rating, m.clearlogo_path, m.accent_color";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MediaSort {
    Recent,
    Title,
    Year,
    Rating,
    Size,
    Duration,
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
}

fn build_media_cursor_predicate(
    sort: MediaSort,
    ascending: bool,
    cursor: &MediaCursor,
) -> (String, Vec<rusqlite::types::Value>) {
    use rusqlite::types::Value as SqlValue;
    let key_op = if ascending { ">" } else { "<" };
    let id_op = if ascending { ">" } else { "<" };
    let extra = SqlValue::Integer(i64::from(cursor.is_extra));
    match sort {
        MediaSort::Recent => {
            // Descending recency ties break by size DESC then id ASC; ascending reverses the keys.
            let text_op = key_op;
            let size_op = key_op;
            let recent_id_op = if ascending { "<" } else { ">" };
            let clause = format!(
                "m.is_extra > ? OR (m.is_extra = ? AND (m.updated_at {text_op} ? OR (m.updated_at = ? AND (m.size_bytes {size_op} ? OR (m.size_bytes = ? AND m.id {recent_id_op} ?)))))"
            );
            (
                clause,
                vec![
                    extra.clone(),
                    extra,
                    SqlValue::Text(cursor.updated_at.clone()),
                    SqlValue::Text(cursor.updated_at.clone()),
                    SqlValue::Integer(cursor.sort_size),
                    SqlValue::Integer(cursor.sort_size),
                    SqlValue::Integer(cursor.id),
                ],
            )
        }
        MediaSort::Title => {
            let clause = format!(
                "m.is_extra > ? OR (m.is_extra = ? AND (m.title COLLATE NOCASE {key_op} ? OR (m.title COLLATE NOCASE = ? AND m.id {id_op} ?)))"
            );
            (
                clause,
                vec![
                    extra.clone(),
                    extra,
                    SqlValue::Text(cursor.sort_text.clone()),
                    SqlValue::Text(cursor.sort_text.clone()),
                    SqlValue::Integer(cursor.id),
                ],
            )
        }
        MediaSort::Year | MediaSort::Rating | MediaSort::Size | MediaSort::Duration => {
            let (expr, value) = match sort {
                MediaSort::Year => (
                    "CAST(COALESCE(m.year, 0) AS REAL)",
                    SqlValue::Real(cursor.sort_num),
                ),
                MediaSort::Rating => ("COALESCE(m.rating, 0.0)", SqlValue::Real(cursor.sort_num)),
                MediaSort::Size => (
                    "CAST(m.size_bytes AS REAL)",
                    SqlValue::Real(cursor.sort_size as f64),
                ),
                MediaSort::Duration => (
                    "COALESCE(m.duration_sec, 0.0)",
                    SqlValue::Real(cursor.sort_num),
                ),
                MediaSort::Recent | MediaSort::Title => unreachable!(),
            };
            let clause = format!(
                "m.is_extra > ? OR (m.is_extra = ? AND ({expr} {key_op} ? OR ({expr} = ? AND m.id {id_op} ?)))"
            );
            (
                clause,
                vec![
                    extra.clone(),
                    extra,
                    value.clone(),
                    value,
                    SqlValue::Integer(cursor.id),
                ],
            )
        }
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
    sort: MediaSort,
) -> MediaCursor {
    let sort_num = match sort {
        MediaSort::Year => year.unwrap_or(0) as f64,
        MediaSort::Rating => rating,
        MediaSort::Duration => duration_sec,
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
        sort,
    )
}

impl LibraryDb {
    #[allow(clippy::too_many_arguments)]
    fn build_media_cursor_query(
        &self,
        query: Option<&str>,
        filter: Option<&str>,
        folder: Option<&str>,
        sort: MediaSort,
        ascending: bool,
        cursor: Option<&MediaCursor>,
        force_like_fallback: bool,
        limit: usize,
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

        if let Some(cur) = cursor {
            let (clause, mut cursor_binds) = build_media_cursor_predicate(sort, ascending, cur);
            if where_sql.is_empty() {
                where_sql.push_str(" WHERE (");
            } else {
                where_sql.push_str(" AND (");
            }
            where_sql.push_str(&clause);
            where_sql.push(')');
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
            MediaSort::Rating => format!(
                "ORDER BY m.is_extra ASC, COALESCE(m.rating, 0.0) {asc_sql}, m.id {asc_sql}"
            ),
            MediaSort::Size => {
                format!("ORDER BY m.is_extra ASC, m.size_bytes {asc_sql}, m.id {asc_sql}")
            }
            MediaSort::Duration => format!(
                "ORDER BY m.is_extra ASC, COALESCE(m.duration_sec, 0.0) {asc_sql}, m.id {asc_sql}"
            ),
        };
        let probe_limit = limit.saturating_add(1);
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
        let eff_limit = if req.limit == 0 {
            10_000
        } else {
            req.limit.min(10_000)
        };
        let (sql, count_sql, binds, count_bind_count, used_fts) = self.build_media_cursor_query(
            req.query,
            req.filter,
            req.folder,
            req.sort,
            req.ascending,
            req.cursor,
            false,
            eff_limit,
            req.offset,
            select_columns,
        );
        let mut rows = self.query_cursor_rows(&conn, &sql, &binds, updated_col, &map_row)?;
        let mut active_binds = binds;
        let mut active_count_bind_count = count_bind_count;
        let mut active_count_sql = count_sql;

        // Fall back to multi-token LIKE when a non-ASCII/CJK mid-word or punctuated query matched 0 FTS5 tokens
        if rows.is_empty()
            && used_fts
            && req.query.is_some_and(|q| {
                !q.is_ascii()
                    || q.chars()
                        .any(|c| !c.is_alphanumeric() && !c.is_whitespace())
            })
        {
            let (fb_sql, fb_count_sql, fb_binds, fb_count_binds, _) = self
                .build_media_cursor_query(
                    req.query,
                    req.filter,
                    req.folder,
                    req.sort,
                    req.ascending,
                    req.cursor,
                    true,
                    eff_limit,
                    req.offset,
                    select_columns,
                );
            rows = self.query_cursor_rows(&conn, &fb_sql, &fb_binds, updated_col, &map_row)?;
            active_binds = fb_binds;
            active_count_bind_count = fb_count_binds;
            active_count_sql = fb_count_sql;
        }

        let params_refs: Vec<&dyn rusqlite::ToSql> = active_binds[..active_count_bind_count]
            .iter()
            .map(|v| v as &dyn rusqlite::ToSql)
            .collect();
        let total: i64 = conn.query_row(&active_count_sql, params_refs.as_slice(), |r| r.get(0))?;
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
            28,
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
            22,
            Self::map_media_summary_row,
            build_media_cursor_from_summary,
        )
    }
}
