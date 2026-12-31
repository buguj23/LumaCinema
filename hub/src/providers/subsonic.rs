//! Native OpenSubsonic / Navidrome remote media provider.
//!
//! Supports `ping` connection checks, artist/album/track browsing, ephemeral
//! HTTP `Authorization` headers (NEVER embedded in `play_url` or query strings),
//! and now-playing / scrobble reporting via `/rest/scrobble.view`.

use crate::db::RemoteSource;
use crate::media_io::BoxFuture;
use crate::providers::{
    MAX_HTTP_RESPONSE_BYTES, MediaProvider, PLAYBACK_REPORT_TIMEOUT, PlaybackEventKind,
    PlaybackReport, RemoteEntry, client_for_url, format_http_status_err, format_reqwest_error,
    read_body_bounded,
};
use base64::Engine;
use url::Url;

const SUBSONIC_API_VERSION: &str = "1.16.1";
const SUBSONIC_CLIENT_NAME: &str = "LumaCinema";

pub struct OpenSubsonicProvider;

fn sanitize_header_value(raw: &str) -> String {
    raw.chars()
        .filter(|&c| !matches!(c, '\r' | '\n' | '\0'))
        .collect()
}

pub fn subsonic_auth_header_value(username: &str, secret: &str) -> Option<String> {
    if username.is_empty() && secret.is_empty() {
        return None;
    }
    let clean_user = sanitize_header_value(username);
    let clean_secret = sanitize_header_value(secret);
    if clean_user.is_empty() {
        Some(format!("Bearer {clean_secret}"))
    } else {
        let encoded = base64::engine::general_purpose::STANDARD
            .encode(format!("{clean_user}:{clean_secret}"));
        Some(format!("Basic {encoded}"))
    }
}

pub fn subsonic_auth_headers(username: &str, secret: &str) -> Vec<String> {
    match subsonic_auth_header_value(username, secret) {
        Some(val) => vec![format!("Authorization: {val}")],
        None => Vec::new(),
    }
}

fn validate_subsonic_id(raw: &str) -> Option<String> {
    let trimmed = raw.trim();
    if trimmed.is_empty()
        || trimmed.contains('/')
        || trimmed.contains('\\')
        || trimmed.contains("..")
        || trimmed.contains('\r')
        || trimmed.contains('\n')
        || trimmed.contains('\0')
    {
        return None;
    }
    Some(trimmed.to_string())
}

/// Extracts an OpenSubsonic track ID from a playback URL (`?id=...`), a `song:{id}` path,
/// or a bare ID string.
pub fn extract_track_id_from_path(raw: &str) -> Option<String> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return None;
    }
    if let Ok(parsed) = Url::parse(trimmed) {
        for (k, v) in parsed.query_pairs() {
            if k == "id" {
                return validate_subsonic_id(&v);
            }
        }
        return None;
    }
    if let Some(rest) = trimmed.strip_prefix("song:") {
        return validate_subsonic_id(rest);
    }
    validate_subsonic_id(trimmed)
}

async fn fetch_subsonic_json(
    src: &RemoteSource,
    endpoint_url: &str,
    timeout: Option<std::time::Duration>,
) -> Result<serde_json::Value, String> {
    let base = src.url.trim_end_matches('/');
    let client = client_for_url(base);
    let mut req = client
        .get(endpoint_url)
        .header("Accept", "application/json");
    if let Some(auth) = subsonic_auth_header_value(&src.username, &src.secret) {
        req = req.header("Authorization", auth);
    }
    if let Some(t) = timeout {
        req = req.timeout(t);
    }
    let resp = req.send().await.map_err(format_reqwest_error)?;
    if resp.status().as_u16() == 401 || resp.status().as_u16() == 403 {
        return Err(format!(
            "OPENSUBSONIC 鉴权失败 (HTTP {})：请检查用户名与密码",
            resp.status()
        ));
    }
    if !resp.status().is_success() {
        return Err(format_http_status_err("OPENSUBSONIC", resp.status()));
    }
    let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES).await?;
    let json: serde_json::Value =
        serde_json::from_slice(&bytes).map_err(|e| format!("OpenSubsonic JSON 解析失败: {e}"))?;
    let sr = json
        .get("subsonic-response")
        .ok_or_else(|| "OpenSubsonic 响应缺少 subsonic-response".to_string())?;
    let status = sr.get("status").and_then(|v| v.as_str()).unwrap_or("");
    if status != "ok" {
        let err_msg = sr
            .get("error")
            .and_then(|e| e.get("message"))
            .and_then(|v| v.as_str())
            .filter(|s| !s.trim().is_empty())
            .unwrap_or("服务器返回失败状态");
        let err_code = sr
            .get("error")
            .and_then(|e| e.get("code"))
            .and_then(|v| v.as_i64());
        return Err(match err_code {
            Some(code) => format!("OpenSubsonic 错误 ({code}): {err_msg}"),
            None => format!("OpenSubsonic 错误: {err_msg}"),
        });
    }
    Ok(sr.clone())
}

impl MediaProvider for OpenSubsonicProvider {
    fn protocol(&self) -> &'static str {
        "subsonic"
    }

    fn supports_playback_sync(&self) -> bool {
        true
    }

    fn test<'a>(&'a self, src: &'a RemoteSource) -> BoxFuture<'a, Result<String, String>> {
        Box::pin(async move {
            if src.secret.is_empty() && src.username.is_empty() {
                return Err("请填写 OpenSubsonic 用户名与密码或令牌".into());
            }
            let base = src.url.trim_end_matches('/');
            let url = format!(
                "{base}/rest/ping.view?v={SUBSONIC_API_VERSION}&c={SUBSONIC_CLIENT_NAME}&f=json"
            );
            let sr = fetch_subsonic_json(src, &url, None).await?;
            let server_type = sr
                .get("type")
                .and_then(|v| v.as_str())
                .filter(|s| !s.trim().is_empty());
            let server_ver = sr
                .get("serverVersion")
                .or_else(|| sr.get("version"))
                .and_then(|v| v.as_str())
                .filter(|s| !s.trim().is_empty());
            match (server_type, server_ver) {
                (Some(t), Some(v)) => Ok(format!("OpenSubsonic 鉴权通过，服务器在线 ({t} {v})")),
                (Some(t), None) => Ok(format!("OpenSubsonic 鉴权通过，服务器在线 ({t})")),
                (None, Some(v)) => Ok(format!("OpenSubsonic 鉴权通过，服务器在线 (API {v})")),
                (None, None) => Ok("OpenSubsonic 鉴权通过，服务器在线".into()),
            }
        })
    }

    fn browse<'a>(
        &'a self,
        src: &'a RemoteSource,
        subpath: &'a str,
    ) -> BoxFuture<'a, Result<Vec<RemoteEntry>, String>> {
        Box::pin(async move {
            if src.secret.is_empty() && src.username.is_empty() {
                return Err("请在添加服务器时填写 OpenSubsonic 凭据".into());
            }
            let base = src.url.trim_end_matches('/');
            let trimmed = subpath.trim();
            let headers = subsonic_auth_headers(&src.username, &src.secret);
            let mut out = Vec::new();

            if trimmed.is_empty() {
                let url = format!(
                    "{base}/rest/getArtists.view?v={SUBSONIC_API_VERSION}&c={SUBSONIC_CLIENT_NAME}&f=json"
                );
                let sr = fetch_subsonic_json(src, &url, None).await?;
                if let Some(indices) = sr
                    .get("artists")
                    .and_then(|a| a.get("index"))
                    .and_then(|i| i.as_array())
                {
                    for idx in indices {
                        if let Some(artists) = idx.get("artist").and_then(|a| a.as_array()) {
                            for artist in artists {
                                let Some(id) = artist
                                    .get("id")
                                    .and_then(|v| v.as_str())
                                    .and_then(validate_subsonic_id)
                                else {
                                    continue;
                                };
                                let name = artist
                                    .get("name")
                                    .and_then(|v| v.as_str())
                                    .filter(|s| !s.trim().is_empty())
                                    .unwrap_or("Unknown Artist");
                                out.push(RemoteEntry {
                                    name: name.to_string(),
                                    path: format!("artist:{id}"),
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
                    }
                }
            } else if let Some(artist_id_raw) = trimmed.strip_prefix("artist:") {
                let artist_id = validate_subsonic_id(artist_id_raw)
                    .ok_or_else(|| "无效的 OpenSubsonic 艺术家 ID".to_string())?;
                let url = format!(
                    "{base}/rest/getArtist.view?id={}&v={SUBSONIC_API_VERSION}&c={SUBSONIC_CLIENT_NAME}&f=json",
                    urlencoding::encode(&artist_id)
                );
                let sr = fetch_subsonic_json(src, &url, None).await?;
                if let Some(albums) = sr
                    .get("artist")
                    .and_then(|a| a.get("album"))
                    .and_then(|al| al.as_array())
                {
                    for album in albums {
                        let Some(id) = album
                            .get("id")
                            .and_then(|v| v.as_str())
                            .and_then(validate_subsonic_id)
                        else {
                            continue;
                        };
                        let name = album
                            .get("name")
                            .or_else(|| album.get("title"))
                            .and_then(|v| v.as_str())
                            .filter(|s| !s.trim().is_empty())
                            .unwrap_or("Untitled Album");
                        let duration_sec = album
                            .get("duration")
                            .and_then(|v| v.as_f64())
                            .unwrap_or(0.0);
                        out.push(RemoteEntry {
                            name: name.to_string(),
                            path: format!("album:{id}"),
                            play_url: String::new(),
                            http_headers: Vec::new(),
                            source_id: src.id,
                            is_dir: true,
                            size_bytes: 0,
                            duration_sec,
                            poster_url: String::new(),
                        });
                    }
                }
            } else if let Some(album_id_raw) = trimmed.strip_prefix("album:") {
                let album_id = validate_subsonic_id(album_id_raw)
                    .ok_or_else(|| "无效的 OpenSubsonic 专辑 ID".to_string())?;
                let url = format!(
                    "{base}/rest/getAlbum.view?id={}&v={SUBSONIC_API_VERSION}&c={SUBSONIC_CLIENT_NAME}&f=json",
                    urlencoding::encode(&album_id)
                );
                let sr = fetch_subsonic_json(src, &url, None).await?;
                if let Some(songs) = sr
                    .get("album")
                    .and_then(|a| a.get("song"))
                    .and_then(|s| s.as_array())
                {
                    for song in songs {
                        let Some(id) = song
                            .get("id")
                            .and_then(|v| v.as_str())
                            .and_then(validate_subsonic_id)
                        else {
                            continue;
                        };
                        let title = song
                            .get("title")
                            .and_then(|v| v.as_str())
                            .filter(|s| !s.trim().is_empty())
                            .unwrap_or("Untitled Track");
                        let size_bytes = song.get("size").and_then(|v| v.as_u64()).unwrap_or(0);
                        let duration_sec =
                            song.get("duration").and_then(|v| v.as_f64()).unwrap_or(0.0);
                        // Credential-free playback URL; auth is passed strictly via ephemeral headers
                        let play_url = format!(
                            "{base}/rest/stream?id={}&v={SUBSONIC_API_VERSION}&c={SUBSONIC_CLIENT_NAME}",
                            urlencoding::encode(&id)
                        );
                        out.push(RemoteEntry {
                            name: title.to_string(),
                            path: format!("song:{id}"),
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
            } else {
                return Err("无效的 OpenSubsonic 浏览路径".into());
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
        subsonic_auth_headers(&src.username, &src.secret)
    }

    fn report_playback<'a>(
        &'a self,
        src: &'a RemoteSource,
        report: &'a PlaybackReport,
    ) -> BoxFuture<'a, Result<(), String>> {
        Box::pin(async move {
            if src.secret.is_empty() && src.username.is_empty() {
                return Err("OpenSubsonic 未配置认证凭据".into());
            }
            let track_id = extract_track_id_from_path(&report.item_path)
                .ok_or_else(|| "无法从 OpenSubsonic 播放路径提取曲目 ID".to_string())?;
            let base = src.url.trim_end_matches('/');
            let submission = if report.completed || report.event == PlaybackEventKind::Stop {
                "true"
            } else {
                "false"
            };
            let url = format!(
                "{base}/rest/scrobble.view?id={}&submission={submission}&v={SUBSONIC_API_VERSION}&c={SUBSONIC_CLIENT_NAME}&f=json",
                urlencoding::encode(&track_id)
            );
            let _ = fetch_subsonic_json(src, &url, Some(PLAYBACK_REPORT_TIMEOUT)).await?;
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

    fn sample_subsonic_source(url: String, user: &str, pass: &str) -> RemoteSource {
        RemoteSource {
            id: 43,
            name: "Navidrome".into(),
            protocol: "subsonic".into(),
            url,
            username: user.into(),
            secret: pass.into(),
            has_secret: !pass.is_empty(),
            secret_storage: "memory".into(),
            online: false,
            last_error: String::new(),
        }
    }

    #[tokio::test]
    async fn subsonic_provider_ping_browse_auth_headers_and_scrobble() {
        let recorded: Arc<Mutex<Vec<String>>> = Arc::new(Mutex::new(Vec::new()));
        let rec_c = recorded.clone();
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();

        let expected_auth = subsonic_auth_header_value("alice", "NavidromePass99").unwrap();
        let expected_auth_srv = expected_auth.clone();

        let srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = listener.accept().await else {
                    break;
                };
                let rec = rec_c.clone();
                let auth_check = expected_auth_srv.clone();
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
                    let has_valid_auth = req.lines().any(|l| {
                        l.split_once(':').is_some_and(|(k, v)| {
                            k.eq_ignore_ascii_case("authorization") && v.trim() == auth_check
                        })
                    });

                    if !has_valid_auth {
                        let body = r#"{"subsonic-response":{"status":"failed","version":"1.16.1","error":{"code":40,"message":"Wrong username or password"}}}"#;
                        let resp = format!(
                            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                            body.len(),
                            body
                        );
                        let _ = sock.write_all(resp.as_bytes()).await;
                        return;
                    }

                    let body = if path.starts_with("/rest/ping.view?") {
                        r#"{"subsonic-response":{"status":"ok","version":"1.16.1","type":"navidrome","serverVersion":"0.53.0"}}"#
                    } else if path.starts_with("/rest/getArtists.view?") {
                        r#"{"subsonic-response":{"status":"ok","version":"1.16.1","artists":{"index":[{"name":"R","artist":[{"id":"ar-1","name":"Ryuichi Sakamoto"}]}]}}}"#
                    } else if path.starts_with("/rest/getArtist.view?id=ar-1&") {
                        r#"{"subsonic-response":{"status":"ok","version":"1.16.1","artist":{"id":"ar-1","name":"Ryuichi Sakamoto","album":[{"id":"al-7","name":"12","duration":2640}]}}}"#
                    } else if path.starts_with("/rest/getAlbum.view?id=al-7&") {
                        r#"{"subsonic-response":{"status":"ok","version":"1.16.1","album":{"id":"al-7","name":"12","song":[{"id":"tr-99","title":"20210310","size":31457280,"duration":252}]}}}"#
                    } else if path.starts_with("/rest/scrobble.view?") {
                        r#"{"subsonic-response":{"status":"ok","version":"1.16.1"}}"#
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

        assert!(provider_for_protocol("subsonic").is_some());

        let base = format!("http://{addr}");
        let src = sample_subsonic_source(base.clone(), "alice", "NavidromePass99");

        // 1. Ping test (valid & invalid credentials)
        let ok_msg = test_source(&src).await.unwrap();
        assert!(ok_msg.contains("navidrome"), "got: {ok_msg}");
        let bad_src = sample_subsonic_source(base.clone(), "alice", "WrongPass");
        let err_msg = test_source(&bad_src).await.unwrap_err();
        assert!(err_msg.contains("40"), "got: {err_msg}");
        assert!(!err_msg.contains("WrongPass"));

        // 2. Browse artists -> albums -> tracks
        let artists = browse_source(&src, "").await.unwrap();
        assert_eq!(artists.len(), 1);
        assert!(artists[0].is_dir);
        assert_eq!(artists[0].name, "Ryuichi Sakamoto");
        assert_eq!(artists[0].path, "artist:ar-1");

        let albums = browse_source(&src, "artist:ar-1").await.unwrap();
        assert_eq!(albums.len(), 1);
        assert!(albums[0].is_dir);
        assert_eq!(albums[0].name, "12");
        assert_eq!(albums[0].path, "album:al-7");

        let tracks = browse_source(&src, "album:al-7").await.unwrap();
        assert_eq!(tracks.len(), 1);
        let track = &tracks[0];
        assert!(!track.is_dir);
        assert_eq!(track.name, "20210310");
        assert_eq!(track.size_bytes, 31457280);
        assert!((track.duration_sec - 252.0).abs() < 0.01);
        assert!(
            !track.play_url.contains("NavidromePass99")
                && !track.play_url.contains("alice")
                && !track.play_url.contains("&p=")
                && !track.play_url.contains("&t="),
            "play_url must NEVER embed credentials: {}",
            track.play_url
        );
        assert_eq!(
            track.http_headers,
            vec![format!("Authorization: {expected_auth}")]
        );

        // 3. auth_headers_for_source origin & base-path scoping
        let scoped_src =
            sample_subsonic_source(format!("{base}/music"), "alice", "NavidromePass99");
        assert_eq!(
            auth_headers_for_source(&scoped_src, &format!("{base}/music/rest/stream?id=tr-99")),
            vec![format!("Authorization: {expected_auth}")]
        );
        assert!(
            auth_headers_for_source(&scoped_src, &format!("{base}/other/rest/stream?id=tr-99"))
                .is_empty(),
            "Sibling path must not receive Authorization header"
        );
        assert!(
            auth_headers_for_source(
                &scoped_src,
                "http://evil.example/music/rest/stream?id=tr-99"
            )
            .is_empty(),
            "Cross-origin URL must not receive Authorization header"
        );

        // 4. report_playback -> now-playing (submission=false) and scrobble (submission=true)
        let now_playing = PlaybackReport {
            item_path: track.play_url.clone(),
            position_sec: 15.0,
            duration_sec: 252.0,
            completed: false,
            event: PlaybackEventKind::Start,
            is_paused: false,
        };
        report_playback(&src, &now_playing).await.unwrap();

        let scrobble = PlaybackReport {
            item_path: track.play_url.clone(),
            position_sec: 250.0,
            duration_sec: 252.0,
            completed: true,
            event: PlaybackEventKind::Stop,
            is_paused: false,
        };
        report_playback(&src, &scrobble).await.unwrap();

        let reqs = recorded.lock().unwrap();
        assert!(
            reqs.iter()
                .any(|r| r.starts_with("GET /rest/scrobble.view?id=tr-99&submission=false")),
            "Expected now-playing scrobble request"
        );
        assert!(
            reqs.iter()
                .any(|r| r.starts_with("GET /rest/scrobble.view?id=tr-99&submission=true")),
            "Expected completed scrobble request"
        );

        srv.abort();
    }
}
