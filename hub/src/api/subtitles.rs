use super::*;

pub(super) async fn search_subtitle_providers(
    providers: Vec<Box<dyn crate::providers::subtitles::SubtitleProvider>>,
    search_req: crate::providers::subtitles::SubtitleSearchRequest,
) -> Vec<crate::providers::subtitles::SubtitleProviderOutcome> {
    let search_req = Arc::new(search_req);
    let mut join_set = tokio::task::JoinSet::new();
    for (idx, prov) in providers.into_iter().enumerate() {
        let req = Arc::clone(&search_req);
        join_set.spawn(async move {
            let outcome = prov.search(&req).await;
            (idx, outcome)
        });
    }

    let mut indexed_outcomes = Vec::with_capacity(join_set.len());
    while let Some(res) = join_set.join_next().await {
        if let Ok(item) = res {
            indexed_outcomes.push(item);
        }
    }
    indexed_outcomes.sort_by_key(|(idx, _)| *idx);
    indexed_outcomes
        .into_iter()
        .map(|(_, outcome)| outcome)
        .collect()
}

fn resolve_jellyfin_source_for_subtitle(
    db: &LibraryDb,
    source_id: i64,
    media_path: &str,
) -> Option<crate::db::RemoteSource> {
    if source_id > 0
        && let Ok(src) = db.get_source(source_id)
        && matches!(src.protocol.as_str(), "jellyfin" | "emby")
    {
        return Some(src);
    }
    if !media_path.is_empty()
        && let Ok(sources) = db.list_sources()
    {
        let trimmed = media_path.trim();
        for src in sources {
            if matches!(src.protocol.as_str(), "jellyfin" | "emby") {
                let base = src.url.trim_end_matches('/');
                if !base.is_empty() && trimmed.starts_with(base) {
                    return Some(src);
                }
            }
        }
    }
    None
}

pub(super) async fn handle(
    method: &str,
    params: &Value,
    db: &LibraryDb,
    thumb_dir: &Path,
) -> Option<Value> {
    let result = match method {
        "subtitles.config_get" => {
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                let (configured, storage) = db_c
                    .provider_secret_status(crate::providers::subtitles::OPENSUBTITLES_SECRET_KEY);
                let base_url = db_c
                    .get_setting(crate::providers::subtitles::OPENSUBTITLES_BASE_URL_SETTING)
                    .filter(|s| !s.trim().is_empty())
                    .unwrap_or_else(|| {
                        crate::providers::subtitles::DEFAULT_OPENSUBTITLES_BASE_URL.to_string()
                    });
                (configured, storage, base_url)
            })
            .await
            {
                Ok((configured, storage, base_url)) => json!({
                    "ok": true,
                    "publicProvider": "opensubtitles",
                    "apiKeyConfigured": configured,
                    "secretStorage": storage,
                    "baseUrl": base_url
                }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "subtitles.config_set" => {
            let api_key = params
                .get("apiKey")
                .and_then(Value::as_str)
                .map(str::to_string);
            let base_url = params
                .get("baseUrl")
                .and_then(Value::as_str)
                .map(|s| s.trim().to_string());
            if let Some(ref url_str) = base_url
                && !url_str.is_empty()
                && let Err(err) =
                    crate::providers::subtitles::validate_opensubtitles_base_url(url_str)
            {
                json!({ "ok": false, "error": err })
            } else {
                let db_c = db.clone();
                match tokio::task::spawn_blocking(move || -> Result<Value, String> {
                    let mut storage_override: Option<String> = None;
                    let mut warning: Option<String> = None;
                    if let Some(key_val) = api_key {
                        let (storage, warn) = db_c
                            .set_provider_secret(
                                crate::providers::subtitles::OPENSUBTITLES_SECRET_KEY,
                                &key_val,
                            )
                            .map_err(|e| e.to_string())?;
                        storage_override = Some(storage);
                        warning = warn;
                    }
                    if let Some(url_val) = base_url {
                        db_c.set_setting(
                            crate::providers::subtitles::OPENSUBTITLES_BASE_URL_SETTING,
                            &url_val,
                        )
                        .map_err(|e| e.to_string())?;
                    }
                    let (configured, current_storage) = db_c.provider_secret_status(
                        crate::providers::subtitles::OPENSUBTITLES_SECRET_KEY,
                    );
                    let effective_url = db_c
                        .get_setting(crate::providers::subtitles::OPENSUBTITLES_BASE_URL_SETTING)
                        .filter(|s| !s.trim().is_empty())
                        .unwrap_or_else(|| {
                            crate::providers::subtitles::DEFAULT_OPENSUBTITLES_BASE_URL.to_string()
                        });
                    Ok(json!({
                        "ok": true,
                        "publicProvider": "opensubtitles",
                        "apiKeyConfigured": configured,
                        "secretStorage": storage_override.unwrap_or(current_storage),
                        "baseUrl": effective_url,
                        "warning": warning.unwrap_or_default()
                    }))
                })
                .await
                {
                    Ok(Ok(v)) => v,
                    Ok(Err(e)) => json!({ "ok": false, "error": e }),
                    Err(e) => json!({ "ok": false, "error": e.to_string() }),
                }
            }
        }
        "subtitles.search" => {
            let explicit_query = params
                .get("query")
                .and_then(Value::as_str)
                .map(str::to_string);
            let media_path = params
                .get("mediaPath")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let language = params
                .get("language")
                .and_then(Value::as_str)
                .unwrap_or("all")
                .trim()
                .to_string();
            let provider_filter = params
                .get("provider")
                .and_then(Value::as_str)
                .unwrap_or("all")
                .trim()
                .to_ascii_lowercase();
            let source_id = params.get("sourceId").and_then(Value::as_i64).unwrap_or(0);
            let explicit_season = params
                .get("season")
                .and_then(Value::as_u64)
                .and_then(|v| u32::try_from(v).ok());
            let explicit_episode = params
                .get("episode")
                .and_then(Value::as_u64)
                .and_then(|v| u32::try_from(v).ok());
            let explicit_item_id = params
                .get("itemId")
                .and_then(Value::as_str)
                .map(str::trim)
                .filter(|s| !s.is_empty())
                .map(str::to_string);
            let limit = params
                .get("limit")
                .and_then(Value::as_u64)
                .map(|v| (v as usize).clamp(1, 50))
                .unwrap_or(20);

            let mp_meta = media_path.clone();
            let q_meta = explicit_query.clone();
            let derived = tokio::task::spawn_blocking(move || {
                crate::providers::subtitles::derive_search_metadata(
                    &mp_meta,
                    q_meta.as_deref(),
                    explicit_season,
                    explicit_episode,
                )
            })
            .await
            .unwrap_or_default();

            let db_c = db.clone();
            let mp_src = media_path.clone();
            let (jf_source, os_api_key, os_base_url) = tokio::task::spawn_blocking(move || {
                let jf = resolve_jellyfin_source_for_subtitle(&db_c, source_id, &mp_src);
                let os_key =
                    db_c.get_provider_secret(crate::providers::subtitles::OPENSUBTITLES_SECRET_KEY);
                let os_url =
                    db_c.get_setting(crate::providers::subtitles::OPENSUBTITLES_BASE_URL_SETTING);
                (jf, os_key, os_url)
            })
            .await
            .unwrap_or((None, None, None));

            let search_req = crate::providers::subtitles::SubtitleSearchRequest {
                query: derived.query.clone(),
                language,
                media_path,
                season: derived.season,
                episode: derived.episode,
                movie_hash: derived.movie_hash.clone(),
                item_id: explicit_item_id.or(derived.item_id.clone()),
                limit,
            };

            let mut providers: Vec<Box<dyn crate::providers::subtitles::SubtitleProvider>> =
                Vec::new();
            let want_jellyfin =
                matches!(provider_filter.as_str(), "" | "all" | "jellyfin" | "emby");
            let want_public = matches!(
                provider_filter.as_str(),
                "" | "all" | "opensubtitles" | "public"
            );

            if want_jellyfin && let Some(src) = jf_source {
                providers.push(Box::new(
                    crate::providers::subtitles::JellyfinEmbySubtitleProvider { source: src },
                ));
            }
            if want_public {
                providers.push(Box::new(
                    crate::providers::subtitles::OpenSubtitlesProvider::new(
                        os_base_url,
                        os_api_key,
                    ),
                ));
            }

            let mut all_candidates = Vec::new();
            let mut provider_statuses = Vec::new();
            let mut needs_setup = false;
            let mut setup_message = String::new();
            let mut errors = Vec::new();

            let outcomes = search_subtitle_providers(providers, search_req).await;
            for outcome in outcomes {
                if outcome.needs_setup {
                    needs_setup = true;
                    if setup_message.is_empty() && !outcome.setup_message.is_empty() {
                        setup_message = outcome.setup_message.clone();
                    }
                }
                if !outcome.error.is_empty() {
                    errors.push(format!("{}: {}", outcome.provider_name, outcome.error));
                }
                provider_statuses.push(json!({
                    "provider": outcome.provider,
                    "providerName": outcome.provider_name,
                    "configured": outcome.configured,
                    "needsSetup": outcome.needs_setup,
                    "setupMessage": outcome.setup_message,
                    "error": outcome.error,
                    "count": outcome.candidates.len()
                }));
                all_candidates.extend(outcome.candidates);
            }

            all_candidates.sort_by(|a, b| {
                b.score
                    .partial_cmp(&a.score)
                    .unwrap_or(std::cmp::Ordering::Equal)
                    .then_with(|| b.download_count.cmp(&a.download_count))
            });
            all_candidates.truncate(limit);

            let ok = !all_candidates.is_empty() || errors.is_empty() || needs_setup;
            let summary_err = if all_candidates.is_empty() && !errors.is_empty() {
                errors.join("；")
            } else {
                String::new()
            };

            json!({
                "ok": ok,
                "results": all_candidates,
                "derivedQuery": derived.query,
                "derivedSeason": derived.season,
                "derivedEpisode": derived.episode,
                "providers": provider_statuses,
                "needsSetup": needs_setup,
                "setupMessage": setup_message,
                "error": summary_err
            })
        }
        "subtitles.download" => {
            let provider_name = params
                .get("provider")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_ascii_lowercase();
            let subtitle_id = params
                .get("subtitleId")
                .or_else(|| params.get("id"))
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let filename = params
                .get("filename")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let format = params
                .get("format")
                .and_then(Value::as_str)
                .unwrap_or("srt")
                .to_string();
            let language = params
                .get("language")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let source_id = params.get("sourceId").and_then(Value::as_i64);
            let item_id = params
                .get("itemId")
                .and_then(Value::as_str)
                .map(str::to_string);
            let media_source_id = params
                .get("mediaSourceId")
                .and_then(Value::as_str)
                .map(str::to_string);
            let stream_index = params.get("streamIndex").and_then(Value::as_i64);
            let remote_subtitle_id = params
                .get("remoteSubtitleId")
                .and_then(Value::as_str)
                .map(str::to_string);

            // Early fail-fast filename & extension validation before any network request
            let check_filename = if filename.trim().is_empty() {
                format!("subtitle.{format}")
            } else {
                filename.clone()
            };
            if let Err(err) = crate::providers::subtitles::sanitize_subtitle_filename(
                &check_filename,
                "subtitle",
                &format,
            ) {
                json!({ "ok": false, "error": err })
            } else {
                let dl_req = crate::providers::subtitles::SubtitleDownloadRequest {
                    provider: provider_name.clone(),
                    subtitle_id,
                    filename,
                    format,
                    language,
                    source_id,
                    item_id,
                    media_source_id,
                    stream_index,
                    remote_subtitle_id,
                };

                let db_c = db.clone();
                let prov_res: Result<
                    Box<dyn crate::providers::subtitles::SubtitleProvider>,
                    String,
                > = match provider_name.as_str() {
                    "jellyfin" | "emby" => {
                        let sid = source_id.unwrap_or(0);
                        tokio::task::spawn_blocking(move || {
                            resolve_jellyfin_source_for_subtitle(&db_c, sid, "")
                        })
                        .await
                        .ok()
                        .flatten()
                        .map(|src| {
                            Box::new(crate::providers::subtitles::JellyfinEmbySubtitleProvider {
                                source: src,
                            })
                                as Box<dyn crate::providers::subtitles::SubtitleProvider>
                        })
                        .ok_or_else(|| "未找到对应的 Jellyfin / Emby 媒体服务器配置".to_string())
                    }
                    "opensubtitles" | "public" => {
                        let (os_key, os_url) = tokio::task::spawn_blocking(move || {
                            (
                                db_c.get_provider_secret(
                                    crate::providers::subtitles::OPENSUBTITLES_SECRET_KEY,
                                ),
                                db_c.get_setting(
                                    crate::providers::subtitles::OPENSUBTITLES_BASE_URL_SETTING,
                                ),
                            )
                        })
                        .await
                        .unwrap_or((None, None));
                        Ok(Box::new(
                            crate::providers::subtitles::OpenSubtitlesProvider::new(os_url, os_key),
                        ))
                    }
                    other => Err(format!("不支持的字幕提供方: {other}")),
                };

                match prov_res {
                    Err(e) => json!({ "ok": false, "error": e }),
                    Ok(prov) => match prov.download_bytes(&dl_req).await {
                        Err(e) => json!({ "ok": false, "error": e }),
                        Ok((bytes, suggested_name, ext)) => {
                            let cache_dir = thumb_dir.join("subtitles");
                            let size_bytes = bytes.len();
                            let prov_id = prov.id().to_string();
                            match tokio::task::spawn_blocking(move || {
                                crate::providers::subtitles::write_subtitle_to_cache_dir(
                                    &cache_dir,
                                    &suggested_name,
                                    &prov_id,
                                    &ext,
                                    &bytes,
                                )
                            })
                            .await
                            {
                                Ok(Ok((saved_path, saved_name, valid_ext))) => json!({
                                    "ok": true,
                                    "localPath": saved_path.to_string_lossy(),
                                    "filename": saved_name,
                                    "format": valid_ext,
                                    "sizeBytes": size_bytes,
                                    "provider": prov.id()
                                }),
                                Ok(Err(e)) => json!({ "ok": false, "error": e }),
                                Err(e) => json!({ "ok": false, "error": e.to_string() }),
                            }
                        }
                    },
                }
            }
        }
        _ => return None,
    };
    Some(result)
}
