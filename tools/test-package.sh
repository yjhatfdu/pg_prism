#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 3 ]]; then
    echo "Usage: $0 ARCHIVE /path/to/pg_config LOG_DIRECTORY" >&2
    exit 2
fi
archive=$1
pg_config=$2
logs=$3
repo=$(cd "$(dirname "$0")/.." && pwd)
pg_bin=$("$pg_config" --bindir)
mkdir -p "$logs"
scratch=$(mktemp -d "${TMPDIR:-/tmp}/prism-package.XXXXXX")
trap 'rm -rf "$scratch"' EXIT
name=${archive##*/}
(cd "$(dirname "$archive")" && shasum -a 256 -c "$name.sha256")
tar -xzf "$archive" -C "$scratch"
package="$scratch/${name%.tar.gz}"
installer_log="$logs/test-install_package.log"
if ! python3 "$repo/test/install_package.py" "$package" >"$installer_log" 2>&1; then
    cat "$installer_log" >&2
    exit 1
fi
cat "$installer_log"
"$package/install.sh" "$pg_config"

for test_name in application explain cost_routing routing sql_activation multi_database partial_wal cdc_batch ddl; do
    echo "==> test-$test_name"
    log="$logs/test-$test_name.log"
    if ! python3 "$repo/test/$test_name.py" --pg-bin "$pg_bin" >"$log" 2>&1; then
        tail -100 "$log" >&2
        exit 1
    fi
    cat "$log"
done
