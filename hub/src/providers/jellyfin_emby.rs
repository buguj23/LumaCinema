//! Jellyfin & Emby remote media server provider.

use crate::db::RemoteSource;
use crate::media_io::BoxFuture;
use crate::providers::{
    MAX_HTTP_RESPONSE_BYTES, MediaProvider, RemoteEntry, client_for_url, format_http_status_err,
    format_reqwest_error, read_body_bounded,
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
}
