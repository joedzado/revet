#!/usr/bin/env bash
# Download htmx releases into vendor/htmx/<version>/htmx.min.js and verify SHA-256 checksums.
set -euo pipefail

VERSIONS="2.0.4 2.0.5 2.0.6 2.0.7 2.0.8 2.0.9 2.0.10 2.0.11 4.0.0-beta1 4.0.0-beta2 4.0.0-beta3 4.0.0-beta4 4.0.0-beta5 4.0.0-beta6 4.0.0 4.0.1"
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VENDOR="$REPO/vendor/htmx"
CHECKSUMS="$VENDOR/SHA256SUMS"

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    else
        echo "ERROR: sha256sum or shasum is required" >&2
        exit 1
    fi
}

expected_sha256() {
    local rel="$1"
    if [ -f "$CHECKSUMS" ]; then
        awk -v target="$rel" '$2 == target { print $1; exit }' "$CHECKSUMS"
    fi
}

verify_or_record() {
    local file="$1"
    local rel="$2"
    local actual
    actual="$(sha256_file "$file")"
    local expected
    expected="$(expected_sha256 "$rel")"
    if [ -n "$expected" ]; then
        if [ "$actual" != "$expected" ]; then
            echo "CHECKSUM MISMATCH for $rel (expected $expected, got $actual)" >&2
            return 1
        fi
    else
        printf '%s  %s\n' "$actual" "$rel" >> "$CHECKSUMS"
    fi
}

echo "Vendoring htmx into $VENDOR"
mkdir -p "$VENDOR"
for v in $VERSIONS; do
    rel="$v/htmx.min.js"
    dest="$VENDOR/$rel"
    if [ -f "$dest" ]; then
        verify_or_record "$dest" "$rel"
        echo "  $v  already vendored (checksum ok), skipping"
        continue
    fi
    mkdir -p "$VENDOR/$v"
    printf '  %s  downloading... ' "$v"
    tmp="$dest.part"
    if curl -fsSL --max-time 30 -o "$tmp" "https://unpkg.com/htmx.org@$v/dist/htmx.min.js"; then
        if [ ! -s "$tmp" ] || head -c 1 "$tmp" | grep -q '<'; then
            rm -f "$tmp"
            echo "FAILED (invalid JS payload)" >&2
            exit 1
        fi
        if ! verify_or_record "$tmp" "$rel"; then
            rm -f "$tmp"
            exit 1
        fi
        mv "$tmp" "$dest"
        echo "ok ($(( $(wc -c < "$dest") / 1024 ))KB)"
    else
        rm -f "$tmp"
        echo "FAILED" >&2
        exit 1
    fi
done
echo "Done."
