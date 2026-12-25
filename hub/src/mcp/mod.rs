use crate::db::LibraryDb;
use crate::scanner;
use serde_json::{Value, json};
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;
use subtle::{Choice, ConstantTimeEq};
use tokio::io::{AsyncBufRead, AsyncBufReadExt, AsyncReadExt, AsyncWriteExt, BufReader};
use tokio::net::{TcpListener, TcpStream, UnixStream};
use tokio::sync::Semaphore;

const MAX_HEADER_LINE_BYTES: usize = 8192;
const MAX_HEADERS: usize = 64;
const MAX_BODY_BYTES: usize = 1024 * 1024;
const MAX_CONCURRENT_MCP_CONNS: usize = 64;
const MCP_PROTOCOL_LATEST: &str = "2025-06-18";

pub async fn serve_mcp_http_listener(
    listener: TcpListener,
    endpoint_display: &str,
    db: LibraryDb,
    verify_sock: PathBuf,
    thumb_dir: PathBuf,
    auth_token: String,
    read_only: Arc<AtomicBool>,
) -> std::io::Result<()> {
    eprintln!(
        "[luma-hub] Secure MCP Streamable HTTP listening on {endpoint_display} (Bearer token required)"
    );
    let conn_sem = Arc::new(Semaphore::new(MAX_CONCURRENT_MCP_CONNS));

    loop {
        let (stream, _) = match listener.accept().await {
            Ok(pair) => pair,
            Err(e) => {
                eprintln!("[luma-hub] Transient MCP accept error: {e}");
                tokio::time::sleep(Duration::from_millis(50)).await;
                continue;
            }
        };
        let Ok(permit) = conn_sem.clone().try_acquire_owned() else {
            let mut s = stream;
            let _ = write_http_with_headers(
                &mut s,
                "503 Service Unavailable",
                "",
                r#"{"error":"Too many concurrent MCP connections"}"#,
            )
            .await;
            continue;
        };
        let db_c = db.clone();
        let vs_c = verify_sock.clone();
        let td_c = thumb_dir.clone();
        let tok_c = auth_token.clone();
        let ro_c = read_only.clone();
        tokio::spawn(async move {
            let _permit = permit;
            let _ = handle_http_conn(stream, db_c, vs_c, td_c, tok_c, ro_c).await;
        });
    }
}

/// Strictly validates Host header against loopback hostnames only (prevents DNS Rebinding!).
/// Accepts `localhost`, `127.0.0.1`, `[::1]` with an optional `:port` (1..=65535).
/// Rejects `localhost.attacker.com`, `127.0.0.1.nip.io`, or malformed ports.
pub fn is_valid_loopback_host(raw: &str) -> bool {
    let host = raw.trim().to_ascii_lowercase();
    if host.is_empty() {
        return false;
    }
    if let Some(rest) = host.strip_prefix("[::1]") {
        if rest.is_empty() {
            return true;
        }
        return rest
            .strip_prefix(':')
            .and_then(|p| p.parse::<u16>().ok())
            .is_some_and(|p| p > 0);
    }
    let (name, port_opt) = match host.split_once(':') {
        Some((n, p)) => (n, Some(p)),
        None => (host.as_str(), None),
    };
    if name != "127.0.0.1" && name != "localhost" {
        return false;
    }
    match port_opt {
        None => true,
        Some(p) => p.parse::<u16>().ok().is_some_and(|n| n > 0),
    }
}

/// Length- and byte-constant-time comparison (avoids early return on length mismatch).
fn constant_time_auth_eq(actual: &str, expected: &str) -> bool {
    let a = actual.as_bytes();
    let b = expected.as_bytes();
    let mut eq: Choice = (a.len() as u64).ct_eq(&(b.len() as u64));
    for (i, &eb) in b.iter().enumerate() {
        let ab = a.get(i).copied().unwrap_or(0);
        eq &= ab.ct_eq(&eb);
    }
    bool::from(eq)
}

async fn read_bounded_line<R: AsyncBufRead + Unpin>(
    reader: &mut R,
    max_len: usize,
    timeout_opt: Option<Duration>,
) -> Result<Option<String>, &'static str> {
    let mut buf = Vec::with_capacity(256);
    let fut = async {
        loop {
            let available = reader.fill_buf().await.map_err(|_| "io")?;
            if available.is_empty() {
                return Ok(if buf.is_empty() { None } else { Some(buf) });
            }
            if let Some(pos) = available.iter().position(|&b| b == b'\n') {
                let take_len = pos + 1;
                if buf.len() + take_len > max_len {
                    return Err("line_too_long");
                }
                buf.extend_from_slice(&available[..take_len]);
                reader.consume(take_len);
                return Ok(Some(buf));
            }
            let avail_len = available.len();
            if buf.len() + avail_len > max_len {
                return Err("line_too_long");
            }
            buf.extend_from_slice(available);
            reader.consume(avail_len);
        }
    };
    let res = match timeout_opt {
        Some(dur) => match tokio::time::timeout(dur, fut).await {
            Ok(inner) => inner,
            Err(_) => Err("timeout"),
        },
        None => fut.await,
    };
    match res {
        Ok(Some(bytes)) => String::from_utf8(bytes).map(Some).map_err(|_| "utf8"),
        Ok(None) => Ok(None),
        Err(e) => Err(e),
    }
}

async fn read_chunked_body<R: AsyncBufRead + Unpin>(
    reader: &mut R,
    max_bytes: usize,
) -> Result<Vec<u8>, &'static str> {
    let mut out = Vec::new();
    let timeout = Some(Duration::from_secs(5));
    loop {
        let Some(size_line) = read_bounded_line(reader, 256, timeout).await? else {
            return Err("unexpected_eof");
        };
        let size_hex = size_line.split(';').next().unwrap_or("").trim();
        // RFC 9112 §7.1: chunk-size = 1*HEXDIG (reject '+' sign prefix or empty size)
        if size_hex.is_empty() || !size_hex.bytes().all(|b| b.is_ascii_hexdigit()) {
            return Err("bad_chunk_size");
        }
        let chunk_size = usize::from_str_radix(size_hex, 16).map_err(|_| "bad_chunk_size")?;
        if chunk_size == 0 {
            // Drain trailing headers until empty CRLF line (fail cleanly if >16 trailers)
            let mut terminated = false;
            for _ in 0..17 {
                match read_bounded_line(reader, 1024, timeout).await? {
                    Some(l) if l == "\r\n" || l == "\n" => {
                        terminated = true;
                        break;
                    }
                    None => {
                        terminated = true;
                        break;
                    }
                    _ => {}
                }
            }
            if !terminated {
                return Err("too_many_trailers");
            }
            return Ok(out);
        }
        if out.len().saturating_add(chunk_size) > max_bytes {
            return Err("body_too_large");
        }
        let start = out.len();
        out.resize(start + chunk_size, 0);
        tokio::time::timeout(Duration::from_secs(5), reader.read_exact(&mut out[start..]))
            .await
            .map_err(|_| "timeout")?
            .map_err(|_| "io")?;

        // Consume trailing CRLF after chunk payload
        let mut crlf = [0u8; 2];
        tokio::time::timeout(Duration::from_secs(5), reader.read_exact(&mut crlf))
            .await
            .map_err(|_| "timeout")?
            .map_err(|_| "io")?;
        if &crlf != b"\r\n" {
            return Err("bad_chunk_crlf");
        }
    }
}

async fn write_http_with_headers(
    stream: &mut TcpStream,
    status: &str,
    extra_headers: &str,
    body: &str,
) -> std::io::Result<()> {
    let resp = format!(
        "HTTP/1.1 {status}\r\nMCP-Protocol-Version: {MCP_PROTOCOL_LATEST}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nCache-Control: no-store\r\n{extra_headers}Connection: close\r\n\r\n{body}",
        body.len(),
    );
    stream.write_all(resp.as_bytes()).await?;
    stream.flush().await
}

async fn write_http(stream: &mut TcpStream, status: &str, body: &str) -> std::io::Result<()> {
    write_http_with_headers(stream, status, "", body).await
}

async fn handle_http_conn(
    stream: TcpStream,
    db: LibraryDb,
    verify_sock: PathBuf,
    thumb_dir: PathBuf,
    auth_token: String,
    read_only: Arc<AtomicBool>,
) -> std::io::Result<()> {
    let mut reader = BufReader::new(stream);
    let timeout = Some(Duration::from_secs(5));
    let req_line = match read_bounded_line(&mut reader, MAX_HEADER_LINE_BYTES, timeout).await {
        Ok(Some(l)) => l,
        Ok(None) => return Ok(()),
        Err("line_too_long") => {
            return write_http(
                reader.get_mut(),
                "414 URI Too Long",
                r#"{"error":"Request line too long"}"#,
            )
            .await;
        }
        Err(_) => return Ok(()),
    };

    let parts: Vec<&str> = req_line.split_whitespace().collect();
    if parts.len() < 2 {
        return write_http(
            reader.get_mut(),
            "400 Bad Request",
            r#"{"error":"Malformed request line"}"#,
        )
        .await;
    }
    let http_method = parts[0];
    let http_path = parts[1];

    let mut content_len: Option<usize> = None;
    let mut is_chunked = false;
    let mut seen_cl = false;
    let mut seen_te = false;
    let mut seen_host = false;
    let mut seen_origin = false;
    let mut seen_auth = false;
    let mut host_hdr = String::new();
    let mut content_type = String::new();
    let mut auth_hdr = String::new();
    let mut header_count = 0usize;
    let mut saw_end_of_headers = false;

    while header_count <= MAX_HEADERS {
        let hline = match read_bounded_line(&mut reader, MAX_HEADER_LINE_BYTES, timeout).await {
            Ok(Some(l)) => l,
            Ok(None) => break,
            Err("line_too_long") => {
                return write_http(
                    reader.get_mut(),
                    "431 Request Header Fields Too Large",
                    r#"{"error":"Header line too large"}"#,
                )
                .await;
            }
            Err(_) => return Ok(()),
        };
        if hline == "\r\n" || hline == "\n" {
            saw_end_of_headers = true;
            break;
        }
        header_count += 1;
        if header_count > MAX_HEADERS {
            return write_http(
                reader.get_mut(),
                "431 Request Header Fields Too Large",
                r#"{"error":"Too many HTTP headers"}"#,
            )
            .await;
        }
        if let Some((k, v)) = hline.split_once(':') {
            let kl = k.trim().to_ascii_lowercase();
            let val = v.trim().to_string();
            match kl.as_str() {
                "content-length" => {
                    if seen_cl {
                        return write_http(
                            reader.get_mut(),
                            "400 Bad Request",
                            r#"{"error":"Duplicate Content-Length header"}"#,
                        )
                        .await;
                    }
                    seen_cl = true;
                    match val.parse::<usize>() {
                        Ok(n) => content_len = Some(n),
                        Err(_) => {
                            return write_http(
                                reader.get_mut(),
                                "400 Bad Request",
                                r#"{"error":"Invalid Content-Length"}"#,
                            )
                            .await;
                        }
                    }
                }
                "transfer-encoding" => {
                    if seen_te {
                        return write_http(
                            reader.get_mut(),
                            "400 Bad Request",
                            r#"{"error":"Duplicate Transfer-Encoding header"}"#,
                        )
                        .await;
                    }
                    seen_te = true;
                    if val.to_ascii_lowercase().contains("chunked") {
                        is_chunked = true;
                    } else {
                        return write_http(
                            reader.get_mut(),
                            "400 Bad Request",
                            r#"{"error":"Unsupported Transfer-Encoding"}"#,
                        )
                        .await;
                    }
                }
                "host" => {
                    if seen_host {
                        return write_http(
                            reader.get_mut(),
                            "400 Bad Request",
                            r#"{"error":"Duplicate Host header"}"#,
                        )
                        .await;
                    }
                    seen_host = true;
                    host_hdr = val;
                }
                "origin" => {
                    if seen_origin {
                        return write_http(
                            reader.get_mut(),
                            "400 Bad Request",
                            r#"{"error":"Duplicate Origin header"}"#,
                        )
                        .await;
                    }
                    seen_origin = true;
                }
                "content-type" => content_type = val,
                "authorization" => {
                    if seen_auth {
                        return write_http(
                            reader.get_mut(),
                            "400 Bad Request",
                            r#"{"error":"Duplicate Authorization header"}"#,
                        )
                        .await;
                    }
                    seen_auth = true;
                    auth_hdr = val;
                }
                _ => {}
            }
        }
    }

    if !saw_end_of_headers {
        return write_http(
            reader.get_mut(),
            "400 Bad Request",
            r#"{"error":"Incomplete HTTP headers"}"#,
        )
        .await;
    }
    // RFC 9112 §6.3: reject messages containing BOTH Transfer-Encoding and Content-Length (request smuggling)
    if seen_cl && seen_te {
        return write_http(
            reader.get_mut(),
            "400 Bad Request",
            r#"{"error":"Conflicting Content-Length and Transfer-Encoding headers"}"#,
        )
        .await;
    }

    // Strict CSRF, DNS rebinding, and constant-time Bearer Token enforcement
    if http_path != "/mcp" {
        return write_http(
            reader.get_mut(),
            "404 Not Found",
            r#"{"error":"MCP endpoint is /mcp"}"#,
        )
        .await;
    }
    if !is_valid_loopback_host(&host_hdr) {
        return write_http(
            reader.get_mut(),
            "403 Forbidden",
            r#"{"error":"Invalid Host header"}"#,
        )
        .await;
    }
    // Block ANY request carrying an Origin header (including empty `Origin:` or `Origin: null`)
    if seen_origin {
        return write_http(
            reader.get_mut(),
            "403 Forbidden",
            r#"{"error":"Cross-origin browser requests are blocked"}"#,
        )
        .await;
    }
    let expected_auth = format!("Bearer {auth_token}");
    if !constant_time_auth_eq(&auth_hdr, &expected_auth) {
        return write_http(
            reader.get_mut(),
            "401 Unauthorized",
            r#"{"error":"Missing or invalid Bearer token"}"#,
        )
        .await;
    }
    // MCP 2025-06-18 Streamable HTTP: DELETE /mcp closes session cleanly; GET /mcp returns 405 with Allow header
    if http_method == "DELETE" {
        let resp = format!(
            "HTTP/1.1 200 OK\r\nMCP-Protocol-Version: {MCP_PROTOCOL_LATEST}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
        );
        reader.get_mut().write_all(resp.as_bytes()).await?;
        reader.get_mut().flush().await?;
        return Ok(());
    }
    if http_method != "POST" {
        return write_http_with_headers(
            reader.get_mut(),
            "405 Method Not Allowed",
            "Allow: POST, DELETE\r\n",
            r#"{"error":"Only POST /mcp (and DELETE /mcp) are accepted"}"#,
        )
        .await;
    }
    if !content_type
        .to_ascii_lowercase()
        .starts_with("application/json")
    {
        return write_http(
            reader.get_mut(),
            "415 Unsupported Media Type",
            r#"{"error":"Content-Type must be application/json"}"#,
        )
        .await;
    }

    let body = if is_chunked {
        match read_chunked_body(&mut reader, MAX_BODY_BYTES).await {
            Ok(b) => b,
            Err("body_too_large") => {
                return write_http(
                    reader.get_mut(),
                    "413 Payload Too Large",
                    r#"{"error":"Body too large"}"#,
                )
                .await;
            }
            Err(_) => {
                return write_http(
                    reader.get_mut(),
                    "400 Bad Request",
                    r#"{"error":"Invalid chunked body"}"#,
                )
                .await;
            }
        }
    } else {
        let len = content_len.unwrap_or(0);
        if len > MAX_BODY_BYTES {
            return write_http(
                reader.get_mut(),
                "413 Payload Too Large",
                r#"{"error":"Body too large"}"#,
            )
            .await;
        }
        let mut buf = vec![0u8; len];
        if !buf.is_empty() {
            tokio::time::timeout(Duration::from_secs(5), reader.read_exact(&mut buf))
                .await
                .map_err(|_| std::io::Error::new(std::io::ErrorKind::TimedOut, "Body timeout"))??;
        }
        buf
    };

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

    if !req.is_object() {
        return write_http(
            reader.get_mut(),
            "400 Bad Request",
            r#"{"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":"Invalid Request: expected JSON object"}}"#,
        )
        .await;
    }

    // MCP notifications (valid JSON-RPC object with method and no "id") return 202 Accepted
    if req.get("id").is_none() {
        if req.get("method").and_then(Value::as_str).is_none() {
            return write_http(
                reader.get_mut(),
                "400 Bad Request",
                r#"{"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":"Invalid Request: missing method"}}"#,
            )
            .await;
        }
        let resp = format!(
            "HTTP/1.1 202 Accepted\r\nMCP-Protocol-Version: {MCP_PROTOCOL_LATEST}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
        );
        reader.get_mut().write_all(resp.as_bytes()).await?;
        reader.get_mut().flush().await?;
        return Ok(());
    }

    let resp = handle_mcp_jsonrpc(&req, &db, &verify_sock, &thumb_dir, &read_only, false).await;
    let payload = serde_json::to_string(&resp).unwrap_or_else(|_| "{}".into());
    write_http(reader.get_mut(), "200 OK", &payload).await
}

pub async fn run_mcp_stdio(
    db: LibraryDb,
    verify_sock: PathBuf,
    thumb_dir: PathBuf,
    read_only: Arc<AtomicBool>,
) -> std::io::Result<()> {
    let stdin = tokio::io::stdin();
    let mut stdout = tokio::io::stdout();
    let mut reader = BufReader::new(stdin);

    loop {
        let raw_line = match read_bounded_line(&mut reader, MAX_BODY_BYTES, None).await {
            Ok(Some(l)) => l,
            Ok(None) => break,
            Err("line_too_long") => {
                let err = json!({
                    "jsonrpc": "2.0",
                    "id": null,
                    "error": { "code": -32600, "message": "Request line exceeds 1 MiB limit" }
                });
                let mut out = serde_json::to_string(&err).unwrap_or_default();
                out.push('\n');
                stdout.write_all(out.as_bytes()).await?;
                stdout.flush().await?;
                break;
            }
            Err(_) => break,
        };
        let trimmed = raw_line.trim();
        if trimmed.is_empty() {
            continue;
        }
        match serde_json::from_str::<Value>(trimmed) {
            Ok(req) => {
                if !req.is_object() {
                    let err = json!({
                        "jsonrpc": "2.0",
                        "id": null,
                        "error": { "code": -32600, "message": "Invalid Request" }
                    });
                    let mut out = serde_json::to_string(&err).unwrap_or_default();
                    out.push('\n');
                    stdout.write_all(out.as_bytes()).await?;
                    stdout.flush().await?;
                } else if req.get("id").is_some() {
                    let resp =
                        handle_mcp_jsonrpc(&req, &db, &verify_sock, &thumb_dir, &read_only, true)
                            .await;
                    let mut out = serde_json::to_string(&resp).unwrap_or_else(|_| "{}".into());
                    out.push('\n');
                    stdout.write_all(out.as_bytes()).await?;
                    stdout.flush().await?;
                }
            }
            Err(_) => {
                let err = json!({
                    "jsonrpc": "2.0",
                    "id": null,
                    "error": { "code": -32700, "message": "Parse error" }
                });
                let mut out = serde_json::to_string(&err).unwrap_or_default();
                out.push('\n');
                stdout.write_all(out.as_bytes()).await?;
                stdout.flush().await?;
            }
        }
    }
    Ok(())
}

async fn is_read_only_effective(db: &LibraryDb, cached: &AtomicBool, check_db_live: bool) -> bool {
    if cached.load(Ordering::Acquire) {
        return true;
    }
    if !check_db_live {
        return false;
    }
    let db_c = db.clone();
    tokio::task::spawn_blocking(move || {
        db_c.get_setting("mcp_read_only")
            .is_some_and(|v| v == "true" || v == "1")
    })
    .await
    .unwrap_or(false)
}

async fn call_player_verify(sock_path: &Path, method: &str, params: Value) -> (Value, bool) {
    let connect_res =
        tokio::time::timeout(Duration::from_secs(3), UnixStream::connect(sock_path)).await;
    let mut stream = match connect_res {
        Ok(Ok(s)) => s,
        Ok(Err(e)) => {
            return (
                json!({ "ok": false, "error": format!("luma-cinema verify server offline ({}): {}", sock_path.display(), e) }),
                true,
            );
        }
        Err(_) => {
            return (
                json!({ "ok": false, "error": "Timeout connecting to luma-cinema verify server" }),
                true,
            );
        }
    };

    let req = json!({
        "jsonrpc": "2.0",
        "id": 1,
        "method": method,
        "params": params
    });
    let mut line = serde_json::to_string(&req).unwrap_or_else(|_| "{}".into());
    line.push('\n');
    if stream.write_all(line.as_bytes()).await.is_err() {
        return (
            json!({ "ok": false, "error": "Failed writing to player verify socket" }),
            true,
        );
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
            (
                json!({ "ok": false, "error": "Invalid JSON response from player" }),
                true,
            )
        }
        _ => (
            json!({ "ok": false, "error": "Timed out waiting for player verify response" }),
            true,
        ),
    }
}

async fn handle_mcp_jsonrpc(
    req: &Value,
    db: &LibraryDb,
    verify_sock: &Path,
    thumb_dir: &Path,
    read_only: &AtomicBool,
    check_db_ro_live: bool,
) -> Value {
    let id = req.get("id").cloned().unwrap_or(Value::Null);
    let method = req.get("method").and_then(Value::as_str).unwrap_or("");
    let params = req.get("params").cloned().unwrap_or_else(|| json!({}));

    match method {
        "initialize" => {
            let requested = params
                .get("protocolVersion")
                .and_then(Value::as_str)
                .unwrap_or(MCP_PROTOCOL_LATEST);
            let negotiated = match requested {
                "2025-03-26" => "2025-03-26",
                _ => MCP_PROTOCOL_LATEST,
            };
            json!({
                "jsonrpc": "2.0",
                "id": id,
                "result": {
                    "protocolVersion": negotiated,
                    "serverInfo": { "name": "luma-cinema-mcp", "version": env!("CARGO_PKG_VERSION") },
                    "capabilities": { "tools": {} }
                }
            })
        }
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
                        "name": "search_dialogue",
                        "description": "Dialogue Jump: search indexed film subtitles (SRT/ASS/VTT) by memorable quote and return exact film path + timestamp seconds",
                        "inputSchema": {
                            "type": "object",
                            "required": ["query"],
                            "properties": {
                                "query": { "type": "string", "description": "Quote or phrase to search across all indexed subtitles" },
                                "limit": { "type": "integer", "description": "Max dialogue hits to return (default 15)" }
                            }
                        }
                    },
                    {
                        "name": "curate_by_color",
                        "description": "Oklab perceptual color curation: find films in the library closest to a target mood hex color or reference film path",
                        "inputSchema": {
                            "type": "object",
                            "properties": {
                                "hex": { "type": "string", "description": "Target mood hex color such as #1b3a5c (rainy cyan) or #b85d28 (warm amber)" },
                                "referencePath": { "type": "string", "description": "Optional library media path whose accent color is used as seed" },
                                "limit": { "type": "integer", "description": "Max curated films to return (default 8)" }
                            }
                        }
                    },
                    {
                        "name": "list_scrapbook",
                        "description": "List captured Frame Scrapbook stills with timestamps, subtitle quotes, and 5-color Oklab palettes",
                        "inputSchema": {
                            "type": "object",
                            "properties": {
                                "mediaPath": { "type": "string", "description": "Optional film path filter" }
                            }
                        }
                    },
                    {
                        "name": "scan_folder",
                        "description": "Scan a local media folder into SQLite WAL/FTS5 library (batched + async thumbnails)",
                        "inputSchema": { "type": "object", "required": ["path"], "properties": { "path": { "type": "string" } } }
                    },
                    {
                        "name": "player_control",
                        "description": "Control LumaCinema playback, HDR tone looks, A/B split, scope, or UI routes",
                        "inputSchema": {
                            "type": "object",
                            "required": ["action"],
                            "properties": {
                                "action": {
                                    "type": "string",
                                    "enum": [
                                        "open", "load_live", "play", "pause", "toggle_pause", "stop", "seek",
                                        "set_volume", "set_speed", "set_hdr_tone_mode", "tone_mapping",
                                        "set_cas_strength", "set_ab_compare", "set_hdr_analysis_mode",
                                        "set_aspect_mode", "set_shader_preset", "set_interpolation_mode",
                                        "refresh_custom_shaders", "toggle_custom_shader", "clear_custom_shaders",
                                        "cycle_ab_loop", "select_sub", "direct_hdr",
                                        "set_route", "set_theme", "set_drawer", "set_overlay",
                                        "resize_window", "toggle_stats"
                                    ]
                                },
                                "path": { "type": "string", "description": "Media file path or stream URL for action=open/load_live" },
                                "title": { "type": "string", "description": "Optional display title for action=open/load_live" },
                                "resume": { "type": "number", "description": "Optional resume position in seconds for action=open" },
                                "mode": { "type": "string", "description": "Mode identifier (e.g. standard/detail/bright/dynamic, dark/light/system, aspect mode, shader preset, interpolation mode)" },
                                "curve": { "type": "string", "description": "HDR tone-mapping curve for action=tone_mapping (spline/bt.2390/st2094-40/hable/reinhard/clip)" },
                                "name": { "type": "string", "description": "Custom GLSL shader filename for action=toggle_custom_shader" },
                                "id": { "type": "integer", "description": "Track ID for action=select_sub (0 disables subtitles)" },
                                "position": { "type": "number", "description": "Seek position in seconds or A/B split ratio [0.05..0.95]" },
                                "value": { "type": "number", "description": "Numeric parameter (volume 0..150, speed 0.25..4.0, strength 0..1, scope mode 0..3)" },
                                "enabled": { "type": "boolean", "description": "Boolean toggle for A/B compare, overlays, direct_hdr, or drawers" },
                                "route": { "type": "string", "description": "Target UI route (library/favorites/servers/history/tickets/iptv/settings/player)" },
                                "overlay": { "type": "string", "description": "Drawer or overlay name (hdr/tracks/mediainfo/stats/channels/none)" },
                                "visible": { "type": "boolean", "description": "Visibility toggle for overlays" },
                                "width": { "type": "integer", "description": "Window width in logical pixels for resize_window" },
                                "height": { "type": "integer", "description": "Window height in logical pixels for resize_window" },
                                "userAgent": { "type": "string", "description": "Optional HTTP User-Agent for action=load_live" },
                                "referrer": { "type": "string", "description": "Optional HTTP Referer for action=load_live" }
                            }
                        }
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
                        "name": "dump_process_stats",
                        "description": "Dump live player process memory (RSS/PSS), thread count, FD count, and GPU/Vulkan stats",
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
            let args = params
                .get("arguments")
                .cloned()
                .unwrap_or_else(|| json!({}));

            let (tool_out, is_error) = match name {
                "search_library" => {
                    let q = args
                        .get("query")
                        .and_then(Value::as_str)
                        .map(str::to_string);
                    let db_c = db.clone();
                    match tokio::task::spawn_blocking(move || {
                        db_c.list_media(q.as_deref(), None, None, 200, 0)
                    })
                    .await
                    {
                        Ok(Ok(items)) => (json!({ "items": items }), false),
                        Ok(Err(e)) => (json!({ "ok": false, "error": e.to_string() }), true),
                        Err(e) => (json!({ "ok": false, "error": e.to_string() }), true),
                    }
                }
                "search_dialogue" => {
                    let q = args
                        .get("query")
                        .and_then(Value::as_str)
                        .unwrap_or("")
                        .trim()
                        .to_string();
                    let limit = args
                        .get("limit")
                        .and_then(Value::as_u64)
                        .unwrap_or(15)
                        .clamp(1, 60) as usize;
                    let db_c = db.clone();
                    match tokio::task::spawn_blocking(move || db_c.search_dialogue(&q, limit)).await
                    {
                        Ok(Ok(hits)) => (json!({ "hits": hits }), false),
                        Ok(Err(e)) => (json!({ "ok": false, "error": e.to_string() }), true),
                        Err(e) => (json!({ "ok": false, "error": e.to_string() }), true),
                    }
                }
                "curate_by_color" => {
                    let hex = args
                        .get("hex")
                        .and_then(Value::as_str)
                        .unwrap_or("")
                        .trim()
                        .to_string();
                    let ref_path = args
                        .get("referencePath")
                        .and_then(Value::as_str)
                        .unwrap_or("")
                        .trim()
                        .to_string();
                    let limit = args
                        .get("limit")
                        .and_then(Value::as_u64)
                        .unwrap_or(8)
                        .clamp(1, 24) as usize;
                    let db_c = db.clone();
                    let res = tokio::task::spawn_blocking(
                        move || -> rusqlite::Result<Vec<crate::db::MediaItem>> {
                            let all = db_c.list_media(None, None, None, 1000, 0)?;
                            let seed = if hex.starts_with('#') && hex.len() >= 7 {
                                hex
                            } else {
                                all.iter()
                                    .find(|m| m.path == ref_path && m.accent_color.starts_with('#'))
                                    .map(|m| m.accent_color.clone())
                                    .unwrap_or_default()
                            };
                            if !seed.starts_with('#') || seed.len() < 7 {
                                return Ok(Vec::new());
                            }
                            let mut scored: Vec<(f64, crate::db::MediaItem)> = all
                                .into_iter()
                                .filter(|m| {
                                    m.path != ref_path
                                        && m.accent_color.starts_with('#')
                                        && m.accent_color.len() >= 7
                                })
                                .map(|m| {
                                    let d = scanner::subtitles::oklab_distance_hex(
                                        &seed,
                                        &m.accent_color,
                                    );
                                    (d, m)
                                })
                                .collect();
                            scored.sort_by(|a, b| {
                                a.0.partial_cmp(&b.0).unwrap_or(std::cmp::Ordering::Equal)
                            });
                            Ok(scored.into_iter().take(limit).map(|(_, m)| m).collect())
                        },
                    )
                    .await;
                    match res {
                        Ok(Ok(items)) => (json!({ "items": items }), false),
                        Ok(Err(e)) => (json!({ "ok": false, "error": e.to_string() }), true),
                        Err(e) => (json!({ "ok": false, "error": e.to_string() }), true),
                    }
                }
                "list_scrapbook" => {
                    let mp = args
                        .get("mediaPath")
                        .and_then(Value::as_str)
                        .map(str::to_string);
                    let db_c = db.clone();
                    match tokio::task::spawn_blocking(move || {
                        db_c.list_scrapbook_frames(mp.as_deref())
                    })
                    .await
                    {
                        Ok(Ok(frames)) => (json!({ "frames": frames }), false),
                        Ok(Err(e)) => (json!({ "ok": false, "error": e.to_string() }), true),
                        Err(e) => (json!({ "ok": false, "error": e.to_string() }), true),
                    }
                }
                "scan_folder" => {
                    if is_read_only_effective(db, read_only, check_db_ro_live).await {
                        (
                            json!({ "ok": false, "error": "MCP is in Read-Only mode (toggle in Settings -> AI MCP Console)" }),
                            true,
                        )
                    } else {
                        let p =
                            PathBuf::from(args.get("path").and_then(Value::as_str).unwrap_or(""));
                        let db_c = db.clone();
                        let td = thumb_dir.to_path_buf();
                        match tokio::task::spawn_blocking(move || {
                            let (i, pr, pend) = scanner::scan_directory(&db_c, &p, &td);
                            (i, pr, pend, db_c.item_count())
                        })
                        .await
                        {
                            Ok((indexed, pruned, pending, total)) => {
                                let pending_count = pending.len();
                                if pending_count > 0 {
                                    scanner::spawn_background_thumbnails(
                                        db.clone(),
                                        pending,
                                        thumb_dir.to_path_buf(),
                                    );
                                }
                                (
                                    json!({ "indexed": indexed, "pruned": pruned, "pendingThumbs": pending_count, "total": total }),
                                    false,
                                )
                            }
                            Err(e) => (json!({ "ok": false, "error": e.to_string() }), true),
                        }
                    }
                }
                "player_control" => {
                    if is_read_only_effective(db, read_only, check_db_ro_live).await {
                        (
                            json!({ "ok": false, "error": "MCP is in Read-Only mode (toggle in Settings -> AI MCP Console)" }),
                            true,
                        )
                    } else {
                        call_player_verify(verify_sock, "player_command", args).await
                    }
                }
                "capture_composited_frame" => {
                    call_player_verify(verify_sock, "capture_composited_frame", args).await
                }
                "dump_frame_timings" => {
                    call_player_verify(verify_sock, "dump_frame_timings", args).await
                }
                "dump_process_stats" => {
                    call_player_verify(verify_sock, "dump_process_stats", args).await
                }
                "inspect_color_pipeline" => {
                    call_player_verify(verify_sock, "inspect_color_pipeline", args).await
                }
                _ => (
                    json!({ "ok": false, "error": format!("Unknown tool: {name}") }),
                    true,
                ),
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
            "error": { "code": -32601, "message": format!("Method not found: {method}") }
        }),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn host_validation_blocks_dns_rebinding() {
        assert!(is_valid_loopback_host("127.0.0.1"));
        assert!(is_valid_loopback_host("127.0.0.1:47800"));
        assert!(is_valid_loopback_host("localhost"));
        assert!(is_valid_loopback_host("localhost:47800"));
        assert!(is_valid_loopback_host("[::1]"));
        assert!(is_valid_loopback_host("[::1]:47800"));

        // DNS Rebinding attack vectors MUST be rejected!
        assert!(!is_valid_loopback_host("localhost.attacker.com:47800"));
        assert!(!is_valid_loopback_host("127.0.0.1.nip.io:47800"));
        assert!(!is_valid_loopback_host("evil.com"));
        assert!(!is_valid_loopback_host("127.0.0.1:0"));
        assert!(!is_valid_loopback_host("127.0.0.1:99999"));
        assert!(!is_valid_loopback_host(""));
    }

    #[tokio::test]
    async fn mcp_http_blocks_header_smuggling_csrf_and_supports_protocol_headers() {
        let db_path = std::env::temp_dir().join(format!("luma_mcp_test_{}.db", std::process::id()));
        let _ = std::fs::remove_file(&db_path);
        let db = LibraryDb::open(&db_path).unwrap();

        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let token = "test_secret_token_0123456789abcdef".to_string();

        let db_s = db.clone();
        let tok_s = token.clone();
        let ro_s = Arc::new(AtomicBool::new(false));
        let srv = tokio::spawn(async move {
            for _ in 0..7 {
                let (s, _) = listener.accept().await.unwrap();
                let _ = handle_http_conn(
                    s,
                    db_s.clone(),
                    PathBuf::new(),
                    PathBuf::new(),
                    tok_s.clone(),
                    ro_s.clone(),
                )
                .await;
            }
        });

        // 1. DNS Rebinding Host -> 403
        {
            let mut c = TcpStream::connect(addr).await.unwrap();
            let req = format!(
                "POST /mcp HTTP/1.1\r\nHost: localhost.attacker.com:{}\r\nContent-Type: application/json\r\nAuthorization: Bearer {token}\r\nContent-Length: 2\r\n\r\n{{}}",
                addr.port()
            );
            c.write_all(req.as_bytes()).await.unwrap();
            let mut resp = String::new();
            c.read_to_string(&mut resp).await.unwrap();
            assert!(
                resp.starts_with("HTTP/1.1 403"),
                "Expected 403 for DNS rebinding, got: {resp}"
            );
        }

        // 2. Standard HTTP/1.1 Transfer-Encoding: chunked -> 200 OK with MCP-Protocol-Version header
        {
            let mut c = TcpStream::connect(addr).await.unwrap();
            let payload = r#"{"jsonrpc":"2.0","id":7,"method":"tools/list"}"#;
            let req = format!(
                "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nContent-Type: application/json\r\nAuthorization: Bearer {token}\r\nTransfer-Encoding: chunked\r\n\r\n{:x}\r\n{}\r\n0\r\n\r\n",
                addr.port(),
                payload.len(),
                payload
            );
            c.write_all(req.as_bytes()).await.unwrap();
            let mut resp = String::new();
            c.read_to_string(&mut resp).await.unwrap();
            assert!(
                resp.starts_with("HTTP/1.1 200"),
                "Expected 200 for chunked POST, got: {resp}"
            );
            assert!(
                resp.contains("MCP-Protocol-Version: 2025-06-18"),
                "Missing MCP-Protocol-Version: {resp}"
            );
            assert!(
                resp.contains("dump_process_stats"),
                "Missing dump_process_stats tool in tools/list: {resp}"
            );
        }

        // 3. >64 headers -> 431 Request Header Fields Too Large
        {
            let mut c = TcpStream::connect(addr).await.unwrap();
            let mut req = format!("POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:{}\r\n", addr.port());
            for i in 0..70 {
                req.push_str(&format!("X-Pad-{i}: value\r\n"));
            }
            req.push_str("\r\n");
            c.write_all(req.as_bytes()).await.unwrap();
            let mut resp = String::new();
            c.read_to_string(&mut resp).await.unwrap();
            assert!(
                resp.starts_with("HTTP/1.1 431"),
                "Expected 431 for >64 headers, got: {resp}"
            );
        }

        // 4. Duplicate Origin CSRF bypass attempt (Origin: https://evil.com + Origin: ) -> MUST be 400!
        {
            let mut c = TcpStream::connect(addr).await.unwrap();
            let req = format!(
                "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nOrigin: https://evil.com\r\nOrigin: \r\nContent-Type: application/json\r\nAuthorization: Bearer {token}\r\nContent-Length: 2\r\n\r\n{{}}",
                addr.port()
            );
            c.write_all(req.as_bytes()).await.unwrap();
            let mut resp = String::new();
            c.read_to_string(&mut resp).await.unwrap();
            assert!(
                resp.starts_with("HTTP/1.1 400"),
                "Duplicate Origin MUST be rejected with 400, got: {resp}"
            );
        }

        // 5. Conflicting Content-Length + Transfer-Encoding smuggling -> MUST be 400!
        {
            let mut c = TcpStream::connect(addr).await.unwrap();
            let req = format!(
                "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nContent-Type: application/json\r\nAuthorization: Bearer {token}\r\nContent-Length: 2\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
                addr.port()
            );
            c.write_all(req.as_bytes()).await.unwrap();
            let mut resp = String::new();
            c.read_to_string(&mut resp).await.unwrap();
            assert!(
                resp.starts_with("HTTP/1.1 400"),
                "CL+TE smuggling MUST be rejected with 400, got: {resp}"
            );
        }

        // 6. GET /mcp -> 405 Method Not Allowed with Allow: POST, DELETE
        {
            let mut c = TcpStream::connect(addr).await.unwrap();
            let req = format!(
                "GET /mcp HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nAuthorization: Bearer {token}\r\n\r\n",
                addr.port()
            );
            c.write_all(req.as_bytes()).await.unwrap();
            let mut resp = String::new();
            c.read_to_string(&mut resp).await.unwrap();
            assert!(
                resp.starts_with("HTTP/1.1 405"),
                "Expected 405 for GET, got: {resp}"
            );
            assert!(
                resp.contains("Allow: POST, DELETE"),
                "Missing Allow header on 405: {resp}"
            );
        }

        // 7. Non-object JSON without id -> 400 Bad Request (NOT 202 Accepted)
        {
            let mut c = TcpStream::connect(addr).await.unwrap();
            let req = format!(
                "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nContent-Type: application/json\r\nAuthorization: Bearer {token}\r\nContent-Length: 3\r\n\r\n123",
                addr.port()
            );
            c.write_all(req.as_bytes()).await.unwrap();
            let mut resp = String::new();
            c.read_to_string(&mut resp).await.unwrap();
            assert!(
                resp.starts_with("HTTP/1.1 400"),
                "Expected 400 for scalar JSON, got: {resp}"
            );
        }

        srv.await.unwrap();
        drop(db);
        let _ = std::fs::remove_file(&db_path);
        let _ = std::fs::remove_file(format!("{}-wal", db_path.to_string_lossy()));
        let _ = std::fs::remove_file(format!("{}-shm", db_path.to_string_lossy()));
    }

    #[tokio::test]
    async fn mcp_tools_propagate_db_errors_with_is_error_true() {
        let db_path =
            std::env::temp_dir().join(format!("luma_mcp_dberr_{}.db", std::process::id()));
        let _ = std::fs::remove_file(&db_path);
        let db = LibraryDb::open(&db_path).unwrap();
        let ro = AtomicBool::new(false);

        {
            let raw = rusqlite::Connection::open(&db_path).unwrap();
            raw.execute_batch(
                "DROP TABLE media_items; DROP TABLE subtitle_cues; DROP TABLE subtitle_cues_fts;",
            )
            .unwrap();
        }

        for (tool, args) in [
            ("search_dialogue", json!({ "query": "船票" })),
            ("search_library", json!({ "query": "Interstellar" })),
        ] {
            let req = json!({
                "jsonrpc": "2.0",
                "id": 99,
                "method": "tools/call",
                "params": { "name": tool, "arguments": args }
            });
            let resp =
                handle_mcp_jsonrpc(&req, &db, Path::new(""), Path::new(""), &ro, false).await;
            assert_eq!(
                resp["result"]["isError"], true,
                "MCP tool {tool} must set isError:true on DB failure, got: {resp}"
            );
            let body_text = resp["result"]["content"][0]["text"].as_str().unwrap_or("");
            let parsed: Value = serde_json::from_str(body_text).unwrap();
            assert_eq!(parsed["ok"], false);
            assert!(!parsed["error"].as_str().unwrap_or("").is_empty());
        }

        drop(db);
        let _ = std::fs::remove_file(&db_path);
        let _ = std::fs::remove_file(format!("{}-wal", db_path.to_string_lossy()));
        let _ = std::fs::remove_file(format!("{}-shm", db_path.to_string_lossy()));
    }
}
