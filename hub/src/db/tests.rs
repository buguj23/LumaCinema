use super::*;

fn cleanup_db(p: &std::path::Path) {
    let _ = std::fs::remove_file(p);
    let s = p.to_string_lossy();
    let _ = std::fs::remove_file(format!("{s}-wal"));
    let _ = std::fs::remove_file(format!("{s}-shm"));
}

fn temp_db(tag: &str) -> (LibraryDb, std::path::PathBuf) {
    let p = std::env::temp_dir().join(format!("luma_db_test_{tag}_{}.db", std::process::id()));
    cleanup_db(&p);
    let db = LibraryDb::open(&p).expect("open db");
    (db, p)
}

#[test]
fn fts5_10k_rows_uses_virtual_table_index_not_full_scan() {
    let (db, path) = temp_db("fts10k");
    let mut items = Vec::with_capacity(10_000);
    for i in 0..10_000 {
        items.push(MediaItem {
            id: 0,
            path: format!("/media/movies/Movie_{i:05}.mkv"),
            title: if i == 7777 {
                "Interstellar Quantum Odyssey".into()
            } else {
                format!("Sample Film Number {i}")
            },
            year: Some(2020),
            season_episode: if i == 8888 {
                Some("S03E09".into())
            } else {
                None
            },
            container: "mkv".into(),
            badges: if i == 7777 {
                vec!["4K".into(), "DV".into()]
            } else {
                vec!["1080P".into()]
            },
            size_bytes: 1000,
            resume_sec: 0.0,
            duration_sec: 7200.0,
            progress: 0.0,
            is_favorite: false,
            is_watched: false,
            last_played_at: None,
            folder_root: "/media/movies".into(),
            poster_path: String::new(),
            backdrop_path: String::new(),
            source_id: 0,
            is_extra: false,
            ..Default::default()
        });
    }
    db.batch_sync_folder("/media/movies", &items).unwrap();

    let plan = db.explain_search_plan("Interstellar").unwrap();
    let joined = plan.join(" | ");
    assert!(
        joined.contains("VIRTUAL TABLE INDEX")
            && joined.contains("SEARCH m USING INTEGER PRIMARY KEY"),
        "Expected FTS5 virtual table index scan, got: {joined}"
    );
    assert!(
        !joined.contains("SCAN m"),
        "Unexpected full scan of media_items: {joined}"
    );

    let hits = db
        .list_media(Some("Interstellar"), None, None, 50, 0)
        .unwrap();
    assert_eq!(hits.len(), 1);
    assert_eq!(hits[0].title, "Interstellar Quantum Odyssey");

    let ep_hits = db.list_media(Some("S03E09"), None, None, 50, 0).unwrap();
    assert_eq!(ep_hits.len(), 1);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn live_stream_with_query_params_blocked_and_eof_resets_resume() {
    let (db, path) = temp_db("live_eof");
    db.save_progress(
        "http://iptv.test/live/ch1.m3u8?token=xyz999",
        "Live CH1",
        45.0,
        3600.0,
        0,
        false,
    )
    .unwrap();
    assert_eq!(
        db.item_count(),
        0,
        "Live stream with ?token polluted media_items!"
    );

    // Natural EOF passes position=0.0 with completed=true -> MUST mark is_watched=true and resume_sec=0.0!
    db.save_progress("/media/film.mkv", "Film", 0.0, 10.0, 0, true)
        .unwrap();
    let hist = db.list_history().unwrap();
    assert_eq!(hist.len(), 1);
    assert_eq!(
        hist[0].resume_sec, 0.0,
        "EOF should reset resume_sec to 0.0"
    );
    assert!(
        hist[0].is_watched,
        "Natural EOF with completed=true MUST mark watched!"
    );

    // Remote NAS stream appears in history, but NEVER pollutes local library wall / Hero!
    db.save_progress(
        "http://192.168.1.5:5244/dav/RemoteFilm.mkv",
        "Remote NAS 4K",
        120.0,
        3600.0,
        2,
        false,
    )
    .unwrap();
    let lib = db.list_media(None, None, None, 50, 0).unwrap();
    assert!(
        !lib.iter().any(|m| m.path.contains("RemoteFilm.mkv")),
        "Remote playback history MUST NOT pollute local library wall!"
    );
    let hist2 = db.list_history().unwrap();
    assert!(hist2.iter().any(|m| m.path.contains("RemoteFilm.mkv")));

    // Credential redaction strips user:pass@ and api_key=
    let cleaned = redact_url_credentials(
        "https://admin:hunter2@nas.local:5244/dav/a.mkv?api_key=abc&static=true",
    );
    assert_eq!(cleaned, "https://nas.local:5244/dav/a.mkv?static=true");

    drop(db);
    cleanup_db(&path);
}

#[test]
fn fts5_hyphenated_and_mixed_cjk_badge_queries_hit_without_parent_dir_leak() {
    let (db, path) = temp_db("fts_hyphen_cjk");
    let make = |p: &str, t: &str, badges: Vec<&str>, extra: bool| MediaItem {
        id: 0,
        path: p.into(),
        title: t.into(),
        year: Some(2023),
        season_episode: None,
        container: "mkv".into(),
        badges: badges.into_iter().map(str::to_string).collect(),
        size_bytes: 100,
        resume_sec: 0.0,
        duration_sec: 120.0,
        progress: 0.0,
        is_favorite: false,
        is_watched: false,
        last_played_at: None,
        folder_root: "/movies".into(),
        poster_path: String::new(),
        backdrop_path: String::new(),
        source_id: 0,
        is_extra: extra,
        ..Default::default()
    };
    let items = vec![
        make(
            "/movies/Spider-Man.Across.the.Spider-Verse.2023.mkv",
            "Spider-Man Across the Spider-Verse",
            vec!["4K", "HDR"],
            false,
        ),
        make("/movies/WALL-E.2008.mkv", "WALL-E", vec!["1080P"], false),
        make(
            "/movies/流浪地球2.2023.2160p.HDR.mkv",
            "流浪地球2",
            vec!["4K", "HDR"],
            false,
        ),
        make(
            "/movies/[H-Enc] Chou Kaguya-hime! (BDRip 1080p HEVC FLAC)/Chou Kaguya-hime!.mkv",
            "Chou Kaguya-hime!",
            vec!["1080P", "HEVC", "FLAC"],
            false,
        ),
        make(
            "/movies/[H-Enc] Chou Kaguya-hime! (BDRip 1080p HEVC FLAC)/Extra/Menu.mkv",
            "Menu",
            vec![],
            true,
        ),
    ];
    db.batch_sync_folder("/movies", &items).unwrap();

    assert_eq!(
        db.list_media(Some("Spider-Man"), None, None, 50, 0)
            .unwrap()
            .len(),
        1
    );
    assert_eq!(
        db.list_media(Some("WALL-E"), None, None, 50, 0)
            .unwrap()
            .len(),
        1
    );
    assert_eq!(
        db.list_media(Some("地球 4K"), None, None, 50, 0)
            .unwrap()
            .len(),
        1
    );

    // Searching "FLAC" must hit ONLY the main film, NEVER Extra/Menu.mkv via parent dir name!
    let flac_hits = db.list_media(Some("FLAC"), None, None, 50, 0).unwrap();
    assert_eq!(
        flac_hits.len(),
        1,
        "Parent directory name leaked into Extra/Menu.mkv search: {flac_hits:?}"
    );
    assert_eq!(flac_hits[0].title, "Chou Kaguya-hime!");

    drop(db);
    cleanup_db(&path);
}

#[test]
fn folder_bookmark_escapes_wildcards_and_parent_scan_prunes_nested_ghosts() {
    let (db, path) = temp_db("wildcards_prune");
    let root = std::env::temp_dir().join(format!("luma_prune_dir_{}", std::process::id()));
    let sub = root.join("action");
    let _ = std::fs::remove_dir_all(&root);
    std::fs::create_dir_all(&sub).unwrap();
    let sub_file = sub.join("SubFilm.mkv");
    std::fs::write(&sub_file, b"demo").unwrap();

    let mk = |p: &str, fr: &str| MediaItem {
        id: 0,
        path: p.into(),
        title: "Film".into(),
        year: Some(2024),
        season_episode: None,
        container: "mkv".into(),
        badges: vec![],
        size_bytes: 4,
        resume_sec: 0.0,
        duration_sec: 0.0,
        progress: 0.0,
        is_favorite: false,
        is_watched: false,
        last_played_at: None,
        folder_root: fr.into(),
        poster_path: String::new(),
        backdrop_path: String::new(),
        source_id: 0,
        is_extra: false,
        ..Default::default()
    };

    // 1. Folder bookmark wildcard escaping: 100%_movies must NOT match 100_other_movies
    db.add_folder_bookmark("Pct", "/media/100%_movies").unwrap();
    db.batch_sync_folder(
        "/media/100%_movies",
        &[mk("/media/100%_movies/a.mkv", "/media/100%_movies")],
    )
    .unwrap();
    db.batch_sync_folder(
        "/media/100_other_movies",
        &[mk(
            "/media/100_other_movies/b.mkv",
            "/media/100_other_movies",
        )],
    )
    .unwrap();
    let bms = db.list_folder_bookmarks().unwrap();
    let pct_bm = bms.iter().find(|b| b.path == "/media/100%_movies").unwrap();
    assert_eq!(
        pct_bm.item_count, 1,
        "Unescaped LIKE wildcard matched 100_other_movies!"
    );

    // 2. Nested subdir ghost pruning & zero-media anti-wipe guard:
    //    - When rescanning parent discovers 0 media items (e.g. empty subdir mountpoint or README.txt only),
    //      NEVER silently prune indexed rows or lose user state.
    //    - When rescanning parent still discovers sibling media, deleted nested files MUST be pruned.
    let root_str = root.to_string_lossy().to_string();
    let sub_str = sub.to_string_lossy().to_string();
    let sf_str = sub_file.to_string_lossy().to_string();
    db.batch_sync_folder(&root_str, &[mk(&sf_str, &root_str)])
        .unwrap();
    db.batch_sync_folder(&sub_str, &[mk(&sf_str, &sub_str)])
        .unwrap();
    std::fs::remove_file(&sub_file).unwrap();
    let (_, zero_pruned) = db.batch_sync_folder(&root_str, &[]).unwrap();
    assert_eq!(
        zero_pruned, 0,
        "Zero-media parent rescan MUST NOT silently prune existing records (empty subdir may be unmounted)"
    );
    let sibling = root.join("keep.mkv");
    std::fs::write(&sibling, b"keep").unwrap();
    let sib_str = sibling.to_string_lossy().to_string();
    let (_, pruned) = db
        .batch_sync_folder(&root_str, &[mk(&sib_str, &root_str)])
        .unwrap();
    assert_eq!(
        pruned, 1,
        "Rescanning parent folder with live sibling media MUST prune deleted file from previously scanned subdir!"
    );
    let _ = std::fs::remove_file(&sibling);

    // 3. Authenticated source_id replay header resolution
    let sid = db
        .add_source(
            "MyDAV",
            "webdav",
            "http://127.0.0.1:5244/dav",
            "alice",
            "pw",
        )
        .unwrap();
    db.save_progress(
        "http://127.0.0.1:5244/dav/Film.mkv",
        "Film",
        120.0,
        3600.0,
        sid,
        false,
    )
    .unwrap();
    let (resolved_sid, hdrs) = db.resolve_headers_for_url("http://127.0.0.1:5244/dav/Film.mkv", 0);
    assert_eq!(resolved_sid, sid);
    assert_eq!(hdrs.len(), 1);
    assert!(hdrs[0].starts_with("Authorization: Basic "));
    // Cross-origin URL must NEVER get headers even if source_id passed
    let (_, bad_hdrs) = db.resolve_headers_for_url("http://evil.host:9999/dav/Film.mkv", sid);
    assert!(bad_hdrs.is_empty());

    let _ = std::fs::remove_dir_all(&root);
    drop(db);
    cleanup_db(&path);
}

#[test]
fn rescan_preserves_probed_badges_and_batch_ops_work() {
    let (db, path) = temp_db("rescan_badges_batch");
    let mk = |p: &str, title: &str, badges: Vec<&str>| MediaItem {
        id: 0,
        path: p.into(),
        title: title.into(),
        year: Some(2026),
        season_episode: Some("S01E01".into()),
        container: "mkv".into(),
        badges: badges.into_iter().map(str::to_string).collect(),
        size_bytes: 1024,
        resume_sec: 0.0,
        duration_sec: 0.0,
        progress: 0.0,
        is_favorite: false,
        is_watched: false,
        last_played_at: None,
        folder_root: "/anime".into(),
        poster_path: String::new(),
        backdrop_path: String::new(),
        source_id: 0,
        is_extra: false,
        ..Default::default()
    };

    // 1. Initial scan + background ffprobe adds 10-bit & duration
    let p1 = "/anime/Chou Kaguya-hime!.mkv";
    let p2 = "/anime/Chou Kaguya-hime! Ep2.mkv";
    db.batch_sync_folder(
        "/anime",
        &[
            mk(p1, "Chou Kaguya-hime!", vec!["1080P", "HEVC", "FLAC"]),
            mk(p2, "Chou Kaguya-hime! Ep2", vec!["1080P", "HEVC"]),
        ],
    )
    .unwrap();
    let missing_before = db.paths_missing_duration(&[p1.into(), p2.into()]);
    assert_eq!(missing_before.len(), 2);

    db.update_probed_metadata(p1, None, Some(8575.7), &["10-bit".into()], Some("#2d5a7b"))
        .unwrap();
    let missing_after = db.paths_missing_duration(&[p1.into(), p2.into()]);
    assert!(!missing_after.contains(p1));
    assert!(missing_after.contains(p2));

    // 2. Second scan of same directory MUST NOT erase probed 10-bit badge or FTS5 match!
    db.batch_sync_folder(
        "/anime",
        &[
            mk(p1, "Chou Kaguya-hime!", vec!["1080P", "HEVC", "FLAC"]),
            mk(p2, "Chou Kaguya-hime! Ep2", vec!["1080P", "HEVC"]),
        ],
    )
    .unwrap();
    let hits = db
        .list_media(Some("10-bit"), Some("all"), None, 20, 0)
        .unwrap();
    assert_eq!(hits.len(), 1);
    assert_eq!(hits[0].path, p1);
    assert!(hits[0].badges.iter().any(|b| b == "10-bit"));

    // 3. Batch favorite & watched update all episodes in one transaction
    let ep_paths = vec![p1.to_string(), p2.to_string()];
    assert_eq!(db.set_favorite_batch(&ep_paths, true, 0).unwrap(), 2);
    assert_eq!(db.set_watched_batch(&ep_paths, true).unwrap(), 2);
    let favs = db.list_favorites().unwrap();
    assert_eq!(favs.len(), 2);
    let all = db.list_media(None, Some("all"), None, 20, 0).unwrap();
    assert!(all.iter().all(|m| m.is_favorite && m.is_watched));

    drop(db);
    cleanup_db(&path);
}

#[test]
fn wal_read_pool_serves_reads_without_blocking_on_writer_lock() {
    let path = std::env::temp_dir().join(format!("luma-wal-read-pool-{}.db", std::process::id()));
    cleanup_db(&path);
    let db = LibraryDb::open(&path).unwrap();
    assert_eq!(READ_POOL_SIZE, 2);
    // Reader pool initializes lazily on first read access rather than synchronously in open()
    assert_eq!(db.read_pool_len(), 0);

    // Verify bounded per-connection cache_size and mmap_size pragmas
    {
        let wconn = db.lock_conn();
        let w_cache: i64 = wconn
            .pragma_query_value(None, "cache_size", |r| r.get(0))
            .unwrap();
        let w_mmap: i64 = wconn
            .pragma_query_value(None, "mmap_size", |r| r.get(0))
            .unwrap();
        assert_eq!(w_cache, WRITE_CACHE_SIZE_KIB);
        assert_eq!(w_mmap, MMAP_SIZE_BYTES);
    }
    {
        let rconn = db.lock_reader();
        assert_eq!(db.read_pool_len(), READ_POOL_SIZE);
        let r_cache: i64 = rconn
            .pragma_query_value(None, "cache_size", |r| r.get(0))
            .unwrap();
        let r_mmap: i64 = rconn
            .pragma_query_value(None, "mmap_size", |r| r.get(0))
            .unwrap();
        assert_eq!(r_cache, READ_CACHE_SIZE_KIB);
        assert_eq!(r_mmap, MMAP_SIZE_BYTES);
    }

    db.set_setting("themePreference", "dark").unwrap();
    // Hold the writer mutex exclusively; reads via the WAL read pool MUST still succeed immediately!
    let _writer_guard = db.lock_conn();
    let settings = db.get_all_settings();
    assert_eq!(
        settings.get("themePreference").map(String::as_str),
        Some("dark")
    );
    assert_eq!(db.item_count(), 0);
    drop(_writer_guard);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn shrink_memory_sweeps_idle_connections_and_skips_contended_locks() {
    let (db, path) = temp_db("shrink_memory_nonblocking");
    // Before any read access, only the writer connection is open (shrink_memory must not open readers)
    assert_eq!(db.shrink_memory(), 1);
    assert_eq!(db.read_pool_len(), 0);

    // Warm readers: file-backed DB now has 1 writer + READ_POOL_SIZE (2) readers + 1 slow_reader = 4 connections
    db.warm_readers();
    assert_eq!(db.shrink_memory(), 1 + READ_POOL_SIZE + 1);

    // Hold the writer lock: shrink_memory must NOT block and should still shrink all 3 readers
    let _writer_guard = db.lock_conn();
    assert_eq!(db.shrink_memory(), READ_POOL_SIZE + 1);
    drop(_writer_guard);

    // Hold slow_reader as well: writer + fast readers still shrink without blocking
    let _slow_guard = db.lock_slow_reader();
    assert_eq!(db.shrink_memory(), 1 + READ_POOL_SIZE);
    drop(_slow_guard);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn empty_custom_mount_preserves_even_one_media_record_and_progress() {
    for item_count in [1, 2] {
        let (db, database_path) = temp_db(&format!("small_empty_mount_{item_count}"));
        let root = std::env::temp_dir().join(format!(
            "luma_small_mount_{}_{item_count}",
            std::process::id()
        ));
        std::fs::create_dir_all(&root).unwrap();
        let root_string = root.to_string_lossy().to_string();
        let items: Vec<_> = (0..item_count)
            .map(|index| MediaItem {
                path: root
                    .join(format!("movie_{index}.mkv"))
                    .to_string_lossy()
                    .to_string(),
                title: format!("Movie {index}"),
                container: "mkv".into(),
                size_bytes: 4096,
                folder_root: root_string.clone(),
                ..Default::default()
            })
            .collect();
        db.batch_sync_folder(&root_string, &items).unwrap();
        db.save_progress(&items[0].path, &items[0].title, 120.0, 1200.0, 0, false)
            .unwrap();
        assert!(db.toggle_favorite(&items[0].path, 0).unwrap());
        let (_, pruned) = db.batch_sync_folder(&root_string, &[]).unwrap();
        assert_eq!(pruned, 0);
        let remaining = db
            .list_media(None, None, Some(&root_string), 10, 0)
            .unwrap();
        assert_eq!(remaining.len(), item_count);
        let saved = remaining
            .iter()
            .find(|item| item.path == items[0].path)
            .unwrap();
        assert_eq!(saved.resume_sec, 120.0);
        assert!(saved.is_favorite);
        db.delete_media(&items[0].path).unwrap();
        assert_eq!(db.item_count(), i64::try_from(item_count - 1).unwrap());
        drop(db);
        cleanup_db(&database_path);
        std::fs::remove_dir(&root).unwrap();
    }
}

#[test]
fn anti_wipe_m3u_group_reset_enrichment_done_and_cjk_recall() {
    let (db, path) = temp_db("hardening_v05");

    // 1. Unmounted / empty directory anti-wipe guard (BE-01)
    let mount_dir = std::env::temp_dir().join(format!("luma_empty_mount_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&mount_dir);
    std::fs::create_dir_all(&mount_dir).unwrap();
    let mount_str = mount_dir.to_string_lossy().to_string();
    let seed_items: Vec<MediaItem> = (0..4)
        .map(|i| MediaItem {
            path: format!("{mount_str}/Movie_{i}.mkv"),
            title: format!("Movie {i}"),
            container: "mkv".into(),
            badges: if i == 0 {
                vec!["4K".into(), "HDR".into()]
            } else {
                vec!["1080P".into()]
            },
            size_bytes: 1000,
            mtime_sec: 100,
            folder_root: mount_str.clone(),
            ..Default::default()
        })
        .collect();
    db.batch_sync_folder(&mount_str, &seed_items).unwrap();
    assert_eq!(db.item_count(), 4);
    // Directory is completely empty (simulating unmounted NAS) -> MUST refuse to wipe!
    let (_, pruned) = db.batch_sync_folder(&mount_str, &[]).unwrap();
    assert_eq!(
        pruned, 0,
        "Empty mountpoint scan MUST NOT wipe existing library!"
    );
    assert_eq!(db.item_count(), 4);
    // Forbidden root "/" rejected cleanly
    assert_eq!(db.batch_sync_folder("/", &[]).unwrap(), (0, 0));

    // 2. Indexed is_uhd_hdr filter hits 4K/HDR item
    let uhd = db.list_media(None, Some("4k"), None, 50, 0).unwrap();
    assert_eq!(uhd.len(), 1);
    assert_eq!(uhd[0].title, "Movie 0");

    // 3. enrichment_done prevents infinite re-enrichment loop; size/mtime change resets it!
    let p0 = format!("{mount_str}/Movie_0.mkv");
    db.mark_enrichment_done(&p0).unwrap();
    assert!(!db.needs_media_enrichment(&p0));
    let mut upgraded = seed_items[0].clone();
    upgraded.size_bytes = 5000;
    upgraded.mtime_sec = 200;
    db.batch_sync_folder(&mount_str, &[upgraded]).unwrap();
    assert!(
        db.needs_media_enrichment(&p0),
        "Replaced file MUST invalidate enrichment_done!"
    );

    // 4. Non-empty folder containing only non-media files (README.txt) MUST also refuse zero-media wipe
    let txt_dir = std::env::temp_dir().join(format!("luma_readme_only_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&txt_dir);
    std::fs::create_dir_all(&txt_dir).unwrap();
    let txt_str = txt_dir.to_string_lossy().to_string();
    let song_path = format!("{txt_str}/A.wav");
    db.batch_sync_folder(
        &txt_str,
        &[MediaItem {
            path: song_path.clone(),
            title: "Track A".into(),
            container: "wav".into(),
            size_bytes: 1024,
            mtime_sec: 10,
            folder_root: txt_str.clone(),
            ..Default::default()
        }],
    )
    .unwrap();
    assert!(db.toggle_favorite(&song_path, 0).unwrap());
    db.save_progress(&song_path, "Track A", 42.0, 120.0, 0, false)
        .unwrap();
    std::fs::write(txt_dir.join("README.txt"), b"not media").unwrap();
    let (_, readme_pruned) = db.batch_sync_folder(&txt_str, &[]).unwrap();
    assert_eq!(
        readme_pruned, 0,
        "Folder containing only non-media files MUST NOT wipe existing media records!"
    );
    let kept = db.list_media(None, None, Some(&txt_str), 10, 0).unwrap();
    assert_eq!(kept.len(), 1);
    assert!(kept[0].is_favorite);
    assert_eq!(kept[0].resume_sec, 42.0);
    assert!(!kept[0].is_watched);
    assert_eq!(db.count_media_under_folder(&txt_str).unwrap(), 1);
    let _ = std::fs::remove_dir_all(&txt_dir);

    // 4. M3U resets pending_group, supports #EXTGRP, blocks file:// logo, strips credentials
    let m3u = "#EXTM3U\n\
        #EXTINF:-1 group-title='Sports' tvg-logo=\"file:///etc/passwd\",ESPN\n\
        http://iptv.test/espn.m3u8\n\
        http://iptv.test/bare.m3u8\n\
        #EXTINF:-1,News HD\n\
        #EXTGRP:News\n\
        #EXTVLCOPT:http-origin=https://origin.example\n\
        http://iptv.test/news.m3u8\n";
    assert_eq!(db.import_m3u_content(m3u).unwrap(), 3);
    let (chs, _, _) = db.list_iptv(None, None, 50, 0).unwrap();
    let espn = chs.iter().find(|c| c.name == "ESPN").unwrap();
    assert_eq!(espn.group_name, "Sports");
    assert!(espn.logo_url.is_empty(), "file:// logo MUST be stripped!");
    let bare = chs.iter().find(|c| c.url.ends_with("bare.m3u8")).unwrap();
    assert_eq!(
        bare.group_name, "默认分组",
        "Bare URL MUST NOT inherit previous group!"
    );
    let news = chs.iter().find(|c| c.name == "News HD").unwrap();
    assert_eq!(news.group_name, "News");
    assert_eq!(news.referrer, "https://origin.example");

    // 5. WebDAV/HTTP .ts VOD & /Concerts/Live/Show.mkv are NOT falsely blocked as live streams
    assert!(!is_live_stream_url(
        "https://nas.local/dav/Concerts/Live/Show.mkv"
    ));
    assert!(!is_live_stream_url("https://nas.local/dav/BDMV/00001.ts"));
    assert!(is_live_stream_url("http://iptv.test/ch1.m3u8?token=abc"));
    assert_eq!(
        redact_url_credentials("rtsp://user:secret@cam.local/live?apikey=123&x-emby-token=456&v=1"),
        "rtsp://cam.local/live?v=1"
    );

    // 6. Short 2-char CJK substring recall (mid-word hit not masked by unrelated prefix hit)
    let cjk_items = vec![
        MediaItem {
            path: "/cjk/1.mkv".into(),
            title: "地球脉动".into(),
            container: "mkv".into(),
            folder_root: "/cjk".into(),
            ..Default::default()
        },
        MediaItem {
            path: "/cjk/2.mkv".into(),
            title: "流浪地球2".into(),
            container: "mkv".into(),
            folder_root: "/cjk".into(),
            ..Default::default()
        },
    ];
    db.batch_sync_folder("/cjk", &cjk_items).unwrap();
    let cjk_hits = db.list_media(Some("地球"), None, None, 20, 0).unwrap();
    assert_eq!(
        cjk_hits.len(),
        2,
        "2-char CJK query MUST match both prefix and mid-word titles!"
    );

    let _ = std::fs::remove_dir_all(&mount_dir);
    drop(db);
    cleanup_db(&path);
}

#[test]
fn legacy_v04_schema_upgrades_cleanly_to_v05() {
    let path =
        std::env::temp_dir().join(format!("luma-legacy-v04-upgrade-{}.db", std::process::id()));
    cleanup_db(&path);
    // Seed a minimal legacy v0.4 table WITHOUT is_uhd_hdr, mtime_sec, enrichment_done, etc.
    {
        let raw = Connection::open(&path).unwrap();
        raw.execute_batch(
            r#"
            CREATE TABLE media_items (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                path TEXT NOT NULL UNIQUE,
                title TEXT NOT NULL,
                year INTEGER,
                season_episode TEXT,
                container TEXT NOT NULL,
                badges_json TEXT NOT NULL,
                size_bytes INTEGER NOT NULL DEFAULT 0,
                resume_sec REAL NOT NULL DEFAULT 0.0,
                duration_sec REAL NOT NULL DEFAULT 0.0,
                updated_at TEXT NOT NULL
            );
            INSERT INTO media_items (path, title, container, badges_json, updated_at)
            VALUES ('/legacy/movie.mkv', 'Legacy 4K', 'mkv', '["4K","HDR"]', '2026-01-01 00:00:00');
            "#,
        )
        .unwrap();
    }
    let db = LibraryDb::open(&path).expect("Legacy v0.4 DB must upgrade cleanly to v0.5");
    let hits = db.list_media(None, Some("4k"), None, 10, 0).unwrap();
    assert_eq!(
        hits.len(),
        1,
        "Migrated legacy 4K/HDR item must be backfilled into is_uhd_hdr index!"
    );
    drop(db);
    cleanup_db(&path);
}

#[test]
fn keyset_cursor_tail_reports_has_more_false_on_exact_page() {
    let (db, path) = temp_db("keyset_tail");
    let items: Vec<MediaItem> = (1..=7)
        .map(|i| MediaItem {
            path: format!("/movies/Tail_{i:02}.mkv"),
            title: format!("Tail {i}"),
            container: "mkv".into(),
            folder_root: "/movies".into(),
            ..Default::default()
        })
        .collect();
    db.batch_sync_folder("/movies", &items).unwrap();
    let ids: Vec<i64> = db
        .list_media(None, None, None, 20, 0)
        .unwrap()
        .into_iter()
        .map(|m| m.id)
        .collect();
    assert_eq!(ids.len(), 7);

    // Page after cursor 3 with limit=4 returns exactly 4 remaining rows -> NO next page.
    let (page, total, has_more) = db
        .list_media_page(None, None, None, 4, 0, Some(ids[2]))
        .unwrap();
    assert_eq!(page.len(), 4);
    assert_eq!(total, 7);
    assert!(
        !has_more,
        "exact-tail keyset page must report hasMore=false"
    );

    // Same cursor with limit=3 has 4 rows available -> next page exists.
    let (page, _, has_more) = db
        .list_media_page(None, None, None, 3, 0, Some(ids[2]))
        .unwrap();
    assert_eq!(page.len(), 3);
    assert!(has_more, "non-tail keyset page must report hasMore=true");

    // Exact-tail offset paging also reports hasMore=false.
    let (page, _, has_more) = db.list_media_page(None, None, None, 4, 3, None).unwrap();
    assert_eq!(page.len(), 4);
    assert!(
        !has_more,
        "exact-tail offset page must report hasMore=false"
    );

    drop(db);
    cleanup_db(&path);
}

#[test]
fn cursor_pagination_covers_all_rows_for_every_sort_and_fetches_details() {
    let (db, path) = temp_db("cursor_sorts");
    let items: Vec<MediaItem> = (0..23)
        .map(|i| MediaItem {
            path: format!("/cursor/film_{i:02}.mkv"),
            title: format!("Title {:02}", (i * 7) % 23),
            year: Some(2000 + ((i * 5) % 7)),
            rating: ((i * 13) % 10) as f64 / 2.0,
            size_bytes: 1000 + i64::from(((i * 11) % 17) * 100),
            duration_sec: 60.0 + f64::from((i * 3) % 11) * 30.0,
            container: "mkv".into(),
            folder_root: "/cursor".into(),
            genres: vec!["Drama".into()],
            actors: vec!["Actor A".into()],
            ..Default::default()
        })
        .collect();
    let synced = db.batch_sync_folder("/cursor", &items).unwrap();
    assert_eq!(synced.0, 23);

    let legacy_ids: Vec<i64> = db
        .list_media_page(None, None, None, 50, 0, None)
        .unwrap()
        .0
        .into_iter()
        .map(|m| m.id)
        .collect();

    for sort in [
        MediaSort::Recent,
        MediaSort::Title,
        MediaSort::Year,
        MediaSort::Rating,
        MediaSort::Size,
        MediaSort::Duration,
    ] {
        for ascending in [false, true] {
            let full = db
                .list_media_page_cursor(MediaPageRequest {
                    query: None,
                    filter: None,
                    folder: None,
                    limit: 50,
                    offset: 0,
                    sort,
                    ascending,
                    cursor: None,
                    include_total: true,
                })
                .unwrap();
            assert_eq!(full.0.len(), 23, "full page row count for {sort:?}");
            let full_ids: Vec<i64> = full.0.iter().map(|m| m.id).collect();
            if sort == MediaSort::Recent && !ascending {
                assert_eq!(
                    full_ids, legacy_ids,
                    "recent descending matches legacy order"
                );
            }

            let mut collected = Vec::new();
            let mut cursor: Option<MediaCursor> = None;
            loop {
                let (page, total, has_more, next_cursor) = db
                    .list_media_page_cursor(MediaPageRequest {
                        query: None,
                        filter: None,
                        folder: None,
                        limit: 5,
                        offset: 0,
                        sort,
                        ascending,
                        cursor: cursor.as_ref(),
                        include_total: true,
                    })
                    .unwrap();
                assert_eq!(total, 23);
                assert!(page.len() <= 5);
                collected.extend(page.into_iter().map(|m| m.id));
                if !has_more {
                    assert!(next_cursor.is_none(), "tail page has no next cursor");
                    break;
                }
                cursor = Some(next_cursor.expect("non-tail page must provide a cursor"));
            }
            assert_eq!(
                collected, full_ids,
                "cursor pagination walks every row once for {sort:?} asc={ascending}"
            );
        }
    }

    let full_item = db
        .get_media_by_path("/cursor/film_00.mkv")
        .unwrap()
        .expect("existing media item is returned for details view");
    assert_eq!(full_item.title, "Title 00");
    assert_eq!(full_item.actors, vec!["Actor A".to_string()]);
    assert!(
        db.get_media_by_path("/cursor/missing.mkv")
            .unwrap()
            .is_none()
    );

    drop(db);
    cleanup_db(&path);
}

#[test]
fn failed_migration_aborts_without_advancing_user_version() {
    let path = std::env::temp_dir().join(format!("luma-migration-fail-{}.db", std::process::id()));
    cleanup_db(&path);
    {
        let raw = Connection::open(&path).unwrap();
        raw.execute_batch(
            r#"
            CREATE TABLE media_items (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                path TEXT NOT NULL UNIQUE,
                title TEXT NOT NULL,
                year INTEGER,
                season_episode TEXT,
                container TEXT NOT NULL,
                badges_json TEXT NOT NULL,
                size_bytes INTEGER NOT NULL DEFAULT 0,
                resume_sec REAL NOT NULL DEFAULT 0.0,
                duration_sec REAL NOT NULL DEFAULT 0.0,
                updated_at TEXT NOT NULL
            );
            CREATE VIEW remote_sources AS SELECT 1 AS id;
            PRAGMA user_version = 0;
            "#,
        )
        .unwrap();
    }
    let err = match LibraryDb::open(&path) {
        Ok(_) => panic!("ALTER on view must fail migration"),
        Err(e) => e,
    };
    assert!(
        err.to_string().contains("view") || err.to_string().contains("column"),
        "unexpected migration error: {err}"
    );
    let raw = Connection::open(&path).unwrap();
    let ver: i64 = raw
        .pragma_query_value(None, "user_version", |r| r.get(0))
        .unwrap();
    assert_eq!(ver, 0, "failed migration must not advance user_version");
    drop(raw);
    cleanup_db(&path);
}

#[test]
fn ticket_material_themes_and_update_persist_cleanly() {
    let path = std::env::temp_dir().join(format!("luma-ticket-mat-test-{}.db", std::process::id()));
    cleanup_db(&path);
    let db = LibraryDb::open(&path).unwrap();

    let t1 = db
        .create_ticket(NewTicket {
            path: "/cinema/kaguya.mkv",
            title: "Chou Kaguya-hime!",
            rating: 5,
            note: "竹林月光",
            specs: "1080P · HEVC · 10-bit",
            barcode: vec!["#121622".into(), "#e5b864".into()],
            source_id: 0,
            still_path: "/tmp/still_a.jpg",
            material_theme: "holo",
            still_timestamp_sec: 123.5,
            accent_color: "#e5b864",
        })
        .unwrap();
    assert_eq!(t1.material_theme, "holo");
    assert_eq!(t1.accent_color, "#e5b864");
    assert!((t1.still_timestamp_sec - 123.5).abs() < 0.01);

    let t2 = db
        .create_ticket(NewTicket {
            path: "/cinema/legacy_obs.mkv",
            title: "Obsidian Legacy",
            rating: 4,
            note: "",
            specs: "",
            barcode: vec![],
            source_id: 0,
            still_path: "",
            material_theme: "obsidian",
            still_timestamp_sec: -1.0,
            accent_color: "",
        })
        .unwrap();
    assert_eq!(
        t2.material_theme, "velvet",
        "Legacy 'obsidian' should normalize seamlessly to 'velvet'"
    );
    assert!(
        t2.barcode.is_empty(),
        "Empty barcode must stay empty [] (never fabricate fake Tailwind rainbow!)"
    );

    let updated = db
        .update_ticket(
            t1.id,
            TicketUpdatePatch {
                title: Some("超时空辉夜姬！"),
                note: Some("终章满月"),
                rating: Some(5),
                material_theme: Some("velvet"),
                still_path: Some("/tmp/still_b.jpg"),
                still_timestamp_sec: Some(456.25),
                accent_color: Some("#336699"),
            },
        )
        .unwrap();
    assert!(updated);

    // Ghost / non-existent ticket ID MUST return updated = false!
    let ghost_updated = db
        .update_ticket(
            999_999,
            TicketUpdatePatch {
                title: Some("Ghost"),
                ..Default::default()
            },
        )
        .unwrap();
    assert!(
        !ghost_updated,
        "Updating non-existent ghost ticket ID MUST return false!"
    );

    let list = db.list_tickets().unwrap();
    let found = list.iter().find(|t| t.id == t1.id).unwrap();
    assert_eq!(found.title, "超时空辉夜姬！");
    assert_eq!(found.note, "终章满月");
    assert_eq!(found.material_theme, "velvet");
    assert_eq!(found.still_path, "/tmp/still_b.jpg");
    assert_eq!(found.accent_color, "#336699");
    assert!((found.still_timestamp_sec - 456.25).abs() < 0.01);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn keyring_sentinel_hides_plaintext_secret_in_sqlite_and_resolves_transparently() {
    let (mut db, path) = temp_db("keyring_sentinel");
    let mem = Arc::new(crate::keyring::MemorySecretStore::new());
    db = db.with_secret_store(mem.clone());

    let sid = db
        .add_source(
            "Private NAS",
            "webdav",
            "https://nas.example.com/dav",
            "alice",
            "UltraSecretToken!99",
        )
        .unwrap();
    assert_eq!(mem.len(), 1);

    // Inspect raw SQLite column directly — plaintext password MUST NOT exist on disk!
    {
        let raw_conn = Connection::open(&path).unwrap();
        let stored: String = raw_conn
            .query_row(
                "SELECT secret FROM remote_sources WHERE id = ?1",
                params![sid],
                |r| r.get(0),
            )
            .unwrap();
        assert!(
            stored.starts_with(KEYRING_SENTINEL_PREFIX),
            "Expected keyring sentinel in SQLite, got: {stored}"
        );
        assert!(!stored.contains("UltraSecretToken"));
    }

    // get_source & resolve_headers_for_url transparently resolve the real secret
    let src = db.get_source(sid).unwrap();
    assert!(src.has_secret);
    assert_eq!(src.secret, "UltraSecretToken!99");
    let (_, hdrs) = db.resolve_headers_for_url("https://nas.example.com/dav/Film.mkv", sid);
    assert_eq!(hdrs.len(), 1);
    assert!(hdrs[0].starts_with("Authorization: Basic "));

    // delete_source cleans up keyring entry too!
    db.delete_source(sid).unwrap();
    assert_eq!(mem.len(), 0);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn iptv_fts5_epg_fields_and_large_scale_pagination_work() {
    let (db, path) = temp_db("iptv_fts_epg");
    let mut m3u = String::from("#EXTM3U x-tvg-url=\"https://epg.example.com/guide.xml\"\n");
    for i in 0..1200 {
        m3u.push_str(&format!(
            "#EXTINF:-1 tvg-id=\"ch_{i:04}\" catchup=\"default\" group-title=\"Group{}\",Channel {} HD\nhttp://tv.example/live/{i}.m3u8\n",
            i % 10,
            if i == 1111 { "银河影院4K".to_string() } else { format!("Test{i:04}") }
        ));
    }
    assert_eq!(db.import_m3u_content(&m3u).unwrap(), 1200);

    // Verify FTS5 virtual table index is used for IPTV queries!
    let plan = db.explain_iptv_search_plan("银河影院").unwrap();
    let joined = plan.join(" | ");
    assert!(
        joined.contains("VIRTUAL TABLE INDEX"),
        "Expected iptv_channels_fts FTS5 virtual table index scan, got: {joined}"
    );

    let (hits, _, total) = db.list_iptv(None, Some("银河影院"), 100, 0).unwrap();
    assert_eq!(total, 1);
    assert_eq!(hits.len(), 1);
    assert_eq!(hits[0].tvg_id, "ch_1111");
    assert_eq!(hits[0].epg_url, "https://epg.example.com/guide.xml");
    assert_eq!(hits[0].catchup, "default");

    // Verify >1000 channels can be retrieved without hitting old 1000 cap
    let (all_ch, _, total_all) = db.list_iptv(None, None, 2000, 0).unwrap();
    assert_eq!(total_all, 1200);
    assert_eq!(all_ch.len(), 1200);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn iptv_epg_persistence_pruning_clear_and_now_next_enrichment() {
    let (db, path) = temp_db("iptv_epg_now_next");
    let m3u = "#EXTM3U x-tvg-url=\"https://epg.example.com/guide.xml.gz\"\n\
               #EXTINF:-1 tvg-id=\"cctv1\" group-title=\"News\",CCTV-1\n\
               http://tv.example/cctv1.m3u8\n\
               #EXTINF:-1 tvg-id=\"unmatched\" group-title=\"Other\",Unmatched Ch\n\
               http://tv.example/unmatched.m3u8\n\
               #EXTINF:-1 group-title=\"Other\",No TvgId Ch\n\
               http://tv.example/notvg.m3u8\n";
    assert_eq!(db.import_m3u_content(m3u).unwrap(), 3);
    assert_eq!(
        db.list_distinct_iptv_epg_urls().unwrap(),
        vec!["https://epg.example.com/guide.xml.gz".to_string()]
    );

    let now_utc = crate::providers::iptv::parse_xmltv_timestamp("20261231103000 +0000").unwrap();
    let xml = r#"<tv>
      <programme start="20261231080000 +0000" stop="20261231090000 +0000" channel="cctv1">
        <title>Already Expired</title>
      </programme>
      <programme start="20261231180000 +0800" stop="20261231190000 +0800" channel="cctv1">
        <title>Morning News</title>
      </programme>
      <programme start="20261231190000 +0800" stop="20261231203000 +0800" channel="cctv1">
        <title>Cinema Special</title>
      </programme>
    </tv>"#;
    let programs = crate::providers::iptv::parse_xmltv_programs(xml, now_utc).unwrap();
    assert_eq!(programs.len(), 2);

    let stored = db
        .replace_iptv_epg_programs("https://epg.example.com/guide.xml.gz", &programs, now_utc)
        .unwrap();
    assert_eq!(stored, 2);

    // Matched channel gets Now & Next; unmatched channels get empty strings
    let (chs, _, total) = db.list_iptv_at(None, None, 50, 0, now_utc).unwrap();
    assert_eq!(total, 3);
    assert_eq!(chs[0].name, "CCTV-1");
    assert_eq!(chs[0].now_title, "Morning News");
    assert_eq!(chs[0].now_start, "2026-12-31T10:00:00Z");
    assert_eq!(chs[0].now_end, "2026-12-31T11:00:00Z");
    assert_eq!(chs[0].next_title, "Cinema Special");
    assert_eq!(chs[0].next_start, "2026-12-31T11:00:00Z");

    assert_eq!(chs[1].now_title, "");
    assert_eq!(chs[1].now_start, "");
    assert_eq!(chs[1].now_end, "");
    assert_eq!(chs[1].next_title, "");
    assert_eq!(chs[1].next_start, "");
    assert_eq!(chs[2].now_title, "");
    assert_eq!(chs[2].next_title, "");

    // Pruning expired rows after Morning News ends removes 1 row
    let after_first =
        crate::providers::iptv::parse_xmltv_timestamp("20261231110500 +0000").unwrap();
    let pruned = db.prune_expired_iptv_epg(after_first).unwrap();
    assert_eq!(pruned, 1);

    let (chs_later, _, _) = db.list_iptv_at(None, None, 50, 0, after_first).unwrap();
    assert_eq!(chs_later[0].now_title, "Cinema Special");
    assert_eq!(chs_later[0].next_title, "");

    // clear_iptv purges both iptv_channels and iptv_epg_programs
    db.clear_iptv().unwrap();
    let remaining_epg: i64 = db
        .lock_reader()
        .query_row("SELECT COUNT(*) FROM iptv_epg_programs", [], |r| r.get(0))
        .unwrap();
    assert_eq!(remaining_epg, 0);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn similar_color_scans_beyond_1000_rows_and_probed_badges_resolve_conflicts() {
    let (db, path) = temp_db("color_1200_badges");
    let mut items = Vec::with_capacity(1200);
    for i in 0..1200 {
        items.push(MediaItem {
            path: format!("/movies/film_{i:04}.mkv"),
            title: format!("Film {i:04}"),
            container: "mkv".into(),
            badges: if i == 5 {
                vec!["1080P".into(), "HEVC".into(), "FLAC".into()]
            } else {
                vec!["1080P".into()]
            },
            size_bytes: 1024,
            folder_root: "/movies".into(),
            accent_color: if i == 5 {
                "#d4a853".into()
            } else {
                "#112233".into()
            },
            ..Default::default()
        });
    }
    db.batch_sync_folder("/movies", &items).unwrap();

    // list_media_with_accent MUST return all 1200 rows including index 5!
    let accented = db.list_media_with_accent().unwrap();
    assert_eq!(accented.len(), 1200);
    assert!(
        accented
            .iter()
            .any(|m| m.path == "/movies/film_0005.mkv" && m.accent_color == "#d4a853")
    );

    // Verify ffprobe conflict resolution: filename guessed 1080P + HEVC + FLAC,
    // real ffprobe reports 720P + AVC + Opus -> NO conflicting HEVC+AVC or 1080P+720P!
    db.update_probed_metadata(
        "/movies/film_0005.mkv",
        None,
        Some(120.0),
        &["720P".into(), "AVC".into(), "Opus".into()],
        None,
    )
    .unwrap();
    let after = db.list_media(Some("Film 0005"), None, None, 10, 0).unwrap();
    assert_eq!(after.len(), 1);
    let b = &after[0].badges;
    assert!(
        b.contains(&"720P".to_string()) && !b.contains(&"1080P".to_string()),
        "Got {b:?}"
    );
    assert!(
        b.contains(&"AVC".to_string()) && !b.contains(&"HEVC".to_string()),
        "Got {b:?}"
    );
    assert!(
        b.contains(&"Opus".to_string()) && !b.contains(&"FLAC".to_string()),
        "Got {b:?}"
    );

    // Forbidden top-level bare roots rejected while subdirs allowed
    for bad in [
        "/", "/home", "/tmp", "/mnt", "/media", "/run", "/root", "/etc",
    ] {
        assert!(
            is_forbidden_scan_root(bad),
            "Expected forbidden root: {bad}"
        );
    }
    for ok in [
        "/tmp/luma_sandbox",
        "/home/user/Videos",
        "/mnt/nas/movies",
        "/media/usb/films",
    ] {
        assert!(
            !is_forbidden_scan_root(ok),
            "Subdirectory should be allowed: {ok}"
        );
    }

    drop(db);
    cleanup_db(&path);
}

#[test]
fn row_decode_error_propagates_instead_of_silently_dropping_corrupted_rows() {
    let (db, path) = temp_db("row_decode_err");
    let items = vec![
        MediaItem {
            path: "/corrupt/good.mkv".into(),
            title: "Valid Film".into(),
            container: "mkv".into(),
            size_bytes: 1024,
            folder_root: "/corrupt".into(),
            ..Default::default()
        },
        MediaItem {
            path: "/corrupt/bad.mkv".into(),
            title: "坏掉测试片".into(),
            container: "mkv".into(),
            size_bytes: 2048,
            folder_root: "/corrupt".into(),
            ..Default::default()
        },
    ];
    db.batch_sync_folder("/corrupt", &items).unwrap();
    db.replace_subtitle_cues(
        "/corrupt/bad.mkv",
        &[SubtitleCue {
            start_sec: 12.5,
            end_sec: 15.0,
            text: "这是一段坏掉测试台词".into(),
        }],
    )
    .unwrap();

    // Inject invalid column types via SQLite dynamic typing (TEXT in INTEGER/REAL columns)
    {
        let conn = db.lock_conn();
        conn.execute(
            "UPDATE media_items SET size_bytes = 'CORRUPT_INT' WHERE path = '/corrupt/bad.mkv'",
            [],
        )
        .unwrap();
        conn.execute(
            "UPDATE subtitle_cues SET start_sec = 'CORRUPT_REAL' WHERE media_path = '/corrupt/bad.mkv'",
            [],
        )
        .unwrap();
    }

    // Primary list_media MUST return Err instead of silently dropping /corrupt/bad.mkv!
    let list_err = db.list_media(None, None, None, 50, 0);
    assert!(
        list_err.is_err(),
        "Expected decode error on corrupted size_bytes column, got: {list_err:?}"
    );

    // 2-char CJK LIKE fallback path MUST also propagate row decode errors!
    let like_err = db.list_media(Some("坏掉"), None, None, 50, 0);
    assert!(
        like_err.is_err(),
        "Expected decode error on LIKE fallback query, got: {like_err:?}"
    );

    // search_dialogue (both FTS5 >=3 chars and LIKE 2 chars) MUST propagate decode errors!
    let fts_sub_err = db.search_dialogue("坏掉测试", 10);
    assert!(
        fts_sub_err.is_err(),
        "Expected decode error on FTS5 search_dialogue, got: {fts_sub_err:?}"
    );
    let like_sub_err = db.search_dialogue("坏掉", 10);
    assert!(
        like_sub_err.is_err(),
        "Expected decode error on LIKE search_dialogue, got: {like_sub_err:?}"
    );

    drop(db);
    cleanup_db(&path);
}

#[test]
fn save_progress_thresholds_preserve_resume_and_require_eof_for_watched() {
    let (db, path) = temp_db("progress_thresholds");

    // Parameterized matrix: periodic progress saves (completed=false) at 50%..96%
    // across short clips (11s) to 2-hour features (7200s) must preserve exact resume_sec
    // and NEVER prematurely flip is_watched = true.
    let durations = [11.0_f64, 15.0, 30.0, 120.0, 1500.0, 7200.0];
    let ratios = [0.50_f64, 0.80, 0.85, 0.90, 0.94, 0.95, 0.96];
    for (di, &dur) in durations.iter().enumerate() {
        for (ri, &ratio) in ratios.iter().enumerate() {
            let p = format!("/media/matrix_{di}_{ri}.mkv");
            let pos = dur * ratio;
            db.save_progress(&p, "Matrix Clip", pos, dur, 0, false)
                .unwrap();
            let item = db.get_media_by_path(&p).unwrap().expect("saved item");
            assert!(
                !item.is_watched,
                "Periodic save dur={dur} ratio={ratio} (pos={pos}) must NOT mark watched!"
            );
            assert!(
                (item.resume_sec - pos).abs() < 1e-6,
                "Periodic save dur={dur} ratio={ratio} lost resume_sec: expected {pos}, got {}",
                item.resume_sec
            );
        }
    }

    // Regression 1: 12s short clip paused at 10.1s (84.2%) must NOT be wiped by a <=2s rule.
    db.save_progress("/media/short12.mkv", "Short 12s", 10.1, 12.0, 0, false)
        .unwrap();
    let short12 = db.get_media_by_path("/media/short12.mkv").unwrap().unwrap();
    assert!(!short12.is_watched);
    assert!((short12.resume_sec - 10.1).abs() < 1e-6);

    // Regression 2: 2h feature paused at 95.83% (credits / post-credits scene) stays resumable.
    db.save_progress("/media/epic2h.mkv", "Epic 2h", 6900.0, 7200.0, 0, false)
        .unwrap();
    let epic = db.get_media_by_path("/media/epic2h.mkv").unwrap().unwrap();
    assert!(!epic.is_watched);
    assert!((epic.resume_sec - 6900.0).abs() < 1e-6);

    // Near-EOF clamp (>=99% AND <=1.0s remaining): resets resume_sec to 0 without auto-watching.
    db.save_progress("/media/neareof.mkv", "Near EOF", 7199.2, 7200.0, 0, false)
        .unwrap();
    let near = db.get_media_by_path("/media/neareof.mkv").unwrap().unwrap();
    assert!(!near.is_watched);
    assert_eq!(near.resume_sec, 0.0);

    // Real EOF (completed=true): marks watched and resets resume_sec to 0.
    db.save_progress("/media/epic2h.mkv", "Epic 2h", 7200.0, 7200.0, 0, true)
        .unwrap();
    let epic_done = db.get_media_by_path("/media/epic2h.mkv").unwrap().unwrap();
    assert!(epic_done.is_watched);
    assert_eq!(epic_done.resume_sec, 0.0);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn p1_01_ascii_midword_substring_recall_and_trigram_plan() {
    let (db, path) = temp_db("p1_01_midword");
    let mut items = Vec::with_capacity(610);
    for i in 0..100 {
        items.push(MediaItem {
            path: format!("/movies/Interstellar_{i:04}.mkv"),
            title: format!("Interstellar {i:04}"),
            year: Some(2014),
            container: "mkv".into(),
            badges: vec!["4K".into(), "HDR".into()],
            size_bytes: 10_000 + i as i64,
            folder_root: "/movies".into(),
            ..Default::default()
        });
    }
    for i in 0..500 {
        items.push(MediaItem {
            path: format!("/movies/Generic_{i:04}.mkv"),
            title: format!("Generic Film {i:04}"),
            year: Some(2020),
            container: "mkv".into(),
            badges: vec!["1080P".into()],
            size_bytes: 5_000 + i as i64,
            folder_root: "/movies".into(),
            ..Default::default()
        });
    }
    items.push(MediaItem {
        path: "/movies/ChouKaguya.mkv".into(),
        title: "ChouKaguya".into(),
        year: Some(2025),
        container: "mkv".into(),
        badges: vec!["1080P".into()],
        folder_root: "/movies".into(),
        ..Default::default()
    });
    items.push(MediaItem {
        path: "/movies/Film0042.mkv".into(),
        title: "Film0042".into(),
        year: Some(2021),
        container: "mkv".into(),
        badges: vec!["1080P".into()],
        folder_root: "/movies".into(),
        ..Default::default()
    });
    items.push(MediaItem {
        path: "/movies/Starlight_S01E02.mkv".into(),
        title: "Starlight".into(),
        year: Some(2024),
        season_episode: Some("S01E02".into()),
        container: "mkv".into(),
        badges: vec!["4K".into()],
        folder_root: "/movies".into(),
        ..Default::default()
    });
    items.push(MediaItem {
        path: "/movies/流浪地球2.mkv".into(),
        title: "流浪地球2".into(),
        year: Some(2023),
        container: "mkv".into(),
        badges: vec!["4K".into(), "HDR".into()],
        folder_root: "/movies".into(),
        ..Default::default()
    });

    db.batch_sync_folder("/movies", &items).unwrap();

    // >= 3-char Latin mid-word substrings use trigram FTS5 virtual table index (NO SCAN m)
    let plan_nter = db.explain_search_plan("nter").unwrap().join(" | ");
    assert!(
        plan_nter.contains("VIRTUAL TABLE INDEX") && !plan_nter.contains("SCAN m"),
        "Expected trigram FTS index for mid-word 'nter', got: {plan_nter}"
    );

    let (_, total_nter, _, _) = db
        .list_media_summary_page_cursor(MediaPageRequest {
            query: Some("nter"),
            filter: None,
            folder: None,
            limit: 300,
            offset: 0,
            sort: MediaSort::Recent,
            ascending: false,
            cursor: None,
            include_total: true,
        })
        .unwrap();
    assert_eq!(
        total_nter, 100,
        "'nter' must recall all 100 Interstellar rows"
    );

    let (_, total_ste, _, _) = db
        .list_media_summary_page_cursor(MediaPageRequest {
            query: Some("ste"),
            filter: None,
            folder: None,
            limit: 300,
            offset: 0,
            sort: MediaSort::Recent,
            ascending: false,
            cursor: None,
            include_total: true,
        })
        .unwrap();
    assert_eq!(
        total_ste, 100,
        "'ste' must recall all 100 Interstellar rows"
    );

    assert_eq!(
        db.list_media(Some("kaguya"), None, None, 50, 0)
            .unwrap()
            .len(),
        1
    );
    assert_eq!(
        db.list_media(Some("0042"), None, None, 50, 0)
            .unwrap()
            .len(),
        3
    ); // Interstellar_0042, Generic_0042, Film0042
    assert_eq!(
        db.list_media(Some("S01E02"), None, None, 50, 0)
            .unwrap()
            .len(),
        1
    );
    assert_eq!(
        db.list_media(Some("地球 HDR"), None, None, 50, 0)
            .unwrap()
            .len(),
        1
    );

    // 2-char Latin mid-word query "ar" recalls all 100 Interstellar + Starlight with exact cursor pagination
    let mut cursor: Option<MediaCursor> = None;
    let mut seen = HashSet::new();
    let mut expected_total;
    loop {
        let (page, total, has_more, next_cur) = db
            .list_media_summary_page_cursor(MediaPageRequest {
                query: Some("ar"),
                filter: None,
                folder: None,
                limit: 30,
                offset: 0,
                sort: MediaSort::Title,
                ascending: true,
                cursor: cursor.as_ref(),
                include_total: true,
            })
            .unwrap();
        expected_total = total;
        for item in page {
            assert!(
                seen.insert(item.id),
                "duplicate id {} in 'ar' cursor pagination",
                item.id
            );
        }
        if !has_more {
            break;
        }
        cursor = next_cur;
    }
    assert!(
        expected_total >= 101,
        "'ar' expected >=101 matches, got {expected_total}"
    );
    assert_eq!(seen.len() as i64, expected_total);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn settings_batch_rolls_back_on_database_error() {
    let (db, path) = temp_db("settings_transaction");
    db.set_setting("localCacheMB", "64").unwrap();
    db.lock_conn().execute_batch(
        "CREATE TRIGGER reject_setting BEFORE INSERT ON app_settings WHEN NEW.key = 'reject' BEGIN SELECT RAISE(ABORT, 'rejected setting'); END;",
    ).unwrap();
    assert!(
        db.apply_settings(&[
            ("localCacheMB".into(), "32".into()),
            ("reject".into(), "value".into())
        ])
        .is_err()
    );
    assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("64"));
    assert_eq!(db.get_setting("reject"), None);

    // Replace mode must also roll back its DELETE + INSERTs atomically on DB error!
    assert!(
        db.replace_all_settings(
            &[
                ("localCacheMB".into(), "128".into()),
                ("reject".into(), "boom".into())
            ],
            true
        )
        .is_err()
    );
    assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("64"));
    assert_eq!(db.get_setting("reject"), None);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn config_schema_migrates_v0_to_v1_and_rejects_unknown_future_versions_without_corruption() {
    let path = std::env::temp_dir().join(format!(
        "luma-cfg-migrate-{}-{}.db",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    cleanup_db(&path);

    // 1. Seed a legacy unversioned (v0) DB with legacy shader alias, string bool, and custom key
    {
        let raw = Connection::open(&path).unwrap();
        raw.execute_batch(
            r#"
            CREATE TABLE app_settings (key TEXT PRIMARY KEY, value TEXT NOT NULL);
            INSERT INTO app_settings (key, value) VALUES
                ('shaderPreset', 'cfl'),
                ('nightMode', 'True'),
                ('localCacheMB', '064'),
                ('homeShell', 'legacy');
            "#,
        )
        .unwrap();
    }
    let db = LibraryDb::open(&path).unwrap();
    assert_eq!(db.get_setting("shaderPreset").as_deref(), Some("chroma"));
    assert_eq!(db.get_setting("nightMode").as_deref(), Some("1"));
    assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("64"));
    assert_eq!(db.get_setting("homeShell").as_deref(), Some("legacy"));
    let info = db.config_migration_info().unwrap();
    assert_eq!(info.schema_version, crate::config::SCHEMA_VERSION);
    assert_eq!(info.migrated_from, 0);
    assert!(info.warnings.is_empty());
    drop(db);

    // 2. Simulate a future schemaVersion (99) written to config_meta -> open MUST fail without
    //    mutating ANY existing setting or metadata!
    {
        let raw = Connection::open(&path).unwrap();
        raw.execute(
            "UPDATE config_meta SET value = '99' WHERE key = 'schema_version'",
            [],
        )
        .unwrap();
        raw.execute(
            "INSERT OR REPLACE INTO app_settings (key, value) VALUES ('futureFeature', 'enabled')",
            [],
        )
        .unwrap();
    }
    let err = match LibraryDb::open(&path) {
        Ok(_) => panic!("Future config schemaVersion 99 MUST be rejected"),
        Err(e) => e,
    };
    assert!(
        err.to_string().contains("99") || err.to_string().contains("future"),
        "unexpected error: {err}"
    );
    // Verify SQLite state is 100% untouched after rejected open
    {
        let raw = Connection::open(&path).unwrap();
        let ver: String = raw
            .query_row(
                "SELECT value FROM config_meta WHERE key = 'schema_version'",
                [],
                |r| r.get(0),
            )
            .unwrap();
        let feat: String = raw
            .query_row(
                "SELECT value FROM app_settings WHERE key = 'futureFeature'",
                [],
                |r| r.get(0),
            )
            .unwrap();
        assert_eq!(ver, "99");
        assert_eq!(feat, "enabled");
    }
    cleanup_db(&path);

    // 3. Also test legacy `_config_schema_version` future marker in app_settings
    let path2 =
        std::env::temp_dir().join(format!("luma-cfg-future-legacy-{}.db", std::process::id()));
    cleanup_db(&path2);
    {
        let raw = Connection::open(&path2).unwrap();
        raw.execute_batch(
            r#"
            CREATE TABLE app_settings (key TEXT PRIMARY KEY, value TEXT NOT NULL);
            INSERT INTO app_settings (key, value) VALUES
                ('_config_schema_version', '2'),
                ('localCacheMB', '128');
            "#,
        )
        .unwrap();
    }
    assert!(LibraryDb::open(&path2).is_err());
    let raw = Connection::open(&path2).unwrap();
    let val: String = raw
        .query_row(
            "SELECT value FROM app_settings WHERE key = 'localCacheMB'",
            [],
            |r| r.get(0),
        )
        .unwrap();
    assert_eq!(val, "128");
    drop(raw);
    cleanup_db(&path2);

    // 4. Failed v0->v1 migration mid-transaction MUST roll back without advancing config_meta
    let path3 =
        std::env::temp_dir().join(format!("luma-cfg-migrate-abort-{}.db", std::process::id()));
    cleanup_db(&path3);
    {
        let raw = Connection::open(&path3).unwrap();
        raw.execute_batch(
            r#"
            CREATE TABLE app_settings (key TEXT PRIMARY KEY, value TEXT NOT NULL);
            INSERT INTO app_settings (key, value) VALUES
                ('shaderPreset', 'cfl'),
                ('nightMode', 'True');
            CREATE TRIGGER abort_cfg_upgrade BEFORE UPDATE ON app_settings
                WHEN NEW.key = 'shaderPreset'
                BEGIN SELECT RAISE(ABORT, 'simulated disk error'); END;
            "#,
        )
        .unwrap();
    }
    assert!(LibraryDb::open(&path3).is_err());
    {
        let raw = Connection::open(&path3).unwrap();
        let preset: String = raw
            .query_row(
                "SELECT value FROM app_settings WHERE key = 'shaderPreset'",
                [],
                |r| r.get(0),
            )
            .unwrap();
        let night: String = raw
            .query_row(
                "SELECT value FROM app_settings WHERE key = 'nightMode'",
                [],
                |r| r.get(0),
            )
            .unwrap();
        let meta_count: i64 = raw
            .query_row("SELECT COUNT(*) FROM config_meta", [], |r| r.get(0))
            .unwrap();
        assert_eq!(preset, "cfl");
        assert_eq!(night, "True");
        assert_eq!(
            meta_count, 0,
            "failed config migration must not commit config_meta.schema_version"
        );
    }
    cleanup_db(&path3);
}

#[test]
fn p1_03_dialogue_trigram_zero_hit_and_2char_ascii_guard() {
    let (db, path) = temp_db("p1_03_dialogue");
    db.batch_sync_folder(
        "/subs",
        &[MediaItem {
            path: "/subs/movie.mkv".into(),
            title: "Sub Movie".into(),
            container: "mkv".into(),
            folder_root: "/subs".into(),
            ..Default::default()
        }],
    )
    .unwrap();
    db.replace_subtitle_cues(
        "/subs/movie.mkv",
        &[
            SubtitleCue {
                start_sec: 10.0,
                end_sec: 12.0,
                text: "In the beginning there was only interstellar dust".into(),
            },
            SubtitleCue {
                start_sec: 20.0,
                end_sec: 22.0,
                text: "满天星尘与灰尘一起落下".into(),
            },
        ],
    )
    .unwrap();

    // 2-char pure ASCII must be skipped without scanning
    assert!(db.search_dialogue("In", 10).unwrap().is_empty());
    // 3+ char ASCII/CJK hits via trigram FTS
    assert_eq!(db.search_dialogue("interstellar", 10).unwrap().len(), 1);
    assert_eq!(db.search_dialogue("星尘与", 10).unwrap().len(), 1);
    // 3+ char 0-hit returns empty directly via FTS without fallback
    assert!(db.search_dialogue("月亮船", 10).unwrap().is_empty());
    assert!(db.search_dialogue("海边放映", 10).unwrap().is_empty());
    // 2-char CJK still hits via isolated slow_reader
    assert_eq!(db.search_dialogue("灰尘", 10).unwrap().len(), 1);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn be_12_poisoned_mutex_recovery_rolls_back_uncommitted_transaction() {
    let (db, path) = temp_db("be12_poison_rollback");
    db.set_setting("localCacheMB", "64").unwrap();

    // Simulate a thread panicking mid-transaction on the writer mutex while leaving
    // SQLite out of autocommit mode (!is_autocommit()).
    let db_writer = db.clone();
    let writer_panic = std::thread::spawn(move || {
        let conn = db_writer.lock_conn();
        conn.execute_batch(
            "BEGIN IMMEDIATE; INSERT INTO app_settings (key, value) VALUES ('uncommitted_leak', 'bad');",
        )
        .unwrap();
        assert!(!conn.is_autocommit());
        panic!("simulated panic inside uncommitted SQLite transaction");
    })
    .join();
    assert!(writer_panic.is_err());

    // Next transactional write MUST recover cleanly via ROLLBACK instead of failing with
    // "cannot start a transaction within a transaction"!
    db.apply_settings(&[("localCacheMB".into(), "128".into())])
        .expect("subsequent transaction must succeed after poisoned-mutex rollback");
    assert_eq!(db.get_setting("localCacheMB").as_deref(), Some("128"));
    assert_eq!(
        db.get_setting("uncommitted_leak"),
        None,
        "uncommitted row from panicked transaction must have been rolled back"
    );

    // Also simulate a panic while holding a read transaction on a reader connection
    let pool = db.ensure_read_pool();
    if !pool.is_empty() {
        let db_reader = db.clone();
        let reader_panic = std::thread::spawn(move || {
            let conn = db_reader.ensure_read_pool()[0].lock().unwrap();
            conn.execute_batch("BEGIN DEFERRED;").unwrap();
            let _: i64 = conn
                .query_row("SELECT COUNT(*) FROM app_settings", [], |r| r.get(0))
                .unwrap();
            assert!(!conn.is_autocommit());
            panic!("simulated reader panic inside read transaction");
        })
        .join();
        assert!(reader_panic.is_err());

        for _ in 0..pool.len().max(1) {
            let settings = db.try_get_all_settings().unwrap();
            assert_eq!(
                settings.get("localCacheMB").map(String::as_str),
                Some("128")
            );
        }
        assert!(
            pool[0]
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .is_autocommit()
        );
    }

    drop(db);
    cleanup_db(&path);
}

#[test]
fn migration_adds_cue_clip_columns_with_backward_compatible_defaults() {
    let nanos = SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let path = std::env::temp_dir().join(format!(
        "luma_cue_clip_migration_{}_{nanos}.db",
        std::process::id()
    ));
    {
        let conn = Connection::open(&path).unwrap();
        conn.execute_batch(
            r#"
            CREATE TABLE media_items (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                path TEXT NOT NULL UNIQUE,
                title TEXT NOT NULL,
                year INTEGER,
                season_episode TEXT,
                container TEXT NOT NULL,
                badges_json TEXT NOT NULL,
                size_bytes INTEGER NOT NULL DEFAULT 0,
                resume_sec REAL NOT NULL DEFAULT 0.0,
                duration_sec REAL NOT NULL DEFAULT 0.0,
                updated_at TEXT NOT NULL
            );
            INSERT INTO media_items (path, title, container, badges_json, updated_at)
            VALUES ('/music/legacy.flac', 'Legacy Song', 'flac', '[]', '2026-01-01 00:00:00');
            PRAGMA user_version = 8;
            "#,
        )
        .unwrap();
    }

    let db = LibraryDb::open(&path).unwrap();
    let item = db
        .get_media_by_path("/music/legacy.flac")
        .unwrap()
        .expect("legacy row preserved after migration");
    assert_eq!(item.clip_start_sec, 0.0);
    assert_eq!(item.clip_end_sec, 0.0);
    assert!(item.backing_path.is_empty());

    drop(db);
    cleanup_db(&path);
}

#[test]
fn accent_candidates_uses_covering_index_without_hydrating_rows() {
    let nanos = SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let path = std::env::temp_dir().join(format!(
        "luma_accent_covering_idx_{}_{nanos}.db",
        std::process::id()
    ));
    let db = LibraryDb::open(&path).unwrap();

    let mut items = Vec::new();
    for i in 0..20 {
        items.push(MediaItem {
            path: format!("/films/movie_{i:02}.mkv"),
            title: format!("Movie {i:02}"),
            container: "mkv".into(),
            badges: vec!["4K".into(), "HDR".into()],
            genres: vec!["Drama".into(), "Sci-Fi".into()],
            actors: vec!["Actor A".into(), "Actor B".into()],
            folder_root: "/films".into(),
            is_extra: i % 5 == 0,
            accent_color: if i == 19 {
                "".into()
            } else {
                format!("#{:02x}{:02x}{:02x}", (i * 11) % 255, (i * 23) % 255, 0x80)
            },
            ..Default::default()
        });
    }
    db.batch_sync_folder("/films", &items).unwrap();
    // Remote accented row should be excluded from local accent candidates
    db.batch_sync_folder(
        "__remote__",
        &[MediaItem {
            path: "http://remote.local/film.mkv".into(),
            title: "Remote Film".into(),
            container: "mkv".into(),
            folder_root: "__remote__".into(),
            accent_color: "#d4a853".into(),
            ..Default::default()
        }],
    )
    .unwrap();

    // Confirm SQLite uses the covering partial index with no temp B-tree sort.
    {
        let conn = db.lock_reader();
        let mut stmt = conn
            .prepare(
                "EXPLAIN QUERY PLAN \
                 SELECT id, path, accent_color \
                 FROM media_items \
                 WHERE folder_root != '__remote__' AND accent_color != '' AND accent_color LIKE '#______%' \
                 ORDER BY is_extra ASC, id DESC",
            )
            .unwrap();
        let plans: Vec<String> = stmt
            .query_map([], |r| r.get::<_, String>(3))
            .unwrap()
            .collect::<rusqlite::Result<Vec<_>>>()
            .unwrap();
        let joined = plans.join(" | ");
        assert!(
            joined.contains("COVERING INDEX idx_media_accent_candidates"),
            "expected covering index scan, got: {joined}"
        );
        assert!(
            !joined.contains("USE TEMP B-TREE"),
            "expected no temp B-tree sort, got: {joined}"
        );
    }

    reset_map_media_row_calls();
    let candidates = db.list_accent_candidates().unwrap();
    assert_eq!(candidates.len(), 19);
    assert_eq!(
        map_media_row_calls(),
        0,
        "narrow accent candidate scan must never invoke map_media_row"
    );
    assert!(
        !candidates
            .iter()
            .any(|c| c.path == "http://remote.local/film.mkv")
    );

    let full = db.list_media_with_accent().unwrap();
    let full_ids: Vec<i64> = full.iter().map(|m| m.id).collect();
    let cand_ids: Vec<i64> = candidates.iter().map(|c| c.id).collect();
    assert_eq!(
        cand_ids, full_ids,
        "narrow scan must preserve exact is_extra ASC, id DESC order"
    );

    // Hydrate a custom out-of-order subset and verify exact order restoration & minimal hydration
    let wanted = vec![candidates[10].id, candidates[2].id, candidates[17].id];
    reset_map_media_row_calls();
    let hydrated = db.hydrate_media_by_ids(&wanted).unwrap();
    assert_eq!(
        map_media_row_calls(),
        wanted.len(),
        "hydrate_media_by_ids must only map the requested IDs"
    );
    let hydrated_ids: Vec<i64> = hydrated.iter().map(|m| m.id).collect();
    assert_eq!(hydrated_ids, wanted);
    assert_eq!(hydrated[0].genres, vec!["Drama", "Sci-Fi"]);
    assert_eq!(hydrated[0].actors, vec!["Actor A", "Actor B"]);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn iptv_composite_indexes_avoid_temp_btree_sort() {
    let (db, path) = temp_db("iptv_composite_idx_plan");
    let mut m3u = String::from("#EXTM3U\n");
    for i in 0..40 {
        let grp = if i % 2 == 0 { "News" } else { "Sports" };
        m3u.push_str(&format!(
            "#EXTINF:-1 group-title=\"{grp}\",Channel {i}\nhttp://tv.example/ch_{i}.m3u8\n"
        ));
    }
    assert_eq!(db.import_m3u_content(&m3u).unwrap(), 40);

    let conn = db.lock_reader();
    let explain = |sql: &str| -> String {
        let mut stmt = conn.prepare(&format!("EXPLAIN QUERY PLAN {sql}")).unwrap();
        let rows = stmt
            .query_map([], |r| r.get::<_, String>(3))
            .unwrap()
            .collect::<rusqlite::Result<Vec<_>>>()
            .unwrap();
        rows.join(" | ")
    };

    let unfiltered_page0 =
        explain("SELECT c.id FROM iptv_channels c ORDER BY c.is_favorite DESC, c.id ASC LIMIT 21");
    assert!(
        unfiltered_page0.contains("idx_iptv_fav_id"),
        "expected idx_iptv_fav_id for unfiltered page 0, got: {unfiltered_page0}"
    );
    assert!(
        !unfiltered_page0.contains("USE TEMP B-TREE FOR ORDER BY"),
        "unexpected temp B-tree sort for unfiltered page 0: {unfiltered_page0}"
    );

    let unfiltered_cursor_nonfav = explain(
        "SELECT c.id FROM iptv_channels c WHERE c.is_favorite = 0 AND c.id > 10 ORDER BY c.is_favorite DESC, c.id ASC LIMIT 21",
    );
    assert!(
        unfiltered_cursor_nonfav.contains("idx_iptv_fav_id"),
        "expected idx_iptv_fav_id for unfiltered non-fav cursor, got: {unfiltered_cursor_nonfav}"
    );
    assert!(
        !unfiltered_cursor_nonfav.contains("USE TEMP B-TREE FOR ORDER BY"),
        "unexpected temp B-tree sort for unfiltered non-fav cursor: {unfiltered_cursor_nonfav}"
    );

    let unfiltered_cursor_fav = explain(
        "SELECT c.id FROM iptv_channels c WHERE (c.is_favorite < 1 OR (c.is_favorite = 1 AND c.id > 10)) ORDER BY c.is_favorite DESC, c.id ASC LIMIT 21",
    );
    assert!(
        unfiltered_cursor_fav.contains("idx_iptv_fav_id"),
        "expected idx_iptv_fav_id for unfiltered fav cursor, got: {unfiltered_cursor_fav}"
    );
    assert!(
        !unfiltered_cursor_fav.contains("USE TEMP B-TREE FOR ORDER BY"),
        "unexpected temp B-tree sort for unfiltered fav cursor: {unfiltered_cursor_fav}"
    );

    let group_page0 = explain(
        "SELECT c.id FROM iptv_channels c WHERE c.group_name = 'News' ORDER BY c.is_favorite DESC, c.id ASC LIMIT 21",
    );
    assert!(
        group_page0.contains("idx_iptv_group_fav_id"),
        "expected idx_iptv_group_fav_id for group page 0, got: {group_page0}"
    );
    assert!(
        !group_page0.contains("USE TEMP B-TREE FOR ORDER BY"),
        "unexpected temp B-tree sort for group page 0: {group_page0}"
    );

    let group_cursor_nonfav = explain(
        "SELECT c.id FROM iptv_channels c WHERE c.group_name = 'News' AND c.is_favorite = 0 AND c.id > 10 ORDER BY c.is_favorite DESC, c.id ASC LIMIT 21",
    );
    assert!(
        group_cursor_nonfav.contains("idx_iptv_group_fav_id"),
        "expected idx_iptv_group_fav_id for group non-fav cursor, got: {group_cursor_nonfav}"
    );
    assert!(
        !group_cursor_nonfav.contains("USE TEMP B-TREE FOR ORDER BY"),
        "unexpected temp B-tree sort for group non-fav cursor: {group_cursor_nonfav}"
    );

    let group_cursor_fav = explain(
        "SELECT c.id FROM iptv_channels c WHERE c.group_name = 'News' AND (c.is_favorite < 1 OR (c.is_favorite = 1 AND c.id > 10)) ORDER BY c.is_favorite DESC, c.id ASC LIMIT 21",
    );
    assert!(
        group_cursor_fav.contains("idx_iptv_group_fav_id"),
        "expected idx_iptv_group_fav_id for group fav cursor, got: {group_cursor_fav}"
    );
    assert!(
        !group_cursor_fav.contains("USE TEMP B-TREE FOR ORDER BY"),
        "unexpected temp B-tree sort for group fav cursor: {group_cursor_fav}"
    );

    drop(conn);
    drop(db);
    cleanup_db(&path);
}

#[test]
fn iptv_keyset_pagination_matches_offset_across_fav_boundary_and_filters() {
    let (db, path) = temp_db("iptv_keyset_equiv");
    let mut m3u = String::from("#EXTM3U\n");
    let groups = ["News", "Sports", "Cinema"];
    for i in 0..60 {
        let grp = groups[i % 3];
        let tag = if i % 4 == 0 {
            "AlphaLive"
        } else {
            "BetaStream"
        };
        m3u.push_str(&format!(
            "#EXTINF:-1 group-title=\"{grp}\",{tag} CH {i:02}\nhttp://tv.example/s_{i}.m3u8\n"
        ));
    }
    assert_eq!(db.import_m3u_content(&m3u).unwrap(), 60);

    let (initial, _, _) = db.list_iptv(None, None, 100, 0).unwrap();
    // Favorite scattered IDs (high, middle, low) across all groups so fav->non-fav transition
    // has both higher and lower non-favorite IDs.
    for idx in [2usize, 7, 12, 19, 24, 33, 45, 58] {
        assert!(db.toggle_iptv_fav(initial[idx].id).unwrap());
    }

    let assert_keyset_matches_offset =
        |group: Option<&str>, query: Option<&str>, page_size: usize| {
            // Collect via offset pagination
            let mut expected: Vec<(i64, bool)> = Vec::new();
            let mut offset = 0usize;
            loop {
                let page = db
                    .list_iptv_page(IptvListRequest {
                        group,
                        query,
                        limit: page_size,
                        offset,
                        cursor: None,
                        include_meta: offset == 0,
                    })
                    .unwrap();
                for ch in &page.channels {
                    expected.push((ch.id, ch.is_favorite));
                }
                if !page.has_more {
                    break;
                }
                offset += page.channels.len();
            }

            // Collect via keyset cursor pagination
            let mut actual: Vec<(i64, bool)> = Vec::new();
            let mut cursor: Option<IptvCursor> = None;
            loop {
                let page = db
                    .list_iptv_page(IptvListRequest {
                        group,
                        query,
                        limit: page_size,
                        offset: 0,
                        cursor,
                        include_meta: cursor.is_none(),
                    })
                    .unwrap();
                if cursor.is_some() {
                    assert!(page.groups.is_none());
                    assert!(page.total.is_none());
                } else {
                    assert!(page.groups.is_some());
                    assert_eq!(page.total, Some(expected.len() as i64));
                }
                for ch in &page.channels {
                    actual.push((ch.id, ch.is_favorite));
                }
                if !page.has_more {
                    break;
                }
                let last = page
                    .channels
                    .last()
                    .expect("non-empty page when has_more=true");
                cursor = Some(IptvCursor {
                    after_fav: last.is_favorite,
                    after_id: last.id,
                });
            }

            assert_eq!(
                actual, expected,
                "keyset mismatch for group={group:?} query={query:?} page_size={page_size}"
            );
        };

    // Page size 4 splits exactly on the 8-favorite boundary; page size 5 spans across it.
    assert_keyset_matches_offset(None, None, 4);
    assert_keyset_matches_offset(None, None, 5);
    assert_keyset_matches_offset(Some("News"), None, 3);
    assert_keyset_matches_offset(Some("Sports"), None, 4);
    // FTS5 search (>= 3 chars)
    assert_keyset_matches_offset(None, Some("AlphaLive"), 3);
    assert_keyset_matches_offset(Some("News"), Some("AlphaLive"), 2);
    // Short LIKE fallback (< 3 chars)
    assert_keyset_matches_offset(None, Some("CH"), 7);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn iptv_include_meta_false_executes_single_select_and_accurate_has_more() {
    use std::sync::atomic::{AtomicUsize, Ordering};

    let (db, path) = temp_db("iptv_single_select");
    let mut m3u = String::from("#EXTM3U\n");
    for i in 0..10 {
        m3u.push_str(&format!(
            "#EXTINF:-1 group-title=\"Grp{}\",Ch {i}\nhttp://tv.example/single_{i}.m3u8\n",
            i % 3
        ));
    }
    assert_eq!(db.import_m3u_content(&m3u).unwrap(), 10);

    let select_count = Arc::new(AtomicUsize::new(0));
    let install_counter = |conn: &Connection, counter: Arc<AtomicUsize>| {
        conn.authorizer(Some(move |ctx: rusqlite::hooks::AuthContext<'_>| {
            if matches!(ctx.action, rusqlite::hooks::AuthAction::Select) {
                counter.fetch_add(1, Ordering::SeqCst);
            }
            rusqlite::hooks::Authorization::Allow
        }));
    };
    for r in db.ensure_read_pool().iter() {
        let conn = r.lock().unwrap();
        install_counter(&conn, Arc::clone(&select_count));
    }

    // Page 0 with include_meta = true runs 3 SELECTs (DISTINCT groups, COUNT(*), page rows)
    select_count.store(0, Ordering::SeqCst);
    let p0 = db
        .list_iptv_page(IptvListRequest {
            group: None,
            query: None,
            limit: 4,
            offset: 0,
            cursor: None,
            include_meta: true,
        })
        .unwrap();
    assert_eq!(p0.channels.len(), 4);
    assert_eq!(p0.total, Some(10));
    assert!(p0.groups.is_some());
    assert!(p0.has_more);
    assert_eq!(select_count.load(Ordering::SeqCst), 3);

    // Page 1 with cursor + include_meta = false runs ONLY 1 SELECT!
    let last0 = p0.channels.last().unwrap();
    select_count.store(0, Ordering::SeqCst);
    let p1 = db
        .list_iptv_page(IptvListRequest {
            group: None,
            query: None,
            limit: 4,
            offset: 0,
            cursor: Some(IptvCursor {
                after_fav: last0.is_favorite,
                after_id: last0.id,
            }),
            include_meta: false,
        })
        .unwrap();
    assert_eq!(select_count.load(Ordering::SeqCst), 1);
    assert_eq!(p1.channels.len(), 4);
    assert!(p1.groups.is_none());
    assert!(p1.total.is_none());
    assert!(p1.has_more);

    // Final page (2 remaining rows) runs ONLY 1 SELECT and has_more = false
    let last1 = p1.channels.last().unwrap();
    select_count.store(0, Ordering::SeqCst);
    let p2 = db
        .list_iptv_page(IptvListRequest {
            group: None,
            query: None,
            limit: 4,
            offset: 0,
            cursor: Some(IptvCursor {
                after_fav: last1.is_favorite,
                after_id: last1.id,
            }),
            include_meta: false,
        })
        .unwrap();
    assert_eq!(select_count.load(Ordering::SeqCst), 1);
    assert_eq!(p2.channels.len(), 2);
    assert!(!p2.has_more);

    // Exact-tail page (limit = 2 on 2 remaining rows) returns has_more = false
    select_count.store(0, Ordering::SeqCst);
    let p2_exact = db
        .list_iptv_page(IptvListRequest {
            group: None,
            query: None,
            limit: 2,
            offset: 0,
            cursor: Some(IptvCursor {
                after_fav: last1.is_favorite,
                after_id: last1.id,
            }),
            include_meta: false,
        })
        .unwrap();
    assert_eq!(select_count.load(Ordering::SeqCst), 1);
    assert_eq!(p2_exact.channels.len(), 2);
    assert!(!p2_exact.has_more);

    // limit = 0 count-only returns 0 channels with exact total and has_more = true
    let count_only = db
        .list_iptv_page(IptvListRequest {
            group: None,
            query: None,
            limit: 0,
            offset: 0,
            cursor: None,
            include_meta: true,
        })
        .unwrap();
    assert!(count_only.channels.is_empty());
    assert_eq!(count_only.total, Some(10));
    assert!(count_only.has_more);

    for r in db.ensure_read_pool().iter() {
        let conn = r.lock().unwrap();
        conn.authorizer(
            None::<fn(rusqlite::hooks::AuthContext<'_>) -> rusqlite::hooks::Authorization>,
        );
    }

    drop(db);
    cleanup_db(&path);
}

#[test]
fn iptv_toggle_fav_returns_updated_boolean_state() {
    let (db, path) = temp_db("iptv_toggle_fav_ret");
    let m3u = "#EXTM3U\n#EXTINF:-1 group-title=\"News\",News 1\nhttp://tv.example/1.m3u8\n";
    assert_eq!(db.import_m3u_content(m3u).unwrap(), 1);
    let (chs, _, _) = db.list_iptv(None, None, 10, 0).unwrap();
    let id = chs[0].id;
    assert!(!chs[0].is_favorite);

    assert!(db.toggle_iptv_fav(id).unwrap());
    assert!(!db.toggle_iptv_fav(id).unwrap());
    assert!(db.toggle_iptv_fav(id).unwrap());

    assert!(matches!(
        db.toggle_iptv_fav(id + 9999),
        Err(rusqlite::Error::QueryReturnedNoRows)
    ));

    drop(db);
    cleanup_db(&path);
}

#[test]
fn subtitle_index_state_migration_batch_tx_bounds_and_orphan_prune() {
    let nanos = SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let path = std::env::temp_dir().join(format!(
        "luma_sub_state_migration_{}_{nanos}.db",
        std::process::id()
    ));
    {
        let conn = Connection::open(&path).unwrap();
        conn.execute_batch(
            r#"
            CREATE TABLE media_items (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                path TEXT NOT NULL UNIQUE,
                title TEXT NOT NULL,
                year INTEGER,
                season_episode TEXT,
                container TEXT NOT NULL,
                badges_json TEXT NOT NULL,
                size_bytes INTEGER NOT NULL DEFAULT 0,
                resume_sec REAL NOT NULL DEFAULT 0.0,
                duration_sec REAL NOT NULL DEFAULT 0.0,
                updated_at TEXT NOT NULL
            );
            PRAGMA user_version = 9;
            "#,
        )
        .unwrap();
    }

    let db = LibraryDb::open(&path).unwrap();
    let ver: i64 = db
        .lock_reader()
        .pragma_query_value(None, "user_version", |r| r.get(0))
        .unwrap();
    assert_eq!(ver, SCHEMA_VERSION);

    // 55 updates should take 2 bounded write transactions (50 + 5).
    let mut updates = Vec::with_capacity(SUBTITLE_BATCH_TX_SIZE + 5);
    let mut paths = Vec::with_capacity(SUBTITLE_BATCH_TX_SIZE + 5);
    for i in 0..(SUBTITLE_BATCH_TX_SIZE + 5) {
        let mp = format!("/vault/sub_test_{i:03}.mkv");
        paths.push(mp.clone());
        updates.push(SubtitleBatchUpdate {
            media_path: mp,
            fingerprint: Some(format!("v1|sub_{i:03}.srt:123:1000.0")),
            cues: vec![SubtitleCue {
                start_sec: 1.0,
                end_sec: 3.0,
                text: format!("Batch dialogue number {i:03}"),
            }],
        });
    }
    db.reset_subtitle_write_tx_count();
    let inserted = db.replace_subtitle_cues_batch(&updates).unwrap();
    assert_eq!(inserted, SUBTITLE_BATCH_TX_SIZE + 5);
    assert_eq!(db.subtitle_write_tx_count(), 2);

    let fps = db.get_subtitle_fingerprints(&paths).unwrap();
    assert_eq!(fps.len(), SUBTITLE_BATCH_TX_SIZE + 5);
    assert_eq!(
        fps.get("/vault/sub_test_000.mkv").map(String::as_str),
        Some("v1|sub_000.srt:123:1000.0")
    );

    // Empty batch must perform 0 write transactions.
    db.reset_subtitle_write_tx_count();
    assert_eq!(db.replace_subtitle_cues_batch(&[]).unwrap(), 0);
    assert_eq!(db.subtitle_write_tx_count(), 0);

    // Prune a ghost media item and confirm both subtitle_cues and subtitle_index_state are removed.
    let ghost_path = "/vault/sub_test_000.mkv";
    let kept_path = "/vault/sub_test_001.mkv";
    let mk_item = |p: &str| MediaItem {
        path: p.to_string(),
        title: "Test".to_string(),
        container: "mkv".to_string(),
        size_bytes: 100,
        folder_root: "/vault".to_string(),
        ..Default::default()
    };
    db.batch_sync_folder("/vault", &[mk_item(ghost_path), mk_item(kept_path)])
        .unwrap();
    let (_indexed, pruned) = db
        .batch_sync_folder("/vault", &[mk_item(kept_path)])
        .unwrap();
    assert_eq!(pruned, 1);
    assert!(db.list_subtitle_cues(ghost_path, 10).unwrap().is_empty());
    assert!(
        !db.get_subtitle_fingerprints(&[ghost_path.to_string()])
            .unwrap()
            .contains_key(ghost_path)
    );
    assert_eq!(db.list_subtitle_cues(kept_path, 10).unwrap().len(), 1);
    assert!(
        db.get_subtitle_fingerprints(&[kept_path.to_string()])
            .unwrap()
            .contains_key(kept_path)
    );

    drop(db);
    cleanup_db(&path);
}

#[test]
#[ignore = "benchmark harness for writer lock contention during batch_sync_folder"]
fn bench_batch_sync_folder_writer_lock_contention() {
    use std::sync::atomic::AtomicBool;
    use std::time::{Duration, Instant};

    let (db, db_path) = temp_db("bench_off_lock");
    let root = std::env::temp_dir().join(format!("luma_bench_off_lock_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&root);
    std::fs::create_dir_all(&root).unwrap();
    let root_str = root.to_string_lossy().to_string();

    // Seed 2,000 real files so Path::exists() runs 2,000 real stat() syscalls per sync
    // without pruning them across iterations.
    let kept_path = root.join("kept_anchor.mkv");
    std::fs::write(&kept_path, b"anchor").unwrap();
    let kept_str = kept_path.to_string_lossy().to_string();

    let mut seed_items = Vec::with_capacity(2001);
    seed_items.push(MediaItem {
        path: kept_str.clone(),
        title: "Anchor".into(),
        container: "mkv".into(),
        size_bytes: 6,
        folder_root: root_str.clone(),
        ..Default::default()
    });
    for i in 0..2000 {
        let p = root.join(format!("unseen_{i:04}.mkv"));
        std::fs::write(&p, b"x").unwrap();
        seed_items.push(MediaItem {
            path: p.to_string_lossy().to_string(),
            title: format!("Unseen {i}"),
            container: "mkv".into(),
            size_bytes: 1,
            folder_root: root_str.clone(),
            ..Default::default()
        });
    }
    db.batch_sync_folder(&root_str, &seed_items).unwrap();

    let anchor_only = vec![seed_items[0].clone()];
    let stop = Arc::new(AtomicBool::new(false));
    let db_writer = db.clone();
    let stop_writer = stop.clone();
    let kept_for_writer = kept_str.clone();

    let writer_handle = std::thread::spawn(move || {
        let mut latencies_us = Vec::with_capacity(4096);
        let mut pos = 10.0;
        while !stop_writer.load(Ordering::Relaxed) {
            let t0 = Instant::now();
            db_writer
                .save_progress(&kept_for_writer, "Anchor", pos, 3600.0, 0, false)
                .unwrap();
            latencies_us.push(t0.elapsed().as_micros() as u64);
            pos += 1.0;
            std::thread::sleep(Duration::from_micros(200));
        }
        latencies_us
    });

    // Give writer thread a moment to warm up
    std::thread::sleep(Duration::from_millis(5));

    let mut sync_durations_us = Vec::with_capacity(15);
    for _ in 0..15 {
        let t0 = Instant::now();
        let (_synced, pruned) = db.batch_sync_folder(&root_str, &anchor_only).unwrap();
        sync_durations_us.push(t0.elapsed().as_micros() as u64);
        assert_eq!(pruned, 0);
    }

    stop.store(true, Ordering::Relaxed);
    let mut writer_latencies = writer_handle.join().unwrap();
    writer_latencies.sort_unstable();
    sync_durations_us.sort_unstable();

    let pct = |v: &[u64], p: f64| -> u64 {
        if v.is_empty() {
            return 0;
        }
        let idx = ((v.len() as f64 - 1.0) * p).round() as usize;
        v[idx.min(v.len() - 1)]
    };

    eprintln!(
        "BENCH_RESULT samples={} sync_p50_us={} sync_p95_us={} save_progress_p50_us={} save_progress_p95_us={} save_progress_max_us={}",
        writer_latencies.len(),
        pct(&sync_durations_us, 0.50),
        pct(&sync_durations_us, 0.95),
        pct(&writer_latencies, 0.50),
        pct(&writer_latencies, 0.95),
        writer_latencies.last().copied().unwrap_or(0),
    );

    let _ = std::fs::remove_dir_all(&root);
    drop(db);
    cleanup_db(&db_path);
}

#[test]
fn batch_sync_folder_releases_writer_lock_during_slow_fs_checks() {
    use std::sync::mpsc;
    use std::time::{Duration, Instant};

    let (db, path) = temp_db("off_lock_sync_concurrency");
    let root = "/vault_slow_nas";
    let kept_path = format!("{root}/kept.mkv");
    let unseen_path = format!("{root}/unseen.mkv");
    let mk_item = |p: &str, title: &str| MediaItem {
        path: p.to_string(),
        title: title.to_string(),
        container: "mkv".to_string(),
        size_bytes: 1024,
        folder_root: root.to_string(),
        ..Default::default()
    };
    db.batch_sync_folder(
        root,
        &[mk_item(&kept_path, "Kept"), mk_item(&unseen_path, "Unseen")],
    )
    .unwrap();

    let (entered_tx, entered_rx) = mpsc::channel::<()>();
    let (release_tx, release_rx) = mpsc::channel::<()>();
    let db_sync = db.clone();
    let kept_clone = kept_path.clone();

    let sync_thread = std::thread::spawn(move || {
        let mut signaled = false;
        db_sync.batch_sync_folder_with_prune_with_exists(
            root,
            &[mk_item(&kept_clone, "Kept")],
            true,
            |_p| {
                if !signaled {
                    signaled = true;
                    let _ = entered_tx.send(());
                    // Simulate a slow filesystem / NAS stat() call until the main thread
                    // completes concurrent DB writes and releases us.
                    release_rx
                        .recv_timeout(Duration::from_secs(5))
                        .expect("Phase 2 FS check should be released after concurrent writes");
                }
                true
            },
        )
    });

    entered_rx
        .recv_timeout(Duration::from_secs(5))
        .expect("batch_sync_folder should reach Phase 2 off-lock FS checks");

    // While Phase 2 is blocked in simulated slow FS I/O, concurrent user writes MUST NOT stall.
    let t0 = Instant::now();
    db.save_progress(&kept_path, "Kept", 123.0, 1200.0, 0, false)
        .unwrap();
    let fav = db.toggle_favorite(&kept_path, 0).unwrap();
    let elapsed = t0.elapsed();

    assert!(fav, "toggle_favorite should succeed during Phase 2 FS I/O");
    assert!(
        elapsed < Duration::from_secs(2),
        "concurrent user writes should not stall behind Phase 2 FS checks (took {elapsed:?})"
    );

    release_tx.send(()).unwrap();
    let (synced, pruned) = sync_thread.join().unwrap().unwrap();
    assert_eq!(synced, 1);
    assert_eq!(pruned, 0);

    let rows = db.list_media(None, None, Some(root), 10, 0).unwrap();
    let kept_row = rows.iter().find(|r| r.path == kept_path).unwrap();
    assert_eq!(kept_row.resume_sec, 123.0);
    assert!(kept_row.is_favorite);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn batch_sync_folder_phase3_skips_rows_updated_during_phase2() {
    let (db, path) = temp_db("phase3_updated_at_guard");
    let root = "/vault_phase3_guard";
    let kept_path = format!("{root}/kept.mkv");
    let revived_path = format!("{root}/revived.mkv");
    let stale_path = format!("{root}/stale.mkv");
    let mk_item = |p: &str, title: &str| MediaItem {
        path: p.to_string(),
        title: title.to_string(),
        container: "mkv".to_string(),
        size_bytes: 2048,
        folder_root: root.to_string(),
        ..Default::default()
    };

    db.batch_sync_folder(
        root,
        &[
            mk_item(&kept_path, "Kept"),
            mk_item(&revived_path, "Revived"),
            mk_item(&stale_path, "Stale"),
        ],
    )
    .unwrap();

    // Seed subtitle cues + index state for both unseen candidates so we verify PR #42 cleanup
    // only removes orphaned subtitle rows for actually-deleted media items.
    db.replace_subtitle_cues_batch(&[
        SubtitleBatchUpdate {
            media_path: revived_path.clone(),
            fingerprint: Some("fp-revived".into()),
            cues: vec![SubtitleCue {
                start_sec: 1.0,
                end_sec: 2.0,
                text: "Revived line".into(),
            }],
        },
        SubtitleBatchUpdate {
            media_path: stale_path.clone(),
            fingerprint: Some("fp-stale".into()),
            cues: vec![SubtitleCue {
                start_sec: 1.0,
                end_sec: 2.0,
                text: "Stale line".into(),
            }],
        },
    ])
    .unwrap();

    // Backdate `updated_at` so a concurrent Phase 2 update deterministically advances it.
    {
        let conn = db.lock_conn();
        conn.execute(
            "UPDATE media_items SET updated_at = '2026-01-01 00:00:00' WHERE path IN (?1, ?2)",
            params![&revived_path, &stale_path],
        )
        .unwrap();
    }

    let db_phase2 = db.clone();
    let revived_for_cb = revived_path.clone();
    let (synced, pruned) = db
        .batch_sync_folder_with_prune_with_exists(root, &[mk_item(&kept_path, "Kept")], true, |p| {
            if p == Path::new(&revived_for_cb) {
                // Simulate a concurrent scan/write advancing `updated_at` during Phase 2.
                db_phase2
                    .batch_sync_folder_with_prune(
                        root,
                        &[mk_item(&revived_for_cb, "Revived Updated")],
                        false,
                    )
                    .unwrap();
            }
            // Report both candidates missing so Phase 3 must rely on the `updated_at` guard.
            false
        })
        .unwrap();

    assert_eq!(synced, 1);
    assert_eq!(
        pruned, 1,
        "Only the stale row should be pruned; the row updated in Phase 2 must be preserved"
    );
    assert_eq!(db.item_count(), 2);

    let rows = db.list_media(None, None, Some(root), 10, 0).unwrap();
    assert!(
        rows.iter()
            .any(|r| r.path == revived_path && r.title == "Revived Updated"),
        "Row updated during Phase 2 must survive Phase 3 pruning"
    );
    assert!(
        !rows.iter().any(|r| r.path == stale_path),
        "Unmodified stale row must be deleted"
    );
    assert_eq!(db.list_subtitle_cues(&revived_path, 10).unwrap().len(), 1);
    assert!(
        db.get_subtitle_fingerprints(std::slice::from_ref(&revived_path))
            .unwrap()
            .contains_key(&revived_path)
    );
    assert!(db.list_subtitle_cues(&stale_path, 10).unwrap().is_empty());
    assert!(
        !db.get_subtitle_fingerprints(std::slice::from_ref(&stale_path))
            .unwrap()
            .contains_key(&stale_path)
    );

    drop(db);
    cleanup_db(&path);
}

#[test]
fn concurrent_unscanned_inserts_in_set_custom_still_and_save_progress_are_conflict_safe() {
    use std::sync::Barrier;

    let (db, db_path) = temp_db("concurrent_unscanned_upserts");
    let tmp_dir =
        std::env::temp_dir().join(format!("luma_concurrent_upsert_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&tmp_dir);
    std::fs::create_dir_all(&tmp_dir).unwrap();

    let still_media = tmp_dir.join("unscanned_still.mkv");
    let prog_media = tmp_dir.join("unscanned_progress.mkv");
    let thumb_file = tmp_dir.join("custom_still.jpg");
    std::fs::write(&still_media, b"0123456789").unwrap();
    std::fs::write(&prog_media, b"0123456789abcdef").unwrap();
    std::fs::write(&thumb_file, b"jpg").unwrap();

    let still_str = still_media.to_string_lossy().to_string();
    let prog_str = prog_media.to_string_lossy().to_string();
    let thumb_str = thumb_file.to_string_lossy().to_string();

    // 1. Concurrent unscanned inserts via set_custom_still MUST NOT fail with UNIQUE constraint error.
    let threads = 8usize;
    let barrier = Arc::new(Barrier::new(threads));
    let mut handles = Vec::with_capacity(threads);
    for _ in 0..threads {
        let db_c = db.clone();
        let b = barrier.clone();
        let p = still_str.clone();
        let t = thumb_str.clone();
        handles.push(std::thread::spawn(move || {
            b.wait();
            db_c.set_custom_still(&p, &t, Some("#336699"))
        }));
    }
    for h in handles {
        h.join()
            .unwrap()
            .expect("concurrent set_custom_still must not fail on UNIQUE(path)");
    }

    // Verify update_probed_metadata reads file metadata off-lock and populates mtime_sec/size_bytes.
    db.update_probed_metadata(&still_str, None, Some(120.0), &["1080P".into()], None)
        .unwrap();

    // 2. Concurrent unscanned inserts via save_progress MUST NOT fail or double-increment cached_item_count.
    let before_count = db.item_count();
    let barrier2 = Arc::new(Barrier::new(threads));
    let mut handles2 = Vec::with_capacity(threads);
    for i in 0..threads {
        let db_c = db.clone();
        let b = barrier2.clone();
        let p = prog_str.clone();
        handles2.push(std::thread::spawn(move || {
            b.wait();
            db_c.save_progress(&p, "Unscanned Progress", 60.0 + i as f64, 3600.0, 0, false)
        }));
    }
    for h in handles2 {
        h.join()
            .unwrap()
            .expect("concurrent save_progress must not fail on UNIQUE(path)");
    }

    assert_eq!(
        db.item_count(),
        before_count + 1,
        "cached_item_count must increment exactly once for concurrent unscanned local save_progress"
    );

    let all = db.list_media(None, None, None, 20, 0).unwrap();
    let still_row = all.iter().find(|r| r.path == still_str).unwrap();
    assert_eq!(still_row.poster_path, thumb_str);
    assert_eq!(still_row.accent_color, "#336699");
    assert_eq!(still_row.size_bytes, 10);

    let prog_row = all.iter().find(|r| r.path == prog_str).unwrap();
    assert_eq!(prog_row.size_bytes, 16);
    assert!(prog_row.resume_sec >= 60.0);

    let _ = std::fs::remove_dir_all(&tmp_dir);
    drop(db);
    cleanup_db(&db_path);
}

#[test]
fn prune_ghost_media_under_folder_releases_writer_lock_and_guards_phase3() {
    use std::sync::mpsc;

    let (db, path) = temp_db("prune_ghost_off_lock_and_guard");
    let root = "/vault_prune_off_lock";
    let kept_path = format!("{root}/kept.mkv");
    let revived_path = format!("{root}/revived.mkv");
    let stale_path = format!("{root}/stale.mkv");
    let mk_item = |p: &str, title: &str| MediaItem {
        path: p.to_string(),
        title: title.to_string(),
        container: "mkv".to_string(),
        size_bytes: 2048,
        folder_root: root.to_string(),
        ..Default::default()
    };

    db.upsert_media_chunk(
        root,
        &[
            mk_item(&kept_path, "Kept"),
            mk_item(&revived_path, "Revived"),
            mk_item(&stale_path, "Stale"),
        ],
    )
    .unwrap();

    {
        let conn = db.lock_conn();
        conn.execute(
            "UPDATE media_items SET updated_at = '2026-01-01 00:00:00' WHERE path IN (?1, ?2)",
            params![&revived_path, &stale_path],
        )
        .unwrap();
    }

    let (entered_tx, entered_rx) = mpsc::channel();
    let (release_tx, release_rx) = mpsc::channel();
    let db_prune = db.clone();
    let kept_for_cb = kept_path.clone();
    let revived_for_cb = revived_path.clone();
    let prune_handle = std::thread::spawn(move || {
        let mut signaled = false;
        db_prune
            .prune_ghost_media_under_folder_with_exists(root, &HashSet::new(), 1, |p| {
                if p == Path::new(&kept_for_cb) {
                    return true;
                }
                if !signaled {
                    signaled = true;
                    let _ = entered_tx.send(());
                    let _ = release_rx.recv_timeout(std::time::Duration::from_secs(5));
                }
                // Report both revived and stale missing so Phase 3 relies on the updated_at guard.
                let _ = &revived_for_cb;
                false
            })
            .unwrap()
    });

    entered_rx
        .recv_timeout(std::time::Duration::from_secs(5))
        .expect("prune_ghost_media_under_folder should reach Phase 2 off-lock FS checks");

    // While Phase 2 is blocked, concurrent user writes AND a concurrent upsert on revived_path
    // MUST complete immediately without stalling behind `lock_conn`.
    let write_start = std::time::Instant::now();
    db.save_progress(&kept_path, "Kept", 120.0, 3600.0, 0, false)
        .unwrap();
    db.upsert_media_chunk(root, &[mk_item(&revived_path, "Revived Updated")])
        .unwrap();
    assert!(
        write_start.elapsed() < std::time::Duration::from_secs(1),
        "Concurrent writes stalled while prune_ghost_media_under_folder was in Phase 2"
    );

    let _ = release_tx.send(());
    let pruned = prune_handle.join().unwrap();
    assert_eq!(pruned, 1, "Only the unmodified stale row should be pruned");
    assert_eq!(db.item_count(), 2);

    let rows = db.list_media(None, None, Some(root), 10, 0).unwrap();
    assert!(
        rows.iter()
            .any(|r| r.path == revived_path && r.title == "Revived Updated")
    );
    assert!(!rows.iter().any(|r| r.path == stale_path));

    drop(db);
    cleanup_db(&path);
}

#[test]
fn cursor_pagination_spectrum_boundaries_and_include_total() {
    let path = std::env::temp_dir().join(format!("luma-cursor-bounds-{}.db", std::process::id()));
    cleanup_db(&path);
    let db = LibraryDb::open(&path).unwrap();

    let colors = [
        "#e63946", "#f4a261", "#2a9d8f", "#457b9d", "#9b5de5", "#d9d9d9", "",
    ];
    // 6 non-extras + 4 extras = 10 items with deliberate ties on year, rating, size, duration, updated_at, hue
    {
        let conn = db.lock_conn();
        for i in 0..10usize {
            let is_extra = i64::from(i >= 6);
            let title = if i % 3 == 0 {
                "Shared Title".to_string()
            } else {
                format!("Film {:02}", 9 - i)
            };
            let year: Option<i32> = match i % 4 {
                0 => None,
                1 => Some(2020),
                2 => Some(2020),
                _ => Some(2024),
            };
            let ac = colors[i % colors.len()];
            let hue = oklab_spectrum_key(ac);
            let updated_at = format!("2026-03-0{} 12:00:00", 1 + (i % 3));
            let last_played_at = format!("2026-03-0{} 18:00:00", 1 + (i % 3));
            conn.execute(
                r#"INSERT INTO media_items (
                    path, title, year, container, badges_json, size_bytes, duration_sec,
                    is_extra, rating, accent_color, oklab_hue, updated_at, last_played_at
                ) VALUES (?1, ?2, ?3, 'mkv', '[]', ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)"#,
                params![
                    format!("/bounds/item_{i:02}.mkv"),
                    title,
                    year,
                    1000 + (i as i64 % 3) * 500,
                    3600.0 + (i % 3) as f64 * 600.0,
                    is_extra,
                    7.0 + (i % 3) as f64 * 0.5,
                    ac,
                    hue,
                    updated_at,
                    last_played_at
                ],
            )
            .unwrap();
        }
    }

    let all_sorts = [
        MediaSort::Recent,
        MediaSort::Title,
        MediaSort::Year,
        MediaSort::Rating,
        MediaSort::Size,
        MediaSort::Duration,
        MediaSort::Spectrum,
    ];

    for sort in all_sorts {
        for ascending in [false, true] {
            let (full_items, full_total, full_has_more, _) = db
                .list_media_page_cursor(MediaPageRequest {
                    query: None,
                    filter: None,
                    folder: None,
                    limit: 50,
                    offset: 0,
                    sort,
                    ascending,
                    cursor: None,
                    include_total: true,
                })
                .unwrap();
            assert_eq!(full_total, 10);
            assert!(!full_has_more);
            let full_ids: Vec<i64> = full_items.iter().map(|m| m.id).collect();

            // Verify is_extra = 0 strictly precedes is_extra = 1
            assert!(full_items[..6].iter().all(|m| !m.is_extra));
            assert!(full_items[6..].iter().all(|m| m.is_extra));

            // Test page_size = 3 (exact is_extra = 0 -> 1 boundary at page 2->3)
            // and page_size = 4 (straddling is_extra = 0 -> 1 boundary within page 2)
            for page_size in [3usize, 4usize] {
                let mut collected = Vec::new();
                let mut cursor: Option<MediaCursor> = None;
                let mut page_idx = 0usize;
                loop {
                    let include_total = page_idx == 0;
                    let (page, total, has_more, next_cursor) = db
                        .list_media_page_cursor(MediaPageRequest {
                            query: None,
                            filter: None,
                            folder: None,
                            limit: page_size,
                            offset: 0,
                            sort,
                            ascending,
                            cursor: cursor.as_ref(),
                            include_total,
                        })
                        .unwrap();
                    if include_total {
                        assert_eq!(total, 10);
                    } else {
                        assert_eq!(total, 0, "include_total=false skips count");
                    }
                    collected.extend(page.into_iter().map(|m| m.id));
                    if !has_more {
                        assert!(next_cursor.is_none());
                        break;
                    }
                    cursor = Some(next_cursor.expect("has_more implies next_cursor"));
                    page_idx += 1;
                }
                assert_eq!(
                    collected, full_ids,
                    "cursor walk parity failed for {sort:?} asc={ascending} page_size={page_size}"
                );
            }

            // Offset pagination parity when cursor is None and offset > 0
            let (off_page, off_total, off_more, _) = db
                .list_media_page_cursor(MediaPageRequest {
                    query: None,
                    filter: None,
                    folder: None,
                    limit: 4,
                    offset: 4,
                    sort,
                    ascending,
                    cursor: None,
                    include_total: true,
                })
                .unwrap();
            assert_eq!(off_total, 10);
            assert!(off_more);
            let off_ids: Vec<i64> = off_page.iter().map(|m| m.id).collect();
            assert_eq!(
                off_ids,
                full_ids[4..8],
                "offset pagination parity failed for {sort:?} asc={ascending}"
            );
        }
    }

    // Extras filter cursor walk
    let (extras_page, extras_total, extras_more, _) = db
        .list_media_page_cursor(MediaPageRequest {
            query: None,
            filter: Some("extras"),
            folder: None,
            limit: 10,
            offset: 0,
            sort: MediaSort::Spectrum,
            ascending: true,
            cursor: None,
            include_total: true,
        })
        .unwrap();
    assert_eq!(extras_total, 4);
    assert!(!extras_more);
    assert_eq!(extras_page.len(), 4);
    assert!(extras_page.iter().all(|m| m.is_extra));

    // History cursor walk with include_total = false on append pages
    let (h_full, h_total, _, _) = db
        .list_history_page_cursor(HistoryPageRequest {
            query: None,
            status: None,
            limit: 50,
            offset: 0,
            cursor: None,
            include_total: true,
        })
        .unwrap();
    assert_eq!(h_total, 10);
    let h_full_ids: Vec<i64> = h_full.iter().map(|m| m.id).collect();
    let mut h_collected = Vec::new();
    let mut h_cur: Option<HistoryCursor> = None;
    let mut h_page_idx = 0usize;
    loop {
        let include_total = h_page_idx == 0;
        let (page, total, has_more, next_cur) = db
            .list_history_page_cursor(HistoryPageRequest {
                query: None,
                status: None,
                limit: 3,
                offset: 0,
                cursor: h_cur.as_ref(),
                include_total,
            })
            .unwrap();
        assert_eq!(total, if include_total { 10 } else { 0 });
        h_collected.extend(page.into_iter().map(|m| m.id));
        if !has_more {
            assert!(next_cur.is_none());
            break;
        }
        h_cur = Some(next_cur.expect("history has_more implies next_cursor"));
        h_page_idx += 1;
    }
    assert_eq!(h_collected, h_full_ids);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn cursor_pagination_explain_query_plan_uses_indexes() {
    let path = std::env::temp_dir().join(format!("luma-cursor-eqp-{}.db", std::process::id()));
    cleanup_db(&path);
    let db = LibraryDb::open(&path).unwrap();

    let sample_cursor = MediaCursor {
        id: 42,
        is_extra: false,
        updated_at: "2026-03-01 12:00:00".to_string(),
        sort_text: "Interstellar".to_string(),
        sort_num: 2014.0,
        sort_size: 8_000_000_000,
    };
    let all_sorts = [
        MediaSort::Recent,
        MediaSort::Title,
        MediaSort::Year,
        MediaSort::Rating,
        MediaSort::Size,
        MediaSort::Duration,
        MediaSort::Spectrum,
    ];

    for sort in all_sorts {
        for ascending in [false, true] {
            for partition_is_extra in [false, true] {
                for cursor in [None, Some(&sample_cursor)] {
                    let plan = db
                        .explain_media_cursor_plan(sort, ascending, partition_is_extra, cursor)
                        .unwrap()
                        .join(" | ");
                    assert!(
                        plan.contains("SEARCH m USING INDEX"),
                        "Expected SEARCH m USING INDEX for {sort:?} asc={ascending} extra={partition_is_extra} cursor={}: {plan}",
                        cursor.is_some()
                    );
                    assert!(
                        !plan.contains("USE TEMP B-TREE FOR ORDER BY"),
                        "Unexpected TEMP B-TREE FOR ORDER BY for {sort:?} asc={ascending} extra={partition_is_extra} cursor={}: {plan}",
                        cursor.is_some()
                    );
                }
            }
        }
    }

    let sample_hcur = HistoryCursor {
        last_played_at: "2026-03-01 18:00:00".to_string(),
        id: 42,
    };
    for hcur in [None, Some(&sample_hcur)] {
        let plan = db.explain_history_cursor_plan(hcur).unwrap().join(" | ");
        assert!(
            plan.contains("SEARCH m USING INDEX idx_media_last_played"),
            "Expected SEARCH m USING INDEX idx_media_last_played for history cursor={}: {plan}",
            hcur.is_some()
        );
        assert!(
            !plan.contains("USE TEMP B-TREE FOR ORDER BY"),
            "Unexpected TEMP B-TREE FOR ORDER BY for history cursor={}: {plan}",
            hcur.is_some()
        );
    }

    drop(db);
    cleanup_db(&path);
}

#[test]
fn migration_v10_to_v11_recreates_and_creates_composite_sort_indexes() {
    let path = std::env::temp_dir().join(format!("luma-mig-v10-v11-{}.db", std::process::id()));
    cleanup_db(&path);

    // Build a v10 database with the old indexes (without trailing id) and subtitle_index_state
    {
        let db_init = LibraryDb::open(&path).unwrap();
        let conn = db_init.lock_conn();
        conn.execute_batch(
            r#"
            INSERT INTO subtitle_index_state (media_path, fingerprint, updated_at)
            VALUES ('/vault/keep.mkv', 'v1|fp', '2026-03-01 00:00:00');
            DROP INDEX IF EXISTS idx_media_list_order;
            DROP INDEX IF EXISTS idx_media_last_played;
            DROP INDEX IF EXISTS idx_media_title_order;
            DROP INDEX IF EXISTS idx_media_year_order;
            DROP INDEX IF EXISTS idx_media_rating_order;
            DROP INDEX IF EXISTS idx_media_size_order;
            DROP INDEX IF EXISTS idx_media_duration_order;
            CREATE INDEX idx_media_list_order ON media_items(is_extra ASC, updated_at DESC, size_bytes DESC);
            CREATE INDEX idx_media_last_played ON media_items(last_played_at DESC);
            PRAGMA user_version = 10;
            "#,
        )
        .unwrap();
    }

    let db = LibraryDb::open(&path).unwrap();
    let conn = db.lock_reader();
    let ver: i64 = conn
        .pragma_query_value(None, "user_version", |r| r.get(0))
        .unwrap();
    assert_eq!(ver, SCHEMA_VERSION);

    // subtitle_index_state row must be preserved
    let fp: String = conn
        .query_row(
            "SELECT fingerprint FROM subtitle_index_state WHERE media_path = '/vault/keep.mkv'",
            [],
            |r| r.get(0),
        )
        .unwrap();
    assert_eq!(fp, "v1|fp");

    // Verify all composite sort indexes exist with expected definitions
    for (name, expected_fragment) in [
        (
            "idx_media_list_order",
            "(is_extra ASC, updated_at DESC, size_bytes DESC, id ASC)",
        ),
        ("idx_media_last_played", "(last_played_at DESC, id DESC)"),
        (
            "idx_media_title_order",
            "(is_extra ASC, title COLLATE NOCASE ASC, id ASC)",
        ),
        (
            "idx_media_year_order",
            "(is_extra ASC, COALESCE(year, 0) DESC, id DESC)",
        ),
        (
            "idx_media_rating_order",
            "(is_extra ASC, rating DESC, id DESC)",
        ),
        (
            "idx_media_size_order",
            "(is_extra ASC, size_bytes DESC, id DESC)",
        ),
        (
            "idx_media_duration_order",
            "(is_extra ASC, duration_sec DESC, id DESC)",
        ),
    ] {
        let sql: String = conn
            .query_row(
                "SELECT sql FROM sqlite_master WHERE type = 'index' AND name = ?1",
                params![name],
                |r| r.get(0),
            )
            .unwrap_or_else(|e| panic!("missing index {name}: {e}"));
        assert!(
            sql.contains(expected_fragment),
            "index {name} has unexpected DDL: {sql}"
        );
    }

    drop(conn);
    drop(db);
    cleanup_db(&path);
}

#[test]
fn iptv_batched_enrich_now_next_matches_semantics_with_bounded_queries() {
    use std::sync::atomic::{AtomicUsize, Ordering};

    let (db, path) = temp_db("iptv_batched_epg");
    // Create 312 channels (310 distinct tvg_ids > EPG_BATCH_CHUNK_SIZE=250) including duplicate tvg_id,
    // overlapping now programs, upcoming-only channels, now-only channels, and empty tvg_id.
    let mut m3u = String::from("#EXTM3U x-tvg-url=\"https://epg.example.com/guide.xml\"\n");
    for i in 0..310 {
        m3u.push_str(&format!(
            "#EXTINF:-1 tvg-id=\"ch-{i}\" group-title=\"Grp{}\",Channel {i}\nhttp://tv.example/ch_{i}.m3u8\n",
            i % 4
        ));
    }
    // Duplicate tvg_id sharing ch-0
    m3u.push_str("#EXTINF:-1 tvg-id=\"ch-0\" group-title=\"Grp0\",Channel 0 Backup\nhttp://tv.example/ch_0_bak.m3u8\n");
    // Empty tvg_id
    m3u.push_str("#EXTINF:-1 group-title=\"Grp0\",No EPG Channel\nhttp://tv.example/no_epg.m3u8\n");
    assert_eq!(db.import_m3u_content(&m3u).unwrap(), 312);

    let now_utc: i64 = 1_767_177_000; // 2025-12-31T10:30:00Z
    let mut programs = Vec::new();
    for i in 0..310 {
        let tvg = format!("ch-{i}");
        if i == 0 {
            // Overlapping now programs: latest start_utc must win for now;
            // program starting before now.end_utc must be skipped for next.
            programs.push(EpgProgram {
                tvg_id: tvg.clone(),
                start_utc: now_utc - 1800,
                end_utc: now_utc + 1800,
                title: "Earlier Now".into(),
                description: String::new(),
            });
            programs.push(EpgProgram {
                tvg_id: tvg.clone(),
                start_utc: now_utc - 600,
                end_utc: now_utc + 2400,
                title: "Latest Now".into(),
                description: String::new(),
            });
            programs.push(EpgProgram {
                tvg_id: tvg.clone(),
                start_utc: now_utc + 600,
                end_utc: now_utc + 3000,
                title: "Overlapping Should Skip".into(),
                description: String::new(),
            });
            programs.push(EpgProgram {
                tvg_id: tvg.clone(),
                start_utc: now_utc + 2400,
                end_utc: now_utc + 5400,
                title: "True Next".into(),
                description: String::new(),
            });
        } else if i == 1 {
            // No current program, only upcoming (must use now_utc + 1 as floor)
            programs.push(EpgProgram {
                tvg_id: tvg.clone(),
                start_utc: now_utc + 900,
                end_utc: now_utc + 3600,
                title: "Upcoming Only".into(),
                description: String::new(),
            });
        } else if i == 2 {
            // Current program only, no next
            programs.push(EpgProgram {
                tvg_id: tvg.clone(),
                start_utc: now_utc - 300,
                end_utc: now_utc + 1200,
                title: "Now Only".into(),
                description: String::new(),
            });
        } else {
            programs.push(EpgProgram {
                tvg_id: tvg.clone(),
                start_utc: now_utc - 900,
                end_utc: now_utc + 900,
                title: format!("Now {i}"),
                description: String::new(),
            });
            programs.push(EpgProgram {
                tvg_id: tvg.clone(),
                start_utc: now_utc + 900,
                end_utc: now_utc + 2700,
                title: format!("Next {i}"),
                description: String::new(),
            });
        }
    }
    db.replace_iptv_epg_programs("https://epg.example.com/guide.xml", &programs, now_utc)
        .unwrap();

    // Count SQLite SELECT executions via authorizer.
    let select_count = Arc::new(AtomicUsize::new(0));
    for r in db.ensure_read_pool().iter() {
        let conn = r.lock().unwrap();
        let counter = Arc::clone(&select_count);
        conn.authorizer(Some(move |ctx: rusqlite::hooks::AuthContext<'_>| {
            if matches!(ctx.action, rusqlite::hooks::AuthAction::Select) {
                counter.fetch_add(1, Ordering::SeqCst);
            }
            rusqlite::hooks::Authorization::Allow
        }));
    }

    // Fetch all 312 channels (310 distinct tvg_ids -> 2 chunks of <= 250).
    // Previously this ran 2 * 310 = 620 EPG SELECTs; batched runs <= 20 SELECT events total.
    select_count.store(0, Ordering::SeqCst);
    let page = db
        .list_iptv_page_at(
            IptvListRequest {
                group: None,
                query: None,
                limit: 320,
                offset: 0,
                cursor: None,
                include_meta: false,
            },
            now_utc,
        )
        .unwrap();
    let total_selects = select_count.load(Ordering::SeqCst);
    assert_eq!(page.channels.len(), 312);
    assert!(
        total_selects <= 20,
        "batched EPG enrichment for 310 distinct tvg_ids must use bounded queries, got {total_selects}"
    );

    // Verify exact semantics
    assert_eq!(page.channels[0].now_title, "Latest Now");
    assert_eq!(page.channels[0].next_title, "True Next");
    assert_eq!(page.channels[1].now_title, "");
    assert_eq!(page.channels[1].next_title, "Upcoming Only");
    assert_eq!(page.channels[2].now_title, "Now Only");
    assert_eq!(page.channels[2].next_title, "");
    assert_eq!(page.channels[309].now_title, "Now 309");
    assert_eq!(page.channels[309].next_title, "Next 309");
    // Duplicate tvg_id ch-0 backup gets identical now/next
    assert_eq!(page.channels[310].now_title, "Latest Now");
    assert_eq!(page.channels[310].next_title, "True Next");
    // Empty tvg_id gets empty strings
    assert_eq!(page.channels[311].now_title, "");
    assert_eq!(page.channels[311].next_title, "");

    drop(db);
    cleanup_db(&path);
}

#[test]
fn iptv_20k_channel_paging_and_epg_benchmark() {
    use std::sync::atomic::{AtomicUsize, Ordering};
    use std::time::Instant;

    let (db, path) = temp_db("iptv_20k_bench");
    let mut m3u = String::with_capacity(20_000 * 96);
    m3u.push_str("#EXTM3U x-tvg-url=\"https://epg.example.com/20k.xml\"\n");
    for i in 0..20_000 {
        m3u.push_str(&format!(
            "#EXTINF:-1 tvg-id=\"epg-{}\" group-title=\"Group {}\",Channel {i}\nhttp://tv.example/live/{i}.m3u8\n",
            i % 1000,
            i % 20
        ));
    }
    assert_eq!(db.import_m3u_content(&m3u).unwrap(), 20_000);

    let now_utc: i64 = 1_767_177_000;
    let mut programs = Vec::with_capacity(2000);
    for i in 0..1000 {
        let tvg = format!("epg-{i}");
        programs.push(EpgProgram {
            tvg_id: tvg.clone(),
            start_utc: now_utc - 900,
            end_utc: now_utc + 900,
            title: format!("Live Show {i}"),
            description: String::new(),
        });
        programs.push(EpgProgram {
            tvg_id: tvg,
            start_utc: now_utc + 900,
            end_utc: now_utc + 2700,
            title: format!("Up Next {i}"),
            description: String::new(),
        });
    }
    db.replace_iptv_epg_programs("https://epg.example.com/20k.xml", &programs, now_utc)
        .unwrap();

    let select_count = Arc::new(AtomicUsize::new(0));
    for r in db.ensure_read_pool().iter() {
        let conn = r.lock().unwrap();
        let counter = Arc::clone(&select_count);
        conn.authorizer(Some(move |ctx: rusqlite::hooks::AuthContext<'_>| {
            if matches!(ctx.action, rusqlite::hooks::AuthAction::Select) {
                counter.fetch_add(1, Ordering::SeqCst);
            }
            rusqlite::hooks::Authorization::Allow
        }));
    }

    // Measure single on-demand page (150 channels) with batched EPG enrichment
    select_count.store(0, Ordering::SeqCst);
    let t0 = Instant::now();
    let page0 = db
        .list_iptv_page_at(
            IptvListRequest {
                group: None,
                query: None,
                limit: 150,
                offset: 0,
                cursor: None,
                include_meta: true,
            },
            now_utc,
        )
        .unwrap();
    let page0_ms = t0.elapsed().as_secs_f64() * 1000.0;
    let page0_selects = select_count.load(Ordering::SeqCst);
    let page0_bytes = serde_json::to_vec(&page0.channels).unwrap().len();

    assert_eq!(page0.channels.len(), 150);
    assert_eq!(page0.total, Some(20_000));
    assert!(page0.has_more);
    assert_eq!(page0.channels[0].now_title, "Live Show 0");
    assert_eq!(page0.channels[0].next_title, "Up Next 0");
    assert!(
        page0_selects <= 12,
        "150-channel page 0 should execute <= 12 SELECT events, got {page0_selects}"
    );

    // Measure legacy 20,000-row drain (10 x 2,000 pages) for comparison
    select_count.store(0, Ordering::SeqCst);
    let t1 = Instant::now();
    let mut legacy_bytes = 0usize;
    let mut legacy_rows = 0usize;
    let mut cursor: Option<IptvCursor> = None;
    for p in 0..10 {
        let res = db
            .list_iptv_page_at(
                IptvListRequest {
                    group: None,
                    query: None,
                    limit: 2000,
                    offset: 0,
                    cursor,
                    include_meta: p == 0,
                },
                now_utc,
            )
            .unwrap();
        legacy_bytes += serde_json::to_vec(&res.channels).unwrap().len();
        legacy_rows += res.channels.len();
        cursor = res.channels.last().map(|c| IptvCursor {
            after_fav: c.is_favorite,
            after_id: c.id,
        });
        if !res.has_more {
            break;
        }
    }
    let legacy_ms = t1.elapsed().as_secs_f64() * 1000.0;
    let legacy_selects = select_count.load(Ordering::SeqCst);
    assert_eq!(legacy_rows, 20_000);

    // Verify FTS search on 20,000 channels returns bounded results quickly
    let t_fts = Instant::now();
    let fts_page = db
        .list_iptv_page_at(
            IptvListRequest {
                group: None,
                query: Some("Channel 19999"),
                limit: 150,
                offset: 0,
                cursor: None,
                include_meta: true,
            },
            now_utc,
        )
        .unwrap();
    let fts_ms = t_fts.elapsed().as_secs_f64() * 1000.0;
    assert_eq!(fts_page.channels.len(), 1);
    assert_eq!(fts_page.channels[0].name, "Channel 19999");

    eprintln!(
        "[BENCH 20k IPTV] 150-row page0: {page0_ms:.2}ms, {page0_bytes} bytes, {page0_selects} SQLite SELECTs | \
         20k drain (batched EPG): {legacy_ms:.2}ms, {legacy_bytes} bytes, {legacy_selects} SQLite SELECTs | \
         FTS search: {fts_ms:.2}ms"
    );
    assert!(page0_bytes * 50 < legacy_bytes);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn partial_path_indexes_explain_query_plan_has_zero_table_scans() {
    let (db, path) = temp_db("partial_path_eqp");

    // Seed representative media_items and tickets rows so SQLite's planner evaluates real tables.
    let items: Vec<MediaItem> = (0..200)
        .map(|i| MediaItem {
            path: format!("/media/eqp/film_{i:04}.mkv"),
            title: format!("EQP Film {i}"),
            container: "mkv".into(),
            folder_root: "/media/eqp".into(),
            poster_path: if i % 2 == 0 {
                format!("/thumbs/poster_{i:04}.jpg")
            } else {
                String::new()
            },
            backdrop_path: if i % 3 == 0 {
                format!("/thumbs/backdrop_{i:04}.jpg")
            } else {
                String::new()
            },
            backing_path: if i % 5 == 0 {
                format!("/media/eqp/album_{i:04}.flac")
            } else {
                String::new()
            },
            ..Default::default()
        })
        .collect();
    db.batch_sync_folder("/media/eqp", &items).unwrap();
    for i in 0..50 {
        db.create_ticket(NewTicket {
            path: &format!("/media/eqp/film_{i:04}.mkv"),
            title: &format!("Ticket {i}"),
            rating: 5,
            note: "",
            specs: "",
            barcode: vec![],
            source_id: 0,
            still_path: if i % 2 == 0 {
                "/thumbs/still_shared.jpg"
            } else {
                ""
            },
            material_theme: "classic",
            still_timestamp_sec: -1.0,
            accent_color: "",
        })
        .unwrap();
    }

    let conn = db.lock_reader();

    // 1. Verify all four sparse partial indexes exist with `!= ''` predicates.
    for (name, expected_fragment) in [
        ("idx_media_poster_path", "ON media_items(poster_path)"),
        ("idx_media_backdrop_path", "ON media_items(backdrop_path)"),
        ("idx_media_backing_path", "ON media_items(backing_path)"),
        ("idx_tickets_still_path", "ON tickets(still_path)"),
    ] {
        let sql: String = conn
            .query_row(
                "SELECT sql FROM sqlite_master WHERE type = 'index' AND name = ?1",
                params![name],
                |r| r.get(0),
            )
            .unwrap_or_else(|e| panic!("missing partial index {name}: {e}"));
        assert!(
            sql.contains(expected_fragment) && sql.contains("!= ''"),
            "partial index {name} has unexpected DDL: {sql}"
        );
    }

    let explain = |sql: &str| -> String {
        let q = format!("EXPLAIN QUERY PLAN {sql}");
        let mut stmt = conn.prepare(&q).unwrap();
        let rows: Vec<String> = stmt
            .query_map([], |r| r.get::<_, String>(3))
            .unwrap()
            .collect::<rusqlite::Result<Vec<_>>>()
            .unwrap();
        rows.join(" | ")
    };

    // 2. clear_deleted_thumb_refs chunked UPDATEs
    let poster_plan = explain(
        "UPDATE media_items SET poster_path = '', enrichment_done = 0 \
         WHERE poster_path != '' AND poster_path IN ('/thumbs/poster_0000.jpg', '/thumbs/poster_0002.jpg')",
    );
    assert!(
        poster_plan.contains("SEARCH media_items USING INDEX idx_media_poster_path"),
        "Expected idx_media_poster_path search, got: {poster_plan}"
    );
    assert!(
        !poster_plan.contains("SCAN media_items"),
        "Unexpected full scan on media_items: {poster_plan}"
    );

    let backdrop_plan = explain(
        "UPDATE media_items SET backdrop_path = '' \
         WHERE backdrop_path != '' AND backdrop_path IN ('/thumbs/backdrop_0000.jpg', '/thumbs/backdrop_0003.jpg')",
    );
    assert!(
        backdrop_plan.contains("SEARCH media_items USING INDEX idx_media_backdrop_path"),
        "Expected idx_media_backdrop_path search, got: {backdrop_plan}"
    );
    assert!(
        !backdrop_plan.contains("SCAN media_items"),
        "Unexpected full scan on media_items: {backdrop_plan}"
    );

    // 3. delete_media split DELETEs
    let del_path_plan = explain("DELETE FROM media_items WHERE path = '/media/eqp/film_0000.mkv'");
    assert!(
        del_path_plan.contains("SEARCH media_items USING") && del_path_plan.contains("INDEX"),
        "Expected indexed search on media_items(path), got: {del_path_plan}"
    );
    assert!(
        !del_path_plan.contains("SCAN media_items"),
        "Unexpected full scan on media_items: {del_path_plan}"
    );

    let del_backing_plan = explain(
        "DELETE FROM media_items WHERE backing_path = '/media/eqp/album_0000.flac' AND backing_path != ''",
    );
    assert!(
        del_backing_plan.contains("SEARCH media_items USING")
            && del_backing_plan.contains("idx_media_backing_path"),
        "Expected idx_media_backing_path search, got: {del_backing_plan}"
    );
    assert!(
        !del_backing_plan.contains("SCAN media_items"),
        "Unexpected full scan on media_items: {del_backing_plan}"
    );

    // 4. delete_ticket_returning_orphan_still EXISTS checks
    let ticket_still_plan = explain(
        "SELECT EXISTS(SELECT 1 FROM tickets WHERE still_path = '/thumbs/still_shared.jpg' AND still_path != '')",
    );
    assert!(
        ticket_still_plan.contains("idx_tickets_still_path")
            && ticket_still_plan.contains("SEARCH tickets USING"),
        "Expected idx_tickets_still_path search, got: {ticket_still_plan}"
    );
    assert!(
        !ticket_still_plan.contains("SCAN tickets"),
        "Unexpected full scan on tickets: {ticket_still_plan}"
    );

    let media_poster_exists_plan = explain(
        "SELECT EXISTS(SELECT 1 FROM media_items WHERE poster_path = '/thumbs/poster_0000.jpg' AND poster_path != '')",
    );
    assert!(
        media_poster_exists_plan.contains("idx_media_poster_path")
            && media_poster_exists_plan.contains("SEARCH media_items USING"),
        "Expected idx_media_poster_path EXISTS search, got: {media_poster_exists_plan}"
    );
    assert!(
        !media_poster_exists_plan.contains("SCAN media_items"),
        "Unexpected full scan on media_items: {media_poster_exists_plan}"
    );

    let media_backdrop_exists_plan = explain(
        "SELECT EXISTS(SELECT 1 FROM media_items WHERE backdrop_path = '/thumbs/backdrop_0000.jpg' AND backdrop_path != '')",
    );
    assert!(
        media_backdrop_exists_plan.contains("idx_media_backdrop_path")
            && media_backdrop_exists_plan.contains("SEARCH media_items USING"),
        "Expected idx_media_backdrop_path EXISTS search, got: {media_backdrop_exists_plan}"
    );
    assert!(
        !media_backdrop_exists_plan.contains("SCAN media_items"),
        "Unexpected full scan on media_items: {media_backdrop_exists_plan}"
    );

    drop(conn);
    drop(db);
    cleanup_db(&path);
}

#[test]
fn steady_state_reopen_leaves_data_version_and_wal_unchanged() {
    let (db1, path) = temp_db("steady_state_no_ddl_writes");
    db1.upsert_media_chunk(
        "/vault",
        &[MediaItem {
            path: "/vault/Interstellar (2014).mkv".into(),
            title: "Interstellar".into(),
            year: Some(2014),
            container: "mkv".into(),
            badges: vec!["4K".into(), "HDR".into()],
            folder_root: "/vault".into(),
            ..Default::default()
        }],
    )
    .unwrap();
    let expected_has_trigram = db1.has_trigram_fts;
    db1.checkpoint_wal().unwrap();
    drop(db1);

    let wal_path = PathBuf::from(format!("{}-wal", path.to_string_lossy()));
    let wal_len_before = std::fs::metadata(&wal_path).map(|m| m.len()).unwrap_or(0);

    // Hold an independent observer connection to detect any write transaction from LibraryDb::open
    let observer = Connection::open(&path).unwrap();
    let dv_before: i64 = observer
        .pragma_query_value(None, "data_version", |r| r.get(0))
        .unwrap();

    let db2 = LibraryDb::open(&path).unwrap();
    assert_eq!(
        db2.has_trigram_fts, expected_has_trigram,
        "steady-state open must detect trigram FTS availability via read-only probe"
    );
    assert_eq!(
        db2.read_pool_len(),
        0,
        "steady-state open must defer reader-pool connections until first read"
    );

    let dv_after: i64 = observer
        .pragma_query_value(None, "data_version", |r| r.get(0))
        .unwrap();
    assert_eq!(
        dv_after, dv_before,
        "reopening an up-to-date LibraryDb must not execute DDL writes or trigger drops/recreates"
    );

    let wal_len_after = std::fs::metadata(&wal_path).map(|m| m.len()).unwrap_or(0);
    assert_eq!(
        wal_len_after, wal_len_before,
        "reopening an up-to-date LibraryDb must leave WAL unchanged"
    );

    // Lazy item_count() and FTS5 search still work accurately on first read
    assert_eq!(db2.item_count(), 1);
    assert_eq!(db2.read_pool_len(), READ_POOL_SIZE);
    let hits = db2
        .list_media(Some("Interstellar"), Some("all"), None, 10, 0)
        .unwrap();
    assert_eq!(hits.len(), 1);
    assert_eq!(hits[0].title, "Interstellar");

    drop(observer);
    drop(db2);
    cleanup_db(&path);
}

#[test]
fn clear_deleted_thumb_refs_handles_chunk_boundaries_and_preserves_enrichment() {
    let (db, path) = temp_db("clear_thumbs_chunks");

    // Insert 1,300 items with distinct poster_path and backdrop_path values and enrichment_done = 1.
    let total = 1_300usize;
    let items: Vec<MediaItem> = (0..total)
        .map(|i| MediaItem {
            path: format!("/media/chunks/film_{i:04}.mkv"),
            title: format!("Chunk Film {i}"),
            container: "mkv".into(),
            folder_root: "/media/chunks".into(),
            poster_path: format!("/thumbs/poster_{i:04}.jpg"),
            backdrop_path: format!("/thumbs/backdrop_{i:04}.jpg"),
            ..Default::default()
        })
        .collect();
    db.batch_sync_folder("/media/chunks", &items).unwrap();
    {
        let conn = db.lock_conn();
        conn.execute("UPDATE media_items SET enrichment_done = 1", [])
            .unwrap();
    }

    let get_state = |idx: usize| -> (String, String, i64) {
        let conn = db.lock_reader();
        conn.query_row(
            "SELECT poster_path, backdrop_path, enrichment_done FROM media_items WHERE path = ?1",
            params![format!("/media/chunks/film_{idx:04}.mkv")],
            |r| Ok((r.get(0)?, r.get(1)?, r.get(2)?)),
        )
        .unwrap()
    };

    // Case 1: 0 paths and empty-string-only set are no-ops.
    db.clear_deleted_thumb_refs(&HashSet::new()).unwrap();
    db.clear_deleted_thumb_refs(&HashSet::from([String::new()]))
        .unwrap();
    assert_eq!(
        get_state(0),
        (
            "/thumbs/poster_0000.jpg".into(),
            "/thumbs/backdrop_0000.jpg".into(),
            1
        )
    );

    // Case 2: 1 path (poster only on row 0) resets enrichment_done to 0, leaves backdrop intact.
    db.clear_deleted_thumb_refs(&HashSet::from(["/thumbs/poster_0000.jpg".into()]))
        .unwrap();
    assert_eq!(
        get_state(0),
        (String::new(), "/thumbs/backdrop_0000.jpg".into(), 0)
    );

    // Case 3: 1 path (backdrop only on row 1) clears backdrop_path WITHOUT altering enrichment_done.
    db.clear_deleted_thumb_refs(&HashSet::from(["/thumbs/backdrop_0001.jpg".into()]))
        .unwrap();
    assert_eq!(
        get_state(1),
        ("/thumbs/poster_0001.jpg".into(), String::new(), 1)
    );

    // Case 4: Exact 500-item single chunk boundary (rows 2..502 posters).
    let chunk_500: HashSet<String> = (2..502)
        .map(|i| format!("/thumbs/poster_{i:04}.jpg"))
        .collect();
    assert_eq!(chunk_500.len(), 500);
    db.clear_deleted_thumb_refs(&chunk_500).unwrap();
    assert_eq!(
        get_state(2),
        (String::new(), "/thumbs/backdrop_0002.jpg".into(), 0)
    );
    assert_eq!(
        get_state(501),
        (String::new(), "/thumbs/backdrop_0501.jpg".into(), 0)
    );
    assert_eq!(
        get_state(502),
        (
            "/thumbs/poster_0502.jpg".into(),
            "/thumbs/backdrop_0502.jpg".into(),
            1
        )
    );

    // Case 5: 1,250+ paths across 3 chunks (500 + 500 + 250):
    // - rows 502..1102 posters (600 paths) -> poster cleared, enrichment_done = 0
    // - rows 600..1250 backdrops (650 paths) -> backdrop cleared; rows 1102..1250 keep enrichment_done = 1
    // - plus empty string mixed in to verify filtering.
    let mut multi_chunk: HashSet<String> = HashSet::with_capacity(1251);
    multi_chunk.insert(String::new());
    for i in 502..1102 {
        multi_chunk.insert(format!("/thumbs/poster_{i:04}.jpg"));
    }
    for i in 600..1250 {
        multi_chunk.insert(format!("/thumbs/backdrop_{i:04}.jpg"));
    }
    assert_eq!(multi_chunk.len(), 1251);
    db.clear_deleted_thumb_refs(&multi_chunk).unwrap();

    // Row 502: poster cleared, backdrop intact, enrichment_done = 0.
    assert_eq!(
        get_state(502),
        (String::new(), "/thumbs/backdrop_0502.jpg".into(), 0)
    );
    // Row 750: both poster & backdrop cleared, enrichment_done = 0.
    assert_eq!(get_state(750), (String::new(), String::new(), 0));
    // Row 1200: backdrop-only cleared, poster intact, enrichment_done MUST remain 1.
    assert_eq!(
        get_state(1200),
        ("/thumbs/poster_1200.jpg".into(), String::new(), 1)
    );
    // Row 1249 (last cleared backdrop): backdrop cleared, enrichment_done = 1.
    assert_eq!(
        get_state(1249),
        ("/thumbs/poster_1249.jpg".into(), String::new(), 1)
    );
    // Row 1250..1300: completely untouched.
    assert_eq!(
        get_state(1250),
        (
            "/thumbs/poster_1250.jpg".into(),
            "/thumbs/backdrop_1250.jpg".into(),
            1
        )
    );
    assert_eq!(
        get_state(1299),
        (
            "/thumbs/poster_1299.jpg".into(),
            "/thumbs/backdrop_1299.jpg".into(),
            1
        )
    );

    drop(db);
    cleanup_db(&path);
}

#[test]
fn upgrade_from_v11_preserves_fts5_search_and_updates_schema_version() {
    let (db_init, path) = temp_db("upgrade_v11_fts5");
    db_init
        .upsert_media_chunk(
            "/vault",
            &[MediaItem {
                path: "/vault/Blade Runner 2049.mkv".into(),
                title: "Blade Runner 2049".into(),
                year: Some(2017),
                container: "mkv".into(),
                badges: vec!["4K".into(), "DV".into()],
                folder_root: "/vault".into(),
                ..Default::default()
            }],
        )
        .unwrap();
    db_init
        .replace_subtitle_cues(
            "/vault/Blade Runner 2049.mkv",
            &[SubtitleCue {
                start_sec: 12.0,
                end_sec: 15.0,
                text: "Cells interlinked within cells interlinked".into(),
            }],
        )
        .unwrap();
    let m3u =
        "#EXTM3U\n#EXTINF:-1 group-title=\"Cinema\",Luma Cinema 4K\nhttp://tv.example/luma.m3u8\n";
    assert_eq!(db_init.import_m3u_content(m3u).unwrap(), 1);

    // Simulate a v11 database with missing triggers/indexes that must be repaired on upgrade
    {
        let conn = db_init.lock_conn();
        conn.execute_batch(
            r#"
            DROP TRIGGER IF EXISTS media_ai;
            DROP TRIGGER IF EXISTS media_tri_ai;
            DROP TRIGGER IF EXISTS sub_cues_ai;
            DROP TRIGGER IF EXISTS iptv_fts_ai;
            DROP INDEX IF EXISTS idx_media_accent_candidates;
            PRAGMA user_version = 11;
            "#,
        )
        .unwrap();
    }
    drop(db_init);

    let db = LibraryDb::open(&path).unwrap();
    let ver: i64 = db
        .lock_reader()
        .pragma_query_value(None, "user_version", |r| r.get(0))
        .unwrap();
    assert_eq!(ver, SCHEMA_VERSION);

    // Existing rows remain searchable via FTS5
    let media_hits = db
        .list_media(Some("Runner"), Some("all"), None, 10, 0)
        .unwrap();
    assert_eq!(media_hits.len(), 1);

    // Newly inserted rows after upgrade are indexed by recreated triggers
    db.upsert_media_chunk(
        "/vault",
        &[MediaItem {
            path: "/vault/Dune Part Two.mkv".into(),
            title: "Dune Part Two".into(),
            year: Some(2024),
            container: "mkv".into(),
            badges: vec!["4K".into()],
            folder_root: "/vault".into(),
            ..Default::default()
        }],
    )
    .unwrap();
    let new_hits = db
        .list_media(Some("Dune"), Some("all"), None, 10, 0)
        .unwrap();
    assert_eq!(new_hits.len(), 1);

    let sub_hits = db.search_dialogue("interlinked", 10).unwrap();
    assert_eq!(sub_hits.len(), 1);

    let (iptv_hits, _, _) = db.list_iptv(None, Some("Luma"), 10, 0).unwrap();
    assert_eq!(iptv_hits.len(), 1);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn delete_media_removes_direct_and_backing_path_rows_atomically() {
    let (db, path) = temp_db("delete_media_atomic");

    let items = vec![
        MediaItem {
            path: "/media/album/Concert.flac".into(),
            title: "Concert Master".into(),
            container: "flac".into(),
            folder_root: "/media/album".into(),
            backing_path: String::new(),
            ..Default::default()
        },
        MediaItem {
            path: "/media/album/Concert.cue#track=1".into(),
            title: "Track 1".into(),
            container: "flac".into(),
            folder_root: "/media/album".into(),
            backing_path: "/media/album/Concert.flac".into(),
            ..Default::default()
        },
        MediaItem {
            path: "/media/album/Concert.cue#track=2".into(),
            title: "Track 2".into(),
            container: "flac".into(),
            folder_root: "/media/album".into(),
            backing_path: "/media/album/Concert.flac".into(),
            ..Default::default()
        },
        MediaItem {
            path: "/media/album/Unrelated.mkv".into(),
            title: "Unrelated".into(),
            container: "mkv".into(),
            folder_root: "/media/album".into(),
            backing_path: String::new(),
            ..Default::default()
        },
    ];
    db.batch_sync_folder("/media/album", &items).unwrap();
    assert_eq!(db.item_count(), 4);

    // Deleting a single virtual clip leaves backing file and sibling track intact.
    db.delete_media("/media/album/Concert.cue#track=1").unwrap();
    assert_eq!(db.item_count(), 3);
    assert!(
        db.get_media_by_path("/media/album/Concert.flac")
            .unwrap()
            .is_some()
    );
    assert!(
        db.get_media_by_path("/media/album/Concert.cue#track=2")
            .unwrap()
            .is_some()
    );

    // Deleting the backing file removes both the direct row and remaining virtual clip atomically.
    db.delete_media("/media/album/Concert.flac").unwrap();
    assert_eq!(db.item_count(), 1);
    assert!(
        db.get_media_by_path("/media/album/Concert.flac")
            .unwrap()
            .is_none()
    );
    assert!(
        db.get_media_by_path("/media/album/Concert.cue#track=2")
            .unwrap()
            .is_none()
    );
    assert!(
        db.get_media_by_path("/media/album/Unrelated.mkv")
            .unwrap()
            .is_some()
    );

    drop(db);
    cleanup_db(&path);
}

#[test]
fn delete_ticket_returning_orphan_still_detects_all_reference_sources() {
    let (db, path) = temp_db("delete_ticket_orphan_refs");

    // Seed media items referencing poster_still and backdrop_still.
    let items = vec![
        MediaItem {
            path: "/media/t/poster_ref.mkv".into(),
            title: "Poster Ref".into(),
            container: "mkv".into(),
            folder_root: "/media/t".into(),
            poster_path: "/thumbs/still_poster_ref.jpg".into(),
            backdrop_path: String::new(),
            ..Default::default()
        },
        MediaItem {
            path: "/media/t/backdrop_ref.mkv".into(),
            title: "Backdrop Ref".into(),
            container: "mkv".into(),
            folder_root: "/media/t".into(),
            poster_path: String::new(),
            backdrop_path: "/thumbs/still_backdrop_ref.jpg".into(),
            ..Default::default()
        },
    ];
    db.batch_sync_folder("/media/t", &items).unwrap();

    let mk_ticket = |still: &str| {
        db.create_ticket(NewTicket {
            path: "/media/t/any.mkv",
            title: "Ticket",
            rating: 5,
            note: "",
            specs: "",
            barcode: vec![],
            source_id: 0,
            still_path: still,
            material_theme: "classic",
            still_timestamp_sec: -1.0,
            accent_color: "",
        })
        .unwrap()
    };

    // 1. Orphan still (no other ticket or media item references it) -> returns Some(still).
    let t_orphan = mk_ticket("/thumbs/still_unique.jpg");
    assert_eq!(
        db.delete_ticket_returning_orphan_still(t_orphan.id)
            .unwrap(),
        (true, Some("/thumbs/still_unique.jpg".to_string()))
    );

    // 2. Shared by another ticket's still_path -> first delete returns None, second returns Some.
    let t_shared_1 = mk_ticket("/thumbs/still_two_tickets.jpg");
    let t_shared_2 = mk_ticket("/thumbs/still_two_tickets.jpg");
    assert_eq!(
        db.delete_ticket_returning_orphan_still(t_shared_1.id)
            .unwrap(),
        (true, None)
    );
    assert_eq!(
        db.delete_ticket_returning_orphan_still(t_shared_2.id)
            .unwrap(),
        (true, Some("/thumbs/still_two_tickets.jpg".to_string()))
    );

    // 3. Referenced by media_items.poster_path -> returns None.
    let t_poster = mk_ticket("/thumbs/still_poster_ref.jpg");
    assert_eq!(
        db.delete_ticket_returning_orphan_still(t_poster.id)
            .unwrap(),
        (true, None)
    );

    // 4. Referenced by media_items.backdrop_path -> returns None.
    let t_backdrop = mk_ticket("/thumbs/still_backdrop_ref.jpg");
    assert_eq!(
        db.delete_ticket_returning_orphan_still(t_backdrop.id)
            .unwrap(),
        (true, None)
    );

    // 5. Empty still_path -> returns (true, None); non-existent id -> returns (false, None).
    let t_empty = mk_ticket("");
    assert_eq!(
        db.delete_ticket_returning_orphan_still(t_empty.id).unwrap(),
        (true, None)
    );
    assert_eq!(
        db.delete_ticket_returning_orphan_still(999_999).unwrap(),
        (false, None)
    );

    drop(db);
    cleanup_db(&path);
}

#[test]
fn clear_deleted_thumb_refs_10k_media_2k_deleted_benchmark() {
    let (db, path) = temp_db("clear_thumbs_10k_bench");

    let items: Vec<MediaItem> = (0..10_000usize)
        .map(|i| MediaItem {
            path: format!("/media/bench10k/film_{i:05}.mkv"),
            title: format!("Bench Film {i}"),
            container: "mkv".into(),
            folder_root: "/media/bench10k".into(),
            poster_path: if i < 6_000 {
                format!("/thumbs/b_poster_{i:05}.jpg")
            } else {
                String::new()
            },
            backdrop_path: if i < 6_000 {
                format!("/thumbs/b_backdrop_{i:05}.jpg")
            } else {
                String::new()
            },
            ..Default::default()
        })
        .collect();
    db.batch_sync_folder("/media/bench10k", &items).unwrap();
    {
        let conn = db.lock_conn();
        conn.execute("UPDATE media_items SET enrichment_done = 1", [])
            .unwrap();
    }

    let mut deleted: HashSet<String> = HashSet::with_capacity(2_000);
    for i in 0..1_000 {
        deleted.insert(format!("/thumbs/b_poster_{i:05}.jpg"));
    }
    for i in 1_000..2_000 {
        deleted.insert(format!("/thumbs/b_backdrop_{i:05}.jpg"));
    }

    let t0 = Instant::now();
    db.clear_deleted_thumb_refs(&deleted).unwrap();
    let elapsed_ms = t0.elapsed().as_secs_f64() * 1000.0;
    println!(
        "[bench] clear_deleted_thumb_refs (10,000 media_items, 2,000 deleted thumbs): {elapsed_ms:.2} ms"
    );

    let conn = db.lock_reader();
    let posters_reset: i64 = conn
        .query_row(
            "SELECT COUNT(*) FROM media_items WHERE poster_path = '' AND enrichment_done = 0",
            [],
            |r| r.get(0),
        )
        .unwrap();
    let backdrops_cleared_only: i64 = conn
        .query_row(
            "SELECT COUNT(*) FROM media_items WHERE poster_path != '' AND backdrop_path = '' AND enrichment_done = 1",
            [],
            |r| r.get(0),
        )
        .unwrap();
    assert_eq!(posters_reset, 1_000);
    assert_eq!(backdrops_cleared_only, 1_000);

    drop(conn);
    drop(db);
    cleanup_db(&path);
}

#[test]
fn in_memory_db_keeps_single_connection_fallback() {
    let db = LibraryDb::open(Path::new(":memory:")).unwrap();
    assert_eq!(db.read_pool_len(), 0);
    assert_eq!(db.item_count(), 0);
    assert_eq!(db.read_pool_len(), 0);
    assert_eq!(db.shrink_memory(), 1);
}

#[test]
fn iptv_import_and_read_sanitize_crlf_nul_control_chars_while_preserving_commas() {
    let (db, path) = temp_db("iptv_hdr_sanitize");
    let long_ua = "A".repeat(700);
    let m3u = format!(
        "#EXTM3U\n\
         #EXTINF:-1,KodiProp Injection\n\
         #KODIPROP:inputstream.adaptive.stream_headers=User-Agent=InertUA%0D%0AX-Inert-Header%3A%201%00%07&Referer=https%3A%2F%2Fexample.invalid%2F%0D%0A%00%1B\n\
         http://198.51.100.1/ch1.m3u8\n\
         #EXTINF:-1,Browser UA With Comma\n\
         #EXTVLCOPT:http-user-agent=Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko)\x00\x07\n\
         #EXTVLCOPT:http-referrer=https://example.invalid/,X-Comma-Marker: 1\x1f\n\
         http://198.51.100.1/ch2.m3u8\n\
         #EXTINF:-1,Long Header\n\
         #EXTVLCOPT:http-user-agent={long_ua}\n\
         http://198.51.100.1/ch3.m3u8\n"
    );

    assert_eq!(db.import_m3u_content(&m3u).unwrap(), 3);
    let (chs, _, total) = db.list_iptv(None, None, 10, 0).unwrap();
    assert_eq!(total, 3);

    // 1. Percent-encoded CR/LF/NUL/BEL/ESC stripped after URL-decoding
    let ch1 = chs.iter().find(|c| c.name == "KodiProp Injection").unwrap();
    assert!(!ch1.user_agent.chars().any(char::is_control));
    assert!(!ch1.referrer.chars().any(char::is_control));
    assert_eq!(ch1.user_agent, "InertUAX-Inert-Header: 1");
    assert_eq!(ch1.referrer, "https://example.invalid/");

    // 2. Valid commas in browser User-Agent are preserved; control chars stripped
    let ch2 = chs
        .iter()
        .find(|c| c.name == "Browser UA With Comma")
        .unwrap();
    assert_eq!(
        ch2.user_agent,
        "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko)"
    );
    assert!(!ch2.referrer.chars().any(char::is_control));

    // 3. Max length cap enforced (512 bytes)
    let ch3 = chs.iter().find(|c| c.name == "Long Header").unwrap();
    assert_eq!(ch3.user_agent.len(), iptv::MAX_IPTV_HEADER_BYTES);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn migration_v14_scrubs_control_chars_from_legacy_iptv_headers_and_reads_sanitize() {
    let path = std::env::temp_dir().join(format!(
        "luma_db_test_v14_iptv_scrub_{}.db",
        std::process::id()
    ));
    cleanup_db(&path);

    // Create a fresh DB, then downgrade user_version to SCHEMA_VERSION - 1 and inject raw unsanitized rows
    {
        let db = LibraryDb::open(&path).unwrap();
        let conn = db.lock_conn();
        conn.execute(
            "INSERT INTO iptv_channels (name, group_name, url, user_agent, referrer) \
             VALUES ('Legacy Dirty', 'Test', 'http://198.51.100.2/live.m3u8', ?1, ?2)",
            params![
                "Mozilla/5.0 (KHTML, like Gecko)\r\nX-Injected: 1\0",
                "https://ref.example/\r\nX-Ref-Injected: 1\x07"
            ],
        )
        .unwrap();
        conn.pragma_update(None, "user_version", SCHEMA_VERSION - 1)
            .unwrap();
    }

    // Re-opening must run the v14 migration and scrub stored rows in-place
    let db = LibraryDb::open(&path).unwrap();
    {
        let conn = db.lock_reader();
        let ver: i64 = conn
            .pragma_query_value(None, "user_version", |r| r.get(0))
            .unwrap();
        assert_eq!(ver, SCHEMA_VERSION);

        let (raw_ua, raw_ref): (String, String) = conn
            .query_row(
                "SELECT user_agent, referrer FROM iptv_channels WHERE name = 'Legacy Dirty'",
                [],
                |r| Ok((r.get(0)?, r.get(1)?)),
            )
            .unwrap();
        assert!(!raw_ua.chars().any(char::is_control));
        assert!(!raw_ref.chars().any(char::is_control));
        assert_eq!(raw_ua, "Mozilla/5.0 (KHTML, like Gecko)X-Injected: 1");
        assert_eq!(raw_ref, "https://ref.example/X-Ref-Injected: 1");
    }

    // Even if a row is mutated directly in SQLite after migration, both offset and cursor-paged reads sanitize
    {
        let conn = db.lock_conn();
        conn.execute(
            "UPDATE iptv_channels SET user_agent = ?1, referrer = ?2 WHERE name = 'Legacy Dirty'",
            params![
                "DirectWrite\r\nEvil: 1\0",
                "https://direct.example/\r\nX-Injected: 2\x07"
            ],
        )
        .unwrap();
    }
    let (chs, _, _) = db.list_iptv(None, None, 10, 0).unwrap();
    assert_eq!(chs[0].user_agent, "DirectWriteEvil: 1");
    assert_eq!(chs[0].referrer, "https://direct.example/X-Injected: 2");

    let page = db
        .list_iptv_page(IptvListRequest {
            group: None,
            query: None,
            limit: 10,
            offset: 0,
            cursor: Some(IptvCursor {
                after_fav: false,
                after_id: 0,
            }),
            include_meta: false,
        })
        .unwrap();
    assert_eq!(page.channels.len(), 1);
    assert_eq!(page.channels[0].user_agent, "DirectWriteEvil: 1");
    assert_eq!(
        page.channels[0].referrer,
        "https://direct.example/X-Injected: 2"
    );

    drop(db);
    cleanup_db(&path);
}

#[test]
fn iptv_m3u_import_chunks_writes_and_preserves_parsing_and_fts5() {
    let (db, path) = temp_db("iptv_m3u_chunked");

    // Empty / comment-only playlists must not acquire the writer lock or open transactions.
    db.reset_iptv_channel_write_tx_count();
    assert_eq!(
        db.import_m3u_content("#EXTM3U\n# just a comment\n")
            .unwrap(),
        0
    );
    assert_eq!(db.iptv_channel_write_tx_count(), 0);

    // Build 600 channels covering BOM stripping, file:// logo blocking, #EXTGRP, #EXTVLCOPT,
    // #KODIPROP URL decoding, fallback channel numbering, and FTS5 searchable titles.
    let mut m3u =
        String::from("\u{feff}#EXTM3U x-tvg-url=\"https://epg.example.com/playlist.xml\"\n");
    // Channel 1: file:// logo blocked, #EXTGRP override, #KODIPROP URL-decoded UA & Referer
    m3u.push_str(
        "#EXTINF:-1 tvg-id=\"ch_0000\" tvg-logo=\"file:///etc/passwd\" group-title=\"OrigGrp\" catchup=\"append\",Alpha News\n\
         #EXTGRP:OverrideGrp\n\
         #KODIPROP:inputstream.adaptive.stream_headers=User-Agent=Luma%20Agent%2F1.0&Referer=https%3A%2F%2Fref.example%2Fwatch\n\
         http://tv.example/ch/0.m3u8\n",
    );
    // Channel 2: bare URL without #EXTINF -> fallback channel name "频道 2" and default group "默认分组"
    m3u.push_str("http://tv.example/ch/1.m3u8\n");
    // Channels 3..=600
    for i in 2..600 {
        let title = if i == 555 {
            "星辰影院4K".to_string()
        } else {
            format!("Channel {i:04}")
        };
        m3u.push_str(&format!(
            "#EXTINF:-1 tvg-id=\"ch_{i:04}\" tvg-logo=\"https://img.example/{i}.png\" group-title=\"Group{}\",{title}\n\
             #EXTVLCOPT:http-user-agent=VLC/{i}\n\
             #EXTVLCOPT:http-referrer=https://origin.example/{i}\n\
             http://tv.example/ch/{i}.m3u8\n",
            i % 5
        ));
    }

    db.reset_iptv_channel_write_tx_count();
    let imported = db.import_m3u_content(&m3u).unwrap();
    assert_eq!(imported, 600);
    let expected_txs = 600usize.div_ceil(IPTV_CHANNEL_BATCH_TX_SIZE);
    assert!(
        expected_txs >= 3,
        "Expected at least 3 chunks for 600 channels"
    );
    assert_eq!(db.iptv_channel_write_tx_count(), expected_txs);

    let (all_channels, _, total) = db.list_iptv(None, None, 1000, 0).unwrap();
    assert_eq!(total, 600);
    assert_eq!(all_channels.len(), 600);

    // Verify channel 0 semantics: file:// logo blocked, #EXTGRP applied, #KODIPROP decoded
    let ch0 = &all_channels[0];
    assert_eq!(ch0.name, "Alpha News");
    assert_eq!(ch0.group_name, "OverrideGrp");
    assert_eq!(ch0.logo_url, "");
    assert_eq!(ch0.user_agent, "Luma Agent/1.0");
    assert_eq!(ch0.referrer, "https://ref.example/watch");
    assert_eq!(ch0.tvg_id, "ch_0000");
    assert_eq!(ch0.epg_url, "https://epg.example.com/playlist.xml");
    assert_eq!(ch0.catchup, "append");

    // Verify channel 1 bare URL fallback numbering and reset group
    let ch1 = &all_channels[1];
    assert_eq!(ch1.name, "频道 2");
    assert_eq!(ch1.group_name, "默认分组");
    assert_eq!(ch1.user_agent, "");
    assert_eq!(ch1.referrer, "");

    // Verify FTS5 search works across chunked imports
    let (hits, _, hit_total) = db.list_iptv(None, Some("星辰影院"), 20, 0).unwrap();
    assert_eq!(hit_total, 1);
    assert_eq!(hits.len(), 1);
    assert_eq!(hits[0].tvg_id, "ch_0555");
    assert_eq!(hits[0].logo_url, "https://img.example/555.png");
    assert_eq!(hits[0].user_agent, "VLC/555");
    assert_eq!(hits[0].referrer, "https://origin.example/555");

    // Verify ON CONFLICT(url) DO UPDATE preserves existing non-empty logo_url/tvg_id/epg_url/catchup
    let merge_m3u = "#EXTM3U\n\
                     #EXTINF:-1 group-title=\"UpdatedGrp\",星辰影院4K Pro\n\
                     http://tv.example/ch/555.m3u8\n";
    assert_eq!(db.import_m3u_content(merge_m3u).unwrap(), 1);
    let (merged, _, _) = db.list_iptv(None, Some("星辰影院4K Pro"), 10, 0).unwrap();
    assert_eq!(merged.len(), 1);
    assert_eq!(merged[0].group_name, "UpdatedGrp");
    assert_eq!(merged[0].logo_url, "https://img.example/555.png");
    assert_eq!(merged[0].tvg_id, "ch_0555");
    assert_eq!(merged[0].epg_url, "https://epg.example.com/playlist.xml");

    drop(db);
    cleanup_db(&path);
}

#[test]
fn migration_v12_to_v13_replaces_single_column_indexes_with_composite_sort_indexes() {
    let path = std::env::temp_dir().join(format!("luma-mig-v12-v13-{}.db", std::process::id()));
    cleanup_db(&path);

    // Build a v12 database with the four legacy single-column indexes and without the v13 indexes.
    {
        let db_init = LibraryDb::open(&path).unwrap();
        let conn = db_init.lock_conn();
        conn.execute_batch(
            r#"
            INSERT INTO subtitle_cues (media_path, start_sec, end_sec, text)
            VALUES ('/vault/dune.mkv', 12.5, 15.0, 'Fear is the mind-killer');
            DROP INDEX IF EXISTS idx_media_uhd_list;
            DROP INDEX IF EXISTS idx_media_fav_list;
            DROP INDEX IF EXISTS idx_sub_cues_path_start;
            DROP INDEX IF EXISTS idx_scrapbook_path_ts;
            DROP INDEX IF EXISTS idx_iptv_epg_source_url;
            CREATE INDEX idx_media_uhd_hdr ON media_items(is_uhd_hdr);
            CREATE INDEX idx_media_favorite ON media_items(is_favorite);
            CREATE INDEX idx_sub_cues_path ON subtitle_cues(media_path);
            CREATE INDEX idx_scrapbook_path ON scrapbook_frames(media_path);
            PRAGMA user_version = 12;
            "#,
        )
        .unwrap();
    }

    let db = LibraryDb::open(&path).unwrap();
    let conn = db.lock_reader();
    let ver: i64 = conn
        .pragma_query_value(None, "user_version", |r| r.get(0))
        .unwrap();
    assert_eq!(ver, SCHEMA_VERSION);

    // Existing data must be preserved across the migration.
    let cue_text: String = conn
        .query_row(
            "SELECT text FROM subtitle_cues WHERE media_path = '/vault/dune.mkv'",
            [],
            |r| r.get(0),
        )
        .unwrap();
    assert_eq!(cue_text, "Fear is the mind-killer");

    // Legacy single-column indexes must be dropped.
    for legacy in [
        "idx_media_uhd_hdr",
        "idx_media_favorite",
        "idx_sub_cues_path",
        "idx_scrapbook_path",
    ] {
        let count: i64 = conn
            .query_row(
                "SELECT COUNT(*) FROM sqlite_master WHERE type = 'index' AND name = ?1",
                params![legacy],
                |r| r.get(0),
            )
            .unwrap();
        assert_eq!(
            count, 0,
            "legacy single-column index {legacy} should have been dropped in v13 migration"
        );
    }

    // All five new indexes must exist with exact expected sort suffixes.
    for (name, expected_fragment) in [
        (
            "idx_media_uhd_list",
            "(is_uhd_hdr, is_extra ASC, updated_at DESC, size_bytes DESC, id ASC)",
        ),
        (
            "idx_media_fav_list",
            "(is_favorite, is_extra ASC, updated_at DESC, size_bytes DESC, id ASC)",
        ),
        ("idx_sub_cues_path_start", "(media_path, start_sec ASC)"),
        (
            "idx_scrapbook_path_ts",
            "(media_path, timestamp_sec ASC, id DESC)",
        ),
        ("idx_iptv_epg_source_url", "(source_url)"),
    ] {
        let sql: String = conn
            .query_row(
                "SELECT sql FROM sqlite_master WHERE type = 'index' AND name = ?1",
                params![name],
                |r| r.get(0),
            )
            .unwrap_or_else(|e| panic!("missing index {name}: {e}"));
        assert!(
            sql.contains(expected_fragment),
            "index {name} has unexpected DDL: {sql}"
        );
    }

    drop(conn);
    drop(db);
    cleanup_db(&path);
}

#[test]
fn iptv_epg_replace_chunks_writes_and_filters_invalid_programs() {
    let (db, path) = temp_db("iptv_epg_chunked");
    let now_utc = 1_767_200_000i64;
    let source_a = "https://epg.example.com/feed_a.xml";
    let source_b = "https://epg.example.com/feed_b.xml";

    // Seed an unrelated feed that must survive source_a replacement, plus an expired row.
    let initial_b = vec![
        EpgProgram {
            tvg_id: "other_ch".into(),
            start_utc: now_utc + 100,
            end_utc: now_utc + 3600,
            title: "Keep Me".into(),
            description: String::new(),
        },
        EpgProgram {
            tvg_id: "expired_ch".into(),
            start_utc: now_utc - 7200,
            end_utc: now_utc - 3600,
            title: "Expired".into(),
            description: String::new(),
        },
    ];
    assert_eq!(
        db.replace_iptv_epg_programs(source_b, &initial_b, now_utc)
            .unwrap(),
        1
    );

    // Build 3,500 valid programs + 50 expired + 50 inverted (end <= start)
    let mut programs = Vec::with_capacity(3600);
    for i in 0..3500i64 {
        let ch = i % 50;
        let slot = i / 50;
        programs.push(EpgProgram {
            tvg_id: format!("ch_{ch:03}"),
            start_utc: now_utc + slot * 1800,
            end_utc: now_utc + (slot + 1) * 1800,
            title: format!("Program {i}"),
            description: format!("Desc {i}"),
        });
    }
    for i in 0..50i64 {
        programs.push(EpgProgram {
            tvg_id: format!("exp_{i}"),
            start_utc: now_utc - 3600,
            end_utc: now_utc - 1,
            title: "Expired".into(),
            description: String::new(),
        });
        programs.push(EpgProgram {
            tvg_id: format!("inv_{i}"),
            start_utc: now_utc + 3600,
            end_utc: now_utc + 3600,
            title: "Invalid".into(),
            description: String::new(),
        });
    }

    db.reset_iptv_epg_write_tx_count();
    let inserted = db
        .replace_iptv_epg_programs(source_a, &programs, now_utc)
        .unwrap();
    assert_eq!(inserted, 3500);
    // 1 delete transaction + ceil(3500 / 1000) = 4 insert transactions = 5 total (>= 4).
    let expected_txs = 1 + 3500usize.div_ceil(EPG_PROGRAM_BATCH_TX_SIZE);
    assert!(expected_txs >= 4);
    assert_eq!(db.iptv_epg_write_tx_count(), expected_txs);

    let count_a: i64 = db
        .lock_reader()
        .query_row(
            "SELECT COUNT(*) FROM iptv_epg_programs WHERE source_url = ?1",
            params![source_a],
            |r| r.get(0),
        )
        .unwrap();
    let count_b: i64 = db
        .lock_reader()
        .query_row(
            "SELECT COUNT(*) FROM iptv_epg_programs WHERE source_url = ?1",
            params![source_b],
            |r| r.get(0),
        )
        .unwrap();
    assert_eq!(count_a, 3500);
    assert_eq!(count_b, 1);

    // Replacing with only expired entries performs 1 delete tx and leaves 0 rows for source_a.
    db.reset_iptv_epg_write_tx_count();
    assert_eq!(
        db.replace_iptv_epg_programs(source_a, &[], now_utc)
            .unwrap(),
        0
    );
    assert_eq!(db.iptv_epg_write_tx_count(), 1);
    let count_a_after: i64 = db
        .lock_reader()
        .query_row(
            "SELECT COUNT(*) FROM iptv_epg_programs WHERE source_url = ?1",
            params![source_a],
            |r| r.get(0),
        )
        .unwrap();
    assert_eq!(count_a_after, 0);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn composite_sort_indexes_avoid_temp_btree_and_epg_full_scan() {
    let (db, path) = temp_db("composite_sort_indexes_plan");

    // Seed media_items with 4K, favorites, extras, and tie-breaking timestamps/sizes.
    let mut items = Vec::new();
    for i in 0..30 {
        let is_4k = i % 2 == 0;
        let is_fav = i % 3 == 0;
        let is_extra = i >= 24;
        let badges = if is_4k {
            vec!["4K".to_string(), "HDR10".to_string()]
        } else {
            vec!["1080P".to_string()]
        };
        items.push(MediaItem {
            path: format!("/vault/film_{i:02}.mkv"),
            title: format!("Film {i:02}"),
            year: Some(2020 + (i % 5)),
            container: "MKV".into(),
            badges,
            size_bytes: 1_000_000 * ((i % 4) as i64 + 1),
            mtime_sec: 1_700_000_000 + i as i64,
            is_favorite: is_fav,
            is_extra,
            folder_root: "/vault".into(),
            ..Default::default()
        });
    }
    db.upsert_media_chunk("/vault", &items).unwrap();
    // Spread updated_at deterministically and mark favorites across rows so recency ordering is non-trivial.
    {
        let conn = db.lock_conn();
        for i in 0..30 {
            let ts = format!("2026-01-{:02} 12:00:00", (i % 10) + 1);
            let is_fav = i64::from(i % 3 == 0);
            conn.execute(
                "UPDATE media_items SET updated_at = ?1, is_favorite = ?2 WHERE path = ?3",
                params![ts, is_fav, format!("/vault/film_{i:02}.mkv")],
            )
            .unwrap();
        }
    }

    // Seed subtitle cues out of chronological order.
    let cues = vec![
        SubtitleCue {
            start_sec: 45.0,
            end_sec: 48.0,
            text: "Third cue".into(),
        },
        SubtitleCue {
            start_sec: 10.5,
            end_sec: 13.0,
            text: "First cue".into(),
        },
        SubtitleCue {
            start_sec: 22.0,
            end_sec: 25.0,
            text: "Second cue".into(),
        },
    ];
    db.replace_subtitle_cues("/vault/film_00.mkv", &cues)
        .unwrap();

    // Seed scrapbook frames including duplicate timestamps to verify timestamp_sec ASC, id DESC.
    let f1 = db
        .create_scrapbook_frame(NewScrapbookFrame {
            media_path: "/vault/film_00.mkv",
            title: "Film 00",
            timestamp_sec: 120.0,
            subtitle_text: "Late frame",
            image_path: "/tmp/f1.jpg",
            palette: vec![],
            note: "",
        })
        .unwrap();
    let f2 = db
        .create_scrapbook_frame(NewScrapbookFrame {
            media_path: "/vault/film_00.mkv",
            title: "Film 00",
            timestamp_sec: 30.0,
            subtitle_text: "Early frame A",
            image_path: "/tmp/f2.jpg",
            palette: vec![],
            note: "",
        })
        .unwrap();
    let f3 = db
        .create_scrapbook_frame(NewScrapbookFrame {
            media_path: "/vault/film_00.mkv",
            title: "Film 00",
            timestamp_sec: 30.0,
            subtitle_text: "Early frame B",
            image_path: "/tmp/f3.jpg",
            palette: vec![],
            note: "",
        })
        .unwrap();

    // Seed IPTV EPG programs from two sources.
    let now_utc = 1_700_000_000i64;
    let epg_a = vec![crate::providers::iptv::EpgProgram {
        tvg_id: "ch1".into(),
        start_utc: now_utc + 60,
        end_utc: now_utc + 3600,
        title: "Show A".into(),
        description: "Desc A".into(),
    }];
    let epg_b = vec![crate::providers::iptv::EpgProgram {
        tvg_id: "ch2".into(),
        start_utc: now_utc + 60,
        end_utc: now_utc + 3600,
        title: "Show B".into(),
        description: "Desc B".into(),
    }];
    db.replace_iptv_epg_programs("https://epg.example/a.xml", &epg_a, now_utc)
        .unwrap();
    db.replace_iptv_epg_programs("https://epg.example/b.xml", &epg_b, now_utc)
        .unwrap();

    // Helper to collect EXPLAIN QUERY PLAN detail lines.
    let explain_sql = |sql: &str, binds: &[rusqlite::types::Value]| -> String {
        let conn = db.lock_reader();
        let mut stmt = conn.prepare(&format!("EXPLAIN QUERY PLAN {sql}")).unwrap();
        let refs: Vec<&dyn rusqlite::ToSql> =
            binds.iter().map(|v| v as &dyn rusqlite::ToSql).collect();
        let rows = stmt
            .query_map(refs.as_slice(), |r| r.get::<_, String>(3))
            .unwrap()
            .collect::<rusqlite::Result<Vec<_>>>()
            .unwrap();
        rows.join(" | ")
    };

    // 1. 4K filter: both build_media_query and build_media_cursor_query must use idx_media_uhd_list with no temp B-tree.
    let (uhd_legacy_sql, _, uhd_legacy_binds, _) = db.build_media_query(
        MediaQueryOpts {
            query: None,
            filter: Some("4k"),
            folder: None,
            after_id: None,
            force_like_fallback: false,
        },
        10,
        0,
    );
    let uhd_legacy_vals: Vec<rusqlite::types::Value> = uhd_legacy_binds
        .into_iter()
        .map(rusqlite::types::Value::Text)
        .collect();
    let uhd_legacy_plan = explain_sql(&uhd_legacy_sql, &uhd_legacy_vals);
    assert!(
        uhd_legacy_plan.contains("idx_media_uhd_list"),
        "expected idx_media_uhd_list for 4k build_media_query, got: {uhd_legacy_plan}"
    );
    assert!(
        !uhd_legacy_plan.contains("USE TEMP B-TREE FOR ORDER BY"),
        "unexpected temp B-tree sort for 4k build_media_query: {uhd_legacy_plan}"
    );

    let (uhd_cursor_sql, _, uhd_cursor_binds, _, _) = db.build_media_cursor_query(
        None,
        Some("4k"),
        None,
        MediaSort::Recent,
        false,
        None,
        None,
        false,
        11,
        0,
        MEDIA_SELECT_COLUMNS,
    );
    let uhd_cursor_plan = explain_sql(&uhd_cursor_sql, &uhd_cursor_binds);
    assert!(
        uhd_cursor_plan.contains("idx_media_uhd_list"),
        "expected idx_media_uhd_list for 4k build_media_cursor_query, got: {uhd_cursor_plan}"
    );
    assert!(
        !uhd_cursor_plan.contains("USE TEMP B-TREE FOR ORDER BY"),
        "unexpected temp B-tree sort for 4k build_media_cursor_query: {uhd_cursor_plan}"
    );

    // 2. Favorites filter: both build_media_query and build_media_cursor_query must use idx_media_fav_list with no temp B-tree.
    let (fav_legacy_sql, _, fav_legacy_binds, _) = db.build_media_query(
        MediaQueryOpts {
            query: None,
            filter: Some("favorites"),
            folder: None,
            after_id: None,
            force_like_fallback: false,
        },
        10,
        0,
    );
    let fav_legacy_vals: Vec<rusqlite::types::Value> = fav_legacy_binds
        .into_iter()
        .map(rusqlite::types::Value::Text)
        .collect();
    let fav_legacy_plan = explain_sql(&fav_legacy_sql, &fav_legacy_vals);
    assert!(
        fav_legacy_plan.contains("idx_media_fav_list"),
        "expected idx_media_fav_list for favorites build_media_query, got: {fav_legacy_plan}"
    );
    assert!(
        !fav_legacy_plan.contains("USE TEMP B-TREE FOR ORDER BY"),
        "unexpected temp B-tree sort for favorites build_media_query: {fav_legacy_plan}"
    );

    let (fav_cursor_sql, _, fav_cursor_binds, _, _) = db.build_media_cursor_query(
        None,
        Some("favorites"),
        None,
        MediaSort::Recent,
        false,
        None,
        None,
        false,
        11,
        0,
        MEDIA_SELECT_COLUMNS,
    );
    let fav_cursor_plan = explain_sql(&fav_cursor_sql, &fav_cursor_binds);
    assert!(
        fav_cursor_plan.contains("idx_media_fav_list"),
        "expected idx_media_fav_list for favorites build_media_cursor_query, got: {fav_cursor_plan}"
    );
    assert!(
        !fav_cursor_plan.contains("USE TEMP B-TREE FOR ORDER BY"),
        "unexpected temp B-tree sort for favorites build_media_cursor_query: {fav_cursor_plan}"
    );

    // 3. list_subtitle_cues: must use idx_sub_cues_path_start with no temp B-tree.
    let sub_plan = explain_sql(
        "SELECT start_sec, end_sec, text FROM subtitle_cues WHERE media_path = ?1 ORDER BY start_sec ASC LIMIT ?2",
        &[
            rusqlite::types::Value::Text("/vault/film_00.mkv".into()),
            rusqlite::types::Value::Integer(100),
        ],
    );
    assert!(
        sub_plan.contains("idx_sub_cues_path_start"),
        "expected idx_sub_cues_path_start for list_subtitle_cues, got: {sub_plan}"
    );
    assert!(
        !sub_plan.contains("USE TEMP B-TREE FOR ORDER BY"),
        "unexpected temp B-tree sort for list_subtitle_cues: {sub_plan}"
    );

    // 4. list_scrapbook_frames_paged: must use idx_scrapbook_path_ts with no temp B-tree.
    let scrapbook_plan = explain_sql(
        "SELECT id, media_path, title, timestamp_sec, subtitle_text, image_path, palette_json, note, created_at \
         FROM scrapbook_frames WHERE media_path = ?1 ORDER BY timestamp_sec ASC, id DESC LIMIT ?2 OFFSET ?3",
        &[
            rusqlite::types::Value::Text("/vault/film_00.mkv".into()),
            rusqlite::types::Value::Integer(50),
            rusqlite::types::Value::Integer(0),
        ],
    );
    assert!(
        scrapbook_plan.contains("idx_scrapbook_path_ts"),
        "expected idx_scrapbook_path_ts for list_scrapbook_frames_paged, got: {scrapbook_plan}"
    );
    assert!(
        !scrapbook_plan.contains("USE TEMP B-TREE FOR ORDER BY"),
        "unexpected temp B-tree sort for list_scrapbook_frames_paged: {scrapbook_plan}"
    );

    // 5. replace_iptv_epg_programs delete: must search via idx_iptv_epg_source_url, never SCAN iptv_epg_programs.
    let epg_del_plan = {
        let conn = db.lock_conn();
        let mut stmt = conn
            .prepare("EXPLAIN QUERY PLAN DELETE FROM iptv_epg_programs WHERE source_url = ?1")
            .unwrap();
        let rows = stmt
            .query_map(params!["https://epg.example/a.xml"], |r| {
                r.get::<_, String>(3)
            })
            .unwrap()
            .collect::<rusqlite::Result<Vec<_>>>()
            .unwrap();
        rows.join(" | ")
    };
    assert!(
        epg_del_plan.contains("idx_iptv_epg_source_url"),
        "expected idx_iptv_epg_source_url for EPG delete, got: {epg_del_plan}"
    );
    assert!(
        !epg_del_plan.contains("SCAN iptv_epg_programs"),
        "unexpected full-table SCAN on iptv_epg_programs: {epg_del_plan}"
    );

    // Verify exact ordering, cursor pagination, and row counts are preserved across all five queries.
    for filter in ["4k", "favorites"] {
        let expected_total = if filter == "4k" { 15 } else { 10 };
        let (legacy_all, legacy_total, legacy_has_more) = db
            .list_media_page(None, Some(filter), None, 50, 0, None)
            .unwrap();
        assert_eq!(legacy_total, expected_total);
        assert!(!legacy_has_more);
        let legacy_ids: Vec<i64> = legacy_all.iter().map(|m| m.id).collect();

        let mut cursor_ids = Vec::new();
        let mut cursor: Option<MediaCursor> = None;
        loop {
            let (page, total, has_more, next_cursor) = db
                .list_media_page_cursor(MediaPageRequest {
                    query: None,
                    filter: Some(filter),
                    folder: None,
                    limit: 4,
                    offset: 0,
                    sort: MediaSort::Recent,
                    ascending: false,
                    cursor: cursor.as_ref(),
                    include_total: true,
                })
                .unwrap();
            assert_eq!(total, expected_total);
            cursor_ids.extend(page.into_iter().map(|m| m.id));
            if !has_more {
                break;
            }
            cursor = next_cursor;
            assert!(cursor.is_some());
        }
        assert_eq!(
            cursor_ids, legacy_ids,
            "cursor pagination order must match legacy order for filter={filter}"
        );
    }

    let ordered_cues = db.list_subtitle_cues("/vault/film_00.mkv", 10).unwrap();
    let cue_starts: Vec<f64> = ordered_cues.iter().map(|c| c.start_sec).collect();
    assert_eq!(cue_starts, vec![10.5, 22.0, 45.0]);

    let ordered_frames = db
        .list_scrapbook_frames_paged(Some("/vault/film_00.mkv"), 10, 0)
        .unwrap();
    let frame_ids: Vec<i64> = ordered_frames.iter().map(|f| f.id).collect();
    assert_eq!(
        frame_ids,
        vec![f3.id, f2.id, f1.id],
        "scrapbook frames must order by timestamp_sec ASC, id DESC"
    );

    // Replacing source A must leave source B intact.
    let replaced = db
        .replace_iptv_epg_programs("https://epg.example/a.xml", &[], now_utc)
        .unwrap();
    assert_eq!(replaced, 0);
    let remaining_b: i64 = db
        .lock_reader()
        .query_row(
            "SELECT COUNT(*) FROM iptv_epg_programs WHERE source_url = 'https://epg.example/b.xml'",
            [],
            |r| r.get(0),
        )
        .unwrap();
    assert_eq!(remaining_b, 1);

    drop(db);
    cleanup_db(&path);
}

#[test]
fn iptv_epg_replace_allows_concurrent_foreground_write_without_stall() {
    let (db, path) = temp_db("iptv_epg_concurrent_fg");
    let now_utc = 1_767_200_000i64;

    // Seed one channel so we can exercise both set_setting and toggle_iptv_fav as foreground writes.
    assert_eq!(
        db.import_m3u_content("#EXTM3U\n#EXTINF:-1,FG Test\nhttp://tv.example/fg.m3u8\n")
            .unwrap(),
        1
    );
    let (chs, _, _) = db.list_iptv(None, None, 10, 0).unwrap();
    let ch_id = chs[0].id;

    let mut programs = Vec::with_capacity(20_000);
    for i in 0..20_000i64 {
        let ch = i % 200;
        let slot = i / 200;
        programs.push(EpgProgram {
            tvg_id: format!("bench_ch_{ch:03}"),
            start_utc: now_utc + slot * 1800,
            end_utc: now_utc + (slot + 1) * 1800,
            title: format!("Bench Program {i}"),
            description: format!("Benchmark description payload for program {i}"),
        });
    }

    db.reset_iptv_epg_write_tx_count();
    let db_bg = db.clone();
    let bg_handle = std::thread::spawn(move || {
        let start = Instant::now();
        let inserted = db_bg
            .replace_iptv_epg_programs("https://epg.example.com/bench.xml", &programs, now_utc)
            .unwrap();
        (inserted, start.elapsed())
    });

    // Wait until the background EPG replacement has started and committed its initial delete tx.
    let wait_start = Instant::now();
    while db.iptv_epg_write_tx_count() < 1 {
        assert!(
            wait_start.elapsed() < Duration::from_secs(5),
            "Timed out waiting for background EPG replacement to begin"
        );
        std::thread::yield_now();
    }

    let fg_start = Instant::now();
    db.set_setting("iptv_fg_probe", "responsive").unwrap();
    let fav_state = db.toggle_iptv_fav(ch_id).unwrap();
    let fg_elapsed = fg_start.elapsed();
    let tx_count_at_fg_done = db.iptv_epg_write_tx_count();

    let (inserted, epg_elapsed) = bg_handle.join().unwrap();
    let final_tx_count = db.iptv_epg_write_tx_count();

    assert_eq!(inserted, 20_000);
    assert_eq!(
        final_tx_count,
        1 + 20_000usize.div_ceil(EPG_PROGRAM_BATCH_TX_SIZE)
    );
    assert!(fav_state);
    assert_eq!(
        db.get_setting("iptv_fg_probe").as_deref(),
        Some("responsive")
    );
    assert!(
        tx_count_at_fg_done < final_tx_count,
        "Foreground write should complete between EPG chunks before full refresh ends \
         (fg_done at tx {tx_count_at_fg_done}/{final_tx_count}, fg={fg_elapsed:?}, epg={epg_elapsed:?})"
    );
    assert!(
        fg_elapsed < Duration::from_millis(50),
        "Foreground write stalled during 20,000-row EPG refresh: fg={fg_elapsed:?}, epg={epg_elapsed:?}"
    );

    drop(db);
    cleanup_db(&path);
}

#[test]
fn composite_sort_indexes_regression_guard_requires_all_five_definitions() {
    let (db, path) = temp_db("composite_sort_indexes_regression");
    let conn = db.lock_reader();

    for (name, expected_suffix) in [
        (
            "idx_media_uhd_list",
            "(is_uhd_hdr, is_extra ASC, updated_at DESC, size_bytes DESC, id ASC)",
        ),
        (
            "idx_media_fav_list",
            "(is_favorite, is_extra ASC, updated_at DESC, size_bytes DESC, id ASC)",
        ),
        ("idx_sub_cues_path_start", "(media_path, start_sec ASC)"),
        (
            "idx_scrapbook_path_ts",
            "(media_path, timestamp_sec ASC, id DESC)",
        ),
        ("idx_iptv_epg_source_url", "(source_url)"),
    ] {
        let sql: String = conn
            .query_row(
                "SELECT sql FROM sqlite_master WHERE type = 'index' AND name = ?1",
                params![name],
                |r| r.get(0),
            )
            .unwrap_or_else(|e| panic!("regression: required index {name} is missing: {e}"));
        assert!(
            sql.contains(expected_suffix),
            "regression: index {name} lost expected column/sort suffix {expected_suffix}: {sql}"
        );
    }

    for legacy in [
        "idx_media_uhd_hdr",
        "idx_media_favorite",
        "idx_sub_cues_path",
        "idx_scrapbook_path",
    ] {
        let exists: i64 = conn
            .query_row(
                "SELECT COUNT(*) FROM sqlite_master WHERE type = 'index' AND name = ?1",
                params![legacy],
                |r| r.get(0),
            )
            .unwrap();
        assert_eq!(
            exists, 0,
            "regression: superseded single-column index {legacy} must not be created on fresh DBs"
        );
    }

    drop(conn);
    drop(db);
    cleanup_db(&path);
}
