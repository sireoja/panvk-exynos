#!/bin/sh
# Build the driver from the current ./mesa tree and package it for adrenotools.
# Usage: scripts/build.sh <tag> <description>
set -eu
TAG="$1"; DESC="$2"; ROOT="$PWD"
NDK="${ANDROID_NDK_LATEST_HOME:-$ANDROID_NDK_ROOT}"
MESA="$ROOT/mesa" MESA_GIT_SHA1_OVERRIDE="exynos$TAG" \
  "$ROOT/upstream/scripts/build-android.sh" --profile g57-v9-jm --api 29 --ndk "$NDK"

PKG="$ROOT/out/pkg-$TAG"; mkdir -p "$PKG"
cp "$ROOT/upstream/dist/android-g57-v9-jm/libvulkan_panfrost.so" "$PKG/"
python3 - "$PKG/meta.json" "$TAG" "$DESC" <<'PY'
import json, sys
path, tag, desc = sys.argv[1:]
json.dump({"schemaVersion": 1, "name": f"PanVK-27-exynos-{tag}", "description": desc,
           "author": "panvk-kbase-android + Exynos 990 patches", "packageVersion": f"27.0.0-{tag}",
           "vendor": "Mesa", "driverVersion": f"Mesa 27.0.0-devel (exynos{tag})",
           "minApi": 29, "libraryName": "libvulkan_panfrost.so"}, open(path, "w"), indent=2)
PY
(cd "$PKG" && sha256sum libvulkan_panfrost.so meta.json > SHA256SUMS.txt &&
  zip -q -9 "$ROOT/out/PanVK-27-exynos-$TAG.zip" libvulkan_panfrost.so meta.json SHA256SUMS.txt)
