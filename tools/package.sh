#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

mkdir -p dist
calx build --plugin --plugin-interrupt --safe-only --cpu x86-64-v2 --release section_store.calx -o dist/libsection_store.so

STAGE_PARENT="$(mktemp -d)"
trap 'rm -rf "$STAGE_PARENT"' EXIT
STAGE="$STAGE_PARENT/section_store"
mkdir -p "$STAGE/native" "$STAGE/assets"
cp plugin.toml "$STAGE/plugin.toml"
cp dist/libsection_store.so "$STAGE/native/linux-x64.so"
if [ -f assets/description.md ]; then
    cp assets/description.md "$STAGE/assets/description.md"
fi

ARCHIVE="$ROOT/dist/section_store.calcite"
rm -f "$ARCHIVE"

if [ -n "${CALCITE_BIN:-}" ] && [ -x "$CALCITE_BIN" ]; then
    "$CALCITE_BIN" --pack-plugin "$STAGE"
    mv "$STAGE_PARENT/section_store.calcite" "$ARCHIVE"
elif command -v calcite >/dev/null 2>&1; then
    calcite --pack-plugin "$STAGE"
    mv "$STAGE_PARENT/section_store.calcite" "$ARCHIVE"
else
    calx tools/pack_bundle.calx "$STAGE" "$ARCHIVE"
fi

if command -v unzip >/dev/null 2>&1; then
    unzip -t "$ARCHIVE"
    echo "=== Archive contents ==="
    unzip -Z1 "$ARCHIVE"
    echo "=== plugin.toml ==="
    unzip -p "$ARCHIVE" plugin.toml
fi

echo "Built: $ARCHIVE ($(stat -c%s "$ARCHIVE") bytes)"
