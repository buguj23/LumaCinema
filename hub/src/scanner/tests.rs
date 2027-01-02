use super::*;

#[test]
fn parser_preserves_embedded_title_years_and_multi_episodes() {
    let ww = parse_filename_metadata("Wonder.Woman.1984.2020.2160p.DV.mkv", "mkv");
    assert_eq!(ww.title, "Wonder Woman 1984");
    assert_eq!(ww.year, Some(2020));
    assert!(ww.badges.contains(&"4K".to_string()));
    assert!(ww.badges.contains(&"DV".to_string()));

    let br = parse_filename_metadata("Blade.Runner.2022.Black.Out.2017.1080p", "mkv");
    assert_eq!(br.title, "Blade Runner 2022 Black Out");
    assert_eq!(br.year, Some(2017));

    let od = parse_filename_metadata("2001.A.Space.Odyssey.1968.2160p.HDR10.Atmos", "mkv");
    assert_eq!(od.title, "2001 A Space Odyssey");
    assert_eq!(od.year, Some(1968));

    let adv = parse_filename_metadata("Adventure.Time.DVDRip", "mkv");
    assert_eq!(adv.title, "Adventure Time");
    assert!(!adv.badges.contains(&"DV".to_string()));

    let ep1 = parse_filename_metadata("Show.2020.S01E01E02.1080p.TrueHD", "mkv");
    assert_eq!(ep1.title, "Show");
    assert_eq!(ep1.year, Some(2020));
    assert_eq!(ep1.season_episode.as_deref(), Some("S01E01"));
    assert!(!ep1.badges.contains(&"Atmos".to_string()));

    let ep2 = parse_filename_metadata("Doctor.Who.1x05.720p", "mkv");
    assert_eq!(ep2.title, "Doctor Who");
    assert_eq!(ep2.season_episode.as_deref(), Some("S01E05"));

    // Intra-word hyphens preserved!
    let sm = parse_filename_metadata("Spider-Man.Across.the.Spider-Verse.2023.2160p.HDR", "mkv");
    assert_eq!(sm.title, "Spider-Man Across the Spider-Verse");
    assert_eq!(sm.year, Some(2023));

    let we = parse_filename_metadata("WALL-E.2008.1080p", "mkv");
    assert_eq!(we.title, "WALL-E");
    assert_eq!(we.year, Some(2008));

    // Natural anime BDRip subtitle preservation (hyphens, parens, ver.)
    let mv = parse_filename_metadata("Chou Kaguya-hime! - Reply (かぐや＆彩葉 ver.) MV", "mkv");
    assert_eq!(mv.title, "Chou Kaguya-hime! - Reply (かぐや＆彩葉 ver.) MV");

    let bdrip = parse_filename_metadata("[H-Enc] Chou Kaguya-hime! (BDRip 1080p HEVC FLAC)", "mkv");
    assert!(bdrip.badges.contains(&"1080P".to_string()));
    assert!(bdrip.badges.contains(&"HEVC".to_string()));
    assert!(bdrip.badges.contains(&"FLAC".to_string()));

    // Extra directory recognition
    let root = Path::new("/anime/[H-Enc] Chou Kaguya-hime! (BDRip 1080p HEVC FLAC)");
    assert!(!is_extra_media_path(
        &root.join("Chou Kaguya-hime!.mkv"),
        root,
        "Chou Kaguya-hime!"
    ));
    assert!(is_extra_media_path(
        &root.join("Extra/Menu.mkv"),
        root,
        "Menu"
    ));
}

#[test]
fn scrub_cache_lru_evicts_oldest_files_over_limit() {
    let dir = std::env::temp_dir().join(format!("luma_scrub_lru_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    for i in 0..6 {
        std::fs::write(dir.join(format!("scrub_{i}.jpg")), vec![0xAB; 1024]).unwrap();
        std::thread::sleep(Duration::from_millis(12));
    }
    let removed = prune_scrub_cache_dir(&dir, 100 * 1024 * 1024, 3);
    assert_eq!(removed, 3);
    let remaining = std::fs::read_dir(&dir).unwrap().count();
    assert_eq!(remaining, 3);
    let _ = std::fs::remove_dir_all(&dir);
}

#[tokio::test]
async fn barcode_samples_entire_duration_not_just_first_24s() {
    // Generate a 60s video: 26s pure black intro + 34s pure red
    let tmp = std::env::temp_dir().join(format!("luma_barcode_test_{}.mkv", std::process::id()));
    let st = std::process::Command::new("ffmpeg")
        .args([
            "-y",
            "-hide_banner",
            "-loglevel",
            "error",
            "-f",
            "lavfi",
            "-i",
            "color=c=black:s=160x90:r=5:d=26",
            "-f",
            "lavfi",
            "-i",
            "color=c=red:s=160x90:r=5:d=34",
            "-filter_complex",
            "[0:v][1:v]concat=n=2:v=1:a=0[v]",
            "-map",
            "[v]",
            "-c:v",
            "ffv1",
            &tmp.to_string_lossy(),
        ])
        .status()
        .expect("ffmpeg must be installed");
    assert!(st.success());

    let bars = extract_real_movie_barcode_async(&tmp).await;
    let _ = std::fs::remove_file(&tmp);

    assert_eq!(bars.len(), 96);
    // First bars (t=2s) are black; second-half bars (t>30s) MUST be bright red, proving full-duration 96-slice sampling!
    let red_count = bars
        .iter()
        .filter(|hex| {
            u8::from_str_radix(&hex[1..3], 16).unwrap_or(0) > 180
                && u8::from_str_radix(&hex[3..5], 16).unwrap_or(255) < 40
        })
        .count();
    assert!(
        red_count >= 36,
        "Expected >=36 red bars out of 96 from second half of 60s clip, got {red_count}"
    );
}

#[test]
fn anime_fansub_parser_strips_groups_parses_episodes_modern_badges_and_futuristic_years() {
    // 1. VCB-Studio bracket episode + special chars
    let frieren = parse_filename_metadata(
        "[VCB-Studio] Sousou no Frieren [01][Ma10p_1080p][x265_flac] & 100% 'Test'",
        "mkv",
    );
    assert_eq!(frieren.title, "Sousou no Frieren");
    assert_eq!(frieren.season_episode.as_deref(), Some("S01E01"));
    assert!(frieren.badges.contains(&"1080P".to_string()));
    assert!(frieren.badges.contains(&"HEVC".to_string()));
    assert!(frieren.badges.contains(&"10-bit".to_string()));
    assert!(frieren.badges.contains(&"FLAC".to_string()));

    // 2. Bracketed v2 revision + SubsPlease dash episode + EMBER SxxExx + CJK + OVA + SP
    let v2 = parse_filename_metadata("[VCB-Studio] Sousou no Frieren [02v2][1080p]", "mkv");
    assert_eq!(v2.title, "Sousou no Frieren");
    assert_eq!(v2.season_episode.as_deref(), Some("S01E02"));

    let sp_ep = parse_filename_metadata("[SubsPlease] Dandadan - 05 (1080p) [A1B2C3D4]", "mkv");
    assert_eq!(sp_ep.title, "Dandadan");
    assert_eq!(sp_ep.season_episode.as_deref(), Some("S01E05"));

    let cjk = parse_filename_metadata("葬送的芙莉莲 第12话 1080p60 AV1 OPUS", "mkv");
    assert_eq!(cjk.title, "葬送的芙莉莲");
    assert_eq!(cjk.season_episode.as_deref(), Some("S01E12"));
    assert!(cjk.badges.contains(&"1080P60".to_string()));
    assert!(cjk.badges.contains(&"AV1".to_string()));
    assert!(cjk.badges.contains(&"Opus".to_string()));

    let ova = parse_filename_metadata("[EMBER] Violet Evergarden [OVA][1080p]", "mkv");
    assert_eq!(ova.title, "Violet Evergarden");
    assert_eq!(ova.season_episode.as_deref(), Some("OVA"));

    let sp = parse_filename_metadata("Anime.Show.SP01.720p.VP9", "mkv");
    assert_eq!(sp.title, "Anime Show");
    assert_eq!(sp.season_episode.as_deref(), Some("SP01"));
    assert!(sp.badges.contains(&"VP9".to_string()));

    let ep = parse_filename_metadata("My.Series.EP07.4K60.HDR10+.H.265", "mkv");
    assert_eq!(ep.title, "My Series");
    assert_eq!(ep.season_episode.as_deref(), Some("S01E07"));
    assert!(ep.badges.contains(&"4K60".to_string()));
    assert!(ep.badges.contains(&"HDR10+".to_string()));
    assert!(ep.badges.contains(&"HEVC".to_string()));

    // 3. Futuristic years (Blade Runner 2049 / Cyberpunk 2077) MUST NOT be stripped as release years!
    let br2049 = parse_filename_metadata("Blade Runner 2049", "mkv");
    assert_eq!(br2049.title, "Blade Runner 2049");
    assert_eq!(br2049.year, None);

    let br2049_full = parse_filename_metadata(
        "Blade.Runner.2049.2017.2160p.IMAX.BDRemux.H.264.HDR10",
        "mkv",
    );
    assert_eq!(br2049_full.title, "Blade Runner 2049");
    assert_eq!(br2049_full.year, Some(2017));
    assert!(br2049_full.badges.contains(&"4K".to_string()));
    assert!(br2049_full.badges.contains(&"IMAX".to_string()));
    assert!(br2049_full.badges.contains(&"BDRemux".to_string()));
    assert!(br2049_full.badges.contains(&"AVC".to_string()));
    assert!(br2049_full.badges.contains(&"HDR10".to_string()));

    let cp2077 = parse_filename_metadata("Cyberpunk 2077", "mkv");
    assert_eq!(cp2077.title, "Cyberpunk 2077");
    assert_eq!(cp2077.year, None);

    // 4. [H-Enc] prefix stripped from title too
    let kaguya =
        parse_filename_metadata("[H-Enc] Chou Kaguya-hime! (BDRip 1080p HEVC FLAC)", "mkv");
    assert_eq!(kaguya.title, "Chou Kaguya-hime!");
}

#[test]
fn scanner_reports_missing_forbidden_and_db_commit_failures_as_errors() {
    let base = std::env::temp_dir().join(format!("luma_scan_errors_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    std::fs::create_dir_all(&base).unwrap();
    let td = base.join("thumbs");
    let db = LibraryDb::open(&base.join("test.db")).unwrap();

    let missing = scan_directory(&db, &base.join("does_not_exist"), &td);
    assert!(
        matches!(missing, Err(ScanError::NotFound(_))),
        "missing scan root must return an error, got {missing:?}"
    );

    let root = base.join("library");
    std::fs::create_dir_all(&root).unwrap();
    std::fs::write(root.join("InsertBlocked.2024.mkv"), b"nonempty").unwrap();
    {
        let raw = rusqlite::Connection::open(base.join("test.db")).unwrap();
        raw.execute_batch(
            "CREATE TRIGGER block_media_insert BEFORE INSERT ON media_items \
             BEGIN SELECT RAISE(ABORT, 'injected scan failure'); END;",
        )
        .unwrap();
    }
    let failed = scan_directory(&db, &root, &td);
    assert!(
        matches!(failed, Err(ScanError::Db(_))),
        "database commit failure must be reported as Err(Db), got {failed:?}"
    );
    assert_eq!(db.item_count(), 0);

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}

#[cfg(unix)]
#[test]
fn scanner_incomplete_walk_does_not_prune_unreadable_subtree() {
    use std::os::unix::fs::PermissionsExt;
    let base = std::env::temp_dir().join(format!("luma_scan_partial_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    let root = base.join("library");
    let hidden = root.join("hidden");
    std::fs::create_dir_all(&hidden).unwrap();
    let visible = root.join("Visible.2024.mkv");
    let hidden_file = hidden.join("Hidden.2024.mkv");
    std::fs::write(&visible, b"visible_bytes").unwrap();
    std::fs::write(&hidden_file, b"hidden_bytes").unwrap();
    let td = base.join("thumbs");
    let db = LibraryDb::open(&base.join("test.db")).unwrap();

    let first = scan_directory(&db, &root, &td).expect("initial scan");
    assert!(first.is_complete());
    assert_eq!(first.indexed, 2);
    let hidden_path = hidden_file.to_string_lossy().to_string();
    assert!(db.toggle_favorite(&hidden_path, 0).unwrap());

    std::fs::set_permissions(&hidden, std::fs::Permissions::from_mode(0o000)).unwrap();
    let partial = scan_directory(&db, &root, &td);
    // Restore permissions BEFORE assertions so cleanup always succeeds.
    std::fs::set_permissions(&hidden, std::fs::Permissions::from_mode(0o755)).unwrap();

    let report = partial.expect("partial traversal should return a report with errors");
    assert!(
        !report.is_complete(),
        "unreadable subtree must be marked incomplete"
    );
    assert!(!report.errors.is_empty());
    assert_eq!(report.pruned, 0, "incomplete scan must never prune records");
    assert_eq!(report.indexed, 1);

    let items = db.list_media(None, None, None, 50, 0).unwrap();
    let kept = items
        .iter()
        .find(|m| m.path == hidden_path)
        .expect("unreadable-but-existing media record must be preserved");
    assert!(
        kept.is_favorite,
        "favorite flag must not be lost on partial scan"
    );
    assert!(hidden_file.exists());

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn scanner_zero_media_with_non_media_file_preserves_user_state() {
    let base = std::env::temp_dir().join(format!("luma_scan_zero_txt_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    let root = base.join("music");
    std::fs::create_dir_all(&root).unwrap();
    let wav = root.join("A.wav");
    let wav_path = wav.to_string_lossy().to_string();
    std::fs::write(&wav, b"RIFF0000WAVEfmt ").unwrap();
    let td = base.join("thumbs");
    let db = LibraryDb::open(&base.join("test.db")).unwrap();

    let first = scan_directory(&db, &root, &td).expect("initial scan");
    assert!(first.is_complete());
    assert_eq!(first.indexed, 1);
    assert!(db.toggle_favorite(&wav_path, 0).unwrap());
    db.save_progress(&wav_path, "A", 33.5, 90.0, 0, false)
        .unwrap();
    let orig_id = db
        .list_media(None, None, None, 10, 0)
        .unwrap()
        .into_iter()
        .find(|m| m.path == wav_path)
        .unwrap()
        .id;

    std::fs::remove_file(&wav).unwrap();
    std::fs::write(root.join("README.txt"), b"not media").unwrap();
    let empty_scan = scan_directory(&db, &root, &td).expect("zero-media scan");
    assert_eq!(
        empty_scan.pruned, 0,
        "Zero-media scan with README.txt must NOT prune existing media records"
    );
    assert!(
        !empty_scan.is_complete(),
        "Zero-media anti-wipe guard must report incomplete so callers do not assume clean wipe"
    );
    assert!(!empty_scan.errors.is_empty());

    std::fs::write(&wav, b"RIFF0000WAVEfmt ").unwrap();
    let restored = scan_directory(&db, &root, &td).expect("restored scan");
    assert!(restored.is_complete());
    let item = db
        .list_media(None, None, None, 10, 0)
        .unwrap()
        .into_iter()
        .find(|m| m.path == wav_path)
        .unwrap();
    assert_eq!(
        item.id, orig_id,
        "Restored file must keep its original DB id"
    );
    assert!(item.is_favorite, "Favorite flag must be preserved");
    assert!(!item.is_watched, "Watched flag must be preserved");
    assert_eq!(item.resume_sec, 33.5, "Resume position must be preserved");

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}

#[cfg(unix)]
#[test]
fn scanner_skips_zero_byte_files_and_scans_symlink_dirs_safely_with_cycle_guard() {
    use std::os::unix::fs::symlink;
    let pid = std::process::id();
    let base = std::env::temp_dir().join(format!("luma_scan_sym_zero_{pid}"));
    let root = base.join("library");
    let nas_target = base.join("nas_mount");
    let _ = std::fs::remove_dir_all(&base);
    std::fs::create_dir_all(&root).unwrap();
    std::fs::create_dir_all(&nas_target).unwrap();

    // 1. 0-byte corrupted MKV MUST be skipped
    std::fs::write(root.join("99_Corrupted_ZeroByte.mkv"), b"").unwrap();
    // 2. Real non-empty MKV directly in root
    std::fs::write(root.join("Valid.Movie.2024.1080p.mkv"), b"nonempty_bytes").unwrap();
    // 3. Symlinked NAS folder with real media + intentional self-loop symlink!
    std::fs::write(
        nas_target.join("Symlinked.Film.2025.4K.mkv"),
        b"nas_media_bytes",
    )
    .unwrap();
    symlink(&nas_target, root.join("nas_link")).unwrap();
    symlink(&root, nas_target.join("cycle_back_to_root")).unwrap();

    let db_path = base.join("test.db");
    let td = base.join("thumbs");
    let db = LibraryDb::open(&db_path).unwrap();

    let report = scan_directory(&db, &root, &td).expect("scan succeeds");
    let indexed = report.indexed;
    assert_eq!(
        indexed, 2,
        "Expected 2 valid items (direct + symlinked NAS), skipping 0-byte file and symlink cycle!"
    );
    let items = db.list_media(None, None, None, 50, 0).unwrap();
    assert!(!items.iter().any(|m| m.path.contains("ZeroByte")));
    assert!(items.iter().any(|m| m.path.contains("Valid.Movie")));
    assert!(items.iter().any(|m| m.path.contains("Symlinked.Film")));

    // Verify disabling scanFollowSymlinks skips symlinked NAS dir
    db.set_setting("scanFollowSymlinks", "0").unwrap();
    let report_nosym = scan_directory(&db, &root, &td).expect("scan succeeds");
    assert_eq!(report_nosym.indexed, 1);

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn forge_frames_and_ticket_audio_clip_extract_real_media() {
    let base = std::env::temp_dir().join(format!("luma_forge_audio_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    std::fs::create_dir_all(&base).unwrap();
    let mkv = base.join("sample_av.mkv");
    let cache = base.join("cache");

    // Synthesize a lightweight 12s color-bars video + 440Hz sine audio clip
    let st = std::process::Command::new("ffmpeg")
        .args([
            "-y",
            "-hide_banner",
            "-loglevel",
            "error",
            "-f",
            "lavfi",
            "-i",
            "testsrc=size=320x180:rate=10:duration=12",
            "-f",
            "lavfi",
            "-i",
            "sine=frequency=440:sample_rate=48000:duration=12",
            "-c:v",
            "ffv1",
            "-c:a",
            "flac",
            &mkv.to_string_lossy(),
        ])
        .status()
        .expect("ffmpeg must be installed");
    assert!(st.success());

    // 1. 10-card deterministic draw vs fresh seeded re-draw
    let (dur0, frames0) = extract_forge_frames_async(&mkv, 10, 0, &cache).await;
    assert!(dur0 >= 11.0);
    assert_eq!(frames0.len(), 10);
    for f in &frames0 {
        assert!(Path::new(&f.image_path).is_file());
    }
    let (_dur1, frames1) = extract_forge_frames_async(&mkv, 10, 777, &cache).await;
    assert_eq!(frames1.len(), 10);
    let diff_ts = frames0
        .iter()
        .zip(frames1.iter())
        .filter(|(a, b)| (a.timestamp_sec - b.timestamp_sec).abs() > 0.05)
        .count();
    assert!(
        diff_ts >= 5,
        "Fresh seeded redraw must sample distinct timestamps (diff={diff_ts})"
    );

    // 2. Real audio clip + 120-bin RMS waveform extraction
    let clip = extract_ticket_audio_clip_async(&mkv, 2.0, false, 6.0, &cache)
        .await
        .expect("Audio clip extraction should succeed on AV sample");
    assert!(Path::new(&clip.audio_path).is_file());
    assert_eq!(clip.waveform.len(), 120);
    let max_energy = clip.waveform.iter().copied().fold(0.0_f32, f32::max);
    assert!(
        max_energy > 0.5,
        "Sine-wave clip should produce clear RMS energy (max={max_energy})"
    );

    // 3. Random mode clip extraction
    let rand_clip = extract_ticket_audio_clip_async(&mkv, -1.0, true, 5.0, &cache)
        .await
        .expect("Random audio clip extraction should succeed");
    assert!(Path::new(&rand_clip.audio_path).is_file());
    assert_eq!(rand_clip.waveform.len(), 120);

    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn bounded_thumbnail_worker_pool_caps_concurrency_and_drains_pending_to_zero() {
    // 1. Verify bounded worker pool concurrency + backpressure across 256 jobs
    let job_count = 256usize;
    let max_workers = 4usize;
    let synth_jobs: Vec<PendingEnrichJob> = (0..job_count)
        .map(|i| PendingEnrichJob {
            path: PathBuf::from(format!("/virtual/movie_{i:04}.mkv")),
            needs_thumb: false,
            existing_art_path: None,
            backing_path: None,
            clip_start_sec: 0.0,
            clip_end_sec: 0.0,
        })
        .collect();

    let active = Arc::new(AtomicUsize::new(0));
    let peak_active = Arc::new(AtomicUsize::new(0));
    let completed = Arc::new(AtomicUsize::new(0));
    let a_c = active.clone();
    let p_c = peak_active.clone();
    let c_c = completed.clone();

    let batch_guard = BatchPendingGuard::new(synth_jobs.len());
    assert_eq!(pending_thumb_count(), job_count);

    drain_bounded_thumb_jobs_tracked(synth_jobs, batch_guard, max_workers, 16, move |_job| {
        let active = a_c.clone();
        let peak = p_c.clone();
        let done = c_c.clone();
        async move {
            let cur = active.fetch_add(1, Ordering::AcqRel) + 1;
            peak.fetch_max(cur, Ordering::AcqRel);
            tokio::time::sleep(Duration::from_millis(1)).await;
            active.fetch_sub(1, Ordering::AcqRel);
            done.fetch_add(1, Ordering::AcqRel);
        }
    })
    .await;

    assert_eq!(completed.load(Ordering::Acquire), job_count);
    assert!(
        peak_active.load(Ordering::Acquire) <= max_workers,
        "Active workers exceeded bounded pool cap: {}",
        peak_active.load(Ordering::Acquire)
    );
    assert_eq!(
        pending_thumb_count(),
        0,
        "PENDING_THUMBS must return to 0 after pool drains"
    );

    // 2. End-to-end spawn_background_thumbnails drains real DB jobs and resets PENDING_THUMBS == 0
    let base = std::env::temp_dir().join(format!("luma_bounded_thumbs_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    std::fs::create_dir_all(&base).unwrap();
    let db_path = base.join("test.db");
    let thumb_dir = base.join("thumbs");
    let db = LibraryDb::open(&db_path).unwrap();

    let mut items = Vec::new();
    let mut real_jobs = Vec::new();
    for i in 0..12 {
        let p = base.join(format!("missing_{i:02}.mkv"));
        let p_str = p.to_string_lossy().to_string();
        items.push(MediaItem {
            path: p_str,
            title: format!("Missing {i}"),
            container: "mkv".into(),
            folder_root: base.to_string_lossy().to_string(),
            ..Default::default()
        });
        real_jobs.push(PendingEnrichJob {
            path: p,
            needs_thumb: false,
            existing_art_path: None,
            backing_path: None,
            clip_start_sec: 0.0,
            clip_end_sec: 0.0,
        });
    }
    db.batch_sync_folder(&base.to_string_lossy(), &items)
        .unwrap();

    spawn_background_thumbnails(db.clone(), real_jobs, thumb_dir);
    assert!(pending_thumb_count() <= 12);

    let deadline = tokio::time::Instant::now() + Duration::from_secs(15);
    while pending_thumb_count() > 0 && tokio::time::Instant::now() < deadline {
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
    assert_eq!(
        pending_thumb_count(),
        0,
        "spawn_background_thumbnails must drain PENDING_THUMBS to 0"
    );
    for item in &items {
        assert!(
            !db.needs_media_enrichment(&item.path),
            "Drained job should mark enrichment_done for {}",
            item.path
        );
    }

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}

#[tokio::test]
async fn forge_and_smart_still_skip_pure_black_frames() {
    let base = std::env::temp_dir().join(format!("luma_black_filter_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    std::fs::create_dir_all(&base).unwrap();
    let mkv = base.join("black_head.mkv");
    let cache = base.join("cache");

    // 3s pure black leader followed by 9s bright testsrc -> frames in black region must be re-rolled
    let st = std::process::Command::new("ffmpeg")
        .args([
            "-y",
            "-hide_banner",
            "-loglevel",
            "error",
            "-f",
            "lavfi",
            "-i",
            "color=c=black:size=320x180:rate=10:duration=3",
            "-f",
            "lavfi",
            "-i",
            "testsrc=size=320x180:rate=10:duration=9",
            "-filter_complex",
            "concat=n=2:v=1:a=0,format=yuv420p",
            "-c:v",
            "ffv1",
            &mkv.to_string_lossy(),
        ])
        .status()
        .expect("ffmpeg must be installed");
    assert!(st.success());

    // Smart auto still (timestamp < 0.5) must land on non-black content
    let still = capture_still_frame_async(&mkv, -1.0, &cache, "smartblack")
        .await
        .expect("smart still captured");
    let luma = image_mean_luma_async(Path::new(&still)).await;
    assert!(
        luma.unwrap_or(0.0) >= PURE_BLACK_MEAN_LUMA,
        "smart still should not be pure black (luma={luma:?})"
    );

    // All forge cards should avoid pure black
    let (_dur, frames) = extract_forge_frames_async(&mkv, 8, 0, &cache).await;
    assert!(!frames.is_empty());
    for f in &frames {
        let l = image_mean_luma_async(Path::new(&f.image_path)).await;
        assert!(
            l.unwrap_or(1.0) >= PURE_BLACK_MEAN_LUMA,
            "forge card {} at ts={} is pure black (luma={l:?})",
            f.index,
            f.timestamp_sec
        );
    }
    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn tm_05_cpu_hdr_tonemap_linearizes_before_downscaling() {
    let still_vf = cpu_hdr_tonemap_vf("thumbnail=n=18,", 640);
    let barcode_fps = barcode_hdr_fps_vf(0.5, 32, 18);
    let barcode_concat = barcode_hdr_concat_filter_complex(3, 32, 18);

    for (label, graph) in [
        ("still_vf", &still_vf),
        ("barcode_fps", &barcode_fps),
        ("barcode_concat", &barcode_concat),
    ] {
        let lin_pos = graph
            .find("zscale=t=linear:npl=100")
            .unwrap_or_else(|| panic!("{label} missing linearize stage: {graph}"));
        let float_pos = graph
            .find("format=gbrpf32le")
            .unwrap_or_else(|| panic!("{label} missing gbrpf32le stage: {graph}"));
        let scale_pos = graph
            .find(",scale=")
            .unwrap_or_else(|| panic!("{label} missing scale stage: {graph}"));
        let tonemap_pos = graph
            .find("tonemap=tonemap=mobius")
            .unwrap_or_else(|| panic!("{label} missing tonemap stage: {graph}"));
        assert!(
            lin_pos < float_pos && float_pos < scale_pos && scale_pos < tonemap_pos,
            "{label} must run linearize -> gbrpf32le -> scale -> tonemap (got: {graph})"
        );
        assert!(
            graph.contains("r=pc"),
            "{label} must preserve full-range r=pc output: {graph}"
        );
    }

    // Execute the exact CPU HDR tonemap graph on a real synthetic PQ BT.2020 HDR frame via ffmpeg
    let vf = cpu_hdr_tonemap_vf("", 160);
    let status = std::process::Command::new("ffmpeg")
        .args([
            "-hide_banner",
            "-loglevel",
            "error",
            "-f",
            "lavfi",
            "-i",
            "color=c=white:s=320x180:d=0.1,format=yuv420p10le,setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc:range=tv",
            "-vf",
            &vf,
            "-frames:v",
            "1",
            "-f",
            "null",
            "-",
        ])
        .status()
        .expect("ffmpeg must be installed");
    assert!(
        status.success(),
        "CPU HDR linear-before-scale filter graph failed in ffmpeg"
    );
}

#[test]
fn scan_directory_indexes_cue_virtual_tracks_without_duplicating_backing_flac() {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let base = std::env::temp_dir().join(format!(
        "luma_cue_scan_integration_{}_{nanos}",
        std::process::id()
    ));
    let album_dir = base.join("Album");
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&album_dir).unwrap();

    let flac_path = album_dir.join("Album.flac");
    let cue_path = album_dir.join("Album.cue");
    std::fs::write(&flac_path, b"fLaC0000000000000000").unwrap();
    let cue_text = r#"
REM GENRE Jazz
REM DATE 1959
PERFORMER "Miles Davis"
TITLE "Kind of Blue"
FILE "Album.flac" WAVE
  TRACK 01 AUDIO
TITLE "So What"
INDEX 01 00:00:00
  TRACK 02 AUDIO
TITLE "Freddie Freeloader"
INDEX 01 09:22:00
  TRACK 03 AUDIO
TITLE "Blue in Green"
INDEX 01 19:08:30
"#;
    std::fs::write(&cue_path, cue_text).unwrap();

    let db_path = base.join("library.db");
    let db = LibraryDb::open(&db_path).unwrap();
    let report = scan_directory(&db, &album_dir, &thumb_dir).unwrap();
    assert_eq!(report.indexed, 3);

    let items = db.list_media(None, None, None, 50, 0).unwrap();
    assert_eq!(
        items.len(),
        3,
        "backing Album.flac must NOT be duplicated as a standalone row"
    );
    assert!(
        items
            .iter()
            .all(|it| it.path != flac_path.to_string_lossy()),
        "standalone backing image path must not appear in library"
    );

    let t1 = db
        .get_media_by_path(&format!("{}#track=01", cue_path.to_string_lossy()))
        .unwrap()
        .expect("track 01 row");
    assert_eq!(t1.title, "So What");
    assert_eq!(t1.year, Some(1959));
    assert_eq!(t1.director, "Miles Davis");
    assert_eq!(t1.studio, "Kind of Blue");
    assert_eq!(t1.genres, vec!["Jazz".to_string()]);
    assert_eq!(t1.backing_path, flac_path.to_string_lossy());
    assert_eq!(t1.clip_start_sec, 0.0);
    assert!((t1.clip_end_sec - 562.0).abs() < 1e-6);
    assert!((t1.duration_sec - 562.0).abs() < 1e-6);

    let t2 = db
        .get_media_by_path(&format!("{}#track=02", cue_path.to_string_lossy()))
        .unwrap()
        .expect("track 02 row");
    assert_eq!(t2.title, "Freddie Freeloader");
    assert!((t2.clip_start_sec - 562.0).abs() < 1e-6);
    assert!((t2.clip_end_sec - (19.0 * 60.0 + 8.0 + 30.0 / 75.0)).abs() < 1e-6);

    let t3 = db
        .get_media_by_path(&format!("{}#track=03", cue_path.to_string_lossy()))
        .unwrap()
        .expect("track 03 row");
    assert_eq!(t3.title, "Blue in Green");
    assert!((t3.clip_start_sec - (19.0 * 60.0 + 8.0 + 30.0 / 75.0)).abs() < 1e-6);
    assert_eq!(t3.clip_end_sec, 0.0);

    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn scan_directory_ignores_cue_with_missing_or_traversal_backing_file() {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let base = std::env::temp_dir().join(format!(
        "luma_cue_scan_invalid_{}_{nanos}",
        std::process::id()
    ));
    let album_dir = base.join("Album");
    let outside_dir = base.join("Outside");
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&album_dir).unwrap();
    std::fs::create_dir_all(&outside_dir).unwrap();

    std::fs::write(outside_dir.join("escape.flac"), b"fLaC00000000").unwrap();
    let standalone = album_dir.join("Standalone.flac");
    std::fs::write(&standalone, b"fLaC00000000").unwrap();
    std::fs::write(
        album_dir.join("Broken.cue"),
        "FILE \"../Outside/escape.flac\" WAVE\n  TRACK 01 AUDIO\n    TITLE \"Escaped\"\n    INDEX 01 00:00:00\n",
    )
    .unwrap();

    let db_path = base.join("library.db");
    let db = LibraryDb::open(&db_path).unwrap();
    let report = scan_directory(&db, &album_dir, &thumb_dir).unwrap();
    assert_eq!(report.indexed, 1);

    let items = db.list_media(None, None, None, 50, 0).unwrap();
    assert_eq!(items.len(), 1);
    assert_eq!(items[0].path, standalone.to_string_lossy());
    assert!(items[0].backing_path.is_empty());

    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn scan_directory_cue_rescan_prunes_claimed_backing_and_delete_cleans_linked_tracks() {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let base = std::env::temp_dir().join(format!(
        "luma_cue_rescan_delete_{}_{nanos}",
        std::process::id()
    ));
    let album_dir = base.join("Album");
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&album_dir).unwrap();

    let flac_path = album_dir.join("Album.flac");
    std::fs::write(&flac_path, b"fLaC00000000").unwrap();

    let db_path = base.join("library.db");
    let db = LibraryDb::open(&db_path).unwrap();

    // 1. Initial scan without .cue indexes standalone Album.flac
    let r1 = scan_directory(&db, &album_dir, &thumb_dir).unwrap();
    assert_eq!(r1.indexed, 1);
    assert!(
        db.get_media_by_path(&flac_path.to_string_lossy())
            .unwrap()
            .is_some()
    );

    // 2. Adding Album.cue and rescanning prunes stale standalone Album.flac and indexes tracks
    let cue_path = album_dir.join("Album.cue");
    std::fs::write(
        &cue_path,
        "TITLE \"Rescan Test\"\nFILE \"Album.flac\" WAVE\n  TRACK 01 AUDIO\n    TITLE \"One\"\n    INDEX 01 00:00:00\n  TRACK 02 AUDIO\n    TITLE \"Two\"\n    INDEX 01 02:00:00\n",
    )
    .unwrap();
    let r2 = scan_directory(&db, &album_dir, &thumb_dir).unwrap();
    assert_eq!(r2.indexed, 2);
    assert_eq!(r2.pruned, 1);
    assert!(
        db.get_media_by_path(&flac_path.to_string_lossy())
            .unwrap()
            .is_none()
    );
    assert_eq!(db.list_media(None, None, None, 50, 0).unwrap().len(), 2);

    // 3. delete_media on the backing FLAC path removes all linked virtual CUE tracks
    db.delete_media("").unwrap();
    assert_eq!(db.list_media(None, None, None, 50, 0).unwrap().len(), 2);
    db.delete_media(&flac_path.to_string_lossy()).unwrap();
    assert_eq!(db.list_media(None, None, None, 50, 0).unwrap().len(), 0);

    // 4. Removing Album.cue and rescanning restores standalone Album.flac
    std::fs::remove_file(&cue_path).unwrap();
    let r3 = scan_directory(&db, &album_dir, &thumb_dir).unwrap();
    assert_eq!(r3.indexed, 1);
    assert!(
        db.get_media_by_path(&flac_path.to_string_lossy())
            .unwrap()
            .is_some()
    );

    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn spawn_single_media_enrichment_rejects_directory_and_missing_file_on_two_thread_runtime() {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let base = std::env::temp_dir().join(format!(
        "luma_single_enrich_reject_{}_{nanos}",
        std::process::id()
    ));
    let dir_path = base.join("not_a_file_dir");
    let missing_path = base.join("missing.mkv");
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&dir_path).unwrap();

    let db_path = base.join("library.db");
    let db = LibraryDb::open(&db_path).unwrap();

    let rt = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .unwrap();

    rt.block_on(async {
        // Confirm is_regular_file_async matches Path::is_file semantics exactly
        assert!(!is_regular_file_async(&dir_path).await);
        assert!(!is_regular_file_async(&missing_path).await);

        let dir_key = dir_path.to_string_lossy().to_string();
        let missing_key = missing_path.to_string_lossy().to_string();

        assert!(spawn_single_media_enrichment(
            db.clone(),
            dir_path.clone(),
            thumb_dir.clone()
        ));
        assert!(spawn_single_media_enrichment(
            db.clone(),
            missing_path.clone(),
            thumb_dir.clone()
        ));

        // Wait for both background tasks to reject the invalid paths and release their guards
        let deadline = std::time::Instant::now() + Duration::from_secs(3);
        loop {
            let both_released = {
                let set = inflight_single_enrich()
                    .lock()
                    .unwrap_or_else(|e| e.into_inner());
                !set.contains(&dir_key) && !set.contains(&missing_key)
            };
            if both_released && pending_thumb_count() == 0 {
                break;
            }
            assert!(
                std::time::Instant::now() < deadline,
                "INFLIGHT_SINGLE_ENRICH and PENDING_THUMBS guards did not drain cleanly"
            );
            tokio::time::sleep(Duration::from_millis(10)).await;
        }

        // Thumb directory should NOT have been created since neither path was a regular file
        assert!(!thumb_dir.exists());
    });

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn scanner_reports_depth_limited_and_incomplete_beyond_max_depth() {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let base = std::env::temp_dir().join(format!(
        "luma_scan_depth_over_{}_{nanos}",
        std::process::id()
    ));
    let _ = std::fs::remove_dir_all(&base);
    let root = base.join("library");
    // Depth 8 directories (root/d1/.../d8) with children at depth 9
    let depth7 = root.join("d1/d2/d3/d4/d5/d6/d7");
    let depth8_a = depth7.join("d8_a");
    let depth8_b = depth7.join("d8_b");
    std::fs::create_dir_all(depth8_a.join("d9")).unwrap();
    std::fs::create_dir_all(&depth8_b).unwrap();
    std::fs::write(root.join("Shallow.2024.mkv"), b"shallow_bytes").unwrap();
    std::fs::write(depth8_a.join("d9/Deep.2025.mkv"), b"deep_bytes").unwrap();
    std::fs::write(depth8_b.join("HiddenAtDepth9.2025.mkv"), b"hidden_bytes").unwrap();

    let td = base.join("thumbs");
    let db = LibraryDb::open(&base.join("test.db")).unwrap();

    // Seed a pre-existing ghost record under root to confirm truncated scan does NOT prune it.
    db.upsert_media_chunk(
        &root.to_string_lossy(),
        &[MediaItem {
            path: root.join("Ghost.2020.mkv").to_string_lossy().to_string(),
            title: "Ghost".into(),
            container: "mkv".into(),
            folder_root: root.to_string_lossy().to_string(),
            ..Default::default()
        }],
    )
    .unwrap();

    let report = scan_directory(&db, &root, &td).expect("scan should return report");
    assert!(
        report.depth_limited,
        "directory tree deeper than depth 8 must set depth_limited=true"
    );
    assert_eq!(
        report.depth_limited_dirs, 2,
        "both non-empty depth-8 directories must be counted"
    );
    assert!(
        !report.traversal_complete,
        "depth-limited scan must set traversal_complete=false"
    );
    assert!(
        !report.is_complete(),
        "depth-limited scan must never report complete"
    );
    assert!(
        !report.errors.is_empty(),
        "depth-limited scan must include diagnostic error message"
    );
    assert_eq!(report.indexed, 1);
    assert_eq!(
        report.pruned, 0,
        "depth-limited scan must not prune existing records"
    );

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn scanner_within_max_depth_reports_not_depth_limited_and_complete() {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let base =
        std::env::temp_dir().join(format!("luma_scan_depth_ok_{}_{nanos}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    let root = base.join("library");
    let depth7 = root.join("d1/d2/d3/d4/d5/d6/d7");
    let empty_depth8 = depth7.join("empty_d8");
    std::fs::create_dir_all(&empty_depth8).unwrap();
    // File directly at depth 8 (d1..d7 = 7 dirs + file = depth 8)
    std::fs::write(depth7.join("AtDepth8.2024.mkv"), b"depth8_file_bytes").unwrap();

    let td = base.join("thumbs");
    let db = LibraryDb::open(&base.join("test.db")).unwrap();

    let report = scan_directory(&db, &root, &td).expect("scan should succeed");
    assert!(!report.depth_limited);
    assert_eq!(report.depth_limited_dirs, 0);
    assert!(report.traversal_complete);
    assert!(report.is_complete());
    assert!(report.errors.is_empty());
    assert_eq!(report.indexed, 1);

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn scanner_chunks_db_sync_and_bounds_pending_enrichment_queue() {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let base = std::env::temp_dir().join(format!(
        "luma_scan_chunk_bound_{}_{nanos}",
        std::process::id()
    ));
    let _ = std::fs::remove_dir_all(&base);
    let root = base.join("library");
    std::fs::create_dir_all(&root).unwrap();

    for i in 0..20 {
        std::fs::write(
            root.join(format!("Film_{i:02}.2024.mkv")),
            format!("payload_{i:02}").as_bytes(),
        )
        .unwrap();
    }
    // Include a CUE sheet + backing FLAC to verify deduplication works across chunk boundaries
    let flac_path = root.join("00_Album.flac");
    let cue_path = root.join("zz_Album.cue");
    std::fs::write(&flac_path, b"fLaC000000000000").unwrap();
    std::fs::write(
        &cue_path,
        "TITLE \"Chunked Album\"\nFILE \"00_Album.flac\" WAVE\n  TRACK 01 AUDIO\n    TITLE \"One\"\n    INDEX 01 00:00:00\n  TRACK 02 AUDIO\n    TITLE \"Two\"\n    INDEX 01 03:00:00\n",
    )
    .unwrap();

    let td = base.join("thumbs");
    let db = LibraryDb::open(&base.join("test.db")).unwrap();

    let sync_chunk_size = 4;
    let max_pending_jobs = 5;
    let report = scan_directory_with_limits(
        &db,
        &root,
        &td,
        MAX_SCAN_DEPTH,
        sync_chunk_size,
        max_pending_jobs,
    )
    .expect("chunked scan should succeed");

    assert!(report.is_complete());
    assert!(!report.depth_limited);
    assert!(
        report.sync_batches > 1,
        "expected multiple chunked DB sync batches, got {}",
        report.sync_batches
    );
    assert_eq!(
        report.indexed, 22,
        "expected 20 mkvs + 2 CUE tracks (backing FLAC deduplicated)"
    );
    assert_eq!(db.item_count(), 22);
    assert!(
        report.pending_jobs.len() <= max_pending_jobs,
        "pending_jobs ({}) must not exceed cap ({max_pending_jobs})",
        report.pending_jobs.len()
    );
    assert!(
        report.pending_jobs_deferred > 0,
        "overflow enrichment jobs must be accounted in pending_jobs_deferred"
    );
    assert!(
        db.get_media_by_path(&flac_path.to_string_lossy())
            .unwrap()
            .is_none(),
        "backing FLAC claimed by CUE must not remain in DB after chunked scan"
    );
    assert!(
        report.pending_jobs.iter().all(|j| j.path != flac_path),
        "claimed backing FLAC must not remain in pending_jobs"
    );

    // Delete one media file and confirm ghost pruning works after chunked scan
    std::fs::remove_file(root.join("Film_00.2024.mkv")).unwrap();
    let rescan = scan_directory_with_limits(
        &db,
        &root,
        &td,
        MAX_SCAN_DEPTH,
        sync_chunk_size,
        max_pending_jobs,
    )
    .expect("rescan should succeed");
    assert!(rescan.is_complete());
    assert_eq!(rescan.pruned, 1);
    assert_eq!(db.item_count(), 21);

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn scan_directory_skips_unchanged_reindexes_modified_and_clears_deleted_sidecars() {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let base = std::env::temp_dir().join(format!(
        "luma_sub_fp_integration_{}_{nanos}",
        std::process::id()
    ));
    let media_dir = base.join("Movies");
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&media_dir).unwrap();

    let movie_a = media_dir.join("Alpha.mkv");
    let sub_a = media_dir.join("Alpha.zh.srt");
    let movie_b = media_dir.join("Beta.mkv");
    let sub_b = media_dir.join("Beta.srt");
    let movie_c = media_dir.join("Gamma.mkv");
    let sub_c = media_dir.join("Gamma.srt");

    std::fs::write(&movie_a, b"mkv-alpha-0001").unwrap();
    std::fs::write(
        &sub_a,
        "1\n00:00:01,000 --> 00:00:03,000\nAlpha original moonlight dialogue\n",
    )
    .unwrap();
    std::fs::write(&movie_b, b"mkv-beta-0002").unwrap();
    std::fs::write(
        &sub_b,
        "1\n00:00:05,000 --> 00:00:08,000\nBeta starlight quote\n",
    )
    .unwrap();
    std::fs::write(&movie_c, b"mkv-gamma-0003").unwrap();
    std::fs::write(
        &sub_c,
        "1\n00:00:09,000 --> 00:00:12,000\nGamma ephemeral line\n",
    )
    .unwrap();

    let db = LibraryDb::open(&base.join("library.db")).unwrap();

    // 1. Initial scan indexes all 3 sidecars in a single batched write transaction.
    let (rep1, stats1) = scan_directory_with_subtitle_stats(&db, &media_dir, &thumb_dir).unwrap();
    assert_eq!(rep1.indexed, 3);
    assert_eq!(stats1.parsed_files, 3);
    assert_eq!(stats1.updated_items, 3);
    assert_eq!(db.subtitle_write_tx_count(), 1);
    assert_eq!(db.search_dialogue("moonlight", 10).unwrap().len(), 1);
    assert_eq!(db.search_dialogue("starlight", 10).unwrap().len(), 1);
    assert_eq!(db.search_dialogue("ephemeral", 10).unwrap().len(), 1);

    // 2. Unchanged rescan parses 0 files and opens 0 subtitle write transactions.
    db.reset_subtitle_write_tx_count();
    let (rep2, stats2) = scan_directory_with_subtitle_stats(&db, &media_dir, &thumb_dir).unwrap();
    assert_eq!(rep2.indexed, 3);
    assert_eq!(stats2.parsed_files, 0);
    assert_eq!(stats2.updated_items, 0);
    assert_eq!(stats2.deleted_items, 0);
    assert_eq!(db.subtitle_write_tx_count(), 0);
    assert_eq!(db.search_dialogue("moonlight", 10).unwrap().len(), 1);

    // 3. Modify Alpha.zh.srt and delete Beta.srt, then rescan.
    std::fs::write(
        &sub_a,
        "1\n00:00:01,000 --> 00:00:04,000\nAlpha updated sunrise translation line\n",
    )
    .unwrap();
    std::fs::remove_file(&sub_b).unwrap();

    db.reset_subtitle_write_tx_count();
    let (_rep3, stats3) = scan_directory_with_subtitle_stats(&db, &media_dir, &thumb_dir).unwrap();
    assert_eq!(
        stats3.parsed_files, 1,
        "only modified Alpha.zh.srt should be parsed"
    );
    assert_eq!(stats3.updated_items, 1);
    assert_eq!(stats3.deleted_items, 1);
    assert_eq!(db.subtitle_write_tx_count(), 1);
    assert!(db.search_dialogue("moonlight", 10).unwrap().is_empty());
    assert_eq!(db.search_dialogue("sunrise", 10).unwrap().len(), 1);
    assert!(db.search_dialogue("starlight", 10).unwrap().is_empty());
    let fps_after_del = db
        .get_subtitle_fingerprints(&[
            movie_a.to_string_lossy().to_string(),
            movie_b.to_string_lossy().to_string(),
            movie_c.to_string_lossy().to_string(),
        ])
        .unwrap();
    assert!(fps_after_del.contains_key(&movie_a.to_string_lossy().to_string()));
    assert!(!fps_after_del.contains_key(&movie_b.to_string_lossy().to_string()));
    assert!(fps_after_del.contains_key(&movie_c.to_string_lossy().to_string()));

    // 4. Delete Gamma.mkv (and Gamma.srt) -> ghost pruning removes orphaned cues + fingerprint.
    std::fs::remove_file(&movie_c).unwrap();
    std::fs::remove_file(&sub_c).unwrap();
    db.reset_subtitle_write_tx_count();
    let (rep4, stats4) = scan_directory_with_subtitle_stats(&db, &media_dir, &thumb_dir).unwrap();
    assert_eq!(rep4.pruned, 1);
    assert_eq!(stats4.parsed_files, 0);
    assert_eq!(db.subtitle_write_tx_count(), 0);
    assert!(db.search_dialogue("ephemeral", 10).unwrap().is_empty());
    let gamma_fps = db
        .get_subtitle_fingerprints(&[movie_c.to_string_lossy().to_string()])
        .unwrap();
    assert!(gamma_fps.is_empty());

    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn benchmark_rescan_500_media_and_500_srt_baseline_vs_fingerprinted_batch() {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let base =
        std::env::temp_dir().join(format!("luma_sub_bench_500_{}_{nanos}", std::process::id()));
    let media_dir = base.join("FlatLibrary");
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&media_dir).unwrap();

    let mut media_paths = Vec::with_capacity(500);
    for i in 0..500 {
        let mp = media_dir.join(format!("Film_{i:04}.mkv"));
        let sp = media_dir.join(format!("Film_{i:04}.zh.srt"));
        std::fs::write(&mp, b"dummy-mkv-payload").unwrap();
        std::fs::write(
            &sp,
            format!(
                "1\n00:00:01,000 --> 00:00:03,000\nOpening quote for film {i:04}\n\n\
                 2\n00:00:04,000 --> 00:00:06,000\nSecond dialogue line for film {i:04}\n"
            ),
        )
        .unwrap();
        media_paths.push(mp);
    }

    // Baseline: simulate pre-fix unconditional discover_sidecar_subtitles + parse + per-file replace_subtitle_cues.
    let baseline_db = LibraryDb::open(&base.join("baseline.db")).unwrap();
    let _ = scan_directory(&baseline_db, &media_dir, &thumb_dir).unwrap();
    baseline_db.reset_subtitle_write_tx_count();
    let baseline_start = std::time::Instant::now();
    let mut baseline_parsed = 0usize;
    for mp in &media_paths {
        let sidecars = subtitles::discover_sidecar_subtitles(mp);
        if !sidecars.is_empty() {
            let mut merged = Vec::new();
            for sub in sidecars.into_iter().take(2) {
                baseline_parsed += 1;
                merged.extend(subtitles::parse_subtitle_file(&sub));
                if merged.len() >= subtitles::MAX_CUES_PER_MEDIA {
                    merged.truncate(subtitles::MAX_CUES_PER_MEDIA);
                    break;
                }
            }
            if !merged.is_empty() {
                let _ = baseline_db.replace_subtitle_cues(&mp.to_string_lossy(), &merged);
            }
        }
    }
    let baseline_elapsed = baseline_start.elapsed();
    let baseline_txs = baseline_db.subtitle_write_tx_count();

    // Post-fix: initial scan (batched) followed by unchanged rescan.
    let postfix_db = LibraryDb::open(&base.join("postfix.db")).unwrap();
    let (init_rep, init_stats) =
        scan_directory_with_subtitle_stats(&postfix_db, &media_dir, &thumb_dir).unwrap();
    assert_eq!(init_rep.indexed, 500);
    assert_eq!(init_stats.parsed_files, 500);
    let initial_txs = postfix_db.subtitle_write_tx_count();
    assert_eq!(
        initial_txs,
        500usize.div_ceil(crate::db::SUBTITLE_BATCH_TX_SIZE)
    );

    postfix_db.reset_subtitle_write_tx_count();
    let postfix_start = std::time::Instant::now();
    let (rescan_rep, rescan_stats) =
        scan_directory_with_subtitle_stats(&postfix_db, &media_dir, &thumb_dir).unwrap();
    let postfix_elapsed = postfix_start.elapsed();
    let postfix_txs = postfix_db.subtitle_write_tx_count();

    eprintln!(
        "[bench-500] baseline_rescan={:.2}ms parsed={} write_txs={} | postfix_rescan={:.2}ms parsed={} write_txs={} (initial_batch_txs={})",
        baseline_elapsed.as_secs_f64() * 1000.0,
        baseline_parsed,
        baseline_txs,
        postfix_elapsed.as_secs_f64() * 1000.0,
        rescan_stats.parsed_files,
        postfix_txs,
        initial_txs
    );

    assert_eq!(baseline_parsed, 500);
    assert_eq!(baseline_txs, 500);
    assert_eq!(rescan_rep.indexed, 500);
    assert_eq!(rescan_stats.parsed_files, 0);
    assert_eq!(postfix_txs, 0);
    assert_eq!(
        postfix_db
            .search_dialogue("Opening quote for film 0499", 5)
            .unwrap()
            .len(),
        1
    );

    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn scan_directory_parses_shared_tvshow_nfo_once_across_100_episodes() {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let base = std::env::temp_dir().join(format!(
        "luma_scan_nfo_cache_100ep_{}_{nanos}",
        std::process::id()
    ));
    let _ = std::fs::remove_dir_all(&base);
    let root = base.join("TV");
    let show_dir = root.join("Frieren");
    let season_dir = show_dir.join("Season 01");
    let thumb_dir = base.join("thumbs");
    std::fs::create_dir_all(&season_dir).unwrap();

    std::fs::write(
        show_dir.join("tvshow.nfo"),
        r#"<tvshow>
            <title>Frieren: Beyond Journey's End</title>
            <year>2023</year>
            <rating>9.3</rating>
            <plot>An elven mage reflects on her journey.</plot>
            <genre>Fantasy</genre>
            <studio>Madhouse</studio>
        </tvshow>"#,
    )
    .unwrap();

    for ep in 1..=100 {
        std::fs::write(
            season_dir.join(format!("Frieren.S01E{ep:03}.mkv")),
            format!("episode-payload-{ep:03}").as_bytes(),
        )
        .unwrap();
    }

    let db = LibraryDb::open(&base.join("library.db")).unwrap();

    nfo::reset_nfo_call_counts();
    let report = scan_directory(&db, &root, &thumb_dir).expect("scan should succeed");
    let parses = nfo::parse_nfo_xml_call_count();
    let reads = nfo::read_nfo_file_call_count();

    assert!(report.is_complete());
    assert_eq!(report.indexed, 100);
    assert_eq!(
        parses, 1,
        "scan_directory must parse shared tvshow.nfo exactly once across 100 episodes"
    );
    assert_eq!(
        reads, 1,
        "scan_directory must read only tvshow.nfo once and skip absent per-episode NFOs"
    );

    let ep_first = db
        .get_media_by_path(&season_dir.join("Frieren.S01E001.mkv").to_string_lossy())
        .unwrap()
        .expect("first episode should be indexed");
    let ep_last = db
        .get_media_by_path(&season_dir.join("Frieren.S01E100.mkv").to_string_lossy())
        .unwrap()
        .expect("last episode should be indexed");
    for item in [&ep_first, &ep_last] {
        assert_eq!(item.title, "Frieren: Beyond Journey's End");
        assert_eq!(item.year, Some(2023));
        assert!((item.rating - 9.3).abs() < 0.01);
        assert_eq!(item.studio, "Madhouse");
        assert_eq!(item.genres, vec!["Fantasy".to_string()]);
    }

    drop(db);
    let _ = std::fs::remove_dir_all(&base);
}
