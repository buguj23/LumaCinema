//! Jellyfin & Emby remote media server provider.

use crate::db::RemoteSource;
use crate::media_io::BoxFuture;
use crate::providers::{
    MAX_HTTP_RESPONSE_BYTES, MediaProvider, PLAYBACK_REPORT_TIMEOUT, PlaybackEventKind,
    PlaybackReport, RemoteEntry, client_for_url, format_http_status_err, format_reqwest_error,
    read_body_bounded,
};
use std::collections::HashMap;
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, Instant};
use tokio::sync::Semaphore;
use tokio::task::JoinSet;

const BROWSE_PAGE_SIZE: usize = 200;
const BROWSE_MAX_ITEMS: usize = 2000;
const BROWSE_MAX_CONCURRENT_PAGES: usize = 4;
const USER_ID_CACHE_MAX_ENTRIES: usize = 64;
const USER_ID_CACHE_TTL: Duration = Duration::from_secs(10 * 60);

#[derive(Clone, PartialEq, Eq, Hash)]
struct UserIdCacheKey {
    normalized_base_url: String,
    username: String,
    secret_digest: [u8; 32],
}

struct CachedUserId {
    user_id: String,
    inserted_at: Instant,
    last_used_at: Instant,
}

struct UserIdCache {
    entries: HashMap<UserIdCacheKey, CachedUserId>,
    max_entries: usize,
    ttl: Duration,
}

impl UserIdCache {
    fn new(max_entries: usize, ttl: Duration) -> Self {
        Self {
            entries: HashMap::new(),
            max_entries,
            ttl,
        }
    }

    fn get(&mut self, key: &UserIdCacheKey, now: Instant) -> Option<String> {
        let is_expired = self
            .entries
            .get(key)
            .is_some_and(|entry| now.saturating_duration_since(entry.inserted_at) >= self.ttl);
        if is_expired {
            self.entries.remove(key);
            return None;
        }
        let entry = self.entries.get_mut(key)?;
        entry.last_used_at = now;
        Some(entry.user_id.clone())
    }

    fn insert(&mut self, key: UserIdCacheKey, user_id: String, now: Instant) {
        if self.max_entries == 0 {
            return;
        }
        if let Some(existing) = self.entries.get_mut(&key) {
            existing.user_id = user_id;
            existing.inserted_at = now;
            existing.last_used_at = now;
            return;
        }
        if self.entries.len() >= self.max_entries {
            self.entries
                .retain(|_, entry| now.saturating_duration_since(entry.inserted_at) < self.ttl);
        }
        while self.entries.len() >= self.max_entries {
            let oldest_key = self
                .entries
                .iter()
                .min_by_key(|(_, entry)| entry.last_used_at)
                .map(|(k, _)| k.clone());
            if let Some(k) = oldest_key {
                self.entries.remove(&k);
            } else {
                break;
            }
        }
        self.entries.insert(
            key,
            CachedUserId {
                user_id,
                inserted_at: now,
                last_used_at: now,
            },
        );
    }

    fn remove(&mut self, key: &UserIdCacheKey) {
        self.entries.remove(key);
    }
}

fn secret_cache_key_seed() -> &'static [u8; 32] {
    static SEED: OnceLock<[u8; 32]> = OnceLock::new();
    SEED.get_or_init(|| {
        let mut seed = [0u8; 32];
        if getrandom::fill(&mut seed).is_err() {
            use std::collections::hash_map::RandomState;
            use std::hash::{BuildHasher, Hasher};
            let (chunks, _) = seed.as_chunks_mut::<8>();
            for chunk in chunks {
                let mut h = RandomState::new().build_hasher();
                h.write_u8(0xA5);
                *chunk = h.finish().to_le_bytes();
            }
        }
        seed
    })
}

fn hash_secret_keyed(secret: &str) -> [u8; 32] {
    let seed = secret_cache_key_seed();
    let mut input = Vec::with_capacity(seed.len() + 8 + secret.len());
    input.extend_from_slice(seed);
    input.extend_from_slice(&(secret.len() as u64).to_le_bytes());
    input.extend_from_slice(secret.as_bytes());
    crate::keyring::sha256(&input)
}

fn normalize_cache_base_url(raw: &str) -> String {
    let trimmed = raw.trim().trim_end_matches('/');
    if let Ok(parsed) = url::Url::parse(trimmed) {
        parsed.as_str().trim_end_matches('/').to_string()
    } else {
        trimmed.to_string()
    }
}

fn build_user_id_cache_key(base: &str, username: &str, secret: &str) -> UserIdCacheKey {
    UserIdCacheKey {
        normalized_base_url: normalize_cache_base_url(base),
        username: username.trim().to_string(),
        secret_digest: hash_secret_keyed(secret),
    }
}

fn global_user_id_cache() -> &'static Mutex<UserIdCache> {
    static CACHE: OnceLock<Mutex<UserIdCache>> = OnceLock::new();
    CACHE.get_or_init(|| {
        Mutex::new(UserIdCache::new(
            USER_ID_CACHE_MAX_ENTRIES,
            USER_ID_CACHE_TTL,
        ))
    })
}

fn cached_user_id_get(key: &UserIdCacheKey) -> Option<String> {
    let mut guard = global_user_id_cache()
        .lock()
        .unwrap_or_else(|e| e.into_inner());
    guard.get(key, Instant::now())
}

fn cached_user_id_insert(key: UserIdCacheKey, user_id: String) {
    let mut guard = global_user_id_cache()
        .lock()
        .unwrap_or_else(|e| e.into_inner());
    guard.insert(key, user_id, Instant::now());
}

fn cached_user_id_remove(key: &UserIdCacheKey) {
    let mut guard = global_user_id_cache()
        .lock()
        .unwrap_or_else(|e| e.into_inner());
    guard.remove(key);
}

enum PageFetchError {
    AuthRejected(reqwest::StatusCode),
    Other(String),
}

impl PageFetchError {
    fn into_message(self) -> String {
        match self {
            PageFetchError::AuthRejected(status) => format!("Jellyfin/Emby HTTP {status}"),
            PageFetchError::Other(msg) => msg,
        }
    }
}

struct ItemsPage {
    start_index: usize,
    total_records: usize,
    item_count: usize,
    entries: Vec<RemoteEntry>,
}

fn map_jellyfin_item(
    item: &serde_json::Value,
    base: &str,
    source_id: i64,
    headers: &[String],
) -> RemoteEntry {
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
            "BoxSet" | "MusicAlbum" | "Folder" | "CollectionFolder" | "Series" | "Season"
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
    RemoteEntry {
        name: name.to_string(),
        path: id.to_string(),
        play_url,
        http_headers: if is_folder {
            Vec::new()
        } else {
            headers.to_vec()
        },
        source_id,
        is_dir: is_folder,
        size_bytes,
        duration_sec,
        poster_url,
    }
}

#[allow(clippy::too_many_arguments)]
async fn fetch_items_page(
    client: &'static reqwest::Client,
    base: &str,
    user_q: &str,
    parent_q: &str,
    auth_header: &str,
    headers: &[String],
    source_id: i64,
    start_index: usize,
    page_size: usize,
) -> Result<ItemsPage, PageFetchError> {
    let endpoint = format!(
        "{base}/Items?Recursive=false&Fields=MediaSources,PrimaryImageAspectRatio&IncludeItemTypes=Folder,CollectionFolder,BoxSet,Movie,Series,Season,Episode,MusicAlbum,Audio{user_q}{parent_q}&StartIndex={start_index}&Limit={page_size}"
    );
    let resp = client
        .get(&endpoint)
        .header("Authorization", auth_header)
        .send()
        .await
        .map_err(|e| PageFetchError::Other(format_reqwest_error(e)))?;
    if !resp.status().is_success() {
        let status = resp.status();
        if status.as_u16() == 401 || status.as_u16() == 403 {
            return Err(PageFetchError::AuthRejected(status));
        }
        return Err(PageFetchError::Other(format!(
            "Jellyfin/Emby HTTP {status}"
        )));
    }
    let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES)
        .await
        .map_err(PageFetchError::Other)?;
    let json: serde_json::Value =
        serde_json::from_slice(&bytes).map_err(|e| PageFetchError::Other(e.to_string()))?;
    let total_records = json
        .get("TotalRecordCount")
        .and_then(|v| v.as_u64())
        .unwrap_or(0) as usize;
    let Some(arr) = json.get("Items").and_then(|v| v.as_array()) else {
        return Ok(ItemsPage {
            start_index,
            total_records,
            item_count: 0,
            entries: Vec::new(),
        });
    };
    let mut entries = Vec::with_capacity(arr.len());
    for item in arr {
        entries.push(map_jellyfin_item(item, base, source_id, headers));
    }
    Ok(ItemsPage {
        start_index,
        total_records,
        item_count: arr.len(),
        entries,
    })
}

async fn browse_items_with_user_id(
    client: &'static reqwest::Client,
    base: &str,
    user_id: Option<&str>,
    parent_q: &str,
    auth_header: &str,
    headers: &[String],
    source_id: i64,
) -> Result<Vec<RemoteEntry>, PageFetchError> {
    let user_q = match user_id {
        Some(uid) => format!("&userId={}", urlencoding::encode(uid)),
        None => String::new(),
    };

    let page1 = fetch_items_page(
        client,
        base,
        &user_q,
        parent_q,
        auth_header,
        headers,
        source_id,
        0,
        BROWSE_PAGE_SIZE,
    )
    .await?;

    if page1.item_count == 0 {
        return Ok(Vec::new());
    }

    let mut out = page1.entries;
    let fetched = page1.item_count;

    if page1.item_count >= BROWSE_PAGE_SIZE
        && fetched < BROWSE_MAX_ITEMS
        && !(page1.total_records > 0 && fetched >= page1.total_records)
    {
        if page1.total_records > fetched {
            let target = page1.total_records.min(BROWSE_MAX_ITEMS);
            let semaphore = Arc::new(Semaphore::new(BROWSE_MAX_CONCURRENT_PAGES));
            let base_arc: Arc<str> = Arc::from(base);
            let user_q_arc: Arc<str> = Arc::from(user_q.as_str());
            let parent_q_arc: Arc<str> = Arc::from(parent_q);
            let auth_arc: Arc<str> = Arc::from(auth_header);
            let headers_arc = Arc::new(headers.to_vec());

            let mut join_set: JoinSet<Result<ItemsPage, PageFetchError>> = JoinSet::new();
            let mut offset = fetched;
            while offset < target {
                let sem = Arc::clone(&semaphore);
                let base_c = Arc::clone(&base_arc);
                let user_q_c = Arc::clone(&user_q_arc);
                let parent_q_c = Arc::clone(&parent_q_arc);
                let auth_c = Arc::clone(&auth_arc);
                let headers_c = Arc::clone(&headers_arc);
                join_set.spawn(async move {
                    let _permit = sem.acquire_owned().await.map_err(|_| {
                        PageFetchError::Other("Jellyfin/Emby 并发分页信号量已关闭".to_string())
                    })?;
                    fetch_items_page(
                        client,
                        &base_c,
                        &user_q_c,
                        &parent_q_c,
                        &auth_c,
                        &headers_c,
                        source_id,
                        offset,
                        BROWSE_PAGE_SIZE,
                    )
                    .await
                });
                offset += BROWSE_PAGE_SIZE;
            }

            let mut remaining_pages: Vec<ItemsPage> = Vec::new();
            while let Some(joined) = join_set.join_next().await {
                match joined {
                    Ok(Ok(page)) => remaining_pages.push(page),
                    Ok(Err(err)) => {
                        join_set.abort_all();
                        return Err(err);
                    }
                    Err(join_err) => {
                        join_set.abort_all();
                        return Err(PageFetchError::Other(format!(
                            "Jellyfin/Emby 并发分页任务异常: {join_err}"
                        )));
                    }
                }
            }

            remaining_pages.sort_by_key(|p| p.start_index);
            for page in remaining_pages {
                out.extend(page.entries);
            }
        } else {
            // Fallback to sequential pagination when TotalRecordCount is missing or 0 on page 1.
            let mut start_index = fetched;
            while start_index < BROWSE_MAX_ITEMS {
                let page = fetch_items_page(
                    client,
                    base,
                    &user_q,
                    parent_q,
                    auth_header,
                    headers,
                    source_id,
                    start_index,
                    BROWSE_PAGE_SIZE,
                )
                .await?;
                if page.item_count == 0 {
                    break;
                }
                out.extend(page.entries);
                start_index += page.item_count;
                if page.item_count < BROWSE_PAGE_SIZE
                    || (page.total_records > 0 && start_index >= page.total_records)
                {
                    break;
                }
            }
        }
    }

    out.sort_by(|a, b| {
        b.is_dir
            .cmp(&a.is_dir)
            .then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase()))
    });
    Ok(out)
}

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
            let parent_q = if subpath.trim().is_empty() {
                String::new()
            } else {
                format!("&ParentId={}", urlencoding::encode(subpath.trim()))
            };
            let auth_header = jellyfin_auth_header_value(&src.secret);
            let headers = jellyfin_auth_headers(&src.secret);
            let cache_key = build_user_id_cache_key(base, &src.username, &src.secret);

            let (user_id, used_cached_user_id) = match cached_user_id_get(&cache_key) {
                Some(uid) => (Some(uid), true),
                None => {
                    let discovered =
                        discover_jellyfin_user_id(client, base, &src.secret, &src.username).await;
                    if let Some(ref uid) = discovered {
                        cached_user_id_insert(cache_key.clone(), uid.clone());
                    }
                    (discovered, false)
                }
            };

            match browse_items_with_user_id(
                client,
                base,
                user_id.as_deref(),
                &parent_q,
                &auth_header,
                &headers,
                src.id,
            )
            .await
            {
                Ok(entries) => Ok(entries),
                Err(PageFetchError::AuthRejected(_)) if used_cached_user_id => {
                    cached_user_id_remove(&cache_key);
                    let fresh_user_id =
                        discover_jellyfin_user_id(client, base, &src.secret, &src.username).await;
                    if let Some(ref uid) = fresh_user_id {
                        cached_user_id_insert(cache_key, uid.clone());
                    }
                    browse_items_with_user_id(
                        client,
                        base,
                        fresh_user_id.as_deref(),
                        &parent_q,
                        &auth_header,
                        &headers,
                        src.id,
                    )
                    .await
                    .map_err(PageFetchError::into_message)
                }
                Err(err) => Err(err.into_message()),
            }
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

    // 1 & 2. Fetch item metadata and remote subtitle search concurrently via tokio::join!
    let item_url = format!("{base}/Items?Ids={enc_item}&Fields=MediaSources");
    let remote_lang = jellyfin_language_code(language).unwrap_or("eng");
    let remote_url = format!("{base}/Items/{enc_item}/RemoteSearch/Subtitles/{remote_lang}");

    let item_fut = async {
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
        let bytes =
            read_body_bounded(resp, crate::providers::subtitles::MAX_SUBTITLE_BYTES).await?;
        serde_json::from_slice::<serde_json::Value>(&bytes)
            .map_err(|e| format!("{provider_label} 响应解析失败: {e}"))
    };

    let remote_fut = async {
        let remote_resp = client
            .get(&remote_url)
            .header("Authorization", &auth)
            .timeout(crate::providers::subtitles::SUBTITLE_HTTP_TIMEOUT)
            .send()
            .await
            .ok()?;
        if !remote_resp.status().is_success() {
            return None;
        }
        let rbytes =
            read_body_bounded(remote_resp, crate::providers::subtitles::MAX_SUBTITLE_BYTES)
                .await
                .ok()?;
        serde_json::from_slice::<Vec<serde_json::Value>>(&rbytes).ok()
    };

    let (item_res, remote_arr) = tokio::join!(item_fut, remote_fut);
    let json = item_res?;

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

    // RemoteSearch/Subtitles failure degrades silently to server-hosted streams only.
    if let Some(arr) = remote_arr {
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

    fn parse_query_param(path: &str, key: &str) -> Option<String> {
        let (_, query) = path.split_once('?')?;
        for pair in query.split('&') {
            if let Some((k, v)) = pair.split_once('=')
                && k == key
            {
                return Some(
                    urlencoding::decode(v)
                        .map(|c| c.into_owned())
                        .unwrap_or_else(|_| v.to_string()),
                );
            }
        }
        None
    }

    fn make_synthetic_item_json(idx: usize) -> serde_json::Value {
        let is_folder = idx.is_multiple_of(7);
        let item_type = if is_folder {
            "Folder"
        } else if idx.is_multiple_of(5) {
            "Audio"
        } else {
            "Movie"
        };
        // Intentionally include duplicate names across pages to verify stable sort parity.
        let name = if idx.is_multiple_of(50) {
            "Shared Title".to_string()
        } else {
            format!("Item-{:04}", (idx * 37) % 1009)
        };
        serde_json::json!({
            "Id": format!("id-{idx:04}"),
            "Name": name,
            "Type": item_type,
            "IsFolder": is_folder,
            "RunTimeTicks": ((idx as u64) + 1) * 10_000_000,
            "MediaSources": [{"Size": ((idx as u64) + 1) * 1024}],
            "ImageTags": {"Primary": format!("tag-{idx}")}
        })
    }

    #[allow(clippy::type_complexity)]
    fn entry_snapshot(
        entries: &[RemoteEntry],
    ) -> Vec<(
        String,
        String,
        String,
        Vec<String>,
        i64,
        bool,
        u64,
        u64,
        String,
    )> {
        entries
            .iter()
            .map(|e| {
                (
                    e.name.clone(),
                    e.path.clone(),
                    e.play_url.clone(),
                    e.http_headers.clone(),
                    e.source_id,
                    e.is_dir,
                    e.size_bytes,
                    e.duration_sec.to_bits(),
                    e.poster_url.clone(),
                )
            })
            .collect()
    }

    #[test]
    fn user_id_cache_evicts_on_ttl_and_max_capacity() {
        let mut cache = UserIdCache::new(2, Duration::from_secs(60));
        let t0 = Instant::now();
        let k1 = build_user_id_cache_key("http://host1:8096/", "alice", "secret-a");
        let k2 = build_user_id_cache_key("http://host2:8096", "bob", "secret-b");
        let k3 = build_user_id_cache_key("http://host3:8096", "carol", "secret-c");

        cache.insert(k1.clone(), "u1".into(), t0);
        cache.insert(k2.clone(), "u2".into(), t0 + Duration::from_secs(1));

        // Touch k1 so k2 becomes least-recently-used.
        assert_eq!(
            cache.get(&k1, t0 + Duration::from_secs(5)),
            Some("u1".into())
        );

        // Inserting k3 at max capacity should evict k2 (LRU), keeping k1 and k3.
        cache.insert(k3.clone(), "u3".into(), t0 + Duration::from_secs(10));
        assert_eq!(
            cache.get(&k1, t0 + Duration::from_secs(11)),
            Some("u1".into())
        );
        assert_eq!(cache.get(&k2, t0 + Duration::from_secs(11)), None);
        assert_eq!(
            cache.get(&k3, t0 + Duration::from_secs(11)),
            Some("u3".into())
        );

        // After TTL elapses for k1, it expires while k3 is still valid.
        assert_eq!(cache.get(&k1, t0 + Duration::from_secs(61)), None);
        assert_eq!(
            cache.get(&k3, t0 + Duration::from_secs(61)),
            Some("u3".into())
        );

        // After TTL elapses for k3, it expires too.
        assert_eq!(cache.get(&k3, t0 + Duration::from_secs(71)), None);
    }

    #[tokio::test]
    async fn user_id_cache_reuses_entry_and_misses_on_credential_or_url_change() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        let user_discovery_hits = Arc::new(AtomicUsize::new(0));
        let hits_c = Arc::clone(&user_discovery_hits);
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();

        let srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = listener.accept().await else {
                    break;
                };
                let hits = Arc::clone(&hits_c);
                tokio::spawn(async move {
                    let mut buf = [0u8; 4096];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    if n == 0 {
                        return;
                    }
                    let raw = String::from_utf8_lossy(&buf[..n]);
                    let first_line = raw.lines().next().unwrap_or("");
                    let path = first_line.split_whitespace().nth(1).unwrap_or("/");

                    let resp_body = if path.ends_with("/Users/Me") {
                        let n = hits.fetch_add(1, Ordering::SeqCst) + 1;
                        format!(r#"{{"Id":"user-{n}","Name":"viewer"}}"#)
                    } else if path.contains("/Items?") {
                        r#"{"TotalRecordCount":1,"Items":[{"Id":"m-1","Name":"Movie 1","Type":"Movie","IsFolder":false}]}"#
                            .to_string()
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
        let src = sample_jellyfin_source("jellyfin", base.clone(), "CacheSecret-1");

        // Two consecutive browse calls for the same source: only 1 discovery request.
        let entries1 = browse_source(&src, "").await.unwrap();
        let entries2 = browse_source(&src, "").await.unwrap();
        assert_eq!(entries1.len(), 1);
        assert_eq!(entries2.len(), 1);
        assert_eq!(
            user_discovery_hits.load(Ordering::SeqCst),
            1,
            "Expected second browse call to reuse cached user ID"
        );

        // Trailing slash normalization hits the same cache entry.
        let mut same_url_slash = src.clone();
        same_url_slash.url = format!("{base}/");
        browse_source(&same_url_slash, "").await.unwrap();
        assert_eq!(user_discovery_hits.load(Ordering::SeqCst), 1);

        // Changing secret misses cache.
        let mut diff_secret = src.clone();
        diff_secret.secret = "CacheSecret-2".into();
        browse_source(&diff_secret, "").await.unwrap();
        assert_eq!(user_discovery_hits.load(Ordering::SeqCst), 2);

        // Changing username misses cache.
        let mut diff_user = src.clone();
        diff_user.username = "other-viewer".into();
        browse_source(&diff_user, "").await.unwrap();
        assert_eq!(user_discovery_hits.load(Ordering::SeqCst), 3);

        // Changing URL path misses cache.
        let mut diff_url = src.clone();
        diff_url.url = format!("{base}/emby");
        browse_source(&diff_url, "").await.unwrap();
        assert_eq!(user_discovery_hits.load(Ordering::SeqCst), 4);

        srv.abort();
    }

    #[tokio::test]
    async fn browse_invalidates_cached_user_id_and_retries_once_on_401_and_403() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        for reject_status in [401u16, 403u16] {
            let discovery_calls = Arc::new(AtomicUsize::new(0));
            let items_calls = Arc::new(AtomicUsize::new(0));
            let disc_c = Arc::clone(&discovery_calls);
            let items_c = Arc::clone(&items_calls);
            let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
            let addr = listener.local_addr().unwrap();

            let srv = tokio::spawn(async move {
                loop {
                    let Ok((mut sock, _)) = listener.accept().await else {
                        break;
                    };
                    let disc = Arc::clone(&disc_c);
                    let items = Arc::clone(&items_c);
                    tokio::spawn(async move {
                        let mut buf = [0u8; 4096];
                        let n = sock.read(&mut buf).await.unwrap_or(0);
                        if n == 0 {
                            return;
                        }
                        let raw = String::from_utf8_lossy(&buf[..n]);
                        let first_line = raw.lines().next().unwrap_or("");
                        let path = first_line.split_whitespace().nth(1).unwrap_or("/");

                        if path == "/Users/Me" {
                            let n = disc.fetch_add(1, Ordering::SeqCst) + 1;
                            let uid = if n == 1 { "stale-uid" } else { "fresh-uid" };
                            let body = format!(r#"{{"Id":"{uid}","Name":"viewer"}}"#);
                            let resp = format!(
                                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                body.len(),
                                body
                            );
                            let _ = sock.write_all(resp.as_bytes()).await;
                            return;
                        }

                        if path.starts_with("/Items?") {
                            let call_num = items.fetch_add(1, Ordering::SeqCst) + 1;
                            let uid = parse_query_param(path, "userId").unwrap_or_default();
                            // First browse warms cache with stale-uid (call 1 succeeds).
                            // Second browse uses cached stale-uid -> server returns 401/403 (call 2).
                            // Retry uses fresh-uid -> server returns 200 (call 3).
                            // Third browse uses cached fresh-uid -> server rejects with 401/403 (call 4),
                            // retry also fails with 401/403 (call 5) to verify single-retry cap.
                            if call_num == 2 || call_num >= 4 {
                                let status_line = if reject_status == 401 {
                                    "401 Unauthorized"
                                } else {
                                    "403 Forbidden"
                                };
                                let resp = format!(
                                    "HTTP/1.1 {status_line}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                                );
                                let _ = sock.write_all(resp.as_bytes()).await;
                                return;
                            }
                            let body = format!(
                                r#"{{"TotalRecordCount":1,"Items":[{{"Id":"item-{uid}","Name":"Recovered","Type":"Movie","IsFolder":false}}]}}"#
                            );
                            let resp = format!(
                                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                body.len(),
                                body
                            );
                            let _ = sock.write_all(resp.as_bytes()).await;
                        }
                    });
                }
            });

            let base = format!("http://{addr}");
            let src = sample_jellyfin_source("jellyfin", base, "AuthRetrySecret");

            // 1. Warm cache with stale-uid.
            let first = browse_source(&src, "").await.unwrap();
            assert_eq!(first[0].path, "item-stale-uid");
            assert_eq!(discovery_calls.load(Ordering::SeqCst), 1);

            // 2. Cached stale-uid triggers 401/403 -> evicts cache, rediscovers fresh-uid once, retries and succeeds.
            let recovered = browse_source(&src, "").await.unwrap();
            assert_eq!(recovered[0].path, "item-fresh-uid");
            assert_eq!(discovery_calls.load(Ordering::SeqCst), 2);
            assert_eq!(items_calls.load(Ordering::SeqCst), 3);

            // 3. Persistent 401/403 only retries once and surfaces formatted HTTP error.
            let err = browse_source(&src, "").await.unwrap_err();
            assert!(
                err.contains(&format!("Jellyfin/Emby HTTP {reject_status}")),
                "unexpected error: {err}"
            );
            assert_eq!(discovery_calls.load(Ordering::SeqCst), 3);
            assert_eq!(items_calls.load(Ordering::SeqCst), 5);

            srv.abort();
        }
    }

    #[tokio::test]
    async fn browse_fetches_remaining_pages_in_parallel_with_bounded_concurrency_and_exact_parity()
    {
        use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

        let total_items = 1000usize;
        let all_items: Arc<Vec<serde_json::Value>> =
            Arc::new((0..total_items).map(make_synthetic_item_json).collect());
        let in_flight = Arc::new(AtomicUsize::new(0));
        let peak_in_flight = Arc::new(AtomicUsize::new(0));
        let page1_done = Arc::new(AtomicBool::new(false));
        let later_page_started_before_page1_done = Arc::new(AtomicBool::new(false));

        let items_c = Arc::clone(&all_items);
        let in_flight_c = Arc::clone(&in_flight);
        let peak_c = Arc::clone(&peak_in_flight);
        let page1_done_c = Arc::clone(&page1_done);
        let early_c = Arc::clone(&later_page_started_before_page1_done);

        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();

        let srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = listener.accept().await else {
                    break;
                };
                let items = Arc::clone(&items_c);
                let cur_in_flight = Arc::clone(&in_flight_c);
                let peak = Arc::clone(&peak_c);
                let p1_done = Arc::clone(&page1_done_c);
                let early = Arc::clone(&early_c);

                tokio::spawn(async move {
                    let mut buf = [0u8; 4096];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    if n == 0 {
                        return;
                    }
                    let raw = String::from_utf8_lossy(&buf[..n]);
                    let first_line = raw.lines().next().unwrap_or("");
                    let path = first_line.split_whitespace().nth(1).unwrap_or("/");

                    if path == "/Users/Me" {
                        let body = r#"{"Id":"user-par","Name":"viewer"}"#;
                        let resp = format!(
                            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                            body.len(),
                            body
                        );
                        let _ = sock.write_all(resp.as_bytes()).await;
                        return;
                    }

                    if path.starts_with("/Items?") {
                        let start = parse_query_param(path, "StartIndex")
                            .and_then(|s| s.parse::<usize>().ok())
                            .unwrap_or(0);
                        let limit = parse_query_param(path, "Limit")
                            .and_then(|s| s.parse::<usize>().ok())
                            .unwrap_or(BROWSE_PAGE_SIZE);

                        if start > 0 && !p1_done.load(Ordering::SeqCst) {
                            early.store(true, Ordering::SeqCst);
                        }

                        let active = cur_in_flight.fetch_add(1, Ordering::SeqCst) + 1;
                        peak.fetch_max(active, Ordering::SeqCst);

                        tokio::time::sleep(Duration::from_millis(40)).await;

                        let end = (start + limit).min(items.len());
                        let slice = if start < items.len() {
                            &items[start..end]
                        } else {
                            &[]
                        };
                        let body = serde_json::json!({
                            "TotalRecordCount": items.len(),
                            "Items": slice,
                        })
                        .to_string();

                        cur_in_flight.fetch_sub(1, Ordering::SeqCst);
                        if start == 0 {
                            p1_done.store(true, Ordering::SeqCst);
                        }

                        let resp = format!(
                            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                            body.len(),
                            body
                        );
                        let _ = sock.write_all(resp.as_bytes()).await;
                    }
                });
            }
        });

        let base = format!("http://{addr}");
        let src = sample_jellyfin_source("jellyfin", base.clone(), "ParallelSecret");
        let entries = browse_source(&src, "").await.unwrap();

        assert_eq!(entries.len(), total_items);
        assert!(
            !later_page_started_before_page1_done.load(Ordering::SeqCst),
            "Page 1 must complete before remaining pages are dispatched"
        );
        let observed_peak = peak_in_flight.load(Ordering::SeqCst);
        assert!(
            (2..=BROWSE_MAX_CONCURRENT_PAGES).contains(&observed_peak),
            "Expected bounded concurrency in 2..=4, got {observed_peak}"
        );

        // Compute exact sequential reference entries and sort order.
        let headers = jellyfin_auth_headers(&src.secret);
        let mut expected: Vec<RemoteEntry> = all_items
            .iter()
            .map(|item| map_jellyfin_item(item, &base, src.id, &headers))
            .collect();
        expected.sort_by(|a, b| {
            b.is_dir
                .cmp(&a.is_dir)
                .then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase()))
        });
        assert_eq!(entry_snapshot(&entries), entry_snapshot(&expected));

        srv.abort();
    }

    #[tokio::test]
    async fn browse_aborts_concurrent_pages_on_error() {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();

        let srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = listener.accept().await else {
                    break;
                };
                tokio::spawn(async move {
                    let mut buf = [0u8; 4096];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    if n == 0 {
                        return;
                    }
                    let raw = String::from_utf8_lossy(&buf[..n]);
                    let first_line = raw.lines().next().unwrap_or("");
                    let path = first_line.split_whitespace().nth(1).unwrap_or("/");

                    if path == "/Users/Me" {
                        let body = r#"{"Id":"user-err","Name":"viewer"}"#;
                        let resp = format!(
                            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                            body.len(),
                            body
                        );
                        let _ = sock.write_all(resp.as_bytes()).await;
                        return;
                    }

                    if path.starts_with("/Items?") {
                        let start = parse_query_param(path, "StartIndex")
                            .and_then(|s| s.parse::<usize>().ok())
                            .unwrap_or(0);
                        if start == 0 {
                            let items: Vec<serde_json::Value> = (0..BROWSE_PAGE_SIZE)
                                .map(make_synthetic_item_json)
                                .collect();
                            let body = serde_json::json!({
                                "TotalRecordCount": 1000,
                                "Items": items,
                            })
                            .to_string();
                            let resp = format!(
                                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                body.len(),
                                body
                            );
                            let _ = sock.write_all(resp.as_bytes()).await;
                        } else if start == 400 {
                            let resp = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                            let _ = sock.write_all(resp.as_bytes()).await;
                        } else {
                            // Slow sibling pages should be aborted once page 400 fails.
                            tokio::time::sleep(Duration::from_secs(3)).await;
                            let body = r#"{"TotalRecordCount":1000,"Items":[]}"#;
                            let resp = format!(
                                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                body.len(),
                                body
                            );
                            let _ = sock.write_all(resp.as_bytes()).await;
                        }
                    }
                });
            }
        });

        let base = format!("http://{addr}");
        let src = sample_jellyfin_source("jellyfin", base, "AbortErrSecret");
        let started = Instant::now();
        let err = browse_source(&src, "").await.unwrap_err();
        let elapsed = started.elapsed();

        assert!(
            err.contains("Jellyfin/Emby HTTP 500"),
            "Expected formatted HTTP 500 error, got: {err}"
        );
        assert!(
            elapsed < Duration::from_secs(2),
            "Expected remaining slow tasks to be aborted promptly, took {elapsed:?}"
        );

        srv.abort();
    }

    #[tokio::test]
    async fn browse_falls_back_to_sequential_when_total_record_count_missing_or_zero() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        for omit_total in [false, true] {
            let total_items = 450usize;
            let all_items: Arc<Vec<serde_json::Value>> =
                Arc::new((0..total_items).map(make_synthetic_item_json).collect());
            let in_flight = Arc::new(AtomicUsize::new(0));
            let peak_in_flight = Arc::new(AtomicUsize::new(0));

            let items_c = Arc::clone(&all_items);
            let in_flight_c = Arc::clone(&in_flight);
            let peak_c = Arc::clone(&peak_in_flight);

            let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
            let addr = listener.local_addr().unwrap();

            let srv = tokio::spawn(async move {
                loop {
                    let Ok((mut sock, _)) = listener.accept().await else {
                        break;
                    };
                    let items = Arc::clone(&items_c);
                    let cur = Arc::clone(&in_flight_c);
                    let peak = Arc::clone(&peak_c);
                    tokio::spawn(async move {
                        let mut buf = [0u8; 4096];
                        let n = sock.read(&mut buf).await.unwrap_or(0);
                        if n == 0 {
                            return;
                        }
                        let raw = String::from_utf8_lossy(&buf[..n]);
                        let first_line = raw.lines().next().unwrap_or("");
                        let path = first_line.split_whitespace().nth(1).unwrap_or("/");

                        if path == "/Users/Me" {
                            let body = r#"{"Id":"user-seq","Name":"viewer"}"#;
                            let resp = format!(
                                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                body.len(),
                                body
                            );
                            let _ = sock.write_all(resp.as_bytes()).await;
                            return;
                        }

                        if path.starts_with("/Items?") {
                            let active = cur.fetch_add(1, Ordering::SeqCst) + 1;
                            peak.fetch_max(active, Ordering::SeqCst);
                            tokio::time::sleep(Duration::from_millis(10)).await;

                            let start = parse_query_param(path, "StartIndex")
                                .and_then(|s| s.parse::<usize>().ok())
                                .unwrap_or(0);
                            let limit = parse_query_param(path, "Limit")
                                .and_then(|s| s.parse::<usize>().ok())
                                .unwrap_or(BROWSE_PAGE_SIZE);
                            let end = (start + limit).min(items.len());
                            let slice = if start < items.len() {
                                &items[start..end]
                            } else {
                                &[]
                            };
                            let body = if omit_total {
                                serde_json::json!({ "Items": slice }).to_string()
                            } else {
                                serde_json::json!({
                                    "TotalRecordCount": 0,
                                    "Items": slice,
                                })
                                .to_string()
                            };

                            cur.fetch_sub(1, Ordering::SeqCst);
                            let resp = format!(
                                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                body.len(),
                                body
                            );
                            let _ = sock.write_all(resp.as_bytes()).await;
                        }
                    });
                }
            });

            let base = format!("http://{addr}");
            let src = sample_jellyfin_source("jellyfin", base, "SeqFallbackSecret");
            let entries = browse_source(&src, "").await.unwrap();
            assert_eq!(entries.len(), total_items);
            assert_eq!(
                peak_in_flight.load(Ordering::SeqCst),
                1,
                "Expected sequential fallback with peak_in_flight == 1"
            );

            srv.abort();
        }
    }

    #[tokio::test]
    async fn browse_bounded_concurrency_reduces_wall_clock_time_under_latency() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        let total_items = BROWSE_MAX_ITEMS; // 2000 items = 10 pages
        let per_request_delay = Duration::from_millis(40);
        let all_items: Arc<Vec<serde_json::Value>> =
            Arc::new((0..total_items).map(make_synthetic_item_json).collect());
        let in_flight = Arc::new(AtomicUsize::new(0));
        let peak_in_flight = Arc::new(AtomicUsize::new(0));
        let discovery_calls = Arc::new(AtomicUsize::new(0));

        let items_c = Arc::clone(&all_items);
        let in_flight_c = Arc::clone(&in_flight);
        let peak_c = Arc::clone(&peak_in_flight);
        let disc_c = Arc::clone(&discovery_calls);

        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();

        let srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = listener.accept().await else {
                    break;
                };
                let items = Arc::clone(&items_c);
                let cur = Arc::clone(&in_flight_c);
                let peak = Arc::clone(&peak_c);
                let disc = Arc::clone(&disc_c);
                tokio::spawn(async move {
                    let mut buf = [0u8; 4096];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    if n == 0 {
                        return;
                    }
                    let raw = String::from_utf8_lossy(&buf[..n]);
                    let first_line = raw.lines().next().unwrap_or("");
                    let path = first_line.split_whitespace().nth(1).unwrap_or("/");

                    if path == "/Users/Me" {
                        tokio::time::sleep(per_request_delay).await;
                        disc.fetch_add(1, Ordering::SeqCst);
                        let body = r#"{"Id":"user-bench","Name":"viewer"}"#;
                        let resp = format!(
                            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                            body.len(),
                            body
                        );
                        let _ = sock.write_all(resp.as_bytes()).await;
                        return;
                    }

                    if path.starts_with("/Items?") {
                        let active = cur.fetch_add(1, Ordering::SeqCst) + 1;
                        peak.fetch_max(active, Ordering::SeqCst);
                        tokio::time::sleep(per_request_delay).await;

                        let parent = parse_query_param(path, "ParentId").unwrap_or_default();
                        let body = if parent == "warmup" {
                            r#"{"TotalRecordCount":0,"Items":[]}"#.to_string()
                        } else {
                            let start = parse_query_param(path, "StartIndex")
                                .and_then(|s| s.parse::<usize>().ok())
                                .unwrap_or(0);
                            let limit = parse_query_param(path, "Limit")
                                .and_then(|s| s.parse::<usize>().ok())
                                .unwrap_or(BROWSE_PAGE_SIZE);
                            let end = (start + limit).min(items.len());
                            let slice = if start < items.len() {
                                &items[start..end]
                            } else {
                                &[]
                            };
                            serde_json::json!({
                                "TotalRecordCount": items.len(),
                                "Items": slice,
                            })
                            .to_string()
                        };

                        cur.fetch_sub(1, Ordering::SeqCst);
                        let resp = format!(
                            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                            body.len(),
                            body
                        );
                        let _ = sock.write_all(resp.as_bytes()).await;
                    }
                });
            }
        });

        let base = format!("http://{addr}");
        let src = sample_jellyfin_source("jellyfin", base, "BenchSecret");

        // Warm user ID cache so the timed call measures cached 10-page browse (4 waves vs 10 sequential).
        let _ = browse_source(&src, "warmup").await.unwrap();
        assert_eq!(discovery_calls.load(Ordering::SeqCst), 1);

        let started = Instant::now();
        let entries = browse_source(&src, "").await.unwrap();
        let elapsed = started.elapsed();

        assert_eq!(entries.len(), total_items);
        assert_eq!(discovery_calls.load(Ordering::SeqCst), 1);
        assert!(
            peak_in_flight.load(Ordering::SeqCst) <= BROWSE_MAX_CONCURRENT_PAGES,
            "Peak concurrency exceeded limit of 4"
        );

        // 10 sequential pages at 40ms each would take >= 400ms; 4 waves take ~160ms.
        // Use a generous 320ms bound to avoid flakiness while proving wall-clock improvement.
        let sequential_lower_bound = per_request_delay * 10;
        assert!(
            elapsed < sequential_lower_bound * 4 / 5,
            "Expected cached concurrent browse ({elapsed:?}) to beat sequential baseline (>= {sequential_lower_bound:?})"
        );

        srv.abort();
    }

    #[tokio::test]
    async fn list_and_search_subtitles_runs_item_and_remote_requests_concurrently() {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();

        let srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = listener.accept().await else {
                    break;
                };
                tokio::spawn(async move {
                    let mut buf = [0u8; 4096];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    if n == 0 {
                        return;
                    }
                    let raw = String::from_utf8_lossy(&buf[..n]);
                    let first_line = raw.lines().next().unwrap_or("");
                    let path = first_line.split_whitespace().nth(1).unwrap_or("/");

                    tokio::time::sleep(Duration::from_millis(200)).await;

                    let body = if path.starts_with("/Items?") {
                        serde_json::json!({
                            "Items": [{
                                "Id": "item-sub-1",
                                "Name": "Dune",
                                "MediaSources": [{
                                    "Id": "ms-1",
                                    "MediaStreams": [{
                                        "Type": "Subtitle",
                                        "Index": 2,
                                        "Codec": "subrip",
                                        "Language": "eng",
                                        "DisplayTitle": "English External",
                                        "IsExternal": true,
                                        "IsForced": false
                                    }]
                                }]
                            }]
                        })
                        .to_string()
                    } else if path.starts_with("/Items/item-sub-1/RemoteSearch/Subtitles/") {
                        serde_json::json!([{
                            "Id": "rem-42",
                            "Name": "Dune Remote English",
                            "Format": "srt",
                            "ThreeLetterISOLanguageName": "eng",
                            "DownloadCount": 500,
                            "CommunityRating": 8.5,
                            "IsHashMatch": true
                        }])
                        .to_string()
                    } else {
                        "[]".to_string()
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

        let src = sample_jellyfin_source("jellyfin", format!("http://{addr}"), "SubSecretTok");
        let started = Instant::now();
        let candidates = list_and_search_subtitles(&src, "item-sub-1", "en", 20)
            .await
            .unwrap();
        let elapsed = started.elapsed();

        assert!(
            elapsed < Duration::from_millis(320),
            "Expected parallel list_and_search_subtitles to finish in < 320ms, took {elapsed:?}"
        );
        assert_eq!(candidates.len(), 2);
        assert_eq!(candidates[0].id, "stream:ms-1:2");
        assert_eq!(candidates[1].id, "remote:rem-42");

        srv.abort();
    }

    #[tokio::test]
    async fn list_and_search_subtitles_preserves_error_semantics() {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();

        let srv = tokio::spawn(async move {
            loop {
                let Ok((mut sock, _)) = listener.accept().await else {
                    break;
                };
                tokio::spawn(async move {
                    let mut buf = [0u8; 4096];
                    let n = sock.read(&mut buf).await.unwrap_or(0);
                    if n == 0 {
                        return;
                    }
                    let raw = String::from_utf8_lossy(&buf[..n]);
                    let first_line = raw.lines().next().unwrap_or("");
                    let path = first_line.split_whitespace().nth(1).unwrap_or("/");

                    let resp = if path.contains("fail-item") && path.starts_with("/Items?") {
                        "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".to_string()
                    } else if path.starts_with("/Items?") {
                        let body = serde_json::json!({
                            "Items": [{
                                "Id": "fail-remote",
                                "Name": "Arrival",
                                "MediaSources": [{
                                    "Id": "ms-arr",
                                    "MediaStreams": [{
                                        "Type": "Subtitle",
                                        "Index": 3,
                                        "Codec": "subrip",
                                        "Language": "eng",
                                        "DisplayTitle": "Server English",
                                        "IsExternal": false,
                                        "IsForced": false
                                    }]
                                }]
                            }]
                        })
                        .to_string();
                        format!(
                            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                            body.len(),
                            body
                        )
                    } else {
                        // Remote search fails -> must degrade silently
                        "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            .to_string()
                    };
                    let _ = sock.write_all(resp.as_bytes()).await;
                });
            }
        });

        let src = sample_jellyfin_source("jellyfin", format!("http://{addr}"), "SubSecretTok");

        // 1. Item metadata failure returns Err
        let err = list_and_search_subtitles(&src, "fail-item", "en", 20)
            .await
            .expect_err("Item metadata HTTP failure must return Err");
        assert!(!err.is_empty());

        // 2. Remote search failure degrades silently and still returns server-hosted streams
        let ok_res = list_and_search_subtitles(&src, "fail-remote", "en", 20)
            .await
            .expect("Remote search failure must degrade silently");
        assert_eq!(ok_res.len(), 1);
        assert_eq!(ok_res[0].id, "stream:ms-arr:3");

        srv.abort();
    }
}
