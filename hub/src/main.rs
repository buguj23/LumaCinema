mod api;
mod db;
mod mcp;
mod scanner;
mod vfs;

use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};

fn runtime_dir() -> PathBuf {
    if let Ok(xdg) = std::env::var("XDG_RUNTIME_DIR")
        && !xdg.trim().is_empty()
    {
        return PathBuf::from(xdg);
    }
    #[cfg(unix)]
    {
        let uid = std::fs::metadata("/proc/self")
            .map(|m| {
                use std::os::unix::fs::MetadataExt;
                m.uid()
            })
            .unwrap_or(0);
        let dir = std::env::temp_dir().join(format!("lumacinema-uid-{uid}"));
        let _ = std::fs::create_dir_all(&dir);
        use std::os::unix::fs::PermissionsExt;
        let _ = std::fs::set_permissions(&dir, std::fs::Permissions::from_mode(0o700));
        dir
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

/// Atomically creates `mcp.token` with strict `0600` permissions from creation (zero TOCTOU window!).
fn load_or_create_mcp_token(dir: &Path) -> String {
    if let Ok(env_tok) = std::env::var("LUMA_MCP_TOKEN")
        && !env_tok.trim().is_empty()
    {
        return env_tok.trim().to_string();
    }
    let _ = std::fs::create_dir_all(dir);
    let token_path = dir.join("mcp.token");
    if let Ok(existing) = std::fs::read_to_string(&token_path) {
        let t = existing.trim();
        if t.len() >= 24 {
            return t.to_string();
        }
    }

    let mut bytes = [0u8; 32];
    if let Ok(mut f) = std::fs::File::open("/dev/urandom") {
        use std::io::Read;
        let _ = f.read_exact(&mut bytes);
    } else {
        let ts = chrono::Local::now().timestamp_nanos_opt().unwrap_or(0) as u64;
        for (i, b) in bytes.iter_mut().enumerate() {
            *b = ts.wrapping_mul(6364136223846793005).rotate_left((i * 7) as u32) as u8;
        }
    }
    let token: String = bytes.iter().map(|b| format!("{b:02x}")).collect();

    let tmp_path = dir.join(format!(".mcp.token.tmp.{}", std::process::id()));
    let mut opts = std::fs::OpenOptions::new();
    opts.write(true).create(true).truncate(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        opts.mode(0o600);
    }
    if let Ok(mut file) = opts.open(&tmp_path) {
        if file.write_all(format!("{token}\n").as_bytes()).is_ok() && file.sync_all().is_ok() {
            let _ = std::fs::rename(&tmp_path, &token_path);
        } else {
            let _ = std::fs::remove_file(&tmp_path);
        }
    }
    token
}

async fn wait_for_shutdown_signal() {
    #[cfg(unix)]
    {
        let mut sigterm = tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate())
            .expect("install SIGTERM handler");
        tokio::select! {
            _ = tokio::signal::ctrl_c() => {}
            _ = sigterm.recv() => {}
        }
    }
    #[cfg(not(unix))]
    {
        let _ = tokio::signal::ctrl_c().await;
    }
}

#[tokio::main(flavor = "multi_thread", worker_threads = 2)]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    let args: Vec<String> = std::env::args().collect();
    let stdio_mcp = args.iter().any(|a| a == "--mcp-stdio");

    let ddir = data_dir();
    let db_path = ddir.join("library.db");
    let thumb_dir = ddir.join("thumbs");
    let db = db::LibraryDb::open(&db_path)?;

    // Auto-enrich any previously direct-opened local files missing HD stills / ffprobe badges on startup
    if !stdio_mcp {
        for p in db.list_local_paths_missing_artwork(16) {
            scanner::spawn_single_media_enrichment(db.clone(), PathBuf::from(p), thumb_dir.clone());
        }
    }

    let rdir = runtime_dir();
    let _ = std::fs::create_dir_all(&rdir);
    let hub_sock = rdir.join("lumacinema-hub.sock");
    let verify_sock = rdir.join("lumacinema-verify.sock");

    let init_ro = db
        .get_all_settings()
        .get("mcp_read_only")
        .is_some_and(|v| v == "true" || v == "1");
    let mcp_read_only = Arc::new(AtomicBool::new(init_ro));

    if stdio_mcp {
        mcp::run_mcp_stdio(db, verify_sock, thumb_dir, mcp_read_only).await?;
        return Ok(());
    }

    let token = load_or_create_mcp_token(&ddir);
    let token_path = ddir.join("mcp.token");
    let mcp_port = std::env::var("LUMA_MCP_PORT").unwrap_or_else(|_| "47800".into());
    let mcp_bind = format!("127.0.0.1:{mcp_port}");

    let db_mcp = db.clone();
    let td_mcp = thumb_dir.clone();
    let tok_mcp = token.clone();
    let ro_mcp = mcp_read_only.clone();
    let bind_mcp = mcp_bind.clone();
    tokio::spawn(async move {
        if let Err(e) = mcp::run_mcp_http_server(&bind_mcp, db_mcp, verify_sock, td_mcp, tok_mcp, ro_mcp).await {
            eprintln!("[luma-hub] Warning: MCP HTTP server unavailable on {bind_mcp}: {e}");
        }
    });

    let mcp_ctx = api::McpRuntimeInfo {
        endpoint: format!("http://{mcp_bind}/mcp"),
        token_path: token_path.to_string_lossy().to_string(),
        token,
        read_only: mcp_read_only.clone(),
    };
    let _ = mcp_read_only.load(Ordering::Relaxed);

    tokio::select! {
        res = api::run_unix_rpc_server(hub_sock.clone(), db, thumb_dir, mcp_ctx) => {
            if let Err(e) = res {
                eprintln!("[luma-hub] Fatal Unix RPC error: {e}");
                return Err(e.into());
            }
        }
        _ = wait_for_shutdown_signal() => {
            eprintln!("[luma-hub] Received shutdown signal (SIGINT/SIGTERM), cleaning up socket...");
        }
    }

    let _ = std::fs::remove_file(&hub_sock);
    Ok(())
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
        let tok = load_or_create_mcp_token(&dir);
        assert_eq!(tok.len(), 64);
        let meta = std::fs::metadata(dir.join("mcp.token")).unwrap();
        assert_eq!(meta.permissions().mode() & 0o777, 0o600);
        let _ = std::fs::remove_dir_all(&dir);
    }
}
