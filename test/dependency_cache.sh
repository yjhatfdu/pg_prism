#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 3 ]]; then
    echo "Usage: $0 PLATFORM CACHE MAKE" >&2
    exit 2
fi
platform=$1
cache=$(cd "$2" && pwd)
make_bin=$3
repo=$(cd "$(dirname "$0")/.." && pwd)
source "$repo/tools/dependencies.sh"
prism_dependency_assets "$platform"

scratch=$(mktemp -d "${TMPDIR:-/tmp}/prism-dependency-test.XXXXXX")
trap 'rm -rf "$scratch"' EXIT
mkdir "$scratch/bin" "$scratch/bad-cache"
cat > "$scratch/bin/forbidden" <<'SH'
#!/bin/sh
printf '%s\n' "${0##*/}" >> "$PRISM_DEPENDENCY_TEST_CALLS"
exit 1
SH
chmod +x "$scratch/bin/forbidden"
ln -s forbidden "$scratch/bin/curl"
ln -s forbidden "$scratch/bin/pg_config"
export PATH="$scratch/bin:$PATH"
export PRISM_DEPENDENCY_TEST_CALLS="$scratch/calls"

"$make_bin" -C "$repo" download-deps DEPS_PLATFORM="$platform" DEPS_DIR="$cache" \
    PG_CONFIG="$scratch/bin/pg_config"

for file in "${dep_files[@]}"; do
    if [[ $file != httpfs.duckdb_extension ]]; then
        ln -s "$cache/$file" "$scratch/bad-cache/$file"
    fi
done
printf '%s\n' corrupted > "$scratch/bad-cache/httpfs.duckdb_extension"
if bash "$repo/tools/dependencies.sh" prepare "$platform" "$scratch/bad-cache" "$scratch/build" \
    "$repo/patches/pg_duckdb-prism-executor.patch" >"$scratch/prepare.log" 2>&1; then
    echo "Dependency preparation unexpectedly accepted a corrupt cache." >&2
    exit 1
fi
grep -Fq 'httpfs.duckdb_extension: FAILED' "$scratch/prepare.log"
[[ ! -e $scratch/build && ! -e $PRISM_DEPENDENCY_TEST_CALLS ]]
echo "PASS: dependency cache reuse without PostgreSQL or downloads, and corrupt cache rejection"
