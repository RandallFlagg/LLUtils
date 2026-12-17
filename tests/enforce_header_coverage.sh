#!/usr/bin/env sh
# Enforce that every public header under Include/ is included by at least one
# test .cpp file under Tests/. Fails CI if any header is untested.
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
INCLUDE_DIR="$ROOT/Include"
TESTS_DIR="$ROOT/Tests"

# Collect all public headers (relative to Include/, e.g. LLUtils/FileMapping.h)
ALL_HEADERS="$(cd "$INCLUDE_DIR" && find . -type f \( -name '*.h' -o -name '*.hpp' \) | sed 's|^\./||' | sort)"

# Collect headers included by tests into a temp file
TMP_INCLUDED="$(mktemp)"
trap 'rm -f "$TMP_INCLUDED"' EXIT
: > "$TMP_INCLUDED"
for f in $(find "$TESTS_DIR" -type f -name '*.cpp'); do
    grep -h '#include <LLUtils/' "$f" 2>/dev/null | sed 's|^#include <||; s|>$||' >> "$TMP_INCLUDED" || true
done
sort -u "$TMP_INCLUDED" -o "$TMP_INCLUDED"

UNTESTED=""
for h in $ALL_HEADERS; do
    if ! grep -qxF "$h" "$TMP_INCLUDED"; then
        UNTESTED="$UNTESTED
$h"
    fi
done

if [ -n "$UNTESTED" ]; then
    echo "::error::The following public headers are not included by any test (untested):"
    echo "$UNTESTED"
    exit 1
fi

echo "All public headers are covered by at least one test."
