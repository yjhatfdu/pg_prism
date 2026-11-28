#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    echo "Usage: $0 /path/to/pg_config" >&2
    exit 2
fi

package=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
manifest=$package/BUILD-MANIFEST.txt
pg_config=$1
expected_version=$(sed -n 's/^PostgreSQL version: //p' "$manifest")
expected_host=$(sed -n 's/^Host: //p' "$manifest")
version=$("$pg_config" --version)
host="$(uname -s) $(uname -m)"
if [ "$version" != "PostgreSQL $expected_version" ] || [ "$host" != "$expected_host" ]; then
    echo "This package targets PostgreSQL $expected_version on $expected_host. Found $version on $host." >&2
    exit 1
fi

pkglibdir=$("$pg_config" --pkglibdir)
extensiondir=$("$pg_config" --sharedir)/extension
mkdir -p "$pkglibdir" "$extensiondir"
install -m 755 "$package"/lib/* "$pkglibdir/"
cp -R "$package/share/extension/." "$extensiondir/"
