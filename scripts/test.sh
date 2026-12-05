#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0 OR MIT
set -euo pipefail

compiler=${KEELC:-keelc}
if ! keelc_bin=$(command -v -- "$compiler") || [[ ! -x "$keelc_bin" ]]; then
    printf 'Cannot find executable Keel compiler %s\n' "$compiler" >&2
    exit 1
fi
case "$keelc_bin" in
    /*) ;;
    *) keelc_bin="$PWD/$keelc_bin" ;;
esac

cxx=${CXX:-c++}
if ! cxx_bin=$(command -v -- "$cxx") || [[ ! -x "$cxx_bin" ]]; then
    printf 'Cannot find executable C++ compiler %s\n' "$cxx" >&2
    exit 1
fi
case "$cxx_bin" in
    /*) ;;
    *) cxx_bin="$PWD/$cxx_bin" ;;
esac

# Match installed (bin/../lib) and build-tree (adjacent archive) toolchains,
# including keelc reached through a symlink. Allow an explicit runtime archive
# for toolchain wrappers or nonstandard installations, without runtime stubs.
runtime_lib=$(python3 - "$keelc_bin" "${KEEL_RT_LIB:-}" <<'PY'
from pathlib import Path
import sys

compiler_dir = Path(sys.argv[1]).resolve().parent
override = sys.argv[2]
candidates = ([Path(override)] if override else [
    compiler_dir.parent / "lib" / "libkeel_rt.a",
    compiler_dir / "libkeel_rt.a",
])
for candidate in candidates:
    if candidate.is_file():
        print(candidate.resolve())
        break
else:
    sys.exit("Cannot find libkeel_rt.a; set KEEL_RT_LIB to the installed runtime archive")
PY
)

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
issue_dir=tests/issues/002_sql_row
scratch=$(mktemp -d "$repo/.keel-test.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT

# Keel places native objects next to the project manifest. Give this run a
# fresh copy of the sources so it starts cold and can clean up its own cache.
mkdir "$scratch/project" "$scratch/tmp"
(
    cd -- "$repo"
    tar -c --exclude=.keel-cache -f - keel.mod x tests/test_rt_sqlite.cpp tests/fixtures tests/obs_sketches "$issue_dir"
) | tar -x -f - -C "$scratch/project"
cd -- "$scratch/project"
export TMPDIR="$scratch/tmp"
export KEEL_CACHE_DIR="$scratch/cache"
export KEEL_LOCAL_CACHE_DIR="$scratch/local-cache"
export KEEL_GLOBAL_CACHE_DIR="$scratch/global-cache"

for model_source in "$issue_dir"/*.keel.in; do
    printf 'Deriving SQL row models from %s\n' "$model_source"
    python3 x/sql/derive_sql_row.py "$model_source" "${model_source%.in}" --keelc "$keelc_bin"
done

printf 'Building x/sql with build.keel\n'
"$keelc_bin" build x/sql -o "$scratch/libsql.a"
printf 'PASS x/sql native build\n'

printf 'Building x/sqlite with build.keel\n'
"$keelc_bin" build x/sqlite -o "$scratch/libsqlite.a"
printf 'PASS x/sqlite native build\n'

printf '\nBuilding tests/test_rt_sqlite.cpp\n'
native_libs=(-pthread)
if [[ $(uname -s) == Linux ]]; then
    native_libs+=(-ldl -lm)
fi
"$cxx_bin" -std=c++17 -O2 tests/test_rt_sqlite.cpp \
    "$scratch/libsqlite.a" "$runtime_lib" "${native_libs[@]}" \
    -o "$scratch/test_rt_sqlite"
printf 'Running tests/test_rt_sqlite.cpp\n'
"$scratch/test_rt_sqlite"
printf 'PASS tests/test_rt_sqlite.cpp\n'

printf '\nRunning obs sketch tests\n'
for sketch_test in latency_histogram_test hyperloglog_test integration_test; do
    printf '\nRunning %s (normal)\n' "$sketch_test"
    "$keelc_bin" test "tests/obs_sketches/$sketch_test.keel"
    printf 'PASS %s (normal)\n' "$sketch_test"

    printf '\nRunning %s (--sanitize=mem)\n' "$sketch_test"
    "$keelc_bin" test "tests/obs_sketches/$sketch_test.keel" --sanitize=mem
    printf 'PASS %s (--sanitize=mem)\n' "$sketch_test"
done

run_fixture() {
    local name=$1
    printf '\nRunning %s\n' "$name"
    "$keelc_bin" run "tests/fixtures/$name.keel"
    printf 'PASS %s\n' "$name"
}

run_fixture x_sqlite_demo
run_fixture x_sqlite_prod_demo
run_fixture x_sql_pool_demo
run_fixture x_sql_hook_demo
run_fixture x_obs_demo
run_fixture x_sql_types_demo
run_fixture x_migrate_demo
run_fixture x_driver_pools_demo
run_fixture std_data_demo
run_fixture x_pg_prod_demo
run_fixture x_mysql_prod_demo
run_fixture x_mysql_demo
run_fixture std_pg_demo
run_fixture std_redis_demo
run_fixture x_kafka_demo
run_fixture x_kafka_prod_demo
run_fixture x_redis_prod_demo
run_fixture x_mysql_protocol_demo
run_fixture x_s3_demo
run_fixture x_nats_amqp_demo

issue_tests=0
for fixture in "$issue_dir"/*.keel; do
    if ! grep -qE '^[[:space:]]*test[[:space:]]' "$fixture"; then
        continue
    fi
    printf '\nRunning %s\n' "$fixture"
    "$keelc_bin" test "$fixture"
    printf 'Running %s with memory sanitizer\n' "$fixture"
    "$keelc_bin" test "$fixture" --sanitize=mem
    issue_tests=$((issue_tests + 1))
done
if [[ $issue_tests -eq 0 ]]; then
    printf 'No issue 002 tests found in %s\n' "$issue_dir" >&2
    exit 1
fi

assert_no_matches() {
    local pattern=$1 status=0
    grep -rnF -- "$pattern" x/ || status=$?
    if [[ $status -ne 1 ]]; then
        printf '\nFAIL scanning x/ for %s (grep exit %s)\n' "$pattern" "$status" >&2
        return 1
    fi
    printf 'PASS x/ has 0 matches for %s\n' "$pattern"
}

printf '\n'
assert_no_matches 'std.internal'
assert_no_matches 'keel/runtime/'
printf '\nPASS 2 native builds, 1 SQLite C++ runtime test, 3 sketch test files in both modes, 20 fixtures, %d issue 002 test files in both modes, and 2 source scans\n' "$issue_tests"
