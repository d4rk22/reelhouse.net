#!/usr/bin/env bash
# Builds AirdateCore/Vendor/LibASS.xcframework: libass (ISC), FreeType (FreeType Licence), HarfBuzz (Old MIT) and
# FriBidi (LGPL-2.1-or-later) plus LibASSShim, as ONE dynamic framework per slice (tvOS, tvOS simulator, macOS).
# Pinned versions + SHA-256. Run from the repo root. Needs Homebrew meson, ninja and pkg-config.
# `build-libass.sh sanitize DIR` and `plain DIR` (for ass-hostile-test.sh) instead build only the macOS libraries and
# shim objects in DIR, from the same sources: with Address and Undefined Behaviour Sanitizer, or as shipped.
# No xcframework.
set -euo pipefail
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer PATH="/opt/homebrew/bin:$PATH"
ROOT="$(pwd)"; SHIM="$ROOT/AirdateCore/Vendor/LibASS/shim"; OUT="$ROOT/AirdateCore/Vendor/LibASS.xcframework"
CACHE="$HOME/Library/Caches/reelhouse-libass"; W="$CACHE"; JOBS="${JOBS:-3}"   # no spaces allowed in the scratch path
ONLY=""; SANFLAGS=""; OURFLAGS=""; ASM=enabled   # ONLY: stop after the macOS objects
case "${1:-}" in
  sanitize|plain) ONLY=1; W="${2:?usage: build-libass.sh $1 DIR}"; ASM="${HOSTILE_ASM:-enabled}" ;;
esac
if [ "${1:-}" = sanitize ]; then
  SANFLAGS="-g -fno-omit-frame-pointer -fsanitize=address,undefined"
  # Our own code stops at its first report; the budget can also be told to fail a chosen allocation.
  OURFLAGS="-fno-sanitize-recover=all -DASS_BUDGET_FAULTS"
fi
mkdir -p "$W"

fetch() { # name url sha256
  local f="$CACHE/dl-$1/$(basename "$2")"; mkdir -p "$CACHE/dl-$1"
  [ -f "$f" ] || curl -fL "$2" -o "$f"
  [ "$(shasum -a 256 "$f" | cut -d' ' -f1)" = "$3" ] || { echo "SHA-256 mismatch for $1" >&2; exit 1; }
  rm -rf "$W/src-$1"; mkdir -p "$W/src-$1"; tar -xf "$f" -C "$W/src-$1" --strip-components 1
}
fetch libass   https://github.com/libass/libass/releases/download/0.17.5/libass-0.17.5.tar.xz 2dca25c0e0c837ddf00b52011b3f82cac1e4ddd3ad018227806b0c2288864acc
fetch freetype https://download.savannah.gnu.org/releases/freetype/freetype-2.15.0.tar.xz 93cd47eb719c325107f2d3cf087d06299e944c3b48a40b55537302304dea1dd5
fetch harfbuzz https://github.com/harfbuzz/harfbuzz/releases/download/15.2.0/harfbuzz-15.2.0.tar.xz e2ec49090744383cdbe7df808c1cedaafba06a97be8dc4211fe546ba585f12cb
fetch fribidi  https://github.com/fribidi/fribidi/releases/download/v1.0.18/fribidi-1.0.18.tar.xz 1de5e8073d035388b71d0b2d452b1da1f8caeea8a7702997b401fe1b6250727f

# Only outline fonts: the old formats and compressed streams are code untrusted fonts would otherwise reach.
# Likewise these options: the Mac resource-fork parser, and features neither libass nor HarfBuzz asks FreeType for.
sed -i '' -E '/^#define (FT_CONFIG_OPTION_(MAC_FONTS|INCREMENTAL|ENVIRONMENT_PROPERTIES|SVG)|TT_CONFIG_OPTION_(COLOR_LAYERS|BDF))$/d' \
  "$W/src-freetype/include/freetype/config/ftoption.h"
cat > "$W/fribidi-budget.h" <<'X'
#ifndef __ASSEMBLER__
#include <stdlib.h>  // with its own malloc FriBidi leaves this out, and needs qsort
void *ass_budget_fribidi_malloc(size_t size);
void ass_budget_fribidi_free(void *ptr);
#endif
X
patch -d "$W/src-libass" -p1 --quiet < "$ROOT/AirdateCore/Vendor/LibASS/patches/libass-budget.patch"
sed -i '' -E '/^(FONT_MODULES \+= (type1|cid|pfr|type42|winfonts|pcf|bdf)|HINTING_MODULES \+= autofit|RASTER_MODULES \+= (raster|svg|sdf)|AUX_MODULES \+= (cache|gzip|lzw|bzip2))$/d' "$W/src-freetype/modules.cfg"

slice() { # name sdk target platform minos
  local N=$1 SDK=$2 T=$3 PLAT=$4 MIN=$5 B="$W/$1" SYS CC; rm -rf "$B"; mkdir -p "$B"
  SYS="$(xcrun --sdk "$SDK" --show-sdk-path)"; CC="$(xcrun --sdk "$SDK" -f clang)"
  local F="'-target', '$T', '-isysroot', '$SYS'" flag BUDGET=""
  for flag in $SANFLAGS; do F="$F, '$flag'"; done
  # HarfBuzz and FriBidi take their allocators from macros. FriBidi declares none, so it gets the header too.
  for flag in malloc calloc realloc free; do BUDGET="$BUDGET, '-Dhb_${flag}_impl=ass_budget_hb_$flag'"; done
  for flag in malloc free; do BUDGET="$BUDGET, '-Dfribidi_$flag=ass_budget_fribidi_$flag'"; done
  cat > "$B/cross.ini" <<X
[binaries]
c = '$CC'
cpp = '$(xcrun --sdk "$SDK" -f clang++)'
objc = '$CC'
ar = '$(xcrun --sdk "$SDK" -f ar)'
strip = '$(xcrun --sdk "$SDK" -f strip)'
pkg-config = '/opt/homebrew/bin/pkg-config'
[built-in options]
c_args = [$F$BUDGET, '-include', '$W/fribidi-budget.h']
cpp_args = [$F$BUDGET]
objc_args = [$F]
c_link_args = [$F]
cpp_link_args = [$F]
objc_link_args = [$F]
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
X
  export PKG_CONFIG_LIBDIR="$B/i/lib/pkgconfig" PKG_CONFIG_PATH="$B/i/lib/pkgconfig"
  m() { local P=$1; shift; meson setup "$B/$P" "$W/src-$P" --cross-file "$B/cross.ini" --wrap-mode=nofallback --default-library=static \
          --buildtype=release -Db_ndebug=true --prefix="$B/i" --libdir=lib "$@" && ninja -j"$JOBS" -C "$B/$P" install; }
  # Chained with &&: set -e does nothing inside a group that is followed by ||.
  { m freetype -Dbrotli=disabled -Dbzip2=disabled -Dharfbuzz=disabled -Dpng=disabled -Dzlib=disabled -Dmmap=enabled -Dhvf=enabled &&
    m fribidi -Ddocs=false -Dbin=false -Dtests=false -Ddeprecated=false &&
    m harfbuzz -Dauto_features=disabled -Draster=disabled -Dvector=disabled -Dgpu=disabled -Dsubset=disabled -Dtests=disabled -Dutilities=disabled &&
    m libass -Dauto_features=disabled -Dcoretext=enabled -Dasm="$ASM"
  } > "$B/build.log" 2>&1 || { echo "build failed for $N" >&2; tail -40 "$B/build.log" >&2; return 1; }
  "$CC" -target "$T" -isysroot "$SYS" $SANFLAGS $OURFLAGS -I"$B/i/include" -I"$B/i/include/harfbuzz" -O3 -fPIC -Wall -Wextra -Werror -c "$SHIM/LibASSShim.c" -o "$B/shim.o"
  "$CC" -target "$T" -isysroot "$SYS" $SANFLAGS $OURFLAGS -I"$B/i/include/freetype2" -O3 -fPIC -Wall -Wextra -Werror \
    -c "$SHIM/LibASSBudget.c" -o "$B/budget.o"
  [ -z "$ONLY" ] || return 0
  local FW="$B/fw/LibASS.framework" R="$B/fw/LibASS.framework"
  if [ "$N" = macos ]; then R="$FW/Versions/A"; mkdir -p "$R/Resources"; fi
  mkdir -p "$R/Headers" "$R/Modules"
  printf '_rs_*\n' > "$B/exports"
  "$CC" -dynamiclib -target "$T" -isysroot "$SYS" -install_name @rpath/LibASS.framework/LibASS -Wl,-dead_strip \
    -Wl,-exported_symbols_list,"$B/exports" "$B/shim.o" "$B/budget.o" "$B"/i/lib/lib{ass,harfbuzz,fribidi,freetype}.a \
    -framework CoreText -framework CoreFoundation -framework CoreGraphics -lhvf -liconv -lm -o "$R/LibASS"
  if nm -gU "$R/LibASS" | awk '{print $NF}' | grep -v '^_rs_'; then echo "unexpected exports in $N" >&2; return 1; fi
  if nm "$R/LibASS" | grep -E 'FT_Raccess|IsMacResource|load_mac_face'; then echo "Mac resource-fork parser in $N" >&2; return 1; fi
  cp "$SHIM/LibASSShim.h" "$R/Headers/"; cp "$SHIM/module.modulemap" "$R/Modules/"
  local PL="$R/Info.plist"; [ "$N" = macos ] && PL="$R/Resources/Info.plist"
  plutil -create xml1 "$PL"
  for kv in CFBundleExecutable=LibASS CFBundleIdentifier=com.emberstudios.airdate.libass CFBundleName=LibASS CFBundlePackageType=FMWK \
            CFBundleShortVersionString=0.17.5 CFBundleVersion=1 MinimumOSVersion="$MIN"; do plutil -insert "${kv%%=*}" -string "${kv#*=}" "$PL"; done
  plutil -insert CFBundleSupportedPlatforms -json "[\"$PLAT\"]" "$PL"
  if [ "$N" = macos ]; then ( cd "$FW"; ln -s A Versions/Current; for l in LibASS Headers Modules Resources; do ln -s "Versions/Current/$l" "$l"; done ); fi
  codesign -f -s - "$FW" 2>/dev/null
  echo "$N $(stat -f %z "$R/LibASS") bytes"
}
if [ -n "$ONLY" ]; then slice macos macosx arm64-apple-macos14.0 MacOSX 14.0; exit; fi
slice tvos appletvos arm64-apple-tvos26.0 AppleTVOS 26.0 & P1=$!
slice tvos-sim appletvsimulator arm64-apple-tvos26.0-simulator AppleTVSimulator 26.0 & P2=$!
slice macos macosx arm64-apple-macos14.0 MacOSX 14.0 & P3=$!
wait $P1; wait $P2; wait $P3
rm -rf "$OUT"
xcodebuild -create-xcframework -framework "$W/tvos/fw/LibASS.framework" -framework "$W/tvos-sim/fw/LibASS.framework" -framework "$W/macos/fw/LibASS.framework" -output "$OUT"
