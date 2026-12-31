//! Jellyfin & Emby remote media server provider.

use crate::db::RemoteSource;
use crate::media_io::BoxFuture;
use crate::providers::{
    MAX_HTTP_RESPONSE_BYTES, MediaProvider, PLAYBACK_REPORT_TIMEOUT, PlaybackEventKind,
    PlaybackReport, RemoteEntry, client_for_url, format_http_status_err, format_reqwest_error,
    read_body_bounded,
};

pub struct JellyfinEmbyProvider {
    pub kind: &'static str,
}

fn sanitize_header_token(raw: &str) -> String {
    raw.chars()
        .filter(|&c| !matches!(c, '\r' | '\n' | '"' | '\0'))
        .collect()
}

pub fn jellyfin_auth_header_value(secret: &str) -> String {
    let clean_secret = sanitize_header_token(secret);
    format!(
        "MediaBrowser Client=\"LumaCinema\", Device=\"Linux\", DeviceId=\"lumacinema-desktop\", Version=\"{}\", Token=\"{clean_secret}\"",
        env!("CARGO_PKG_VERSION")
    )
}

pub fn jellyfin_auth_headers(secret: &str) -> Vec<String> {
    if secret.is_empty() {
        return Vec::new();
    }
    vec![format!(
        "Authorization: {}",
        jellyfin_auth_header_value(secret)
    )]
}

async fn discover_jellyfin_user_id(
    client: &reqwest::Client,
    base: &str,
    token: &str,
    preferred_user: &str,
) -> Option<String> {
    let auth = jellyfin_auth_header_value(token);
    if let Ok(me_resp) = client
        .get(format!("{base}/Users/Me"))
        .header("Authorization", &auth)
        .send()
        .await
        && me_resp.status().is_success()
        && let Ok(bytes) = read_body_bounded(me_resp, MAX_HTTP_RESPONSE_BYTES).await
        && let Ok(me) = serde_json::from_slice::<serde_json::Value>(&bytes)
        && let Some(id) = me
            .get("Id")
            .and_then(|v| v.as_str())
            .filter(|s| !s.is_empty())
    {
        return Some(id.to_string());
    }

    let resp = client
        .get(format!("{base}/Users"))
        .header("Authorization", &auth)
        .send()
        .await
        .ok()?;
    if !resp.status().is_success() {
        return None;
    }
    let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES)
        .await
        .ok()?;
    let users: serde_json::Value = serde_json::from_slice(&bytes).ok()?;
    let arr = users.as_array()?;
    if !preferred_user.is_empty() {
        for u in arr {
            let name = u.get("Name").and_then(|v| v.as_str()).unwrap_or("");
            if name.eq_ignore_ascii_case(preferred_user)
                && let Some(id) = u.get("Id").and_then(|v| v.as_str())
            {
                return Some(id.to_string());
            }
        }
    }
    arr.first()
        .and_then(|u| u.get("Id"))
        .and_then(|v| v.as_str())
        .map(str::to_string)
}

impl MediaProvider for JellyfinEmbyProvider {
    fn protocol(&self) -> &'static str {
        self.kind
    }

    fn test<'a>(&'a self, src: &'a RemoteSource) -> BoxFuture<'a, Result<String, String>> {
        Box::pin(async move {
            if src.secret.is_empty() {
                return Err("请填写 Jellyfin / Emby API Key 或 Access Token".into());
            }
            let base = src.url.trim_end_matches('/');
            let client = client_for_url(base);
            let auth = jellyfin_auth_header_value(&src.secret);
            let me_resp = client
                .get(format!("{base}/Users/Me"))
                .header("Authorization", &auth)
                .send()
                .await
                .map_err(format_reqwest_error)?;
            if me_resp.status().is_success() {
                return Ok(format!(
                    "{} 鉴权通过，服务器在线",
                    src.protocol.to_uppercase()
                ));
            }
            if me_resp.status().as_u16() == 401 || me_resp.status().as_u16() == 403 {
                return Err(format!(
                    "{} 鉴权失败 (HTTP {})：请检查 Token / API Key",
                    src.protocol.to_uppercase(),
                    me_resp.status()
                ));
            }
            let info_resp = client
                .get(format!("{base}/System/Info"))
                .header("Authorization", &auth)
                .send()
                .await
                .map_err(format_reqwest_error)?;
            if info_resp.status().is_success() {
                Ok(format!(
                    "{} 鉴权通过，服务器在线",
                    src.protocol.to_uppercase()
                ))
            } else {
                Err(format_http_status_err(
                    &src.protocol.to_uppercase(),
                    info_resp.status(),
                ))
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
                return Err("请在添加服务器时填写 API Key / Access Token".into());
            }
            let base = src.url.trim_end_matches('/');
            let client = client_for_url(base);
            let user_id = discover_jellyfin_user_id(client, base, &src.secret, &src.username).await;
            let parent_q = if subpath.trim().is_empty() {
                String::new()
            } else {
                format!("&ParentId={}", urlencoding::encode(subpath.trim()))
            };

            let headers = jellyfin_auth_headers(&src.secret);
            let mut out = Vec::new();
            let page_size: usize = 200;
            let max_items: usize = 2000;
            let mut start_index: usize = 0;

            while start_index < max_items {
                let user_q = match &user_id {
                    Some(uid) => format!("&userId={}", urlencoding::encode(uid)),
                    None => String::new(),
                };
                let endpoint = format!(
                    "{base}/Items?Recursive=false&Fields=MediaSources,PrimaryImageAspectRatio&IncludeItemTypes=Folder,CollectionFolder,BoxSet,Movie,Series,Season,Episode,MusicAlbum,Audio{user_q}{parent_q}&StartIndex={start_index}&Limit={page_size}"
                );
                let resp = client
                    .get(&endpoint)
                    .header("Authorization", jellyfin_auth_header_value(&src.secret))
                    .send()
                    .await
                    .map_err(format_reqwest_error)?;
                if !resp.status().is_success() {
                    return Err(format!("Jellyfin/Emby HTTP {}", resp.status()));
                }
                let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES).await?;
                let json: serde_json::Value =
                    serde_json::from_slice(&bytes).map_err(|e| e.to_string())?;
                let total_records = json
                    .get("TotalRecordCount")
                    .and_then(|v| v.as_u64())
                    .unwrap_or(0) as usize;
                let arr = match json.get("Items").and_then(|v| v.as_array()) {
                    Some(a) if !a.is_empty() => a,
                    _ => break,
                };
                for item in arr {
                    let id = item.get("Id").and_then(|v| v.as_str()).unwrap_or("");
                    let name = item
                        .get("Name")
                        .and_then(|v| v.as_str())
                        .unwrap_or("Untitled");
                    let item_type = item.get("Type").and_then(|v| v.as_str()).unwrap_or("");
                    let is_folder = item
                        .get("IsFolder")
                        .and_then(|v| v.as_bool())
                        .unwrap_or(false)
                        || matches!(
                            item_type,
                            "BoxSet"
                                | "MusicAlbum"
                                | "Folder"
                                | "CollectionFolder"
                                | "Series"
                                | "Season"
                        );
                    let enc_id = urlencoding::encode(id);
                    let play_url = if is_folder || id.is_empty() {
                        String::new()
                    } else if item_type == "Audio" {
                        format!("{base}/Audio/{enc_id}/stream?static=true")
                    } else {
                        format!("{base}/Videos/{enc_id}/stream?static=true")
                    };
                    let size_bytes = item
                        .get("MediaSources")
                        .and_then(|ms| ms.as_array())
                        .and_then(|a| a.first())
                        .and_then(|s| s.get("Size"))
                        .and_then(|v| v.as_u64())
                        .unwrap_or(0);
                    let duration_sec = item
                        .get("RunTimeTicks")
                        .and_then(|v| v.as_u64())
                        .map(|t| (t as f64) / 10_000_000.0)
                        .unwrap_or(0.0);
                    let primary_tag = item
                        .get("ImageTags")
                        .and_then(|t| t.get("Primary"))
                        .and_then(|v| v.as_str())
                        .unwrap_or("");
                    let poster_url = if !primary_tag.is_empty() && !id.is_empty() {
                        format!(
                            "{base}/Items/{enc_id}/Images/Primary?fillWidth=320&quality=88&tag={}",
                            urlencoding::encode(primary_tag)
                        )
                    } else {
                        String::new()
                    };
                    out.push(RemoteEntry {
                        name: name.to_string(),
                        path: id.to_string(),
                        play_url,
                        http_headers: if is_folder {
                            Vec::new()
                        } else {
                            headers.clone()
                        },
                        source_id: src.id,
                        is_dir: is_folder,
                        size_bytes,
                        duration_sec,
                        poster_url,
                    });
                }
                start_index += arr.len();
                if arr.len() < page_size || (total_records > 0 && start_index >= total_records) {
                    break;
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
        jellyfin_auth_headers(&src.secret)
    }

    fn supports_playback_sync(&self) -> bool {
        true
    }

    fn report_playback<'a>(
        &'a self,
        src: &'a RemoteSource,
        report: &'a PlaybackReport,
    ) -> BoxFuture<'a, Result<(), String>> {
        Box::pin(async move {
            if src.secret.is_empty() {
                return Err("Jellyfin / Emby 未配置 API Key 或 Access Token".into());
            }
            let item_id = extract_item_id_from_url(&report.item_path)
                .or_else(|| {
                    let t = report.item_path.trim();
                    if !t.is_empty()
                        && !t.contains('/')
                        && !t.contains('\\')
                        && !t.contains("..")
                        && !t.contains("://")
                    {
                        Some(t.to_string())
                    } else {
                        None
                    }
                })
                .ok_or_else(|| "无法从 Jellyfin / Emby 播放路径提取 ItemId".to_string())?;

            let base = src.url.trim_end_matches('/');
            let client = client_for_url(base);
            let auth = jellyfin_auth_header_value(&src.secret);
            let position_ticks: u64 =
                if report.position_sec.is_finite() && report.position_sec > 0.0 {
                    (report.position_sec * 10_000_000.0).round() as u64
                } else {
                    0
                };

            let (endpoint, payload) = if report.completed || report.event == PlaybackEventKind::Stop
            {
                (
                    format!("{base}/Sessions/Playing/Stopped"),
                    serde_json::json!({
                        "ItemId": item_id,
                        "PositionTicks": position_ticks,
                    }),
                )
            } else if report.event == PlaybackEventKind::Start {
                (
                    format!("{base}/Sessions/Playing"),
                    serde_json::json!({
                        "ItemId": item_id,
                        "PositionTicks": position_ticks,
                        "IsPaused": report.is_paused,
                        "CanSeek": true,
                        "PlayMethod": "DirectStream",
                    }),
                )
            } else {
                (
                    format!("{base}/Sessions/Playing/Progress"),
                    serde_json::json!({
                        "ItemId": item_id,
                        "PositionTicks": position_ticks,
                        "IsPaused": report.is_paused,
                        "CanSeek": true,
                        "PlayMethod": "DirectStream",
                        "EventName": "timeupdate",
                    }),
                )
            };

            let body = serde_json::to_vec(&payload).map_err(|e| e.to_string())?;
            let resp = client
                .post(&endpoint)
                .header("Authorization", &auth)
                .header("Content-Type", "application/json")
                .timeout(PLAYBACK_REPORT_TIMEOUT)
                .body(body)
                .send()
                .await
                .map_err(format_reqwest_error)?;
            if !resp.status().is_success() {
                return Err(format_http_status_err(
                    &src.protocol.to_uppercase(),
                    resp.status(),
                ));
            }
            let _ = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES).await?;
            Ok(())
        })
    }
}

/// Extracts a Jellyfin/Emby item ID from a playback URL such as
/// `{base}/Videos/{itemId}/stream?static=true`, `{base}/Audio/{itemId}/stream?static=true`,
/// or `{base}/Items/{itemId}/...`.
pub fn extract_item_id_from_url(raw_url: &str) -> Option<String> {
    let parsed = url::Url::parse(raw_url.trim()).ok()?;
    let segs: Vec<&str> = parsed.path_segments()?.filter(|s| !s.is_empty()).collect();
    for pair in segs.windows(2) {
        if pair[0].eq_ignore_ascii_case("Videos")
            || pair[0].eq_ignore_ascii_case("Audio")
            || pair[0].eq_ignore_ascii_case("Items")
        {
            let decoded = urlencoding::decode(pair[1])
                .map(|c| c.into_owned())
                .unwrap_or_else(|_| pair[1].to_string());
            let trimmed = decoded.trim();
            if !trimmed.is_empty()
                && !trimmed.contains('/')
                && !trimmed.contains('\\')
                && !trimmed.contains("..")
            {
                return Some(trimmed.to_string());
            }
        }
    }
    None
}

fn jellyfin_language_code(lang: &str) -> Option<&'static str> {
    match lang.trim().to_ascii_lowercase().as_str() {
        "" | "all" | "*" => None,
        "zh" | "zh-cn" | "zh-hans" | "zh-tw" | "zh-hant" | "chi" | "zho" => Some("chi"),
        "en" | "en-us" | "en-gb" | "eng" => Some("eng"),
        "ja" | "jp" | "jpn" => Some("jpn"),
        "ko" | "kr" | "kor" => Some("kor"),
        "fr" | "fre" | "fra" => Some("fre"),
        "de" | "ger" | "deu" => Some("ger"),
        "es" | "spa" => Some("spa"),
        "ru" | "rus" => Some("rus"),
        _ => None,
    }
}

fn normalize_subtitle_format_from_codec(codec: &str) -> Option<&'static str> {
    match codec.trim().to_ascii_lowercase().as_str() {
        "subrip" | "srt" => Some("srt"),
        "ass" => Some("ass"),
        "ssa" => Some("ssa"),
        "webvtt" | "vtt" => Some("vtt"),
        "sub" | "microdvd" => Some("sub"),
        _ => None,
    }
}

fn language_matches_filter(candidate_lang: &str, filter_lang: &str) -> bool {
    let f = filter_lang.trim().to_ascii_lowercase();
    if f.is_empty() || f == "all" || f == "*" {
        return true;
    }
    let c = candidate_lang.trim().to_ascii_lowercase();
    if c.is_empty() {
        return false;
    }
    if c == f || c.starts_with(&format!("{f}-")) {
        return true;
    }
    match f.as_str() {
        "zh" | "chi" | "zho" => matches!(
            c.as_str(),
            "zh" | "chi" | "zho" | "chs" | "cht" | "zh-cn" | "zh-tw" | "zh-hans" | "zh-hant"
        ),
        "en" | "eng" => matches!(c.as_str(), "en" | "eng" | "en-us" | "en-gb"),
        "ja" | "jpn" => matches!(c.as_str(), "ja" | "jp" | "jpn"),
        "ko" | "kor" => matches!(c.as_str(), "ko" | "kr" | "kor"),
        _ => false,
    }
}

/// Lists server-hosted subtitle streams and (when supported) remote subtitle search results
/// for a Jellyfin/Emby item using existing Hub server credentials via `Authorization` header.
/// Never leaks server tokens into returned candidates, URLs, or error messages.
pub async fn list_and_search_subtitles(
    src: &RemoteSource,
    item_id: &str,
    language: &str,
    limit: usize,
) -> Result<Vec<crate::providers::subtitles::SubtitleCandidate>, String> {
    if src.secret.is_empty() {
        return Err("Jellyfin / Emby 未配置 API Key 或 Access Token".into());
    }
    let clean_item_id = item_id.trim();
    if clean_item_id.is_empty()
        || clean_item_id.contains('/')
        || clean_item_id.contains('\\')
        || clean_item_id.contains("..")
    {
        return Err("无效的 Jellyfin / Emby 媒体项 ID".into());
    }

    let base = src.url.trim_end_matches('/');
    let client = client_for_url(base);
    let auth = jellyfin_auth_header_value(&src.secret);
    let enc_item = urlencoding::encode(clean_item_id);
    let provider_id = if src.protocol.eq_ignore_ascii_case("emby") {
        "emby"
    } else {
        "jellyfin"
    };
    let provider_label = if provider_id == "emby" {
        "Emby"
    } else {
        "Jellyfin"
    };

    let mut out = Vec::new();

    // 1. Fetch item metadata to list existing server-hosted subtitle streams
    let item_url = format!("{base}/Items?Ids={enc_item}&Fields=MediaSources");
    let resp = client
        .get(&item_url)
        .header("Authorization", &auth)
        .timeout(crate::providers::subtitles::SUBTITLE_HTTP_TIMEOUT)
        .send()
        .await
        .map_err(format_reqwest_error)?;
    if !resp.status().is_success() {
        return Err(format_http_status_err(provider_label, resp.status()));
    }
    let bytes = read_body_bounded(resp, crate::providers::subtitles::MAX_SUBTITLE_BYTES).await?;
    let json: serde_json::Value = serde_json::from_slice(&bytes)
        .map_err(|e| format!("{provider_label} 响应解析失败: {e}"))?;

    if let Some(items) = json.get("Items").and_then(|v| v.as_array())
        && let Some(item) = items.first()
    {
        let item_name = item
            .get("Name")
            .and_then(|v| v.as_str())
            .unwrap_or("Subtitle");
        if let Some(sources) = item.get("MediaSources").and_then(|v| v.as_array()) {
            for ms in sources {
                let media_source_id = ms
                    .get("Id")
                    .and_then(|v| v.as_str())
                    .unwrap_or(clean_item_id);
                if let Some(streams) = ms.get("MediaStreams").and_then(|v| v.as_array()) {
                    for stream in streams {
                        let stype = stream.get("Type").and_then(|v| v.as_str()).unwrap_or("");
                        if !stype.eq_ignore_ascii_case("Subtitle") {
                            continue;
                        }
                        let Some(stream_index) = stream.get("Index").and_then(|v| v.as_i64())
                        else {
                            continue;
                        };
                        let codec = stream.get("Codec").and_then(|v| v.as_str()).unwrap_or("");
                        let Some(format) = normalize_subtitle_format_from_codec(codec) else {
                            continue;
                        };
                        let stream_lang = stream
                            .get("Language")
                            .and_then(|v| v.as_str())
                            .unwrap_or("und");
                        if !language_matches_filter(stream_lang, language) {
                            continue;
                        }
                        let display_title = stream
                            .get("DisplayTitle")
                            .or_else(|| stream.get("Title"))
                            .and_then(|v| v.as_str())
                            .filter(|s| !s.trim().is_empty())
                            .unwrap_or(item_name);
                        let is_external = stream
                            .get("IsExternal")
                            .and_then(|v| v.as_bool())
                            .unwrap_or(false);
                        let is_forced = stream
                            .get("IsForced")
                            .and_then(|v| v.as_bool())
                            .unwrap_or(false);
                        let filename = format!("{item_name}.{stream_lang}.{stream_index}.{format}");
                        out.push(crate::providers::subtitles::SubtitleCandidate {
                            id: format!("stream:{media_source_id}:{stream_index}"),
                            provider: provider_id.to_string(),
                            provider_name: format!(
                                "{provider_label} ({})",
                                if is_external { "外挂" } else { "服务端" }
                            ),
                            title: display_title.to_string(),
                            language: stream_lang.to_string(),
                            format: format.to_string(),
                            filename,
                            source_id: Some(src.id),
                            item_id: Some(clean_item_id.to_string()),
                            media_source_id: Some(media_source_id.to_string()),
                            stream_index: Some(stream_index),
                            remote_subtitle_id: None,
                            download_count: 0,
                            rating: 0.0,
                            hash_match: true,
                            hearing_impaired: false,
                            forced: is_forced,
                            score: if is_external { 120.0 } else { 110.0 },
                        });
                    }
                }
            }
        }
    }

    // 2. Also query Jellyfin/Emby RemoteSearch/Subtitles endpoint if a language is given (or default "eng"/"chi")
    let remote_lang = jellyfin_language_code(language).unwrap_or("eng");
    let remote_url = format!("{base}/Items/{enc_item}/RemoteSearch/Subtitles/{remote_lang}");
    if let Ok(remote_resp) = client
        .get(&remote_url)
        .header("Authorization", &auth)
        .timeout(crate::providers::subtitles::SUBTITLE_HTTP_TIMEOUT)
        .send()
        .await
        && remote_resp.status().is_success()
        && let Ok(rbytes) =
            read_body_bounded(remote_resp, crate::providers::subtitles::MAX_SUBTITLE_BYTES).await
        && let Ok(arr) = serde_json::from_slice::<Vec<serde_json::Value>>(&rbytes)
    {
        for entry in arr {
            let Some(remote_id) = entry
                .get("Id")
                .and_then(|v| v.as_str())
                .filter(|s| !s.trim().is_empty())
            else {
                continue;
            };
            let raw_fmt = entry
                .get("Format")
                .and_then(|v| v.as_str())
                .unwrap_or("srt");
            let Some(format) = normalize_subtitle_format_from_codec(raw_fmt) else {
                continue;
            };
            let name = entry
                .get("Name")
                .and_then(|v| v.as_str())
                .filter(|s| !s.trim().is_empty())
                .unwrap_or("Remote Subtitle");
            let entry_lang = entry
                .get("ThreeLetterISOLanguageName")
                .and_then(|v| v.as_str())
                .unwrap_or(remote_lang);
            let downloads = entry
                .get("DownloadCount")
                .and_then(|v| v.as_u64())
                .unwrap_or(0);
            let rating = entry
                .get("CommunityRating")
                .and_then(|v| v.as_f64())
                .unwrap_or(0.0);
            let is_hash_match = entry
                .get("IsHashMatch")
                .and_then(|v| v.as_bool())
                .unwrap_or(false);
            let filename = if name.to_ascii_lowercase().ends_with(&format!(".{format}")) {
                name.to_string()
            } else {
                format!("{name}.{format}")
            };
            let score = 80.0
                + if is_hash_match { 20.0 } else { 0.0 }
                + (downloads as f64).min(1000.0) * 0.01
                + rating.clamp(0.0, 10.0);
            out.push(crate::providers::subtitles::SubtitleCandidate {
                id: format!("remote:{remote_id}"),
                provider: provider_id.to_string(),
                provider_name: format!("{provider_label} 远程搜索"),
                title: name.to_string(),
                language: entry_lang.to_string(),
                format: format.to_string(),
                filename,
                source_id: Some(src.id),
                item_id: Some(clean_item_id.to_string()),
                media_source_id: None,
                stream_index: None,
                remote_subtitle_id: Some(remote_id.to_string()),
                download_count: downloads,
                rating,
                hash_match: is_hash_match,
                hearing_impaired: false,
                forced: false,
                score,
            });
        }
    }

    out.sort_by(|a, b| {
        b.score
            .partial_cmp(&a.score)
            .unwrap_or(std::cmp::Ordering::Equal)
            .then_with(|| a.title.to_lowercase().cmp(&b.title.to_lowercase()))
    });
    out.truncate(limit.clamp(1, 50));
    Ok(out)
}

/// Downloads a Jellyfin/Emby subtitle (either a server-hosted MediaStream or a remote search
/// subtitle via `/Providers/Subtitles/Subtitles/{id}`) using existing Hub credentials and
/// bounded 4 MiB transfer. Never leaks server tokens in URLs or errors.
pub async fn download_subtitle_bytes(
    src: &RemoteSource,
    req: &crate::providers::subtitles::SubtitleDownloadRequest,
) -> Result<(Vec<u8>, String, String), String> {
    if src.secret.is_empty() {
        return Err("Jellyfin / Emby 未配置 API Key 或 Access Token".into());
    }
    let base = src.url.trim_end_matches('/');
    let client = client_for_url(base);
    let auth = jellyfin_auth_header_value(&src.secret);
    let provider_label = if src.protocol.eq_ignore_ascii_case("emby") {
        "Emby"
    } else {
        "Jellyfin"
    };

    let format = crate::providers::subtitles::validate_subtitle_extension(&req.format)?;

    let endpoint = if let Some(remote_id) = req
        .remote_subtitle_id
        .as_deref()
        .map(str::trim)
        .filter(|s| !s.is_empty())
    {
        if remote_id.contains('/') || remote_id.contains('\\') || remote_id.contains("..") {
            return Err("非法的远程字幕 ID".into());
        }
        format!(
            "{base}/Providers/Subtitles/Subtitles/{}",
            urlencoding::encode(remote_id)
        )
    } else {
        let item_id = req
            .item_id
            .as_deref()
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .ok_or_else(|| "缺少 Jellyfin / Emby 媒体项 ID".to_string())?;
        let media_source_id = req
            .media_source_id
            .as_deref()
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .unwrap_or(item_id);
        let stream_index = req
            .stream_index
            .ok_or_else(|| "缺少 Jellyfin / Emby 字幕流索引".to_string())?;
        if item_id.contains('/')
            || item_id.contains('\\')
            || item_id.contains("..")
            || media_source_id.contains('/')
            || media_source_id.contains('\\')
            || media_source_id.contains("..")
        {
            return Err("非法的 Jellyfin / Emby 路径参数".into());
        }
        format!(
            "{base}/Videos/{}/{}/Subtitles/{stream_index}/Stream.{format}",
            urlencoding::encode(item_id),
            urlencoding::encode(media_source_id)
        )
    };

    let resp = client
        .get(&endpoint)
        .header("Authorization", &auth)
        .timeout(crate::providers::subtitles::SUBTITLE_HTTP_TIMEOUT)
        .send()
        .await
        .map_err(format_reqwest_error)?;
    if !resp.status().is_success() {
        return Err(format_http_status_err(provider_label, resp.status()));
    }
    let bytes = read_body_bounded(resp, crate::providers::subtitles::MAX_SUBTITLE_BYTES).await?;
    let suggested_name = if req.filename.trim().is_empty() {
        format!("jellyfin_sub.{format}")
    } else {
        req.filename.clone()
    };
    Ok((bytes, suggested_name, format.to_string()))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::providers::{auth_headers_for_source, browse_source, report_playback, test_source};
    use std::sync::{Arc, Mutex};
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::net::TcpListener;

    fn sample_jellyfin_source(protocol: &str, url: String, token: &str) -> RemoteSource {
        RemoteSource {
            id: 21,
            name: "Living Room Jellyfin".into(),
            protocol: protocol.into(),
            url,
            username: "viewer".into(),
            secret: token.into(),
            has_secret: !token.is_empty(),
            secret_storage: "memory".into(),
            online: false,
            last_error: String::new(),
        }
    }

    #[tokio::test]
    async fn jellyfin_emby_provider_test_browse_auth_headers_and_report_playback_ticks() {
        let recorded: Arc<Mutex<Vec<(String, String)>>> = Arc::new(Mutex::new(Vec::new()));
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
                    let mut buf = [0u8; 8192];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    if n == 0 {
                        return;
                    }
                    let raw = String::from_utf8_lossy(&buf[..n]).to_string();
                    let (head, body_part) = raw.split_once("\r\n\r\n").unwrap_or((&raw, ""));
                    let first_line = head.lines().next().unwrap_or("");
                    let method = first_line.split_whitespace().next().unwrap_or("GET");
                    let path = first_line.split_whitespace().nth(1).unwrap_or("/");

                    let has_token = head.lines().any(|l| {
                        l.to_ascii_lowercase().starts_with("authorization:")
                            && l.contains("Token=\"JfSecretKey777\"")
                    });
                    if !has_token {
                        let _ = sock
                            .write_all(
                                b"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                            )
                            .await;
                        return;
                    }

                    rec.lock()
                        .unwrap()
                        .push((format!("{method} {path}"), body_part.to_string()));

                    if method == "POST" && path.starts_with("/Sessions/Playing") {
                        let _ = sock
                            .write_all(
                                b"HTTP/1.1 204 No Content\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                            )
                            .await;
                        return;
                    }

                    let resp_body = if path == "/Users/Me" {
                        r#"{"Id":"user-1","Name":"viewer"}"#
                    } else if path.starts_with("/Items?") {
                        r#"{"TotalRecordCount":1,"Items":[{"Id":"ep-101","Name":"Pilot","Type":"Episode","IsFolder":false,"RunTimeTicks":36000000000,"MediaSources":[{"Size":1073741824}]}]}"#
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
                        resp_body.len(),
                        resp_body
                    );
                    let _ = sock.write_all(resp.as_bytes()).await;
                });
            }
        });

        let base = format!("http://{addr}");
        let src = sample_jellyfin_source("jellyfin", base.clone(), "JfSecretKey777");

        // 1. Test connection
        let msg = test_source(&src).await.unwrap();
        assert!(msg.contains("JELLYFIN"), "got: {msg}");

        // 2. Browse items & verify credential-free play_url
        let entries = browse_source(&src, "").await.unwrap();
        assert_eq!(entries.len(), 1);
        let ep = &entries[0];
        assert_eq!(ep.name, "Pilot");
        assert!(!ep.play_url.contains("JfSecretKey777"));
        assert!(!ep.http_headers.is_empty());

        // 3. auth_headers_for_source origin & base-path scoping
        let scoped = sample_jellyfin_source("emby", format!("{base}/emby"), "JfSecretKey777");
        assert_eq!(
            auth_headers_for_source(&scoped, &format!("{base}/emby/Videos/ep-101/stream")).len(),
            1
        );
        assert!(
            auth_headers_for_source(&scoped, &format!("{base}/other/Videos/ep-101/stream"))
                .is_empty()
        );

        // 4. report_playback: Start, Progress, Stop with 100-nanosecond ticks
        for (event, pos, completed) in [
            (PlaybackEventKind::Start, 12.5, false),
            (PlaybackEventKind::Progress, 65.0, false),
            (PlaybackEventKind::Stop, 3590.0, true),
        ] {
            let rep = PlaybackReport {
                item_path: ep.play_url.clone(),
                position_sec: pos,
                duration_sec: 3600.0,
                completed,
                event,
                is_paused: false,
            };
            report_playback(&src, &rep).await.unwrap();
        }

        let calls = recorded.lock().unwrap();
        let (_, start_body) = calls
            .iter()
            .find(|(k, _)| k == "POST /Sessions/Playing")
            .expect("Expected POST /Sessions/Playing");
        let start_json: serde_json::Value = serde_json::from_str(start_body).unwrap();
        assert_eq!(start_json["ItemId"], "ep-101");
        assert_eq!(start_json["PositionTicks"], 125_000_000u64);

        let (_, prog_body) = calls
            .iter()
            .find(|(k, _)| k == "POST /Sessions/Playing/Progress")
            .expect("Expected POST /Sessions/Playing/Progress");
        let prog_json: serde_json::Value = serde_json::from_str(prog_body).unwrap();
        assert_eq!(prog_json["ItemId"], "ep-101");
        assert_eq!(prog_json["PositionTicks"], 650_000_000u64);

        let (_, stop_body) = calls
            .iter()
            .find(|(k, _)| k == "POST /Sessions/Playing/Stopped")
            .expect("Expected POST /Sessions/Playing/Stopped");
        let stop_json: serde_json::Value = serde_json::from_str(stop_body).unwrap();
        assert_eq!(stop_json["ItemId"], "ep-101");
        assert_eq!(stop_json["PositionTicks"], 35_900_000_000u64);

        srv.abort();
    }
}
