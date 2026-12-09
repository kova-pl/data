#!/usr/bin/env bash
set -euo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../.." && pwd)
suite="$repo/tests/v2/160"
compiler=${KOVA_BIN:-${KEELC:-kova}}
if ! keelc_bin=$(command -v -- "$compiler") || [[ ! -x "$keelc_bin" ]]; then
    printf 'Cannot find executable Keel compiler %s. Set KEELC or put keelc on PATH.\n' "$compiler" >&2
    exit 1
fi
case "$keelc_bin" in
    /*) ;;
    *) keelc_bin="$PWD/$keelc_bin" ;;
esac

scratch=$(mktemp -d "${TMPDIR:-/tmp}/keel-protobuf-160.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
cp -R "$repo/protobuf" "$scratch/"
cp "$suite/feature_tests.kova" "$scratch/"
cat > "$scratch/mod.kova" <<'MANIFEST'
.{
    name: "test_protobuf",
    version: "0.1.0",
    keel: "0.2.0",
}
MANIFEST
mkdir "$scratch/second" "$scratch/tmp"
export PYTHONDONTWRITEBYTECODE=1
export TMPDIR="$scratch/tmp"
while IFS= read -r -d '' s; do cp "$s" "${s%.kova}.keel"; done < <(find "$scratch" -type f -name '*.kova' ! -name 'mod.kova' -print0)
export KEEL_CACHE_DIR="$scratch/cache"
export KEEL_LOCAL_CACHE_DIR="$scratch/local-cache"
export KEEL_GLOBAL_CACHE_DIR="$scratch/global-cache"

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
"$keelc_bin" run fixture_tests.kova
"$keelc_bin" run feature_tests.kova
printf '\nPASS DWU 160 (0 skipped)\n'
