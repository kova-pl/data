#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0 OR MIT
set -euo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
kova_bin=$(command -v -- "${KOVA_BIN:-kova}")
case "$kova_bin" in
    /*) ;;
    *) kova_bin="$PWD/$kova_bin" ;;
esac

scratch=$(mktemp -d "${TMPDIR:-/tmp}/kova-arrow.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
(cd -- "$repo" && tar -cf - --exclude=.kova-cache mod.kova x/arrow tests/arrow) |
    tar -xf - -C "$scratch"
cd -- "$scratch"
export KOVA_MAX_JOBS=${KOVA_MAX_JOBS:-4}
export KOVA_CACHE_DIR="$scratch/cache"

libc=()
if [[ $(uname -s) == Linux ]]; then
    libc+=(--libc=gnu)
fi
"$kova_bin" build x/arrow -o "$scratch/libarrow.a"
"${CC:-cc}" -std=c11 -O2 -c x/arrow/native/interop.c -o "$scratch/interop.o"
"${CC:-cc}" -std=c11 -c tests/arrow/foreign.c -o "$scratch/foreign.o"
"${AR:-ar}" rcs "$scratch/libarrow_fixture.a" "$scratch/interop.o" "$scratch/foreign.o"
"$kova_bin" test ${libc[@]+"${libc[@]}"} tests/arrow/interop.kova "--link-lib=$scratch/libarrow_fixture.a"
"$kova_bin" test ${libc[@]+"${libc[@]}"} --sanitize=mem tests/arrow/interop.kova "--link-lib=$scratch/libarrow_fixture.a"
