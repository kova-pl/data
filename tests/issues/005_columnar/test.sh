#!/usr/bin/env bash
set -euo pipefail

compiler=$(command -v -- "${KOVA_BIN:-${KEELC:-kova}}")
case "$compiler" in
    /*) ;;
    *) compiler="$PWD/$compiler" ;;
esac

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../.." && pwd)
issue=tests/issues/005_columnar
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT

# Native object caches live next to the project manifest.
mkdir -p "$scratch/project/x" "$scratch/project/tests/issues" "$scratch/tmp"
cp "$repo/mod.kova" "$scratch/project/"
cp -R "$repo/x/columnar" "$scratch/project/x/"
cp -R "$repo/$issue" "$scratch/project/tests/issues/"
cd "$scratch/project"
export TMPDIR="$scratch/tmp"
while IFS= read -r -d '' s; do cp "$s" "${s%.kova}.keel"; done < <(find "$scratch" -type f -name '*.kova' ! -name 'mod.kova' -print0)
export KEEL_CACHE_DIR="$scratch/cache"
export KEEL_GLOBAL_CACHE_DIR="$scratch/global-cache"

"$compiler" check x/columnar/columnar.kova
"$compiler" check "$issue/columnar.kova"
"$compiler" build x/columnar -o "$scratch/libcolumnar.a"
"$compiler" run "$issue/columnar.kova" --sanitize=mem

"${CC:-clang}" -std=c11 -g -O1 -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all -I x/columnar/native \
    "$issue/foreign.c" x/columnar/native/columnar.c x/columnar/native/arrow.c \
    -o "$scratch/foreign"
"$scratch/foreign"
