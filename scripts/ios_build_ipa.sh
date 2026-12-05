#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Cross-compile Gran Turismo 6 Native for iOS / iPadOS arm64 (iPhone 17 Pro Max,
# iPad Pro M2+) and package an unsigned / ad-hoc-entitled .ipa ready for self-signing
# (TrollStore, Sideloadly, ESign, Feather, AltStore, or Xcode signing).
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT_DIR="$(cd "$REPO_DIR/.." && pwd)"
GT6_TREE="${GT6_TREE:-$ROOT_DIR/gt6-tree}"
BUILD_DIR="${IOS_BUILD_DIR:-$GT6_TREE/ios-build}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 8)}"
BUNDLE_SHADER_PACK="${IOS_BUNDLE_SHADER_PACK:-0}"

if [[ ! -f "$GT6_TREE/recomp/translate.json" ]]; then
    echo "ERROR: Lifted game tree not found at $GT6_TREE/recomp/translate.json" >&2
    exit 1
fi

echo "==================================================================="
echo "  GT6 Native iOS / iPadOS arm64 Cross-Build (Metal + AOT ARM64)"
echo "  Target   : iPhone 17 Pro Max / iPad Pro M2+ (iOS 17.0+, arm64)"
echo "  GT6_TREE : $GT6_TREE"
echo "  BuildDir : $BUILD_DIR"
echo "==================================================================="

cmake -G Ninja \
    -S "$REPO_DIR" \
    -B "$BUILD_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$REPO_DIR/ios/ios.toolchain.cmake" \
    -DCMAKE_BUILD_TYPE=Release \
    -DGT6_BUILD_PORT=ON \
    -DGT6_TREE="$GT6_TREE" \
    -DGT6_ALLOW_DIRTY_PS3RECOMP=ON

echo "[build] Compiling arm64-apple-ios17.0 GT6Native binary (-j $JOBS)..."
cmake --build "$BUILD_DIR" --target gt6 -- -j "$JOBS"

BIN="$BUILD_DIR/port/gt6.app/gt6"
if [[ ! -f "$BIN" ]]; then
    BIN="$BUILD_DIR/port/gt6"
fi
if [[ ! -f "$BIN" ]]; then
    echo "ERROR: Built binary missing at $BUILD_DIR/port/gt6.app/gt6 or $BUILD_DIR/port/gt6" >&2
    exit 1
fi

echo "[ipa] Assembling Payload/GT6Native.app ..."
STAGE="$BUILD_DIR/ipa_stage"
APP="$STAGE/Payload/GT6Native.app"
rm -rf "$STAGE"
mkdir -p "$APP"

cp "$BIN" "$APP/GT6Native"
chmod +x "$APP/GT6Native"
cp "$REPO_DIR/ios/Info.plist" "$APP/Info.plist"

if [[ "$BUNDLE_SHADER_PACK" == "1" && -f "$GT6_TREE/shader-cache/gt6_msl_pack.bin" ]]; then
    echo "[ipa] Bundling pre-translated gt6_msl_pack.bin into GT6Native.app ..."
    cp "$GT6_TREE/shader-cache/gt6_msl_pack.bin" "$APP/gt6_msl_pack.bin"
fi

# Ad-hoc sign with iOS memory entitlements (required by TrollStore; re-signers like
# Sideloadly / ESign / Feather replace the signature with your signing certificate).
if command -v ldid >/dev/null 2>&1; then
    echo "[ipa] Embedding entitlements with ldid..."
    ldid -S"$REPO_DIR/ios/GT6Native.entitlements" "$APP/GT6Native"
elif command -v codesign >/dev/null 2>&1; then
    echo "[ipa] Ad-hoc signing with codesign + GT6Native.entitlements..."
    codesign --force --sign - --entitlements "$REPO_DIR/ios/GT6Native.entitlements" "$APP"
fi

IPA="$BUILD_DIR/GT6Native.ipa"
rm -f "$IPA"
(cd "$STAGE" && zip -qr -1 "$IPA" Payload)

echo ""
echo "==================================================================="
echo "  iOS BUILD SUCCEEDED!"
echo "  Mach-O : $(file "$APP/GT6Native")"
echo "  IPA    : $IPA ($(du -h "$IPA" | awk '{print $1}'))"
echo ""
echo "  Install GT6Native.ipa with TrollStore / Sideloadly / ESign / Feather,"
echo "  then drop your personal GT6 files into Files -> On My iPhone/iPad -> GT6 Native:"
echo "    - EMAIN.SELF.elf"
echo "    - dev_bdvd/PS3_GAME/USRDIR/GT.VOL  (or loose_vol/ for Mode B)"
echo "    - gt6_msl_pack.bin                 (44 MB, 10k pre-translated shaders)"
echo "==================================================================="
