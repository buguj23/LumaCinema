use super::*;

const MAX_CONCURRENT_EPG_FEEDS: usize = 4;

async fn refresh_epg_feeds(db: LibraryDb, urls: Vec<String>) -> Value {
    refresh_epg_feeds_with_fetcher(db, urls, |url| async move {
        crate::providers::iptv::fetch_epg_xml(&url).await
    })
    .await
}

pub(super) async fn refresh_epg_feeds_with_fetcher<F, Fut>(
    db: LibraryDb,
    urls: Vec<String>,
    fetcher: F,
) -> Value
where
    F: Fn(String) -> Fut + Send + Sync + 'static,
    Fut: std::future::Future<Output = Result<String, String>> + Send + 'static,
{
    let now_utc = chrono::Utc::now().timestamp();
    let db_prune = db.clone();
    let _ = tokio::task::spawn_blocking(move || db_prune.prune_expired_iptv_epg(now_utc)).await;

    let feeds: Vec<String> = urls.into_iter().take(MAX_EPG_FEEDS_PER_REFRESH).collect();
    let feeds_attempted = feeds.len();
    if feeds.is_empty() {
        return json!({
            "ok": true,
            "feedsAttempted": 0,
            "feedsSucceeded": 0,
            "programsStored": 0,
            "errors": [],
            "error": ""
        });
    }

    let semaphore = Arc::new(Semaphore::new(MAX_CONCURRENT_EPG_FEEDS));
    let fetcher = Arc::new(fetcher);
    let mut join_set = tokio::task::JoinSet::new();

    for (idx, feed_url) in feeds.into_iter().enumerate() {
        let sem = Arc::clone(&semaphore);
        let fetch = Arc::clone(&fetcher);
        let db_store = db.clone();
        join_set.spawn(async move {
            let _permit = match sem.acquire_owned().await {
                Ok(p) => p,
                Err(_) => return (idx, Err("EPG 刷新并发信号量已关闭".to_string())),
            };
            let outcome = match fetch(feed_url.clone()).await {
                Ok(xml) => {
                    let parse_and_store = tokio::task::spawn_blocking(move || {
                        let parsed = crate::providers::iptv::parse_xmltv_programs(&xml, now_utc)?;
                        db_store
                            .replace_iptv_epg_programs(&feed_url, &parsed, now_utc)
                            .map_err(|e| format!("EPG 数据库写入失败: {e}"))
                    })
                    .await;
                    match parse_and_store {
                        Ok(Ok(stored)) => Ok(stored),
                        Ok(Err(e)) => Err(e),
                        Err(e) => Err(e.to_string()),
                    }
                }
                Err(e) => Err(e),
            };
            (idx, outcome)
        });
    }

    let mut indexed_results: Vec<(usize, Result<usize, String>)> =
        Vec::with_capacity(feeds_attempted);
    while let Some(res) = join_set.join_next().await {
        match res {
            Ok(item) => indexed_results.push(item),
            Err(e) => indexed_results.push((usize::MAX, Err(e.to_string()))),
        }
    }
    indexed_results.sort_by_key(|(idx, _)| *idx);

    let mut feeds_succeeded = 0usize;
    let mut programs_stored = 0usize;
    let mut errors: Vec<String> = Vec::new();

    for (_, outcome) in indexed_results {
        match outcome {
            Ok(stored) => {
                feeds_succeeded += 1;
                programs_stored += stored;
            }
            Err(e) => errors.push(e),
        }
    }

    let ok = feeds_succeeded > 0;
    let summary_err = if ok {
        String::new()
    } else {
        errors
            .first()
            .cloned()
            .unwrap_or_else(|| "EPG 节目单刷新失败".into())
    };
    json!({
        "ok": ok,
        "feedsAttempted": feeds_attempted,
        "feedsSucceeded": feeds_succeeded,
        "programsStored": programs_stored,
        "errors": errors,
        "error": summary_err
    })
}

pub(super) async fn handle(method: &str, params: &Value, db: &LibraryDb) -> Option<Value> {
    let result = match method {
        "iptv.list" => {
            let group = params
                .get("group")
                .and_then(Value::as_str)
                .map(str::to_string);
            let query = params
                .get("query")
                .and_then(Value::as_str)
                .map(str::to_string);
            let raw_limit = params
                .get("limit")
                .and_then(Value::as_u64)
                .unwrap_or(MAX_LIBRARY_PAGE_LIMIT as u64) as usize;
            // limit=0 explicitly means count-only (0 rows, exact total), never 10,000 rows!
            let eff_limit = raw_limit.min(MAX_LIBRARY_PAGE_LIMIT);
            let offset = params.get("offset").and_then(Value::as_u64).unwrap_or(0) as usize;
            let cursor = match (
                params.get("afterFav").and_then(Value::as_bool),
                params.get("afterId").and_then(Value::as_i64),
            ) {
                (Some(after_fav), Some(after_id)) => Some(IptvCursor {
                    after_fav,
                    after_id,
                }),
                _ => None,
            };
            let include_meta = params
                .get("includeMeta")
                .and_then(Value::as_bool)
                .unwrap_or(true)
                && cursor.is_none()
                && offset == 0;
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                db_c.list_iptv_page(IptvListRequest {
                    group: group.as_deref(),
                    query: query.as_deref(),
                    limit: eff_limit,
                    offset,
                    cursor,
                    include_meta,
                })
            })
            .await
            {
                Ok(Ok(page)) => {
                    let mut resp = serde_json::Map::new();
                    resp.insert("ok".into(), Value::Bool(true));
                    resp.insert("channels".into(), json!(page.channels));
                    if let Some(groups) = page.groups {
                        resp.insert("groups".into(), json!(groups));
                    }
                    if let Some(total) = page.total {
                        resp.insert("total".into(), json!(total));
                    }
                    resp.insert("hasMore".into(), Value::Bool(page.has_more));
                    Value::Object(resp)
                }
                Ok(Err(e)) => json!({
                    "ok": false,
                    "error": e.to_string(),
                    "channels": [],
                    "groups": ["全部"],
                    "total": 0,
                    "hasMore": false
                }),
                Err(e) => json!({
                    "ok": false,
                    "error": e.to_string(),
                    "channels": [],
                    "groups": ["全部"],
                    "total": 0,
                    "hasMore": false
                }),
            }
        }
        "iptv.import" => {
            let input = params
                .get("source")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let content_res: Result<String, String> =
                if input.starts_with("http://") || input.starts_with("https://") {
                    vfs::fetch_text_url(&input).await
                } else if input.starts_with("#EXTM3U") || input.starts_with("#EXTINF") {
                    Ok(input)
                } else {
                    let raw_path = input.strip_prefix("file://").unwrap_or(&input);
                    let clean_path = if input.starts_with("file://") {
                        urlencoding::decode(raw_path)
                            .map(|c| c.into_owned())
                            .unwrap_or_else(|_| raw_path.to_string())
                    } else {
                        raw_path.to_string()
                    };
                    tokio::task::spawn_blocking(move || {
                        let file = std::fs::File::open(&clean_path)
                            .map_err(|e| format!("无法打开 M3U 文件: {e}"))?;
                        let mut buf = Vec::new();
                        let mut limited = file.take(MAX_LOCAL_M3U_BYTES + 1);
                        limited
                            .read_to_end(&mut buf)
                            .map_err(|e| format!("无法读取 M3U 文件: {e}"))?;
                        if buf.len() as u64 > MAX_LOCAL_M3U_BYTES {
                            return Err("M3U 文件超过 16 MiB 上限".into());
                        }
                        String::from_utf8(buf).map_err(|e| format!("M3U 文件非 UTF-8 编码: {e}"))
                    })
                    .await
                    .unwrap_or_else(|e| Err(e.to_string()))
                };

            match content_res {
                Ok(content) => {
                    let db_c = db.clone();
                    match tokio::task::spawn_blocking(move || {
                        let imported = db_c.import_m3u_content(&content)?;
                        let epg_urls = if imported > 0 {
                            db_c.list_distinct_iptv_epg_urls().unwrap_or_default()
                        } else {
                            Vec::new()
                        };
                        Ok::<_, rusqlite::Error>((imported, epg_urls))
                    })
                    .await
                    {
                        Ok(Ok((imported, epg_urls))) => {
                            let epg_refresh_triggered = !epg_urls.is_empty();
                            if epg_refresh_triggered {
                                let db_bg = db.clone();
                                tokio::spawn(async move {
                                    let _ = refresh_epg_feeds(db_bg, epg_urls).await;
                                });
                            }
                            json!({
                                "ok": imported > 0,
                                "imported": imported,
                                "epgRefreshTriggered": epg_refresh_triggered,
                                "error": if imported == 0 { "未解析到有效频道条目" } else { "" }
                            })
                        }
                        Ok(Err(e)) => {
                            json!({ "ok": false, "imported": 0, "error": e.to_string() })
                        }
                        Err(e) => json!({ "ok": false, "imported": 0, "error": e.to_string() }),
                    }
                }
                Err(e) => json!({ "ok": false, "imported": 0, "error": e }),
            }
        }
        "iptv.refresh_epg" => {
            let explicit_url = params
                .get("url")
                .and_then(Value::as_str)
                .map(str::trim)
                .filter(|s| !s.is_empty())
                .map(str::to_string);
            let urls_res = if let Some(u) = explicit_url {
                Ok(vec![u])
            } else {
                let db_c = db.clone();
                tokio::task::spawn_blocking(move || db_c.list_distinct_iptv_epg_urls())
                    .await
                    .map_err(|e| e.to_string())
                    .and_then(|r| r.map_err(|e| e.to_string()))
            };
            match urls_res {
                Ok(urls) => refresh_epg_feeds(db.clone(), urls).await,
                Err(e) => json!({
                    "ok": false,
                    "feedsAttempted": 0,
                    "feedsSucceeded": 0,
                    "programsStored": 0,
                    "errors": [e],
                    "error": e
                }),
            }
        }
        "iptv.toggle_fav" => {
            let cid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.toggle_iptv_fav(cid)).await {
                Ok(Ok(is_favorite)) => json!({ "ok": true, "isFavorite": is_favorite }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "iptv.clear" => {
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.clear_iptv()).await {
                Ok(Ok(())) => json!({ "ok": true }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        _ => return None,
    };
    Some(result)
}
