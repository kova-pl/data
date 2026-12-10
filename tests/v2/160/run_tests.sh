#!/usr/bin/env bash
set -euo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../.." && pwd)
suite="$repo/tests/v2/160"
compiler=${KOVA_BIN:-${KEELC:-kova}}
if ! kova_bin=$(command -v -- "$compiler") || [[ ! -x "$kova_bin" ]]; then
    printf 'Cannot find executable Kova compiler %s. Set KOVA_BIN or put kova on PATH.\n' "$compiler" >&2
    exit 1
fi
case "$kova_bin" in
    /*) ;;
    *) kova_bin="$PWD/$kova_bin" ;;
esac

scratch=$(mktemp -d "${TMPDIR:-/tmp}/kova-protobuf-160.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
mkdir "$scratch/protobuf"
cp "$repo/protobuf/"*.kova "$scratch/protobuf/"
cp "$suite/feature_tests.kova" "$scratch/"
cat > "$scratch/mod.kova" <<'MANIFEST'
pub const mod_info = Mod {
    name: "test_protobuf",
    version: "0.1.0",
    kova: "0.4.5",
    paths: ["mod.kova", "protobuf", "interop.kova", "features.kova", "fixture_tests.kova", "feature_tests.kova"],
}
MANIFEST
mkdir "$scratch/second" "$scratch/tmp"
export PYTHONDONTWRITEBYTECODE=1
export TMPDIR="$scratch/tmp"
export KOVA_CACHE_DIR="$scratch/cache"
export KOVA_LOCAL_CACHE_DIR="$scratch/local-cache"
export KOVA_GLOBAL_CACHE_DIR="$scratch/global-cache"
export KOVA_MAX_JOBS=${KOVA_MAX_JOBS:-4}

python3 "$suite/schema_tests.py"
for schema in "$repo/contracts/data-protocols/protobuf/interop.proto" "$suite/features.proto"; do
    filename="$(basename "$schema" .proto).kova"
    PYTHONHASHSEED=11 python3 "$repo/protobuf/codegen.py" "$schema" -o "$scratch/$filename"
    PYTHONHASHSEED=23 python3 "$repo/protobuf/codegen.py" "$schema" -o "$scratch/second/$filename"
    cmp "$scratch/$filename" "$scratch/second/$filename"
    printf 'PASS deterministic code generation for %s\n' "$(basename "$schema")"
done
python3 "$suite/fixture_tests.py" > "$scratch/fixture_tests.kova"

cd -- "$scratch"
libc=()
if [[ $(uname -s) == Linux ]]; then
    libc+=(--libc=gnu)
fi
"$kova_bin" run ${libc[@]+"${libc[@]}"} fixture_tests.kova
"$kova_bin" run ${libc[@]+"${libc[@]}"} feature_tests.kova
printf '\nPASS DWU 160 (0 skipped)\n'
