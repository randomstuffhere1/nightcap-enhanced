#!/usr/bin/env bash
set -Eeuo pipefail

identity="${1:?missing release identity}"
release="${2:?missing release directory}"
public_key=packaging/release/nightcap-release.pub
signing_key="${NIGHTCAP_RELEASE_SIGNING_KEY:-}"
unset NIGHTCAP_RELEASE_SIGNING_KEY
if [[ ! -f "$public_key" && -z "${NIGHTCAP_RELEASE_PUBLIC_KEY:-}" ]]; then
  if [[ -n "$signing_key" ]]; then
    echo "::error::A signing key is configured but the public key is missing"
    exit 1
  fi
  echo "::notice::No fork release key configured; publishing without a signature"
  exit 0
fi
if [[ -z "$signing_key" ]]; then
  echo "::error::NIGHTCAP_RELEASE_SIGNING_KEY is not set"
  exit 1
fi

umask 077
work="$(mktemp -d)"
trap 'rm -f -- "$work/private.pem" "$work/public.pem" "$work/message"; rmdir -- "$work"' EXIT
if [[ ! -f "$public_key" ]]; then
  public_key="$work/public.pem"
  printf '%s\n' "$NIGHTCAP_RELEASE_PUBLIC_KEY" > "$public_key"
fi
printf '%s\n' "$signing_key" > "$work/private.pem"
{ printf 'nightcap %s\n' "$identity"; cat "$release/SHA256SUMS"; } > "$work/message"
openssl pkeyutl -sign -inkey "$work/private.pem" -rawin \
  -in "$work/message" -out "$release/SHA256SUMS.sig"
openssl pkeyutl -verify -pubin -inkey "$public_key" -rawin \
  -in "$work/message" -sigfile "$release/SHA256SUMS.sig"
