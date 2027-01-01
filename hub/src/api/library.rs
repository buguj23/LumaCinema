use super::*;

#[derive(Debug, Clone)]
struct RemoteSyncDebounceEntry {
    last_sent_at: std::time::Instant,
    last_position_sec: f64,
    started: bool,
}

fn remote_sync_debounce_map()
-> &'static std::sync::Mutex<std::collections::HashMap<(i64, String), RemoteSyncDebounceEntry>> {
    static MAP: std::sync::OnceLock<
        std::sync::Mutex<std::collections::HashMap<(i64, String), RemoteSyncDebounceEntry>>,
    > = std::sync::OnceLock::new();
    MAP.get_or_init(|| std::sync::Mutex::new(std::collections::HashMap::new()))
}

fn schedule_remote_playback_sync(
    src: crate::db::RemoteSource,
    item_path: String,
    position_sec: f64,
    duration_sec: f64,
    completed: bool,
    event_hint: Option<&str>,
    is_paused: bool,
) -> bool {
    use crate::providers::{
        PLAYBACK_REPORT_TIMEOUT, PlaybackEventKind, PlaybackReport, protocol_supports_playback_sync,
    };

    if !protocol_supports_playback_sync(&src.protocol) || item_path.trim().is_empty() {
        return false;
    }

    let now = std::time::Instant::now();
    let key = (src.id, item_path.clone());
    let event = {
        let mut guard = remote_sync_debounce_map()
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        let existing = guard.get(&key).cloned();
        let resolved_event = match event_hint.map(|s| s.trim().to_ascii_lowercase()).as_deref() {
            Some("start") => PlaybackEventKind::Start,
            Some("stop") | Some("stopped") => PlaybackEventKind::Stop,
            Some("progress") => PlaybackEventKind::Progress,
            _ if completed => PlaybackEventKind::Stop,
            _ if existing.as_ref().is_none_or(|e| !e.started) => PlaybackEventKind::Start,
            _ => PlaybackEventKind::Progress,
        };

        let is_terminal = completed || resolved_event == PlaybackEventKind::Stop;
        if !is_terminal
            && resolved_event == PlaybackEventKind::Progress
            && let Some(prev) = &existing
        {
            let elapsed = now.saturating_duration_since(prev.last_sent_at);
            let delta = (position_sec - prev.last_position_sec).abs();
            if elapsed < REMOTE_SYNC_DEBOUNCE_WINDOW && delta < REMOTE_SYNC_SEEK_DELTA_SEC {
                return false;
            }
        }

        if is_terminal {
            guard.remove(&key);
        } else {
            if guard.len() >= MAX_REMOTE_SYNC_TRACKED_KEYS && !guard.contains_key(&key) {
                guard.retain(|_, v| {
                    now.saturating_duration_since(v.last_sent_at) < Duration::from_secs(300)
                });
                if guard.len() >= MAX_REMOTE_SYNC_TRACKED_KEYS {
                    guard.clear();
                }
            }
            guard.insert(
                key,
                RemoteSyncDebounceEntry {
                    last_sent_at: now,
                    last_position_sec: position_sec,
                    started: true,
                },
            );
        }
        resolved_event
    };

    let report = PlaybackReport {
        item_path,
        position_sec,
        duration_sec,
        completed,
        event,
        is_paused,
    };

    tokio::spawn(async move {
        let source_id = src.id;
        let protocol = src.protocol.clone();
        match tokio::time::timeout(
            PLAYBACK_REPORT_TIMEOUT,
            crate::providers::report_playback(&src, &report),
        )
        .await
        {
            Ok(Ok(())) => {}
            Ok(Err(err)) => {
                eprintln!(
                    "[luma-hub] remote playback sync failed (source_id={source_id}, protocol={protocol}): {err}"
                );
            }
            Err(_) => {
                eprintln!(
                    "[luma-hub] remote playback sync timed out after {}s (source_id={source_id}, protocol={protocol})",
                    PLAYBACK_REPORT_TIMEOUT.as_secs()
                );
            }
        }
    });

    true
}

pub(super) async fn handle(
    method: &str,
    params: &Value,
    db: &LibraryDb,
    thumb_dir: &Path,
) -> Option<Value> {
    let result = match method {
        "library.thumb_status" => {
            json!({
                "pending": scanner::pending_thumb_count()
            })
        }
        "library.artwork_by_paths" => {
            let paths: Vec<String> = params
                .get("paths")
                .and_then(Value::as_array)
                .map(|arr| {
                    arr.iter()
                        .filter_map(Value::as_str)
                        .take(4000)
                        .map(str::to_string)
                        .collect()
                })
                .unwrap_or_default();
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.get_artwork_by_paths(&paths)).await {
                Ok(Ok(items)) => json!({ "ok": true, "items": items }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "items": [] }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "items": [] }),
            }
        }
        "library.toggle_watched" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.toggle_watched(&path)).await {
                Ok(Ok(watched)) => json!({ "ok": true, "isWatched": watched }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "library.set_watched_batch" => {
            let paths: Vec<String> = params
                .get("paths")
                .and_then(Value::as_array)
                .map(|arr| {
                    arr.iter()
                        .filter_map(Value::as_str)
                        .map(str::to_string)
                        .collect()
                })
                .unwrap_or_default();
            let watched = params
                .get("watched")
                .and_then(Value::as_bool)
                .unwrap_or(true);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.set_watched_batch(&paths, watched)).await
            {
                Ok(Ok(updated)) => {
                    json!({ "ok": true, "isWatched": watched, "updated": updated })
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "player.frame_preview" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let ts = params
                .get("timestamp")
                .and_then(Value::as_f64)
                .unwrap_or(0.0);
            let preview = scanner::generate_scrubber_frame_async(Path::new(&path), ts, thumb_dir)
                .await
                .unwrap_or_default();
            json!({ "ok": !preview.is_empty(), "imagePath": preview, "timestamp": ts })
        }
        "media.capture_still" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let ts = params
                .get("timestamp")
                .and_then(Value::as_f64)
                .unwrap_or(-1.0);
            let still =
                scanner::capture_still_frame_async(Path::new(&path), ts, thumb_dir, "cover")
                    .await
                    .unwrap_or_default();
            if still.is_empty() {
                json!({ "ok": false, "error": "无法从当前影片截取高清静帧" })
            } else {
                let accent = scanner::extract_still_accent_hex(Path::new(&still)).await;
                let db_c = db.clone();
                let p_c = path.clone();
                let s_c = still.clone();
                let a_c = accent.clone();
                match tokio::task::spawn_blocking(move || {
                    db_c.set_custom_still(&p_c, &s_c, a_c.as_deref())
                })
                .await
                {
                    Ok(Ok(())) => {
                        json!({ "ok": true, "stillPath": still, "accentColor": accent.unwrap_or_default() })
                    }
                    Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                    Err(e) => json!({ "ok": false, "error": e.to_string() }),
                }
            }
        }
        "library.list" => {
            let db_c = db.clone();
            let q = params
                .get("query")
                .and_then(Value::as_str)
                .map(str::to_string);
            let f = params
                .get("filter")
                .and_then(Value::as_str)
                .map(str::to_string);
            let folder = params
                .get("folder")
                .and_then(Value::as_str)
                .map(str::to_string);
            let raw_limit = params
                .get("limit")
                .and_then(Value::as_u64)
                .unwrap_or(MAX_LIBRARY_PAGE_LIMIT as u64) as usize;
            // limit=0 explicitly means count-only (0 rows, exact total), never 10,000 rows!
            let eff_limit = raw_limit.min(MAX_LIBRARY_PAGE_LIMIT);
            let offset = params.get("offset").and_then(Value::as_u64).unwrap_or(0) as usize;
            let after_id = params.get("afterId").and_then(Value::as_i64);
            let summary = params
                .get("summary")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let sort_raw = params
                .get("sort")
                .and_then(Value::as_str)
                .unwrap_or("recent");
            let ascending = params.get("asc").and_then(Value::as_bool).unwrap_or(false);
            let include_total = params
                .get("includeTotal")
                .and_then(Value::as_bool)
                .unwrap_or(true);
            let cursor_result: Result<Option<MediaCursor>, String> = match params.get("cursor") {
                None | Some(Value::Null) => Ok(None),
                Some(value) => serde_json::from_value::<MediaCursor>(value.clone())
                    .map(Some)
                    .map_err(|_| "invalid cursor".to_string()),
            };
            if let Err(error) = cursor_result {
                json!({ "ok": false, "error": error, "items": [], "total": 0, "hasMore": false })
            } else if let Some(sort) = MediaSort::parse(sort_raw) {
                let cursor = cursor_result.ok().flatten();
                let eff_offset = if cursor.is_some() { 0 } else { offset };
                match tokio::task::spawn_blocking(move || {
                    let req = MediaPageRequest {
                        query: q.as_deref(),
                        filter: f.as_deref(),
                        folder: folder.as_deref(),
                        limit: eff_limit,
                        offset: eff_offset,
                        sort,
                        ascending,
                        cursor: cursor.as_ref(),
                        include_total,
                    };
                    let page: rusqlite::Result<(Value, i64, bool, Option<MediaCursor>)> = if summary
                    {
                        if let Some(aid) = after_id.filter(|_| cursor.is_none()) {
                            db_c.list_media_page(
                                q.as_deref(),
                                f.as_deref(),
                                folder.as_deref(),
                                eff_limit,
                                eff_offset,
                                Some(aid),
                            )
                            .map(|(items, total, has_more)| {
                                let summaries: Vec<MediaSummary> =
                                    items.iter().map(MediaSummary::from).collect();
                                (
                                    serde_json::to_value(&summaries).unwrap_or_else(|_| json!([])),
                                    total,
                                    has_more,
                                    None,
                                )
                            })
                        } else {
                            db_c.list_media_summary_page_cursor(req).map(
                                |(items, total, has_more, next_cursor)| {
                                    (
                                        serde_json::to_value(&items).unwrap_or_else(|_| json!([])),
                                        total,
                                        has_more,
                                        next_cursor,
                                    )
                                },
                            )
                        }
                    } else if let Some(aid) = after_id.filter(|_| cursor.is_none()) {
                        db_c.list_media_page(
                            q.as_deref(),
                            f.as_deref(),
                            folder.as_deref(),
                            eff_limit,
                            eff_offset,
                            Some(aid),
                        )
                        .map(|(items, total, has_more)| {
                            (
                                serde_json::to_value(&items).unwrap_or_else(|_| json!([])),
                                total,
                                has_more,
                                None,
                            )
                        })
                    } else {
                        db_c.list_media_page_cursor(req).map(
                            |(items, total, has_more, next_cursor)| {
                                (
                                    serde_json::to_value(&items).unwrap_or_else(|_| json!([])),
                                    total,
                                    has_more,
                                    next_cursor,
                                )
                            },
                        )
                    };
                    page
                })
                .await
                {
                    Ok(Ok((items_value, total, has_more, next_cursor))) => {
                        let next_cursor_value = next_cursor
                            .map(|c| serde_json::to_value(c).unwrap_or(Value::Null))
                            .unwrap_or(Value::Null);
                        let mut resp = json!({
                            "ok": true,
                            "items": items_value,
                            "hasMore": has_more,
                            "nextCursor": next_cursor_value,
                            "limit": eff_limit,
                            "offset": eff_offset,
                            "sort": sort_raw,
                            "ascending": ascending,
                            "summary": summary
                        });
                        if include_total {
                            resp["total"] = json!(total);
                        }
                        resp
                    }
                    Ok(Err(e)) => {
                        json!({ "ok": false, "error": e.to_string(), "items": [], "total": 0, "hasMore": false })
                    }
                    Err(e) => {
                        json!({ "ok": false, "error": e.to_string(), "items": [], "total": 0, "hasMore": false })
                    }
                }
            } else {
                json!({ "ok": false, "error": format!("unsupported sort: {sort_raw}"), "items": [], "total": 0, "hasMore": false })
            }
        }
        "library.details" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            if path.is_empty() {
                json!({ "ok": false, "error": "missing path" })
            } else {
                let db_c = db.clone();
                match tokio::task::spawn_blocking(move || db_c.get_media_by_path(&path)).await {
                    Ok(Ok(Some(mut item))) => {
                        item.mtime_sec = 0;
                        json!({ "ok": true, "item": item })
                    }
                    Ok(Ok(None)) => json!({ "ok": false, "error": "media item not found" }),
                    Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                    Err(e) => json!({ "ok": false, "error": e.to_string() }),
                }
            }
        }
        "library.scan" => {
            let folder = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let db_c = db.clone();
            let td = thumb_dir.to_path_buf();
            match tokio::task::spawn_blocking(move || {
                let report = scanner::scan_directory(&db_c, &PathBuf::from(&folder), &td);
                let total = db_c.item_count();
                reclaim_idle_memory(&db_c);
                (report, total)
            })
            .await
            {
                Ok((Ok(report), total)) => {
                    let pending_count = report.pending_jobs.len();
                    let complete = report.is_complete();
                    if pending_count > 0 {
                        scanner::spawn_background_thumbnails(
                            db.clone(),
                            report.pending_jobs,
                            thumb_dir.to_path_buf(),
                        );
                    }
                    let error = if complete {
                        String::new()
                    } else {
                        report.errors.join("; ")
                    };
                    json!({
                        "ok": complete,
                        "error": error,
                        "incomplete": !complete,
                        "depthLimited": report.depth_limited,
                        "depthLimitedDirs": report.depth_limited_dirs,
                        "errors": report.errors,
                        "indexed": report.indexed,
                        "pruned": report.pruned,
                        "pendingThumbs": pending_count,
                        "pendingThumbsDeferred": report.pending_jobs_deferred,
                        "total": total
                    })
                }
                Ok((Err(e), _)) => {
                    json!({ "ok": false, "error": e.to_string(), "incomplete": true, "depthLimited": false, "depthLimitedDirs": 0, "indexed": 0, "pruned": 0, "pendingThumbs": 0, "total": 0 })
                }
                Err(e) => {
                    json!({ "ok": false, "error": e.to_string(), "incomplete": true, "depthLimited": false, "depthLimitedDirs": 0, "indexed": 0, "pruned": 0, "pendingThumbs": 0, "total": 0 })
                }
            }
        }
        "library.delete" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.delete_media(&path)).await {
                Ok(Ok(())) => json!({ "ok": true }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "fs.browse" => {
            let dir = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("/")
                .to_string();
            let p = PathBuf::from(&dir);
            let parent = p
                .parent()
                .map(|pp| pp.to_string_lossy().to_string())
                .unwrap_or_default();
            let entries = tokio::task::spawn_blocking(move || scanner::browse_local_dir(&p))
                .await
                .unwrap_or_default();
            json!({ "path": dir, "parent": parent, "entries": entries })
        }
        "history.list" => {
            let query = params
                .get("query")
                .and_then(Value::as_str)
                .map(str::to_string);
            let status = params
                .get("status")
                .or_else(|| params.get("statusFilter"))
                .and_then(Value::as_str)
                .map(str::to_string);
            let limit = params
                .get("limit")
                .and_then(Value::as_u64)
                .unwrap_or(500)
                .min(MAX_LIBRARY_PAGE_LIMIT as u64) as usize;
            let offset = params.get("offset").and_then(Value::as_u64).unwrap_or(0) as usize;
            let summary = params
                .get("summary")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let include_total = params
                .get("includeTotal")
                .and_then(Value::as_bool)
                .unwrap_or(true);
            let cursor_result: Result<Option<HistoryCursor>, String> = match params.get("cursor") {
                None | Some(Value::Null) => Ok(None),
                Some(value) => serde_json::from_value::<HistoryCursor>(value.clone())
                    .map(Some)
                    .map_err(|_| "invalid history cursor".to_string()),
            };
            if let Err(error) = cursor_result {
                json!({ "ok": false, "error": error, "items": [], "total": 0, "hasMore": false })
            } else {
                let cursor = cursor_result.ok().flatten();
                let eff_offset = if cursor.is_some() { 0 } else { offset };
                let db_c = db.clone();
                match tokio::task::spawn_blocking(move || {
                    let req = HistoryPageRequest {
                        query: query.as_deref(),
                        status: status.as_deref(),
                        limit,
                        offset: eff_offset,
                        cursor: cursor.as_ref(),
                        include_total,
                    };
                    if summary {
                        db_c.list_history_summary_page_cursor(req).map(
                            |(items, total, has_more, next_cursor)| {
                                (
                                    serde_json::to_value(&items).unwrap_or_else(|_| json!([])),
                                    total,
                                    has_more,
                                    next_cursor,
                                )
                            },
                        )
                    } else {
                        db_c.list_history_page_cursor(req).map(
                            |(items, total, has_more, next_cursor)| {
                                (
                                    serde_json::to_value(&items).unwrap_or_else(|_| json!([])),
                                    total,
                                    has_more,
                                    next_cursor,
                                )
                            },
                        )
                    }
                })
                .await
                {
                    Ok(Ok((items_val, total, has_more, next_cursor))) => {
                        let next_cursor_val = next_cursor
                            .map(|c| serde_json::to_value(c).unwrap_or(Value::Null))
                            .unwrap_or(Value::Null);
                        let mut resp = json!({
                            "ok": true,
                            "items": items_val,
                            "hasMore": has_more,
                            "nextCursor": next_cursor_val,
                            "summary": summary
                        });
                        if include_total {
                            resp["total"] = json!(total);
                        }
                        resp
                    }
                    Ok(Err(e)) => {
                        json!({ "ok": false, "error": e.to_string(), "items": [], "total": 0, "hasMore": false })
                    }
                    Err(e) => {
                        json!({ "ok": false, "error": e.to_string(), "items": [], "total": 0, "hasMore": false })
                    }
                }
            }
        }
        "history.save" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let title = params
                .get("title")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let pos = params
                .get("position")
                .and_then(Value::as_f64)
                .unwrap_or(0.0);
            let dur = params
                .get("duration")
                .and_then(Value::as_f64)
                .unwrap_or(0.0);
            let source_id = params.get("sourceId").and_then(Value::as_i64).unwrap_or(0);
            let completed = params
                .get("completed")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let event_hint = params
                .get("event")
                .and_then(Value::as_str)
                .map(str::to_string);
            let is_paused = params
                .get("isPaused")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let db_c = db.clone();
            let path_c = path.clone();
            match tokio::task::spawn_blocking(
                move || -> rusqlite::Result<(bool, Option<crate::db::RemoteSource>)> {
                    db_c.save_progress(&path_c, &title, pos, dur, source_id, completed)?;
                    let needs_enrich = source_id == 0
                        && !path_c.starts_with("http://")
                        && !path_c.starts_with("https://")
                        && Path::new(&path_c).is_file()
                        && db_c.needs_media_enrichment(&path_c);
                    let remote_src = if source_id > 0 {
                        db_c.get_source(source_id).ok()
                    } else {
                        None
                    };
                    Ok((needs_enrich, remote_src))
                },
            )
            .await
            {
                Ok(Ok((needs_enrich, remote_src))) => {
                    let enrichment_started = if needs_enrich {
                        scanner::spawn_single_media_enrichment(
                            db.clone(),
                            PathBuf::from(&path),
                            thumb_dir.to_path_buf(),
                        )
                    } else {
                        false
                    };
                    let remote_sync_scheduled = if let Some(src) = remote_src {
                        schedule_remote_playback_sync(
                            src,
                            path.clone(),
                            pos,
                            dur,
                            completed,
                            event_hint.as_deref(),
                            is_paused,
                        )
                    } else {
                        false
                    };
                    json!({
                        "ok": true,
                        "enrichmentStarted": enrichment_started,
                        "remoteSyncScheduled": remote_sync_scheduled
                    })
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "history.remove" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.remove_history_item_with_snapshot(&path))
                .await
            {
                Ok(Ok(snapshot)) => json!({
                    "ok": true,
                    "removed": snapshot.is_some(),
                    "snapshot": snapshot
                }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "history.restore" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let last_played_at = params
                .get("lastPlayedAt")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let resume_sec = params
                .get("resumeSec")
                .and_then(Value::as_f64)
                .unwrap_or(0.0);
            let duration_sec = params
                .get("durationSec")
                .and_then(Value::as_f64)
                .unwrap_or(0.0);
            let is_watched = params
                .get("isWatched")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let source_id = params.get("sourceId").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                db_c.restore_history_item(
                    &path,
                    &last_played_at,
                    resume_sec,
                    duration_sec,
                    is_watched,
                    source_id,
                )
            })
            .await
            {
                Ok(Ok(restored)) => json!({ "ok": restored, "restored": restored }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "history.clear" => {
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.clear_history()).await {
                Ok(Ok(())) => json!({ "ok": true }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "favorites.list" => {
            let limit = params
                .get("limit")
                .and_then(Value::as_u64)
                .unwrap_or(MAX_LIBRARY_PAGE_LIMIT as u64)
                .min(MAX_LIBRARY_PAGE_LIMIT as u64) as usize;
            let offset = params.get("offset").and_then(Value::as_u64).unwrap_or(0) as usize;
            let summary = params
                .get("summary")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let db_c = db.clone();
            if summary {
                match tokio::task::spawn_blocking(move || {
                    db_c.list_favorites_summary_paged(limit, offset)
                })
                .await
                {
                    Ok(Ok(items)) => json!({ "ok": true, "items": items, "summary": true }),
                    Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "items": [] }),
                    Err(e) => json!({ "ok": false, "error": e.to_string(), "items": [] }),
                }
            } else {
                match tokio::task::spawn_blocking(move || db_c.list_favorites_paged(limit, offset))
                    .await
                {
                    Ok(Ok(items)) => json!({ "ok": true, "items": items, "summary": false }),
                    Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "items": [] }),
                    Err(e) => json!({ "ok": false, "error": e.to_string(), "items": [] }),
                }
            }
        }
        "favorites.toggle" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let source_id = params.get("sourceId").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.toggle_favorite(&path, source_id)).await
            {
                Ok(Ok(fav)) => json!({ "ok": true, "isFavorite": fav }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "favorites.set_batch" => {
            let paths: Vec<String> = params
                .get("paths")
                .and_then(Value::as_array)
                .map(|arr| {
                    arr.iter()
                        .filter_map(Value::as_str)
                        .map(str::to_string)
                        .collect()
                })
                .unwrap_or_default();
            let favorite = params
                .get("favorite")
                .and_then(Value::as_bool)
                .unwrap_or(true);
            let source_id = params.get("sourceId").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                db_c.set_favorite_batch(&paths, favorite, source_id)
            })
            .await
            {
                Ok(Ok(updated)) => {
                    json!({ "ok": true, "isFavorite": favorite, "updated": updated })
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "folders.list" => {
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.list_folder_bookmarks()).await {
                Ok(Ok(folders)) => json!({ "ok": true, "folders": folders }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "folders": [] }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "folders": [] }),
            }
        }
        "folders.add" => {
            let name = params
                .get("name")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.add_folder_bookmark(&name, &path)).await
            {
                Ok(Ok(())) => json!({ "ok": true }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "folders.remove" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let delete_items = params
                .get("deleteItems")
                .and_then(Value::as_bool)
                .unwrap_or(true);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                db_c.remove_folder_bookmark(&path, delete_items)
            })
            .await
            {
                Ok(Ok(())) => json!({ "ok": true }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "library.similar_color" => {
            let target_path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let target_hex = params
                .get("hex")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let limit = params
                .get("limit")
                .and_then(Value::as_u64)
                .unwrap_or(6)
                .clamp(1, 24) as usize;
            let db_c = db.clone();
            let res = tokio::task::spawn_blocking(
                move || -> rusqlite::Result<Vec<crate::db::MediaItem>> {
                    find_similar_color_media(&db_c, &target_path, &target_hex, limit)
                },
            )
            .await;
            match res {
                Ok(Ok(items)) => json!({ "ok": true, "items": items }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "items": [] }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "items": [] }),
            }
        }
        _ => return None,
    };
    Some(result)
}
