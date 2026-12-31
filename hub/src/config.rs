use serde::{Deserialize, Serialize};
use serde_json::{Map, Value, json};
use std::collections::{BTreeMap, HashMap, HashSet};
use std::ffi::OsStr;
use std::fs::{File, OpenOptions};
use std::io::Read;
use std::path::{Component, Path, PathBuf};

pub const SCHEMA_VERSION: u64 = 1;
pub const CONFIG_SCHEMA_VERSION_KEY: &str = "_config_schema_version";
const MAX_SETTING_BYTES: usize = 4096;
const MAX_BATCH_SETTINGS: usize = 128;
const MAX_IMPORT_SETTINGS: usize = 256;

pub const MAX_MANIFEST_BYTES: u64 = 65_536;
pub const MAX_SHADER_FILE_BYTES: u64 = 16 * 1024 * 1024;
const MAX_SHADERS_PER_EXTENSION: usize = 32;
const MAX_LISTED_EXTENSIONS: usize = 256;
const MAX_STATUS_REASON_BYTES: usize = 1024;
const MAX_COMPILE_LOG_BYTES: usize = 8192;

pub const EXTENSION_STATUS_VALUES: &[&str] = &[
    "discovered",
    "validated",
    "selected",
    "compiled",
    "active",
    "compile_failed",
    "rejected",
    "removed",
];

#[derive(Clone, Copy)]
enum SettingKind {
    Boolean,
    Integer(i64, i64),
    Number(f64, f64),
    Choice(&'static [&'static str]),
}

struct SettingSpec {
    key: &'static str,
    kind: SettingKind,
    default: &'static str,
}

const SETTINGS: &[SettingSpec] = &[
    SettingSpec {
        key: "mcp_read_only",
        kind: SettingKind::Boolean,
        default: "0",
    },
    SettingSpec {
        key: "enhanceEnabled",
        kind: SettingKind::Boolean,
        default: "0",
    },
    SettingSpec {
        key: "sdrToHdrEnabled",
        kind: SettingKind::Boolean,
        default: "0",
    },
    SettingSpec {
        key: "reducedMotion",
        kind: SettingKind::Boolean,
        default: "0",
    },
    SettingSpec {
        key: "blurDisabled",
        kind: SettingKind::Boolean,
        default: "0",
    },
    SettingSpec {
        key: "nightMode",
        kind: SettingKind::Boolean,
        default: "0",
    },
    SettingSpec {
        key: "camillaDspEnabled",
        kind: SettingKind::Boolean,
        default: "0",
    },
    SettingSpec {
        key: "hdrSubtitleDim",
        kind: SettingKind::Boolean,
        default: "1",
    },
    SettingSpec {
        key: "subAssPreserve",
        kind: SettingKind::Boolean,
        default: "1",
    },
    SettingSpec {
        key: "nativeWindowFrame",
        kind: SettingKind::Boolean,
        default: "0",
    },
    SettingSpec {
        key: "localCacheMB",
        kind: SettingKind::Integer(16, 512),
        default: "64",
    },
    SettingSpec {
        key: "remoteCacheMB",
        kind: SettingKind::Integer(32, 1024),
        default: "192",
    },
    SettingSpec {
        key: "hudHideDelayMs",
        kind: SettingKind::Integer(0, 30000),
        default: "3000",
    },
    SettingSpec {
        key: "seekStepSec",
        kind: SettingKind::Integer(2, 120),
        default: "10",
    },
    SettingSpec {
        key: "subPos",
        kind: SettingKind::Integer(10, 100),
        default: "96",
    },
    SettingSpec {
        key: "enhanceStrength",
        kind: SettingKind::Number(0.0, 1.0),
        default: "0.5",
    },
    SettingSpec {
        key: "subScale",
        kind: SettingKind::Number(0.4, 2.5),
        default: "1",
    },
    SettingSpec {
        key: "playbackProfile",
        kind: SettingKind::Choice(&["balanced", "battery", "quality", "custom"]),
        default: "custom",
    },
    SettingSpec {
        key: "themePreference",
        kind: SettingKind::Choice(&["dark", "light", "system"]),
        default: "dark",
    },
    SettingSpec {
        key: "shaderPreset",
        kind: SettingKind::Choice(&[
            "none",
            "artcnn",
            "artcnn-lite",
            "cunny",
            "fsrcnnx",
            "chroma",
            "ssim",
        ]),
        default: "none",
    },
    SettingSpec {
        key: "interpolationMode",
        kind: SettingKind::Choice(&["off", "oversample", "mvtools", "rife", "nvof"]),
        default: "off",
    },
    SettingSpec {
        key: "displayColorMode",
        kind: SettingKind::Choice(&["auto", "manual", "icc"]),
        default: "auto",
    },
];

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct FieldError {
    pub key: String,
    pub code: String,
    pub message: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub expected: Option<String>,
}

impl FieldError {
    fn new(
        key: impl Into<String>,
        code: impl Into<String>,
        message: impl Into<String>,
        expected: Option<String>,
    ) -> Self {
        Self {
            key: key.into(),
            code: code.into(),
            message: message.into(),
            expected,
        }
    }
}

#[derive(Debug, Clone)]
pub struct ValidationFailure {
    pub message: String,
    pub field_errors: Vec<FieldError>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct ConfigMigrationInfo {
    pub schema_version: u64,
    pub migrated_from: u64,
    pub warnings: Vec<String>,
}

#[derive(Debug, Clone, Default)]
pub struct StoredMigrationOutcome {
    pub updated: Vec<(String, String)>,
    pub warnings: Vec<String>,
    #[allow(dead_code)]
    pub migrations_applied: Vec<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ImportMode {
    Merge,
    Replace,
}

impl ImportMode {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Merge => "merge",
            Self::Replace => "replace",
        }
    }
}

#[derive(Debug, Clone)]
pub struct CompiledImport {
    pub schema_version: u64,
    pub migrated: bool,
    pub migrated_from: u64,
    pub migrations_applied: Vec<String>,
    pub mode: ImportMode,
    pub dry_run: bool,
    pub entries: Vec<(String, String)>,
    pub normalized_settings: BTreeMap<String, Value>,
}

#[derive(Debug, Clone)]
pub struct CompiledUpdate {
    pub entries: Vec<(String, String)>,
    pub profile: Option<String>,
}

fn find_spec(key: &str) -> Option<&'static SettingSpec> {
    SETTINGS.iter().find(|spec| spec.key == key)
}

fn normalize_shader_alias(raw: &str) -> (&str, bool) {
    match raw {
        "cfl" | "deband" => ("chroma", true),
        "lanczos" | "anime4k-fast" => ("artcnn", true),
        "anime-clean" | "anime4k-hq" => ("cunny", true),
        "sharp-hq" => ("fsrcnnx", true),
        _ => (raw, false),
    }
}

pub fn normalize_setting_detailed(
    key: &str,
    value: &Value,
    strict_unknown: bool,
    v0_migration: bool,
) -> Result<(String, Option<String>), FieldError> {
    if key == CONFIG_SCHEMA_VERSION_KEY || key.starts_with("_secret_ref:") {
        return Err(FieldError::new(
            key,
            "reserved_key",
            format!("{key}: reserved internal schema metadata key"),
            None,
        ));
    }
    if key.is_empty()
        || key.len() > 128
        || !key
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || matches!(byte, b'_' | b'.' | b'-'))
    {
        return Err(FieldError::new(
            key,
            "invalid_key",
            "Invalid setting key",
            Some("1..=128 ASCII [A-Za-z0-9_.-]".into()),
        ));
    }

    let mut text = match value {
        Value::String(text) => text.clone(),
        Value::Bool(value) => if *value { "1" } else { "0" }.into(),
        Value::Number(number) => number.to_string(),
        _ => {
            return Err(FieldError::new(
                key,
                "invalid_type",
                format!("{key}: expected a scalar setting"),
                Some("string | boolean | number".into()),
            ));
        }
    };
    if text.len() > MAX_SETTING_BYTES || text.contains('\0') {
        return Err(FieldError::new(
            key,
            "bounds_exceeded",
            format!("{key}: setting exceeds its bounds"),
            Some(format!("<= {MAX_SETTING_BYTES} bytes without NUL")),
        ));
    }

    let mut migration_note: Option<String> = None;
    if key == "shaderPreset" {
        let orig = text.clone();
        let (mapped, changed) = normalize_shader_alias(orig.as_str());
        if changed {
            text = mapped.to_string();
            migration_note = Some(format!("shaderPreset: {orig} -> {text}"));
        }
    }

    let Some(spec) = find_spec(key) else {
        if strict_unknown {
            return Err(FieldError::new(
                key,
                "unknown_key",
                format!("{key}: unregistered setting key rejected in strict mode"),
                None,
            ));
        }
        return Ok((text, migration_note));
    };

    let normalized = match spec.kind {
        SettingKind::Boolean => {
            let trimmed = if v0_migration {
                text.trim().to_ascii_lowercase()
            } else {
                text.clone()
            };
            match trimmed.as_str() {
                "1" => "1".into(),
                "true" => {
                    if v0_migration && text != "1" {
                        migration_note = Some(format!("{key}: {text} -> 1"));
                    }
                    "1".into()
                }
                "0" => "0".into(),
                "false" => {
                    if v0_migration && text != "0" {
                        migration_note = Some(format!("{key}: {text} -> 0"));
                    }
                    "0".into()
                }
                _ => {
                    return Err(FieldError::new(
                        key,
                        "invalid_type",
                        format!("{key}: expected a boolean"),
                        Some("boolean (true|false|1|0)".into()),
                    ));
                }
            }
        }
        SettingKind::Integer(minimum, maximum) => {
            let parse_src = if v0_migration {
                text.trim()
            } else {
                text.as_str()
            };
            let number = parse_src.parse::<i64>().map_err(|_| {
                FieldError::new(
                    key,
                    "invalid_type",
                    format!("{key}: expected an integer"),
                    Some(format!("integer in {minimum}..={maximum}")),
                )
            })?;
            if !(minimum..=maximum).contains(&number) {
                return Err(FieldError::new(
                    key,
                    "out_of_range",
                    format!("{key}: expected {minimum}..={maximum}"),
                    Some(format!("integer in {minimum}..={maximum}")),
                ));
            }
            let norm = number.to_string();
            if v0_migration && norm != text {
                migration_note = Some(format!("{key}: {text} -> {norm}"));
            }
            norm
        }
        SettingKind::Number(minimum, maximum) => {
            let parse_src = if v0_migration {
                text.trim()
            } else {
                text.as_str()
            };
            let number = parse_src.parse::<f64>().map_err(|_| {
                FieldError::new(
                    key,
                    "invalid_type",
                    format!("{key}: expected a number"),
                    Some(format!("finite number in {minimum}..={maximum}")),
                )
            })?;
            if !number.is_finite() {
                return Err(FieldError::new(
                    key,
                    "invalid_type",
                    format!("{key}: expected finite {minimum}..={maximum}"),
                    Some(format!("finite number in {minimum}..={maximum}")),
                ));
            }
            if !(minimum..=maximum).contains(&number) {
                return Err(FieldError::new(
                    key,
                    "out_of_range",
                    format!("{key}: expected finite {minimum}..={maximum}"),
                    Some(format!("finite number in {minimum}..={maximum}")),
                ));
            }
            let norm = number.to_string();
            if v0_migration && norm != text {
                migration_note = Some(format!("{key}: {text} -> {norm}"));
            }
            norm
        }
        SettingKind::Choice(choices) => {
            if !choices.contains(&text.as_str()) {
                return Err(FieldError::new(
                    key,
                    "invalid_choice",
                    format!("{key}: unsupported choice"),
                    Some(choices.join("|")),
                ));
            }
            text
        }
    };
    Ok((normalized, migration_note))
}

#[allow(dead_code)]
pub fn normalize_setting(key: &str, value: &Value) -> Result<String, String> {
    normalize_setting_detailed(key, value, false, false)
        .map(|(v, _)| v)
        .map_err(|e| e.message)
}

fn stored_string_to_typed_value(key: &str, raw: &str) -> Value {
    let Some(spec) = find_spec(key) else {
        return Value::String(raw.to_string());
    };
    match spec.kind {
        SettingKind::Boolean => match raw {
            "1" | "true" => Value::Bool(true),
            "0" | "false" => Value::Bool(false),
            _ => Value::String(raw.to_string()),
        },
        SettingKind::Integer(_, _) => raw
            .parse::<i64>()
            .map(Value::from)
            .unwrap_or_else(|_| Value::String(raw.to_string())),
        SettingKind::Number(_, _) => raw
            .parse::<f64>()
            .ok()
            .filter(|n| n.is_finite())
            .and_then(serde_json::Number::from_f64)
            .map(Value::Number)
            .unwrap_or_else(|| Value::String(raw.to_string())),
        SettingKind::Choice(_) => Value::String(raw.to_string()),
    }
}

/// Validates a persisted config schema version read from SQLite (`config_meta` or legacy marker).
/// Returns `Ok(version)` for `0..=SCHEMA_VERSION`, and rejects unknown future or corrupted versions
/// cleanly before any database writes occur.
pub fn validate_stored_schema_version(raw: &str) -> Result<u64, String> {
    let trimmed = raw.trim();
    let parsed = trimmed.parse::<u64>().map_err(|_| {
        format!(
            "Invalid stored config schemaVersion '{trimmed}' (expected integer 0..={SCHEMA_VERSION})"
        )
    })?;
    if parsed > SCHEMA_VERSION {
        return Err(format!(
            "Unsupported future config schemaVersion {parsed} (max supported: {SCHEMA_VERSION}); refusing to open or mutate settings"
        ));
    }
    Ok(parsed)
}

/// Migrates unversioned `v0` `app_settings` rows in SQLite to `v1` without deleting bounded
/// legacy keys or corrupting unrecognized rows.
pub fn migrate_stored_v0_to_v1(raw: &HashMap<String, String>) -> StoredMigrationOutcome {
    let mut outcome = StoredMigrationOutcome::default();
    let ordered: BTreeMap<&String, &String> = raw.iter().collect();
    for (key, value) in ordered {
        if key == CONFIG_SCHEMA_VERSION_KEY {
            continue;
        }
        match normalize_setting_detailed(key, &Value::String(value.clone()), false, true) {
            Ok((normalized, note)) => {
                if normalized != *value {
                    outcome.updated.push((key.clone(), normalized));
                }
                if let Some(n) = note {
                    outcome.migrations_applied.push(n);
                }
            }
            Err(err) => {
                outcome.warnings.push(format!(
                    "v0 setting '{key}' could not be normalized ({}); preserved raw value",
                    err.message
                ));
            }
        }
    }
    outcome
}

pub fn schema() -> Value {
    let settings: Vec<Value> = SETTINGS
        .iter()
        .map(|spec| {
            let mut descriptor = json!({ "key": spec.key, "default": spec.default });
            match spec.kind {
                SettingKind::Boolean => descriptor["type"] = json!("boolean"),
                SettingKind::Integer(minimum, maximum) => {
                    descriptor["type"] = json!("integer");
                    descriptor["minimum"] = json!(minimum);
                    descriptor["maximum"] = json!(maximum);
                }
                SettingKind::Number(minimum, maximum) => {
                    descriptor["type"] = json!("number");
                    descriptor["minimum"] = json!(minimum);
                    descriptor["maximum"] = json!(maximum);
                }
                SettingKind::Choice(choices) => {
                    descriptor["type"] = json!("enum");
                    descriptor["choices"] = json!(choices);
                }
            }
            descriptor
        })
        .collect();
    json!({
        "ok": true,
        "schemaVersion": SCHEMA_VERSION,
        "supportedMigrations": ["v0->v1"],
        "settings": settings,
        "legacyKeys": "bounded scalar compatibility; not advertised as typed",
        "profiles": ["balanced", "battery", "quality"]
    })
}

pub fn compile_update_detailed(
    params: &Value,
    profile: bool,
) -> Result<CompiledUpdate, ValidationFailure> {
    if params.get("schemaVersion").and_then(Value::as_u64) != Some(SCHEMA_VERSION) {
        let err = FieldError::new(
            "schemaVersion",
            "unsupported_schema_version",
            "Unsupported settings schemaVersion",
            Some(SCHEMA_VERSION.to_string()),
        );
        return Err(ValidationFailure {
            message: err.message.clone(),
            field_errors: vec![err],
        });
    }
    let mut chosen_profile = None;
    let values = if profile {
        let name = params.get("profile").and_then(Value::as_str).unwrap_or("");
        let mut values = match name {
            "balanced" => {
                json!({ "enhanceEnabled": false, "shaderPreset": "none", "interpolationMode": "off", "localCacheMB": 64, "remoteCacheMB": 192 })
            }
            "battery" => {
                json!({ "enhanceEnabled": false, "shaderPreset": "none", "interpolationMode": "off", "localCacheMB": 32, "remoteCacheMB": 64 })
            }
            "quality" => {
                json!({ "enhanceEnabled": true, "shaderPreset": "artcnn-lite", "interpolationMode": "off", "localCacheMB": 64, "remoteCacheMB": 192 })
            }
            _ => {
                let err = FieldError::new(
                    "profile",
                    "invalid_choice",
                    "Unknown playback profile",
                    Some("balanced|battery|quality".into()),
                );
                return Err(ValidationFailure {
                    message: err.message.clone(),
                    field_errors: vec![err],
                });
            }
        };
        values["playbackProfile"] = json!(name);
        chosen_profile = Some(name.to_string());
        values
    } else {
        match params.get("values") {
            Some(v) => v.clone(),
            None => {
                let err = FieldError::new(
                    "values",
                    "missing_field",
                    "Missing settings values",
                    Some("JSON object of key -> scalar".into()),
                );
                return Err(ValidationFailure {
                    message: err.message.clone(),
                    field_errors: vec![err],
                });
            }
        }
    };
    let Some(values) = values.as_object() else {
        let err = FieldError::new(
            "values",
            "invalid_type",
            "Expected a settings object",
            Some("JSON object".into()),
        );
        return Err(ValidationFailure {
            message: err.message.clone(),
            field_errors: vec![err],
        });
    };
    if values.is_empty() || values.len() > MAX_BATCH_SETTINGS {
        let err = FieldError::new(
            "values",
            "bounds_exceeded",
            "Settings batch exceeds its bounds",
            Some(format!("1..={MAX_BATCH_SETTINGS} entries")),
        );
        return Err(ValidationFailure {
            message: err.message.clone(),
            field_errors: vec![err],
        });
    }

    let mut entries = Vec::with_capacity(values.len());
    let mut field_errors = Vec::new();
    let ordered: BTreeMap<&String, &Value> = values.iter().collect();
    for (key, value) in ordered {
        match normalize_setting_detailed(key, value, false, false) {
            Ok((normalized, _)) => entries.push((key.clone(), normalized)),
            Err(err) => field_errors.push(err),
        }
    }
    if !field_errors.is_empty() {
        let message = if field_errors.len() == 1 {
            field_errors[0].message.clone()
        } else {
            format!(
                "Settings validation failed on {} field(s)",
                field_errors.len()
            )
        };
        return Err(ValidationFailure {
            message,
            field_errors,
        });
    }
    Ok(CompiledUpdate {
        entries,
        profile: chosen_profile,
    })
}

#[allow(dead_code)]
pub fn compile_update(params: &Value, profile: bool) -> Result<Vec<(String, String)>, String> {
    compile_update_detailed(params, profile)
        .map(|compiled| compiled.entries)
        .map_err(|failure| failure.message)
}

pub fn build_export_document(
    stored: &HashMap<String, String>,
    migration: &ConfigMigrationInfo,
    include_defaults: bool,
) -> Value {
    let mut raw_settings = BTreeMap::new();
    let mut typed_settings = Map::new();
    let mut unregistered_keys = Vec::new();

    if include_defaults {
        for spec in SETTINGS {
            raw_settings.insert(spec.key.to_string(), spec.default.to_string());
        }
    }
    for (key, value) in stored {
        if key == CONFIG_SCHEMA_VERSION_KEY {
            continue;
        }
        raw_settings.insert(key.clone(), value.clone());
    }

    for (key, value) in &raw_settings {
        typed_settings.insert(key.clone(), stored_string_to_typed_value(key, value));
        if find_spec(key).is_none() {
            unregistered_keys.push(key.clone());
        }
    }

    let profile = raw_settings
        .get("playbackProfile")
        .cloned()
        .unwrap_or_else(|| "custom".into());

    json!({
        "ok": true,
        "schemaVersion": SCHEMA_VERSION,
        "exportedAt": chrono::Utc::now().to_rfc3339(),
        "profile": profile,
        "settings": Value::Object(typed_settings),
        "rawSettings": raw_settings,
        "unregisteredKeys": unregistered_keys,
        "migration": {
            "storedSchemaVersion": migration.schema_version,
            "migratedFrom": migration.migrated_from,
            "warnings": migration.warnings,
        }
    })
}

fn parse_import_schema_version(raw: Option<&Value>) -> Result<(u64, bool), FieldError> {
    match raw {
        None | Some(Value::Null) => Ok((0, true)),
        Some(Value::Number(num)) => match num.as_u64() {
            Some(0) => Ok((0, true)),
            Some(v) if v == SCHEMA_VERSION => Ok((SCHEMA_VERSION, false)),
            Some(future) => Err(FieldError::new(
                "schemaVersion",
                "unsupported_schema_version",
                format!(
                    "Unsupported future settings schemaVersion {future} (max supported: {SCHEMA_VERSION})"
                ),
                Some(format!("0 or {SCHEMA_VERSION}")),
            )),
            None => Err(FieldError::new(
                "schemaVersion",
                "invalid_type",
                "schemaVersion must be a non-negative integer",
                Some(format!("0 or {SCHEMA_VERSION}")),
            )),
        },
        Some(_) => Err(FieldError::new(
            "schemaVersion",
            "invalid_type",
            "schemaVersion must be a non-negative integer",
            Some(format!("0 or {SCHEMA_VERSION}")),
        )),
    }
}

pub fn compile_import(params: &Value) -> Result<CompiledImport, ValidationFailure> {
    let mut field_errors = Vec::new();

    let dry_run = match params.get("dryRun") {
        None => false,
        Some(Value::Bool(b)) => *b,
        Some(_) => {
            field_errors.push(FieldError::new(
                "dryRun",
                "invalid_type",
                "dryRun must be a boolean",
                Some("boolean".into()),
            ));
            false
        }
    };

    let strict = match params.get("strict") {
        None => false,
        Some(Value::Bool(b)) => *b,
        Some(_) => {
            field_errors.push(FieldError::new(
                "strict",
                "invalid_type",
                "strict must be a boolean",
                Some("boolean".into()),
            ));
            false
        }
    };

    let mode = match params.get("mode") {
        None => ImportMode::Merge,
        Some(Value::String(s)) => match s.as_str() {
            "merge" => ImportMode::Merge,
            "replace" => ImportMode::Replace,
            _ => {
                field_errors.push(FieldError::new(
                    "mode",
                    "invalid_choice",
                    format!("Unsupported import mode '{s}'"),
                    Some("merge|replace".into()),
                ));
                ImportMode::Merge
            }
        },
        Some(_) => {
            field_errors.push(FieldError::new(
                "mode",
                "invalid_type",
                "mode must be 'merge' or 'replace'",
                Some("merge|replace".into()),
            ));
            ImportMode::Merge
        }
    };

    let doc = match params.get("document") {
        Some(Value::Object(_)) => params.get("document").unwrap(),
        Some(_) => {
            field_errors.push(FieldError::new(
                "document",
                "invalid_type",
                "document must be a JSON object",
                Some("JSON object".into()),
            ));
            params
        }
        None => params,
    };

    let raw_schema_ver = doc
        .get("schemaVersion")
        .or_else(|| params.get("schemaVersion"));
    let (migrated_from, migrated) = match parse_import_schema_version(raw_schema_ver) {
        Ok(pair) => pair,
        Err(err) => {
            field_errors.push(err);
            (0, false)
        }
    };

    let settings_val = doc
        .get("settings")
        .or_else(|| doc.get("values"))
        .or_else(|| params.get("settings"))
        .or_else(|| params.get("values"));

    let mut entries = Vec::new();
    let mut normalized_settings = BTreeMap::new();
    let mut migrations_applied = Vec::new();

    match settings_val {
        None => {
            field_errors.push(FieldError::new(
                "settings",
                "missing_field",
                "Missing settings object to import",
                Some("JSON object of key -> scalar".into()),
            ));
        }
        Some(Value::Object(map)) => {
            if map.len() > MAX_IMPORT_SETTINGS {
                field_errors.push(FieldError::new(
                    "settings",
                    "bounds_exceeded",
                    format!("Settings import exceeds maximum of {MAX_IMPORT_SETTINGS} keys"),
                    Some(format!("0..={MAX_IMPORT_SETTINGS} keys")),
                ));
            } else {
                let ordered: BTreeMap<&String, &Value> = map.iter().collect();
                for (key, value) in ordered {
                    match normalize_setting_detailed(key, value, strict, migrated) {
                        Ok((normalized, note)) => {
                            if let Some(n) = note {
                                migrations_applied.push(n);
                            }
                            normalized_settings.insert(
                                key.clone(),
                                stored_string_to_typed_value(key, &normalized),
                            );
                            entries.push((key.clone(), normalized));
                        }
                        Err(err) => field_errors.push(err),
                    }
                }
            }
        }
        Some(_) => {
            field_errors.push(FieldError::new(
                "settings",
                "invalid_type",
                "settings must be a JSON object",
                Some("JSON object".into()),
            ));
        }
    }

    if !field_errors.is_empty() {
        let message = if field_errors.len() == 1 {
            field_errors[0].message.clone()
        } else {
            format!(
                "Settings import validation failed on {} field(s)",
                field_errors.len()
            )
        };
        return Err(ValidationFailure {
            message,
            field_errors,
        });
    }

    Ok(CompiledImport {
        schema_version: SCHEMA_VERSION,
        migrated,
        migrated_from,
        migrations_applied,
        mode,
        dry_run,
        entries,
        normalized_settings,
    })
}

// ============================================================================
// Confined Declarative GPU Shader Extension Lifecycle Framework
// ============================================================================

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct ExtensionStatusRecord {
    pub id: String,
    pub manifest_file: String,
    pub status: String,
    pub reason: String,
    pub compile_log: String,
    pub shader_file: String,
    pub updated_at: String,
}

#[derive(Debug, Clone, Serialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct ValidatedShaderExtension {
    pub id: String,
    pub name: String,
    pub kind: String,
    pub schema_version: u64,
    pub permissions: Vec<String>,
    pub shaders: Vec<String>,
    pub manifest_file: String,
    pub manifest_bytes: u64,
    pub total_shader_bytes: u64,
}

#[derive(Debug, Clone, Serialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct ExtensionValidationError {
    pub code: String,
    pub message: String,
    pub manifest_file: String,
    pub field_errors: Vec<FieldError>,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct ExtensionListItem {
    #[serde(flatten)]
    pub extension: ValidatedShaderExtension,
    pub valid: bool,
    pub status: String,
    pub status_reason: String,
    pub compile_log: String,
    pub failed_shader: String,
    pub status_updated_at: String,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct ExtensionListReport {
    pub extensions_dir: String,
    pub extensions: Vec<ExtensionListItem>,
    pub invalid_manifests: Vec<ExtensionValidationError>,
}

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct ExtensionRemoveReport {
    pub id: String,
    pub removed_manifest: String,
    pub removed_shaders: Vec<String>,
    pub retained_shared_shaders: Vec<String>,
}

/// Resolves the server-controlled shader extension root (`<data_dir>/shaders`), matching
/// `Player.customShadersDir` (`$XDG_DATA_HOME/lumacinema/shaders`) while keeping unit tests
/// cleanly isolated under their temporary `thumb_dir` parent.
pub fn resolve_extensions_root(thumb_dir: &Path) -> PathBuf {
    if thumb_dir.file_name() == Some(OsStr::new("thumbs")) {
        thumb_dir.parent().unwrap_or(thumb_dir).join("shaders")
    } else {
        thumb_dir.join("shaders")
    }
}

pub fn is_safe_extension_id(id: &str) -> bool {
    let bytes = id.as_bytes();
    if bytes.is_empty() || bytes.len() > 64 {
        return false;
    }
    let first = bytes[0];
    if !(first.is_ascii_lowercase() || first.is_ascii_digit()) {
        return false;
    }
    bytes
        .iter()
        .all(|&b| b.is_ascii_lowercase() || b.is_ascii_digit() || matches!(b, b'.' | b'_' | b'-'))
}

pub fn is_safe_shader_filename(name: &str) -> bool {
    if name.is_empty() || name.len() > 160 {
        return false;
    }
    if name.contains('/')
        || name.contains('\\')
        || name.contains("..")
        || name.contains('\0')
        || name.contains(':')
        || name.contains('\n')
        || name.contains('\r')
    {
        return false;
    }
    let lower = name.to_ascii_lowercase();
    lower.ends_with(".glsl") || lower.ends_with(".hook")
}

pub fn is_safe_manifest_filename(name: &str) -> bool {
    if name.is_empty() || name.len() > 160 {
        return false;
    }
    if name.contains('/')
        || name.contains('\\')
        || name.contains("..")
        || name.contains('\0')
        || name.contains(':')
        || name.contains('\n')
        || name.contains('\r')
    {
        return false;
    }
    name.to_ascii_lowercase().ends_with(".json")
}

fn extension_err(
    code: impl Into<String>,
    message: impl Into<String>,
    manifest_file: impl Into<String>,
    field_errors: Vec<FieldError>,
) -> ExtensionValidationError {
    ExtensionValidationError {
        code: code.into(),
        message: message.into(),
        manifest_file: manifest_file.into(),
        field_errors,
    }
}

/// Strictly opens a regular, non-symlink file directly confined inside `canon_root`,
/// rejecting symlinks, non-regular files (directories/FIFOs/sockets/devices), path escapes,
/// and oversized files. On Unix uses `O_NOFOLLOW` to prevent TOCTOU symlink swaps.
fn open_confined_regular_file(
    canon_root: &Path,
    candidate: &Path,
    max_bytes: u64,
    label: &str,
) -> Result<(PathBuf, u64, File), ExtensionValidationError> {
    if candidate
        .components()
        .any(|c| matches!(c, Component::ParentDir))
    {
        return Err(extension_err(
            "confinement_violation",
            "Path traversal is forbidden inside the shader extension root",
            label,
            vec![FieldError::new(
                "manifest",
                "confinement_violation",
                "Parent directory traversal ('..') is forbidden",
                None,
            )],
        ));
    }

    let sym_meta = std::fs::symlink_metadata(candidate).map_err(|e| {
        let code = if e.kind() == std::io::ErrorKind::NotFound {
            "not_found"
        } else {
            "io_error"
        };
        extension_err(
            code,
            format!("Cannot stat confined file: {e}"),
            label,
            vec![],
        )
    })?;
    if sym_meta.file_type().is_symlink() {
        return Err(extension_err(
            "symlink_rejected",
            "Symlinks are forbidden inside the confined shader extension root",
            label,
            vec![FieldError::new(
                "path",
                "symlink_rejected",
                "Symlink targets are rejected to prevent confinement escape",
                Some("regular file directly under shader extension root".into()),
            )],
        ));
    }
    if !sym_meta.file_type().is_file() {
        return Err(extension_err(
            "not_regular_file",
            "Only regular files are permitted inside the confined shader extension root",
            label,
            vec![FieldError::new(
                "path",
                "not_regular_file",
                "Target must be a regular file",
                None,
            )],
        ));
    }

    let canon = std::fs::canonicalize(candidate).map_err(|e| {
        extension_err(
            "confinement_violation",
            format!("Cannot canonicalize confined file: {e}"),
            label,
            vec![],
        )
    })?;
    if !canon.starts_with(canon_root) || canon == canon_root || canon.parent() != Some(canon_root) {
        return Err(extension_err(
            "confinement_violation",
            "File escapes the allowed shader extension directory",
            label,
            vec![FieldError::new(
                "path",
                "confinement_violation",
                "Canonical path must remain directly inside the allowed shader extension root",
                None,
            )],
        ));
    }

    let mut opts = OpenOptions::new();
    opts.read(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        opts.custom_flags(libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK);
    }
    let file = opts.open(&canon).map_err(|e| {
        let code = if e.raw_os_error() == Some(libc::ELOOP) {
            "symlink_rejected"
        } else {
            "io_error"
        };
        extension_err(
            code,
            format!("Cannot open confined regular file: {e}"),
            label,
            vec![],
        )
    })?;
    let fmeta = file.metadata().map_err(|e| {
        extension_err(
            "io_error",
            format!("Cannot inspect opened file metadata: {e}"),
            label,
            vec![],
        )
    })?;
    if !fmeta.is_file() {
        return Err(extension_err(
            "not_regular_file",
            "Opened target is not a regular file",
            label,
            vec![],
        ));
    }
    let len = fmeta.len();
    if len > max_bytes {
        return Err(extension_err(
            "file_too_large",
            format!("File exceeds maximum allowed size of {max_bytes} bytes"),
            label,
            vec![FieldError::new(
                "size",
                "file_too_large",
                format!("Size {len} exceeds maximum {max_bytes} bytes"),
                Some(format!("<= {max_bytes} bytes")),
            )],
        ));
    }
    Ok((canon, len, file))
}

fn resolve_manifest_candidate(
    canon_root: &Path,
    manifest_spec: &str,
) -> Result<(PathBuf, String), ExtensionValidationError> {
    let trimmed = manifest_spec.trim();
    if trimmed.is_empty()
        || trimmed.contains('\0')
        || trimmed.contains('\r')
        || trimmed.contains('\n')
        || trimmed.contains('\\')
    {
        return Err(extension_err(
            "confinement_violation",
            "Invalid shader manifest path",
            trimmed,
            vec![FieldError::new(
                "manifest",
                "confinement_violation",
                "Manifest path contains forbidden characters or is empty",
                None,
            )],
        ));
    }
    let raw_path = Path::new(trimmed);
    if raw_path
        .components()
        .any(|c| matches!(c, Component::ParentDir))
    {
        return Err(extension_err(
            "confinement_violation",
            "Path traversal is forbidden in shader manifest path",
            trimmed,
            vec![FieldError::new(
                "manifest",
                "confinement_violation",
                "Parent directory traversal ('..') is forbidden",
                None,
            )],
        ));
    }
    if raw_path.is_absolute() {
        let Some(fname) = raw_path.file_name().and_then(OsStr::to_str) else {
            return Err(extension_err(
                "confinement_violation",
                "Invalid manifest filename",
                trimmed,
                vec![],
            ));
        };
        if !is_safe_manifest_filename(fname) {
            return Err(extension_err(
                "invalid_manifest_filename",
                "Manifest must be a safe .json filename directly inside the shader directory",
                fname,
                vec![FieldError::new(
                    "manifest",
                    "invalid_manifest_filename",
                    "Expected safe .json filename",
                    None,
                )],
            ));
        }
        let Some(parent) = raw_path.parent() else {
            return Err(extension_err(
                "confinement_violation",
                "Manifest path escapes shader directory",
                fname,
                vec![],
            ));
        };
        let canon_parent = std::fs::canonicalize(parent).map_err(|_| {
            extension_err(
                "confinement_violation",
                "Manifest directory does not match confined shader root",
                fname,
                vec![],
            )
        })?;
        if canon_parent != canon_root {
            return Err(extension_err(
                "confinement_violation",
                "Manifest path escapes the allowed shader extension directory",
                fname,
                vec![FieldError::new(
                    "manifest",
                    "confinement_violation",
                    "Manifest must reside directly inside the allowed shader extension root",
                    None,
                )],
            ));
        }
        Ok((canon_root.join(fname), fname.to_string()))
    } else {
        if !is_safe_manifest_filename(trimmed) {
            return Err(extension_err(
                "confinement_violation",
                "Manifest must be a bare safe .json filename inside the shader directory",
                trimmed,
                vec![FieldError::new(
                    "manifest",
                    "confinement_violation",
                    "Expected bare .json filename without path separators or traversal",
                    None,
                )],
            ));
        }
        Ok((canon_root.join(trimmed), trimmed.to_string()))
    }
}

pub fn validate_shader_extension_in_root(
    root: &Path,
    manifest_spec: &str,
) -> Result<ValidatedShaderExtension, ExtensionValidationError> {
    let canon_root = std::fs::canonicalize(root).map_err(|e| {
        extension_err(
            "root_unavailable",
            format!("Shader extension directory is unavailable: {e}"),
            manifest_spec,
            vec![],
        )
    })?;
    if !canon_root.is_dir() {
        return Err(extension_err(
            "root_unavailable",
            "Shader extension root is not a directory",
            manifest_spec,
            vec![],
        ));
    }

    let (candidate, manifest_file) = resolve_manifest_candidate(&canon_root, manifest_spec)?;
    let (_canon_manifest, manifest_bytes, file) =
        open_confined_regular_file(&canon_root, &candidate, MAX_MANIFEST_BYTES, &manifest_file)?;

    let mut raw_buf = Vec::new();
    file.take(MAX_MANIFEST_BYTES + 1)
        .read_to_end(&mut raw_buf)
        .map_err(|e| {
            extension_err(
                "io_error",
                format!("Cannot read shader manifest: {e}"),
                &manifest_file,
                vec![],
            )
        })?;
    if raw_buf.len() as u64 > MAX_MANIFEST_BYTES {
        return Err(extension_err(
            "file_too_large",
            format!("Shader manifest exceeds {MAX_MANIFEST_BYTES} byte limit"),
            &manifest_file,
            vec![FieldError::new(
                "manifest",
                "file_too_large",
                format!("Manifest exceeds {MAX_MANIFEST_BYTES} bytes"),
                None,
            )],
        ));
    }

    let doc: Value = serde_json::from_slice(&raw_buf).map_err(|e| {
        extension_err(
            "invalid_json",
            format!("Invalid shader manifest JSON: {e}"),
            &manifest_file,
            vec![FieldError::new(
                "manifest",
                "invalid_json",
                format!("Invalid JSON: {e}"),
                None,
            )],
        )
    })?;
    let Some(obj) = doc.as_object() else {
        return Err(extension_err(
            "invalid_schema",
            "Shader manifest must be a JSON object",
            &manifest_file,
            vec![FieldError::new(
                "manifest",
                "invalid_type",
                "Expected top-level JSON object",
                None,
            )],
        ));
    };

    let mut field_errors = Vec::new();

    let schema_ver = obj.get("schemaVersion").and_then(Value::as_u64);
    if schema_ver != Some(SCHEMA_VERSION) {
        field_errors.push(FieldError::new(
            "schemaVersion",
            "unsupported_schema_version",
            "Only schemaVersion 1 shader manifests are supported",
            Some("1".into()),
        ));
    }

    let kind = obj.get("kind").and_then(Value::as_str).unwrap_or("");
    if kind != "shader-chain" {
        field_errors.push(FieldError::new(
            "kind",
            "invalid_choice",
            "Only kind 'shader-chain' is supported",
            Some("shader-chain".into()),
        ));
    }

    let permissions_ok = obj
        .get("permissions")
        .and_then(Value::as_array)
        .is_some_and(|arr| arr.len() == 1 && arr[0].as_str() == Some("gpu-shader"));
    if !permissions_ok {
        field_errors.push(FieldError::new(
            "permissions",
            "forbidden_permission",
            "Only explicit ['gpu-shader'] permission is permitted",
            Some("[\"gpu-shader\"]".into()),
        ));
    }

    let id = obj.get("id").and_then(Value::as_str).unwrap_or("");
    if !is_safe_extension_id(id) {
        field_errors.push(FieldError::new(
            "id",
            "invalid_id",
            "Extension id must match ^[a-z0-9][a-z0-9._-]{0,63}$",
            Some("1..=64 lowercase ASCII [a-z0-9._-] starting with [a-z0-9]".into()),
        ));
    }

    let name = obj.get("name").and_then(Value::as_str).unwrap_or("");
    if name.is_empty()
        || name.len() > 128
        || name.contains('\0')
        || name.contains('\r')
        || name.contains('\n')
    {
        field_errors.push(FieldError::new(
            "name",
            "invalid_name",
            "Extension name must be 1..=128 bytes without control characters",
            Some("1..=128 bytes".into()),
        ));
    }

    let mut validated_shaders = Vec::new();
    let mut seen_shaders = HashSet::new();
    let mut total_shader_bytes = 0u64;

    match obj.get("shaders").and_then(Value::as_array) {
        Some(arr) if !arr.is_empty() && arr.len() <= MAX_SHADERS_PER_EXTENSION => {
            for (idx, item) in arr.iter().enumerate() {
                let Some(shader_name) = item.as_str() else {
                    field_errors.push(FieldError::new(
                        format!("shaders[{idx}]"),
                        "invalid_type",
                        "Shader entry must be a filename string",
                        Some(".glsl or .hook filename".into()),
                    ));
                    continue;
                };
                if !is_safe_shader_filename(shader_name) {
                    field_errors.push(FieldError::new(
                        format!("shaders[{idx}]"),
                        "confinement_violation",
                        format!("Unsafe shader asset filename '{shader_name}'"),
                        Some("safe .glsl or .hook filename inside shader root".into()),
                    ));
                    continue;
                }
                if !seen_shaders.insert(shader_name.to_string()) {
                    field_errors.push(FieldError::new(
                        format!("shaders[{idx}]"),
                        "duplicate_shader",
                        format!("Duplicate shader asset '{shader_name}'"),
                        None,
                    ));
                    continue;
                }
                let shader_candidate = canon_root.join(shader_name);
                match open_confined_regular_file(
                    &canon_root,
                    &shader_candidate,
                    MAX_SHADER_FILE_BYTES,
                    shader_name,
                ) {
                    Ok((_, sz, _)) => {
                        total_shader_bytes = total_shader_bytes.saturating_add(sz);
                        validated_shaders.push(shader_name.to_string());
                    }
                    Err(err) => {
                        field_errors.push(FieldError::new(
                            format!("shaders[{idx}]"),
                            err.code,
                            format!("{shader_name}: {}", err.message),
                            None,
                        ));
                    }
                }
            }
        }
        _ => {
            field_errors.push(FieldError::new(
                "shaders",
                "bounds_exceeded",
                format!("Expected 1 to {MAX_SHADERS_PER_EXTENSION} shader assets"),
                Some(format!("array of 1..={MAX_SHADERS_PER_EXTENSION} strings")),
            ));
        }
    }

    if !field_errors.is_empty() {
        let code = field_errors[0].code.clone();
        let message = if field_errors.len() == 1 {
            field_errors[0].message.clone()
        } else {
            format!(
                "Shader manifest validation failed with {} error(s)",
                field_errors.len()
            )
        };
        return Err(extension_err(code, message, &manifest_file, field_errors));
    }

    Ok(ValidatedShaderExtension {
        id: id.to_string(),
        name: name.to_string(),
        kind: kind.to_string(),
        schema_version: SCHEMA_VERSION,
        permissions: vec!["gpu-shader".into()],
        shaders: validated_shaders,
        manifest_file,
        manifest_bytes,
        total_shader_bytes,
    })
}

pub fn list_shader_extensions_in_root(
    root: &Path,
    statuses: &HashMap<String, ExtensionStatusRecord>,
) -> ExtensionListReport {
    let extensions_dir = root.to_string_lossy().to_string();
    if !root.exists() {
        return ExtensionListReport {
            extensions_dir,
            extensions: Vec::new(),
            invalid_manifests: Vec::new(),
        };
    }

    let Ok(entries) = std::fs::read_dir(root) else {
        return ExtensionListReport {
            extensions_dir,
            extensions: Vec::new(),
            invalid_manifests: vec![extension_err(
                "io_error",
                "Cannot read shader extension directory",
                "",
                vec![],
            )],
        };
    };

    let mut json_names: Vec<String> = entries
        .filter_map(Result::ok)
        .filter_map(|e| e.file_name().into_string().ok())
        .filter(|name| name.to_ascii_lowercase().ends_with(".json"))
        .collect();
    json_names.sort();
    json_names.truncate(MAX_LISTED_EXTENSIONS);

    let mut extensions = Vec::new();
    let mut invalid_manifests = Vec::new();

    for manifest_name in json_names {
        match validate_shader_extension_in_root(root, &manifest_name) {
            Ok(ext) => {
                let rec = statuses.get(&ext.id);
                extensions.push(ExtensionListItem {
                    status: rec
                        .map(|r| r.status.clone())
                        .unwrap_or_else(|| "validated".into()),
                    status_reason: rec.map(|r| r.reason.clone()).unwrap_or_default(),
                    compile_log: rec.map(|r| r.compile_log.clone()).unwrap_or_default(),
                    failed_shader: rec.map(|r| r.shader_file.clone()).unwrap_or_default(),
                    status_updated_at: rec.map(|r| r.updated_at.clone()).unwrap_or_default(),
                    extension: ext,
                    valid: true,
                });
            }
            Err(err) => invalid_manifests.push(err),
        }
    }

    ExtensionListReport {
        extensions_dir,
        extensions,
        invalid_manifests,
    }
}

pub fn remove_shader_extension_in_root(
    root: &Path,
    id: Option<&str>,
    manifest: Option<&str>,
    remove_shaders: bool,
) -> Result<ExtensionRemoveReport, ExtensionValidationError> {
    let canon_root = std::fs::canonicalize(root).map_err(|e| {
        extension_err(
            "root_unavailable",
            format!("Shader extension directory is unavailable: {e}"),
            manifest.or(id).unwrap_or(""),
            vec![],
        )
    })?;
    if !canon_root.is_dir() {
        return Err(extension_err(
            "root_unavailable",
            "Shader extension root is not a directory",
            manifest.or(id).unwrap_or(""),
            vec![],
        ));
    }

    let (target_path, manifest_file) = if let Some(m) = manifest.filter(|s| !s.trim().is_empty()) {
        resolve_manifest_candidate(&canon_root, m)?
    } else if let Some(ext_id) = id.filter(|s| !s.trim().is_empty()) {
        let ext_id = ext_id.trim();
        if !is_safe_extension_id(ext_id) {
            return Err(extension_err(
                "invalid_id",
                "Invalid shader extension id",
                ext_id,
                vec![FieldError::new(
                    "id",
                    "invalid_id",
                    "Extension id must match ^[a-z0-9][a-z0-9._-]{0,63}$",
                    None,
                )],
            ));
        }
        let report = list_shader_extensions_in_root(&canon_root, &HashMap::new());
        if let Some(found) = report
            .extensions
            .into_iter()
            .find(|e| e.extension.id == ext_id)
        {
            let fname = found.extension.manifest_file;
            (canon_root.join(&fname), fname)
        } else {
            return Err(extension_err(
                "not_found",
                format!("Shader extension '{ext_id}' not found"),
                ext_id,
                vec![],
            ));
        }
    } else {
        return Err(extension_err(
            "missing_field",
            "Expected either 'id' or 'manifest' to remove",
            "",
            vec![FieldError::new(
                "id",
                "missing_field",
                "Provide 'id' or 'manifest'",
                None,
            )],
        ));
    };

    // Enforce strict confinement, non-symlink regular file, and bounded size before unlinking!
    let (canon_manifest, _, file) = open_confined_regular_file(
        &canon_root,
        &target_path,
        MAX_MANIFEST_BYTES,
        &manifest_file,
    )?;
    let mut raw_buf = Vec::new();
    let _ = file.take(MAX_MANIFEST_BYTES + 1).read_to_end(&mut raw_buf);
    let parsed_doc = serde_json::from_slice::<Value>(&raw_buf).ok();
    let resolved_id = parsed_doc
        .as_ref()
        .and_then(|d| d.get("id"))
        .and_then(Value::as_str)
        .filter(|s| is_safe_extension_id(s))
        .map(str::to_string)
        .or_else(|| {
            id.map(str::trim)
                .filter(|s| is_safe_extension_id(s))
                .map(str::to_string)
        })
        .unwrap_or_default();

    let candidate_shaders: Vec<String> = parsed_doc
        .as_ref()
        .and_then(|d| d.get("shaders"))
        .and_then(Value::as_array)
        .map(|arr| {
            arr.iter()
                .filter_map(Value::as_str)
                .filter(|s| is_safe_shader_filename(s))
                .map(str::to_string)
                .collect()
        })
        .unwrap_or_default();

    // Collect shaders referenced by all OTHER valid manifests so shared shaders are never deleted.
    let mut other_referenced: HashSet<String> = HashSet::new();
    if remove_shaders && !candidate_shaders.is_empty() {
        let existing = list_shader_extensions_in_root(&canon_root, &HashMap::new());
        for item in existing.extensions {
            if item.extension.manifest_file != manifest_file {
                for s in item.extension.shaders {
                    other_referenced.insert(s);
                }
            }
        }
    }

    // Re-verify non-symlink regular file directly under canon_root immediately before unlink.
    let sym = std::fs::symlink_metadata(&canon_manifest).map_err(|e| {
        extension_err(
            "io_error",
            format!("Cannot stat manifest for removal: {e}"),
            &manifest_file,
            vec![],
        )
    })?;
    if sym.file_type().is_symlink() || !sym.file_type().is_file() {
        return Err(extension_err(
            "symlink_rejected",
            "Refusing to remove non-regular or symlinked manifest",
            &manifest_file,
            vec![],
        ));
    }
    std::fs::remove_file(&canon_manifest).map_err(|e| {
        extension_err(
            "io_error",
            format!("Failed to remove shader manifest: {e}"),
            &manifest_file,
            vec![],
        )
    })?;

    let mut removed_shaders = Vec::new();
    let mut retained_shared_shaders = Vec::new();
    if remove_shaders {
        let mut dedup = HashSet::new();
        for shader_name in candidate_shaders {
            if !dedup.insert(shader_name.clone()) {
                continue;
            }
            if other_referenced.contains(&shader_name) {
                retained_shared_shaders.push(shader_name);
                continue;
            }
            let shader_path = canon_root.join(&shader_name);
            if let Ok((canon_shader, _, _)) = open_confined_regular_file(
                &canon_root,
                &shader_path,
                MAX_SHADER_FILE_BYTES,
                &shader_name,
            ) && std::fs::remove_file(&canon_shader).is_ok()
            {
                removed_shaders.push(shader_name);
            }
        }
    }

    Ok(ExtensionRemoveReport {
        id: resolved_id,
        removed_manifest: manifest_file,
        removed_shaders,
        retained_shared_shaders,
    })
}

pub fn validate_extension_status_update(
    params: &Value,
) -> Result<ExtensionStatusRecord, ValidationFailure> {
    let mut field_errors = Vec::new();

    let id = params
        .get("id")
        .and_then(Value::as_str)
        .unwrap_or("")
        .trim();
    if !is_safe_extension_id(id) {
        field_errors.push(FieldError::new(
            "id",
            "invalid_id",
            "Extension id must match ^[a-z0-9][a-z0-9._-]{0,63}$",
            Some("1..=64 lowercase ASCII [a-z0-9._-]".into()),
        ));
    }

    let status = params
        .get("status")
        .and_then(Value::as_str)
        .unwrap_or("")
        .trim();
    if !EXTENSION_STATUS_VALUES.contains(&status) {
        field_errors.push(FieldError::new(
            "status",
            "invalid_choice",
            format!("Unsupported extension status '{status}'"),
            Some(EXTENSION_STATUS_VALUES.join("|")),
        ));
    }

    let reason = params
        .get("reason")
        .and_then(Value::as_str)
        .unwrap_or("")
        .trim();
    if reason.len() > MAX_STATUS_REASON_BYTES || reason.contains('\0') {
        field_errors.push(FieldError::new(
            "reason",
            "bounds_exceeded",
            format!("reason exceeds {MAX_STATUS_REASON_BYTES} bytes or contains NUL"),
            Some(format!("<= {MAX_STATUS_REASON_BYTES} bytes without NUL")),
        ));
    }

    let compile_log = params
        .get("compileLog")
        .and_then(Value::as_str)
        .unwrap_or("");
    if compile_log.len() > MAX_COMPILE_LOG_BYTES || compile_log.contains('\0') {
        field_errors.push(FieldError::new(
            "compileLog",
            "bounds_exceeded",
            format!("compileLog exceeds {MAX_COMPILE_LOG_BYTES} bytes or contains NUL"),
            Some(format!("<= {MAX_COMPILE_LOG_BYTES} bytes without NUL")),
        ));
    }

    let shader_file = params
        .get("shaderFile")
        .and_then(Value::as_str)
        .unwrap_or("")
        .trim();
    if !shader_file.is_empty() && !is_safe_shader_filename(shader_file) {
        field_errors.push(FieldError::new(
            "shaderFile",
            "confinement_violation",
            "shaderFile must be a safe .glsl or .hook filename",
            None,
        ));
    }

    let manifest_file = params
        .get("manifestFile")
        .and_then(Value::as_str)
        .unwrap_or("")
        .trim();
    if !manifest_file.is_empty() && !is_safe_manifest_filename(manifest_file) {
        field_errors.push(FieldError::new(
            "manifestFile",
            "invalid_manifest_filename",
            "manifestFile must be a safe .json filename",
            None,
        ));
    }

    if !field_errors.is_empty() {
        let message = if field_errors.len() == 1 {
            field_errors[0].message.clone()
        } else {
            format!(
                "Extension status update failed on {} field(s)",
                field_errors.len()
            )
        };
        return Err(ValidationFailure {
            message,
            field_errors,
        });
    }

    Ok(ExtensionStatusRecord {
        id: id.to_string(),
        manifest_file: manifest_file.to_string(),
        status: status.to_string(),
        reason: reason.to_string(),
        compile_log: compile_log.to_string(),
        shader_file: shader_file.to_string(),
        updated_at: chrono::Utc::now().to_rfc3339(),
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn temp_ext_dir(tag: &str) -> PathBuf {
        let p = std::env::temp_dir().join(format!(
            "luma_ext_test_{tag}_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = std::fs::remove_dir_all(&p);
        std::fs::create_dir_all(&p).unwrap();
        p
    }

    #[test]
    fn defaults_and_profiles_validate() {
        for spec in SETTINGS {
            assert!(normalize_setting(spec.key, &json!(spec.default)).is_ok());
        }
        for profile in ["balanced", "battery", "quality"] {
            assert_eq!(
                compile_update(&json!({ "schemaVersion": 1, "profile": profile }), true)
                    .unwrap()
                    .len(),
                6
            );
        }
        assert_eq!(
            normalize_setting("mcp_read_only", &json!(true)).unwrap(),
            "1"
        );
        assert_eq!(
            normalize_setting("extension.example.value", &json!("legacy")).unwrap(),
            "legacy"
        );
    }

    #[test]
    fn malformed_configuration_is_rejected_before_storage() {
        for (key, value) in [
            ("localCacheMB", json!(2048)),
            ("subScale", json!("NaN")),
            ("shaderPreset", json!("unknown")),
            ("nightMode", json!(2)),
            ("invalid key", json!("value")),
            ("custom", json!([])),
            ("custom", json!("x".repeat(MAX_SETTING_BYTES + 1))),
            (CONFIG_SCHEMA_VERSION_KEY, json!("99")),
        ] {
            assert!(normalize_setting(key, &value).is_err());
        }
        assert!(
            compile_update(&json!({ "schemaVersion": 2, "profile": "battery" }), true).is_err()
        );
        assert!(
            compile_update(&json!({ "schemaVersion": 1, "profile": "imaginary" }), true).is_err()
        );
    }

    #[test]
    fn schema_migration_v0_to_v1_and_future_version_rejection() {
        // v0 unversioned import migrates legacy aliases & booleans while preserving legacy keys
        let v0_import = compile_import(&json!({
            "dryRun": true,
            "settings": {
                "shaderPreset": "cfl",
                "nightMode": "True",
                "localCacheMB": "064",
                "homeShell": "legacy"
            }
        }))
        .unwrap();
        assert!(v0_import.migrated);
        assert_eq!(v0_import.migrated_from, 0);
        assert_eq!(v0_import.schema_version, 1);
        assert!(v0_import.dry_run);
        assert!(
            v0_import
                .entries
                .contains(&("shaderPreset".into(), "chroma".into()))
        );
        assert!(
            v0_import
                .entries
                .contains(&("nightMode".into(), "1".into()))
        );
        assert!(
            v0_import
                .entries
                .contains(&("localCacheMB".into(), "64".into()))
        );
        assert!(
            v0_import
                .entries
                .contains(&("homeShell".into(), "legacy".into()))
        );
        assert!(!v0_import.migrations_applied.is_empty());

        // Future schema version is rejected cleanly with per-field diagnostic
        let future_err = compile_import(&json!({
            "schemaVersion": 99,
            "settings": { "localCacheMB": 64 }
        }))
        .unwrap_err();
        assert_eq!(future_err.field_errors[0].key, "schemaVersion");
        assert_eq!(
            future_err.field_errors[0].code,
            "unsupported_schema_version"
        );

        // Stored DB future schema version check rejects cleanly
        assert_eq!(validate_stored_schema_version("0").unwrap(), 0);
        assert_eq!(validate_stored_schema_version("1").unwrap(), 1);
        assert!(validate_stored_schema_version("2").is_err());
        assert!(validate_stored_schema_version("future").is_err());

        // Multiple invalid fields return ALL structured per-field errors at once
        let multi_err = compile_import(&json!({
            "schemaVersion": 1,
            "strict": true,
            "settings": {
                "localCacheMB": 99999,
                "shaderPreset": "nonexistent",
                "unregisteredKey": "val"
            }
        }))
        .unwrap_err();
        assert_eq!(multi_err.field_errors.len(), 3);
        assert!(
            multi_err
                .field_errors
                .iter()
                .any(|e| e.key == "localCacheMB" && e.code == "out_of_range")
        );
        assert!(
            multi_err
                .field_errors
                .iter()
                .any(|e| e.key == "shaderPreset" && e.code == "invalid_choice")
        );
        assert!(
            multi_err
                .field_errors
                .iter()
                .any(|e| e.key == "unregisteredKey" && e.code == "unknown_key")
        );
    }

    #[cfg(unix)]
    #[test]
    fn shader_extension_confinement_blocks_symlink_escape_traversal_and_oversized() {
        use std::os::unix::fs::symlink;

        let root = temp_ext_dir("confined");
        let outside = temp_ext_dir("outside");

        // Legitimate shader + manifest
        std::fs::write(
            root.join("identity.glsl"),
            "//!HOOK MAIN\nvec4 hook() { return MAIN_tex(MAIN_pos); }\n",
        )
        .unwrap();
        std::fs::write(
            root.join("local.identity.json"),
            r#"{"schemaVersion":1,"kind":"shader-chain","id":"local.identity","name":"Identity","permissions":["gpu-shader"],"shaders":["identity.glsl"]}"#,
        )
        .unwrap();

        let valid = validate_shader_extension_in_root(&root, "local.identity.json").unwrap();
        assert_eq!(valid.id, "local.identity");
        assert_eq!(valid.shaders, vec!["identity.glsl"]);
        assert!(valid.total_shader_bytes > 0);

        // 1. Path traversal outside root
        let outside_manifest = outside.join("evil.json");
        std::fs::write(&outside_manifest, r#"{"schemaVersion":1,"kind":"shader-chain","id":"evil","name":"Evil","permissions":["gpu-shader"],"shaders":["identity.glsl"]}"#).unwrap();
        let err_trav = validate_shader_extension_in_root(&root, "../evil.json").unwrap_err();
        assert_eq!(err_trav.code, "confinement_violation");
        let err_abs = validate_shader_extension_in_root(&root, &outside_manifest.to_string_lossy())
            .unwrap_err();
        assert_eq!(err_abs.code, "confinement_violation");

        // 2. Symlink manifest pointing outside root -> rejected!
        symlink(&outside_manifest, root.join("sym_manifest.json")).unwrap();
        let err_sym = validate_shader_extension_in_root(&root, "sym_manifest.json").unwrap_err();
        assert_eq!(err_sym.code, "symlink_rejected");

        // 3. Symlink shader asset escaping outside root -> rejected!
        let outside_shader = outside.join("escape.glsl");
        std::fs::write(&outside_shader, "// secret").unwrap();
        symlink(&outside_shader, root.join("escape.glsl")).unwrap();
        std::fs::write(
            root.join("escape.json"),
            r#"{"schemaVersion":1,"kind":"shader-chain","id":"escape.ext","name":"Escape","permissions":["gpu-shader"],"shaders":["escape.glsl"]}"#,
        )
        .unwrap();
        let err_shader_sym = validate_shader_extension_in_root(&root, "escape.json").unwrap_err();
        assert_eq!(err_shader_sym.code, "symlink_rejected");

        // 4. Forbidden permission -> rejected!
        std::fs::write(
            root.join("bad_perm.json"),
            r#"{"schemaVersion":1,"kind":"shader-chain","id":"bad.perm","name":"Bad","permissions":["gpu-shader","filesystem"],"shaders":["identity.glsl"]}"#,
        )
        .unwrap();
        let err_perm = validate_shader_extension_in_root(&root, "bad_perm.json").unwrap_err();
        assert_eq!(err_perm.code, "forbidden_permission");

        // 5. Oversized manifest (> 64 KiB) -> rejected!
        std::fs::write(
            root.join("huge.json"),
            " ".repeat(MAX_MANIFEST_BYTES as usize + 10),
        )
        .unwrap();
        let err_huge = validate_shader_extension_in_root(&root, "huge.json").unwrap_err();
        assert_eq!(err_huge.code, "file_too_large");

        // 6. Removal refuses symlinks and outside paths without touching targets!
        assert!(
            remove_shader_extension_in_root(&root, None, Some("sym_manifest.json"), true).is_err()
        );
        assert!(outside_manifest.exists());
        assert!(
            remove_shader_extension_in_root(
                &root,
                None,
                Some(&outside_manifest.to_string_lossy()),
                true
            )
            .is_err()
        );
        assert!(outside_manifest.exists());

        // 7. Listing reports valid extensions and invalid manifests cleanly
        let listed = list_shader_extensions_in_root(&root, &HashMap::new());
        assert_eq!(listed.extensions.len(), 1);
        assert_eq!(listed.extensions[0].extension.id, "local.identity");
        assert!(listed.invalid_manifests.len() >= 4);

        // 8. Removing a valid extension preserves shared shaders and deletes unshared ones
        std::fs::write(root.join("private.glsl"), "// private").unwrap();
        std::fs::write(
            root.join("second.json"),
            r#"{"schemaVersion":1,"kind":"shader-chain","id":"local.second","name":"Second","permissions":["gpu-shader"],"shaders":["identity.glsl","private.glsl"]}"#,
        )
        .unwrap();
        let removed =
            remove_shader_extension_in_root(&root, Some("local.second"), None, true).unwrap();
        assert_eq!(removed.id, "local.second");
        assert_eq!(removed.removed_shaders, vec!["private.glsl"]);
        assert_eq!(removed.retained_shared_shaders, vec!["identity.glsl"]);
        assert!(root.join("identity.glsl").exists());
        assert!(!root.join("private.glsl").exists());
        assert!(!root.join("second.json").exists());

        let _ = std::fs::remove_dir_all(&root);
        let _ = std::fs::remove_dir_all(&outside);
    }
}
