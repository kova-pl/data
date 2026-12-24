#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0 OR MIT
set -euo pipefail

compiler=${KOVA_BIN:-${KEEL_BIN:-${KEELC:-kova}}}
if ! kova_bin=$(command -v -- "$compiler") || [[ ! -x "$kova_bin" ]]; then
    printf 'Cannot find executable Kova compiler %s\n' "$compiler" >&2
    exit 1
fi
case "$kova_bin" in
    /*) ;;
    *) kova_bin="$PWD/$kova_bin" ;;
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

runtime_lib=$(python3 - "$kova_bin" "${KOVA_RT_LIB:-${KEEL_RT_LIB:-}}" <<'PY'
from pathlib import Path
import sys

compiler_dir = Path(sys.argv[1]).resolve().parent
override = sys.argv[2]
candidates = ([Path(override)] if override else [
    compiler_dir.parent / "lib" / "libkova_rt.a",
    compiler_dir / "libkova_rt.a",
    compiler_dir.parent / "lib" / "libkeel_rt.a",
    compiler_dir / "libkeel_rt.a",
])
for candidate in candidates:
    if candidate.is_file():
        print(candidate.resolve())
        break
else:
    sys.exit("Cannot find Kova runtime archive (libkova_rt.a / libkeel_rt.a); set KOVA_RT_LIB")
PY
)

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
issue_dir=tests/issues/002_sql_row
scratch=$(mktemp -d "${TMPDIR:-$repo}/.kova-test.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT

mkdir "$scratch/project" "$scratch/tmp"
(
    cd -- "$repo"
    tar -c --exclude=.kova-cache --exclude=.keel-cache -f - mod.kova x tests/test_rt_sqlite.cpp scripts/test-migrate.sh tests/v3/migrate_guardrails_test.kova tests/fixtures tests/obs_sketches "$issue_dir"
) | tar -x -f - -C "$scratch/project"
cd -- "$scratch/project"
export TMPDIR="$scratch/tmp"
export KOVA_CACHE_DIR="$scratch/cache"
export KOVA_MAX_JOBS="${KOVA_MAX_JOBS:-4}"
export KEEL_CGU_COUNT=1

native_libs=(-pthread)
kova_libc_flags=()
if [[ $(uname -s) == Linux ]]; then
    native_libs+=(-ldl -lm)
    kova_libc_flags+=(--libc=gnu)
fi

# Kova 0.5.0 file-mode runs/tests need explicit linkage for imported native code.
mkdir -p "$scratch/driver_obj"
for source in x/sqlite/native/rt_sqlite_dyn.c x/pg/native/batch_copy.c x/sql/native/uuid.c x/columnar/native/columnar.c x/columnar/native/arrow.c; do
    "${CC:-cc}" -std=gnu11 -O2 -c "$source" -o "$scratch/driver_obj/$(basename "$source" .c).o"
done
"${AR:-ar}" rcs "$scratch/libdrivers_native.a" "$scratch/driver_obj"/*.o
kova_link_flags=("--link-lib=$scratch/libdrivers_native.a")

for model_source in "$issue_dir"/*.kova.in; do
    printf 'Deriving SQL row models from %s\n' "$model_source"
    derived="${model_source%.in}"
    python3 x/sql/derive_sql_row.py "$model_source" "$derived" --kova "$kova_bin"
done

printf 'Building x/sql with mod.kova\n'
"$kova_bin" build ${kova_libc_flags[@]+"${kova_libc_flags[@]}"} x/sql -o "$scratch/libsql.a"
printf 'PASS x/sql native build\n'

printf 'Building x/sqlite with mod.kova\n'
"$kova_bin" build ${kova_libc_flags[@]+"${kova_libc_flags[@]}"} x/sqlite -o "$scratch/libsqlite.a"
printf 'PASS x/sqlite native build\n'

printf '\nBuilding tests/test_rt_sqlite.cpp\n'
runtime_extra=()
if [[ -f "$(dirname "$runtime_lib")/libkova_rt_core.a" ]]; then
    runtime_extra+=("$(dirname "$runtime_lib")/libkova_rt_core.a" "$runtime_lib")
fi
"$cxx_bin" -std=c++17 -O2 tests/test_rt_sqlite.cpp \
    "$scratch/libsqlite.a" "$runtime_lib" ${runtime_extra[@]+"${runtime_extra[@]}"} "${native_libs[@]}" \
    -o "$scratch/test_rt_sqlite"
printf 'Running tests/test_rt_sqlite.cpp\n'
"$scratch/test_rt_sqlite"
printf 'PASS tests/test_rt_sqlite.cpp\n'

printf '\nRunning obs sketch tests\n'
for sketch_test in latency_histogram_test hyperloglog_test integration_test; do
    printf '\nRunning %s (normal)\n' "$sketch_test"
    "$kova_bin" test ${kova_libc_flags[@]+"${kova_libc_flags[@]}"} "tests/obs_sketches/$sketch_test.kova"
    printf 'PASS %s (normal)\n' "$sketch_test"

    printf '\nRunning %s (--sanitize=mem)\n' "$sketch_test"
    "$kova_bin" test ${kova_libc_flags[@]+"${kova_libc_flags[@]}"} "tests/obs_sketches/$sketch_test.kova" --sanitize=mem
    printf 'PASS %s (--sanitize=mem)\n' "$sketch_test"
done

run_fixture() {
    local name=$1
    printf '\nRunning %s\n' "$name"
    "$kova_bin" run ${kova_libc_flags[@]+"${kova_libc_flags[@]}"} "${kova_link_flags[@]}" "tests/fixtures/$name.kova"
    printf 'PASS %s\n' "$name"
}

run_fixture x_sqlite_demo
run_fixture x_sqlite_prod_demo
run_fixture x_sql_pool_demo
run_fixture x_sql_hook_demo
run_fixture x_obs_demo
run_fixture x_sql_types_demo
KOVA_BIN="$kova_bin" bash scripts/test-migrate.sh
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
for fixture in "$issue_dir"/*.kova; do
    if ! grep -qE '^[[:space:]]*(@test[[:space:]]*\(|test[[:space:]])' "$fixture"; then
        continue
    fi
    printf '\nRunning %s\n' "$fixture"
    "$kova_bin" test ${kova_libc_flags[@]+"${kova_libc_flags[@]}"} "${kova_link_flags[@]}" "$fixture"
    printf 'Running %s with memory sanitizer\n' "$fixture"
    "$kova_bin" test ${kova_libc_flags[@]+"${kova_libc_flags[@]}"} "${kova_link_flags[@]}" "$fixture" --sanitize=mem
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
printf '\nPASS 2 native builds, 1 SQLite C++ runtime test, 3 sketch test files in both modes, migration guardrails in both modes, 20 fixtures, %d issue 002 test files in both modes, and 2 source scans\n' "$issue_tests"
