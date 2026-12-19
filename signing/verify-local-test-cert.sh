#!/usr/bin/env bash
# Verify the stable local-development signing identity, independent of apksigner label versions.
set -euo pipefail
pin='767a20a1ea01fd681003d3e6a6116bbc7be0a7c624b2c99a1f263ab57c3bce44'
check_report() {
  grep -Fxq 'Number of signers: 1' "$1" || return 1
  local digests
  digests="$(sed -nE 's/^.*[Ss]igner[^:]*:?[[:space:]]*certificate SHA-256 digest: ([0-9a-f]{64})$/\1/p' "$1" | sort -u)"
  test "$digests" = "$pin"
}
if [[ "${1:-}" == --self-test ]]; then
  f="$(mktemp)"
  trap 'rm -f "$f"' EXIT
  for label in 'Signer #1' 'V3.0 Signer:'; do
    printf 'Number of signers: 1\n%s certificate SHA-256 digest: %s\n' "$label" "$pin" > "$f"
    check_report "$f"
  done
  printf 'Number of signers: 1\nSigner #1 certificate SHA-256 digest: %064d\n' 0 > "$f"
  if check_report "$f"; then echo 'Unexpected acceptance of wrong signer' >&2; exit 1; fi
  printf 'Number of signers: 2\nSigner #1 certificate SHA-256 digest: %s\n' "$pin" > "$f"
  if check_report "$f"; then echo 'Unexpected acceptance of multiple signers' >&2; exit 1; fi
else
  check_report "$1"
fi
