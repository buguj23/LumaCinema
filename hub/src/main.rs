mod api;
mod config;
mod db;
mod keyring;
mod mcp;
mod media_io;
mod providers;
mod sandbox;
mod scanner;
mod vfs;

use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::AtomicBool;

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

/// Atomically creates `mcp.token` with strict `0600` permissions using OS CSPRNG (`getrandom`).
/// Also repairs permissions on any pre-existing `mcp.token` file.
fn load_or_create_mcp_token(dir: &Path) -> Result<String, std::io::Error> {
    if let Ok(env_tok) = std::env::var("LUMA_MCP_TOKEN")
        && !env_tok.trim().is_empty()
    {
        return Ok(env_tok.trim().to_string());
    }
    std::fs::create_dir_all(dir)?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let _ = std::fs::set_permissions(dir, std::fs::Permissions::from_mode(0o700));
    }
    let token_path = dir.join("mcp.token");
    if let Ok(existing) = std::fs::read_to_string(&token_path) {
        let t = existing.trim();
        if t.len() >= 24 {
            #[cfg(unix)]
            {
                use std::os::unix::fs::PermissionsExt;
                let _ =
                    std::fs::set_permissions(&token_path, std::fs::Permissions::from_mode(0o600));
            }
            return Ok(t.to_string());
        }
    }

    let mut bytes = [0u8; 32];
    getrandom::fill(&mut bytes).map_err(|e| {
        std::io::Error::other(format!("OS CSPRNG failure generating MCP token: {e}"))
    })?;
    let token: String = bytes.iter().map(|b| format!("{b:02x}")).collect();

    let tmp_path = dir.join(format!(".mcp.token.tmp.{}", std::process::id()));
    let mut opts = std::fs::OpenOptions::new();
    opts.write(true).create(true).truncate(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        opts.mode(0o600);
    }
    let write_res = opts.open(&tmp_path).and_then(|mut file| {
        file.write_all(format!("{token}\n").as_bytes())?;
        file.sync_all()?;
        std::fs::rename(&tmp_path, &token_path)
    });
    if let Err(e) = write_res {
        let _ = std::fs::remove_file(&tmp_path);
        eprintln!(
            "[luma-hub] Warning: failed to persist MCP token to {}: {e}",
            token_path.display()
        );
    }
    Ok(token)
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

    let args: Vec<String> = std::env::args().collect();
    let stdio_mcp = args.iter().any(|a| a == "--mcp-stdio");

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
    let verify_sock = rdir.join("lumacinema-verify.sock");

    #[cfg(target_os = "linux")]
    if !stdio_mcp {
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

    let init_ro = db
        .get_all_settings()
        .get("mcp_read_only")
        .is_some_and(|v| v == "true" || v == "1");
    let mcp_read_only = Arc::new(AtomicBool::new(init_ro));

    if stdio_mcp {
        mcp::run_mcp_stdio(db, verify_sock, thumb_dir, mcp_read_only).await?;
        return Ok(());
    }

    let token = load_or_create_mcp_token(&ddir)?;
    let token_path = ddir.join("mcp.token");
    let mcp_port = std::env::var("LUMA_MCP_PORT").unwrap_or_else(|_| "47800".into());
    let mcp_bind = format!("127.0.0.1:{mcp_port}");

    // Pre-bind MCP TcpListener so ephemeral port (`LUMA_MCP_PORT=0`) reports the actual assigned port
    let (mcp_endpoint, mcp_listener) = match tokio::net::TcpListener::bind(&mcp_bind).await {
        Ok(listener) => {
            let actual = listener
                .local_addr()
                .map(|a| format!("http://{a}/mcp"))
                .unwrap_or_else(|_| format!("http://{mcp_bind}/mcp"));
            (actual, Some(listener))
        }
        Err(e) => {
            eprintln!("[luma-hub] Warning: MCP HTTP server unavailable on {mcp_bind}: {e}");
            (String::new(), None)
        }
    };

    if let Some(listener) = mcp_listener {
        let db_mcp = db.clone();
        let td_mcp = thumb_dir.clone();
        let tok_mcp = token.clone();
        let ro_mcp = mcp_read_only.clone();
        let ep_mcp = mcp_endpoint.clone();
        tokio::spawn(async move {
            if let Err(e) = mcp::serve_mcp_http_listener(
                listener,
                &ep_mcp,
                db_mcp,
                verify_sock,
                td_mcp,
                tok_mcp,
                ro_mcp,
            )
            .await
            {
                eprintln!("[luma-hub] Warning: MCP HTTP server stopped: {e}");
            }
        });
    }

    let mcp_ctx = api::McpRuntimeInfo {
        endpoint: mcp_endpoint,
        token_path: token_path.to_string_lossy().to_string(),
        token,
        read_only: mcp_read_only,
    };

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
            mcp_ctx,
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

    #[cfg(unix)]
    #[test]
    fn mcp_token_created_atomically_with_0600_perms() {
        use std::os::unix::fs::PermissionsExt;
        let dir = std::env::temp_dir().join(format!("luma_tok_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        let tok = load_or_create_mcp_token(&dir).unwrap();
        assert_eq!(tok.len(), 64);
        let meta = std::fs::metadata(dir.join("mcp.token")).unwrap();
        assert_eq!(meta.permissions().mode() & 0o777, 0o600);
        // Existing token with loose permissions is tightened back to 0600
        std::fs::set_permissions(
            dir.join("mcp.token"),
            std::fs::Permissions::from_mode(0o644),
        )
        .unwrap();
        let tok2 = load_or_create_mcp_token(&dir).unwrap();
        assert_eq!(tok, tok2);
        let meta2 = std::fs::metadata(dir.join("mcp.token")).unwrap();
        assert_eq!(meta2.permissions().mode() & 0o777, 0o600);
        let _ = std::fs::remove_dir_all(&dir);
    }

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
