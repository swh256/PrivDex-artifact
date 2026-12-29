#!/usr/bin/env bash
# Builds the artifact from a fresh copy: checks the system packages, fetches and
# builds DuckDB, and builds PrivDex.
# Safe to run again; finished steps are skipped or incremental.
set -euo pipefail

DUCKDB_URL=https://github.com/duckdb/duckdb.git
DUCKDB_COMMIT=fc553552af581fbc84851da6f96fa315d4133729
# What `git describe` prints for that commit; a shallow fetch has no tags.
DUCKDB_VERSION=v1.5.1-2977-gfc553552af
UBUNTU_PACKAGES="build-essential ca-certificates cmake git ninja-build openmpi-bin \
libopenmpi-dev libssl-dev libboost-program-options-dev libreadline-dev python3 python3-venv"

usage()
{
    cat <<EOF
Usage: scripts/setup.sh [--jobs N] [--duckdb-src DIR]
  --jobs N          parallel compile jobs (default: number of usable CPUs)
  --duckdb-src DIR  use this DuckDB git checkout instead of fetching from GitHub;
                    it must be at commit $DUCKDB_COMMIT
EOF
}

fail()
{
    echo "setup.sh: $*" >&2
    exit 1
}

jobs=$(nproc)
duckdb_src=
while [ $# -gt 0 ]; do
    case "$1" in
        --jobs) jobs=${2:?--jobs needs a number}; shift 2 ;;
        --duckdb-src) duckdb_src=$(cd "${2:?--duckdb-src needs a directory}" && pwd); shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
done
cd "$(dirname "${BASH_SOURCE[0]}")/.."

echo "== System packages"
missing=
for tool in c++ cmake ninja git python3 mpicxx mpirun; do
    command -v "$tool" > /dev/null || missing="$missing $tool"
done
if [ -z "$missing" ]; then
    for header in openssl/ssl.h boost/program_options.hpp readline/readline.h mpi.h; do
        echo "#include <$header>" | mpicxx -x c++ -include cstdio -fsyntax-only - 2> /dev/null \
            || missing="$missing $header"
    done
fi
if [ -n "$missing" ]; then
    echo "Missing:$missing" >&2
    echo "On Ubuntu 24.04:" >&2
    echo "  sudo apt-get install -y $UBUNTU_PACKAGES" >&2
    exit 1
fi
echo "found"

echo "== DuckDB $DUCKDB_COMMIT"
duckdb=external/duckdb
if [ "$(cat $duckdb/COMMIT 2> /dev/null)" = "$DUCKDB_COMMIT" ]; then
    echo "already installed in $duckdb"
else
    if [ -z "$duckdb_src" ]; then
        duckdb_src=$PWD/$duckdb/source
        git init -q "$duckdb_src"
        git -C "$duckdb_src" fetch -q --depth 1 "$DUCKDB_URL" "$DUCKDB_COMMIT"
        git -C "$duckdb_src" -c advice.detachedHead=false checkout -q FETCH_HEAD
    fi
    [ "$(git -C "$duckdb_src" rev-parse HEAD)" = "$DUCKDB_COMMIT" ] \
        || fail "$duckdb_src is not at commit $DUCKDB_COMMIT"
    cmake -S "$duckdb_src" -B $duckdb/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_SHELL=OFF -DBUILD_UNITTESTS=OFF -DOVERRIDE_GIT_DESCRIBE=$DUCKDB_VERSION
    # DuckDB's extension loader refers to its three built-in extensions, so their
    # archives are needed although PrivDex only calls the parser.
    cmake --build $duckdb/build --parallel "$jobs" --target duckdb_static \
        duckdb_generated_extension_loader core_functions_extension parquet_extension \
        jemalloc_extension
    rm -rf $duckdb/include $duckdb/lib $duckdb/licenses
    mkdir $duckdb/lib $duckdb/licenses
    cp -r "$duckdb_src/src/include" $duckdb/include
    find $duckdb/build \( -name 'libduckdb*.a' -o -name 'lib*_extension.a' \) \
        -exec cp {} $duckdb/lib/ \;
    # The programs contain DuckDB, so these texts belong to them (THIRD_PARTY_NOTICES.md).
    licenses=$PWD/$duckdb/licenses
    (cd "$duckdb_src" && find LICENSE src third_party extension/jemalloc -type f \
        \( -name LICENSE -o -name NOTICES \) -exec cp --parents {} "$licenses" \;)
    echo $DUCKDB_COMMIT > $duckdb/COMMIT
    echo "installed in $duckdb; $duckdb/source and $duckdb/build are no longer needed"
fi

echo "== PrivDex"
generator=()
[ -f build/CMakeCache.txt ] || generator=(-G Ninja)
cmake -S . -B build "${generator[@]}" -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel "$jobs"

echo "Done. Next: scripts/run_tests.sh"
