#!/bin/bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../../.." && pwd)/tools/agent/localbuild/env.sh"
export PATH="$LBIN:$PATH"

W="$HOME/redfin-build/work/sapd"
REPO="$W/OneiOS-sapd"
OUT="$W/out"
STAGE="${STAGE:-${PF:-$HOME/redfin-build}/builds/sapd}"
SRC_DIR="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$OUT/unicorn/ios-bin" "$OUT/ios" "$STAGE"

echo "=== 1. Build libmescal.dylib ==="
ios-cc -O2 -Wall -Wextra -dynamiclib -fobjc-arc \
    -framework Foundation -framework Security -lz \
    "$SRC_DIR/libmescal.m" \
    -o "$OUT/ios/libmescal.dylib"
codesign -f -s - "$OUT/ios/libmescal.dylib"
cp "$OUT/ios/libmescal.dylib" "$STAGE/libmescal.dylib"
echo "Built & signed: $STAGE/libmescal.dylib"

echo "=== 2. Fetch & patch Unicorn 2.1.4 for arm64-apple-ios16.0 (-DUNICORN_ARCH=x86) ==="
TAR="$OUT/unicorn-2.1.4.tar.gz"
if [ ! -f "$TAR" ]; then
    curl -fsSLo "$TAR" "https://github.com/unicorn-engine/unicorn/archive/refs/tags/2.1.4.tar.gz"
fi
echo "ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4  $TAR" | sha256sum -c -

USRC="$OUT/unicorn-src/unicorn-2.1.4"
UBLD="$OUT/unicorn/ios-build"
ULIB="$UBLD/libunicorn.a"

cat > "$OUT/unicorn/ios-bin/cc" <<EOF
#!/bin/sh
exec "$LBIN/ios-clang" -target arm64-apple-ios16.0 -isysroot "$IOS_SDK" -Qunused-arguments "\$@"
EOF
cat > "$OUT/unicorn/ios-bin/cxx" <<EOF
#!/bin/sh
exec "$LBIN/ios-clang++" -target arm64-apple-ios16.0 -isysroot "$IOS_SDK" -Qunused-arguments "\$@"
EOF
chmod +x "$OUT/unicorn/ios-bin/cc" "$OUT/unicorn/ios-bin/cxx"

if [ ! -f "$ULIB" ]; then
    rm -rf "$OUT/unicorn-src" "$UBLD"
    mkdir -p "$OUT/unicorn-src"
    tar -xzf "$TAR" -C "$OUT/unicorn-src"
    patch -d "$USRC" -p1 < "$REPO/tools/sapd/patches/unicorn-ios.patch"

    AR_BIN=$(which llvm-ar || which ar)
    RANLIB_BIN=$(which llvm-ranlib || which ranlib)
    cmake -S "$USRC" -B "$UBLD" -G Ninja \
        -DCMAKE_AR="$AR_BIN" \
        -DCMAKE_RANLIB="$RANLIB_BIN" \
        -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_SHARED_LIBS=OFF \
        -DUNICORN_ARCH=x86 \
        -DUNICORN_BUILD_TESTS=OFF \
        -DUNICORN_INSTALL=OFF \
        -DCMAKE_SYSTEM_NAME=Darwin \
        -DCMAKE_SYSTEM_PROCESSOR=arm64 \
        -DCMAKE_OSX_ARCHITECTURES=arm64 \
        -DCMAKE_OSX_SYSROOT="$IOS_SDK" \
        -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0 \
        -DCMAKE_C_COMPILER="$OUT/unicorn/ios-bin/cc" \
        -DCMAKE_CXX_COMPILER="$OUT/unicorn/ios-bin/cxx"
    cmake --build "$UBLD" --parallel "$JOBS"
fi
ls -lh "$ULIB"

echo "=== 3. Cross-compile sapd-ios (aarch64-apple-ios) ==="
export CC_aarch64_apple_ios="$OUT/unicorn/ios-bin/cc"
export CARGO_TARGET_AARCH64_APPLE_IOS_LINKER="$OUT/unicorn/ios-bin/cc"
export SAPD_UNICORN_LIB="$ULIB"
export SDKROOT="$IOS_SDK"
export IPHONEOS_DEPLOYMENT_TARGET=16.0

cd "$REPO/tools/sapd"
cargo build --release --target aarch64-apple-ios --target-dir "$OUT/cargo-ios" -j "$JOBS"
cp "$OUT/cargo-ios/aarch64-apple-ios/release/sapd" "$OUT/ios/sapd-ios"
codesign -f -s - --entitlements "$REPO/tools/sapd/sapd-ent.plist" "$OUT/ios/sapd-ios"
cp "$OUT/ios/sapd-ios" "$STAGE/sapd-ios"
ls -lh "$STAGE/sapd-ios" "$STAGE/libmescal.dylib"
echo "=== ALL IOS ARTIFACTS BUILT & SIGNED OK ==="
