#!/usr/bin/env bash
set -euo pipefail

libdir=$(realpath "${1:?Usage: bundle-media-libs.sh APPDIR_USR_LIB}")
host_abi='^(linux-vdso|ld-linux|libc.so|libm.so|libpthread.so|libdl.so|librt.so|libresolv.so|libgcc_s.so|libstdc++.so|libGL|libEGL|libvulkan|libdrm|libgbm|libwayland|libpipewire|libasound|libX11|libxcb|libfontconfig|libfreetype|libz.so|libexpat|libudev|libdbus-1|libsystemd|libcap|libmount|libblkid|libselinux|libpcre2|libffi)'

shopt -s nullglob
queue=("$libdir"/libmpv.so.*)
if (( ${#queue[@]} == 0 )); then
    echo 'Missing deployed libmpv in AppDir' >&2
    exit 1
fi
for helper in "$libdir"/lumacinema/libluma-placebo-libav.so.*; do
    [[ -e $helper ]] && queue+=("$helper")
done
declare -A seen=()
while (( ${#queue[@]} > 0 )); do
    library=${queue[-1]}
    unset 'queue[-1]'
    library=$(realpath "$library")
    if [[ -n ${seen[$library]:-} ]]; then
        continue
    fi
    seen[$library]=1
    deps=$(LD_LIBRARY_PATH="$libdir" ldd "$library")
    while read -r soname arrow path _; do
        [[ $arrow == '=>' ]] || continue
        [[ $soname =~ $host_abi ]] && continue
        if [[ $path != /* || ! -f $path ]]; then
            printf 'Missing media dependency %s required by %s\n' "$soname" "$library" >&2
            exit 1
        fi
        if [[ ! -e $libdir/$soname ]]; then
            install -m0644 "$path" "$libdir/$soname"
        fi
        queue+=("$libdir/$soname")
    done <<< "$deps"
done
