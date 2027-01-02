use super::*;

pub const MAX_IPTV_HEADER_BYTES: usize = 512;

/// Sanitizes untrusted IPTV HTTP header values (`User-Agent`, `Referer`) by stripping
/// `\r`, `\n`, `\0`, and all Unicode/ASCII control characters, trimming whitespace, and
/// capping length to `MAX_IPTV_HEADER_BYTES` on a valid UTF-8 boundary.
/// Legitimate printable characters such as commas in browser `User-Agent` strings are
/// preserved; the player passes headers as structured entries so commas cannot split headers.
pub(crate) fn sanitize_iptv_header_value(raw: &str) -> String {
    let cleaned: String = raw.chars().filter(|&ch| !ch.is_control()).collect();
    let trimmed = cleaned.trim();
    if trimmed.len() <= MAX_IPTV_HEADER_BYTES {
        return trimmed.to_string();
    }
    let mut end = MAX_IPTV_HEADER_BYTES;
    while end > 0 && !trimmed.is_char_boundary(end) {
        end -= 1;
    }
    trimmed[..end].trim_end().to_string()
}

struct ParsedM3uChannel {
    name: String,
    group_name: String,
    url: String,
    logo_url: String,
    user_agent: String,
    referrer: String,
    tvg_id: String,
    epg_url: String,
    catchup: String,
}

fn parse_m3u_channels(content: &str) -> Vec<ParsedM3uChannel> {
    let mut channels = Vec::new();
    let mut playlist_epg_url = String::new();
    let mut pending_name = String::new();
    let mut pending_group = String::from("默认分组");
    let mut pending_logo = String::new();
    let mut pending_ua = String::new();
    let mut pending_ref = String::new();
    let mut pending_tvg_id = String::new();
    let mut pending_epg_url = String::new();
    let mut pending_catchup = String::new();

    for raw_line in content.lines() {
        let line = raw_line.trim().trim_start_matches('\u{feff}');
        if line.is_empty() {
            continue;
        }
        if line.starts_with("#EXTM3U") {
            if let Some(epg) =
                extract_attr(line, "x-tvg-url").or_else(|| extract_attr(line, "url-tvg"))
                && (epg.starts_with("http://") || epg.starts_with("https://"))
            {
                playlist_epg_url = epg;
            }
            continue;
        }
        if line.starts_with("#EXTINF:") {
            pending_group = extract_attr(line, "group-title").unwrap_or_else(|| "默认分组".into());
            let raw_logo = extract_attr(line, "tvg-logo").unwrap_or_default();
            // Block file:// or non-HTTP schemes in M3U logos (prevents local file probing from untrusted playlists)
            pending_logo = if raw_logo.starts_with("http://") || raw_logo.starts_with("https://") {
                raw_logo
            } else {
                String::new()
            };
            pending_tvg_id = extract_attr(line, "tvg-id").unwrap_or_default();
            let raw_epg = extract_attr(line, "x-tvg-url")
                .or_else(|| extract_attr(line, "url-tvg"))
                .unwrap_or_default();
            pending_epg_url = if raw_epg.starts_with("http://") || raw_epg.starts_with("https://") {
                raw_epg
            } else {
                playlist_epg_url.clone()
            };
            pending_catchup = extract_attr(line, "catchup").unwrap_or_default();
            pending_ua.clear();
            pending_ref.clear();
            if let Some(ch) = extract_extinf_title(line) {
                pending_name = ch;
            } else {
                pending_name =
                    extract_attr(line, "tvg-name").unwrap_or_else(|| "未命名频道".into());
            }
        } else if let Some(grp) = line.strip_prefix("#EXTGRP:") {
            let g = grp.trim();
            if !g.is_empty() {
                pending_group = g.to_string();
            }
        } else if let Some(opt) = line.strip_prefix("#EXTVLCOPT:") {
            let opt = opt.trim();
            if let Some(ua) = opt.strip_prefix("http-user-agent=") {
                pending_ua = sanitize_iptv_header_value(ua);
            } else if let Some(rf) = opt.strip_prefix("http-referrer=") {
                pending_ref = sanitize_iptv_header_value(rf);
            } else if let Some(orig) = opt.strip_prefix("http-origin=")
                && pending_ref.is_empty()
            {
                pending_ref = sanitize_iptv_header_value(orig);
            }
        } else if let Some(kodi) = line.strip_prefix("#KODIPROP:") {
            let kodi = kodi.trim();
            if let Some(hdrs) = kodi.strip_prefix("inputstream.adaptive.stream_headers=") {
                for kv in hdrs.split('&') {
                    if let Some((k, v)) = kv.split_once('=') {
                        let kl = k.trim().to_ascii_lowercase();
                        let dec = urlencoding::decode(v.trim())
                            .map(|c| c.into_owned())
                            .unwrap_or_else(|_| v.trim().to_string());
                        let clean = sanitize_iptv_header_value(&dec);
                        if kl == "user-agent" && pending_ua.is_empty() {
                            pending_ua = clean;
                        } else if kl == "referer" && pending_ref.is_empty() {
                            pending_ref = clean;
                        }
                    }
                }
            }
        } else if !line.starts_with('#')
            && (line.starts_with("http://")
                || line.starts_with("https://")
                || line.starts_with("rtmp://")
                || line.starts_with("rtmps://")
                || line.starts_with("rtsp://")
                || line.starts_with("rtp://")
                || line.starts_with("udp://"))
        {
            let ch_name = if pending_name.is_empty() {
                format!("频道 {}", channels.len() + 1)
            } else {
                std::mem::take(&mut pending_name)
            };
            let eff_epg = if pending_epg_url.is_empty() {
                playlist_epg_url.clone()
            } else {
                std::mem::take(&mut pending_epg_url)
            };
            // Reset ALL pending channel metadata (including pending_group!) so next bare URL cannot inherit prior group
            channels.push(ParsedM3uChannel {
                name: ch_name,
                group_name: std::mem::replace(&mut pending_group, "默认分组".into()),
                url: line.to_string(),
                logo_url: std::mem::take(&mut pending_logo),
                user_agent: std::mem::take(&mut pending_ua),
                referrer: std::mem::take(&mut pending_ref),
                tvg_id: std::mem::take(&mut pending_tvg_id),
                epg_url: eff_epg,
                catchup: std::mem::take(&mut pending_catchup),
            });
        }
    }

    channels
}

impl LibraryDb {
    // IPTV M3U channels (lock-free parsing + chunked transactions, safe comma parsing, tvg-logo, EPG tvg-id/x-tvg-url/catchup, #EXTGRP/#KODIPROP/#EXTVLCOPT support)
    pub fn import_m3u_content(&self, content: &str) -> rusqlite::Result<usize> {
        let parsed = parse_m3u_channels(content);
        if parsed.is_empty() {
            return Ok(0);
        }

        let chunks = parsed.chunks(IPTV_CHANNEL_BATCH_TX_SIZE);
        let total_chunks = chunks.len();
        let mut imported = 0usize;

        for (idx, chunk) in chunks.enumerate() {
            {
                let mut conn = self.lock_conn();
                let tx = conn.transaction()?;
                {
                    let mut stmt = tx.prepare_cached(
                        "INSERT INTO iptv_channels (name, group_name, url, logo_url, user_agent, referrer, tvg_id, epg_url, catchup) \
                         VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9) \
                         ON CONFLICT(url) DO UPDATE SET \
                         name = excluded.name, group_name = excluded.group_name, \
                         logo_url = CASE WHEN excluded.logo_url != '' THEN excluded.logo_url ELSE iptv_channels.logo_url END, \
                         user_agent = excluded.user_agent, referrer = excluded.referrer, \
                         tvg_id = CASE WHEN excluded.tvg_id != '' THEN excluded.tvg_id ELSE iptv_channels.tvg_id END, \
                         epg_url = CASE WHEN excluded.epg_url != '' THEN excluded.epg_url ELSE iptv_channels.epg_url END, \
                         catchup = CASE WHEN excluded.catchup != '' THEN excluded.catchup ELSE iptv_channels.catchup END"
                    )?;
                    for ch in chunk {
                        stmt.execute(params![
                            ch.name,
                            ch.group_name,
                            ch.url,
                            ch.logo_url,
                            ch.user_agent,
                            ch.referrer,
                            ch.tvg_id,
                            ch.epg_url,
                            ch.catchup
                        ])?;
                        imported += 1;
                    }
                }
                tx.commit()?;
                #[cfg(test)]
                self.iptv_channel_write_tx_count
                    .fetch_add(1, Ordering::Relaxed);
            }
            if idx + 1 < total_chunks {
                std::thread::yield_now();
            }
        }

        Ok(imported)
    }

    fn run_iptv_query(
        &self,
        conn: &Connection,
        req: IptvListRequest<'_>,
        use_fts: bool,
    ) -> rusqlite::Result<(Vec<IptvChannel>, Option<i64>, bool)> {
        let mut from_join = String::from("FROM iptv_channels c");
        let mut wheres: Vec<String> = Vec::new();
        let mut binds: Vec<rusqlite::types::Value> = Vec::new();

        if let Some(g) = req
            .group
            .map(str::trim)
            .filter(|s| !s.is_empty() && *s != "全部")
        {
            wheres.push("c.group_name = ?".into());
            binds.push(rusqlite::types::Value::Text(g.to_string()));
        }
        if let Some(q) = req.query.map(str::trim).filter(|s| !s.is_empty()) {
            if use_fts {
                from_join.push_str(" INNER JOIN iptv_channels_fts f ON f.rowid = c.id");
                wheres.push("iptv_channels_fts MATCH ?".into());
                if self.has_trigram_fts {
                    let escaped = q.replace('"', "\"\"");
                    binds.push(rusqlite::types::Value::Text(format!("\"{escaped}\"")));
                } else {
                    let toks: Vec<String> = q
                        .split(|ch: char| !ch.is_alphanumeric())
                        .filter(|w| !w.is_empty())
                        .map(|w| format!("\"{w}\"*"))
                        .collect();
                    binds.push(rusqlite::types::Value::Text(toks.join(" AND ")));
                }
            } else {
                wheres.push(
                    "(c.name LIKE ? ESCAPE '\\' OR c.group_name LIKE ? ESCAPE '\\' OR c.tvg_id LIKE ? ESCAPE '\\')".into(),
                );
                let like = format!("%{}%", escape_like(q));
                binds.push(rusqlite::types::Value::Text(like.clone()));
                binds.push(rusqlite::types::Value::Text(like.clone()));
                binds.push(rusqlite::types::Value::Text(like));
            }
        }

        if let Some(cursor) = req.cursor {
            if cursor.after_fav {
                wheres.push("(c.is_favorite < 1 OR (c.is_favorite = 1 AND c.id > ?))".into());
            } else {
                wheres.push("c.is_favorite = 0 AND c.id > ?".into());
            }
            binds.push(rusqlite::types::Value::Integer(cursor.after_id));
        }

        let where_sql = if wheres.is_empty() {
            String::new()
        } else {
            format!(" WHERE {}", wheres.join(" AND "))
        };
        let params_refs: Vec<&dyn rusqlite::ToSql> =
            binds.iter().map(|v| v as &dyn rusqlite::ToSql).collect();
        let offset_clause = if req.cursor.is_none() && req.offset > 0 {
            format!(" OFFSET {}", req.offset)
        } else {
            String::new()
        };

        if req.limit == 0 {
            if req.include_meta {
                let count_sql = format!("SELECT COUNT(*) {from_join}{where_sql}");
                let total: i64 =
                    conn.query_row(&count_sql, params_refs.as_slice(), |r| r.get(0))?;
                let has_more = (req.offset as i64) < total;
                return Ok((Vec::new(), Some(total), has_more));
            }
            let probe_sql = format!(
                "SELECT 1 {from_join}{where_sql} ORDER BY c.is_favorite DESC, c.id ASC LIMIT 1{offset_clause}"
            );
            let has_more = match conn.query_row(&probe_sql, params_refs.as_slice(), |_| Ok(())) {
                Ok(()) => true,
                Err(rusqlite::Error::QueryReturnedNoRows) => false,
                Err(e) => return Err(e),
            };
            return Ok((Vec::new(), None, has_more));
        }

        let eff_limit = req.limit.min(10_000);
        let probe_limit = eff_limit + 1;
        let total = if req.include_meta {
            let count_sql = format!("SELECT COUNT(*) {from_join}{where_sql}");
            Some(conn.query_row(&count_sql, params_refs.as_slice(), |r| r.get(0))?)
        } else {
            None
        };
        let select_sql = format!(
            "SELECT c.id, c.name, c.group_name, c.url, c.is_favorite, c.logo_url, c.user_agent, c.referrer, c.tvg_id, c.epg_url, c.catchup \
             {from_join}{where_sql} ORDER BY c.is_favorite DESC, c.id ASC LIMIT {probe_limit}{offset_clause}"
        );
        let mut stmt = conn.prepare(&select_sql)?;
        let rows = stmt.query_map(params_refs.as_slice(), |row| {
            Ok(IptvChannel {
                id: row.get(0)?,
                name: row.get(1)?,
                group_name: row.get(2)?,
                url: row.get(3)?,
                is_favorite: row.get::<_, i64>(4)? != 0,
                logo_url: row.get::<_, Option<String>>(5)?.unwrap_or_default(),
                user_agent: sanitize_iptv_header_value(
                    &row.get::<_, Option<String>>(6)?.unwrap_or_default(),
                ),
                referrer: sanitize_iptv_header_value(
                    &row.get::<_, Option<String>>(7)?.unwrap_or_default(),
                ),
                tvg_id: row.get::<_, Option<String>>(8)?.unwrap_or_default(),
                epg_url: row.get::<_, Option<String>>(9)?.unwrap_or_default(),
                catchup: row.get::<_, Option<String>>(10)?.unwrap_or_default(),
                now_title: String::new(),
                now_start: String::new(),
                now_end: String::new(),
                next_title: String::new(),
                next_start: String::new(),
            })
        })?;
        let mut channels = rows.collect::<rusqlite::Result<Vec<_>>>()?;
        let has_more = channels.len() > eff_limit;
        if has_more {
            channels.truncate(eff_limit);
        }
        Ok((channels, total, has_more))
    }

    fn format_utc_rfc3339(ts: i64) -> String {
        DateTime::<Utc>::from_timestamp(ts, 0)
            .map(|dt| dt.to_rfc3339_opts(SecondsFormat::Secs, true))
            .unwrap_or_default()
    }

    fn enrich_iptv_now_next(
        conn: &Connection,
        channels: &mut [IptvChannel],
        now_utc: i64,
    ) -> rusqlite::Result<()> {
        let mut distinct_ids: Vec<String> = Vec::new();
        let mut seen: HashSet<String> = HashSet::new();
        for ch in channels.iter() {
            let id = ch.tvg_id.trim();
            if !id.is_empty() && seen.insert(id.to_string()) {
                distinct_ids.push(id.to_string());
            }
        }
        if distinct_ids.is_empty() {
            return Ok(());
        }

        // Keep bind variable counts well below SQLite's 999 default parameter limit
        // (Query 2 binds 2 variables per tvg_id: 250 * 2 = 500 <= 999).
        const EPG_BATCH_CHUNK_SIZE: usize = 250;

        type NowRow = (String, i64, i64);
        type NextRow = (String, i64);
        type NowNextMeta = (String, String, String, String, String);

        let mut now_map: HashMap<String, NowRow> = HashMap::with_capacity(distinct_ids.len());
        let mut next_map: HashMap<String, NextRow> = HashMap::with_capacity(distinct_ids.len());

        for chunk in distinct_ids.chunks(EPG_BATCH_CHUNK_SIZE) {
            // Query 1: Batch fetch the latest currently-airing program per tvg_id.
            let mut now_placeholders = String::with_capacity(chunk.len() * 2);
            for i in 0..chunk.len() {
                if i > 0 {
                    now_placeholders.push(',');
                }
                now_placeholders.push('?');
            }
            let now_sql = format!(
                "SELECT tvg_id, title, start_utc, end_utc FROM ( \
                    SELECT tvg_id, title, start_utc, end_utc, \
                           ROW_NUMBER() OVER (PARTITION BY tvg_id ORDER BY start_utc DESC) AS rn \
                    FROM iptv_epg_programs \
                    WHERE tvg_id IN ({now_placeholders}) \
                      AND start_utc <= ? AND end_utc > ? \
                 ) WHERE rn = 1"
            );
            let mut now_binds: Vec<rusqlite::types::Value> = Vec::with_capacity(chunk.len() + 2);
            for tvg_id in chunk {
                now_binds.push(rusqlite::types::Value::Text(tvg_id.clone()));
            }
            now_binds.push(rusqlite::types::Value::Integer(now_utc));
            now_binds.push(rusqlite::types::Value::Integer(now_utc));
            let now_refs: Vec<&dyn rusqlite::ToSql> = now_binds
                .iter()
                .map(|v| v as &dyn rusqlite::ToSql)
                .collect();
            {
                let mut stmt = conn.prepare(&now_sql)?;
                let rows = stmt.query_map(now_refs.as_slice(), |r| {
                    Ok((
                        r.get::<_, String>(0)?,
                        r.get::<_, String>(1)?,
                        r.get::<_, i64>(2)?,
                        r.get::<_, i64>(3)?,
                    ))
                })?;
                for row in rows {
                    let (tvg_id, title, start_utc, end_utc) = row?;
                    now_map.insert(tvg_id, (title, start_utc, end_utc));
                }
            }

            // Query 2: Batch fetch the earliest upcoming program per tvg_id using each
            // channel's exact next_floor (now.end_utc if airing, else now_utc + 1).
            let mut values_clause = String::with_capacity(chunk.len() * 6);
            let mut next_binds: Vec<rusqlite::types::Value> = Vec::with_capacity(chunk.len() * 2);
            for (i, tvg_id) in chunk.iter().enumerate() {
                if i > 0 {
                    values_clause.push(',');
                }
                values_clause.push_str("(?,?)");
                let next_floor = now_map
                    .get(tvg_id)
                    .map(|(_, _, end)| *end)
                    .unwrap_or_else(|| now_utc.saturating_add(1));
                next_binds.push(rusqlite::types::Value::Text(tvg_id.clone()));
                next_binds.push(rusqlite::types::Value::Integer(next_floor));
            }
            let next_sql = format!(
                "WITH floors(tvg_id, floor_utc) AS (VALUES {values_clause}) \
                 SELECT tvg_id, title, start_utc FROM ( \
                    SELECT p.tvg_id, p.title, p.start_utc, \
                           ROW_NUMBER() OVER (PARTITION BY p.tvg_id ORDER BY p.start_utc ASC) AS rn \
                    FROM floors f \
                    JOIN iptv_epg_programs p \
                      ON p.tvg_id = f.tvg_id \
                     AND p.start_utc >= f.floor_utc \
                     AND p.end_utc > f.floor_utc \
                 ) WHERE rn = 1"
            );
            let next_refs: Vec<&dyn rusqlite::ToSql> = next_binds
                .iter()
                .map(|v| v as &dyn rusqlite::ToSql)
                .collect();
            {
                let mut stmt = conn.prepare(&next_sql)?;
                let rows = stmt.query_map(next_refs.as_slice(), |r| {
                    Ok((
                        r.get::<_, String>(0)?,
                        r.get::<_, String>(1)?,
                        r.get::<_, i64>(2)?,
                    ))
                })?;
                for row in rows {
                    let (tvg_id, title, start_utc) = row?;
                    next_map.insert(tvg_id, (title, start_utc));
                }
            }
        }

        let mut lookup: HashMap<String, NowNextMeta> = HashMap::with_capacity(distinct_ids.len());
        for tvg_id in distinct_ids {
            let (now_title, now_start, now_end) = match now_map.remove(&tvg_id) {
                Some((t, s, e)) => (t, Self::format_utc_rfc3339(s), Self::format_utc_rfc3339(e)),
                None => (String::new(), String::new(), String::new()),
            };
            let (next_title, next_start) = match next_map.remove(&tvg_id) {
                Some((t, s)) => (t, Self::format_utc_rfc3339(s)),
                None => (String::new(), String::new()),
            };
            lookup.insert(
                tvg_id,
                (now_title, now_start, now_end, next_title, next_start),
            );
        }

        for ch in channels.iter_mut() {
            if let Some((nt, ns, ne, xt, xs)) = lookup.get(ch.tvg_id.trim()) {
                ch.now_title = nt.clone();
                ch.now_start = ns.clone();
                ch.now_end = ne.clone();
                ch.next_title = xt.clone();
                ch.next_start = xs.clone();
            }
        }
        Ok(())
    }

    #[cfg(test)]
    pub fn list_iptv(
        &self,
        group: Option<&str>,
        query: Option<&str>,
        limit: usize,
        offset: usize,
    ) -> rusqlite::Result<(Vec<IptvChannel>, Vec<String>, i64)> {
        self.list_iptv_at(group, query, limit, offset, Utc::now().timestamp())
    }

    #[cfg(test)]
    pub fn list_iptv_at(
        &self,
        group: Option<&str>,
        query: Option<&str>,
        limit: usize,
        offset: usize,
        now_utc: i64,
    ) -> rusqlite::Result<(Vec<IptvChannel>, Vec<String>, i64)> {
        let page = self.list_iptv_page_at(
            IptvListRequest {
                group,
                query,
                limit,
                offset,
                cursor: None,
                include_meta: true,
            },
            now_utc,
        )?;
        Ok((
            page.channels,
            page.groups.unwrap_or_else(|| vec!["全部".to_string()]),
            page.total.unwrap_or(0),
        ))
    }

    pub fn list_iptv_page(&self, req: IptvListRequest<'_>) -> rusqlite::Result<IptvListPage> {
        self.list_iptv_page_at(req, Utc::now().timestamp())
    }

    pub fn list_iptv_page_at(
        &self,
        req: IptvListRequest<'_>,
        now_utc: i64,
    ) -> rusqlite::Result<IptvListPage> {
        let conn = self.lock_reader();
        let eff_include_meta = req.include_meta && req.cursor.is_none() && req.offset == 0;
        let groups = if eff_include_meta {
            let mut groups = vec!["全部".to_string()];
            let mut gstmt = conn
                .prepare("SELECT DISTINCT group_name FROM iptv_channels ORDER BY group_name ASC")?;
            let grows = gstmt.query_map([], |r| r.get::<_, String>(0))?;
            for g in grows {
                let g = g?;
                if !g.is_empty() && g != "全部" {
                    groups.push(g);
                }
            }
            Some(groups)
        } else {
            None
        };

        let trimmed_q = req.query.map(str::trim).filter(|s| !s.is_empty());
        let eff_req = IptvListRequest {
            query: trimmed_q,
            include_meta: eff_include_meta,
            ..req
        };
        let can_use_fts = trimmed_q.is_some_and(|q| {
            if self.has_trigram_fts {
                q.chars().count() >= 3
            } else {
                q.chars().any(char::is_alphanumeric)
            }
        });

        if can_use_fts
            && let Ok((mut channels, total, has_more)) = self.run_iptv_query(&conn, eff_req, true)
            && (total.unwrap_or(0) > 0
                || !channels.is_empty()
                || trimmed_q.is_some_and(|q| q.chars().all(char::is_alphanumeric)))
        {
            Self::enrich_iptv_now_next(&conn, &mut channels, now_utc)?;
            return Ok(IptvListPage {
                channels,
                groups,
                total,
                has_more,
            });
        }

        let (mut channels, total, has_more) = self.run_iptv_query(&conn, eff_req, false)?;
        Self::enrich_iptv_now_next(&conn, &mut channels, now_utc)?;
        Ok(IptvListPage {
            channels,
            groups,
            total,
            has_more,
        })
    }

    pub fn list_distinct_iptv_epg_urls(&self) -> rusqlite::Result<Vec<String>> {
        let conn = self.lock_reader();
        let mut stmt = conn.prepare(
            "SELECT DISTINCT epg_url FROM iptv_channels WHERE epg_url != '' ORDER BY epg_url ASC",
        )?;
        let rows = stmt.query_map([], |r| r.get::<_, String>(0))?;
        let mut urls = Vec::new();
        let mut seen = HashSet::new();
        for row in rows {
            let raw = row?;
            for part in raw.split(',') {
                let u = part.trim();
                if (u.starts_with("http://") || u.starts_with("https://"))
                    && seen.insert(u.to_string())
                {
                    urls.push(u.to_string());
                }
            }
        }
        Ok(urls)
    }

    pub fn replace_iptv_epg_programs(
        &self,
        source_url: &str,
        programs: &[EpgProgram],
        now_utc: i64,
    ) -> rusqlite::Result<usize> {
        let valid_programs: Vec<&EpgProgram> = programs
            .iter()
            .filter(|prog| prog.end_utc > now_utc && prog.end_utc > prog.start_utc)
            .collect();

        {
            let mut conn = self.lock_conn();
            let tx = conn.transaction()?;
            tx.execute(
                "DELETE FROM iptv_epg_programs WHERE end_utc <= ?1",
                params![now_utc],
            )?;
            tx.execute(
                "DELETE FROM iptv_epg_programs WHERE source_url = ?1",
                params![source_url],
            )?;
            tx.commit()?;
            #[cfg(test)]
            self.iptv_epg_write_tx_count.fetch_add(1, Ordering::Relaxed);
        }

        if valid_programs.is_empty() {
            return Ok(0);
        }

        std::thread::yield_now();

        let chunks = valid_programs.chunks(EPG_PROGRAM_BATCH_TX_SIZE);
        let total_chunks = chunks.len();
        let mut inserted = 0usize;

        for (idx, chunk) in chunks.enumerate() {
            {
                let mut conn = self.lock_conn();
                let tx = conn.transaction()?;
                {
                    let mut stmt = tx.prepare_cached(
                        "INSERT OR REPLACE INTO iptv_epg_programs \
                         (tvg_id, start_utc, end_utc, title, description, source_url) \
                         VALUES (?1, ?2, ?3, ?4, ?5, ?6)",
                    )?;
                    for prog in chunk {
                        stmt.execute(params![
                            prog.tvg_id,
                            prog.start_utc,
                            prog.end_utc,
                            prog.title,
                            prog.description,
                            source_url
                        ])?;
                        inserted += 1;
                    }
                }
                tx.commit()?;
                #[cfg(test)]
                self.iptv_epg_write_tx_count.fetch_add(1, Ordering::Relaxed);
            }
            if idx + 1 < total_chunks {
                std::thread::yield_now();
            }
        }

        Ok(inserted)
    }

    pub fn prune_expired_iptv_epg(&self, now_utc: i64) -> rusqlite::Result<usize> {
        let conn = self.lock_conn();
        conn.execute(
            "DELETE FROM iptv_epg_programs WHERE end_utc <= ?1",
            params![now_utc],
        )
    }

    #[cfg(test)]
    pub fn explain_iptv_search_plan(&self, query: &str) -> rusqlite::Result<Vec<String>> {
        let conn = self.lock_reader();
        let escaped = query.replace('"', "\"\"");
        let fts_expr = if self.has_trigram_fts {
            format!("\"{escaped}\"")
        } else {
            format!("\"{escaped}\"*")
        };
        let mut stmt = conn.prepare(
            "EXPLAIN QUERY PLAN SELECT c.id FROM iptv_channels c INNER JOIN iptv_channels_fts f ON f.rowid = c.id WHERE iptv_channels_fts MATCH ?1",
        )?;
        let rows = stmt.query_map(params![fts_expr], |r| r.get::<_, String>(3))?;
        rows.collect::<rusqlite::Result<Vec<_>>>()
    }

    pub fn toggle_iptv_fav(&self, id: i64) -> rusqlite::Result<bool> {
        let conn = self.lock_conn();
        let updated: i64 = conn.query_row(
            "UPDATE iptv_channels SET is_favorite = 1 - is_favorite WHERE id = ?1 RETURNING is_favorite",
            params![id],
            |r| r.get(0),
        )?;
        Ok(updated != 0)
    }

    pub fn clear_iptv(&self) -> rusqlite::Result<()> {
        let mut conn = self.lock_conn();
        let tx = conn.transaction()?;
        tx.execute("DELETE FROM iptv_channels", [])?;
        tx.execute("DELETE FROM iptv_epg_programs", [])?;
        tx.commit()?;
        Ok(())
    }
}

fn extract_attr(line: &str, attr: &str) -> Option<String> {
    // Only scan the attribute header before the first unquoted comma (never bleed into channel title!)
    let mut in_q: Option<char> = None;
    let mut header_end = line.len();
    for (idx, ch) in line.char_indices() {
        match in_q {
            Some(q) if ch == q => in_q = None,
            None if ch == '"' || ch == '\'' => in_q = Some(ch),
            None if ch == ',' => {
                header_end = idx;
                break;
            }
            _ => {}
        }
    }
    let header = &line[..header_end];
    let lower_hdr = header.to_ascii_lowercase();
    let lower_attr = attr.to_ascii_lowercase();
    let bytes = lower_hdr.as_bytes();
    let mut offset = 0usize;
    while let Some(pos) = lower_hdr[offset..].find(&lower_attr) {
        let abs = offset + pos;
        let boundary_ok = abs == 0 || matches!(bytes[abs - 1], b' ' | b'\t' | b':' | b';');
        let after_key = abs + lower_attr.len();
        if boundary_ok && after_key < header.len() && bytes[after_key] == b'=' {
            let val_slice = &header[after_key + 1..];
            if let Some(first_ch) = val_slice.chars().next()
                && (first_ch == '"' || first_ch == '\'')
            {
                let inner = &val_slice[1..];
                if let Some(end) = inner.find(first_ch) {
                    let v = inner[..end].trim();
                    if !v.is_empty() {
                        return Some(v.to_string());
                    }
                    return None;
                }
            }
        }
        offset = after_key;
    }
    None
}

fn extract_extinf_title(line: &str) -> Option<String> {
    let mut in_q: Option<char> = None;
    for (idx, ch) in line.char_indices() {
        match in_q {
            Some(q) if ch == q => in_q = None,
            None if ch == '"' || ch == '\'' => in_q = Some(ch),
            None if ch == ',' => {
                let title = line[idx + 1..].trim();
                if !title.is_empty() {
                    return Some(title.to_string());
                }
            }
            _ => {}
        }
    }
    None
}
