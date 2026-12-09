#!/usr/bin/env bash
set -euo pipefail

if [[ $# -gt 1 || (${1:-} != "" && ${1:-} != --golden-only) ]]; then
    printf 'Usage: %s [--golden-only]\n' "$0" >&2
    exit 2
fi

compiler=${KOVA_BIN:-${KEELC:-kova}}
keelc_bin=$(command -v -- "$compiler")
case "$keelc_bin" in
    /*) ;;
    *) keelc_bin="$PWD/$keelc_bin" ;;
esac
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../.."

fixtures=tests/issues/001_pg_query
verify() {
    local file=$1
    "$keelc_bin" check "$file"
    printf 'PASS keelc check %s\n' "$file"
    "$keelc_bin" run "$file" --sanitize=mem
    printf 'PASS keelc run %s --sanitize=mem\n' "$file"
}

for name in arena select dml ddl; do
    verify "$fixtures/$name.kova"
done
if [[ ${1:-} == --golden-only ]]; then exit 0; fi

pg_bin=${PG_BINDIR:-}
if [[ -z "$pg_bin" ]] && command -v pg_config >/dev/null; then
    pg_bin=$(pg_config --bindir)
fi
if [[ -z "$pg_bin" ]] || [[ ! -x "$pg_bin/initdb" || ! -x "$pg_bin/pg_ctl" ]]; then
    printf 'Set PG_BINDIR to a PostgreSQL installation with initdb and pg_ctl.\n' >&2
    exit 1
fi

scratch=$(mktemp -d "${TMPDIR:-/tmp}/keel-pg-query.XXXXXX")
cleanup() {
    local status=$?
    if [[ -s "$scratch/db/postmaster.pid" ]]; then
        "$pg_bin/pg_ctl" -D "$scratch/db" -m immediate -w stop >/dev/null || true
    fi
    if [[ $status -ne 0 && -f "$scratch/server.log" ]]; then
        cat "$scratch/server.log" >&2
    fi
    rm -rf -- "$scratch"
}
trap cleanup EXIT

export KEEL_PG_QUERY_TEST_PORT
KEEL_PG_QUERY_TEST_PORT=$(python3 - <<'PY'
import socket

with socket.socket() as listener:
    listener.bind(("127.0.0.1", 0))
    print(listener.getsockname()[1])
PY
)
"$pg_bin/initdb" -D "$scratch/db" --username=keel_query_fixture --auth=trust --no-locale --encoding=UTF8 >/dev/null
"$pg_bin/pg_ctl" -D "$scratch/db" -l "$scratch/server.log" -w start \
    -o "-h 127.0.0.1 -p $KEEL_PG_QUERY_TEST_PORT -c unix_socket_directories=" >/dev/null
verify "$fixtures/postgres.kova"
