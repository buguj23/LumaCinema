#!/usr/bin/env bash
set -euo pipefail

# Strict namcap runner for Arch Linux / CachyOS PKGBUILD and .pkg.tar.zst artifacts.
#
# Because namcap exits 0 even when reporting critical E: errors, this wrapper:
#   1. Invokes namcap on every provided target (failing loudly if namcap itself fails).
#   2. Prints the complete namcap diagnostic output for CI transparency.
#   3. Fails non-zero on ANY E: error line not matched by an explicit, narrowly
#      justified allowlist entry (currently empty: zero E: suppressions permitted).

if [[ $# -lt 1 ]]; then
    echo "Usage: $(basename "$0") <PKGBUILD|package.pkg.tar.zst> [...]" >&2
    exit 2
fi

if ! command -v namcap >/dev/null 2>&1; then
    echo "[ERROR] namcap not found in PATH" >&2
    exit 1
fi

# Narrow allowlist of regexes matching genuine container/CI-only E: false positives.
# Keep this empty unless an error is proven to be a non-packaging CI artifact;
# real errors (missing deps, missing licenses, world-writable files, bad RPATH,
# invalid desktop/metainfo) must NEVER be allowlisted.
ALLOWLIST_REGEXES=()

is_allowlisted() {
    local line="$1"
    if [[ ${#ALLOWLIST_REGEXES[@]} -eq 0 ]]; then
        return 1
    fi
    local rx
    for rx in "${ALLOWLIST_REGEXES[@]}"; do
        if [[ "$line" =~ $rx ]]; then
            return 0
        fi
    done
    return 1
}

unexpected_errors=()

for target in "$@"; do
    if [[ ! -e "$target" ]]; then
        echo "[ERROR] namcap target does not exist: $target" >&2
        exit 1
    fi
    echo "[INFO] Running strict namcap check on: $target"
    out="$(namcap "$target")"
    if [[ -n "$out" ]]; then
        printf '%s\n' "$out"
    else
        echo "[OK] namcap produced zero diagnostics for $target"
    fi

    while IFS= read -r line; do
        [[ -z "$line" ]] && continue
        if [[ "$line" =~ [[:space:]]E:[[:space:]] || "$line" =~ ^E:[[:space:]] ]]; then
            if is_allowlisted "$line"; then
                echo "[ALLOWLISTED] $line"
            else
                unexpected_errors+=("${target}: ${line}")
            fi
        fi
    done <<< "$out"
done

if [[ ${#unexpected_errors[@]} -gt 0 ]]; then
    echo "[FAIL] namcap reported ${#unexpected_errors[@]} blocking error(s):" >&2
    printf '  - %s\n' "${unexpected_errors[@]}" >&2
    exit 1
fi

echo "[OK] Strict namcap check passed with 0 blocking errors."
