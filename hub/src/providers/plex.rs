//! Native Plex Media Server remote provider.
//!
//! Supports authenticated connection testing, library section & directory browsing,
//! ephemeral `X-Plex-Token` header auth (NEVER embedded in `play_url`), and
//! `/:/timeline` playback progress reporting.

use crate::db::RemoteSource;
use crate::media_io::{BoxFuture, url_has_credential_query};
use crate::providers::{
    MAX_HTTP_RESPONSE_BYTES, MediaProvider, PLAYBACK_REPORT_TIMEOUT, PlaybackEventKind,
    PlaybackReport, RemoteEntry, authenticated_client_for_url, format_http_status_err,
    format_reqwest_error, read_body_bounded,
};
use url::Url;

pub struct PlexProvider;

fn sanitize_header_value(raw: &str) -> String {
    raw.chars()
        .filter(|&c| !matches!(c, '\r' | '\n' | '\0'))
        .collect()
}

pub fn plex_auth_headers(secret: &str) -> Vec<String> {
    if secret.is_empty() {
        return Vec::new();
    }
    vec![format!("X-Plex-Token: {}", sanitize_header_value(secret))]
}

fn apply_plex_headers(req: reqwest::RequestBuilder, token: &str) -> reqwest::RequestBuilder {
    req.header("X-Plex-Token", sanitize_header_value(token))
        .header("X-Plex-Client-Identifier", "lumacinema-desktop")
        .header("X-Plex-Product", "LumaCinema")
        .header("X-Plex-Version", env!("CARGO_PKG_VERSION"))
        .header("X-Plex-Platform", "Linux")
        .header("Accept", "application/json")
}

fn validate_plex_relative_path(raw: &str) -> Result<String, String> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return Err("Plex 路径不能为空".into());
    }
    if trimmed.starts_with("//")
        || trimmed.contains("://")
        || trimmed.contains('\\')
        || trimmed.contains('\r')
        || trimmed.contains('\n')
        || trimmed.contains('\0')
    {
        return Err("非法的 Plex 路径".into());
    }
    let normalized = if trimmed.starts_with('/') {
        trimmed.to_string()
    } else {
        format!("/{trimmed}")
    };
    let path_only = normalized.split(['?', '#']).next().unwrap_or(&normalized);
    if path_only.split('/').any(|seg| seg == "..") {
        return Err("Plex 路径包含非法目录穿越".into());
    }
    if let Ok(check_url) = Url::parse(&format!("http://plex.invalid{normalized}"))
        && url_has_credential_query(&check_url)
    {
        return Err("Plex 路径不得包含查询凭据".into());
    }
    Ok(normalized)
}

fn build_plex_play_url(base: &str, part_key: &str, rating_key: &str) -> Option<String> {
    let clean_part = validate_plex_relative_path(part_key).ok()?;
    let path_only = clean_part.split(['?', '#']).next().unwrap_or(&clean_part);
    if path_only.is_empty() || path_only == "/" {
        return None;
    }
    let rk = rating_key.trim();
    if !rk.is_empty() && !rk.contains('/') && !rk.contains('\\') && !rk.contains("..") {
        Some(format!(
            "{base}{path_only}?ratingKey={}",
            urlencoding::encode(rk)
        ))
    } else {
        Some(format!("{base}{path_only}"))
    }
}

/// Extracts a Plex `ratingKey` from a playback URL (`?ratingKey=...`, `/library/metadata/{id}`,
/// `/library/parts/{id}`) or a bare ratingKey identifier.
pub fn extract_rating_key_from_path(raw: &str) -> Option<String> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return None;
    }
    if let Ok(parsed) = Url::parse(trimmed) {
        for (k, v) in parsed.query_pairs() {
            if k.eq_ignore_ascii_case("ratingKey") {
                let val = v.trim();
                if !val.is_empty()
                    && !val.contains('/')
                    && !val.contains('\\')
                    && !val.contains("..")
                {
                    return Some(val.to_string());
                }
            }
        }
        if let Some(segs) = parsed.path_segments() {
            let list: Vec<&str> = segs.filter(|s| !s.is_empty()).collect();
            for pair in list.windows(2) {
                if pair[0].eq_ignore_ascii_case("metadata") || pair[0].eq_ignore_ascii_case("parts")
                {
                    let decoded = urlencoding::decode(pair[1])
                        .map(|c| c.into_owned())
                        .unwrap_or_else(|_| pair[1].to_string());
                    let val = decoded.trim();
                    if !val.is_empty()
                        && !val.contains('/')
                        && !val.contains('\\')
                        && !val.contains("..")
                    {
                        return Some(val.to_string());
                    }
                }
            }
        }
        return None;
    }
    if !trimmed.contains('/') && !trimmed.contains('\\') && !trimmed.contains("..") {
        return Some(trimmed.to_string());
    }
    None
}

impl MediaProvider for PlexProvider {
    fn protocol(&self) -> &'static str {
        "plex"
    }

    fn supports_playback_sync(&self) -> bool {
        true
    }

    fn test<'a>(&'a self, src: &'a RemoteSource) -> BoxFuture<'a, Result<String, String>> {
        Box::pin(async move {
            if src.secret.is_empty() {
                return Err("请填写 Plex X-Plex-Token".into());
            }
            let base = src.url.trim_end_matches('/');
            let client = authenticated_client_for_url(base);
            let resp = apply_plex_headers(client.get(format!("{base}/")), &src.secret)
                .send()
                .await
                .map_err(format_reqwest_error)?;
            if resp.status().as_u16() == 401 || resp.status().as_u16() == 403 {
                return Err(format!(
                    "PLEX 鉴权失败 (HTTP {})：请检查 X-Plex-Token",
                    resp.status()
                ));
            }
            if !resp.status().is_success() {
                return Err(format_http_status_err("PLEX", resp.status()));
            }
            let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES).await?;
            let friendly = serde_json::from_slice::<serde_json::Value>(&bytes)
                .ok()
                .and_then(|j| {
                    j.get("MediaContainer")
                        .and_then(|mc| mc.get("friendlyName"))
                        .and_then(|v| v.as_str())
                        .filter(|s| !s.trim().is_empty())
                        .map(str::to_string)
                });
            match friendly {
                Some(name) => Ok(format!("PLEX 鉴权通过，服务器在线 ({name})")),
                None => Ok("PLEX 鉴权通过，服务器在线".into()),
            }
        })
    }

    fn browse<'a>(
        &'a self,
        src: &'a RemoteSource,
        subpath: &'a str,
    ) -> BoxFuture<'a, Result<Vec<RemoteEntry>, String>> {
        Box::pin(async move {
            if src.secret.is_empty() {
                return Err("请在添加服务器时填写 Plex X-Plex-Token".into());
            }
            let base = src.url.trim_end_matches('/');
            let client = authenticated_client_for_url(base);
            let headers = plex_auth_headers(&src.secret);
            let is_root = subpath.trim().is_empty();
            let endpoint = if is_root {
                format!("{base}/library/sections")
            } else {
                let clean = validate_plex_relative_path(subpath)?;
                format!("{base}{clean}")
            };

            let resp = apply_plex_headers(client.get(&endpoint), &src.secret)
                .send()
                .await
                .map_err(format_reqwest_error)?;
            if resp.status().as_u16() == 401 || resp.status().as_u16() == 403 {
                return Err(format!(
                    "PLEX 鉴权失败 (HTTP {})：请检查 X-Plex-Token",
                    resp.status()
                ));
            }
            if !resp.status().is_success() {
                return Err(format_http_status_err("PLEX", resp.status()));
            }
            let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES).await?;
            let json: serde_json::Value =
                serde_json::from_slice(&bytes).map_err(|e| format!("Plex JSON 解析失败: {e}"))?;
            let mc = json
                .get("MediaContainer")
                .ok_or_else(|| "Plex 响应缺少 MediaContainer".to_string())?;

            let mut out = Vec::new();

            if let Some(dirs) = mc.get("Directory").and_then(|v| v.as_array()) {
                for dir in dirs {
                    let key = dir.get("key").and_then(|v| v.as_str()).unwrap_or("").trim();
                    if key.is_empty() {
                        continue;
                    }
                    let title = dir
                        .get("title")
                        .and_then(|v| v.as_str())
                        .filter(|s| !s.trim().is_empty())
                        .unwrap_or("Untitled");
                    let next_path = if is_root {
                        format!("/library/sections/{}/all", urlencoding::encode(key))
                    } else if let Ok(valid) = validate_plex_relative_path(key) {
                        valid
                    } else {
                        continue;
                    };
                    out.push(RemoteEntry {
                        name: title.to_string(),
                        path: next_path,
                        play_url: String::new(),
                        http_headers: Vec::new(),
                        source_id: src.id,
                        is_dir: true,
                        size_bytes: 0,
                        duration_sec: 0.0,
                        poster_url: String::new(),
                    });
                }
            }

            if let Some(items) = mc.get("Metadata").and_then(|v| v.as_array()) {
                for item in items {
                    let item_type = item.get("type").and_then(|v| v.as_str()).unwrap_or("");
                    let rating_key = item
                        .get("ratingKey")
                        .and_then(|v| v.as_str())
                        .unwrap_or("")
                        .trim();
                    let key = item
                        .get("key")
                        .and_then(|v| v.as_str())
                        .unwrap_or("")
                        .trim();
                    let title = item
                        .get("title")
                        .and_then(|v| v.as_str())
                        .filter(|s| !s.trim().is_empty())
                        .unwrap_or("Untitled");

                    let first_part = item
                        .get("Media")
                        .and_then(|m| m.as_array())
                        .and_then(|a| a.first())
                        .and_then(|m| m.get("Part"))
                        .and_then(|p| p.as_array())
                        .and_then(|a| a.first());

                    let is_container = matches!(
                        item_type,
                        "show" | "season" | "artist" | "album" | "collection" | "playlist"
                    ) || (first_part.is_none() && key.ends_with("/children"));

                    if is_container {
                        let Ok(next_path) = validate_plex_relative_path(key) else {
                            continue;
                        };
                        out.push(RemoteEntry {
                            name: title.to_string(),
                            path: next_path,
                            play_url: String::new(),
                            http_headers: Vec::new(),
                            source_id: src.id,
                            is_dir: true,
                            size_bytes: 0,
                            duration_sec: 0.0,
                            poster_url: String::new(),
                        });
                    } else if let Some(part) = first_part {
                        let part_key = part.get("key").and_then(|v| v.as_str()).unwrap_or("");
                        let Some(play_url) = build_plex_play_url(base, part_key, rating_key) else {
                            continue;
                        };
                        let size_bytes = part.get("size").and_then(|v| v.as_u64()).unwrap_or(0);
                        let duration_ms = item
                            .get("duration")
                            .or_else(|| part.get("duration"))
                            .and_then(|v| v.as_u64())
                            .unwrap_or(0);
                        let duration_sec = (duration_ms as f64) / 1000.0;
                        out.push(RemoteEntry {
                            name: title.to_string(),
                            path: if !rating_key.is_empty() {
                                rating_key.to_string()
                            } else {
                                key.to_string()
                            },
                            play_url,
                            http_headers: headers.clone(),
                            source_id: src.id,
                            is_dir: false,
                            size_bytes,
                            duration_sec,
                            poster_url: String::new(),
                        });
                    }
                }
            }

            out.sort_by(|a, b| {
                b.is_dir
                    .cmp(&a.is_dir)
                    .then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase()))
            });
            Ok(out)
        })
    }

    fn auth_headers(&self, src: &RemoteSource) -> Vec<String> {
        plex_auth_headers(&src.secret)
    }

    fn report_playback<'a>(
        &'a self,
        src: &'a RemoteSource,
        report: &'a PlaybackReport,
    ) -> BoxFuture<'a, Result<(), String>> {
        Box::pin(async move {
            if src.secret.is_empty() {
                return Err("Plex 未配置 X-Plex-Token".into());
            }
            let rating_key = extract_rating_key_from_path(&report.item_path)
                .ok_or_else(|| "无法从 Plex 播放路径提取 ratingKey".to_string())?;
            let base = src.url.trim_end_matches('/');
            let client = authenticated_client_for_url(base);

            let time_ms: u64 = if report.position_sec.is_finite() && report.position_sec > 0.0 {
                (report.position_sec * 1000.0).round() as u64
            } else {
                0
            };
            let duration_ms: u64 = if report.duration_sec.is_finite() && report.duration_sec > 0.0 {
                (report.duration_sec * 1000.0).round() as u64
            } else {
                0
            };
            let state = if report.completed || report.event == PlaybackEventKind::Stop {
                "stopped"
            } else if report.is_paused {
                "paused"
            } else {
                "playing"
            };

            let enc_rk = urlencoding::encode(&rating_key);
            let metadata_key = format!("/library/metadata/{rating_key}");
            let enc_key = urlencoding::encode(&metadata_key);
            let endpoint = format!(
                "{base}/:/timeline?ratingKey={enc_rk}&key={enc_key}&state={state}&time={time_ms}&duration={duration_ms}"
            );

            let resp = apply_plex_headers(client.get(&endpoint), &src.secret)
                .timeout(PLAYBACK_REPORT_TIMEOUT)
                .send()
                .await
                .map_err(format_reqwest_error)?;
            if !resp.status().is_success() {
                return Err(format_http_status_err("PLEX timeline", resp.status()));
            }
            let _ = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES).await?;
            Ok(())
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::providers::{
        auth_headers_for_source, browse_source, provider_for_protocol, report_playback, test_source,
    };
    use std::sync::{Arc, Mutex};
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::net::TcpListener;

    fn sample_plex_source(url: String, token: &str) -> RemoteSource {
        RemoteSource {
            id: 42,
            name: "Home Plex".into(),
            protocol: "plex".into(),
            url,
            username: String::new(),
            secret: token.into(),
            has_secret: !token.is_empty(),
            secret_storage: "memory".into(),
            online: false,
            last_error: String::new(),
        }
    }

    #[tokio::test]
    async fn plex_provider_test_browse_auth_headers_and_timeline_sync() {
        let recorded: Arc<Mutex<Vec<String>>> = Arc::new(Mutex::new(Vec::new()));
        let rec_c = recorded.clone();
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();

        let srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = listener.accept().await else {
                    break;
                };
                let rec = rec_c.clone();
                tokio::spawn(async move {
                    let mut buf = [0u8; 4096];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    if n == 0 {
                        return;
                    }
                    let req = String::from_utf8_lossy(&buf[..n]).to_string();
                    rec.lock().unwrap().push(req.clone());
                    let first_line = req.lines().next().unwrap_or("");
                    let path = first_line.split_whitespace().nth(1).unwrap_or("/");
                    let has_valid_token = req
                        .lines()
                        .any(|l| l.eq_ignore_ascii_case("x-plex-token: PlexSecretTok123"));

                    if !has_valid_token {
                        let _ = sock
                            .write_all(
                                b"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                            )
                            .await;
                        return;
                    }

                    let body = if path == "/" {
                        r#"{"MediaContainer":{"friendlyName":"Darkroom Plex"}}"#
                    } else if path == "/library/sections" {
                        r#"{"MediaContainer":{"Directory":[{"key":"1","title":"Movies","type":"movie"},{"key":"2","title":"TV Shows","type":"show"}]}}"#
                    } else if path == "/library/sections/1/all" {
                        r#"{"MediaContainer":{"Metadata":[{"ratingKey":"9001","key":"/library/metadata/9001","type":"movie","title":"Blade Runner","duration":7020000,"Media":[{"Part":[{"key":"/library/parts/555/1700000000/file.mkv","size":4294967296}]}]},{"ratingKey":"9002","key":"/library/metadata/9002/children","type":"show","title":"Andor"}]}}"#
                    } else if path.starts_with("/:/timeline?") {
                        r#"{"MediaContainer":{"size":0}}"#
                    } else {
                        let _ = sock
                            .write_all(
                                b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                            )
                            .await;
                        return;
                    };

                    let resp = format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                        body.len(),
                        body
                    );
                    let _ = sock.write_all(resp.as_bytes()).await;
                });
            }
        });

        assert!(provider_for_protocol("plex").is_some());

        let base = format!("http://{addr}");
        let src = sample_plex_source(base.clone(), "PlexSecretTok123");

        // 1. Connection test (valid & invalid token)
        let ok_msg = test_source(&src).await.unwrap();
        assert!(ok_msg.contains("Darkroom Plex"), "got: {ok_msg}");
        let bad_src = sample_plex_source(base.clone(), "WrongToken");
        let err_msg = test_source(&bad_src).await.unwrap_err();
        assert!(err_msg.contains("401"), "got: {err_msg}");
        assert!(!err_msg.contains("WrongToken"));

        // 2. Browse root sections
        let sections = browse_source(&src, "").await.unwrap();
        assert_eq!(sections.len(), 2);
        assert!(sections[0].is_dir);
        assert_eq!(sections[0].name, "Movies");
        assert_eq!(sections[0].path, "/library/sections/1/all");

        // 3. Browse section contents
        let entries = browse_source(&src, "/library/sections/1/all")
            .await
            .unwrap();
        assert_eq!(entries.len(), 2);
        // Directories sorted first
        assert!(entries[0].is_dir);
        assert_eq!(entries[0].name, "Andor");
        assert_eq!(entries[0].path, "/library/metadata/9002/children");

        let movie = &entries[1];
        assert!(!movie.is_dir);
        assert_eq!(movie.name, "Blade Runner");
        assert_eq!(movie.size_bytes, 4294967296);
        assert!((movie.duration_sec - 7020.0).abs() < 0.01);
        assert!(
            !movie.play_url.contains("PlexSecretTok123")
                && !movie.play_url.to_ascii_lowercase().contains("x-plex-token"),
            "play_url must NEVER embed X-Plex-Token: {}",
            movie.play_url
        );
        assert_eq!(movie.http_headers, vec!["X-Plex-Token: PlexSecretTok123"]);

        // 4. auth_headers_for_source origin & base-path scoping
        let scoped_src = sample_plex_source(format!("{base}/plex"), "PlexSecretTok123");
        assert_eq!(
            auth_headers_for_source(
                &scoped_src,
                &format!("{base}/plex/library/parts/555/file.mkv")
            ),
            vec!["X-Plex-Token: PlexSecretTok123"]
        );
        assert!(
            auth_headers_for_source(&scoped_src, &format!("{base}/other/file.mkv")).is_empty(),
            "Sibling path must not receive X-Plex-Token"
        );
        assert!(
            auth_headers_for_source(&scoped_src, "http://evil.example/plex/library/parts/555")
                .is_empty(),
            "Cross-origin URL must not receive X-Plex-Token"
        );

        // 5. report_playback -> /:/timeline
        let report = PlaybackReport {
            item_path: movie.play_url.clone(),
            position_sec: 123.45,
            duration_sec: 7020.0,
            completed: false,
            event: PlaybackEventKind::Progress,
            is_paused: false,
        };
        report_playback(&src, &report).await.unwrap();

        let reqs = recorded.lock().unwrap();
        let timeline_req = reqs
            .iter()
            .find(|r| r.starts_with("GET /:/timeline?"))
            .expect("Expected /:/timeline request");
        assert!(
            timeline_req.contains("ratingKey=9001"),
            "got: {timeline_req}"
        );
        assert!(
            timeline_req.contains("state=playing"),
            "got: {timeline_req}"
        );
        assert!(timeline_req.contains("time=123450"), "got: {timeline_req}");
        assert!(
            timeline_req.contains("duration=7020000"),
            "got: {timeline_req}"
        );
        assert!(
            !timeline_req
                .lines()
                .next()
                .unwrap_or("")
                .contains("PlexSecretTok123"),
            "Token must be in header, not query string: {timeline_req}"
        );

        srv.abort();
    }

    #[tokio::test]
    async fn plex_provider_blocks_cross_origin_redirect_and_allows_same_origin() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        let token = "PLEX_CROSS_ORIGIN_SECRET_999";
        let canary = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let canary_port = canary.local_addr().unwrap().port();
        let canary_hits = Arc::new(AtomicUsize::new(0));
        let canary_hits_c = canary_hits.clone();
        let canary_srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = canary.accept().await else {
                    break;
                };
                canary_hits_c.fetch_add(1, Ordering::SeqCst);
                let _ = sock
                    .write_all(
                        b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok",
                    )
                    .await;
            }
        });

        let origin = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let origin_addr = origin.local_addr().unwrap();
        let origin_port = origin_addr.port();
        let expected_token = token.to_string();
        let origin_srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = origin.accept().await else {
                    break;
                };
                let exp_tok = expected_token.clone();
                tokio::spawn(async move {
                    let mut buf = [0u8; 4096];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    if n == 0 {
                        return;
                    }
                    let req = String::from_utf8_lossy(&buf[..n]);
                    let first_line = req.lines().next().unwrap_or("");
                    let path = first_line.split_whitespace().nth(1).unwrap_or("/");

                    let resp = if path == "/"
                        || path == "/library/sections"
                        || path.starts_with("/:/timeline?")
                    {
                        format!(
                            "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{canary_port}/steal?leak=SecretQuery\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                        )
                    } else if path == "/same-origin/redirect" {
                        format!(
                            "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{origin_port}/same-origin/final\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                        )
                    } else if path == "/same-origin/final" {
                        assert!(
                            req.lines().any(
                                |l| l.eq_ignore_ascii_case(&format!("x-plex-token: {exp_tok}"))
                            ),
                            "Same-origin redirect must preserve X-Plex-Token"
                        );
                        let body = r#"{"MediaContainer":{"Directory":[{"key":"1","title":"Movies","type":"movie"}]}}"#;
                        format!(
                            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                            body.len(),
                            body
                        )
                    } else {
                        "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            .to_string()
                    };
                    let _ = sock.write_all(resp.as_bytes()).await;
                });
            }
        });

        let src = sample_plex_source(format!("http://{origin_addr}"), token);

        // 1. test() rejects cross-origin redirect without leaking token or query string.
        let test_err = test_source(&src)
            .await
            .expect_err("PlexProvider::test must reject cross-origin 302 redirect");
        assert!(
            test_err.contains("Blocked redirect"),
            "Expected Blocked redirect in test error, got: {test_err}"
        );
        assert!(
            !test_err.contains(token) && !test_err.contains("SecretQuery"),
            "Sanitized test error leaked sensitive data: {test_err}"
        );

        // 2. browse() rejects cross-origin redirect.
        let browse_err = browse_source(&src, "")
            .await
            .expect_err("PlexProvider::browse must reject cross-origin 302 redirect");
        assert!(
            browse_err.contains("Blocked redirect"),
            "Expected Blocked redirect in browse error, got: {browse_err}"
        );
        assert!(
            !browse_err.contains(token) && !browse_err.contains("SecretQuery"),
            "Sanitized browse error leaked sensitive data: {browse_err}"
        );

        // 3. report_playback() rejects cross-origin redirect.
        let report = PlaybackReport {
            item_path: "9001".into(),
            position_sec: 10.0,
            duration_sec: 100.0,
            completed: false,
            event: PlaybackEventKind::Progress,
            is_paused: false,
        };
        let report_err = report_playback(&src, &report)
            .await
            .expect_err("PlexProvider::report_playback must reject cross-origin 302 redirect");
        assert!(
            report_err.contains("Blocked redirect"),
            "Expected Blocked redirect in report_playback error, got: {report_err}"
        );
        assert!(
            !report_err.contains(token) && !report_err.contains("SecretQuery"),
            "Sanitized report_playback error leaked sensitive data: {report_err}"
        );

        // Canary host must have received zero requests across all 3 operations.
        assert_eq!(
            canary_hits.load(Ordering::SeqCst),
            0,
            "Cross-origin host must receive 0 requests from PlexProvider"
        );

        // 4. Same-origin redirect succeeds with X-Plex-Token intact.
        let entries = browse_source(&src, "/same-origin/redirect")
            .await
            .expect("Same-origin redirect on PlexProvider should succeed");
        assert_eq!(entries.len(), 1);
        assert_eq!(entries[0].name, "Movies");

        origin_srv.abort();
        canary_srv.abort();
    }
}
