use super::*;

pub(super) async fn drain_bounded_thumb_jobs_tracked<F, Fut>(
    jobs: Vec<PendingEnrichJob>,
    mut batch_guard: BatchPendingGuard,
    worker_count: usize,
    channel_capacity: usize,
    work: F,
) where
    F: Fn(PendingEnrichJob) -> Fut + Send + Sync + 'static,
    Fut: std::future::Future<Output = ()> + Send + 'static,
{
    if jobs.is_empty() {
        return;
    }
    let worker_total = worker_count.clamp(1, jobs.len());
    let (tx, rx) =
        tokio::sync::mpsc::channel::<(PendingEnrichJob, PendingGuard)>(channel_capacity.max(1));
    let shared_rx = Arc::new(tokio::sync::Mutex::new(rx));
    let work = Arc::new(work);

    let mut workers = Vec::with_capacity(worker_total);
    for _ in 0..worker_total {
        let rx_c = shared_rx.clone();
        let work_c = work.clone();
        workers.push(tokio::spawn(async move {
            loop {
                let next = {
                    let mut guard = rx_c.lock().await;
                    guard.recv().await
                };
                let Some((job, _pending_guard)) = next else {
                    break;
                };
                work_c(job).await;
            }
        }));
    }

    for job in jobs {
        let item_guard = batch_guard.take_one();
        if tx.send((job, item_guard)).await.is_err() {
            break;
        }
    }
    drop(tx);

    for handle in workers {
        let _ = handle.await;
    }
}

async fn enrich_single_job(
    db: LibraryDb,
    job: PendingEnrichJob,
    thumb_cache_dir: PathBuf,
    sem: Arc<Semaphore>,
) {
    let Ok(_permit) = sem.acquire_owned().await else {
        return;
    };
    let probe_target = job.backing_path.as_deref().unwrap_or(&job.path);
    let probe = probe_media_info(probe_target).await;
    let effective_duration = if job.clip_end_sec > job.clip_start_sec {
        Some(job.clip_end_sec - job.clip_start_sec)
    } else if job.clip_start_sec > 0.0 {
        probe
            .duration_sec
            .map(|d| (d - job.clip_start_sec).max(0.0))
            .filter(|&d| d > 0.5)
    } else {
        probe.duration_sec
    };
    let mut thumb = if job.needs_thumb {
        generate_thumbnail_with_duration_async(
            probe_target,
            &thumb_cache_dir,
            probe.duration_sec,
            probe.is_hdr,
        )
        .await
    } else {
        None
    };
    // Extract embedded album art (`attached_pic` stream index) for FLAC/MP3/M4A/MKV when no local poster exists!
    if thumb.is_none()
        && job.existing_art_path.is_none()
        && let Some(pic_idx) = probe.attached_pic_stream_index
    {
        thumb = extract_embedded_cover_async(probe_target, &thumb_cache_dir, pic_idx).await;
    }
    let art_for_accent: Option<PathBuf> = job
        .existing_art_path
        .clone()
        .or_else(|| thumb.as_deref().map(PathBuf::from));
    let accent = match art_for_accent {
        Some(ref ap) => extract_image_accent_hex(ap).await,
        None => None,
    };
    let mp = job.path.to_string_lossy().to_string();
    if thumb.is_some()
        || effective_duration.is_some()
        || !probe.badges.is_empty()
        || accent.is_some()
    {
        let _ = tokio::task::spawn_blocking(move || {
            db.update_probed_metadata(
                &mp,
                thumb.as_deref(),
                effective_duration,
                &probe.badges,
                accent.as_deref(),
            )
        })
        .await;
    } else {
        let _ = tokio::task::spawn_blocking(move || db.mark_enrichment_done(&mp)).await;
    }
}

/// Spawns a bounded background worker pool for thumbnail + ffprobe metadata + embedded cover + ambient color enrichment
/// (O(1) spawned tasks via bounded `mpsc` backpressure, max 2 concurrent FFmpeg/ffprobe jobs globally via
/// `thumb_semaphore()`, atomic `.tmp` rename, duration-proportional seek, and leak-free live pending counter).
pub fn spawn_background_thumbnails(
    db: LibraryDb,
    mut jobs: Vec<PendingEnrichJob>,
    thumb_cache_dir: PathBuf,
) {
    if jobs.is_empty() {
        return;
    }
    if jobs.len() > MAX_PENDING_ENRICH_JOBS {
        jobs.truncate(MAX_PENDING_ENRICH_JOBS);
    }
    let batch_guard = BatchPendingGuard::new(jobs.len());
    tokio::spawn(async move {
        let dir_c = thumb_cache_dir.clone();
        let _ = tokio::task::spawn_blocking(move || std::fs::create_dir_all(&dir_c)).await;
        let sem = thumb_semaphore();
        drain_bounded_thumb_jobs_tracked(
            jobs,
            batch_guard,
            THUMB_WORKER_CONCURRENCY,
            THUMB_CHANNEL_CAPACITY,
            move |job| enrich_single_job(db.clone(), job, thumb_cache_dir.clone(), sem.clone()),
        )
        .await;
    });
}

#[derive(Default)]
struct ProbedMedia {
    duration_sec: Option<f64>,
    badges: Vec<String>,
    attached_pic_stream_index: Option<u32>,
    is_hdr: bool,
    has_audio: bool,
}

async fn probe_media_info(media_path: &Path) -> ProbedMedia {
    let input_arg = ffmpeg_input_arg(media_path);
    let mut cmd = TokioCommand::new("ffprobe");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .args([
            "-v",
            "error",
            "-show_entries",
            "format=duration:stream=index,codec_type,codec_name,width,height,pix_fmt,color_transfer,bits_per_raw_sample,sample_rate,profile:stream_disposition=attached_pic:stream_side_data",
            "-of",
            "json",
            &input_arg,
        ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[media_path], &[]).await;
    let Ok(Ok(out)) = tokio::time::timeout(Duration::from_secs(3), cmd.output()).await else {
        return ProbedMedia::default();
    };
    if !out.status.success() {
        return ProbedMedia::default();
    }
    let Ok(json) = serde_json::from_slice::<serde_json::Value>(&out.stdout) else {
        return ProbedMedia::default();
    };

    let mut info = ProbedMedia::default();
    if let Some(d) = json
        .get("format")
        .and_then(|f| f.get("duration"))
        .and_then(|v| v.as_str())
        .and_then(|s| s.parse::<f64>().ok())
        && d.is_finite()
        && d > 0.5
    {
        info.duration_sec = Some(d);
    }

    let mut push_badge = |b: &str| {
        if !info.badges.iter().any(|x| x.eq_ignore_ascii_case(b)) {
            info.badges.push(b.to_string());
        }
    };

    if let Some(streams) = json.get("streams").and_then(|s| s.as_array()) {
        for s in streams {
            let ctype = s.get("codec_type").and_then(|v| v.as_str()).unwrap_or("");
            let cname = s
                .get("codec_name")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .to_ascii_lowercase();
            let attached_pic = s
                .get("disposition")
                .and_then(|d| d.get("attached_pic"))
                .and_then(|v| v.as_i64())
                .unwrap_or(0)
                != 0;
            if attached_pic && info.attached_pic_stream_index.is_none() {
                info.attached_pic_stream_index =
                    s.get("index").and_then(|v| v.as_u64()).map(|n| n as u32);
            }
            if ctype == "video" && !attached_pic {
                let w = s.get("width").and_then(|v| v.as_u64()).unwrap_or(0);
                let h = s.get("height").and_then(|v| v.as_u64()).unwrap_or(0);
                if w >= 7200 || h >= 4000 {
                    push_badge("8K");
                } else if w >= 3600 || h >= 2000 {
                    push_badge("4K");
                } else if w >= 1800 || h >= 1000 {
                    push_badge("1080P");
                } else if w >= 1200 || h >= 700 {
                    push_badge("720P");
                }

                match cname.as_str() {
                    "hevc" | "h265" => push_badge("HEVC"),
                    "av1" => push_badge("AV1"),
                    "vp9" => push_badge("VP9"),
                    "h264" => push_badge("AVC"),
                    _ => {}
                }

                let pix = s
                    .get("pix_fmt")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_ascii_lowercase();
                let bits = s
                    .get("bits_per_raw_sample")
                    .and_then(|v| v.as_str())
                    .unwrap_or("");
                if pix.contains("12le")
                    || pix.contains("12be")
                    || pix.contains("p012")
                    || bits == "12"
                {
                    push_badge("12-bit");
                } else if pix.contains("10le")
                    || pix.contains("10be")
                    || pix.contains("p010")
                    || bits == "10"
                {
                    push_badge("10-bit");
                }

                let ct = s
                    .get("color_transfer")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_ascii_lowercase();
                if ct == "smpte2084" {
                    info.is_hdr = true;
                    push_badge("HDR");
                } else if ct == "arib-std-b67" {
                    info.is_hdr = true;
                    push_badge("HLG");
                }
                // Inspect true stream side_data_list for Dolby Vision RPU & HDR10+ dynamic metadata!
                if let Some(side_data) = s.get("side_data_list").and_then(|v| v.as_array()) {
                    for sd in side_data {
                        let sd_type = sd
                            .get("side_data_type")
                            .and_then(|v| v.as_str())
                            .unwrap_or("")
                            .to_ascii_lowercase();
                        if sd_type.contains("dovi") || sd_type.contains("dolby vision") {
                            info.is_hdr = true;
                            push_badge("DV");
                        } else if sd_type.contains("2094-40") || sd_type.contains("hdr10+") {
                            info.is_hdr = true;
                            push_badge("HDR10+");
                        }
                    }
                }
            } else if ctype == "audio" {
                info.has_audio = true;
                let profile = s
                    .get("profile")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_ascii_lowercase();
                let sample_rate = s
                    .get("sample_rate")
                    .and_then(|v| v.as_str())
                    .and_then(|v| v.parse::<u32>().ok())
                    .unwrap_or(0);
                let bits_raw = s
                    .get("bits_per_raw_sample")
                    .and_then(|v| v.as_str())
                    .and_then(|v| v.parse::<u32>().ok())
                    .unwrap_or(0);
                let is_lossless_codec = matches!(
                    cname.as_str(),
                    "flac"
                        | "alac"
                        | "ape"
                        | "wavpack"
                        | "dsd_lsbf"
                        | "dsd_msbf"
                        | "dsd_lsbf_planar"
                        | "dsd_msbf_planar"
                ) || cname.starts_with("pcm_");
                // JAS Hi-Res Audio standard: lossless stream with sample_rate > 48 kHz OR bit depth >= 24-bit
                if is_lossless_codec
                    && (sample_rate > 48_000 || bits_raw >= 24 || cname.starts_with("dsd_"))
                {
                    push_badge("Hi-Res");
                }
                match cname.as_str() {
                    "flac" => push_badge("FLAC"),
                    "opus" => push_badge("Opus"),
                    "aac" => push_badge("AAC"),
                    "truehd" => {
                        if profile.contains("atmos") {
                            push_badge("Atmos");
                        } else {
                            push_badge("TrueHD");
                        }
                    }
                    "eac3" if profile.contains("atmos") => push_badge("Atmos"),
                    "dts" => {
                        if profile.contains("ma") || profile.contains("hd") {
                            push_badge("DTS-HD");
                        } else {
                            push_badge("DTS");
                        }
                    }
                    _ => {}
                }
            }
        }
    }
    info
}

async fn run_ffmpeg_thumb(
    media_path: &Path,
    out: &Path,
    seek_sec: Option<&str>,
    width: u32,
    smart_scene: bool,
    is_hdr: bool,
) -> bool {
    run_ffmpeg_thumb_inner(media_path, out, seek_sec, width, smart_scene, is_hdr, false).await
}

async fn run_ffmpeg_thumb_fast(
    media_path: &Path,
    out: &Path,
    seek_sec: Option<&str>,
    width: u32,
    is_hdr: bool,
) -> bool {
    run_ffmpeg_thumb_inner(media_path, out, seek_sec, width, false, is_hdr, true).await
}

async fn run_ffmpeg_thumb_inner(
    media_path: &Path,
    out: &Path,
    seek_sec: Option<&str>,
    width: u32,
    smart_scene: bool,
    is_hdr: bool,
    prefer_cpu_hdr: bool,
) -> bool {
    let run_once = |vf: String| {
        let mp = media_path.to_path_buf();
        let out_p = out.to_path_buf();
        let ss_opt = seek_sec.map(str::to_string);
        async move {
            let seq = TMP_FILE_SEQ.fetch_add(1, Ordering::Relaxed);
            let tmp = out_p.with_extension(format!("tmp.{}.{seq}.jpg", std::process::id()));
            let input_arg = ffmpeg_input_arg(&mp);
            let mut cmd = TokioCommand::new("ffmpeg");
            cmd.kill_on_drop(true)
                .stdin(Stdio::null())
                .stdout(Stdio::null())
                .stderr(Stdio::null())
                .args(["-y", "-hide_banner", "-loglevel", "error"]);
            if let Some(ss) = ss_opt.as_deref() {
                cmd.args(["-ss", ss]);
            }
            cmd.args([
                "-i",
                &input_arg,
                "-frames:v",
                "1",
                "-vf",
                &vf,
                "-color_range",
                "pc",
                "-q:v",
                "3",
                &tmp.to_string_lossy(),
            ]);

            let timeout_secs = if smart_scene { 8 } else { 6 };
            if let Some(out_dir) = out_p.parent() {
                crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[mp.as_path()], &[out_dir])
                    .await;
            } else {
                crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[mp.as_path()], &[]).await;
            }
            let status_ok = matches!(
                tokio::time::timeout(Duration::from_secs(timeout_secs), cmd.status()).await,
                Ok(Ok(st)) if st.success()
            );
            tokio::task::spawn_blocking(move || {
                let valid = status_ok
                    && tmp.is_file()
                    && tmp.metadata().map(|m| m.len() > 256).unwrap_or(false);
                if valid {
                    if std::fs::rename(&tmp, &out_p).is_ok() {
                        return true;
                    }
                    let _ = std::fs::remove_file(&tmp);
                    return out_p.is_file()
                        && out_p.metadata().map(|m| m.len() > 256).unwrap_or(false);
                }
                let _ = std::fs::remove_file(&tmp);
                false
            })
            .await
            .unwrap_or(false)
        }
    };

    let thumb_prefix = if smart_scene { "thumbnail=n=18," } else { "" };
    if is_hdr {
        if !prefer_cpu_hdr {
            // Modern FFmpeg n9.1 libplacebo spline + perceptual gamut tone-mapping (matches mpv 1:1, zero washed-out PQ gray!)
            let vf_placebo = format!(
                "{thumb_prefix}libplacebo=w={width}:h=-2:tonemapping=spline:gamut_mode=perceptual:colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=full,format=yuv420p"
            );
            if run_once(vf_placebo).await {
                return true;
            }
        }
        // Linearize PQ/HLG before spatial downscaling (TM-05), then downscale in linear float
        // before mobius tonemap for fast, ringing-free CPU HDR fallback.
        let vf_cpu_tm = cpu_hdr_tonemap_vf(thumb_prefix, width);
        if run_once(vf_cpu_tm).await {
            return true;
        }
    }

    let scale_flags = if prefer_cpu_hdr && width <= 320 {
        "bilinear"
    } else {
        "lanczos"
    };
    let vf_sdr =
        format!("{thumb_prefix}scale={width}:-2:flags={scale_flags}:out_range=pc,format=yuv420p");
    run_once(vf_sdr).await
}

/// Builds the CPU HDR tonemap fallback video filter graph.
/// Linearizes PQ/HLG input (`zscale=t=linear:npl=100,format=gbrpf32le`) STRICTLY BEFORE
/// spatial downscaling (`scale=...`) to prevent nonlinear PQ downscale ringing (TM-05),
/// while still downscaling in linear float before `tonemap=mobius`.
pub(super) fn cpu_hdr_tonemap_vf(thumb_prefix: &str, width: u32) -> String {
    format!(
        "{thumb_prefix}zscale=t=linear:npl=100,format=gbrpf32le,scale={width}:-2:flags=bilinear,zscale=p=bt709,tonemap=tonemap=mobius:desat=0,zscale=t=bt709:m=bt709:r=pc,format=yuv420p"
    )
}

pub(super) fn barcode_hdr_fps_vf(rate: f64, w: usize, h: usize) -> String {
    format!(
        "fps={rate:.6},zscale=t=linear:npl=100,format=gbrpf32le,scale={w}:{h}:flags=fast_bilinear,zscale=p=bt709,tonemap=tonemap=mobius:desat=0,zscale=t=bt709:m=bt709:r=pc,format=rgb24"
    )
}

pub(super) fn barcode_hdr_concat_filter_complex(n: usize, w: usize, h: usize) -> String {
    let mut fc = String::with_capacity(n * 120 + 256);
    for i in 0..n {
        fc.push_str(&format!(
            "[{i}:v]trim=end_frame=1,setpts=PTS-STARTPTS,zscale=t=linear:npl=100,format=gbrpf32le,scale={w}:{h}:flags=fast_bilinear[v{i}];"
        ));
    }
    for i in 0..n {
        fc.push_str(&format!("[v{i}]"));
    }
    fc.push_str(&format!(
        "concat=n={n}:v=1:a=0,zscale=p=bt709,tonemap=tonemap=mobius:desat=0,zscale=t=bt709:m=bt709:r=pc,format=rgb24[out]"
    ));
    fc
}

/// Computes mean sRGB relative luminance (0.0..1.0) of a decoded small thumbnail in-process.
/// Returns None when decoding is unavailable (callers treat unknown luma as acceptable).
pub(super) async fn image_mean_luma_async(img_path: &Path) -> Option<f64> {
    let p = img_path.to_path_buf();
    let rgb =
        tokio::task::spawn_blocking(move || imgdecode::decode_image_to_small_rgb24(&p, 32, 18))
            .await
            .ok()??;
    if rgb.is_empty() {
        return None;
    }
    let mut sum = 0.0f64;
    let mut n = 0.0f64;
    for px in rgb.as_chunks::<3>().0 {
        sum += (0.2126 * px[0] as f64 + 0.7152 * px[1] as f64 + 0.0722 * px[2] as f64) / 255.0;
        n += 1.0;
    }
    if n > 0.0 { Some(sum / n) } else { None }
}

/// Pure-black leader/transition frames have mean sRGB luma around 0.0..0.015 (letterbox ~0.02).
pub(super) const PURE_BLACK_MEAN_LUMA: f64 = 0.032;

pub(super) fn is_pure_black_luma(luma: Option<f64>) -> bool {
    luma.map(|l| l < PURE_BLACK_MEAN_LUMA).unwrap_or(false)
}

/// Captures a crisp 1280px HD cinema still frame at `timestamp_sec` (or smart scene-selected midpoint if < 0).
/// Used both for 1-click "设为封面剧照" inside the player and for Cinema Ticket still artwork!
pub async fn capture_still_frame_async(
    media_path: &Path,
    timestamp_sec: f64,
    cache_dir: &Path,
    prefix: &str,
) -> Option<String> {
    let mp_check = media_path.to_path_buf();
    let cd_check = cache_dir.to_path_buf();
    let ext = media_path
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    if NON_THUMB_EXTS.contains(&ext.as_str()) {
        return None;
    }
    let safe_ts = if timestamp_sec.is_finite() && timestamp_sec >= 0.0 {
        timestamp_sec.clamp(0.0, 604_800.0)
    } else {
        -1.0
    };
    let mut h: u64 = 14695981039346656037;
    for b in media_path.to_string_lossy().as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(1099511628211);
    }
    let ts_bucket = if safe_ts >= 0.0 {
        (safe_ts * 10.0).round() as u64
    } else {
        0
    };
    let out = cache_dir.join(format!("{prefix}_{h:016x}_{ts_bucket}.jpg"));
    let out_check = out.clone();
    let (exists_media, cached_hit) = tokio::task::spawn_blocking(move || {
        if !mp_check.is_file() {
            return (false, false);
        }
        let _ = std::fs::create_dir_all(&cd_check);
        let hit =
            out_check.is_file() && out_check.metadata().map(|m| m.len() > 512).unwrap_or(false);
        (true, hit)
    })
    .await
    .unwrap_or((false, false));
    if !exists_media {
        return None;
    }
    if cached_hit {
        return Some(out.to_string_lossy().to_string());
    }
    let _permit = preview_semaphore().acquire_owned().await.ok()?;
    let probe = probe_media_info(media_path).await;
    let target = if safe_ts >= 0.5 {
        safe_ts
    } else {
        match probe.duration_sec {
            Some(d) if d >= 120.0 => (d * 0.18).clamp(20.0, 360.0),
            Some(d) if d >= 15.0 => (d * 0.22).clamp(3.0, 25.0),
            Some(d) if d > 2.0 => d * 0.3,
            _ => 3.0,
        }
    };
    let smart = safe_ts < 0.5;
    if smart {
        // Auto-selected stills (Hero poster fallback, smart cover) skip pure-black leader/fade frames.
        // Explicit timestamps (safe_ts >= 0.5) below are always honored verbatim.
        let dur = probe.duration_sec.unwrap_or(60.0).max(4.0);
        let frac_candidates = [0.18f64, 0.28, 0.38, 0.50, 0.62];
        let mut last_ok = false;
        for (attempt, frac) in frac_candidates.iter().enumerate() {
            let cand = (dur * frac).clamp(0.5, (dur - 0.5).max(0.5));
            let ss = format!("{cand:.2}");
            let ok = run_ffmpeg_thumb(media_path, &out, Some(&ss), 1280, true, probe.is_hdr).await
                || run_ffmpeg_thumb(media_path, &out, Some(&ss), 1280, false, probe.is_hdr).await;
            if ok {
                last_ok = true;
                let luma = image_mean_luma_async(&out).await;
                if !is_pure_black_luma(luma) || attempt + 1 == frac_candidates.len() {
                    return Some(out.to_string_lossy().to_string());
                }
            }
        }
        if last_ok {
            return Some(out.to_string_lossy().to_string());
        }
    }
    let ss = format!("{target:.2}");
    if run_ffmpeg_thumb(media_path, &out, Some(&ss), 1280, smart, probe.is_hdr).await {
        return Some(out.to_string_lossy().to_string());
    }
    if smart && run_ffmpeg_thumb(media_path, &out, Some(&ss), 1280, false, probe.is_hdr).await {
        return Some(out.to_string_lossy().to_string());
    }
    if run_ffmpeg_thumb(media_path, &out, Some("3"), 1280, false, probe.is_hdr).await {
        return Some(out.to_string_lossy().to_string());
    }
    None
}

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ForgeFrameCandidate {
    pub index: usize,
    pub timestamp_sec: f64,
    pub image_path: String,
    pub accent_hex: String,
}

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct TicketAudioClip {
    pub audio_path: String,
    pub timestamp_sec: f64,
    pub clip_duration_sec: f64,
    pub waveform: Vec<f32>,
}

fn splitmix64_unit(mut x: u64) -> f64 {
    x = x.wrapping_add(0x9e3779b97f4a7c15);
    let mut z = x;
    z = (z ^ (z >> 30)).wrapping_mul(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)).wrapping_mul(0x94d049bb133111eb);
    z ^= z >> 31;
    // Map top 53 bits uniformly into [0.0, 1.0)
    ((z >> 11) as f64) / ((1u64 << 53) as f64)
}

/// Extracts `count` (default 10) HDR-tone-mapped cinematic frame candidates across a video
/// for the Reverse-1999-style Ticket Forging Gacha Ceremony & Visual Timeline Filmstrip.
/// Pass `seed == 0` for fast cached evenly-spaced draw, or a non-zero `seed` for a fresh
/// randomized strata gacha re-draw!
pub async fn extract_forge_frames_async(
    media_path: &Path,
    count: usize,
    seed: u64,
    cache_dir: &Path,
) -> (f64, Vec<ForgeFrameCandidate>) {
    let safe_count = count.clamp(1, 16);
    let ext = media_path
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    if NON_THUMB_EXTS.contains(&ext.as_str()) || !is_regular_file_async(media_path).await {
        return (0.0, Vec::new());
    }

    let forge_dir = cache_dir.join("forge");
    let fd_c = forge_dir.clone();
    let _ = tokio::task::spawn_blocking(move || std::fs::create_dir_all(&fd_c)).await;

    let probe = probe_media_info(media_path).await;
    let duration = probe.duration_sec.unwrap_or(60.0).max(4.0);
    let is_hdr = probe.is_hdr;

    let mut h: u64 = 14695981039346656037;
    for b in media_path.to_string_lossy().as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(1099511628211);
    }

    // Spread frames across 7%..92% of film duration, skipping pure black intro/end credits.
    // When `seed != 0`, jitter each stratum randomly so "重新抽取 10 帧" yields brand-new moments!
    let start_frac = 0.06;
    let end_frac = 0.93;
    let span = end_frac - start_frac;
    let stratum = span / (safe_count as f64);
    let mut timestamps = Vec::with_capacity(safe_count);
    for i in 0..safe_count {
        let t_norm = if seed != 0 {
            let u = splitmix64_unit(
                h ^ seed.wrapping_mul(0x517cc1b727220a95)
                    ^ ((i as u64) + 1).wrapping_mul(0x9e3779b97f4a7c15),
            );
            start_frac + (i as f64) * stratum + (0.12 + 0.76 * u) * stratum
        } else if safe_count <= 1 {
            0.35
        } else {
            0.07 + (0.92 - 0.07) * (i as f64 / (safe_count - 1) as f64)
        };
        let ts = (duration * t_norm).clamp(0.5, (duration - 0.5).max(0.5));
        // Stratum bounds [lo, hi] for pure-black re-rolls, keeping cards distinct across the film
        let str_lo_norm = start_frac + (i as f64) * stratum;
        let str_hi_norm = start_frac + ((i as f64) + 1.0) * stratum;
        let lo = (duration * str_lo_norm).clamp(0.5, (duration - 0.5).max(0.5));
        let hi = (duration * str_hi_norm).clamp(0.5, (duration - 0.5).max(0.5));
        timestamps.push((i, ts, lo, hi));
    }

    let seed_tag: u32 = if seed == 0 {
        0
    } else {
        ((seed ^ (seed >> 32)) as u32) & 0xffff
    };

    // Extract concurrently bounded by process-global semaphore (4 permits across all callers)
    let sem = forge_semaphore();
    let mut handles = Vec::with_capacity(safe_count);
    for (idx, ts, lo, hi) in timestamps {
        let sem_c = sem.clone();
        let mp = media_path.to_path_buf();
        let out = if seed == 0 {
            forge_dir.join(format!("gacha_{h:016x}_{idx:02}.jpg"))
        } else {
            forge_dir.join(format!("gacha_{h:016x}_s{seed_tag:04x}_{idx:02}.jpg"))
        };
        handles.push(tokio::spawn(async move {
            let _permit = sem_c.acquire_owned().await.ok()?;
            let out_check = out.clone();
            let cached = tokio::task::spawn_blocking(move || {
                out_check.is_file() && out_check.metadata().map(|m| m.len() > 512).unwrap_or(false)
            })
            .await
            .unwrap_or(false);
            let mut cur_ts = ts;
            let ok = if cached {
                true
            } else {
                let ss = format!("{cur_ts:.2}");
                run_ffmpeg_thumb_fast(&mp, &out, Some(&ss), 720, is_hdr).await
            };
            if !ok {
                return None;
            }
            // Skip pure-black frames by re-rolling inside this card's stratum (bounded, never drops the card)
            let mut luma = image_mean_luma_async(&out).await;
            for attempt in 1..=5u64 {
                if !is_pure_black_luma(luma) {
                    break;
                }
                // Attempts 1..2 stay inside this card's stratum; 3..5 widen across the whole film body
                // so cards whose stratum falls entirely inside a long black leader can still escape.
                let (search_lo, search_hi) = if attempt <= 2 {
                    (lo, hi)
                } else {
                    (
                        (duration * start_frac).max(0.5),
                        (duration * end_frac)
                            .min((duration - 0.5).max(0.5))
                            .max(1.0),
                    )
                };
                let span = (search_hi - search_lo).max(0.1);
                let u = splitmix64_unit(
                    h ^ seed.wrapping_mul(0x517cc1b727220a95)
                        ^ (attempt.wrapping_mul(0x9e3779b97f4a7c15) ^ ((idx as u64) << 20)),
                );
                let cand_ts = (search_lo + (0.12 + 0.76 * u) * span).clamp(search_lo, search_hi);
                let ss = format!("{cand_ts:.2}");
                if run_ffmpeg_thumb_fast(&mp, &out, Some(&ss), 720, is_hdr).await {
                    cur_ts = cand_ts;
                    luma = image_mean_luma_async(&out).await;
                } else {
                    break;
                }
            }
            let accent = extract_image_accent_hex(&out)
                .await
                .unwrap_or_else(|| "#d4a853".to_string());
            Some(ForgeFrameCandidate {
                index: idx,
                timestamp_sec: cur_ts,
                image_path: out.to_string_lossy().to_string(),
                accent_hex: accent,
            })
        }));
    }

    let mut out_frames = Vec::with_capacity(safe_count);
    for jh in handles {
        if let Ok(Some(f)) = jh.await {
            out_frames.push(f);
        }
    }
    out_frames.sort_by_key(|f| f.index);

    // Keep forge cache bounded (max 120 MiB / 180 frames)
    let fd_prune = forge_dir.clone();
    let _ = tokio::task::spawn_blocking(move || {
        prune_scrub_cache_dir(&fd_prune, 120 * 1024 * 1024, 180)
    })
    .await;

    (duration, out_frames)
}

/// Fast single-frame preview for the Visual Custom Frame Scrubber (zero blind timestamp guessing).
pub async fn extract_custom_frame_async(
    media_path: &Path,
    timestamp_sec: f64,
    cache_dir: &Path,
) -> Option<(String, String)> {
    let forge_dir = cache_dir.join("forge");
    let img =
        capture_still_frame_async(media_path, timestamp_sec.max(0.0), &forge_dir, "custom").await?;
    let accent = extract_image_accent_hex(Path::new(&img))
        .await
        .unwrap_or_else(|| "#d4a853".to_string());
    Some((img, accent))
}

fn compute_waveform_bins_from_s16le(pcm_bytes: &[u8], bins: usize) -> Vec<f32> {
    let n_bins = bins.clamp(16, 256);
    if pcm_bytes.len() < 4 {
        return vec![0.25; n_bins];
    }
    let samples: Vec<f32> = pcm_bytes
        .as_chunks::<2>()
        .0
        .iter()
        .map(|&b| i16::from_le_bytes(b) as f32 / 32768.0)
        .collect();
    if samples.is_empty() {
        return vec![0.25; n_bins];
    }
    let mut rms = Vec::with_capacity(n_bins);
    let mut peak = 0.001_f32;
    for i in 0..n_bins {
        let s0 = (i * samples.len()) / n_bins;
        let s1 = (((i + 1) * samples.len()) / n_bins)
            .max(s0 + 1)
            .min(samples.len());
        let mut sum_sq = 0.0_f64;
        for &v in &samples[s0..s1] {
            sum_sq += (v as f64) * (v as f64);
        }
        let val = (sum_sq / ((s1 - s0).max(1) as f64)).sqrt() as f32;
        if val > peak {
            peak = val;
        }
        rms.push(val);
    }
    // Gentle perceptual dynamic compression (gamma 0.65) so quiet dialogue & swells both read cleanly
    rms.into_iter()
        .map(|v| (v / peak).clamp(0.0, 1.0).powf(0.65))
        .collect()
}

/// Extracts a 120-bin normalized RMS amplitude envelope (0.0..1.0) directly from an already-cached
/// audio clip file when no `.wf` sidecar is present.
async fn extract_audio_waveform_bins(audio_path: &Path, bins: usize) -> Vec<f32> {
    let n_bins = bins.clamp(16, 256);
    let input_arg = ffmpeg_input_arg(audio_path);
    let mut cmd = TokioCommand::new("ffmpeg");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .args([
            "-hide_banner",
            "-loglevel",
            "error",
            "-i",
            &input_arg,
            "-ac",
            "1",
            "-ar",
            "4000",
            "-f",
            "s16le",
            "pipe:1",
        ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[audio_path], &[]).await;
    let Ok(Ok(out)) = tokio::time::timeout(Duration::from_secs(6), cmd.output()).await else {
        return vec![0.25; n_bins];
    };
    if !out.status.success() || out.stdout.len() < 4 {
        return vec![0.25; n_bins];
    }
    compute_waveform_bins_from_s16le(&out.stdout, n_bins)
}

/// Extracts a 5–30s fade-in/fade-out audio highlight clip (Opus .ogg with AAC .m4a fallback)
/// from a film at either the ticket's scene timestamp or a fresh random highlight moment,
/// plus its genuine 120-point RMS waveform envelope in ONE SINGLE `ffmpeg` pass with atomic rename!
pub async fn extract_ticket_audio_clip_async(
    media_path: &Path,
    timestamp_sec: f64,
    random_mode: bool,
    duration_sec: f64,
    cache_dir: &Path,
) -> Result<TicketAudioClip, String> {
    if !is_regular_file_async(media_path).await {
        return Err("影片原文件不存在或已移动".to_string());
    }
    let probe = probe_media_info(media_path).await;
    if !probe.has_audio {
        return Err("该影片未检测到可播放的音轨".to_string());
    }
    let total_dur = probe.duration_sec.unwrap_or(60.0).max(2.0);
    let clip_dur = if duration_sec.is_finite() {
        duration_sec.clamp(5.0, 30.0)
    } else {
        20.0
    }
    .min((total_dur - 0.5).max(1.5));

    let max_start = (total_dur - clip_dur - 0.5).max(0.0);
    let start_ts = if random_mode || !timestamp_sec.is_finite() || timestamp_sec < 0.0 {
        let mut rb = [0u8; 8];
        if getrandom::fill(&mut rb).is_err() {
            let ns = chrono::Local::now().timestamp_nanos_opt().unwrap_or(42) as u64;
            rb = ns.to_le_bytes();
        }
        let u = splitmix64_unit(u64::from_le_bytes(rb));
        if total_dur > clip_dur + 4.0 {
            let lo = (total_dur * 0.10).min(max_start);
            let hi = (total_dur * 0.84).min(max_start).max(lo);
            lo + (hi - lo) * u
        } else {
            (max_start * u).clamp(0.0, max_start)
        }
    } else {
        timestamp_sec.clamp(0.0, max_start)
    };

    let audio_dir = cache_dir.join("ticket_audio");
    let ad_c = audio_dir.clone();
    let _ = tokio::task::spawn_blocking(move || std::fs::create_dir_all(&ad_c)).await;

    let mut h: u64 = 14695981039346656037;
    for b in media_path.to_string_lossy().as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(1099511628211);
    }
    let bucket = (start_ts * 2.0).round() as u64;
    let ogg_path = audio_dir.join(format!("clip_{h:016x}_{bucket}.ogg"));
    let m4a_path = audio_dir.join(format!("clip_{h:016x}_{bucket}.m4a"));

    let cached_path = {
        let o1 = ogg_path.clone();
        let o2 = m4a_path.clone();
        tokio::task::spawn_blocking(move || {
            if o1.is_file() && o1.metadata().map(|m| m.len() > 256).unwrap_or(false) {
                Some(o1)
            } else if o2.is_file() && o2.metadata().map(|m| m.len() > 256).unwrap_or(false) {
                Some(o2)
            } else {
                None
            }
        })
        .await
        .ok()
        .flatten()
    };

    let (final_path, waveform) = if let Some(p) = cached_path {
        let wf_path = p.with_extension("wf.json");
        let cached_wf: Option<Vec<f32>> = tokio::task::spawn_blocking(move || {
            std::fs::read_to_string(&wf_path)
                .ok()
                .and_then(|s| serde_json::from_str::<Vec<f32>>(&s).ok())
                .filter(|v| v.len() == 120)
        })
        .await
        .ok()
        .flatten();
        let wf = match cached_wf {
            Some(v) => v,
            None => extract_audio_waveform_bins(&p, 120).await,
        };
        (p, wf)
    } else {
        let input_arg = ffmpeg_input_arg(media_path);
        let ss = format!("{start_ts:.2}");
        let dur_s = format!("{clip_dur:.2}");
        let fade_in = (clip_dur * 0.15).min(0.6);
        let fade_out_dur = (clip_dur * 0.2).min(1.1);
        let fade_out_st = (clip_dur - fade_out_dur).max(0.0);
        let fc = format!(
            "[0:a:0]afade=t=in:st=0:d={fade_in:.2},afade=t=out:st={fade_out_st:.2}:d={fade_out_dur:.2},asplit=2[aenc][apcm]"
        );

        let run_single_pass =
            |final_p: PathBuf, codec: &'static str, muxer: &'static str, ext: &'static str| {
                let mp = media_path.to_path_buf();
                let ad = audio_dir.clone();
                let input_arg_c = input_arg.clone();
                let ss_c = ss.clone();
                let dur_c = dur_s.clone();
                let fc_c = fc.clone();
                async move {
                    let seq = TMP_FILE_SEQ.fetch_add(1, Ordering::Relaxed);
                    let tmp_p =
                        final_p.with_extension(format!("{ext}.tmp.{}.{seq}", std::process::id()));
                    let mut cmd = TokioCommand::new("ffmpeg");
                    cmd.kill_on_drop(true)
                        .stdin(Stdio::null())
                        .stderr(Stdio::null())
                        .args([
                            "-y",
                            "-hide_banner",
                            "-loglevel",
                            "error",
                            "-ss",
                            &ss_c,
                            "-i",
                            &input_arg_c,
                            "-t",
                            &dur_c,
                            "-filter_complex",
                            &fc_c,
                            "-map",
                            "[aenc]",
                            "-vn",
                            "-sn",
                            "-dn",
                            "-ac",
                            "2",
                            "-ar",
                            "48000",
                            "-c:a",
                            codec,
                            "-b:a",
                            "128k",
                            "-f",
                            muxer,
                        ])
                        .arg(&tmp_p)
                        .args([
                            "-map", "[apcm]", "-vn", "-sn", "-dn", "-ac", "1", "-ar", "4000", "-f",
                            "s16le", "pipe:1",
                        ]);
                    crate::sandbox::configure_ffmpeg_landlock(
                        &mut cmd,
                        &[mp.as_path()],
                        &[ad.as_path()],
                    )
                    .await;
                    let out_res = tokio::time::timeout(Duration::from_secs(12), cmd.output()).await;
                    let Ok(Ok(out)) = out_res else {
                        let _ = tokio::fs::remove_file(&tmp_p).await;
                        return None;
                    };
                    let ok_bytes = out.status.success()
                        && tokio::fs::metadata(&tmp_p)
                            .await
                            .map(|m| m.len() > 256)
                            .unwrap_or(false);
                    if !ok_bytes {
                        let _ = tokio::fs::remove_file(&tmp_p).await;
                        return None;
                    }
                    let wf = compute_waveform_bins_from_s16le(&out.stdout, 120);
                    let final_c = final_p.clone();
                    let wf_c = wf.clone();
                    let renamed = tokio::task::spawn_blocking(move || {
                        if std::fs::rename(&tmp_p, &final_c).is_ok() {
                            let wf_path = final_c.with_extension("wf.json");
                            if let Ok(js) = serde_json::to_string(&wf_c) {
                                let _ = std::fs::write(&wf_path, js);
                            }
                            true
                        } else {
                            let _ = std::fs::remove_file(&tmp_p);
                            false
                        }
                    })
                    .await
                    .unwrap_or(false);
                    if renamed { Some((final_p, wf)) } else { None }
                }
            };

        if let Some(pair) = run_single_pass(ogg_path, "libopus", "ogg", "ogg").await {
            pair
        } else if let Some(pair) = run_single_pass(m4a_path, "aac", "mp4", "m4a").await {
            pair
        } else {
            return Err("音频片段提取失败，请检查 ffmpeg 编解码支持".to_string());
        }
    };

    // Keep audio cache bounded (max 40 MiB / 64 files including .wf.json sidecars)
    let ad_prune = audio_dir.clone();
    tokio::task::spawn_blocking(move || {
        let _ = prune_scrub_cache_dir(&ad_prune, 40 * 1024 * 1024, 64);
    });

    Ok(TicketAudioClip {
        audio_path: final_path.to_string_lossy().to_string(),
        timestamp_sec: start_ts,
        clip_duration_sec: clip_dur,
        waveform,
    })
}

/// Deduplicated background enrichment for a directly-opened local media file (without requiring a full folder scan!).
/// Extracts HD cinema still frame + ffprobe codecs/badges/duration + ambient accent color so Hero, Continue Watching,
/// Poster Wall, and Cinema Tickets immediately display crisp movie artwork instead of blank gradients!
pub fn spawn_single_media_enrichment(
    db: LibraryDb,
    media_path: PathBuf,
    thumb_cache_dir: PathBuf,
) -> bool {
    let key = media_path.to_string_lossy().to_string();
    if key.is_empty() {
        return false;
    }
    {
        let mut set = inflight_single_enrich()
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if !set.insert(key.clone()) {
            return false;
        }
    }
    let ext = media_path
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    let needs_thumb = !NON_THUMB_EXTS.contains(&ext.as_str());
    PENDING_THUMBS.fetch_add(1, Ordering::AcqRel);

    tokio::spawn(async move {
        let _pending_guard = PendingGuard;
        struct InflightGuard(String);
        impl Drop for InflightGuard {
            fn drop(&mut self) {
                let mut set = inflight_single_enrich()
                    .lock()
                    .unwrap_or_else(|e| e.into_inner());
                set.remove(&self.0);
            }
        }
        let _inflight = InflightGuard(key.clone());

        if !is_regular_file_async(&media_path).await {
            return;
        }
        let _ = tokio::fs::create_dir_all(&thumb_cache_dir).await;
        let Ok(_permit) = thumb_semaphore().acquire_owned().await else {
            return;
        };
        let probe = probe_media_info(&media_path).await;
        let mut thumb = if needs_thumb {
            generate_thumbnail_with_duration_async(
                &media_path,
                &thumb_cache_dir,
                probe.duration_sec,
                probe.is_hdr,
            )
            .await
        } else {
            None
        };
        if thumb.is_none()
            && let Some(pic_idx) = probe.attached_pic_stream_index
        {
            thumb = extract_embedded_cover_async(&media_path, &thumb_cache_dir, pic_idx).await;
        }
        let accent = match thumb.as_deref() {
            Some(tp) => extract_image_accent_hex(Path::new(tp)).await,
            None => None,
        };
        let db_sub = db.clone();
        let mp_sub = media_path.clone();
        let _ = subtitles::index_media_subtitles_async(&db_sub, &mp_sub, false).await;

        if thumb.is_some()
            || probe.duration_sec.is_some()
            || !probe.badges.is_empty()
            || accent.is_some()
        {
            let _ = tokio::task::spawn_blocking(move || {
                db.update_probed_metadata(
                    &key,
                    thumb.as_deref(),
                    probe.duration_sec,
                    &probe.badges,
                    accent.as_deref(),
                )
            })
            .await;
        } else {
            let _ = tokio::task::spawn_blocking(move || db.mark_enrichment_done(&key)).await;
        }
    });
    true
}

async fn generate_thumbnail_with_duration_async(
    media_path: &Path,
    cache_dir: &Path,
    duration_sec: Option<f64>,
    is_hdr: bool,
) -> Option<String> {
    let out = thumb_cache_path(media_path, cache_dir);
    if tokio::fs::metadata(&out)
        .await
        .map(|m| m.is_file() && m.len() > 256)
        .unwrap_or(false)
    {
        return Some(out.to_string_lossy().to_string());
    }
    // Duration-proportional seek + smart scene-selection picks a crisp 1280px HD cinema still (avoiding logos/black fades!)
    let target_sec = match duration_sec {
        Some(d) if d >= 120.0 => (d * 0.15).clamp(20.0, 320.0),
        Some(d) if d >= 20.0 => (d * 0.18).clamp(4.0, 22.0),
        Some(d) if d > 2.0 => (d * 0.25).max(1.0),
        _ => 3.0,
    };
    let ss = format!("{target_sec:.1}");
    if run_ffmpeg_thumb(media_path, &out, Some(&ss), 1280, true, is_hdr).await {
        return Some(out.to_string_lossy().to_string());
    }
    if run_ffmpeg_thumb(media_path, &out, Some(&ss), 1280, false, is_hdr).await {
        return Some(out.to_string_lossy().to_string());
    }
    if target_sec > 3.5 && run_ffmpeg_thumb(media_path, &out, Some("3"), 1280, false, is_hdr).await
    {
        return Some(out.to_string_lossy().to_string());
    }
    if run_ffmpeg_thumb(media_path, &out, None, 1280, false, is_hdr).await {
        return Some(out.to_string_lossy().to_string());
    }
    None
}

/// LRU disk cap for `thumbs/scrub/` preview frames (prevents unbounded growth over time).
pub fn prune_scrub_cache_dir(scrub_dir: &Path, max_bytes: u64, max_files: usize) -> usize {
    if !scrub_dir.is_dir() {
        return 0;
    }
    let mut entries: Vec<(PathBuf, u64, std::time::SystemTime)> = Vec::new();
    let mut total_bytes = 0u64;
    if let Ok(rd) = std::fs::read_dir(scrub_dir) {
        for ent in rd.flatten() {
            let p = ent.path();
            if p.is_file()
                && let Ok(meta) = ent.metadata()
            {
                let len = meta.len();
                let mtime = meta.modified().unwrap_or(std::time::UNIX_EPOCH);
                total_bytes = total_bytes.saturating_add(len);
                entries.push((p, len, mtime));
            }
        }
    }
    if entries.len() <= max_files && total_bytes <= max_bytes {
        return 0;
    }
    // Oldest first
    entries.sort_by_key(|(_, _, mt)| *mt);
    let mut removed = 0usize;
    let mut remaining_files = entries.len();
    for (p, len, _) in entries {
        if remaining_files <= max_files && total_bytes <= max_bytes {
            break;
        }
        if std::fs::remove_file(&p).is_ok() {
            removed += 1;
            remaining_files = remaining_files.saturating_sub(1);
            total_bytes = total_bytes.saturating_sub(len);
        }
    }
    removed
}

/// Fast on-demand scrubber frame preview (cached by 2-second bucket in `cache_dir/scrub/` with throttled LRU cap).
/// Uses fast CPU scale (skipping Vulkan `libplacebo` cold-init) and cached HDR probe to keep hover previews instant!
pub async fn generate_scrubber_frame_async(
    media_path: &Path,
    timestamp_sec: f64,
    cache_dir: &Path,
) -> Option<String> {
    let safe_ts = if timestamp_sec.is_finite() {
        timestamp_sec.clamp(0.0, 604_800.0)
    } else {
        0.0
    };
    let bucket = ((safe_ts / 2.0).round() as u64).saturating_mul(2);
    let mut h: u64 = 14695981039346656037;
    for b in media_path.to_string_lossy().as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(1099511628211);
    }
    let scrub_dir = cache_dir.join("scrub");
    let out = scrub_dir.join(format!("scrub_{h:016x}_{bucket}.jpg"));
    let mp_c = media_path.to_path_buf();
    let sd_c = scrub_dir.clone();
    let out_c = out.clone();
    let (exists_media, cached_hit) = tokio::task::spawn_blocking(move || {
        if !mp_c.is_file() {
            return (false, false);
        }
        let _ = std::fs::create_dir_all(&sd_c);
        let hit = out_c.is_file() && out_c.metadata().map(|m| m.len() > 256).unwrap_or(false);
        (true, hit)
    })
    .await
    .unwrap_or((false, false));
    if !exists_media {
        return None;
    }
    if cached_hit {
        return Some(out.to_string_lossy().to_string());
    }
    let _permit = preview_semaphore().acquire_owned().await.ok()?;
    let ss = format!("{bucket}");
    let (_, is_hdr) = probe_duration_and_hdr_cached(media_path).await;
    // Fast CPU scale for tiny 240px hover thumbs (avoids 1.5s Vulkan libplacebo cold-init!)
    if run_ffmpeg_thumb_fast(media_path, &out, Some(&ss), 240, is_hdr).await {
        // Throttle directory pruning to at most once every 60 seconds, off-critical-path on spawn_blocking!
        let now_sec = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let last = LAST_SCRUB_PRUNE_EPOCH.load(Ordering::Relaxed);
        if now_sec.saturating_sub(last) >= 60
            && LAST_SCRUB_PRUNE_EPOCH
                .compare_exchange(last, now_sec, Ordering::AcqRel, Ordering::Relaxed)
                .is_ok()
        {
            let sd_prune = scrub_dir.clone();
            tokio::task::spawn_blocking(move || {
                let _ = prune_scrub_cache_dir(&sd_prune, 100 * 1024 * 1024, 300);
            });
        }
        return Some(out.to_string_lossy().to_string());
    }
    None
}

pub(super) async fn probe_duration_and_hdr_cached(media_path: &Path) -> (f64, bool) {
    {
        let guard = probe_hdr_cache().lock().unwrap_or_else(|e| e.into_inner());
        if let Some(&pair) = guard.get(media_path) {
            return pair;
        }
    }
    let res = probe_duration_and_hdr(media_path).await;
    {
        let mut guard = probe_hdr_cache().lock().unwrap_or_else(|e| e.into_inner());
        if guard.len() >= 64 {
            guard.clear();
        }
        guard.insert(media_path.to_path_buf(), res);
    }
    res
}

async fn probe_duration_and_hdr(media_path: &Path) -> (f64, bool) {
    let input_arg = ffmpeg_input_arg(media_path);
    let mut cmd = TokioCommand::new("ffprobe");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .args([
            "-v",
            "error",
            "-select_streams",
            "v:0",
            "-show_entries",
            "format=duration:stream=color_transfer:stream_side_data",
            "-of",
            "json",
            &input_arg,
        ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[media_path], &[]).await;
    let Ok(Ok(out)) = tokio::time::timeout(Duration::from_secs(3), cmd.output()).await else {
        return (12.0, false);
    };
    if !out.status.success() {
        return (12.0, false);
    }
    let Ok(json) = serde_json::from_slice::<serde_json::Value>(&out.stdout) else {
        return (12.0, false);
    };
    let mut dur = 12.0f64;
    let mut is_hdr = false;
    if let Some(d) = json
        .get("format")
        .and_then(|f| f.get("duration"))
        .and_then(|v| v.as_str())
        .and_then(|s| s.parse::<f64>().ok())
        && d.is_finite()
        && d > 0.5
    {
        dur = d;
    }
    if let Some(streams) = json.get("streams").and_then(|v| v.as_array()) {
        for s in streams {
            let ct = s
                .get("color_transfer")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .to_ascii_lowercase();
            if ct == "smpte2084" || ct == "arib-std-b67" {
                is_hdr = true;
            }
            if let Some(side_data) = s.get("side_data_list").and_then(|v| v.as_array()) {
                for sd in side_data {
                    let sd_type = sd
                        .get("side_data_type")
                        .and_then(|v| v.as_str())
                        .unwrap_or("")
                        .to_ascii_lowercase();
                    if sd_type.contains("dovi")
                        || sd_type.contains("dolby vision")
                        || sd_type.contains("2094-40")
                        || sd_type.contains("hdr10+")
                    {
                        is_hdr = true;
                    }
                }
            }
        }
    }
    (dur, is_hdr)
}
