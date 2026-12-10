#!/usr/bin/env bash
set -euo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../.." && pwd)
suite="$repo/tests/v3/172"
compiler=${KOVA_BIN:-${KEELC:-kova}}
if ! kova_bin=$(command -v -- "$compiler") || [[ ! -x "$kova_bin" ]]; then
    printf 'Cannot find executable Kova compiler %s. Set KOVA_BIN or put kova on PATH.\n' "$compiler" >&2
    exit 1
fi
case "$kova_bin" in
    /*) ;;
    *) kova_bin="$PWD/$kova_bin" ;;
esac

scratch=$(mktemp -d "${TMPDIR:-/tmp}/kova-grpc-172.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
mkdir "$scratch/rpc" "$scratch/tmp"
mkdir "$scratch/rpc/grpc" "$scratch/protobuf"
cp "$repo/rpc/grpc/"*.kova "$scratch/rpc/grpc/"
cp "$repo/protobuf/"*.kova "$scratch/protobuf/"
cp "$suite"/*.kova "$scratch/"
mv "$scratch/http2_test.kova" "$scratch/rpc/grpc/"
cat > "$scratch/mod.kova" <<'MANIFEST'
pub const mod_info = Mod {
    name: "test_grpc",
    version: "0.1.0",
    kova: "0.4.5",
    paths: ["mod.kova", "wire_test.kova", "loopback_test.kova", "interop_peer.kova", "interop.kova", "rpc", "protobuf"],
}
MANIFEST
export PYTHONDONTWRITEBYTECODE=1
export TMPDIR="$scratch/tmp"
export KOVA_CACHE_DIR="$scratch/cache"
export KOVA_LOCAL_CACHE_DIR="$scratch/local-cache"
export KOVA_GLOBAL_CACHE_DIR="$scratch/global-cache"

export KOVA_MAX_JOBS=${KOVA_MAX_JOBS:-4}
libc=()
if [[ $(uname -s) == Linux ]]; then
    libc+=(--libc=gnu)
fi

PYTHONPATH="$repo/contracts/data-protocols" python3 - <<'PY'
from verifylib.verify_grpc import verify

print("contract verifier:", verify())
PY

run_kova() {
    local name=$1
    printf '\nChecking %s\n' "$name"
    "$kova_bin" check "$scratch/$name.kova"
    printf 'Running %s\n' "$name"
    "$kova_bin" run ${libc[@]+"${libc[@]}"} "$scratch/$name.kova"
    printf 'Running %s with memory sanitizer\n' "$name"
    "$kova_bin" run ${libc[@]+"${libc[@]}"} --sanitize=mem "$scratch/$name.kova"
}

cd -- "$scratch"
run_kova wire_test

printf '\nChecking HTTP/2 transport tests\n'
"$kova_bin" check "$scratch/rpc/grpc/http2_test.kova"
"$kova_bin" test ${libc[@]+"${libc[@]}"} "$scratch/rpc/grpc/http2_test.kova"
"$kova_bin" test ${libc[@]+"${libc[@]}"} --sanitize=mem "$scratch/rpc/grpc/http2_test.kova"

run_kova loopback_test
printf '\nRunning independent Python HTTP/2 interop\n'
KOVA_BIN="$kova_bin" python3 "$suite/interop.py" --keep-scratch="$scratch"
KOVA_BIN="$kova_bin" python3 "$suite/interop.py" --keep-scratch="$scratch" --sanitize=mem

printf '\nPASS DWU 172 (0 skipped)\n'
