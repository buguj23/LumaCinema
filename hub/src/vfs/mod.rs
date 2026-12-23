use crate::db::RemoteSource;
use reqwest::Method;
use serde::Serialize;
use std::time::Duration;

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct RemoteEntry {
    pub name: String,
    pub path: String,
    pub play_url: String,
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

pub async fn test_source(src: &RemoteSource) -> Result<String, String> {
    let client = build_client();
    let base = src.url.trim_end_matches('/');

    match src.protocol.as_str() {
        "webdav" => {
            let mut req = client.request(Method::from_bytes(b"PROPFIND").unwrap(), format!("{}/", base))
                .header("Depth", "0");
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
            let mut req = client.get(format!("{}/System/Info/Public", base));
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
        other => Err(format!("协议 {} 请通过本地挂载或 OpenList WebDAV 接入", other.to_uppercase())),
    }
}

pub async fn browse_source(src: &RemoteSource, subpath: &str) -> Result<Vec<RemoteEntry>, String> {
    let client = build_client();
    let base = src.url.trim_end_matches('/');

    match src.protocol.as_str() {
        "webdav" => {
            let clean_sub = subpath.trim_matches('/');
            let target = if clean_sub.is_empty() {
                format!("{}/", base)
            } else {
                format!("{}/{}/", base, clean_sub)
            };
            let mut req = client.request(Method::from_bytes(b"PROPFIND").unwrap(), &target)
                .header("Depth", "1");
            if !src.username.is_empty() || !src.secret.is_empty() {
                req = req.basic_auth(&src.username, Some(&src.secret));
            }
            let resp = req.send().await.map_err(|e| e.to_string())?;
            if !resp.status().is_success() && resp.status().as_u16() != 207 {
                return Err(format!("WebDAV PROPFIND failed: HTTP {}", resp.status()));
            }
            let xml = resp.text().await.map_err(|e| e.to_string())?;
            Ok(parse_webdav_multistatus(&xml, base, clean_sub, &src.username, &src.secret))
        }
        "jellyfin" | "emby" => {
            if src.secret.is_empty() {
                return Err("请在添加服务器时填写 API Key / Access Token".into());
            }
            let parent_q = if subpath.trim().is_empty() {
                String::new()
            } else {
                format!("&ParentId={}", urlencoding::encode(subpath.trim()))
            };
            let url = format!("{}/Items?Recursive=false&IncludeItemTypes=Folder,CollectionFolder,Movie,Series,Season,Episode{}&Limit=200", base, parent_q);
            let resp = client.get(&url).header("X-Emby-Token", &src.secret).send().await.map_err(|e| e.to_string())?;
            if !resp.status().is_success() {
                return Err(format!("Jellyfin/Emby HTTP {}", resp.status()));
            }
            let json: serde_json::Value = resp.json().await.map_err(|e| e.to_string())?;
            let mut out = Vec::new();
            if let Some(arr) = json.get("Items").and_then(|v| v.as_array()) {
                for item in arr {
                    let id = item.get("Id").and_then(|v| v.as_str()).unwrap_or("");
                    let name = item.get("Name").and_then(|v| v.as_str()).unwrap_or("Untitled");
                    let is_folder = item.get("IsFolder").and_then(|v| v.as_bool()).unwrap_or(false);
                    let play_url = if is_folder {
                        String::new()
                    } else {
                        format!("{}/Videos/{}/stream?static=true&api_key={}", base, id, urlencoding::encode(&src.secret))
                    };
                    out.push(RemoteEntry {
                        name: name.to_string(),
                        path: id.to_string(),
                        play_url,
                        is_dir: is_folder,
                        size_bytes: 0,
                    });
                }
            }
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

fn parse_webdav_multistatus(xml: &str, base_url: &str, current_sub: &str, user: &str, pass: &str) -> Vec<RemoteEntry> {
    let mut entries = Vec::new();
    let lower = xml.to_ascii_lowercase();
    let mut cursor = 0usize;

    // Extract origin (scheme://host[:port]) so href paths resolve cleanly
    let origin = if let Some(scheme_end) = base_url.find("://") {
        let rest = &base_url[scheme_end + 3..];
        let host_end = rest.find('/').unwrap_or(rest.len());
        &base_url[..scheme_end + 3 + host_end]
    } else {
        base_url
    };

    let auth_prefix = if !user.is_empty() {
        if let Some(pos) = origin.find("://") {
            format!(
                "{}://{}:{}@{}",
                &origin[..pos],
                urlencoding::encode(user),
                urlencoding::encode(pass),
                &origin[pos + 3..]
            )
        } else {
            origin.to_string()
        }
    } else {
        origin.to_string()
    };

    while let Some(rel_start) = lower[cursor..].find("<d:response").or_else(|| lower[cursor..].find("<response")) {
        let start = cursor + rel_start;
        let end_rel = lower[start..].find("</d:response>").or_else(|| lower[start..].find("</response>"));
        let end = match end_rel {
            Some(e) => start + e + 13,
            None => break,
        };
        let block = &xml[start..end.min(xml.len())];
        cursor = end;

        let href = match extract_xml_tag(block, "href") {
            Some(h) => h,
            None => continue,
        };
        let is_dir = block.to_ascii_lowercase().contains("collection") || href.ends_with('/');
        let decoded = urlencoding::decode(&href).map(|c| c.into_owned()).unwrap_or_else(|_| href.clone());
        let trimmed = decoded.trim_end_matches('/');
        let name = trimmed.rsplit('/').next().unwrap_or("").trim().to_string();
        if name.is_empty() {
            continue;
        }
        // Skip the directory itself (first WebDAV entry)
        let base_path = base_url.strip_prefix(origin).unwrap_or("").trim_matches('/');
        let self_rel = if current_sub.is_empty() {
            base_path.to_string()
        } else if base_path.is_empty() {
            current_sub.to_string()
        } else {
            format!("{}/{}", base_path, current_sub)
        };
        if trimmed.trim_matches('/') == self_rel {
            continue;
        }

        let rel_path = if !base_path.is_empty() {
            trimmed.trim_start_matches('/').strip_prefix(base_path).unwrap_or(trimmed).trim_matches('/').to_string()
        } else {
            trimmed.trim_matches('/').to_string()
        };

        let play_url = if is_dir {
            String::new()
        } else if href.starts_with("http://") || href.starts_with("https://") {
            href
        } else {
            format!("{}{}", auth_prefix, href)
        };

        let size_bytes = extract_xml_tag(block, "getcontentlength")
            .and_then(|s| s.trim().parse::<u64>().ok())
            .unwrap_or(0);

        entries.push(RemoteEntry {
            name,
            path: rel_path,
            play_url,
            is_dir,
            size_bytes,
        });
    }

    entries.sort_by(|a, b| b.is_dir.cmp(&a.is_dir).then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase())));
    entries
}

fn extract_xml_tag(block: &str, tag: &str) -> Option<String> {
    let lower = block.to_ascii_lowercase();
    for prefix in [format!("<d:{}>", tag), format!("<{}>", tag), format!("<d:{} ", tag), format!("<{} ", tag)] {
        if let Some(pos) = lower.find(&prefix) {
            let after = &block[pos..];
            let gt = after.find('>')?;
            let content = &after[gt + 1..];
            let close_rel = content.to_ascii_lowercase().find(&format!("</d:{}>", tag))
                .or_else(|| content.to_ascii_lowercase().find(&format!("</{}>", tag)))?;
            return Some(content[..close_rel].trim().to_string());
        }
    }
    None
}
