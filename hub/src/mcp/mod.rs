use crate::db::LibraryDb;
use crate::scanner;
use serde_json::{Value, json};
use std::path::PathBuf;
use std::time::Duration;
use tokio::io::{AsyncBufReadExt, AsyncReadExt, AsyncWriteExt, BufReader};
use tokio::net::{TcpListener, TcpStream, UnixStream};

pub async fn run_mcp_http_server(
    bind_addr: &str,
    db: LibraryDb,
    verify_sock: PathBuf,
    thumb_dir: PathBuf,
    auth_token: String,
) -> std::io::Result<()> {
    let listener = TcpListener::bind(bind_addr).await?;
    eprintln!(
        "[luma-hub] Secure MCP Streamable HTTP listening on http://{}/mcp (Bearer token required)",
        bind_addr
    );

    loop {
        let (stream, _) = listener.accept().await?;
        let db_c = db.clone();
        let vs_c = verify_sock.clone();
        let td_c = thumb_dir.clone();
        let tok_c = auth_token.clone();
        tokio::spawn(async move {
            let _ = handle_http_conn(stream, db_c, vs_c, td_c, tok_c).await;
        });
    }
}

async fn write_http(stream: &mut TcpStream, status: &str, body: &str) -> std::io::Result<()> {
    let resp = format!(
        "HTTP/1.1 {}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n{}",
        status,
        body.len(),
        body
    );
    stream.write_all(resp.as_bytes()).await?;
    stream.flush().await
}

async fn handle_http_conn(
    stream: TcpStream,
    db: LibraryDb,
    verify_sock: PathBuf,
    thumb_dir: PathBuf,
    auth_token: String,
) -> std::io::Result<()> {
    let mut reader = BufReader::new(stream);
    let mut req_line = String::new();
    if tokio::time::timeout(Duration::from_secs(5), reader.read_line(&mut req_line))
        .await
        .ok()
        .and_then(|r| r.ok())
        .unwrap_or(0)
        == 0
    {
        return Ok(());
    }

    let parts: Vec<&str> = req_line.trim().split_whitespace().collect();
    if parts.len() < 2 {
        return write_http(reader.get_mut(), "400 Bad Request", r#"{"error":"Malformed request line"}"#).await;
    }
    let http_method = parts[0];
    let http_path = parts[1];

    let mut content_len = 0usize;
    let mut host_hdr = String::new();
    let mut origin_hdr = String::new();
    let mut content_type = String::new();
    let mut auth_hdr = String::new();

    for _ in 0..64 {
        let mut hline = String::new();
        let n = tokio::time::timeout(Duration::from_secs(5), reader.read_line(&mut hline))
            .await
            .ok()
            .and_then(|r| r.ok())
            .unwrap_or(0);
        if n == 0 || hline == "\r\n" || hline == "\n" {
            break;
        }
        if let Some((k, v)) = hline.split_once(':') {
            let kl = k.trim().to_ascii_lowercase();
            let val = v.trim().to_string();
            match kl.as_str() {
                "content-length" => content_len = val.parse().unwrap_or(0),
                "host" => host_hdr = val,
                "origin" => origin_hdr = val,
                "content-type" => content_type = val,
                "authorization" => auth_hdr = val,
                _ => {}
            }
        }
    }

    // Strict CSRF, DNS rebinding, and Bearer Token authentication enforcement
    if http_method != "POST" || http_path != "/mcp" {
        return write_http(reader.get_mut(), "405 Method Not Allowed", r#"{"error":"Only POST /mcp is accepted"}"#).await;
    }
    let valid_host = host_hdr.starts_with("127.0.0.1") || host_hdr.starts_with("localhost") || host_hdr.starts_with("[::1]");
    if !valid_host {
        return write_http(reader.get_mut(), "403 Forbidden", r#"{"error":"Invalid Host header"}"#).await;
    }
    if !origin_hdr.is_empty() {
        return write_http(reader.get_mut(), "403 Forbidden", r#"{"error":"Cross-origin browser requests are blocked"}"#).await;
    }
    if !content_type.to_ascii_lowercase().starts_with("application/json") {
        return write_http(reader.get_mut(), "415 Unsupported Media Type", r#"{"error":"Content-Type must be application/json"}"#).await;
    }
    let expected_auth = format!("Bearer {}", auth_token);
    if auth_hdr != expected_auth {
        return write_http(reader.get_mut(), "401 Unauthorized", r#"{"error":"Missing or invalid Bearer token"}"#).await;
    }
    if content_len > 1024 * 1024 {
        return write_http(reader.get_mut(), "413 Payload Too Large", r#"{"error":"Body too large"}"#).await;
    }

    let mut body = vec![0u8; content_len];
    if !body.is_empty() {
        tokio::time::timeout(Duration::from_secs(5), reader.read_exact(&mut body))
            .await
            .map_err(|_| std::io::Error::new(std::io::ErrorKind::TimedOut, "Body timeout"))??;
    }

    let req: Value = match serde_json::from_slice(&body) {
        Ok(v) => v,
        Err(_) => {
            return write_http(
                reader.get_mut(),
                "400 Bad Request",
                r#"{"jsonrpc":"2.0","id":null,"error":{"code":-32700,"message":"Invalid JSON"}}"#,
            )
            .await;
        }
    };

    // MCP notifications (no "id") MUST return 202 Accepted with empty body per MCP 2025-03-26 spec
    if req.get("id").is_none() {
        let resp = "HTTP/1.1 202 Accepted\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        reader.get_mut().write_all(resp.as_bytes()).await?;
        reader.get_mut().flush().await?;
        return Ok(());
    }

    let resp = handle_mcp_jsonrpc(&req, &db, &verify_sock, &thumb_dir).await;
    let payload = serde_json::to_string(&resp).unwrap_or_else(|_| "{}".into());
    write_http(reader.get_mut(), "200 OK", &payload).await
}

pub async fn run_mcp_stdio(db: LibraryDb, verify_sock: PathBuf, thumb_dir: PathBuf) -> std::io::Result<()> {
    let stdin = tokio::io::stdin();
    let mut stdout = tokio::io::stdout();
    let mut reader = BufReader::new(stdin);
    let mut line = String::new();

    while reader.read_line(&mut line).await? > 0 {
        let trimmed = line.trim();
        if !trimmed.is_empty() {
            if let Ok(req) = serde_json::from_str::<Value>(trimmed) {
                // Per JSON-RPC 2.0 / MCP stdio spec: notifications (no id) MUST NOT emit a response!
                if req.get("id").is_some() {
                    let resp = handle_mcp_jsonrpc(&req, &db, &verify_sock, &thumb_dir).await;
                    let mut out = serde_json::to_string(&resp).unwrap_or_else(|_| "{}".into());
                    out.push('\n');
                    stdout.write_all(out.as_bytes()).await?;
                    stdout.flush().await?;
                }
            }
        }
        line.clear();
    }
    Ok(())
}

async fn call_player_verify(sock_path: &PathBuf, method: &str, params: Value) -> (Value, bool) {
    let connect_res = tokio::time::timeout(Duration::from_secs(3), UnixStream::connect(sock_path)).await;
    let mut stream = match connect_res {
        Ok(Ok(s)) => s,
        Ok(Err(e)) => {
            return (json!({ "ok": false, "error": format!("luma-cinema verify server offline ({}): {}", sock_path.display(), e) }), true);
        }
        Err(_) => return (json!({ "ok": false, "error": "Timeout connecting to luma-cinema verify server" }), true),
    };

    let req = json!({
        "jsonrpc": "2.0",
        "id": 1,
        "method": method,
        "params": params
    });
    let mut line = serde_json::to_string(&req).unwrap();
    line.push('\n');
    if stream.write_all(line.as_bytes()).await.is_err() {
        return (json!({ "ok": false, "error": "Failed writing to player verify socket" }), true);
    }
    let _ = stream.flush().await;

    let mut reader = BufReader::new(stream);
    let mut resp_line = String::new();
    match tokio::time::timeout(Duration::from_secs(5), reader.read_line(&mut resp_line)).await {
        Ok(Ok(n)) if n > 0 => {
            if let Ok(v) = serde_json::from_str::<Value>(&resp_line) {
                if let Some(res) = v.get("result") {
                    let is_err = res.get("ok").and_then(Value::as_bool) == Some(false);
                    return (res.clone(), is_err);
                }
                if let Some(err) = v.get("error") {
                    return (err.clone(), true);
                }
            }
            (json!({ "ok": false, "error": "Invalid JSON response from player" }), true)
        }
        _ => (json!({ "ok": false, "error": "Timed out waiting for player verify response" }), true),
    }
}

async fn handle_mcp_jsonrpc(req: &Value, db: &LibraryDb, verify_sock: &PathBuf, thumb_dir: &PathBuf) -> Value {
    let id = req.get("id").cloned().unwrap_or(Value::Null);
    let method = req.get("method").and_then(Value::as_str).unwrap_or("");
    let params = req.get("params").cloned().unwrap_or_else(|| json!({}));

    match method {
        "initialize" => json!({
            "jsonrpc": "2.0",
            "id": id,
            "result": {
                "protocolVersion": "2025-03-26",
                "serverInfo": { "name": "luma-cinema-mcp", "version": env!("CARGO_PKG_VERSION") },
                "capabilities": { "tools": {} }
            }
        }),
        "ping" => json!({ "jsonrpc": "2.0", "id": id, "result": {} }),
        "tools/list" => json!({
            "jsonrpc": "2.0",
            "id": id,
            "result": {
                "tools": [
                    {
                        "name": "search_library",
                        "description": "Search indexed movies, shows, 4K/HDR/DV items in LumaCinema library using FTS5",
                        "inputSchema": { "type": "object", "properties": { "query": { "type": "string" } } }
                    },
                    {
                        "name": "scan_folder",
                        "description": "Scan a local media folder into SQLite WAL/FTS5 library (batched + ghost cleanup)",
                        "inputSchema": { "type": "object", "required": ["path"], "properties": { "path": { "type": "string" } } }
                    },
                    {
                        "name": "player_control",
                        "description": "Control LumaCinema playback, MyPlayerGO HDR tone looks, A/B split, or UI routes",
                        "inputSchema": { "type": "object", "required": ["action"], "properties": { "action": { "type": "string" } } }
                    },
                    {
                        "name": "capture_composited_frame",
                        "description": "Capture live composited frame into sandboxed output filename (requires --enable-verify)",
                        "inputSchema": { "type": "object", "properties": { "filename": { "type": "string" } } }
                    },
                    {
                        "name": "dump_frame_timings",
                        "description": "Dump 300-frame timing histogram, dropped frames, FPS, and Vulkan VRAM budget",
                        "inputSchema": { "type": "object", "properties": {} }
                    },
                    {
                        "name": "inspect_color_pipeline",
                        "description": "Inspect Wayland HDR color pipeline, tone mode, A/B split, hwdec route, and MediaInfo",
                        "inputSchema": { "type": "object", "properties": {} }
                    }
                ]
            }
        }),
        "tools/call" => {
            let name = params.get("name").and_then(Value::as_str).unwrap_or("");
            let args = params.get("arguments").cloned().unwrap_or_else(|| json!({}));

            let (tool_out, is_error) = match name {
                "search_library" => {
                    let q = args.get("query").and_then(Value::as_str).map(str::to_string);
                    let db_c = db.clone();
                    let items = tokio::task::spawn_blocking(move || {
                        db_c.list_media(q.as_deref(), None, None, 200, 0).unwrap_or_default()
                    })
                    .await
                    .unwrap_or_default();
                    (json!({ "items": items }), false)
                }
                "scan_folder" => {
                    let p = PathBuf::from(args.get("path").and_then(Value::as_str).unwrap_or(""));
                    let db_c = db.clone();
                    let td = thumb_dir.clone();
                    let (indexed, pruned, total) = tokio::task::spawn_blocking(move || {
                        let (i, pr) = scanner::scan_directory(&db_c, &p, &td);
                        (i, pr, db_c.item_count())
                    })
                    .await
                    .unwrap_or((0, 0, 0));
                    (json!({ "indexed": indexed, "pruned": pruned, "total": total }), false)
                }
                "player_control" => call_player_verify(verify_sock, "player_command", args).await,
                "capture_composited_frame" => call_player_verify(verify_sock, "capture_composited_frame", args).await,
                "dump_frame_timings" => call_player_verify(verify_sock, "dump_frame_timings", args).await,
                "inspect_color_pipeline" => call_player_verify(verify_sock, "inspect_color_pipeline", args).await,
                _ => (json!({ "ok": false, "error": format!("Unknown tool: {}", name) }), true),
            };

            json!({
                "jsonrpc": "2.0",
                "id": id,
                "result": {
                    "isError": is_error,
                    "content": [{
                        "type": "text",
                        "text": serde_json::to_string_pretty(&tool_out).unwrap_or_default()
                    }]
                }
            })
        }
        _ => json!({
            "jsonrpc": "2.0",
            "id": id,
            "error": { "code": -32601, "message": format!("Method not found: {}", method) }
        }),
    }
}
