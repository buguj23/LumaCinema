pub mod cue;
pub mod imgdecode;
pub mod nfo;
pub mod subtitles;

use crate::db::{LibraryDb, MediaItem, SubtitleBatchUpdate};
use chrono::Datelike;
use serde::Serialize;
use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, SystemTime, UNIX_EPOCH};
use tokio::process::Command as TokioCommand;
use tokio::sync::Semaphore;
mod uring;
use walkdir::WalkDir;

static GLOBAL_THUMB_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static GLOBAL_PREVIEW_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static GLOBAL_BARCODE_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static GLOBAL_FORGE_SEM: OnceLock<Arc<Semaphore>> = OnceLock::new();
static INFLIGHT_SINGLE_ENRICH: OnceLock<Mutex<HashSet<String>>> = OnceLock::new();
static PROBE_HDR_CACHE: OnceLock<Mutex<HashMap<PathBuf, (f64, bool)>>> = OnceLock::new();
static LAST_SCRUB_PRUNE_EPOCH: AtomicU64 = AtomicU64::new(0);
static PENDING_THUMBS: AtomicUsize = AtomicUsize::new(0);
static TMP_FILE_SEQ: AtomicU64 = AtomicU64::new(1);

fn inflight_single_enrich() -> &'static Mutex<HashSet<String>> {
    INFLIGHT_SINGLE_ENRICH.get_or_init(|| Mutex::new(HashSet::new()))
}

fn probe_hdr_cache() -> &'static Mutex<HashMap<PathBuf, (f64, bool)>> {
    PROBE_HDR_CACHE.get_or_init(|| Mutex::new(HashMap::new()))
}

fn thumb_semaphore() -> Arc<Semaphore> {
    GLOBAL_THUMB_SEM
        .get_or_init(|| Arc::new(Semaphore::new(2)))
        .clone()
}

fn preview_semaphore() -> Arc<Semaphore> {
    GLOBAL_PREVIEW_SEM
        .get_or_init(|| Arc::new(Semaphore::new(2)))
        .clone()
}

fn barcode_semaphore() -> Arc<Semaphore> {
    GLOBAL_BARCODE_SEM
        .get_or_init(|| Arc::new(Semaphore::new(4)))
        .clone()
}

fn forge_semaphore() -> Arc<Semaphore> {
    GLOBAL_FORGE_SEM
        .get_or_init(|| Arc::new(Semaphore::new(4)))
        .clone()
}

/// Prefix local media paths with `file:` so filenames beginning with `-` or containing protocol-like
/// colons can NEVER inject CLI options or invoke unexpected FFmpeg protocol handlers!
fn ffmpeg_input_arg(path: &Path) -> String {
    let raw = path.to_string_lossy();
    if raw.starts_with("file:") {
        raw.into_owned()
    } else {
        format!("file:{raw}")
    }
}

pub fn pending_thumb_count() -> usize {
    PENDING_THUMBS.load(Ordering::Acquire)
}

/// Async equivalent of `Path::is_file()` that offloads the `stat` syscall off Tokio worker threads
/// while preserving exact regular-file semantics (returns `false` for directories and missing paths).
pub(crate) async fn is_regular_file_async(path: &Path) -> bool {
    tokio::fs::metadata(path)
        .await
        .map(|m| m.is_file())
        .unwrap_or(false)
}

struct PendingGuard;
impl Drop for PendingGuard {
    fn drop(&mut self) {
        PENDING_THUMBS.fetch_sub(1, Ordering::AcqRel);
    }
}

const THUMB_CHANNEL_CAPACITY: usize = 64;
const THUMB_WORKER_CONCURRENCY: usize = 4;
pub const MAX_SCAN_DEPTH: usize = 8;
pub const SCAN_SYNC_CHUNK_SIZE: usize = 256;
pub const MAX_PENDING_ENRICH_JOBS: usize = 512;
const DIR_ARTWORK_CACHE_LIMIT: usize = 512;

struct BatchPendingGuard {
    remaining: usize,
}

impl BatchPendingGuard {
    fn new(count: usize) -> Self {
        PENDING_THUMBS.fetch_add(count, Ordering::AcqRel);
        Self { remaining: count }
    }

    fn take_one(&mut self) -> PendingGuard {
        debug_assert!(self.remaining > 0);
        self.remaining -= 1;
        PendingGuard
    }
}

impl Drop for BatchPendingGuard {
    fn drop(&mut self) {
        if self.remaining > 0 {
            PENDING_THUMBS.fetch_sub(self.remaining, Ordering::AcqRel);
        }
    }
}

const MEDIA_EXTS: &[&str] = &[
    "mkv", "mp4", "m4v", "mov", "ts", "m2ts", "webm", "avi", "flv", "wmv", "iso", "strm", "flac",
    "alac", "wav", "ape", "wv", "dsf", "dff", "mp3", "aac", "opus", "ogg", "cue",
];

const NON_THUMB_EXTS: &[&str] = &[
    "iso", "strm", "flac", "mp3", "wav", "aac", "opus", "ogg", "alac", "ape", "wv", "dsf", "dff",
    "cue",
];

mod artwork;
mod enrichment;
mod metadata;
#[cfg(test)]
mod tests;
mod walk;

#[allow(unused_imports)]
pub use artwork::*;
#[allow(unused_imports)]
use artwork::{extract_embedded_cover_async, extract_image_accent_hex};
#[allow(unused_imports)]
pub use enrichment::*;
#[allow(unused_imports)]
use enrichment::{
    PURE_BLACK_MEAN_LUMA, barcode_hdr_concat_filter_complex, barcode_hdr_fps_vf,
    cpu_hdr_tonemap_vf, drain_bounded_thumb_jobs_tracked, image_mean_luma_async,
    is_pure_black_luma, probe_duration_and_hdr_cached,
};
#[allow(unused_imports)]
pub use metadata::*;
#[allow(unused_imports)]
pub use walk::*;
#[cfg(test)]
#[allow(unused_imports)]
use walk::{is_extra_media_path, scan_directory_with_limits, scan_directory_with_subtitle_stats};
