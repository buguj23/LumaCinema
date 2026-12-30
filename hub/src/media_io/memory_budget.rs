use std::fs::File;
use std::io::Read;
use std::path::{Component, Path, PathBuf};

const MAX_CACHE_BYTES: usize = 256 * 1024 * 1024;
const MIN_HOST_CACHE_BYTES: usize = 8 * 1024 * 1024;
const MAX_KERNEL_FILE_BYTES: u64 = 256 * 1024;

#[derive(Clone, Copy, Debug)]
pub struct CacheMemoryBudget {
    pub cache_bytes: usize,
    pub host_available_bytes: Option<u64>,
    pub cgroup_limit_bytes: Option<u64>,
    pub cgroup_headroom_bytes: Option<u64>,
}

impl CacheMemoryBudget {
    pub fn probe() -> Self {
        let host_available_bytes = available_memory(&read_kernel_file(Path::new("/proc/meminfo")));
        let membership = read_kernel_file(Path::new("/proc/self/cgroup"));
        let mounts = read_kernel_file(Path::new("/proc/self/mountinfo"));
        let locations = cgroup_locations(&membership, &mounts);
        let mut cgroup_limit_bytes: Option<u64> = None;
        let mut cgroup_headroom_bytes: Option<u64> = None;
        for location in &locations {
            let (limit, headroom) = cgroup_limit_and_headroom(location);
            if let Some(lim) = limit {
                cgroup_limit_bytes = Some(cgroup_limit_bytes.map_or(lim, |prev| prev.min(lim)));
            }
            if let Some(avail) = headroom {
                cgroup_headroom_bytes =
                    Some(cgroup_headroom_bytes.map_or(avail, |prev| prev.min(avail)));
            }
        }
        Self::from_observations(
            host_available_bytes,
            cgroup_limit_bytes,
            cgroup_headroom_bytes,
        )
    }

    fn from_observations(
        host_available_bytes: Option<u64>,
        cgroup_limit_bytes: Option<u64>,
        cgroup_headroom_bytes: Option<u64>,
    ) -> Self {
        let host_budget = host_available_bytes
            .map(|available| (available / 8).min(MAX_CACHE_BYTES as u64) as usize)
            .unwrap_or(MAX_CACHE_BYTES)
            .clamp(MIN_HOST_CACHE_BYTES, MAX_CACHE_BYTES);
        let cache_bytes = cgroup_headroom_bytes
            .map(|available| host_budget.min((available / 8).min(MAX_CACHE_BYTES as u64) as usize))
            .unwrap_or(host_budget);
        Self {
            cache_bytes,
            host_available_bytes,
            cgroup_limit_bytes,
            cgroup_headroom_bytes,
        }
    }

    #[cfg(test)]
    pub fn fixed(cache_bytes: usize) -> Self {
        Self {
            cache_bytes,
            host_available_bytes: None,
            cgroup_limit_bytes: None,
            cgroup_headroom_bytes: None,
        }
    }

    #[cfg(test)]
    pub fn fixed_with_cgroup(cache_bytes: usize, cgroup_limit_bytes: Option<u64>) -> Self {
        Self {
            cache_bytes,
            host_available_bytes: None,
            cgroup_limit_bytes,
            cgroup_headroom_bytes: cgroup_limit_bytes,
        }
    }
}

/// Reads current process resident set size (RSS) in bytes from `/proc/self/statm` on Linux.
pub fn process_rss_bytes() -> Option<u64> {
    #[cfg(target_os = "linux")]
    {
        let content = read_kernel_file(Path::new("/proc/self/statm"));
        let resident_pages = content.split_whitespace().nth(1)?.parse::<u64>().ok()?;
        let page_size = unsafe { libc::sysconf(libc::_SC_PAGESIZE) };
        if page_size <= 0 {
            return None;
        }
        resident_pages.checked_mul(page_size as u64)
    }
    #[cfg(not(target_os = "linux"))]
    {
        None
    }
}

fn read_kernel_file(path: &Path) -> String {
    let mut content = String::new();
    if let Ok(file) = File::open(path) {
        let _ = file
            .take(MAX_KERNEL_FILE_BYTES)
            .read_to_string(&mut content);
    }
    content
}

fn available_memory(meminfo: &str) -> Option<u64> {
    meminfo.lines().find_map(|line| {
        let mut fields = line.split_whitespace();
        if fields.next()? != "MemAvailable:" {
            return None;
        }
        let available_kib = fields.next()?.parse::<u64>().ok()?;
        if fields.next()? != "kB" || fields.next().is_some() {
            return None;
        }
        available_kib.checked_mul(1024)
    })
}

#[derive(Debug, PartialEq, Eq)]
struct CgroupLocation {
    mount: PathBuf,
    leaf: PathBuf,
    unified: bool,
}

fn kernel_path(encoded: &str) -> Option<PathBuf> {
    let decoded = encoded
        .replace(r"\040", " ")
        .replace(r"\011", "\t")
        .replace(r"\012", "\n")
        .replace(r"\134", "\\");
    let path = PathBuf::from(decoded);
    if !path.is_absolute()
        || path
            .components()
            .any(|component| matches!(component, Component::ParentDir))
    {
        return None;
    }
    Some(path)
}

fn cgroup_locations(membership: &str, mountinfo: &str) -> Vec<CgroupLocation> {
    let mut locations = Vec::new();
    for line in mountinfo.lines() {
        let Some((mount_fields, filesystem_fields)) = line.split_once(" - ") else {
            continue;
        };
        let mut filesystem = filesystem_fields.split_whitespace();
        let unified = match filesystem.next() {
            Some("cgroup2") => true,
            Some("cgroup") => false,
            _ => continue,
        };
        filesystem.next();
        let options = filesystem.next().unwrap_or("");
        if !unified && !options.split(',').any(|option| option == "memory") {
            continue;
        }
        let mut fields = mount_fields.split_whitespace().skip(3);
        let Some(root) = fields.next().and_then(kernel_path) else {
            continue;
        };
        let Some(mount) = fields.next().and_then(kernel_path) else {
            continue;
        };
        for member in membership.lines() {
            let mut parts = member.splitn(3, ':');
            let hierarchy = parts.next().unwrap_or("");
            let controllers = parts.next().unwrap_or("");
            let matches = if unified {
                hierarchy == "0" && controllers.is_empty()
            } else {
                controllers
                    .split(',')
                    .any(|controller| controller == "memory")
            };
            if !matches {
                continue;
            }
            let leaf = parts
                .next()
                .and_then(kernel_path)
                .and_then(|path| {
                    path.strip_prefix(&root)
                        .ok()
                        .map(|relative| mount.join(relative))
                })
                .unwrap_or_else(|| mount.clone());
            locations.push(CgroupLocation {
                mount: mount.clone(),
                leaf,
                unified,
            });
        }
    }
    locations
}

fn byte_limit(content: &str, unified: bool) -> Option<u64> {
    let value = content.trim().parse::<u64>().ok()?;
    if !unified && value >= (i64::MAX as u64 - 4096) {
        None
    } else {
        Some(value)
    }
}

fn cgroup_limit_and_headroom(location: &CgroupLocation) -> (Option<u64>, Option<u64>) {
    let mut min_limit = None;
    let mut headroom = None;
    for directory in location.leaf.ancestors() {
        if !directory.starts_with(&location.mount) {
            break;
        }
        let limits: &[&str] = if location.unified {
            &["memory.max", "memory.high"]
        } else {
            &["memory.limit_in_bytes"]
        };
        let limit = limits
            .iter()
            .filter_map(|name| {
                byte_limit(&read_kernel_file(&directory.join(name)), location.unified)
            })
            .min();
        if let Some(limit) = limit {
            min_limit = Some(min_limit.map_or(limit, |previous: u64| previous.min(limit)));
            let usage_file = if location.unified {
                "memory.current"
            } else {
                "memory.usage_in_bytes"
            };
            let available = read_kernel_file(&directory.join(usage_file))
                .trim()
                .parse::<u64>()
                .map(|usage| limit.saturating_sub(usage))
                .unwrap_or(0);
            headroom = Some(headroom.map_or(available, |previous: u64| previous.min(available)));
        }
    }
    (min_limit, headroom)
}

#[cfg(test)]
fn cgroup_headroom(location: &CgroupLocation) -> Option<u64> {
    cgroup_limit_and_headroom(location).1
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;
    use std::sync::atomic::{AtomicU64, Ordering};

    struct Fixture(PathBuf);

    impl Fixture {
        fn new() -> Self {
            static NEXT: AtomicU64 = AtomicU64::new(0);
            let path = std::env::temp_dir().join(format!(
                "luma-cgroup-{}-{}",
                std::process::id(),
                NEXT.fetch_add(1, Ordering::Relaxed)
            ));
            fs::create_dir(&path).unwrap();
            Self(path)
        }
    }

    impl Drop for Fixture {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    #[test]
    fn budgets_respect_host_and_container_headroom() {
        assert_eq!(
            available_memory("MemAvailable: 1048576 kB\n"),
            Some(1024 * 1024 * 1024)
        );
        assert_eq!(
            CacheMemoryBudget::from_observations(Some(1024 * 1024 * 1024), None, None).cache_bytes,
            128 * 1024 * 1024
        );
        assert_eq!(
            CacheMemoryBudget::from_observations(Some(0), None, None).cache_bytes,
            MIN_HOST_CACHE_BYTES
        );
        assert_eq!(
            CacheMemoryBudget::from_observations(None, None, None).cache_bytes,
            MAX_CACHE_BYTES
        );
        let limited = CacheMemoryBudget::from_observations(
            Some(u64::MAX),
            Some(64 * 1024 * 1024),
            Some(32 * 1024 * 1024),
        );
        assert_eq!(limited.cache_bytes, 4 * 1024 * 1024);
        assert_eq!(limited.cgroup_limit_bytes, Some(64 * 1024 * 1024));
        assert_eq!(
            CacheMemoryBudget::from_observations(None, Some(1024), Some(0)).cache_bytes,
            0
        );
        for invalid in [
            "",
            "MemAvailable: nope kB",
            "MemAvailable: 8192 MB",
            "MemAvailable: 8192 kB garbage",
            "MemAvailable: -1 kB",
            "MemAvailable: 18446744073709551615 kB",
        ] {
            assert_eq!(available_memory(invalid), None);
        }
    }

    #[test]
    fn resolves_unified_legacy_and_namespaced_mounts() {
        let mounts = "1 0 0:1 / /sys/fs/cgroup rw - cgroup2 cgroup rw\n2 0 0:2 /group /sys/fs/cgroup/memory rw - cgroup cgroup rw,memory\n";
        let locations = cgroup_locations("0::/user.slice/player\n3:memory:/group/player\n", mounts);
        assert_eq!(
            locations,
            vec![
                CgroupLocation {
                    mount: "/sys/fs/cgroup".into(),
                    leaf: "/sys/fs/cgroup/user.slice/player".into(),
                    unified: true
                },
                CgroupLocation {
                    mount: "/sys/fs/cgroup/memory".into(),
                    leaf: "/sys/fs/cgroup/memory/player".into(),
                    unified: false
                },
            ]
        );
        assert_eq!(
            cgroup_locations("0::/../../host/group", mounts)[0].leaf,
            Path::new("/sys/fs/cgroup")
        );
        assert_eq!(
            kernel_path(r"/sys/cgroup\040space"),
            Some(PathBuf::from("/sys/cgroup space"))
        );
        assert!(kernel_path("relative/path").is_none());
        assert!(kernel_path("/sys/../etc").is_none());
        assert_eq!(byte_limit("max", true), None);
        assert_eq!(byte_limit("9223372036854771712", false), None);
    }

    #[test]
    fn nested_limits_include_ancestors_and_soft_reclaim_ceiling() {
        let fixture = Fixture::new();
        let leaf = fixture.0.join("session/player");
        fs::create_dir_all(&leaf).unwrap();
        fs::write(fixture.0.join("memory.max"), "1000").unwrap();
        fs::write(fixture.0.join("memory.current"), "800").unwrap();
        fs::write(leaf.join("memory.max"), "max").unwrap();
        fs::write(leaf.join("memory.high"), "400").unwrap();
        fs::write(leaf.join("memory.current"), "100").unwrap();
        let location = CgroupLocation {
            mount: fixture.0.clone(),
            leaf: leaf.clone(),
            unified: true,
        };
        assert_eq!(cgroup_limit_and_headroom(&location), (Some(400), Some(200)));
        assert_eq!(cgroup_headroom(&location), Some(200));
        fs::write(leaf.join("memory.current"), "450").unwrap();
        assert_eq!(cgroup_headroom(&location), Some(0));
        fs::remove_file(leaf.join("memory.current")).unwrap();
        assert_eq!(cgroup_headroom(&location), Some(0));
    }

    #[test]
    fn legacy_limits_and_unlimited_hierarchies_are_distinct() {
        let fixture = Fixture::new();
        let location = CgroupLocation {
            mount: fixture.0.clone(),
            leaf: fixture.0.clone(),
            unified: false,
        };
        fs::write(
            fixture.0.join("memory.limit_in_bytes"),
            "9223372036854771712",
        )
        .unwrap();
        assert_eq!(cgroup_limit_and_headroom(&location), (None, None));
        fs::write(fixture.0.join("memory.limit_in_bytes"), "1024").unwrap();
        fs::write(fixture.0.join("memory.usage_in_bytes"), "256").unwrap();
        assert_eq!(
            cgroup_limit_and_headroom(&location),
            (Some(1024), Some(768))
        );
    }

    #[test]
    fn live_probe_has_a_bounded_observable_result() {
        let budget = CacheMemoryBudget::probe();
        assert!(budget.cache_bytes <= MAX_CACHE_BYTES);
        if let Some(available) = budget.cgroup_headroom_bytes {
            assert!(budget.cache_bytes as u64 <= available / 8);
        }
        println!("live cache memory budget: {budget:?}");
    }
}
