#!/usr/bin/env bash
# Stage a locally built Release laplaced + its non-glibc shared libraries for engine.local.Dockerfile.
set -euo pipefail
BIN="${1:-build-release/laplaced}"
OUT="$(dirname "$0")/.local-pack"
rm -rf "$OUT"; mkdir -p "$OUT/lib"
cp "$BIN" "$OUT/laplaced"
ldd "$BIN" | awk '/=> \//{print $3}' \
  | grep -vE '/(libc|libm|libdl|libpthread|librt|libresolv|libnss_[a-z]+)\.so' \
  | xargs -r -I{} cp -L {} "$OUT/lib/"
cp "$(dirname "$0")/engine.local.Dockerfile" "$OUT/Dockerfile"
echo "staged in $OUT; build: docker build -t laplacedb/engine:local $OUT"
