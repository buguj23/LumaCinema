use std::ffi::{CStr, c_char, c_int, c_uchar, c_uint, c_ulong, c_void};
use std::path::Path;
use std::sync::OnceLock;

const MAX_IMAGE_FILE_BYTES: u64 = 32 * 1024 * 1024;
const MAX_DECODE_DIM: usize = 8192;
const MAX_DECODE_PIXELS: usize = 33_554_432;

/// Pure in-process image decoder returning a downsampled RGB24 buffer of size `target_w * target_h * 3`.
/// Supports JPEG (`libturbojpeg` with hardware SIMD IDCT scaling, <0.5 ms), PNG (`libpng16`),
/// and WebP (`libwebp`) via lazy `dlopen` — ZERO `ffmpeg` subprocesses!
pub fn decode_image_to_small_rgb24(
    path: &Path,
    target_w: usize,
    target_h: usize,
) -> Option<Vec<u8>> {
    if target_w == 0 || target_h == 0 {
        return None;
    }
    let meta = std::fs::metadata(path).ok()?;
    if !meta.is_file() || meta.len() < 12 || meta.len() > MAX_IMAGE_FILE_BYTES {
        return None;
    }
    let data = std::fs::read(path).ok()?;
    decode_bytes_to_small_rgb24(&data, target_w, target_h)
}

pub fn decode_bytes_to_small_rgb24(
    data: &[u8],
    target_w: usize,
    target_h: usize,
) -> Option<Vec<u8>> {
    if data.len() < 12 || target_w == 0 || target_h == 0 {
        return None;
    }
    let decoded = if data.starts_with(&[0xFF, 0xD8, 0xFF]) {
        decode_jpeg_rgb(data, target_w, target_h)
    } else if data.starts_with(&[0x89, b'P', b'N', b'G', 0x0D, 0x0A, 0x1A, 0x0A]) {
        decode_png_rgb(data)
    } else if data.len() >= 12 && &data[0..4] == b"RIFF" && &data[8..12] == b"WEBP" {
        decode_webp_rgb(data)
    } else {
        None
    }?;
    Some(area_downsample_rgb24(
        &decoded.rgb,
        decoded.width,
        decoded.height,
        target_w,
        target_h,
    ))
}

struct DecodedRgb {
    width: usize,
    height: usize,
    rgb: Vec<u8>,
}

fn area_downsample_rgb24(
    src: &[u8],
    src_w: usize,
    src_h: usize,
    dst_w: usize,
    dst_h: usize,
) -> Vec<u8> {
    if src_w == 0 || src_h == 0 || src.len() < src_w * src_h * 3 {
        return Vec::new();
    }
    if src_w == dst_w && src_h == dst_h {
        return src[..dst_w * dst_h * 3].to_vec();
    }
    let mut out = vec![0u8; dst_w * dst_h * 3];
    for dy in 0..dst_h {
        let sy0 = (dy * src_h) / dst_h;
        let sy1 = (((dy + 1) * src_h) / dst_h).max(sy0 + 1).min(src_h);
        for dx in 0..dst_w {
            let sx0 = (dx * src_w) / dst_w;
            let sx1 = (((dx + 1) * src_w) / dst_w).max(sx0 + 1).min(src_w);
            let mut sr = 0u64;
            let mut sg = 0u64;
            let mut sb = 0u64;
            let mut cnt = 0u64;
            for sy in sy0..sy1 {
                let row = sy * src_w * 3;
                for sx in sx0..sx1 {
                    let off = row + sx * 3;
                    sr += src[off] as u64;
                    sg += src[off + 1] as u64;
                    sb += src[off + 2] as u64;
                    cnt += 1;
                }
            }
            let d_off = (dy * dst_w + dx) * 3;
            if cnt > 0 {
                out[d_off] = (sr / cnt) as u8;
                out[d_off + 1] = (sg / cnt) as u8;
                out[d_off + 2] = (sb / cnt) as u8;
            }
        }
    }
    out
}

#[cfg(unix)]
unsafe fn dlopen_first(names: &[&CStr]) -> *mut c_void {
    for &name in names {
        let handle = unsafe { libc::dlopen(name.as_ptr(), libc::RTLD_LAZY | libc::RTLD_LOCAL) };
        if !handle.is_null() {
            return handle;
        }
    }
    std::ptr::null_mut()
}

// =========================================================================
// JPEG: libturbojpeg.so.0 (SIMD IDCT 1/8 downscaling -> <0.5ms per 1080p!)
// =========================================================================
#[cfg(unix)]
#[repr(C)]
#[derive(Copy, Clone)]
struct TjScalingFactor {
    num: c_int,
    denom: c_int,
}

#[cfg(unix)]
struct TurboJpegApi {
    init_decompress: unsafe extern "C" fn() -> *mut c_void,
    destroy: unsafe extern "C" fn(*mut c_void) -> c_int,
    decompress_header3: unsafe extern "C" fn(
        *mut c_void,
        *const c_uchar,
        c_ulong,
        *mut c_int,
        *mut c_int,
        *mut c_int,
        *mut c_int,
    ) -> c_int,
    decompress2: unsafe extern "C" fn(
        *mut c_void,
        *const c_uchar,
        c_ulong,
        *mut c_uchar,
        c_int,
        c_int,
        c_int,
        c_int,
        c_int,
    ) -> c_int,
    get_scaling_factors: unsafe extern "C" fn(*mut c_int) -> *const TjScalingFactor,
}

#[cfg(unix)]
unsafe impl Send for TurboJpegApi {}
#[cfg(unix)]
unsafe impl Sync for TurboJpegApi {}

#[cfg(unix)]
fn load_turbojpeg() -> Option<&'static TurboJpegApi> {
    static API: OnceLock<Option<TurboJpegApi>> = OnceLock::new();
    API.get_or_init(|| unsafe {
        let h = dlopen_first(&[c"libturbojpeg.so.0", c"libturbojpeg.so"]);
        if h.is_null() {
            return None;
        }
        let s_init = libc::dlsym(h, c"tjInitDecompress".as_ptr());
        let s_dest = libc::dlsym(h, c"tjDestroy".as_ptr());
        let s_hdr = libc::dlsym(h, c"tjDecompressHeader3".as_ptr());
        let s_dec = libc::dlsym(h, c"tjDecompress2".as_ptr());
        let s_sf = libc::dlsym(h, c"tjGetScalingFactors".as_ptr());
        if s_init.is_null()
            || s_dest.is_null()
            || s_hdr.is_null()
            || s_dec.is_null()
            || s_sf.is_null()
        {
            return None;
        }
        Some(TurboJpegApi {
            init_decompress: std::mem::transmute::<*mut c_void, unsafe extern "C" fn() -> *mut c_void>(
                s_init,
            ),
            destroy: std::mem::transmute::<*mut c_void, unsafe extern "C" fn(*mut c_void) -> c_int>(
                s_dest,
            ),
            decompress_header3: std::mem::transmute::<
                *mut c_void,
                unsafe extern "C" fn(
                    *mut c_void,
                    *const c_uchar,
                    c_ulong,
                    *mut c_int,
                    *mut c_int,
                    *mut c_int,
                    *mut c_int,
                ) -> c_int,
            >(s_hdr),
            decompress2: std::mem::transmute::<
                *mut c_void,
                unsafe extern "C" fn(
                    *mut c_void,
                    *const c_uchar,
                    c_ulong,
                    *mut c_uchar,
                    c_int,
                    c_int,
                    c_int,
                    c_int,
                    c_int,
                ) -> c_int,
            >(s_dec),
            get_scaling_factors: std::mem::transmute::<
                *mut c_void,
                unsafe extern "C" fn(*mut c_int) -> *const TjScalingFactor,
            >(s_sf),
        })
    })
    .as_ref()
}

#[cfg(unix)]
fn decode_jpeg_rgb(data: &[u8], min_w: usize, min_h: usize) -> Option<DecodedRgb> {
    const TJPF_RGB: c_int = 0;
    const TJFLAG_FASTUPSAMPLE: c_int = 256;
    const TJFLAG_FASTDCT: c_int = 2048;

    let api = load_turbojpeg()?;
    struct Guard<'a> {
        api: &'a TurboJpegApi,
        handle: *mut c_void,
    }
    impl Drop for Guard<'_> {
        fn drop(&mut self) {
            if !self.handle.is_null() {
                unsafe {
                    (self.api.destroy)(self.handle);
                }
            }
        }
    }

    let handle = unsafe { (api.init_decompress)() };
    if handle.is_null() {
        return None;
    }
    let _guard = Guard { api, handle };

    let mut w: c_int = 0;
    let mut h: c_int = 0;
    let mut subsamp: c_int = 0;
    let mut colorspace: c_int = 0;
    let rc = unsafe {
        (api.decompress_header3)(
            handle,
            data.as_ptr(),
            data.len() as c_ulong,
            &mut w,
            &mut h,
            &mut subsamp,
            &mut colorspace,
        )
    };
    if rc != 0 || w <= 0 || h <= 0 || (w as usize) > MAX_DECODE_DIM || (h as usize) > MAX_DECODE_DIM
    {
        return None;
    }

    // Pick the smallest IDCT scaling factor whose scaled output is >= (min_w, min_h)
    let mut out_w = w as usize;
    let mut out_h = h as usize;
    let mut n_sf: c_int = 0;
    let sf_ptr = unsafe { (api.get_scaling_factors)(&mut n_sf) };
    if !sf_ptr.is_null() && n_sf > 0 {
        let factors = unsafe { std::slice::from_raw_parts(sf_ptr, n_sf as usize) };
        let mut best_area = out_w.saturating_mul(out_h);
        for sf in factors {
            if sf.num <= 0 || sf.denom <= 0 || sf.num > sf.denom {
                continue;
            }
            let sw = ((w as usize) * (sf.num as usize) + (sf.denom as usize) - 1)
                / (sf.denom as usize);
            let sh = ((h as usize) * (sf.num as usize) + (sf.denom as usize) - 1)
                / (sf.denom as usize);
            if sw >= min_w && sh >= min_h {
                let area = sw.saturating_mul(sh);
                if area < best_area {
                    best_area = area;
                    out_w = sw;
                    out_h = sh;
                }
            }
        }
    }

    if out_w == 0 || out_h == 0 || out_w.saturating_mul(out_h) > MAX_DECODE_PIXELS {
        return None;
    }
    let mut rgb = vec![0u8; out_w * out_h * 3];
    let rc2 = unsafe {
        (api.decompress2)(
            handle,
            data.as_ptr(),
            data.len() as c_ulong,
            rgb.as_mut_ptr(),
            out_w as c_int,
            0,
            out_h as c_int,
            TJPF_RGB,
            TJFLAG_FASTDCT | TJFLAG_FASTUPSAMPLE,
        )
    };
    if rc2 != 0 {
        return None;
    }
    Some(DecodedRgb {
        width: out_w,
        height: out_h,
        rgb,
    })
}

#[cfg(not(unix))]
fn decode_jpeg_rgb(_data: &[u8], _min_w: usize, _min_h: usize) -> Option<DecodedRgb> {
    None
}

// =========================================================================
// PNG: libpng16.so.16 simplified png_image API
// =========================================================================
#[cfg(unix)]
#[repr(C)]
struct PngImage {
    opaque: *mut c_void,
    version: u32,
    width: u32,
    height: u32,
    format: u32,
    flags: u32,
    colormap_entries: u32,
    warning_or_error: u32,
    message: [c_char; 64],
}

#[cfg(unix)]
#[repr(C)]
struct PngColor {
    red: u8,
    green: u8,
    blue: u8,
}

#[cfg(unix)]
struct LibPngApi {
    begin_read: unsafe extern "C" fn(*mut PngImage, *const c_void, usize) -> c_int,
    finish_read: unsafe extern "C" fn(
        *mut PngImage,
        *const PngColor,
        *mut c_void,
        i32,
        *mut c_void,
    ) -> c_int,
    free_img: unsafe extern "C" fn(*mut PngImage),
}

#[cfg(unix)]
unsafe impl Send for LibPngApi {}
#[cfg(unix)]
unsafe impl Sync for LibPngApi {}

#[cfg(unix)]
fn load_libpng() -> Option<&'static LibPngApi> {
    static API: OnceLock<Option<LibPngApi>> = OnceLock::new();
    API.get_or_init(|| unsafe {
        let h = dlopen_first(&[c"libpng16.so.16", c"libpng16.so"]);
        if h.is_null() {
            return None;
        }
        let s_beg = libc::dlsym(h, c"png_image_begin_read_from_memory".as_ptr());
        let s_fin = libc::dlsym(h, c"png_image_finish_read".as_ptr());
        let s_free = libc::dlsym(h, c"png_image_free".as_ptr());
        if s_beg.is_null() || s_fin.is_null() || s_free.is_null() {
            return None;
        }
        Some(LibPngApi {
            begin_read: std::mem::transmute::<
                *mut c_void,
                unsafe extern "C" fn(*mut PngImage, *const c_void, usize) -> c_int,
            >(s_beg),
            finish_read: std::mem::transmute::<
                *mut c_void,
                unsafe extern "C" fn(
                    *mut PngImage,
                    *const PngColor,
                    *mut c_void,
                    i32,
                    *mut c_void,
                ) -> c_int,
            >(s_fin),
            free_img: std::mem::transmute::<*mut c_void, unsafe extern "C" fn(*mut PngImage)>(
                s_free,
            ),
        })
    })
    .as_ref()
}

#[cfg(unix)]
fn decode_png_rgb(data: &[u8]) -> Option<DecodedRgb> {
    const PNG_IMAGE_VERSION: u32 = 1;
    const PNG_FORMAT_RGB: u32 = 0x02;

    let api = load_libpng()?;
    struct Guard<'a> {
        api: &'a LibPngApi,
        img: PngImage,
    }
    impl Drop for Guard<'_> {
        fn drop(&mut self) {
            unsafe {
                (self.api.free_img)(&mut self.img);
            }
        }
    }

    let mut g = Guard {
        api,
        img: PngImage {
            opaque: std::ptr::null_mut(),
            version: PNG_IMAGE_VERSION,
            width: 0,
            height: 0,
            format: 0,
            flags: 0,
            colormap_entries: 0,
            warning_or_error: 0,
            message: [0; 64],
        },
    };
    let ok = unsafe { (api.begin_read)(&mut g.img, data.as_ptr() as *const c_void, data.len()) };
    if ok == 0 {
        return None;
    }
    let w = g.img.width as usize;
    let h = g.img.height as usize;
    if w == 0 || h == 0 || w > MAX_DECODE_DIM || h > MAX_DECODE_DIM || w * h > MAX_DECODE_PIXELS {
        return None;
    }
    g.img.format = PNG_FORMAT_RGB;
    let bg = PngColor {
        red: 0,
        green: 0,
        blue: 0,
    };
    let mut rgb = vec![0u8; w * h * 3];
    let ok2 = unsafe {
        (api.finish_read)(
            &mut g.img,
            &bg,
            rgb.as_mut_ptr() as *mut c_void,
            0,
            std::ptr::null_mut(),
        )
    };
    if ok2 == 0 {
        return None;
    }
    Some(DecodedRgb {
        width: w,
        height: h,
        rgb,
    })
}

#[cfg(not(unix))]
fn decode_png_rgb(_data: &[u8]) -> Option<DecodedRgb> {
    None
}

// =========================================================================
// WebP: libwebp.so.7 WebPDecodeRGB + WebPFree
// =========================================================================
#[cfg(unix)]
struct LibWebpApi {
    decode_rgb:
        unsafe extern "C" fn(*const u8, usize, *mut c_int, *mut c_int) -> *mut u8,
    free_buf: unsafe extern "C" fn(*mut c_void),
    get_info: unsafe extern "C" fn(*const u8, usize, *mut c_int, *mut c_int) -> c_int,
}

#[cfg(unix)]
unsafe impl Send for LibWebpApi {}
#[cfg(unix)]
unsafe impl Sync for LibWebpApi {}

#[cfg(unix)]
fn load_libwebp() -> Option<&'static LibWebpApi> {
    static API: OnceLock<Option<LibWebpApi>> = OnceLock::new();
    API.get_or_init(|| unsafe {
        let h = dlopen_first(&[c"libwebp.so.7", c"libwebp.so"]);
        if h.is_null() {
            return None;
        }
        let s_dec = libc::dlsym(h, c"WebPDecodeRGB".as_ptr());
        let s_free = libc::dlsym(h, c"WebPFree".as_ptr());
        let s_info = libc::dlsym(h, c"WebPGetInfo".as_ptr());
        if s_dec.is_null() || s_free.is_null() || s_info.is_null() {
            return None;
        }
        Some(LibWebpApi {
            decode_rgb: std::mem::transmute::<
                *mut c_void,
                unsafe extern "C" fn(*const u8, usize, *mut c_int, *mut c_int) -> *mut u8,
            >(s_dec),
            free_buf: std::mem::transmute::<*mut c_void, unsafe extern "C" fn(*mut c_void)>(
                s_free,
            ),
            get_info: std::mem::transmute::<
                *mut c_void,
                unsafe extern "C" fn(*const u8, usize, *mut c_int, *mut c_int) -> c_int,
            >(s_info),
        })
    })
    .as_ref()
}

#[cfg(unix)]
fn decode_webp_rgb(data: &[u8]) -> Option<DecodedRgb> {
    let api = load_libwebp()?;
    let mut iw: c_int = 0;
    let mut ih: c_int = 0;
    let ok = unsafe { (api.get_info)(data.as_ptr(), data.len(), &mut iw, &mut ih) };
    if ok == 0
        || iw <= 0
        || ih <= 0
        || (iw as usize) > MAX_DECODE_DIM
        || (ih as usize) > MAX_DECODE_DIM
        || (iw as usize).saturating_mul(ih as usize) > MAX_DECODE_PIXELS
    {
        return None;
    }
    let mut w: c_int = 0;
    let mut h: c_int = 0;
    let ptr = unsafe { (api.decode_rgb)(data.as_ptr(), data.len(), &mut w, &mut h) };
    if ptr.is_null() {
        return None;
    }
    let len = (w as usize).saturating_mul(h as usize).saturating_mul(3);
    let rgb = unsafe { std::slice::from_raw_parts(ptr, len).to_vec() };
    unsafe {
        (api.free_buf)(ptr as *mut c_void);
    }
    Some(DecodedRgb {
        width: w as usize,
        height: h as usize,
        rgb,
    })
}

#[cfg(not(unix))]
fn decode_webp_rgb(_data: &[u8]) -> Option<DecodedRgb> {
    None
}

// Keep unused type warning quiet if any platform path doesn't use c_uint
const _: c_uint = 0;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn decodes_jpeg_png_webp_in_process_fast_and_accurately() {
        let dir = std::env::temp_dir().join(format!("luma_imgdec_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();

        for (ext, color_expr, expected_r, expected_g, expected_b) in [
            ("jpg", "color=c=#d03020:s=320x180:d=1", 208u8, 48u8, 32u8),
            ("png", "color=c=#2060d0:s=320x180:d=1", 32u8, 96u8, 208u8),
            ("webp", "color=c=#28b850:s=320x180:d=1", 40u8, 184u8, 80u8),
        ] {
            let p = dir.join(format!("sample.{ext}"));
            let st = std::process::Command::new("ffmpeg")
                .args([
                    "-y",
                    "-hide_banner",
                    "-loglevel",
                    "error",
                    "-f",
                    "lavfi",
                    "-i",
                    color_expr,
                    "-frames:v",
                    "1",
                    &p.to_string_lossy(),
                ])
                .status()
                .expect("ffmpeg installed");
            assert!(st.success(), "ffmpeg failed generating {ext}");

            let t0 = std::time::Instant::now();
            let rgb = decode_image_to_small_rgb24(&p, 16, 9)
                .unwrap_or_else(|| panic!("In-process decode failed for {ext}"));
            let elapsed_ms = t0.elapsed().as_secs_f64() * 1000.0;
            assert_eq!(rgb.len(), 16 * 9 * 3);
            assert!(
                elapsed_ms < 50.0,
                "In-process decode of {ext} should be fast (<50ms), took {elapsed_ms:.2}ms"
            );
            // Center pixel matches expected color within lossy compression tolerance
            let mid = (4 * 16 + 8) * 3;
            assert!(
                (rgb[mid] as i32 - expected_r as i32).abs() < 28
                    && (rgb[mid + 1] as i32 - expected_g as i32).abs() < 28
                    && (rgb[mid + 2] as i32 - expected_b as i32).abs() < 28,
                "{ext} decoded wrong color: {:?} vs ({expected_r},{expected_g},{expected_b})",
                &rgb[mid..mid + 3]
            );
        }

        let _ = std::fs::remove_dir_all(&dir);
    }
}
