# Bottom-layer framework verification

## Scope and execution order

The December 30 user amendment supersedes audio-first work. Preserve the managed
audio implementation; prioritize capability grading, real engine/surface seams,
frame scheduling and idle power, bounded memory, extension/configuration contracts,
then unified diagnostics. Audio detail and visual/lyrics work remain separate
milestones. Never advertise a reserved interface as an implemented engine.

Only `refactor/bottom-layer-v2` is modified. No subagents, tags, releases, main
updates or history rewriting. Local heavy builds are avoided; compile/test/package
validation runs in GitHub Actions. Historical workstation benchmarks are not
cloud-host measurements.

## Resumed working tree

Actual starting HEAD was `dc656dd`, not `cfcdef8`. One unfinished range-cache
change was retained and completed rather than discarded. The earlier four
CamillaDSP capability/telemetry/license changes are already present in the
committed branch; audio work is not rolled back.

`5d275d1` fixes the three completed Cross-Distro job failures on run
52579645084. Those jobs failed before tests: dropping DAC override prevented
root from accessing the runner-owned Cargo home. Assign toolchain/cache
ownership to the actual test UID before dropping capabilities; retain all
unreadable-directory tests and their assertions.

## Range-cache implementation

The streaming proxy now writes borrowed `Arc<Vec<u8>>` slices instead of
allocating/copying each cached payload into another vector. A retained slice
keeps its storage alive across cache eviction/release. Close drains and aborts
both foreground and prefetch tasks, releases cached entries, and forbids restart
or readahead after close. Configuration and contiguous reads have explicit
limits; an upstream source cannot return more than its requested chunk length.

Validation: local Rust formatting and `git diff --check`; full Rust tests,
Clippy, portable SQLite and release build are cloud gates. The dedicated
`streaming_cache_reuses_payload_storage` test performs 256 actual 2 MiB reads
and an equal-size `to_vec` baseline, prints measured elapsed times, asserts
storage identity, one upstream fetch, LRU budget and release behavior. Its
timing is diagnostic, not a flaky relative-speed assertion or a claimed
whole-player RSS/zero-copy benchmark. Results are pending cloud execution.
