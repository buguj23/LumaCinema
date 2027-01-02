use super::*;

impl LibraryDb {
    /// Resolves ephemeral auth headers strictly for a matching registered source & origin so
    /// remote WebDAV/Jellyfin streams replay cleanly from History, Favorites, Tickets, or Queue.
    pub fn resolve_headers_for_url(&self, target_url: &str, source_id: i64) -> (i64, Vec<String>) {
        if !(target_url.starts_with("http://") || target_url.starts_with("https://")) {
            return (0, Vec::new());
        }
        if source_id > 0
            && let Ok(src) = self.get_source(source_id)
        {
            let hdrs = crate::vfs::auth_headers_for_source(&src, target_url);
            if !hdrs.is_empty() {
                return (src.id, hdrs);
            }
        }
        // Fallback: check media_items.source_id or match by exact registered origin & URL prefix
        let stored_sid: i64 = {
            let conn = self.lock_reader();
            conn.query_row(
                "SELECT source_id FROM media_items WHERE path = ?1",
                params![redact_url_credentials(target_url)],
                |r| r.get(0),
            )
            .unwrap_or(0)
        };
        if stored_sid > 0
            && stored_sid != source_id
            && let Ok(src) = self.get_source(stored_sid)
        {
            let hdrs = crate::vfs::auth_headers_for_source(&src, target_url);
            if !hdrs.is_empty() {
                return (src.id, hdrs);
            }
        }
        if let Ok(sources) = self.list_sources() {
            for src in sources {
                let hdrs = crate::vfs::auth_headers_for_source(&src, target_url);
                if !hdrs.is_empty() {
                    return (src.id, hdrs);
                }
            }
        }
        (0, Vec::new())
    }

    // Remote sources (Linux Secret Service keyring with safe session-only RAM fallback — NEVER
    // silently writes plaintext passwords to SQLite when keyring is unavailable; LNX-07)
    pub fn add_source_ex(
        &self,
        name: &str,
        protocol: &str,
        url: &str,
        username: &str,
        secret: &str,
        allow_plaintext_fallback: bool,
    ) -> rusqlite::Result<SourceAddOutcome> {
        let mut secret_storage = "none".to_string();
        let mut keyring_warning: Option<String> = None;
        let db_secret = if secret.is_empty() {
            String::new()
        } else {
            let key = make_source_key(url);
            match self.secret_store.store(&key, secret) {
                Ok(()) => {
                    self.memory_secrets
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .remove(&key);
                    secret_storage = "keyring".to_string();
                    format!("{KEYRING_SENTINEL_PREFIX}{key}")
                }
                Err(reason) => {
                    if allow_plaintext_fallback {
                        self.memory_secrets
                            .lock()
                            .unwrap_or_else(|e| e.into_inner())
                            .remove(&key);
                        secret_storage = "plaintext_fallback".to_string();
                        keyring_warning = Some(format!(
                            "系统钥匙串不可用（{reason}），已按用户显式授权回退至本地数据库存储"
                        ));
                        secret.to_string()
                    } else {
                        // Safe default (LNX-07): keep credential ONLY in session RAM, store opaque sentinel in SQLite
                        self.memory_secrets
                            .lock()
                            .unwrap_or_else(|e| e.into_inner())
                            .insert(key.clone(), secret.to_string());
                        secret_storage = "memory".to_string();
                        keyring_warning = Some(format!(
                            "系统钥匙串不可用（{reason}）：凭据仅在当前会话内存中保留，未明文写入磁盘；重启后需重新输入"
                        ));
                        format!("{MEMORY_SECRET_SENTINEL_PREFIX}{key}")
                    }
                }
            }
        };
        let conn = self.lock_conn();
        conn.execute(
            r#"
            INSERT INTO remote_sources (name, protocol, url, username, secret, online, last_error)
            VALUES (?1, ?2, ?3, ?4, ?5, 0, '')
            ON CONFLICT(url) DO UPDATE SET
                name = excluded.name,
                protocol = excluded.protocol,
                username = excluded.username,
                secret = CASE WHEN excluded.secret != '' THEN excluded.secret ELSE remote_sources.secret END
            "#,
            params![name, protocol, url, username, db_secret],
        )?;
        let (id, persisted_secret): (i64, String) = conn.query_row(
            "SELECT id, secret FROM remote_sources WHERE url = ?1",
            params![url],
            |r| Ok((r.get(0)?, r.get(1)?)),
        )?;
        if secret.is_empty() {
            secret_storage = Self::classify_secret_storage(&persisted_secret);
        }
        Ok(SourceAddOutcome {
            id,
            secret_storage,
            keyring_warning,
        })
    }

    #[cfg_attr(not(test), allow(dead_code))]
    pub fn add_source(
        &self,
        name: &str,
        protocol: &str,
        url: &str,
        username: &str,
        secret: &str,
    ) -> rusqlite::Result<i64> {
        self.add_source_ex(name, protocol, url, username, secret, false)
            .map(|o| o.id)
    }

    pub fn set_source_status(
        &self,
        id: i64,
        online: bool,
        last_error: &str,
    ) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute(
            "UPDATE remote_sources SET online = ?2, last_error = ?3 WHERE id = ?1",
            params![id, if online { 1 } else { 0 }, last_error],
        )?;
        Ok(())
    }

    pub fn get_source(&self, id: i64) -> rusqlite::Result<RemoteSource> {
        let raw_row = {
            let conn = self.lock_reader();
            conn.query_row(
                "SELECT id, name, protocol, url, username, secret, online, last_error FROM remote_sources WHERE id = ?1",
                params![id],
                |row| {
                    Ok((
                        row.get::<_, i64>(0)?,
                        row.get::<_, String>(1)?,
                        row.get::<_, String>(2)?,
                        row.get::<_, String>(3)?,
                        row.get::<_, String>(4)?,
                        row.get::<_, String>(5)?,
                        row.get::<_, i64>(6)? != 0,
                        row.get::<_, String>(7)?,
                    ))
                },
            )?
        };
        let storage = Self::classify_secret_storage(&raw_row.5);
        let resolved = self.resolve_stored_secret(&raw_row.5);
        let has_secret = !raw_row.5.is_empty()
            && (!raw_row.5.starts_with(MEMORY_SECRET_SENTINEL_PREFIX) || !resolved.is_empty());
        Ok(RemoteSource {
            id: raw_row.0,
            name: raw_row.1,
            protocol: raw_row.2,
            url: raw_row.3,
            username: raw_row.4,
            has_secret,
            secret_storage: storage,
            secret: resolved,
            online: raw_row.6,
            last_error: raw_row.7,
        })
    }

    pub fn delete_source(&self, id: i64) -> rusqlite::Result<()> {
        let stored_sec: Option<String> = {
            let conn = self.lock_conn();
            let sec = conn
                .query_row(
                    "SELECT secret FROM remote_sources WHERE id = ?1",
                    params![id],
                    |r| r.get::<_, String>(0),
                )
                .ok();
            conn.execute("DELETE FROM remote_sources WHERE id = ?1", params![id])?;
            sec
        };
        if let Some(sec) = stored_sec {
            if let Some(key) = sec.strip_prefix(KEYRING_SENTINEL_PREFIX) {
                let _ = self.secret_store.delete(key);
            } else if let Some(key) = sec.strip_prefix(MEMORY_SECRET_SENTINEL_PREFIX) {
                self.memory_secrets
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .remove(key);
            }
        }
        Ok(())
    }

    pub fn list_sources(&self) -> rusqlite::Result<Vec<RemoteSource>> {
        type RawSourceRow = (i64, String, String, String, String, String, bool, String);
        let raw_rows: Vec<RawSourceRow> = {
            let conn = self.lock_reader();
            let mut stmt = conn.prepare(
                "SELECT id, name, protocol, url, username, secret, online, last_error FROM remote_sources ORDER BY id DESC",
            )?;
            let rows = stmt.query_map([], |row| {
                Ok((
                    row.get::<_, i64>(0)?,
                    row.get::<_, String>(1)?,
                    row.get::<_, String>(2)?,
                    row.get::<_, String>(3)?,
                    row.get::<_, String>(4)?,
                    row.get::<_, String>(5)?,
                    row.get::<_, i64>(6)? != 0,
                    row.get::<_, String>(7)?,
                ))
            })?;
            rows.collect::<rusqlite::Result<Vec<_>>>()?
        };
        Ok(raw_rows
            .into_iter()
            .map(|r| {
                let storage = Self::classify_secret_storage(&r.5);
                let resolved = self.resolve_stored_secret(&r.5);
                let has_secret = !r.5.is_empty()
                    && (!r.5.starts_with(MEMORY_SECRET_SENTINEL_PREFIX) || !resolved.is_empty());
                RemoteSource {
                    id: r.0,
                    name: r.1,
                    protocol: r.2,
                    url: r.3,
                    username: r.4,
                    has_secret,
                    secret_storage: storage,
                    secret: resolved,
                    online: r.6,
                    last_error: r.7,
                }
            })
            .collect())
    }

    // Settings
    pub fn try_get_setting(&self, key: &str) -> rusqlite::Result<Option<String>> {
        let conn = self.lock_reader();
        match conn.query_row(
            "SELECT value FROM app_settings WHERE key = ?1",
            params![key],
            |r| r.get(0),
        ) {
            Ok(v) => Ok(Some(v)),
            Err(rusqlite::Error::QueryReturnedNoRows) => Ok(None),
            Err(e) => Err(e),
        }
    }

    pub fn get_setting(&self, key: &str) -> Option<String> {
        self.try_get_setting(key).ok().flatten()
    }

    pub fn try_get_all_settings(&self) -> rusqlite::Result<HashMap<String, String>> {
        let conn = self.lock_reader();
        let mut stmt = conn.prepare("SELECT key, value FROM app_settings")?;
        let rows = stmt.query_map([], |r| Ok((r.get::<_, String>(0)?, r.get::<_, String>(1)?)))?;
        let mut map = HashMap::new();
        for row in rows {
            let (k, v) = row?;
            if k == crate::config::CONFIG_SCHEMA_VERSION_KEY || k.starts_with("_secret_ref:") {
                continue;
            }
            map.insert(k, v);
        }
        Ok(map)
    }

    pub fn set_provider_secret(
        &self,
        secret_key: &str,
        secret: &str,
    ) -> rusqlite::Result<(String, Option<String>)> {
        let setting_key = format!("_secret_ref:{secret_key}");
        let trimmed = secret.trim();
        if trimmed.is_empty() {
            let _ = self.secret_store.delete(secret_key);
            self.memory_secrets
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .remove(secret_key);
            let conn = self.lock_conn();
            conn.execute(
                "DELETE FROM app_settings WHERE key = ?1",
                params![setting_key],
            )?;
            return Ok(("none".to_string(), None));
        }

        let (sentinel, storage, warning) = match self.secret_store.store(secret_key, trimmed) {
            Ok(()) => {
                self.memory_secrets
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .remove(secret_key);
                (
                    format!("{KEYRING_SENTINEL_PREFIX}{secret_key}"),
                    "keyring".to_string(),
                    None,
                )
            }
            Err(reason) => {
                self.memory_secrets
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .insert(secret_key.to_string(), trimmed.to_string());
                (
                    format!("{MEMORY_SECRET_SENTINEL_PREFIX}{secret_key}"),
                    "memory".to_string(),
                    Some(format!(
                        "系统钥匙串不可用（{reason}）：API Key 仅在当前会话内存中保留，未明文写入磁盘"
                    )),
                )
            }
        };

        self.set_setting(&setting_key, &sentinel)?;
        Ok((storage, warning))
    }

    pub fn get_provider_secret(&self, secret_key: &str) -> Option<String> {
        let setting_key = format!("_secret_ref:{secret_key}");
        let stored = self.get_setting(&setting_key)?;
        let resolved = self.resolve_stored_secret(&stored);
        if resolved.trim().is_empty() {
            None
        } else {
            Some(resolved)
        }
    }

    pub fn provider_secret_status(&self, secret_key: &str) -> (bool, String) {
        let setting_key = format!("_secret_ref:{secret_key}");
        let Some(stored) = self.get_setting(&setting_key) else {
            return (false, "none".to_string());
        };
        let storage = Self::classify_secret_storage(&stored);
        let resolved = self.resolve_stored_secret(&stored);
        let configured = !resolved.trim().is_empty();
        (
            configured,
            if configured {
                storage
            } else {
                "none".to_string()
            },
        )
    }

    #[cfg(test)]
    pub fn get_all_settings(&self) -> HashMap<String, String> {
        self.try_get_all_settings().unwrap_or_default()
    }

    pub fn set_setting(&self, key: &str, value: &str) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute(
            "INSERT INTO app_settings (key, value) VALUES (?1, ?2) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
            params![key, value],
        )?;
        Ok(())
    }

    pub fn reset_settings(&self) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute("DELETE FROM app_settings", [])?;
        Ok(())
    }

    pub fn apply_settings(&self, values: &[(String, String)]) -> rusqlite::Result<()> {
        self.replace_all_settings(values, false)
    }

    pub fn replace_all_settings(
        &self,
        values: &[(String, String)],
        clear_existing: bool,
    ) -> rusqlite::Result<()> {
        let mut conn = self.lock_conn();
        let transaction = conn.transaction()?;
        if clear_existing {
            transaction.execute("DELETE FROM app_settings", [])?;
        }
        {
            let mut statement = transaction.prepare_cached(
                "INSERT INTO app_settings (key, value) VALUES (?1, ?2) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
            )?;
            for (key, value) in values {
                statement.execute(params![key, value])?;
            }
        }
        transaction.execute(
            "INSERT INTO config_meta (key, value) VALUES ('schema_version', ?1) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
            params![crate::config::SCHEMA_VERSION.to_string()],
        )?;
        transaction.commit()
    }

    pub fn config_migration_info(&self) -> rusqlite::Result<crate::config::ConfigMigrationInfo> {
        let conn = self.lock_reader();
        let schema_version = conn
            .query_row(
                "SELECT value FROM config_meta WHERE key = 'schema_version'",
                [],
                |r| r.get::<_, String>(0),
            )
            .ok()
            .and_then(|s| s.trim().parse::<u64>().ok())
            .unwrap_or(crate::config::SCHEMA_VERSION);
        let migrated_from = conn
            .query_row(
                "SELECT value FROM config_meta WHERE key = 'migrated_from'",
                [],
                |r| r.get::<_, String>(0),
            )
            .ok()
            .and_then(|s| s.trim().parse::<u64>().ok())
            .unwrap_or(schema_version);
        let warnings = conn
            .query_row(
                "SELECT value FROM config_meta WHERE key = 'migration_warnings'",
                [],
                |r| r.get::<_, String>(0),
            )
            .ok()
            .and_then(|raw| serde_json::from_str::<Vec<String>>(&raw).ok())
            .unwrap_or_default();
        Ok(crate::config::ConfigMigrationInfo {
            schema_version,
            migrated_from,
            warnings,
        })
    }

    pub fn upsert_extension_status(
        &self,
        rec: &crate::config::ExtensionStatusRecord,
    ) -> rusqlite::Result<()> {
        let conn = self.lock_conn();
        conn.execute(
            r#"
            INSERT INTO extension_statuses
                (extension_id, manifest_file, status, reason, compile_log, shader_file, updated_at)
            VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)
            ON CONFLICT(extension_id) DO UPDATE SET
                manifest_file = CASE WHEN excluded.manifest_file != '' THEN excluded.manifest_file ELSE extension_statuses.manifest_file END,
                status = excluded.status,
                reason = excluded.reason,
                compile_log = excluded.compile_log,
                shader_file = excluded.shader_file,
                updated_at = excluded.updated_at
            "#,
            params![
                rec.id,
                rec.manifest_file,
                rec.status,
                rec.reason,
                rec.compile_log,
                rec.shader_file,
                rec.updated_at
            ],
        )?;
        Ok(())
    }

    pub fn get_extension_status(
        &self,
        extension_id: &str,
    ) -> rusqlite::Result<Option<crate::config::ExtensionStatusRecord>> {
        let conn = self.lock_reader();
        match conn.query_row(
            "SELECT extension_id, manifest_file, status, reason, compile_log, shader_file, updated_at FROM extension_statuses WHERE extension_id = ?1",
            params![extension_id],
            |r| {
                Ok(crate::config::ExtensionStatusRecord {
                    id: r.get(0)?,
                    manifest_file: r.get(1)?,
                    status: r.get(2)?,
                    reason: r.get(3)?,
                    compile_log: r.get(4)?,
                    shader_file: r.get(5)?,
                    updated_at: r.get(6)?,
                })
            },
        ) {
            Ok(rec) => Ok(Some(rec)),
            Err(rusqlite::Error::QueryReturnedNoRows) => Ok(None),
            Err(e) => Err(e),
        }
    }

    pub fn list_extension_statuses(
        &self,
    ) -> rusqlite::Result<HashMap<String, crate::config::ExtensionStatusRecord>> {
        let conn = self.lock_reader();
        let mut stmt = conn.prepare(
            "SELECT extension_id, manifest_file, status, reason, compile_log, shader_file, updated_at FROM extension_statuses",
        )?;
        let rows = stmt.query_map([], |r| {
            Ok(crate::config::ExtensionStatusRecord {
                id: r.get(0)?,
                manifest_file: r.get(1)?,
                status: r.get(2)?,
                reason: r.get(3)?,
                compile_log: r.get(4)?,
                shader_file: r.get(5)?,
                updated_at: r.get(6)?,
            })
        })?;
        let mut map = HashMap::new();
        for row in rows {
            let rec = row?;
            map.insert(rec.id.clone(), rec);
        }
        Ok(map)
    }
}
