#!/usr/bin/env bash
# B54: builds AirdateCore/Vendor/Libav.xcframework — a decoders-only, LGPL-only FFmpeg
# (TrueHD/MLP + DTS + MP2 audio; MPEG-4 Part 2, MPEG-1/2, MS-MPEG4v3, VP9, H.264 (interlaced files), HEVC (12-bit files) video; AV1 through a private dav1d build; AVI, MOV/MP4,
# MPEG-TS and MPEG-PS demuxers;
# libavfilter with only bwdif + buffer + buffersink, for the Engine's deinterlacing)
# plus the LibavShim, as ONE dynamic framework per slice.
# Reproducible: pinned tags + SHA-256. Run from the repo root. Takes ~10-20 min.
# LIBAV_DAV1D=0 LIBAV_VIDEO_DECODERS=mpeg4,mpeg2video,msmpeg4v3 builds the pre-AV1/VP9 framework.
set -euo pipefail
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer

FFMPEG_VERSION="7.1.2"
LIBAV_VIDEO_DECODERS="${LIBAV_VIDEO_DECODERS:-mpeg4,mpeg2video,msmpeg4v3,vp9,h264,hevc}"
LIBAV_DAV1D="${LIBAV_DAV1D:-1}"
DAV1D_VERSION="1.5.5"
DAV1D_SHA256="ca96b1d0ba3f01f55de7231d775892b64994ba061aaeeaaa4f662a390b3abf9e"   # matches VideoLAN's published .sha256
FFMPEG_SHA256="089bc60fb59d6aecc5d994ff530fd0dcb3ee39aa55867849a2bbc4e555f9c304"   # tarball gpg-verified 2026-10-01 (.asc good signature); see Vendor/Libav/BUILD.md
ROOT="$(pwd)"
WORK="$ROOT/build/libav"
# FFmpeg's configure cannot do out-of-tree builds from a source path containing whitespace
# (this repo lives under "Claude Projects"), so scratch goes to a space-free cache dir then.
case "$ROOT" in *[[:space:]]*) WORK="$HOME/Library/Caches/reelhouse-libav" ;; esac
OUT="$ROOT/AirdateCore/Vendor/Libav.xcframework"
SHIM="$ROOT/AirdateCore/Vendor/Libav/shim"
mkdir -p "$WORK"
# Only the shim's C API leaves the framework; -all_load would otherwise export ~1170 av_* symbols.
EXPORTS="$WORK/libav.exports"
printf '_ls_*\n' > "$EXPORTS"

TARBALL="$WORK/ffmpeg-$FFMPEG_VERSION.tar.xz"
[ -f "$TARBALL" ] || curl -fL "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz" -o "$TARBALL"
ACTUAL="$(shasum -a 256 "$TARBALL" | cut -d' ' -f1)"
if [ "$FFMPEG_SHA256" != "$ACTUAL" ]; then
  echo "SHA-256 mismatch: expected $FFMPEG_SHA256, got $ACTUAL" >&2; exit 1
fi
rm -rf "$WORK/src" && mkdir -p "$WORK/src" && tar -xf "$TARBALL" -C "$WORK/src" --strip-components 1

if [ "$LIBAV_DAV1D" = 1 ]; then
  # dav1d: cached tarball first, VideoLAN's URL only if missing. Untrusted: extracted into its own
  # directory; only its meson build is ever run.
  DTAR="$WORK/dav1d-$DAV1D_VERSION.tar.xz"
  [ -f "$DTAR" ] || curl -fL "https://downloads.videolan.org/pub/videolan/dav1d/$DAV1D_VERSION/dav1d-$DAV1D_VERSION.tar.xz" -o "$DTAR"
  DACTUAL="$(shasum -a 256 "$DTAR" | cut -d' ' -f1)"
  if [ "$DAV1D_SHA256" != "$DACTUAL" ]; then
    echo "dav1d SHA-256 mismatch: expected $DAV1D_SHA256, got $DACTUAL" >&2; exit 1
  fi
  rm -rf "$WORK/dav1d-src" && mkdir -p "$WORK/dav1d-src" && tar -xf "$DTAR" -C "$WORK/dav1d-src" --strip-components 1
  export PATH="/opt/homebrew/bin:$PATH"   # meson, ninja, pkg-config (Homebrew)
fi

PARSERS=mpeg4video,mpegvideo,mpegaudio,ac3,h264,hevc,aac
case ",$LIBAV_VIDEO_DECODERS," in *,vp9,*) PARSERS="$PARSERS,vp9" ;; esac
DECODERS="truehd,mlp,dca,mp2,mp2float,mpeg1video,aac,aac_latm,${LIBAV_VIDEO_DECODERS}"
# PCM + ADPCM (engine PCM/ADPCM plan, 2026-12-13)
DECODERS="$DECODERS,pcm_s16le,pcm_s16be,pcm_s24le,pcm_s24be,pcm_s32le,pcm_s32be,pcm_u8,pcm_f32le,pcm_f32be,pcm_f64le,pcm_bluray,pcm_dvd,pcm_alaw,pcm_mulaw,adpcm_ima_wav,adpcm_ms,adpcm_ima_qt"
# Vorbis + WMA (engine Vorbis/WMA plan, 2026-12-13)
DECODERS="$DECODERS,vorbis,wmav1,wmav2"
# PGS + VobSub image subtitles (engine image subtitles plan, 2026-12-13)
DECODERS="$DECODERS,pgssub,dvdsub"
DAV1D_FLAGS=()
if [ "$LIBAV_DAV1D" = 1 ]; then
  PARSERS="$PARSERS,av1"; DECODERS="$DECODERS,libdav1d"
  DAV1D_FLAGS=(--enable-libdav1d --pkg-config-flags=--static)
fi

CONFIGURE_FLAGS=(
  --disable-everything --disable-gpl --disable-nonfree --disable-autodetect
  --disable-programs --disable-doc --disable-network
  --disable-avdevice --enable-avfilter --enable-filter=bwdif,buffer,buffersink --disable-swresample --disable-swscale
  --disable-shared --enable-static --enable-pic
  --enable-pthreads --enable-avformat --enable-demuxer=avi,mov,mpegts,mpegps,mpegvideo
  --enable-parser="$PARSERS"
  --enable-decoder="$DECODERS"
  ${DAV1D_FLAGS[@]+"${DAV1D_FLAGS[@]}"}
)

# name sdk clang-target minos-flag
SLICES=(
  "tvos appletvos arm64-apple-tvos26.0"
  "tvos-sim appletvsimulator arm64-apple-tvos26.0-simulator"
  "ios iphoneos arm64-apple-ios26.0"
  "ios-sim iphonesimulator arm64-apple-ios26.0-simulator"
  "macos macosx arm64-apple-macos14.0"
)

FRAMEWORKS=()
for slice in "${SLICES[@]}"; do
  read -r NAME SDK TARGET <<<"$slice"
  SYSROOT="$(xcrun --sdk "$SDK" --show-sdk-path)"
  CC="$(xcrun --sdk "$SDK" -f clang)"
  B="$WORK/$NAME"; rm -rf "$B"; mkdir -p "$B"
  LINK_DAV1D=()
  if [ "$LIBAV_DAV1D" = 1 ]; then
    # dav1d for this slice: meson cross build, static, release, asm on, no tools or tests.
    CROSS="$B/dav1d-cross.ini"
    cat > "$CROSS" <<CROSS
[binaries]
c = '$CC'
ar = '$(xcrun --sdk "$SDK" -f ar)'
strip = '$(xcrun --sdk "$SDK" -f strip)'
[built-in options]
c_args = ['-target', '$TARGET', '-isysroot', '$SYSROOT']
c_link_args = ['-target', '$TARGET', '-isysroot', '$SYSROOT']
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
CROSS
    ( meson setup "$B/dav1d-build" "$WORK/dav1d-src" --cross-file "$CROSS" --default-library=static \
        --buildtype=release -Denable_tools=false -Denable_tests=false -Denable_asm=true \
        --prefix="$B/dav1d" \
      && ninja -C "$B/dav1d-build" install ) > "$B/dav1d.log" 2>&1 \
      || { echo "dav1d build failed for $NAME — see $B/dav1d.log" >&2; tail -40 "$B/dav1d.log" >&2; exit 1; }
    export PKG_CONFIG_PATH="$B/dav1d/lib/pkgconfig" PKG_CONFIG_LIBDIR="$B/dav1d/lib/pkgconfig"
    LINK_DAV1D=("$B/dav1d/lib/libdav1d.a")
  fi
  ( cd "$B" && "$WORK/src/configure" "${CONFIGURE_FLAGS[@]}" \
      --prefix="$B/install" --enable-cross-compile --target-os=darwin --arch=aarch64 \
      --cc="$CC" --sysroot="$SYSROOT" \
      --extra-cflags="-target $TARGET -isysroot $SYSROOT" \
      --extra-ldflags="-target $TARGET -isysroot $SYSROOT" \
    && make -j"$(sysctl -n hw.ncpu)" && make install ) > "$B/build.log" 2>&1 \
    || { echo "FFmpeg build failed for $NAME — see $B/build.log" >&2; tail -40 "$B/build.log" >&2; exit 1; }

  "$CC" -target "$TARGET" -isysroot "$SYSROOT" -I"$B/install/include" -O2 -fPIC \
        -c "$SHIM/LibavShim.c" -o "$B/LibavShim.o"

  if [ "$NAME" = macos ]; then
    FW="$B/fw/Libav.framework"; V="$FW/Versions/A"
    mkdir -p "$V/Headers" "$V/Modules" "$V/Resources"
    BIN="$V/Libav"; PLIST="$V/Resources/Info.plist"; HDR="$V/Headers"; MOD="$V/Modules"
  else
    FW="$B/fw/Libav.framework"; mkdir -p "$FW/Headers" "$FW/Modules"
    BIN="$FW/Libav"; PLIST="$FW/Info.plist"; HDR="$FW/Headers"; MOD="$FW/Modules"
  fi
  "$CC" -dynamiclib -target "$TARGET" -isysroot "$SYSROOT" \
        -install_name @rpath/Libav.framework/Libav -compatibility_version 1 -current_version 1 \
        "$B/LibavShim.o" -Wl,-exported_symbols_list,"$EXPORTS" -Wl,-all_load "$B/install/lib/libavfilter.a" "$B/install/lib/libavformat.a" "$B/install/lib/libavcodec.a" "$B/install/lib/libavutil.a" ${LINK_DAV1D[@]+"${LINK_DAV1D[@]}"} \
        -lm -o "$BIN"
  # Only the shim's C API may leave the framework.
  LEAK="$(nm -gU "$BIN" | awk '{print $NF}' | grep -v '^_ls_' || true)"
  if [ -n "$LEAK" ]; then echo "unexpected exported symbols in $NAME:" >&2; echo "$LEAK" >&2; exit 1; fi
  cp "$SHIM/LibavShim.h" "$HDR/"
  cp "$SHIM/module.modulemap" "$MOD/"
  case "$NAME" in
    tvos) PLAT=AppleTVOS; MINOS=26.0 ;; tvos-sim) PLAT=AppleTVSimulator; MINOS=26.0 ;;
    ios) PLAT=iPhoneOS; MINOS=26.0 ;; ios-sim) PLAT=iPhoneSimulator; MINOS=26.0 ;;
    macos) PLAT=MacOSX; MINOS=14.0 ;;
  esac
  cat > "$PLIST" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundleExecutable</key><string>Libav</string>
  <key>CFBundleIdentifier</key><string>net.reelhouse.libav</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundleName</key><string>Libav</string>
  <key>CFBundlePackageType</key><string>FMWK</string>
  <key>CFBundleShortVersionString</key><string>$FFMPEG_VERSION</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>CFBundleSupportedPlatforms</key><array><string>$PLAT</string></array>
  <key>MinimumOSVersion</key><string>$MINOS</string>
</dict></plist>
PLIST
  if [ "$NAME" = macos ]; then
    ( cd "$FW/Versions" && ln -sfn A Current )
    ( cd "$FW" && ln -sfn Versions/Current/Libav Libav && ln -sfn Versions/Current/Headers Headers \
               && ln -sfn Versions/Current/Modules Modules && ln -sfn Versions/Current/Resources Resources )
  fi
  FRAMEWORKS+=(-framework "$FW")
done

rm -rf "$OUT"
xcodebuild -create-xcframework "${FRAMEWORKS[@]}" -output "$OUT"
echo "built $OUT"
du -sh "$OUT"/*/Libav.framework
