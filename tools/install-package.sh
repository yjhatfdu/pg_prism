#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    echo "Usage: $0 /path/to/pg_config" >&2
    exit 2
fi

fail() {
    printf '%s\n' "$*" >&2
    exit 1
}

package=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
manifest=$package/BUILD-MANIFEST.txt
pg_config=$1
expected_version=$(sed -n 's/^PostgreSQL version: //p' "$manifest")
expected_host=$(sed -n 's/^Host: //p' "$manifest")
version_output=$("$pg_config" --version)
case "$version_output" in
    "PostgreSQL "*) version=${version_output#PostgreSQL }; version=${version%% *} ;;
    *) fail "Unexpected pg_config version: $version_output" ;;
esac
host="$(uname -s) $(uname -m)"
if [ "$version" != "$expected_version" ] || [ "$host" != "$expected_host" ]; then
    fail "This package targets PostgreSQL $expected_version on $expected_host. Found $version_output on $host."
fi

at_least_version() {
    awk -v actual="$1" -v minimum="$2" 'BEGIN {
        split(actual, a, "."); split(minimum, b, ".");
        for (i = 1; i <= 3; i++) {
            if (a[i] + 0 > b[i] + 0) exit 0;
            if (a[i] + 0 < b[i] + 0) exit 1;
        }
    }'
}

case "$host" in
    "Darwin arm64")
        minimum=$(sed -n 's/^Minimum macOS: //p' "$manifest")
        actual=$(sw_vers -productVersion)
        [ -n "$minimum" ] && at_least_version "$actual" "$minimum" ||
            fail "This package requires macOS $minimum or later. Found $actual."
        (cd "$package" && shasum -a 256 -c SHA256SUMS)
        ;;
    Linux\ *)
        minimum=$(sed -n 's/^Minimum glibc: //p' "$manifest")
        actual=$(getconf GNU_LIBC_VERSION) || fail "This package requires GNU libc."
        case "$actual" in
            "glibc "*) actual=${actual#glibc } ;;
            *) fail "This package requires GNU libc. Found $actual." ;;
        esac
        [ -n "$minimum" ] && at_least_version "$actual" "$minimum" ||
            fail "This package requires glibc $minimum or later. Found $actual."
        (cd "$package" && sha256sum -c SHA256SUMS)
        for library in "$package"/lib/*.so "$package"/lib/pg_prism/libduckdb.so \
                       "$package"/share/extension/pg_prism/*.duckdb_extension; do
            if ! deps=$(LC_ALL=C LD_LIBRARY_PATH= LD_PRELOAD= ldd "$library" 2>&1); then
                fail "Could not resolve runtime dependencies for $library: $deps"
            fi
            case "$deps" in *"not found"*) fail "Missing runtime dependency for $library: $deps" ;; esac
        done
        ;;
    *) fail "Unsupported package platform: $host" ;;
esac

pkglibdir=$("$pg_config" --pkglibdir)
extensiondir=$("$pg_config" --sharedir)/extension
[ -d "$pkglibdir" ] && [ -d "$extensiondir" ] ||
    fail "pg_config must point at an installed PostgreSQL instance."

prepare() {
    root=$1
    payload=$2
    stage=$3
    (cd "$payload" && find . -type f -print | LC_ALL=C sort) > "$stage/files"
    while IFS= read -r relative; do
        parent=$(dirname -- "$relative")
        if [ -L "$root/$parent" ] || [ -d "$root/$relative" ]; then
            fail "Refusing to replace an unexpected destination: $root/$relative"
        fi
        if [ ! -d "$root/$parent" ]; then
            mkdir "$root/$parent"
            printf '%s\n' "$parent" >> "$stage/new-dirs"
        fi
        mkdir -p "$stage/new/$parent" "$stage/old/$parent"
        mode=644
        if [ -x "$payload/$relative" ]; then
            mode=755
        fi
        install -m "$mode" "$payload/$relative" "$stage/new/$relative"
        if [ -e "$root/$relative" ] || [ -L "$root/$relative" ]; then
            cp -pP "$root/$relative" "$stage/old/$relative"
        fi
    done < "$stage/files"
}

apply_files() {
    while IFS= read -r relative; do
        printf '%s\n' "$relative" >> "$2/changed"
        mv -f "$2/new/$relative" "$1/$relative"
    done < "$2/files"
}

undo() {
    [ -n "$2" ] || return 0
    failed=0
    if [ -f "$2/changed" ]; then
        while IFS= read -r relative; do
            if [ -e "$2/old/$relative" ] || [ -L "$2/old/$relative" ]; then
                mv -f "$2/old/$relative" "$1/$relative" || failed=1
            elif [ ! -e "$2/new/$relative" ]; then
                rm -f "$1/$relative" || failed=1
            fi
        done < "$2/changed"
    fi
    if [ -f "$2/new-dirs" ]; then
        while IFS= read -r relative; do
            rmdir "$1/$relative" 2>/dev/null || true
        done < "$2/new-dirs"
    fi
    if [ "$failed" -ne 0 ]; then
        printf 'Rollback failed. Backups retained in %s\n' "$2" >&2
        return 1
    fi
    rm -rf "$2"
}

lock=$pkglibdir/.pg_prism-install.lock
libstage=
sqlstage=
completed=no
mkdir "$lock" || fail "An installation is already locked at $lock."

cleanup() {
    status=$?
    trap - 0 HUP INT TERM
    set +e
    if [ "$completed" = yes ]; then
        rm -rf "$libstage" "$sqlstage" || status=1
    else
        undo "$extensiondir" "$sqlstage" || status=1
        undo "$pkglibdir" "$libstage" || status=1
    fi
    rmdir "$lock" || status=1
    exit "$status"
}
trap cleanup 0
trap 'exit 1' HUP INT TERM

libstage=$(mktemp -d "$pkglibdir/.pg_prism-install.XXXXXX")
sqlstage=$(mktemp -d "$extensiondir/.pg_prism-install.XXXXXX")
prepare "$pkglibdir" "$package/lib" "$libstage"
prepare "$extensiondir" "$package/share/extension" "$sqlstage"
apply_files "$pkglibdir" "$libstage"
apply_files "$extensiondir" "$sqlstage"
completed=yes
