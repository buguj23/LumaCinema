fn main() {
    println!("cargo::rustc-check-cfg=cfg(has_liburing)");
    println!("cargo::rerun-if-changed=src/scanner/uring_shim.c");
    println!("cargo::rerun-if-changed=build.rs");
    let pkg_ok = std::process::Command::new("pkg-config")
        .args(["--exists", "liburing"])
        .status()
        .map(|s| s.success())
        .unwrap_or(false);
    if !pkg_ok {
        return;
    }
    let mut cc = cc::Build::new();
    cc.file("src/scanner/uring_shim.c");
    if cc.try_compile("luma_uring_shim").is_ok() {
        println!("cargo::rustc-link-lib=uring");
        println!("cargo::rustc-cfg=has_liburing");
    }
}
