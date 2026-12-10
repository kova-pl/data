#!/usr/bin/env bash
set -euo pipefail

compiler=$(command -v -- "${KOVA_BIN:-${KEELC:-kova}}")
case "$compiler" in
    /*) ;;
    *) compiler="$PWD/$compiler" ;;
esac
pg_bin=$("${PG_CONFIG:-pg_config}" --bindir)
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
fixture=tests/pg_batch
scratch=$(mktemp -d /tmp/keel-pg-batch.XXXXXX)
cleanup() {
    if [[ -f "$scratch/db/postmaster.pid" ]]; then
        "$pg_bin/pg_ctl" -D "$scratch/db" -m immediate -w stop >/dev/null
    fi
    rm -rf -- "$scratch"
}
trap cleanup EXIT

# Exclude compiler caches and keep the database and build products outside
# the worktree. The temporary cluster listens only on localhost.
mkdir "$scratch/project" "$scratch/tmp"
(
    cd "$repo"
    tar -c --exclude=.kova-cache -f - mod.kova x "$fixture"
) | tar -x -f - -C "$scratch/project"
cd "$scratch/project"
export TMPDIR="$scratch/tmp"
export KOVA_CACHE_DIR="$scratch/cache"
export KOVA_MAX_JOBS="${KOVA_MAX_JOBS:-4}"
flags=()
if [[ $(uname -s) == Linux ]]; then
    flags+=(--libc=gnu)
fi
KDATA_PG_BATCH_PORT=$(python3 - <<'PY'
import socket
with socket.socket() as server:
    server.bind(("127.0.0.1", 0))
    print(server.getsockname()[1])
PY
)
export KDATA_PG_BATCH_PORT
"$pg_bin/initdb" -D "$scratch/db" -A trust --no-locale -E UTF8 -U postgres >/dev/null
"$pg_bin/pg_ctl" -D "$scratch/db" -l "$scratch/postgres.log" \
    -o "-h 127.0.0.1 -p $KDATA_PG_BATCH_PORT -k $scratch" -w start >/dev/null
"$pg_bin/psql" -X -q -v ON_ERROR_STOP=1 -h 127.0.0.1 -p "$KDATA_PG_BATCH_PORT" \
    -U postgres -d postgres -f "$fixture/input.sql"

for file in "$fixture"/*.kova; do
    "$compiler" check ${flags[@]+"${flags[@]}"} "$file"
done

c_flags=(-std=c11 -g -O2 -Wall -Wextra -Werror)
c_sources=("$fixture/codec.c" x/columnar/native/columnar.c x/columnar/native/arrow.c)
"${CC:-clang}" "${c_flags[@]}" "${c_sources[@]}" -o "$scratch/codec"
"$scratch/codec"
"${CC:-clang}" "${c_flags[@]}" -fsanitize=address,undefined -fno-sanitize-recover=all \
    "${c_sources[@]}" -o "$scratch/codec-sanitize"
"$scratch/codec-sanitize"

run_suite() {
    local label=$1
    shift
    printf '\n%s\n' "$label"
    "$compiler" run ${flags[@]+"${flags[@]}"} "$fixture/sqlite_bridge.kova" -O2 "$@"
    "$compiler" run ${flags[@]+"${flags[@]}"} "$fixture/sqlite_batch_field_name.kova" -O2 "$@"
    "$compiler" run ${flags[@]+"${flags[@]}"} "$fixture/edge_cases.kova" -O2 "$@"
    "$compiler" run ${flags[@]+"${flags[@]}"} "$fixture/copy_out_16m_bytea.kova" -O2 "$@"
    local output="$scratch/$label.tsv"
    local mode
    for mode in rows copy rows copy rows copy roundtrip; do
        KDATA_PG_BATCH_MODE=$mode "$compiler" run ${flags[@]+"${flags[@]}"} "$fixture/postgres.kova" -O2 "$@" |
            tee -a "$output"
    done

    python3 - "$output" <<'PY'
import platform
import statistics
import sys

# PostgreSQL itself runs outside the measured client process.
rss_units = {"Darwin": 1, "Linux": 1024}[platform.system()]
samples = {"rows": [], "copy": [], "roundtrip": []}
with open(sys.argv[1]) as file:
    for line in file:
        mode, count, checksum, elapsed, live, rss, audit = line.split()
        assert int(count) == 100_000 and int(audit) == 0, line
        samples[mode].append(tuple(map(int, (checksum, elapsed, live, rss))))
assert len(samples["copy"]) == len(samples["rows"]) == 3
assert len(samples["roundtrip"]) == 1
assert len({sample[0] for group in samples.values() for sample in group}) == 1

stats = {}
for mode, group in samples.items():
    elapsed = statistics.median(sample[1] for sample in group)
    live = max(sample[2] for sample in group)
    rss = max(sample[3] for sample in group) * rss_units
    rate = 100_000 * 1_000_000_000 / elapsed
    stats[mode] = (rate, live, rss)
    print(f"{mode:9} {rate:12,.0f} rows/s, {live:10,d} B sampled live, {rss:10,d} B peak RSS")
rows, copy = stats["rows"], stats["copy"]
speedup, live_ratio, rss_ratio = (copy[i] / rows[i] for i in range(3))
print(f"COPY decode: {speedup:.2f}x throughput, {live_ratio:.3f}x sampled live, {rss_ratio:.3f}x peak RSS")
assert speedup >= 3, "COPY throughput is below 3x the row-wise baseline"
assert live_ratio <= 0.25, "COPY sampled live bytes exceed 25% of the row-wise baseline"
assert rss_ratio <= 0.25, "COPY peak RSS exceeds 25% of the row-wise baseline"
PY
}

run_suite normal
run_suite sanitize --sanitize=mem
