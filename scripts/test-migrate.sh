#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0 OR MIT
set -euo pipefail

compiler=${KOVA_BIN:-${KEEL_BIN:-${KEELC:-kova}}}
scratch=$(mktemp -d "${TMPDIR:-/tmp}/kova-migrate.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."

# Kova 0.5.0 file-mode tests need explicit linkage for imported native code.
for source in x/sqlite/native/rt_sqlite_dyn.c x/pg/native/batch_copy.c x/sql/native/uuid.c; do
    "${CC:-cc}" -std=gnu11 -O2 -c "$source" -o "$scratch/$(basename "$source" .c).o"
done
"${AR:-ar}" rcs "$scratch/libmigrate_native.a" "$scratch"/*.o
flags=("--link-lib=$scratch/libmigrate_native.a")
if [[ $(uname -s) == Linux ]]; then
    flags+=(--libc=gnu)
fi

"$compiler" test "${flags[@]}" tests/v3/migrate_guardrails_test.kova
"$compiler" test "${flags[@]}" --sanitize=mem tests/v3/migrate_guardrails_test.kova
"$compiler" run "${flags[@]}" tests/fixtures/x_migrate_demo.kova
