#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# The Windows x64 renderer, cross-built on Linux with LLVM-MinGW, packed as eye-of-providence-VERSION-windows-x86_64.zip
# (bin/: libsagas_live_graphics.dll and the DLLs it loads) with its .sha256.
#   tools/build-windows.sh DAWN_DIR [BUILD_DIR] [OUT_DIR]
# DAWN_DIR: the patched Dawn built for Windows (MSVC, the Dawn fork's release recipe; the same patched source the
# Linux bootstrap builds): an install tree with bin/webgpu_dawn.dll, lib/webgpu_dawn.lib, include/ and lib/cmake/Dawn.
# The releases carry it as dawn-nimbus2-windows-amd64.zip.
# From the source root, after `python3 -IB tools/bootstrap.py` (BUILD.md). Needs curl, tar, unzip, cmake, ninja, meson
# and nasm. LLVM_MINGW: an LLVM-MinGW folder (default: the pinned release, downloaded and checked into third_party/).
# EOP_JOBS: how many build jobs (default 2). Writes only in third_party/, BUILD_DIR and OUT_DIR.
set -eu
SRC=$(CDPATH= cd -P -- "$(dirname "$0")/.." && pwd -P)
fail() { echo "WINDOWS BUILD FAIL: $*" >&2; exit 1; }
[ -n "${1:-}" ] && [ -f "$1/bin/webgpu_dawn.dll" ] && [ -d "$1/lib/cmake/Dawn" ] || fail "give the Windows Dawn install tree (bin/webgpu_dawn.dll, lib/cmake/Dawn)"
DAWN=$(CDPATH= cd -P -- "$1" && pwd -P)
BUILD=${2:-$SRC/build-windows}
OUT=${3:-$SRC/dist}
TP="$SRC/third_party"
mkdir -p "$TP/downloads"

# fetch NAME URL SHA256 DIR: a pinned source archive, checked, unpacked once into DIR
fetch() {
  f="$TP/downloads/$1"
  [ -f "$f" ] || curl -sSLf -o "$f.part" "$2" && { [ ! -f "$f.part" ] || mv "$f.part" "$f"; }
  echo "$3  $f" | sha256sum -c - >/dev/null || { rm -f "$f"; fail "$1 does not match its pinned SHA-256"; }
  if [ ! -d "$4" ]; then
    t="$4.unpack"; rm -rf "$t"; mkdir -p "$t"; tar xf "$f" -C "$t"; mv "$t"/* "$4"; rmdir "$t"
  fi
}

# The compiler: LLVM-MinGW 20261215 (UCRT)
if [ -z "${LLVM_MINGW:-}" ]; then
  LLVM_MINGW="$TP/llvm-mingw-20261215-ucrt-ubuntu-22.04-x86_64"
  fetch llvm-mingw-20261215-ucrt-ubuntu-22.04-x86_64.tar.xz \
    https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/llvm-mingw-20261215-ucrt-ubuntu-22.04-x86_64.tar.xz \
    7f4e94c4c3a22644d55d161c15c3c0cb4aae2373a83af87e460bb8c0af7058be "$LLVM_MINGW"
fi
[ -x "$LLVM_MINGW/bin/x86_64-w64-mingw32-clang++" ] || fail "no x86_64-w64-mingw32-clang++ in $LLVM_MINGW"
export LLVM_MINGW

# The renderer's Windows-only dependencies (on Linux the system provides them), the versions and hashes
# renderer/base/graphics/aurora/extern/CMakeLists.txt pins
fetch zlib-ng-2.3.3.tar.gz https://github.com/zlib-ng/zlib-ng/archive/refs/tags/2.3.3.tar.gz \
  f9c65aa9c852eb8255b636fd9f07ce1c406f061ec19a2e7d508b318ca0c907d1 "$TP/renderer/zlib-ng-2.3.3"
fetch libpng-1.6.58.tar.gz https://github.com/pnggroup/libpng/archive/refs/tags/v1.6.58.tar.gz \
  a9d4df463d36a6e5f9c29bd6f4967312d17e996c1854f3511f833924eb1993cf "$TP/renderer/libpng-1.6.58"
fetch freetype-2.14.3.tar.gz https://download.savannah.gnu.org/releases/freetype/freetype-2.14.3.tar.gz \
  e61b31ab26358b946e767ed7eb7f4bb2e507da1cfefeb7a8861ace7fd5c899a1 "$TP/renderer/freetype-2.14.3"
fetch zstd-1.5.7.tar.gz https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz \
  eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3 "$TP/renderer/zstd-1.5.7"

# dav1d for Windows, from the source the bootstrap pinned (dependencies.lock.json)
if [ ! -f "$TP/dav1d-windows-x86_64/lib/libdav1d.a" ]; then
  set -- $(python3 -I -c "import json,sys; i=[x for x in json.load(open(sys.argv[1]))['inputs'] if x['name']=='dav1d'][0]; print(i['url'], i['sha256'])" "$SRC/dependencies.lock.json")
  fetch dav1d-1.5.1.tar.xz "$1" "$2" "$TP/src/dav1d-windows"
  CROSS="$BUILD-dav1d.cross"
  mkdir -p "$(dirname "$CROSS")"
  cat > "$CROSS" <<EOF
[binaries]
c = '$LLVM_MINGW/bin/x86_64-w64-mingw32-clang'
cpp = '$LLVM_MINGW/bin/x86_64-w64-mingw32-clang++'
ar = '$LLVM_MINGW/bin/x86_64-w64-mingw32-ar'
strip = '$LLVM_MINGW/bin/x86_64-w64-mingw32-strip'
windres = '$LLVM_MINGW/bin/x86_64-w64-mingw32-windres'
nasm = '$(command -v nasm || echo nasm)'
[host_machine]
system = 'windows'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
EOF
  meson setup "$BUILD-dav1d" "$TP/src/dav1d-windows" --cross-file "$CROSS" --buildtype=release --default-library=static \
    --libdir=lib --prefix="$TP/dav1d-windows-x86_64" --wrap-mode=nodownload -Denable_tools=false -Denable_tests=false
  ninja -C "$BUILD-dav1d" -j "${EOP_JOBS:-2}" install
fi

cmake -S "$SRC" -B "$BUILD" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$SRC/platform/windows/llvm-mingw-x86_64.cmake" \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DAURORA_DAWN_PROVIDER=package -DFETCHCONTENT_SOURCE_DIR_DAWN_PREBUILT="$DAWN"
cmake --build "$BUILD" --parallel "${EOP_JOBS:-2}" --target sagas_live_graphics
VERSION=$(sed -n 's/^project(EyeOfProvidence VERSION \([0-9.]*\) .*/\1/p' "$SRC/CMakeLists.txt")
[ -n "$VERSION" ] || fail "no version in CMakeLists.txt"

# The package: the renderer and every DLL it loads that is not part of Windows
NAME="eye-of-providence-$VERSION-windows-x86_64"
STAGE=$(mktemp -d "${TMPDIR:-/tmp}/eop-windows.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT
TREE="$STAGE/$NAME"
mkdir -p "$TREE/bin" "$TREE/licenses"
LIB=$(find "$BUILD" -name libsagas_live_graphics.dll | head -1)
SDL=$(find "$BUILD" -name SDL3.dll | head -1)
[ -f "$LIB" ] && [ -f "$SDL" ] || fail "the build has no libsagas_live_graphics.dll or SDL3.dll"
"$LLVM_MINGW/bin/x86_64-w64-mingw32-strip" -o "$TREE/bin/libsagas_live_graphics.dll" "$LIB"
cp "$SDL" "$TREE/bin/"
for d in libc++.dll libunwind.dll libwinpthread-1.dll; do cp "$LLVM_MINGW/x86_64-w64-mingw32/bin/$d" "$TREE/bin/"; done
for d in webgpu_dawn.dll dxcompiler.dll dxil.dll; do cp "$DAWN/bin/$d" "$TREE/bin/"; done
# every import is either in the package or a Windows system DLL
for f in "$TREE"/bin/*.dll; do
  "$LLVM_MINGW/bin/llvm-readobj" --coff-imports "$f" | sed -n 's/^ *Name: \(.*\.dll\)$/\1/Ip' | sort -u | while read -r dll; do
    [ -f "$TREE/bin/$dll" ] && continue
    case "$(echo "$dll" | tr A-Z a-z)" in
      kernel32.dll|user32.dll|gdi32.dll|shell32.dll|ole32.dll|oleaut32.dll|advapi32.dll|imm32.dll|setupapi.dll|version.dll|\
      winmm.dll|dxgi.dll|d3d11.dll|d3d12.dll|ntdll.dll|bcrypt.dll|ws2_32.dll|cfgmgr32.dll|hid.dll|dwmapi.dll|uxtheme.dll|\
      api-ms-win-*|msvcp140*.dll|vcruntime140*.dll|ucrtbase.dll|dbghelp.dll|crypt32.dll|winhttp.dll|shlwapi.dll|\
      opengl32.dll|vulkan-1.dll|d3dcompiler_47.dll|propsys.dll|mf*.dll|comctl32.dll|rpcrt4.dll|powrprof.dll|wbemuuid.dll) ;;
      *) fail "$(basename "$f") needs $dll, which is neither in the package nor part of Windows" ;;
    esac
  done
done
cp "$SRC/LICENSE" "$TREE/LICENSE.txt"
cp "$DAWN/LICENSE" "$TREE/licenses/Dawn-LICENSE.txt"
for l in "$TP/renderer/SDL3-3.4.10/LICENSE.txt" "$LLVM_MINGW/LICENSE.TXT"; do
  [ -f "$l" ] && cp "$l" "$TREE/licenses/$(basename "$(dirname "$l")")-$(basename "$l")"
done
cat > "$TREE/README.txt" <<EOF
Eye of Providence $VERSION for Windows x64

bin\\libsagas_live_graphics.dll is the renderer a port's host loads (the same entry points as the Linux
libsagas_live_graphics.so). Keep the other DLLs of bin\\ beside it: SDL3 (window and input), Dawn with the DirectX
shader compiler (WebGPU on Vulkan), and the LLVM-MinGW C++ runtime. Vulkan is used; a GPU driver with Vulkan 1.1 or
later is required. Licences: LICENSE.txt (GPL-3.0-only) and licenses\\.
EOF
mkdir -p "$OUT"
OUT=$(CDPATH= cd -P -- "$OUT" && pwd -P)
rm -f "$OUT/$NAME.zip"
(cd "$STAGE" && zip -qrX "$OUT/$NAME.zip" "$NAME")
(cd "$OUT" && sha256sum "$NAME.zip" > "$NAME.zip.sha256")
echo "PACKAGE OK: $OUT/$NAME.zip"
cat "$OUT/$NAME.zip.sha256"
