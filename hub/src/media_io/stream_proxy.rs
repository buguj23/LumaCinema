//! Ephemeral CSPRNG-token loopback HTTP/1.1 streaming proxy (`MediaStreamProxy`).
//!
//! Serves registered `ConcurrentRangeCache` instances over `http://127.0.0.1:<ephemeral>/s/<token>`
//! with full `HEAD`, `GET`, `Range` / `206 Partial Content` / `416`, HTTP/1.1 `keep-alive`,
//! strict loopback `Host` & `Origin` validation, sliding TTL expiry, and zero credential exposure
//! outside `luma-hub`.

use crate::media_io::memory_budget::CacheMemoryBudget;
use crate::media_io::range_cache::{
    ChunkAccounting, ConcurrentRangeCache, RangeCacheConfig, RangeCacheStats,
};
use crate::media_io::{MediaByteSource, StreamMetadata};
use std::collections::HashMap;
use std::ops::Deref;
use std::sync::{Arc, Mutex as StdMutex};
use std::time::{Duration, Instant};
use subtle::ConstantTimeEq;
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{Notify, OnceCell, RwLock, Semaphore};

const MAX_REGISTERED_STREAMS: usize = 64;
const MAX_CONCURRENT_PROXY_CONNS: usize = 64;
const MAX_REQUEST_HEADER_BYTES: usize = 16 * 1024;
const MAX_KEEPALIVE_REQUESTS: usize = 512;
const DEFAULT_STREAM_TTL: Duration = Duration::from_secs(30 * 60);
const REQUEST_READ_TIMEOUT: Duration = Duration::from_secs(10);
const RESPONSE_WRITE_TIMEOUT: Duration = Duration::from_secs(30);

#[derive(Clone)]
struct StreamEntry {
    token: String,
    cache: Arc<ConcurrentRangeCache>,
    cache_profile: String,
    activity: Arc<StdMutex<StreamActivity>>,
}

struct StreamActivity {
    last_touched: Instant,
    active_requests: usize,
}

impl StreamEntry {
    fn expires_at(&self, ttl: Duration) -> Option<Instant> {
        let activity = self
            .activity
            .lock()
            .unwrap_or_else(|error| error.into_inner());
        (activity.active_requests == 0)
            .then(|| activity.last_touched.checked_add(ttl))
            .flatten()
    }
}

struct StreamLease {
    cache: Arc<ConcurrentRangeCache>,
    activity: Arc<StdMutex<StreamActivity>>,
    expiry_changed: Arc<Notify>,
}

impl Deref for StreamLease {
    type Target = Arc<ConcurrentRangeCache>;

    fn deref(&self) -> &Self::Target {
        &self.cache
    }
}

impl Drop for StreamLease {
    fn drop(&mut self) {
        {
            let mut activity = self
                .activity
                .lock()
                .unwrap_or_else(|error| error.into_inner());
            activity.active_requests -= 1;
            activity.last_touched = Instant::now();
        }
        self.expiry_changed.notify_one();
    }
}

#[derive(Debug, Clone)]
pub struct RegisteredStream {
    pub url: String,
    pub token: String,
    pub metadata: StreamMetadata,
    pub cache_profile: String,
}

#[derive(Debug, Clone, Default)]
pub struct ProxyAggregateStats {
    pub active_streams: usize,
    pub reserved_cache_bytes: usize,
    pub aggregate_cache_budget_bytes: usize,
    pub cached_bytes: usize,
    pub consumer_pinned_bytes: usize,
    pub evicted_pinned_bytes: usize,
    pub retained_bytes: usize,
    pub active_request_leases: usize,
    pub active_slice_leases: usize,
    pub active_leases: usize,
    pub pending_fetches: usize,
}

type EvictionHook = Arc<dyn Fn() + Send + Sync>;

fn default_eviction_hook() -> EvictionHook {
    Arc::new(crate::api::trim_glibc_heap)
}

pub struct MediaStreamProxy {
    port: u16,
    streams: Arc<RwLock<HashMap<String, StreamEntry>>>,
    detached_accountings: Arc<StdMutex<Vec<Arc<ChunkAccounting>>>>,
    ttl: Duration,
    memory_budget: CacheMemoryBudget,
    on_evict: EvictionHook,
    accept_handle: tokio::task::AbortHandle,
    expiry_handle: tokio::task::AbortHandle,
    expiry_changed: Arc<Notify>,
}

impl Drop for MediaStreamProxy {
    fn drop(&mut self) {
        self.accept_handle.abort();
        self.expiry_handle.abort();
    }
}

static SHARED_PROXY: OnceCell<Arc<MediaStreamProxy>> = OnceCell::const_new();

/// Process-wide lazily-started loopback streaming proxy shared by `api/mod.rs` RPC handlers.
pub async fn shared_stream_proxy() -> Result<Arc<MediaStreamProxy>, String> {
    SHARED_PROXY
        .get_or_try_init(|| async {
            MediaStreamProxy::start()
                .await
                .map_err(|e| format!("启动本地流代理失败: {e}"))
        })
        .await
        .map(Arc::clone)
}

/// Returns the shared proxy if it has already been initialized, without starting a listener.
pub fn try_shared_stream_proxy() -> Option<Arc<MediaStreamProxy>> {
    SHARED_PROXY.get().map(Arc::clone)
}

fn track_detached_accounting(
    detached: &StdMutex<Vec<Arc<ChunkAccounting>>>,
    accounting: Arc<ChunkAccounting>,
) {
    if accounting.retained_bytes() == 0 && accounting.active_slice_leases() == 0 {
        return;
    }
    let mut guard = detached.lock().unwrap_or_else(|e| e.into_inner());
    guard.retain(|acc| acc.retained_bytes() > 0 || acc.active_slice_leases() > 0);
    guard.push(accounting);
}

fn summarize_detached_accountings(
    detached: &StdMutex<Vec<Arc<ChunkAccounting>>>,
) -> (usize, usize, usize, usize) {
    let mut guard = detached.lock().unwrap_or_else(|e| e.into_inner());
    guard.retain(|acc| acc.retained_bytes() > 0 || acc.active_slice_leases() > 0);
    let mut retained = 0usize;
    let mut pinned = 0usize;
    let mut evicted_pinned = 0usize;
    let mut leases = 0usize;
    for acc in guard.iter() {
        retained = retained.saturating_add(acc.retained_bytes());
        pinned = pinned.saturating_add(acc.consumer_pinned_bytes());
        evicted_pinned = evicted_pinned.saturating_add(acc.evicted_pinned_bytes());
        leases = leases.saturating_add(acc.active_slice_leases());
    }
    (retained, pinned, evicted_pinned, leases)
}

fn generate_csprng_token() -> Result<String, String> {
    let mut bytes = [0u8; 32];
    getrandom::fill(&mut bytes).map_err(|e| format!("OS CSPRNG 生成流令牌失败: {e}"))?;
    Ok(bytes.iter().map(|b| format!("{b:02x}")).collect())
}

pub fn is_valid_loopback_host(host_header: &str, bound_port: u16) -> bool {
    let h = host_header.trim().to_ascii_lowercase();
    if h.is_empty() {
        return false;
    }
    h == format!("127.0.0.1:{bound_port}")
        || h == format!("localhost:{bound_port}")
        || h == format!("[::1]:{bound_port}")
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ByteRangeSpec {
    /// `bytes=start-end` (inclusive)
    Bounded(u64, u64),
    /// `bytes=start-`
    FromStart(u64),
    /// `bytes=-suffix_len`
    Suffix(u64),
}

pub fn parse_single_byte_range(header: &str) -> Result<ByteRangeSpec, ()> {
    let trimmed = header.trim();
    let rest = trimmed
        .strip_prefix("bytes=")
        .or_else(|| trimmed.strip_prefix("BYTES="))
        .ok_or(())?
        .trim();
    if rest.is_empty() || rest.contains(',') {
        // Multi-range requests are rejected cleanly (media players always issue single ranges)
        return Err(());
    }
    let (left, right) = rest.split_once('-').ok_or(())?;
    let left = left.trim();
    let right = right.trim();
    if left.is_empty() {
        let suffix: u64 = right.parse().map_err(|_| ())?;
        if suffix == 0 {
            return Err(());
        }
        Ok(ByteRangeSpec::Suffix(suffix))
    } else if right.is_empty() {
        let start: u64 = left.parse().map_err(|_| ())?;
        Ok(ByteRangeSpec::FromStart(start))
    } else {
        let start: u64 = left.parse().map_err(|_| ())?;
        let end: u64 = right.parse().map_err(|_| ())?;
        if start > end {
            return Err(());
        }
        Ok(ByteRangeSpec::Bounded(start, end))
    }
}

fn resolve_range(spec: ByteRangeSpec, total_size: u64) -> Option<(u64, u64)> {
    if total_size == 0 {
        return None;
    }
    let last_byte = total_size - 1;
    match spec {
        ByteRangeSpec::Bounded(start, end) => {
            if start >= total_size {
                return None;
            }
            Some((start, end.min(last_byte)))
        }
        ByteRangeSpec::FromStart(start) => {
            if start >= total_size {
                return None;
            }
            Some((start, last_byte))
        }
        ByteRangeSpec::Suffix(suffix) => {
            let len = suffix.min(total_size);
            Some((total_size - len, last_byte))
        }
    }
}

impl MediaStreamProxy {
    pub async fn start() -> std::io::Result<Arc<Self>> {
        Self::start_with_ttl(DEFAULT_STREAM_TTL).await
    }

    pub async fn start_with_ttl(ttl: Duration) -> std::io::Result<Arc<Self>> {
        let budget = tokio::task::spawn_blocking(CacheMemoryBudget::probe)
            .await
            .map_err(std::io::Error::other)?;
        Self::start_with_budget(ttl, budget).await
    }

    #[cfg(test)]
    async fn start_with_limits(
        ttl: Duration,
        cache_budget_bytes: usize,
    ) -> std::io::Result<Arc<Self>> {
        Self::start_with_budget(ttl, CacheMemoryBudget::fixed(cache_budget_bytes)).await
    }

    async fn start_with_budget(
        ttl: Duration,
        memory_budget: CacheMemoryBudget,
    ) -> std::io::Result<Arc<Self>> {
        Self::start_with_budget_and_hook(ttl, memory_budget, default_eviction_hook()).await
    }

    async fn start_with_budget_and_hook(
        ttl: Duration,
        memory_budget: CacheMemoryBudget,
        on_evict: EvictionHook,
    ) -> std::io::Result<Arc<Self>> {
        let listener = TcpListener::bind("127.0.0.1:0").await?;
        let port = listener.local_addr()?.port();
        let streams: Arc<RwLock<HashMap<String, StreamEntry>>> =
            Arc::new(RwLock::new(HashMap::new()));
        let detached_accountings: Arc<StdMutex<Vec<Arc<ChunkAccounting>>>> =
            Arc::new(StdMutex::new(Vec::new()));
        let conn_sem = Arc::new(Semaphore::new(MAX_CONCURRENT_PROXY_CONNS));
        let expiry_changed = Arc::new(Notify::new());
        let expiry_handle = tokio::spawn(reap_expired_streams(
            Arc::clone(&streams),
            Arc::clone(&detached_accountings),
            ttl,
            Arc::clone(&expiry_changed),
            Arc::clone(&on_evict),
        ));

        let streams_bg = Arc::clone(&streams);
        let expiry_changed_bg = Arc::clone(&expiry_changed);
        let handle = tokio::spawn(async move {
            let mut connections = tokio::task::JoinSet::new();
            loop {
                let accepted = tokio::select! {
                    accepted = listener.accept() => accepted,
                    Some(_) = connections.join_next(), if !connections.is_empty() => continue,
                };
                let (stream, peer) = match accepted {
                    Ok(pair) => pair,
                    Err(_) => {
                        tokio::time::sleep(Duration::from_millis(25)).await;
                        continue;
                    }
                };
                if !peer.ip().is_loopback() {
                    drop(stream);
                    continue;
                }
                let Ok(permit) = conn_sem.clone().try_acquire_owned() else {
                    drop(stream);
                    continue;
                };
                let _ = stream.set_nodelay(true);
                let st = Arc::clone(&streams_bg);
                let expiry_changed = Arc::clone(&expiry_changed_bg);
                connections.spawn(async move {
                    let _ = handle_proxy_connection(stream, port, st, ttl, expiry_changed).await;
                    drop(permit);
                });
            }
        });

        Ok(Arc::new(Self {
            port,
            streams,
            detached_accountings,
            ttl,
            memory_budget,
            on_evict,
            accept_handle: handle.abort_handle(),
            expiry_handle: expiry_handle.abort_handle(),
            expiry_changed,
        }))
    }

    #[allow(dead_code)]
    pub fn port(&self) -> u16 {
        self.port
    }

    pub async fn register_source(
        &self,
        source: Arc<dyn MediaByteSource>,
        cfg: Option<RangeCacheConfig>,
        filename_hint: Option<&str>,
    ) -> Result<RegisteredStream, String> {
        let meta = source.metadata().await?;
        let eff_cfg = cfg.unwrap_or_else(|| {
            let mut defaults = if meta.is_audio {
                RangeCacheConfig::for_audio()
            } else {
                RangeCacheConfig::for_video()
            };
            defaults.max_cached_bytes = defaults
                .max_cached_bytes
                .min(self.memory_budget.cache_bytes);
            defaults.chunk_size = defaults
                .chunk_size
                .min(defaults.max_cached_bytes / 2)
                .max(4096);
            defaults
        });
        let cache = ConcurrentRangeCache::new(source, meta.clone(), eff_cfg);
        let cache_profile = if cache.is_audio_preload_eligible() {
            "audio-ram-preload".to_string()
        } else if meta.is_audio {
            "audio-range".to_string()
        } else {
            "video-range".to_string()
        };

        let token = generate_csprng_token()?;
        let now = Instant::now();
        let mut evicted: Vec<Arc<ConcurrentRangeCache>> = Vec::new();
        let accepted;
        let reserved_bytes;
        {
            let mut map = self.streams.write().await;
            // Prune expired streams first
            let expired: Vec<String> = map
                .iter()
                .filter(|(_, entry)| {
                    entry
                        .expires_at(self.ttl)
                        .is_some_and(|expiry| expiry <= now)
                })
                .map(|(k, _)| k.clone())
                .collect();
            for k in expired {
                if let Some(rem) = map.remove(&k) {
                    track_detached_accounting(
                        &self.detached_accountings,
                        Arc::clone(rem.cache.accounting()),
                    );
                    evicted.push(rem.cache);
                }
            }
            let active_reserved = map
                .values()
                .map(|entry| entry.cache.cache_budget_bytes())
                .sum::<usize>();
            let (detached_retained, _, _, _) =
                summarize_detached_accountings(&self.detached_accountings);
            reserved_bytes = active_reserved.saturating_add(detached_retained);
            accepted = map.len() < MAX_REGISTERED_STREAMS
                && cache.cache_budget_bytes()
                    <= self
                        .memory_budget
                        .cache_bytes
                        .saturating_sub(reserved_bytes);
            if accepted {
                map.insert(
                    token.clone(),
                    StreamEntry {
                        token: token.clone(),
                        cache: Arc::clone(&cache),
                        cache_profile: cache_profile.clone(),
                        activity: Arc::new(StdMutex::new(StreamActivity {
                            last_touched: now,
                            active_requests: 0,
                        })),
                    },
                );
            }
        }
        let evicted_any = !evicted.is_empty();
        for old in evicted {
            old.cancel_all_prefetches().await;
        }
        if evicted_any {
            let hook = Arc::clone(&self.on_evict);
            let _ = tokio::task::spawn_blocking(move || hook()).await;
        }
        if !accepted {
            return Err(format!(
                "流代理缓存容量已满（预留 {reserved_bytes} / {} 字节）；请释放闲置流",
                self.memory_budget.cache_bytes
            ));
        }
        self.expiry_changed.notify_one();
        cache.maybe_start_audio_preload();

        let url = match filename_hint.filter(|s| !s.is_empty()) {
            Some(name) => format!("http://127.0.0.1:{}/s/{token}/{name}", self.port),
            None => format!("http://127.0.0.1:{}/s/{token}", self.port),
        };

        Ok(RegisteredStream {
            url,
            token,
            metadata: meta,
            cache_profile,
        })
    }

    pub async fn unregister(&self, token: &str) -> bool {
        let removed = {
            let mut map = self.streams.write().await;
            let rem = map.remove(token);
            if let Some(ref entry) = rem {
                track_detached_accounting(
                    &self.detached_accountings,
                    Arc::clone(entry.cache.accounting()),
                );
            }
            rem
        };
        if let Some(entry) = removed {
            entry.cache.cancel_all_prefetches().await;
            // Prune immediately if no consumer slices remain pinned after clearing LRU.
            let _ = summarize_detached_accountings(&self.detached_accountings);
            self.expiry_changed.notify_one();
            true
        } else {
            false
        }
    }

    #[allow(dead_code)]
    pub async fn active_stream_count(&self) -> usize {
        self.streams.read().await.len()
    }

    #[allow(dead_code)]
    pub async fn cache_budget_stats(&self) -> (usize, usize) {
        let map = self.streams.read().await;
        let active_reserved: usize = map
            .values()
            .map(|entry| entry.cache.cache_budget_bytes())
            .sum();
        let (detached_retained, _, _, _) =
            summarize_detached_accountings(&self.detached_accountings);
        (
            active_reserved.saturating_add(detached_retained),
            self.memory_budget.cache_bytes,
        )
    }

    pub fn memory_budget(&self) -> CacheMemoryBudget {
        self.memory_budget
    }

    pub async fn aggregate_stats(&self) -> ProxyAggregateStats {
        let entries: Vec<StreamEntry> = {
            let map = self.streams.read().await;
            map.values().cloned().collect()
        };
        let mut reserved_cache_bytes = 0usize;
        let mut cached_bytes = 0usize;
        let mut consumer_pinned_bytes = 0usize;
        let mut evicted_pinned_bytes = 0usize;
        let mut retained_bytes = 0usize;
        let mut active_request_leases = 0usize;
        let mut active_slice_leases = 0usize;
        let mut pending_fetches = 0usize;

        for entry in &entries {
            reserved_cache_bytes =
                reserved_cache_bytes.saturating_add(entry.cache.cache_budget_bytes());
            let st = entry.cache.stats().await;
            cached_bytes = cached_bytes.saturating_add(st.cached_bytes);
            consumer_pinned_bytes = consumer_pinned_bytes.saturating_add(st.consumer_pinned_bytes);
            evicted_pinned_bytes = evicted_pinned_bytes.saturating_add(st.evicted_pinned_bytes);
            retained_bytes = retained_bytes.saturating_add(st.retained_bytes);
            active_slice_leases = active_slice_leases.saturating_add(st.active_slice_leases);
            pending_fetches = pending_fetches.saturating_add(st.inflight_chunks);
            let req_leases = entry
                .activity
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .active_requests;
            active_request_leases = active_request_leases.saturating_add(req_leases);
        }

        let (detached_retained, detached_pinned, detached_evicted_pinned, detached_slice_leases) =
            summarize_detached_accountings(&self.detached_accountings);
        reserved_cache_bytes = reserved_cache_bytes.saturating_add(detached_retained);
        consumer_pinned_bytes = consumer_pinned_bytes.saturating_add(detached_pinned);
        evicted_pinned_bytes = evicted_pinned_bytes.saturating_add(detached_evicted_pinned);
        retained_bytes = retained_bytes.saturating_add(detached_retained);
        active_slice_leases = active_slice_leases.saturating_add(detached_slice_leases);

        ProxyAggregateStats {
            active_streams: entries.len(),
            reserved_cache_bytes,
            aggregate_cache_budget_bytes: self.memory_budget.cache_bytes,
            cached_bytes,
            consumer_pinned_bytes,
            evicted_pinned_bytes,
            retained_bytes,
            active_request_leases,
            active_slice_leases,
            active_leases: active_request_leases.saturating_add(active_slice_leases),
            pending_fetches,
        }
    }

    pub async fn stream_stats(&self, token: &str) -> Option<(String, RangeCacheStats)> {
        let entry = {
            let map = self.streams.read().await;
            map.get(token).cloned()
        }?;
        Some((entry.cache_profile, entry.cache.stats().await))
    }
}

async fn reap_expired_streams(
    streams: Arc<RwLock<HashMap<String, StreamEntry>>>,
    detached_accountings: Arc<StdMutex<Vec<Arc<ChunkAccounting>>>>,
    ttl: Duration,
    expiry_changed: Arc<Notify>,
    on_evict: EvictionHook,
) {
    loop {
        let changed = expiry_changed.notified();
        let mut expired = Vec::new();
        let mut next_expiry = None;
        {
            let now = Instant::now();
            let mut map = streams.write().await;
            map.retain(|_, entry| {
                let Some(expiry) = entry.expires_at(ttl) else {
                    return true;
                };
                if expiry <= now {
                    track_detached_accounting(
                        &detached_accountings,
                        Arc::clone(entry.cache.accounting()),
                    );
                    expired.push(Arc::clone(&entry.cache));
                    return false;
                }
                next_expiry =
                    Some(next_expiry.map_or(expiry, |previous: Instant| previous.min(expiry)));
                true
            });
        }
        let reaped_any = !expired.is_empty();
        for cache in expired {
            cache.cancel_all_prefetches().await;
        }
        let _ = summarize_detached_accountings(&detached_accountings);
        if reaped_any {
            let hook = Arc::clone(&on_evict);
            let _ = tokio::task::spawn_blocking(move || hook()).await;
        }
        match next_expiry {
            Some(expiry) => {
                tokio::select! {
                    _ = tokio::time::sleep_until(expiry.into()) => {},
                    _ = changed => {},
                }
            }
            None => changed.await,
        }
    }
}

async fn lookup_stream_constant_time(
    streams: &RwLock<HashMap<String, StreamEntry>>,
    presented_token: &str,
    ttl: Duration,
    expiry_changed: &Arc<Notify>,
) -> Option<StreamLease> {
    if presented_token.len() != 64 || !presented_token.bytes().all(|b| b.is_ascii_hexdigit()) {
        return None;
    }
    let mut matched = None;
    let map = streams.read().await;
    let presented_bytes = presented_token.as_bytes();
    for entry in map.values() {
        if entry.token.as_bytes().ct_eq(presented_bytes).unwrap_u8() == 1 {
            matched = Some(entry);
        }
    }
    let entry = matched?;
    let mut activity = entry
        .activity
        .lock()
        .unwrap_or_else(|error| error.into_inner());
    let now = Instant::now();
    if activity.active_requests == 0 && now.duration_since(activity.last_touched) >= ttl {
        return None;
    }
    activity.last_touched = now;
    activity.active_requests += 1;
    expiry_changed.notify_one();
    Some(StreamLease {
        cache: Arc::clone(&entry.cache),
        activity: Arc::clone(&entry.activity),
        expiry_changed: Arc::clone(expiry_changed),
    })
}

async fn send_simple_response(
    sock: &mut TcpStream,
    status: &str,
    extra_headers: &str,
    body: &str,
    close: bool,
) -> std::io::Result<()> {
    let conn = if close { "close" } else { "keep-alive" };
    let resp = format!(
        "HTTP/1.1 {status}\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: {}\r\nCache-Control: no-store\r\nConnection: {conn}\r\n{extra_headers}\r\n{body}",
        body.len()
    );
    write_with_timeout(sock, resp.as_bytes(), RESPONSE_WRITE_TIMEOUT).await?;
    sock.flush().await
}

async fn write_with_timeout(
    writer: &mut (impl AsyncWrite + Unpin),
    payload: &[u8],
    timeout: Duration,
) -> std::io::Result<()> {
    tokio::time::timeout(timeout, writer.write_all(payload))
        .await
        .map_err(|_| std::io::Error::new(std::io::ErrorKind::TimedOut, "Proxy response stalled"))?
}

async fn read_http_head(
    sock: &mut (impl AsyncRead + Unpin),
    pending: &mut Vec<u8>,
    deadline: tokio::time::Instant,
) -> Result<Option<Vec<u8>>, &'static str> {
    loop {
        if let Some(pos) = pending.windows(4).position(|w| w == b"\r\n\r\n") {
            let head_end = pos + 4;
            if head_end > MAX_REQUEST_HEADER_BYTES {
                return Err("header_too_large");
            }
            let head = pending[..head_end].to_vec();
            pending.drain(..head_end);
            return Ok(Some(head));
        }
        if pending.len() >= MAX_REQUEST_HEADER_BYTES {
            return Err("header_too_large");
        }
        let mut tmp = [0u8; 2048];
        let n = match tokio::time::timeout_at(deadline, sock.read(&mut tmp)).await {
            Ok(Ok(n)) => n,
            Ok(Err(_)) => return Err("io_error"),
            Err(_) => return Err("timeout"),
        };
        if n == 0 {
            if pending.is_empty() {
                return Ok(None);
            }
            return Err("eof");
        }
        pending.extend_from_slice(&tmp[..n]);
    }
}

async fn handle_proxy_connection(
    mut sock: TcpStream,
    port: u16,
    streams: Arc<RwLock<HashMap<String, StreamEntry>>>,
    ttl: Duration,
    expiry_changed: Arc<Notify>,
) -> std::io::Result<()> {
    let mut pending = Vec::with_capacity(2048);

    for _ in 0..MAX_KEEPALIVE_REQUESTS {
        let deadline = tokio::time::Instant::now() + REQUEST_READ_TIMEOUT;
        let head = match read_http_head(&mut sock, &mut pending, deadline).await {
            Ok(Some(h)) => h,
            Ok(None) => return Ok(()),
            Err("header_too_large") => {
                let _ = send_simple_response(
                    &mut sock,
                    "431 Request Header Fields Too Large",
                    "",
                    "Header too large",
                    true,
                )
                .await;
                return Ok(());
            }
            Err(_) => return Ok(()),
        };

        let head_str = match std::str::from_utf8(&head) {
            Ok(s) => s,
            Err(_) => {
                let _ =
                    send_simple_response(&mut sock, "400 Bad Request", "", "Bad UTF-8", true).await;
                return Ok(());
            }
        };

        let mut lines = head_str.split("\r\n");
        let req_line = lines.next().unwrap_or("");
        let mut parts = req_line.split_whitespace();
        let method = parts.next().unwrap_or("");
        let target = parts.next().unwrap_or("");
        let version = parts.next().unwrap_or("");
        if method.is_empty() || target.is_empty() || !version.starts_with("HTTP/1.") {
            let _ =
                send_simple_response(&mut sock, "400 Bad Request", "", "Malformed request", true)
                    .await;
            return Ok(());
        }

        let mut host_hdr: Option<String> = None;
        let mut duplicate_host = false;
        let mut origin_present = false;
        let mut range_hdr: Option<String> = None;
        let mut wants_close = version == "HTTP/1.0";

        for line in lines {
            if line.is_empty() {
                break;
            }
            let Some((raw_k, raw_v)) = line.split_once(':') else {
                continue;
            };
            let k = raw_k.trim();
            let v = raw_v.trim();
            if k.eq_ignore_ascii_case("host") {
                if host_hdr.is_some() {
                    duplicate_host = true;
                }
                host_hdr = Some(v.to_string());
            } else if k.eq_ignore_ascii_case("origin") {
                origin_present = true;
            } else if k.eq_ignore_ascii_case("range") {
                range_hdr = Some(v.to_string());
            } else if k.eq_ignore_ascii_case("connection") {
                if v.to_ascii_lowercase().contains("close") {
                    wants_close = true;
                } else if v.to_ascii_lowercase().contains("keep-alive") {
                    wants_close = false;
                }
            }
        }

        // Strict loopback security checks (defeats DNS rebinding & cross-origin browser reads)
        if duplicate_host
            || origin_present
            || !host_hdr
                .as_deref()
                .is_some_and(|h| is_valid_loopback_host(h, port))
        {
            let _ = send_simple_response(
                &mut sock,
                "403 Forbidden",
                "",
                "Forbidden host or origin",
                true,
            )
            .await;
            return Ok(());
        }

        if method != "GET" && method != "HEAD" {
            let _ = send_simple_response(
                &mut sock,
                "405 Method Not Allowed",
                "Allow: GET, HEAD\r\n",
                "Method not allowed",
                wants_close,
            )
            .await;
            if wants_close {
                return Ok(());
            }
            continue;
        }

        // Parse `/s/<token>` or `/s/<token>/<filename>`
        let path_only = target.split('?').next().unwrap_or(target);
        let token_opt = path_only
            .strip_prefix("/s/")
            .map(|rest| rest.split('/').next().unwrap_or(""));
        let Some(token) = token_opt else {
            let _ = send_simple_response(&mut sock, "404 Not Found", "", "Not found", wants_close)
                .await;
            if wants_close {
                return Ok(());
            }
            continue;
        };

        let Some(cache) = lookup_stream_constant_time(&streams, token, ttl, &expiry_changed).await
        else {
            let _ = send_simple_response(
                &mut sock,
                "404 Not Found",
                "",
                "Unknown or expired stream token",
                wants_close,
            )
            .await;
            if wants_close {
                return Ok(());
            }
            continue;
        };

        let meta = cache.metadata();
        let Some(total_size) = meta.total_size else {
            let _ = send_simple_response(
                &mut sock,
                "502 Bad Gateway",
                "",
                "Stream length unavailable",
                true,
            )
            .await;
            return Ok(());
        };

        let conn_hdr = if wants_close { "close" } else { "keep-alive" };
        let etag_line = meta
            .etag
            .as_deref()
            .filter(|e| !e.contains('\r') && !e.contains('\n'))
            .map(|e| format!("ETag: {e}\r\n"))
            .unwrap_or_default();

        let (status_line, start, end_inclusive, content_range_line) = if let Some(ref rh) =
            range_hdr
        {
            let Ok(spec) = parse_single_byte_range(rh) else {
                let _ = send_simple_response(
                    &mut sock,
                    "416 Range Not Satisfiable",
                    &format!("Content-Range: bytes */{total_size}\r\n"),
                    "Invalid Range",
                    wants_close,
                )
                .await;
                if wants_close {
                    return Ok(());
                }
                continue;
            };
            let Some((s, e)) = resolve_range(spec, total_size) else {
                let _ = send_simple_response(
                    &mut sock,
                    "416 Range Not Satisfiable",
                    &format!("Content-Range: bytes */{total_size}\r\n"),
                    "Range out of bounds",
                    wants_close,
                )
                .await;
                if wants_close {
                    return Ok(());
                }
                continue;
            };
            (
                "206 Partial Content",
                s,
                e,
                format!("Content-Range: bytes {s}-{e}/{total_size}\r\n"),
            )
        } else {
            if total_size == 0 {
                let resp = format!(
                    "HTTP/1.1 200 OK\r\nContent-Type: {}\r\nContent-Length: 0\r\nAccept-Ranges: bytes\r\nCache-Control: no-store\r\n{etag_line}Connection: {conn_hdr}\r\n\r\n",
                    meta.content_type
                );
                write_with_timeout(&mut sock, resp.as_bytes(), RESPONSE_WRITE_TIMEOUT).await?;
                sock.flush().await?;
                if wants_close {
                    return Ok(());
                }
                continue;
            }
            ("200 OK", 0, total_size - 1, String::new())
        };

        let body_len = end_inclusive - start + 1;
        let resp_head = format!(
            "HTTP/1.1 {status_line}\r\nContent-Type: {}\r\nContent-Length: {body_len}\r\nAccept-Ranges: bytes\r\n{content_range_line}{etag_line}Cache-Control: no-store\r\nConnection: {conn_hdr}\r\n\r\n",
            meta.content_type
        );
        write_with_timeout(&mut sock, resp_head.as_bytes(), RESPONSE_WRITE_TIMEOUT).await?;

        if method == "HEAD" {
            sock.flush().await?;
            if wants_close {
                return Ok(());
            }
            continue;
        }

        // Stream chunk-by-chunk directly from ConcurrentRangeCache with O(chunk_size) memory
        let mut cursor = start;
        let mut remaining = body_len;
        while remaining > 0 {
            let ask = (remaining as usize).min(cache.chunk_size());
            match cache.read_chunk_slice(cursor, ask).await {
                Ok(piece) if !piece.is_empty() => {
                    let take = piece.len().min(remaining as usize);
                    if write_with_timeout(&mut sock, &piece[..take], RESPONSE_WRITE_TIMEOUT)
                        .await
                        .is_err()
                    {
                        // Client aborted seek/closed socket cleanly
                        return Ok(());
                    }
                    cursor += take as u64;
                    remaining -= take as u64;
                }
                Ok(_) => {
                    // Unexpected short upstream EOF -> close connection so framing stays honest
                    return Ok(());
                }
                Err(_) => {
                    return Ok(());
                }
            }
        }
        sock.flush().await?;

        if wants_close {
            return Ok(());
        }
    }

    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::media_io::http_source::HttpByteSource;
    use std::sync::atomic::{AtomicUsize, Ordering};

    #[tokio::test]
    async fn response_backpressure_has_a_bounded_deadline() {
        let (mut writer, mut reader) = tokio::io::duplex(16);
        let error = write_with_timeout(&mut writer, &[7; 64], Duration::from_millis(30))
            .await
            .unwrap_err();
        assert_eq!(error.kind(), std::io::ErrorKind::TimedOut);
        drop(writer);
        let mut written = Vec::new();
        reader.read_to_end(&mut written).await.unwrap();
        assert_eq!(written, vec![7; 16]);
    }

    #[tokio::test]
    async fn trickling_headers_do_not_extend_the_request_deadline() {
        let (mut writer, mut reader) = tokio::io::duplex(64);
        let sender = tokio::spawn(async move {
            loop {
                if writer.write_all(b"x").await.is_err() {
                    break;
                }
                tokio::time::sleep(Duration::from_millis(5)).await;
            }
        });
        let mut pending = Vec::new();
        let deadline = tokio::time::Instant::now() + Duration::from_millis(30);
        let result = tokio::time::timeout(
            Duration::from_secs(3),
            read_http_head(&mut reader, &mut pending, deadline),
        )
        .await
        .unwrap();
        assert_eq!(result, Err("timeout"));
        assert!(!pending.is_empty());
        sender.abort();
    }

    #[tokio::test]
    async fn header_delimiter_does_not_bypass_the_size_limit() {
        let (_, mut reader) = tokio::io::duplex(64);
        let mut pending = vec![b'x'; MAX_REQUEST_HEADER_BYTES];
        pending.extend_from_slice(b"\r\n\r\n");
        let deadline = tokio::time::Instant::now() + REQUEST_READ_TIMEOUT;
        assert_eq!(
            read_http_head(&mut reader, &mut pending, deadline).await,
            Err("header_too_large")
        );
    }

    #[tokio::test]
    async fn dropping_proxy_closes_idle_connections() {
        let proxy = MediaStreamProxy::start_with_limits(DEFAULT_STREAM_TTL, 8192)
            .await
            .unwrap();
        let mut connection = TcpStream::connect(("127.0.0.1", proxy.port()))
            .await
            .unwrap();
        connection.write_all(b"GET ").await.unwrap();
        drop(proxy);
        let mut byte = [0u8; 1];
        let result = tokio::time::timeout(Duration::from_secs(3), connection.read(&mut byte))
            .await
            .unwrap();
        assert!(matches!(result, Ok(0) | Err(_)));
    }

    async fn spawn_authenticated_upstream_server(
        payload: Vec<u8>,
        required_auth: &'static str,
        content_type: &'static str,
    ) -> (u16, Arc<AtomicUsize>, tokio::task::JoinHandle<()>) {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let range_hits = Arc::new(AtomicUsize::new(0));
        let hits_bg = Arc::clone(&range_hits);
        let data = Arc::new(payload);

        let srv = tokio::spawn(async move {
            loop {
                let Ok((mut s, _)) = listener.accept().await else {
                    break;
                };
                let data_c = Arc::clone(&data);
                let hits_c = Arc::clone(&hits_bg);
                tokio::spawn(async move {
                    let mut buf = vec![0u8; 4096];
                    let Ok(n) = s.read(&mut buf).await else {
                        return;
                    };
                    if n == 0 {
                        return;
                    }
                    let text = String::from_utf8_lossy(&buf[..n]);
                    let first = text.lines().next().unwrap_or("");
                    let method = first.split_whitespace().next().unwrap_or("GET");
                    let mut auth_ok = false;
                    let mut range_val: Option<String> = None;
                    for line in text.lines().skip(1) {
                        if let Some((k, v)) = line.split_once(':') {
                            if k.eq_ignore_ascii_case("authorization") && v.trim() == required_auth
                            {
                                auth_ok = true;
                            } else if k.eq_ignore_ascii_case("range") {
                                range_val = Some(v.trim().to_string());
                            }
                        }
                    }
                    if !auth_ok {
                        let _ = s
                            .write_all(b"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                            .await;
                        return;
                    }

                    let total = data_c.len() as u64;
                    if method == "HEAD" {
                        let resp = format!(
                            "HTTP/1.1 200 OK\r\nContent-Type: {content_type}\r\nContent-Length: {total}\r\nAccept-Ranges: bytes\r\nETag: \"up-1\"\r\nConnection: close\r\n\r\n"
                        );
                        let _ = s.write_all(resp.as_bytes()).await;
                        return;
                    }

                    if let Some(rv) = range_val
                        && let Ok(spec) = parse_single_byte_range(&rv)
                        && let Some((st, en)) = resolve_range(spec, total)
                    {
                        hits_c.fetch_add(1, Ordering::SeqCst);
                        let slice = &data_c[st as usize..=en as usize];
                        let hdr = format!(
                            "HTTP/1.1 206 Partial Content\r\nContent-Type: {content_type}\r\nContent-Length: {}\r\nContent-Range: bytes {st}-{en}/{total}\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n",
                            slice.len()
                        );
                        let _ = s.write_all(hdr.as_bytes()).await;
                        let _ = s.write_all(slice).await;
                        return;
                    }

                    let hdr = format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: {content_type}\r\nContent-Length: {total}\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n"
                    );
                    let _ = s.write_all(hdr.as_bytes()).await;
                    let _ = s.write_all(&data_c).await;
                });
            }
        });
        (port, range_hits, srv)
    }

    #[tokio::test]
    async fn proxy_serves_head_206_416_hides_auth_and_blocks_evil_host_and_origin() {
        let payload: Vec<u8> = (0..(40 * 1024))
            .map(|i| ((i * 13 + 5) % 256) as u8)
            .collect();
        let (up_port, range_hits, up_srv) = spawn_authenticated_upstream_server(
            payload.clone(),
            "Basic dXNlcjpzZWNyZXQ=",
            "video/x-matroska",
        )
        .await;

        let upstream_url = format!("http://127.0.0.1:{up_port}/dav/Cinema.mkv");
        let auth_headers = vec!["Authorization: Basic dXNlcjpzZWNyZXQ=".to_string()];
        let src = Arc::new(HttpByteSource::new(upstream_url, &auth_headers, false));

        let proxy = MediaStreamProxy::start().await.unwrap();
        let reg = proxy
            .register_source(
                src,
                Some(RangeCacheConfig {
                    chunk_size: 8192,
                    max_cached_bytes: 64 * 1024,
                    readahead_chunks: 1,
                    max_concurrent_fetches: 2,
                    audio_ram_preload_cap_bytes: 0,
                }),
                Some("Cinema.mkv"),
            )
            .await
            .unwrap();

        assert!(
            reg.url
                .starts_with(&format!("http://127.0.0.1:{}/s/", proxy.port()))
        );
        assert!(reg.url.ends_with("/Cinema.mkv"));
        assert!(!reg.url.contains("dXNlcjpzZWNyZXQ"));
        assert_eq!(reg.metadata.total_size, Some(payload.len() as u64));

        let client = reqwest::Client::builder().no_proxy().build().unwrap();

        // 1. HEAD returns metadata without needing any auth header from the player!
        let head = client.head(&reg.url).send().await.unwrap();
        assert_eq!(head.status().as_u16(), 200);
        assert_eq!(
            head.headers()
                .get("content-length")
                .and_then(|v| v.to_str().ok()),
            Some("40960")
        );
        assert_eq!(
            head.headers()
                .get("accept-ranges")
                .and_then(|v| v.to_str().ok()),
            Some("bytes")
        );

        // 2. Range 206 across chunk boundary
        let r1 = client
            .get(&reg.url)
            .header("Range", "bytes=6000-14999")
            .send()
            .await
            .unwrap();
        assert_eq!(r1.status().as_u16(), 206);
        assert_eq!(
            r1.headers()
                .get("content-range")
                .and_then(|v| v.to_str().ok()),
            Some("bytes 6000-14999/40960")
        );
        let b1 = r1.bytes().await.unwrap();
        assert_eq!(&b1[..], &payload[6000..=14999]);

        // Re-read overlapping range (chunks 0 & 1) -> MUST hit cache with ZERO new misses!
        let (_, st_before) = proxy.stream_stats(&reg.token).await.unwrap();
        let r2 = client
            .get(&reg.url)
            .header("Range", "bytes=6000-10000")
            .send()
            .await
            .unwrap();
        assert_eq!(r2.status().as_u16(), 206);
        assert_eq!(&r2.bytes().await.unwrap()[..], &payload[6000..=10000]);
        let (_, st_after) = proxy.stream_stats(&reg.token).await.unwrap();
        assert_eq!(
            st_after.cache_misses, st_before.cache_misses,
            "Re-reading cached chunks must not incur any cache miss! before={st_before:?} after={st_after:?}"
        );
        assert!(
            st_after.cache_hits >= st_before.cache_hits + 2,
            "Expected >=2 cache hits for chunks 0 & 1, before={st_before:?} after={st_after:?}"
        );
        // Upstream fetches stay strictly bounded (chunks 0, 1 + at most 1 read-ahead chunk 2)
        assert!(range_hits.load(Ordering::SeqCst) <= 3);

        // 3. Out-of-bounds Range -> 416
        let r416 = client
            .get(&reg.url)
            .header("Range", "bytes=999999-1000000")
            .send()
            .await
            .unwrap();
        assert_eq!(r416.status().as_u16(), 416);

        // 4. Cross-origin Origin header -> 403 Forbidden
        let r_origin = client
            .get(&reg.url)
            .header("Origin", "https://evil.example")
            .send()
            .await
            .unwrap();
        assert_eq!(r_origin.status().as_u16(), 403);

        // 5. DNS rebinding Host header -> 403 Forbidden (raw TCP check)
        {
            let mut raw = TcpStream::connect(format!("127.0.0.1:{}", proxy.port()))
                .await
                .unwrap();
            let req = format!(
                "GET /s/{} HTTP/1.1\r\nHost: evil.rebind.example:{}\r\nConnection: close\r\n\r\n",
                reg.token,
                proxy.port()
            );
            raw.write_all(req.as_bytes()).await.unwrap();
            let mut resp = String::new();
            raw.read_to_string(&mut resp).await.unwrap();
            assert!(
                resp.starts_with("HTTP/1.1 403 Forbidden"),
                "DNS rebinding Host MUST be rejected! Got: {resp}"
            );
        }

        // 6. Invalid token -> 404
        let bad = client
            .get(format!(
                "http://127.0.0.1:{}/s/{}",
                proxy.port(),
                "a".repeat(64)
            ))
            .send()
            .await
            .unwrap();
        assert_eq!(bad.status().as_u16(), 404);

        up_srv.abort();
    }

    #[tokio::test]
    async fn default_cache_fits_a_constrained_container_budget() {
        let payload = vec![19u8; 64 * 1024];
        let (up_port, _, up_srv) =
            spawn_authenticated_upstream_server(payload.clone(), "Basic YTpz", "video/x-matroska")
                .await;
        let source: Arc<dyn MediaByteSource> = Arc::new(HttpByteSource::new(
            format!("http://127.0.0.1:{up_port}/film.mkv"),
            &["Authorization: Basic YTpz".into()],
            false,
        ));
        let proxy = MediaStreamProxy::start_with_limits(DEFAULT_STREAM_TTL, 16 * 1024)
            .await
            .unwrap();
        let stream = proxy
            .register_source(source.clone(), None, None)
            .await
            .unwrap();
        assert_eq!(proxy.cache_budget_stats().await, (16 * 1024, 16 * 1024));
        let client = reqwest::Client::builder().no_proxy().build().unwrap();
        let response = client.get(&stream.url).send().await.unwrap();
        assert_eq!(response.status().as_u16(), 200);
        assert_eq!(response.bytes().await.unwrap().as_ref(), payload.as_slice());
        let (_, stats) = proxy.stream_stats(&stream.token).await.unwrap();
        assert!(stats.cached_bytes <= 16 * 1024);
        assert_eq!(stats.cache_budget_bytes, 16 * 1024);
        assert!(proxy.unregister(&stream.token).await);
        let exhausted = MediaStreamProxy::start_with_limits(DEFAULT_STREAM_TTL, 0)
            .await
            .unwrap();
        assert!(exhausted.register_source(source, None, None).await.is_err());
        assert_eq!(exhausted.cache_budget_stats().await, (0, 0));
        up_srv.abort();
    }

    #[tokio::test]
    async fn aggregate_admission_is_atomic_and_preserves_existing_streams() {
        let payload = vec![37u8; 16 * 1024];
        let (up_port, _, up_srv) =
            spawn_authenticated_upstream_server(payload.clone(), "Basic YTpz", "video/x-matroska")
                .await;
        let source: Arc<dyn MediaByteSource> = Arc::new(HttpByteSource::new(
            format!("http://127.0.0.1:{up_port}/film.mkv"),
            &["Authorization: Basic YTpz".into()],
            false,
        ));
        let proxy = MediaStreamProxy::start_with_limits(DEFAULT_STREAM_TTL, 64 * 1024)
            .await
            .unwrap();
        let config = RangeCacheConfig {
            chunk_size: 4096,
            max_cached_bytes: 8192,
            readahead_chunks: 0,
            max_concurrent_fetches: 2,
            audio_ram_preload_cap_bytes: 0,
        };
        let mut registrations = Vec::new();
        for _ in 0..16 {
            let proxy = Arc::clone(&proxy);
            let source = Arc::clone(&source);
            let config = config.clone();
            registrations.push(tokio::spawn(async move {
                proxy.register_source(source, Some(config), None).await
            }));
        }
        let mut accepted = Vec::new();
        let mut rejected = 0;
        for registration in registrations {
            match registration.await.unwrap() {
                Ok(stream) => accepted.push(stream),
                Err(error) => {
                    assert!(error.contains("容量已满"), "{error}");
                    rejected += 1;
                }
            }
        }
        assert_eq!(accepted.len(), 8);
        assert_eq!(rejected, 8);
        assert_eq!(proxy.active_stream_count().await, 8);
        assert_eq!(proxy.cache_budget_stats().await, (64 * 1024, 64 * 1024));
        let client = reqwest::Client::builder().no_proxy().build().unwrap();
        let response = client
            .get(&accepted[0].url)
            .header("Range", "bytes=0-127")
            .send()
            .await
            .unwrap();
        assert_eq!(response.status().as_u16(), 206);
        assert_eq!(response.bytes().await.unwrap().as_ref(), &payload[..128]);
        assert!(proxy.unregister(&accepted[0].token).await);
        assert_eq!(proxy.cache_budget_stats().await, (56 * 1024, 64 * 1024));
        let replacement = proxy
            .register_source(source, Some(config), None)
            .await
            .unwrap();
        assert_eq!(proxy.cache_budget_stats().await, (64 * 1024, 64 * 1024));
        proxy.unregister(&replacement.token).await;
        for stream in accepted {
            proxy.unregister(&stream.token).await;
        }
        up_srv.abort();
    }

    #[tokio::test]
    async fn active_request_leases_outlive_ttl_then_release_the_cache() {
        let payload = vec![42u8; 8192];
        let (up_port, _, up_srv) =
            spawn_authenticated_upstream_server(payload.clone(), "Basic YTpz", "audio/flac").await;
        let source = Arc::new(HttpByteSource::new(
            format!("http://127.0.0.1:{up_port}/track.flac"),
            &["Authorization: Basic YTpz".into()],
            true,
        ));
        let ttl = Duration::from_millis(60);
        let proxy = MediaStreamProxy::start_with_limits(ttl, 64 * 1024)
            .await
            .unwrap();
        let stream = proxy.register_source(source, None, None).await.unwrap();
        let first =
            lookup_stream_constant_time(&proxy.streams, &stream.token, ttl, &proxy.expiry_changed)
                .await
                .unwrap();
        tokio::time::sleep(ttl * 3).await;
        assert_eq!(proxy.active_stream_count().await, 1);
        let second =
            lookup_stream_constant_time(&proxy.streams, &stream.token, ttl, &proxy.expiry_changed)
                .await
                .unwrap();
        drop(first);
        tokio::time::sleep(ttl * 3).await;
        assert_eq!(
            second
                .read_chunk_slice(0, payload.len())
                .await
                .unwrap()
                .as_ref(),
            payload.as_slice()
        );
        let retained_cache = Arc::clone(&second.cache);
        drop(second);
        tokio::time::timeout(Duration::from_secs(3), async {
            while proxy.active_stream_count().await != 0 {
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .unwrap();
        assert_eq!(proxy.cache_budget_stats().await, (0, 64 * 1024));
        assert!(retained_cache.read_chunk_slice(0, 1).await.is_err());
        assert_eq!(retained_cache.stats().await.cached_bytes, 0);
        up_srv.abort();
    }

    #[tokio::test]
    async fn proxy_token_expires_after_ttl() {
        let payload = vec![42u8; 8192];
        let (up_port, _, up_srv) =
            spawn_authenticated_upstream_server(payload, "Basic YTpz", "audio/flac").await;
        let src = Arc::new(HttpByteSource::new(
            format!("http://127.0.0.1:{up_port}/track.flac"),
            &["Authorization: Basic YTpz".into()],
            true,
        ));
        let proxy = MediaStreamProxy::start_with_ttl(Duration::from_millis(60))
            .await
            .unwrap();
        let reg = proxy
            .register_source(src, None, Some("track.flac"))
            .await
            .unwrap();
        assert_eq!(reg.cache_profile, "audio-ram-preload");

        let retained_cache = {
            let streams = proxy.streams.read().await;
            Arc::clone(&streams.get(&reg.token).unwrap().cache)
        };
        tokio::time::timeout(Duration::from_secs(3), async {
            while proxy.active_stream_count().await != 0 {
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .unwrap();
        assert_eq!(proxy.cache_budget_stats().await.0, 0);
        assert!(retained_cache.read_chunk_slice(0, 1).await.is_err());
        let stats = retained_cache.stats().await;
        assert_eq!(stats.cached_bytes, 0);
        assert_eq!(stats.inflight_chunks, 0);
        let client = reqwest::Client::builder().no_proxy().build().unwrap();
        let resp = client.head(&reg.url).send().await.unwrap();
        assert_eq!(resp.status().as_u16(), 404);

        up_srv.abort();
    }

    #[tokio::test]
    async fn detached_consumer_pinned_slices_count_against_aggregate_proxy_budget() {
        let payload = vec![55u8; 16 * 1024];
        let (up_port, _, up_srv) =
            spawn_authenticated_upstream_server(payload.clone(), "Basic YTpz", "video/x-matroska")
                .await;
        let source: Arc<dyn MediaByteSource> = Arc::new(HttpByteSource::new(
            format!("http://127.0.0.1:{up_port}/film.mkv"),
            &["Authorization: Basic YTpz".into()],
            false,
        ));
        let proxy = MediaStreamProxy::start_with_budget(
            DEFAULT_STREAM_TTL,
            CacheMemoryBudget::fixed_with_cgroup(8192, Some(65536)),
        )
        .await
        .unwrap();
        assert_eq!(proxy.memory_budget().cgroup_limit_bytes, Some(65536));

        let cfg = RangeCacheConfig {
            chunk_size: 4096,
            max_cached_bytes: 8192,
            readahead_chunks: 0,
            max_concurrent_fetches: 1,
            audio_ram_preload_cap_bytes: 0,
        };
        let stream = proxy
            .register_source(Arc::clone(&source), Some(cfg.clone()), None)
            .await
            .unwrap();

        // Grab an active request lease and pin one 4096-byte consumer slice directly.
        let lease = lookup_stream_constant_time(
            &proxy.streams,
            &stream.token,
            DEFAULT_STREAM_TTL,
            &proxy.expiry_changed,
        )
        .await
        .unwrap();
        let slice = lease.read_chunk_slice(0, 1024).await.unwrap();
        assert_eq!(&*slice, &payload[..1024]);

        let agg_active = proxy.aggregate_stats().await;
        assert_eq!(agg_active.active_streams, 1);
        assert_eq!(agg_active.cached_bytes, 4096);
        assert_eq!(agg_active.consumer_pinned_bytes, 4096);
        assert_eq!(agg_active.active_request_leases, 1);
        assert_eq!(agg_active.active_slice_leases, 1);
        assert_eq!(agg_active.active_leases, 2);

        // Unregister the stream while the slow reader STILL holds `slice`!
        drop(lease);
        assert!(proxy.unregister(&stream.token).await);

        let agg_detached = proxy.aggregate_stats().await;
        assert_eq!(agg_detached.active_streams, 0);
        assert_eq!(agg_detached.cached_bytes, 0);
        assert_eq!(agg_detached.consumer_pinned_bytes, 4096);
        assert_eq!(agg_detached.evicted_pinned_bytes, 4096);
        assert_eq!(agg_detached.retained_bytes, 4096);
        assert_eq!(agg_detached.reserved_cache_bytes, 4096);
        assert_eq!(agg_detached.active_slice_leases, 1);

        // Attempting to register a new 8192-byte stream MUST be rejected because 4096 bytes
        // are still consumer-pinned (4096 + 8192 > 8192 aggregate budget)!
        let blocked = proxy
            .register_source(Arc::clone(&source), Some(cfg.clone()), None)
            .await
            .unwrap_err();
        assert!(blocked.contains("容量已满"), "{blocked}");

        // Once the slow reader drops `slice`, pinned memory returns to 0 and registration succeeds!
        drop(slice);
        let agg_clean = proxy.aggregate_stats().await;
        assert_eq!(agg_clean.consumer_pinned_bytes, 0);
        assert_eq!(agg_clean.retained_bytes, 0);
        assert_eq!(agg_clean.reserved_cache_bytes, 0);
        assert_eq!(agg_clean.active_leases, 0);

        let replacement = proxy
            .register_source(source, Some(cfg), None)
            .await
            .unwrap();
        assert!(proxy.unregister(&replacement.token).await);
        up_srv.abort();
    }

    #[test]
    fn default_stream_ttl_is_thirty_minutes() {
        assert_eq!(DEFAULT_STREAM_TTL, Duration::from_secs(30 * 60));
    }

    #[tokio::test]
    async fn reap_expired_streams_triggers_eviction_trim_hook() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        let payload = vec![77u8; 8192];
        let (up_port, _, up_srv) =
            spawn_authenticated_upstream_server(payload, "Basic YTpz", "audio/flac").await;
        let source = Arc::new(HttpByteSource::new(
            format!("http://127.0.0.1:{up_port}/idle.flac"),
            &["Authorization: Basic YTpz".into()],
            true,
        ));

        let evict_calls = Arc::new(AtomicUsize::new(0));
        let evict_calls_cb = Arc::clone(&evict_calls);
        let proxy = MediaStreamProxy::start_with_budget_and_hook(
            Duration::from_millis(60),
            CacheMemoryBudget::fixed(64 * 1024),
            Arc::new(move || {
                evict_calls_cb.fetch_add(1, Ordering::AcqRel);
            }),
        )
        .await
        .unwrap();

        assert_eq!(evict_calls.load(Ordering::Acquire), 0);
        let _reg = proxy
            .register_source(source, None, Some("idle.flac"))
            .await
            .unwrap();

        tokio::time::timeout(Duration::from_secs(3), async {
            while evict_calls.load(Ordering::Acquire) == 0 {
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .expect("reap_expired_streams must invoke eviction trim hook when idle streams expire");

        assert_eq!(proxy.active_stream_count().await, 0);
        up_srv.abort();
    }
}
