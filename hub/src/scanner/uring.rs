//! Optional Linux io_uring batched statx acceleration.
//!
//! Uses liburing via a tiny C shim when available at build time; otherwise
//! `statx_batch` returns None so callers fall back to `std::fs::metadata`.
//! This keeps the hub portable while giving large directory scans/change
//! detection batched async metadata syscalls on Linux 7.x kernels.

#[derive(Clone, Debug)]
pub struct FileStat {
    pub size: u64,
    pub mode: u32,
    #[allow(dead_code)]
    pub mtime_ns: i128,
}

impl FileStat {
    pub fn is_dir(&self) -> bool {
        (self.mode & libc::S_IFMT) == libc::S_IFDIR
    }
    #[allow(dead_code)]
    pub fn is_file(&self) -> bool {
        (self.mode & libc::S_IFMT) == libc::S_IFREG
    }
}

#[cfg(has_liburing)]
mod ffi {
    use super::FileStat;
    use std::ffi::CString;
    use std::os::unix::ffi::OsStrExt;
    use std::path::PathBuf;

    #[repr(C)]
    struct StatxResult {
        size: i64,
        mode: u32,
        mtime_sec: i64,
        mtime_nsec: i64,
        ok: i32,
    }

    unsafe extern "C" {
        fn luma_uring_statx_batch(
            paths: *const *const std::ffi::c_char,
            count: std::ffi::c_int,
            out: *mut StatxResult,
        ) -> std::ffi::c_int;
    }

    pub fn statx_batch(paths: &[PathBuf]) -> Option<Vec<Option<FileStat>>> {
        if paths.is_empty() {
            return Some(Vec::new());
        }
        let empty = CString::new("").unwrap();
        let mut cstrings: Vec<CString> = Vec::with_capacity(paths.len());
        let mut valid: Vec<bool> = Vec::with_capacity(paths.len());
        for p in paths {
            match CString::new(p.as_os_str().as_bytes()) {
                Ok(c) => {
                    cstrings.push(c);
                    valid.push(true);
                }
                Err(_) => {
                    cstrings.push(empty.clone());
                    valid.push(false);
                }
            }
        }
        let ptrs: Vec<*const std::ffi::c_char> = cstrings.iter().map(|c| c.as_ptr()).collect();
        let mut out: Vec<StatxResult> = (0..paths.len())
            .map(|_| StatxResult {
                size: 0,
                mode: 0,
                mtime_sec: 0,
                mtime_nsec: 0,
                ok: 0,
            })
            .collect();
        let rc = unsafe {
            luma_uring_statx_batch(
                ptrs.as_ptr(),
                paths.len() as std::ffi::c_int,
                out.as_mut_ptr(),
            )
        };
        if rc != 0 {
            return None;
        }
        Some(
            out.into_iter()
                .zip(valid)
                .map(|(r, v)| {
                    if r.ok != 0 && v {
                        Some(FileStat {
                            size: r.size.max(0) as u64,
                            mode: r.mode,
                            mtime_ns: (r.mtime_sec as i128) * 1_000_000_000 + r.mtime_nsec as i128,
                        })
                    } else {
                        None
                    }
                })
                .collect(),
        )
    }
}

#[cfg(not(has_liburing))]
pub fn statx_batch(_paths: &[std::path::PathBuf]) -> Option<Vec<Option<FileStat>>> {
    None
}

#[cfg(has_liburing)]
pub use ffi::statx_batch;

/// Returns true when this build includes the io_uring/liburing fast path.
#[allow(dead_code)]
pub const fn available() -> bool {
    cfg!(has_liburing)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn statx_batch_matches_std_metadata_when_available() {
        let dir = std::env::temp_dir().join(format!("luma_uring_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let f = dir.join("sample.bin");
        std::fs::write(&f, vec![0u8; 1234]).unwrap();
        let paths = vec![f.clone(), dir.clone(), dir.join("missing.bin")];
        if let Some(stats) = statx_batch(&paths) {
            let file = stats[0].as_ref().expect("file stat");
            assert_eq!(file.size, 1234);
            assert!(file.is_file());
            assert!(!file.is_dir());
            let d = stats[1].as_ref().expect("dir stat");
            assert!(d.is_dir());
            assert!(stats[2].is_none());
        } else {
            // P2-09: Runtime fallback path — valid both when compiled without liburing AND
            // when compiled with liburing in a container/seccomp sandbox that denies io_uring_setup (EPERM/ENOSYS).
            // Verify the caller's std::fs::metadata fallback yields identical metadata cleanly!
            let _compiled = available();
            let fmeta = std::fs::metadata(&f).expect("fallback file metadata");
            assert_eq!(fmeta.len(), 1234);
            assert!(fmeta.is_file());
            assert!(
                std::fs::metadata(&dir)
                    .expect("fallback dir metadata")
                    .is_dir()
            );
            assert!(std::fs::metadata(&paths[2]).is_err());
        }
        let _ = std::fs::remove_dir_all(&dir);
    }
}
