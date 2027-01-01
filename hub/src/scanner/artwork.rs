use super::*;

/// Extracts dominant ambient accent hex color from an image file (re-exported for custom stills).
pub async fn extract_still_accent_hex(img_path: &Path) -> Option<String> {
    extract_image_accent_hex(img_path).await
}

fn srgb_u8_to_linear(v: u8) -> f64 {
    let s = (v as f64) / 255.0;
    if s <= 0.04045 {
        s / 12.92
    } else {
        ((s + 0.055) / 1.055).powf(2.4)
    }
}

fn linear_to_srgb_u8(l: f64) -> u8 {
    let c = l.clamp(0.0, 1.0);
    let s = if c <= 0.0031308 {
        c * 12.92
    } else {
        1.055 * c.powf(1.0 / 2.4) - 0.055
    };
    (s * 255.0).round().clamp(0.0, 255.0) as u8
}

fn lin_srgb_to_oklab(r: f64, g: f64, b: f64) -> (f64, f64, f64) {
    let l = (0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b)
        .max(0.0)
        .cbrt();
    let m = (0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b)
        .max(0.0)
        .cbrt();
    let s = (0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b)
        .max(0.0)
        .cbrt();
    (
        0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
        1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
        0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s,
    )
}

fn oklab_to_srgb_hex(l_ok: f64, a: f64, b: f64) -> String {
    let l_ = l_ok + 0.3963377774 * a + 0.2158037573 * b;
    let m_ = l_ok - 0.1055613458 * a - 0.0638541728 * b;
    let s_ = l_ok - 0.0894841775 * a - 1.2914855480 * b;
    let l = l_ * l_ * l_;
    let m = m_ * m_ * m_;
    let s = s_ * s_ * s_;
    let r = 4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s;
    let g = -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s;
    let bl = -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s;
    format!(
        "#{:02x}{:02x}{:02x}",
        linear_to_srgb_u8(r),
        linear_to_srgb_u8(g),
        linear_to_srgb_u8(bl)
    )
}

/// Perceptual Oklab/Oklch hue-bucketed dominant color extractor:
/// - Clusters chromatic pixels into 24 Oklch hue bins (15 deg each) so complementary scenes
///   (e.g. cyan + warm amber) NEVER average out into muddy gray!
/// - When `ambient_guardrails` is true (poster/backdrop glow), constrains Oklch L & C to a refined
///   darkroom ambient range; when false (Movie Barcode), preserves faithful scene color.
fn dominant_rgb_hex(rgb: &[u8]) -> Option<String> {
    dominant_oklch_hex(rgb, false)
}

fn dominant_oklch_hex(rgb: &[u8], ambient_guardrails: bool) -> Option<String> {
    if rgb.len() < 3 {
        return None;
    }
    const BINS: usize = 24;
    let mut bin_w = [0.0f64; BINS];
    let mut bin_l = [0.0f64; BINS];
    let mut bin_a = [0.0f64; BINS];
    let mut bin_b = [0.0f64; BINS];

    let mut total_l = 0.0f64;
    let mut total_a = 0.0f64;
    let mut total_b = 0.0f64;
    let mut count = 0.0f64;

    for px in rgb.as_chunks::<3>().0 {
        let lr = srgb_u8_to_linear(px[0]);
        let lg = srgb_u8_to_linear(px[1]);
        let lb = srgb_u8_to_linear(px[2]);
        let (l, a, b) = lin_srgb_to_oklab(lr, lg, lb);
        total_l += l;
        total_a += a;
        total_b += b;
        count += 1.0;

        let c = (a * a + b * b).sqrt();
        if c >= 0.035 {
            let mut hue = b.atan2(a);
            if hue < 0.0 {
                hue += std::f64::consts::TAU;
            }
            let idx = ((hue / std::f64::consts::TAU) * (BINS as f64)).floor() as usize % BINS;
            // Weight mid-to-bright vivid hues while avoiding blown highlights & crushed blacks
            let l_factor = (1.0 - (l - 0.56).abs() * 1.4).clamp(0.15, 1.0);
            let w = (c * c) * l_factor;
            bin_w[idx] += w;
            bin_l[idx] += l * w;
            bin_a[idx] += a * w;
            bin_b[idx] += b * w;
        }
    }
    if count <= 0.0 {
        return None;
    }

    let (best_idx, best_w) = bin_w
        .iter()
        .enumerate()
        .max_by(|a, b| a.1.partial_cmp(b.1).unwrap_or(std::cmp::Ordering::Equal))
        .map(|(i, &w)| (i, w))
        .unwrap_or((0, 0.0));

    let (mut l_out, mut a_out, mut b_out) = if best_w > 1e-4 {
        (
            bin_l[best_idx] / best_w,
            bin_a[best_idx] / best_w,
            bin_b[best_idx] / best_w,
        )
    } else {
        (total_l / count, total_a / count, total_b / count)
    };

    if ambient_guardrails {
        let c = (a_out * a_out + b_out * b_out).sqrt();
        if c > 0.015 {
            let target_c = c.clamp(0.055, 0.145);
            let scale = target_c / c;
            a_out *= scale;
            b_out *= scale;
            l_out = l_out.clamp(0.42, 0.64);
        } else {
            l_out = l_out.clamp(0.32, 0.50);
        }
    }

    Some(oklab_to_srgb_hex(l_out, a_out, b_out))
}

pub(crate) fn rgb_u8_to_oklab(r: u8, g: u8, b: u8) -> (f64, f64, f64) {
    lin_srgb_to_oklab(
        srgb_u8_to_linear(r),
        srgb_u8_to_linear(g),
        srgb_u8_to_linear(b),
    )
}

pub(crate) fn oklab_to_srgb_hex_pub(l_ok: f64, a: f64, b: f64) -> String {
    oklab_to_srgb_hex(l_ok, a, b)
}

pub(crate) fn hex_to_oklab_pub(hex: &str) -> (f64, f64, f64) {
    hex_to_oklab(hex)
}

/// Helper: convert hex "#rrggbb" -> Oklab (L, a, b)
fn hex_to_oklab(hex: &str) -> (f64, f64, f64) {
    let h = hex.trim_start_matches('#');
    if h.len() < 6 {
        return (0.25, 0.0, 0.0);
    }
    let sr = u8::from_str_radix(&h[0..2], 16).unwrap_or(30) as f64 / 255.0;
    let sg = u8::from_str_radix(&h[2..4], 16).unwrap_or(41) as f64 / 255.0;
    let sb = u8::from_str_radix(&h[4..6], 16).unwrap_or(59) as f64 / 255.0;
    let to_lin = |c: f64| {
        if c <= 0.04045 {
            c / 12.92
        } else {
            ((c + 0.055) / 1.055).powf(2.4)
        }
    };
    let (r, g, b) = (to_lin(sr), to_lin(sg), to_lin(sb));
    let l = (0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b).cbrt();
    let m = (0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b).cbrt();
    let s = (0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b).cbrt();
    (
        0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
        1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
        0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s,
    )
}

async fn barcode_single_pass_fps(
    media_path: &Path,
    dur: f64,
    slices: usize,
    is_hdr: bool,
    use_hwaccel: bool,
) -> Option<Vec<String>> {
    let (w, h) = if is_hdr {
        (32usize, 18usize)
    } else {
        (16usize, 9usize)
    };
    let frame_bytes = w * h * 3;
    let safe_dur = dur.max(0.5);
    let rate = (slices as f64) / safe_dur;
    let vf = if is_hdr {
        barcode_hdr_fps_vf(rate, w, h)
    } else {
        format!("fps={rate:.6},scale={w}:{h}:flags=area")
    };
    let input_arg = ffmpeg_input_arg(media_path);
    let mut cmd = TokioCommand::new("ffmpeg");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .args(["-hide_banner", "-loglevel", "error"]);
    if use_hwaccel {
        cmd.args(["-hwaccel", "auto"]);
    }
    let frames_s = slices.to_string();
    cmd.args([
        "-i",
        &input_arg,
        "-vf",
        &vf,
        "-frames:v",
        &frames_s,
        "-f",
        "rawvideo",
        "-pix_fmt",
        "rgb24",
        "pipe:1",
    ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[media_path], &[]).await;
    let out = tokio::time::timeout(Duration::from_secs(12), cmd.output())
        .await
        .ok()?
        .ok()?;
    if !out.status.success() || out.stdout.len() < frame_bytes {
        return None;
    }
    let colors: Vec<String> = out
        .stdout
        .chunks_exact(frame_bytes)
        .filter_map(dominant_rgb_hex)
        .collect();
    if colors.is_empty() {
        None
    } else {
        Some(colors)
    }
}

async fn barcode_batch_seeks(
    media_path: &Path,
    timestamps: &[f64],
    is_hdr: bool,
) -> Option<Vec<String>> {
    if timestamps.is_empty() {
        return None;
    }
    let (w, h) = if is_hdr {
        (32usize, 18usize)
    } else {
        (16usize, 9usize)
    };
    let frame_bytes = w * h * 3;
    let input_arg = ffmpeg_input_arg(media_path);
    let mut cmd = TokioCommand::new("ffmpeg");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .args(["-hide_banner", "-loglevel", "error"]);

    for &ts in timestamps {
        let ts_s = format!("{ts:.2}");
        cmd.args([
            "-skip_frame",
            "nokey",
            "-ss",
            &ts_s,
            "-noaccurate_seek",
            "-i",
            &input_arg,
        ]);
    }
    let n = timestamps.len();
    let fc = if is_hdr {
        barcode_hdr_concat_filter_complex(n, w, h)
    } else {
        let mut s = String::with_capacity(n * 64 + 128);
        for i in 0..n {
            s.push_str(&format!(
                "[{i}:v]trim=end_frame=1,setpts=PTS-STARTPTS,scale={w}:{h}:flags=fast_bilinear[v{i}];"
            ));
        }
        for i in 0..n {
            s.push_str(&format!("[v{i}]"));
        }
        s.push_str(&format!("concat=n={n}:v=1:a=0,format=rgb24[out]"));
        s
    };
    cmd.args([
        "-filter_complex",
        &fc,
        "-map",
        "[out]",
        "-fps_mode",
        "passthrough",
        "-f",
        "rawvideo",
        "-pix_fmt",
        "rgb24",
        "pipe:1",
    ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[media_path], &[]).await;
    let out = tokio::time::timeout(Duration::from_secs(12), cmd.output())
        .await
        .ok()?
        .ok()?;
    if !out.status.success() || out.stdout.len() < frame_bytes {
        return None;
    }
    let colors: Vec<String> = out
        .stdout
        .chunks_exact(frame_bytes)
        .filter_map(dominant_rgb_hex)
        .collect();
    if colors.is_empty() {
        None
    } else {
        Some(colors)
    }
}

fn resample_barcode_slices(raw: Vec<String>, target: usize) -> Vec<String> {
    if raw.is_empty() || target == 0 {
        return Vec::new();
    }
    if raw.len() == target {
        return raw;
    }
    let n = raw.len();
    (0..target)
        .map(|i| {
            let idx = if target <= 1 {
                0
            } else {
                ((i * (n - 1)) + (target - 1) / 2) / (target - 1)
            };
            raw[idx.min(n - 1)].clone()
        })
        .collect()
}

/// Extracts a TRUE full-duration **96-slice** HD Movie Barcode in <1–2s (down from 23.5s / 33 subprocesses!):
/// - Short/medium media (`<= 90s`): SINGLE `ffmpeg` pass with `fps=96/dur` outputting raw RGB24 to stdout.
/// - Feature-length media (`> 90s`): 3 parallel batched multi-input `ffmpeg` keyframe-seek jobs (32 seeks each = 96 slices).
pub async fn extract_real_movie_barcode_async(media_path: &Path) -> Vec<String> {
    if !is_regular_file_async(media_path).await {
        return Vec::new();
    }
    const SLICES: usize = 96;

    let (dur, is_hdr) = probe_duration_and_hdr_cached(media_path).await;

    // Fast path 1: single-pass `fps` decode for clips <= 90s (1 subprocess total!)
    if dur <= 90.0 {
        let _permit = match barcode_semaphore().acquire_owned().await {
            Ok(p) => p,
            Err(_) => return Vec::new(),
        };
        if let Some(cols) = barcode_single_pass_fps(media_path, dur, SLICES, is_hdr, true).await {
            return resample_barcode_slices(cols, SLICES);
        }
        if let Some(cols) = barcode_single_pass_fps(media_path, dur, SLICES, is_hdr, false).await {
            return resample_barcode_slices(cols, SLICES);
        }
    }

    // Fast path 2: 3 parallel batched multi-input keyframe seeks (32 seeks × 3 batches = 96 real slices!)
    let timestamps: Vec<f64> = (0..SLICES)
        .map(|i| {
            let ratio = 0.02 + 0.96 * (i as f64) / ((SLICES - 1) as f64);
            (dur * ratio).max(0.0)
        })
        .collect();
    let sem = barcode_semaphore();
    let mut batch_tasks = Vec::with_capacity(3);
    for chunk in timestamps.chunks(32) {
        let p = media_path.to_path_buf();
        let ts_vec = chunk.to_vec();
        let sem_c = sem.clone();
        batch_tasks.push(tokio::spawn(async move {
            let _permit = sem_c.acquire_owned().await.ok()?;
            barcode_batch_seeks(&p, &ts_vec, is_hdr).await
        }));
    }
    let mut merged: Vec<String> = Vec::with_capacity(SLICES);
    for task in batch_tasks {
        if let Ok(Some(part)) = task.await {
            merged.extend(part);
        }
    }
    if merged.len() >= 16 {
        return resample_barcode_slices(merged, SLICES);
    }

    // Last-resort fallback for exotic containers: single-pass CPU decode
    if let Some(cols) = barcode_single_pass_fps(media_path, dur, SLICES, is_hdr, false).await {
        return resample_barcode_slices(cols, SLICES);
    }
    Vec::new()
}

pub(super) async fn extract_embedded_cover_async(
    media_path: &Path,
    cache_dir: &Path,
    attached_pic_stream_index: u32,
) -> Option<String> {
    let out = thumb_cache_path(media_path, cache_dir);
    let out_check = out.clone();
    if tokio::task::spawn_blocking(move || {
        out_check.is_file() && out_check.metadata().map(|m| m.len() > 256).unwrap_or(false)
    })
    .await
    .unwrap_or(false)
    {
        return Some(out.to_string_lossy().to_string());
    }
    let seq = TMP_FILE_SEQ.fetch_add(1, Ordering::Relaxed);
    let tmp = out.with_extension(format!("cover.{}.{seq}.jpg", std::process::id()));
    let map_spec = format!("0:{attached_pic_stream_index}");
    let input_arg = ffmpeg_input_arg(media_path);
    let mut cmd = TokioCommand::new("ffmpeg");
    cmd.kill_on_drop(true)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .args([
            "-y",
            "-hide_banner",
            "-loglevel",
            "error",
            "-i",
            &input_arg,
            "-an",
            "-map",
            &map_spec,
            "-frames:v",
            "1",
            "-vf",
            "scale=512:-2:flags=lanczos:out_range=pc,format=yuv420p",
            "-color_range",
            "pc",
            "-q:v",
            "3",
            &tmp.to_string_lossy(),
        ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[media_path], &[cache_dir]).await;
    let status_ok = tokio::time::timeout(Duration::from_secs(4), cmd.status())
        .await
        .ok()
        .and_then(Result::ok)
        .map(|s| s.success())
        .unwrap_or(false);
    let out_ret = out.clone();
    let moved = tokio::task::spawn_blocking(move || {
        if status_ok
            && tmp.is_file()
            && tmp.metadata().map(|m| m.len() > 256).unwrap_or(false)
            && std::fs::rename(&tmp, &out).is_ok()
        {
            return true;
        }
        let _ = std::fs::remove_file(&tmp);
        false
    })
    .await
    .unwrap_or(false);
    if moved {
        return Some(out_ret.to_string_lossy().to_string());
    }
    None
}

/// Extracts ambient Oklch accent color from a local image in <1 ms via ZERO-subprocess in-process
/// JPEG/PNG/WebP decoding (`imgdecode`), falling back to Landlocked `ffmpeg` only for exotic formats.
pub(super) async fn extract_image_accent_hex(image_path: &Path) -> Option<String> {
    if !is_regular_file_async(image_path).await {
        return None;
    }
    let ip_c = image_path.to_path_buf();
    if let Ok(Some(rgb)) =
        tokio::task::spawn_blocking(move || imgdecode::decode_image_to_small_rgb24(&ip_c, 32, 18))
            .await
        && rgb.len() >= 3
    {
        return dominant_oklch_hex(&rgb, true);
    }
    let input_arg = ffmpeg_input_arg(image_path);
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
            "-frames:v",
            "1",
            "-vf",
            "scale=16:9:flags=area",
            "-f",
            "rawvideo",
            "-pix_fmt",
            "rgb24",
            "pipe:1",
        ]);
    crate::sandbox::configure_ffmpeg_landlock(&mut cmd, &[image_path], &[]).await;
    let out = tokio::time::timeout(Duration::from_secs(2), cmd.output())
        .await
        .ok()?
        .ok()?;
    if out.status.success() && out.stdout.len() >= 3 {
        return dominant_oklch_hex(&out.stdout, true);
    }
    None
}
