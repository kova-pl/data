#!/usr/bin/env bash
set -euo pipefail

case "${1:-}" in
    asan-ubsan|tsan) mode=$1 ;;
    *) printf 'Usage: bash tests/dwu/138/run.sh {asan-ubsan|tsan}\n' >&2; exit 2 ;;
esac
if [[ $# -ne 1 ]]; then
    printf 'Expected exactly one sanitizer job\n' >&2
    exit 2
fi

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../.." && pwd)
scratch=$(mktemp -d "${TMPDIR:-/tmp}/dwu138-$mode.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
mkdir "$scratch/tmp"
export TMPDIR="$scratch/tmp"

printf 'Building SQLite bridge and real C++ test (%s)\n' "$mode"
cmake -S "$repo/cmake/sqlite_sanitizers" --preset "sqlite-$mode" -B "$scratch/build"
cmake --build "$scratch/build" --target test_rt_sqlite --parallel 2
ctest --test-dir "$scratch/build" --output-on-failure --no-tests=error
printf 'PASS SQLite bridge and real C++ test (%s)\n' "$mode"
