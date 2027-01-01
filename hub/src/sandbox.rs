use std::path::Path;

/// Sends a systemd readiness notification (`READY=1`) to `$NOTIFY_SOCKET` if running under `Type=notify`.
/// Safe no-op when `$NOTIFY_SOCKET` is unset.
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
    use landlock::{
        ABI, Access, AccessFs, AccessNet, BitFlags, CompatLevel, Compatible,
        LandlockStatus as CrateLandlockStatus, PathBeneath, PathFd, Ruleset, RulesetAttr,
        RulesetCreated, RulesetCreatedAttr, RulesetStatus, Scope,
    };
    use std::io::Read;
    use std::os::fd::FromRawFd;
    use std::path::{Path, PathBuf};
    use std::sync::OnceLock;

    const TARGET_ABI: ABI = ABI::V6;

    #[derive(Clone, Debug)]
    pub struct LandlockStatus {
        pub abi: i32,
        pub enforced: bool,
        pub net_blocked: bool,
        pub scoped: bool,
        pub reason: String,
    }

    fn create_base_ruleset(allow_network: bool) -> Result<RulesetCreated, landlock::RulesetError> {
        let mut ruleset = Ruleset::default()
            .set_compatibility(CompatLevel::BestEffort)
            .handle_access(AccessFs::from_all(TARGET_ABI))?;
        if !allow_network {
            ruleset = ruleset
                .handle_access(AccessNet::from_all(TARGET_ABI))?
                .scope(Scope::AbstractUnixSocket | Scope::Signal)?;
        }
        ruleset.create()
    }

    fn add_paths_best_effort(
        ruleset: RulesetCreated,
        paths: &[PathBuf],
        access: BitFlags<AccessFs>,
    ) -> Result<RulesetCreated, landlock::RulesetError> {
        let rules = paths.iter().filter_map(|p| {
            PathFd::new(p)
                .ok()
                .map(|fd| Ok::<_, landlock::RulesetError>(PathBeneath::new(fd, access)))
        });
        ruleset.add_rules(rules)
    }

    /// Performs a tiny fork self-test using the official `landlock` crate verifying that
    /// `prctl(NO_NEW_PRIVS)` + `Ruleset::create()` + `RulesetCreated::restrict_self()`
    /// actually succeed in this runtime environment (catches container/seccomp `EPERM`).
    fn verify_enforcement_in_fork() -> Result<i32, (Option<i32>, String)> {
        let ruleset = match create_base_ruleset(false) {
            Ok(rs) => rs,
            Err(e) => return Err((None, format!("landlock ruleset creation failed ({e})"))),
        };

        let mut pipe_fds = [-1i32; 2];
        // SAFETY: `pipe2` initializes two valid file descriptors on success.
        if unsafe { libc::pipe2(pipe_fds.as_mut_ptr(), libc::O_CLOEXEC) } != 0 {
            return Err((
                None,
                format!(
                    "landlock self-test pipe failed ({})",
                    std::io::Error::last_os_error()
                ),
            ));
        }

        // SAFETY: Child executes `restrict_self()` on a pre-built ruleset FD (no allocations on
        // the happy path), writes the 4-byte ABI integer to the pipe, and immediately calls `_exit`.
        let pid = unsafe { libc::fork() };
        if pid < 0 {
            let err = std::io::Error::last_os_error();
            unsafe {
                libc::close(pipe_fds[0]);
                libc::close(pipe_fds[1]);
            }
            return Err((None, format!("landlock self-test fork failed ({err})")));
        }

        if pid == 0 {
            unsafe {
                libc::close(pipe_fds[0]);
            }
            match ruleset.restrict_self() {
                Ok(status) => {
                    let abi = match status.landlock {
                        CrateLandlockStatus::Available {
                            effective_abi,
                            kernel_abi,
                        } => kernel_abi.unwrap_or(effective_abi as i32),
                        CrateLandlockStatus::NotEnabled | CrateLandlockStatus::NotImplemented => -1,
                    };
                    let enforced_flag: i32 = match status.ruleset {
                        RulesetStatus::FullyEnforced | RulesetStatus::PartiallyEnforced => 1,
                        RulesetStatus::NotEnforced => 0,
                    };
                    let payload = [abi, enforced_flag];
                    unsafe {
                        let _ = libc::write(
                            pipe_fds[1],
                            payload.as_ptr() as *const libc::c_void,
                            std::mem::size_of_val(&payload),
                        );
                        libc::close(pipe_fds[1]);
                        libc::_exit(0);
                    }
                }
                Err(_) => {
                    let errno = std::io::Error::last_os_error()
                        .raw_os_error()
                        .unwrap_or(libc::EPERM);
                    unsafe {
                        libc::close(pipe_fds[1]);
                        libc::_exit(errno.clamp(1, 125));
                    }
                }
            }
        }

        // Parent closes write end and reads child's result.
        unsafe {
            libc::close(pipe_fds[1]);
        }
        // SAFETY: `pipe_fds[0]` is a uniquely owned pipe read descriptor.
        let mut read_file = unsafe { std::fs::File::from_raw_fd(pipe_fds[0]) };
        let mut buf = [0u8; 8];
        let got_bytes = read_file.read_exact(&mut buf).is_ok();
        drop(read_file);

        let mut status: libc::c_int = 0;
        let waited = unsafe { libc::waitpid(pid, &mut status, 0) };
        if waited < 0 {
            return Err((
                None,
                format!(
                    "landlock self-test waitpid failed ({})",
                    std::io::Error::last_os_error()
                ),
            ));
        }
        if libc::WIFEXITED(status) {
            let code = libc::WEXITSTATUS(status);
            if code == 0 && got_bytes {
                let abi = i32::from_ne_bytes([buf[0], buf[1], buf[2], buf[3]]);
                let enforced_flag = i32::from_ne_bytes([buf[4], buf[5], buf[6], buf[7]]);
                if abi >= 1 && enforced_flag == 1 {
                    return Ok(abi);
                }
                return Err((
                    Some(abi),
                    "kernel Landlock unavailable or not enabled".into(),
                ));
            }
            return Err((
                None,
                format!(
                    "landlock_restrict_self self-test failed (errno={code}: {})",
                    std::io::Error::from_raw_os_error(code)
                ),
            ));
        }
        Err((
            None,
            format!(
                "landlock_restrict_self self-test terminated abnormally (errno={})",
                libc::EPERM
            ),
        ))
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
            match verify_enforcement_in_fork() {
                Ok(abi) => LandlockStatus {
                    abi,
                    enforced: true,
                    net_blocked: abi >= 4,
                    scoped: abi >= 6,
                    reason: String::new(),
                },
                Err((abi_opt, reason)) => LandlockStatus {
                    abi: abi_opt.unwrap_or(-1),
                    enforced: false,
                    net_blocked: false,
                    scoped: false,
                    reason,
                },
            }
        })
    }

    pub fn probe_landlock_abi() -> i32 {
        probe_landlock_status().abi
    }

    fn has_parent_dir_component(p: &Path) -> bool {
        p.components()
            .any(|c| matches!(c, std::path::Component::ParentDir))
    }

    fn is_broad_home_or_root_with_home(p: &Path, home: Option<&Path>) -> bool {
        if has_parent_dir_component(p) {
            return true;
        }
        if p == Path::new("/") || p == Path::new("/home") || p == Path::new("/root") {
            return true;
        }
        if let Some(h) = home
            && !h.as_os_str().is_empty()
            && p == h
        {
            return true;
        }
        false
    }

    fn is_broad_appdir_with_home(p: &Path, home: Option<&Path>) -> bool {
        if is_broad_home_or_root_with_home(p, home) {
            return true;
        }
        matches!(
            p.to_str(),
            Some("/tmp" | "/var/tmp" | "/var" | "/run" | "/run/user")
        )
    }

    pub(super) fn collect_gpu_shader_cache_dirs(
        xdg_cache_home: Option<&Path>,
        home_dir: Option<&Path>,
        is_dir: impl Fn(&Path) -> bool,
        canonicalize: impl Fn(&Path) -> Option<PathBuf>,
    ) -> Vec<PathBuf> {
        let mut candidates: Vec<PathBuf> = Vec::with_capacity(6);
        if let Some(xdg) = xdg_cache_home
            && xdg.is_absolute()
            && !has_parent_dir_component(xdg)
        {
            for sub in [
                "mesa_shader_cache",
                "mesa_shader_cache_db",
                "nvidia",
                "radv_builtin_shaders64",
            ] {
                candidates.push(xdg.join(sub));
            }
        } else if let Some(home) = home_dir
            && home.is_absolute()
            && !has_parent_dir_component(home)
        {
            for sub in [
                ".cache/mesa_shader_cache",
                ".cache/mesa_shader_cache_db",
                ".cache/nvidia",
                ".nv",
            ] {
                candidates.push(home.join(sub));
            }
        }
        let mut out = Vec::new();
        for cand in candidates {
            let resolved = match canonicalize(&cand) {
                Some(c) => c,
                None if !has_parent_dir_component(&cand) => cand,
                None => continue,
            };
            if resolved.is_absolute()
                && !is_broad_home_or_root_with_home(&resolved, home_dir)
                && is_dir(&resolved)
            {
                push_unique_path(&mut out, resolved);
            }
        }
        out
    }

    #[derive(Clone, Debug)]
    pub(super) struct SandboxPathEnv {
        pub appdir: Option<PathBuf>,
        pub flatpak_id: Option<String>,
        pub flatpak_info_exists: bool,
        pub xdg_runtime_dir: Option<PathBuf>,
        pub home_dir: Option<PathBuf>,
        pub uid: u32,
    }

    impl SandboxPathEnv {
        fn detect() -> Self {
            // SAFETY: `geteuid()` is always safe on Linux and returns the effective UID.
            let uid = unsafe { libc::geteuid() };
            Self {
                appdir: std::env::var_os("APPDIR")
                    .filter(|v| !v.is_empty())
                    .map(PathBuf::from),
                flatpak_id: std::env::var("FLATPAK_ID")
                    .ok()
                    .map(|s| s.trim().to_string())
                    .filter(|s| !s.is_empty()),
                flatpak_info_exists: Path::new("/.flatpak-info").exists(),
                xdg_runtime_dir: std::env::var_os("XDG_RUNTIME_DIR")
                    .filter(|v| !v.is_empty())
                    .map(PathBuf::from),
                home_dir: std::env::var_os("HOME")
                    .filter(|v| !v.is_empty())
                    .map(PathBuf::from),
                uid,
            }
        }

        pub(super) fn is_flatpak(&self) -> bool {
            self.flatpak_info_exists || self.flatpak_id.is_some()
        }
    }

    #[derive(Clone, Debug, Default, PartialEq, Eq)]
    pub(super) struct SandboxRoAllowlist {
        /// Read + list + execute directories (system libs, Flatpak `/app`, AppImage `$APPDIR`).
        pub exec_dirs: Vec<PathBuf>,
        /// Read + list ONLY directories (Flatpak XDG Document Portal `/run/user/$UID/doc`).
        pub data_dirs: Vec<PathBuf>,
    }

    fn push_unique_path(list: &mut Vec<PathBuf>, p: PathBuf) {
        if !list.iter().any(|x| x == &p) {
            list.push(p);
        }
    }

    /// Pure, unit-testable builder for Landlock read-only runtime directories covering:
    /// - Standard Linux system hierarchies (`/usr`, `/lib*`, `/bin`, `/sbin`, `/etc`, `/proc`, `/sys`, `/opt`, `/run/opengl-driver`)
    /// - Flatpak `/app` (when present) so `/app/bin/ffmpeg` and `/app/lib` run under nested Landlock
    /// - AppImage `$APPDIR` (when set to a valid absolute non-root/non-home directory)
    /// - Flatpak XDG Document Portal `$XDG_RUNTIME_DIR/doc` & `/run/user/<uid>/doc` (read-only, NO exec)
    ///   strictly when running inside a Flatpak sandbox (`/.flatpak-info` or `FLATPAK_ID`)
    pub(super) fn build_ro_allowlist(
        env: &SandboxPathEnv,
        is_dir: impl Fn(&Path) -> bool,
        canonicalize: impl Fn(&Path) -> Option<PathBuf>,
    ) -> SandboxRoAllowlist {
        let mut out = SandboxRoAllowlist::default();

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
            "/app",
        ] {
            let p = Path::new(sys_dir);
            if is_dir(p) {
                push_unique_path(&mut out.exec_dirs, p.to_path_buf());
            }
        }

        if let Some(ref appdir) = env.appdir
            && appdir.is_absolute()
            && !has_parent_dir_component(appdir)
        {
            let resolved = match canonicalize(appdir) {
                Some(c) => Some(c),
                None if !is_broad_appdir_with_home(appdir, env.home_dir.as_deref()) => {
                    Some(appdir.clone())
                }
                None => None,
            };
            if let Some(valid) = resolved
                && valid.is_absolute()
                && !is_broad_appdir_with_home(&valid, env.home_dir.as_deref())
                && is_dir(&valid)
            {
                push_unique_path(&mut out.exec_dirs, valid);
            }
        }

        if env.is_flatpak() {
            let mut portal_candidates: Vec<PathBuf> = Vec::with_capacity(2);
            if let Some(ref rdir) = env.xdg_runtime_dir
                && rdir.is_absolute()
                && !has_parent_dir_component(rdir)
            {
                portal_candidates.push(rdir.join("doc"));
            }
            portal_candidates.push(PathBuf::from(format!("/run/user/{}/doc", env.uid)));

            for cand in portal_candidates {
                if !cand.is_absolute() || has_parent_dir_component(&cand) {
                    continue;
                }
                let resolved = match canonicalize(&cand) {
                    Some(c) => c,
                    None => cand,
                };
                if resolved.is_absolute()
                    && !is_broad_home_or_root_with_home(&resolved, env.home_dir.as_deref())
                    && is_dir(&resolved)
                {
                    push_unique_path(&mut out.data_dirs, resolved);
                }
            }
        }

        out
    }

    pub(super) struct StaticLandlockPaths {
        pub ro_dirs: Vec<PathBuf>,
        pub ro_data_dirs: Vec<PathBuf>,
        pub dev_dirs: Vec<PathBuf>,
        pub gpu_cache_dirs: Vec<PathBuf>,
        pub fallback_tmp_dir: Option<PathBuf>,
        pub home_dir: Option<PathBuf>,
    }

    #[cfg(test)]
    static STATIC_ALLOWLIST_INIT_COUNT: std::sync::atomic::AtomicUsize =
        std::sync::atomic::AtomicUsize::new(0);

    #[cfg(test)]
    pub(super) fn static_allowlist_init_count() -> usize {
        STATIC_ALLOWLIST_INIT_COUNT.load(std::sync::atomic::Ordering::SeqCst)
    }

    /// Computes and caches process-invariant Landlock base paths once per Hub process.
    pub(super) fn static_landlock_paths() -> &'static StaticLandlockPaths {
        static STATIC_PATHS: OnceLock<StaticLandlockPaths> = OnceLock::new();
        STATIC_PATHS.get_or_init(|| {
            #[cfg(test)]
            STATIC_ALLOWLIST_INIT_COUNT.fetch_add(1, std::sync::atomic::Ordering::SeqCst);

            let env = SandboxPathEnv::detect();
            let allowlist =
                build_ro_allowlist(&env, |p| p.is_dir(), |p| std::fs::canonicalize(p).ok());

            let mut dev_dirs = Vec::new();
            if Path::new("/dev").exists() {
                dev_dirs.push(PathBuf::from("/dev"));
            }

            let tmp = std::env::temp_dir();
            let fallback_tmp_dir = std::fs::canonicalize(&tmp).ok().filter(|canon_tmp| {
                canon_tmp.is_dir()
                    && !is_broad_home_or_root_with_home(canon_tmp, env.home_dir.as_deref())
            });

            let xdg_cache = std::env::var_os("XDG_CACHE_HOME")
                .filter(|v| !v.is_empty())
                .map(PathBuf::from);
            let gpu_cache_dirs = collect_gpu_shader_cache_dirs(
                xdg_cache.as_deref(),
                env.home_dir.as_deref(),
                |p| p.is_dir(),
                |p| std::fs::canonicalize(p).ok(),
            );

            StaticLandlockPaths {
                ro_dirs: allowlist.exec_dirs,
                ro_data_dirs: allowlist.data_dirs,
                dev_dirs,
                gpu_cache_dirs,
                fallback_tmp_dir,
                home_dir: env.home_dir,
            }
        })
    }

    pub(super) struct PreparedLandlockRules {
        pub allow_network: bool,
        pub static_paths: &'static StaticLandlockPaths,
        pub ro_files: Vec<PathBuf>,
        pub rw_dirs: Vec<PathBuf>,
    }

    pub(super) fn prepare_landlock_rules_sync(
        read_files: &[PathBuf],
        write_dirs: &[PathBuf],
    ) -> PreparedLandlockRules {
        let allow_network = read_files
            .iter()
            .any(|p| p.to_string_lossy().contains("://"));

        let static_paths = static_landlock_paths();

        let mut ro_files: Vec<PathBuf> = Vec::with_capacity(read_files.len() * 2);
        for rf in read_files {
            if rf.is_file() {
                push_unique_path(&mut ro_files, rf.clone());
                if let Ok(canon) = std::fs::canonicalize(rf)
                    && canon.is_file()
                {
                    push_unique_path(&mut ro_files, canon);
                }
            }
        }

        let mut rw_dirs: Vec<PathBuf> =
            Vec::with_capacity(write_dirs.len() + static_paths.gpu_cache_dirs.len() + 1);
        for wd in write_dirs {
            if let Ok(canon) = std::fs::canonicalize(wd)
                && canon.is_dir()
                && !is_broad_home_or_root_with_home(&canon, static_paths.home_dir.as_deref())
            {
                push_unique_path(&mut rw_dirs, canon);
            }
        }
        if write_dirs.is_empty()
            && let Some(ref canon_tmp) = static_paths.fallback_tmp_dir
        {
            push_unique_path(&mut rw_dirs, canon_tmp.clone());
        }
        for cp in &static_paths.gpu_cache_dirs {
            push_unique_path(&mut rw_dirs, cp.clone());
        }

        PreparedLandlockRules {
            allow_network,
            static_paths,
            ro_files,
            rw_dirs,
        }
    }

    fn build_populated_ruleset(
        rules: &PreparedLandlockRules,
    ) -> Result<RulesetCreated, landlock::RulesetError> {
        let ro_dir_access = AccessFs::ReadFile | AccessFs::ReadDir | AccessFs::Execute;
        let ro_data_dir_access = AccessFs::ReadFile | AccessFs::ReadDir;
        let ro_file_access = BitFlags::from(AccessFs::ReadFile);
        let dev_access = AccessFs::ReadFile
            | AccessFs::WriteFile
            | AccessFs::ReadDir
            | AccessFs::Truncate
            | AccessFs::IoctlDev;
        let rw_dir_access = AccessFs::ReadFile
            | AccessFs::WriteFile
            | AccessFs::ReadDir
            | AccessFs::RemoveFile
            | AccessFs::RemoveDir
            | AccessFs::MakeReg
            | AccessFs::MakeDir
            | AccessFs::Truncate;

        let rs = create_base_ruleset(rules.allow_network)?;
        let rs = add_paths_best_effort(rs, &rules.static_paths.ro_dirs, ro_dir_access)?;
        let rs = add_paths_best_effort(rs, &rules.static_paths.ro_data_dirs, ro_data_dir_access)?;
        let rs = add_paths_best_effort(rs, &rules.static_paths.dev_dirs, dev_access)?;
        let rs = add_paths_best_effort(rs, &rules.ro_files, ro_file_access)?;
        let rs = add_paths_best_effort(rs, &rules.rw_dirs, rw_dir_access)?;
        Ok(rs)
    }

    /// Applies a least-privilege Linux Landlock LSM filesystem/network/scope sandbox to a spawned
    /// `ffmpeg`/`ffprobe` child process via the official `landlock` crate.
    ///
    /// The complete kernel ruleset FD is built and populated inside `spawn_blocking` BEFORE `fork()`,
    /// so the `pre_exec` hook only executes `RulesetCreated::restrict_self()` (zero path opens or
    /// heap allocations between `fork()` and `execve()`). Fail-closed if enforcement was verified
    /// at startup.
    pub async fn apply_to_tokio_command(
        cmd: &mut tokio::process::Command,
        read_files: &[&Path],
        write_dirs: &[&Path],
    ) {
        let read_files_owned: Vec<PathBuf> = read_files.iter().map(|p| p.to_path_buf()).collect();
        let write_dirs_owned: Vec<PathBuf> = write_dirs.iter().map(|p| p.to_path_buf()).collect();

        let prepared = tokio::task::spawn_blocking(move || {
            let st = probe_landlock_status();
            if !st.enforced || st.abi < 1 {
                return Ok(None);
            }
            let rules = prepare_landlock_rules_sync(&read_files_owned, &write_dirs_owned);
            build_populated_ruleset(&rules).map(Some)
        })
        .await;

        let ruleset = match prepared {
            Ok(Ok(Some(rs))) => rs,
            Ok(Ok(None)) => return,
            Ok(Err(_)) | Err(_) => {
                // Fail-closed: never silently exec an unsandboxed child if setup failed
                // unexpectedly on a Landlock-enforced runtime.
                if probe_landlock_status().enforced {
                    // SAFETY: Returns a static raw OS error with zero heap allocations.
                    unsafe {
                        cmd.pre_exec(|| Err(std::io::Error::from_raw_os_error(libc::EPERM)));
                    }
                }
                return;
            }
        };

        let mut ruleset_opt = Some(ruleset);
        // SAFETY: `ruleset` was created and populated before `fork()`. On the child path,
        // `restrict_self()` performs only `prctl(PR_SET_NO_NEW_PRIVS)` and `landlock_restrict_self`
        // on the pre-opened `O_CLOEXEC` ruleset FD. Fail-closed on error.
        unsafe {
            cmd.pre_exec(move || {
                let Some(rs) = ruleset_opt.take() else {
                    return Err(std::io::Error::from_raw_os_error(libc::EPERM));
                };
                match rs.restrict_self() {
                    Ok(_) => Ok(()),
                    Err(_) => Err(std::io::Error::from_raw_os_error(libc::EPERM)),
                }
            });
        }
    }
}

/// Applies Linux Landlock LSM sandboxing to a spawned `ffmpeg`/`ffprobe` child process.
/// Graceful no-op on non-Linux OSes or kernels without Landlock.
pub async fn configure_ffmpeg_landlock(
    cmd: &mut tokio::process::Command,
    read_files: &[&Path],
    write_dirs: &[&Path],
) {
    #[cfg(target_os = "linux")]
    {
        landlock_linux::apply_to_tokio_command(cmd, read_files, write_dirs).await;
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
        configure_ffmpeg_landlock(&mut cmd_ok, &[&allowed_file], &[&out_dir]).await;
        let res_ok = cmd_ok.output().await.unwrap();
        assert!(res_ok.status.success());
        assert_eq!(res_ok.stdout, b"ALLOWED_MEDIA_BYTES");

        // 2. Writing into allowed out_dir MUST succeed
        let mut cmd_wr = tokio::process::Command::new("/bin/sh");
        cmd_wr
            .args(["-c", "printf 'OK' > \"$1\"", "sh"])
            .arg(&out_file);
        configure_ffmpeg_landlock(&mut cmd_wr, &[&allowed_file], &[&out_dir]).await;
        let res_wr = cmd_wr.output().await.unwrap();
        assert!(res_wr.status.success());
        assert_eq!(std::fs::read(&out_file).unwrap(), b"OK");

        // 3. Reading forbidden secret_file outside allowed media/out dirs MUST FAIL with EACCES!
        let mut cmd_deny = tokio::process::Command::new("/bin/cat");
        cmd_deny.arg(&secret_file);
        configure_ffmpeg_landlock(&mut cmd_deny, &[&allowed_file], &[&out_dir]).await;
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
            configure_ffmpeg_landlock(&mut cmd_net, &[&allowed_file], &[&out_dir]).await;
            let res_net = cmd_net.output().await.unwrap();
            assert!(
                !res_net.status.success(),
                "LNX-16: Landlock ABI v{} MUST block outbound TCP connect from local media sandbox!",
                st.abi
            );
        }

        let _ = std::fs::remove_dir_all(&base);
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn landlock_allowlist_handles_flatpak_appimage_and_portal_doc_dirs() {
        use std::path::PathBuf;

        let make_existing = |paths: &[&str]| {
            let set: std::collections::HashSet<PathBuf> = paths.iter().map(PathBuf::from).collect();
            move |p: &Path| set.contains(p)
        };

        let native_env = landlock_linux::SandboxPathEnv {
            appdir: None,
            flatpak_id: None,
            flatpak_info_exists: false,
            xdg_runtime_dir: Some(PathBuf::from("/run/user/1000")),
            home_dir: Some(PathBuf::from("/home/alice")),
            uid: 1000,
        };
        let native = landlock_linux::build_ro_allowlist(
            &native_env,
            make_existing(&["/usr", "/lib64", "/etc", "/run/user/1000/doc"]),
            |_| None,
        );
        assert!(native.exec_dirs.contains(&PathBuf::from("/usr")));
        assert!(!native.exec_dirs.contains(&PathBuf::from("/app")));
        assert!(
            native.data_dirs.is_empty(),
            "Non-Flatpak host should NOT auto-grant /run/user/1000/doc: {:?}",
            native.data_dirs
        );

        let flatpak_env = landlock_linux::SandboxPathEnv {
            appdir: None,
            flatpak_id: None,
            flatpak_info_exists: true,
            xdg_runtime_dir: Some(PathBuf::from("/run/user/1000")),
            home_dir: Some(PathBuf::from("/home/alice")),
            uid: 1000,
        };
        let flatpak = landlock_linux::build_ro_allowlist(
            &flatpak_env,
            make_existing(&["/usr", "/app", "/run/user/1000/doc"]),
            |_| None,
        );
        assert!(flatpak.exec_dirs.contains(&PathBuf::from("/app")));
        assert_eq!(flatpak.data_dirs, vec![PathBuf::from("/run/user/1000/doc")]);

        let flatpak_fallback_env = landlock_linux::SandboxPathEnv {
            appdir: None,
            flatpak_id: Some("io.github.buguj23.LumaCinema".into()),
            flatpak_info_exists: false,
            xdg_runtime_dir: None,
            home_dir: Some(PathBuf::from("/home/alice")),
            uid: 1042,
        };
        let flatpak_fb = landlock_linux::build_ro_allowlist(
            &flatpak_fallback_env,
            make_existing(&["/usr", "/app", "/run/user/1042/doc"]),
            |_| None,
        );
        assert!(flatpak_fb.exec_dirs.contains(&PathBuf::from("/app")));
        assert_eq!(
            flatpak_fb.data_dirs,
            vec![PathBuf::from("/run/user/1042/doc")]
        );

        let appimage_env = landlock_linux::SandboxPathEnv {
            appdir: Some(PathBuf::from("/tmp/.mount_LumaABC")),
            flatpak_id: None,
            flatpak_info_exists: false,
            xdg_runtime_dir: Some(PathBuf::from("/run/user/1000")),
            home_dir: Some(PathBuf::from("/home/alice")),
            uid: 1000,
        };
        let appimage = landlock_linux::build_ro_allowlist(
            &appimage_env,
            make_existing(&["/usr", "/tmp/.mount_LumaABC", "/var/tmp/real_appdir"]),
            |p| {
                if p == Path::new("/tmp/.mount_LumaABC") {
                    Some(PathBuf::from("/var/tmp/real_appdir"))
                } else {
                    None
                }
            },
        );
        assert!(
            appimage
                .exec_dirs
                .contains(&PathBuf::from("/var/tmp/real_appdir"))
        );
        assert!(
            !appimage
                .exec_dirs
                .contains(&PathBuf::from("/tmp/.mount_LumaABC")),
            "Only canonical target should be added when canonicalize resolves symlink"
        );
        assert!(appimage.data_dirs.is_empty());

        for bad in [
            "/",
            "/home",
            "/root",
            "/home/alice",
            "/home/alice/..",
            "/tmp",
            "/var/tmp",
            "relative/appdir",
        ] {
            let bad_env = landlock_linux::SandboxPathEnv {
                appdir: Some(PathBuf::from(bad)),
                flatpak_id: None,
                flatpak_info_exists: false,
                xdg_runtime_dir: None,
                home_dir: Some(PathBuf::from("/home/alice")),
                uid: 1000,
            };
            let res = landlock_linux::build_ro_allowlist(
                &bad_env,
                make_existing(&[
                    "/usr",
                    "/",
                    "/home",
                    "/root",
                    "/home/alice",
                    "/home/alice/..",
                    "/tmp",
                    "/var/tmp",
                    "relative/appdir",
                ]),
                |_| None,
            );
            assert!(
                !res.exec_dirs.contains(&PathBuf::from(bad)),
                "Broad/traversal/relative APPDIR '{bad}' MUST be rejected!"
            );
        }

        let sym_env = landlock_linux::SandboxPathEnv {
            appdir: Some(PathBuf::from("/tmp/evil_symlink")),
            flatpak_id: None,
            flatpak_info_exists: false,
            xdg_runtime_dir: None,
            home_dir: Some(PathBuf::from("/home/alice")),
            uid: 1000,
        };
        let sym_res = landlock_linux::build_ro_allowlist(
            &sym_env,
            make_existing(&["/usr", "/tmp/evil_symlink", "/home/alice"]),
            |p| {
                if p == Path::new("/tmp/evil_symlink") {
                    Some(PathBuf::from("/home/alice"))
                } else {
                    None
                }
            },
        );
        assert!(
            !sym_res
                .exec_dirs
                .contains(&PathBuf::from("/tmp/evil_symlink"))
        );
        assert!(!sym_res.exec_dirs.contains(&PathBuf::from("/home/alice")));

        let cache_dirs = landlock_linux::collect_gpu_shader_cache_dirs(
            Some(Path::new("/home/alice/.cache")),
            Some(Path::new("/home/alice")),
            make_existing(&[
                "/home/alice/.cache",
                "/home/alice/.cache/mesa_shader_cache",
                "/home/alice/.cache/nvidia",
                "/home/alice/.cache/unrelated_browser_tokens",
            ]),
            |p| Some(p.to_path_buf()),
        );
        assert!(!cache_dirs.contains(&PathBuf::from("/home/alice/.cache")));
        assert!(cache_dirs.contains(&PathBuf::from("/home/alice/.cache/mesa_shader_cache")));
        assert!(cache_dirs.contains(&PathBuf::from("/home/alice/.cache/nvidia")));
    }

    #[cfg(target_os = "linux")]
    #[tokio::test]
    async fn configure_ffmpeg_landlock_caches_static_allowlist_across_repeated_calls() {
        let pid = std::process::id();
        let base = std::env::temp_dir().join(format!("luma_landlock_cache_test_{pid}"));
        let media_a = base.join("media_a");
        let media_b = base.join("media_b");
        let out_a = base.join("out_a");
        let out_b = base.join("out_b");
        let secret_dir = base.join("secret");
        let _ = std::fs::remove_dir_all(&base);
        std::fs::create_dir_all(&media_a).unwrap();
        std::fs::create_dir_all(&media_b).unwrap();
        std::fs::create_dir_all(&out_a).unwrap();
        std::fs::create_dir_all(&out_b).unwrap();
        std::fs::create_dir_all(&secret_dir).unwrap();

        let file_a = media_a.join("a.bin");
        let file_b = media_b.join("b.bin");
        let secret_file = secret_dir.join("secret.key");
        std::fs::write(&file_a, b"MEDIA_A").unwrap();
        std::fs::write(&file_b, b"MEDIA_B").unwrap();
        std::fs::write(&secret_file, b"FORBIDDEN_SECRET").unwrap();

        let rules_a = landlock_linux::prepare_landlock_rules_sync(
            std::slice::from_ref(&file_a),
            std::slice::from_ref(&out_a),
        );
        let rules_b = landlock_linux::prepare_landlock_rules_sync(
            std::slice::from_ref(&file_b),
            std::slice::from_ref(&out_b),
        );
        assert_eq!(
            landlock_linux::static_allowlist_init_count(),
            1,
            "Static Landlock allowlist must be initialized exactly once per process"
        );
        assert!(std::ptr::eq(rules_a.static_paths, rules_b.static_paths));
        assert!(
            rules_a
                .ro_files
                .iter()
                .any(|c| c.to_string_lossy().ends_with("a.bin"))
        );
        assert!(
            !rules_a
                .ro_files
                .iter()
                .any(|c| c.to_string_lossy().ends_with("b.bin"))
        );
        assert!(
            rules_b
                .ro_files
                .iter()
                .any(|c| c.to_string_lossy().ends_with("b.bin"))
        );
        assert!(
            !rules_b
                .ro_files
                .iter()
                .any(|c| c.to_string_lossy().ends_with("a.bin"))
        );
        let canon_out_a = std::fs::canonicalize(&out_a).unwrap();
        let canon_out_b = std::fs::canonicalize(&out_b).unwrap();
        assert!(
            rules_a
                .rw_dirs
                .iter()
                .any(|c| c.to_string_lossy() == canon_out_a.to_string_lossy())
        );
        assert!(
            rules_b
                .rw_dirs
                .iter()
                .any(|c| c.to_string_lossy() == canon_out_b.to_string_lossy())
        );

        for (media, out, expected) in [
            (&file_a, &out_a, b"MEDIA_A".as_slice()),
            (&file_b, &out_b, b"MEDIA_B".as_slice()),
        ] {
            let mut cmd_ok = tokio::process::Command::new("/bin/cat");
            cmd_ok.arg(media);
            configure_ffmpeg_landlock(&mut cmd_ok, &[media.as_path()], &[out.as_path()]).await;
            let res_ok = cmd_ok.output().await.unwrap();
            assert!(res_ok.status.success());
            assert_eq!(res_ok.stdout, expected);

            let out_file = out.join("ok.txt");
            let mut cmd_wr = tokio::process::Command::new("/bin/sh");
            cmd_wr
                .args(["-c", "printf 'W' > \"$1\"", "sh"])
                .arg(&out_file);
            configure_ffmpeg_landlock(&mut cmd_wr, &[media.as_path()], &[out.as_path()]).await;
            let res_wr = cmd_wr.output().await.unwrap();
            assert!(res_wr.status.success());
            assert_eq!(std::fs::read(&out_file).unwrap(), b"W");

            if landlock_status().enforced {
                let mut cmd_deny = tokio::process::Command::new("/bin/cat");
                cmd_deny.arg(&secret_file);
                configure_ffmpeg_landlock(&mut cmd_deny, &[media.as_path()], &[out.as_path()])
                    .await;
                let res_deny = cmd_deny.output().await.unwrap();
                assert!(
                    !res_deny.status.success(),
                    "Landlock MUST block forbidden file after static allowlist caching"
                );
                assert!(res_deny.stdout.is_empty());
            }
        }
        assert_eq!(
            landlock_linux::static_allowlist_init_count(),
            1,
            "Repeated configure_ffmpeg_landlock calls must not re-initialize static allowlist"
        );

        let _ = std::fs::remove_dir_all(&base);
    }
}
