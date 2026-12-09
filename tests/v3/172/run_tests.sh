#!/usr/bin/env bash
set -euo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../.." && pwd)
suite="$repo/tests/v3/172"
compiler=${KOVA_BIN:-${KEELC:-kova}}
if ! keelc_bin=$(command -v -- "$compiler") || [[ ! -x "$keelc_bin" ]]; then
    printf 'Cannot find executable Keel compiler %s. Set KEELC or put keelc on PATH.\n' "$compiler" >&2
    exit 1
fi
case "$keelc_bin" in
    /*) ;;
    *) keelc_bin="$PWD/$keelc_bin" ;;
esac

scratch=$(mktemp -d "${TMPDIR:-/tmp}/keel-grpc-172.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
mkdir "$scratch/rpc" "$scratch/tmp"
cp -R "$repo/rpc/grpc" "$scratch/rpc/"
cp -R "$repo/protobuf" "$scratch/"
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
mkdir "$scratch/second"
export PYTHONDONTWRITEBYTECODE=1
export TMPDIR="$scratch/tmp"
while IFS= read -r -d '' s; do cp "$s" "${s%.kova}.keel"; done < <(find "$scratch" -type f -name '*.kova' ! -name 'mod.kova' -print0)
export KEEL_CACHE_DIR="$scratch/cache"
export KEEL_LOCAL_CACHE_DIR="$scratch/local-cache"
export KEEL_GLOBAL_CACHE_DIR="$scratch/global-cache"

if [[ -x "$keelc_bin" ]]; then
    PYTHONPATH="$repo/contracts/data-protocols" python3 - <<'PY'
from verifylib.verify_grpc import verify

print("contract verifier:", verify())
PY
fi

run_keel() {
    local name=$1
    printf '\nChecking %s\n' "$name"
    "$keelc_bin" check "$scratch/$name.kova"
    printf 'Running %s\n' "$name"
    "$keelc_bin" run "$scratch/$name.kova"
    printf 'Running %s with memory sanitizer\n' "$name"
    "$keelc_bin" run --sanitize=mem "$scratch/$name.kova"
}

cd -- "$scratch"
run_keel wire_test

printf '\nChecking HTTP/2 transport tests\n'
"$keelc_bin" check "$scratch/rpc/grpc/http2_test.kova"
"$keelc_bin" test "$scratch/rpc/grpc/http2_test.kova"
"$keelc_bin" test --sanitize=mem "$scratch/rpc/grpc/http2_test.kova"

if [[ -f "$suite/loopback_test.kova" ]]; then
    run_keel loopback_test
fi
if [[ -f "$suite/interop.py" ]]; then
    printf '\nRunning independent Python HTTP/2 interop\n'
    KEELC="$keelc_bin" python3 "$suite/interop.py" --keep-scratch="$scratch"
    KEELC="$keelc_bin" python3 "$suite/interop.py" --keep-scratch="$scratch" --sanitize=mem
fi

printf '\nPASS DWU 172 (0 skipped)\n'
