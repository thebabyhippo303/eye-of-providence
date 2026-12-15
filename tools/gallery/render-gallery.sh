#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Render the supplied frames and four original variations on this machine.
# The results open as local files. No server, installation, or network access.
set -eu
usage() {
    echo 'Usage: ./render-gallery.sh [NEW_DIRECTORY [SCALE]]'
    echo 'Default: ./render-gallery.sh eop-gallery 1'
    echo 'SCALE is an integer from 1 to 8. Use 2 for a larger preview.'
}
case "${1-}" in -h|--help) usage; exit 0 ;; esac
if [ "$#" -gt 2 ]; then usage >&2; exit 2; fi
scale=${2-1}
case "$scale" in [1-8]) ;; *) usage >&2; exit 2 ;; esac
out=${1-eop-gallery}
case "$out" in /*) ;; '') usage >&2; exit 2 ;; *) out="$PWD/$out" ;; esac
root=$(CDPATH='' cd -P "$(dirname "$0")" && pwd)
data="$root/share/eye-of-providence"
for program in eop_scene eop_scene_psp eop_scene_gba eop_scene_gc eop_replay; do
    [ -x "$root/bin/$program" ] || { echo "Missing bin/$program" >&2; exit 1; }
done
for input in gallery.html eye.ngsf prism.ngef eye.nagb observatory.ngxf; do
    [ -r "$data/$input" ] || { echo "Missing $data/$input" >&2; exit 1; }
done
if ! mkdir "$out"; then
    echo 'Choose a new output directory with a writable parent.' >&2
    exit 2
fi
cd "$out"
# Keep full packets beside each picture, ready for another host to read.
scene() {
    console=$1
    original=$2
    name=$3
    edited=$4
    producer=$5
    flag=$6
    ext=${original##*.}
    cp "$data/$original" "$name.$ext"
    "$root/bin/$producer" "$edited.$ext" "$flag"
    original_digest=
    for frame in "$name" "$edited"; do
        result=$("$root/bin/eop_replay" "$console" "$frame.$ext" "$frame.png" "$scale")
        printf '%s\n' "$result"
        printf '%s\n' "$result" >> renders.txt
        # The replay tool ends each result with its digest of the raw pixels.
        digest=${result##* }
        if [ "${#digest}" -ne 16 ] || [ ! -s "$frame.png" ]; then
            echo "Missing picture or pixel digest for $frame" >&2
            exit 1
        fi
        if [ "$frame" = "$name" ]; then
            original_digest=$digest
        elif [ "$digest" = "$original_digest" ]; then
            echo "The edit did not change $name.png" >&2
            exit 1
        fi
    done
}
scene gc  observatory.ngxf observatory eclipse eop_scene_gc  --eclipse
scene ps2 eye.ngsf         eye         amber   eop_scene     --amber
scene psp prism.ngef       prism       solar   eop_scene_psp --solar
scene gba eye.nagb         night       dawn    eop_scene_gba --dawn
cp "$data/gallery.html" index.html
printf '\nOpen %s/index.html in a browser.\n' "$out"
