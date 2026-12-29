#!/usr/bin/env bash
# Runs every test: the system tests through ctest (C++ programs, MPI programs, planner
# tools, SQL end to end), then the Python tests of the experiment harness and the
# workloads, which need pytest and duckdb (requirements.txt). With arguments it runs
# ctest only and passes them on:
#   scripts/run_tests.sh -L local        system tests without MPI
#   scripts/run_tests.sh -R sql_path -V  one test with its output
# BUILD_DIR selects another build tree, JOBS the number of system tests run at once.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
export BUILD_DIR=${BUILD_DIR:-build}

ctest --test-dir "$BUILD_DIR" --output-on-failure --no-tests=error \
    --parallel "${JOBS:-$(nproc)}" "$@"
[ $# -eq 0 ] || exit 0

if python3 -c 'import duckdb, pytest' 2> /dev/null; then
    python3 -m pytest -q experiments workloads
else
    echo "SKIPPED: the Python tests of experiments/ and workloads/. They need pytest and duckdb:" \
        "pip install -r requirements.txt"
fi
