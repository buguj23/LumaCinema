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
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use tokio::sync::{Mutex, Semaphore, watch};
use tokio::task::AbortHandle;

pub const DEFAULT_VIDEO_CHUNK_BYTES: usize = 2 * 1024 * 1024; // 2 MiB
pub const DEFAULT_AUDIO_CHUNK_BYTES: usize = 512 * 1024; // 512 KiB
pub const DEFAULT_VIDEO_CACHE_BYTES: usize = 64 * 1024 * 1024; // 64 MiB
pub const DEFAULT_AUDIO_CACHE_BYTES: usize = 32 * 1024 * 1024; // 32 MiB
pub const DEFAULT_AUDIO_RAM_PRELOAD_CAP: u64 = 32 * 1024 * 1024; // 32 MiB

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
    pub cached_chunks: usize,
    pub audio_preloaded: bool,
}

struct CachedChunk {
    data: Arc<Vec<u8>>,
    last_access: u64,
}

type ChunkResult = Result<Arc<Vec<u8>>, String>;

struct InFlightChunk {
    rx: watch::Receiver<Option<ChunkResult>>,
    is_prefetch: bool,
    generation: u64,
    abort_handle: AbortHandle,
}

struct CacheInner {
    entries: HashMap<u64, CachedChunk>,
    cached_bytes: usize,
    access_tick: u64,
    inflight: HashMap<u64, InFlightChunk>,
    last_fg_chunk: Option<u64>,
}

pub struct ConcurrentRangeCache {
    source: Arc<dyn MediaByteSource>,
    meta: StreamMetadata,
    cfg: RangeCacheConfig,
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
        let mut cfg = cfg;
        cfg.chunk_size = cfg.chunk_size.max(4096);
        cfg.max_cached_bytes = cfg.max_cached_bytes.max(cfg.chunk_size * 2);
        cfg.max_concurrent_fetches = cfg.max_concurrent_fetches.clamp(1, 8);
        let permits = cfg.max_concurrent_fetches;

        Arc::new(Self {
            source,
            meta,
            cfg,
            inner: Mutex::new(CacheInner {
                entries: HashMap::new(),
                cached_bytes: 0,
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
        if !self.is_audio_preload_eligible() {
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

    fn evict_lru_locked(inner: &mut CacheInner, max_bytes: usize, protect_chunk: u64) {
        while inner.cached_bytes > max_bytes && inner.entries.len() > 1 {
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
                inner.cached_bytes = inner.cached_bytes.saturating_sub(removed.data.len());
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
            cache.upstream_fetches.fetch_add(1, Ordering::Relaxed);
            let res = cache.source.read_range(offset, len).await.map(Arc::new);

            {
                let mut inner = cache.inner.lock().await;
                if let Ok(ref bytes) = res {
                    inner.access_tick = inner.access_tick.wrapping_add(1);
                    let tick = inner.access_tick;
                    if let Some(old) = inner.entries.insert(
                        chunk_idx,
                        CachedChunk {
                            data: Arc::clone(bytes),
                            last_access: tick,
                        },
                    ) {
                        inner.cached_bytes = inner.cached_bytes.saturating_sub(old.data.len());
                    }
                    inner.cached_bytes = inner.cached_bytes.saturating_add(bytes.len());
                    Self::evict_lru_locked(&mut inner, cache.cfg.max_cached_bytes, chunk_idx);
                }
                inner.inflight.remove(&chunk_idx);
            }
            let _ = tx.send(Some(res));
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
        if let Some(tc) = self.total_chunks()
            && chunk_idx >= tc
        {
            return Ok(Arc::new(Vec::new()));
        }

        let mut rx = {
            let mut inner = self.inner.lock().await;
            if inner.entries.contains_key(&chunk_idx) {
                let tick = inner.access_tick.wrapping_add(1);
                inner.access_tick = tick;
                let hit = inner.entries.get_mut(&chunk_idx).unwrap();
                hit.last_access = tick;
                if !is_prefetch {
                    self.cache_hits.fetch_add(1, Ordering::Relaxed);
                }
                return Ok(Arc::clone(&hit.data));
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
            if let Some(res) = rx.borrow().clone() {
                return res;
            }
            if rx.changed().await.is_err() {
                // Task was aborted/dropped before sending result -> retry cleanly if foreground
                if is_prefetch {
                    return Err("prefetch cancelled".into());
                }
                let retry_gen = self.seek_generation.load(Ordering::Acquire);
                let mut inner = self.inner.lock().await;
                if let Some(hit) = inner.entries.get(&chunk_idx) {
                    return Ok(Arc::clone(&hit.data));
                }
                if let Some(existing) = inner.inflight.get_mut(&chunk_idx) {
                    existing.is_prefetch = false;
                    rx = existing.rx.clone();
                } else {
                    let entry = self.spawn_chunk_fetch(chunk_idx, false, retry_gen);
                    rx = entry.rx.clone();
                    inner.inflight.insert(chunk_idx, entry);
                }
            }
        }
    }

    async fn schedule_readahead(self: &Arc<Self>, current_chunk: u64, generation: u64) {
        if self.cfg.readahead_chunks == 0 || !self.meta.supports_ranges {
            return;
        }
        let max_chunk = self.total_chunks();
        let mut inner = self.inner.lock().await;
        for step in 1..=(self.cfg.readahead_chunks as u64) {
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
    ) -> Result<Vec<u8>, String> {
        if max_len == 0 {
            return Ok(Vec::new());
        }
        if let Some(total) = self.meta.total_size
            && offset >= total
        {
            return Ok(Vec::new());
        }

        let chunk_sz = self.cfg.chunk_size as u64;
        let chunk_idx = offset / chunk_sz;
        let in_chunk_off = (offset % chunk_sz) as usize;
        let seek_gen = self
            .record_foreground_cursor_and_cancel_stale(chunk_idx)
            .await;

        let chunk_data = self
            .fetch_chunk_internal(chunk_idx, false, seek_gen)
            .await?;
        // Kick off read-ahead asynchronously after satisfying or alongside the foreground chunk
        self.schedule_readahead(chunk_idx, seek_gen).await;

        if in_chunk_off >= chunk_data.len() {
            return Ok(Vec::new());
        }
        let avail = chunk_data.len() - in_chunk_off;
        let take = avail.min(max_len);
        Ok(chunk_data[in_chunk_off..in_chunk_off + take].to_vec())
    }

    /// Reads `[offset .. offset + len)` across as many aligned chunks as needed.
    #[allow(dead_code)]
    pub async fn read_exact_range(
        self: &Arc<Self>,
        offset: u64,
        len: usize,
    ) -> Result<Vec<u8>, String> {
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

    /// Cancels all in-flight background prefetches and stops any active audio preload loop.
    pub async fn cancel_all_prefetches(&self) {
        self.closed.store(true, Ordering::Release);
        let mut inner = self.inner.lock().await;
        let keys: Vec<u64> = inner
            .inflight
            .iter()
            .filter(|(_, e)| e.is_prefetch)
            .map(|(&k, _)| k)
            .collect();
        for k in keys {
            if let Some(removed) = inner.inflight.remove(&k) {
                removed.abort_handle.abort();
                self.cancelled_prefetches.fetch_add(1, Ordering::Relaxed);
            }
        }
    }

    pub async fn stats(&self) -> RangeCacheStats {
        let inner = self.inner.lock().await;
        RangeCacheStats {
            cache_hits: self.cache_hits.load(Ordering::Relaxed),
            cache_misses: self.cache_misses.load(Ordering::Relaxed),
            deduped_waits: self.deduped_waits.load(Ordering::Relaxed),
            upstream_fetches: self.upstream_fetches.load(Ordering::Relaxed),
            cancelled_prefetches: self.cancelled_prefetches.load(Ordering::Relaxed),
            cached_bytes: inner.cached_bytes,
            cached_chunks: inner.entries.len(),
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
}
