mod api;
mod config;
mod db;
mod keyring;
mod media_io;
mod providers;
mod sandbox;
mod scanner;
mod vfs;

use std::path::{Path, PathBuf};

fn runtime_dir() -> PathBuf {
    if let Ok(xdg) = std::env::var("XDG_RUNTIME_DIR")
        && !xdg.trim().is_empty()
    {
        return PathBuf::from(xdg);
    }
    #[cfg(unix)]
    {
        use std::os::unix::fs::{MetadataExt, PermissionsExt};
        let uid = std::fs::metadata("/proc/self")
            .map(|m| m.uid())
            .unwrap_or(0);
        let dir = std::env::temp_dir().join(format!("lumacinema-uid-{uid}"));
        let safe_existing = match std::fs::symlink_metadata(&dir) {
            Ok(meta) => !meta.file_type().is_symlink() && meta.is_dir() && meta.uid() == uid,
            Err(_) => {
                std::fs::create_dir(&dir).is_ok()
                    && std::fs::symlink_metadata(&dir)
                        .map(|m| !m.file_type().is_symlink() && m.is_dir() && m.uid() == uid)
                        .unwrap_or(false)
            }
        };
        if safe_existing {
            let _ = std::fs::set_permissions(&dir, std::fs::Permissions::from_mode(0o700));
            return dir;
        }
        // Fallback to private directory inside user data dir if /tmp path was hijacked or symlinked
        let fallback = data_dir().join("run");
        let _ = std::fs::create_dir_all(&fallback);
        let _ = std::fs::set_permissions(&fallback, std::fs::Permissions::from_mode(0o700));
        fallback
    }
    #[cfg(not(unix))]
    {
        std::env::temp_dir()
    }
}

fn data_dir() -> PathBuf {
    if let Ok(xdg) = std::env::var("XDG_DATA_HOME")
        && !xdg.trim().is_empty()
    {
        return PathBuf::from(xdg).join("lumacinema");
    }
    std::env::var("HOME")
        .map(|h| PathBuf::from(h).join(".local/share/lumacinema"))
        .unwrap_or_else(|_| PathBuf::from(".lumacinema"))
}

async fn wait_for_shutdown_signal() {
    #[cfg(unix)]
    {
        match tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate()) {
            Ok(mut sigterm) => {
                tokio::select! {
                    _ = tokio::signal::ctrl_c() => {}
                    _ = sigterm.recv() => {}
                }
            }
            Err(e) => {
                eprintln!("[luma-hub] Warning: failed to install SIGTERM handler: {e}");
                let _ = tokio::signal::ctrl_c().await;
            }
        }
    }
    #[cfg(not(unix))]
    {
        let _ = tokio::signal::ctrl_c().await;
    }
}

#[cfg(target_env = "gnu")]
fn configure_glibc_allocator() {
    // Match player/src/main.cpp baseline: cap glibc malloc arenas before spawning Tokio
    // worker threads and return >=256 KiB allocations directly to the OS via mmap.
    // SAFETY: glibc's mallopt is safe to invoke at startup prior to spawning worker threads.
    unsafe {
        let _ = libc::mallopt(libc::M_ARENA_MAX, 4);
        let _ = libc::mallopt(libc::M_MMAP_THRESHOLD, 256 * 1024);
    }
}

#[cfg(not(target_env = "gnu"))]
fn configure_glibc_allocator() {}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    configure_glibc_allocator();

    let workers = std::thread::available_parallelism()
        .map(|n| n.get().clamp(2, 4))
        .unwrap_or(4);
    let rt = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(workers)
        .enable_all()
        .build()?;
    rt.block_on(async_main())
}

async fn async_main() -> Result<(), Box<dyn std::error::Error>> {
    sandbox::raise_nofile_limit();

    let ddir = data_dir();
    let db_path = ddir.join("library.db");
    let thumb_dir = ddir.join("thumbs");
    let db = db::LibraryDb::open(&db_path)?;

    let rdir = runtime_dir();
    let _ = std::fs::create_dir_all(&rdir);
    let hub_sock = resolve_hub_socket_path(&rdir);
    if let Some(parent) = hub_sock.parent() {
        let _ = std::fs::create_dir_all(parent);
    }

    #[cfg(target_os = "linux")]
    {
        let st = sandbox::landlock_status();
        if st.enforced {
            eprintln!(
                "[luma-hub] Landlock LSM ABI v{} ENFORCED for FFmpeg/ffprobe (fs=restricted, tcp_net={}, ipc_scope={})",
                st.abi,
                if st.net_blocked {
                    "blocked"
                } else {
                    "unrestricted"
                },
                if st.scoped {
                    "isolated"
                } else {
                    "unrestricted"
                },
            );
        } else if st.abi >= 1 {
            eprintln!(
                "[luma-hub] WARNING: Landlock LSM ABI v{} NOT enforced ({}); FFmpeg/ffprobe child sandboxing degraded!",
                st.abi, st.reason
            );
        }
    }

    let db_shutdown = db.clone();
    let (rpc_ready_tx, rpc_ready_rx) = tokio::sync::oneshot::channel();
    let post_bind_enrichment = api::spawn_post_bind_enrichment(
        rpc_ready_rx,
        api::STARTUP_ENRICHMENT_DELAY,
        db.clone(),
        thumb_dir.clone(),
    );
    let rpc_res = tokio::select! {
        res = api::run_unix_rpc_server_with_ready(
            hub_sock.clone(),
            db,
            thumb_dir,
            Some(rpc_ready_tx),
        ) => Some(res),
        _ = wait_for_shutdown_signal() => {
            eprintln!("[luma-hub] Received shutdown signal (SIGINT/SIGTERM), checkpointing WAL & cleaning up socket...");
            None
        }
    };
    post_bind_enrichment.abort();
    if let Some(Err(e)) = rpc_res {
        eprintln!("[luma-hub] Fatal Unix RPC error: {e}");
        return Err(e.into());
    }

    sandbox::sd_notify_stopping();
    let _ = db_shutdown.checkpoint_wal();
    let _ = std::fs::remove_file(&hub_sock);
    Ok(())
}

fn resolve_hub_socket_path_from(runtime_dir: &Path, custom_env: Option<&str>) -> PathBuf {
    if let Some(raw) = custom_env {
        let trimmed = raw.trim();
        if !trimmed.is_empty() {
            return PathBuf::from(trimmed);
        }
    }
    runtime_dir.join("lumacinema-hub.sock")
}

fn resolve_hub_socket_path(runtime_dir: &Path) -> PathBuf {
    let custom = std::env::var("LUMA_HUB_SOCKET").ok();
    resolve_hub_socket_path_from(runtime_dir, custom.as_deref())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn hub_socket_path_honors_luma_hub_socket_override() {
        let rdir = Path::new("/run/user/1000");
        assert_eq!(
            resolve_hub_socket_path_from(rdir, None),
            PathBuf::from("/run/user/1000/lumacinema-hub.sock")
        );
        assert_eq!(
            resolve_hub_socket_path_from(rdir, Some("  ")),
            PathBuf::from("/run/user/1000/lumacinema-hub.sock")
        );
        assert_eq!(
            resolve_hub_socket_path_from(rdir, Some("/tmp/custom-luma/hub.sock")),
            PathBuf::from("/tmp/custom-luma/hub.sock")
        );
    }
}
