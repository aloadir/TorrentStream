#!/bin/bash
# Downloads and builds the libraries that the app needs, for armv7 and iOS 9.
# Run it once, before the first "make package". Needs Theos ($THEOS) on Linux.
set -euo pipefail

LIBTORRENT=1.2.20
FFMPEG=n6.1.2
SDKS=https://github.com/theos/sdks/releases/latest/download

die() { echo "error: $*" >&2; exit 1; }

[ -n "${THEOS:-}" ] || die 'THEOS is not set. Install Theos first (see README.md).'
[ -f /usr/include/boost/version.hpp ] || die 'Boost is missing: sudo apt install libboost-dev'
for t in curl git make tar xz; do command -v "$t" >/dev/null || die "$t is missing"; done

ROOT=$(cd "$(dirname "$0")" && pwd)
BIN=$THEOS/toolchain/linux/iphone/bin
SDK=$THEOS/sdks/iPhoneOS11.4.sdk
JOBS=$(nproc)
[ -x "$BIN/clang++" ] || die "no iOS compiler in $BIN"
mkdir -p "$ROOT/lib/ff" "$ROOT/third_party"
cd "$ROOT/third_party"

if [ ! -d "$SDK" ]; then
	echo "== iOS 11.4 SDK"
	curl -fsSL "$SDKS/iPhoneOS11.4.sdk.tar.xz" | tar -xJ -C "$THEOS/sdks"
fi

# The app is linked against the C++ library lists of iOS 9.3 itself. Only these two files
# come from that SDK; the rest of it is incomplete and cannot link an app.
if [ ! -f "$ROOT/lib/libc++.tbd" ]; then
	echo "== iOS 9.3 C++ library lists"
	curl -fsSL "$SDKS/iPhoneOS9.3.sdk.tar.xz" | tar -xJ
	cp iPhoneOS9.3.sdk/usr/lib/libc++.tbd iPhoneOS9.3.sdk/usr/lib/libc++abi.tbd "$ROOT/lib/"
	rm -rf iPhoneOS9.3.sdk
fi

# Only Boost, not everything else in /usr/include.
mkdir -p "$ROOT/lib/boost-include"
ln -sfn /usr/include/boost "$ROOT/lib/boost-include/boost"

TARGET=(-target armv7-apple-ios9.0 -arch armv7 -isysroot "$SDK" -miphoneos-version-min=9.0 -mcpu=cortex-a9 "-B$BIN")

echo "== libtorrent $LIBTORRENT"
LT=$PWD/libtorrent-rasterbar-$LIBTORRENT
if [ ! -d "$LT" ]; then
	curl -fsSL "https://github.com/arvidn/libtorrent/releases/download/v$LIBTORRENT/libtorrent-rasterbar-$LIBTORRENT.tar.gz" | tar -xz
fi
ln -sfn "$LT/include" "$ROOT/lib/libtorrent-include"
mkdir -p libtorrent-build
# These defines must match the ones in the app's Makefile.
cat > libtorrent-build/Makefile <<'MAKE'
FLAGS = -std=c++14 -stdlib=libc++ -Os -w -fvisibility=hidden -ffunction-sections -fdata-sections \
	-DNDEBUG -DTORRENT_ABI_VERSION=2 -DTORRENT_NO_DEPRECATE -DTORRENT_BUILDING_LIBRARY -DTORRENT_DISABLE_LOGGING \
	-DBOOST_ASIO_ENABLE_CANCELIO -DBOOST_ASIO_HAS_STD_CHRONO -DBOOST_MULTI_INDEX_DISABLE_SERIALIZATION \
	-DBOOST_ALL_NO_LIB -D_FILE_OFFSET_BITS=64 -I$(LT)/include -I$(LT)/ed25519/src -isystem $(BOOST)
SRC := $(filter-out %/openssl.cpp,$(wildcard $(LT)/src/*.cpp $(LT)/src/kademlia/*.cpp $(LT)/ed25519/src/*.cpp))
OBJ := $(patsubst $(LT)/%.cpp,obj/%.o,$(SRC))
libtorrent.a: $(OBJ)
	rm -f $@
	$(BIN)/ar crS $@ $(OBJ)
	$(BIN)/ranlib $@
obj/%.o: $(LT)/%.cpp
	@mkdir -p $(dir $@)
	@echo "  $*"
	@$(BIN)/clang++ $(TARGET) $(FLAGS) -c $< -o $@
MAKE
make -C libtorrent-build -j"$JOBS" BIN="$BIN" LT="$LT" BOOST="$ROOT/lib/boost-include" TARGET="${TARGET[*]}"
cp libtorrent-build/libtorrent.a "$ROOT/lib/"

echo "== FFmpeg $FFMPEG (sound only)"
[ -d ffmpeg ] || git clone --depth 1 -b "$FFMPEG" https://github.com/FFmpeg/FFmpeg.git ffmpeg
mkdir -p ffmpeg-build
cd ffmpeg-build
OUT=$PWD/out
if [ ! -f "$OUT/lib/libavcodec.a" ]; then
	../ffmpeg/configure --prefix="$OUT" --enable-cross-compile --target-os=darwin --arch=arm --cpu=cortex-a9 \
		--cc="$BIN/clang ${TARGET[*]}" --ar="$BIN/ar" --ranlib="$BIN/ranlib" --nm="$BIN/nm" --strip="$BIN/strip" \
		--extra-cflags="-O2 -Werror=partial-availability -fvisibility=hidden" \
		--disable-everything --disable-programs --disable-doc --disable-avdevice --disable-avformat \
		--disable-avfilter --disable-swscale --disable-postproc --disable-network --disable-autodetect \
		--disable-debug --disable-pthreads --disable-asm --enable-pic --enable-static --disable-shared \
		--enable-swresample --enable-audiotoolbox --enable-encoder=aac,aac_at \
		--enable-decoder=ac3,eac3,dca,flac,opus,vorbis,truehd,mlp,mp3float,mp2float,pcm_s16le,pcm_s16be,pcm_s24le,pcm_s32le,pcm_f32le,alac \
		--enable-parser=ac3,dca,flac,opus,vorbis,mpegaudio,mlp
	# This ar cannot write its own index for iOS objects; ranlib does it afterwards.
	sed -i 's/^ARFLAGS=.*/ARFLAGS=crS/' ffbuild/config.mak
	make -j"$JOBS"
	make install
fi
cp "$OUT"/lib/lib{avcodec,swresample,avutil}.a "$ROOT/lib/ff/"
ln -sfn "$OUT/include" "$ROOT/lib/ffmpeg-include"

echo
echo "Done. Now run: make package FINALPACKAGE=1"
