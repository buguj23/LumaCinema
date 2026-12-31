//! Backward-compatible VFS facade over `crate::providers` and `crate::media_io`.
//!
//! All existing `vfs::*` entry points (`test_source`, `browse_source`, `auth_headers_for_source`,
//! `fetch_text_url`, `parse_webdav_multistatus`, `should_bypass_proxy`, `validate_public_fetch_url`)
//! remain 100% compatible while delegating to the modular `providers` architecture.

#[allow(unused_imports)]
pub use crate::providers::iptv::{fetch_text_url, validate_public_fetch_url};
#[allow(unused_imports)]
pub use crate::providers::webdav::parse_webdav_multistatus;
#[allow(unused_imports)]
pub use crate::providers::{
    RemoteEntry, StreamHandle, StreamResolveError, auth_headers_for_source, browse_source,
    should_bypass_proxy, test_source,
};

use crate::media_io::http_source::HttpByteSource;
use crate::media_io::stream_proxy::shared_stream_proxy;
use crate::media_io::{
    ConfinementMode, StreamKind, detect_is_audio_stream, detect_is_dash_stream,
    detect_is_hls_stream, filename_hint_from_url, redact_sensitive_headers,
    url_has_credential_query, url_has_embedded_userinfo, validate_http_headers,
};
use std::sync::Arc;
use url::Url;

fn reject_unsafe(reason: &str, message: impl Into<String>) -> StreamResolveError {
    StreamResolveError {
        confinement_mode: ConfinementMode::RejectedUnsafe.as_str().into(),
        confinement_reason: reason.into(),
        message: message.into(),
    }
}

#[allow(clippy::too_many_arguments)]
fn build_direct_http_handle(
    parsed: &Url,
    source_id: i64,
    upstream_headers: Vec<String>,
    stream_kind: StreamKind,
    cache_profile: &str,
    confinement_reason: &str,
    content_type: String,
    total_size: Option<u64>,
    supports_ranges: bool,
    require_proxy: bool,
) -> Result<StreamHandle, StreamResolveError> {
    if require_proxy {
        return Err(reject_unsafe(
            "proxy_required_for_non_range_or_live_stream",
            "该媒体流无法通过本地 Range 代理传输，且调用方要求强制代理隔离",
        ));
    }
    if url_has_credential_query(parsed) {
        return Err(reject_unsafe(
            "direct_url_contains_query_credentials",
            "已拦截包含查询凭据的直连流 URL；请使用受托管的源凭据或支持 Range 代理的端点",
        ));
    }
    let redacted_headers = redact_sensitive_headers(&upstream_headers);
    Ok(StreamHandle {
        source_id,
        play_url: parsed.to_string(),
        http_headers: upstream_headers,
        redacted_headers,
        credentials_redacted: true,
        proxied: false,
        confinement_mode: ConfinementMode::DirectRedactedHeaders.as_str().into(),
        confinement_reason: confinement_reason.into(),
        stream_kind: stream_kind.as_str().into(),
        cache_profile: cache_profile.into(),
        content_type,
        total_size,
        supports_ranges,
        proxy_token: String::new(),
    })
}

fn is_unsafe_probe_error(err: &str) -> bool {
    err.contains("SSRF")
        || err.contains("Blocked redirect")
        || err.contains("非 identity")
        || err.contains("不匹配的字节范围")
        || err.contains("缺少有效 Content-Range")
        || err.contains("拒绝了非空媒体的 Range 探测")
}

/// Resolves a remote media URL into a `StreamHandle` with explicit confinement diagnostics.
///
/// - Seekable `http`/`https` files (WebDAV, Jellyfin, Emby, HTTP) are registered with the
///   ephemeral CSPRNG-token loopback `MediaStreamProxy` backed by `ConcurrentRangeCache`
///   (`confinement_mode = "loopback_range_proxy"`, `http_headers = []`).
/// - Non-Range HTTP, HLS (`.m3u8`), DASH (`.mpd`), and live streams stay direct with explicit
///   `confinement_mode = "direct_redacted_headers"` ONLY when credential-safe (no embedded
///   userinfo, no credential query parameters, no CRLF header injection, and `!require_proxy`).
/// - Unsafe schemes, embedded URL credentials, header smuggling, SSRF/range corruption, or
///   non-proxyable streams under `require_proxy = true` are rejected with
///   `confinement_mode = "rejected_unsafe"`.
#[allow(dead_code)]
pub async fn resolve_playback_stream(
    target_url: &str,
    source_id: i64,
    upstream_headers: Vec<String>,
    prefer_proxy: bool,
    live_hint: bool,
    audio_hint: bool,
) -> Result<StreamHandle, StreamResolveError> {
    resolve_playback_stream_with_policy(
        target_url,
        source_id,
        upstream_headers,
        prefer_proxy,
        live_hint,
        audio_hint,
        false,
    )
    .await
}

pub async fn resolve_playback_stream_with_policy(
    target_url: &str,
    source_id: i64,
    upstream_headers: Vec<String>,
    prefer_proxy: bool,
    live_hint: bool,
    audio_hint: bool,
    require_proxy: bool,
) -> Result<StreamHandle, StreamResolveError> {
    let trimmed = target_url.trim();
    if trimmed.is_empty() {
        return Err(reject_unsafe("empty_url", "缺少目标媒体 URL"));
    }
    if trimmed.contains('\r') || trimmed.contains('\n') || trimmed.contains('\0') {
        return Err(reject_unsafe(
            "control_chars_in_url",
            "媒体 URL 包含非法控制字符",
        ));
    }

    let clean_headers = validate_http_headers(&upstream_headers)
        .map_err(|msg| reject_unsafe("unsafe_http_header", msg))?;

    let parsed = match Url::parse(trimmed) {
        Ok(u) if matches!(u.scheme(), "http" | "https") => u,
        Ok(u) if u.scheme() == "file" => {
            if url_has_embedded_userinfo(&u) {
                return Err(reject_unsafe(
                    "url_contains_userinfo_credentials",
                    "媒体 URL 不允许内嵌凭据",
                ));
            }
            return Ok(StreamHandle {
                source_id,
                play_url: trimmed.to_string(),
                http_headers: Vec::new(),
                redacted_headers: Vec::new(),
                credentials_redacted: true,
                proxied: false,
                confinement_mode: ConfinementMode::DirectRedactedHeaders.as_str().into(),
                confinement_reason: "local_file_direct".into(),
                stream_kind: StreamKind::Local.as_str().into(),
                cache_profile: "direct".into(),
                content_type: String::new(),
                total_size: None,
                supports_ranges: false,
                proxy_token: String::new(),
            });
        }
        Ok(u) => {
            return Err(reject_unsafe(
                "unsupported_uri_scheme",
                format!("已拦截不支持的媒体 URI 协议 '{}'", u.scheme()),
            ));
        }
        Err(_) => {
            if trimmed.contains("://") {
                return Err(reject_unsafe("malformed_url", "无效的媒体 URL"));
            }
            return Ok(StreamHandle {
                source_id,
                play_url: trimmed.to_string(),
                http_headers: Vec::new(),
                redacted_headers: Vec::new(),
                credentials_redacted: true,
                proxied: false,
                confinement_mode: ConfinementMode::DirectRedactedHeaders.as_str().into(),
                confinement_reason: "local_path_direct".into(),
                stream_kind: StreamKind::Local.as_str().into(),
                cache_profile: "direct".into(),
                content_type: String::new(),
                total_size: None,
                supports_ranges: false,
                proxy_token: String::new(),
            });
        }
    };

    if url_has_embedded_userinfo(&parsed) {
        return Err(reject_unsafe(
            "url_contains_userinfo_credentials",
            "已拦截包含内嵌用户名或密码的 HTTP URL；请使用受托管的源凭据",
        ));
    }

    let is_hls = detect_is_hls_stream(trimmed, "");
    let is_dash = detect_is_dash_stream(trimmed, "");
    if !prefer_proxy || live_hint || is_hls || is_dash {
        let (stream_kind, cache_profile, reason) = if is_hls {
            (StreamKind::Hls, "direct-live", "hls_manifest_direct")
        } else if is_dash {
            (StreamKind::Dash, "direct-live", "dash_manifest_direct")
        } else if live_hint {
            (StreamKind::Live, "direct-live", "live_stream_direct")
        } else {
            (StreamKind::HttpNonRange, "direct", "proxy_disabled_direct")
        };
        return build_direct_http_handle(
            &parsed,
            source_id,
            clean_headers,
            stream_kind,
            cache_profile,
            reason,
            String::new(),
            None,
            false,
            require_proxy,
        );
    }

    let force_audio = audio_hint || detect_is_audio_stream(trimmed, "");
    let http_src = Arc::new(HttpByteSource::new(
        parsed.to_string(),
        &clean_headers,
        force_audio,
    ));

    // Probe upstream metadata via HttpByteSource; reject SSRF / corrupt Range responses loudly,
    // and degrade clean non-Range or unreachable endpoints to direct_redacted_headers only when safe.
    let meta = match crate::media_io::MediaByteSource::metadata(http_src.as_ref()).await {
        Ok(m) => m,
        Err(err) => {
            if is_unsafe_probe_error(&err) {
                return Err(reject_unsafe(
                    "upstream_safety_or_range_validation_failed",
                    err,
                ));
            }
            return build_direct_http_handle(
                &parsed,
                source_id,
                clean_headers,
                StreamKind::HttpNonRange,
                "direct-fallback",
                "probe_fallback_direct",
                String::new(),
                None,
                false,
                require_proxy,
            );
        }
    };

    if meta.is_live || !meta.supports_ranges || meta.total_size.is_none() {
        let (stream_kind, cache_profile, reason) =
            if detect_is_hls_stream(trimmed, &meta.content_type) {
                (StreamKind::Hls, "direct-live", "hls_manifest_direct")
            } else if detect_is_dash_stream(trimmed, &meta.content_type) {
                (StreamKind::Dash, "direct-live", "dash_manifest_direct")
            } else if meta.is_live {
                (StreamKind::Live, "direct-live", "live_stream_direct")
            } else {
                (
                    StreamKind::HttpNonRange,
                    "direct-nonrange",
                    "non_range_upstream_direct",
                )
            };
        return build_direct_http_handle(
            &parsed,
            source_id,
            clean_headers,
            stream_kind,
            cache_profile,
            reason,
            meta.content_type,
            meta.total_size,
            meta.supports_ranges,
            require_proxy,
        );
    }

    let proxy = shared_stream_proxy()
        .await
        .map_err(|msg| reject_unsafe("proxy_startup_failed", msg))?;
    let hint = filename_hint_from_url(trimmed);
    let reg = proxy
        .register_source(http_src, None, hint.as_deref())
        .await
        .map_err(|msg| reject_unsafe("proxy_admission_failed", msg))?;

    Ok(StreamHandle {
        source_id,
        play_url: reg.url,
        // Upstream auth headers NEVER leave luma-hub when proxied!
        http_headers: Vec::new(),
        redacted_headers: Vec::new(),
        credentials_redacted: true,
        proxied: true,
        confinement_mode: ConfinementMode::LoopbackRangeProxy.as_str().into(),
        confinement_reason: if reg.cache_profile == "audio-ram-preload" {
            "audio_ram_preload_proxied".into()
        } else {
            "seekable_http_range_proxied".into()
        },
        stream_kind: StreamKind::HttpRange.as_str().into(),
        cache_profile: reg.cache_profile,
        content_type: reg.metadata.content_type,
        total_size: reg.metadata.total_size,
        supports_ranges: reg.metadata.supports_ranges,
        proxy_token: reg.token,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::db::RemoteSource;
    use crate::providers::jellyfin_emby::jellyfin_auth_header_value;
    use crate::providers::{is_private_or_loopback_host, validate_public_resolved_addrs};
    use std::net::SocketAddr;

    #[test]
    fn webdav_utf8_no_panic_after_short_response_tag() {
        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
<multistatus xmlns="DAV:"><response><href>/dav/</href><propstat><prop><resourcetype><collection/></resourcetype></prop></propstat></response><!--中文注释--><response><href>/dav/%E4%B8%AD%E6%96%87%E7%94%B5%E5%BD%B1.mkv</href><propstat><prop><getcontentlength>12345</getcontentlength></prop></propstat></response></multistatus>"#;
        let res =
            parse_webdav_multistatus(xml, "http://127.0.0.1:5244/dav", "", "alice", "s3cr3t", 42)
                .unwrap();
        assert_eq!(res.len(), 1);
        assert_eq!(res[0].name, "中文电影.mkv");
        assert_eq!(res[0].size_bytes, 12345);
        assert_eq!(res[0].source_id, 42);
        assert!(
            !res[0].play_url.contains("s3cr3t"),
            "Credentials leaked into play_url!"
        );
        assert!(
            !res[0].play_url.contains("alice"),
            "Username leaked into play_url!"
        );
        assert_eq!(res[0].http_headers.len(), 1);
        assert!(res[0].http_headers[0].starts_with("Authorization: Basic "));
    }

    #[test]
    fn webdav_absolute_href_entities_and_lp1_namespace() {
        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
<D:multistatus xmlns:D="DAV:" xmlns:lp1="DAV:" xmlns:ns0="DAV:">
  <D:response>
    <D:href>http://127.0.0.1:8080/abs/</D:href>
    <D:propstat><D:prop><lp1:resourcetype><ns0:collection/></lp1:resourcetype></D:prop></D:propstat>
  </D:response>
  <D:response>
    <D:href>http://127.0.0.1:8080/abs/Movie%20&amp;%202.mkv</D:href>
    <D:propstat><D:prop><lp1:getcontentlength>999999</lp1:getcontentlength><lp1:resourcetype/></D:prop></D:propstat>
  </D:response>
</D:multistatus>"#;
        let res =
            parse_webdav_multistatus(xml, "http://127.0.0.1:8080/abs", "", "u", "p", 7).unwrap();
        assert_eq!(res.len(), 1);
        assert_eq!(res[0].name, "Movie & 2.mkv");
        assert_eq!(res[0].size_bytes, 999999);
        assert_eq!(
            res[0].play_url,
            "http://127.0.0.1:8080/abs/Movie%20%26%202.mkv"
        );
        assert_eq!(res[0].http_headers.len(), 1);
    }

    #[test]
    fn webdav_blocks_cross_origin_auth_leak_and_prefix_collision() {
        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
<D:multistatus xmlns:D="DAV:">
  <D:response>
    <D:href>http://attacker.evil:9999/steal.mkv</D:href>
    <D:propstat><D:prop><D:getcontentlength>100</D:getcontentlength></D:prop></D:propstat>
  </D:response>
  <D:response>
    <D:href>/dav2/sub/film.mkv</D:href>
    <D:propstat><D:prop><D:getcontentlength>200</D:getcontentlength></D:prop></D:propstat>
  </D:response>
</D:multistatus>"#;
        let res = parse_webdav_multistatus(
            xml,
            "http://127.0.0.1:5244/dav",
            "",
            "alice",
            "SuperSecret123",
            9,
        )
        .unwrap();
        let evil = res
            .iter()
            .find(|e| e.name == "steal.mkv")
            .expect("steal.mkv present");
        assert!(
            evil.http_headers.is_empty(),
            "Cross-origin href MUST NOT receive Authorization headers! Got {:?}",
            evil.http_headers
        );
        assert_eq!(evil.source_id, 0);

        let dav2 = res
            .iter()
            .find(|e| e.name == "film.mkv")
            .expect("film.mkv present");
        assert_eq!(
            dav2.path, "dav2/sub/film.mkv",
            "Prefix /dav must NOT strip /dav2 into 2/sub/film.mkv!"
        );
    }

    #[test]
    fn webdav_rewrites_reverse_proxy_internal_origin_safely() {
        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
<D:multistatus xmlns:D="DAV:">
  <D:response>
    <D:href>http://127.0.0.1:8080/dav/Movies/Dune.mkv</D:href>
    <D:propstat><D:prop><D:getcontentlength>500</D:getcontentlength></D:prop></D:propstat>
  </D:response>
</D:multistatus>"#;
        let res =
            parse_webdav_multistatus(xml, "https://nas.example.com/dav", "", "alice", "pw", 3)
                .unwrap();
        assert_eq!(res.len(), 1);
        assert_eq!(
            res[0].play_url,
            "https://nas.example.com/dav/Movies/Dune.mkv"
        );
        assert_eq!(res[0].http_headers.len(), 1);
        assert_eq!(res[0].source_id, 3);

        let lan_res =
            parse_webdav_multistatus(xml, "http://192.168.1.10:8081/dav", "", "alice", "pw", 4)
                .unwrap();
        assert_eq!(lan_res.len(), 1);
        assert_eq!(
            lan_res[0].play_url,
            "http://192.168.1.10:8081/dav/Movies/Dune.mkv"
        );
        assert_eq!(lan_res[0].http_headers.len(), 1);
        assert_eq!(lan_res[0].source_id, 4);
    }

    #[test]
    fn vfs_security_hardening_headers_ssrf_and_propstat() {
        let hdr = jellyfin_auth_header_value("tok\"\r\nX-Injected: 1");
        assert!(!hdr.contains('\r') && !hdr.contains('\n'));
        assert!(hdr.contains("Token=\"tokX-Injected: 1\""));

        let src = RemoteSource {
            id: 1,
            name: "NAS".into(),
            protocol: "webdav".into(),
            url: "https://nas.example.com/dav".into(),
            username: "u".into(),
            secret: "p".into(),
            has_secret: true,
            secret_storage: "keyring".into(),
            online: true,
            last_error: String::new(),
        };
        assert_eq!(
            auth_headers_for_source(&src, "https://nas.example.com/dav/Movie.mkv").len(),
            1
        );
        assert!(auth_headers_for_source(&src, "https://nas.example.com/dav2/Other.mkv").is_empty());
        assert!(
            auth_headers_for_source(&src, "https://nas.example.com/dav/../admin/secret.mkv")
                .is_empty()
        );

        for addr in [
            "http://100.64.0.1/x",
            "http://0.0.0.0/x",
            "http://[fd12::1]/x",
            "http://[fe80::1]/x",
            "http://[::ffff:127.0.0.1]/x",
        ] {
            assert!(
                is_private_or_loopback_host(&Url::parse(addr).unwrap()),
                "Expected restricted host for {addr}"
            );
        }
        assert!(!is_private_or_loopback_host(
            &Url::parse("https://8.8.8.8/x").unwrap()
        ));

        let xml = r#"<?xml version="1.0" encoding="utf-8"?>
<D:multistatus xmlns:D="DAV:">
  <D:response>
    <D:href>file:///etc/passwd</D:href>
    <D:propstat><D:prop><D:getcontentlength>10</D:getcontentlength></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>
  </D:response>
  <D:response>
    <D:href>/dav/missing.mkv</D:href>
    <D:propstat><D:prop><D:getcontentlength>10</D:getcontentlength></D:prop><D:status>HTTP/1.1 404 Not Found</D:status></D:propstat>
  </D:response>
  <D:response>
    <D:href>/dav/good.mkv</D:href>
    <D:propstat><D:prop><D:getcontentlength>777</D:getcontentlength></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>
  </D:response>
</D:multistatus>"#;
        let res =
            parse_webdav_multistatus(xml, "https://nas.example.com/dav", "", "u", "p", 1).unwrap();
        assert_eq!(res.len(), 1);
        assert_eq!(res[0].name, "good.mkv");
        assert_eq!(res[0].size_bytes, 777);
    }

    #[tokio::test]
    async fn fetch_text_url_blocks_loopback_ssrf_and_dns_rebinding() {
        use std::sync::atomic::{AtomicUsize, Ordering};
        use tokio::io::AsyncWriteExt;

        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let hits = Arc::new(AtomicUsize::new(0));
        let hits_c = hits.clone();
        let srv = tokio::spawn(async move {
            if let Ok((mut s, _)) = listener.accept().await {
                hits_c.fetch_add(1, Ordering::SeqCst);
                let _ = s
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 7\r\n\r\n#EXTM3U")
                    .await;
            }
        });

        let trap_url = format!("http://127.0.0.1:{}/internal.m3u", addr.port());
        let err = fetch_text_url(&trap_url)
            .await
            .expect_err("Loopback SSRF MUST be blocked before connecting!");
        assert!(
            err.contains("SSRF") || err.contains("拦截"),
            "Unexpected err: {err}"
        );
        assert_eq!(
            hits.load(Ordering::SeqCst),
            0,
            "Trap loopback server MUST NOT receive any TCP connection!"
        );
        srv.abort();

        for blocked in [
            "http://localhost/playlist.m3u",
            "http://sub.localhost/playlist.m3u",
            "http://nas.local/playlist.m3u",
            "http://127.1/playlist.m3u",
            "http://[::1]/playlist.m3u",
            "http://169.254.169.254/latest/meta-data/",
            "http://10.0.0.1/m3u",
            "http://172.16.5.4/m3u",
            "http://192.168.1.1/m3u",
            "http://100.64.0.1/m3u",
            "http://[fc00::1]/m3u",
            "http://[fd12:3456::1]/m3u",
            "http://[fe80::1]/m3u",
            "http://[::ffff:127.0.0.1]/m3u",
            "http://[::ffff:10.0.0.1]/m3u",
            "http://[64:ff9b::127.0.0.1]/m3u",
            "http://[64:ff9b::169.254.169.254]/m3u",
            "http://[64:ff9b:1::1]/m3u",
            "http://0.0.0.0/m3u",
            "file:///etc/passwd",
            "gopher://127.0.0.1:6379/_INFO",
        ] {
            assert!(
                validate_public_fetch_url(blocked).is_err(),
                "Expected SSRF rejection for {blocked}"
            );
        }

        assert!(validate_public_fetch_url("https://93.184.216.34/playlist.m3u").is_ok());

        assert!(
            validate_public_resolved_addrs(
                "127.0.0.1.nip.io",
                &[SocketAddr::from(([127, 0, 0, 1], 0))]
            )
            .is_err()
        );
        assert!(
            validate_public_resolved_addrs(
                "rebind.attacker.test",
                &[
                    SocketAddr::from(([93, 184, 216, 34], 0)),
                    SocketAddr::from(([127, 0, 0, 1], 0))
                ]
            )
            .is_err()
        );
        assert!(
            validate_public_resolved_addrs(
                "cgnat.attacker.test",
                &[SocketAddr::from(([100, 64, 1, 2], 0))]
            )
            .is_err()
        );
        assert!(
            validate_public_resolved_addrs(
                "ula.attacker.test",
                &["[fd00::42]:0".parse::<SocketAddr>().unwrap()]
            )
            .is_err()
        );
        assert!(
            validate_public_resolved_addrs(
                "v4mapped.attacker.test",
                &["[::ffff:192.168.1.5]:0".parse::<SocketAddr>().unwrap()]
            )
            .is_err()
        );
        assert!(
            validate_public_resolved_addrs(
                "public.example.com",
                &[SocketAddr::from(([93, 184, 216, 34], 0))]
            )
            .is_ok()
        );
    }

    #[tokio::test]
    async fn lnx_06_lan_urls_bypass_proxy_and_connect_directly() {
        for lan in [
            "http://192.168.123.46:5005/webdav/",
            "http://10.0.0.5:8096/",
            "http://172.16.4.2:5244/dav",
            "http://127.0.0.1:8080/dav",
            "http://169.254.1.10/dav",
            "http://100.64.0.2:8096/",
            "http://[::1]:5244/dav",
            "http://[fd00::42]:8096/",
            "http://localhost:5244/dav",
            "http://nas.local:5005/webdav",
            "http://jellyfin.lan:8096/",
            "http://mynas:5005/webdav",
        ] {
            let u = Url::parse(lan).unwrap();
            assert!(
                should_bypass_proxy(&u),
                "LNX-06: LAN URL must bypass system proxy: {lan}"
            );
        }
        for public in [
            "https://webdav.example.com/dav",
            "https://93.184.216.34:8443/dav",
            "https://media.cloud-provider.org/jellyfin",
        ] {
            let u = Url::parse(public).unwrap();
            assert!(
                !should_bypass_proxy(&u),
                "LNX-06: Public URL should respect system proxy: {public}"
            );
        }

        use tokio::io::{AsyncReadExt, AsyncWriteExt};
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let srv = tokio::spawn(async move {
            if let Ok((mut sock, _)) = listener.accept().await {
                let mut buf = [0u8; 2048];
                let n = sock.read(&mut buf).await.unwrap_or(0);
                let req = String::from_utf8_lossy(&buf[..n]).to_string();
                let resp =
                    "HTTP/1.1 207 Multi-Status\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                let _ = sock.write_all(resp.as_bytes()).await;
                return req;
            }
            String::new()
        });

        let src = RemoteSource {
            id: 7,
            name: "LAN NAS".into(),
            protocol: "webdav".into(),
            url: format!("http://{addr}/webdav"),
            username: "nasuser".into(),
            secret: "LanSecretPass999".into(),
            has_secret: true,
            secret_storage: "memory".into(),
            online: false,
            last_error: String::new(),
        };
        let res = test_source(&src).await;
        assert!(
            res.is_ok(),
            "Direct LAN WebDAV probe should bypass any env HTTP_PROXY: {res:?}"
        );
        let raw_req = srv.await.unwrap();
        assert!(
            raw_req.starts_with("PROPFIND /webdav/ HTTP/"),
            "Expected origin-form direct PROPFIND request, got: {raw_req}"
        );
    }

    #[tokio::test]
    async fn non_range_hls_dash_confinement_modes_and_credential_redaction() {
        use tokio::io::{AsyncReadExt, AsyncWriteExt};

        // Mock server serving a non-Range HTTP file (ignores Range, returns 200 OK without Accept-Ranges)
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let srv = tokio::spawn(async move {
            loop {
                let Ok((mut s, _)) = listener.accept().await else {
                    break;
                };
                tokio::spawn(async move {
                    let mut buf = [0u8; 2048];
                    let n = s.read(&mut buf).await.unwrap_or(0);
                    if n == 0 {
                        return;
                    }
                    let req = String::from_utf8_lossy(&buf[..n]);
                    let first = req.lines().next().unwrap_or("");
                    let method = first.split_whitespace().next().unwrap_or("GET");
                    let path = first.split_whitespace().nth(1).unwrap_or("/");
                    if path.contains("corrupt-encoding") {
                        let _ = s
                            .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 1024\r\nAccept-Ranges: bytes\r\nContent-Encoding: gzip\r\nConnection: close\r\n\r\n")
                            .await;
                        return;
                    }
                    if method == "HEAD" {
                        let _ = s
                            .write_all(b"HTTP/1.1 200 OK\r\nContent-Type: video/mp4\r\nContent-Length: 1024\r\nConnection: close\r\n\r\n")
                            .await;
                    } else {
                        // Ignore Range and answer 200 OK (non-Range server)
                        let body = vec![7u8; 1024];
                        let _ = s
                            .write_all(b"HTTP/1.1 200 OK\r\nContent-Type: video/mp4\r\nContent-Length: 1024\r\nConnection: close\r\n\r\n")
                            .await;
                        let _ = s.write_all(&body).await;
                    }
                });
            }
        });

        let auth = vec![
            "Authorization: Basic c2VjcmV0OnBhc3M=".to_string(),
            "User-Agent: LumaTest".to_string(),
        ];

        // 1. Non-Range HTTP -> direct_redacted_headers + redacted diagnostic headers
        let non_range = resolve_playback_stream_with_policy(
            &format!("http://127.0.0.1:{port}/nonrange.mp4"),
            1,
            auth.clone(),
            true,
            false,
            false,
            false,
        )
        .await
        .unwrap();
        assert!(!non_range.proxied);
        assert_eq!(non_range.confinement_mode, "direct_redacted_headers");
        assert_eq!(non_range.stream_kind, "http-non-range");
        assert_eq!(non_range.cache_profile, "direct-nonrange");
        assert!(non_range.credentials_redacted);
        assert_eq!(
            non_range.redacted_headers,
            vec!["Authorization: <redacted>", "User-Agent: LumaTest"]
        );

        // 2. HLS (.m3u8) & DASH (.mpd) -> direct_redacted_headers with explicit streamKind
        let hls = resolve_playback_stream_with_policy(
            &format!("http://127.0.0.1:{port}/live/master.m3u8"),
            1,
            auth.clone(),
            true,
            false,
            false,
            false,
        )
        .await
        .unwrap();
        assert_eq!(hls.confinement_mode, "direct_redacted_headers");
        assert_eq!(hls.stream_kind, "hls");
        assert_eq!(hls.cache_profile, "direct-live");
        assert!(hls.redacted_headers[0].contains("<redacted>"));

        let dash = resolve_playback_stream_with_policy(
            &format!("http://127.0.0.1:{port}/live/manifest.mpd"),
            1,
            auth.clone(),
            true,
            false,
            false,
            false,
        )
        .await
        .unwrap();
        assert_eq!(dash.confinement_mode, "direct_redacted_headers");
        assert_eq!(dash.stream_kind, "dash");
        assert_eq!(dash.cache_profile, "direct-live");

        // 3. Unsafe cases -> rejected_unsafe with ZERO credential leakage in errors
        for unsafe_url in [
            format!("http://alice:TopSecretPass@127.0.0.1:{port}/live.m3u8"),
            format!("http://127.0.0.1:{port}/live/master.m3u8?api_key=TopSecretKey99"),
            format!("http://127.0.0.1:{port}/live/manifest.mpd?token=TopSecretTok88"),
            format!("http://127.0.0.1:{port}/nonrange.mp4?password=TopSecretPwd77"),
            "gopher://127.0.0.1:6379/_INFO".to_string(),
            "javascript:alert(1)".to_string(),
            format!("http://127.0.0.1:{port}/corrupt-encoding.mkv"),
        ] {
            let err = resolve_playback_stream_with_policy(
                &unsafe_url,
                1,
                auth.clone(),
                true,
                false,
                false,
                false,
            )
            .await
            .expect_err(&format!("Expected rejected_unsafe for {unsafe_url}"));
            assert_eq!(err.confinement_mode, "rejected_unsafe");
            assert!(
                !err.message.contains("TopSecret")
                    && !err.message.contains("api_key")
                    && !err.message.contains("c2VjcmV0"),
                "Credential leaked in rejection message: {}",
                err.message
            );
        }

        // 4. CRLF header injection -> rejected_unsafe
        let crlf_err = resolve_playback_stream_with_policy(
            &format!("http://127.0.0.1:{port}/live/master.m3u8"),
            1,
            vec!["Authorization: Basic abc\r\nX-Injected: evil".into()],
            true,
            false,
            false,
            false,
        )
        .await
        .unwrap_err();
        assert_eq!(crlf_err.confinement_mode, "rejected_unsafe");

        // 5. require_proxy=true on HLS / non-Range -> rejected_unsafe (no silent downgrade)
        let req_proxy_err = resolve_playback_stream_with_policy(
            &format!("http://127.0.0.1:{port}/live/master.m3u8"),
            1,
            auth,
            true,
            false,
            false,
            true,
        )
        .await
        .unwrap_err();
        assert_eq!(req_proxy_err.confinement_mode, "rejected_unsafe");

        // 6. Connect-time SsrfSafeDnsResolver errors must be classified as unsafe (never direct-fallback)
        assert!(is_unsafe_probe_error(
            "远程媒体安全校验失败: 已拦截 SSRF / DNS 重绑定：主机 'rebind-canary.example' 解析到了受限地址 127.0.0.1"
        ));
        assert!(is_unsafe_probe_error(
            "远程媒体安全校验失败: Blocked SSRF local hostname: localhost"
        ));
        assert!(is_unsafe_probe_error(
            "远程媒体安全校验失败: Blocked SSRF restricted IP: 64:ff9b::7f00:1"
        ));

        srv.abort();
    }

    #[tokio::test]
    async fn provider_reqwest_errors_never_leak_url_or_query_credentials() {
        // TCP listener that immediately closes the connection to force a reqwest transport error
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let srv = tokio::spawn(async move {
            for _ in 0..4 {
                if let Ok((sock, _)) = listener.accept().await {
                    drop(sock);
                }
            }
        });

        let secret_url = format!("http://{addr}/media?api_key=ProviderSecret999&token=Tok888");
        for protocol in ["http", "webdav", "jellyfin"] {
            let src = RemoteSource {
                id: 99,
                name: "Secret Test".into(),
                protocol: protocol.into(),
                url: secret_url.clone(),
                username: "alice".into(),
                secret: "SuperPass123".into(),
                has_secret: true,
                secret_storage: "memory".into(),
                online: false,
                last_error: String::new(),
            };
            let err = test_source(&src).await.unwrap_err();
            assert!(
                !err.contains("ProviderSecret999")
                    && !err.contains("Tok888")
                    && !err.contains("api_key")
                    && !err.contains("SuperPass123"),
                "{protocol} provider error leaked credentials: {err}"
            );
        }
        srv.abort();
    }
}
