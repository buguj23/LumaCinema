//! Aligned-chunk concurrent HTTP Range read-ahead cache (`ConcurrentRangeCache`).
//!
//! Solves `P2-07` duplicate Range fetches and slow seek stalls with:
//! - Fixed aligned chunk addressing (`chunk_idx = offset / chunk_size`)
//! - Strict LRU slab memory cap (`max_cached_bytes`)
//! - In-flight singleflight deduplication (N concurrent waiters -> 1 upstream fetch)
//! - Seek-generation detection & cancellation of stale background prefetches
//! - Bounded pure-audio RAM preloading (0ms seek, zero NAS spin-up stutter)

use crate::media_io::{MediaByteSource, StreamMetadata};
use std::collections::HashMap;
use std::ops::{Deref, Range};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, OnceLock};
use std::time::Duration;
use tokio::sync::{Mutex, Notify, Semaphore, watch};
use tokio::task::AbortHandle;

pub const DEFAULT_VIDEO_CHUNK_BYTES: usize = 2 * 1024 * 1024; // 2 MiB
pub const DEFAULT_AUDIO_CHUNK_BYTES: usize = 512 * 1024; // 512 KiB
pub const DEFAULT_VIDEO_CACHE_BYTES: usize = 64 * 1024 * 1024; // 64 MiB
pub const DEFAULT_AUDIO_CACHE_BYTES: usize = 32 * 1024 * 1024; // 32 MiB
pub const DEFAULT_AUDIO_RAM_PRELOAD_CAP: u64 = 32 * 1024 * 1024; // 32 MiB
const MAX_PENDING_CHUNKS: usize = 64;
const DEFAULT_BUDGET_WAIT_TIMEOUT: Duration = Duration::from_secs(5);

const STATE_IN_CACHE: u64 = 1;
const STATE_CONSUMER_ONE: u64 = 2;

#[derive(Debug, Clone)]
pub struct RangeCacheConfig {
    pub chunk_size: usize,
    pub max_cached_bytes: usize,
    pub readahead_chunks: usize,
    pub max_concurrent_fetches: usize,
    pub audio_ram_preload_cap_bytes: u64,
}

impl RangeCacheConfig {
    pub fn for_video() -> Self {
        Self {
            chunk_size: DEFAULT_VIDEO_CHUNK_BYTES,
            max_cached_bytes: DEFAULT_VIDEO_CACHE_BYTES,
            readahead_chunks: 3,
            max_concurrent_fetches: 3,
            audio_ram_preload_cap_bytes: 0,
        }
    }

    pub fn for_audio() -> Self {
        Self {
            chunk_size: DEFAULT_AUDIO_CHUNK_BYTES,
            max_cached_bytes: DEFAULT_AUDIO_CACHE_BYTES,
            readahead_chunks: 4,
            max_concurrent_fetches: 3,
            audio_ram_preload_cap_bytes: DEFAULT_AUDIO_RAM_PRELOAD_CAP,
        }
    }
}

#[derive(Debug, Clone, Default)]
pub struct RangeCacheStats {
    pub cache_hits: u64,
    pub cache_misses: u64,
    pub deduped_waits: u64,
    pub upstream_fetches: u64,
    pub cancelled_prefetches: u64,
    pub cached_bytes: usize,
    pub consumer_pinned_bytes: usize,
    pub evicted_pinned_bytes: usize,
    pub retained_bytes: usize,
    pub active_slice_leases: usize,
    pub cached_chunks: usize,
    pub cache_budget_bytes: usize,
    pub inflight_chunks: usize,
    pub audio_preloaded: bool,
}

/// Lock-free per-cache memory accounting covering LRU-resident bytes, consumer-pinned
/// `Arc` slice bytes (including chunks already evicted from LRU!), and active upstream
/// fetch reservations. Shared with `MediaStreamProxy` so unregistered streams whose slow
/// readers still hold slices continue to count against the cgroup-derived memory cap.
#[derive(Debug, Default)]
pub struct ChunkAccounting {
    cached_bytes: AtomicUsize,
    consumer_pinned_bytes: AtomicUsize,
    retained_bytes: AtomicUsize,
    active_slice_leases: AtomicUsize,
    active_fetch_bytes: AtomicUsize,
    pin_released: Notify,
}

impl ChunkAccounting {
    pub fn cached_bytes(&self) -> usize {
        self.cached_bytes.load(Ordering::Acquire)
    }

    pub fn consumer_pinned_bytes(&self) -> usize {
        self.consumer_pinned_bytes.load(Ordering::Acquire)
    }

    pub fn retained_bytes(&self) -> usize {
        self.retained_bytes.load(Ordering::Acquire)
    }

    pub fn evicted_pinned_bytes(&self) -> usize {
        self.retained_bytes().saturating_sub(self.cached_bytes())
    }

    pub fn active_slice_leases(&self) -> usize {
        self.active_slice_leases.load(Ordering::Acquire)
    }

    pub fn active_fetch_bytes(&self) -> usize {
        self.active_fetch_bytes.load(Ordering::Acquire)
    }

    fn add_cached(&self, len: usize) {
        if len > 0 {
            self.cached_bytes.fetch_add(len, Ordering::AcqRel);
        }
    }

    fn sub_cached(&self, len: usize) {
        if len > 0 {
            self.cached_bytes.fetch_sub(len, Ordering::AcqRel);
        }
    }

    fn add_consumer_pinned(&self, len: usize) {
        if len > 0 {
            self.consumer_pinned_bytes.fetch_add(len, Ordering::AcqRel);
        }
    }

    fn sub_consumer_pinned(&self, len: usize) {
        if len > 0 {
            self.consumer_pinned_bytes.fetch_sub(len, Ordering::AcqRel);
        }
    }

    fn add_retained(&self, len: usize) {
        if len > 0 {
            self.retained_bytes.fetch_add(len, Ordering::AcqRel);
        }
    }

    fn sub_retained(&self, len: usize) {
        if len > 0 {
            self.retained_bytes.fetch_sub(len, Ordering::AcqRel);
        }
    }

    fn add_active_fetch(&self, len: usize) {
        if len > 0 {
            self.active_fetch_bytes.fetch_add(len, Ordering::AcqRel);
        }
    }

    fn sub_active_fetch(&self, len: usize) {
        if len > 0 {
            self.active_fetch_bytes.fetch_sub(len, Ordering::AcqRel);
            self.pin_released.notify_waiters();
        }
    }

    fn notify_budget_released(&self) {
        self.pin_released.notify_waiters();
    }
}

struct ActiveFetchGuard {
    accounting: Arc<ChunkAccounting>,
    reserved: usize,
}

impl ActiveFetchGuard {
    fn new(accounting: Arc<ChunkAccounting>, reserved: usize) -> Self {
        Self {
            accounting,
            reserved,
        }
    }

    fn release_now(&mut self) {
        if self.reserved > 0 {
            let len = self.reserved;
            self.reserved = 0;
            self.accounting.sub_active_fetch(len);
        }
    }
}

impl Drop for ActiveFetchGuard {
    fn drop(&mut self) {
        self.release_now();
    }
}

/// Backing payload buffer tracked across both LRU residency and consumer `Arc` leases
/// via a single packed atomic state word (`bit 0 = in_cache`, `bits 1..63 = consumer_refs`).
/// All transitions are lock-free and strictly monotonic per chunk, preventing underflow
/// and deadlock on `Drop`.
#[derive(Debug)]
struct TrackedChunk {
    bytes: Vec<u8>,
    state: AtomicU64,
    accounting: Arc<ChunkAccounting>,
}

impl TrackedChunk {
    fn new(bytes: Vec<u8>, accounting: Arc<ChunkAccounting>) -> Self {
        Self {
            bytes,
            state: AtomicU64::new(0),
            accounting,
        }
    }

    fn len(&self) -> usize {
        self.bytes.len()
    }

    fn is_consumer_pinned(&self) -> bool {
        (self.state.load(Ordering::Acquire) >> 1) > 0
    }

    fn mark_in_cache(&self) {
        let len = self.bytes.len();
        if len == 0 {
            return;
        }
        let prev = self.state.fetch_or(STATE_IN_CACHE, Ordering::AcqRel);
        if (prev & STATE_IN_CACHE) == 0 {
            self.accounting.add_cached(len);
            if (prev >> 1) == 0 {
                self.accounting.add_retained(len);
            }
        }
    }

    fn unmark_in_cache(&self) {
        let len = self.bytes.len();
        if len == 0 {
            return;
        }
        let prev = self.state.fetch_and(!STATE_IN_CACHE, Ordering::AcqRel);
        if (prev & STATE_IN_CACHE) != 0 {
            self.accounting.sub_cached(len);
            if (prev >> 1) == 0 {
                self.accounting.sub_retained(len);
                self.accounting.notify_budget_released();
            }
        }
    }

    fn pin_consumer(&self) {
        let len = self.bytes.len();
        if len == 0 {
            return;
        }
        let prev = self.state.fetch_add(STATE_CONSUMER_ONE, Ordering::AcqRel);
        self.accounting
            .active_slice_leases
            .fetch_add(1, Ordering::AcqRel);
        if (prev >> 1) == 0 {
            self.accounting.add_consumer_pinned(len);
            if (prev & STATE_IN_CACHE) == 0 {
                self.accounting.add_retained(len);
            }
        }
    }

    fn unpin_consumer(&self) {
        let len = self.bytes.len();
        if len == 0 {
            return;
        }
        let prev = self.state.fetch_sub(STATE_CONSUMER_ONE, Ordering::AcqRel);
        self.accounting
            .active_slice_leases
            .fetch_sub(1, Ordering::AcqRel);
        if (prev >> 1) == 1 {
            self.accounting.sub_consumer_pinned(len);
            if (prev & STATE_IN_CACHE) == 0 {
                self.accounting.sub_retained(len);
            }
            // Wake any fetcher waiting for either orphaned RAM release or a newly unpinned
            // LRU entry eligible for eviction.
            self.accounting.notify_budget_released();
        }
    }
}

/// RAII consumer pin held while transferring a fetched chunk from `watch` to `CachedChunkSlice`.
#[derive(Debug)]
struct PinnedChunk {
    chunk: Arc<TrackedChunk>,
}

impl PinnedChunk {
    fn pin(chunk: Arc<TrackedChunk>) -> Self {
        chunk.pin_consumer();
        Self { chunk }
    }

    fn into_slice(self, range: Range<usize>) -> CachedChunkSlice {
        // Transfer the existing consumer pin directly to `CachedChunkSlice` without running Drop.
        let chunk = Arc::clone(&self.chunk);
        std::mem::forget(self);
        CachedChunkSlice { data: chunk, range }
    }
}

impl Clone for PinnedChunk {
    fn clone(&self) -> Self {
        Self::pin(Arc::clone(&self.chunk))
    }
}

impl Drop for PinnedChunk {
    fn drop(&mut self) {
        self.chunk.unpin_consumer();
    }
}

struct CachedChunk {
    data: Arc<TrackedChunk>,
    last_access: u64,
}

type ChunkResult = Result<PinnedChunk, String>;

fn empty_tracked_chunk() -> Arc<TrackedChunk> {
    static EMPTY: OnceLock<Arc<TrackedChunk>> = OnceLock::new();
    Arc::clone(EMPTY.get_or_init(|| {
        Arc::new(TrackedChunk::new(
            Vec::new(),
            Arc::new(ChunkAccounting::default()),
        ))
    }))
}

#[derive(Debug)]
pub struct CachedChunkSlice {
    data: Arc<TrackedChunk>,
    range: Range<usize>,
}

impl CachedChunkSlice {
    fn empty() -> Self {
        Self {
            data: empty_tracked_chunk(),
            range: 0..0,
        }
    }
}

impl Clone for CachedChunkSlice {
    fn clone(&self) -> Self {
        self.data.pin_consumer();
        Self {
            data: Arc::clone(&self.data),
            range: self.range.clone(),
        }
    }
}

impl Drop for CachedChunkSlice {
    fn drop(&mut self) {
        self.data.unpin_consumer();
    }
}

impl Deref for CachedChunkSlice {
    type Target = [u8];

    fn deref(&self) -> &Self::Target {
        &self.data.bytes[self.range.clone()]
    }
}

struct InFlightChunk {
    rx: watch::Receiver<Option<ChunkResult>>,
    is_prefetch: bool,
    generation: u64,
    abort_handle: AbortHandle,
}

struct CacheInner {
    entries: HashMap<u64, CachedChunk>,
    access_tick: u64,
    inflight: HashMap<u64, InFlightChunk>,
    last_fg_chunk: Option<u64>,
}

impl Drop for CacheInner {
    fn drop(&mut self) {
        for (_, removed) in self.entries.drain() {
            removed.data.unmark_in_cache();
        }
        for (_, inflight) in self.inflight.drain() {
            inflight.abort_handle.abort();
        }
    }
}

pub struct ConcurrentRangeCache {
    source: Arc<dyn MediaByteSource>,
    meta: StreamMetadata,
    cfg: RangeCacheConfig,
    budget_wait_timeout: Duration,
    accounting: Arc<ChunkAccounting>,
    inner: Mutex<CacheInner>,
    fetch_sem: Arc<Semaphore>,
    seek_generation: AtomicU64,
    cache_hits: AtomicU64,
    cache_misses: AtomicU64,
    deduped_waits: AtomicU64,
    upstream_fetches: AtomicU64,
    cancelled_prefetches: AtomicU64,
    audio_preload_started: AtomicBool,
    audio_preloaded: AtomicBool,
    closed: AtomicBool,
}

impl ConcurrentRangeCache {
    pub fn new(
        source: Arc<dyn MediaByteSource>,
        meta: StreamMetadata,
        cfg: RangeCacheConfig,
    ) -> Arc<Self> {
        Self::new_with_budget_wait(source, meta, cfg, DEFAULT_BUDGET_WAIT_TIMEOUT)
    }

    pub fn new_with_budget_wait(
        source: Arc<dyn MediaByteSource>,
        meta: StreamMetadata,
        cfg: RangeCacheConfig,
        budget_wait_timeout: Duration,
    ) -> Arc<Self> {
        let mut cfg = cfg;
        cfg.chunk_size = cfg.chunk_size.clamp(4096, 4 * 1024 * 1024);
        cfg.max_cached_bytes = cfg
            .max_cached_bytes
            .clamp(cfg.chunk_size * 2, 256 * 1024 * 1024);
        cfg.readahead_chunks = cfg.readahead_chunks.min(8);
        cfg.max_concurrent_fetches = cfg
            .max_concurrent_fetches
            .clamp(1, 8)
            .min(cfg.max_cached_bytes / cfg.chunk_size);
        let permits = cfg.max_concurrent_fetches;

        Arc::new(Self {
            source,
            meta,
            cfg,
            budget_wait_timeout,
            accounting: Arc::new(ChunkAccounting::default()),
            inner: Mutex::new(CacheInner {
                entries: HashMap::new(),
                access_tick: 0,
                inflight: HashMap::new(),
                last_fg_chunk: None,
            }),
            fetch_sem: Arc::new(Semaphore::new(permits)),
            seek_generation: AtomicU64::new(1),
            cache_hits: AtomicU64::new(0),
            cache_misses: AtomicU64::new(0),
            deduped_waits: AtomicU64::new(0),
            upstream_fetches: AtomicU64::new(0),
            cancelled_prefetches: AtomicU64::new(0),
            audio_preload_started: AtomicBool::new(false),
            audio_preloaded: AtomicBool::new(false),
            closed: AtomicBool::new(false),
        })
    }

    pub fn metadata(&self) -> &StreamMetadata {
        &self.meta
    }

    pub fn chunk_size(&self) -> usize {
        self.cfg.chunk_size
    }

    pub fn cache_budget_bytes(&self) -> usize {
        self.cfg.max_cached_bytes
    }

    pub fn accounting(&self) -> &Arc<ChunkAccounting> {
        &self.accounting
    }

    pub fn is_audio_preload_eligible(&self) -> bool {
        self.meta.is_audio
            && self.meta.supports_ranges
            && self.cfg.audio_ram_preload_cap_bytes > 0
            && self.meta.total_size.is_some_and(|sz| {
                sz > 0
                    && sz <= self.cfg.audio_ram_preload_cap_bytes
                    && (sz as usize) <= self.cfg.max_cached_bytes
            })
    }

    /// Starts background bounded RAM preloading for small/medium pure-audio tracks
    /// so every seek is 0 ms and NAS drives never spin up mid-track.
    pub fn maybe_start_audio_preload(self: &Arc<Self>) {
        if self.closed.load(Ordering::Acquire) || !self.is_audio_preload_eligible() {
            return;
        }
        if self.audio_preload_started.swap(true, Ordering::AcqRel) {
            return;
        }
        let total = self.meta.total_size.unwrap_or(0);
        let chunk_sz = self.cfg.chunk_size as u64;
        let total_chunks = total.div_ceil(chunk_sz);
        let cache = Arc::clone(self);
        tokio::spawn(async move {
            let seek_gen = cache.seek_generation.load(Ordering::Acquire);
            for chunk_idx in 0..total_chunks {
                if cache.closed.load(Ordering::Acquire) {
                    return;
                }
                if cache
                    .fetch_chunk_internal(chunk_idx, true, seek_gen)
                    .await
                    .is_err()
                {
                    return;
                }
            }
            if !cache.closed.load(Ordering::Acquire) {
                cache.audio_preloaded.store(true, Ordering::Release);
            }
        });
    }

    fn total_chunks(&self) -> Option<u64> {
        self.meta
            .total_size
            .map(|sz| sz.div_ceil(self.cfg.chunk_size as u64))
    }

    /// Evicts oldest unpinned LRU entries until `retained_bytes + active_fetch_bytes + needed <= max_bytes`.
    fn evict_unpinned_to_fit_locked(
        inner: &mut CacheInner,
        accounting: &ChunkAccounting,
        max_bytes: usize,
        needed_bytes: usize,
        protect_chunk: u64,
    ) {
        while accounting
            .retained_bytes()
            .saturating_add(accounting.active_fetch_bytes())
            .saturating_add(needed_bytes)
            > max_bytes
        {
            let victim = inner
                .entries
                .iter()
                .filter(|&(&idx, entry)| idx != protect_chunk && !entry.data.is_consumer_pinned())
                .min_by_key(|(_, entry)| entry.last_access)
                .map(|(&idx, _)| idx);
            let Some(victim_idx) = victim else {
                break;
            };
            if let Some(removed) = inner.entries.remove(&victim_idx) {
                removed.data.unmark_in_cache();
            }
        }
    }

    fn evict_lru_locked(
        inner: &mut CacheInner,
        accounting: &ChunkAccounting,
        max_bytes: usize,
        protect_chunk: u64,
    ) {
        // First evict oldest unpinned entries so retained RAM drops immediately.
        Self::evict_unpinned_to_fit_locked(inner, accounting, max_bytes, 0, protect_chunk);
        // Defensive cap on LRU-resident bytes even if remaining entries are consumer-pinned.
        while accounting.cached_bytes() > max_bytes && inner.entries.len() > 1 {
            let victim = inner
                .entries
                .iter()
                .filter(|&(&idx, _)| idx != protect_chunk)
                .min_by_key(|(_, entry)| entry.last_access)
                .map(|(&idx, _)| idx);
            let Some(victim_idx) = victim else {
                break;
            };
            if let Some(removed) = inner.entries.remove(&victim_idx) {
                removed.data.unmark_in_cache();
            }
        }
    }

    fn spawn_chunk_fetch(
        self: &Arc<Self>,
        chunk_idx: u64,
        is_prefetch: bool,
        generation: u64,
    ) -> InFlightChunk {
        let (tx, rx) = watch::channel(None);
        let cache = Arc::clone(self);
        let offset = chunk_idx.saturating_mul(self.cfg.chunk_size as u64);
        let len = self.cfg.chunk_size;

        let handle = tokio::spawn(async move {
            let Ok(_permit) = cache.fetch_sem.clone().acquire_owned().await else {
                let _ = tx.send(Some(Err("范围缓存已关闭".into())));
                return;
            };
            if cache.closed.load(Ordering::Acquire) {
                let _ = tx.send(Some(Err("范围缓存已关闭".into())));
                return;
            }

            // Enforce aggregate memory cap INCLUDING consumer-pinned Arc slices before allocating!
            let deadline = tokio::time::Instant::now() + cache.budget_wait_timeout;
            let mut fetch_guard = loop {
                if cache.closed.load(Ordering::Acquire) {
                    let _ = tx.send(Some(Err("范围缓存已关闭".into())));
                    return;
                }
                let notified = cache.accounting.pin_released.notified();
                tokio::pin!(notified);
                notified.as_mut().enable();

                enum BudgetStep {
                    Acquired(ActiveFetchGuard),
                    Wait,
                    AbortPrefetch,
                    Timeout,
                }
                let step = {
                    let mut inner = cache.inner.lock().await;
                    if cache.closed.load(Ordering::Acquire) {
                        let _ = tx.send(Some(Err("范围缓存已关闭".into())));
                        return;
                    }
                    Self::evict_unpinned_to_fit_locked(
                        &mut inner,
                        &cache.accounting,
                        cache.cfg.max_cached_bytes,
                        len,
                        chunk_idx,
                    );
                    let used = cache
                        .accounting
                        .retained_bytes()
                        .saturating_add(cache.accounting.active_fetch_bytes());
                    if used.saturating_add(len) <= cache.cfg.max_cached_bytes {
                        cache.accounting.add_active_fetch(len);
                        BudgetStep::Acquired(ActiveFetchGuard::new(
                            Arc::clone(&cache.accounting),
                            len,
                        ))
                    } else {
                        let prefetch_now = inner
                            .inflight
                            .get(&chunk_idx)
                            .map(|entry| entry.is_prefetch)
                            .unwrap_or(is_prefetch);
                        if prefetch_now {
                            inner.inflight.remove(&chunk_idx);
                            BudgetStep::AbortPrefetch
                        } else if tokio::time::Instant::now() >= deadline {
                            inner.inflight.remove(&chunk_idx);
                            BudgetStep::Timeout
                        } else {
                            BudgetStep::Wait
                        }
                    }
                };

                match step {
                    BudgetStep::Acquired(guard) => break guard,
                    BudgetStep::AbortPrefetch => {
                        let _ = tx.send(Some(Err(
                            "范围缓存预取让步：内存预算已由活跃读取切片占用".into(),
                        )));
                        return;
                    }
                    BudgetStep::Timeout => {
                        let _ = tx.send(Some(Err("范围缓存内存预算已被活跃读取切片占满".into())));
                        return;
                    }
                    BudgetStep::Wait => {
                        let _ = tokio::time::timeout_at(deadline, notified).await;
                    }
                }
            };

            cache.upstream_fetches.fetch_add(1, Ordering::Relaxed);
            let res = cache
                .source
                .read_range(offset, len)
                .await
                .and_then(|bytes| {
                    if bytes.len() > len {
                        Err("上游范围读取超出请求长度".into())
                    } else {
                        Ok(Arc::new(TrackedChunk::new(
                            bytes,
                            Arc::clone(&cache.accounting),
                        )))
                    }
                });

            let send_res: ChunkResult = {
                let mut inner = cache.inner.lock().await;
                fetch_guard.release_now();
                let out = match res {
                    Ok(chunk) => {
                        if !cache.closed.load(Ordering::Acquire) {
                            inner.access_tick = inner.access_tick.wrapping_add(1);
                            let tick = inner.access_tick;
                            chunk.mark_in_cache();
                            if let Some(old) = inner.entries.insert(
                                chunk_idx,
                                CachedChunk {
                                    data: Arc::clone(&chunk),
                                    last_access: tick,
                                },
                            ) {
                                old.data.unmark_in_cache();
                            }
                            Self::evict_lru_locked(
                                &mut inner,
                                &cache.accounting,
                                cache.cfg.max_cached_bytes,
                                chunk_idx,
                            );
                            Ok(PinnedChunk::pin(chunk))
                        } else {
                            Err("范围缓存已关闭".into())
                        }
                    }
                    Err(e) => Err(e),
                };
                inner.inflight.remove(&chunk_idx);
                out
            };
            let _ = tx.send(Some(send_res));
        });

        InFlightChunk {
            rx,
            is_prefetch,
            generation,
            abort_handle: handle.abort_handle(),
        }
    }

    async fn fetch_chunk_internal(
        self: &Arc<Self>,
        chunk_idx: u64,
        is_prefetch: bool,
        generation: u64,
    ) -> ChunkResult {
        if self.closed.load(Ordering::Acquire) {
            return Err("范围缓存已关闭".into());
        }
        if let Some(tc) = self.total_chunks()
            && chunk_idx >= tc
        {
            return Ok(PinnedChunk::pin(empty_tracked_chunk()));
        }

        let mut rx = {
            let mut inner = self.inner.lock().await;
            if self.closed.load(Ordering::Acquire) {
                return Err("范围缓存已关闭".into());
            }
            if inner.entries.contains_key(&chunk_idx) {
                let tick = inner.access_tick.wrapping_add(1);
                inner.access_tick = tick;
                let hit = inner.entries.get_mut(&chunk_idx).unwrap();
                hit.last_access = tick;
                if !is_prefetch {
                    self.cache_hits.fetch_add(1, Ordering::Relaxed);
                }
                return Ok(PinnedChunk::pin(Arc::clone(&hit.data)));
            }

            if let Some(existing) = inner.inflight.get_mut(&chunk_idx) {
                // Promote to foreground so concurrent seek cancellation will NOT abort an awaited chunk!
                if !is_prefetch {
                    existing.is_prefetch = false;
                    existing.generation = generation;
                    self.deduped_waits.fetch_add(1, Ordering::Relaxed);
                }
                existing.rx.clone()
            } else {
                if inner.inflight.len() >= MAX_PENDING_CHUNKS {
                    return Err("范围缓存待处理读取已达上限".into());
                }
                if !is_prefetch {
                    self.cache_misses.fetch_add(1, Ordering::Relaxed);
                }
                let entry = self.spawn_chunk_fetch(chunk_idx, is_prefetch, generation);
                let rx = entry.rx.clone();
                inner.inflight.insert(chunk_idx, entry);
                rx
            }
        };

        loop {
            if self.closed.load(Ordering::Acquire) {
                return Err("范围缓存已关闭".into());
            }
            if let Some(res) = rx.borrow().clone() {
                return res;
            }
            if rx.changed().await.is_err() {
                if self.closed.load(Ordering::Acquire) {
                    return Err("范围缓存已关闭".into());
                }
                // Task was aborted/dropped before sending result -> retry cleanly if foreground
                if is_prefetch {
                    return Err("prefetch cancelled".into());
                }
                let retry_gen = self.seek_generation.load(Ordering::Acquire);
                let mut inner = self.inner.lock().await;
                if self.closed.load(Ordering::Acquire) {
                    return Err("范围缓存已关闭".into());
                }
                if let Some(hit) = inner.entries.get(&chunk_idx) {
                    return Ok(PinnedChunk::pin(Arc::clone(&hit.data)));
                }
                if let Some(existing) = inner.inflight.get_mut(&chunk_idx) {
                    existing.is_prefetch = false;
                    rx = existing.rx.clone();
                } else {
                    if inner.inflight.len() >= MAX_PENDING_CHUNKS {
                        return Err("范围缓存待处理读取已达上限".into());
                    }
                    let entry = self.spawn_chunk_fetch(chunk_idx, false, retry_gen);
                    rx = entry.rx.clone();
                    inner.inflight.insert(chunk_idx, entry);
                }
            }
        }
    }

    async fn schedule_readahead(self: &Arc<Self>, current_chunk: u64, generation: u64) {
        if self.closed.load(Ordering::Acquire)
            || self.cfg.readahead_chunks == 0
            || !self.meta.supports_ranges
        {
            return;
        }
        // Avoid spawning speculative prefetches when consumer-pinned slices already saturate budget.
        if self
            .accounting
            .consumer_pinned_bytes()
            .saturating_add(self.cfg.chunk_size)
            > self.cfg.max_cached_bytes
        {
            return;
        }
        let max_chunk = self.total_chunks();
        let mut inner = self.inner.lock().await;
        if self.closed.load(Ordering::Acquire) {
            return;
        }
        for step in 1..=(self.cfg.readahead_chunks as u64) {
            if inner.inflight.len() >= MAX_PENDING_CHUNKS {
                break;
            }
            let next_idx = current_chunk.saturating_add(step);
            if let Some(tc) = max_chunk
                && next_idx >= tc
            {
                break;
            }
            if inner.entries.contains_key(&next_idx) || inner.inflight.contains_key(&next_idx) {
                continue;
            }
            let entry = self.spawn_chunk_fetch(next_idx, true, generation);
            inner.inflight.insert(next_idx, entry);
        }
    }

    async fn record_foreground_cursor_and_cancel_stale(&self, chunk_idx: u64) -> u64 {
        let mut inner = self.inner.lock().await;
        let is_seek_jump = match inner.last_fg_chunk {
            None => false,
            Some(prev) => {
                let ra = self.cfg.readahead_chunks as u64 + 1;
                chunk_idx < prev || chunk_idx > prev.saturating_add(ra)
            }
        };
        inner.last_fg_chunk = Some(chunk_idx);

        if !is_seek_jump {
            return self.seek_generation.load(Ordering::Acquire);
        }

        let new_gen = self.seek_generation.fetch_add(1, Ordering::AcqRel) + 1;
        let ra = self.cfg.readahead_chunks as u64;
        let stale_keys: Vec<u64> = inner
            .inflight
            .iter()
            .filter(|&(&idx, entry)| {
                entry.is_prefetch
                    && entry.generation < new_gen
                    && (idx < chunk_idx || idx > chunk_idx.saturating_add(ra))
            })
            .map(|(&idx, _)| idx)
            .collect();

        for k in stale_keys {
            if let Some(removed) = inner.inflight.remove(&k) {
                removed.abort_handle.abort();
                self.cancelled_prefetches.fetch_add(1, Ordering::Relaxed);
            }
        }
        new_gen
    }

    /// Reads one chunk-aligned slice starting at `offset` (up to `max_len` bytes, bounded
    /// to the end of the aligned chunk containing `offset`). Ideal for O(chunk_size)
    /// streaming directly into a loopback TCP socket without buffering large ranges.
    pub async fn read_chunk_slice(
        self: &Arc<Self>,
        offset: u64,
        max_len: usize,
    ) -> Result<CachedChunkSlice, String> {
        if self.closed.load(Ordering::Acquire) {
            return Err("范围缓存已关闭".into());
        }
        if max_len == 0 {
            return Ok(CachedChunkSlice::empty());
        }
        if let Some(total) = self.meta.total_size
            && offset >= total
        {
            return Ok(CachedChunkSlice::empty());
        }

        let chunk_sz = self.cfg.chunk_size as u64;
        let chunk_idx = offset / chunk_sz;
        let in_chunk_off = (offset % chunk_sz) as usize;
        let seek_gen = self
            .record_foreground_cursor_and_cancel_stale(chunk_idx)
            .await;

        let pinned_chunk = self
            .fetch_chunk_internal(chunk_idx, false, seek_gen)
            .await?;
        // Kick off read-ahead asynchronously after satisfying or alongside the foreground chunk
        self.schedule_readahead(chunk_idx, seek_gen).await;

        let chunk_len = pinned_chunk.chunk.len();
        if in_chunk_off >= chunk_len {
            return Ok(CachedChunkSlice::empty());
        }
        let avail = chunk_len - in_chunk_off;
        let take = avail.min(max_len);
        Ok(pinned_chunk.into_slice(in_chunk_off..in_chunk_off + take))
    }

    /// Reads `[offset .. offset + len)` across as many aligned chunks as needed.
    #[allow(dead_code)]
    pub async fn read_exact_range(
        self: &Arc<Self>,
        offset: u64,
        len: usize,
    ) -> Result<Vec<u8>, String> {
        if len > 4 * 1024 * 1024 {
            return Err("范围读取超过 4 MiB 上限；请按块流式读取".into());
        }
        let mut out = Vec::with_capacity(len.min(4 * 1024 * 1024));
        let mut cursor = offset;
        while out.len() < len {
            let need = len - out.len();
            let piece = self.read_chunk_slice(cursor, need).await?;
            if piece.is_empty() {
                break;
            }
            cursor = cursor.saturating_add(piece.len() as u64);
            out.extend_from_slice(&piece);
        }
        Ok(out)
    }

    /// Closes the cache, releases retained LRU chunks and cancels all in-flight reads.
    /// Any live `CachedChunkSlice` already leased to consumers stays valid and continues
    /// to be counted in `consumer_pinned_bytes` / `retained_bytes` until dropped.
    pub async fn cancel_all_prefetches(&self) {
        self.closed.store(true, Ordering::Release);
        {
            let mut inner = self.inner.lock().await;
            for (_, removed) in inner.inflight.drain() {
                removed.abort_handle.abort();
                if removed.is_prefetch {
                    self.cancelled_prefetches.fetch_add(1, Ordering::Relaxed);
                }
            }
            for (_, removed) in inner.entries.drain() {
                removed.data.unmark_in_cache();
            }
        }
        self.accounting.notify_budget_released();
    }

    pub async fn stats(&self) -> RangeCacheStats {
        let inner = self.inner.lock().await;
        let cached_bytes = self.accounting.cached_bytes();
        let consumer_pinned_bytes = self.accounting.consumer_pinned_bytes();
        let retained_bytes = self.accounting.retained_bytes();
        RangeCacheStats {
            cache_hits: self.cache_hits.load(Ordering::Relaxed),
            cache_misses: self.cache_misses.load(Ordering::Relaxed),
            deduped_waits: self.deduped_waits.load(Ordering::Relaxed),
            upstream_fetches: self.upstream_fetches.load(Ordering::Relaxed),
            cancelled_prefetches: self.cancelled_prefetches.load(Ordering::Relaxed),
            cached_bytes,
            consumer_pinned_bytes,
            evicted_pinned_bytes: retained_bytes.saturating_sub(cached_bytes),
            retained_bytes,
            active_slice_leases: self.accounting.active_slice_leases(),
            cached_chunks: inner.entries.len(),
            cache_budget_bytes: self.cfg.max_cached_bytes,
            inflight_chunks: inner.inflight.len(),
            audio_preloaded: self.audio_preloaded.load(Ordering::Acquire),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::media_io::BoxFuture;
    use std::sync::atomic::AtomicUsize;
    use std::time::Duration;

    struct MockByteSource {
        data: Vec<u8>,
        is_audio: bool,
        delay: Duration,
        calls: Arc<AtomicUsize>,
    }

    #[tokio::test]
    async fn pending_reads_are_bounded_and_close_cancels_every_waiter() {
        let source = Arc::new(MockByteSource {
            data: vec![29; 128 * 4096],
            is_audio: false,
            delay: Duration::from_secs(60),
            calls: Arc::new(AtomicUsize::new(0)),
        });
        let metadata = source.metadata().await.unwrap();
        let cache = ConcurrentRangeCache::new(
            source,
            metadata,
            RangeCacheConfig {
                chunk_size: 4096,
                max_cached_bytes: 8192,
                readahead_chunks: 0,
                max_concurrent_fetches: 8,
                audio_ram_preload_cap_bytes: 0,
            },
        );
        assert_eq!(cache.cfg.max_concurrent_fetches, 2);
        let mut readers = Vec::new();
        for index in 0..MAX_PENDING_CHUNKS + 6 {
            let cache = Arc::clone(&cache);
            readers.push(tokio::spawn(async move {
                cache.read_chunk_slice(index as u64 * 4096, 128).await
            }));
        }
        tokio::time::timeout(Duration::from_secs(2), async {
            while cache.stats().await.inflight_chunks < MAX_PENDING_CHUNKS {
                tokio::task::yield_now().await;
            }
        })
        .await
        .unwrap();
        let overflow = cache.read_chunk_slice(100 * 4096, 128).await.unwrap_err();
        assert!(overflow.contains("上限"), "{overflow}");
        assert_eq!(cache.stats().await.inflight_chunks, MAX_PENDING_CHUNKS);
        cache.cancel_all_prefetches().await;
        for reader in readers {
            assert!(
                tokio::time::timeout(Duration::from_secs(2), reader)
                    .await
                    .unwrap()
                    .unwrap()
                    .is_err()
            );
        }
        let stats = cache.stats().await;
        assert_eq!(stats.inflight_chunks, 0);
        assert_eq!(stats.cached_bytes, 0);
    }

    impl MediaByteSource for MockByteSource {
        fn metadata(&self) -> BoxFuture<'_, Result<StreamMetadata, String>> {
            let meta = StreamMetadata {
                total_size: Some(self.data.len() as u64),
                content_type: if self.is_audio {
                    "audio/flac".into()
                } else {
                    "video/x-matroska".into()
                },
                supports_ranges: true,
                etag: Some("\"mock-v1\"".into()),
                is_live: false,
                is_audio: self.is_audio,
            };
            Box::pin(async move { Ok(meta) })
        }

        fn read_range(&self, offset: u64, len: usize) -> BoxFuture<'_, Result<Vec<u8>, String>> {
            let calls = self.calls.clone();
            let delay = self.delay;
            let start = (offset as usize).min(self.data.len());
            let end = start.saturating_add(len).min(self.data.len());
            let slice = self.data[start..end].to_vec();
            Box::pin(async move {
                calls.fetch_add(1, Ordering::SeqCst);
                if !delay.is_zero() {
                    tokio::time::sleep(delay).await;
                }
                Ok(slice)
            })
        }
    }

    #[tokio::test]
    async fn singleflight_deduplicates_concurrent_same_chunk_reads() {
        let payload: Vec<u8> = (0..(32 * 1024)).map(|i| (i % 251) as u8).collect();
        let calls = Arc::new(AtomicUsize::new(0));
        let src = Arc::new(MockByteSource {
            data: payload.clone(),
            is_audio: false,
            delay: Duration::from_millis(60),
            calls: calls.clone(),
        });
        let meta = src.metadata().await.unwrap();
        let cache = ConcurrentRangeCache::new(
            src,
            meta,
            RangeCacheConfig {
                chunk_size: 4096,
                max_cached_bytes: 16 * 1024,
                readahead_chunks: 0,
                max_concurrent_fetches: 4,
                audio_ram_preload_cap_bytes: 0,
            },
        );

        // Fire 6 concurrent readers targeting chunk 0 simultaneously -> MUST trigger ONLY 1 upstream fetch!
        let mut joins = Vec::new();
        for i in 0..6u64 {
            let c = cache.clone();
            joins.push(tokio::spawn(async move {
                c.read_exact_range(i * 100, 512).await.unwrap()
            }));
        }
        for (i, j) in joins.into_iter().enumerate() {
            let got = j.await.unwrap();
            let off = i * 100;
            assert_eq!(got, &payload[off..off + 512]);
        }

        let st = cache.stats().await;
        assert_eq!(
            calls.load(Ordering::SeqCst),
            1,
            "6 concurrent same-chunk reads MUST coalesce into 1 upstream fetch! stats={st:?}"
        );
        assert!(st.deduped_waits >= 5);
    }

    #[tokio::test]
    async fn seek_cancels_stale_readahead_and_lru_bounds_memory() {
        let payload: Vec<u8> = (0..(128 * 1024)).map(|i| ((i * 7) % 256) as u8).collect();
        let calls = Arc::new(AtomicUsize::new(0));
        let src = Arc::new(MockByteSource {
            data: payload.clone(),
            is_audio: false,
            delay: Duration::from_millis(80),
            calls: calls.clone(),
        });
        let meta = src.metadata().await.unwrap();
        let cache = ConcurrentRangeCache::new(
            src,
            meta,
            RangeCacheConfig {
                chunk_size: 4096,
                max_cached_bytes: 12 * 1024, // strictly cap at 3 chunks
                readahead_chunks: 3,
                max_concurrent_fetches: 2,
                audio_ram_preload_cap_bytes: 0,
            },
        );

        // Read chunk 0 -> schedules prefetches for chunks 1, 2, 3
        let a = cache.read_exact_range(0, 1024).await.unwrap();
        assert_eq!(a, &payload[..1024]);

        // Immediately jump far ahead to chunk 20 -> MUST cancel stale prefetches 1..=3
        let b = cache.read_exact_range(20 * 4096 + 17, 6000).await.unwrap();
        assert_eq!(b, &payload[20 * 4096 + 17..20 * 4096 + 17 + 6000]);

        let st = cache.stats().await;
        assert!(
            st.cancelled_prefetches >= 1,
            "Expected stale prefetches to be cancelled on seek jump, stats={st:?}"
        );
        assert!(
            st.cached_bytes <= 12 * 1024,
            "LRU memory cap violated: cached_bytes={} > 12288",
            st.cached_bytes
        );
    }

    #[tokio::test]
    async fn bounded_audio_ram_preload_warms_full_track() {
        let payload: Vec<u8> = (0..(16 * 1024)).map(|i| (i % 199) as u8).collect();
        let calls = Arc::new(AtomicUsize::new(0));
        let src = Arc::new(MockByteSource {
            data: payload.clone(),
            is_audio: true,
            delay: Duration::from_millis(5),
            calls: calls.clone(),
        });
        let meta = src.metadata().await.unwrap();
        let cache = ConcurrentRangeCache::new(
            src,
            meta,
            RangeCacheConfig {
                chunk_size: 4096,
                max_cached_bytes: 32 * 1024,
                readahead_chunks: 2,
                max_concurrent_fetches: 2,
                audio_ram_preload_cap_bytes: 32 * 1024,
            },
        );
        assert!(cache.is_audio_preload_eligible());
        cache.maybe_start_audio_preload();

        // Wait up to 1s for preload completion
        for _ in 0..50 {
            if cache.stats().await.audio_preloaded {
                break;
            }
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
        let before = calls.load(Ordering::SeqCst);
        assert_eq!(before, 4);
        assert!(cache.stats().await.audio_preloaded);

        // Random seek to tail MUST hit RAM cache with ZERO additional upstream fetches!
        let tail = cache.read_exact_range(12 * 1024 + 50, 2000).await.unwrap();
        assert_eq!(tail, &payload[12 * 1024 + 50..12 * 1024 + 50 + 2000]);
        assert_eq!(calls.load(Ordering::SeqCst), before);
    }

    #[tokio::test]
    async fn chunk_slices_share_storage_and_survive_cache_release() {
        let payload: Vec<u8> = (0..8192).map(|index| (index % 251) as u8).collect();
        let calls = Arc::new(AtomicUsize::new(0));
        let source = Arc::new(MockByteSource {
            data: payload.clone(),
            is_audio: false,
            delay: Duration::ZERO,
            calls: calls.clone(),
        });
        let metadata = source.metadata().await.unwrap();
        let cache = ConcurrentRangeCache::new(
            source,
            metadata,
            RangeCacheConfig {
                chunk_size: 4096,
                max_cached_bytes: 8192,
                readahead_chunks: 0,
                max_concurrent_fetches: 1,
                audio_ram_preload_cap_bytes: 0,
            },
        );
        let first = cache.read_chunk_slice(10, 200).await.unwrap();
        let second = cache.read_chunk_slice(20, 200).await.unwrap();
        assert!(Arc::ptr_eq(&first.data, &second.data));
        assert_eq!(&*first, &payload[10..210]);
        assert_eq!(&*second, &payload[20..220]);
        assert_eq!(calls.load(Ordering::SeqCst), 1);
        assert!(
            cache
                .read_exact_range(0, 4 * 1024 * 1024 + 1)
                .await
                .is_err()
        );
        cache.cancel_all_prefetches().await;
        assert_eq!(cache.stats().await.cached_bytes, 0);
        assert_eq!(&*first, &payload[10..210]);
        assert!(cache.read_chunk_slice(10, 200).await.is_err());
        assert_eq!(calls.load(Ordering::SeqCst), 1);
    }

    #[tokio::test]
    async fn closing_cache_cancels_foreground_without_restart() {
        let calls = Arc::new(AtomicUsize::new(0));
        let source = Arc::new(MockByteSource {
            data: vec![7; 8192],
            is_audio: false,
            delay: Duration::from_secs(30),
            calls: calls.clone(),
        });
        let metadata = source.metadata().await.unwrap();
        let cache = ConcurrentRangeCache::new(
            source,
            metadata,
            RangeCacheConfig {
                chunk_size: 4096,
                max_cached_bytes: 8192,
                readahead_chunks: 0,
                max_concurrent_fetches: 1,
                audio_ram_preload_cap_bytes: 0,
            },
        );
        let reader_cache = cache.clone();
        let reader = tokio::spawn(async move { reader_cache.read_chunk_slice(0, 4096).await });
        tokio::time::timeout(Duration::from_secs(1), async {
            while calls.load(Ordering::SeqCst) == 0 {
                tokio::task::yield_now().await;
            }
        })
        .await
        .unwrap();
        cache.cancel_all_prefetches().await;
        assert!(
            tokio::time::timeout(Duration::from_secs(1), reader)
                .await
                .unwrap()
                .unwrap()
                .is_err()
        );
        assert_eq!(calls.load(Ordering::SeqCst), 1);
        assert!(cache.inner.lock().await.inflight.is_empty());
    }

    #[tokio::test]
    async fn streaming_cache_reuses_payload_storage() {
        let chunk_size = 2 * 1024 * 1024;
        let calls = Arc::new(AtomicUsize::new(0));
        let source = Arc::new(MockByteSource {
            data: vec![19; chunk_size * 3],
            is_audio: false,
            delay: Duration::ZERO,
            calls: calls.clone(),
        });
        let metadata = source.metadata().await.unwrap();
        let cache = ConcurrentRangeCache::new(
            source,
            metadata,
            RangeCacheConfig {
                chunk_size,
                max_cached_bytes: chunk_size * 2,
                readahead_chunks: 0,
                max_concurrent_fetches: 1,
                audio_ram_preload_cap_bytes: 0,
            },
        );
        let first = cache.read_chunk_slice(0, chunk_size).await.unwrap();
        let started = std::time::Instant::now();
        for _ in 0..256 {
            let piece = cache.read_chunk_slice(0, chunk_size).await.unwrap();
            assert!(Arc::ptr_eq(&first.data, &piece.data));
            std::hint::black_box(&*piece);
        }
        let shared_us = started.elapsed().as_micros();
        let started = std::time::Instant::now();
        for _ in 0..256 {
            std::hint::black_box(first.to_vec());
        }
        let copied_us = started.elapsed().as_micros();
        println!(
            "range-cache: 256 x {chunk_size} bytes; shared_us={shared_us}; copied_us={copied_us}; payload_copies=0; avoided_copy_bytes={}",
            256 * chunk_size
        );
        assert_eq!(calls.load(Ordering::SeqCst), 1);
        cache
            .read_chunk_slice(chunk_size as u64, chunk_size)
            .await
            .unwrap();
        cache
            .read_chunk_slice((chunk_size * 2) as u64, chunk_size)
            .await
            .unwrap();
        assert!(cache.stats().await.cached_bytes <= chunk_size * 2);
        assert_eq!(&*first, vec![19; chunk_size]);
        cache.cancel_all_prefetches().await;
        assert_eq!(cache.stats().await.cached_bytes, 0);
        assert_eq!(cache.stats().await.consumer_pinned_bytes, chunk_size);
        assert_eq!(cache.stats().await.evicted_pinned_bytes, chunk_size);
        drop(first);
        assert_eq!(cache.stats().await.consumer_pinned_bytes, 0);
        assert_eq!(cache.stats().await.retained_bytes, 0);
    }

    #[tokio::test]
    async fn consumer_pinned_slices_enforce_budget_backpressure_and_survive_eviction() {
        let payload: Vec<u8> = (0..(16 * 1024)).map(|i| (i % 233) as u8).collect();
        let calls = Arc::new(AtomicUsize::new(0));
        let source = Arc::new(MockByteSource {
            data: payload.clone(),
            is_audio: false,
            delay: Duration::ZERO,
            calls: calls.clone(),
        });
        let metadata = source.metadata().await.unwrap();
        let cache = ConcurrentRangeCache::new_with_budget_wait(
            source,
            metadata,
            RangeCacheConfig {
                chunk_size: 4096,
                max_cached_bytes: 8192, // Exactly 2 chunks
                readahead_chunks: 1,
                max_concurrent_fetches: 2,
                audio_ram_preload_cap_bytes: 0,
            },
            Duration::from_millis(80),
        );

        // Pin chunk 0 twice via clone -> unique backing bytes counted ONCE (4096), leases = 2
        let s0_a = cache.read_chunk_slice(0, 1024).await.unwrap();
        let s0_b = s0_a.clone();
        let st = cache.stats().await;
        assert_eq!(st.consumer_pinned_bytes, 4096);
        assert_eq!(st.active_slice_leases, 2);
        assert!(st.retained_bytes <= 8192);

        // Pin chunk 1 as well -> 100% of the 8192-byte budget is now pinned by active readers!
        let s1 = cache.read_chunk_slice(4096, 1024).await.unwrap();
        let st = cache.stats().await;
        assert_eq!(st.consumer_pinned_bytes, 8192);
        assert_eq!(st.retained_bytes, 8192);
        assert_eq!(st.active_slice_leases, 3);

        // Fetching chunk 2 while all 8192 bytes are consumer-pinned MUST fail with backpressure
        // rather than breaching the 8192-byte memory cap!
        let calls_before = calls.load(Ordering::SeqCst);
        let err = cache.read_chunk_slice(8192, 512).await.unwrap_err();
        assert!(err.contains("内存预算"), "unexpected error: {err}");
        assert_eq!(
            calls.load(Ordering::SeqCst),
            calls_before,
            "must not issue upstream fetch when memory budget is 100% pinned"
        );
        assert_eq!(cache.stats().await.retained_bytes, 8192);

        // Now start a foreground read of chunk 2 while releasing s1 after 15ms -> MUST wake and succeed!
        let cache_c = Arc::clone(&cache);
        let reader = tokio::spawn(async move { cache_c.read_chunk_slice(8192, 512).await });
        tokio::time::sleep(Duration::from_millis(15)).await;
        drop(s1);
        let s2 = reader.await.unwrap().unwrap();
        assert_eq!(&*s2, &payload[8192..8192 + 512]);
        let st = cache.stats().await;
        assert!(
            st.retained_bytes <= 8192,
            "retained_bytes breached budget: {}",
            st.retained_bytes
        );
        assert_eq!(st.consumer_pinned_bytes, 8192);

        // Close cache while readers still hold s0_a, s0_b, s2 -> cached_bytes = 0, pinned stays 8192
        cache.cancel_all_prefetches().await;
        let st = cache.stats().await;
        assert_eq!(st.cached_bytes, 0);
        assert_eq!(st.consumer_pinned_bytes, 8192);
        assert_eq!(st.evicted_pinned_bytes, 8192);
        assert_eq!(st.retained_bytes, 8192);

        drop(s0_a);
        // s0_b still pins chunk 0!
        assert_eq!(cache.stats().await.consumer_pinned_bytes, 8192);
        drop(s0_b);
        assert_eq!(cache.stats().await.consumer_pinned_bytes, 4096);
        assert_eq!(cache.stats().await.retained_bytes, 4096);
        drop(s2);
        let final_st = cache.stats().await;
        assert_eq!(final_st.cached_bytes, 0);
        assert_eq!(final_st.consumer_pinned_bytes, 0);
        assert_eq!(final_st.evicted_pinned_bytes, 0);
        assert_eq!(final_st.retained_bytes, 0);
        assert_eq!(final_st.active_slice_leases, 0);
    }

    #[tokio::test]
    async fn concurrent_slice_pinning_eviction_and_close_never_underflows_or_deadlocks() {
        let payload: Vec<u8> = (0..(32 * 1024)).map(|i| (i % 197) as u8).collect();
        let source = Arc::new(MockByteSource {
            data: payload,
            is_audio: false,
            delay: Duration::from_millis(2),
            calls: Arc::new(AtomicUsize::new(0)),
        });
        let metadata = source.metadata().await.unwrap();
        let cache = ConcurrentRangeCache::new_with_budget_wait(
            source,
            metadata,
            RangeCacheConfig {
                chunk_size: 4096,
                max_cached_bytes: 16 * 1024,
                readahead_chunks: 1,
                max_concurrent_fetches: 2,
                audio_ram_preload_cap_bytes: 0,
            },
            Duration::from_millis(200),
        );

        let mut tasks = Vec::new();
        for worker in 0..8u64 {
            let cache = Arc::clone(&cache);
            tasks.push(tokio::spawn(async move {
                for step in 0..16u64 {
                    let off = ((worker + step) % 8) * 4096;
                    if let Ok(slice) = cache.read_chunk_slice(off, 512).await {
                        let dup = slice.clone();
                        tokio::task::yield_now().await;
                        drop(slice);
                        drop(dup);
                    }
                }
            }));
        }
        for t in tasks {
            tokio::time::timeout(Duration::from_secs(5), t)
                .await
                .unwrap()
                .unwrap();
        }
        let st_mid = cache.stats().await;
        assert!(st_mid.retained_bytes <= 16 * 1024);
        assert_eq!(st_mid.consumer_pinned_bytes, 0);
        assert_eq!(st_mid.active_slice_leases, 0);

        cache.cancel_all_prefetches().await;
        let st_end = cache.stats().await;
        assert_eq!(st_end.cached_bytes, 0);
        assert_eq!(st_end.consumer_pinned_bytes, 0);
        assert_eq!(st_end.evicted_pinned_bytes, 0);
        assert_eq!(st_end.retained_bytes, 0);
        assert_eq!(st_end.active_slice_leases, 0);
    }
}
