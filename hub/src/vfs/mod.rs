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
    RemoteEntry, StreamHandle, auth_headers_for_source, browse_source, should_bypass_proxy,
    test_source,
};

use crate::media_io::http_source::HttpByteSource;
use crate::media_io::stream_proxy::shared_stream_proxy;
use crate::media_io::{detect_is_audio_stream, detect_is_live_stream, filename_hint_from_url};
use std::sync::Arc;
use url::Url;

/// Resolves a remote media URL into a `StreamHandle`.
///
/// - Seekable `http`/`https` files (WebDAV, Jellyfin, Emby, HTTP) are registered with the
///   ephemeral CSPRNG-token loopback `MediaStreamProxy` backed by `ConcurrentRangeCache`,
///   keeping upstream credentials strictly inside `luma-hub` (`http_headers: []`).
/// - Live streams / HLS / DASH manifests, non-Range servers, or explicit `prefer_proxy=false`
///   bypass cleanly to direct playback so ABR streaming stays native in `libmpv`/FFmpeg.
pub async fn resolve_playback_stream(
    target_url: &str,
    source_id: i64,
    upstream_headers: Vec<String>,
    prefer_proxy: bool,
    live_hint: bool,
    audio_hint: bool,
) -> Result<StreamHandle, String> {
    let trimmed = target_url.trim();
    if trimmed.is_empty() {
        return Err("缺少目标媒体 URL".into());
    }

    let parsed = match Url::parse(trimmed) {
        Ok(u) if matches!(u.scheme(), "http" | "https") => u,
        _ => {
            return Ok(StreamHandle {
                source_id,
                play_url: trimmed.to_string(),
                http_headers: Vec::new(),
                proxied: false,
                cache_profile: "direct".into(),
                content_type: String::new(),
                total_size: None,
                supports_ranges: false,
                proxy_token: String::new(),
            });
        }
    };

    if !prefer_proxy || live_hint || detect_is_live_stream(trimmed, "") {
        return Ok(StreamHandle {
            source_id,
            play_url: parsed.to_string(),
            http_headers: upstream_headers,
            proxied: false,
            cache_profile: if live_hint || detect_is_live_stream(trimmed, "") {
                "direct-live".into()
            } else {
                "direct".into()
            },
            content_type: String::new(),
            total_size: None,
            supports_ranges: false,
            proxy_token: String::new(),
        });
    }

    let force_audio = audio_hint || detect_is_audio_stream(trimmed, "");
    let http_src = Arc::new(HttpByteSource::new(
        parsed.to_string(),
        &upstream_headers,
        force_audio,
    ));

    // Probe upstream metadata via HttpByteSource; if upstream is live or lacks Range support,
    // degrade gracefully to direct URL + headers instead of failing playback!
    let meta = match crate::media_io::MediaByteSource::metadata(http_src.as_ref()).await {
        Ok(m) => m,
        Err(_) => {
            return Ok(StreamHandle {
                source_id,
                play_url: parsed.to_string(),
                http_headers: upstream_headers,
                proxied: false,
                cache_profile: "direct-fallback".into(),
                content_type: String::new(),
                total_size: None,
                supports_ranges: false,
                proxy_token: String::new(),
            });
        }
    };

    if meta.is_live || !meta.supports_ranges || meta.total_size.is_none() {
        return Ok(StreamHandle {
            source_id,
            play_url: parsed.to_string(),
            http_headers: upstream_headers,
            proxied: false,
            cache_profile: if meta.is_live {
                "direct-live".into()
            } else {
                "direct-nonrange".into()
            },
            content_type: meta.content_type,
            total_size: meta.total_size,
            supports_ranges: meta.supports_ranges,
            proxy_token: String::new(),
        });
    }

    let proxy = shared_stream_proxy().await?;
    let hint = filename_hint_from_url(trimmed);
    let reg = proxy
        .register_source(http_src, None, hint.as_deref())
        .await?;

    Ok(StreamHandle {
        source_id,
        play_url: reg.url,
        // Upstream auth headers NEVER leave luma-hub when proxied!
        http_headers: Vec::new(),
        proxied: true,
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
    use crate::providers::iptv::validate_public_resolved_addrs;
    use crate::providers::is_private_or_loopback_host;
    use crate::providers::jellyfin_emby::jellyfin_auth_header_value;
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
}
