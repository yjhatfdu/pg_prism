#!/usr/bin/env bash
# Shared source and binary inputs for PGXS builds and release packages.

duckdb_version=v2.0.1
adapter_tag=v1.2.2
adapter_commit=4e921ffbe4a16b3caec6cf24ca0151fa9d88032d
duckdb_commit=8d78114e90a53823803660bf821f6073ac87da8c
adapter_source=pg_duckdb-$adapter_commit.tar.gz
duckdb_source=duckdb-$duckdb_commit.tar.gz
adapter_source_sha=1211703f3c66a0794be56fd686b0b20b5146d6738fbed389b5ff1c11a4812e4e
duckdb_source_sha=09b5c7757b41427da38f001d80fb51726deffe9367cff92ac92210d8bbeb7dbe

prism_host_platform() {
    case "$(uname -s) $(uname -m)" in
        "Darwin arm64") echo osx_arm64 ;;
        "Linux x86_64") echo linux_amd64 ;;
        "Linux aarch64") echo linux_arm64 ;;
        *) echo "Unsupported build host: $(uname -s) $(uname -m)" >&2; return 1 ;;
    esac
}

prism_dependency_assets() {
    case "$1" in
        osx_arm64)
            duckdb_sha=d71e4800350f1135bc3f80a2e5cbcc01e199ca03759edf5a376db308b514b341
            httpfs_sha=883b9f2626acd76c4fbe30aa452101465ad0e46adc1fe26b6c36447743b3ba17
            quack_sha=7cb5adaf7f5bd9237fe3d85e85d75849bb97adb38bbddd6f324b6db6b11cc6c1
            suffix=dylib
            ;;
        linux_amd64)
            duckdb_sha=e25502612fed533a243b61f23a2a574daad030e7e88906222a5f0ab30d06769e
            httpfs_sha=b66f800b84197768a9cc4d65c293d824c94f37f04b3d640c970d2e79aad8f7b0
            quack_sha=3b6d81cbde2e5296ad389fed6a880fad5e331a3f6c6237a7c4c9fe5c91d91a5d
            suffix=so
            ;;
        linux_arm64)
            duckdb_sha=811e8b4d0226f5e531f583aadc798070ffb33b350e3823be563a2ebeb2c68593
            httpfs_sha=d8bb1c0ecb28ca10c6be7d293f1518875bd1f0054beda8b5ffdde3b4436cbac3
            quack_sha=72d5548f690e09fbd3d19d30475cb024f3c667989c79c3237e3f8478a7523c9b
            suffix=so
            ;;
        *) echo "Unsupported DuckDB platform: $1" >&2; return 1 ;;
    esac
    arch_label=${1/_/-}
    duckdb_archive=duckdb-shared-libs-$arch_label.tar.gz
    dep_files=("$adapter_source" "$duckdb_source" "$duckdb_archive"
               httpfs.duckdb_extension quack.duckdb_extension)
    dep_hashes=("$adapter_source_sha" "$duckdb_source_sha" "$duckdb_sha" "$httpfs_sha" "$quack_sha")
    dep_urls=("https://codeload.github.com/duckdb/pg_duckdb/tar.gz/$adapter_commit"
              "https://codeload.github.com/duckdb/duckdb/tar.gz/$duckdb_commit"
              "https://github.com/duckdb/duckdb/releases/download/$duckdb_version/$duckdb_archive"
              "https://extensions.duckdb.org/$duckdb_version/$1/httpfs.duckdb_extension.gz"
              "https://extensions.duckdb.org/$duckdb_version/$1/quack.duckdb_extension.gz")
}

prism_download() {
    curl --fail --silent --show-error --location --retry 3 "$1" -o "$2"
}

prism_verify_dependencies() (
    cd "$1" || exit 1
    for i in "${!dep_files[@]}"; do
        printf '%s  %s\n' "${dep_hashes[$i]}" "${dep_files[$i]}"
    done | shasum -a 256 -c -
)

fetch_dependencies() (
    if [[ -d $1 ]] && prism_verify_dependencies "$1" >/dev/null 2>&1; then
        printf 'Using verified dependency cache: %s\n' "$1"
        exit
    fi
    mkdir -p "$1"
    cd "$1"
    scratch=$(mktemp -d .download.XXXXXX)
    trap 'rm -rf "$scratch"' EXIT
    for i in "${!dep_files[@]}"; do
        file=${dep_files[$i]}
        hash=${dep_hashes[$i]}
        if [[ -f $file ]] && printf '%s  %s\n' "$hash" "$file" | shasum -a 256 -c - >/dev/null 2>&1; then
            continue
        fi
        printf 'Downloading %s\n' "$file"
        case "$file" in
            *.duckdb_extension)
                prism_download "${dep_urls[$i]}" "$scratch/$file.gz"
                gzip -dc "$scratch/$file.gz" > "$scratch/$file"
                ;;
            *) prism_download "${dep_urls[$i]}" "$scratch/$file" ;;
        esac
        (cd "$scratch" && printf '%s  %s\n' "$hash" "$file" | shasum -a 256 -c -)
        mv -f "$scratch/$file" "$file"
    done
)

prepare_dependencies() (
    local cache=$1 dest=$2 patch=$3
    if [[ ! -d $cache ]] || ! prism_verify_dependencies "$cache"; then
        echo "Dependency cache invalid or incomplete at $cache. Run make download-deps or copy a matching cache." >&2
        exit 1
    fi
    mkdir -p "$(dirname "$dest")"
    scratch=$(mktemp -d "$dest.prepare.XXXXXX")
    cleanup() {
        if [[ -d $scratch/previous && ! -e $dest ]]; then
            mv "$scratch/previous" "$dest" || return 1
        fi
        rm -rf "$scratch"
    }
    trap cleanup EXIT
    build=$scratch/build
    mkdir -p "$build/pg_duckdb/third_party/duckdb" "$build/duckdb" "$build/extensions"
    tar -xzf "$cache/$adapter_source" -C "$build/pg_duckdb" --strip-components 1
    tar -xzf "$cache/$duckdb_source" -C "$build/pg_duckdb/third_party/duckdb" --strip-components 1
    tar -xzf "$cache/$duckdb_archive" -C "$build/duckdb"
    cp "$cache/httpfs.duckdb_extension" "$cache/quack.duckdb_extension" "$build/extensions/"
    GIT_CEILING_DIRECTORIES="$build" git -C "$build/pg_duckdb" apply "$patch"
    touch "$build/.prepared"
    if [[ -e $dest || -L $dest ]]; then
        [[ -f $dest/.prepared && ! -L $dest ]] ||
            { echo "Refusing to replace an unrecognized build directory: $dest" >&2; exit 1; }
        mv "$dest" "$scratch/previous"
    fi
    mv "$build" "$dest"
)

archive_dependencies() (
    [[ ! -d $2 ]] || { echo "Expected an archive file path, found a directory: $2" >&2; exit 1; }
    prism_verify_dependencies "$1"
    archive=$(mktemp "$2.XXXXXX")
    trap 'rm -f "$archive"' EXIT
    COPYFILE_DISABLE=1 tar -czf "$archive" -C "$1" "${dep_files[@]}"
    mv -f "$archive" "$2"
    printf 'Dependency archive: %s\n' "$2"
)

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    set -euo pipefail
    case "${1:-}" in
        platform) prism_host_platform; exit ;;
        version) printf '%s\n' "$duckdb_version"; exit ;;
        adapter-version) printf '%s\n' "$adapter_tag"; exit ;;
    esac
    [[ $# -ge 3 ]] || { echo "Usage: $0 {fetch|archive|prepare} PLATFORM CACHE [OUTPUT [PATCH]]" >&2; exit 2; }
    prism_dependency_assets "$2"
    case "$1" in
        fetch) fetch_dependencies "$3" ;;
        archive) archive_dependencies "$3" "$4" ;;
        prepare) prepare_dependencies "$3" "$4" "$5" ;;
        *) echo "Unknown dependency command: $1" >&2; exit 2 ;;
    esac
fi
