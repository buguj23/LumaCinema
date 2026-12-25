use crate::db::LibraryDb;
use crate::scanner;
use crate::vfs;
use serde_json::{Value, json};
use std::io::Read;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;
use tokio::io::{AsyncBufRead, AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::{UnixListener, UnixStream};
use tokio::sync::Semaphore;

const MAX_RPC_LINE_BYTES: usize = 1024 * 1024; // 1 MiB cap per JSON-RPC request
const MAX_CONCURRENT_RPC_TASKS: usize = 32;
const MAX_LOCAL_M3U_BYTES: u64 = 16 * 1024 * 1024; // 16 MiB local M3U cap

#[derive(Clone)]
pub struct McpRuntimeInfo {
    pub endpoint: String,
    pub token_path: String,
    pub token: String,
    pub read_only: Arc<AtomicBool>,
}

async fn read_rpc_line_bounded<R: AsyncBufRead + Unpin>(
    reader: &mut R,
    max_len: usize,
) -> std::io::Result<Option<Result<String, &'static str>>> {
    let mut buf = Vec::with_capacity(512);
    loop {
        let available = reader.fill_buf().await?;
        if available.is_empty() {
            if buf.is_empty() {
                return Ok(None);
            }
            return Ok(Some(String::from_utf8(buf).map_err(|_| "invalid_utf8")));
        }
        if let Some(pos) = available.iter().position(|&b| b == b'\n') {
            let take_len = pos + 1;
            if buf.len() + take_len > max_len {
                reader.consume(take_len);
                return Ok(Some(Err("line_too_long")));
            }
            buf.extend_from_slice(&available[..take_len]);
            reader.consume(take_len);
            return Ok(Some(String::from_utf8(buf).map_err(|_| "invalid_utf8")));
        }
        let avail_len = available.len();
        if buf.len() + avail_len > max_len {
            reader.consume(avail_len);
            // Drain remaining bytes up to next newline or EOF
            loop {
                let rem = reader.fill_buf().await?;
                if rem.is_empty() {
                    break;
                }
                if let Some(pos) = rem.iter().position(|&b| b == b'\n') {
                    reader.consume(pos + 1);
                    break;
                }
                let n = rem.len();
                reader.consume(n);
            }
            return Ok(Some(Err("line_too_long")));
        }
        buf.extend_from_slice(available);
        reader.consume(avail_len);
    }
}

pub async fn run_unix_rpc_server(
    sock_path: PathBuf,
    db: LibraryDb,
    thumb_dir: PathBuf,
    mcp_info: McpRuntimeInfo,
) -> std::io::Result<()> {
    // Refuse to clobber a live running luma-hub instance!
    if sock_path.exists() {
        if UnixStream::connect(&sock_path).await.is_ok() {
            return Err(std::io::Error::new(
                std::io::ErrorKind::AddrInUse,
                format!("luma-hub is already running on {}", sock_path.display()),
            ));
        }
        let _ = std::fs::remove_file(&sock_path);
    }

    let listener = UnixListener::bind(&sock_path)?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let _ = std::fs::set_permissions(&sock_path, std::fs::Permissions::from_mode(0o600));
    }
    eprintln!(
        "[luma-hub] Unix JSON-RPC listening on {}",
        sock_path.display()
    );

    let rpc_sem = Arc::new(Semaphore::new(MAX_CONCURRENT_RPC_TASKS));
    loop {
        let (stream, _) = match listener.accept().await {
            Ok(pair) => pair,
            Err(e) => {
                eprintln!("[luma-hub] Transient Unix RPC accept error: {e}");
                tokio::time::sleep(Duration::from_millis(50)).await;
                continue;
            }
        };
        let db_clone = db.clone();
        let td_clone = thumb_dir.clone();
        let mcp_clone = mcp_info.clone();
        let sem_clone = rpc_sem.clone();
        tokio::spawn(async move {
            let _ = handle_client(stream, db_clone, td_clone, mcp_clone, sem_clone).await;
        });
    }
}

async fn handle_client(
    stream: UnixStream,
    db: LibraryDb,
    thumb_dir: PathBuf,
    mcp_info: McpRuntimeInfo,
    rpc_sem: Arc<Semaphore>,
) -> std::io::Result<()> {
    let (read_half, write_half) = stream.into_split();
    let writer = Arc::new(tokio::sync::Mutex::new(write_half));
    let mut reader = BufReader::new(read_half);

    // Concurrent multiplexed JSON-RPC over a single persistent Unix socket (bounded by semaphore):
    // slow remote/ffprobe requests never head-of-line block instant library/settings queries!
    while let Some(line_res) = read_rpc_line_bounded(&mut reader, MAX_RPC_LINE_BYTES).await? {
        let trimmed = match line_res {
            Ok(l) => l.trim().to_string(),
            Err(code) => {
                let err = json!({
                    "jsonrpc": "2.0",
                    "id": null,
                    "error": {
                        "code": -32600,
                        "message": if code == "line_too_long" { "Request exceeds 1 MiB limit" } else { "Invalid UTF-8 request" }
                    }
                });
                let mut out = serde_json::to_string(&err).unwrap_or_default();
                out.push('\n');
                let mut guard = writer.lock().await;
                let _ = guard.write_all(out.as_bytes()).await;
                let _ = guard.flush().await;
                continue;
            }
        };
        if trimmed.is_empty() {
            continue;
        }
        let Ok(permit) = rpc_sem.clone().acquire_owned().await else {
            break;
        };
        let db_c = db.clone();
        let td_c = thumb_dir.clone();
        let mcp_c = mcp_info.clone();
        let w_c = writer.clone();
        tokio::spawn(async move {
            let _permit = permit;
            let resp = dispatch_rpc(&trimmed, &db_c, &td_c, &mcp_c).await;
            let mut out = serde_json::to_string(&resp).unwrap_or_else(|_| "{}".into());
            out.push('\n');
            let mut guard = w_c.lock().await;
            let _ = guard.write_all(out.as_bytes()).await;
            let _ = guard.flush().await;
        });
    }
    Ok(())
}

pub async fn dispatch_rpc(
    raw: &str,
    db: &LibraryDb,
    thumb_dir: &Path,
    mcp_info: &McpRuntimeInfo,
) -> Value {
    let req: Value = match serde_json::from_str(raw) {
        Ok(v) => v,
        Err(_) => {
            return json!({
                "jsonrpc": "2.0",
                "id": null,
                "error": { "code": -32700, "message": "Invalid JSON" }
            });
        }
    };

    let id = req.get("id").cloned().unwrap_or(Value::Null);
    let method = req.get("method").and_then(Value::as_str).unwrap_or("");
    let params = req.get("params").cloned().unwrap_or_else(|| json!({}));

    let result = match method {
        "hub.ping" => {
            let db_c = db.clone();
            let count = tokio::task::spawn_blocking(move || db_c.item_count())
                .await
                .unwrap_or(0);
            json!({
                "version": env!("CARGO_PKG_VERSION"),
                "itemCount": count,
                "pendingThumbs": scanner::pending_thumb_count(),
                "status": "ok"
            })
        }
        "hub.mcp_info" => {
            json!({
                "endpoint": mcp_info.endpoint,
                "tokenPath": mcp_info.token_path,
                "token": mcp_info.token,
                "readOnly": mcp_info.read_only.load(Ordering::Acquire)
            })
        }
        "library.thumb_status" => {
            json!({
                "pending": scanner::pending_thumb_count()
            })
        }
        "library.toggle_watched" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let db_c = db.clone();
            let watched =
                tokio::task::spawn_blocking(move || db_c.toggle_watched(&path).unwrap_or(false))
                    .await
                    .unwrap_or(false);
            json!({ "ok": true, "isWatched": watched })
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
            let updated = tokio::task::spawn_blocking(move || {
                db_c.set_watched_batch(&paths, watched).unwrap_or(0)
            })
            .await
            .unwrap_or(0);
            json!({ "ok": true, "isWatched": watched, "updated": updated })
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
                let _ = tokio::task::spawn_blocking(move || {
                    db_c.set_custom_still(&p_c, &s_c, a_c.as_deref())
                })
                .await;
                json!({ "ok": true, "stillPath": still, "accentColor": accent.unwrap_or_default() })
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
            let limit = params.get("limit").and_then(Value::as_u64).unwrap_or(500) as usize;
            let offset = params.get("offset").and_then(Value::as_u64).unwrap_or(0) as usize;
            let items = tokio::task::spawn_blocking(move || {
                db_c.list_media(q.as_deref(), f.as_deref(), folder.as_deref(), limit, offset)
                    .unwrap_or_default()
            })
            .await
            .unwrap_or_default();
            json!({ "items": items })
        }
        "library.scan" => {
            let folder = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let db_c = db.clone();
            let td = thumb_dir.to_path_buf();
            let (indexed, pruned, pending, total) = tokio::task::spawn_blocking(move || {
                let (idx, pr, pend) = scanner::scan_directory(&db_c, &PathBuf::from(&folder), &td);
                (idx, pr, pend, db_c.item_count())
            })
            .await
            .unwrap_or((0, 0, Vec::new(), 0));
            let pending_count = pending.len();
            if pending_count > 0 {
                scanner::spawn_background_thumbnails(db.clone(), pending, thumb_dir.to_path_buf());
            }
            json!({ "indexed": indexed, "pruned": pruned, "pendingThumbs": pending_count, "total": total })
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
            let db_c = db.clone();
            let items =
                tokio::task::spawn_blocking(move || db_c.list_history().unwrap_or_default())
                    .await
                    .unwrap_or_default();
            json!({ "items": items })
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
            let db_c = db.clone();
            let path_c = path.clone();
            let needs_enrich = tokio::task::spawn_blocking(move || {
                let _ = db_c.save_progress(&path_c, &title, pos, dur, source_id, completed);
                source_id == 0
                    && !path_c.starts_with("http://")
                    && !path_c.starts_with("https://")
                    && Path::new(&path_c).is_file()
                    && db_c.needs_media_enrichment(&path_c)
            })
            .await
            .unwrap_or(false);
            let enrichment_started = if needs_enrich {
                scanner::spawn_single_media_enrichment(
                    db.clone(),
                    PathBuf::from(&path),
                    thumb_dir.to_path_buf(),
                )
            } else {
                false
            };
            json!({ "ok": true, "enrichmentStarted": enrichment_started })
        }
        "history.remove" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.remove_history_item(&path)).await {
                Ok(Ok(())) => json!({ "ok": true }),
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
            let db_c = db.clone();
            let items =
                tokio::task::spawn_blocking(move || db_c.list_favorites().unwrap_or_default())
                    .await
                    .unwrap_or_default();
            json!({ "items": items })
        }
        "favorites.toggle" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let source_id = params.get("sourceId").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            let fav = tokio::task::spawn_blocking(move || {
                db_c.toggle_favorite(&path, source_id).unwrap_or(false)
            })
            .await
            .unwrap_or(false);
            json!({ "ok": true, "isFavorite": fav })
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
            let updated = tokio::task::spawn_blocking(move || {
                db_c.set_favorite_batch(&paths, favorite, source_id)
                    .unwrap_or(0)
            })
            .await
            .unwrap_or(0);
            json!({ "ok": true, "isFavorite": favorite, "updated": updated })
        }
        "folders.list" => {
            let db_c = db.clone();
            let folders = tokio::task::spawn_blocking(move || {
                db_c.list_folder_bookmarks().unwrap_or_default()
            })
            .await
            .unwrap_or_default();
            json!({ "folders": folders })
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

            // Extract TRUE full-duration Movie Barcode + HD cinema still frame in parallel!
            let p_ref = std::path::Path::new(&path);
            let barcode = scanner::extract_real_movie_barcode_async(p_ref).await;
            let still_path = if !provided_still.is_empty() && Path::new(&provided_still).is_file() {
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
            };

            // Optionally archive remaining gacha draw cards into scrapbook_frames linked to this film!
            if !extra_scrapbook.is_empty() && !path.is_empty() {
                let scrap_dir = thumb_dir.join("scrapbook");
                let sd_c = scrap_dir.clone();
                let _ = tokio::task::spawn_blocking(move || std::fs::create_dir_all(&sd_c)).await;
                for (idx, (ts, src_img, sub_txt)) in extra_scrapbook.into_iter().enumerate() {
                    if !Path::new(&src_img).is_file() {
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
                    },
                )
            })
            .await
            {
                Ok(Ok(updated)) => json!({ "ok": true, "updated": updated }),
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
            let cues = tokio::task::spawn_blocking(move || {
                db_c.list_subtitle_cues(&media_path, limit)
                    .unwrap_or_default()
            })
            .await
            .unwrap_or_default();
            json!({ "ok": true, "cues": cues })
        }
        "tickets.delete" => {
            let tid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.delete_ticket(tid)).await {
                Ok(Ok(())) => json!({ "ok": true }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "tickets.list" => {
            let db_c = db.clone();
            let tickets =
                tokio::task::spawn_blocking(move || db_c.list_tickets().unwrap_or_default())
                    .await
                    .unwrap_or_default();
            json!({ "tickets": tickets })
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
            let hits = tokio::task::spawn_blocking(move || {
                db_c.search_dialogue(&q, limit).unwrap_or_default()
            })
            .await
            .unwrap_or_default();
            json!({ "ok": true, "hits": hits })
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
                let cues = scanner::subtitles::index_media_subtitles_async(
                    db,
                    Path::new(&media_path),
                    allow_embedded,
                )
                .await;
                json!({ "ok": true, "indexedFiles": if cues > 0 { 1 } else { 0 }, "indexedCues": cues })
            } else {
                let db_c = db.clone();
                let items = tokio::task::spawn_blocking(move || {
                    db_c.list_media(None, None, None, 2000, 0)
                        .unwrap_or_default()
                })
                .await
                .unwrap_or_default();
                let mut total_files = 0usize;
                let mut total_cues = 0usize;
                for it in items {
                    let p = PathBuf::from(&it.path);
                    if !p.is_file() {
                        continue;
                    }
                    let n = scanner::subtitles::index_media_subtitles_async(db, &p, allow_embedded)
                        .await;
                    if n > 0 {
                        total_files += 1;
                        total_cues += n;
                    }
                }
                json!({ "ok": true, "indexedFiles": total_files, "indexedCues": total_cues })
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
            let db_c = db.clone();
            let frames = tokio::task::spawn_blocking(move || {
                db_c.list_scrapbook_frames(media_path.as_deref())
                    .unwrap_or_default()
            })
            .await
            .unwrap_or_default();
            json!({ "frames": frames })
        }
        "scrapbook.get_by_ids" => {
            let ids: Vec<i64> = params
                .get("ids")
                .and_then(Value::as_array)
                .map(|arr| arr.iter().filter_map(Value::as_i64).take(8).collect())
                .unwrap_or_default();
            let db_c = db.clone();
            let frames = tokio::task::spawn_blocking(move || {
                db_c.get_scrapbook_frames_by_ids(&ids).unwrap_or_default()
            })
            .await
            .unwrap_or_default();
            json!({ "ok": true, "frames": frames })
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
            let items = tokio::task::spawn_blocking(move || {
                let all = db_c
                    .list_media(None, None, None, 1000, 0)
                    .unwrap_or_default();
                let seed_hex = if target_hex.starts_with('#') && target_hex.len() >= 7 {
                    target_hex
                } else {
                    all.iter()
                        .find(|m| m.path == target_path && m.accent_color.starts_with('#'))
                        .map(|m| m.accent_color.clone())
                        .unwrap_or_default()
                };
                if !seed_hex.starts_with('#') || seed_hex.len() < 7 {
                    return Vec::new();
                }
                let mut scored: Vec<(f64, crate::db::MediaItem)> = all
                    .into_iter()
                    .filter(|m| {
                        m.path != target_path
                            && m.accent_color.starts_with('#')
                            && m.accent_color.len() >= 7
                    })
                    .map(|m| {
                        let d = scanner::subtitles::oklab_distance_hex(&seed_hex, &m.accent_color);
                        (d, m)
                    })
                    .collect();
                scored.sort_by(|a, b| a.0.partial_cmp(&b.0).unwrap_or(std::cmp::Ordering::Equal));
                scored.into_iter().take(limit).map(|(_, m)| m).collect()
            })
            .await
            .unwrap_or_default();
            json!({ "ok": true, "items": items })
        }
        "sources.add" => {
            let name = params
                .get("name")
                .and_then(Value::as_str)
                .unwrap_or("Remote")
                .to_string();
            let protocol = params
                .get("protocol")
                .and_then(Value::as_str)
                .unwrap_or("webdav")
                .to_string();
            let url = params
                .get("url")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let username = params
                .get("username")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let secret = params
                .get("secret")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let db_c = db.clone();
            let add_res = tokio::task::spawn_blocking(move || {
                db_c.add_source(&name, &protocol, &url, &username, &secret)
            })
            .await;
            if let Ok(Ok(sid)) = add_res {
                let db_c2 = db.clone();
                if let Ok(Ok(src)) =
                    tokio::task::spawn_blocking(move || db_c2.get_source(sid)).await
                {
                    let test = vfs::test_source(&src).await;
                    let (online, msg) = match test {
                        Ok(m) => (true, m),
                        Err(e) => (false, e),
                    };
                    let db_c3 = db.clone();
                    let msg_c = msg.clone();
                    let _ = tokio::task::spawn_blocking(move || {
                        db_c3.set_source_status(sid, online, if online { "" } else { &msg_c })
                    })
                    .await;
                    json!({ "ok": true, "id": sid, "online": online, "message": msg })
                } else {
                    json!({ "ok": true, "id": sid })
                }
            } else {
                json!({ "ok": false, "error": "Failed to add source" })
            }
        }
        "sources.test" => {
            let sid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            if let Ok(Ok(src)) = tokio::task::spawn_blocking(move || db_c.get_source(sid)).await {
                match vfs::test_source(&src).await {
                    Ok(msg) => {
                        let db_c2 = db.clone();
                        let _ = tokio::task::spawn_blocking(move || {
                            db_c2.set_source_status(sid, true, "")
                        })
                        .await;
                        json!({ "ok": true, "online": true, "message": msg })
                    }
                    Err(e) => {
                        let db_c2 = db.clone();
                        let e_c = e.clone();
                        let _ = tokio::task::spawn_blocking(move || {
                            db_c2.set_source_status(sid, false, &e_c)
                        })
                        .await;
                        json!({ "ok": false, "online": false, "error": e })
                    }
                }
            } else {
                json!({ "ok": false, "error": "Source not found" })
            }
        }
        "sources.browse" => {
            let sid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let subpath = params
                .get("subpath")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let db_c = db.clone();
            if let Ok(Ok(src)) = tokio::task::spawn_blocking(move || db_c.get_source(sid)).await {
                match vfs::browse_source(&src, &subpath).await {
                    Ok(entries) => {
                        let db_c2 = db.clone();
                        let _ = tokio::task::spawn_blocking(move || {
                            db_c2.set_source_status(sid, true, "")
                        })
                        .await;
                        json!({ "ok": true, "sourceId": sid, "sourceName": src.name, "subpath": subpath, "entries": entries })
                    }
                    Err(e) => {
                        let db_c2 = db.clone();
                        let e_c = e.clone();
                        let _ = tokio::task::spawn_blocking(move || {
                            db_c2.set_source_status(sid, false, &e_c)
                        })
                        .await;
                        json!({ "ok": false, "error": e, "entries": [] })
                    }
                }
            } else {
                json!({ "ok": false, "error": "Source not found", "entries": [] })
            }
        }
        "sources.delete" => {
            let sid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.delete_source(sid)).await {
                Ok(Ok(())) => json!({ "ok": true }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "sources.list" => {
            let db_c = db.clone();
            let sources =
                tokio::task::spawn_blocking(move || db_c.list_sources().unwrap_or_default())
                    .await
                    .unwrap_or_default();
            json!({ "sources": sources })
        }
        "sources.resolve_headers" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let source_id = params.get("sourceId").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            let (resolved_sid, headers) =
                tokio::task::spawn_blocking(move || db_c.resolve_headers_for_url(&path, source_id))
                    .await
                    .unwrap_or((0, Vec::new()));
            json!({ "ok": true, "sourceId": resolved_sid, "httpHeaders": headers })
        }
        "iptv.list" => {
            let group = params
                .get("group")
                .and_then(Value::as_str)
                .map(str::to_string);
            let query = params
                .get("query")
                .and_then(Value::as_str)
                .map(str::to_string);
            let limit = params.get("limit").and_then(Value::as_u64).unwrap_or(500) as usize;
            let offset = params.get("offset").and_then(Value::as_u64).unwrap_or(0) as usize;
            let db_c = db.clone();
            let (channels, groups, total) = tokio::task::spawn_blocking(move || {
                db_c.list_iptv(group.as_deref(), query.as_deref(), limit, offset)
                    .unwrap_or_else(|_| (Vec::new(), vec!["全部".into()], 0))
            })
            .await
            .unwrap_or_else(|_| (Vec::new(), vec!["全部".into()], 0));
            json!({ "channels": channels, "groups": groups, "total": total })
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
                    let imported = tokio::task::spawn_blocking(move || {
                        db_c.import_m3u_content(&content).unwrap_or(0)
                    })
                    .await
                    .unwrap_or(0);
                    json!({ "ok": imported > 0, "imported": imported, "error": if imported == 0 { "未解析到有效频道条目" } else { "" } })
                }
                Err(e) => json!({ "ok": false, "imported": 0, "error": e }),
            }
        }
        "iptv.toggle_fav" => {
            let cid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.toggle_iptv_fav(cid)).await {
                Ok(Ok(())) => json!({ "ok": true }),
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
        "settings.get" => {
            let db_c = db.clone();
            let settings = tokio::task::spawn_blocking(move || db_c.get_all_settings())
                .await
                .unwrap_or_default();
            json!({ "settings": settings })
        }
        "settings.set" => {
            let key = params
                .get("key")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let value = match params.get("value") {
                Some(Value::String(s)) => s.clone(),
                Some(Value::Bool(b)) => {
                    if *b {
                        "1".into()
                    } else {
                        "0".into()
                    }
                }
                Some(Value::Number(n)) => n.to_string(),
                _ => String::new(),
            };
            if key.is_empty() {
                json!({ "ok": false, "error": "Missing setting key" })
            } else {
                let db_c = db.clone();
                let key_c = key.clone();
                let val_c = value.clone();
                match tokio::task::spawn_blocking(move || db_c.set_setting(&key_c, &val_c)).await {
                    Ok(Ok(())) => {
                        // Persist to DB BEFORE updating in-memory atomic so state never diverges on DB error!
                        if key == "mcp_read_only" {
                            mcp_info
                                .read_only
                                .store(value == "true" || value == "1", Ordering::Release);
                        }
                        json!({ "ok": true })
                    }
                    Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                    Err(e) => json!({ "ok": false, "error": e.to_string() }),
                }
            }
        }
        "settings.reset" => {
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.reset_settings()).await {
                Ok(Ok(())) => {
                    mcp_info.read_only.store(false, Ordering::Release);
                    json!({ "ok": true })
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        _ => {
            return json!({
                "jsonrpc": "2.0",
                "id": id,
                "error": { "code": -32601, "message": format!("Unknown method: {}", method) }
            });
        }
    };

    json!({
        "jsonrpc": "2.0",
        "id": id,
        "result": result
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn test_mcp_info() -> McpRuntimeInfo {
        McpRuntimeInfo {
            endpoint: "http://127.0.0.1:47800/mcp".into(),
            token_path: "/tmp/test.token".into(),
            token: "abc".into(),
            read_only: Arc::new(AtomicBool::new(false)),
        }
    }

    #[tokio::test]
    async fn api_dispatch_handles_settings_types_rating_clamp_and_m3u_import() {
        let db_path = std::env::temp_dir().join(format!("luma_api_test_{}.db", std::process::id()));
        let _ = std::fs::remove_file(&db_path);
        let db = LibraryDb::open(&db_path).unwrap();
        let td = std::env::temp_dir().join(format!("luma_api_thumbs_{}", std::process::id()));
        let mcp = test_mcp_info();

        // 1. settings.set with boolean value flips mcp_read_only cleanly
        let resp = dispatch_rpc(
            r#"{"jsonrpc":"2.0","id":1,"method":"settings.set","params":{"key":"mcp_read_only","value":true}}"#,
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(resp["result"]["ok"], true);
        assert!(mcp.read_only.load(Ordering::Acquire));

        // 2. tickets.create clamps huge i64 rating safely before i32 cast
        let tresp = dispatch_rpc(
            r#"{"jsonrpc":"2.0","id":2,"method":"tickets.create","params":{"path":"/media/a.mkv","title":"A","rating":999999999999}}"#,
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(tresp["result"]["ok"], true);
        assert_eq!(tresp["result"]["ticket"]["rating"], 5);

        // 3. iptv.import decodes percent-encoded file:// path
        let m3u_file = std::env::temp_dir().join(format!("luma%20test_{}.m3u", std::process::id()));
        let decoded_file =
            std::env::temp_dir().join(format!("luma test_{}.m3u", std::process::id()));
        std::fs::write(
            &decoded_file,
            "#EXTM3U\n#EXTINF:-1 group-title=\"News\",CCTV-1\nhttp://example.com/live/1.m3u8\n",
        )
        .unwrap();
        let file_url = format!("file://{}", m3u_file.to_string_lossy());
        let ireq = json!({
            "jsonrpc": "2.0",
            "id": 3,
            "method": "iptv.import",
            "params": { "source": file_url }
        });
        let iresp = dispatch_rpc(&ireq.to_string(), &db, &td, &mcp).await;
        assert_eq!(iresp["result"]["ok"], true);
        assert_eq!(iresp["result"]["imported"], 1);

        let _ = std::fs::remove_file(&decoded_file);
        drop(db);
        let _ = std::fs::remove_file(&db_path);
        let _ = std::fs::remove_file(format!("{}-wal", db_path.to_string_lossy()));
        let _ = std::fs::remove_file(format!("{}-shm", db_path.to_string_lossy()));
    }

    #[tokio::test]
    async fn api_dialogue_jump_and_scrapbook_roundtrip() {
        let pid = std::process::id();
        let dir = std::env::temp_dir().join(format!("luma_wave2_test_{pid}"));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db_path = dir.join("test.db");
        let td = dir.join("thumbs");
        let db = LibraryDb::open(&db_path).unwrap();
        let mcp = test_mcp_info();

        // Create a dummy film file + sidecar .srt subtitle
        let film = dir.join("InTheMoodForLove.mkv");
        let srt = dir.join("InTheMoodForLove.zh.srt");
        std::fs::write(&film, b"dummy").unwrap();
        std::fs::write(
            &srt,
            "1\n00:12:34,500 --> 00:12:38,000\n如果有多一张船票，你会不会跟我一起走？\n\n2\n00:45:00,000 --> 00:45:03,200\n那些消逝了的岁月，仿佛隔着一块积着灰尘的玻璃。\n",
        )
        .unwrap();

        // 1. Index sidecar subtitle via dialogue.index
        let idx_req = json!({
            "jsonrpc": "2.0",
            "id": 10,
            "method": "dialogue.index",
            "params": { "mediaPath": film.to_string_lossy(), "title": "花样年华", "allowEmbedded": false }
        });
        let idx_resp = dispatch_rpc(&idx_req.to_string(), &db, &td, &mcp).await;
        assert_eq!(idx_resp["result"]["ok"], true);
        assert_eq!(idx_resp["result"]["indexedCues"], 2);

        // 2. Search CJK dialogue phrase (>=3 chars FTS5 trigram AND 2-char LIKE fallback)
        let s1 = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":11,"method":"dialogue.search","params":{"query":"一张船票"}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        let hits1 = s1["result"]["hits"].as_array().unwrap();
        assert_eq!(hits1.len(), 1);
        assert!((hits1[0]["startSec"].as_f64().unwrap() - 754.5).abs() < 0.01);

        let s2 = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":12,"method":"dialogue.search","params":{"query":"灰尘"}})
                .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(s2["result"]["hits"].as_array().unwrap().len(), 1);

        // 3. Frame Scrapbook CRUD roundtrip
        let cap = dispatch_rpc(
            &json!({
                "jsonrpc":"2.0","id":13,"method":"scrapbook.capture",
                "params":{"mediaPath":film.to_string_lossy(),"title":"花样年华","timestampSec":754.5,"subtitleText":"如果有多一张船票"}
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(cap["result"]["ok"], true);
        let fid = cap["result"]["frame"]["id"].as_i64().unwrap();

        let listed = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":14,"method":"scrapbook.list","params":{}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(listed["result"]["frames"].as_array().unwrap().len(), 1);

        let by_ids = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":15,"method":"scrapbook.get_by_ids","params":{"ids":[fid]}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(by_ids["result"]["frames"].as_array().unwrap().len(), 1);

        let del = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":16,"method":"scrapbook.delete","params":{"id":fid}})
                .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(del["result"]["ok"], true);

        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
    }
}
