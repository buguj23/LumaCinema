mod api;
mod db;
mod mcp;
mod scanner;
mod vfs;

use std::path::{Path, PathBuf};

fn runtime_dir() -> PathBuf {
    std::env::var("XDG_RUNTIME_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|_| std::env::temp_dir())
}

fn data_dir() -> PathBuf {
    if let Ok(xdg) = std::env::var("XDG_DATA_HOME") {
        if !xdg.trim().is_empty() {
            return PathBuf::from(xdg).join("lumacinema");
        }
    }
    std::env::var("HOME")
        .map(|h| PathBuf::from(h).join(".local/share/lumacinema"))
        .unwrap_or_else(|_| PathBuf::from(".lumacinema"))
}

fn load_or_create_mcp_token(dir: &Path) -> String {
    if let Ok(env_tok) = std::env::var("LUMA_MCP_TOKEN") {
        if !env_tok.trim().is_empty() {
            return env_tok.trim().to_string();
        }
    }
    let _ = std::fs::create_dir_all(dir);
    let token_path = dir.join("mcp.token");
    if let Ok(existing) = std::fs::read_to_string(&token_path) {
        let t = existing.trim();
        if t.len() >= 24 {
            return t.to_string();
        }
    }

    // Generate cryptographic random 256-bit hex token from /dev/urandom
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
    let token: String = bytes.iter().map(|b| format!("{:02x}", b)).collect();
    if std::fs::write(&token_path, format!("{}\n", token)).is_ok() {
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let _ = std::fs::set_permissions(&token_path, std::fs::Permissions::from_mode(0o600));
        }
    }
    token
}

#[tokio::main]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    let args: Vec<String> = std::env::args().collect();
    let stdio_mcp = args.iter().any(|a| a == "--mcp-stdio");

    let ddir = data_dir();
    let db_path = ddir.join("library.db");
    let thumb_dir = ddir.join("thumbs");
    let db = db::LibraryDb::open(&db_path)?;

    let rdir = runtime_dir();
    let _ = std::fs::create_dir_all(&rdir);
    let hub_sock = rdir.join("lumacinema-hub.sock");
    let verify_sock = rdir.join("lumacinema-verify.sock");

    if stdio_mcp {
        mcp::run_mcp_stdio(db, verify_sock, thumb_dir).await?;
        return Ok(());
    }

    let token = load_or_create_mcp_token(&ddir);
    let mcp_port = std::env::var("LUMA_MCP_PORT").unwrap_or_else(|_| "47800".into());
    let mcp_bind = format!("127.0.0.1:{}", mcp_port);

    // Spawn MCP HTTP server independently so a busy MCP port NEVER kills the core Unix RPC server!
    let db_mcp = db.clone();
    let td_mcp = thumb_dir.clone();
    tokio::spawn(async move {
        if let Err(e) = mcp::run_mcp_http_server(&mcp_bind, db_mcp, verify_sock, td_mcp, token).await {
            eprintln!("[luma-hub] Warning: MCP HTTP server unavailable on {}: {}", mcp_bind, e);
        }
    });

    tokio::select! {
        res = api::run_unix_rpc_server(hub_sock.clone(), db, thumb_dir) => {
            if let Err(e) = res {
                eprintln!("[luma-hub] Fatal Unix RPC error: {}", e);
                return Err(e.into());
            }
        }
        _ = tokio::signal::ctrl_c() => {
            eprintln!("[luma-hub] Shutting down cleanly...");
        }
    }

    let _ = std::fs::remove_file(&hub_sock);
    Ok(())
}
