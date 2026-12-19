#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# The Android arm64 renderer, built on Linux with the Android NDK, packed as eye-of-providence-VERSION-android-arm64.zip
# (lib/arm64-v8a/: the renderer and the shared libraries it loads; java/: SDL's Java side) with its .sha256.
#   tools/build-android.sh DAWN_DIR [BUILD_DIR] [OUT_DIR]
# DAWN_DIR: the patched Dawn built for Android (the Dawn fork's release recipe, NDK r29; the same patched source the
# Linux bootstrap builds): an install tree with lib/libwebgpu_dawn.a, include/ and lib/cmake/Dawn.
# The releases carry it as dawn-nimbus2-android-aarch64.zip.
# From the source root, after `python3 -IB tools/bootstrap.py` (BUILD.md). Needs curl, tar, unzip, zip, cmake, ninja
# and meson. ANDROID_NDK: an NDK r29 folder (default: the pinned r29 release, downloaded and checked into third_party/).
# EOP_JOBS: how many build jobs (default 2). Writes only in third_party/, BUILD_DIR and OUT_DIR.
set -eu
SRC=$(CDPATH= cd -P -- "$(dirname "$0")/.." && pwd -P)
fail() { echo "ANDROID BUILD FAIL: $*" >&2; exit 1; }
[ -n "${1:-}" ] && [ -f "$1/lib/libwebgpu_dawn.a" ] && [ -d "$1/lib/cmake/Dawn" ] || fail "give the Android Dawn install tree (lib/libwebgpu_dawn.a, lib/cmake/Dawn)"
DAWN=$(CDPATH= cd -P -- "$1" && pwd -P)
BUILD=${2:-$SRC/build-android}
OUT=${3:-$SRC/dist}
TP="$SRC/third_party"
API=30
mkdir -p "$TP/downloads"

# fetch NAME URL SHA256 DIR: a pinned archive, checked, unpacked once into DIR
fetch() {
  f="$TP/downloads/$1"
  [ -f "$f" ] || curl -sSLf -o "$f.part" "$2" && { [ ! -f "$f.part" ] || mv "$f.part" "$f"; }
  echo "$3  $f" | sha256sum -c - >/dev/null || { rm -f "$f"; fail "$1 does not match its pinned SHA-256"; }
  if [ ! -d "$4" ]; then
    t="$4.unpack"; rm -rf "$t"; mkdir -p "$t"
    case "$f" in *.zip) unzip -q "$f" -d "$t" ;; *) tar xf "$f" -C "$t" ;; esac
    mv "$t"/* "$4"; rmdir "$t"
  fi
}

# The NDK: r29 (29.0.14206865)
if [ -z "${ANDROID_NDK:-}" ]; then
  ANDROID_NDK="$TP/android-ndk-r29"
  fetch android-ndk-r29-linux.zip https://dl.google.com/android/repository/android-ndk-r29-linux.zip \
    4abbbcdc842f3d4879206e9695d52709603e52dd68d3c1fff04b3b5e7a308ecf "$ANDROID_NDK"
fi
grep -q '^Pkg.Revision = 29\.' "$ANDROID_NDK/source.properties" 2>/dev/null || fail "$ANDROID_NDK is not an NDK r29"
LLVM="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64"
SYSROOT_LIB="$LLVM/sysroot/usr/lib/aarch64-linux-android"

# The renderer's dependencies that the NDK does not provide (zlib it does), the versions and hashes
# renderer/base/graphics/aurora/extern/CMakeLists.txt pins
fetch libpng-1.6.58.tar.gz https://github.com/pnggroup/libpng/archive/refs/tags/v1.6.58.tar.gz \
  a9d4df463d36a6e5f9c29bd6f4967312d17e996c1854f3511f833924eb1993cf "$TP/renderer/libpng-1.6.58"
fetch freetype-2.14.3.tar.gz https://download.savannah.gnu.org/releases/freetype/freetype-2.14.3.tar.gz \
  e61b31ab26358b946e767ed7eb7f4bb2e507da1cfefeb7a8861ace7fd5c899a1 "$TP/renderer/freetype-2.14.3"
fetch zstd-1.5.7.tar.gz https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz \
  eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3 "$TP/renderer/zstd-1.5.7"

# dav1d for Android, from the source the bootstrap pinned (dependencies.lock.json)
if [ ! -f "$TP/dav1d-android-aarch64/lib/libdav1d.a" ]; then
  set -- $(python3 -I -c "import json,sys; i=[x for x in json.load(open(sys.argv[1]))['inputs'] if x['name']=='dav1d'][0]; print(i['url'], i['sha256'])" "$SRC/dependencies.lock.json")
  fetch dav1d-1.5.1.tar.xz "$1" "$2" "$TP/src/dav1d-android"
  CROSS="$TP/src/dav1d-android.cross"
  cat > "$CROSS" <<EOF
[binaries]
c = '$LLVM/bin/aarch64-linux-android$API-clang'
cpp = '$LLVM/bin/aarch64-linux-android$API-clang++'
ar = '$LLVM/bin/llvm-ar'
strip = '$LLVM/bin/llvm-strip'
[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF
  meson setup "$BUILD/dav1d" "$TP/src/dav1d-android" --cross-file "$CROSS" --buildtype=release --default-library=static \
    --libdir=lib --prefix="$TP/dav1d-android-aarch64" --wrap-mode=nodownload -Denable_tools=false -Denable_tests=false
  ninja -C "$BUILD/dav1d" -j "${EOP_JOBS:-2}" install
fi

# pkg-config off: every dependency comes from the NDK or third_party/, never from this machine
PKG_CONFIG_LIBDIR=/nonexistent PKG_CONFIG_PATH= cmake -S "$SRC" -B "$BUILD" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-$API -DANDROID_STL=c++_shared -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF \
  -DAURORA_SDL3_LINKAGE=shared -DAURORA_DAWN_PROVIDER=package -DFETCHCONTENT_SOURCE_DIR_DAWN_PREBUILT="$DAWN"
PKG_CONFIG_LIBDIR=/nonexistent PKG_CONFIG_PATH= cmake --build "$BUILD" --parallel "${EOP_JOBS:-2}" --target sagas_live_graphics
VERSION=$(sed -n 's/^project(EyeOfProvidence VERSION \([0-9.]*\) .*/\1/p' "$SRC/CMakeLists.txt")
[ -n "$VERSION" ] || fail "no version in CMakeLists.txt"

# The package: the renderer, every shared library it loads that is not part of Android, and SDL's Java side
NAME="eye-of-providence-$VERSION-android-arm64"
STAGE=$(mktemp -d "${TMPDIR:-/tmp}/eop-android.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT
TREE="$STAGE/$NAME"
LIBS="$TREE/lib/arm64-v8a"
mkdir -p "$LIBS" "$TREE/java" "$TREE/licenses"
LIB=$(find "$BUILD" -name libsagas_live_graphics.so | head -1)
SDL=$(find "$BUILD" -name libSDL3.so | head -1)
[ -f "$LIB" ] && [ -f "$SDL" ] || fail "the build has no libsagas_live_graphics.so or libSDL3.so"
for f in "$LIB" "$SDL" "$SYSROOT_LIB/libc++_shared.so"; do "$LLVM/bin/llvm-strip" --strip-unneeded -o "$LIBS/$(basename "$f")" "$f"; done
# every needed library is either in the package or part of Android: one of the NDK's system libraries for API $API
for f in "$LIBS"/*.so; do
  "$LLVM/bin/llvm-readelf" -d "$f" | sed -n 's/.*(NEEDED) *Shared library: \[\(.*\)\]$/\1/p' | while read -r so; do
    [ -f "$LIBS/$so" ] || [ -f "$SYSROOT_LIB/$API/$so" ] || fail "$(basename "$f") needs $so, which is neither in the package nor part of Android"
  done
done
SDLJ="$TP/renderer/SDL3-3.4.10/android-project/app/src/main/java"
[ -f "$SDLJ/org/libsdl/app/SDLActivity.java" ] || fail "no SDL3 Java sources in $SDLJ"
cp -R "$SDLJ/org" "$TREE/java/"
cp "$SRC/LICENSE" "$TREE/LICENSE.txt"
cp "$DAWN/LICENSE" "$TREE/licenses/Dawn-LICENSE.txt"
cp "$TP/renderer/SDL3-3.4.10/LICENSE.txt" "$TREE/licenses/SDL3-LICENSE.txt"
[ -f "$TP/src/dav1d-android/COPYING" ] && cp "$TP/src/dav1d-android/COPYING" "$TREE/licenses/dav1d-COPYING.txt"
cat > "$TREE/README.txt" <<EOF
Eye of Providence $VERSION for Android (arm64-v8a, Android 11 / API $API or later)

lib/arm64-v8a/$(basename "$LIB") is the renderer a port's host loads (the same entry points as the Linux
libsagas_live_graphics.so). Put the three libraries of lib/arm64-v8a/ in the app's native libraries: SDL3 (window,
input, sound) and the NDK's C++ runtime (libc++_shared.so; the host must use the same one, ANDROID_STL=c++_shared).
java/ holds SDL's Java side for this libSDL3.so (SDL 3.4.10): compile it into the app; its SDLActivity starts the host.
Vulkan is used; a GPU driver with Vulkan 1.1 or later is required. Licences: LICENSE.txt (GPL-3.0-only) and licenses/.
EOF
# nothing of the building machine in the package
for leak in "$SRC" "$BUILD" "$ANDROID_NDK" "$DAWN" "$HOME"; do
  if grep -rlF -- "$leak" "$TREE" >/dev/null; then fail "$(grep -rlF -- "$leak" "$TREE" | head -1) names $leak"; fi
done
mkdir -p "$OUT"
OUT=$(CDPATH= cd -P -- "$OUT" && pwd -P)
rm -f "$OUT/$NAME.zip"
(cd "$STAGE" && zip -qrX "$OUT/$NAME.zip" "$NAME")
(cd "$OUT" && sha256sum "$NAME.zip" > "$NAME.zip.sha256")
echo "PACKAGE OK: $OUT/$NAME.zip"
cat "$OUT/$NAME.zip.sha256"
