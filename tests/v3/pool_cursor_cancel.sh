#!/usr/bin/env bash
# Single-file kova test needs the native sources from all three manifests.
# Pass --postgres to exercise the live tests on a disposable loopback server.
set -euo pipefail
cd "$(dirname "$0")/../.."
scratch=$(mktemp -d /tmp/kova-pool.XXXXXXXX)
cleanup() {
    if [[ -f "$scratch/data/postmaster.pid" ]]; then
        "$pg_bin/pg_ctl" -D "$scratch/data" -m fast -w stop >/dev/null
    fi
    rm -rf -- "$scratch"
}
trap cleanup EXIT

export KOVA_POOL_SQLITE_PATH="$scratch/pool.db"
if [[ ${1:-} == --postgres ]]; then
    shift
    pg_bin=$("${PG_CONFIG:-pg_config}" --bindir)
    KOVA_POOL_PG_PORT=$(python3 - <<'PY'
import socket
with socket.socket() as listener:
    listener.bind(("127.0.0.1", 0))
    print(listener.getsockname()[1])
PY
)
    export KOVA_POOL_PG_PORT
    "$pg_bin/initdb" -D "$scratch/data" -A trust --no-locale -U pooltest >/dev/null
    "$pg_bin/pg_ctl" -D "$scratch/data" -l "$scratch/postgres.log" \
        -o "-h 127.0.0.1 -p $KOVA_POOL_PG_PORT -k $scratch" -w start >/dev/null
elif [[ -z ${KOVA_POOL_PG_PORT:-} ]]; then
    echo "Skipping live PostgreSQL checks. Pass --postgres to enable them." >&2
fi

for source in x/sql/native/uuid.c x/sqlite/native/rt_sqlite_dyn.c x/pg/native/batch_copy.c; do
    "${CC:-cc}" -std=gnu11 -O2 -c "$source" -o "$scratch/$(basename "$source").o"
done
"${AR:-ar}" rcs "$scratch/libdrivers.a" "$scratch"/*.o
python3 tests/v3/stalled_pg.py "${KOVA_BIN:-kova}" test tests/v3/pool_cursor_cancel_test.kova --link-lib="$scratch/libdrivers.a" "$@"
