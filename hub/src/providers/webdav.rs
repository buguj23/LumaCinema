//! WebDAV / OpenList remote source provider.

use crate::db::RemoteSource;
use crate::media_io::BoxFuture;
use crate::providers::{
    MAX_HTTP_RESPONSE_BYTES, MediaProvider, RemoteEntry, client_for_url, encode_subpath_segments,
    format_http_status_err, format_reqwest_error, is_path_under_base, is_private_or_loopback_host,
    normalize_url_path, read_body_bounded, strip_base_prefix,
};
use base64::Engine;
use reqwest::Method;
use url::Url;

pub struct WebDavProvider;

pub fn webdav_auth_headers(user: &str, pass: &str) -> Vec<String> {
    if user.is_empty() && pass.is_empty() {
        return Vec::new();
    }
    let clean_user = user.replace(['\r', '\n'], "");
    let clean_pass = pass.replace(['\r', '\n'], "");
    let encoded =
        base64::engine::general_purpose::STANDARD.encode(format!("{clean_user}:{clean_pass}"));
    vec![format!("Authorization: Basic {encoded}")]
}

impl MediaProvider for WebDavProvider {
    fn protocol(&self) -> &'static str {
        "webdav"
    }

    fn test<'a>(&'a self, src: &'a RemoteSource) -> BoxFuture<'a, Result<String, String>> {
        Box::pin(async move {
            let base = src.url.trim_end_matches('/');
            let client = client_for_url(base);
            let propfind = Method::from_bytes(b"PROPFIND").map_err(|e| e.to_string())?;
            let mut req = client
                .request(propfind, format!("{base}/"))
                .header("Depth", "0");
            if !src.username.is_empty() || !src.secret.is_empty() {
                req = req.basic_auth(&src.username, Some(&src.secret));
            }
            let resp = req.send().await.map_err(format_reqwest_error)?;
            if resp.status().is_success() || resp.status().as_u16() == 207 {
                Ok("WebDAV 连接正常 (207 Multi-Status)".into())
            } else {
                Err(format_http_status_err("WebDAV", resp.status()))
            }
        })
    }

    fn browse<'a>(
        &'a self,
        src: &'a RemoteSource,
        subpath: &'a str,
    ) -> BoxFuture<'a, Result<Vec<RemoteEntry>, String>> {
        Box::pin(async move {
            let base = src.url.trim_end_matches('/');
            let client = client_for_url(base);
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
            let resp = req.send().await.map_err(format_reqwest_error)?;
            if !resp.status().is_success() && resp.status().as_u16() != 207 {
                return Err(format_http_status_err(
                    "WebDAV PROPFIND failed:",
                    resp.status(),
                ));
            }
            let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES).await?;
            let xml =
                String::from_utf8(bytes).map_err(|e| format!("WebDAV UTF-8 解码失败: {e}"))?;
            parse_webdav_multistatus(&xml, base, clean_sub, &src.username, &src.secret, src.id)
        })
    }

    fn auth_headers(&self, src: &RemoteSource) -> Vec<String> {
        webdav_auth_headers(&src.username, &src.secret)
    }
}

/// Namespace-agnostic, UTF-8-safe WebDAV PROPFIND multistatus parser built on `roxmltree`.
/// Security & correctness invariants:
/// - Handles any XML namespace prefix (`D:`, `d:`, `lp1:`, `ns0:`, default `DAV:`)
/// - Decodes XML entities (`&amp;`, `&lt;`, etc.) cleanly and normalizes `..` path traversal segments
/// - Rejects non-`http`/`https` absolute `<href>` schemes and honors `<propstat><status>` 200 OK filtering
/// - Strict `/` segment boundary in `strip_base_prefix` (`/dav` never truncates `/dav2/...`)
/// - NEVER attaches `Authorization: Basic` to any origin different from `base_url`'s origin (blocks SSRF/credential theft!)
/// - Rewrites reverse-proxy internal loopback/RFC1918 backend hrefs back to `base_url`'s origin cleanly
pub fn parse_webdav_multistatus(
    xml: &str,
    base_url: &str,
    current_sub: &str,
    user: &str,
    pass: &str,
    source_id: i64,
) -> Result<Vec<RemoteEntry>, String> {
    let doc = roxmltree::Document::parse(xml).map_err(|e| format!("WebDAV XML 解析失败: {e}"))?;
    let base_parsed = Url::parse(base_url).map_err(|e| format!("无效 WebDAV URL: {e}"))?;
    let origin = base_parsed.origin().ascii_serialization();
    let base_path_decoded = urlencoding::decode(base_parsed.path())
        .map(|c| c.into_owned())
        .unwrap_or_else(|_| base_parsed.path().to_string());
    let base_norm_owned = normalize_url_path(&base_path_decoded);
    let base_norm = base_norm_owned.as_str();
    let sub_norm_owned = normalize_url_path(current_sub);
    let sub_norm = sub_norm_owned.as_str();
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

        let propstats: Vec<_> = resp_node
            .children()
            .filter(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("propstat"))
            .collect();
        let ok_propstats: Vec<_> = if propstats.is_empty() {
            vec![resp_node]
        } else {
            let mut ok_list = Vec::new();
            let mut saw_any_status = false;
            for ps in &propstats {
                let status_txt = ps
                    .children()
                    .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("status"))
                    .and_then(|n| n.text())
                    .map(str::trim);
                match status_txt {
                    Some(st) => {
                        saw_any_status = true;
                        if st.contains(" 200 ") || st.contains(" 207 ") || st.ends_with(" 200") {
                            ok_list.push(*ps);
                        }
                    }
                    None => ok_list.push(*ps),
                }
            }
            if saw_any_status && ok_list.is_empty() {
                continue;
            }
            ok_list
        };

        let parsed_abs = Url::parse(href_raw).ok();
        if let Some(ref abs) = parsed_abs
            && !matches!(abs.scheme(), "http" | "https")
        {
            continue;
        }
        let href_path_raw = match &parsed_abs {
            Some(abs) => abs.path().to_string(),
            None => href_raw.to_string(),
        };

        let decoded_path = urlencoding::decode(&href_path_raw)
            .map(|c| c.into_owned())
            .unwrap_or_else(|_| href_path_raw.clone());
        let decoded_norm_owned = normalize_url_path(&decoded_path);
        let decoded_norm = decoded_norm_owned.as_str();

        if decoded_norm == self_norm || decoded_norm.is_empty() {
            continue;
        }

        let has_collection = ok_propstats.iter().any(|ps| {
            ps.descendants()
                .any(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("collection"))
        });
        let is_dir = has_collection || href_path_raw.ends_with('/');

        let display_name = ok_propstats.iter().find_map(|ps| {
            ps.descendants()
                .find(|n| n.is_element() && n.tag_name().name().eq_ignore_ascii_case("displayname"))
                .and_then(|n| n.text())
                .map(str::trim)
                .filter(|s| !s.is_empty())
                .map(str::to_string)
        });

        let fallback_name = decoded_norm
            .rsplit('/')
            .next()
            .unwrap_or("")
            .trim()
            .to_string();
        let name = display_name.unwrap_or(fallback_name);
        if name.is_empty() {
            continue;
        }

        let rel_path = strip_base_prefix(decoded_norm, base_norm).to_string();

        let encoded_full_path = decoded_norm
            .split('/')
            .filter(|s| !s.is_empty())
            .map(|seg| urlencoding::encode(seg).into_owned())
            .collect::<Vec<_>>()
            .join("/");

        let under_base = base_norm.is_empty() || is_path_under_base(decoded_norm, base_norm);
        let (effective_origin, allow_auth_headers) = match &parsed_abs {
            None => (origin.clone(), under_base),
            Some(abs) => {
                let mut clean_abs = abs.clone();
                let _ = clean_abs.set_username("");
                let _ = clean_abs.set_password(None);
                let abs_origin = clean_abs.origin().ascii_serialization();
                if abs_origin == origin {
                    (origin.clone(), under_base)
                } else {
                    let same_host =
                        abs.host_str().is_some() && abs.host_str() == base_parsed.host_str();
                    let reverse_proxy_backend = (same_host && under_base)
                        || (is_private_or_loopback_host(abs)
                            && is_path_under_base(decoded_norm, base_norm));
                    if reverse_proxy_backend {
                        (origin.clone(), true)
                    } else {
                        (abs_origin, false)
                    }
                }
            }
        };

        let play_url = if is_dir {
            String::new()
        } else {
            format!("{effective_origin}/{encoded_full_path}")
        };

        let entry_headers = if is_dir || !allow_auth_headers {
            Vec::new()
        } else {
            headers.clone()
        };

        let size_bytes = ok_propstats
            .iter()
            .find_map(|ps| {
                ps.descendants()
                    .find(|n| {
                        n.is_element()
                            && n.tag_name().name().eq_ignore_ascii_case("getcontentlength")
                    })
                    .and_then(|n| n.text())
                    .and_then(|s| s.trim().parse::<u64>().ok())
            })
            .unwrap_or(0);

        entries.push(RemoteEntry {
            name,
            path: rel_path,
            play_url,
            http_headers: entry_headers,
            source_id: if allow_auth_headers { source_id } else { 0 },
            is_dir,
            size_bytes,
            duration_sec: 0.0,
            poster_url: String::new(),
        });
    }

    entries.sort_by(|a, b| {
        b.is_dir
            .cmp(&a.is_dir)
            .then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase()))
    });
    Ok(entries)
}
