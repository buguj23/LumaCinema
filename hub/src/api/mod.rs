use crate::db::{
    HistoryCursor, HistoryPageRequest, IptvCursor, IptvListRequest, LibraryDb,
    MAX_LIBRARY_PAGE_LIMIT, MediaCursor, MediaPageRequest, MediaSort, MediaSummary,
};
use crate::scanner;
use crate::vfs;
use serde_json::{Value, json};
use std::io::Read;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::time::Duration;
use tokio::io::{AsyncBufRead, AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::{UnixListener, UnixStream};
use tokio::sync::Semaphore;

const MAX_RPC_LINE_BYTES: usize = 1024 * 1024; // 1 MiB cap per JSON-RPC request
const MAX_RPC_RESPONSE_BYTES: usize = 12 * 1024 * 1024; // 12 MiB cap (headroom under client's 16 MiB)
const MAX_CONCURRENT_RPC_TASKS: usize = 32;
const MAX_HEALTH_RPC_TASKS: usize = 16;
const MAX_SLOW_DIALOGUE_TASKS: usize = 2;
const MAX_INFLIGHT_PER_CONNECTION: usize = 8;
const DEFAULT_MAX_CONCURRENT_CONNECTIONS: usize = 256;
const DEFAULT_CLIENT_IDLE_TIMEOUT_SECS: u64 = 300;
const RPC_WRITE_TIMEOUT: Duration = Duration::from_secs(5);
const MAX_LOCAL_M3U_BYTES: u64 = 16 * 1024 * 1024; // 16 MiB local M3U cap
const MAX_EPG_FEEDS_PER_REFRESH: usize = 16;
const REMOTE_SYNC_DEBOUNCE_WINDOW: Duration = Duration::from_secs(5);
const REMOTE_SYNC_SEEK_DELTA_SEC: f64 = 30.0;
const MAX_REMOTE_SYNC_TRACKED_KEYS: usize = 512;

#[derive(Debug, Clone, Copy)]
struct ScoredColorCandidate {
    distance_sq: f64,
    scan_order: usize,
    id: i64,
}

impl PartialEq for ScoredColorCandidate {
    fn eq(&self, other: &Self) -> bool {
        self.distance_sq.to_bits() == other.distance_sq.to_bits()
            && self.scan_order == other.scan_order
            && self.id == other.id
    }
}

impl Eq for ScoredColorCandidate {}

impl PartialOrd for ScoredColorCandidate {
    fn partial_cmp(&self, other: &Self) -> Option<std::cmp::Ordering> {
        Some(self.cmp(other))
    }
}

impl Ord for ScoredColorCandidate {
    fn cmp(&self, other: &Self) -> std::cmp::Ordering {
        // Max-heap ordering: the worst candidate (largest squared distance, or later
        // scan_order on ties to preserve stable `is_extra ASC, id DESC` tie-breaking)
        // sits at the heap root so we can evict it in O(log K).
        self.distance_sq
            .total_cmp(&other.distance_sq)
            .then_with(|| self.scan_order.cmp(&other.scan_order))
            .then_with(|| self.id.cmp(&other.id))
    }
}

/// Shared top-K Oklab color similarity lookup used by both JSON-RPC `library.similar_color`
/// and MCP `curate_by_color`.
///
/// Parses the seed color to Oklab once, streams narrow `(id, path, accent_color)` tuples from
/// the covering index, tracks at most `limit` winners in a bounded `BinaryHeap` (`O(N log K)`
/// time, `O(K)` memory), and hydrates only the final winning rows by primary key.
pub(crate) fn find_similar_color_media(
    db: &LibraryDb,
    target_path: &str,
    target_hex: &str,
    limit: usize,
) -> rusqlite::Result<Vec<crate::db::MediaItem>> {
    if limit == 0 {
        return Ok(Vec::new());
    }
    let seed_hex = if target_hex.starts_with('#') && target_hex.len() >= 7 {
        target_hex.to_string()
    } else {
        db.get_media_accent_by_path(target_path).unwrap_or_default()
    };
    if !seed_hex.starts_with('#') || seed_hex.len() < 7 {
        return Ok(Vec::new());
    }

    let seed_oklab = scanner::hex_to_oklab_pub(&seed_hex);
    let mut heap: std::collections::BinaryHeap<ScoredColorCandidate> =
        std::collections::BinaryHeap::with_capacity(limit);
    let mut scan_order: usize = 0;

    db.for_each_accent_candidate(|id, path, accent_color| {
        if path == target_path || !accent_color.starts_with('#') || accent_color.len() < 7 {
            return;
        }
        let distance_sq = scanner::subtitles::oklab_distance_sq_from_seed(seed_oklab, accent_color);
        let candidate = ScoredColorCandidate {
            distance_sq,
            scan_order,
            id,
        };
        scan_order += 1;

        if heap.len() < limit {
            heap.push(candidate);
        } else if let Some(mut worst) = heap.peek_mut()
            && candidate < *worst
        {
            *worst = candidate;
        }
    })?;

    let winner_ids: Vec<i64> = heap.into_sorted_vec().into_iter().map(|c| c.id).collect();
    db.hydrate_media_by_ids(&winner_ids)
}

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

async fn refresh_epg_feeds(db: LibraryDb, urls: Vec<String>) -> Value {
    let now_utc = chrono::Utc::now().timestamp();
    let db_prune = db.clone();
    let _ = tokio::task::spawn_blocking(move || db_prune.prune_expired_iptv_epg(now_utc)).await;

    let feeds: Vec<String> = urls.into_iter().take(MAX_EPG_FEEDS_PER_REFRESH).collect();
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

    let mut feeds_succeeded = 0usize;
    let mut programs_stored = 0usize;
    let mut errors: Vec<String> = Vec::new();

    for feed_url in &feeds {
        match crate::providers::iptv::fetch_epg_xml(feed_url).await {
            Ok(xml) => {
                let db_store = db.clone();
                let url_owned = feed_url.clone();
                let parse_and_store = tokio::task::spawn_blocking(move || {
                    let parsed = crate::providers::iptv::parse_xmltv_programs(&xml, now_utc)?;
                    db_store
                        .replace_iptv_epg_programs(&url_owned, &parsed, now_utc)
                        .map_err(|e| format!("EPG 数据库写入失败: {e}"))
                })
                .await;
                match parse_and_store {
                    Ok(Ok(stored)) => {
                        feeds_succeeded += 1;
                        programs_stored += stored;
                    }
                    Ok(Err(e)) => errors.push(e),
                    Err(e) => errors.push(e.to_string()),
                }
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
        "feedsAttempted": feeds.len(),
        "feedsSucceeded": feeds_succeeded,
        "programsStored": programs_stored,
        "errors": errors,
        "error": summary_err
    })
}

fn configured_max_connections() -> usize {
    std::env::var("LUMA_HUB_MAX_CONNS")
        .ok()
        .and_then(|v| v.trim().parse::<usize>().ok())
        .map(|n| n.clamp(4, 1024))
        .unwrap_or(DEFAULT_MAX_CONCURRENT_CONNECTIONS)
}

fn configured_idle_timeout() -> Duration {
    let secs = std::env::var("LUMA_HUB_IDLE_TIMEOUT_SECS")
        .ok()
        .and_then(|v| v.trim().parse::<u64>().ok())
        .map(|n| n.clamp(1, 86_400))
        .unwrap_or(DEFAULT_CLIENT_IDLE_TIMEOUT_SECS);
    Duration::from_secs(secs)
}

#[cfg(target_env = "gnu")]
pub(crate) fn trim_glibc_heap() {
    // SAFETY: glibc's malloc_trim(0) is thread-safe and returns freed top-level arena pages to the OS.
    unsafe {
        unsafe extern "C" {
            fn malloc_trim(pad: usize) -> libc::c_int;
        }
        let _ = malloc_trim(0);
    }
}

#[cfg(not(target_env = "gnu"))]
pub(crate) fn trim_glibc_heap() {}

#[cfg(test)]
static IDLE_RECLAIM_COUNT: AtomicUsize = AtomicUsize::new(0);

#[cfg(test)]
fn idle_reclaim_count() -> usize {
    IDLE_RECLAIM_COUNT.load(Ordering::Acquire)
}

/// Reclaims idle SQLite page caches across uncontended connections and trims freed glibc heap pages.
pub(crate) fn reclaim_idle_memory(db: &LibraryDb) -> usize {
    let shrunk = db.shrink_memory();
    trim_glibc_heap();
    #[cfg(test)]
    IDLE_RECLAIM_COUNT.fetch_add(1, Ordering::Release);
    shrunk
}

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

async fn bind_private_unix_socket(sock_path: &Path) -> std::io::Result<UnixListener> {
    if let Some(parent) = sock_path.parent()
        && !parent.as_os_str().is_empty()
    {
        #[cfg(unix)]
        {
            use std::os::unix::fs::{DirBuilderExt, MetadataExt, PermissionsExt};
            if !parent.exists() {
                std::fs::DirBuilder::new()
                    .recursive(true)
                    .mode(0o700)
                    .create(parent)?;
            }
            let pmeta = std::fs::symlink_metadata(parent)?;
            if pmeta.file_type().is_symlink() || !pmeta.is_dir() {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::PermissionDenied,
                    format!(
                        "Refusing to bind Unix RPC socket under symlink or non-directory {}",
                        parent.display()
                    ),
                ));
            }
            let my_uid = std::fs::metadata("/proc/self")
                .map(|m| m.uid())
                .unwrap_or_else(|_| unsafe { libc::geteuid() });
            if pmeta.uid() != my_uid {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::PermissionDenied,
                    format!(
                        "Refusing to bind Unix RPC socket in directory not owned by current user: {}",
                        parent.display()
                    ),
                ));
            }
            std::fs::set_permissions(parent, std::fs::Permissions::from_mode(0o700))?;
            let verified_mode = std::fs::symlink_metadata(parent)?.mode() & 0o777;
            if verified_mode != 0o700 {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::PermissionDenied,
                    format!(
                        "Failed to enforce 0700 permissions on Unix socket directory {} (mode {:o})",
                        parent.display(),
                        verified_mode
                    ),
                ));
            }
        }
        #[cfg(not(unix))]
        {
            std::fs::create_dir_all(parent)?;
        }
    }

    // Refuse to clobber a live running luma-hub instance!
    if let Ok(existing) = std::fs::symlink_metadata(sock_path) {
        if existing.file_type().is_symlink() {
            return Err(std::io::Error::new(
                std::io::ErrorKind::PermissionDenied,
                format!(
                    "Refusing to unlink symlink at Unix RPC socket path {}",
                    sock_path.display()
                ),
            ));
        }
        if UnixStream::connect(sock_path).await.is_ok() {
            return Err(std::io::Error::new(
                std::io::ErrorKind::AddrInUse,
                format!("luma-hub is already running on {}", sock_path.display()),
            ));
        }
        std::fs::remove_file(sock_path)?;
    }

    let listener = UnixListener::bind(sock_path)?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        if let Err(err) =
            std::fs::set_permissions(sock_path, std::fs::Permissions::from_mode(0o600))
        {
            drop(listener);
            let _ = std::fs::remove_file(sock_path);
            return Err(err);
        }
    }
    Ok(listener)
}

pub async fn run_unix_rpc_server(
    sock_path: PathBuf,
    db: LibraryDb,
    thumb_dir: PathBuf,
    mcp_info: McpRuntimeInfo,
) -> std::io::Result<()> {
    let listener = bind_private_unix_socket(&sock_path).await?;
    eprintln!(
        "[luma-hub] Unix JSON-RPC listening on {}",
        sock_path.display()
    );
    crate::sandbox::sd_notify_ready();

    let max_conns = configured_max_connections();
    let idle_timeout = configured_idle_timeout();
    let conn_cap_sem = Arc::new(Semaphore::new(max_conns));
    let active_conns = Arc::new(AtomicUsize::new(0));
    let rpc_sem = Arc::new(Semaphore::new(MAX_CONCURRENT_RPC_TASKS));
    let health_sem = Arc::new(Semaphore::new(MAX_HEALTH_RPC_TASKS));
    let slow_dialogue_sem = Arc::new(Semaphore::new(MAX_SLOW_DIALOGUE_TASKS));
    loop {
        let (stream, _) = match listener.accept().await {
            Ok(pair) => pair,
            Err(e) => {
                eprintln!("[luma-hub] Transient Unix RPC accept error: {e}");
                tokio::time::sleep(Duration::from_millis(50)).await;
                continue;
            }
        };
        // Global connection admission cap (P2-06): immediately reject excess connections
        // without queuing unbounded FDs or spawning tasks!
        let Ok(conn_permit) = conn_cap_sem.clone().try_acquire_owned() else {
            drop(stream);
            continue;
        };
        active_conns.fetch_add(1, Ordering::Relaxed);

        let db_clone = db.clone();
        let db_reclaim = db.clone();
        let td_clone = thumb_dir.clone();
        let mcp_clone = mcp_info.clone();
        let sem_clone = rpc_sem.clone();
        let health_clone = health_sem.clone();
        let slow_clone = slow_dialogue_sem.clone();
        let active_clone = active_conns.clone();
        tokio::spawn(async move {
            let _ = handle_client(
                stream,
                db_clone,
                td_clone,
                mcp_clone,
                sem_clone,
                health_clone,
                slow_clone,
                idle_timeout,
            )
            .await;
            drop(conn_permit);
            let rem = active_clone
                .fetch_sub(1, Ordering::AcqRel)
                .saturating_sub(1);
            // Reclaim idle SQLite page caches and glibc heap pages once all clients drain.
            if rem == 0 {
                let _ = tokio::task::spawn_blocking(move || {
                    reclaim_idle_memory(&db_reclaim);
                })
                .await;
            }
        });
    }
}

fn is_health_fast_lane_method(method: &str) -> bool {
    matches!(method, "hub.ping" | "library.thumb_status" | "hub.mcp_info")
}

fn is_slow_dialogue_request(method: &str, params: &Value) -> bool {
    if method != "dialogue.search" {
        return false;
    }
    let q = params
        .get("query")
        .and_then(Value::as_str)
        .unwrap_or("")
        .trim();
    q.chars().count() < 3 && !q.is_ascii()
}

fn should_offload_json_serialize(method: &str) -> bool {
    matches!(
        method,
        "library.list"
            | "history.list"
            | "favorites.list"
            | "iptv.list"
            | "tickets.list"
            | "scrapbook.list"
            | "dialogue.search"
            | "library.similar_color"
    )
}

async fn serialize_rpc_response_bounded(resp: Value, offload: bool) -> String {
    let id = resp.get("id").cloned().unwrap_or(Value::Null);
    let serialized = if offload {
        tokio::task::spawn_blocking(move || serde_json::to_string(&resp))
            .await
            .ok()
            .and_then(Result::ok)
    } else {
        serde_json::to_string(&resp).ok()
    };
    let mut out = serialized.unwrap_or_else(|| "{}".into());
    if out.len() + 1 > MAX_RPC_RESPONSE_BYTES {
        let err = json!({
            "jsonrpc": "2.0",
            "id": id,
            "error": {
                "code": -32001,
                "message": "Response exceeds 12 MiB protocol limit; reduce limit or enable summary"
            }
        });
        out = serde_json::to_string(&err).unwrap_or_else(|_| "{}".into());
    }
    out.push('\n');
    out
}

#[allow(clippy::too_many_arguments)]
async fn handle_client(
    stream: UnixStream,
    db: LibraryDb,
    thumb_dir: PathBuf,
    mcp_info: McpRuntimeInfo,
    rpc_sem: Arc<Semaphore>,
    health_sem: Arc<Semaphore>,
    slow_dialogue_sem: Arc<Semaphore>,
    idle_timeout: Duration,
) -> std::io::Result<()> {
    let (read_half, write_half) = stream.into_split();
    let writer = Arc::new(tokio::sync::Mutex::new(write_half));
    let conn_sem = Arc::new(Semaphore::new(MAX_INFLIGHT_PER_CONNECTION));
    let mut reader = BufReader::new(read_half);

    // Concurrent multiplexed JSON-RPC over a single persistent Unix socket:
    // - Health checks (hub.ping / thumb_status / mcp_info) run on an isolated fast-lane
    //   semaphore and never queue behind slow DB/network work.
    // - Normal RPCs acquire per-connection `conn_sem` FIRST, then acquire global `rpc_sem`
    //   INSIDE the spawned task — eliminating cross-lock global-permit starvation when a
    //   client pipelines > 8 requests (P1-03).
    // - Slow 2-char CJK dialogue LIKE searches use a dedicated 2-permit semaphore separate
    //   from the 32 general RPC slots.
    // - Idle connections are closed automatically after `idle_timeout` (P2-06).
    loop {
        let next_line = match tokio::time::timeout(
            idle_timeout,
            read_rpc_line_bounded(&mut reader, MAX_RPC_LINE_BYTES),
        )
        .await
        {
            Ok(res) => res?,
            Err(_) => break,
        };
        let Some(line_res) = next_line else {
            break;
        };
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

        let req_val: Value = match serde_json::from_str(&trimmed) {
            Ok(v) => v,
            Err(_) => {
                let err = json!({
                    "jsonrpc": "2.0",
                    "id": null,
                    "error": { "code": -32700, "message": "Invalid JSON" }
                });
                let mut out = serde_json::to_string(&err).unwrap_or_default();
                out.push('\n');
                let mut guard = writer.lock().await;
                let _ = guard.write_all(out.as_bytes()).await;
                let _ = guard.flush().await;
                continue;
            }
        };
        let method = req_val
            .get("method")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let params = req_val.get("params").cloned().unwrap_or_else(|| json!({}));

        if is_health_fast_lane_method(&method) {
            let Ok(h_permit) = health_sem.clone().acquire_owned().await else {
                break;
            };
            let db_c = db.clone();
            let td_c = thumb_dir.clone();
            let mcp_c = mcp_info.clone();
            let w_c = writer.clone();
            tokio::spawn(async move {
                let resp = dispatch_rpc_value(req_val, &db_c, &td_c, &mcp_c).await;
                drop(h_permit);
                let out = serialize_rpc_response_bounded(resp, false).await;
                let write_fut = async {
                    let mut guard = w_c.lock().await;
                    guard.write_all(out.as_bytes()).await?;
                    guard.flush().await
                };
                let _ = tokio::time::timeout(RPC_WRITE_TIMEOUT, write_fut).await;
            });
            continue;
        }

        // Acquire per-connection concurrency cap FIRST so a pipelining client never holds
        // a global permit while blocked on its own connection cap.
        let Ok(conn_permit) = conn_sem.clone().acquire_owned().await else {
            break;
        };
        let is_slow_dialogue = is_slow_dialogue_request(&method, &params);
        let offload_ser = should_offload_json_serialize(&method);
        let db_c = db.clone();
        let td_c = thumb_dir.clone();
        let mcp_c = mcp_info.clone();
        let w_c = writer.clone();
        let sem_for_task = if is_slow_dialogue {
            slow_dialogue_sem.clone()
        } else {
            rpc_sem.clone()
        };
        tokio::spawn(async move {
            let Ok(permit) = sem_for_task.acquire_owned().await else {
                drop(conn_permit);
                return;
            };
            // Bound only query execution with the global permit; release it BEFORE serializing
            // and writing the response so a slow/non-reading client never starves other clients.
            let resp = dispatch_rpc_value(req_val, &db_c, &td_c, &mcp_c).await;
            drop(permit);
            let out = serialize_rpc_response_bounded(resp, offload_ser).await;
            let write_fut = async {
                let mut guard = w_c.lock().await;
                guard.write_all(out.as_bytes()).await?;
                guard.flush().await
            };
            let _ = tokio::time::timeout(RPC_WRITE_TIMEOUT, write_fut).await;
            drop(conn_permit);
        });
    }
    Ok(())
}

#[cfg(test)]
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
    dispatch_rpc_value(req, db, thumb_dir, mcp_info).await
}

async fn dispatch_rpc_value(
    req: Value,
    db: &LibraryDb,
    thumb_dir: &Path,
    mcp_info: &McpRuntimeInfo,
) -> Value {
    let id = req.get("id").cloned().unwrap_or(Value::Null);
    let method = req.get("method").and_then(Value::as_str).unwrap_or("");
    let params = req.get("params").cloned().unwrap_or_else(|| json!({}));

    let result = match method {
        "hub.ping" => {
            let count = db.item_count_fast();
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
        "hub.memory_stats" => {
            let (memory_budget, agg) =
                if let Some(proxy) = crate::media_io::stream_proxy::try_shared_stream_proxy() {
                    let budget = proxy.memory_budget();
                    let agg = proxy.aggregate_stats().await;
                    (budget, agg)
                } else {
                    let budget = tokio::task::spawn_blocking(
                        crate::media_io::memory_budget::CacheMemoryBudget::probe,
                    )
                    .await
                    .unwrap_or_else(|_| crate::media_io::memory_budget::CacheMemoryBudget::probe());
                    let agg = crate::media_io::stream_proxy::ProxyAggregateStats {
                        aggregate_cache_budget_bytes: budget.cache_bytes,
                        ..Default::default()
                    };
                    (budget, agg)
                };
            let img = crate::scanner::imgdecode::image_decode_memory_stats();
            let rss_bytes = crate::media_io::memory_budget::process_rss_bytes();
            json!({
                "ok": true,
                "cgroupLimitBytes": memory_budget.cgroup_limit_bytes,
                "cgroupHeadroomBytesAtStart": memory_budget.cgroup_headroom_bytes,
                "hostAvailableBytesAtStart": memory_budget.host_available_bytes,
                "aggregateCacheBudgetBytes": agg.aggregate_cache_budget_bytes,
                "reservedCacheBytes": agg.reserved_cache_bytes,
                "cachedBytes": agg.cached_bytes,
                "consumerPinnedBytes": agg.consumer_pinned_bytes,
                "evictedPinnedBytes": agg.evicted_pinned_bytes,
                "retainedCacheBytes": agg.retained_bytes,
                "activeStreams": agg.active_streams,
                "activeLeases": agg.active_leases,
                "activeRequestLeases": agg.active_request_leases,
                "activeSliceLeases": agg.active_slice_leases,
                "pendingFetches": agg.pending_fetches,
                "imageDecodeBudgetBytes": img.budget_bytes,
                "imageDecodeInFlightBytes": img.in_flight_bytes,
                "imageDecodePeakBytes": img.peak_bytes,
                "imageDecodeActiveOps": img.active_decodes,
                "imageDecodeRejectedCount": img.rejected_count,
                "processRssBytes": rss_bytes
            })
        }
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
            let allow_plaintext_fallback = params
                .get("allowPlaintextFallback")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let db_c = db.clone();
            let add_res = tokio::task::spawn_blocking(move || {
                db_c.add_source_ex(
                    &name,
                    &protocol,
                    &url,
                    &username,
                    &secret,
                    allow_plaintext_fallback,
                )
            })
            .await;
            match add_res {
                Ok(Ok(outcome)) => {
                    let sid = outcome.id;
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
                        let warning = if !online {
                            format!("源已保存但当前无法连接（{msg}）")
                        } else {
                            String::new()
                        };
                        json!({
                            "ok": true,
                            "saved": true,
                            "probeOk": online,
                            "id": sid,
                            "online": online,
                            "message": msg,
                            "warning": warning,
                            "secretStorage": outcome.secret_storage,
                            "keyringWarning": outcome.keyring_warning.unwrap_or_default()
                        })
                    } else {
                        json!({
                            "ok": true,
                            "saved": true,
                            "probeOk": false,
                            "id": sid,
                            "online": false,
                            "warning": "",
                            "secretStorage": outcome.secret_storage,
                            "keyringWarning": outcome.keyring_warning.unwrap_or_default()
                        })
                    }
                }
                Ok(Err(e)) => json!({ "ok": false, "saved": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "saved": false, "error": e.to_string() }),
            }
        }
        "sources.test" => {
            let sid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.get_source(sid)).await {
                Ok(Ok(src)) => match vfs::test_source(&src).await {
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
                },
                Ok(Err(rusqlite::Error::QueryReturnedNoRows)) => {
                    json!({ "ok": false, "error": "Source not found" })
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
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
            match tokio::task::spawn_blocking(move || db_c.get_source(sid)).await {
                Ok(Ok(src)) => match vfs::browse_source(&src, &subpath).await {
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
                },
                Ok(Err(rusqlite::Error::QueryReturnedNoRows)) => {
                    json!({ "ok": false, "error": "Source not found", "entries": [] })
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "entries": [] }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "entries": [] }),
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
            match tokio::task::spawn_blocking(move || db_c.list_sources()).await {
                Ok(Ok(sources)) => json!({ "ok": true, "sources": sources }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "sources": [] }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "sources": [] }),
            }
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
        "sources.resolve_stream" => {
            let path = params
                .get("path")
                .or_else(|| params.get("url"))
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let source_id = params.get("sourceId").and_then(Value::as_i64).unwrap_or(0);
            let prefer_proxy = params
                .get("preferProxy")
                .and_then(Value::as_bool)
                .unwrap_or(true);
            let live_hint = params
                .get("liveStream")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let audio_hint = params
                .get("isAudio")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let require_proxy = params
                .get("requireProxy")
                .or_else(|| params.get("strictConfinement"))
                .and_then(Value::as_bool)
                .unwrap_or(false);

            let db_c = db.clone();
            let path_for_hdrs = path.clone();
            let (resolved_sid, headers) = tokio::task::spawn_blocking(move || {
                db_c.resolve_headers_for_url(&path_for_hdrs, source_id)
            })
            .await
            .unwrap_or((source_id, Vec::new()));

            match vfs::resolve_playback_stream_with_policy(
                &path,
                resolved_sid,
                headers,
                prefer_proxy,
                live_hint,
                audio_hint,
                require_proxy,
            )
            .await
            {
                Ok(handle) => json!({
                    "ok": true,
                    "sourceId": handle.source_id,
                    "playUrl": handle.play_url,
                    "httpHeaders": handle.http_headers,
                    "redactedHeaders": handle.redacted_headers,
                    "credentialsRedacted": handle.credentials_redacted,
                    "proxied": handle.proxied,
                    "confinementMode": handle.confinement_mode,
                    "confinementReason": handle.confinement_reason,
                    "streamKind": handle.stream_kind,
                    "cacheProfile": handle.cache_profile,
                    "contentType": handle.content_type,
                    "totalSize": handle.total_size,
                    "supportsRanges": handle.supports_ranges,
                    "proxyToken": handle.proxy_token
                }),
                Err(e) => json!({
                    "ok": false,
                    "confinementMode": e.confinement_mode,
                    "confinementReason": e.confinement_reason,
                    "error": e.message
                }),
            }
        }
        "sources.release_stream" => {
            let token = params
                .get("proxyToken")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            if token.is_empty() {
                json!({ "ok": false, "released": false, "error": "Missing proxyToken" })
            } else {
                match crate::media_io::stream_proxy::shared_stream_proxy().await {
                    Ok(proxy) => {
                        let released = proxy.unregister(&token).await;
                        if released {
                            let db_reclaim = db.clone();
                            let _ = tokio::task::spawn_blocking(move || {
                                reclaim_idle_memory(&db_reclaim);
                            })
                            .await;
                        }
                        json!({ "ok": true, "released": released })
                    }
                    Err(e) => json!({ "ok": false, "released": false, "error": e }),
                }
            }
        }
        "sources.proxy_stats" => {
            let token = params
                .get("proxyToken")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            match crate::media_io::stream_proxy::shared_stream_proxy().await {
                Ok(proxy) => {
                    let agg = proxy.aggregate_stats().await;
                    let memory_budget = proxy.memory_budget();
                    let img = crate::scanner::imgdecode::image_decode_memory_stats();
                    if !token.is_empty()
                        && let Some((profile, st)) = proxy.stream_stats(&token).await
                    {
                        json!({
                            "ok": true,
                            "activeStreams": agg.active_streams,
                            "activeLeases": agg.active_leases,
                            "activeRequestLeases": agg.active_request_leases,
                            "activeSliceLeases": st.active_slice_leases,
                            "aggregateSliceLeases": agg.active_slice_leases,
                            "pendingFetches": agg.pending_fetches,
                            "reservedCacheBytes": agg.reserved_cache_bytes,
                            "proxyCacheBudgetBytes": agg.aggregate_cache_budget_bytes,
                            "aggregateCacheBudgetBytes": agg.aggregate_cache_budget_bytes,
                            "cgroupLimitBytes": memory_budget.cgroup_limit_bytes,
                            "hostAvailableBytesAtStart": memory_budget.host_available_bytes,
                            "cgroupHeadroomBytesAtStart": memory_budget.cgroup_headroom_bytes,
                            "imageDecodeBudgetBytes": img.budget_bytes,
                            "imageDecodeInFlightBytes": img.in_flight_bytes,
                            "cacheProfile": profile,
                            "cacheHits": st.cache_hits,
                            "cacheMisses": st.cache_misses,
                            "dedupedWaits": st.deduped_waits,
                            "upstreamFetches": st.upstream_fetches,
                            "cancelledPrefetches": st.cancelled_prefetches,
                            "cachedBytes": st.cached_bytes,
                            "aggregateCachedBytes": agg.cached_bytes,
                            "consumerPinnedBytes": st.consumer_pinned_bytes,
                            "aggregateConsumerPinnedBytes": agg.consumer_pinned_bytes,
                            "evictedPinnedBytes": st.evicted_pinned_bytes,
                            "retainedCacheBytes": st.retained_bytes,
                            "cachedChunks": st.cached_chunks,
                            "cacheBudgetBytes": st.cache_budget_bytes,
                            "inflightChunks": st.inflight_chunks,
                            "audioPreloaded": st.audio_preloaded
                        })
                    } else {
                        json!({
                            "ok": true,
                            "activeStreams": agg.active_streams,
                            "activeLeases": agg.active_leases,
                            "activeRequestLeases": agg.active_request_leases,
                            "activeSliceLeases": agg.active_slice_leases,
                            "pendingFetches": agg.pending_fetches,
                            "reservedCacheBytes": agg.reserved_cache_bytes,
                            "proxyCacheBudgetBytes": agg.aggregate_cache_budget_bytes,
                            "aggregateCacheBudgetBytes": agg.aggregate_cache_budget_bytes,
                            "cachedBytes": agg.cached_bytes,
                            "consumerPinnedBytes": agg.consumer_pinned_bytes,
                            "evictedPinnedBytes": agg.evicted_pinned_bytes,
                            "retainedCacheBytes": agg.retained_bytes,
                            "cgroupLimitBytes": memory_budget.cgroup_limit_bytes,
                            "hostAvailableBytesAtStart": memory_budget.host_available_bytes,
                            "cgroupHeadroomBytesAtStart": memory_budget.cgroup_headroom_bytes,
                            "imageDecodeBudgetBytes": img.budget_bytes,
                            "imageDecodeInFlightBytes": img.in_flight_bytes
                        })
                    }
                }
                Err(e) => json!({ "ok": false, "error": e }),
            }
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
        "settings.get" => {
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                let settings = db_c.try_get_all_settings()?;
                let migration = db_c.config_migration_info()?;
                Ok::<_, rusqlite::Error>((settings, migration))
            })
            .await
            {
                Ok(Ok((settings, migration))) => {
                    json!({
                        "ok": true,
                        "schemaVersion": crate::config::SCHEMA_VERSION,
                        "settings": settings,
                        "migration": migration
                    })
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "settings": {} }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "settings": {} }),
            }
        }
        "settings.schema" => crate::config::schema(),
        "settings.export" => {
            let include_defaults = params
                .get("includeDefaults")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                let settings = db_c.try_get_all_settings()?;
                let migration = db_c.config_migration_info()?;
                Ok::<_, rusqlite::Error>((settings, migration))
            })
            .await
            {
                Ok(Ok((settings, migration))) => {
                    crate::config::build_export_document(&settings, &migration, include_defaults)
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "settings.import" => {
            let requested_dry_run = params
                .get("dryRun")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            match crate::config::compile_import(&params) {
                Err(failure) => json!({
                    "ok": false,
                    "dryRun": requested_dry_run,
                    "applied": false,
                    "rolledBack": false,
                    "schemaVersion": crate::config::SCHEMA_VERSION,
                    "error": failure.message,
                    "fieldErrors": failure.field_errors
                }),
                Ok(compiled) => {
                    let count = compiled.entries.len();
                    let mode_str = compiled.mode.as_str();
                    if compiled.dry_run {
                        json!({
                            "ok": true,
                            "dryRun": true,
                            "applied": false,
                            "schemaVersion": compiled.schema_version,
                            "migrated": compiled.migrated,
                            "migratedFrom": compiled.migrated_from,
                            "migrationsApplied": compiled.migrations_applied,
                            "mode": mode_str,
                            "validatedCount": count,
                            "normalizedSettings": compiled.normalized_settings,
                            "fieldErrors": []
                        })
                    } else {
                        let read_only = compiled
                            .entries
                            .iter()
                            .find(|(key, _)| key == "mcp_read_only")
                            .map(|(_, value)| value == "1");
                        let clear_existing = compiled.mode == crate::config::ImportMode::Replace;
                        let entries = compiled.entries;
                        let db_c = db.clone();
                        match tokio::task::spawn_blocking(move || {
                            db_c.replace_all_settings(&entries, clear_existing)
                        })
                        .await
                        {
                            Ok(Ok(())) => {
                                if clear_existing {
                                    mcp_info
                                        .read_only
                                        .store(read_only.unwrap_or(false), Ordering::Release);
                                } else if let Some(ro) = read_only {
                                    mcp_info.read_only.store(ro, Ordering::Release);
                                }
                                json!({
                                    "ok": true,
                                    "dryRun": false,
                                    "applied": true,
                                    "schemaVersion": compiled.schema_version,
                                    "migrated": compiled.migrated,
                                    "migratedFrom": compiled.migrated_from,
                                    "migrationsApplied": compiled.migrations_applied,
                                    "mode": mode_str,
                                    "appliedCount": count,
                                    "normalizedSettings": compiled.normalized_settings,
                                    "fieldErrors": []
                                })
                            }
                            Ok(Err(error)) => json!({
                                "ok": false,
                                "dryRun": false,
                                "applied": false,
                                "rolledBack": true,
                                "schemaVersion": compiled.schema_version,
                                "error": error.to_string(),
                                "fieldErrors": []
                            }),
                            Err(error) => json!({
                                "ok": false,
                                "dryRun": false,
                                "applied": false,
                                "rolledBack": true,
                                "schemaVersion": compiled.schema_version,
                                "error": error.to_string(),
                                "fieldErrors": []
                            }),
                        }
                    }
                }
            }
        }
        "settings.apply" | "settings.apply_profile" => {
            match crate::config::compile_update_detailed(
                &params,
                method == "settings.apply_profile",
            ) {
                Ok(compiled) => {
                    let applied_count = compiled.entries.len();
                    let profile = compiled.profile;
                    let values = compiled.entries;
                    let read_only = values
                        .iter()
                        .find(|(key, _)| key == "mcp_read_only")
                        .map(|(_, value)| value == "1");
                    let db_c = db.clone();
                    match tokio::task::spawn_blocking(move || db_c.apply_settings(&values)).await {
                        Ok(Ok(())) => {
                            if let Some(read_only) = read_only {
                                mcp_info.read_only.store(read_only, Ordering::Release);
                            }
                            let mut resp = json!({
                                "ok": true,
                                "schemaVersion": crate::config::SCHEMA_VERSION,
                                "appliedCount": applied_count,
                                "fieldErrors": []
                            });
                            if let Some(p) = profile {
                                resp["profile"] = json!(p);
                            }
                            resp
                        }
                        Ok(Err(error)) => json!({
                            "ok": false,
                            "rolledBack": true,
                            "error": error.to_string(),
                            "fieldErrors": []
                        }),
                        Err(error) => json!({
                            "ok": false,
                            "rolledBack": true,
                            "error": error.to_string(),
                            "fieldErrors": []
                        }),
                    }
                }
                Err(failure) => json!({
                    "ok": false,
                    "error": failure.message,
                    "fieldErrors": failure.field_errors
                }),
            }
        }
        "settings.set" => {
            let key = params
                .get("key")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            match crate::config::normalize_setting_detailed(
                &key,
                params.get("value").unwrap_or(&Value::Null),
                false,
                false,
            ) {
                Err(err) => json!({
                    "ok": false,
                    "error": err.message,
                    "fieldErrors": [err]
                }),
                Ok((value, _)) => {
                    let db_c = db.clone();
                    let key_c = key.clone();
                    let val_c = value.clone();
                    match tokio::task::spawn_blocking(move || db_c.set_setting(&key_c, &val_c))
                        .await
                    {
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
        }
        "extensions.list" => {
            let ext_root = crate::config::resolve_extensions_root(thumb_dir);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                let statuses = db_c.list_extension_statuses().unwrap_or_default();
                let report = crate::config::list_shader_extensions_in_root(&ext_root, &statuses);
                (report, statuses)
            })
            .await
            {
                Ok((report, statuses)) => {
                    let mut recorded: Vec<_> = statuses.into_values().collect();
                    recorded.sort_by(|a, b| a.id.cmp(&b.id));
                    json!({
                        "ok": true,
                        "extensionsDir": report.extensions_dir,
                        "extensions": report.extensions,
                        "invalidManifests": report.invalid_manifests,
                        "recordedStatuses": recorded
                    })
                }
                Err(e) => json!({ "ok": false, "error": e.to_string(), "extensions": [] }),
            }
        }
        "extensions.validate" => {
            let ext_root = crate::config::resolve_extensions_root(thumb_dir);
            let manifest_opt = params
                .get("manifest")
                .or_else(|| params.get("manifestPath"))
                .or_else(|| params.get("path"))
                .and_then(Value::as_str)
                .map(|s| s.trim().to_string())
                .filter(|s| !s.is_empty());
            let id_opt = params
                .get("id")
                .and_then(Value::as_str)
                .map(|s| s.trim().to_string())
                .filter(|s| !s.is_empty());
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                let target_spec = if let Some(m) = manifest_opt {
                    m
                } else if let Some(ext_id) = id_opt {
                    if !crate::config::is_safe_extension_id(&ext_id) {
                        return Err(crate::config::ExtensionValidationError {
                            code: "invalid_id".into(),
                            message: "Invalid shader extension id".into(),
                            manifest_file: ext_id,
                            field_errors: vec![crate::config::FieldError {
                                key: "id".into(),
                                code: "invalid_id".into(),
                                message: "Extension id must match ^[a-z0-9][a-z0-9._-]{0,63}$"
                                    .into(),
                                expected: None,
                            }],
                        });
                    }
                    let direct = format!("{ext_id}.json");
                    if ext_root.join(&direct).exists() {
                        direct
                    } else {
                        let report = crate::config::list_shader_extensions_in_root(
                            &ext_root,
                            &std::collections::HashMap::new(),
                        );
                        if let Some(found) = report
                            .extensions
                            .into_iter()
                            .find(|e| e.extension.id == ext_id)
                        {
                            found.extension.manifest_file
                        } else {
                            direct
                        }
                    }
                } else {
                    return Err(crate::config::ExtensionValidationError {
                        code: "missing_field".into(),
                        message: "Missing 'manifest' or 'id' parameter".into(),
                        manifest_file: String::new(),
                        field_errors: vec![crate::config::FieldError {
                            key: "manifest".into(),
                            code: "missing_field".into(),
                            message: "Provide 'manifest' filename or 'id'".into(),
                            expected: None,
                        }],
                    });
                };
                let validated =
                    crate::config::validate_shader_extension_in_root(&ext_root, &target_spec)?;
                let status = db_c.get_extension_status(&validated.id).ok().flatten();
                Ok((validated, status))
            })
            .await
            {
                Ok(Ok((ext, status_rec))) => json!({
                    "ok": true,
                    "valid": true,
                    "extension": ext,
                    "status": status_rec.as_ref().map(|r| r.status.as_str()).unwrap_or("validated"),
                    "statusReason": status_rec.as_ref().map(|r| r.reason.as_str()).unwrap_or(""),
                    "compileLog": status_rec.as_ref().map(|r| r.compile_log.as_str()).unwrap_or(""),
                    "fieldErrors": []
                }),
                Ok(Err(err)) => json!({
                    "ok": false,
                    "valid": false,
                    "code": err.code,
                    "error": err.message,
                    "manifestFile": err.manifest_file,
                    "fieldErrors": err.field_errors
                }),
                Err(e) => json!({ "ok": false, "valid": false, "error": e.to_string() }),
            }
        }
        "extensions.remove" => {
            let ext_root = crate::config::resolve_extensions_root(thumb_dir);
            let ext_id = params
                .get("id")
                .and_then(Value::as_str)
                .map(|s| s.trim().to_string());
            let manifest = params
                .get("manifest")
                .or_else(|| params.get("manifestPath"))
                .or_else(|| params.get("path"))
                .and_then(Value::as_str)
                .map(|s| s.trim().to_string());
            let remove_shaders = params
                .get("removeShaders")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                let report = crate::config::remove_shader_extension_in_root(
                    &ext_root,
                    ext_id.as_deref(),
                    manifest.as_deref(),
                    remove_shaders,
                )?;
                if !report.id.is_empty() {
                    let rec = crate::config::ExtensionStatusRecord {
                        id: report.id.clone(),
                        manifest_file: report.removed_manifest.clone(),
                        status: "removed".into(),
                        reason: "Removed via extensions.remove".into(),
                        compile_log: String::new(),
                        shader_file: String::new(),
                        updated_at: chrono::Utc::now().to_rfc3339(),
                    };
                    let _ = db_c.upsert_extension_status(&rec);
                }
                Ok::<_, crate::config::ExtensionValidationError>(report)
            })
            .await
            {
                Ok(Ok(report)) => json!({
                    "ok": true,
                    "removed": true,
                    "id": report.id,
                    "removedManifest": report.removed_manifest,
                    "removedShaders": report.removed_shaders,
                    "retainedSharedShaders": report.retained_shared_shaders
                }),
                Ok(Err(err)) => json!({
                    "ok": false,
                    "removed": false,
                    "code": err.code,
                    "error": err.message,
                    "manifestFile": err.manifest_file,
                    "fieldErrors": err.field_errors
                }),
                Err(e) => json!({ "ok": false, "removed": false, "error": e.to_string() }),
            }
        }
        "extensions.record_status" => {
            match crate::config::validate_extension_status_update(&params) {
                Err(failure) => json!({
                    "ok": false,
                    "error": failure.message,
                    "fieldErrors": failure.field_errors
                }),
                Ok(record) => {
                    let db_c = db.clone();
                    let rec_clone = record.clone();
                    match tokio::task::spawn_blocking(move || {
                        db_c.upsert_extension_status(&rec_clone)
                    })
                    .await
                    {
                        Ok(Ok(())) => json!({
                            "ok": true,
                            "id": record.id,
                            "manifestFile": record.manifest_file,
                            "status": record.status,
                            "reason": record.reason,
                            "compileLog": record.compile_log,
                            "shaderFile": record.shader_file,
                            "updatedAt": record.updated_at
                        }),
                        Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                        Err(e) => json!({ "ok": false, "error": e.to_string() }),
                    }
                }
            }
        }
        "cache.stats" => {
            let td_c = thumb_dir.to_path_buf();
            match tokio::task::spawn_blocking(move || compute_cache_stats(&td_c)).await {
                Ok(stats) => stats,
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "cache.clear" => {
            let scope = params
                .get("scope")
                .and_then(Value::as_str)
                .unwrap_or("all")
                .trim()
                .to_ascii_lowercase();
            let td_c = thumb_dir.to_path_buf();
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || clear_cache_scope(&td_c, &db_c, &scope)).await
            {
                Ok(Ok((freed_bytes, removed_files, norm_scope))) => json!({
                    "ok": true,
                    "scope": norm_scope,
                    "freedBytes": freed_bytes,
                    "removedFiles": removed_files
                }),
                Ok(Err(msg)) => json!({ "ok": false, "error": msg, "freedBytes": 0 }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "freedBytes": 0 }),
            }
        }
        "subtitles.config_get" => {
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                let (configured, storage) = db_c
                    .provider_secret_status(crate::providers::subtitles::OPENSUBTITLES_SECRET_KEY);
                let base_url = db_c
                    .get_setting(crate::providers::subtitles::OPENSUBTITLES_BASE_URL_SETTING)
                    .filter(|s| !s.trim().is_empty())
                    .unwrap_or_else(|| {
                        crate::providers::subtitles::DEFAULT_OPENSUBTITLES_BASE_URL.to_string()
                    });
                (configured, storage, base_url)
            })
            .await
            {
                Ok((configured, storage, base_url)) => json!({
                    "ok": true,
                    "publicProvider": "opensubtitles",
                    "apiKeyConfigured": configured,
                    "secretStorage": storage,
                    "baseUrl": base_url
                }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "subtitles.config_set" => {
            let api_key = params
                .get("apiKey")
                .and_then(Value::as_str)
                .map(str::to_string);
            let base_url = params
                .get("baseUrl")
                .and_then(Value::as_str)
                .map(|s| s.trim().to_string());
            if let Some(ref url_str) = base_url
                && !url_str.is_empty()
                && !url_str.starts_with("http://")
                && !url_str.starts_with("https://")
            {
                json!({ "ok": false, "error": "字幕服务地址必须以 http:// 或 https:// 开头" })
            } else {
                let db_c = db.clone();
                match tokio::task::spawn_blocking(move || -> Result<Value, String> {
                    let mut storage_override: Option<String> = None;
                    let mut warning: Option<String> = None;
                    if let Some(key_val) = api_key {
                        let (storage, warn) = db_c
                            .set_provider_secret(
                                crate::providers::subtitles::OPENSUBTITLES_SECRET_KEY,
                                &key_val,
                            )
                            .map_err(|e| e.to_string())?;
                        storage_override = Some(storage);
                        warning = warn;
                    }
                    if let Some(url_val) = base_url {
                        db_c.set_setting(
                            crate::providers::subtitles::OPENSUBTITLES_BASE_URL_SETTING,
                            &url_val,
                        )
                        .map_err(|e| e.to_string())?;
                    }
                    let (configured, current_storage) = db_c.provider_secret_status(
                        crate::providers::subtitles::OPENSUBTITLES_SECRET_KEY,
                    );
                    let effective_url = db_c
                        .get_setting(crate::providers::subtitles::OPENSUBTITLES_BASE_URL_SETTING)
                        .filter(|s| !s.trim().is_empty())
                        .unwrap_or_else(|| {
                            crate::providers::subtitles::DEFAULT_OPENSUBTITLES_BASE_URL.to_string()
                        });
                    Ok(json!({
                        "ok": true,
                        "publicProvider": "opensubtitles",
                        "apiKeyConfigured": configured,
                        "secretStorage": storage_override.unwrap_or(current_storage),
                        "baseUrl": effective_url,
                        "warning": warning.unwrap_or_default()
                    }))
                })
                .await
                {
                    Ok(Ok(v)) => v,
                    Ok(Err(e)) => json!({ "ok": false, "error": e }),
                    Err(e) => json!({ "ok": false, "error": e.to_string() }),
                }
            }
        }
        "subtitles.search" => {
            let explicit_query = params
                .get("query")
                .and_then(Value::as_str)
                .map(str::to_string);
            let media_path = params
                .get("mediaPath")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let language = params
                .get("language")
                .and_then(Value::as_str)
                .unwrap_or("all")
                .trim()
                .to_string();
            let provider_filter = params
                .get("provider")
                .and_then(Value::as_str)
                .unwrap_or("all")
                .trim()
                .to_ascii_lowercase();
            let source_id = params.get("sourceId").and_then(Value::as_i64).unwrap_or(0);
            let explicit_season = params
                .get("season")
                .and_then(Value::as_u64)
                .and_then(|v| u32::try_from(v).ok());
            let explicit_episode = params
                .get("episode")
                .and_then(Value::as_u64)
                .and_then(|v| u32::try_from(v).ok());
            let explicit_item_id = params
                .get("itemId")
                .and_then(Value::as_str)
                .map(str::trim)
                .filter(|s| !s.is_empty())
                .map(str::to_string);
            let limit = params
                .get("limit")
                .and_then(Value::as_u64)
                .map(|v| (v as usize).clamp(1, 50))
                .unwrap_or(20);

            let mp_meta = media_path.clone();
            let q_meta = explicit_query.clone();
            let derived = tokio::task::spawn_blocking(move || {
                crate::providers::subtitles::derive_search_metadata(
                    &mp_meta,
                    q_meta.as_deref(),
                    explicit_season,
                    explicit_episode,
                )
            })
            .await
            .unwrap_or_default();

            let db_c = db.clone();
            let mp_src = media_path.clone();
            let (jf_source, os_api_key, os_base_url) = tokio::task::spawn_blocking(move || {
                let jf = resolve_jellyfin_source_for_subtitle(&db_c, source_id, &mp_src);
                let os_key =
                    db_c.get_provider_secret(crate::providers::subtitles::OPENSUBTITLES_SECRET_KEY);
                let os_url =
                    db_c.get_setting(crate::providers::subtitles::OPENSUBTITLES_BASE_URL_SETTING);
                (jf, os_key, os_url)
            })
            .await
            .unwrap_or((None, None, None));

            let search_req = crate::providers::subtitles::SubtitleSearchRequest {
                query: derived.query.clone(),
                language,
                media_path,
                season: derived.season,
                episode: derived.episode,
                movie_hash: derived.movie_hash.clone(),
                item_id: explicit_item_id.or(derived.item_id.clone()),
                limit,
            };

            let mut providers: Vec<Box<dyn crate::providers::subtitles::SubtitleProvider>> =
                Vec::new();
            let want_jellyfin =
                matches!(provider_filter.as_str(), "" | "all" | "jellyfin" | "emby");
            let want_public = matches!(
                provider_filter.as_str(),
                "" | "all" | "opensubtitles" | "public"
            );

            if want_jellyfin && let Some(src) = jf_source {
                providers.push(Box::new(
                    crate::providers::subtitles::JellyfinEmbySubtitleProvider { source: src },
                ));
            }
            if want_public {
                providers.push(Box::new(
                    crate::providers::subtitles::OpenSubtitlesProvider::new(
                        os_base_url,
                        os_api_key,
                    ),
                ));
            }

            let mut all_candidates = Vec::new();
            let mut provider_statuses = Vec::new();
            let mut needs_setup = false;
            let mut setup_message = String::new();
            let mut errors = Vec::new();

            for prov in &providers {
                let outcome = prov.search(&search_req).await;
                if outcome.needs_setup {
                    needs_setup = true;
                    if setup_message.is_empty() && !outcome.setup_message.is_empty() {
                        setup_message = outcome.setup_message.clone();
                    }
                }
                if !outcome.error.is_empty() {
                    errors.push(format!("{}: {}", outcome.provider_name, outcome.error));
                }
                provider_statuses.push(json!({
                    "provider": outcome.provider,
                    "providerName": outcome.provider_name,
                    "configured": outcome.configured,
                    "needsSetup": outcome.needs_setup,
                    "setupMessage": outcome.setup_message,
                    "error": outcome.error,
                    "count": outcome.candidates.len()
                }));
                all_candidates.extend(outcome.candidates);
            }

            all_candidates.sort_by(|a, b| {
                b.score
                    .partial_cmp(&a.score)
                    .unwrap_or(std::cmp::Ordering::Equal)
                    .then_with(|| b.download_count.cmp(&a.download_count))
            });
            all_candidates.truncate(limit);

            let ok = !all_candidates.is_empty() || errors.is_empty() || needs_setup;
            let summary_err = if all_candidates.is_empty() && !errors.is_empty() {
                errors.join("；")
            } else {
                String::new()
            };

            json!({
                "ok": ok,
                "results": all_candidates,
                "derivedQuery": derived.query,
                "derivedSeason": derived.season,
                "derivedEpisode": derived.episode,
                "providers": provider_statuses,
                "needsSetup": needs_setup,
                "setupMessage": setup_message,
                "error": summary_err
            })
        }
        "subtitles.download" => {
            let provider_name = params
                .get("provider")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_ascii_lowercase();
            let subtitle_id = params
                .get("subtitleId")
                .or_else(|| params.get("id"))
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let filename = params
                .get("filename")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let format = params
                .get("format")
                .and_then(Value::as_str)
                .unwrap_or("srt")
                .to_string();
            let language = params
                .get("language")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let source_id = params.get("sourceId").and_then(Value::as_i64);
            let item_id = params
                .get("itemId")
                .and_then(Value::as_str)
                .map(str::to_string);
            let media_source_id = params
                .get("mediaSourceId")
                .and_then(Value::as_str)
                .map(str::to_string);
            let stream_index = params.get("streamIndex").and_then(Value::as_i64);
            let remote_subtitle_id = params
                .get("remoteSubtitleId")
                .and_then(Value::as_str)
                .map(str::to_string);

            // Early fail-fast filename & extension validation before any network request
            let check_filename = if filename.trim().is_empty() {
                format!("subtitle.{format}")
            } else {
                filename.clone()
            };
            if let Err(err) = crate::providers::subtitles::sanitize_subtitle_filename(
                &check_filename,
                "subtitle",
                &format,
            ) {
                json!({ "ok": false, "error": err })
            } else {
                let dl_req = crate::providers::subtitles::SubtitleDownloadRequest {
                    provider: provider_name.clone(),
                    subtitle_id,
                    filename,
                    format,
                    language,
                    source_id,
                    item_id,
                    media_source_id,
                    stream_index,
                    remote_subtitle_id,
                };

                let db_c = db.clone();
                let prov_res: Result<
                    Box<dyn crate::providers::subtitles::SubtitleProvider>,
                    String,
                > = match provider_name.as_str() {
                    "jellyfin" | "emby" => {
                        let sid = source_id.unwrap_or(0);
                        tokio::task::spawn_blocking(move || {
                            resolve_jellyfin_source_for_subtitle(&db_c, sid, "")
                        })
                        .await
                        .ok()
                        .flatten()
                        .map(|src| {
                            Box::new(crate::providers::subtitles::JellyfinEmbySubtitleProvider {
                                source: src,
                            })
                                as Box<dyn crate::providers::subtitles::SubtitleProvider>
                        })
                        .ok_or_else(|| "未找到对应的 Jellyfin / Emby 媒体服务器配置".to_string())
                    }
                    "opensubtitles" | "public" => {
                        let (os_key, os_url) = tokio::task::spawn_blocking(move || {
                            (
                                db_c.get_provider_secret(
                                    crate::providers::subtitles::OPENSUBTITLES_SECRET_KEY,
                                ),
                                db_c.get_setting(
                                    crate::providers::subtitles::OPENSUBTITLES_BASE_URL_SETTING,
                                ),
                            )
                        })
                        .await
                        .unwrap_or((None, None));
                        Ok(Box::new(
                            crate::providers::subtitles::OpenSubtitlesProvider::new(os_url, os_key),
                        ))
                    }
                    other => Err(format!("不支持的字幕提供方: {other}")),
                };

                match prov_res {
                    Err(e) => json!({ "ok": false, "error": e }),
                    Ok(prov) => match prov.download_bytes(&dl_req).await {
                        Err(e) => json!({ "ok": false, "error": e }),
                        Ok((bytes, suggested_name, ext)) => {
                            let cache_dir = thumb_dir.join("subtitles");
                            let size_bytes = bytes.len();
                            let prov_id = prov.id().to_string();
                            match tokio::task::spawn_blocking(move || {
                                crate::providers::subtitles::write_subtitle_to_cache_dir(
                                    &cache_dir,
                                    &suggested_name,
                                    &prov_id,
                                    &ext,
                                    &bytes,
                                )
                            })
                            .await
                            {
                                Ok(Ok((saved_path, saved_name, valid_ext))) => json!({
                                    "ok": true,
                                    "localPath": saved_path.to_string_lossy(),
                                    "filename": saved_name,
                                    "format": valid_ext,
                                    "sizeBytes": size_bytes,
                                    "provider": prov.id()
                                }),
                                Ok(Err(e)) => json!({ "ok": false, "error": e }),
                                Err(e) => json!({ "ok": false, "error": e.to_string() }),
                            }
                        }
                    },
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

fn dir_files_bytes_and_count(dir: &Path) -> (u64, u64) {
    if !dir.is_dir() {
        return (0, 0);
    }
    let mut bytes = 0u64;
    let mut count = 0u64;
    if let Ok(rd) = std::fs::read_dir(dir) {
        for ent in rd.flatten() {
            let p = ent.path();
            if p.is_file()
                && let Ok(meta) = ent.metadata()
            {
                bytes = bytes.saturating_add(meta.len());
                count += 1;
            }
        }
    }
    (bytes, count)
}

fn is_disposable_root_thumb(fname: &str) -> bool {
    // Disposable auto-generated video thumbnails & temp files; NEVER wipe user collectibles (`ticket_forged_*`, `cover_*`)!
    fname.starts_with("thumb_") || fname.contains(".tmp.")
}

fn compute_cache_stats(thumb_dir: &Path) -> Value {
    let (scrub_bytes, scrub_count) = dir_files_bytes_and_count(&thumb_dir.join("scrub"));
    let (audio_bytes, audio_count) = dir_files_bytes_and_count(&thumb_dir.join("ticket_audio"));
    let (forge_bytes, forge_count) = dir_files_bytes_and_count(&thumb_dir.join("forge"));

    let mut root_thumb_bytes = 0u64;
    let mut root_thumb_count = 0u64;
    if thumb_dir.is_dir()
        && let Ok(rd) = std::fs::read_dir(thumb_dir)
    {
        for ent in rd.flatten() {
            let p = ent.path();
            if p.is_file() {
                let fname = ent.file_name().to_string_lossy().to_string();
                if is_disposable_root_thumb(&fname)
                    && let Ok(meta) = ent.metadata()
                {
                    root_thumb_bytes = root_thumb_bytes.saturating_add(meta.len());
                    root_thumb_count += 1;
                }
            }
        }
    }
    let thumbs_bytes = root_thumb_bytes.saturating_add(forge_bytes);
    let thumbs_count = root_thumb_count.saturating_add(forge_count);
    let total_bytes = thumbs_bytes
        .saturating_add(scrub_bytes)
        .saturating_add(audio_bytes);

    json!({
        "ok": true,
        "totalBytes": total_bytes,
        "thumbsBytes": thumbs_bytes,
        "scrubBytes": scrub_bytes,
        "audioBytes": audio_bytes,
        "thumbsCount": thumbs_count,
        "scrubCount": scrub_count,
        "audioCount": audio_count
    })
}

fn delete_all_files_in_dir(dir: &Path) -> (u64, u64) {
    if !dir.is_dir() {
        return (0, 0);
    }
    let mut freed = 0u64;
    let mut removed = 0u64;
    if let Ok(rd) = std::fs::read_dir(dir) {
        for ent in rd.flatten() {
            let p = ent.path();
            if p.is_file() {
                let len = ent.metadata().map(|m| m.len()).unwrap_or(0);
                if std::fs::remove_file(&p).is_ok() {
                    freed = freed.saturating_add(len);
                    removed += 1;
                }
            }
        }
    }
    (freed, removed)
}

fn resolve_jellyfin_source_for_subtitle(
    db: &LibraryDb,
    source_id: i64,
    media_path: &str,
) -> Option<crate::db::RemoteSource> {
    if source_id > 0
        && let Ok(src) = db.get_source(source_id)
        && matches!(src.protocol.as_str(), "jellyfin" | "emby")
    {
        return Some(src);
    }
    if !media_path.is_empty()
        && let Ok(sources) = db.list_sources()
    {
        let trimmed = media_path.trim();
        for src in sources {
            if matches!(src.protocol.as_str(), "jellyfin" | "emby") {
                let base = src.url.trim_end_matches('/');
                if !base.is_empty() && trimmed.starts_with(base) {
                    return Some(src);
                }
            }
        }
    }
    None
}

fn clear_cache_scope(
    thumb_dir: &Path,
    db: &LibraryDb,
    scope: &str,
) -> Result<(u64, u64, String), String> {
    let norm = if scope.is_empty() { "all" } else { scope };
    if !matches!(norm, "all" | "scrub" | "audio" | "thumbs" | "subtitles") {
        return Err(format!(
            "Invalid cache scope '{norm}' (expected all | scrub | audio | thumbs | subtitles)"
        ));
    }
    let mut freed = 0u64;
    let mut removed = 0u64;

    if norm == "all" || norm == "scrub" {
        let (f, r) = delete_all_files_in_dir(&thumb_dir.join("scrub"));
        freed = freed.saturating_add(f);
        removed = removed.saturating_add(r);
    }
    if norm == "all" || norm == "audio" {
        let (f, r) = delete_all_files_in_dir(&thumb_dir.join("ticket_audio"));
        freed = freed.saturating_add(f);
        removed = removed.saturating_add(r);
    }
    if norm == "all" || norm == "subtitles" {
        let (f, r) = delete_all_files_in_dir(&thumb_dir.join("subtitles"));
        freed = freed.saturating_add(f);
        removed = removed.saturating_add(r);
    }
    if norm == "all" || norm == "thumbs" {
        let (f, r) = delete_all_files_in_dir(&thumb_dir.join("forge"));
        freed = freed.saturating_add(f);
        removed = removed.saturating_add(r);

        let mut deleted_paths = std::collections::HashSet::new();
        if thumb_dir.is_dir()
            && let Ok(rd) = std::fs::read_dir(thumb_dir)
        {
            for ent in rd.flatten() {
                let p = ent.path();
                if p.is_file() {
                    let fname = ent.file_name().to_string_lossy().to_string();
                    if is_disposable_root_thumb(&fname) {
                        let len = ent.metadata().map(|m| m.len()).unwrap_or(0);
                        if std::fs::remove_file(&p).is_ok() {
                            freed = freed.saturating_add(len);
                            removed += 1;
                            deleted_paths.insert(p.to_string_lossy().to_string());
                        }
                    }
                }
            }
        }
        let _ = db.clear_deleted_thumb_refs(&deleted_paths);
    }

    Ok((freed, removed, norm.to_string()))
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
    async fn configuration_profiles_are_validated_atomic_and_persistent() {
        let db_path =
            std::env::temp_dir().join(format!("luma_config_api_{}.db", std::process::id()));
        let _ = std::fs::remove_file(&db_path);
        let db = LibraryDb::open(&db_path).unwrap();
        let directory = std::env::temp_dir();
        let mcp = test_mcp_info();
        let schema = dispatch_rpc_value(
            json!({ "id": 1, "method": "settings.schema" }),
            &db,
            &directory,
            &mcp,
        )
        .await;
        assert_eq!(schema["result"]["schemaVersion"], 1);
        assert!(schema["result"]["settings"].as_array().unwrap().len() >= 20);
        let applied = dispatch_rpc_value(
            json!({ "id": 2, "method": "settings.apply_profile",
            "params": { "schemaVersion": 1, "profile": "battery" } }),
            &db,
            &directory,
            &mcp,
        )
        .await;
        assert_eq!(applied["result"]["ok"], true);
        assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("32"));
        assert_eq!(db.get_setting("interpolationMode").as_deref(), Some("off"));
        let invalid = dispatch_rpc_value(json!({ "id": 3, "method": "settings.apply",
            "params": { "schemaVersion": 1, "values": { "localCacheMB": 64, "remoteCacheMB": 100000, "mcp_read_only": true } } }),
            &db, &directory, &mcp).await;
        assert_eq!(invalid["result"]["ok"], false);
        assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("32"));
        assert!(!mcp.read_only.load(Ordering::Acquire));
        let valid = dispatch_rpc_value(json!({ "id": 4, "method": "settings.apply",
            "params": { "schemaVersion": 1, "values": { "localCacheMB": 64, "mcp_read_only": true } } }),
            &db, &directory, &mcp).await;
        assert_eq!(valid["result"]["ok"], true);
        assert!(mcp.read_only.load(Ordering::Acquire));
        drop(db);
        let reopened = LibraryDb::open(&db_path).unwrap();
        assert_eq!(reopened.get_setting("localCacheMB").as_deref(), Some("64"));
        assert_eq!(reopened.get_setting("mcp_read_only").as_deref(), Some("1"));
        drop(reopened);
        let _ = std::fs::remove_file(&db_path);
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
    async fn api_iptv_epg_refresh_and_now_next_list_roundtrip() {
        let pid = std::process::id();
        let db_path = std::env::temp_dir().join(format!("luma_api_iptv_epg_{pid}.db"));
        let td = std::env::temp_dir().join(format!("luma_api_iptv_epg_thumbs_{pid}"));
        let _ = std::fs::remove_file(&db_path);
        let db = LibraryDb::open(&db_path).unwrap();
        let mcp = test_mcp_info();

        let m3u = "#EXTM3U\n\
                   #EXTINF:-1 tvg-id=\"ch_news\" group-title=\"News\",News HD\n\
                   http://example.com/news.m3u8\n\
                   #EXTINF:-1 group-title=\"Other\",Plain Channel\n\
                   http://example.com/plain.m3u8\n";
        let imp_req = json!({
            "jsonrpc": "2.0",
            "id": 100,
            "method": "iptv.import",
            "params": { "source": m3u }
        });
        let imp_resp = dispatch_rpc(&imp_req.to_string(), &db, &td, &mcp).await;
        assert_eq!(imp_resp["result"]["ok"], true);
        assert_eq!(imp_resp["result"]["imported"], 2);
        assert_eq!(imp_resp["result"]["epgRefreshTriggered"], false);

        // Seed EPG rows around current UTC time
        let now_utc = chrono::Utc::now().timestamp();
        let seeded = vec![
            crate::providers::iptv::EpgProgram {
                tvg_id: "ch_news".into(),
                start_utc: now_utc - 600,
                end_utc: now_utc + 1800,
                title: "Evening Broadcast".into(),
                description: String::new(),
            },
            crate::providers::iptv::EpgProgram {
                tvg_id: "ch_news".into(),
                start_utc: now_utc + 1800,
                end_utc: now_utc + 5400,
                title: "Late Cinema".into(),
                description: String::new(),
            },
        ];
        db.replace_iptv_epg_programs("https://epg.example.com/test.xml", &seeded, now_utc)
            .unwrap();

        let list_req = json!({
            "jsonrpc": "2.0",
            "id": 101,
            "method": "iptv.list",
            "params": { "limit": 20, "offset": 0 }
        });
        let list_resp = dispatch_rpc(&list_req.to_string(), &db, &td, &mcp).await;
        assert_eq!(list_resp["result"]["ok"], true);
        let chs = list_resp["result"]["channels"].as_array().unwrap();
        assert_eq!(chs.len(), 2);
        assert_eq!(chs[0]["nowTitle"], "Evening Broadcast");
        assert!(!chs[0]["nowStart"].as_str().unwrap().is_empty());
        assert!(!chs[0]["nowEnd"].as_str().unwrap().is_empty());
        assert_eq!(chs[0]["nextTitle"], "Late Cinema");
        assert!(!chs[0]["nextStart"].as_str().unwrap().is_empty());
        assert_eq!(chs[1]["nowTitle"], "");
        assert_eq!(chs[1]["nowStart"], "");
        assert_eq!(chs[1]["nowEnd"], "");
        assert_eq!(chs[1]["nextTitle"], "");
        assert_eq!(chs[1]["nextStart"], "");

        // iptv.refresh_epg rejects private/loopback URLs via SSRF protection
        let ssrf_req = json!({
            "jsonrpc": "2.0",
            "id": 102,
            "method": "iptv.refresh_epg",
            "params": { "url": "http://127.0.0.1:9999/epg.xml" }
        });
        let ssrf_resp = dispatch_rpc(&ssrf_req.to_string(), &db, &td, &mcp).await;
        assert_eq!(ssrf_resp["result"]["ok"], false);
        assert_eq!(ssrf_resp["result"]["feedsAttempted"], 1);
        assert_eq!(ssrf_resp["result"]["feedsSucceeded"], 0);

        // iptv.clear purges both channels and EPG programs
        let clr_req = json!({
            "jsonrpc": "2.0",
            "id": 103,
            "method": "iptv.clear",
            "params": {}
        });
        let clr_resp = dispatch_rpc(&clr_req.to_string(), &db, &td, &mcp).await;
        assert_eq!(clr_resp["result"]["ok"], true);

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

    #[tokio::test]
    async fn dialogue_index_paginates_past_2000_rows_and_indexes_tail_subtitle() {
        let pid = std::process::id();
        let dir = std::env::temp_dir().join(format!("luma_dialogue_pag_{pid}"));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db_path = dir.join("test.db");
        let td = dir.join("thumbs");
        let db = LibraryDb::open(&db_path).unwrap();
        let mcp = test_mcp_info();

        // Create 2005 rows: first 2004 synthetic entries with larger size_bytes so the real 2005th
        // file + sidecar .srt sorts AFTER position 2000 (on page 5 at offset 2004!).
        let mut items = Vec::with_capacity(2005);
        for i in 0..2004 {
            items.push(crate::db::MediaItem {
                path: format!("{}/synthetic_{i:04}.mkv", dir.to_string_lossy()),
                title: format!("Synthetic Film {i:04}"),
                container: "mkv".into(),
                size_bytes: 2000,
                folder_root: dir.to_string_lossy().to_string(),
                ..Default::default()
            });
        }
        let tail_film = dir.join("TailFilm2005.mkv");
        let tail_srt = dir.join("TailFilm2005.srt");
        std::fs::write(&tail_film, b"dummy").unwrap();
        std::fs::write(
            &tail_srt,
            "1\n00:01:00,000 --> 00:01:04,000\n超越两千条片库分页边界的黄金台词\n",
        )
        .unwrap();
        items.push(crate::db::MediaItem {
            path: tail_film.to_string_lossy().to_string(),
            title: "Tail Film 2005".into(),
            container: "mkv".into(),
            size_bytes: 100, // sorts strictly last (row #2005)
            folder_root: dir.to_string_lossy().to_string(),
            ..Default::default()
        });
        db.batch_sync_folder(&dir.to_string_lossy(), &items)
            .unwrap();

        let resp = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 21,
                "method": "dialogue.index",
                "params": { "allowEmbedded": false }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(resp["result"]["ok"], true);
        assert_eq!(resp["result"]["totalScanned"].as_u64().unwrap(), 2005);
        assert_eq!(resp["result"]["indexed"].as_u64().unwrap(), 1);
        assert_eq!(resp["result"]["indexedFiles"].as_u64().unwrap(), 1);
        assert_eq!(resp["result"]["indexedCues"].as_u64().unwrap(), 1);
        assert_eq!(resp["result"]["failed"].as_u64().unwrap(), 2004);
        assert_eq!(resp["result"]["truncated"], false);

        // Verify the 2005th item's quote is now searchable via dialogue.search
        let search = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 22,
                "method": "dialogue.search",
                "params": { "query": "分页边界的黄金台词" }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(search["result"]["ok"], true);
        assert_eq!(search["result"]["hits"].as_array().unwrap().len(), 1);

        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn api_dispatch_propagates_db_errors_instead_of_masking_as_ok() {
        let pid = std::process::id();
        let dir = std::env::temp_dir().join(format!("luma_api_dberr_{pid}"));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db_path = dir.join("fault.db");
        let td = dir.join("thumbs");
        let db = LibraryDb::open(&db_path).unwrap();
        let mcp = test_mcp_info();

        // Inject real schema corruption by dropping tables out from under the open LibraryDb
        {
            let raw = rusqlite::Connection::open(&db_path).unwrap();
            raw.execute_batch(
                "DROP TABLE media_items; DROP TABLE subtitle_cues; DROP TABLE subtitle_cues_fts;",
            )
            .unwrap();
        }

        let cases = [
            json!({"jsonrpc":"2.0","id":1,"method":"library.toggle_watched","params":{"path":"/a.mkv"}}),
            json!({"jsonrpc":"2.0","id":2,"method":"library.set_watched_batch","params":{"paths":["/a.mkv"],"watched":true}}),
            json!({"jsonrpc":"2.0","id":3,"method":"favorites.toggle","params":{"path":"/a.mkv"}}),
            json!({"jsonrpc":"2.0","id":4,"method":"favorites.set_batch","params":{"paths":["/a.mkv"],"favorite":true}}),
            json!({"jsonrpc":"2.0","id":5,"method":"dialogue.search","params":{"query":"测试台词"}}),
            json!({"jsonrpc":"2.0","id":6,"method":"dialogue.index","params":{"allowEmbedded":false}}),
            json!({"jsonrpc":"2.0","id":7,"method":"library.list","params":{}}),
            json!({"jsonrpc":"2.0","id":8,"method":"history.save","params":{"path":"/a.mkv","title":"A","position":10.0,"duration":100.0}}),
        ];

        for req in cases {
            let method = req["method"].as_str().unwrap();
            let resp = dispatch_rpc(&req.to_string(), &db, &td, &mcp).await;
            assert_eq!(
                resp["result"]["ok"], false,
                "{method} must report ok:false on DB error, got: {resp}"
            );
            let err_msg = resp["result"]["error"].as_str().unwrap_or("");
            assert!(
                !err_msg.is_empty(),
                "{method} must include a non-empty error string, got: {resp}"
            );
        }

        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn api_ghost_ticket_update_orphan_delete_color_beyond_1000_and_cache_rpcs() {
        let pid = std::process::id();
        let dir = std::env::temp_dir().join(format!("luma_api_audit_fixes_{pid}"));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db_path = dir.join("test.db");
        let td = dir.join("thumbs");
        std::fs::create_dir_all(td.join("scrub")).unwrap();
        std::fs::create_dir_all(td.join("ticket_audio")).unwrap();
        std::fs::create_dir_all(td.join("forge")).unwrap();
        let db = LibraryDb::open(&db_path).unwrap();
        let mcp = test_mcp_info();

        // 1. tickets.update on ghost ID returns { ok: true, updated: false }
        let ghost = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":1,"method":"tickets.update","params":{"id":999999,"title":"Nope"}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(ghost["result"]["ok"], true);
        assert_eq!(ghost["result"]["updated"], false);

        // 2. tickets.create with forged still -> tickets.delete cleans up orphan ticket_forged_*.jpg!
        let src_still = td.join("forge/src_card.jpg");
        std::fs::write(&src_still, vec![0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10]).unwrap();
        let created = dispatch_rpc(
            &json!({
                "jsonrpc":"2.0","id":2,"method":"tickets.create",
                "params":{"path":"/movies/demo.mkv","title":"Demo","stillPath":src_still.to_string_lossy()}
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(created["result"]["ok"], true);
        let tid = created["result"]["ticket"]["id"].as_i64().unwrap();
        let forged_still = created["result"]["ticket"]["stillPath"]
            .as_str()
            .unwrap()
            .to_string();
        assert!(forged_still.contains("ticket_forged_"));
        assert!(Path::new(&forged_still).is_file());

        // 3. cache.stats & cache.clear (preserve forged ticket still, free scrub/audio/thumbs!)
        std::fs::write(td.join("scrub/s1.jpg"), vec![1u8; 4096]).unwrap();
        std::fs::write(td.join("ticket_audio/a1.ogg"), vec![2u8; 8192]).unwrap();
        std::fs::write(td.join("thumb_deadbeef.jpg"), vec![3u8; 2048]).unwrap();

        let cstats = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":3,"method":"cache.stats","params":{}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(cstats["result"]["ok"], true);
        assert_eq!(cstats["result"]["scrubBytes"], 4096);
        assert_eq!(cstats["result"]["audioBytes"], 8192);
        assert_eq!(cstats["result"]["scrubCount"], 1);
        assert_eq!(cstats["result"]["audioCount"], 1);
        assert!(cstats["result"]["thumbsBytes"].as_u64().unwrap() >= 2048);

        let clr_scrub = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":4,"method":"cache.clear","params":{"scope":"scrub"}})
                .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(clr_scrub["result"]["ok"], true);
        assert_eq!(clr_scrub["result"]["freedBytes"], 4096);

        let clr_all = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":5,"method":"cache.clear","params":{"scope":"all"}})
                .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(clr_all["result"]["ok"], true);
        assert!(clr_all["result"]["freedBytes"].as_u64().unwrap() >= 8192 + 2048);
        // Forged ticket still MUST survive cache.clear!
        assert!(Path::new(&forged_still).is_file());

        // Now delete ticket -> orphan ticket_forged_*.jpg MUST be removed!
        let del = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":6,"method":"tickets.delete","params":{"id":tid}})
                .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(del["result"]["ok"], true);
        assert!(
            !Path::new(&forged_still).exists(),
            "Deleting ticket should clean up unreferenced ticket_forged_*.jpg!"
        );

        // 4. library.list pagination + total + hasMore + similar_color beyond 1000 rows!
        let mut items = Vec::with_capacity(1150);
        for i in 0..1150 {
            items.push(crate::db::MediaItem {
                path: format!("/biglib/movie_{i:04}.mkv"),
                title: format!("Movie {i:04}"),
                container: "mkv".into(),
                size_bytes: 1000,
                folder_root: "/biglib".into(),
                accent_color: if i == 3 {
                    "#d4a853".into()
                } else {
                    "#102030".into()
                },
                ..Default::default()
            });
        }
        db.batch_sync_folder("/biglib", &items).unwrap();

        let p1 = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":7,"method":"library.list","params":{"limit":500,"offset":0}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(p1["result"]["total"], 1150);
        assert_eq!(p1["result"]["hasMore"], true);
        assert_eq!(p1["result"]["items"].as_array().unwrap().len(), 500);

        let summary_page = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":71,"method":"library.list","params":{"limit":500,"summary":true,"sort":"title","asc":true}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(summary_page["result"]["ok"], true);
        assert_eq!(summary_page["result"]["total"], 1150);
        let first_summary = &summary_page["result"]["items"][0];
        assert!(
            first_summary.get("actors").is_none(),
            "summary omits heavy cast details"
        );
        assert!(
            first_summary.get("genres").is_none(),
            "summary omits heavy genre details"
        );
        assert_eq!(first_summary["detailsLoaded"], false);
        let first_path = first_summary["path"].as_str().unwrap().to_string();

        let (title_order, _, _, _) = db
            .list_media_page_cursor(MediaPageRequest {
                query: None,
                filter: None,
                folder: None,
                limit: 500,
                offset: 0,
                sort: MediaSort::Title,
                ascending: true,
                cursor: None,
                include_total: true,
            })
            .unwrap();
        let expected_first_titles: Vec<String> =
            title_order.iter().map(|m| m.title.clone()).collect();

        let mut seen_paths = std::collections::HashSet::new();
        let mut seen_titles = Vec::new();
        let mut cursor = Value::Null;
        let mut pages = 0;
        loop {
            let request = json!({
                "jsonrpc": "2.0",
                "id": 72,
                "method": "library.list",
                "params": {"limit": 500, "summary": true, "sort": "title", "asc": true, "cursor": cursor}
            });
            let page = dispatch_rpc(&request.to_string(), &db, &td, &mcp).await;
            assert_eq!(page["result"]["ok"], true);
            pages += 1;
            for item in page["result"]["items"].as_array().unwrap() {
                seen_paths.insert(item["path"].as_str().unwrap().to_string());
                seen_titles.push(item["title"].as_str().unwrap().to_string());
            }
            if !page["result"]["hasMore"].as_bool().unwrap() {
                assert!(page["result"]["nextCursor"].is_null());
                break;
            }
            cursor = page["result"]["nextCursor"].clone();
        }
        assert_eq!(
            pages, 3,
            "1150 rows at 500/page must take exactly 3 cursor pages"
        );
        assert_eq!(
            seen_paths.len(),
            1150,
            "cursor pages must not duplicate or skip items"
        );
        assert_eq!(
            &seen_titles[..expected_first_titles.len()],
            expected_first_titles.as_slice(),
            "cursor page titles match direct sorted database query"
        );

        let detail = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":73,"method":"library.details","params":{"path":first_path}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(detail["result"]["ok"], true);
        assert_eq!(detail["result"]["item"]["path"], first_path);
        assert!(
            detail["result"]["item"].get("actors").is_some(),
            "details returns full metadata fields"
        );
        assert!(
            detail["result"]["item"].get("genres").is_some(),
            "details returns full metadata fields"
        );

        let invalid_cursor = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":74,"method":"library.list","params":{"cursor":"not-an-object"}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(invalid_cursor["result"]["ok"], false);

        let sim = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":8,"method":"library.similar_color","params":{"hex":"#d4a853","limit":3}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(sim["result"]["ok"], true);
        let top = &sim["result"]["items"][0];
        assert_eq!(
            top["path"], "/biglib/movie_0003.mkv",
            "similar_color MUST find exact match outside newest 1000 rows!"
        );

        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn p1_11_summary_omits_overview_limit_zero_and_response_cap() {
        let dir = std::env::temp_dir().join(format!("luma_p1_11_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db = LibraryDb::open(&dir.join("lib.db")).unwrap();
        let td = dir.join("thumbs");
        let mcp = McpRuntimeInfo {
            endpoint: "http://127.0.0.1:0/mcp".into(),
            token_path: dir.join("tok").to_string_lossy().into(),
            token: "tok".into(),
            read_only: Arc::new(AtomicBool::new(false)),
        };

        let long_overview = "A".repeat(2000);
        let items: Vec<crate::db::MediaItem> = (0..20)
            .map(|i| crate::db::MediaItem {
                path: format!("/p11/film_{i:02}.mkv"),
                title: format!("Film {i:02}"),
                year: Some(2024),
                container: "mkv".into(),
                badges: vec!["4K".into()],
                folder_root: "/p11".into(),
                is_favorite: i < 5,
                overview: long_overview.clone(),
                ..Default::default()
            })
            .collect();
        db.batch_sync_folder("/p11", &items).unwrap();
        let fav_paths: Vec<String> = (0..5).map(|i| format!("/p11/film_{i:02}.mkv")).collect();
        db.set_favorite_batch(&fav_paths, true, 0).unwrap();
        db.save_progress("/p11/film_00.mkv", "Film 00", 120.0, 3600.0, 0, false)
            .unwrap();

        // 1. library.list summary=true MUST omit `overview`, while library.details returns full overview
        let list_sum = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":1,"method":"library.list","params":{"limit":10,"summary":true}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(list_sum["result"]["ok"], true);
        let first_sum = &list_sum["result"]["items"][0];
        assert!(
            first_sum.get("overview").is_none(),
            "MediaSummary MUST omit overview field!"
        );

        let detail = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":2,"method":"library.details","params":{"path":"/p11/film_00.mkv"}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(
            detail["result"]["item"]["overview"].as_str().unwrap().len(),
            2000,
            "library.details MUST still return full overview"
        );

        // 2. limit=0 MUST return 0 items and exact total (never 10,000 rows)
        let lim0 = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":3,"method":"library.list","params":{"limit":0,"summary":true}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(lim0["result"]["ok"], true);
        assert_eq!(lim0["result"]["items"].as_array().unwrap().len(), 0);
        assert_eq!(lim0["result"]["total"], 20);
        assert_eq!(lim0["result"]["hasMore"], true);
        assert!(lim0["result"]["nextCursor"].is_null());

        // 3. history.list & favorites.list summary=true omit overview
        let hist_sum = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":4,"method":"history.list","params":{"limit":50,"summary":true}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(hist_sum["result"]["ok"], true);
        assert!(hist_sum["result"]["items"][0].get("overview").is_none());

        let fav_sum = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":5,"method":"favorites.list","params":{"limit":50,"summary":true}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(fav_sum["result"]["ok"], true);
        assert_eq!(fav_sum["result"]["items"].as_array().unwrap().len(), 5);
        assert!(fav_sum["result"]["items"][0].get("overview").is_none());

        // 4. Server-side 12 MiB response size cap returns clean JSON-RPC error instead of oversized line
        let huge = json!({
            "jsonrpc": "2.0",
            "id": 99,
            "result": { "blob": "X".repeat(MAX_RPC_RESPONSE_BYTES + 1024) }
        });
        let bounded = serialize_rpc_response_bounded(huge, true).await;
        assert!(bounded.len() < 1024);
        let parsed: Value = serde_json::from_str(bounded.trim()).unwrap();
        assert_eq!(parsed["id"], 99);
        assert_eq!(parsed["error"]["code"], -32001);

        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn p1_09_and_p1_10_history_restore_exact_timestamp_search_and_cursor_paging() {
        let dir = std::env::temp_dir().join(format!("luma_p1_09_10_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db = LibraryDb::open(&dir.join("lib.db")).unwrap();
        let td = dir.join("thumbs");
        let mcp = McpRuntimeInfo {
            endpoint: "http://127.0.0.1:0/mcp".into(),
            token_path: dir.join("tok").to_string_lossy().into(),
            token: "tok".into(),
            read_only: Arc::new(AtomicBool::new(false)),
        };

        let mut items = Vec::new();
        for i in 0..60 {
            items.push(crate::db::MediaItem {
                path: format!("/hist/movie_{i:03}.mkv"),
                title: format!("History Movie {i:03}"),
                year: Some(2024),
                container: "mkv".into(),
                folder_root: "/hist".into(),
                ..Default::default()
            });
        }
        items.push(crate::db::MediaItem {
            path: "/hist/DeepNeedleXYZ.mkv".into(),
            title: "DeepNeedleXYZ".into(),
            year: Some(2020),
            container: "mkv".into(),
            folder_root: "/hist".into(),
            ..Default::default()
        });
        items.push(crate::db::MediaItem {
            path: "/hist/Interstellar.2014.mkv".into(),
            title: "星际穿越".into(),
            year: Some(2014),
            container: "mkv".into(),
            folder_root: "/hist".into(),
            ..Default::default()
        });
        db.batch_sync_folder("/hist", &items).unwrap();

        // Populate history with deliberate duplicate second timestamps + old timestamps + watched mix
        for i in 0..60 {
            // Groups of 5 share the exact same timestamp to test (last_played_at DESC, id DESC) cursor stability
            let day = 10 + (i / 5);
            let ts = format!("2026-12-{day:02} 12:00:00");
            let watched = i % 3 == 0;
            db.restore_history_item(
                &format!("/hist/movie_{i:03}.mkv"),
                &ts,
                if watched { 0.0 } else { 120.0 + i as f64 },
                3600.0,
                watched,
                0,
            )
            .unwrap();
        }
        db.restore_history_item(
            "/hist/DeepNeedleXYZ.mkv",
            "2026-10-01 08:30:00",
            300.0,
            7200.0,
            false,
            0,
        )
        .unwrap();
        db.restore_history_item(
            "/hist/Interstellar.2014.mkv",
            "2026-11-15 20:15:45",
            900.0,
            10140.0,
            false,
            0,
        )
        .unwrap();

        // P1-10: Cursor pagination across ALL 62 history rows with identical timestamps -> 0 dups, 0 skips
        let mut seen = std::collections::HashSet::new();
        let mut cursor = Value::Null;
        loop {
            let req = json!({
                "jsonrpc": "2.0",
                "id": 1,
                "method": "history.list",
                "params": { "limit": 12, "summary": true, "cursor": cursor }
            });
            let resp = dispatch_rpc(&req.to_string(), &db, &td, &mcp).await;
            assert_eq!(resp["result"]["ok"], true);
            assert_eq!(resp["result"]["total"], 62);
            for it in resp["result"]["items"].as_array().unwrap() {
                let p = it["path"].as_str().unwrap().to_string();
                assert!(
                    seen.insert(p),
                    "duplicate path across history cursor pages!"
                );
            }
            if !resp["result"]["hasMore"].as_bool().unwrap() {
                assert!(resp["result"]["nextCursor"].is_null());
                break;
            }
            cursor = resp["result"]["nextCursor"].clone();
        }
        assert_eq!(seen.len(), 62);

        // P1-10: Deep search past page 1 & English filename search for Chinese-titled movie
        let deep = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":2,"method":"history.list","params":{"query":"DeepNeedleXYZ","limit":20,"summary":true}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(deep["result"]["total"], 1);
        assert_eq!(
            deep["result"]["items"][0]["path"],
            "/hist/DeepNeedleXYZ.mkv"
        );

        let fname_hit = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":3,"method":"history.list","params":{"query":"Interstellar","limit":20,"summary":true}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(fname_hit["result"]["total"], 1);
        assert_eq!(fname_hit["result"]["items"][0]["title"], "星际穿越");

        // P1-10: SQL status filter (watching + finished == total)
        let watching = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":4,"method":"history.list","params":{"status":"watching","limit":10,"summary":true}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        let finished = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":5,"method":"history.list","params":{"status":"finished","limit":10,"summary":true}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(
            watching["result"]["total"].as_i64().unwrap()
                + finished["result"]["total"].as_i64().unwrap(),
            62
        );

        // P1-09: history.remove returns exact snapshot; history.restore restores exact timestamp & rank!
        let rem = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":6,"method":"history.remove","params":{"path":"/hist/Interstellar.2014.mkv"}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(rem["result"]["ok"], true);
        assert_eq!(rem["result"]["removed"], true);
        let snap = &rem["result"]["snapshot"];
        assert_eq!(snap["lastPlayedAt"], "2026-11-15 20:15:45");
        assert!((snap["resumeSec"].as_f64().unwrap() - 900.0).abs() < 1e-6);

        let after_rem = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":7,"method":"history.list","params":{"query":"Interstellar","limit":10}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(after_rem["result"]["total"], 0);

        let rest = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":8,"method":"history.restore","params":snap}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(rest["result"]["ok"], true);
        assert_eq!(rest["result"]["restored"], true);

        let after_rest = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":9,"method":"history.list","params":{"query":"Interstellar","limit":10}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(after_rest["result"]["total"], 1);
        assert_eq!(
            after_rest["result"]["items"][0]["lastPlayedAt"],
            "2026-11-15 20:15:45"
        );
        assert!(
            (after_rest["result"]["items"][0]["resumeSec"]
                .as_f64()
                .unwrap()
                - 900.0)
                .abs()
                < 1e-6
        );

        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn lnx_07_sources_add_never_writes_plaintext_to_sqlite_when_keyring_unavailable() {
        let dir = std::env::temp_dir().join(format!(
            "luma_api_lnx07_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db_path = dir.join("library.db");
        let db = LibraryDb::open(&db_path).unwrap(); // default test store is DisabledSecretStore
        let td = dir.join("thumbs");
        let mcp = McpRuntimeInfo {
            endpoint: "http://127.0.0.1:0/mcp".into(),
            token_path: dir.join("tok").to_string_lossy().into(),
            token: "tok".into(),
            read_only: Arc::new(AtomicBool::new(false)),
        };

        // Bind & immediately drop a local port so probe gets deterministic fast connection-refused
        // (and bypasses any host HTTP_PROXY thanks to LNX-06!).
        let dead_port = {
            let l = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
            l.local_addr().unwrap().port()
        };
        let url = format!("http://127.0.0.1:{dead_port}/webdav");
        let secret = "PlaintextPass!234-XyZ";

        let add = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 1,
                "method": "sources.add",
                "params": {
                    "name": "Local NAS",
                    "protocol": "webdav",
                    "url": url,
                    "username": "alice",
                    "secret": secret
                }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(add["result"]["ok"], true);
        assert_eq!(add["result"]["saved"], true);
        assert_eq!(add["result"]["probeOk"], false);
        assert_eq!(add["result"]["secretStorage"], "memory");
        assert!(
            !add["result"]["keyringWarning"]
                .as_str()
                .unwrap_or("")
                .is_empty(),
            "LNX-07: keyringWarning must explain session-only storage when keyring fails"
        );
        assert!(
            !add["result"]["warning"].as_str().unwrap_or("").is_empty(),
            "LNX-06: warning must be populated when source probe fails"
        );

        let sid = add["result"]["id"].as_i64().unwrap();

        // Inspect raw SQLite column directly — plaintext password MUST NOT exist on disk!
        {
            let raw_conn = rusqlite::Connection::open(&db_path).unwrap();
            let stored: String = raw_conn
                .query_row(
                    "SELECT secret FROM remote_sources WHERE id = ?1",
                    rusqlite::params![sid],
                    |r| r.get(0),
                )
                .unwrap();
            assert!(
                stored.starts_with(crate::keyring::MEMORY_SECRET_SENTINEL_PREFIX),
                "LNX-07: SQLite must hold memory sentinel, got: {stored}"
            );
            assert!(
                !stored.contains(secret),
                "LNX-07: Plaintext secret MUST NEVER be written to SQLite!"
            );
        }

        // In-session list & header resolution still work seamlessly
        let list = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":2,"method":"sources.list","params":{}}).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(list["result"]["sources"][0]["secretStorage"], "memory");
        assert_eq!(list["result"]["sources"][0]["hasSecret"], true);

        let hdrs = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 3,
                "method": "sources.resolve_headers",
                "params": { "path": format!("http://127.0.0.1:{dead_port}/webdav/Film.mkv"), "sourceId": sid }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(hdrs["result"]["httpHeaders"].as_array().unwrap().len(), 1);

        // Simulate Hub restart: reopening DB has no RAM secret, so hasSecret is false and secret is empty
        let reopened = LibraryDb::open(&db_path).unwrap();
        let reloaded = reopened.get_source(sid).unwrap();
        assert_eq!(reloaded.secret_storage, "memory");
        assert!(!reloaded.has_secret);
        assert!(reloaded.secret.is_empty());

        drop(reopened);
        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn p2_01_and_p2_03_artwork_by_paths_and_full_library_oklab_spectrum_cursor() {
        let dir = std::env::temp_dir().join(format!(
            "luma_api_p2_01_03_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db = LibraryDb::open(&dir.join("lib.db")).unwrap();
        let td = dir.join("thumbs");
        let mcp = McpRuntimeInfo {
            endpoint: "http://127.0.0.1:0/mcp".into(),
            token_path: dir.join("tok").to_string_lossy().into(),
            token: "tok".into(),
            read_only: Arc::new(AtomicBool::new(false)),
        };

        let palette = [
            "#e63946", "#f4a261", "#e9c46a", "#2a9d8f", "#00b4d8", "#3a86ff", "#8338ec", "#ff006e",
            "#808080", "#f5f5f5", "#1c1c1c", "",
        ];
        let mut items = Vec::new();
        for i in 0..72 {
            items.push(crate::db::MediaItem {
                path: format!("/spec/film_{i:03}.mkv"),
                title: format!("Spectrum Film {i:03}"),
                year: Some(2020 + (i % 6)),
                container: "mkv".into(),
                folder_root: "/spec".into(),
                accent_color: palette[(i as usize) % palette.len()].to_string(),
                ..Default::default()
            });
        }
        db.batch_sync_folder("/spec", &items).unwrap();

        // P2-03: Full-library keyset cursor paging for sort="spectrum" ascending AND descending
        for asc in [true, false] {
            let mut cursor = Value::Null;
            let mut keys = Vec::new();
            let mut seen = std::collections::HashSet::new();
            loop {
                let mut params = json!({
                    "sort": "spectrum",
                    "asc": asc,
                    "limit": 13,
                    "summary": true
                });
                if !cursor.is_null() {
                    params["cursor"] = cursor.clone();
                }
                let resp = dispatch_rpc(
                    &json!({"jsonrpc":"2.0","id":1,"method":"library.list","params":params})
                        .to_string(),
                    &db,
                    &td,
                    &mcp,
                )
                .await;
                assert_eq!(resp["result"]["total"], 72);
                let arr = resp["result"]["items"].as_array().unwrap();
                for it in arr {
                    let p = it["path"].as_str().unwrap().to_string();
                    assert!(
                        seen.insert(p),
                        "Duplicate item in spectrum cursor pagination!"
                    );
                    let ac = it["accentColor"].as_str().unwrap_or("");
                    keys.push(crate::db::oklab_spectrum_key(ac));
                }
                if !resp["result"]["hasMore"].as_bool().unwrap_or(false) {
                    break;
                }
                cursor = resp["result"]["nextCursor"].clone();
                assert!(!cursor.is_null());
            }
            assert_eq!(seen.len(), 72, "Spectrum cursor pagination missed items");
            for w in keys.windows(2) {
                if asc {
                    assert!(
                        w[0] <= w[1] + 1e-9,
                        "Ascending spectrum out of order: {} > {}",
                        w[0],
                        w[1]
                    );
                } else {
                    assert!(
                        w[0] + 1e-9 >= w[1],
                        "Descending spectrum out of order: {} < {}",
                        w[0],
                        w[1]
                    );
                }
            }
        }

        // P2-01: library.artwork_by_paths returns updated posters/accent colors in-place
        db.update_probed_metadata(
            "/spec/film_011.mkv",
            Some("/thumbs/film_011.jpg"),
            Some(5400.0),
            &["4K".into(), "HDR10".into()],
            Some("#22c55e"),
        )
        .unwrap();
        let art = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 2,
                "method": "library.artwork_by_paths",
                "params": { "paths": ["/spec/film_011.mkv", "/spec/film_000.mkv"] }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(art["result"]["ok"], true);
        let patches = art["result"]["items"].as_array().unwrap();
        assert_eq!(patches.len(), 2);
        let hit = patches
            .iter()
            .find(|v| v["path"] == "/spec/film_011.mkv")
            .unwrap();
        assert_eq!(hit["posterPath"], "/thumbs/film_011.jpg");
        assert_eq!(hit["accentColor"], "#22c55e");

        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn sources_resolve_stream_proxies_authenticated_range_and_bypasses_hls() {
        use tokio::io::{AsyncReadExt, AsyncWriteExt};

        let dir = std::env::temp_dir().join(format!(
            "luma_api_resolve_stream_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db = LibraryDb::open(&dir.join("lib.db")).unwrap();
        let td = dir.join("thumbs");
        let mcp = McpRuntimeInfo {
            endpoint: "http://127.0.0.1:0/mcp".into(),
            token_path: dir.join("tok").to_string_lossy().into(),
            token: "tok".into(),
            read_only: Arc::new(AtomicBool::new(false)),
        };

        // Start a mock WebDAV/HTTP server requiring Basic auth (alice:StreamSecret42 -> Basic YWxpY2U6U3RyZWFtU2VjcmV0NDI=)
        let payload: Vec<u8> = (0..(24 * 1024))
            .map(|i| ((i * 5 + 3) % 256) as u8)
            .collect();
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let up_port = listener.local_addr().unwrap().port();
        let data_bg = Arc::new(payload.clone());
        let srv = tokio::spawn(async move {
            loop {
                let Ok((mut s, _)) = listener.accept().await else {
                    break;
                };
                let data_c = Arc::clone(&data_bg);
                tokio::spawn(async move {
                    let mut buf = vec![0u8; 4096];
                    let Ok(n) = s.read(&mut buf).await else {
                        return;
                    };
                    if n == 0 {
                        return;
                    }
                    let req = String::from_utf8_lossy(&buf[..n]);
                    let first = req.lines().next().unwrap_or("");
                    let method = first.split_whitespace().next().unwrap_or("GET");
                    let path = first.split_whitespace().nth(1).unwrap_or("/");
                    let expected_auth = "Basic YWxpY2U6U3RyZWFtU2VjcmV0NDI=";
                    let has_auth = req.lines().any(|l| {
                        l.split_once(':').is_some_and(|(k, v)| {
                            k.eq_ignore_ascii_case("authorization") && v.trim() == expected_auth
                        })
                    });
                    if method == "PROPFIND" {
                        let _ = s
                            .write_all(b"HTTP/1.1 207 Multi-Status\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                            .await;
                        return;
                    }
                    if !has_auth {
                        let _ = s
                            .write_all(b"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                            .await;
                        return;
                    }
                    let ct = if path.ends_with(".flac") {
                        "audio/flac"
                    } else {
                        "video/x-matroska"
                    };
                    let total = data_c.len();
                    if method == "HEAD" {
                        let r = format!(
                            "HTTP/1.1 200 OK\r\nContent-Type: {ct}\r\nContent-Length: {total}\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n"
                        );
                        let _ = s.write_all(r.as_bytes()).await;
                        return;
                    }
                    let range_hdr = req.lines().find_map(|l| {
                        l.split_once(':').and_then(|(k, v)| {
                            k.eq_ignore_ascii_case("range")
                                .then(|| v.trim().to_string())
                        })
                    });
                    if let Some(rh) = range_hdr
                        && let Ok(spec) =
                            crate::media_io::stream_proxy::parse_single_byte_range(&rh)
                    {
                        let (st, en) = match spec {
                            crate::media_io::stream_proxy::ByteRangeSpec::Bounded(a, b) => {
                                (a as usize, (b as usize).min(total - 1))
                            }
                            crate::media_io::stream_proxy::ByteRangeSpec::FromStart(a) => {
                                (a as usize, total - 1)
                            }
                            crate::media_io::stream_proxy::ByteRangeSpec::Suffix(n) => {
                                (total.saturating_sub(n as usize), total - 1)
                            }
                        };
                        let slice = &data_c[st..=en];
                        let r = format!(
                            "HTTP/1.1 206 Partial Content\r\nContent-Type: {ct}\r\nContent-Length: {}\r\nContent-Range: bytes {st}-{en}/{total}\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n",
                            slice.len()
                        );
                        let _ = s.write_all(r.as_bytes()).await;
                        let _ = s.write_all(slice).await;
                    }
                });
            }
        });

        let add = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 1,
                "method": "sources.add",
                "params": {
                    "name": "Proxy Test NAS",
                    "protocol": "webdav",
                    "url": format!("http://127.0.0.1:{up_port}/dav"),
                    "username": "alice",
                    "secret": "StreamSecret42"
                }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(add["result"]["ok"], true);
        let sid = add["result"]["id"].as_i64().unwrap();

        // 1. Seekable video stream -> proxied over loopback with ZERO auth headers exposed!
        let vid = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 2,
                "method": "sources.resolve_stream",
                "params": {
                    "path": format!("http://127.0.0.1:{up_port}/dav/Movie.mkv"),
                    "sourceId": sid
                }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(vid["result"]["ok"], true);
        assert_eq!(vid["result"]["proxied"], true);
        assert_eq!(vid["result"]["cacheProfile"], "video-range");
        assert_eq!(vid["result"]["httpHeaders"].as_array().unwrap().len(), 0);
        let play_url = vid["result"]["playUrl"].as_str().unwrap();
        assert!(play_url.starts_with("http://127.0.0.1:"));
        assert!(play_url.ends_with("/Movie.mkv"));

        // Fetch Range directly from loopback proxy with NO Authorization header -> succeeds!
        let client = reqwest::Client::builder().no_proxy().build().unwrap();
        let resp = client
            .get(play_url)
            .header("Range", "bytes=1024-3071")
            .send()
            .await
            .unwrap();
        assert_eq!(resp.status().as_u16(), 206);
        assert_eq!(&resp.bytes().await.unwrap()[..], &payload[1024..=3071]);

        // 2. Pure-audio FLAC stream -> selects bounded audio-ram-preload profile!
        let aud = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 3,
                "method": "sources.resolve_stream",
                "params": {
                    "path": format!("http://127.0.0.1:{up_port}/dav/HiRes.flac"),
                    "sourceId": sid
                }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(aud["result"]["ok"], true);
        assert_eq!(aud["result"]["proxied"], true);
        assert_eq!(aud["result"]["cacheProfile"], "audio-ram-preload");

        // 3. HLS manifest (.m3u8) -> bypasses proxy cleanly (`proxied: false`)
        let hls = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 4,
                "method": "sources.resolve_stream",
                "params": {
                    "path": format!("http://127.0.0.1:{up_port}/dav/live/master.m3u8"),
                    "sourceId": sid
                }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(hls["result"]["ok"], true);
        assert_eq!(hls["result"]["proxied"], false);
        assert_eq!(hls["result"]["cacheProfile"], "direct-live");
        assert_eq!(hls["result"]["confinementMode"], "direct_redacted_headers");
        assert_eq!(hls["result"]["streamKind"], "hls");
        assert_eq!(vid["result"]["confinementMode"], "loopback_range_proxy");
        assert_eq!(aud["result"]["confinementMode"], "loopback_range_proxy");

        // 4. DASH (.mpd) -> direct_redacted_headers with redacted auth header diagnostics
        let dash = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 5,
                "method": "sources.resolve_stream",
                "params": {
                    "path": format!("http://127.0.0.1:{up_port}/dav/live/stream.mpd"),
                    "sourceId": sid
                }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(dash["result"]["ok"], true);
        assert_eq!(dash["result"]["proxied"], false);
        assert_eq!(dash["result"]["confinementMode"], "direct_redacted_headers");
        assert_eq!(dash["result"]["streamKind"], "dash");
        assert_eq!(dash["result"]["credentialsRedacted"], true);
        assert_eq!(
            dash["result"]["redactedHeaders"][0],
            "Authorization: <redacted>"
        );

        // 5. Unsafe credential-bearing HLS URL -> rejected_unsafe with zero credential leak
        let unsafe_hls = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 6,
                "method": "sources.resolve_stream",
                "params": {
                    "path": format!("http://127.0.0.1:{up_port}/dav/live/master.m3u8?api_key=MustNotLeakRpc"),
                    "sourceId": sid
                }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(unsafe_hls["result"]["ok"], false);
        assert_eq!(unsafe_hls["result"]["confinementMode"], "rejected_unsafe");
        let err_msg = unsafe_hls["result"]["error"].as_str().unwrap_or("");
        assert!(!err_msg.contains("MustNotLeakRpc") && !err_msg.contains("api_key"));

        // 6. Enriched sources.proxy_stats & unified hub.memory_stats report all 9 required metrics
        let vid_tok = vid["result"]["proxyToken"].as_str().unwrap();
        let pstats = dispatch_rpc_value(
            json!({ "id": 7, "method": "sources.proxy_stats", "params": { "proxyToken": vid_tok } }),
            &db,
            &td,
            &mcp,
        )
        .await;
        let mstats = dispatch_rpc_value(
            json!({ "id": 8, "method": "hub.memory_stats" }),
            &db,
            &td,
            &mcp,
        )
        .await;
        for payload in [&pstats["result"], &mstats["result"]] {
            assert_eq!(payload["ok"], true);
            for field in [
                "cgroupLimitBytes",
                "aggregateCacheBudgetBytes",
                "cachedBytes",
                "consumerPinnedBytes",
                "activeStreams",
                "activeLeases",
                "pendingFetches",
                "imageDecodeBudgetBytes",
                "imageDecodeInFlightBytes",
            ] {
                assert!(
                    payload.get(field).is_some(),
                    "missing required telemetry field '{field}' in {payload}"
                );
            }
            assert!(payload["aggregateCacheBudgetBytes"].as_u64().unwrap() > 0);
            assert!(payload["imageDecodeBudgetBytes"].as_u64().unwrap() > 0);
            assert!(payload["activeStreams"].as_u64().unwrap() >= 2);
        }

        // Cleanup registered proxy tokens
        if let Ok(proxy) = crate::media_io::stream_proxy::shared_stream_proxy().await {
            if let Some(t) = vid["result"]["proxyToken"].as_str() {
                proxy.unregister(t).await;
            }
            if let Some(t) = aud["result"]["proxyToken"].as_str() {
                proxy.unregister(t).await;
            }
        }
        srv.abort();
        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn settings_export_import_dry_run_migration_and_atomic_rollback() {
        let dir = std::env::temp_dir().join(format!(
            "luma_cfg_import_export_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db_path = dir.join("lib.db");
        let db = LibraryDb::open(&db_path).unwrap();
        let td = dir.join("thumbs");
        let mcp = test_mcp_info();

        // 1. Apply battery profile and export snapshot
        let apply = dispatch_rpc_value(
            json!({ "id": 1, "method": "settings.apply_profile", "params": { "schemaVersion": 1, "profile": "battery" } }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(apply["result"]["ok"], true);
        assert_eq!(apply["result"]["profile"], "battery");

        let exported = dispatch_rpc_value(
            json!({ "id": 2, "method": "settings.export", "params": {} }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(exported["result"]["ok"], true);
        assert_eq!(exported["result"]["schemaVersion"], 1);
        assert_eq!(exported["result"]["profile"], "battery");
        assert_eq!(exported["result"]["settings"]["localCacheMB"], 32);
        assert_eq!(exported["result"]["settings"]["enhanceEnabled"], false);

        // 2. Dry-run import of unversioned v0 config migrates aliases WITHOUT touching DB
        let dry = dispatch_rpc_value(
            json!({
                "id": 3,
                "method": "settings.import",
                "params": {
                    "dryRun": true,
                    "settings": {
                        "shaderPreset": "cfl",
                        "nightMode": "True",
                        "localCacheMB": 128,
                        "homeShell": "legacy"
                    }
                }
            }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(dry["result"]["ok"], true);
        assert_eq!(dry["result"]["dryRun"], true);
        assert_eq!(dry["result"]["applied"], false);
        assert_eq!(dry["result"]["migrated"], true);
        assert_eq!(dry["result"]["migratedFrom"], 0);
        assert_eq!(
            dry["result"]["normalizedSettings"]["shaderPreset"],
            "chroma"
        );
        assert_eq!(dry["result"]["normalizedSettings"]["nightMode"], true);
        assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("32"));
        assert_eq!(db.get_setting("homeShell"), None);

        // 3. Invalid multi-field import returns structured per-field errors & performs ZERO writes
        let bad = dispatch_rpc_value(
            json!({
                "id": 4,
                "method": "settings.import",
                "params": {
                    "schemaVersion": 1,
                    "settings": {
                        "localCacheMB": 256,
                        "remoteCacheMB": 999999,
                        "shaderPreset": "imaginary",
                        "mcp_read_only": true
                    }
                }
            }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(bad["result"]["ok"], false);
        assert_eq!(bad["result"]["applied"], false);
        let errs = bad["result"]["fieldErrors"].as_array().unwrap();
        assert_eq!(errs.len(), 2);
        assert!(
            errs.iter()
                .any(|e| e["key"] == "remoteCacheMB" && e["code"] == "out_of_range")
        );
        assert!(
            errs.iter()
                .any(|e| e["key"] == "shaderPreset" && e["code"] == "invalid_choice")
        );
        assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("32"));
        assert!(!mcp.read_only.load(Ordering::Acquire));

        // 4. Future schemaVersion rejected cleanly without modifying DB
        let future = dispatch_rpc_value(
            json!({
                "id": 5,
                "method": "settings.import",
                "params": {
                    "schemaVersion": 42,
                    "settings": { "localCacheMB": 128 }
                }
            }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(future["result"]["ok"], false);
        assert_eq!(
            future["result"]["fieldErrors"][0]["code"],
            "unsupported_schema_version"
        );
        assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("32"));

        // 5. Real replace-mode v0 import commits atomically & updates mcp_read_only
        let applied = dispatch_rpc_value(
            json!({
                "id": 6,
                "method": "settings.import",
                "params": {
                    "mode": "replace",
                    "settings": {
                        "shaderPreset": "anime4k-fast",
                        "mcp_read_only": true,
                        "localCacheMB": 128,
                        "homeShell": "legacy"
                    }
                }
            }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(applied["result"]["ok"], true);
        assert_eq!(applied["result"]["applied"], true);
        assert_eq!(applied["result"]["migrated"], true);
        assert_eq!(db.get_setting("shaderPreset").as_deref(), Some("artcnn"));
        assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("128"));
        assert_eq!(db.get_setting("homeShell").as_deref(), Some("legacy"));
        // Old battery-profile-only key cleared in replace mode
        assert_eq!(db.get_setting("remoteCacheMB"), None);
        assert!(mcp.read_only.load(Ordering::Acquire));

        // 6. Round-trip exported document back into import cleanly
        let exp2 = dispatch_rpc_value(
            json!({ "id": 7, "method": "settings.export", "params": { "includeDefaults": false } }),
            &db,
            &td,
            &mcp,
        )
        .await;
        let rt = dispatch_rpc_value(
            json!({
                "id": 8,
                "method": "settings.import",
                "params": {
                    "mode": "replace",
                    "document": exp2["result"]
                }
            }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(rt["result"]["ok"], true);
        assert_eq!(rt["result"]["migrated"], false);
        assert_eq!(db.get_setting("shaderPreset").as_deref(), Some("artcnn"));

        // 7. SQLite trigger abort mid-import (replace mode) rolls back atomically & preserves mcp_read_only
        {
            let raw = rusqlite::Connection::open(&db_path).unwrap();
            raw.execute_batch(
                "CREATE TRIGGER reject_import_key BEFORE INSERT ON app_settings WHEN NEW.key = 'trigger_fail_key' BEGIN SELECT RAISE(ABORT, 'sqlite trigger rollback'); END;",
            )
            .unwrap();
        }
        let aborted = dispatch_rpc_value(
            json!({
                "id": 9,
                "method": "settings.import",
                "params": {
                    "schemaVersion": 1,
                    "mode": "replace",
                    "settings": {
                        "localCacheMB": 32,
                        "mcp_read_only": false,
                        "trigger_fail_key": "boom"
                    }
                }
            }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(aborted["result"]["ok"], false);
        assert_eq!(aborted["result"]["applied"], false);
        assert_eq!(aborted["result"]["rolledBack"], true);
        // Existing settings AND mcp_read_only remain intact after rolled-back replace import!
        assert_eq!(db.get_setting("shaderPreset").as_deref(), Some("artcnn"));
        assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("128"));
        assert!(mcp.read_only.load(Ordering::Acquire));

        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn shader_extension_lifecycle_rpcs_enforce_confinement_and_status_reporting() {
        use std::os::unix::fs::symlink;

        let dir = std::env::temp_dir().join(format!(
            "luma_ext_rpc_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let outside = std::env::temp_dir().join(format!(
            "luma_ext_outside_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        let _ = std::fs::remove_dir_all(&outside);
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::create_dir_all(&outside).unwrap();

        let db = LibraryDb::open(&dir.join("lib.db")).unwrap();
        let td = dir.join("thumbs");
        let shaders_dir = dir.join("shaders");
        std::fs::create_dir_all(&shaders_dir).unwrap();
        let mcp = test_mcp_info();

        // Populate a valid extension, a shared shader extension, and a symlink escape attempt
        std::fs::write(shaders_dir.join("shared.glsl"), "//!HOOK MAIN\n").unwrap();
        std::fs::write(shaders_dir.join("private.glsl"), "//!HOOK MAIN\n").unwrap();
        std::fs::write(
            shaders_dir.join("local.keep.json"),
            r#"{"schemaVersion":1,"kind":"shader-chain","id":"local.keep","name":"Keep","permissions":["gpu-shader"],"shaders":["shared.glsl"]}"#,
        )
        .unwrap();
        std::fs::write(
            shaders_dir.join("local.drop.json"),
            r#"{"schemaVersion":1,"kind":"shader-chain","id":"local.drop","name":"Drop","permissions":["gpu-shader"],"shaders":["shared.glsl","private.glsl"]}"#,
        )
        .unwrap();
        let outside_manifest = outside.join("escape.json");
        std::fs::write(
            &outside_manifest,
            r#"{"schemaVersion":1,"kind":"shader-chain","id":"evil.escape","name":"Escape","permissions":["gpu-shader"],"shaders":["shared.glsl"]}"#,
        )
        .unwrap();
        symlink(&outside_manifest, shaders_dir.join("escape.json")).unwrap();

        // 1. Validate legitimate manifest
        let val_ok = dispatch_rpc_value(
            json!({ "id": 1, "method": "extensions.validate", "params": { "manifest": "local.keep.json" } }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(val_ok["result"]["ok"], true);
        assert_eq!(val_ok["result"]["valid"], true);
        assert_eq!(val_ok["result"]["extension"]["id"], "local.keep");

        // 2. Validate symlink escape & traversal -> rejected
        let val_sym = dispatch_rpc_value(
            json!({ "id": 2, "method": "extensions.validate", "params": { "manifest": "escape.json" } }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(val_sym["result"]["ok"], false);
        assert_eq!(val_sym["result"]["code"], "symlink_rejected");

        let val_trav = dispatch_rpc_value(
            json!({ "id": 3, "method": "extensions.validate", "params": { "manifest": "../escape.json" } }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(val_trav["result"]["ok"], false);
        assert_eq!(val_trav["result"]["code"], "confinement_violation");

        // 3. Record compile_failed diagnostic status -> persists and surfaces in list & validate
        let rec_ok = dispatch_rpc_value(
            json!({
                "id": 4,
                "method": "extensions.record_status",
                "params": {
                    "id": "local.keep",
                    "manifestFile": "local.keep.json",
                    "status": "compile_failed",
                    "reason": "GLSL syntax error at line 12",
                    "compileLog": "ERROR: 0:12: undeclared identifier 'foo'",
                    "shaderFile": "shared.glsl"
                }
            }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(rec_ok["result"]["ok"], true);
        assert_eq!(rec_ok["result"]["status"], "compile_failed");

        let rec_bad = dispatch_rpc_value(
            json!({
                "id": 5,
                "method": "extensions.record_status",
                "params": { "id": "../bad", "status": "bogus_status" }
            }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(rec_bad["result"]["ok"], false);
        assert_eq!(
            rec_bad["result"]["fieldErrors"].as_array().unwrap().len(),
            2
        );

        // 4. List extensions -> 2 valid (with recorded compile_failed status) + 1 invalid symlink
        let listed = dispatch_rpc_value(
            json!({ "id": 6, "method": "extensions.list" }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(listed["result"]["ok"], true);
        assert_eq!(listed["result"]["extensions"].as_array().unwrap().len(), 2);
        assert_eq!(
            listed["result"]["invalidManifests"]
                .as_array()
                .unwrap()
                .len(),
            1
        );
        let keep_item = listed["result"]["extensions"]
            .as_array()
            .unwrap()
            .iter()
            .find(|e| e["id"] == "local.keep")
            .unwrap();
        assert_eq!(keep_item["status"], "compile_failed");
        assert_eq!(keep_item["failedShader"], "shared.glsl");

        // 5. Remove refuses symlink escape and leaves outside file intact
        let rem_sym = dispatch_rpc_value(
            json!({ "id": 7, "method": "extensions.remove", "params": { "manifest": "escape.json", "removeShaders": true } }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(rem_sym["result"]["ok"], false);
        assert_eq!(rem_sym["result"]["code"], "symlink_rejected");
        assert!(outside_manifest.exists());

        // 6. Remove valid extension deletes unshared shader, preserves shared shader, records removed status
        let rem_ok = dispatch_rpc_value(
            json!({ "id": 8, "method": "extensions.remove", "params": { "id": "local.drop", "removeShaders": true } }),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(rem_ok["result"]["ok"], true);
        assert_eq!(rem_ok["result"]["removed"], true);
        assert_eq!(rem_ok["result"]["removedShaders"], json!(["private.glsl"]));
        assert_eq!(
            rem_ok["result"]["retainedSharedShaders"],
            json!(["shared.glsl"])
        );
        assert!(shaders_dir.join("shared.glsl").exists());
        assert!(!shaders_dir.join("private.glsl").exists());
        assert!(!shaders_dir.join("local.drop.json").exists());
        assert_eq!(
            db.get_extension_status("local.drop")
                .unwrap()
                .unwrap()
                .status,
            "removed"
        );

        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
        let _ = std::fs::remove_dir_all(&outside);
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn qual_05_unix_socket_enforces_0700_dir_and_0600_socket() {
        use std::os::unix::fs::{PermissionsExt, symlink};

        let base = std::env::temp_dir().join(format!(
            "luma_qual05_sock_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = std::fs::remove_dir_all(&base);
        let sock_dir = base.join("run");
        std::fs::create_dir_all(&sock_dir).unwrap();
        // Start with overly permissive 0755 directory to verify tightening to 0700 before bind
        std::fs::set_permissions(&sock_dir, std::fs::Permissions::from_mode(0o755)).unwrap();

        let sock_path = sock_dir.join("lumacinema-hub.sock");
        let listener = bind_private_unix_socket(&sock_path).await.unwrap();

        let dir_mode = std::fs::symlink_metadata(&sock_dir)
            .unwrap()
            .permissions()
            .mode()
            & 0o777;
        let sock_mode = std::fs::symlink_metadata(&sock_path)
            .unwrap()
            .permissions()
            .mode()
            & 0o777;
        assert_eq!(
            dir_mode, 0o700,
            "socket parent dir must be tightened to 0700"
        );
        assert_eq!(sock_mode, 0o600, "Unix RPC socket must be 0600");

        // Second bind against a live listener must fail with AddrInUse
        let dup_err = bind_private_unix_socket(&sock_path).await.unwrap_err();
        assert_eq!(dup_err.kind(), std::io::ErrorKind::AddrInUse);
        drop(listener);

        // Symlink parent directory must be refused cleanly
        let sym_dir = base.join("sym_run");
        symlink(&sock_dir, &sym_dir).unwrap();
        let sym_err = bind_private_unix_socket(&sym_dir.join("hub.sock"))
            .await
            .unwrap_err();
        assert_eq!(sym_err.kind(), std::io::ErrorKind::PermissionDenied);

        let _ = std::fs::remove_dir_all(&base);
    }

    #[tokio::test]
    async fn subtitles_rpc_config_and_download_guardrails_never_leak_secrets() {
        let base = std::env::temp_dir().join(format!("luma_sub_rpc_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&base).unwrap();
        let thumb_dir = base.join("thumbs");
        std::fs::create_dir_all(&thumb_dir).unwrap();
        let db = LibraryDb::open(&base.join("library.db")).unwrap();
        let mcp = test_mcp_info();

        // 1. Unconfigured public provider returns needsSetup prompt
        let search_resp = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 1,
                "method": "subtitles.search",
                "params": { "query": "Dune", "language": "zh", "provider": "opensubtitles" }
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(search_resp["result"]["ok"], true);
        assert_eq!(search_resp["result"]["needsSetup"], true);
        assert!(
            !search_resp["result"]["setupMessage"]
                .as_str()
                .unwrap_or("")
                .is_empty()
        );

        // 2. Saving API key stores in keyring/memory and NEVER echoes key in config_get or settings.get
        let secret_key = "OS_RPC_NEVER_LEAK_KEY_777";
        let set_resp = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 2,
                "method": "subtitles.config_set",
                "params": { "apiKey": secret_key }
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(set_resp["result"]["ok"], true);
        assert_eq!(set_resp["result"]["apiKeyConfigured"], true);
        assert!(!set_resp.to_string().contains(secret_key));

        let get_resp = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 3,
                "method": "subtitles.config_get",
                "params": {}
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(get_resp["result"]["apiKeyConfigured"], true);
        assert!(!get_resp.to_string().contains(secret_key));

        let settings_resp = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 4,
                "method": "settings.get",
                "params": {}
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert!(!settings_resp.to_string().contains(secret_key));
        assert!(!settings_resp.to_string().contains("_secret_ref:"));

        // 3. Path traversal & disallowed extensions are rejected immediately by subtitles.download
        let bad_dl = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 5,
                "method": "subtitles.download",
                "params": {
                    "provider": "opensubtitles",
                    "subtitleId": "123",
                    "filename": "../../escape.srt",
                    "format": "srt"
                }
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(bad_dl["result"]["ok"], false);

        let bad_ext = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 6,
                "method": "subtitles.download",
                "params": {
                    "provider": "opensubtitles",
                    "subtitleId": "123",
                    "filename": "payload.exe",
                    "format": "exe"
                }
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(bad_ext["result"]["ok"], false);

        let _ = std::fs::remove_dir_all(&base);
    }

    #[tokio::test]
    async fn history_save_non_blocking_remote_sync_debounces_and_never_stalls_local_write() {
        use std::sync::Mutex;
        use tokio::io::AsyncReadExt;
        use tokio::net::TcpListener;

        let pid = std::process::id();
        let base = std::env::temp_dir().join(format!("luma_history_remote_sync_{pid}"));
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&base).unwrap();
        let db = LibraryDb::open(&base.join("test.db")).unwrap();
        let thumb_dir = base.join("thumbs");
        std::fs::create_dir_all(&thumb_dir).unwrap();
        let mcp = test_mcp_info();

        // 1. Mock Jellyfin server that records playback sync POST requests
        let received: Arc<Mutex<Vec<String>>> = Arc::new(Mutex::new(Vec::new()));
        let rec_c = received.clone();
        let jf_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let jf_addr = jf_listener.local_addr().unwrap();
        let jf_srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = jf_listener.accept().await else {
                    break;
                };
                let rec = rec_c.clone();
                tokio::spawn(async move {
                    let mut buf = [0u8; 4096];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    if n == 0 {
                        return;
                    }
                    let req = String::from_utf8_lossy(&buf[..n]).to_string();
                    rec.lock().unwrap().push(req);
                    let _ = sock
                        .write_all(
                            b"HTTP/1.1 204 No Content\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                        )
                        .await;
                });
            }
        });

        let jf_sid = db
            .add_source_ex(
                "Mock JF",
                "jellyfin",
                &format!("http://{jf_addr}"),
                "viewer",
                "SyncSecretTok1",
                false,
            )
            .unwrap()
            .id;

        let item_url = format!("http://{jf_addr}/Videos/item-sync-1/stream?static=true");

        // First save triggers Start event immediately
        let r1 = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 1,
                "method": "history.save",
                "params": {
                    "path": item_url,
                    "title": "Sync Test Movie",
                    "position": 10.0,
                    "duration": 1000.0,
                    "sourceId": jf_sid,
                    "completed": false
                }
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(r1["result"]["ok"], true);
        assert_eq!(r1["result"]["remoteSyncScheduled"], true);

        // Immediate second save with small delta is debounced
        let r2 = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 2,
                "method": "history.save",
                "params": {
                    "path": item_url,
                    "title": "Sync Test Movie",
                    "position": 12.0,
                    "duration": 1000.0,
                    "sourceId": jf_sid,
                    "completed": false
                }
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(r2["result"]["ok"], true);
        assert_eq!(r2["result"]["remoteSyncScheduled"], false);

        // Completed save bypasses debounce and posts Stopped
        let r3 = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 3,
                "method": "history.save",
                "params": {
                    "path": item_url,
                    "title": "Sync Test Movie",
                    "position": 995.0,
                    "duration": 1000.0,
                    "sourceId": jf_sid,
                    "completed": true
                }
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(r3["result"]["ok"], true);
        assert_eq!(r3["result"]["remoteSyncScheduled"], true);

        // Wait briefly for spawned tasks to reach mock server
        let deadline = std::time::Instant::now() + Duration::from_secs(3);
        while received.lock().unwrap().len() < 2 && std::time::Instant::now() < deadline {
            tokio::time::sleep(Duration::from_millis(25)).await;
        }
        {
            let reqs = received.lock().unwrap();
            assert!(
                reqs.iter()
                    .any(|r| r.starts_with("POST /Sessions/Playing HTTP/")),
                "Expected Start sync call, got: {reqs:?}"
            );
            assert!(
                reqs.iter()
                    .any(|r| r.starts_with("POST /Sessions/Playing/Stopped HTTP/")),
                "Expected Stopped sync call, got: {reqs:?}"
            );
        }

        // 2. Stalled/hanging remote server must NEVER block history.save
        let hang_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let hang_addr = hang_listener.local_addr().unwrap();
        let hang_srv = tokio::spawn(async move {
            if let Ok((_sock, _)) = hang_listener.accept().await {
                tokio::time::sleep(Duration::from_secs(30)).await;
            }
        });
        let plex_sid = db
            .add_source_ex(
                "Hanging Plex",
                "plex",
                &format!("http://{hang_addr}"),
                "",
                "HangPlexTok",
                false,
            )
            .unwrap()
            .id;

        let t0 = std::time::Instant::now();
        let r_hang = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 4,
                "method": "history.save",
                "params": {
                    "path": format!("http://{hang_addr}/library/parts/1/file.mkv?ratingKey=777"),
                    "title": "Stalled Remote Film",
                    "position": 42.0,
                    "duration": 600.0,
                    "sourceId": plex_sid,
                    "completed": false
                }
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        let elapsed = t0.elapsed();
        assert_eq!(r_hang["result"]["ok"], true);
        assert_eq!(r_hang["result"]["remoteSyncScheduled"], true);
        assert!(
            elapsed < Duration::from_secs(1),
            "history.save must not block on stalled remote server; took {elapsed:?}"
        );

        // 3. Read-only provider (WebDAV) does not schedule remote sync
        let dav_sid = db
            .add_source_ex(
                "ReadOnly WebDAV",
                "webdav",
                "http://127.0.0.1:9/dav",
                "u",
                "p",
                false,
            )
            .unwrap()
            .id;
        let r_dav = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 5,
                "method": "history.save",
                "params": {
                    "path": "http://127.0.0.1:9/dav/movie.mkv",
                    "title": "WebDAV Film",
                    "position": 20.0,
                    "duration": 500.0,
                    "sourceId": dav_sid,
                    "completed": false
                }
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(r_dav["result"]["ok"], true);
        assert_eq!(r_dav["result"]["remoteSyncScheduled"], false);

        jf_srv.abort();
        hang_srv.abort();
        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn dialogue_index_rejects_directory_and_missing_file_on_two_thread_runtime() {
        let nanos = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let base = std::env::temp_dir().join(format!(
            "luma_dialogue_index_async_{}_{nanos}",
            std::process::id()
        ));
        let subdir = base.join("media_dir");
        let missing = base.join("missing.mkv");
        let valid_film = base.join("ValidFilm.mkv");
        let valid_srt = base.join("ValidFilm.en.srt");
        let thumb_dir = base.join("thumbs");
        std::fs::create_dir_all(&subdir).unwrap();
        std::fs::write(&valid_film, b"dummy").unwrap();
        std::fs::write(
            &valid_srt,
            "1\n00:00:01,000 --> 00:00:03,000\nHello from async dialogue index.\n",
        )
        .unwrap();

        let db_path = base.join("library.db");
        let db = LibraryDb::open(&db_path).unwrap();
        let mcp = test_mcp_info();

        // Insert a directory, a missing file, and a valid regular file into the DB for bulk indexing
        let make_item = |p: &Path, title: &str| crate::db::MediaItem {
            path: p.to_string_lossy().to_string(),
            title: title.to_string(),
            container: "mkv".to_string(),
            size_bytes: 128,
            folder_root: base.to_string_lossy().to_string(),
            ..Default::default()
        };
        db.batch_sync_folder(
            &base.to_string_lossy(),
            &[
                make_item(&subdir, "Directory Row"),
                make_item(&missing, "Missing Row"),
                make_item(&valid_film, "Valid Film"),
            ],
        )
        .unwrap();

        let rt = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .unwrap();

        rt.block_on(async {
            // Single-file mode must reject directories (unlike try_exists!) and missing files
            let dir_resp = dispatch_rpc(
                &json!({
                    "jsonrpc": "2.0",
                    "id": 1,
                    "method": "dialogue.index",
                    "params": { "mediaPath": subdir.to_string_lossy(), "allowEmbedded": false }
                })
                .to_string(),
                &db,
                &thumb_dir,
                &mcp,
            )
            .await;
            assert_eq!(dir_resp["result"]["ok"], true);
            assert_eq!(dir_resp["result"]["failed"], 1);
            assert_eq!(dir_resp["result"]["indexed"], 0);
            assert_eq!(dir_resp["result"]["indexedCues"], 0);

            let missing_resp = dispatch_rpc(
                &json!({
                    "jsonrpc": "2.0",
                    "id": 2,
                    "method": "dialogue.index",
                    "params": { "mediaPath": missing.to_string_lossy(), "allowEmbedded": false }
                })
                .to_string(),
                &db,
                &thumb_dir,
                &mcp,
            )
            .await;
            assert_eq!(missing_resp["result"]["ok"], true);
            assert_eq!(missing_resp["result"]["failed"], 1);
            assert_eq!(missing_resp["result"]["indexed"], 0);

            // Bulk mode must count directory + missing as failed (2) and index the valid file (1)
            let bulk_resp = dispatch_rpc(
                &json!({
                    "jsonrpc": "2.0",
                    "id": 3,
                    "method": "dialogue.index",
                    "params": { "allowEmbedded": false }
                })
                .to_string(),
                &db,
                &thumb_dir,
                &mcp,
            )
            .await;
            assert_eq!(bulk_resp["result"]["ok"], true);
            assert_eq!(bulk_resp["result"]["totalScanned"], 3);
            assert_eq!(bulk_resp["result"]["failed"], 2);
            assert_eq!(bulk_resp["result"]["indexed"], 1);
            assert_eq!(bulk_resp["result"]["indexedCues"], 1);
        });

        drop(db);
        let _ = std::fs::remove_dir_all(&base);
    }

    #[tokio::test]
    async fn rpc_include_total_false_omits_total_for_library_and_history() {
        let base = std::env::temp_dir().join(format!(
            "luma-rpc-include-total-{}-{}",
            std::process::id(),
            chrono::Local::now().timestamp_nanos_opt().unwrap_or(0)
        ));
        let _ = std::fs::create_dir_all(&base);
        let db_path = base.join("library.db");
        let thumb_dir = base.join("thumbs");
        let _ = std::fs::create_dir_all(&thumb_dir);
        let db = LibraryDb::open(&db_path).unwrap();
        let mcp = McpRuntimeInfo {
            endpoint: String::new(),
            token_path: String::new(),
            token: String::new(),
            read_only: std::sync::Arc::new(std::sync::atomic::AtomicBool::new(false)),
        };

        let items: Vec<crate::db::MediaItem> = (0..5)
            .map(|i| crate::db::MediaItem {
                path: format!("/vault/inc_{i}.mkv"),
                title: format!("Film {i}"),
                container: "mkv".to_string(),
                size_bytes: 1000 + i as i64 * 100,
                folder_root: "/vault".to_string(),
                ..Default::default()
            })
            .collect();
        db.batch_sync_folder("/vault", &items).unwrap();
        for item in &items {
            db.save_progress(&item.path, &item.title, 120.0, 3600.0, 0, false)
                .unwrap();
        }

        // library.list page 1 (default includeTotal=true) includes "total"
        let lib_p1 = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":1,"method":"library.list","params":{"limit":2,"summary":true}}).to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(lib_p1["result"]["ok"], true);
        assert_eq!(lib_p1["result"]["total"], 5);
        assert_eq!(lib_p1["result"]["hasMore"], true);
        let lib_cursor = lib_p1["result"]["nextCursor"].clone();
        assert!(lib_cursor.is_object());

        // library.list page 2 (includeTotal=false) omits "total"
        let lib_p2 = dispatch_rpc(
            &json!({
                "jsonrpc":"2.0",
                "id":2,
                "method":"library.list",
                "params":{"limit":2,"summary":true,"cursor":lib_cursor,"includeTotal":false}
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(lib_p2["result"]["ok"], true);
        assert!(
            lib_p2["result"].get("total").is_none(),
            "library.list must omit total when includeTotal=false"
        );
        assert_eq!(lib_p2["result"]["items"].as_array().unwrap().len(), 2);
        assert_eq!(lib_p2["result"]["hasMore"], true);

        // history.list page 1 (default includeTotal=true) includes "total"
        let hist_p1 = dispatch_rpc(
            &json!({"jsonrpc":"2.0","id":3,"method":"history.list","params":{"limit":2,"summary":true}}).to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(hist_p1["result"]["ok"], true);
        assert_eq!(hist_p1["result"]["total"], 5);
        assert_eq!(hist_p1["result"]["hasMore"], true);
        let hist_cursor = hist_p1["result"]["nextCursor"].clone();
        assert!(hist_cursor.is_object());

        // history.list page 2 (includeTotal=false) omits "total"
        let hist_p2 = dispatch_rpc(
            &json!({
                "jsonrpc":"2.0",
                "id":4,
                "method":"history.list",
                "params":{"limit":2,"summary":true,"cursor":hist_cursor,"includeTotal":false}
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(hist_p2["result"]["ok"], true);
        assert!(
            hist_p2["result"].get("total").is_none(),
            "history.list must omit total when includeTotal=false"
        );
        assert_eq!(hist_p2["result"]["items"].as_array().unwrap().len(), 2);
        assert_eq!(hist_p2["result"]["hasMore"], true);

        drop(db);
        let _ = std::fs::remove_dir_all(&base);
    }

    #[tokio::test]
    async fn api_iptv_keyset_pagination_meta_and_toggle_fav_roundtrip() {
        let pid = std::process::id();
        let db_path = std::env::temp_dir().join(format!("luma_api_iptv_keyset_{pid}.db"));
        let td = std::env::temp_dir().join(format!("luma_api_iptv_keyset_thumbs_{pid}"));
        let _ = std::fs::remove_file(&db_path);
        let db = LibraryDb::open(&db_path).unwrap();
        let mcp = test_mcp_info();

        let m3u = "#EXTM3U x-tvg-url=\"https://epg.example.com/guide.xml\"\n\
                   #EXTINF:-1 tvg-id=\"ch1\" catchup=\"default\" group-title=\"News\",News 1\n\
                   http://example.com/1.m3u8\n\
                   #EXTINF:-1 tvg-id=\"ch2\" catchup=\"shift\" group-title=\"News\",News 2\n\
                   http://example.com/2.m3u8\n\
                   #EXTINF:-1 tvg-id=\"ch3\" group-title=\"Sports\",Sports 1\n\
                   http://example.com/3.m3u8\n\
                   #EXTINF:-1 tvg-id=\"ch4\" group-title=\"Sports\",Sports 2\n\
                   http://example.com/4.m3u8\n\
                   #EXTINF:-1 tvg-id=\"ch5\" group-title=\"Cinema\",Cinema 1\n\
                   http://example.com/5.m3u8\n";
        let imp = dispatch_rpc(
            &json!({ "jsonrpc": "2.0", "id": 1, "method": "iptv.import", "params": { "source": m3u } }).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(imp["result"]["imported"], 5);

        // 1. Empty params {} remains backward-compatible and returns groups, total, and full fields
        let empty_resp = dispatch_rpc(
            &json!({ "jsonrpc": "2.0", "id": 2, "method": "iptv.list", "params": {} }).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(empty_resp["result"]["ok"], true);
        assert_eq!(empty_resp["result"]["total"], 5);
        assert_eq!(empty_resp["result"]["hasMore"], false);
        assert_eq!(
            empty_resp["result"]["channels"].as_array().unwrap().len(),
            5
        );
        assert!(empty_resp["result"]["groups"].as_array().unwrap().len() >= 4);
        let ch0 = &empty_resp["result"]["channels"][0];
        assert_eq!(ch0["tvgId"], "ch1");
        assert_eq!(ch0["epgUrl"], "https://epg.example.com/guide.xml");
        assert_eq!(ch0["catchup"], "default");

        // 2. limit=0 count-only call returns 0 channels, exact total, and hasMore=true
        let count_only = dispatch_rpc(
            &json!({ "jsonrpc": "2.0", "id": 3, "method": "iptv.list", "params": { "limit": 0 } })
                .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(count_only["result"]["ok"], true);
        assert_eq!(
            count_only["result"]["channels"].as_array().unwrap().len(),
            0
        );
        assert_eq!(count_only["result"]["total"], 5);
        assert_eq!(count_only["result"]["hasMore"], true);

        // 3. iptv.toggle_fav returns new isFavorite boolean state
        let ch5_id = empty_resp["result"]["channels"][4]["id"].as_i64().unwrap();
        let fav_on = dispatch_rpc(
            &json!({ "jsonrpc": "2.0", "id": 4, "method": "iptv.toggle_fav", "params": { "id": ch5_id } }).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(fav_on["result"]["ok"], true);
        assert_eq!(fav_on["result"]["isFavorite"], true);

        let fav_off = dispatch_rpc(
            &json!({ "jsonrpc": "2.0", "id": 5, "method": "iptv.toggle_fav", "params": { "id": ch5_id } }).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(fav_off["result"]["ok"], true);
        assert_eq!(fav_off["result"]["isFavorite"], false);

        // Re-favorite ch5 and ch3 so favorites sit before non-favorites
        let ch3_id = empty_resp["result"]["channels"][2]["id"].as_i64().unwrap();
        for cid in [ch5_id, ch3_id] {
            let r = dispatch_rpc(
                &json!({ "jsonrpc": "2.0", "id": 6, "method": "iptv.toggle_fav", "params": { "id": cid } }).to_string(),
                &db,
                &td,
                &mcp,
            )
            .await;
            assert_eq!(r["result"]["isFavorite"], true);
        }

        // 4. Keyset pagination with includeMeta=false on pages > 0 matches full list exactly
        let mut collected_ids: Vec<i64> = Vec::new();
        let p0 = dispatch_rpc(
            &json!({ "jsonrpc": "2.0", "id": 10, "method": "iptv.list", "params": { "limit": 2, "offset": 0, "includeMeta": true } }).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(p0["result"]["total"], 5);
        assert!(p0["result"]["groups"].is_array());
        assert_eq!(p0["result"]["hasMore"], true);
        let p0_chs = p0["result"]["channels"].as_array().unwrap();
        assert_eq!(p0_chs.len(), 2);
        for c in p0_chs {
            collected_ids.push(c["id"].as_i64().unwrap());
        }

        let mut after_fav = p0_chs.last().unwrap()["isFavorite"].as_bool().unwrap();
        let mut after_id = p0_chs.last().unwrap()["id"].as_i64().unwrap();
        assert!(after_fav, "page 0 ends exactly on the last favorite");

        loop {
            let pn = dispatch_rpc(
                &json!({
                    "jsonrpc": "2.0",
                    "id": 11,
                    "method": "iptv.list",
                    "params": { "limit": 2, "afterFav": after_fav, "afterId": after_id, "includeMeta": false }
                })
                .to_string(),
                &db,
                &td,
                &mcp,
            )
            .await;
            assert_eq!(pn["result"]["ok"], true);
            assert!(pn["result"].get("groups").is_none());
            assert!(pn["result"].get("total").is_none());
            let chs = pn["result"]["channels"].as_array().unwrap();
            for c in chs {
                collected_ids.push(c["id"].as_i64().unwrap());
            }
            if !pn["result"]["hasMore"].as_bool().unwrap() {
                break;
            }
            after_fav = chs.last().unwrap()["isFavorite"].as_bool().unwrap();
            after_id = chs.last().unwrap()["id"].as_i64().unwrap();
        }

        let full = dispatch_rpc(
            &json!({ "jsonrpc": "2.0", "id": 12, "method": "iptv.list", "params": { "limit": 50, "offset": 0 } }).to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        let expected_ids: Vec<i64> = full["result"]["channels"]
            .as_array()
            .unwrap()
            .iter()
            .map(|c| c["id"].as_i64().unwrap())
            .collect();
        assert_eq!(collected_ids, expected_ids);

        drop(db);
        let _ = std::fs::remove_file(&db_path);
        let _ = std::fs::remove_file(format!("{}-wal", db_path.to_string_lossy()));
        let _ = std::fs::remove_file(format!("{}-shm", db_path.to_string_lossy()));
    }

    #[tokio::test]
    async fn library_scan_rpc_reports_depth_limited_and_complete_fields() {
        let base = std::env::temp_dir().join(format!(
            "luma_api_scan_depth_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap_or_default()
                .as_nanos()
        ));
        let _ = std::fs::remove_dir_all(&base);
        let deep_root = base.join("deep_lib");
        let deep_leaf = deep_root.join("d1/d2/d3/d4/d5/d6/d7/d8/d9");
        std::fs::create_dir_all(&deep_leaf).unwrap();
        std::fs::write(deep_root.join("Top.2024.mkv"), b"top_bytes").unwrap();
        std::fs::write(deep_leaf.join("Deep.2025.mkv"), b"deep_bytes").unwrap();

        let ok_root = base.join("ok_lib");
        let ok_leaf = ok_root.join("d1/d2/d3/d4/d5/d6/d7");
        std::fs::create_dir_all(&ok_leaf).unwrap();
        std::fs::write(ok_leaf.join("AtDepth8.2024.mkv"), b"ok_bytes").unwrap();

        let td = base.join("thumbs");
        let db = LibraryDb::open(&base.join("test.db")).unwrap();
        let mcp = test_mcp_info();

        let deep_resp = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 101,
                "method": "library.scan",
                "params": { "path": deep_root.to_string_lossy() }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(deep_resp["result"]["ok"], false);
        assert_eq!(deep_resp["result"]["incomplete"], true);
        assert_eq!(deep_resp["result"]["depthLimited"], true);
        assert_eq!(deep_resp["result"]["depthLimitedDirs"], 1);
        assert!(
            !deep_resp["result"]["error"]
                .as_str()
                .unwrap_or("")
                .is_empty()
        );

        let ok_resp = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 102,
                "method": "library.scan",
                "params": { "path": ok_root.to_string_lossy() }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(ok_resp["result"]["ok"], true);
        assert_eq!(ok_resp["result"]["incomplete"], false);
        assert_eq!(ok_resp["result"]["depthLimited"], false);
        assert_eq!(ok_resp["result"]["depthLimitedDirs"], 0);

        drop(db);
        let _ = std::fs::remove_dir_all(&base);
    }

    fn baseline_similar_color(
        db: &LibraryDb,
        target_path: &str,
        target_hex: &str,
        limit: usize,
    ) -> Vec<crate::db::MediaItem> {
        let all = db.list_media_with_accent().unwrap();
        let seed_hex = if target_hex.starts_with('#') && target_hex.len() >= 7 {
            target_hex.to_string()
        } else {
            db.get_media_accent_by_path(target_path).unwrap_or_default()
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
    }

    #[tokio::test]
    async fn similar_color_topk_matches_baseline_and_skips_discarded_hydration() {
        let dir = std::env::temp_dir().join(format!(
            "luma_similar_color_topk_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap_or_default()
                .as_nanos()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db = LibraryDb::open(&dir.join("lib.db")).unwrap();
        let td = dir.join("thumbs");
        let mcp = McpRuntimeInfo {
            endpoint: "http://127.0.0.1:0/mcp".into(),
            token_path: dir.join("tok").to_string_lossy().into(),
            token: "test-tok".into(),
            read_only: Arc::new(AtomicBool::new(false)),
        };

        // Seed 1,250 local accented items including intentional color ties, extras,
        // and rich JSON columns (badges, genres, actors) to exercise tie-breaking and hydration.
        let mut items = Vec::with_capacity(1250);
        for i in 0..1250usize {
            let color = match i {
                // Exact seed color ties across normal films and an extra
                12 | 417 | 999 => "#d4a853".to_string(),
                // Near-seed ties
                50 | 750 => "#d5a954".to_string(),
                // Seed reference film itself
                600 => "#d4a853".to_string(),
                _ => {
                    let r = ((i * 53 + 17) % 256) as u8;
                    let g = ((i * 97 + 41) % 256) as u8;
                    let b = ((i * 131 + 73) % 256) as u8;
                    format!("#{r:02x}{g:02x}{b:02x}")
                }
            };
            items.push(crate::db::MediaItem {
                path: format!("/colorlib/film_{i:04}.mkv"),
                title: format!("Color Film {i:04}"),
                year: Some(1970 + (i % 55) as i32),
                container: "mkv".into(),
                badges: vec!["4K".into(), "HDR10".into(), "FLAC".into()],
                genres: vec!["Drama".into(), "Mystery".into()],
                actors: vec!["Lead One".into(), "Lead Two".into()],
                overview: format!("Detailed synopsis for film {i:04}"),
                size_bytes: 1_000_000 + i as i64,
                folder_root: "/colorlib".into(),
                is_extra: i == 999 || i % 37 == 0,
                accent_color: color,
                ..Default::default()
            });
        }
        db.batch_sync_folder("/colorlib", &items).unwrap();

        // Add remote accented item that must never appear in results
        db.batch_sync_folder(
            "__remote__",
            &[crate::db::MediaItem {
                path: "http://remote.example/exact.mkv".into(),
                title: "Remote Exact".into(),
                container: "mkv".into(),
                folder_root: "__remote__".into(),
                accent_color: "#d4a853".into(),
                ..Default::default()
            }],
        )
        .unwrap();

        let ref_path = "/colorlib/film_0600.mkv";

        // 1. Compare top-5 and top-24 by explicit hex and by reference path against baseline
        for (path_arg, hex_arg, limit) in [
            (ref_path, "#d4a853", 5usize),
            (ref_path, "", 5usize),
            ("", "#3388cc", 24usize),
            (ref_path, "#d4a853", 24usize),
        ] {
            let expected = baseline_similar_color(&db, path_arg, hex_arg, limit);

            crate::db::reset_map_media_row_calls();
            let actual = find_similar_color_media(&db, path_arg, hex_arg, limit).unwrap();
            let hydrated_rows = crate::db::map_media_row_calls();

            assert_eq!(
                hydrated_rows,
                actual.len(),
                "discarded candidate rows must never be passed through map_media_row"
            );
            assert_eq!(actual.len(), expected.len());
            let actual_ids: Vec<i64> = actual.iter().map(|m| m.id).collect();
            let expected_ids: Vec<i64> = expected.iter().map(|m| m.id).collect();
            assert_eq!(
                actual_ids, expected_ids,
                "top-K ranking/tie-breaking diverged for path={path_arg:?} hex={hex_arg:?} limit={limit}"
            );
            for (a, e) in actual.iter().zip(expected.iter()) {
                assert_eq!(a.path, e.path);
                assert_eq!(a.accent_color, e.accent_color);
                assert_eq!(a.badges, e.badges);
                assert_eq!(a.genres, e.genres);
                assert_eq!(a.actors, e.actors);
            }
        }

        // 2. Verify JSON-RPC `library.similar_color` response shape & exact parity
        let expected_rpc = baseline_similar_color(&db, ref_path, "#d4a853", 5);
        let rpc = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 91,
                "method": "library.similar_color",
                "params": { "path": ref_path, "hex": "#d4a853", "limit": 5 }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(rpc["result"]["ok"], true);
        let rpc_items = rpc["result"]["items"].as_array().unwrap();
        assert_eq!(rpc_items.len(), 5);
        for (got, exp) in rpc_items.iter().zip(expected_rpc.iter()) {
            assert_eq!(got["id"], exp.id);
            assert_eq!(got["path"], exp.path);
            assert_eq!(got["accentColor"], exp.accent_color);
        }

        // 3. Invalid seed returns empty without scanning/hydrating any rows
        crate::db::reset_map_media_row_calls();
        let empty = find_similar_color_media(&db, "/missing.mkv", "invalid", 5).unwrap();
        assert!(empty.is_empty());
        assert_eq!(crate::db::map_media_row_calls(), 0);

        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    #[ignore = "performance benchmark run manually with --release -- --ignored --nocapture"]
    fn bench_similar_color_10k_before_vs_after() {
        let dir = std::env::temp_dir().join(format!(
            "luma_similar_color_bench10k_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap_or_default()
                .as_nanos()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db = LibraryDb::open(&dir.join("bench10k.db")).unwrap();

        let mut items = Vec::with_capacity(10_000);
        for i in 0..10_000usize {
            let r = ((i * 37 + 13) % 256) as u8;
            let g = ((i * 73 + 29) % 256) as u8;
            let b = ((i * 109 + 59) % 256) as u8;
            items.push(crate::db::MediaItem {
                path: format!("/bench10k/movie_{i:05}.mkv"),
                title: format!("Benchmark Cinema Title {i:05}"),
                year: Some(1960 + (i % 66) as i32),
                container: "mkv".into(),
                badges: vec![
                    "4K".into(),
                    "DV".into(),
                    "HDR10+".into(),
                    "ATMOS".into(),
                    "HEVC".into(),
                ],
                genres: vec!["Drama".into(), "Thriller".into(), "Sci-Fi".into()],
                actors: vec![
                    "Actor Alpha".into(),
                    "Actor Beta".into(),
                    "Actor Gamma".into(),
                    "Actor Delta".into(),
                ],
                director: format!("Director {:03}", i % 200),
                studio: format!("Studio {:02}", i % 50),
                overview: format!(
                    "An atmospheric feature film exploring memory, light, and color in chapter {i:05} with rich archival restoration notes."
                ),
                size_bytes: 25_000_000_000 + i as i64,
                folder_root: "/bench10k".into(),
                accent_color: format!("#{r:02x}{g:02x}{b:02x}"),
                ..Default::default()
            });
        }
        db.batch_sync_folder("/bench10k", &items).unwrap();

        let ref_path = "/bench10k/movie_04200.mkv";
        let seed_hex = "#d4a853";
        let limit = 5usize;
        let iters = 30usize;

        // Warmup & parity check
        let exp = baseline_similar_color(&db, ref_path, seed_hex, limit);
        let got = find_similar_color_media(&db, ref_path, seed_hex, limit).unwrap();
        assert_eq!(
            exp.iter().map(|m| m.id).collect::<Vec<_>>(),
            got.iter().map(|m| m.id).collect::<Vec<_>>()
        );

        let mut before_ms = Vec::with_capacity(iters);
        for _ in 0..iters {
            let t0 = std::time::Instant::now();
            let res = baseline_similar_color(&db, ref_path, seed_hex, limit);
            std::hint::black_box(&res);
            before_ms.push(t0.elapsed().as_secs_f64() * 1000.0);
        }

        let mut after_ms = Vec::with_capacity(iters);
        for _ in 0..iters {
            let t0 = std::time::Instant::now();
            let res = find_similar_color_media(&db, ref_path, seed_hex, limit).unwrap();
            std::hint::black_box(&res);
            after_ms.push(t0.elapsed().as_secs_f64() * 1000.0);
        }

        before_ms.sort_by(|a, b| a.total_cmp(b));
        after_ms.sort_by(|a, b| a.total_cmp(b));
        let before_med = before_ms[iters / 2];
        let after_med = after_ms[iters / 2];
        let before_mean = before_ms.iter().sum::<f64>() / iters as f64;
        let after_mean = after_ms.iter().sum::<f64>() / iters as f64;
        println!(
            "BENCH_10K_LIMIT_{limit}: before_median={before_med:.2}ms before_mean={before_mean:.2}ms | after_median={after_med:.2}ms after_mean={after_mean:.2}ms | speedup={:.2}x",
            before_med / after_med
        );

        drop(db);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn tickets_update_returns_resolved_accent_color() {
        let dir = std::env::temp_dir().join(format!(
            "luma_ticket_update_accent_test_{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let db = LibraryDb::open(&dir.join("test.db")).unwrap();
        let td = dir.join("thumbs");
        std::fs::create_dir_all(&td).unwrap();
        let mcp = test_mcp_info();

        let created = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 1,
                "method": "tickets.create",
                "params": {
                    "path": "/movies/accent_demo.mkv",
                    "title": "Accent Demo",
                    "rating": 4,
                    "note": "Initial"
                }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(created["result"]["ok"], true);
        let tid = created["result"]["ticket"]["id"].as_i64().unwrap();

        // 1. Explicit accentColor is echoed back alongside ok and updated
        let explicit = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 2,
                "method": "tickets.update",
                "params": {
                    "id": tid,
                    "note": "Explicit accent",
                    "accentColor": "#2266aa"
                }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(explicit["result"]["ok"], true);
        assert_eq!(explicit["result"]["updated"], true);
        assert_eq!(explicit["result"]["accentColor"], "#2266aa");

        // 2. Updating note without stillPath/accentColor preserves ok and updated and omits accentColor
        let note_only = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 3,
                "method": "tickets.update",
                "params": {
                    "id": tid,
                    "note": "Note only"
                }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(note_only["result"]["ok"], true);
        assert_eq!(note_only["result"]["updated"], true);
        assert!(note_only["result"].get("accentColor").is_none());

        // 3. Updating stillPath with a real PNG still returns the extracted accentColor
        let png_path = td.join("solid_red.png");
        // Valid 1x1 solid red PNG (#ff0000)
        let png_bytes: &[u8] = &[
            0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48,
            0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00,
            0x00, 0x90, 0x77, 0x53, 0xDE, 0x00, 0x00, 0x00, 0x0C, 0x49, 0x44, 0x41, 0x54, 0x78,
            0x9C, 0x63, 0xF8, 0xCF, 0xC0, 0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0xC9, 0xFE, 0x92,
            0xEF, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
        ];
        std::fs::write(&png_path, png_bytes).unwrap();
        let with_still = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 4,
                "method": "tickets.update",
                "params": {
                    "id": tid,
                    "stillPath": png_path.to_string_lossy()
                }
            })
            .to_string(),
            &db,
            &td,
            &mcp,
        )
        .await;
        assert_eq!(with_still["result"]["ok"], true);
        assert_eq!(with_still["result"]["updated"], true);
        let extracted = with_still["result"]["accentColor"]
            .as_str()
            .expect("tickets.update with valid stillPath must return extracted accentColor");
        assert!(
            extracted.starts_with('#') && extracted.len() == 7,
            "Expected #rrggbb accentColor, got {extracted}"
        );

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn idle_reclamation_runs_after_single_client_drain_and_library_scan() {
        let base = std::env::temp_dir().join(format!(
            "luma_idle_reclaim_test_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let media_dir = base.join("media");
        let thumb_dir = base.join("thumbs");
        let sock_dir = base.join("run");
        std::fs::create_dir_all(&media_dir).unwrap();
        std::fs::create_dir_all(&thumb_dir).unwrap();
        let db = LibraryDb::open(&base.join("library.db")).unwrap();
        let mcp = McpRuntimeInfo {
            endpoint: String::new(),
            token_path: String::new(),
            token: String::new(),
            read_only: Arc::new(AtomicBool::new(false)),
        };

        // 1. Completed library.scan triggers post-work reclamation
        let before_scan = idle_reclaim_count();
        let scan_resp = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 1,
                "method": "library.scan",
                "params": { "path": media_dir.to_string_lossy() }
            })
            .to_string(),
            &db,
            &thumb_dir,
            &mcp,
        )
        .await;
        assert_eq!(scan_resp["result"]["ok"], true);
        assert!(
            idle_reclaim_count() > before_scan,
            "completed library.scan must trigger idle memory reclamation"
        );

        // 2. Single-client Unix RPC connection drain triggers idle reclamation without a 32-conn burst
        let sock_path = sock_dir.join("hub.sock");
        let srv = tokio::spawn(run_unix_rpc_server(
            sock_path.clone(),
            db.clone(),
            thumb_dir.clone(),
            mcp.clone(),
        ));
        let mut client = None;
        for _ in 0..50 {
            if let Ok(stream) = UnixStream::connect(&sock_path).await {
                client = Some(stream);
                break;
            }
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
        let mut stream = client.expect("connect to test Unix RPC server");
        let before_drain = idle_reclaim_count();
        stream
            .write_all(b"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"hub.ping\",\"params\":{}}\n")
            .await
            .unwrap();
        stream.flush().await.unwrap();
        let mut reader = BufReader::new(stream);
        let mut resp_line = String::new();
        reader.read_line(&mut resp_line).await.unwrap();
        assert!(resp_line.contains("\"status\":\"ok\""), "got: {resp_line}");
        // Drop the single client connection and wait for drain reclamation
        drop(reader);

        tokio::time::timeout(Duration::from_secs(3), async {
            while idle_reclaim_count() <= before_drain {
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .expect("single-client drain must trigger idle memory reclamation");

        srv.abort();
        let _ = std::fs::remove_dir_all(&base);
    }
}
