use super::*;
use std::sync::atomic::AtomicBool;

#[tokio::test]
async fn configuration_profiles_are_validated_atomic_and_persistent() {
    let db_path = std::env::temp_dir().join(format!("luma_config_api_{}.db", std::process::id()));
    let _ = std::fs::remove_file(&db_path);
    let db = LibraryDb::open(&db_path).unwrap();
    let directory = std::env::temp_dir();
    let schema = dispatch_rpc_value(
        json!({ "id": 1, "method": "settings.schema" }),
        &db,
        &directory,
    )
    .await;
    assert_eq!(schema["result"]["schemaVersion"], 1);
    assert!(schema["result"]["settings"].as_array().unwrap().len() >= 20);
    let applied = dispatch_rpc_value(
        json!({ "id": 2, "method": "settings.apply_profile",
        "params": { "schemaVersion": 1, "profile": "battery" } }),
        &db,
        &directory,
    )
    .await;
    assert_eq!(applied["result"]["ok"], true);
    assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("32"));
    assert_eq!(db.get_setting("interpolationMode").as_deref(), Some("off"));
    let invalid = dispatch_rpc_value(json!({ "id": 3, "method": "settings.apply",
        "params": { "schemaVersion": 1, "values": { "localCacheMB": 64, "remoteCacheMB": 100000, "enhanceEnabled": true } } }),
        &db, &directory).await;
    assert_eq!(invalid["result"]["ok"], false);
    assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("32"));
    assert_ne!(db.get_setting("enhanceEnabled").as_deref(), Some("1"));
    let valid = dispatch_rpc_value(json!({ "id": 4, "method": "settings.apply",
        "params": { "schemaVersion": 1, "values": { "localCacheMB": 64, "enhanceEnabled": true } } }),
        &db, &directory).await;
    assert_eq!(valid["result"]["ok"], true);
    assert_eq!(db.get_setting("enhanceEnabled").as_deref(), Some("1"));
    drop(db);
    let reopened = LibraryDb::open(&db_path).unwrap();
    assert_eq!(reopened.get_setting("localCacheMB").as_deref(), Some("64"));
    assert_eq!(reopened.get_setting("enhanceEnabled").as_deref(), Some("1"));
    drop(reopened);
    let _ = std::fs::remove_file(&db_path);
}

#[tokio::test]
async fn api_dispatch_handles_settings_types_rating_clamp_and_m3u_import() {
    let db_path = std::env::temp_dir().join(format!("luma_api_test_{}.db", std::process::id()));
    let _ = std::fs::remove_file(&db_path);
    let db = LibraryDb::open(&db_path).unwrap();
    let td = std::env::temp_dir().join(format!("luma_api_thumbs_{}", std::process::id()));

    // 1. settings.set with boolean value flips enhanceEnabled cleanly
    let resp = dispatch_rpc(
        r#"{"jsonrpc":"2.0","id":1,"method":"settings.set","params":{"key":"enhanceEnabled","value":true}}"#,
        &db,
        &td
    )
    .await;
    assert_eq!(resp["result"]["ok"], true);
    assert_eq!(db.get_setting("enhanceEnabled").as_deref(), Some("1"));

    // 2. tickets.create clamps huge i64 rating safely before i32 cast
    let tresp = dispatch_rpc(
        r#"{"jsonrpc":"2.0","id":2,"method":"tickets.create","params":{"path":"/media/a.mkv","title":"A","rating":999999999999}}"#,
        &db,
        &td
    )
    .await;
    assert_eq!(tresp["result"]["ok"], true);
    assert_eq!(tresp["result"]["ticket"]["rating"], 5);

    // 3. iptv.import decodes percent-encoded file:// path
    let m3u_file = std::env::temp_dir().join(format!("luma%20test_{}.m3u", std::process::id()));
    let decoded_file = std::env::temp_dir().join(format!("luma test_{}.m3u", std::process::id()));
    std::fs::write(
        &decoded_file,
        "#EXTM3U\n#EXTINF:-1 group-title=\"News\",CCTV-1\nhttp://example.com/live/1.m3u8\n",
    )
    .unwrap();
    let file_url = format!("file://{}", m3u_file.to_string_lossy());
    let ireq = json!({
        "jsonrpc": "2.0",
        "id": 3,
        "method": "iptv.import",
        "params": { "source": file_url }
    });
    let iresp = dispatch_rpc(&ireq.to_string(), &db, &td).await;
    assert_eq!(iresp["result"]["ok"], true);
    assert_eq!(iresp["result"]["imported"], 1);

    let _ = std::fs::remove_file(&decoded_file);
    drop(db);
    let _ = std::fs::remove_file(&db_path);
    let _ = std::fs::remove_file(format!("{}-wal", db_path.to_string_lossy()));
    let _ = std::fs::remove_file(format!("{}-shm", db_path.to_string_lossy()));
}

#[tokio::test]
async fn api_iptv_epg_refresh_and_now_next_list_roundtrip() {
    let pid = std::process::id();
    let db_path = std::env::temp_dir().join(format!("luma_api_iptv_epg_{pid}.db"));
    let td = std::env::temp_dir().join(format!("luma_api_iptv_epg_thumbs_{pid}"));
    let _ = std::fs::remove_file(&db_path);
    let db = LibraryDb::open(&db_path).unwrap();

    let m3u = "#EXTM3U\n\
               #EXTINF:-1 tvg-id=\"ch_news\" group-title=\"News\",News HD\n\
               http://example.com/news.m3u8\n\
               #EXTINF:-1 group-title=\"Other\",Plain Channel\n\
               http://example.com/plain.m3u8\n";
    let imp_req = json!({
        "jsonrpc": "2.0",
        "id": 100,
        "method": "iptv.import",
        "params": { "source": m3u }
    });
    let imp_resp = dispatch_rpc(&imp_req.to_string(), &db, &td).await;
    assert_eq!(imp_resp["result"]["ok"], true);
    assert_eq!(imp_resp["result"]["imported"], 2);
    assert_eq!(imp_resp["result"]["epgRefreshTriggered"], false);

    // Seed EPG rows around current UTC time
    let now_utc = chrono::Utc::now().timestamp();
    let seeded = vec![
        crate::providers::iptv::EpgProgram {
            tvg_id: "ch_news".into(),
            start_utc: now_utc - 600,
            end_utc: now_utc + 1800,
            title: "Evening Broadcast".into(),
            description: String::new(),
        },
        crate::providers::iptv::EpgProgram {
            tvg_id: "ch_news".into(),
            start_utc: now_utc + 1800,
            end_utc: now_utc + 5400,
            title: "Late Cinema".into(),
            description: String::new(),
        },
    ];
    db.replace_iptv_epg_programs("https://epg.example.com/test.xml", &seeded, now_utc)
        .unwrap();

    let list_req = json!({
        "jsonrpc": "2.0",
        "id": 101,
        "method": "iptv.list",
        "params": { "limit": 20, "offset": 0 }
    });
    let list_resp = dispatch_rpc(&list_req.to_string(), &db, &td).await;
    assert_eq!(list_resp["result"]["ok"], true);
    let chs = list_resp["result"]["channels"].as_array().unwrap();
    assert_eq!(chs.len(), 2);
    assert_eq!(chs[0]["nowTitle"], "Evening Broadcast");
    assert!(!chs[0]["nowStart"].as_str().unwrap().is_empty());
    assert!(!chs[0]["nowEnd"].as_str().unwrap().is_empty());
    assert_eq!(chs[0]["nextTitle"], "Late Cinema");
    assert!(!chs[0]["nextStart"].as_str().unwrap().is_empty());
    assert_eq!(chs[1]["nowTitle"], "");
    assert_eq!(chs[1]["nowStart"], "");
    assert_eq!(chs[1]["nowEnd"], "");
    assert_eq!(chs[1]["nextTitle"], "");
    assert_eq!(chs[1]["nextStart"], "");

    // iptv.refresh_epg rejects private/loopback URLs via SSRF protection
    let ssrf_req = json!({
        "jsonrpc": "2.0",
        "id": 102,
        "method": "iptv.refresh_epg",
        "params": { "url": "http://127.0.0.1:9999/epg.xml" }
    });
    let ssrf_resp = dispatch_rpc(&ssrf_req.to_string(), &db, &td).await;
    assert_eq!(ssrf_resp["result"]["ok"], false);
    assert_eq!(ssrf_resp["result"]["feedsAttempted"], 1);
    assert_eq!(ssrf_resp["result"]["feedsSucceeded"], 0);

    // iptv.clear purges both channels and EPG programs
    let clr_req = json!({
        "jsonrpc": "2.0",
        "id": 103,
        "method": "iptv.clear",
        "params": {}
    });
    let clr_resp = dispatch_rpc(&clr_req.to_string(), &db, &td).await;
    assert_eq!(clr_resp["result"]["ok"], true);

    drop(db);
    let _ = std::fs::remove_file(&db_path);
    let _ = std::fs::remove_file(format!("{}-wal", db_path.to_string_lossy()));
    let _ = std::fs::remove_file(format!("{}-shm", db_path.to_string_lossy()));
}

#[tokio::test]
async fn api_dialogue_jump_and_scrapbook_roundtrip() {
    let pid = std::process::id();
    let dir = std::env::temp_dir().join(format!("luma_wave2_test_{pid}"));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db_path = dir.join("test.db");
    let td = dir.join("thumbs");
    let db = LibraryDb::open(&db_path).unwrap();

    // Create a dummy film file + sidecar .srt subtitle
    let film = dir.join("InTheMoodForLove.mkv");
    let srt = dir.join("InTheMoodForLove.zh.srt");
    std::fs::write(&film, b"dummy").unwrap();
    std::fs::write(
        &srt,
        "1\n00:12:34,500 --> 00:12:38,000\n如果有多一张船票，你会不会跟我一起走？\n\n2\n00:45:00,000 --> 00:45:03,200\n那些消逝了的岁月，仿佛隔着一块积着灰尘的玻璃。\n",
    )
    .unwrap();

    // 1. Index sidecar subtitle via dialogue.index
    let idx_req = json!({
        "jsonrpc": "2.0",
        "id": 10,
        "method": "dialogue.index",
        "params": { "mediaPath": film.to_string_lossy(), "title": "花样年华", "allowEmbedded": false }
    });
    let idx_resp = dispatch_rpc(&idx_req.to_string(), &db, &td).await;
    assert_eq!(idx_resp["result"]["ok"], true);
    assert_eq!(idx_resp["result"]["indexedCues"], 2);

    // 2. Search CJK dialogue phrase (>=3 chars FTS5 trigram AND 2-char LIKE fallback)
    let s1 = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":11,"method":"dialogue.search","params":{"query":"一张船票"}})
            .to_string(),
        &db,
        &td,
    )
    .await;
    let hits1 = s1["result"]["hits"].as_array().unwrap();
    assert_eq!(hits1.len(), 1);
    assert!((hits1[0]["startSec"].as_f64().unwrap() - 754.5).abs() < 0.01);

    let s2 = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":12,"method":"dialogue.search","params":{"query":"灰尘"}})
            .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(s2["result"]["hits"].as_array().unwrap().len(), 1);

    // 3. Frame Scrapbook CRUD roundtrip
    let cap = dispatch_rpc(
        &json!({
            "jsonrpc":"2.0","id":13,"method":"scrapbook.capture",
            "params":{"mediaPath":film.to_string_lossy(),"title":"花样年华","timestampSec":754.5,"subtitleText":"如果有多一张船票"}
        })
        .to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(cap["result"]["ok"], true);
    let fid = cap["result"]["frame"]["id"].as_i64().unwrap();

    let listed = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":14,"method":"scrapbook.list","params":{}}).to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(listed["result"]["frames"].as_array().unwrap().len(), 1);

    let by_ids = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":15,"method":"scrapbook.get_by_ids","params":{"ids":[fid]}})
            .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(by_ids["result"]["frames"].as_array().unwrap().len(), 1);

    let del = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":16,"method":"scrapbook.delete","params":{"id":fid}})
            .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(del["result"]["ok"], true);

    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn dialogue_index_paginates_past_2000_rows_and_indexes_tail_subtitle() {
    let pid = std::process::id();
    let dir = std::env::temp_dir().join(format!("luma_dialogue_pag_{pid}"));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db_path = dir.join("test.db");
    let td = dir.join("thumbs");
    let db = LibraryDb::open(&db_path).unwrap();

    // Create 2005 rows: first 2004 synthetic entries with larger size_bytes so the real 2005th
    // file + sidecar .srt sorts AFTER position 2000 (on page 5 at offset 2004!).
    let mut items = Vec::with_capacity(2005);
    for i in 0..2004 {
        items.push(crate::db::MediaItem {
            path: format!("{}/synthetic_{i:04}.mkv", dir.to_string_lossy()),
            title: format!("Synthetic Film {i:04}"),
            container: "mkv".into(),
            size_bytes: 2000,
            folder_root: dir.to_string_lossy().to_string(),
            ..Default::default()
        });
    }
    let tail_film = dir.join("TailFilm2005.mkv");
    let tail_srt = dir.join("TailFilm2005.srt");
    std::fs::write(&tail_film, b"dummy").unwrap();
    std::fs::write(
        &tail_srt,
        "1\n00:01:00,000 --> 00:01:04,000\n超越两千条片库分页边界的黄金台词\n",
    )
    .unwrap();
    items.push(crate::db::MediaItem {
        path: tail_film.to_string_lossy().to_string(),
        title: "Tail Film 2005".into(),
        container: "mkv".into(),
        size_bytes: 100, // sorts strictly last (row #2005)
        folder_root: dir.to_string_lossy().to_string(),
        ..Default::default()
    });
    db.batch_sync_folder(&dir.to_string_lossy(), &items)
        .unwrap();

    let resp = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 21,
            "method": "dialogue.index",
            "params": { "allowEmbedded": false }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(resp["result"]["ok"], true);
    assert_eq!(resp["result"]["totalScanned"].as_u64().unwrap(), 2005);
    assert_eq!(resp["result"]["indexed"].as_u64().unwrap(), 1);
    assert_eq!(resp["result"]["indexedFiles"].as_u64().unwrap(), 1);
    assert_eq!(resp["result"]["indexedCues"].as_u64().unwrap(), 1);
    assert_eq!(resp["result"]["failed"].as_u64().unwrap(), 2004);
    assert_eq!(resp["result"]["truncated"], false);

    // Verify the 2005th item's quote is now searchable via dialogue.search
    let search = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 22,
            "method": "dialogue.search",
            "params": { "query": "分页边界的黄金台词" }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(search["result"]["ok"], true);
    assert_eq!(search["result"]["hits"].as_array().unwrap().len(), 1);

    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn api_dispatch_propagates_db_errors_instead_of_masking_as_ok() {
    let pid = std::process::id();
    let dir = std::env::temp_dir().join(format!("luma_api_dberr_{pid}"));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db_path = dir.join("fault.db");
    let td = dir.join("thumbs");
    let db = LibraryDb::open(&db_path).unwrap();

    // Inject real schema corruption by dropping tables out from under the open LibraryDb
    {
        let raw = rusqlite::Connection::open(&db_path).unwrap();
        raw.execute_batch(
            "DROP TABLE media_items; DROP TABLE subtitle_cues; DROP TABLE subtitle_cues_fts;",
        )
        .unwrap();
    }

    let cases = [
        json!({"jsonrpc":"2.0","id":1,"method":"library.toggle_watched","params":{"path":"/a.mkv"}}),
        json!({"jsonrpc":"2.0","id":2,"method":"library.set_watched_batch","params":{"paths":["/a.mkv"],"watched":true}}),
        json!({"jsonrpc":"2.0","id":3,"method":"favorites.toggle","params":{"path":"/a.mkv"}}),
        json!({"jsonrpc":"2.0","id":4,"method":"favorites.set_batch","params":{"paths":["/a.mkv"],"favorite":true}}),
        json!({"jsonrpc":"2.0","id":5,"method":"dialogue.search","params":{"query":"测试台词"}}),
        json!({"jsonrpc":"2.0","id":6,"method":"dialogue.index","params":{"allowEmbedded":false}}),
        json!({"jsonrpc":"2.0","id":7,"method":"library.list","params":{}}),
        json!({"jsonrpc":"2.0","id":8,"method":"history.save","params":{"path":"/a.mkv","title":"A","position":10.0,"duration":100.0}}),
    ];

    for req in cases {
        let method = req["method"].as_str().unwrap();
        let resp = dispatch_rpc(&req.to_string(), &db, &td).await;
        assert_eq!(
            resp["result"]["ok"], false,
            "{method} must report ok:false on DB error, got: {resp}"
        );
        let err_msg = resp["result"]["error"].as_str().unwrap_or("");
        assert!(
            !err_msg.is_empty(),
            "{method} must include a non-empty error string, got: {resp}"
        );
    }

    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn api_ghost_ticket_update_orphan_delete_color_beyond_1000_and_cache_rpcs() {
    let pid = std::process::id();
    let dir = std::env::temp_dir().join(format!("luma_api_audit_fixes_{pid}"));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db_path = dir.join("test.db");
    let td = dir.join("thumbs");
    std::fs::create_dir_all(td.join("scrub")).unwrap();
    std::fs::create_dir_all(td.join("ticket_audio")).unwrap();
    std::fs::create_dir_all(td.join("forge")).unwrap();
    let db = LibraryDb::open(&db_path).unwrap();

    // 1. tickets.update on ghost ID returns { ok: true, updated: false }
    let ghost = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":1,"method":"tickets.update","params":{"id":999999,"title":"Nope"}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(ghost["result"]["ok"], true);
    assert_eq!(ghost["result"]["updated"], false);

    // 2. tickets.create with forged still -> tickets.delete cleans up orphan ticket_forged_*.jpg!
    let src_still = td.join("forge/src_card.jpg");
    std::fs::write(&src_still, vec![0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10]).unwrap();
    let created = dispatch_rpc(
        &json!({
            "jsonrpc":"2.0","id":2,"method":"tickets.create",
            "params":{"path":"/movies/demo.mkv","title":"Demo","stillPath":src_still.to_string_lossy()}
        })
        .to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(created["result"]["ok"], true);
    let tid = created["result"]["ticket"]["id"].as_i64().unwrap();
    let forged_still = created["result"]["ticket"]["stillPath"]
        .as_str()
        .unwrap()
        .to_string();
    assert!(forged_still.contains("ticket_forged_"));
    assert!(Path::new(&forged_still).is_file());

    // 3. cache.stats & cache.clear (preserve forged ticket still, free scrub/audio/thumbs!)
    std::fs::write(td.join("scrub/s1.jpg"), vec![1u8; 4096]).unwrap();
    std::fs::write(td.join("ticket_audio/a1.ogg"), vec![2u8; 8192]).unwrap();
    std::fs::write(td.join("thumb_deadbeef.jpg"), vec![3u8; 2048]).unwrap();

    let cstats = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":3,"method":"cache.stats","params":{}}).to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(cstats["result"]["ok"], true);
    assert_eq!(cstats["result"]["scrubBytes"], 4096);
    assert_eq!(cstats["result"]["audioBytes"], 8192);
    assert_eq!(cstats["result"]["scrubCount"], 1);
    assert_eq!(cstats["result"]["audioCount"], 1);
    assert!(cstats["result"]["thumbsBytes"].as_u64().unwrap() >= 2048);

    let clr_scrub = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":4,"method":"cache.clear","params":{"scope":"scrub"}})
            .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(clr_scrub["result"]["ok"], true);
    assert_eq!(clr_scrub["result"]["freedBytes"], 4096);

    let clr_all = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":5,"method":"cache.clear","params":{"scope":"all"}})
            .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(clr_all["result"]["ok"], true);
    assert!(clr_all["result"]["freedBytes"].as_u64().unwrap() >= 8192 + 2048);
    // Forged ticket still MUST survive cache.clear!
    assert!(Path::new(&forged_still).is_file());

    // Now delete ticket -> orphan ticket_forged_*.jpg MUST be removed!
    let del = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":6,"method":"tickets.delete","params":{"id":tid}}).to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(del["result"]["ok"], true);
    assert!(
        !Path::new(&forged_still).exists(),
        "Deleting ticket should clean up unreferenced ticket_forged_*.jpg!"
    );

    // 4. library.list pagination + total + hasMore + similar_color beyond 1000 rows!
    let mut items = Vec::with_capacity(1150);
    for i in 0..1150 {
        items.push(crate::db::MediaItem {
            path: format!("/biglib/movie_{i:04}.mkv"),
            title: format!("Movie {i:04}"),
            container: "mkv".into(),
            size_bytes: 1000,
            folder_root: "/biglib".into(),
            accent_color: if i == 3 {
                "#d4a853".into()
            } else {
                "#102030".into()
            },
            ..Default::default()
        });
    }
    db.batch_sync_folder("/biglib", &items).unwrap();

    let p1 = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":7,"method":"library.list","params":{"limit":500,"offset":0}})
            .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(p1["result"]["total"], 1150);
    assert_eq!(p1["result"]["hasMore"], true);
    assert_eq!(p1["result"]["items"].as_array().unwrap().len(), 500);

    let summary_page = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":71,"method":"library.list","params":{"limit":500,"summary":true,"sort":"title","asc":true}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(summary_page["result"]["ok"], true);
    assert_eq!(summary_page["result"]["total"], 1150);
    let first_summary = &summary_page["result"]["items"][0];
    assert!(
        first_summary.get("actors").is_none(),
        "summary omits heavy cast details"
    );
    assert!(
        first_summary.get("genres").is_none(),
        "summary omits heavy genre details"
    );
    assert_eq!(first_summary["detailsLoaded"], false);
    let first_path = first_summary["path"].as_str().unwrap().to_string();

    let (title_order, _, _, _) = db
        .list_media_page_cursor(MediaPageRequest {
            query: None,
            filter: None,
            folder: None,
            limit: 500,
            offset: 0,
            sort: MediaSort::Title,
            ascending: true,
            cursor: None,
            include_total: true,
        })
        .unwrap();
    let expected_first_titles: Vec<String> = title_order.iter().map(|m| m.title.clone()).collect();

    let mut seen_paths = std::collections::HashSet::new();
    let mut seen_titles = Vec::new();
    let mut cursor = Value::Null;
    let mut pages = 0;
    loop {
        let request = json!({
            "jsonrpc": "2.0",
            "id": 72,
            "method": "library.list",
            "params": {"limit": 500, "summary": true, "sort": "title", "asc": true, "cursor": cursor}
        });
        let page = dispatch_rpc(&request.to_string(), &db, &td).await;
        assert_eq!(page["result"]["ok"], true);
        pages += 1;
        for item in page["result"]["items"].as_array().unwrap() {
            seen_paths.insert(item["path"].as_str().unwrap().to_string());
            seen_titles.push(item["title"].as_str().unwrap().to_string());
        }
        if !page["result"]["hasMore"].as_bool().unwrap() {
            assert!(page["result"]["nextCursor"].is_null());
            break;
        }
        cursor = page["result"]["nextCursor"].clone();
    }
    assert_eq!(
        pages, 3,
        "1150 rows at 500/page must take exactly 3 cursor pages"
    );
    assert_eq!(
        seen_paths.len(),
        1150,
        "cursor pages must not duplicate or skip items"
    );
    assert_eq!(
        &seen_titles[..expected_first_titles.len()],
        expected_first_titles.as_slice(),
        "cursor page titles match direct sorted database query"
    );

    let detail = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":73,"method":"library.details","params":{"path":first_path}})
            .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(detail["result"]["ok"], true);
    assert_eq!(detail["result"]["item"]["path"], first_path);
    assert!(
        detail["result"]["item"].get("actors").is_some(),
        "details returns full metadata fields"
    );
    assert!(
        detail["result"]["item"].get("genres").is_some(),
        "details returns full metadata fields"
    );

    let invalid_cursor = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":74,"method":"library.list","params":{"cursor":"not-an-object"}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(invalid_cursor["result"]["ok"], false);

    let sim = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":8,"method":"library.similar_color","params":{"hex":"#d4a853","limit":3}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(sim["result"]["ok"], true);
    let top = &sim["result"]["items"][0];
    assert_eq!(
        top["path"], "/biglib/movie_0003.mkv",
        "similar_color MUST find exact match outside newest 1000 rows!"
    );

    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn p1_11_summary_omits_overview_limit_zero_and_response_cap() {
    let dir = std::env::temp_dir().join(format!("luma_p1_11_test_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db = LibraryDb::open(&dir.join("lib.db")).unwrap();
    let td = dir.join("thumbs");

    let long_overview = "A".repeat(2000);
    let items: Vec<crate::db::MediaItem> = (0..20)
        .map(|i| crate::db::MediaItem {
            path: format!("/p11/film_{i:02}.mkv"),
            title: format!("Film {i:02}"),
            year: Some(2024),
            container: "mkv".into(),
            badges: vec!["4K".into()],
            folder_root: "/p11".into(),
            is_favorite: i < 5,
            overview: long_overview.clone(),
            ..Default::default()
        })
        .collect();
    db.batch_sync_folder("/p11", &items).unwrap();
    let fav_paths: Vec<String> = (0..5).map(|i| format!("/p11/film_{i:02}.mkv")).collect();
    db.set_favorite_batch(&fav_paths, true, 0).unwrap();
    db.save_progress("/p11/film_00.mkv", "Film 00", 120.0, 3600.0, 0, false)
        .unwrap();

    // 1. library.list summary=true MUST omit `overview`, while library.details returns full overview
    let list_sum = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":1,"method":"library.list","params":{"limit":10,"summary":true}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(list_sum["result"]["ok"], true);
    let first_sum = &list_sum["result"]["items"][0];
    assert!(
        first_sum.get("overview").is_none(),
        "MediaSummary MUST omit overview field!"
    );

    let detail = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":2,"method":"library.details","params":{"path":"/p11/film_00.mkv"}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(
        detail["result"]["item"]["overview"].as_str().unwrap().len(),
        2000,
        "library.details MUST still return full overview"
    );

    // 2. limit=0 MUST return 0 items and exact total (never 10,000 rows)
    let lim0 = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":3,"method":"library.list","params":{"limit":0,"summary":true}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(lim0["result"]["ok"], true);
    assert_eq!(lim0["result"]["items"].as_array().unwrap().len(), 0);
    assert_eq!(lim0["result"]["total"], 20);
    assert_eq!(lim0["result"]["hasMore"], true);
    assert!(lim0["result"]["nextCursor"].is_null());

    // 3. history.list & favorites.list summary=true omit overview
    let hist_sum = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":4,"method":"history.list","params":{"limit":50,"summary":true}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(hist_sum["result"]["ok"], true);
    assert!(hist_sum["result"]["items"][0].get("overview").is_none());

    let fav_sum = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":5,"method":"favorites.list","params":{"limit":50,"summary":true}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(fav_sum["result"]["ok"], true);
    assert_eq!(fav_sum["result"]["items"].as_array().unwrap().len(), 5);
    assert!(fav_sum["result"]["items"][0].get("overview").is_none());

    // 4. Server-side 12 MiB response size cap returns clean JSON-RPC error instead of oversized line
    let huge = json!({
        "jsonrpc": "2.0",
        "id": 99,
        "result": { "blob": "X".repeat(MAX_RPC_RESPONSE_BYTES + 1024) }
    });
    let bounded = serialize_rpc_response_bounded(huge, true).await;
    assert!(bounded.len() < 1024);
    let parsed: Value = serde_json::from_str(bounded.trim()).unwrap();
    assert_eq!(parsed["id"], 99);
    assert_eq!(parsed["error"]["code"], -32001);

    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn p1_09_and_p1_10_history_restore_exact_timestamp_search_and_cursor_paging() {
    let dir = std::env::temp_dir().join(format!("luma_p1_09_10_test_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db = LibraryDb::open(&dir.join("lib.db")).unwrap();
    let td = dir.join("thumbs");

    let mut items = Vec::new();
    for i in 0..60 {
        items.push(crate::db::MediaItem {
            path: format!("/hist/movie_{i:03}.mkv"),
            title: format!("History Movie {i:03}"),
            year: Some(2024),
            container: "mkv".into(),
            folder_root: "/hist".into(),
            ..Default::default()
        });
    }
    items.push(crate::db::MediaItem {
        path: "/hist/DeepNeedleXYZ.mkv".into(),
        title: "DeepNeedleXYZ".into(),
        year: Some(2020),
        container: "mkv".into(),
        folder_root: "/hist".into(),
        ..Default::default()
    });
    items.push(crate::db::MediaItem {
        path: "/hist/Interstellar.2014.mkv".into(),
        title: "星际穿越".into(),
        year: Some(2014),
        container: "mkv".into(),
        folder_root: "/hist".into(),
        ..Default::default()
    });
    db.batch_sync_folder("/hist", &items).unwrap();

    // Populate history with deliberate duplicate second timestamps + old timestamps + watched mix
    for i in 0..60 {
        // Groups of 5 share the exact same timestamp to test (last_played_at DESC, id DESC) cursor stability
        let day = 10 + (i / 5);
        let ts = format!("2026-12-{day:02} 12:00:00");
        let watched = i % 3 == 0;
        db.restore_history_item(
            &format!("/hist/movie_{i:03}.mkv"),
            &ts,
            if watched { 0.0 } else { 120.0 + i as f64 },
            3600.0,
            watched,
            0,
        )
        .unwrap();
    }
    db.restore_history_item(
        "/hist/DeepNeedleXYZ.mkv",
        "2026-10-01 08:30:00",
        300.0,
        7200.0,
        false,
        0,
    )
    .unwrap();
    db.restore_history_item(
        "/hist/Interstellar.2014.mkv",
        "2026-11-15 20:15:45",
        900.0,
        10140.0,
        false,
        0,
    )
    .unwrap();

    // P1-10: Cursor pagination across ALL 62 history rows with identical timestamps -> 0 dups, 0 skips
    let mut seen = std::collections::HashSet::new();
    let mut cursor = Value::Null;
    loop {
        let req = json!({
            "jsonrpc": "2.0",
            "id": 1,
            "method": "history.list",
            "params": { "limit": 12, "summary": true, "cursor": cursor }
        });
        let resp = dispatch_rpc(&req.to_string(), &db, &td).await;
        assert_eq!(resp["result"]["ok"], true);
        assert_eq!(resp["result"]["total"], 62);
        for it in resp["result"]["items"].as_array().unwrap() {
            let p = it["path"].as_str().unwrap().to_string();
            assert!(
                seen.insert(p),
                "duplicate path across history cursor pages!"
            );
        }
        if !resp["result"]["hasMore"].as_bool().unwrap() {
            assert!(resp["result"]["nextCursor"].is_null());
            break;
        }
        cursor = resp["result"]["nextCursor"].clone();
    }
    assert_eq!(seen.len(), 62);

    // P1-10: Deep search past page 1 & English filename search for Chinese-titled movie
    let deep = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":2,"method":"history.list","params":{"query":"DeepNeedleXYZ","limit":20,"summary":true}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(deep["result"]["total"], 1);
    assert_eq!(
        deep["result"]["items"][0]["path"],
        "/hist/DeepNeedleXYZ.mkv"
    );

    let fname_hit = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":3,"method":"history.list","params":{"query":"Interstellar","limit":20,"summary":true}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(fname_hit["result"]["total"], 1);
    assert_eq!(fname_hit["result"]["items"][0]["title"], "星际穿越");

    // P1-10: SQL status filter (watching + finished == total)
    let watching = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":4,"method":"history.list","params":{"status":"watching","limit":10,"summary":true}}).to_string(),
        &db,
        &td
    )
    .await;
    let finished = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":5,"method":"history.list","params":{"status":"finished","limit":10,"summary":true}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(
        watching["result"]["total"].as_i64().unwrap()
            + finished["result"]["total"].as_i64().unwrap(),
        62
    );

    // P1-09: history.remove returns exact snapshot; history.restore restores exact timestamp & rank!
    let rem = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":6,"method":"history.remove","params":{"path":"/hist/Interstellar.2014.mkv"}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(rem["result"]["ok"], true);
    assert_eq!(rem["result"]["removed"], true);
    let snap = &rem["result"]["snapshot"];
    assert_eq!(snap["lastPlayedAt"], "2026-11-15 20:15:45");
    assert!((snap["resumeSec"].as_f64().unwrap() - 900.0).abs() < 1e-6);

    let after_rem = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":7,"method":"history.list","params":{"query":"Interstellar","limit":10}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(after_rem["result"]["total"], 0);

    let rest = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":8,"method":"history.restore","params":snap}).to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(rest["result"]["ok"], true);
    assert_eq!(rest["result"]["restored"], true);

    let after_rest = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":9,"method":"history.list","params":{"query":"Interstellar","limit":10}}).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(after_rest["result"]["total"], 1);
    assert_eq!(
        after_rest["result"]["items"][0]["lastPlayedAt"],
        "2026-11-15 20:15:45"
    );
    assert!(
        (after_rest["result"]["items"][0]["resumeSec"]
            .as_f64()
            .unwrap()
            - 900.0)
            .abs()
            < 1e-6
    );

    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn lnx_07_sources_add_never_writes_plaintext_to_sqlite_when_keyring_unavailable() {
    let dir = std::env::temp_dir().join(format!(
        "luma_api_lnx07_{}_{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db_path = dir.join("library.db");
    let db = LibraryDb::open(&db_path).unwrap(); // default test store is DisabledSecretStore
    let td = dir.join("thumbs");

    // Bind & immediately drop a local port so probe gets deterministic fast connection-refused
    // (and bypasses any host HTTP_PROXY thanks to LNX-06!).
    let dead_port = {
        let l = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        l.local_addr().unwrap().port()
    };
    let url = format!("http://127.0.0.1:{dead_port}/webdav");
    let secret = "PlaintextPass!234-XyZ";

    let add = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 1,
            "method": "sources.add",
            "params": {
                "name": "Local NAS",
                "protocol": "webdav",
                "url": url,
                "username": "alice",
                "secret": secret
            }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(add["result"]["ok"], true);
    assert_eq!(add["result"]["saved"], true);
    assert_eq!(add["result"]["probeOk"], false);
    assert_eq!(add["result"]["secretStorage"], "memory");
    assert!(
        !add["result"]["keyringWarning"]
            .as_str()
            .unwrap_or("")
            .is_empty(),
        "LNX-07: keyringWarning must explain session-only storage when keyring fails"
    );
    assert!(
        !add["result"]["warning"].as_str().unwrap_or("").is_empty(),
        "LNX-06: warning must be populated when source probe fails"
    );

    let sid = add["result"]["id"].as_i64().unwrap();

    // Inspect raw SQLite column directly — plaintext password MUST NOT exist on disk!
    {
        let raw_conn = rusqlite::Connection::open(&db_path).unwrap();
        let stored: String = raw_conn
            .query_row(
                "SELECT secret FROM remote_sources WHERE id = ?1",
                rusqlite::params![sid],
                |r| r.get(0),
            )
            .unwrap();
        assert!(
            stored.starts_with(crate::keyring::MEMORY_SECRET_SENTINEL_PREFIX),
            "LNX-07: SQLite must hold memory sentinel, got: {stored}"
        );
        assert!(
            !stored.contains(secret),
            "LNX-07: Plaintext secret MUST NEVER be written to SQLite!"
        );
    }

    // In-session list & header resolution still work seamlessly
    let list = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":2,"method":"sources.list","params":{}}).to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(list["result"]["sources"][0]["secretStorage"], "memory");
    assert_eq!(list["result"]["sources"][0]["hasSecret"], true);

    let hdrs = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 3,
            "method": "sources.resolve_headers",
            "params": { "path": format!("http://127.0.0.1:{dead_port}/webdav/Film.mkv"), "sourceId": sid }
        })
        .to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(hdrs["result"]["httpHeaders"].as_array().unwrap().len(), 1);

    // Simulate Hub restart: reopening DB has no RAM secret, so hasSecret is false and secret is empty
    let reopened = LibraryDb::open(&db_path).unwrap();
    let reloaded = reopened.get_source(sid).unwrap();
    assert_eq!(reloaded.secret_storage, "memory");
    assert!(!reloaded.has_secret);
    assert!(reloaded.secret.is_empty());

    drop(reopened);
    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn p2_01_and_p2_03_artwork_by_paths_and_full_library_oklab_spectrum_cursor() {
    let dir = std::env::temp_dir().join(format!(
        "luma_api_p2_01_03_{}_{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db = LibraryDb::open(&dir.join("lib.db")).unwrap();
    let td = dir.join("thumbs");

    let palette = [
        "#e63946", "#f4a261", "#e9c46a", "#2a9d8f", "#00b4d8", "#3a86ff", "#8338ec", "#ff006e",
        "#808080", "#f5f5f5", "#1c1c1c", "",
    ];
    let mut items = Vec::new();
    for i in 0..72 {
        items.push(crate::db::MediaItem {
            path: format!("/spec/film_{i:03}.mkv"),
            title: format!("Spectrum Film {i:03}"),
            year: Some(2020 + (i % 6)),
            container: "mkv".into(),
            folder_root: "/spec".into(),
            accent_color: palette[(i as usize) % palette.len()].to_string(),
            ..Default::default()
        });
    }
    db.batch_sync_folder("/spec", &items).unwrap();

    // P2-03: Full-library keyset cursor paging for sort="spectrum" ascending AND descending
    for asc in [true, false] {
        let mut cursor = Value::Null;
        let mut keys = Vec::new();
        let mut seen = std::collections::HashSet::new();
        loop {
            let mut params = json!({
                "sort": "spectrum",
                "asc": asc,
                "limit": 13,
                "summary": true
            });
            if !cursor.is_null() {
                params["cursor"] = cursor.clone();
            }
            let resp = dispatch_rpc(
                &json!({"jsonrpc":"2.0","id":1,"method":"library.list","params":params})
                    .to_string(),
                &db,
                &td,
            )
            .await;
            assert_eq!(resp["result"]["total"], 72);
            let arr = resp["result"]["items"].as_array().unwrap();
            for it in arr {
                let p = it["path"].as_str().unwrap().to_string();
                assert!(
                    seen.insert(p),
                    "Duplicate item in spectrum cursor pagination!"
                );
                let ac = it["accentColor"].as_str().unwrap_or("");
                keys.push(crate::db::oklab_spectrum_key(ac));
            }
            if !resp["result"]["hasMore"].as_bool().unwrap_or(false) {
                break;
            }
            cursor = resp["result"]["nextCursor"].clone();
            assert!(!cursor.is_null());
        }
        assert_eq!(seen.len(), 72, "Spectrum cursor pagination missed items");
        for w in keys.windows(2) {
            if asc {
                assert!(
                    w[0] <= w[1] + 1e-9,
                    "Ascending spectrum out of order: {} > {}",
                    w[0],
                    w[1]
                );
            } else {
                assert!(
                    w[0] + 1e-9 >= w[1],
                    "Descending spectrum out of order: {} < {}",
                    w[0],
                    w[1]
                );
            }
        }
    }

    // P2-01: library.artwork_by_paths returns updated posters/accent colors in-place
    db.update_probed_metadata(
        "/spec/film_011.mkv",
        Some("/thumbs/film_011.jpg"),
        Some(5400.0),
        &["4K".into(), "HDR10".into()],
        Some("#22c55e"),
    )
    .unwrap();
    let art = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 2,
            "method": "library.artwork_by_paths",
            "params": { "paths": ["/spec/film_011.mkv", "/spec/film_000.mkv"] }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(art["result"]["ok"], true);
    let patches = art["result"]["items"].as_array().unwrap();
    assert_eq!(patches.len(), 2);
    let hit = patches
        .iter()
        .find(|v| v["path"] == "/spec/film_011.mkv")
        .unwrap();
    assert_eq!(hit["posterPath"], "/thumbs/film_011.jpg");
    assert_eq!(hit["accentColor"], "#22c55e");

    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn sources_resolve_stream_proxies_authenticated_range_and_bypasses_hls() {
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    let dir = std::env::temp_dir().join(format!(
        "luma_api_resolve_stream_{}_{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db = LibraryDb::open(&dir.join("lib.db")).unwrap();
    let td = dir.join("thumbs");

    // Start a mock WebDAV/HTTP server requiring Basic auth (alice:StreamSecret42 -> Basic YWxpY2U6U3RyZWFtU2VjcmV0NDI=)
    let payload: Vec<u8> = (0..(24 * 1024))
        .map(|i| ((i * 5 + 3) % 256) as u8)
        .collect();
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let up_port = listener.local_addr().unwrap().port();
    let data_bg = Arc::new(payload.clone());
    let srv = tokio::spawn(async move {
        loop {
            let Ok((mut s, _)) = listener.accept().await else {
                break;
            };
            let data_c = Arc::clone(&data_bg);
            tokio::spawn(async move {
                let mut buf = vec![0u8; 4096];
                let Ok(n) = s.read(&mut buf).await else {
                    return;
                };
                if n == 0 {
                    return;
                }
                let req = String::from_utf8_lossy(&buf[..n]);
                let first = req.lines().next().unwrap_or("");
                let method = first.split_whitespace().next().unwrap_or("GET");
                let path = first.split_whitespace().nth(1).unwrap_or("/");
                let expected_auth = "Basic YWxpY2U6U3RyZWFtU2VjcmV0NDI=";
                let has_auth = req.lines().any(|l| {
                    l.split_once(':').is_some_and(|(k, v)| {
                        k.eq_ignore_ascii_case("authorization") && v.trim() == expected_auth
                    })
                });
                if method == "PROPFIND" {
                    let _ = s
                        .write_all(b"HTTP/1.1 207 Multi-Status\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                        .await;
                    return;
                }
                if !has_auth {
                    let _ = s
                        .write_all(b"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                        .await;
                    return;
                }
                let ct = if path.ends_with(".flac") {
                    "audio/flac"
                } else {
                    "video/x-matroska"
                };
                let total = data_c.len();
                if method == "HEAD" {
                    let r = format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: {ct}\r\nContent-Length: {total}\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n"
                    );
                    let _ = s.write_all(r.as_bytes()).await;
                    return;
                }
                let range_hdr = req.lines().find_map(|l| {
                    l.split_once(':').and_then(|(k, v)| {
                        k.eq_ignore_ascii_case("range")
                            .then(|| v.trim().to_string())
                    })
                });
                if let Some(rh) = range_hdr
                    && let Ok(spec) = crate::media_io::stream_proxy::parse_single_byte_range(&rh)
                {
                    let (st, en) = match spec {
                        crate::media_io::stream_proxy::ByteRangeSpec::Bounded(a, b) => {
                            (a as usize, (b as usize).min(total - 1))
                        }
                        crate::media_io::stream_proxy::ByteRangeSpec::FromStart(a) => {
                            (a as usize, total - 1)
                        }
                        crate::media_io::stream_proxy::ByteRangeSpec::Suffix(n) => {
                            (total.saturating_sub(n as usize), total - 1)
                        }
                    };
                    let slice = &data_c[st..=en];
                    let r = format!(
                        "HTTP/1.1 206 Partial Content\r\nContent-Type: {ct}\r\nContent-Length: {}\r\nContent-Range: bytes {st}-{en}/{total}\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n",
                        slice.len()
                    );
                    let _ = s.write_all(r.as_bytes()).await;
                    let _ = s.write_all(slice).await;
                }
            });
        }
    });

    let add = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 1,
            "method": "sources.add",
            "params": {
                "name": "Proxy Test NAS",
                "protocol": "webdav",
                "url": format!("http://127.0.0.1:{up_port}/dav"),
                "username": "alice",
                "secret": "StreamSecret42"
            }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(add["result"]["ok"], true);
    let sid = add["result"]["id"].as_i64().unwrap();

    // 1. Seekable video stream -> proxied over loopback with ZERO auth headers exposed!
    let vid = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 2,
            "method": "sources.resolve_stream",
            "params": {
                "path": format!("http://127.0.0.1:{up_port}/dav/Movie.mkv"),
                "sourceId": sid
            }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(vid["result"]["ok"], true);
    assert_eq!(vid["result"]["proxied"], true);
    assert_eq!(vid["result"]["cacheProfile"], "video-range");
    assert_eq!(vid["result"]["httpHeaders"].as_array().unwrap().len(), 0);
    let play_url = vid["result"]["playUrl"].as_str().unwrap();
    assert!(play_url.starts_with("http://127.0.0.1:"));
    assert!(play_url.ends_with("/Movie.mkv"));

    // Fetch Range directly from loopback proxy with NO Authorization header -> succeeds!
    let client = reqwest::Client::builder().no_proxy().build().unwrap();
    let resp = client
        .get(play_url)
        .header("Range", "bytes=1024-3071")
        .send()
        .await
        .unwrap();
    assert_eq!(resp.status().as_u16(), 206);
    assert_eq!(&resp.bytes().await.unwrap()[..], &payload[1024..=3071]);

    // 2. Pure-audio FLAC stream -> selects bounded audio-ram-preload profile!
    let aud = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 3,
            "method": "sources.resolve_stream",
            "params": {
                "path": format!("http://127.0.0.1:{up_port}/dav/HiRes.flac"),
                "sourceId": sid
            }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(aud["result"]["ok"], true);
    assert_eq!(aud["result"]["proxied"], true);
    assert_eq!(aud["result"]["cacheProfile"], "audio-ram-preload");

    // 3. HLS manifest (.m3u8) -> bypasses proxy cleanly (`proxied: false`)
    let hls = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 4,
            "method": "sources.resolve_stream",
            "params": {
                "path": format!("http://127.0.0.1:{up_port}/dav/live/master.m3u8"),
                "sourceId": sid
            }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(hls["result"]["ok"], true);
    assert_eq!(hls["result"]["proxied"], false);
    assert_eq!(hls["result"]["cacheProfile"], "direct-live");
    assert_eq!(hls["result"]["confinementMode"], "direct_redacted_headers");
    assert_eq!(hls["result"]["streamKind"], "hls");
    assert_eq!(vid["result"]["confinementMode"], "loopback_range_proxy");
    assert_eq!(aud["result"]["confinementMode"], "loopback_range_proxy");

    // 4. DASH (.mpd) -> direct_redacted_headers with redacted auth header diagnostics
    let dash = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 5,
            "method": "sources.resolve_stream",
            "params": {
                "path": format!("http://127.0.0.1:{up_port}/dav/live/stream.mpd"),
                "sourceId": sid
            }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(dash["result"]["ok"], true);
    assert_eq!(dash["result"]["proxied"], false);
    assert_eq!(dash["result"]["confinementMode"], "direct_redacted_headers");
    assert_eq!(dash["result"]["streamKind"], "dash");
    assert_eq!(dash["result"]["credentialsRedacted"], true);
    assert_eq!(
        dash["result"]["redactedHeaders"][0],
        "Authorization: <redacted>"
    );

    // 5. Unsafe credential-bearing HLS URL -> rejected_unsafe with zero credential leak
    let unsafe_hls = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 6,
            "method": "sources.resolve_stream",
            "params": {
                "path": format!("http://127.0.0.1:{up_port}/dav/live/master.m3u8?api_key=MustNotLeakRpc"),
                "sourceId": sid
            }
        })
        .to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(unsafe_hls["result"]["ok"], false);
    assert_eq!(unsafe_hls["result"]["confinementMode"], "rejected_unsafe");
    let err_msg = unsafe_hls["result"]["error"].as_str().unwrap_or("");
    assert!(!err_msg.contains("MustNotLeakRpc") && !err_msg.contains("api_key"));

    // 6. Enriched sources.proxy_stats & unified hub.memory_stats report all 9 required metrics
    let vid_tok = vid["result"]["proxyToken"].as_str().unwrap();
    let pstats = dispatch_rpc_value(
        json!({ "id": 7, "method": "sources.proxy_stats", "params": { "proxyToken": vid_tok } }),
        &db,
        &td,
    )
    .await;
    let mstats =
        dispatch_rpc_value(json!({ "id": 8, "method": "hub.memory_stats" }), &db, &td).await;
    for payload in [&pstats["result"], &mstats["result"]] {
        assert_eq!(payload["ok"], true);
        for field in [
            "cgroupLimitBytes",
            "aggregateCacheBudgetBytes",
            "cachedBytes",
            "consumerPinnedBytes",
            "activeStreams",
            "activeLeases",
            "pendingFetches",
            "imageDecodeBudgetBytes",
            "imageDecodeInFlightBytes",
        ] {
            assert!(
                payload.get(field).is_some(),
                "missing required telemetry field '{field}' in {payload}"
            );
        }
        assert!(payload["aggregateCacheBudgetBytes"].as_u64().unwrap() > 0);
        assert!(payload["imageDecodeBudgetBytes"].as_u64().unwrap() > 0);
        assert!(payload["activeStreams"].as_u64().unwrap() >= 2);
    }

    // Cleanup registered proxy tokens
    if let Ok(proxy) = crate::media_io::stream_proxy::shared_stream_proxy().await {
        if let Some(t) = vid["result"]["proxyToken"].as_str() {
            proxy.unregister(t).await;
        }
        if let Some(t) = aud["result"]["proxyToken"].as_str() {
            proxy.unregister(t).await;
        }
    }
    srv.abort();
    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn settings_export_import_dry_run_migration_and_atomic_rollback() {
    let dir = std::env::temp_dir().join(format!(
        "luma_cfg_import_export_{}_{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db_path = dir.join("lib.db");
    let db = LibraryDb::open(&db_path).unwrap();
    let td = dir.join("thumbs");

    // 1. Apply battery profile and export snapshot
    let apply = dispatch_rpc_value(
        json!({ "id": 1, "method": "settings.apply_profile", "params": { "schemaVersion": 1, "profile": "battery" } }),
        &db,
        &td
    )
    .await;
    assert_eq!(apply["result"]["ok"], true);
    assert_eq!(apply["result"]["profile"], "battery");

    let exported = dispatch_rpc_value(
        json!({ "id": 2, "method": "settings.export", "params": {} }),
        &db,
        &td,
    )
    .await;
    assert_eq!(exported["result"]["ok"], true);
    assert_eq!(exported["result"]["schemaVersion"], 1);
    assert_eq!(exported["result"]["profile"], "battery");
    assert_eq!(exported["result"]["settings"]["localCacheMB"], 32);
    assert_eq!(exported["result"]["settings"]["enhanceEnabled"], false);

    // 2. Dry-run import of unversioned v0 config migrates aliases WITHOUT touching DB
    let dry = dispatch_rpc_value(
        json!({
            "id": 3,
            "method": "settings.import",
            "params": {
                "dryRun": true,
                "settings": {
                    "shaderPreset": "cfl",
                    "nightMode": "True",
                    "localCacheMB": 128,
                    "homeShell": "legacy"
                }
            }
        }),
        &db,
        &td,
    )
    .await;
    assert_eq!(dry["result"]["ok"], true);
    assert_eq!(dry["result"]["dryRun"], true);
    assert_eq!(dry["result"]["applied"], false);
    assert_eq!(dry["result"]["migrated"], true);
    assert_eq!(dry["result"]["migratedFrom"], 0);
    assert_eq!(
        dry["result"]["normalizedSettings"]["shaderPreset"],
        "chroma"
    );
    assert_eq!(dry["result"]["normalizedSettings"]["nightMode"], true);
    assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("32"));
    assert_eq!(db.get_setting("homeShell"), None);

    // 3. Invalid multi-field import returns structured per-field errors & performs ZERO writes
    let bad = dispatch_rpc_value(
        json!({
            "id": 4,
            "method": "settings.import",
            "params": {
                "schemaVersion": 1,
                "settings": {
                    "localCacheMB": 256,
                    "remoteCacheMB": 999999,
                    "shaderPreset": "imaginary",
                    "enhanceEnabled": true
                }
            }
        }),
        &db,
        &td,
    )
    .await;
    assert_eq!(bad["result"]["ok"], false);
    assert_eq!(bad["result"]["applied"], false);
    let errs = bad["result"]["fieldErrors"].as_array().unwrap();
    assert_eq!(errs.len(), 2);
    assert!(
        errs.iter()
            .any(|e| e["key"] == "remoteCacheMB" && e["code"] == "out_of_range")
    );
    assert!(
        errs.iter()
            .any(|e| e["key"] == "shaderPreset" && e["code"] == "invalid_choice")
    );
    assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("32"));
    assert_ne!(db.get_setting("enhanceEnabled").as_deref(), Some("1"));

    // 4. Future schemaVersion rejected cleanly without modifying DB
    let future = dispatch_rpc_value(
        json!({
            "id": 5,
            "method": "settings.import",
            "params": {
                "schemaVersion": 42,
                "settings": { "localCacheMB": 128 }
            }
        }),
        &db,
        &td,
    )
    .await;
    assert_eq!(future["result"]["ok"], false);
    assert_eq!(
        future["result"]["fieldErrors"][0]["code"],
        "unsupported_schema_version"
    );
    assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("32"));

    // 5. Real replace-mode v0 import commits atomically & updates enhanceEnabled
    let applied = dispatch_rpc_value(
        json!({
            "id": 6,
            "method": "settings.import",
            "params": {
                "mode": "replace",
                "settings": {
                    "shaderPreset": "anime4k-fast",
                    "enhanceEnabled": true,
                    "localCacheMB": 128,
                    "homeShell": "legacy"
                }
            }
        }),
        &db,
        &td,
    )
    .await;
    assert_eq!(applied["result"]["ok"], true);
    assert_eq!(applied["result"]["applied"], true);
    assert_eq!(applied["result"]["migrated"], true);
    assert_eq!(db.get_setting("shaderPreset").as_deref(), Some("artcnn"));
    assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("128"));
    assert_eq!(db.get_setting("homeShell").as_deref(), Some("legacy"));
    // Old battery-profile-only key cleared in replace mode
    assert_eq!(db.get_setting("remoteCacheMB"), None);
    assert_eq!(db.get_setting("enhanceEnabled").as_deref(), Some("1"));

    // 6. Round-trip exported document back into import cleanly
    let exp2 = dispatch_rpc_value(
        json!({ "id": 7, "method": "settings.export", "params": { "includeDefaults": false } }),
        &db,
        &td,
    )
    .await;
    let rt = dispatch_rpc_value(
        json!({
            "id": 8,
            "method": "settings.import",
            "params": {
                "mode": "replace",
                "document": exp2["result"]
            }
        }),
        &db,
        &td,
    )
    .await;
    assert_eq!(rt["result"]["ok"], true);
    assert_eq!(rt["result"]["migrated"], false);
    assert_eq!(db.get_setting("shaderPreset").as_deref(), Some("artcnn"));

    // 7. SQLite trigger abort mid-import (replace mode) rolls back atomically & preserves enhanceEnabled
    {
        let raw = rusqlite::Connection::open(&db_path).unwrap();
        raw.execute_batch(
            "CREATE TRIGGER reject_import_key BEFORE INSERT ON app_settings WHEN NEW.key = 'trigger_fail_key' BEGIN SELECT RAISE(ABORT, 'sqlite trigger rollback'); END;",
        )
        .unwrap();
    }
    let aborted = dispatch_rpc_value(
        json!({
            "id": 9,
            "method": "settings.import",
            "params": {
                "schemaVersion": 1,
                "mode": "replace",
                "settings": {
                    "localCacheMB": 32,
                    "enhanceEnabled": false,
                    "trigger_fail_key": "boom"
                }
            }
        }),
        &db,
        &td,
    )
    .await;
    assert_eq!(aborted["result"]["ok"], false);
    assert_eq!(aborted["result"]["applied"], false);
    assert_eq!(aborted["result"]["rolledBack"], true);
    // Existing settings AND enhanceEnabled remain intact after rolled-back replace import!
    assert_eq!(db.get_setting("shaderPreset").as_deref(), Some("artcnn"));
    assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("128"));
    assert_eq!(db.get_setting("enhanceEnabled").as_deref(), Some("1"));

    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
}

#[cfg(unix)]
#[tokio::test]
async fn shader_extension_lifecycle_rpcs_enforce_confinement_and_status_reporting() {
    use std::os::unix::fs::symlink;

    let dir = std::env::temp_dir().join(format!(
        "luma_ext_rpc_{}_{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let outside = std::env::temp_dir().join(format!(
        "luma_ext_outside_{}_{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&dir);
    let _ = std::fs::remove_dir_all(&outside);
    std::fs::create_dir_all(&dir).unwrap();
    std::fs::create_dir_all(&outside).unwrap();

    let db = LibraryDb::open(&dir.join("lib.db")).unwrap();
    let td = dir.join("thumbs");
    let shaders_dir = dir.join("shaders");
    std::fs::create_dir_all(&shaders_dir).unwrap();

    // Populate a valid extension, a shared shader extension, and a symlink escape attempt
    std::fs::write(shaders_dir.join("shared.glsl"), "//!HOOK MAIN\n").unwrap();
    std::fs::write(shaders_dir.join("private.glsl"), "//!HOOK MAIN\n").unwrap();
    std::fs::write(
        shaders_dir.join("local.keep.json"),
        r#"{"schemaVersion":1,"kind":"shader-chain","id":"local.keep","name":"Keep","permissions":["gpu-shader"],"shaders":["shared.glsl"]}"#,
    )
    .unwrap();
    std::fs::write(
        shaders_dir.join("local.drop.json"),
        r#"{"schemaVersion":1,"kind":"shader-chain","id":"local.drop","name":"Drop","permissions":["gpu-shader"],"shaders":["shared.glsl","private.glsl"]}"#,
    )
    .unwrap();
    let outside_manifest = outside.join("escape.json");
    std::fs::write(
        &outside_manifest,
        r#"{"schemaVersion":1,"kind":"shader-chain","id":"evil.escape","name":"Escape","permissions":["gpu-shader"],"shaders":["shared.glsl"]}"#,
    )
    .unwrap();
    symlink(&outside_manifest, shaders_dir.join("escape.json")).unwrap();

    // 1. Validate legitimate manifest
    let val_ok = dispatch_rpc_value(
        json!({ "id": 1, "method": "extensions.validate", "params": { "manifest": "local.keep.json" } }),
        &db,
        &td
    )
    .await;
    assert_eq!(val_ok["result"]["ok"], true);
    assert_eq!(val_ok["result"]["valid"], true);
    assert_eq!(val_ok["result"]["extension"]["id"], "local.keep");

    // 2. Validate symlink escape & traversal -> rejected
    let val_sym = dispatch_rpc_value(
        json!({ "id": 2, "method": "extensions.validate", "params": { "manifest": "escape.json" } }),
        &db,
        &td
    )
    .await;
    assert_eq!(val_sym["result"]["ok"], false);
    assert_eq!(val_sym["result"]["code"], "symlink_rejected");

    let val_trav = dispatch_rpc_value(
        json!({ "id": 3, "method": "extensions.validate", "params": { "manifest": "../escape.json" } }),
        &db,
        &td
    )
    .await;
    assert_eq!(val_trav["result"]["ok"], false);
    assert_eq!(val_trav["result"]["code"], "confinement_violation");

    // 3. Record compile_failed diagnostic status -> persists and surfaces in list & validate
    let rec_ok = dispatch_rpc_value(
        json!({
            "id": 4,
            "method": "extensions.record_status",
            "params": {
                "id": "local.keep",
                "manifestFile": "local.keep.json",
                "status": "compile_failed",
                "reason": "GLSL syntax error at line 12",
                "compileLog": "ERROR: 0:12: undeclared identifier 'foo'",
                "shaderFile": "shared.glsl"
            }
        }),
        &db,
        &td,
    )
    .await;
    assert_eq!(rec_ok["result"]["ok"], true);
    assert_eq!(rec_ok["result"]["status"], "compile_failed");

    let rec_bad = dispatch_rpc_value(
        json!({
            "id": 5,
            "method": "extensions.record_status",
            "params": { "id": "../bad", "status": "bogus_status" }
        }),
        &db,
        &td,
    )
    .await;
    assert_eq!(rec_bad["result"]["ok"], false);
    assert_eq!(
        rec_bad["result"]["fieldErrors"].as_array().unwrap().len(),
        2
    );

    // 4. List extensions -> 2 valid (with recorded compile_failed status) + 1 invalid symlink
    let listed =
        dispatch_rpc_value(json!({ "id": 6, "method": "extensions.list" }), &db, &td).await;
    assert_eq!(listed["result"]["ok"], true);
    assert_eq!(listed["result"]["extensions"].as_array().unwrap().len(), 2);
    assert_eq!(
        listed["result"]["invalidManifests"]
            .as_array()
            .unwrap()
            .len(),
        1
    );
    let keep_item = listed["result"]["extensions"]
        .as_array()
        .unwrap()
        .iter()
        .find(|e| e["id"] == "local.keep")
        .unwrap();
    assert_eq!(keep_item["status"], "compile_failed");
    assert_eq!(keep_item["failedShader"], "shared.glsl");

    // 5. Remove refuses symlink escape and leaves outside file intact
    let rem_sym = dispatch_rpc_value(
        json!({ "id": 7, "method": "extensions.remove", "params": { "manifest": "escape.json", "removeShaders": true } }),
        &db,
        &td
    )
    .await;
    assert_eq!(rem_sym["result"]["ok"], false);
    assert_eq!(rem_sym["result"]["code"], "symlink_rejected");
    assert!(outside_manifest.exists());

    // 6. Remove valid extension deletes unshared shader, preserves shared shader, records removed status
    let rem_ok = dispatch_rpc_value(
        json!({ "id": 8, "method": "extensions.remove", "params": { "id": "local.drop", "removeShaders": true } }),
        &db,
        &td
    )
    .await;
    assert_eq!(rem_ok["result"]["ok"], true);
    assert_eq!(rem_ok["result"]["removed"], true);
    assert_eq!(rem_ok["result"]["removedShaders"], json!(["private.glsl"]));
    assert_eq!(
        rem_ok["result"]["retainedSharedShaders"],
        json!(["shared.glsl"])
    );
    assert!(shaders_dir.join("shared.glsl").exists());
    assert!(!shaders_dir.join("private.glsl").exists());
    assert!(!shaders_dir.join("local.drop.json").exists());
    assert_eq!(
        db.get_extension_status("local.drop")
            .unwrap()
            .unwrap()
            .status,
        "removed"
    );

    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
    let _ = std::fs::remove_dir_all(&outside);
}

#[cfg(unix)]
#[tokio::test]
async fn qual_05_unix_socket_enforces_0700_dir_and_0600_socket() {
    use std::os::unix::fs::{PermissionsExt, symlink};

    let base = std::env::temp_dir().join(format!(
        "luma_qual05_sock_{}_{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&base);
    let sock_dir = base.join("run");
    std::fs::create_dir_all(&sock_dir).unwrap();
    // Start with overly permissive 0755 directory to verify tightening to 0700 before bind
    std::fs::set_permissions(&sock_dir, std::fs::Permissions::from_mode(0o755)).unwrap();

    let sock_path = sock_dir.join("lumacinema-hub.sock");
    let listener = bind_private_unix_socket(&sock_path).await.unwrap();

    let dir_mode = std::fs::symlink_metadata(&sock_dir)
        .unwrap()
        .permissions()
        .mode()
        & 0o777;
    let sock_mode = std::fs::symlink_metadata(&sock_path)
        .unwrap()
        .permissions()
        .mode()
        & 0o777;
    assert_eq!(
        dir_mode, 0o700,
        "socket parent dir must be tightened to 0700"
    );
    assert_eq!(sock_mode, 0o600, "Unix RPC socket must be 0600");

    // Second bind against a live listener must fail with AddrInUse
    let dup_err = bind_private_unix_socket(&sock_path).await.unwrap_err();
    assert_eq!(dup_err.kind(), std::io::ErrorKind::AddrInUse);
    drop(listener);

    // Symlink parent directory must be refused cleanly
    let sym_dir = base.join("sym_run");
    symlink(&sock_dir, &sym_dir).unwrap();
    let sym_err = bind_private_unix_socket(&sym_dir.join("hub.sock"))
        .await
        .unwrap_err();
    assert_eq!(sym_err.kind(), std::io::ErrorKind::PermissionDenied);

    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn subtitles_rpc_config_and_download_guardrails_never_leak_secrets() {
    let base = std::env::temp_dir().join(format!("luma_sub_rpc_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    std::fs::create_dir_all(&base).unwrap();
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&thumb_dir).unwrap();
    let db = LibraryDb::open(&base.join("library.db")).unwrap();

    // 1. Unconfigured public provider returns needsSetup prompt
    let search_resp = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 1,
            "method": "subtitles.search",
            "params": { "query": "Dune", "language": "zh", "provider": "opensubtitles" }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(search_resp["result"]["ok"], true);
    assert_eq!(search_resp["result"]["needsSetup"], true);
    assert!(
        !search_resp["result"]["setupMessage"]
            .as_str()
            .unwrap_or("")
            .is_empty()
    );

    // 2. Saving API key stores in keyring/memory and NEVER echoes key in config_get or settings.get
    let secret_key = "OS_RPC_NEVER_LEAK_KEY_777";
    let set_resp = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 2,
            "method": "subtitles.config_set",
            "params": { "apiKey": secret_key }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(set_resp["result"]["ok"], true);
    assert_eq!(set_resp["result"]["apiKeyConfigured"], true);
    assert!(!set_resp.to_string().contains(secret_key));

    let get_resp = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 3,
            "method": "subtitles.config_get",
            "params": {}
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(get_resp["result"]["apiKeyConfigured"], true);
    assert!(!get_resp.to_string().contains(secret_key));

    let settings_resp = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 4,
            "method": "settings.get",
            "params": {}
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert!(!settings_resp.to_string().contains(secret_key));
    assert!(!settings_resp.to_string().contains("_secret_ref:"));

    // 3. Path traversal & disallowed extensions are rejected immediately by subtitles.download
    let bad_dl = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 5,
            "method": "subtitles.download",
            "params": {
                "provider": "opensubtitles",
                "subtitleId": "123",
                "filename": "../../escape.srt",
                "format": "srt"
            }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(bad_dl["result"]["ok"], false);

    let bad_ext = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 6,
            "method": "subtitles.download",
            "params": {
                "provider": "opensubtitles",
                "subtitleId": "123",
                "filename": "payload.exe",
                "format": "exe"
            }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(bad_ext["result"]["ok"], false);

    // 4. OpenSubtitles SSRF download link must be rejected without writing any cache file
    let canary = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let canary_port = canary.local_addr().unwrap().port();
    let canary_hits = std::sync::Arc::new(std::sync::atomic::AtomicUsize::new(0));
    let canary_hits_c = canary_hits.clone();
    let canary_srv = tokio::spawn(async move {
        if let Ok((mut sock, _)) = canary.accept().await {
            canary_hits_c.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
            let _ = tokio::io::AsyncWriteExt::write_all(
                &mut sock,
                b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nevil",
            )
            .await;
        }
    });

    let os_api = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let os_api_port = os_api.local_addr().unwrap().port();
    let os_api_srv = tokio::spawn(async move {
        if let Ok((mut sock, _)) = os_api.accept().await {
            let mut buf = [0u8; 4096];
            let _ = tokio::io::AsyncReadExt::read(&mut sock, &mut buf).await;
            let body = format!(
                r#"{{"link":"http://127.0.0.1:{canary_port}/internal.srt","file_name":"internal.srt"}}"#
            );
            let resp = format!(
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                body.len(),
                body
            );
            let _ = tokio::io::AsyncWriteExt::write_all(&mut sock, resp.as_bytes()).await;
        }
    });

    db.set_setting(
        crate::providers::subtitles::OPENSUBTITLES_BASE_URL_SETTING,
        &format!("http://127.0.0.1:{os_api_port}"),
    )
    .unwrap();

    let ssrf_dl = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 7,
            "method": "subtitles.download",
            "params": {
                "provider": "opensubtitles",
                "subtitleId": "999",
                "filename": "internal.srt",
                "format": "srt"
            }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(ssrf_dl["result"]["ok"], false);
    let ssrf_err = ssrf_dl["result"]["error"].as_str().unwrap_or("");
    assert!(
        ssrf_err.contains("SSRF"),
        "Expected SSRF error from subtitles.download, got: {ssrf_err}"
    );
    assert!(!ssrf_dl.to_string().contains(secret_key));
    assert_eq!(
        canary_hits.load(std::sync::atomic::Ordering::SeqCst),
        0,
        "Canary must receive 0 hits on rejected subtitles.download"
    );
    let sub_cache_dir = thumb_dir.join("subtitles");
    let cached_entries = std::fs::read_dir(&sub_cache_dir)
        .map(|it| it.count())
        .unwrap_or(0);
    assert_eq!(
        cached_entries, 0,
        "Rejected subtitles.download must not write any cache file"
    );
    os_api_srv.abort();
    canary_srv.abort();

    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn history_save_non_blocking_remote_sync_debounces_and_never_stalls_local_write() {
    use std::sync::Mutex;
    use tokio::io::AsyncReadExt;
    use tokio::net::TcpListener;

    let pid = std::process::id();
    let base = std::env::temp_dir().join(format!("luma_history_remote_sync_{pid}"));
    let _ = std::fs::remove_dir_all(&base);
    std::fs::create_dir_all(&base).unwrap();
    let db = LibraryDb::open(&base.join("test.db")).unwrap();
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&thumb_dir).unwrap();

    // 1. Mock Jellyfin server that records playback sync POST requests
    let received: Arc<Mutex<Vec<String>>> = Arc::new(Mutex::new(Vec::new()));
    let rec_c = received.clone();
    let jf_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let jf_addr = jf_listener.local_addr().unwrap();
    let jf_srv = tokio::spawn(async move {
        loop {
            let Ok((mut sock, _)) = jf_listener.accept().await else {
                break;
            };
            let rec = rec_c.clone();
            tokio::spawn(async move {
                let mut buf = [0u8; 4096];
                let n = sock.read(&mut buf).await.unwrap_or(0);
                if n == 0 {
                    return;
                }
                let req = String::from_utf8_lossy(&buf[..n]).to_string();
                rec.lock().unwrap().push(req);
                let _ = sock
                    .write_all(
                        b"HTTP/1.1 204 No Content\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                    )
                    .await;
            });
        }
    });

    let jf_sid = db
        .add_source_ex(
            "Mock JF",
            "jellyfin",
            &format!("http://{jf_addr}"),
            "viewer",
            "SyncSecretTok1",
            false,
        )
        .unwrap()
        .id;

    let item_url = format!("http://{jf_addr}/Videos/item-sync-1/stream?static=true");

    // First save triggers Start event immediately
    let r1 = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 1,
            "method": "history.save",
            "params": {
                "path": item_url,
                "title": "Sync Test Movie",
                "position": 10.0,
                "duration": 1000.0,
                "sourceId": jf_sid,
                "completed": false
            }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(r1["result"]["ok"], true);
    assert_eq!(r1["result"]["remoteSyncScheduled"], true);

    // Immediate second save with small delta is debounced
    let r2 = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 2,
            "method": "history.save",
            "params": {
                "path": item_url,
                "title": "Sync Test Movie",
                "position": 12.0,
                "duration": 1000.0,
                "sourceId": jf_sid,
                "completed": false
            }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(r2["result"]["ok"], true);
    assert_eq!(r2["result"]["remoteSyncScheduled"], false);

    // Completed save bypasses debounce and posts Stopped
    let r3 = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 3,
            "method": "history.save",
            "params": {
                "path": item_url,
                "title": "Sync Test Movie",
                "position": 995.0,
                "duration": 1000.0,
                "sourceId": jf_sid,
                "completed": true
            }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(r3["result"]["ok"], true);
    assert_eq!(r3["result"]["remoteSyncScheduled"], true);

    // Wait briefly for spawned tasks to reach mock server
    let deadline = std::time::Instant::now() + Duration::from_secs(3);
    while received.lock().unwrap().len() < 2 && std::time::Instant::now() < deadline {
        tokio::time::sleep(Duration::from_millis(25)).await;
    }
    {
        let reqs = received.lock().unwrap();
        assert!(
            reqs.iter()
                .any(|r| r.starts_with("POST /Sessions/Playing HTTP/")),
            "Expected Start sync call, got: {reqs:?}"
        );
        assert!(
            reqs.iter()
                .any(|r| r.starts_with("POST /Sessions/Playing/Stopped HTTP/")),
            "Expected Stopped sync call, got: {reqs:?}"
        );
    }

    // 2. Stalled/hanging remote server must NEVER block history.save
    let hang_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let hang_addr = hang_listener.local_addr().unwrap();
    let hang_srv = tokio::spawn(async move {
        if let Ok((_sock, _)) = hang_listener.accept().await {
            tokio::time::sleep(Duration::from_secs(30)).await;
        }
    });
    let plex_sid = db
        .add_source_ex(
            "Hanging Plex",
            "plex",
            &format!("http://{hang_addr}"),
            "",
            "HangPlexTok",
            false,
        )
        .unwrap()
        .id;

    let t0 = std::time::Instant::now();
    let r_hang = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 4,
            "method": "history.save",
            "params": {
                "path": format!("http://{hang_addr}/library/parts/1/file.mkv?ratingKey=777"),
                "title": "Stalled Remote Film",
                "position": 42.0,
                "duration": 600.0,
                "sourceId": plex_sid,
                "completed": false
            }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    let elapsed = t0.elapsed();
    assert_eq!(r_hang["result"]["ok"], true);
    assert_eq!(r_hang["result"]["remoteSyncScheduled"], true);
    assert!(
        elapsed < Duration::from_secs(1),
        "history.save must not block on stalled remote server; took {elapsed:?}"
    );

    // 3. Read-only provider (WebDAV) does not schedule remote sync
    let dav_sid = db
        .add_source_ex(
            "ReadOnly WebDAV",
            "webdav",
            "http://127.0.0.1:9/dav",
            "u",
            "p",
            false,
        )
        .unwrap()
        .id;
    let r_dav = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 5,
            "method": "history.save",
            "params": {
                "path": "http://127.0.0.1:9/dav/movie.mkv",
                "title": "WebDAV Film",
                "position": 20.0,
                "duration": 500.0,
                "sourceId": dav_sid,
                "completed": false
            }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(r_dav["result"]["ok"], true);
    assert_eq!(r_dav["result"]["remoteSyncScheduled"], false);

    jf_srv.abort();
    hang_srv.abort();
    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn dialogue_index_rejects_directory_and_missing_file_on_two_thread_runtime() {
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let base = std::env::temp_dir().join(format!(
        "luma_dialogue_index_async_{}_{nanos}",
        std::process::id()
    ));
    let subdir = base.join("media_dir");
    let missing = base.join("missing.mkv");
    let valid_film = base.join("ValidFilm.mkv");
    let valid_srt = base.join("ValidFilm.en.srt");
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&subdir).unwrap();
    std::fs::write(&valid_film, b"dummy").unwrap();
    std::fs::write(
        &valid_srt,
        "1\n00:00:01,000 --> 00:00:03,000\nHello from async dialogue index.\n",
    )
    .unwrap();

    let db_path = base.join("library.db");
    let db = LibraryDb::open(&db_path).unwrap();

    // Insert a directory, a missing file, and a valid regular file into the DB for bulk indexing
    let make_item = |p: &Path, title: &str| crate::db::MediaItem {
        path: p.to_string_lossy().to_string(),
        title: title.to_string(),
        container: "mkv".to_string(),
        size_bytes: 128,
        folder_root: base.to_string_lossy().to_string(),
        ..Default::default()
    };
    db.batch_sync_folder(
        &base.to_string_lossy(),
        &[
            make_item(&subdir, "Directory Row"),
            make_item(&missing, "Missing Row"),
            make_item(&valid_film, "Valid Film"),
        ],
    )
    .unwrap();

    let rt = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .unwrap();

    rt.block_on(async {
        // Single-file mode must reject directories (unlike try_exists!) and missing files
        let dir_resp = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 1,
                "method": "dialogue.index",
                "params": { "mediaPath": subdir.to_string_lossy(), "allowEmbedded": false }
            })
            .to_string(),
            &db,
            &thumb_dir,
        )
        .await;
        assert_eq!(dir_resp["result"]["ok"], true);
        assert_eq!(dir_resp["result"]["failed"], 1);
        assert_eq!(dir_resp["result"]["indexed"], 0);
        assert_eq!(dir_resp["result"]["indexedCues"], 0);

        let missing_resp = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 2,
                "method": "dialogue.index",
                "params": { "mediaPath": missing.to_string_lossy(), "allowEmbedded": false }
            })
            .to_string(),
            &db,
            &thumb_dir,
        )
        .await;
        assert_eq!(missing_resp["result"]["ok"], true);
        assert_eq!(missing_resp["result"]["failed"], 1);
        assert_eq!(missing_resp["result"]["indexed"], 0);

        // Bulk mode must count directory + missing as failed (2) and index the valid file (1)
        let bulk_resp = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 3,
                "method": "dialogue.index",
                "params": { "allowEmbedded": false }
            })
            .to_string(),
            &db,
            &thumb_dir,
        )
        .await;
        assert_eq!(bulk_resp["result"]["ok"], true);
        assert_eq!(bulk_resp["result"]["totalScanned"], 3);
        assert_eq!(bulk_resp["result"]["failed"], 2);
        assert_eq!(bulk_resp["result"]["indexed"], 1);
        assert_eq!(bulk_resp["result"]["indexedCues"], 1);
    });

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn rpc_include_total_false_omits_total_for_library_and_history() {
    let base = std::env::temp_dir().join(format!(
        "luma-rpc-include-total-{}-{}",
        std::process::id(),
        chrono::Local::now().timestamp_nanos_opt().unwrap_or(0)
    ));
    let _ = std::fs::create_dir_all(&base);
    let db_path = base.join("library.db");
    let thumb_dir = base.join("thumbs");
    let _ = std::fs::create_dir_all(&thumb_dir);
    let db = LibraryDb::open(&db_path).unwrap();

    let items: Vec<crate::db::MediaItem> = (0..5)
        .map(|i| crate::db::MediaItem {
            path: format!("/vault/inc_{i}.mkv"),
            title: format!("Film {i}"),
            container: "mkv".to_string(),
            size_bytes: 1000 + i as i64 * 100,
            folder_root: "/vault".to_string(),
            ..Default::default()
        })
        .collect();
    db.batch_sync_folder("/vault", &items).unwrap();
    for item in &items {
        db.save_progress(&item.path, &item.title, 120.0, 3600.0, 0, false)
            .unwrap();
    }

    // library.list page 1 (default includeTotal=true) includes "total"
    let lib_p1 = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":1,"method":"library.list","params":{"limit":2,"summary":true}}).to_string(),
        &db,
        &thumb_dir
    )
    .await;
    assert_eq!(lib_p1["result"]["ok"], true);
    assert_eq!(lib_p1["result"]["total"], 5);
    assert_eq!(lib_p1["result"]["hasMore"], true);
    let lib_cursor = lib_p1["result"]["nextCursor"].clone();
    assert!(lib_cursor.is_object());

    // library.list page 2 (includeTotal=false) omits "total"
    let lib_p2 = dispatch_rpc(
        &json!({
            "jsonrpc":"2.0",
            "id":2,
            "method":"library.list",
            "params":{"limit":2,"summary":true,"cursor":lib_cursor,"includeTotal":false}
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(lib_p2["result"]["ok"], true);
    assert!(
        lib_p2["result"].get("total").is_none(),
        "library.list must omit total when includeTotal=false"
    );
    assert_eq!(lib_p2["result"]["items"].as_array().unwrap().len(), 2);
    assert_eq!(lib_p2["result"]["hasMore"], true);

    // history.list page 1 (default includeTotal=true) includes "total"
    let hist_p1 = dispatch_rpc(
        &json!({"jsonrpc":"2.0","id":3,"method":"history.list","params":{"limit":2,"summary":true}}).to_string(),
        &db,
        &thumb_dir
    )
    .await;
    assert_eq!(hist_p1["result"]["ok"], true);
    assert_eq!(hist_p1["result"]["total"], 5);
    assert_eq!(hist_p1["result"]["hasMore"], true);
    let hist_cursor = hist_p1["result"]["nextCursor"].clone();
    assert!(hist_cursor.is_object());

    // history.list page 2 (includeTotal=false) omits "total"
    let hist_p2 = dispatch_rpc(
        &json!({
            "jsonrpc":"2.0",
            "id":4,
            "method":"history.list",
            "params":{"limit":2,"summary":true,"cursor":hist_cursor,"includeTotal":false}
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(hist_p2["result"]["ok"], true);
    assert!(
        hist_p2["result"].get("total").is_none(),
        "history.list must omit total when includeTotal=false"
    );
    assert_eq!(hist_p2["result"]["items"].as_array().unwrap().len(), 2);
    assert_eq!(hist_p2["result"]["hasMore"], true);

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn api_iptv_keyset_pagination_meta_and_toggle_fav_roundtrip() {
    let pid = std::process::id();
    let db_path = std::env::temp_dir().join(format!("luma_api_iptv_keyset_{pid}.db"));
    let td = std::env::temp_dir().join(format!("luma_api_iptv_keyset_thumbs_{pid}"));
    let _ = std::fs::remove_file(&db_path);
    let db = LibraryDb::open(&db_path).unwrap();

    let m3u = "#EXTM3U x-tvg-url=\"https://epg.example.com/guide.xml\"\n\
               #EXTINF:-1 tvg-id=\"ch1\" catchup=\"default\" group-title=\"News\",News 1\n\
               http://example.com/1.m3u8\n\
               #EXTINF:-1 tvg-id=\"ch2\" catchup=\"shift\" group-title=\"News\",News 2\n\
               http://example.com/2.m3u8\n\
               #EXTINF:-1 tvg-id=\"ch3\" group-title=\"Sports\",Sports 1\n\
               http://example.com/3.m3u8\n\
               #EXTINF:-1 tvg-id=\"ch4\" group-title=\"Sports\",Sports 2\n\
               http://example.com/4.m3u8\n\
               #EXTINF:-1 tvg-id=\"ch5\" group-title=\"Cinema\",Cinema 1\n\
               http://example.com/5.m3u8\n";
    let imp = dispatch_rpc(
        &json!({ "jsonrpc": "2.0", "id": 1, "method": "iptv.import", "params": { "source": m3u } })
            .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(imp["result"]["imported"], 5);

    // 1. Empty params {} remains backward-compatible and returns groups, total, and full fields
    let empty_resp = dispatch_rpc(
        &json!({ "jsonrpc": "2.0", "id": 2, "method": "iptv.list", "params": {} }).to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(empty_resp["result"]["ok"], true);
    assert_eq!(empty_resp["result"]["total"], 5);
    assert_eq!(empty_resp["result"]["hasMore"], false);
    assert_eq!(
        empty_resp["result"]["channels"].as_array().unwrap().len(),
        5
    );
    assert!(empty_resp["result"]["groups"].as_array().unwrap().len() >= 4);
    let ch0 = &empty_resp["result"]["channels"][0];
    assert_eq!(ch0["tvgId"], "ch1");
    assert_eq!(ch0["epgUrl"], "https://epg.example.com/guide.xml");
    assert_eq!(ch0["catchup"], "default");

    // 2. limit=0 count-only call returns 0 channels, exact total, and hasMore=true
    let count_only = dispatch_rpc(
        &json!({ "jsonrpc": "2.0", "id": 3, "method": "iptv.list", "params": { "limit": 0 } })
            .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(count_only["result"]["ok"], true);
    assert_eq!(
        count_only["result"]["channels"].as_array().unwrap().len(),
        0
    );
    assert_eq!(count_only["result"]["total"], 5);
    assert_eq!(count_only["result"]["hasMore"], true);

    // 3. iptv.toggle_fav returns new isFavorite boolean state
    let ch5_id = empty_resp["result"]["channels"][4]["id"].as_i64().unwrap();
    let fav_on = dispatch_rpc(
        &json!({ "jsonrpc": "2.0", "id": 4, "method": "iptv.toggle_fav", "params": { "id": ch5_id } }).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(fav_on["result"]["ok"], true);
    assert_eq!(fav_on["result"]["isFavorite"], true);

    let fav_off = dispatch_rpc(
        &json!({ "jsonrpc": "2.0", "id": 5, "method": "iptv.toggle_fav", "params": { "id": ch5_id } }).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(fav_off["result"]["ok"], true);
    assert_eq!(fav_off["result"]["isFavorite"], false);

    // Re-favorite ch5 and ch3 so favorites sit before non-favorites
    let ch3_id = empty_resp["result"]["channels"][2]["id"].as_i64().unwrap();
    for cid in [ch5_id, ch3_id] {
        let r = dispatch_rpc(
            &json!({ "jsonrpc": "2.0", "id": 6, "method": "iptv.toggle_fav", "params": { "id": cid } }).to_string(),
            &db,
            &td
        )
        .await;
        assert_eq!(r["result"]["isFavorite"], true);
    }

    // 4. Keyset pagination with includeMeta=false on pages > 0 matches full list exactly
    let mut collected_ids: Vec<i64> = Vec::new();
    let p0 = dispatch_rpc(
        &json!({ "jsonrpc": "2.0", "id": 10, "method": "iptv.list", "params": { "limit": 2, "offset": 0, "includeMeta": true } }).to_string(),
        &db,
        &td
    )
    .await;
    assert_eq!(p0["result"]["total"], 5);
    assert!(p0["result"]["groups"].is_array());
    assert_eq!(p0["result"]["hasMore"], true);
    let p0_chs = p0["result"]["channels"].as_array().unwrap();
    assert_eq!(p0_chs.len(), 2);
    for c in p0_chs {
        collected_ids.push(c["id"].as_i64().unwrap());
    }

    let mut after_fav = p0_chs.last().unwrap()["isFavorite"].as_bool().unwrap();
    let mut after_id = p0_chs.last().unwrap()["id"].as_i64().unwrap();
    assert!(after_fav, "page 0 ends exactly on the last favorite");

    loop {
        let pn = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 11,
                "method": "iptv.list",
                "params": { "limit": 2, "afterFav": after_fav, "afterId": after_id, "includeMeta": false }
            })
            .to_string(),
            &db,
            &td
        )
        .await;
        assert_eq!(pn["result"]["ok"], true);
        assert!(pn["result"].get("groups").is_none());
        assert!(pn["result"].get("total").is_none());
        let chs = pn["result"]["channels"].as_array().unwrap();
        for c in chs {
            collected_ids.push(c["id"].as_i64().unwrap());
        }
        if !pn["result"]["hasMore"].as_bool().unwrap() {
            break;
        }
        after_fav = chs.last().unwrap()["isFavorite"].as_bool().unwrap();
        after_id = chs.last().unwrap()["id"].as_i64().unwrap();
    }

    let full = dispatch_rpc(
        &json!({ "jsonrpc": "2.0", "id": 12, "method": "iptv.list", "params": { "limit": 50, "offset": 0 } }).to_string(),
        &db,
        &td
    )
    .await;
    let expected_ids: Vec<i64> = full["result"]["channels"]
        .as_array()
        .unwrap()
        .iter()
        .map(|c| c["id"].as_i64().unwrap())
        .collect();
    assert_eq!(collected_ids, expected_ids);

    drop(db);
    let _ = std::fs::remove_file(&db_path);
    let _ = std::fs::remove_file(format!("{}-wal", db_path.to_string_lossy()));
    let _ = std::fs::remove_file(format!("{}-shm", db_path.to_string_lossy()));
}

#[tokio::test]
async fn library_scan_rpc_reports_depth_limited_and_complete_fields() {
    let base = std::env::temp_dir().join(format!(
        "luma_api_scan_depth_{}_{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&base);
    let deep_root = base.join("deep_lib");
    let deep_leaf = deep_root.join("d1/d2/d3/d4/d5/d6/d7/d8/d9");
    std::fs::create_dir_all(&deep_leaf).unwrap();
    std::fs::write(deep_root.join("Top.2024.mkv"), b"top_bytes").unwrap();
    std::fs::write(deep_leaf.join("Deep.2025.mkv"), b"deep_bytes").unwrap();

    let ok_root = base.join("ok_lib");
    let ok_leaf = ok_root.join("d1/d2/d3/d4/d5/d6/d7");
    std::fs::create_dir_all(&ok_leaf).unwrap();
    std::fs::write(ok_leaf.join("AtDepth8.2024.mkv"), b"ok_bytes").unwrap();

    let td = base.join("thumbs");
    let db = LibraryDb::open(&base.join("test.db")).unwrap();

    let deep_resp = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 101,
            "method": "library.scan",
            "params": { "path": deep_root.to_string_lossy() }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(deep_resp["result"]["ok"], false);
    assert_eq!(deep_resp["result"]["incomplete"], true);
    assert_eq!(deep_resp["result"]["depthLimited"], true);
    assert_eq!(deep_resp["result"]["depthLimitedDirs"], 1);
    assert!(
        !deep_resp["result"]["error"]
            .as_str()
            .unwrap_or("")
            .is_empty()
    );

    let ok_resp = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 102,
            "method": "library.scan",
            "params": { "path": ok_root.to_string_lossy() }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(ok_resp["result"]["ok"], true);
    assert_eq!(ok_resp["result"]["incomplete"], false);
    assert_eq!(ok_resp["result"]["depthLimited"], false);
    assert_eq!(ok_resp["result"]["depthLimitedDirs"], 0);

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}

fn baseline_similar_color(
    db: &LibraryDb,
    target_path: &str,
    target_hex: &str,
    limit: usize,
) -> Vec<crate::db::MediaItem> {
    let all = db.list_media_with_accent().unwrap();
    let seed_hex = if target_hex.starts_with('#') && target_hex.len() >= 7 {
        target_hex.to_string()
    } else {
        db.get_media_accent_by_path(target_path).unwrap_or_default()
    };
    if !seed_hex.starts_with('#') || seed_hex.len() < 7 {
        return Vec::new();
    }
    let mut scored: Vec<(f64, crate::db::MediaItem)> = all
        .into_iter()
        .filter(|m| {
            m.path != target_path && m.accent_color.starts_with('#') && m.accent_color.len() >= 7
        })
        .map(|m| {
            let d = scanner::subtitles::oklab_distance_hex(&seed_hex, &m.accent_color);
            (d, m)
        })
        .collect();
    scored.sort_by(|a, b| a.0.partial_cmp(&b.0).unwrap_or(std::cmp::Ordering::Equal));
    scored.into_iter().take(limit).map(|(_, m)| m).collect()
}

#[tokio::test]
async fn similar_color_topk_matches_baseline_and_skips_discarded_hydration() {
    let dir = std::env::temp_dir().join(format!(
        "luma_similar_color_topk_{}_{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db = LibraryDb::open(&dir.join("lib.db")).unwrap();
    let td = dir.join("thumbs");

    // Seed 1,250 local accented items including intentional color ties, extras,
    // and rich JSON columns (badges, genres, actors) to exercise tie-breaking and hydration.
    let mut items = Vec::with_capacity(1250);
    for i in 0..1250usize {
        let color = match i {
            // Exact seed color ties across normal films and an extra
            12 | 417 | 999 => "#d4a853".to_string(),
            // Near-seed ties
            50 | 750 => "#d5a954".to_string(),
            // Seed reference film itself
            600 => "#d4a853".to_string(),
            _ => {
                let r = ((i * 53 + 17) % 256) as u8;
                let g = ((i * 97 + 41) % 256) as u8;
                let b = ((i * 131 + 73) % 256) as u8;
                format!("#{r:02x}{g:02x}{b:02x}")
            }
        };
        items.push(crate::db::MediaItem {
            path: format!("/colorlib/film_{i:04}.mkv"),
            title: format!("Color Film {i:04}"),
            year: Some(1970 + (i % 55) as i32),
            container: "mkv".into(),
            badges: vec!["4K".into(), "HDR10".into(), "FLAC".into()],
            genres: vec!["Drama".into(), "Mystery".into()],
            actors: vec!["Lead One".into(), "Lead Two".into()],
            overview: format!("Detailed synopsis for film {i:04}"),
            size_bytes: 1_000_000 + i as i64,
            folder_root: "/colorlib".into(),
            is_extra: i == 999 || i % 37 == 0,
            accent_color: color,
            ..Default::default()
        });
    }
    db.batch_sync_folder("/colorlib", &items).unwrap();

    // Add remote accented item that must never appear in results
    db.batch_sync_folder(
        "__remote__",
        &[crate::db::MediaItem {
            path: "http://remote.example/exact.mkv".into(),
            title: "Remote Exact".into(),
            container: "mkv".into(),
            folder_root: "__remote__".into(),
            accent_color: "#d4a853".into(),
            ..Default::default()
        }],
    )
    .unwrap();

    let ref_path = "/colorlib/film_0600.mkv";

    // 1. Compare top-5 and top-24 by explicit hex and by reference path against baseline
    for (path_arg, hex_arg, limit) in [
        (ref_path, "#d4a853", 5usize),
        (ref_path, "", 5usize),
        ("", "#3388cc", 24usize),
        (ref_path, "#d4a853", 24usize),
    ] {
        let expected = baseline_similar_color(&db, path_arg, hex_arg, limit);

        crate::db::reset_map_media_row_calls();
        let actual = find_similar_color_media(&db, path_arg, hex_arg, limit).unwrap();
        let hydrated_rows = crate::db::map_media_row_calls();

        assert_eq!(
            hydrated_rows,
            actual.len(),
            "discarded candidate rows must never be passed through map_media_row"
        );
        assert_eq!(actual.len(), expected.len());
        let actual_ids: Vec<i64> = actual.iter().map(|m| m.id).collect();
        let expected_ids: Vec<i64> = expected.iter().map(|m| m.id).collect();
        assert_eq!(
            actual_ids, expected_ids,
            "top-K ranking/tie-breaking diverged for path={path_arg:?} hex={hex_arg:?} limit={limit}"
        );
        for (a, e) in actual.iter().zip(expected.iter()) {
            assert_eq!(a.path, e.path);
            assert_eq!(a.accent_color, e.accent_color);
            assert_eq!(a.badges, e.badges);
            assert_eq!(a.genres, e.genres);
            assert_eq!(a.actors, e.actors);
        }
    }

    // 2. Verify JSON-RPC `library.similar_color` response shape & exact parity
    let expected_rpc = baseline_similar_color(&db, ref_path, "#d4a853", 5);
    let rpc = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 91,
            "method": "library.similar_color",
            "params": { "path": ref_path, "hex": "#d4a853", "limit": 5 }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(rpc["result"]["ok"], true);
    let rpc_items = rpc["result"]["items"].as_array().unwrap();
    assert_eq!(rpc_items.len(), 5);
    for (got, exp) in rpc_items.iter().zip(expected_rpc.iter()) {
        assert_eq!(got["id"], exp.id);
        assert_eq!(got["path"], exp.path);
        assert_eq!(got["accentColor"], exp.accent_color);
    }

    // 3. Invalid seed returns empty without scanning/hydrating any rows
    crate::db::reset_map_media_row_calls();
    let empty = find_similar_color_media(&db, "/missing.mkv", "invalid", 5).unwrap();
    assert!(empty.is_empty());
    assert_eq!(crate::db::map_media_row_calls(), 0);

    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
#[ignore = "performance benchmark run manually with --release -- --ignored --nocapture"]
fn bench_similar_color_10k_before_vs_after() {
    let dir = std::env::temp_dir().join(format!(
        "luma_similar_color_bench10k_{}_{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db = LibraryDb::open(&dir.join("bench10k.db")).unwrap();

    let mut items = Vec::with_capacity(10_000);
    for i in 0..10_000usize {
        let r = ((i * 37 + 13) % 256) as u8;
        let g = ((i * 73 + 29) % 256) as u8;
        let b = ((i * 109 + 59) % 256) as u8;
        items.push(crate::db::MediaItem {
            path: format!("/bench10k/movie_{i:05}.mkv"),
            title: format!("Benchmark Cinema Title {i:05}"),
            year: Some(1960 + (i % 66) as i32),
            container: "mkv".into(),
            badges: vec![
                "4K".into(),
                "DV".into(),
                "HDR10+".into(),
                "ATMOS".into(),
                "HEVC".into(),
            ],
            genres: vec!["Drama".into(), "Thriller".into(), "Sci-Fi".into()],
            actors: vec![
                "Actor Alpha".into(),
                "Actor Beta".into(),
                "Actor Gamma".into(),
                "Actor Delta".into(),
            ],
            director: format!("Director {:03}", i % 200),
            studio: format!("Studio {:02}", i % 50),
            overview: format!(
                "An atmospheric feature film exploring memory, light, and color in chapter {i:05} with rich archival restoration notes."
            ),
            size_bytes: 25_000_000_000 + i as i64,
            folder_root: "/bench10k".into(),
            accent_color: format!("#{r:02x}{g:02x}{b:02x}"),
            ..Default::default()
        });
    }
    db.batch_sync_folder("/bench10k", &items).unwrap();

    let ref_path = "/bench10k/movie_04200.mkv";
    let seed_hex = "#d4a853";
    let limit = 5usize;
    let iters = 30usize;

    // Warmup & parity check
    let exp = baseline_similar_color(&db, ref_path, seed_hex, limit);
    let got = find_similar_color_media(&db, ref_path, seed_hex, limit).unwrap();
    assert_eq!(
        exp.iter().map(|m| m.id).collect::<Vec<_>>(),
        got.iter().map(|m| m.id).collect::<Vec<_>>()
    );

    let mut before_ms = Vec::with_capacity(iters);
    for _ in 0..iters {
        let t0 = std::time::Instant::now();
        let res = baseline_similar_color(&db, ref_path, seed_hex, limit);
        std::hint::black_box(&res);
        before_ms.push(t0.elapsed().as_secs_f64() * 1000.0);
    }

    let mut after_ms = Vec::with_capacity(iters);
    for _ in 0..iters {
        let t0 = std::time::Instant::now();
        let res = find_similar_color_media(&db, ref_path, seed_hex, limit).unwrap();
        std::hint::black_box(&res);
        after_ms.push(t0.elapsed().as_secs_f64() * 1000.0);
    }

    before_ms.sort_by(|a, b| a.total_cmp(b));
    after_ms.sort_by(|a, b| a.total_cmp(b));
    let before_med = before_ms[iters / 2];
    let after_med = after_ms[iters / 2];
    let before_mean = before_ms.iter().sum::<f64>() / iters as f64;
    let after_mean = after_ms.iter().sum::<f64>() / iters as f64;
    println!(
        "BENCH_10K_LIMIT_{limit}: before_median={before_med:.2}ms before_mean={before_mean:.2}ms | after_median={after_med:.2}ms after_mean={after_mean:.2}ms | speedup={:.2}x",
        before_med / after_med
    );

    drop(db);
    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn tickets_update_returns_resolved_accent_color() {
    let dir = std::env::temp_dir().join(format!(
        "luma_ticket_update_accent_test_{}",
        std::process::id()
    ));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db = LibraryDb::open(&dir.join("test.db")).unwrap();
    let td = dir.join("thumbs");
    std::fs::create_dir_all(&td).unwrap();

    let created = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 1,
            "method": "tickets.create",
            "params": {
                "path": "/movies/accent_demo.mkv",
                "title": "Accent Demo",
                "rating": 4,
                "note": "Initial"
            }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(created["result"]["ok"], true);
    let tid = created["result"]["ticket"]["id"].as_i64().unwrap();

    // 1. Explicit accentColor is echoed back alongside ok and updated
    let explicit = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 2,
            "method": "tickets.update",
            "params": {
                "id": tid,
                "note": "Explicit accent",
                "accentColor": "#2266aa"
            }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(explicit["result"]["ok"], true);
    assert_eq!(explicit["result"]["updated"], true);
    assert_eq!(explicit["result"]["accentColor"], "#2266aa");

    // 2. Updating note without stillPath/accentColor preserves ok and updated and omits accentColor
    let note_only = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 3,
            "method": "tickets.update",
            "params": {
                "id": tid,
                "note": "Note only"
            }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(note_only["result"]["ok"], true);
    assert_eq!(note_only["result"]["updated"], true);
    assert!(note_only["result"].get("accentColor").is_none());

    // 3. Updating stillPath with a real PNG still returns the extracted accentColor
    let png_path = td.join("solid_red.png");
    // Valid 1x1 solid red PNG (#ff0000)
    let png_bytes: &[u8] = &[
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44,
        0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00, 0x00, 0x90,
        0x77, 0x53, 0xDE, 0x00, 0x00, 0x00, 0x0C, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0xF8,
        0xCF, 0xC0, 0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0xC9, 0xFE, 0x92, 0xEF, 0x00, 0x00, 0x00,
        0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
    ];
    std::fs::write(&png_path, png_bytes).unwrap();
    let with_still = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 4,
            "method": "tickets.update",
            "params": {
                "id": tid,
                "stillPath": png_path.to_string_lossy()
            }
        })
        .to_string(),
        &db,
        &td,
    )
    .await;
    assert_eq!(with_still["result"]["ok"], true);
    assert_eq!(with_still["result"]["updated"], true);
    let extracted = with_still["result"]["accentColor"]
        .as_str()
        .expect("tickets.update with valid stillPath must return extracted accentColor");
    assert!(
        extracted.starts_with('#') && extracted.len() == 7,
        "Expected #rrggbb accentColor, got {extracted}"
    );

    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn idle_reclamation_runs_after_single_client_drain_and_library_scan() {
    let base = std::env::temp_dir().join(format!(
        "luma_idle_reclaim_test_{}_{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let media_dir = base.join("media");
    let thumb_dir = base.join("thumbs");
    let sock_dir = base.join("run");
    std::fs::create_dir_all(&media_dir).unwrap();
    std::fs::create_dir_all(&thumb_dir).unwrap();
    let db = LibraryDb::open(&base.join("library.db")).unwrap();

    // 1. Completed library.scan triggers post-work reclamation
    let before_scan = idle_reclaim_count();
    let scan_resp = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 1,
            "method": "library.scan",
            "params": { "path": media_dir.to_string_lossy() }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(scan_resp["result"]["ok"], true);
    assert!(
        idle_reclaim_count() > before_scan,
        "completed library.scan must trigger idle memory reclamation"
    );

    // 2. Single-client Unix RPC connection drain triggers idle reclamation without a 32-conn burst
    let sock_path = sock_dir.join("hub.sock");
    let srv = tokio::spawn(run_unix_rpc_server(
        sock_path.clone(),
        db.clone(),
        thumb_dir.clone().clone(),
    ));
    let mut client = None;
    for _ in 0..50 {
        if let Ok(stream) = UnixStream::connect(&sock_path).await {
            client = Some(stream);
            break;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    let mut stream = client.expect("connect to test Unix RPC server");
    let before_drain = idle_reclaim_count();
    stream
        .write_all(b"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"hub.ping\",\"params\":{}}\n")
        .await
        .unwrap();
    stream.flush().await.unwrap();
    let mut reader = BufReader::new(stream);
    let mut resp_line = String::new();
    reader.read_line(&mut resp_line).await.unwrap();
    assert!(resp_line.contains("\"status\":\"ok\""), "got: {resp_line}");
    // Drop the single client connection and wait for drain reclamation
    drop(reader);

    tokio::time::timeout(Duration::from_secs(3), async {
        while idle_reclaim_count() <= before_drain {
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    })
    .await
    .expect("single-client drain must trigger idle memory reclamation");

    srv.abort();
    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn test_inactivity_reclaim_runs_once_with_open_client_and_ignores_ping() {
    let base = std::env::temp_dir().join(format!(
        "luma_hub_inactivity_reclaim_{}",
        std::process::id()
    ));
    let _ = std::fs::remove_dir_all(&base);
    let thumb_dir = base.join("thumbs");
    let sock_dir = base.join("sock");
    std::fs::create_dir_all(&thumb_dir).unwrap();
    let db = LibraryDb::open(&base.join("library.db")).unwrap();

    let sock_path = sock_dir.join("hub.sock");
    let reclaim_count = Arc::new(AtomicUsize::new(0));
    let quiet_window = Duration::from_millis(140);
    let srv = tokio::spawn(run_unix_rpc_server_with_reclaim_delay(
        sock_path.clone(),
        db.clone(),
        thumb_dir.clone(),
        None,
        quiet_window,
        reclaim_count.clone(),
    ));

    let mut client = None;
    for _ in 0..50 {
        if let Ok(stream) = UnixStream::connect(&sock_path).await {
            client = Some(stream);
            break;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    let stream = client.expect("connect to test Unix RPC server");
    let mut reader = BufReader::new(stream);

    async fn send_rpc(reader: &mut BufReader<UnixStream>, id: u64, method: &str) -> String {
        let req = format!(
            "{{\"jsonrpc\":\"2.0\",\"id\":{id},\"method\":\"{method}\",\"params\":{{}}}}\n"
        );
        reader.get_mut().write_all(req.as_bytes()).await.unwrap();
        reader.get_mut().flush().await.unwrap();
        let mut resp_line = String::new();
        reader.read_line(&mut resp_line).await.unwrap();
        resp_line
    }

    // 1. Send a substantive RPC while keeping the persistent socket open.
    //    Send hub.ping mid-window: it must NOT prevent or reset the inactivity reclaim timer.
    let list_resp = send_rpc(&mut reader, 1, "library.list").await;
    assert!(list_resp.contains("\"items\""), "got: {list_resp}");
    assert_eq!(reclaim_count.load(Ordering::Acquire), 0);

    tokio::time::sleep(Duration::from_millis(60)).await;
    let ping_resp = send_rpc(&mut reader, 2, "hub.ping").await;
    assert!(ping_resp.contains("\"status\":\"ok\""), "got: {ping_resp}");

    // Reclaim should still fire on the original 140ms schedule even though hub.ping arrived at 60ms.
    tokio::time::timeout(Duration::from_millis(400), async {
        while reclaim_count.load(Ordering::Acquire) < 1 {
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    })
    .await
    .expect(
        "inactivity reclaim must run while persistent client stays connected and sends hub.ping",
    );
    assert_eq!(reclaim_count.load(Ordering::Acquire), 1);

    // 2. Staying completely idle (and sending another hub.ping) must NOT repeat reclaim.
    let ping_resp2 = send_rpc(&mut reader, 3, "hub.ping").await;
    assert!(
        ping_resp2.contains("\"status\":\"ok\""),
        "got: {ping_resp2}"
    );
    tokio::time::sleep(Duration::from_millis(260)).await;
    assert_eq!(
        reclaim_count.load(Ordering::Acquire),
        1,
        "inactivity reclaim must run exactly once until another substantive RPC arrives"
    );

    // 3. Another substantive RPC after reclaim arms a new debounced one-shot reclaim,
    //    and a follow-up substantive RPC before expiry debounces it cleanly.
    let _ = send_rpc(&mut reader, 4, "library.list").await;
    tokio::time::sleep(Duration::from_millis(70)).await;
    assert_eq!(
        reclaim_count.load(Ordering::Acquire),
        1,
        "reclaim must not fire before quiet window elapses"
    );
    let _ = send_rpc(&mut reader, 5, "library.list").await;
    tokio::time::sleep(Duration::from_millis(70)).await;
    assert_eq!(
        reclaim_count.load(Ordering::Acquire),
        1,
        "second substantive RPC must debounce the inactivity timer"
    );
    tokio::time::timeout(Duration::from_millis(400), async {
        while reclaim_count.load(Ordering::Acquire) < 2 {
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    })
    .await
    .expect("debounced inactivity reclaim must fire once after second substantive RPC settles");
    assert_eq!(reclaim_count.load(Ordering::Acquire), 2);

    // 4. Disconnecting after inactivity reclaim already ran must skip redundant drain reclaim.
    drop(reader);
    tokio::time::sleep(Duration::from_millis(180)).await;
    assert_eq!(
        reclaim_count.load(Ordering::Acquire),
        2,
        "connection drain must skip redundant reclaim when memory was already reclaimed since last substantive RPC"
    );

    // 5. Reconnect, send a substantive RPC, and disconnect immediately BEFORE quiet window:
    //    drain reclaim must run immediately and cancel the pending timer (total = 3, never 4).
    let stream2 = UnixStream::connect(&sock_path)
        .await
        .expect("reconnect to test Unix RPC server");
    let mut reader2 = BufReader::new(stream2);
    let _ = send_rpc(&mut reader2, 6, "library.list").await;
    drop(reader2);

    tokio::time::timeout(Duration::from_millis(400), async {
        while reclaim_count.load(Ordering::Acquire) < 3 {
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    })
    .await
    .expect("connection drain before quiet window must still trigger immediate reclaim");
    tokio::time::sleep(Duration::from_millis(240)).await;
    assert_eq!(
        reclaim_count.load(Ordering::Acquire),
        3,
        "pending inactivity timer must be cancelled on immediate drain reclaim"
    );

    srv.abort();
    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn subtitles_search_runs_providers_concurrently_with_deterministic_order() {
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::net::TcpListener;

    let base = std::env::temp_dir().join(format!("luma_sub_parallel_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    std::fs::create_dir_all(&base).unwrap();
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&thumb_dir).unwrap();
    let db = LibraryDb::open(&base.join("library.db")).unwrap();
    // Mock Jellyfin server: 200ms delay on both /Items and /RemoteSearch/Subtitles
    let jf_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let jf_addr = jf_listener.local_addr().unwrap();
    let jf_srv = tokio::spawn(async move {
        loop {
            let Ok((mut sock, _)) = jf_listener.accept().await else {
                break;
            };
            tokio::spawn(async move {
                let mut buf = [0u8; 4096];
                let n = sock.read(&mut buf).await.unwrap_or(0);
                if n == 0 {
                    return;
                }
                let raw = String::from_utf8_lossy(&buf[..n]);
                let path = raw
                    .lines()
                    .next()
                    .unwrap_or("")
                    .split_whitespace()
                    .nth(1)
                    .unwrap_or("/");
                tokio::time::sleep(Duration::from_millis(200)).await;
                let body = if path.starts_with("/Items?") {
                    json!({
                        "Items": [{
                            "Id": "item-par-1",
                            "Name": "Interstellar",
                            "MediaSources": [{
                                "Id": "ms-par-1",
                                "MediaStreams": [{
                                    "Type": "Subtitle",
                                    "Index": 1,
                                    "Codec": "subrip",
                                    "Language": "eng",
                                    "DisplayTitle": "Jellyfin External",
                                    "IsExternal": true,
                                    "IsForced": false
                                }]
                            }]
                        }]
                    })
                    .to_string()
                } else {
                    json!([{
                        "Id": "jf-rem-1",
                        "Name": "Interstellar JF Remote",
                        "Format": "srt",
                        "ThreeLetterISOLanguageName": "eng",
                        "DownloadCount": 100,
                        "CommunityRating": 5.0,
                        "IsHashMatch": false
                    }])
                    .to_string()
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

    // Mock OpenSubtitles server: configurable delay via AtomicU64 (initially 200ms)
    let os_delay_ms = Arc::new(std::sync::atomic::AtomicU64::new(200));
    let os_delay_c = Arc::clone(&os_delay_ms);
    let os_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let os_addr = os_listener.local_addr().unwrap();
    let os_srv = tokio::spawn(async move {
        loop {
            let Ok((mut sock, _)) = os_listener.accept().await else {
                break;
            };
            let delay = os_delay_c.load(Ordering::Relaxed);
            tokio::spawn(async move {
                let mut buf = [0u8; 4096];
                let n = sock.read(&mut buf).await.unwrap_or(0);
                if n == 0 {
                    return;
                }
                tokio::time::sleep(Duration::from_millis(delay)).await;
                let body = json!({
                    "data": [{
                        "id": "os-sub-1",
                        "attributes": {
                            "language": "en",
                            "release": "Interstellar.2014.1080p",
                            "download_count": 2000,
                            "ratings": 9.0,
                            "moviehash_match": true,
                            "hearing_impaired": false,
                            "foreign_parts_only": false,
                            "files": [{
                                "file_id": 9991,
                                "file_name": "Interstellar.2014.1080p.srt"
                            }]
                        }
                    }]
                })
                .to_string();
                let resp = format!(
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                    body.len(),
                    body
                );
                let _ = sock.write_all(resp.as_bytes()).await;
            });
        }
    });

    let jf_sid = db
        .add_source_ex(
            "Mock JF Sub",
            "jellyfin",
            &format!("http://{jf_addr}"),
            "viewer",
            "JfSubSecret1",
            false,
        )
        .unwrap()
        .id;
    let jf_src = db.get_source(jf_sid).unwrap();

    let make_providers = || -> Vec<Box<dyn crate::providers::subtitles::SubtitleProvider>> {
        vec![
            Box::new(crate::providers::subtitles::JellyfinEmbySubtitleProvider {
                source: jf_src.clone(),
            }),
            Box::new(
                crate::providers::subtitles::OpenSubtitlesProvider::new_local_fixture(
                    format!("http://{os_addr}"),
                    Some("MockOsApiKey123".to_string()),
                ),
            ),
        ]
    };

    let search_req = crate::providers::subtitles::SubtitleSearchRequest {
        query: "Interstellar".to_string(),
        language: "en".to_string(),
        media_path: String::new(),
        season: None,
        episode: None,
        movie_hash: None,
        item_id: Some("item-par-1".to_string()),
        limit: 20,
    };

    // 1. Both providers delayed by 200ms -> parallel fan-out finishes in < 320ms
    let started = std::time::Instant::now();
    let outcomes = subtitles::search_subtitle_providers(make_providers(), search_req.clone()).await;
    let elapsed = started.elapsed();

    assert!(
        elapsed < Duration::from_millis(320),
        "Expected concurrent subtitles.search across two 200ms providers to finish in < 320ms, took {elapsed:?}"
    );

    let provider_ids: Vec<&str> = outcomes.iter().map(|p| p.provider.as_str()).collect();
    assert_eq!(provider_ids, vec!["jellyfin", "opensubtitles"]);

    let mut results: Vec<_> = outcomes.into_iter().flat_map(|o| o.candidates).collect();
    results.sort_by(|a, b| {
        b.score
            .partial_cmp(&a.score)
            .unwrap_or(std::cmp::Ordering::Equal)
            .then_with(|| b.download_count.cmp(&a.download_count))
    });
    assert_eq!(results.len(), 3);
    let ids_first_run: Vec<String> = results.iter().map(|c| c.id.clone()).collect();
    assert_eq!(ids_first_run[0], "stream:ms-par-1:1"); // score 120.0
    assert_eq!(ids_first_run[1], "9991"); // OpenSubtitles hash match + downloads + rating (~109.0)
    assert_eq!(ids_first_run[2], "remote:jf-rem-1"); // Jellyfin remote (~86.0)

    // 2. Make OpenSubtitles finish much faster (20ms) than Jellyfin (200ms):
    //    providers metadata order and sorted candidate IDs must remain identical.
    os_delay_ms.store(20, Ordering::Relaxed);
    let outcomes2 = subtitles::search_subtitle_providers(make_providers(), search_req).await;
    let provider_ids2: Vec<&str> = outcomes2.iter().map(|p| p.provider.as_str()).collect();
    assert_eq!(provider_ids2, vec!["jellyfin", "opensubtitles"]);
    let mut results2: Vec<_> = outcomes2.into_iter().flat_map(|o| o.candidates).collect();
    results2.sort_by(|a, b| {
        b.score
            .partial_cmp(&a.score)
            .unwrap_or(std::cmp::Ordering::Equal)
            .then_with(|| b.download_count.cmp(&a.download_count))
    });
    let ids_second_run: Vec<String> = results2.iter().map(|c| c.id.clone()).collect();
    assert_eq!(ids_second_run, ids_first_run);

    jf_srv.abort();
    os_srv.abort();
    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn refresh_epg_feeds_bounds_concurrency_to_four_and_beats_sequential() {
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::net::TcpListener;

    let base = std::env::temp_dir().join(format!("luma_epg_parallel_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    std::fs::create_dir_all(&base).unwrap();
    let db = LibraryDb::open(&base.join("library.db")).unwrap();

    let now = chrono::Utc::now();
    let start_str = (now - chrono::Duration::minutes(10))
        .format("%Y%m%d%H%M%S +0000")
        .to_string();
    let stop_str = (now + chrono::Duration::minutes(50))
        .format("%Y%m%d%H%M%S +0000")
        .to_string();

    let in_flight = Arc::new(AtomicUsize::new(0));
    let peak_in_flight = Arc::new(AtomicUsize::new(0));
    let in_flight_c = Arc::clone(&in_flight);
    let peak_c = Arc::clone(&peak_in_flight);

    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();

    let srv = tokio::spawn(async move {
        loop {
            let Ok((mut sock, _)) = listener.accept().await else {
                break;
            };
            let cur = Arc::clone(&in_flight_c);
            let peak = Arc::clone(&peak_c);
            let start = start_str.clone();
            let stop = stop_str.clone();
            tokio::spawn(async move {
                let mut buf = [0u8; 4096];
                let n = sock.read(&mut buf).await.unwrap_or(0);
                if n == 0 {
                    return;
                }
                let raw = String::from_utf8_lossy(&buf[..n]);
                let path = raw
                    .lines()
                    .next()
                    .unwrap_or("")
                    .split_whitespace()
                    .nth(1)
                    .unwrap_or("/");

                let active = cur.fetch_add(1, Ordering::SeqCst) + 1;
                peak.fetch_max(active, Ordering::SeqCst);
                tokio::time::sleep(Duration::from_millis(150)).await;
                cur.fetch_sub(1, Ordering::SeqCst);

                let resp = if path.contains("fail") {
                    "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".to_string()
                } else {
                    let feed_id = path.trim_start_matches("/epg/").trim_end_matches(".xml");
                    let body = format!(
                        r#"<?xml version="1.0" encoding="UTF-8"?>
<tv>
  <programme start="{start}" stop="{stop}" channel="ch_{feed_id}">
    <title>Show {feed_id}</title>
  </programme>
</tv>"#
                    );
                    format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: application/xml\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                        body.len(),
                        body
                    )
                };
                let _ = sock.write_all(resp.as_bytes()).await;
            });
        }
    });

    let client = reqwest::Client::builder()
        .no_proxy()
        .timeout(Duration::from_secs(5))
        .build()
        .unwrap();

    let urls: Vec<String> = (0..8)
        .map(|i| format!("http://{addr}/epg/{i}.xml"))
        .collect();

    let client_c = client.clone();
    let started = std::time::Instant::now();
    let res = iptv::refresh_epg_feeds_with_fetcher(db.clone(), urls, move |url| {
        let http = client_c.clone();
        async move {
            let resp = http.get(&url).send().await.map_err(|e| e.to_string())?;
            if !resp.status().is_success() {
                return Err(format!("HTTP {}", resp.status()));
            }
            resp.text().await.map_err(|e| e.to_string())
        }
    })
    .await;
    let elapsed = started.elapsed();

    assert_eq!(res["ok"], true);
    assert_eq!(res["feedsAttempted"], 8);
    assert_eq!(res["feedsSucceeded"], 8);
    assert_eq!(res["programsStored"], 8);
    assert_eq!(res["errors"].as_array().unwrap().len(), 0);
    assert_eq!(res["error"], "");

    let peak = peak_in_flight.load(Ordering::SeqCst);
    assert!(
        peak <= 4,
        "Expected EPG concurrency to be capped at 4, observed peak {peak}"
    );
    assert!(
        peak >= 2,
        "Expected concurrent EPG fetches (peak >= 2), observed peak {peak}"
    );
    assert!(
        elapsed < Duration::from_millis(500),
        "Expected 8 x 150ms EPG feeds with cap 4 to finish in < 500ms (sequential >= 1200ms), took {elapsed:?}"
    );

    // Partial failure test: verifies feedsAttempted/feedsSucceeded/programsStored/errors/error
    let mixed_urls = vec![
        format!("http://{addr}/epg/ok_a.xml"),
        format!("http://{addr}/epg/fail_b.xml"),
        format!("http://{addr}/epg/ok_c.xml"),
    ];
    let mixed_res = iptv::refresh_epg_feeds_with_fetcher(db.clone(), mixed_urls, move |url| {
        let http = client.clone();
        async move {
            let resp = http.get(&url).send().await.map_err(|e| e.to_string())?;
            if !resp.status().is_success() {
                return Err(format!("HTTP {}", resp.status()));
            }
            resp.text().await.map_err(|e| e.to_string())
        }
    })
    .await;
    assert_eq!(mixed_res["ok"], true);
    assert_eq!(mixed_res["feedsAttempted"], 3);
    assert_eq!(mixed_res["feedsSucceeded"], 2);
    assert_eq!(mixed_res["programsStored"], 2);
    assert_eq!(mixed_res["errors"].as_array().unwrap().len(), 1);
    assert_eq!(mixed_res["error"], "");

    srv.abort();
    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn unix_rpc_socket_binds_before_post_bind_enrichment_runs() {
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let base = std::env::temp_dir().join(format!("luma_bind_order_{}_{nanos}", std::process::id()));
    let sock_dir = base.join("run");
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&sock_dir).unwrap();
    std::fs::create_dir_all(&thumb_dir).unwrap();
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        std::fs::set_permissions(&sock_dir, std::fs::Permissions::from_mode(0o700)).unwrap();
    }

    let db = LibraryDb::open(&base.join("library.db")).unwrap();
    let sock_path = sock_dir.join("hub.sock");

    let (ready_tx, ready_rx) = tokio::sync::oneshot::channel();
    let enrichment_ran = Arc::new(AtomicBool::new(false));
    let sock_was_bound = Arc::new(AtomicBool::new(false));
    let enrichment_ran_bg = enrichment_ran.clone();
    let sock_was_bound_bg = sock_was_bound.clone();
    let sock_check = sock_path.clone();

    let post_bind = spawn_post_bind_task(ready_rx, Duration::from_millis(80), move || {
        sock_was_bound_bg.store(sock_check.exists(), Ordering::SeqCst);
        enrichment_ran_bg.store(true, Ordering::SeqCst);
    });

    let srv = tokio::spawn(run_unix_rpc_server_with_ready(
        sock_path.clone(),
        db.clone(),
        thumb_dir.clone(),
        Some(ready_tx),
    ));

    // Wait for the Unix RPC socket to accept connections
    let mut client = None;
    for _ in 0..50 {
        if let Ok(stream) = UnixStream::connect(&sock_path).await {
            client = Some(stream);
            break;
        }
        tokio::time::sleep(Duration::from_millis(5)).await;
    }
    let mut stream = client.expect("connect to test Unix RPC server");

    // Immediately after bind, initial RPC must succeed before delayed enrichment starts
    assert!(
        !enrichment_ran.load(Ordering::SeqCst),
        "post-bind enrichment must not run before the post-ready delay expires"
    );
    stream
        .write_all(b"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"hub.ping\",\"params\":{}}\n")
        .await
        .unwrap();
    stream.flush().await.unwrap();
    let mut reader = BufReader::new(stream);
    let mut resp_line = String::new();
    reader.read_line(&mut resp_line).await.unwrap();
    assert!(resp_line.contains("\"status\":\"ok\""), "got: {resp_line}");
    drop(reader);

    // After the short post-ready delay, enrichment runs with the socket already bound
    tokio::time::timeout(Duration::from_secs(2), async {
        while !enrichment_ran.load(Ordering::SeqCst) {
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    })
    .await
    .expect("post-bind enrichment task must run after socket bind");
    assert!(
        sock_was_bound.load(Ordering::SeqCst),
        "Unix RPC socket must exist when post-bind enrichment executes"
    );

    // Second server attempting to bind the same live socket must fail without firing enrichment
    let (fail_tx, fail_rx) = tokio::sync::oneshot::channel();
    let fail_enrichment_ran = Arc::new(AtomicBool::new(false));
    let fail_flag = fail_enrichment_ran.clone();
    let fail_post = spawn_post_bind_task(fail_rx, Duration::ZERO, move || {
        fail_flag.store(true, Ordering::SeqCst);
    });
    let bind_err = run_unix_rpc_server_with_ready(
        sock_path.clone(),
        db.clone(),
        thumb_dir.clone(),
        Some(fail_tx),
    )
    .await;
    assert!(bind_err.is_err(), "duplicate live socket bind must fail");
    fail_post.await.unwrap();
    assert!(
        !fail_enrichment_ran.load(Ordering::SeqCst),
        "post-bind enrichment must not run if Unix RPC socket bind fails"
    );

    post_bind.abort();
    srv.abort();
    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn api_subtitles_config_set_rejects_private_or_loopback_base_url() {
    let base = std::env::temp_dir().join(format!("luma_api_sub_ssrf_cfg_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&thumb_dir).unwrap();
    let db = LibraryDb::open(&base.join("library.db")).unwrap();

    for blocked in [
        "http://127.0.0.1:8080",
        "http://localhost:9000",
        "http://[::1]:8080",
        "http://10.0.0.1",
        "http://192.168.1.10",
        "http://169.254.169.254",
        "http://nas.local",
        "file:///etc/passwd",
    ] {
        let resp = dispatch_rpc(
            &json!({
                "jsonrpc": "2.0",
                "id": 1,
                "method": "subtitles.config_set",
                "params": { "baseUrl": blocked }
            })
            .to_string(),
            &db,
            &thumb_dir,
        )
        .await;
        assert_eq!(
            resp["result"]["ok"], false,
            "subtitles.config_set must reject {blocked}: {resp}"
        );
    }

    // Valid public HTTPS URL succeeds
    let ok_resp = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 2,
            "method": "subtitles.config_set",
            "params": { "baseUrl": "https://api.opensubtitles.com" }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(ok_resp["result"]["ok"], true);
    assert_eq!(
        ok_resp["result"]["baseUrl"],
        "https://api.opensubtitles.com"
    );

    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn api_iptv_import_and_list_strip_crlf_and_nul_headers() {
    let base = std::env::temp_dir().join(format!("luma_api_iptv_hdr_clean_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&thumb_dir).unwrap();
    let db = LibraryDb::open(&base.join("library.db")).unwrap();

    let m3u = concat!(
        "#EXTM3U\n",
        "#EXTINF:-1,Inert Test Channel\n",
        "#KODIPROP:inputstream.adaptive.stream_headers=",
        "User-Agent=Mozilla%2F5.0%20(KHTML%2C%20like%20Gecko)%0D%0AX-Inert-Header%3A%201%00&",
        "Referer=https%3A%2F%2Fexample.invalid%2F%0D%0AX-Ref%3A%201\n",
        "http://198.51.100.10/inert.m3u8\n"
    );

    let imp = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 1,
            "method": "iptv.import",
            "params": { "source": m3u }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(imp["result"]["ok"], true);
    assert_eq!(imp["result"]["imported"], 1);

    let listed = dispatch_rpc(
        &json!({
            "jsonrpc": "2.0",
            "id": 2,
            "method": "iptv.list",
            "params": { "limit": 10 }
        })
        .to_string(),
        &db,
        &thumb_dir,
    )
    .await;
    assert_eq!(listed["result"]["ok"], true);
    let ch = &listed["result"]["channels"][0];
    let ua = ch["userAgent"].as_str().unwrap();
    let rf = ch["referrer"].as_str().unwrap();
    assert!(
        !ua.chars().any(char::is_control),
        "UA had control chars: {ua:?}"
    );
    assert!(
        !rf.chars().any(char::is_control),
        "Ref had control chars: {rf:?}"
    );
    assert!(
        ua.contains("(KHTML, like Gecko)"),
        "Valid comma in UA must remain intact: {ua}"
    );

    let _ = std::fs::remove_dir_all(&base);
}
