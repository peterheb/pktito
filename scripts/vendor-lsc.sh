#!/bin/sh
# Copy lsc, the lossless snippet codec (the library's sources as its default
# build compiles them: src/fast's encoder and decoder, not the reference's
# beside them, which check-diff holds them to; its licence; no tests, no
# tools), into vendor/lsc and record which commit they came from.
# The app keeps the audio it heard in lsc's LSC1 files (audiocache.rs); it
# builds from this copy alone. Run this again to take a newer lsc.
#
#   scripts/vendor-lsc.sh [LSC_CHECKOUT]
#
# The checkout defaults to ../pktito-lsc.
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
src=${1:-$here/../pktito-lsc}
[ -f "$src/src/lsc.h" ] || { echo "no lsc checkout found; pass its path" >&2; exit 1; }
src=$(cd "$src" && pwd)
dst="$here/vendor/lsc"
rm -rf "$dst"
mkdir -p "$dst/fast"
cp "$src"/src/lsc.h "$src"/src/lsc_internal.h "$src"/src/lsc_file.c "$src/LICENSE" "$dst/"
cp "$src"/src/fast/*.c "$src"/src/fast/*.h "$dst/fast/"
commit=$(git -C "$src" rev-parse --short HEAD 2>/dev/null || echo unknown)
dirty=$(git -C "$src" status --porcelain -- src 2>/dev/null | head -1)
printf 'lsc %s%s, copied %s from %s\n' "$commit" "${dirty:+ (with uncommitted changes)}" "$(date -u +%Y-%m-%d)" "$src" > "$dst/VENDORED"
echo "vendored lsc $commit into vendor/lsc"
