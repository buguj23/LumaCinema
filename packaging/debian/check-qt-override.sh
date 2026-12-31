#!/usr/bin/env bash
set -euo pipefail

launcher=${1:-/usr/bin/luma-cinema}
bundled_dir=$(realpath "${2:-/usr/lib/lumacinema/qt6/lib}")
scratch=${3:-}
if [[ -z "$scratch" ]]; then
    scratch=$(mktemp -d)
    trap 'rm -rf -- "$scratch"' EXIT
else
    scratch=$(realpath "$scratch")
fi

soname=libQt6Core.so.6
bundled="$bundled_dir/$soname"
override="$scratch/qt-override"

# Use the real packaged ELF to isolate the loader search order from ABI differences.
install -Dm0644 "$bundled" "$override/$soname"

check_loaded_path() {
    local label=$1 expected=$2
    shift 2
    local log="$scratch/$label-loader.log"
    if ! env -u LD_LIBRARY_PATH -u LD_DEBUG_OUTPUT -u LD_PRELOAD -u LD_AUDIT \
        LC_ALL=C QT_QPA_PLATFORM=offscreen LD_DEBUG=libs LUMA_NO_AUTOSPAWN_HUB=1 \
        "$@" "$launcher" --version 2>"$log"; then
        tail -n 50 "$log" >&2
        return 1
    fi
    # The loader can list unsuccessful candidates. Check its initialization line.
    if ! awk -v expected="$expected" -v soname="$soname" '
        $2 == "calling" && $3 == "init:" {
            path = $0
            sub(/^.*calling init:[[:space:]]*/, "", path)
            sub(/[[:space:]]+$/, "", path)
            name = path
            sub(/^.*\//, "", name)
            if (name == soname) {
                print path
                count++
                if (path == expected) matched++
            }
        }
        END { exit !(count == 1 && matched == 1) }
    ' "$log"; then
        printf 'Expected %s to initialize %s\n' "$label" "$expected" >&2
        return 1
    fi
}

check_loaded_path bundled "$bundled"
check_loaded_path override "$override/$soname" "LD_LIBRARY_PATH=$override"
