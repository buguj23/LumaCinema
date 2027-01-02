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
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::time::Duration;
use tokio::io::{AsyncBufRead, AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::{UnixListener, UnixStream};
use tokio::sync::{Semaphore, oneshot};

mod iptv;
mod library;
mod providers;
mod subtitles;
mod system;
#[cfg(test)]
mod tests;
mod tickets;

const MAX_RPC_LINE_BYTES: usize = 1024 * 1024; // 1 MiB cap per JSON-RPC request
const MAX_RPC_RESPONSE_BYTES: usize = 12 * 1024 * 1024; // 12 MiB cap (headroom under client's 16 MiB)
const MAX_CONCURRENT_RPC_TASKS: usize = 32;
const MAX_HEALTH_RPC_TASKS: usize = 16;
const MAX_SLOW_DIALOGUE_TASKS: usize = 2;
const MAX_INFLIGHT_PER_CONNECTION: usize = 8;
const DEFAULT_MAX_CONCURRENT_CONNECTIONS: usize = 256;
const DEFAULT_CLIENT_IDLE_TIMEOUT_SECS: u64 = 300;
const DEFAULT_INACTIVITY_RECLAIM_SECS: u64 = 60;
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

fn configured_inactivity_reclaim_delay() -> Duration {
    let secs = std::env::var("LUMA_HUB_INACTIVITY_RECLAIM_SECS")
        .ok()
        .and_then(|v| v.trim().parse::<u64>().ok())
        .map(|n| n.clamp(1, 86_400))
        .unwrap_or(DEFAULT_INACTIVITY_RECLAIM_SECS);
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

/// Coordinates one-shot RPC-inactivity memory reclamation alongside connection-drain reclamation.
///
/// Tracks substantive (non-health) RPC activity with a lock-free atomic generation counter so
/// periodic `hub.ping` watchdog checks never block or reset idle memory reclamation, while
/// ensuring `reclaim_idle_memory` runs at most once per idle period (no polling loop and no
/// redundant reclaim when all clients later disconnect).
struct IdleReclaimState {
    activity_gen: AtomicU64,
    reclaimed_gen: AtomicU64,
    in_flight: AtomicUsize,
    pending_timer: std::sync::Mutex<Option<tokio::task::JoinHandle<()>>>,
    reclaim_delay: Duration,
    #[cfg(test)]
    reclaim_count: Arc<AtomicUsize>,
}

impl IdleReclaimState {
    fn new(reclaim_delay: Duration, #[cfg(test)] reclaim_count: Arc<AtomicUsize>) -> Self {
        Self {
            // Start at generation 1 so a client that connects, sends only `hub.ping`, and
            // disconnects still triggers the single-client drain reclaim once.
            activity_gen: AtomicU64::new(1),
            reclaimed_gen: AtomicU64::new(0),
            in_flight: AtomicUsize::new(0),
            pending_timer: std::sync::Mutex::new(None),
            reclaim_delay,
            #[cfg(test)]
            reclaim_count,
        }
    }

    fn cancel_pending_timer(&self) {
        let mut guard = self
            .pending_timer
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if let Some(handle) = guard.take() {
            handle.abort();
        }
    }

    fn try_claim_reclaim(&self, target_gen: u64) -> bool {
        let mut prev = self.reclaimed_gen.load(Ordering::Acquire);
        loop {
            if prev >= target_gen {
                return false;
            }
            match self.reclaimed_gen.compare_exchange_weak(
                prev,
                target_gen,
                Ordering::AcqRel,
                Ordering::Acquire,
            ) {
                Ok(_) => return true,
                Err(actual) => prev = actual,
            }
        }
    }

    fn begin_substantive(self: &Arc<Self>, db: LibraryDb) -> SubstantiveActivityGuard {
        self.in_flight.fetch_add(1, Ordering::AcqRel);
        self.activity_gen.fetch_add(1, Ordering::AcqRel);
        self.cancel_pending_timer();
        SubstantiveActivityGuard {
            state: Arc::clone(self),
            db: Some(db),
        }
    }

    fn arm_inactivity_timer(self: &Arc<Self>, db: LibraryDb, expected_gen: u64) {
        let Ok(handle_rt) = tokio::runtime::Handle::try_current() else {
            return;
        };
        let state = Arc::clone(self);
        let delay = self.reclaim_delay;
        let task = handle_rt.spawn(async move {
            tokio::time::sleep(delay).await;
            if state.in_flight.load(Ordering::Acquire) != 0 {
                return;
            }
            if state.activity_gen.load(Ordering::Acquire) != expected_gen {
                return;
            }
            if !state.try_claim_reclaim(expected_gen) {
                return;
            }
            let _ = tokio::task::spawn_blocking(move || {
                reclaim_idle_memory(&db);
            })
            .await;
            #[cfg(test)]
            state.reclaim_count.fetch_add(1, Ordering::Release);
        });
        let mut guard = self
            .pending_timer
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if let Some(prev) = guard.replace(task) {
            prev.abort();
        }
    }

    async fn reclaim_on_drain(&self, db: LibraryDb) {
        if self.in_flight.load(Ordering::Acquire) != 0 {
            return;
        }
        self.cancel_pending_timer();
        let current_gen = self.activity_gen.load(Ordering::Acquire);
        if !self.try_claim_reclaim(current_gen) {
            return;
        }
        let _ = tokio::task::spawn_blocking(move || {
            reclaim_idle_memory(&db);
        })
        .await;
        #[cfg(test)]
        self.reclaim_count.fetch_add(1, Ordering::Release);
    }
}

impl Drop for IdleReclaimState {
    fn drop(&mut self) {
        self.cancel_pending_timer();
    }
}

struct SubstantiveActivityGuard {
    state: Arc<IdleReclaimState>,
    db: Option<LibraryDb>,
}

impl Drop for SubstantiveActivityGuard {
    fn drop(&mut self) {
        let remaining = self
            .state
            .in_flight
            .fetch_sub(1, Ordering::AcqRel)
            .saturating_sub(1);
        if remaining == 0
            && let Some(db) = self.db.take()
        {
            let expected_gen = self.state.activity_gen.load(Ordering::Acquire);
            self.state.arm_inactivity_timer(db, expected_gen);
        }
    }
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

pub const STARTUP_ENRICHMENT_DELAY: Duration = Duration::from_millis(250);

/// Waits for the Unix RPC server to finish binding (`ready_rx`), pauses briefly so initial
/// player RPCs run uncontended, then warms reader connections / item count and spawns
/// startup FFmpeg enrichment for local files missing artwork.
pub fn spawn_post_bind_enrichment(
    ready_rx: oneshot::Receiver<()>,
    delay: Duration,
    db: LibraryDb,
    thumb_dir: PathBuf,
) -> tokio::task::JoinHandle<()> {
    spawn_post_bind_task(ready_rx, delay, move || {
        let db_bg = db.clone();
        let td_bg = thumb_dir.clone();
        tokio::task::spawn_blocking(move || {
            db_bg.warm_readers();
            let _ = db_bg.item_count();
            for p in db_bg.list_local_paths_missing_artwork(16) {
                scanner::spawn_single_media_enrichment(
                    db_bg.clone(),
                    PathBuf::from(p),
                    td_bg.clone(),
                );
            }
        });
    })
}

pub(crate) fn spawn_post_bind_task<F>(
    ready_rx: oneshot::Receiver<()>,
    delay: Duration,
    task: F,
) -> tokio::task::JoinHandle<()>
where
    F: FnOnce() + Send + 'static,
{
    tokio::spawn(async move {
        if ready_rx.await.is_err() {
            return;
        }
        if !delay.is_zero() {
            tokio::time::sleep(delay).await;
        }
        task();
    })
}

#[cfg(test)]
pub async fn run_unix_rpc_server(
    sock_path: PathBuf,
    db: LibraryDb,
    thumb_dir: PathBuf,
    mcp_info: McpRuntimeInfo,
) -> std::io::Result<()> {
    run_unix_rpc_server_with_ready(sock_path, db, thumb_dir, mcp_info, None).await
}

pub async fn run_unix_rpc_server_with_ready(
    sock_path: PathBuf,
    db: LibraryDb,
    thumb_dir: PathBuf,
    mcp_info: McpRuntimeInfo,
    ready_tx: Option<oneshot::Sender<()>>,
) -> std::io::Result<()> {
    run_unix_rpc_server_with_reclaim_delay(
        sock_path,
        db,
        thumb_dir,
        mcp_info,
        ready_tx,
        configured_inactivity_reclaim_delay(),
        #[cfg(test)]
        Arc::new(AtomicUsize::new(0)),
    )
    .await
}

async fn run_unix_rpc_server_with_reclaim_delay(
    sock_path: PathBuf,
    db: LibraryDb,
    thumb_dir: PathBuf,
    mcp_info: McpRuntimeInfo,
    ready_tx: Option<oneshot::Sender<()>>,
    inactivity_reclaim_delay: Duration,
    #[cfg(test)] reclaim_count: Arc<AtomicUsize>,
) -> std::io::Result<()> {
    let listener = bind_private_unix_socket(&sock_path).await?;
    eprintln!(
        "[luma-hub] Unix JSON-RPC listening on {}",
        sock_path.display()
    );
    crate::sandbox::sd_notify_ready();
    if let Some(tx) = ready_tx {
        let _ = tx.send(());
    }

    let max_conns = configured_max_connections();
    let idle_timeout = configured_idle_timeout();
    let conn_cap_sem = Arc::new(Semaphore::new(max_conns));
    let active_conns = Arc::new(AtomicUsize::new(0));
    let rpc_sem = Arc::new(Semaphore::new(MAX_CONCURRENT_RPC_TASKS));
    let health_sem = Arc::new(Semaphore::new(MAX_HEALTH_RPC_TASKS));
    let slow_dialogue_sem = Arc::new(Semaphore::new(MAX_SLOW_DIALOGUE_TASKS));
    let reclaim_state = Arc::new(IdleReclaimState::new(
        inactivity_reclaim_delay,
        #[cfg(test)]
        reclaim_count,
    ));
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
        let reclaim_clone = reclaim_state.clone();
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
                reclaim_clone.clone(),
            )
            .await;
            drop(conn_permit);
            let rem = active_clone
                .fetch_sub(1, Ordering::AcqRel)
                .saturating_sub(1);
            // Reclaim idle SQLite page caches and glibc heap pages once all clients drain,
            // skipping redundant runs if inactivity reclamation already ran since the last RPC.
            if rem == 0 {
                reclaim_clone.reclaim_on_drain(db_reclaim).await;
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
    reclaim_state: Arc<IdleReclaimState>,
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
        let activity_guard = reclaim_state.begin_substantive(db_c.clone());
        tokio::spawn(async move {
            let _activity_guard = activity_guard;
            let Ok(permit) = sem_for_task.acquire_owned().await else {
                drop(conn_permit);
                return;
            };
            // Bound only query execution with the global permit; release it BEFORE serializing
            // and writing the response so a slow/non-reading client never starves other clients.
            let resp = dispatch_rpc_value(req_val, &db_c, &td_c, &mcp_c).await;
            drop(permit);
            drop(_activity_guard);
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

    let result_opt = if let Some(r) = system::handle(method, &params, db, thumb_dir, mcp_info).await
    {
        Some(r)
    } else if let Some(r) = library::handle(method, &params, db, thumb_dir).await {
        Some(r)
    } else if let Some(r) = tickets::handle(method, &params, db, thumb_dir).await {
        Some(r)
    } else if let Some(r) = providers::handle(method, &params, db).await {
        Some(r)
    } else if let Some(r) = iptv::handle(method, &params, db).await {
        Some(r)
    } else {
        subtitles::handle(method, &params, db, thumb_dir).await
    };

    let Some(result) = result_opt else {
        return json!({
            "jsonrpc": "2.0",
            "id": id,
            "error": { "code": -32601, "message": format!("Unknown method: {}", method) }
        });
    };

    json!({
        "jsonrpc": "2.0",
        "id": id,
        "result": result
    })
}
