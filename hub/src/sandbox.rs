use std::path::Path;

/// Sends a systemd readiness notification (`READY=1`) to `$NOTIFY_SOCKET` if running under `Type=notify`.
/// Zero external crates; safe no-op when `$NOTIFY_SOCKET` is unset.
pub fn sd_notify_ready() {
    sd_notify_state("READY=1\nSTATUS=LumaCinema Hub listening\n");
}

/// Sends a systemd stopping notification (`STOPPING=1`) on graceful shutdown.
pub fn sd_notify_stopping() {
    sd_notify_state("STOPPING=1\n");
}

pub fn sd_notify_state(payload: &str) {
    #[cfg(unix)]
    {
        let Ok(sock_addr) = std::env::var("NOTIFY_SOCKET") else {
            return;
        };
        let _ = send_notify_to_socket(sock_addr.trim(), payload);
    }
    #[cfg(not(unix))]
    {
        let _ = payload;
    }
}

#[cfg(unix)]
fn send_notify_to_socket(addr_str: &str, payload: &str) -> std::io::Result<()> {
    if addr_str.is_empty() {
        return Ok(());
    }
    let sock = std::os::unix::net::UnixDatagram::unbound()?;
    if let Some(abstract_name) = addr_str.strip_prefix('@') {
        #[cfg(target_os = "linux")]
        {
            use std::os::linux::net::SocketAddrExt;
            let addr =
                std::os::unix::net::SocketAddr::from_abstract_name(abstract_name.as_bytes())?;
            let _ = sock.send_to_addr(payload.as_bytes(), &addr)?;
        }
        #[cfg(not(target_os = "linux"))]
        {
            let _ = abstract_name;
        }
    } else {
        let _ = sock.send_to(payload.as_bytes(), addr_str)?;
    }
    Ok(())
}

/// Adaptively raises `RLIMIT_NOFILE` soft limit up to `min(hard_limit, 65536)` on Unix
/// to prevent FD exhaustion under concurrent media scans / RPC / MCP workloads.
pub fn raise_nofile_limit() {
    #[cfg(unix)]
    {
        let mut rlim = libc::rlimit {
            rlim_cur: 0,
            rlim_max: 0,
        };
        // SAFETY: `getrlimit` writes into valid stack-allocated `rlimit`.
        if unsafe { libc::getrlimit(libc::RLIMIT_NOFILE, &mut rlim) } == 0 {
            let target: libc::rlim_t = 65_536;
            let desired = if rlim.rlim_max == libc::RLIM_INFINITY {
                target
            } else {
                rlim.rlim_max.min(target)
            };
            if rlim.rlim_cur < desired {
                rlim.rlim_cur = desired;
                // SAFETY: `setrlimit` with rlim_cur <= rlim_max is safe and unprivileged.
                let _ = unsafe { libc::setrlimit(libc::RLIMIT_NOFILE, &rlim) };
            }
        }
    }
}

#[cfg(target_os = "linux")]
mod landlock_linux {
    use std::ffi::CString;
    use std::os::unix::ffi::OsStrExt;
    use std::path::{Path, PathBuf};
    use std::sync::OnceLock;

    // Generic Linux Landlock syscall numbers (identical on x86_64, aarch64, riscv64, etc.)
    const SYS_LANDLOCK_CREATE_RULESET: libc::c_long = 444;
    const SYS_LANDLOCK_ADD_RULE: libc::c_long = 445;
    const SYS_LANDLOCK_RESTRICT_SELF: libc::c_long = 446;

    const LANDLOCK_CREATE_RULESET_VERSION: u32 = 1 << 0;
    const LANDLOCK_RULE_PATH_BENEATH: u32 = 1;

    const LANDLOCK_ACCESS_FS_EXECUTE: u64 = 1 << 0;
    const LANDLOCK_ACCESS_FS_WRITE_FILE: u64 = 1 << 1;
    const LANDLOCK_ACCESS_FS_READ_FILE: u64 = 1 << 2;
    const LANDLOCK_ACCESS_FS_READ_DIR: u64 = 1 << 3;
    const LANDLOCK_ACCESS_FS_REMOVE_DIR: u64 = 1 << 4;
    const LANDLOCK_ACCESS_FS_REMOVE_FILE: u64 = 1 << 5;
    const LANDLOCK_ACCESS_FS_MAKE_CHAR: u64 = 1 << 6;
    const LANDLOCK_ACCESS_FS_MAKE_DIR: u64 = 1 << 7;
    const LANDLOCK_ACCESS_FS_MAKE_REG: u64 = 1 << 8;
    const LANDLOCK_ACCESS_FS_MAKE_SOCK: u64 = 1 << 9;
    const LANDLOCK_ACCESS_FS_MAKE_FIFO: u64 = 1 << 10;
    const LANDLOCK_ACCESS_FS_MAKE_BLOCK: u64 = 1 << 11;
    const LANDLOCK_ACCESS_FS_MAKE_SYM: u64 = 1 << 12;
    const LANDLOCK_ACCESS_FS_TRUNCATE: u64 = 1 << 14;
    // ABI v4 (Linux 6.7+): restrict TCP bind & outbound TCP connect inside local media sandboxes
    const LANDLOCK_ACCESS_NET_BIND_TCP: u64 = 1 << 0;
    const LANDLOCK_ACCESS_NET_CONNECT_TCP: u64 = 1 << 1;
    // ABI v6 (Linux 6.12+): restrict abstract Unix sockets & cross-sandbox signals
    const LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET: u64 = 1 << 0;
    const LANDLOCK_SCOPE_SIGNAL: u64 = 1 << 1;

    const ABI_V1_ALL_FS: u64 = LANDLOCK_ACCESS_FS_EXECUTE
        | LANDLOCK_ACCESS_FS_WRITE_FILE
        | LANDLOCK_ACCESS_FS_READ_FILE
        | LANDLOCK_ACCESS_FS_READ_DIR
        | LANDLOCK_ACCESS_FS_REMOVE_DIR
        | LANDLOCK_ACCESS_FS_REMOVE_FILE
        | LANDLOCK_ACCESS_FS_MAKE_CHAR
        | LANDLOCK_ACCESS_FS_MAKE_DIR
        | LANDLOCK_ACCESS_FS_MAKE_REG
        | LANDLOCK_ACCESS_FS_MAKE_SOCK
        | LANDLOCK_ACCESS_FS_MAKE_FIFO
        | LANDLOCK_ACCESS_FS_MAKE_BLOCK
        | LANDLOCK_ACCESS_FS_MAKE_SYM;

    #[repr(C)]
    struct LandlockRulesetAttr {
        handled_access_fs: u64,
        handled_access_net: u64,
        scoped: u64,
    }

    // Standard C alignment matching kernel UAPI `struct landlock_path_beneath_attr` (LNX-16)
    #[repr(C)]
    struct LandlockPathBeneathAttr {
        allowed_access: u64,
        parent_fd: i32,
    }

    #[derive(Clone, Debug)]
    pub struct LandlockStatus {
        pub abi: i32,
        pub enforced: bool,
        pub net_blocked: bool,
        pub scoped: bool,
        pub reason: String,
    }

    fn ruleset_attr_for_abi(abi: i32, allow_network: bool) -> (LandlockRulesetAttr, usize) {
        let handled_fs = if abi >= 3 {
            ABI_V1_ALL_FS | LANDLOCK_ACCESS_FS_TRUNCATE
        } else {
            ABI_V1_ALL_FS
        };
        if !allow_network && abi >= 6 {
            (
                LandlockRulesetAttr {
                    handled_access_fs: handled_fs,
                    handled_access_net: LANDLOCK_ACCESS_NET_BIND_TCP
                        | LANDLOCK_ACCESS_NET_CONNECT_TCP,
                    scoped: LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET | LANDLOCK_SCOPE_SIGNAL,
                },
                std::mem::size_of::<LandlockRulesetAttr>(), // 24 bytes (ABI v6+)
            )
        } else if !allow_network && abi >= 4 {
            (
                LandlockRulesetAttr {
                    handled_access_fs: handled_fs,
                    handled_access_net: LANDLOCK_ACCESS_NET_BIND_TCP
                        | LANDLOCK_ACCESS_NET_CONNECT_TCP,
                    scoped: 0,
                },
                16usize, // handled_access_fs + handled_access_net (ABI v4-v5)
            )
        } else {
            (
                LandlockRulesetAttr {
                    handled_access_fs: handled_fs,
                    handled_access_net: 0,
                    scoped: 0,
                },
                8usize, // handled_access_fs only (ABI v1-v3 or network allowed)
            )
        }
    }

    /// Performs a tiny async-signal-safe fork self-test verifying that `prctl(NO_NEW_PRIVS)`,
    /// `landlock_create_ruleset`, AND `landlock_restrict_self` actually succeed in this runtime
    /// environment (detects container/seccomp EPERM instead of falsely logging "enabled"!).
    fn verify_enforcement_in_fork(abi: i32) -> Result<(), i32> {
        let (attr, attr_size) = ruleset_attr_for_abi(abi, false);
        // SAFETY: Child executes strictly async-signal-safe raw syscalls and immediately `_exit`.
        unsafe {
            let pid = libc::fork();
            if pid < 0 {
                return Err(std::io::Error::last_os_error().raw_os_error().unwrap_or(1));
            }
            if pid == 0 {
                if libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 {
                    let e = std::io::Error::last_os_error().raw_os_error().unwrap_or(1);
                    libc::_exit(e.clamp(1, 125));
                }
                let fd = libc::syscall(
                    SYS_LANDLOCK_CREATE_RULESET,
                    &attr as *const LandlockRulesetAttr,
                    attr_size,
                    0u32,
                );
                if fd < 0 {
                    let e = std::io::Error::last_os_error().raw_os_error().unwrap_or(1);
                    libc::_exit(e.clamp(1, 125));
                }
                let rc = libc::syscall(SYS_LANDLOCK_RESTRICT_SELF, fd as i32, 0u32);
                let err = if rc < 0 {
                    std::io::Error::last_os_error().raw_os_error().unwrap_or(1)
                } else {
                    0
                };
                libc::close(fd as i32);
                libc::_exit(if err == 0 { 0 } else { err.clamp(1, 125) });
            }
            let mut status: libc::c_int = 0;
            let waited = libc::waitpid(pid, &mut status, 0);
            if waited < 0 {
                return Err(std::io::Error::last_os_error().raw_os_error().unwrap_or(1));
            }
            if libc::WIFEXITED(status) {
                let code = libc::WEXITSTATUS(status);
                if code == 0 {
                    return Ok(());
                }
                return Err(code);
            }
            Err(libc::EPERM)
        }
    }

    pub fn probe_landlock_status() -> &'static LandlockStatus {
        static STATUS: OnceLock<LandlockStatus> = OnceLock::new();
        STATUS.get_or_init(|| {
            if std::env::var("LUMA_DISABLE_LANDLOCK")
                .is_ok_and(|v| v == "1" || v.eq_ignore_ascii_case("true"))
            {
                return LandlockStatus {
                    abi: -1,
                    enforced: false,
                    net_blocked: false,
                    scoped: false,
                    reason: "disabled via LUMA_DISABLE_LANDLOCK".into(),
                };
            }
            // SAFETY: Landlock version query with NULL attr and size 0 is read-only.
            let ver = unsafe {
                libc::syscall(
                    SYS_LANDLOCK_CREATE_RULESET,
                    std::ptr::null::<libc::c_void>(),
                    0usize,
                    LANDLOCK_CREATE_RULESET_VERSION,
                )
            };
            if ver < 1 {
                let err = std::io::Error::last_os_error();
                return LandlockStatus {
                    abi: -1,
                    enforced: false,
                    net_blocked: false,
                    scoped: false,
                    reason: format!("kernel Landlock unavailable ({err})"),
                };
            }
            let abi = ver as i32;
            match verify_enforcement_in_fork(abi) {
                Ok(()) => LandlockStatus {
                    abi,
                    enforced: true,
                    net_blocked: abi >= 4,
                    scoped: abi >= 6,
                    reason: String::new(),
                },
                Err(errno) => LandlockStatus {
                    abi,
                    enforced: false,
                    net_blocked: false,
                    scoped: false,
                    reason: format!(
                        "landlock_restrict_self self-test failed (errno={errno}: {})",
                        std::io::Error::from_raw_os_error(errno)
                    ),
                },
            }
        })
    }

    pub fn probe_landlock_abi() -> i32 {
        probe_landlock_status().abi
    }

    fn to_cstring(p: &Path) -> Option<CString> {
        CString::new(p.as_os_str().as_bytes()).ok()
    }

    fn is_broad_home_or_root(p: &Path) -> bool {
        if p == Path::new("/") || p == Path::new("/home") || p == Path::new("/root") {
            return true;
        }
        if let Ok(home) = std::env::var("HOME")
            && !home.is_empty()
            && p == Path::new(&home)
        {
            return true;
        }
        false
    }

    fn add_rule_raw(ruleset_fd: i32, path_cstr: &CString, allowed_access: u64) {
        // SAFETY: async-signal-safe raw syscalls only (no heap allocations).
        unsafe {
            let fd = libc::open(path_cstr.as_ptr(), libc::O_PATH | libc::O_CLOEXEC);
            if fd < 0 {
                return;
            }
            let attr = LandlockPathBeneathAttr {
                allowed_access,
                parent_fd: fd,
            };
            let _ = libc::syscall(
                SYS_LANDLOCK_ADD_RULE,
                ruleset_fd,
                LANDLOCK_RULE_PATH_BENEATH,
                &attr as *const LandlockPathBeneathAttr,
                0u32,
            );
            libc::close(fd);
        }
    }

    /// Applies a least-privilege Linux Landlock LSM filesystem sandbox to a spawned `ffmpeg`/`ffprobe`
    /// child process via `pre_exec`.
    /// - Read-only access to system libraries/drivers (`/usr`, `/lib*`, `/etc`, `/proc`, `/sys`, `/opt`)
    ///   and strictly to the specific media file(s) being decoded (NEVER exposing `$HOME/.ssh` or `$HOME/.gnupg`).
    /// - Device access to `/dev` (for `/dev/null`, `/dev/dri`, `/dev/nvidia*`).
    /// - Read/write access ONLY to explicitly provided output directories (e.g. `thumbs_dir`) and `/tmp`.
    /// - Graceful no-op on kernels without Landlock support.
    pub fn apply_to_tokio_command(
        cmd: &mut tokio::process::Command,
        read_files: &[&Path],
        write_dirs: &[&Path],
    ) {
        let st = probe_landlock_status();
        if !st.enforced || st.abi < 1 {
            return;
        }
        let abi = st.abi;
        let allow_network = read_files
            .iter()
            .any(|p| p.to_string_lossy().contains("://"));

        let mut ro_dirs: Vec<CString> = Vec::with_capacity(12);
        for sys_dir in [
            "/usr",
            "/lib",
            "/lib64",
            "/bin",
            "/sbin",
            "/etc",
            "/proc",
            "/sys",
            "/opt",
            "/run/opengl-driver",
        ] {
            let p = Path::new(sys_dir);
            if p.exists()
                && let Some(cs) = to_cstring(p)
            {
                ro_dirs.push(cs);
            }
        }

        let mut dev_dirs: Vec<CString> = Vec::new();
        if Path::new("/dev").exists()
            && let Some(cs) = to_cstring(Path::new("/dev"))
        {
            dev_dirs.push(cs);
        }

        // Allow reading strictly the exact media file(s) (plus canonical target if symlinked),
        // NEVER granting directory-wide access to `$HOME` or unrelated sibling directories.
        let mut ro_files: Vec<CString> = Vec::with_capacity(read_files.len() * 2);
        let mut seen_paths: Vec<PathBuf> = Vec::new();
        for &rf in read_files {
            if rf.is_file() {
                if !seen_paths.iter().any(|x| x == rf)
                    && let Some(cs) = to_cstring(rf)
                {
                    seen_paths.push(rf.to_path_buf());
                    ro_files.push(cs);
                }
                if let Ok(canon) = std::fs::canonicalize(rf)
                    && canon.is_file()
                    && !seen_paths.iter().any(|x| x == &canon)
                    && let Some(cs) = to_cstring(&canon)
                {
                    seen_paths.push(canon);
                    ro_files.push(cs);
                }
            }
        }

        let mut rw_dirs: Vec<CString> = Vec::with_capacity(write_dirs.len() + 2);
        let mut seen_rw: Vec<PathBuf> = Vec::new();
        for &wd in write_dirs {
            if wd.is_dir() && !is_broad_home_or_root(wd) {
                if !seen_rw.iter().any(|x| x == wd)
                    && let Some(cs) = to_cstring(wd)
                {
                    seen_rw.push(wd.to_path_buf());
                    rw_dirs.push(cs);
                }
                if let Ok(canon) = std::fs::canonicalize(wd)
                    && canon.is_dir()
                    && !is_broad_home_or_root(&canon)
                    && !seen_rw.iter().any(|x| x == &canon)
                    && let Some(cs) = to_cstring(&canon)
                {
                    seen_rw.push(canon);
                    rw_dirs.push(cs);
                }
            }
        }
        // Only grant /tmp if no write_dirs already covers it (and never if temp_dir is somehow /)
        let tmp = std::env::temp_dir();
        if tmp.is_dir()
            && !is_broad_home_or_root(&tmp)
            && write_dirs.is_empty()
            && let Some(cs) = to_cstring(&tmp)
        {
            rw_dirs.push(cs);
        }

        // Also allow GPU shader cache dir (if exists) for Vulkan/NVIDIA libplacebo without exposing $HOME
        if let Ok(xdg_cache) = std::env::var("XDG_CACHE_HOME") {
            let cp = PathBuf::from(xdg_cache);
            if cp.is_dir()
                && !is_broad_home_or_root(&cp)
                && !seen_rw.iter().any(|x| x == &cp)
                && let Some(cs) = to_cstring(&cp)
            {
                rw_dirs.push(cs);
            }
        } else if let Ok(home) = std::env::var("HOME") {
            for sub in [".cache/mesa_shader_cache", ".cache/nvidia", ".nv"] {
                let cp = PathBuf::from(&home).join(sub);
                if cp.is_dir()
                    && !seen_rw.iter().any(|x| x == &cp)
                    && let Some(cs) = to_cstring(&cp)
                {
                    rw_dirs.push(cs);
                }
            }
        }

        let (attr, attr_size) = ruleset_attr_for_abi(abi, allow_network);
        let ro_dir_access =
            LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_EXECUTE;
        let ro_file_access = LANDLOCK_ACCESS_FS_READ_FILE;
        let dev_access = LANDLOCK_ACCESS_FS_READ_FILE
            | LANDLOCK_ACCESS_FS_WRITE_FILE
            | LANDLOCK_ACCESS_FS_READ_DIR
            | if abi >= 3 {
                LANDLOCK_ACCESS_FS_TRUNCATE
            } else {
                0
            };
        let rw_dir_access = LANDLOCK_ACCESS_FS_READ_FILE
            | LANDLOCK_ACCESS_FS_WRITE_FILE
            | LANDLOCK_ACCESS_FS_READ_DIR
            | LANDLOCK_ACCESS_FS_REMOVE_FILE
            | LANDLOCK_ACCESS_FS_REMOVE_DIR
            | LANDLOCK_ACCESS_FS_MAKE_REG
            | LANDLOCK_ACCESS_FS_MAKE_DIR
            | if abi >= 3 {
                LANDLOCK_ACCESS_FS_TRUNCATE
            } else {
                0
            };

        // SAFETY: Closure only executes async-signal-safe raw syscalls (`prctl`, `open`, `syscall`, `close`)
        // on pre-allocated `CString` buffers captured by value.
        // LNX-16: Fail-closed whenever startup verified enforcement — NEVER silently exec an
        // unsandboxed child if prctl / create_ruleset / restrict_self unexpectedly fails!
        unsafe {
            cmd.pre_exec(move || {
                if libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 {
                    return Err(std::io::Error::last_os_error());
                }
                let ruleset_fd = libc::syscall(
                    SYS_LANDLOCK_CREATE_RULESET,
                    &attr as *const LandlockRulesetAttr,
                    attr_size,
                    0u32,
                );
                if ruleset_fd < 0 {
                    return Err(std::io::Error::last_os_error());
                }
                let rfd = ruleset_fd as i32;
                for p in &ro_dirs {
                    add_rule_raw(rfd, p, ro_dir_access);
                }
                for p in &dev_dirs {
                    add_rule_raw(rfd, p, dev_access);
                }
                for p in &ro_files {
                    add_rule_raw(rfd, p, ro_file_access);
                }
                for p in &rw_dirs {
                    add_rule_raw(rfd, p, rw_dir_access);
                }
                let rc = libc::syscall(SYS_LANDLOCK_RESTRICT_SELF, rfd, 0u32);
                let err = if rc < 0 {
                    Some(std::io::Error::last_os_error())
                } else {
                    None
                };
                libc::close(rfd);
                if let Some(e) = err {
                    return Err(e);
                }
                Ok(())
            });
        }
    }
}

/// Applies Linux Landlock LSM sandboxing to a spawned `ffmpeg`/`ffprobe` child process.
/// Graceful no-op on non-Linux OSes or kernels without Landlock.
pub fn configure_ffmpeg_landlock(
    cmd: &mut tokio::process::Command,
    read_files: &[&Path],
    write_dirs: &[&Path],
) {
    #[cfg(target_os = "linux")]
    {
        landlock_linux::apply_to_tokio_command(cmd, read_files, write_dirs);
    }
    #[cfg(not(target_os = "linux"))]
    {
        let _ = (cmd, read_files, write_dirs);
    }
}

#[cfg(target_os = "linux")]
#[allow(dead_code)]
pub fn landlock_abi_version() -> i32 {
    landlock_linux::probe_landlock_abi()
}

#[cfg(target_os = "linux")]
pub fn landlock_status() -> &'static landlock_linux::LandlockStatus {
    landlock_linux::probe_landlock_status()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[cfg(unix)]
    #[test]
    fn sd_notify_sends_ready_to_unix_datagram_socket() {
        let sock_path =
            std::env::temp_dir().join(format!("luma_sd_notify_test_{}.sock", std::process::id()));
        let _ = std::fs::remove_file(&sock_path);
        let srv = std::os::unix::net::UnixDatagram::bind(&sock_path).unwrap();
        srv.set_read_timeout(Some(std::time::Duration::from_secs(2)))
            .unwrap();

        send_notify_to_socket(&sock_path.to_string_lossy(), "READY=1\n").unwrap();

        let mut buf = [0u8; 64];
        let n = srv.recv(&mut buf).unwrap();
        assert_eq!(&buf[..n], b"READY=1\n");
        let _ = std::fs::remove_file(&sock_path);
    }

    #[cfg(target_os = "linux")]
    #[tokio::test]
    async fn landlock_restricts_child_from_reading_forbidden_secrets_while_allowing_media_and_out()
    {
        let abi = landlock_abi_version();
        if abi < 1 {
            // Kernel in this environment does not support Landlock; skip enforcement check gracefully.
            return;
        }
        let pid = std::process::id();
        let base = std::env::temp_dir().join(format!("luma_landlock_test_{pid}"));
        let media_dir = base.join("media");
        let out_dir = base.join("out");
        let secret_dir = base.join("fake_ssh");
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&media_dir).unwrap();
        std::fs::create_dir_all(&out_dir).unwrap();
        std::fs::create_dir_all(&secret_dir).unwrap();

        let allowed_file = media_dir.join("clip.bin");
        let secret_file = secret_dir.join("id_ed25519");
        let out_file = out_dir.join("written.txt");
        std::fs::write(&allowed_file, b"ALLOWED_MEDIA_BYTES").unwrap();
        std::fs::write(&secret_file, b"TOP_SECRET_PRIVATE_KEY").unwrap();

        // 1. Allowed file read MUST succeed
        let mut cmd_ok = tokio::process::Command::new("/bin/cat");
        cmd_ok.arg(&allowed_file);
        configure_ffmpeg_landlock(&mut cmd_ok, &[&allowed_file], &[&out_dir]);
        let res_ok = cmd_ok.output().await.unwrap();
        assert!(res_ok.status.success());
        assert_eq!(res_ok.stdout, b"ALLOWED_MEDIA_BYTES");

        // 2. Writing into allowed out_dir MUST succeed
        let mut cmd_wr = tokio::process::Command::new("/bin/sh");
        cmd_wr
            .args(["-c", "printf 'OK' > \"$1\"", "sh"])
            .arg(&out_file);
        configure_ffmpeg_landlock(&mut cmd_wr, &[&allowed_file], &[&out_dir]);
        let res_wr = cmd_wr.output().await.unwrap();
        assert!(res_wr.status.success());
        assert_eq!(std::fs::read(&out_file).unwrap(), b"OK");

        // 3. Reading forbidden secret_file outside allowed media/out dirs MUST FAIL with EACCES!
        let mut cmd_deny = tokio::process::Command::new("/bin/cat");
        cmd_deny.arg(&secret_file);
        configure_ffmpeg_landlock(&mut cmd_deny, &[&allowed_file], &[&out_dir]);
        let res_deny = cmd_deny.output().await.unwrap();
        assert!(
            !res_deny.status.success(),
            "Landlock MUST block child process from reading forbidden secret file! stdout={:?}",
            String::from_utf8_lossy(&res_deny.stdout)
        );
        assert!(res_deny.stdout.is_empty());

        // 4. LNX-16: On Landlock ABI >= 4, outbound TCP connect from local-media child MUST fail with EACCES!
        let st = landlock_status();
        if st.enforced && st.net_blocked {
            let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
            let port = listener.local_addr().unwrap().port();
            let mut cmd_net = tokio::process::Command::new("/usr/bin/python3");
            cmd_net.args([
                "-c",
                "import socket, sys; s = socket.socket(); s.settimeout(1.0); s.connect(('127.0.0.1', int(sys.argv[1]))); s.sendall(b'LEAK')",
                &port.to_string(),
            ]);
            configure_ffmpeg_landlock(&mut cmd_net, &[&allowed_file], &[&out_dir]);
            let res_net = cmd_net.output().await.unwrap();
            assert!(
                !res_net.status.success(),
                "LNX-16: Landlock ABI v{} MUST block outbound TCP connect from local media sandbox!",
                st.abi
            );
        }

        let _ = std::fs::remove_dir_all(&base);
    }
}
