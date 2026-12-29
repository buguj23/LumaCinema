use serde_json::{Value, json};

pub const SCHEMA_VERSION: u64 = 1;
const MAX_SETTING_BYTES: usize = 4096;
const MAX_BATCH_SETTINGS: usize = 128;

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

pub fn normalize_setting(key: &str, value: &Value) -> Result<String, String> {
    if key.is_empty()
        || key.len() > 128
        || !key
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || matches!(byte, b'_' | b'.' | b'-'))
    {
        return Err("Invalid setting key".into());
    }
    let mut text = match value {
        Value::String(text) => text.clone(),
        Value::Bool(value) => if *value { "1" } else { "0" }.into(),
        Value::Number(number) => number.to_string(),
        _ => return Err(format!("{key}: expected a scalar setting")),
    };
    if text.len() > MAX_SETTING_BYTES || text.contains('\0') {
        return Err(format!("{key}: setting exceeds its bounds"));
    }
    if key == "shaderPreset" {
        text = match text.as_str() {
            "cfl" | "deband" => "chroma".into(),
            "lanczos" | "anime4k-fast" => "artcnn".into(),
            "anime-clean" | "anime4k-hq" => "cunny".into(),
            "sharp-hq" => "fsrcnnx".into(),
            _ => text,
        };
    }
    let Some(spec) = SETTINGS.iter().find(|spec| spec.key == key) else {
        return Ok(text);
    };
    let normalized = match spec.kind {
        SettingKind::Boolean => match text.as_str() {
            "1" | "true" => "1".into(),
            "0" | "false" => "0".into(),
            _ => return Err(format!("{key}: expected a boolean")),
        },
        SettingKind::Integer(minimum, maximum) => {
            let number = text
                .parse::<i64>()
                .map_err(|_| format!("{key}: expected an integer"))?;
            if !(minimum..=maximum).contains(&number) {
                return Err(format!("{key}: expected {minimum}..={maximum}"));
            }
            number.to_string()
        }
        SettingKind::Number(minimum, maximum) => {
            let number = text
                .parse::<f64>()
                .map_err(|_| format!("{key}: expected a number"))?;
            if !number.is_finite() || !(minimum..=maximum).contains(&number) {
                return Err(format!("{key}: expected finite {minimum}..={maximum}"));
            }
            number.to_string()
        }
        SettingKind::Choice(choices) => {
            if !choices.contains(&text.as_str()) {
                return Err(format!("{key}: unsupported choice"));
            }
            text
        }
    };
    Ok(normalized)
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
    json!({ "ok": true, "schemaVersion": SCHEMA_VERSION, "settings": settings,
        "legacyKeys": "bounded scalar compatibility; not advertised as typed",
        "profiles": ["balanced", "battery", "quality"] })
}

pub fn compile_update(params: &Value, profile: bool) -> Result<Vec<(String, String)>, String> {
    if params.get("schemaVersion").and_then(Value::as_u64) != Some(SCHEMA_VERSION) {
        return Err("Unsupported settings schemaVersion".into());
    }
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
            _ => return Err("Unknown playback profile".into()),
        };
        values["playbackProfile"] = json!(name);
        values
    } else {
        params
            .get("values")
            .cloned()
            .ok_or("Missing settings values")?
    };
    let values = values.as_object().ok_or("Expected a settings object")?;
    if values.is_empty() || values.len() > MAX_BATCH_SETTINGS {
        return Err("Settings batch exceeds its bounds".into());
    }
    values
        .iter()
        .map(|(key, value)| Ok((key.clone(), normalize_setting(key, value)?)))
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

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
}
