//! SSRF-hardened IPTV M3U / XMLTV EPG fetcher & parser with DNS-rebinding and decompression-bomb defense.

use crate::providers::{
    MAX_HTTP_RESPONSE_BYTES, SsrfSafeDnsResolver, format_reqwest_error,
    is_private_or_loopback_host, read_body_bounded,
};
use chrono::{FixedOffset, NaiveDate, NaiveDateTime, NaiveTime, TimeZone};
use flate2::read::GzDecoder;
use std::io::Read;
use std::sync::{Arc, OnceLock};
use std::time::Duration;
use url::Url;

pub const MAX_EPG_COMPRESSED_BYTES: usize = MAX_HTTP_RESPONSE_BYTES; // 8 MiB compressed / raw download cap
pub const MAX_EPG_UNCOMPRESSED_BYTES: usize = 32 * 1024 * 1024; // 32 MiB uncompressed XML cap
pub const EPG_WINDOW_SECS: i64 = 48 * 3600; // Rolling 48-hour schedule retention window
pub const MAX_EPG_PROGRAMS_PER_FEED: usize = 200_000;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct EpgProgram {
    pub tvg_id: String,
    pub start_utc: i64,
    pub end_utc: i64,
    pub title: String,
    pub description: String,
}

fn strict_public_redirect_policy() -> reqwest::redirect::Policy {
    reqwest::redirect::Policy::custom(|attempt| {
        if attempt.previous().len() >= 5 {
            return attempt.error("Too many HTTP redirects");
        }
        let dest = attempt.url();
        if !matches!(dest.scheme(), "http" | "https") {
            return attempt.error("Blocked redirect to unsupported URI scheme");
        }
        if is_private_or_loopback_host(dest) {
            return attempt.error("Blocked SSRF redirect to private or loopback address");
        }
        attempt.follow()
    })
}

fn public_fetch_client() -> &'static reqwest::Client {
    static CLIENT: OnceLock<reqwest::Client> = OnceLock::new();
    CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .timeout(Duration::from_secs(12))
            .pool_max_idle_per_host(4)
            .dns_resolver(Arc::new(SsrfSafeDnsResolver))
            .redirect(strict_public_redirect_policy())
            .user_agent(concat!("LumaCinema/", env!("CARGO_PKG_VERSION")))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new())
    })
}

pub fn validate_public_fetch_url(url: &str) -> Result<Url, String> {
    let parsed = Url::parse(url.trim()).map_err(|e| format!("无效远程 URL: {e}"))?;
    if !matches!(parsed.scheme(), "http" | "https") {
        return Err(format!(
            "已拦截不支持的协议 '{}'（仅允许 http / https）",
            parsed.scheme()
        ));
    }
    if parsed.host().is_none() || is_private_or_loopback_host(&parsed) {
        return Err("已拦截对本机回环或内网保留地址的 SSRF 请求".into());
    }
    Ok(parsed)
}

pub async fn fetch_text_url(url: &str) -> Result<String, String> {
    let parsed = validate_public_fetch_url(url)?;
    let client = public_fetch_client();
    let resp = client
        .get(parsed)
        .send()
        .await
        .map_err(format_reqwest_error)?;
    if !resp.status().is_success() {
        return Err(format!("HTTP {}", resp.status()));
    }
    let bytes = read_body_bounded(resp, MAX_HTTP_RESPONSE_BYTES).await?;
    String::from_utf8(bytes).map_err(|e| format!("响应 UTF-8 编码错误: {e}"))
}

/// Decodes a raw XMLTV payload (either plain UTF-8 XML or gzip-compressed `.xml.gz`),
/// strictly enforcing `max_uncompressed` bytes to defend against gzip decompression bombs.
pub fn decode_epg_payload_bounded(raw: &[u8], max_uncompressed: usize) -> Result<String, String> {
    let is_gzip = raw.len() >= 2 && raw[0] == 0x1f && raw[1] == 0x8b;
    let decoded_bytes = if is_gzip {
        let mut decoder = GzDecoder::new(raw).take((max_uncompressed as u64).saturating_add(1));
        let mut out = Vec::new();
        decoder
            .read_to_end(&mut out)
            .map_err(|e| format!("EPG gzip 解压失败: {e}"))?;
        if out.len() > max_uncompressed {
            return Err(format!(
                "EPG gzip 解压后体积超过 {} 字节上限",
                max_uncompressed
            ));
        }
        out
    } else {
        if raw.len() > max_uncompressed {
            return Err(format!("EPG XML 体积超过 {} 字节上限", max_uncompressed));
        }
        raw.to_vec()
    };

    String::from_utf8(decoded_bytes).map_err(|e| format!("EPG XML 非 UTF-8 编码: {e}"))
}

/// Fetches an XMLTV EPG feed (`.xml` or `.xml.gz`) using the SSRF-hardened public HTTP client
/// and strict compressed & uncompressed byte limits.
pub async fn fetch_epg_xml(url: &str) -> Result<String, String> {
    let parsed = validate_public_fetch_url(url)?;
    let client = public_fetch_client();
    let resp = client
        .get(parsed)
        .send()
        .await
        .map_err(format_reqwest_error)?;
    if !resp.status().is_success() {
        return Err(format!("HTTP {}", resp.status()));
    }
    let raw = read_body_bounded(resp, MAX_EPG_COMPRESSED_BYTES).await?;
    tokio::task::spawn_blocking(move || {
        decode_epg_payload_bounded(&raw, MAX_EPG_UNCOMPRESSED_BYTES)
    })
    .await
    .map_err(|e| format!("EPG 解码任务异常: {e}"))?
}

/// Parses an XMLTV timestamp such as `20261231170000 +0800`, `20261231170000 -05:00`,
/// `202612311700 +0000`, `20261231170000 Z`, or `20261231170000` into UTC Unix epoch seconds.
pub fn parse_xmltv_timestamp(raw: &str) -> Option<i64> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return None;
    }

    let mut parts = trimmed.split_whitespace();
    let dt_str = parts.next()?;
    let tz_str = parts.next();

    // Handle attached offset without space, e.g. `20261231170000+0800` or `20261231170000Z`
    let (digits, inline_tz) = if tz_str.is_none() {
        if let Some(pos) = dt_str.find(['+', '-', 'Z', 'z']) {
            (&dt_str[..pos], Some(&dt_str[pos..]))
        } else {
            (dt_str, None)
        }
    } else {
        (dt_str, tz_str)
    };

    if !digits.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }

    let (year, month, day, hour, minute, second) = match digits.len() {
        14 => (
            digits[0..4].parse::<i32>().ok()?,
            digits[4..6].parse::<u32>().ok()?,
            digits[6..8].parse::<u32>().ok()?,
            digits[8..10].parse::<u32>().ok()?,
            digits[10..12].parse::<u32>().ok()?,
            digits[12..14].parse::<u32>().ok()?,
        ),
        12 => (
            digits[0..4].parse::<i32>().ok()?,
            digits[4..6].parse::<u32>().ok()?,
            digits[6..8].parse::<u32>().ok()?,
            digits[8..10].parse::<u32>().ok()?,
            digits[10..12].parse::<u32>().ok()?,
            0,
        ),
        10 => (
            digits[0..4].parse::<i32>().ok()?,
            digits[4..6].parse::<u32>().ok()?,
            digits[6..8].parse::<u32>().ok()?,
            digits[8..10].parse::<u32>().ok()?,
            0,
            0,
        ),
        8 => (
            digits[0..4].parse::<i32>().ok()?,
            digits[4..6].parse::<u32>().ok()?,
            digits[6..8].parse::<u32>().ok()?,
            0,
            0,
            0,
        ),
        _ => return None,
    };

    let date = NaiveDate::from_ymd_opt(year, month, day)?;
    let time = NaiveTime::from_hms_opt(hour, minute, second)?;
    let naive = NaiveDateTime::new(date, time);

    let offset_secs = match inline_tz.map(str::trim).filter(|s| !s.is_empty()) {
        None => 0i32,
        Some(tz)
            if tz.eq_ignore_ascii_case("Z")
                || tz.eq_ignore_ascii_case("UTC")
                || tz.eq_ignore_ascii_case("GMT") =>
        {
            0
        }
        Some(tz) => {
            let bytes = tz.as_bytes();
            let sign = match bytes.first().copied()? {
                b'+' => 1i32,
                b'-' => -1i32,
                _ => return None,
            };
            let rest = &tz[1..];
            let (hh_str, mm_str) = if let Some((h, m)) = rest.split_once(':') {
                (h, m)
            } else if rest.len() == 4 {
                (&rest[0..2], &rest[2..4])
            } else if rest.len() == 2 {
                (rest, "00")
            } else {
                return None;
            };
            if hh_str.len() != 2 || mm_str.len() != 2 {
                return None;
            }
            let hh = hh_str.parse::<i32>().ok()?;
            let mm = mm_str.parse::<i32>().ok()?;
            if !(0..=23).contains(&hh) || !(0..=59).contains(&mm) {
                return None;
            }
            sign * (hh * 3600 + mm * 60)
        }
    };

    let offset = FixedOffset::east_opt(offset_secs)?;
    offset
        .from_local_datetime(&naive)
        .single()
        .map(|dt| dt.timestamp())
}

/// Parses XMLTV `<programme>` entries with `roxmltree`, retaining only valid unexpired
/// broadcasts within the rolling 48-hour window `[now_utc, now_utc + 48h)`.
pub fn parse_xmltv_programs(xml: &str, now_utc: i64) -> Result<Vec<EpgProgram>, String> {
    let clean = xml.trim_start_matches('\u{feff}');
    let opts = roxmltree::ParsingOptions {
        allow_dtd: true,
        nodes_limit: 500_000,
    };
    let doc = roxmltree::Document::parse_with_options(clean, opts)
        .map_err(|e| format!("XMLTV XML 解析失败: {e}"))?;

    let window_end = now_utc.saturating_add(EPG_WINDOW_SECS);
    let mut programs = Vec::new();

    for node in doc.descendants() {
        if !node.is_element() || node.tag_name().name() != "programme" {
            continue;
        }
        let Some(channel) = node
            .attribute("channel")
            .map(str::trim)
            .filter(|s| !s.is_empty())
        else {
            continue;
        };
        let Some(start_utc) = node.attribute("start").and_then(parse_xmltv_timestamp) else {
            continue;
        };
        let Some(end_utc) = node.attribute("stop").and_then(parse_xmltv_timestamp) else {
            continue;
        };
        if end_utc <= start_utc {
            continue;
        }
        // Retain only broadcasts not yet ended and starting within the rolling 48h window
        if end_utc <= now_utc || start_utc >= window_end {
            continue;
        }

        let title = node
            .children()
            .filter(|c| c.is_element() && c.tag_name().name() == "title")
            .find_map(|c| c.text().map(str::trim).filter(|t| !t.is_empty()))
            .unwrap_or("");
        if title.is_empty() {
            continue;
        }

        let description = node
            .children()
            .filter(|c| c.is_element() && c.tag_name().name() == "desc")
            .find_map(|c| c.text().map(str::trim).filter(|d| !d.is_empty()))
            .unwrap_or("");

        programs.push(EpgProgram {
            tvg_id: channel.to_string(),
            start_utc,
            end_utc,
            title: title.to_string(),
            description: description.to_string(),
        });

        if programs.len() >= MAX_EPG_PROGRAMS_PER_FEED {
            break;
        }
    }

    Ok(programs)
}

#[cfg(test)]
mod tests {
    use super::*;
    use flate2::Compression;
    use flate2::write::GzEncoder;
    use std::io::Write;

    #[test]
    fn parse_xmltv_timestamp_handles_offsets_and_variants() {
        // 2026-12-31 17:00:00 +0800 => 2026-12-31 09:00:00 UTC
        let ts_plus8 = parse_xmltv_timestamp("20261231170000 +0800").unwrap();
        let ts_utc = parse_xmltv_timestamp("20261231090000 +0000").unwrap();
        assert_eq!(ts_plus8, ts_utc);

        // 2026-12-31 04:00:00 -0500 => 2026-12-31 09:00:00 UTC
        let ts_minus5 = parse_xmltv_timestamp("20261231040000 -0500").unwrap();
        assert_eq!(ts_minus5, ts_utc);

        // Colon offset, Z suffix, inline offset, short HHMM, and implicit UTC
        assert_eq!(
            parse_xmltv_timestamp("20261231143000 +05:30").unwrap(),
            ts_utc
        );
        assert_eq!(parse_xmltv_timestamp("20261231090000 Z").unwrap(), ts_utc);
        assert_eq!(parse_xmltv_timestamp("20261231090000Z").unwrap(), ts_utc);
        assert_eq!(parse_xmltv_timestamp("202612310900 +0000").unwrap(), ts_utc);
        assert_eq!(parse_xmltv_timestamp("20261231090000").unwrap(), ts_utc);

        // Invalid timestamps return None
        assert!(parse_xmltv_timestamp("").is_none());
        assert!(parse_xmltv_timestamp("not-a-timestamp").is_none());
        assert!(parse_xmltv_timestamp("20261331090000 +0000").is_none());
        assert!(parse_xmltv_timestamp("20261231090000 +2500").is_none());
    }

    #[test]
    fn parse_xmltv_programs_filters_48h_window_and_allows_dtd() {
        let now_utc = parse_xmltv_timestamp("20261231100000 +0000").unwrap();
        let xml = r#"<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE tv SYSTEM "xmltv.dtd">
<tv generator-info-name="test">
  <programme start="20261231080000 +0000" stop="20261231093000 +0000" channel="cctv1">
    <title>Expired Morning News</title>
  </programme>
  <programme start="20261231173000 +0800" stop="20261231183000 +0800" channel="cctv1">
    <title>Live Cinema Hour</title>
    <desc>Current broadcast</desc>
  </programme>
  <programme start="20261231103000 +0000" stop="20261231120000 +0000" channel="cctv1">
    <title>Upcoming Documentary</title>
  </programme>
  <programme start="20270103120000 +0000" stop="20270103130000 +0000" channel="cctv1">
    <title>Beyond 48h Window</title>
  </programme>
</tv>"#;

        let programs = parse_xmltv_programs(xml, now_utc).unwrap();
        assert_eq!(programs.len(), 2);
        assert_eq!(programs[0].tvg_id, "cctv1");
        assert_eq!(programs[0].title, "Live Cinema Hour");
        assert_eq!(programs[0].description, "Current broadcast");
        assert_eq!(programs[1].title, "Upcoming Documentary");
    }

    #[test]
    fn decode_epg_payload_supports_gzip_and_blocks_decompression_bombs() {
        let sample_xml = "<tv><programme start=\"20261231100000 +0000\" stop=\"20261231110000 +0000\" channel=\"ch1\"><title>Test</title></programme></tv>";
        let mut encoder = GzEncoder::new(Vec::new(), Compression::default());
        encoder.write_all(sample_xml.as_bytes()).unwrap();
        let gz_bytes = encoder.finish().unwrap();

        let decoded = decode_epg_payload_bounded(&gz_bytes, 4096).unwrap();
        assert_eq!(decoded, sample_xml);

        // Simulate a gzip bomb: highly compressible zeros that expand beyond the cap
        let bomb_payload = vec![b'A'; 64 * 1024];
        let mut bomb_encoder = GzEncoder::new(Vec::new(), Compression::best());
        bomb_encoder.write_all(&bomb_payload).unwrap();
        let bomb_gz = bomb_encoder.finish().unwrap();
        assert!(
            bomb_gz.len() < 1024,
            "Compressed bomb should be tiny, got {} bytes",
            bomb_gz.len()
        );

        let err = decode_epg_payload_bounded(&bomb_gz, 4096)
            .expect_err("Gzip payload exceeding uncompressed cap must be rejected");
        assert!(
            err.contains("上限"),
            "Expected size limit error message, got: {err}"
        );
    }

    #[tokio::test]
    async fn fetch_epg_xml_rejects_ssrf_targets() {
        for blocked in [
            "http://127.0.0.1:8080/epg.xml",
            "http://localhost/epg.xml.gz",
            "http://192.168.1.10/guide.xml",
            "http://10.0.0.5/guide.xml",
            "file:///etc/passwd",
        ] {
            let err = fetch_epg_xml(blocked)
                .await
                .expect_err(&format!("SSRF target must be rejected: {blocked}"));
            assert!(
                err.contains("SSRF") || err.contains("拦截"),
                "Unexpected error for {blocked}: {err}"
            );
        }
    }
}
