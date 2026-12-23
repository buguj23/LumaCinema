use crate::db::RemoteSource;
use base64::Engine;
use reqwest::Method;
use serde::Serialize;
use std::time::Duration;
use url::Url;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RemoteEntry {
    pub name: String,
    pub path: String,
    /// Credential-free playback URL (NEVER embeds user:pass@ or ?api_key=!)
    pub play_url: String,
    /// Ephemeral HTTP headers passed strictly in-memory to mpv http-header-fields
    pub http_headers: Vec<String>,
    pub is_dir: bool,
    pub size_bytes: u64,
}

fn build_client() -> reqwest::Client {
    reqwest::Client::builder()
        .timeout(Duration::from_secs(10))
        .user_agent("LumaCinema/0.2")
        .build()
        .unwrap_or_else(|_| reqwest::Client::new())
}

fn encode_subpath_segments(subpath: &str) -> String {
    subpath
        .trim_matches('/')
        .split('/')
        .filter(|s| !s.is_empty())
        .map(|seg| urlencoding::encode(seg).into_owned())
        .collect::<Vec<_>>()
        .join("/")
}

fn webdav_auth_headers(user: &str, pass: &str) -> Vec<String> {
    if user.is_empty() && pass.is_empty() {
        return Vec::new();
    }
    let encoded = base64::engine::general_purpose::STANDARD.encode(format!("{user}:{pass}"));
    vec![format!("Authorization: Basic {encoded}")]
}

fn jellyfin_auth_headers(secret: &str) -> Vec<String> {
    if secret.is_empty() {
        return Vec::new();
    }
    vec![format!("X-Emby-Token: {secret}")]
}

pub async fn test_source(src: &RemoteSource) -> Result<String, String> {
    let client = build_client();
    let base = src.url.trim_end_matches('/');

    match src.protocol.as_str() {
        "webdav" => {
            let propfind = Method::from_bytes(b"PROPFIND").map_err(|e| e.to_string())?;
            let mut req = client.request(propfind, format!("{base}/")).header("Depth", "0");
            if !src.username.is_empty() || !src.secret.is_empty() {
                req = req.basic_auth(&src.username, Some(&src.secret));
            }
            let resp = req.send().await.map_err(|e| e.to_string())?;
            if resp.status().is_success() || resp.status().as_u16() == 207 {
                Ok("WebDAV 连接正常 (207 Multi-Status)".into())
            } else {
                Err(format!("WebDAV HTTP {}", resp.status()))
            }
        }
        "jellyfin" | "emby" => {
            let mut req = client.get(format!("{base}/System/Info/Public"));
            if !src.secret.is_empty() {
                req = req.header("X-Emby-Token", &src.secret);
            }
            let resp = req.send().await.map_err(|e| e.to_string())?;
            if resp.status().is_success() {
                Ok(format!("{} 服务器在线", src.protocol.to_uppercase()))
            } else {
                Err(format!("HTTP {}", resp.status()))
            }
        }
        "http" => {
            let resp = client.head(base).send().await.map_err(|e| e.to_string())?;
            if resp.status().is_success() || resp.status().as_u16() == 405 {
                Ok("HTTP 源可达".into())
            } else {
                Err(format!("HTTP {}", resp.status()))
            }
        }
        other => Err(format!(
            "协议 {} 请通过本地挂载或 OpenList WebDAV 接入",
            other.to_uppercase()
        )),
    }
}

async fn discover_jellyfin_user_id(client: &reqwest::Client, base: &str, token: &str, preferred_user: &str) -> Option<String> {
    let resp = client
        .get(format!("{base}/Users"))
        .header("X-Emby-Token", token)
        .send()
        .await
        .ok()?;
    if !resp.status().is_success() {
        return None;
    }
    let users: serde_json::Value = resp.json().await.ok()?;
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

pub async fn browse_source(src: &RemoteSource, subpath: &str) -> Result<Vec<RemoteEntry>, String> {
    let client = build_client();
    let base = src.url.trim_end_matches('/');

    match src.protocol.as_str() {
        "webdav" => {
            let clean_sub = subpath.trim_matches('/');
            let encoded_sub = encode_subpath_segments(clean_sub);
            let target = if encoded_sub.is_empty() {
                format!("{base}/")
            } else {
                format!("{base}/{encoded_sub}/")
            };
            let propfind = Method::from_bytes(b"PROPFIND").map_err(|e| e.to_string())?;
            let mut req = client.request(propfind, &target).header("Depth", "1");
            if !src.username.is_empty() || !src.secret.is_empty() {
                req = req.basic_auth(&src.username, Some(&src.secret));
            }
            let resp = req.send().await.map_err(|e| e.to_string())?;
            if !resp.status().is_success() && resp.status().as_u16() != 207 {
                return Err(format!("WebDAV PROPFIND failed: HTTP {}", resp.status()));
            }
            let xml = resp.text().await.map_err(|e| e.to_string())?;
            parse_webdav_multistatus(&xml, base, clean_sub, &src.username, &src.secret)
        }
        "jellyfin" | "emby" => {
            if src.secret.is_empty() {
                return Err("请在添加服务器时填写 API Key / Access Token".into());
            }
            let user_id = discover_jellyfin_user_id(&client, base, &src.secret, &src.username).await;
            let parent_q = if subpath.trim().is_empty() {
                String::new()
            } else {
                format!("&ParentId={}", urlencoding::encode(subpath.trim()))
            };
            let endpoint = match &user_id {
                Some(uid) => format!(
                    "{base}/Users/{uid}/Items?Recursive=false&IncludeItemTypes=Folder,CollectionFolder,Movie,Series,Season,Episode{parent_q}&Limit=200"
                ),
                None => format!(
                    "{base}/Items?Recursive=false&IncludeItemTypes=Folder,CollectionFolder,Movie,Series,Season,Episode{parent_q}&Limit=200"
                ),
            };
            let resp = client
                .get(&endpoint)
                .header("X-Emby-Token", &src.secret)
                .send()
                .await
                .map_err(|e| e.to_string())?;
            if !resp.status().is_success() {
                return Err(format!("Jellyfin/Emby HTTP {}", resp.status()));
            }
            let json: serde_json::Value = resp.json().await.map_err(|e| e.to_string())?;
            let headers = jellyfin_auth_headers(&src.secret);
            let mut out = Vec::new();
            if let Some(arr) = json.get("Items").and_then(|v| v.as_array()) {
                for item in arr {
                    let id = item.get("Id").and_then(|v| v.as_str()).unwrap_or("");
                    let name = item.get("Name").and_then(|v| v.as_str()).unwrap_or("Untitled");
                    let is_folder = item.get("IsFolder").and_then(|v| v.as_bool()).unwrap_or(false);
                    // Clean credential-free play URL: token is passed strictly via X-Emby-Token header!
                    let play_url = if is_folder {
                        String::new()
                    } else {
                        format!("{base}/Videos/{id}/stream?static=true")
                    };
                    out.push(RemoteEntry {
                        name: name.to_string(),
                        path: id.to_string(),
                        play_url,
                        http_headers: if is_folder { Vec::new() } else { headers.clone() },
                        is_dir: is_folder,
                        size_bytes: 0,
                    });
                }
            }
            out.sort_by(|a, b| {
                b.is_dir
                    .cmp(&a.is_dir)
                    .then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase()))
            });
            Ok(out)
        }
        _ => Err("仅 WebDAV / OpenList 与 Jellyfin / Emby 支持远程目录浏览".into()),
    }
}

pub async fn fetch_text_url(url: &str) -> Result<String, String> {
    let client = build_client();
    let resp = client.get(url).send().await.map_err(|e| e.to_string())?;
    if !resp.status().is_success() {
        return Err(format!("HTTP {}", resp.status()));
    }
    resp.text().await.map_err(|e| e.to_string())
}

/// Namespace-agnostic, UTF-8-safe WebDAV PROPFIND multistatus parser built on `roxmltree`.
/// - Handles any XML namespace prefix (`D:`, `d:`, `lp1:`, `ns0:`, default `DAV:`)
/// - Decodes XML entities (`&amp;`, `&lt;`, etc.) cleanly
/// - Normalizes both relative and absolute `<href>` values without self-nesting loops
/// - Never embeds plaintext credentials into `play_url` (passes them via `http_headers`)
pub fn parse_webdav_multistatus(
    xml: &str,
    base_url: &str,
    current_sub: &str,
    user: &str,
    pass: &str,
) -> Result<Vec<RemoteEntry>, String> {
    let doc = roxmltree::Document::parse(xml).map_err(|e| format!("WebDAV XML 解析失败: {e}"))?;
    let base_parsed = Url::parse(base_url).map_err(|e| format!("无效 WebDAV URL: {e}"))?;
    let origin = base_parsed.origin().ascii_serialization();
    let base_path_decoded = urlencoding::decode(base_parsed.path())
        .map(|c| c.into_owned())
        .unwrap_or_else(|_| base_parsed.path().to_string());
    let base_norm = base_path_decoded.trim_matches('/');
    let sub_norm = current_sub.trim_matches('/');
    let self_norm = match (base_norm.is_empty(), sub_norm.is_empty()) {
        (true, true) => String::new(),
        (false, true) => base_norm.to_string(),
        (true, false) => sub_norm.to_string(),
        (false, false) => format!("{base_norm}/{sub_norm}"),
    };

    let headers = webdav_auth_headers(user, pass);
    let mut entries = Vec::new();

    for resp_node in doc
        .descendants()
        .filter(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("response"))
    {
        let href_raw = match resp_node
            .descendants()
            .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("href"))
            .and_then(|n| n.text())
        {
            Some(t) => t.trim(),
            None => continue,
        };
        if href_raw.is_empty() {
            continue;
        }

        // Extract path component cleanly whether href is absolute (http://host/dav/a) or relative (/dav/a)
        let (href_path_raw, resolved_base) = if let Ok(abs) = Url::parse(href_raw) {
            let mut clean_abs = abs.clone();
            let _ = clean_abs.set_username("");
            let _ = clean_abs.set_password(None);
            (abs.path().to_string(), Some(clean_abs.origin().ascii_serialization()))
        } else {
            (href_raw.to_string(), None)
        };

        let decoded_path = urlencoding::decode(&href_path_raw)
            .map(|c| c.into_owned())
            .unwrap_or_else(|_| href_path_raw.clone());
        let decoded_norm = decoded_path.trim_matches('/');

        // Skip the directory itself (prevents infinite self-nesting even with absolute href!)
        if decoded_norm == self_norm || decoded_norm.is_empty() {
            continue;
        }

        let has_collection = resp_node.descendants().any(|n| {
            n.is_element() && n.tag_name().name().eq_ignore_ascii_case("collection")
        });
        let is_dir = has_collection || href_path_raw.ends_with('/');

        let display_name = resp_node
            .descendants()
            .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("displayname"))
            .and_then(|n| n.text())
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .map(str::to_string);

        let fallback_name = decoded_norm.rsplit('/').next().unwrap_or("").trim().to_string();
        let name = display_name.unwrap_or(fallback_name);
        if name.is_empty() {
            continue;
        }

        // Compute decoded relative path under base_url (for browsing subdirectories cleanly)
        let rel_path = if !base_norm.is_empty() {
            decoded_norm
                .strip_prefix(base_norm)
                .unwrap_or(decoded_norm)
                .trim_matches('/')
                .to_string()
        } else {
            decoded_norm.to_string()
        };

        // Re-encode each decoded path segment cleanly so entities like `&` become `%26` (never 404!)
        let encoded_full_path = decoded_norm
            .split('/')
            .filter(|s| !s.is_empty())
            .map(|seg| urlencoding::encode(seg).into_owned())
            .collect::<Vec<_>>()
            .join("/");

        let effective_origin = resolved_base.as_deref().unwrap_or(&origin);
        let play_url = if is_dir {
            String::new()
        } else {
            format!("{effective_origin}/{encoded_full_path}")
        };

        let size_bytes = resp_node
            .descendants()
            .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("getcontentlength"))
            .and_then(|n| n.text())
            .and_then(|s| s.trim().parse::<u64>().ok())
            .unwrap_or(0);

        entries.push(RemoteEntry {
            name,
            path: rel_path,
            play_url,
            http_headers: if is_dir { Vec::new() } else { headers.clone() },
            is_dir,
            size_bytes,
        });
    }

    entries.sort_by(|a, b| {
        b.is_dir
            .cmp(&a.is_dir)
            .then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase()))
    });
    Ok(entries)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn webdav_utf8_no_panic_after_short_response_tag() {
        // Previously panicked when `</response>` (11 bytes) was sliced with +13 into '中'!
        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
<multistatus xmlns="DAV:"><response><href>/dav/</href><propstat><prop><resourcetype><collection/></resourcetype></prop></propstat></response><!--中文注释--><response><href>/dav/%E4%B8%AD%E6%96%87%E7%94%B5%E5%BD%B1.mkv</href><propstat><prop><getcontentlength>12345</getcontentlength></prop></propstat></response></multistatus>"#;
        let res = parse_webdav_multistatus(xml, "http://127.0.0.1:5244/dav", "", "alice", "s3cr3t").unwrap();
        assert_eq!(res.len(), 1);
        assert_eq!(res[0].name, "中文电影.mkv");
        assert_eq!(res[0].size_bytes, 12345);
        assert!(!res[0].play_url.contains("s3cr3t"), "Credentials leaked into play_url!");
        assert!(!res[0].play_url.contains("alice"), "Username leaked into play_url!");
        assert_eq!(res[0].http_headers.len(), 1);
        assert!(res[0].http_headers[0].starts_with("Authorization: Basic "));
    }

    #[test]
    fn webdav_absolute_href_entities_and_lp1_namespace() {
        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
<D:multistatus xmlns:D="DAV:" xmlns:lp1="DAV:" xmlns:ns0="DAV:">
  <D:response>
    <D:href>http://127.0.0.1:8080/abs/</D:href>
    <D:propstat><D:prop><lp1:resourcetype><ns0:collection/></lp1:resourcetype></D:prop></D:propstat>
  </D:response>
  <D:response>
    <D:href>http://127.0.0.1:8080/abs/Movie%20&amp;%202.mkv</D:href>
    <D:propstat><D:prop><lp1:getcontentlength>999999</lp1:getcontentlength><lp1:resourcetype/></D:prop></D:propstat>
  </D:response>
</D:multistatus>"#;
        let res = parse_webdav_multistatus(xml, "http://127.0.0.1:8080/abs", "", "u", "p").unwrap();
        // Self directory /abs/ MUST be filtered out (no infinite self-nesting!)
        assert_eq!(res.len(), 1);
        assert_eq!(res[0].name, "Movie & 2.mkv");
        assert_eq!(res[0].size_bytes, 999999);
        assert_eq!(res[0].play_url, "http://127.0.0.1:8080/abs/Movie%20%26%202.mkv");
        assert_eq!(res[0].http_headers.len(), 1);
    }
}
