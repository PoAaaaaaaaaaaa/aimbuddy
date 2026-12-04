#!/usr/bin/env bash
# Fetches the one prebuilt library that is too large to keep in the repository.
#
# libQnnHtpPrepare.so is 86 MB. GitHub refuses a git blob that size, so it lives
# as a gzipped asset on the "vendor-libs-qnn-2.46" release and is unpacked into
# app/src/main/jniLibs/arm64-v8a/ before the app is assembled. Everything else in
# that folder is small enough to be committed and is not touched here.
#
# Run from the repository root. Safe to run again: an already unpacked copy that
# matches its hash is left alone.
set -euo pipefail

ASSET_URL="https://github.com/PoAaaaaaaaaaaa/aimbuddy/releases/download/vendor-libs-qnn-2.46/libQnnHtpPrepare.so.gz"
ASSET_SHA256="a516f79a31c0450b38b4f38abf0c6079c617beefe9ee836f3121df3e4294d4ab"
SO_SHA256="885f160587dc8ac93c72577935ab8b32914211ff3fe098a824f209c897d87a8f"
DEST="app/src/main/jniLibs/arm64-v8a/libQnnHtpPrepare.so"

sha_of() { sha256sum "$1" | cut -d' ' -f1; }

if [ -f "$DEST" ]; then
  if [ "$(sha_of "$DEST")" = "$SO_SHA256" ]; then
    echo "libQnnHtpPrepare.so is already in place and matches its hash"
    exit 0
  fi
  echo "libQnnHtpPrepare.so is present but does not match its hash; replacing it"
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$(dirname "$DEST")"

echo "Downloading $ASSET_URL"
curl -fsSL --retry 5 --retry-all-errors --retry-delay 3 -o "$TMP/prepare.gz" "$ASSET_URL"

GOT="$(sha_of "$TMP/prepare.gz")"
if [ "$GOT" != "$ASSET_SHA256" ]; then
  echo "ERROR: the downloaded archive is $GOT, expected $ASSET_SHA256" >&2
  exit 1
fi

gunzip -c "$TMP/prepare.gz" > "$TMP/libQnnHtpPrepare.so"
GOT="$(sha_of "$TMP/libQnnHtpPrepare.so")"
if [ "$GOT" != "$SO_SHA256" ]; then
  echo "ERROR: the unpacked library is $GOT, expected $SO_SHA256" >&2
  exit 1
fi

mv "$TMP/libQnnHtpPrepare.so" "$DEST"
echo "Placed $(du -h "$DEST" | cut -f1) at $DEST"
