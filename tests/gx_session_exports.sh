#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# The installed package's session interface: every function libsagas_live_graphics exports in the GX and offscreen
# families (sagas_gx_*, nimbus_gx_api, eop_*) is declared by an installed header, every function those headers declare
# in these families is exported, and a C host that takes the address of each one compiles from the installed headers
# alone and links against the installed library. Other families' exports are listed, not failed.
#   tests/gx_session_exports.sh PREFIX [CC]
set -u
P=$(realpath "$1"); CC=${2:-cc}
LIB=$(ls "$P"/lib*/libsagas_live_graphics.so 2>/dev/null | head -1)
[ -f "$LIB" ] || { echo "FAIL: no libsagas_live_graphics.so under $P"; exit 1; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
nm -D --defined-only "$LIB" | awk '$2 == "T" {print $3}' | sort -u > "$T/exported"
grep -E '^(sagas_gx_|nimbus_gx_api$|nimbus_ge_frame_validate$|eop_)' "$T/exported" > "$T/family_exported"
# declarations: names followed by '(' in the installed headers, comments removed
cat "$P"/include/providence/*.h | sed -e 's://.*$::' | perl -0pe 's:/\*.*?\*/::gs' \
  | grep -oE '\b(sagas_gx_[a-z0-9_]+|nimbus_gx_api|nimbus_ge_frame_validate|eop_[a-z0-9_]+)[[:space:]]*\(' | sed -E 's/[[:space:]]*\($//' | sort -u > "$T/declared"
bad=0
for s in $(comm -23 "$T/family_exported" "$T/declared"); do echo "FAIL: $s is exported but no installed header declares it"; bad=1; done
for s in $(comm -13 "$T/family_exported" "$T/declared"); do echo "FAIL: $s is declared but $LIB does not export it"; bad=1; done
# a host from the installed tree: every declared call's address, linked against the library
{ for h in "$P"/include/providence/*.h; do printf '#include <providence/%s>\n' "$(basename "$h")"; done; echo '#include <stdio.h>'
  echo 'int main(void) { void (*volatile calls[])(void) = {'; sed 's/.*/  (void (*)(void))\&&,/' "$T/declared"; echo '  };'
  echo '  printf("%u calls linked\n", (unsigned)(sizeof calls / sizeof calls[0])); return 0; }'; } > "$T/host.c"
if ! $CC -std=c11 -Wall -Wextra -Werror -Wno-cast-function-type -I"$P/include" "$T/host.c" -L"$(dirname "$LIB")" -lsagas_live_graphics \
      -Wl,-rpath,"$(dirname "$LIB")" -o "$T/host" 2> "$T/cc.log"; then echo "FAIL: the address host did not build:"; head -20 "$T/cc.log"; bad=1
else "$T/host" || bad=1; fi
others=$(comm -23 "$T/exported" "$T/family_exported" | sed -E 's/^([a-z]+_[a-z0-9]+)_.*/\1_*/' | sort | uniq -c | tr -s ' ' | tr '\n' ',')
echo "exported $(wc -l < "$T/exported"); GX, producers and offscreen families $(wc -l < "$T/family_exported"); declared $(wc -l < "$T/declared"); other families (not checked): ${others%,}"
[ $bad = 0 ] && echo "EXPORTS PASS" || echo "EXPORTS FAIL"
exit $bad
