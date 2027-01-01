use super::*;

pub(super) async fn handle(
    method: &str,
    params: &Value,
    db: &LibraryDb,
    thumb_dir: &Path,
) -> Option<Value> {
    let result = match method {
        "media.extract_forge_frames" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let count = params
                .get("count")
                .and_then(Value::as_u64)
                .unwrap_or(10)
                .clamp(1, 16) as usize;
            let seed = params.get("seed").and_then(Value::as_u64).unwrap_or(0);
            if path.is_empty() {
                json!({ "ok": false, "error": "Missing path" })
            } else {
                let (dur, frames) =
                    scanner::extract_forge_frames_async(Path::new(&path), count, seed, thumb_dir)
                        .await;
                json!({ "ok": true, "durationSec": dur, "frames": frames })
            }
        }
        "tickets.extract_audio_clip" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let ts_sec = params
                .get("timestampSec")
                .and_then(Value::as_f64)
                .unwrap_or(-1.0);
            let random_mode = params
                .get("randomMode")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let duration_sec = params
                .get("durationSec")
                .and_then(Value::as_f64)
                .unwrap_or(20.0);
            if path.is_empty() {
                json!({ "ok": false, "error": "缺少影片路径" })
            } else {
                match scanner::extract_ticket_audio_clip_async(
                    Path::new(&path),
                    ts_sec,
                    random_mode,
                    duration_sec,
                    thumb_dir,
                )
                .await
                {
                    Ok(clip) => json!({
                        "ok": true,
                        "audioPath": clip.audio_path,
                        "timestampSec": clip.timestamp_sec,
                        "clipDurationSec": clip.clip_duration_sec,
                        "waveform": clip.waveform,
                    }),
                    Err(e) => json!({ "ok": false, "error": e }),
                }
            }
        }
        "media.extract_single_frame" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let ts_sec = params
                .get("timestampSec")
                .and_then(Value::as_f64)
                .unwrap_or(0.0);
            if path.is_empty() {
                json!({ "ok": false, "error": "Missing path" })
            } else {
                match scanner::extract_custom_frame_async(Path::new(&path), ts_sec, thumb_dir).await
                {
                    Some((img, accent)) => json!({
                        "ok": true,
                        "imagePath": img,
                        "accentHex": accent,
                        "timestampSec": ts_sec.max(0.0),
                    }),
                    None => json!({ "ok": false, "error": "Unable to extract video frame" }),
                }
            }
        }
        "tickets.create" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let title = params
                .get("title")
                .and_then(Value::as_str)
                .unwrap_or("Untitled")
                .to_string();
            let rating = params
                .get("rating")
                .and_then(Value::as_i64)
                .unwrap_or(5)
                .clamp(1, 5) as i32;
            let note = params
                .get("note")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let specs = params
                .get("specs")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let source_id = params.get("sourceId").and_then(Value::as_i64).unwrap_or(0);
            let ts_sec = params
                .get("timestampSec")
                .and_then(Value::as_f64)
                .unwrap_or(-1.0);
            let material_theme = params
                .get("materialTheme")
                .and_then(Value::as_str)
                .unwrap_or("classic")
                .to_string();
            let provided_still = params
                .get("stillPath")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let extra_scrapbook: Vec<(f64, String, String)> = params
                .get("extraScrapbookFrames")
                .and_then(Value::as_array)
                .map(|arr| {
                    arr.iter()
                        .filter_map(|v| {
                            let img = v.get("imagePath")?.as_str()?.trim().to_string();
                            if img.is_empty() {
                                return None;
                            }
                            let ts = v.get("timestampSec").and_then(Value::as_f64).unwrap_or(0.0);
                            let sub = v
                                .get("subtitleText")
                                .and_then(Value::as_str)
                                .unwrap_or("")
                                .to_string();
                            Some((ts, img, sub))
                        })
                        .collect()
                })
                .unwrap_or_default();

            // Extract TRUE full-duration 96-slice Movie Barcode + HD cinema still frame in PARALLEL!
            let p_ref = std::path::Path::new(&path);
            let still_fut = async {
                if !provided_still.is_empty()
                    && scanner::is_regular_file_async(Path::new(&provided_still)).await
                {
                    // Persist a permanent copy inside thumb_dir so forge cache cleanup never deletes a forged ticket's still
                    let dst = thumb_dir.join(format!(
                        "ticket_forged_{}.jpg",
                        chrono::Local::now().timestamp_nanos_opt().unwrap_or(0)
                    ));
                    let src_c = provided_still.clone();
                    let dst_c = dst.clone();
                    let copied = tokio::task::spawn_blocking(move || {
                        if let Some(par) = dst_c.parent() {
                            let _ = std::fs::create_dir_all(par);
                        }
                        std::fs::copy(&src_c, &dst_c).is_ok()
                    })
                    .await
                    .unwrap_or(false);
                    if copied {
                        dst.to_string_lossy().to_string()
                    } else {
                        provided_still
                    }
                } else {
                    scanner::capture_still_frame_async(p_ref, ts_sec, thumb_dir, "ticket")
                        .await
                        .unwrap_or_default()
                }
            };
            let (barcode, still_path) =
                tokio::join!(scanner::extract_real_movie_barcode_async(p_ref), still_fut);

            // Precompute ticket accent color in-process (<1 ms, zero ffmpeg subprocess!) so Qt UI never decodes JPEG on GUI thread!
            let ticket_accent = if !still_path.is_empty()
                && scanner::is_regular_file_async(Path::new(&still_path)).await
            {
                scanner::extract_still_accent_hex(Path::new(&still_path))
                    .await
                    .unwrap_or_else(|| {
                        if barcode.is_empty() {
                            String::new()
                        } else {
                            barcode[barcode.len() / 2].clone()
                        }
                    })
            } else if !barcode.is_empty() {
                barcode[barcode.len() / 2].clone()
            } else {
                String::new()
            };

            // Optionally archive remaining gacha draw cards into scrapbook_frames linked to this film!
            if !extra_scrapbook.is_empty() && !path.is_empty() {
                let scrap_dir = thumb_dir.join("scrapbook");
                let sd_c = scrap_dir.clone();
                let _ = tokio::task::spawn_blocking(move || std::fs::create_dir_all(&sd_c)).await;
                for (idx, (ts, src_img, sub_txt)) in extra_scrapbook.into_iter().enumerate() {
                    if !scanner::is_regular_file_async(Path::new(&src_img)).await {
                        continue;
                    }
                    let dst = scrap_dir.join(format!(
                        "gacha_scrap_{}_{idx}.jpg",
                        chrono::Local::now().timestamp_nanos_opt().unwrap_or(0)
                    ));
                    let s_c = src_img.clone();
                    let d_c = dst.clone();
                    let ok_copy =
                        tokio::task::spawn_blocking(move || std::fs::copy(&s_c, &d_c).is_ok())
                            .await
                            .unwrap_or(false);
                    let final_img = if ok_copy {
                        dst.to_string_lossy().to_string()
                    } else {
                        src_img
                    };
                    let palette =
                        scanner::subtitles::extract_frame_palette_5_async(Path::new(&final_img))
                            .await;
                    let db_sc = db.clone();
                    let mp_c = path.clone();
                    let title_c = title.clone();
                    let _ = tokio::task::spawn_blocking(move || {
                        db_sc.create_scrapbook_frame(crate::db::NewScrapbookFrame {
                            media_path: &mp_c,
                            title: &title_c,
                            timestamp_sec: ts,
                            subtitle_text: &sub_txt,
                            image_path: &final_img,
                            palette,
                            note: "票根抽卡典藏分镜",
                        })
                    })
                    .await;
                }
            }

            let db_c = db.clone();
            let res = tokio::task::spawn_blocking(move || {
                db_c.create_ticket(crate::db::NewTicket {
                    path: &path,
                    title: &title,
                    rating,
                    note: &note,
                    specs: &specs,
                    barcode,
                    source_id,
                    still_path: &still_path,
                    material_theme: &material_theme,
                    still_timestamp_sec: ts_sec,
                    accent_color: &ticket_accent,
                })
            })
            .await;
            match res {
                Ok(Ok(t)) => json!({ "ok": true, "ticket": t }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "tickets.update" => {
            let tid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let title = params
                .get("title")
                .and_then(Value::as_str)
                .map(str::to_string);
            let note = params
                .get("note")
                .and_then(Value::as_str)
                .map(str::to_string);
            let rating = params
                .get("rating")
                .and_then(Value::as_i64)
                .map(|r| r as i32);
            let material = params
                .get("materialTheme")
                .and_then(Value::as_str)
                .map(str::to_string);
            let still_path = params
                .get("stillPath")
                .and_then(Value::as_str)
                .map(str::to_string);
            let still_ts = params.get("stillTimestampSec").and_then(Value::as_f64);
            let computed_accent = if let Some(sp) = still_path
                .as_deref()
                .map(str::trim)
                .filter(|s| !s.is_empty())
                && scanner::is_regular_file_async(Path::new(sp)).await
            {
                scanner::extract_still_accent_hex(Path::new(sp)).await
            } else {
                params
                    .get("accentColor")
                    .and_then(Value::as_str)
                    .map(str::to_string)
            };
            let resolved_accent = computed_accent.clone();
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                db_c.update_ticket(
                    tid,
                    crate::db::TicketUpdatePatch {
                        title: title.as_deref(),
                        note: note.as_deref(),
                        rating,
                        material_theme: material.as_deref(),
                        still_path: still_path.as_deref(),
                        still_timestamp_sec: still_ts,
                        accent_color: computed_accent.as_deref(),
                    },
                )
            })
            .await
            {
                Ok(Ok(updated)) => {
                    let mut out = json!({ "ok": true, "updated": updated });
                    if updated
                        && let Some(ac) = resolved_accent
                            .as_deref()
                            .map(str::trim)
                            .filter(|s| !s.is_empty())
                    {
                        out["accentColor"] = Value::String(ac.to_string());
                    }
                    out
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "dialogue.list_for_media" => {
            let media_path = params
                .get("mediaPath")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let limit = params
                .get("limit")
                .and_then(Value::as_u64)
                .unwrap_or(600)
                .clamp(1, 2000) as usize;
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.list_subtitle_cues(&media_path, limit))
                .await
            {
                Ok(Ok(cues)) => json!({ "ok": true, "cues": cues }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "cues": [] }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "cues": [] }),
            }
        }
        "tickets.delete" => {
            let tid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            let td_c = thumb_dir.to_path_buf();
            match tokio::task::spawn_blocking(move || {
                let (deleted, orphan_still) = db_c.delete_ticket_returning_orphan_still(tid)?;
                if let Some(sp) = orphan_still {
                    let sp_path = PathBuf::from(&sp);
                    let fname = sp_path.file_name().and_then(|s| s.to_str()).unwrap_or("");
                    if fname.starts_with("ticket_forged_") && sp_path.starts_with(&td_c) {
                        let _ = std::fs::remove_file(&sp_path);
                    }
                }
                Ok::<bool, rusqlite::Error>(deleted)
            })
            .await
            {
                Ok(Ok(_)) => json!({ "ok": true }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "tickets.list" => {
            let limit = params.get("limit").and_then(Value::as_u64).unwrap_or(500) as usize;
            let offset = params.get("offset").and_then(Value::as_u64).unwrap_or(0) as usize;
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.list_tickets_paged(limit, offset)).await
            {
                Ok(Ok(mut tickets)) => {
                    // Best-effort backfill accentColor on legacy tickets using <1ms in-process decode
                    for t in &mut tickets {
                        if t.accent_color.is_empty()
                            && !t.still_path.is_empty()
                            && scanner::is_regular_file_async(Path::new(&t.still_path)).await
                            && let Some(hex) =
                                scanner::extract_still_accent_hex(Path::new(&t.still_path)).await
                        {
                            t.accent_color = hex.clone();
                            let db_bf = db.clone();
                            let tid = t.id;
                            let _ = tokio::task::spawn_blocking(move || {
                                let _ = db_bf.set_ticket_accent_color(tid, &hex);
                            })
                            .await;
                        }
                    }
                    json!({ "ok": true, "tickets": tickets })
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "tickets": [] }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "tickets": [] }),
            }
        }
        "dialogue.search" => {
            let q = params
                .get("query")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let limit = params
                .get("limit")
                .and_then(Value::as_u64)
                .unwrap_or(24)
                .clamp(1, 100) as usize;
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.search_dialogue(&q, limit)).await {
                Ok(Ok(hits)) => json!({ "ok": true, "hits": hits }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "hits": [] }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "hits": [] }),
            }
        }
        "dialogue.index" => {
            let media_path = params
                .get("mediaPath")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let allow_embedded = params
                .get("allowEmbedded")
                .and_then(Value::as_bool)
                .unwrap_or(true);
            if !media_path.is_empty() {
                let p = Path::new(&media_path);
                let (cues, failed) = if !scanner::is_regular_file_async(p).await {
                    (0, 1usize)
                } else {
                    (
                        scanner::subtitles::index_media_subtitles_async(db, p, allow_embedded)
                            .await,
                        0usize,
                    )
                };
                let indexed = usize::from(cues > 0);
                json!({
                    "ok": true,
                    "totalScanned": 1,
                    "indexed": indexed,
                    "indexedFiles": indexed,
                    "indexedCues": cues,
                    "failed": failed,
                    "truncated": false
                })
            } else {
                const PAGE_SIZE: usize = 500;
                const MAX_SCAN_ITEMS: usize = 500_000;

                let mut offset = 0usize;
                let mut total_scanned = 0usize;
                let mut total_files = 0usize;
                let mut total_cues = 0usize;
                let mut failed_count = 0usize;
                let mut truncated = false;
                let mut page_error: Option<String> = None;

                loop {
                    if total_scanned >= MAX_SCAN_ITEMS {
                        truncated = true;
                        break;
                    }
                    let db_c = db.clone();
                    let page = match tokio::task::spawn_blocking(move || {
                        db_c.list_media(None, None, None, PAGE_SIZE, offset)
                    })
                    .await
                    {
                        Ok(Ok(items)) => items,
                        Ok(Err(e)) => {
                            page_error = Some(e.to_string());
                            break;
                        }
                        Err(e) => {
                            page_error = Some(e.to_string());
                            break;
                        }
                    };
                    let page_len = page.len();
                    if page_len == 0 {
                        break;
                    }
                    for it in page {
                        if total_scanned >= MAX_SCAN_ITEMS {
                            truncated = true;
                            break;
                        }
                        total_scanned += 1;
                        let p = PathBuf::from(&it.path);
                        if !scanner::is_regular_file_async(&p).await {
                            failed_count += 1;
                            continue;
                        }
                        let n =
                            scanner::subtitles::index_media_subtitles_async(db, &p, allow_embedded)
                                .await;
                        if n > 0 {
                            total_files += 1;
                            total_cues += n;
                        }
                    }
                    if truncated || page_len < PAGE_SIZE {
                        break;
                    }
                    offset += page_len;
                }

                if let Some(err) = page_error {
                    json!({
                        "ok": false,
                        "error": err,
                        "totalScanned": total_scanned,
                        "indexed": total_files,
                        "indexedFiles": total_files,
                        "indexedCues": total_cues,
                        "failed": failed_count,
                        "truncated": truncated
                    })
                } else {
                    json!({
                        "ok": true,
                        "totalScanned": total_scanned,
                        "indexed": total_files,
                        "indexedFiles": total_files,
                        "indexedCues": total_cues,
                        "failed": failed_count,
                        "truncated": truncated
                    })
                }
            }
        }
        "scrapbook.capture" => {
            let media_path = params
                .get("mediaPath")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let title = params
                .get("title")
                .and_then(Value::as_str)
                .unwrap_or("Untitled")
                .to_string();
            let ts_sec = params
                .get("timestampSec")
                .and_then(Value::as_f64)
                .unwrap_or(0.0);
            let subtitle_text = params
                .get("subtitleText")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let note = params
                .get("note")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            if media_path.is_empty() {
                json!({ "ok": false, "error": "Missing mediaPath" })
            } else {
                let scrap_dir = thumb_dir.join("scrapbook");
                let p_ref = Path::new(&media_path);
                let img_path =
                    scanner::capture_still_frame_async(p_ref, ts_sec.max(0.0), &scrap_dir, "scrap")
                        .await
                        .unwrap_or_default();
                let palette = if !img_path.is_empty() {
                    scanner::subtitles::extract_frame_palette_5_async(Path::new(&img_path)).await
                } else {
                    Vec::new()
                };
                let db_c = db.clone();
                let res = tokio::task::spawn_blocking(move || {
                    db_c.create_scrapbook_frame(crate::db::NewScrapbookFrame {
                        media_path: &media_path,
                        title: &title,
                        timestamp_sec: ts_sec,
                        subtitle_text: &subtitle_text,
                        image_path: &img_path,
                        palette,
                        note: &note,
                    })
                })
                .await;
                match res {
                    Ok(Ok(frame)) => json!({ "ok": true, "frame": frame }),
                    Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                    Err(e) => json!({ "ok": false, "error": e.to_string() }),
                }
            }
        }
        "scrapbook.list" => {
            let media_path = params
                .get("mediaPath")
                .and_then(Value::as_str)
                .map(str::to_string);
            let limit = params.get("limit").and_then(Value::as_u64).unwrap_or(1000) as usize;
            let offset = params.get("offset").and_then(Value::as_u64).unwrap_or(0) as usize;
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                db_c.list_scrapbook_frames_paged(media_path.as_deref(), limit, offset)
            })
            .await
            {
                Ok(Ok(frames)) => json!({ "ok": true, "frames": frames }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "frames": [] }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "frames": [] }),
            }
        }
        "scrapbook.get_by_ids" => {
            let ids: Vec<i64> = params
                .get("ids")
                .and_then(Value::as_array)
                .map(|arr| arr.iter().filter_map(Value::as_i64).take(8).collect())
                .unwrap_or_default();
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.get_scrapbook_frames_by_ids(&ids)).await
            {
                Ok(Ok(frames)) => json!({ "ok": true, "frames": frames }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "frames": [] }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "frames": [] }),
            }
        }
        "scrapbook.delete" => {
            let fid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            let scrap_dir = thumb_dir.join("scrapbook");
            let res = tokio::task::spawn_blocking(move || {
                if let Ok(existing) = db_c.get_scrapbook_frames_by_ids(&[fid])
                    && let Some(f) = existing.first()
                    && !f.image_path.is_empty()
                {
                    let img = PathBuf::from(&f.image_path);
                    if img.starts_with(&scrap_dir) {
                        let _ = std::fs::remove_file(&img);
                    }
                }
                db_c.delete_scrapbook_frame(fid)
            })
            .await;
            match res {
                Ok(Ok(deleted)) => json!({ "ok": deleted }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        _ => return None,
    };
    Some(result)
}
