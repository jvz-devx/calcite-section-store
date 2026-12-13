#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

mkdir -p dist
calx build --plugin --release section_store.calx -o dist/libsection_store.so

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/native"
cp plugin.toml "$STAGE/plugin.toml"
cp dist/libsection_store.so "$STAGE/native/linux-x64.so"

ARCHIVE="$ROOT/dist/section_store.calcite"
rm -f "$ARCHIVE"

if command -v zip >/dev/null 2>&1 && command -v unzip >/dev/null 2>&1; then
    (cd "$STAGE" && zip -q "$ARCHIVE" plugin.toml native/linux-x64.so)
    unzip -t "$ARCHIVE"
    echo "=== Archive contents ==="
    unzip -Z1 "$ARCHIVE"
    echo "=== plugin.toml ==="
    unzip -p "$ARCHIVE" plugin.toml
else
    python3 - "$STAGE" "$ARCHIVE" <<'PY'
import os, sys, zipfile
stage, archive = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as zf:
    zf.write(os.path.join(stage, "plugin.toml"), "plugin.toml")
    zf.write(os.path.join(stage, "native/linux-x64.so"), "native/linux-x64.so")
with zipfile.ZipFile(archive, "r") as zf:
    bad = zf.testzip()
    if bad is not None:
        raise SystemExit(f"corrupt zip member: {bad}")
    print("=== Archive contents ===")
    for name in zf.namelist():
        print(name)
    print("=== plugin.toml ===")
    print(zf.read("plugin.toml").decode("utf-8"), end="")
PY
fi

echo "Built: $ARCHIVE ($(stat -c%s "$ARCHIVE") bytes)"
