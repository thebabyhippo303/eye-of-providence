#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# The ready-to-run Linux trial: the renderer and its examples built (Release), installed into a folder of their own,
# checked to be relocatable, and packed as eye-of-providence-VERSION-linux-ARCH.tar.gz with its .sha256.
#   tools/package-linux.sh [BUILD_DIR] [OUT_DIR]          build, install (Runtime and Development only), check, pack
#   tools/package-linux.sh --installed PREFIX [OUT_DIR]   an installed tree as it is: checked and packed
# From the source root, after `python3 -IB tools/bootstrap.py` (BUILD.md). Any CMake generator. EOP_JOBS: how many
# build jobs (default 2). Writes only in BUILD_DIR, OUT_DIR and a temporary folder of its own.
set -eu
EOP_PORTABLE_SYSROOT_VALUE="${EOP_PORTABLE_SYSROOT:-}"
EOP_PORTABLE_NOTICE_VALUE="${EOP_PORTABLE_NOTICE:-}"
SRC=$(CDPATH= cd -P -- "$(dirname "$0")/.." && pwd -P)
fail() { echo "PACKAGE FAIL: $*" >&2; exit 1; }
# the ELF files of a tree, one per line, by their names under bin/ and lib/ (a path may hold spaces)
elves() { for d in bin lib; do [ -d "$1/$d" ] && ls "$1/$d" | while IFS= read -r n; do [ -f "$1/$d/$n" ] && file -b "$1/$d/$n" | grep -q ELF && printf '%s\n' "$d/$n"; done; done; return 0; }
needs_renderer() { readelf -d "$1" | grep -q 'NEEDED.*\[libsagas_live_graphics\.so'; }

STAGE=$(mktemp -d "${TMPDIR:-/tmp}/eop-package.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT
# ldd reports physical paths for the moved clients. Resolve a symlinked
# scratch directory before comparing the loader's result with our stage.
STAGE=$(CDPATH= cd -P -- "$STAGE" && pwd -P)
if [ "${1:-}" = "--installed" ]; then
  [ -d "${2:-}" ] || fail "--installed takes the installed tree's folder"
  # Copy contents, never the prefix symlink. Adding trial files must not
  # change a host installation when the prefix is a link such as current.
  FROM=$(CDPATH= cd -P -- "$2" && pwd -P)
  OUT=${3:-$SRC/dist}
  VERSION=$(sed -n 's/^set(PACKAGE_VERSION "\(.*\)")$/\1/p' "$FROM/lib/cmake/EyeOfProvidence/EyeOfProvidenceConfigVersion.cmake" 2>/dev/null || true)
  [ -n "$VERSION" ] || fail "no lib/cmake/EyeOfProvidence/EyeOfProvidenceConfigVersion.cmake in $FROM"
  NAME="eye-of-providence-$VERSION-linux-$(uname -m)"
  TREE="$STAGE/$NAME"
  mkdir "$TREE"
  cp -a "$FROM/." "$TREE/"
  rm -f "$TREE/run-trial.sh" "$TREE/REQUIREMENTS.txt"
  BUILT_AT="$FROM"
else
  BUILD=${1:-$SRC/build-package}
  OUT=${2:-$SRC/dist}
  set -- -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
  if [ -n "$EOP_PORTABLE_SYSROOT_VALUE" ]; then
    set -- "$@" "-DEOP_PORTABLE_SYSROOT=$EOP_PORTABLE_SYSROOT_VALUE"
  fi
  if [ -n "$EOP_PORTABLE_NOTICE_VALUE" ]; then
    set -- "$@" "-DEOP_PORTABLE_NOTICE=$EOP_PORTABLE_NOTICE_VALUE"
  fi
  cmake -S "$SRC" -B "$BUILD" "$@"
  BUILD=$(cd "$BUILD" && pwd)
  [ -f "$BUILD/eop-package.txt" ] || fail "no $BUILD/eop-package.txt: is cmake/Install.cmake included by the root CMakeLists.txt?"
  VERSION=$(sed -n 's/^version=//p' "$BUILD/eop-package.txt")
  targets=$(sed -n 's/^targets=//p' "$BUILD/eop-package.txt")
  for t in eop_scene eop_replay eop_scene_psp eop_scene_gba eop_scene_gc eop_cache; do
    case " $targets " in *" $t "*) ;; *) fail "missing required target $t" ;; esac
  done
  cmake --build "$BUILD" --parallel "${EOP_JOBS:-2}" --target $targets
  NAME="eye-of-providence-$VERSION-linux-$(uname -m)"
  TREE="$STAGE/$NAME"
  for component in Runtime Development; do   # (only the package's own: no dependency's install rules)
    cmake --install "$BUILD" --prefix "$TREE" --strip --component "$component"
  done
  BUILT_AT="$BUILD"
fi
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

cat > "$TREE/run-trial.sh" <<'TRIAL'
#!/bin/sh
# One command, a first picture: the bundled original scene drawn on this machine's GPU (Vulkan), written to eye.png
# (or the file named), with the digest of its pixels.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
"$HERE/bin/eop_replay" ps2 "$HERE/share/eye-of-providence/eye.ngsf" "${1:-eye.png}"
TRIAL
chmod 755 "$TREE/run-trial.sh"

# Only add the four-scene viewer when all the producers are installed.
if [ -x "$TREE/bin/eop_scene" ] && [ -x "$TREE/bin/eop_scene_psp" ] &&
   [ -x "$TREE/bin/eop_scene_gba" ] && [ -x "$TREE/bin/eop_scene_gc" ]; then
  install -m 755 "$SRC/tools/gallery/render-gallery.sh" "$TREE/render-gallery.sh"
  install -m 644 "$SRC/tools/gallery/gallery.html" "$TREE/share/eye-of-providence/gallery.html"
  install -m 644 "$SRC/tools/gallery/README.md.in" "$TREE/README.md"
fi

# 1. nothing of the build machine in the tree: no path of the source, the build or a home folder
for path in "$SRC" "$BUILT_AT" "$HOME"; do
  hit=$(grep -rlF -- "$path" "$TREE" || true)
  [ -z "$hit" ] || fail "the tree names $path: $hit"
done
hit=$(grep -rlE -- '/home/[A-Za-z0-9._-]+/' "$TREE" || true)   # (a home folder of whoever built it)
[ -z "$hit" ] || fail "the tree names a home folder: $hit ($(grep -rhoE -- '/home/[A-Za-z0-9._-]+/[^"]{0,40}' "$TREE" | sort -u | head -3))"
# 2. every RUNPATH is relative to the object itself
for f in $(elves "$TREE"); do
  rp=$(readelf -d "$TREE/$f" | sed -n 's/.*(\(RUN\)\{0,1\}PATH).*\[\(.*\)\]/\2/p')
  case "$rp" in ""|'$ORIGIN'|'$ORIGIN/'*) ;; *) fail "$f has RUNPATH $rp" ;; esac
done
# 3. what it needs from the system, and the newest glibc it calls: REQUIREMENTS.txt
elves "$TREE" | grep -q '^lib/libsagas_live_graphics\.so$' || fail "no lib/libsagas_live_graphics.so in the tree"
[ ! -f "$TREE/bin/eop_replay" ] || needs_renderer "$TREE/bin/eop_replay" || fail "bin/eop_replay does not link the renderer"
# An outside developer needs both the runtime and the complete producer SDK.
[ -s "$TREE/share/eye-of-providence/HOSTS.md" ] || fail "missing host guide"
for header in eop.h raster_frame.h portable_frame.h agb_frame.h gx_frame.h gx_copy.h gx_api.h gx_session.h session.h psp_producer.h gba_producer.h ps2_producer.h; do
  [ -s "$TREE/include/providence/$header" ] || fail "missing public header $header"
done
for host in gx_session_host gba_producer_host psp_producer_host ps2_producer_host gx_fifo_host; do
  exe="$TREE/bin/eop_$host"
  example="$TREE/share/eye-of-providence/examples/$host.c"
  if [ "$host" = gx_fifo_host ] && [ ! -e "$exe" ] && [ ! -e "$example" ]; then continue; fi
  [ -x "$exe" ] && needs_renderer "$exe" || fail "missing or unlinked $host"
  [ -s "$example" ] || fail "missing source for $host"
done

{
  echo "Eye of Providence $VERSION, Linux $(uname -m): runtime requirements for the library and examples."
  echo "A Vulkan driver (the library loads libvulkan.so.1 when it opens a device) and these shared libraries:"
  for f in $(elves "$TREE"); do readelf -d "$TREE/$f" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/  \1/p'; done | sort -u | grep -v sagas_live_graphics
  echo "Newest glibc symbol version used: $(for f in $(elves "$TREE"); do objdump -T "$TREE/$f"; done 2>/dev/null | grep -o 'GLIBC_[0-9.]*' | sort -V | tail -1)"
  echo
  echo "Minimal images (containers) often lack these. Their packages:"
  for f in $(elves "$TREE"); do readelf -d "$TREE/$f" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'; done | sort -u | while IFS= read -r so; do
    case "$so" in
      libpng16.so.16) echo "  $so: libpng16-16 (Debian, Ubuntu 22.04), libpng16-16t64 (Ubuntu 24.04), libpng (Fedora)" ;;
      libfreetype.so.6) echo "  $so: libfreetype6 (Debian, Ubuntu), freetype (Fedora)" ;;
      libz.so.1) echo "  $so: zlib1g (Debian, Ubuntu), zlib-ng-compat (Fedora)" ;;
      libstdc++.so.6) echo "  $so: libstdc++6 (Debian, Ubuntu), libstdc++ (Fedora)" ;;
    esac
  done
  echo "  libvulkan.so.1 and a driver: libvulkan1 and mesa-vulkan-drivers (Debian, Ubuntu), vulkan-loader and"
  echo "    mesa-vulkan-drivers (Fedora), or the GPU maker's own driver"
} > "$TREE/REQUIREMENTS.txt"
for f in $(elves "$TREE"); do
  missing=$(ldd "$TREE/$f" | grep 'not found' || true)
  [ -z "$missing" ] || fail "$f: $missing"
done
# 4. moved somewhere else (a space in the path too): each program that links the renderer finds it beside itself, and
#    a host builds from find_package alone against the moved tree
MOVED="$STAGE/moved here/$NAME"
mkdir -p "$STAGE/moved here"
cp -a "$TREE" "$MOVED"
for f in $(elves "$MOVED" | grep '^bin/'); do
  needs_renderer "$MOVED/$f" || continue   # (a program that does not draw: eop_scene)
  ldd "$MOVED/$f" | grep sagas_live_graphics | grep -qF "=> $MOVED/" || fail "$f does not find the library beside it once moved"
done
if ls "$MOVED/share/eye-of-providence/examples/" 2>/dev/null | grep -q '\.c'; then
  cmake -S "$MOVED/share/eye-of-providence/examples" -B "$STAGE/host" -DCMAKE_PREFIX_PATH="$MOVED" >"$STAGE/host.log" 2>&1 \
    && cmake --build "$STAGE/host" >>"$STAGE/host.log" 2>&1 || fail "the examples do not build against the moved tree: $(tail -5 "$STAGE/host.log")"
fi

# Normalize modes, timestamps and user IDs for a reproducible, readable archive.
stamp=${SOURCE_DATE_EPOCH:-$(git -C "$SRC" log -1 --format=%ct 2>/dev/null || echo 0)}
tar -C "$STAGE" --sort=name --owner=0 --group=0 --numeric-owner --mode='u+rwX,go+rX,go-w' --mtime="@$stamp" -cf - "$NAME" \
  | gzip -n -9 > "$OUT/$NAME.tar.gz"
(cd "$OUT" && sha256sum "$NAME.tar.gz" > "$NAME.tar.gz.sha256")
echo "PACKAGE OK: $OUT/$NAME.tar.gz $(cut -c1-64 "$OUT/$NAME.tar.gz.sha256")"
