use super::*;

fn dir_files_bytes_and_count(dir: &Path) -> (u64, u64) {
    if !dir.is_dir() {
        return (0, 0);
    }
    let mut bytes = 0u64;
    let mut count = 0u64;
    if let Ok(rd) = std::fs::read_dir(dir) {
        for ent in rd.flatten() {
            let p = ent.path();
            if p.is_file()
                && let Ok(meta) = ent.metadata()
            {
                bytes = bytes.saturating_add(meta.len());
                count += 1;
            }
        }
    }
    (bytes, count)
}

fn is_disposable_root_thumb(fname: &str) -> bool {
    // Disposable auto-generated video thumbnails & temp files; NEVER wipe user collectibles (`ticket_forged_*`, `cover_*`)!
    fname.starts_with("thumb_") || fname.contains(".tmp.")
}

fn compute_cache_stats(thumb_dir: &Path) -> Value {
    let (scrub_bytes, scrub_count) = dir_files_bytes_and_count(&thumb_dir.join("scrub"));
    let (audio_bytes, audio_count) = dir_files_bytes_and_count(&thumb_dir.join("ticket_audio"));
    let (forge_bytes, forge_count) = dir_files_bytes_and_count(&thumb_dir.join("forge"));

    let mut root_thumb_bytes = 0u64;
    let mut root_thumb_count = 0u64;
    if thumb_dir.is_dir()
        && let Ok(rd) = std::fs::read_dir(thumb_dir)
    {
        for ent in rd.flatten() {
            let p = ent.path();
            if p.is_file() {
                let fname = ent.file_name().to_string_lossy().to_string();
                if is_disposable_root_thumb(&fname)
                    && let Ok(meta) = ent.metadata()
                {
                    root_thumb_bytes = root_thumb_bytes.saturating_add(meta.len());
                    root_thumb_count += 1;
                }
            }
        }
    }
    let thumbs_bytes = root_thumb_bytes.saturating_add(forge_bytes);
    let thumbs_count = root_thumb_count.saturating_add(forge_count);
    let total_bytes = thumbs_bytes
        .saturating_add(scrub_bytes)
        .saturating_add(audio_bytes);

    json!({
        "ok": true,
        "totalBytes": total_bytes,
        "thumbsBytes": thumbs_bytes,
        "scrubBytes": scrub_bytes,
        "audioBytes": audio_bytes,
        "thumbsCount": thumbs_count,
        "scrubCount": scrub_count,
        "audioCount": audio_count
    })
}

fn delete_all_files_in_dir(dir: &Path) -> (u64, u64) {
    if !dir.is_dir() {
        return (0, 0);
    }
    let mut freed = 0u64;
    let mut removed = 0u64;
    if let Ok(rd) = std::fs::read_dir(dir) {
        for ent in rd.flatten() {
            let p = ent.path();
            if p.is_file() {
                let len = ent.metadata().map(|m| m.len()).unwrap_or(0);
                if std::fs::remove_file(&p).is_ok() {
                    freed = freed.saturating_add(len);
                    removed += 1;
                }
            }
        }
    }
    (freed, removed)
}

fn clear_cache_scope(
    thumb_dir: &Path,
    db: &LibraryDb,
    scope: &str,
) -> Result<(u64, u64, String), String> {
    let norm = if scope.is_empty() { "all" } else { scope };
    if !matches!(norm, "all" | "scrub" | "audio" | "thumbs" | "subtitles") {
        return Err(format!(
            "Invalid cache scope '{norm}' (expected all | scrub | audio | thumbs | subtitles)"
        ));
    }
    let mut freed = 0u64;
    let mut removed = 0u64;

    if norm == "all" || norm == "scrub" {
        let (f, r) = delete_all_files_in_dir(&thumb_dir.join("scrub"));
        freed = freed.saturating_add(f);
        removed = removed.saturating_add(r);
    }
    if norm == "all" || norm == "audio" {
        let (f, r) = delete_all_files_in_dir(&thumb_dir.join("ticket_audio"));
        freed = freed.saturating_add(f);
        removed = removed.saturating_add(r);
    }
    if norm == "all" || norm == "subtitles" {
        let (f, r) = delete_all_files_in_dir(&thumb_dir.join("subtitles"));
        freed = freed.saturating_add(f);
        removed = removed.saturating_add(r);
    }
    if norm == "all" || norm == "thumbs" {
        let (f, r) = delete_all_files_in_dir(&thumb_dir.join("forge"));
        freed = freed.saturating_add(f);
        removed = removed.saturating_add(r);

        let mut deleted_paths = std::collections::HashSet::new();
        if thumb_dir.is_dir()
            && let Ok(rd) = std::fs::read_dir(thumb_dir)
        {
            for ent in rd.flatten() {
                let p = ent.path();
                if p.is_file() {
                    let fname = ent.file_name().to_string_lossy().to_string();
                    if is_disposable_root_thumb(&fname) {
                        let len = ent.metadata().map(|m| m.len()).unwrap_or(0);
                        if std::fs::remove_file(&p).is_ok() {
                            freed = freed.saturating_add(len);
                            removed += 1;
                            deleted_paths.insert(p.to_string_lossy().to_string());
                        }
                    }
                }
            }
        }
        let _ = db.clear_deleted_thumb_refs(&deleted_paths);
    }

    Ok((freed, removed, norm.to_string()))
}

pub(super) async fn handle(
    method: &str,
    params: &Value,
    db: &LibraryDb,
    thumb_dir: &Path,
    mcp_info: &McpRuntimeInfo,
) -> Option<Value> {
    let result = match method {
        "hub.ping" => {
            let count = db.item_count_fast();
            json!({
                "version": env!("CARGO_PKG_VERSION"),
                "itemCount": count,
                "pendingThumbs": scanner::pending_thumb_count(),
                "status": "ok"
            })
        }
        "hub.mcp_info" => {
            json!({
                "endpoint": mcp_info.endpoint,
                "tokenPath": mcp_info.token_path,
                "token": mcp_info.token,
                "readOnly": mcp_info.read_only.load(Ordering::Acquire)
            })
        }
        "hub.memory_stats" => {
            let (memory_budget, agg) =
                if let Some(proxy) = crate::media_io::stream_proxy::try_shared_stream_proxy() {
                    let budget = proxy.memory_budget();
                    let agg = proxy.aggregate_stats().await;
                    (budget, agg)
                } else {
                    let budget = tokio::task::spawn_blocking(
                        crate::media_io::memory_budget::CacheMemoryBudget::probe,
                    )
                    .await
                    .unwrap_or_else(|_| crate::media_io::memory_budget::CacheMemoryBudget::probe());
                    let agg = crate::media_io::stream_proxy::ProxyAggregateStats {
                        aggregate_cache_budget_bytes: budget.cache_bytes,
                        ..Default::default()
                    };
                    (budget, agg)
                };
            let img = crate::scanner::imgdecode::image_decode_memory_stats();
            let rss_bytes = crate::media_io::memory_budget::process_rss_bytes();
            json!({
                "ok": true,
                "cgroupLimitBytes": memory_budget.cgroup_limit_bytes,
                "cgroupHeadroomBytesAtStart": memory_budget.cgroup_headroom_bytes,
                "hostAvailableBytesAtStart": memory_budget.host_available_bytes,
                "aggregateCacheBudgetBytes": agg.aggregate_cache_budget_bytes,
                "reservedCacheBytes": agg.reserved_cache_bytes,
                "cachedBytes": agg.cached_bytes,
                "consumerPinnedBytes": agg.consumer_pinned_bytes,
                "evictedPinnedBytes": agg.evicted_pinned_bytes,
                "retainedCacheBytes": agg.retained_bytes,
                "activeStreams": agg.active_streams,
                "activeLeases": agg.active_leases,
                "activeRequestLeases": agg.active_request_leases,
                "activeSliceLeases": agg.active_slice_leases,
                "pendingFetches": agg.pending_fetches,
                "imageDecodeBudgetBytes": img.budget_bytes,
                "imageDecodeInFlightBytes": img.in_flight_bytes,
                "imageDecodePeakBytes": img.peak_bytes,
                "imageDecodeActiveOps": img.active_decodes,
                "imageDecodeRejectedCount": img.rejected_count,
                "processRssBytes": rss_bytes
            })
        }
        "settings.get" => {
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                let settings = db_c.try_get_all_settings()?;
                let migration = db_c.config_migration_info()?;
                Ok::<_, rusqlite::Error>((settings, migration))
            })
            .await
            {
                Ok(Ok((settings, migration))) => {
                    json!({
                        "ok": true,
                        "schemaVersion": crate::config::SCHEMA_VERSION,
                        "settings": settings,
                        "migration": migration
                    })
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "settings": {} }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "settings": {} }),
            }
        }
        "settings.schema" => crate::config::schema(),
        "settings.export" => {
            let include_defaults = params
                .get("includeDefaults")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                let settings = db_c.try_get_all_settings()?;
                let migration = db_c.config_migration_info()?;
                Ok::<_, rusqlite::Error>((settings, migration))
            })
            .await
            {
                Ok(Ok((settings, migration))) => {
                    crate::config::build_export_document(&settings, &migration, include_defaults)
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "settings.import" => {
            let requested_dry_run = params
                .get("dryRun")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            match crate::config::compile_import(params) {
                Err(failure) => json!({
                    "ok": false,
                    "dryRun": requested_dry_run,
                    "applied": false,
                    "rolledBack": false,
                    "schemaVersion": crate::config::SCHEMA_VERSION,
                    "error": failure.message,
                    "fieldErrors": failure.field_errors
                }),
                Ok(compiled) => {
                    let count = compiled.entries.len();
                    let mode_str = compiled.mode.as_str();
                    if compiled.dry_run {
                        json!({
                            "ok": true,
                            "dryRun": true,
                            "applied": false,
                            "schemaVersion": compiled.schema_version,
                            "migrated": compiled.migrated,
                            "migratedFrom": compiled.migrated_from,
                            "migrationsApplied": compiled.migrations_applied,
                            "mode": mode_str,
                            "validatedCount": count,
                            "normalizedSettings": compiled.normalized_settings,
                            "fieldErrors": []
                        })
                    } else {
                        let read_only = compiled
                            .entries
                            .iter()
                            .find(|(key, _)| key == "mcp_read_only")
                            .map(|(_, value)| value == "1");
                        let clear_existing = compiled.mode == crate::config::ImportMode::Replace;
                        let entries = compiled.entries;
                        let db_c = db.clone();
                        match tokio::task::spawn_blocking(move || {
                            db_c.replace_all_settings(&entries, clear_existing)
                        })
                        .await
                        {
                            Ok(Ok(())) => {
                                if clear_existing {
                                    mcp_info
                                        .read_only
                                        .store(read_only.unwrap_or(false), Ordering::Release);
                                } else if let Some(ro) = read_only {
                                    mcp_info.read_only.store(ro, Ordering::Release);
                                }
                                json!({
                                    "ok": true,
                                    "dryRun": false,
                                    "applied": true,
                                    "schemaVersion": compiled.schema_version,
                                    "migrated": compiled.migrated,
                                    "migratedFrom": compiled.migrated_from,
                                    "migrationsApplied": compiled.migrations_applied,
                                    "mode": mode_str,
                                    "appliedCount": count,
                                    "normalizedSettings": compiled.normalized_settings,
                                    "fieldErrors": []
                                })
                            }
                            Ok(Err(error)) => json!({
                                "ok": false,
                                "dryRun": false,
                                "applied": false,
                                "rolledBack": true,
                                "schemaVersion": compiled.schema_version,
                                "error": error.to_string(),
                                "fieldErrors": []
                            }),
                            Err(error) => json!({
                                "ok": false,
                                "dryRun": false,
                                "applied": false,
                                "rolledBack": true,
                                "schemaVersion": compiled.schema_version,
                                "error": error.to_string(),
                                "fieldErrors": []
                            }),
                        }
                    }
                }
            }
        }
        "settings.apply" | "settings.apply_profile" => {
            match crate::config::compile_update_detailed(params, method == "settings.apply_profile")
            {
                Ok(compiled) => {
                    let applied_count = compiled.entries.len();
                    let profile = compiled.profile;
                    let values = compiled.entries;
                    let read_only = values
                        .iter()
                        .find(|(key, _)| key == "mcp_read_only")
                        .map(|(_, value)| value == "1");
                    let db_c = db.clone();
                    match tokio::task::spawn_blocking(move || db_c.apply_settings(&values)).await {
                        Ok(Ok(())) => {
                            if let Some(read_only) = read_only {
                                mcp_info.read_only.store(read_only, Ordering::Release);
                            }
                            let mut resp = json!({
                                "ok": true,
                                "schemaVersion": crate::config::SCHEMA_VERSION,
                                "appliedCount": applied_count,
                                "fieldErrors": []
                            });
                            if let Some(p) = profile {
                                resp["profile"] = json!(p);
                            }
                            resp
                        }
                        Ok(Err(error)) => json!({
                            "ok": false,
                            "rolledBack": true,
                            "error": error.to_string(),
                            "fieldErrors": []
                        }),
                        Err(error) => json!({
                            "ok": false,
                            "rolledBack": true,
                            "error": error.to_string(),
                            "fieldErrors": []
                        }),
                    }
                }
                Err(failure) => json!({
                    "ok": false,
                    "error": failure.message,
                    "fieldErrors": failure.field_errors
                }),
            }
        }
        "settings.set" => {
            let key = params
                .get("key")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            match crate::config::normalize_setting_detailed(
                &key,
                params.get("value").unwrap_or(&Value::Null),
                false,
                false,
            ) {
                Err(err) => json!({
                    "ok": false,
                    "error": err.message,
                    "fieldErrors": [err]
                }),
                Ok((value, _)) => {
                    let db_c = db.clone();
                    let key_c = key.clone();
                    let val_c = value.clone();
                    match tokio::task::spawn_blocking(move || db_c.set_setting(&key_c, &val_c))
                        .await
                    {
                        Ok(Ok(())) => {
                            // Persist to DB BEFORE updating in-memory atomic so state never diverges on DB error!
                            if key == "mcp_read_only" {
                                mcp_info
                                    .read_only
                                    .store(value == "true" || value == "1", Ordering::Release);
                            }
                            json!({ "ok": true })
                        }
                        Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                        Err(e) => json!({ "ok": false, "error": e.to_string() }),
                    }
                }
            }
        }
        "extensions.list" => {
            let ext_root = crate::config::resolve_extensions_root(thumb_dir);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                let statuses = db_c.list_extension_statuses().unwrap_or_default();
                let report = crate::config::list_shader_extensions_in_root(&ext_root, &statuses);
                (report, statuses)
            })
            .await
            {
                Ok((report, statuses)) => {
                    let mut recorded: Vec<_> = statuses.into_values().collect();
                    recorded.sort_by(|a, b| a.id.cmp(&b.id));
                    json!({
                        "ok": true,
                        "extensionsDir": report.extensions_dir,
                        "extensions": report.extensions,
                        "invalidManifests": report.invalid_manifests,
                        "recordedStatuses": recorded
                    })
                }
                Err(e) => json!({ "ok": false, "error": e.to_string(), "extensions": [] }),
            }
        }
        "extensions.validate" => {
            let ext_root = crate::config::resolve_extensions_root(thumb_dir);
            let manifest_opt = params
                .get("manifest")
                .or_else(|| params.get("manifestPath"))
                .or_else(|| params.get("path"))
                .and_then(Value::as_str)
                .map(|s| s.trim().to_string())
                .filter(|s| !s.is_empty());
            let id_opt = params
                .get("id")
                .and_then(Value::as_str)
                .map(|s| s.trim().to_string())
                .filter(|s| !s.is_empty());
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                let target_spec = if let Some(m) = manifest_opt {
                    m
                } else if let Some(ext_id) = id_opt {
                    if !crate::config::is_safe_extension_id(&ext_id) {
                        return Err(crate::config::ExtensionValidationError {
                            code: "invalid_id".into(),
                            message: "Invalid shader extension id".into(),
                            manifest_file: ext_id,
                            field_errors: vec![crate::config::FieldError {
                                key: "id".into(),
                                code: "invalid_id".into(),
                                message: "Extension id must match ^[a-z0-9][a-z0-9._-]{0,63}$"
                                    .into(),
                                expected: None,
                            }],
                        });
                    }
                    let direct = format!("{ext_id}.json");
                    if ext_root.join(&direct).exists() {
                        direct
                    } else {
                        let report = crate::config::list_shader_extensions_in_root(
                            &ext_root,
                            &std::collections::HashMap::new(),
                        );
                        if let Some(found) = report
                            .extensions
                            .into_iter()
                            .find(|e| e.extension.id == ext_id)
                        {
                            found.extension.manifest_file
                        } else {
                            direct
                        }
                    }
                } else {
                    return Err(crate::config::ExtensionValidationError {
                        code: "missing_field".into(),
                        message: "Missing 'manifest' or 'id' parameter".into(),
                        manifest_file: String::new(),
                        field_errors: vec![crate::config::FieldError {
                            key: "manifest".into(),
                            code: "missing_field".into(),
                            message: "Provide 'manifest' filename or 'id'".into(),
                            expected: None,
                        }],
                    });
                };
                let validated =
                    crate::config::validate_shader_extension_in_root(&ext_root, &target_spec)?;
                let status = db_c.get_extension_status(&validated.id).ok().flatten();
                Ok((validated, status))
            })
            .await
            {
                Ok(Ok((ext, status_rec))) => json!({
                    "ok": true,
                    "valid": true,
                    "extension": ext,
                    "status": status_rec.as_ref().map(|r| r.status.as_str()).unwrap_or("validated"),
                    "statusReason": status_rec.as_ref().map(|r| r.reason.as_str()).unwrap_or(""),
                    "compileLog": status_rec.as_ref().map(|r| r.compile_log.as_str()).unwrap_or(""),
                    "fieldErrors": []
                }),
                Ok(Err(err)) => json!({
                    "ok": false,
                    "valid": false,
                    "code": err.code,
                    "error": err.message,
                    "manifestFile": err.manifest_file,
                    "fieldErrors": err.field_errors
                }),
                Err(e) => json!({ "ok": false, "valid": false, "error": e.to_string() }),
            }
        }
        "extensions.remove" => {
            let ext_root = crate::config::resolve_extensions_root(thumb_dir);
            let ext_id = params
                .get("id")
                .and_then(Value::as_str)
                .map(|s| s.trim().to_string());
            let manifest = params
                .get("manifest")
                .or_else(|| params.get("manifestPath"))
                .or_else(|| params.get("path"))
                .and_then(Value::as_str)
                .map(|s| s.trim().to_string());
            let remove_shaders = params
                .get("removeShaders")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || {
                let report = crate::config::remove_shader_extension_in_root(
                    &ext_root,
                    ext_id.as_deref(),
                    manifest.as_deref(),
                    remove_shaders,
                )?;
                if !report.id.is_empty() {
                    let rec = crate::config::ExtensionStatusRecord {
                        id: report.id.clone(),
                        manifest_file: report.removed_manifest.clone(),
                        status: "removed".into(),
                        reason: "Removed via extensions.remove".into(),
                        compile_log: String::new(),
                        shader_file: String::new(),
                        updated_at: chrono::Utc::now().to_rfc3339(),
                    };
                    let _ = db_c.upsert_extension_status(&rec);
                }
                Ok::<_, crate::config::ExtensionValidationError>(report)
            })
            .await
            {
                Ok(Ok(report)) => json!({
                    "ok": true,
                    "removed": true,
                    "id": report.id,
                    "removedManifest": report.removed_manifest,
                    "removedShaders": report.removed_shaders,
                    "retainedSharedShaders": report.retained_shared_shaders
                }),
                Ok(Err(err)) => json!({
                    "ok": false,
                    "removed": false,
                    "code": err.code,
                    "error": err.message,
                    "manifestFile": err.manifest_file,
                    "fieldErrors": err.field_errors
                }),
                Err(e) => json!({ "ok": false, "removed": false, "error": e.to_string() }),
            }
        }
        "extensions.record_status" => {
            match crate::config::validate_extension_status_update(params) {
                Err(failure) => json!({
                    "ok": false,
                    "error": failure.message,
                    "fieldErrors": failure.field_errors
                }),
                Ok(record) => {
                    let db_c = db.clone();
                    let rec_clone = record.clone();
                    match tokio::task::spawn_blocking(move || {
                        db_c.upsert_extension_status(&rec_clone)
                    })
                    .await
                    {
                        Ok(Ok(())) => json!({
                            "ok": true,
                            "id": record.id,
                            "manifestFile": record.manifest_file,
                            "status": record.status,
                            "reason": record.reason,
                            "compileLog": record.compile_log,
                            "shaderFile": record.shader_file,
                            "updatedAt": record.updated_at
                        }),
                        Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                        Err(e) => json!({ "ok": false, "error": e.to_string() }),
                    }
                }
            }
        }
        "cache.stats" => {
            let td_c = thumb_dir.to_path_buf();
            match tokio::task::spawn_blocking(move || compute_cache_stats(&td_c)).await {
                Ok(stats) => stats,
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "cache.clear" => {
            let scope = params
                .get("scope")
                .and_then(Value::as_str)
                .unwrap_or("all")
                .trim()
                .to_ascii_lowercase();
            let td_c = thumb_dir.to_path_buf();
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || clear_cache_scope(&td_c, &db_c, &scope)).await
            {
                Ok(Ok((freed_bytes, removed_files, norm_scope))) => json!({
                    "ok": true,
                    "scope": norm_scope,
                    "freedBytes": freed_bytes,
                    "removedFiles": removed_files
                }),
                Ok(Err(msg)) => json!({ "ok": false, "error": msg, "freedBytes": 0 }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "freedBytes": 0 }),
            }
        }
        "settings.reset" => {
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.reset_settings()).await {
                Ok(Ok(())) => {
                    mcp_info.read_only.store(false, Ordering::Release);
                    json!({ "ok": true })
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        _ => return None,
    };
    Some(result)
}
