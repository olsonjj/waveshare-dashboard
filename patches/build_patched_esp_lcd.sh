#!/usr/bin/env bash
#
# build_patched_esp_lcd.sh — reproducible builder (and, on explicit opt-in,
# swapper) for the esp_lcd driver with the espressif/esp-idf#19070 ghosting
# fix baked in. patches/README.md is the authoritative recipe; this script
# and patches/esp_lcd_19070_minproj are its committed execution, used both
# locally and by .github/workflows/release.yml before the firmware build.
#
# What it does (one docker run, image espressif/idf:v5.5.5):
#   1. builds the minproj against the STOCK IDF tree  -> libesp_lcd.a.stock
#   2. dry-runs + applies patches/esp_lcd_19070.patch to /opt/esp/idf
#      (fails if any hunk is rejected)
#   3. rebuilds the minproj from the PATCHED tree     -> libesp_lcd.a
#   4. asserts the two artifacts differ and records sha256s in a manifest
#
# Defaults are conservative: everything is written under patches/build/ in
# this repo. Swapping into ~/.platformio happens only with --swap (used by
# the owner locally and by the CI release step — one swap authority).
#
# Usage: patches/build_patched_esp_lcd.sh [-o OUTPUT_DIR] [--swap]
#   -o OUTPUT_DIR   where libesp_lcd.a(.stock) + manifest land
#                   (default: patches/build; add patches/build/ is
#                   gitignored, so the tree stays clean)
#   --swap          after a successful build, back up and replace
#                   ~/.platformio/packages/framework-arduinoespressif32-
#                   esp32s3-libs/lib/libesp_lcd.a

set -euo pipefail

IDF_IMAGE="espressif/idf:v5.5.5"

_here="$(dirname "${BASH_SOURCE[0]}")"
REPO_ROOT="$(cd "$_here/.." && pwd)"
PATCH_FILE="patches/esp_lcd_19070.patch"
MINPROJ_DIR="patches/esp_lcd_19070_minproj"
OUT_DIR="$REPO_ROOT/patches/build"
PKG_ROOT="$HOME/.platformio/packages/framework-arduinoespressif32-esp32s3-libs"
DO_SWAP=0

usage() {
  cat <<'USAGE'
Usage: patches/build_patched_esp_lcd.sh [-o OUTPUT_DIR] [--swap]

Builds the esp_lcd driver with the espressif/esp-idf#19070 ghosting fix in
  docker (espressif/idf:v5.5.5); patches/README.md is the authoritative
  recipe.
  -o OUTPUT_DIR   where libesp_lcd.a(.stock) + manifest.sha256 land
                  (default: patches/build/ — gitignored, tree stays clean)
  --swap          after a successful build, back up and replace
                  ~/.platformio/packages/framework-arduinoespressif32-
                  esp32s3-libs/lib/libesp_lcd.a (owner-local rebuilds AND
                  the CI release step use this same path)
USAGE
  exit "${1:-0}"
}

while [ $# -gt 0 ]; do
  case "$1" in
    -o)    OUT_DIR="${2:-}"; [ -n "$OUT_DIR" ] || usage 2; shift 2 ;;
    --swap) DO_SWAP=1; shift ;;
    -h|--help) usage 0 ;;
    *) echo "unknown argument: $1 (see $0 --help)" >&2; exit 2 ;;
  esac
done
mkdir -p "$OUT_DIR"

sha256() { # cross-platform: GNU sha256sum or macOS shasum
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | cut -d' ' -f1
  else
    shasum -a 256 "$1" | cut -d' ' -f1
  fi
}
file_size() { wc -c < "$1" | tr -d ' '; }

fail() { echo "build_patched_esp_lcd.sh: $*" >&2; exit 1; }

command -v docker >/dev/null 2>&1 || fail "docker is not installed/on PATH"
[ -d "$REPO_ROOT/$MINPROJ_DIR" ] || fail "$MINPROJ_DIR is missing from this checkout — the recipe must come from the committed tree, not the host"
[ -f "$REPO_ROOT/$PATCH_FILE" ] || fail "$PATCH_FILE is missing from this checkout"

# All context (patch + minproj) is mounted read-only from the repo; only
# $out_dir (and the transient container FS) is writable. Nothing outside
# patches/build/ is touched by default.
echo "== pulling $IDF_IMAGE (first run: several minutes) =="
docker image inspect "$IDF_IMAGE" >/dev/null 2>&1 || docker pull "$IDF_IMAGE"

echo "== building stock + patched esp_lcd in docker =="
docker run --rm \
  -v "$REPO_ROOT:/repo:ro" \
  -v "$OUT_DIR:/out" \
  --entrypoint bash \
  "$IDF_IMAGE" \
  -euo pipefail -c '
    IDF_PATH=/opt/esp/idf
    [ -d "$IDF_PATH/components/esp_lcd" ] || { echo "IDF tree not found at $IDF_PATH in the image" >&2; exit 1; }
    export IDF_CCACHE_ENABLE=1 CCACHE_DIR=/tmp/ccache
    mkdir -p /tmp/ccache
    sh256() { sha256sum "$1" | cut -d" " -f1; }
    idf_rev="$(git -C "$IDF_PATH" rev-parse HEAD)"
    idf_desc="$(git -C "$IDF_PATH" describe --tags --always)"
    echo "IDF in image: $idf_desc ($idf_rev)"
    source "$IDF_PATH/export.sh" >/tmp/export.log 2>&1 || { tail -n 40 /tmp/export.log >&2; exit 1; }

    mkdir -p /tmp/minproj
    cp -a /repo/patches/esp_lcd_19070_minproj/. /tmp/minproj/

    echo "== stock build (unpatched IDF tree) =="
    cd /tmp/minproj
    idf.py -B build_stock build
    cp build_stock/esp-idf/esp_lcd/libesp_lcd.a /out/libesp_lcd.a.stock

    echo "== apply patch to $IDF_PATH =="
    cd "$IDF_PATH"
    patch_log="$(mktemp)"
    if ! patch -p1 --batch --dry-run < /repo/patches/esp_lcd_19070.patch >"$patch_log" 2>&1; then
      cat "$patch_log" >&2
      echo "patch dry-run failed — patch no longer applies to this IDF tree" >&2
      exit 1
    fi
    # GNU patch exits 0 while *skipping* an already-applied (reversed)
    # hunk — which here would mean the image already ships the fix — so
    # catch it explicitly instead of depending only on the
    # stock-vs-patched byte assert below.
    if grep -q "Reversed (or previously applied)" "$patch_log"; then
      cat "$patch_log" >&2
      echo "patch skipped as previously applied — check whether this espressif/idf image already contains the #19070 fix" >&2
      exit 1
    fi
    patch -p1 --batch < /repo/patches/esp_lcd_19070.patch || {
      echo "patch application failed (exit $?)" >&2
      exit 1
    }
    if find "$IDF_PATH" -name "*.rej" | grep -q .; then
      echo "patch produced .rej reject files:" >&2
      find "$IDF_PATH" -name "*.rej" >&2
      exit 1
    fi
    echo "patch applied cleanly (no rejects)"

    echo "== patched build =="
    cd /tmp/minproj
    idf.py -B build_patched build
    cp build_patched/esp-idf/esp_lcd/libesp_lcd.a /out/libesp_lcd.a.patched

    # Verification: the fix must measurably change the artifact. Two builds
    # of the same recipe differing only by the patch — equal bytes would
    # mean the patch silently did nothing.
    s="$(sh256 /out/libesp_lcd.a.stock)"
    p="$(sh256 /out/libesp_lcd.a.patched)"
    if [ "$s" = "$p" ]; then
      echo "FATAL: stock and patched libesp_lcd.a are identical (sha256 $s) — the patch had no effect" >&2
      exit 1
    fi
    echo "$idf_rev" > /out/idf_commit.txt
  '

STOCK="$OUT_DIR/libesp_lcd.a.stock"
PATCHED="$OUT_DIR/libesp_lcd.a.patched"
[ -s "$PATCHED" ] || fail "docker run produced no $PATCHED"

s_sha="$(sha256 "$STOCK")"; s_sz="$(file_size "$STOCK")"
p_sha="$(sha256 "$PATCHED")"; p_sz="$(file_size "$PATCHED")"
idf_rev="$(cat "$OUT_DIR/idf_commit.txt" 2>/dev/null || echo unknown)"

{
  echo "# patches/build_patched_esp_lcd.sh manifest — generated, do not edit"
  echo "image=$IDF_IMAGE"
  echo "idf_commit=$idf_rev"
  echo "stock:   sha256=$s_sha size=$s_sz"
  echo "patched: sha256=$p_sha size=$p_sz"
} > "$OUT_DIR/manifest.sha256"

echo "stock   libesp_lcd.a: sha256=$s_sha size=$s_sz"
echo "patched libesp_lcd.a: sha256=$p_sha size=$p_sz"
echo "stock-source artifact differs from patched artifact — verification passed"
echo "manifest: $OUT_DIR/manifest.sha256"

if [ "$DO_SWAP" -eq 1 ]; then
  LIB_DIR="$PKG_ROOT/lib"
  TARGET="$LIB_DIR/libesp_lcd.a"
  [ -d "$PKG_ROOT" ] || {
    echo "FATAL: PlatformIO package $PKG_ROOT not found — install the pinned platform first (pio pkg install -e waveshare-esp32-s3-lcd7 in firmware/)" >&2
    ls "$HOME/.platformio/packages" 2>/dev/null >&2 || true
    exit 1
  }
  [ -f "$TARGET" ] || fail "$TARGET is missing — unexpected package layout"
  backup="$LIB_DIR/libesp_lcd.a.buggy_$(date +%Y%m%d_%H%M%S)"
  echo "swap target: $TARGET"
  echo "  before: sha256=$(sha256 "$TARGET") size=$(file_size "$TARGET")"
  cp -p "$TARGET" "$backup"
  echo "  backup: $backup (sha256=$(sha256 "$backup"))"
  cp -p "$PATCHED" "$TARGET"
  echo "  after:  sha256=$(sha256 "$TARGET") size=$(file_size "$TARGET")"
fi
