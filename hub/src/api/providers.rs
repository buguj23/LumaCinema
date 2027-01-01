use super::*;

pub(super) async fn handle(method: &str, params: &Value, db: &LibraryDb) -> Option<Value> {
    let result = match method {
        "sources.add" => {
            let name = params
                .get("name")
                .and_then(Value::as_str)
                .unwrap_or("Remote")
                .to_string();
            let protocol = params
                .get("protocol")
                .and_then(Value::as_str)
                .unwrap_or("webdav")
                .to_string();
            let url = params
                .get("url")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let username = params
                .get("username")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let secret = params
                .get("secret")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let allow_plaintext_fallback = params
                .get("allowPlaintextFallback")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let db_c = db.clone();
            let add_res = tokio::task::spawn_blocking(move || {
                db_c.add_source_ex(
                    &name,
                    &protocol,
                    &url,
                    &username,
                    &secret,
                    allow_plaintext_fallback,
                )
            })
            .await;
            match add_res {
                Ok(Ok(outcome)) => {
                    let sid = outcome.id;
                    let db_c2 = db.clone();
                    if let Ok(Ok(src)) =
                        tokio::task::spawn_blocking(move || db_c2.get_source(sid)).await
                    {
                        let test = vfs::test_source(&src).await;
                        let (online, msg) = match test {
                            Ok(m) => (true, m),
                            Err(e) => (false, e),
                        };
                        let db_c3 = db.clone();
                        let msg_c = msg.clone();
                        let _ = tokio::task::spawn_blocking(move || {
                            db_c3.set_source_status(sid, online, if online { "" } else { &msg_c })
                        })
                        .await;
                        let warning = if !online {
                            format!("源已保存但当前无法连接（{msg}）")
                        } else {
                            String::new()
                        };
                        json!({
                            "ok": true,
                            "saved": true,
                            "probeOk": online,
                            "id": sid,
                            "online": online,
                            "message": msg,
                            "warning": warning,
                            "secretStorage": outcome.secret_storage,
                            "keyringWarning": outcome.keyring_warning.unwrap_or_default()
                        })
                    } else {
                        json!({
                            "ok": true,
                            "saved": true,
                            "probeOk": false,
                            "id": sid,
                            "online": false,
                            "warning": "",
                            "secretStorage": outcome.secret_storage,
                            "keyringWarning": outcome.keyring_warning.unwrap_or_default()
                        })
                    }
                }
                Ok(Err(e)) => json!({ "ok": false, "saved": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "saved": false, "error": e.to_string() }),
            }
        }
        "sources.test" => {
            let sid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.get_source(sid)).await {
                Ok(Ok(src)) => match vfs::test_source(&src).await {
                    Ok(msg) => {
                        let db_c2 = db.clone();
                        let _ = tokio::task::spawn_blocking(move || {
                            db_c2.set_source_status(sid, true, "")
                        })
                        .await;
                        json!({ "ok": true, "online": true, "message": msg })
                    }
                    Err(e) => {
                        let db_c2 = db.clone();
                        let e_c = e.clone();
                        let _ = tokio::task::spawn_blocking(move || {
                            db_c2.set_source_status(sid, false, &e_c)
                        })
                        .await;
                        json!({ "ok": false, "online": false, "error": e })
                    }
                },
                Ok(Err(rusqlite::Error::QueryReturnedNoRows)) => {
                    json!({ "ok": false, "error": "Source not found" })
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "sources.browse" => {
            let sid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let subpath = params
                .get("subpath")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.get_source(sid)).await {
                Ok(Ok(src)) => match vfs::browse_source(&src, &subpath).await {
                    Ok(entries) => {
                        let db_c2 = db.clone();
                        let _ = tokio::task::spawn_blocking(move || {
                            db_c2.set_source_status(sid, true, "")
                        })
                        .await;
                        json!({ "ok": true, "sourceId": sid, "sourceName": src.name, "subpath": subpath, "entries": entries })
                    }
                    Err(e) => {
                        let db_c2 = db.clone();
                        let e_c = e.clone();
                        let _ = tokio::task::spawn_blocking(move || {
                            db_c2.set_source_status(sid, false, &e_c)
                        })
                        .await;
                        json!({ "ok": false, "error": e, "entries": [] })
                    }
                },
                Ok(Err(rusqlite::Error::QueryReturnedNoRows)) => {
                    json!({ "ok": false, "error": "Source not found", "entries": [] })
                }
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "entries": [] }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "entries": [] }),
            }
        }
        "sources.delete" => {
            let sid = params.get("id").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.delete_source(sid)).await {
                Ok(Ok(())) => json!({ "ok": true }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string() }),
                Err(e) => json!({ "ok": false, "error": e.to_string() }),
            }
        }
        "sources.list" => {
            let db_c = db.clone();
            match tokio::task::spawn_blocking(move || db_c.list_sources()).await {
                Ok(Ok(sources)) => json!({ "ok": true, "sources": sources }),
                Ok(Err(e)) => json!({ "ok": false, "error": e.to_string(), "sources": [] }),
                Err(e) => json!({ "ok": false, "error": e.to_string(), "sources": [] }),
            }
        }
        "sources.resolve_headers" => {
            let path = params
                .get("path")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let source_id = params.get("sourceId").and_then(Value::as_i64).unwrap_or(0);
            let db_c = db.clone();
            let (resolved_sid, headers) =
                tokio::task::spawn_blocking(move || db_c.resolve_headers_for_url(&path, source_id))
                    .await
                    .unwrap_or((0, Vec::new()));
            json!({ "ok": true, "sourceId": resolved_sid, "httpHeaders": headers })
        }
        "sources.resolve_stream" => {
            let path = params
                .get("path")
                .or_else(|| params.get("url"))
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            let source_id = params.get("sourceId").and_then(Value::as_i64).unwrap_or(0);
            let prefer_proxy = params
                .get("preferProxy")
                .and_then(Value::as_bool)
                .unwrap_or(true);
            let live_hint = params
                .get("liveStream")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let audio_hint = params
                .get("isAudio")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let require_proxy = params
                .get("requireProxy")
                .or_else(|| params.get("strictConfinement"))
                .and_then(Value::as_bool)
                .unwrap_or(false);

            let db_c = db.clone();
            let path_for_hdrs = path.clone();
            let (resolved_sid, headers) = tokio::task::spawn_blocking(move || {
                db_c.resolve_headers_for_url(&path_for_hdrs, source_id)
            })
            .await
            .unwrap_or((source_id, Vec::new()));

            match vfs::resolve_playback_stream_with_policy(
                &path,
                resolved_sid,
                headers,
                prefer_proxy,
                live_hint,
                audio_hint,
                require_proxy,
            )
            .await
            {
                Ok(handle) => json!({
                    "ok": true,
                    "sourceId": handle.source_id,
                    "playUrl": handle.play_url,
                    "httpHeaders": handle.http_headers,
                    "redactedHeaders": handle.redacted_headers,
                    "credentialsRedacted": handle.credentials_redacted,
                    "proxied": handle.proxied,
                    "confinementMode": handle.confinement_mode,
                    "confinementReason": handle.confinement_reason,
                    "streamKind": handle.stream_kind,
                    "cacheProfile": handle.cache_profile,
                    "contentType": handle.content_type,
                    "totalSize": handle.total_size,
                    "supportsRanges": handle.supports_ranges,
                    "proxyToken": handle.proxy_token
                }),
                Err(e) => json!({
                    "ok": false,
                    "confinementMode": e.confinement_mode,
                    "confinementReason": e.confinement_reason,
                    "error": e.message
                }),
            }
        }
        "sources.release_stream" => {
            let token = params
                .get("proxyToken")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            if token.is_empty() {
                json!({ "ok": false, "released": false, "error": "Missing proxyToken" })
            } else {
                match crate::media_io::stream_proxy::shared_stream_proxy().await {
                    Ok(proxy) => {
                        let released = proxy.unregister(&token).await;
                        if released {
                            let db_reclaim = db.clone();
                            let _ = tokio::task::spawn_blocking(move || {
                                reclaim_idle_memory(&db_reclaim);
                            })
                            .await;
                        }
                        json!({ "ok": true, "released": released })
                    }
                    Err(e) => json!({ "ok": false, "released": false, "error": e }),
                }
            }
        }
        "sources.proxy_stats" => {
            let token = params
                .get("proxyToken")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            match crate::media_io::stream_proxy::shared_stream_proxy().await {
                Ok(proxy) => {
                    let agg = proxy.aggregate_stats().await;
                    let memory_budget = proxy.memory_budget();
                    let img = crate::scanner::imgdecode::image_decode_memory_stats();
                    if !token.is_empty()
                        && let Some((profile, st)) = proxy.stream_stats(&token).await
                    {
                        json!({
                            "ok": true,
                            "activeStreams": agg.active_streams,
                            "activeLeases": agg.active_leases,
                            "activeRequestLeases": agg.active_request_leases,
                            "activeSliceLeases": st.active_slice_leases,
                            "aggregateSliceLeases": agg.active_slice_leases,
                            "pendingFetches": agg.pending_fetches,
                            "reservedCacheBytes": agg.reserved_cache_bytes,
                            "proxyCacheBudgetBytes": agg.aggregate_cache_budget_bytes,
                            "aggregateCacheBudgetBytes": agg.aggregate_cache_budget_bytes,
                            "cgroupLimitBytes": memory_budget.cgroup_limit_bytes,
                            "hostAvailableBytesAtStart": memory_budget.host_available_bytes,
                            "cgroupHeadroomBytesAtStart": memory_budget.cgroup_headroom_bytes,
                            "imageDecodeBudgetBytes": img.budget_bytes,
                            "imageDecodeInFlightBytes": img.in_flight_bytes,
                            "cacheProfile": profile,
                            "cacheHits": st.cache_hits,
                            "cacheMisses": st.cache_misses,
                            "dedupedWaits": st.deduped_waits,
                            "upstreamFetches": st.upstream_fetches,
                            "cancelledPrefetches": st.cancelled_prefetches,
                            "cachedBytes": st.cached_bytes,
                            "aggregateCachedBytes": agg.cached_bytes,
                            "consumerPinnedBytes": st.consumer_pinned_bytes,
                            "aggregateConsumerPinnedBytes": agg.consumer_pinned_bytes,
                            "evictedPinnedBytes": st.evicted_pinned_bytes,
                            "retainedCacheBytes": st.retained_bytes,
                            "cachedChunks": st.cached_chunks,
                            "cacheBudgetBytes": st.cache_budget_bytes,
                            "inflightChunks": st.inflight_chunks,
                            "audioPreloaded": st.audio_preloaded
                        })
                    } else {
                        json!({
                            "ok": true,
                            "activeStreams": agg.active_streams,
                            "activeLeases": agg.active_leases,
                            "activeRequestLeases": agg.active_request_leases,
                            "activeSliceLeases": agg.active_slice_leases,
                            "pendingFetches": agg.pending_fetches,
                            "reservedCacheBytes": agg.reserved_cache_bytes,
                            "proxyCacheBudgetBytes": agg.aggregate_cache_budget_bytes,
                            "aggregateCacheBudgetBytes": agg.aggregate_cache_budget_bytes,
                            "cachedBytes": agg.cached_bytes,
                            "consumerPinnedBytes": agg.consumer_pinned_bytes,
                            "evictedPinnedBytes": agg.evicted_pinned_bytes,
                            "retainedCacheBytes": agg.retained_bytes,
                            "cgroupLimitBytes": memory_budget.cgroup_limit_bytes,
                            "hostAvailableBytesAtStart": memory_budget.host_available_bytes,
                            "cgroupHeadroomBytesAtStart": memory_budget.cgroup_headroom_bytes,
                            "imageDecodeBudgetBytes": img.budget_bytes,
                            "imageDecodeInFlightBytes": img.in_flight_bytes
                        })
                    }
                }
                Err(e) => json!({ "ok": false, "error": e }),
            }
        }
        _ => return None,
    };
    Some(result)
}
