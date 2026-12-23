# iPad 2 = armv7. SDK 11.4 to compile, iOS 9.0 minimum.
ARCHS = armv7
TARGET := iphone:clang:11.4:9.0
THEOS_PLATFORM_DEB_COMPRESSION_TYPE = gzip
INSTALL_TARGET_PROCESSES = TorrentStream

include $(THEOS)/makefiles/common.mk

APPLICATION_NAME = TorrentStream
TorrentStream_FILES = main.m AppDelegate.m MainViewController.mm SubtitlePanel.m FilePicker.m ChoicePanel.m $(wildcard core/*.cpp)
TorrentStream_FRAMEWORKS = UIKit CoreGraphics Foundation AVFoundation AudioToolbox AVKit CoreMedia SystemConfiguration
TorrentStream_USE_MODULES = 0
TorrentStream_CFLAGS = -Werror=unguarded-availability
TorrentStream_OBJCFLAGS = -fobjc-arc
TorrentStream_OBJCCFLAGS = -fobjc-arc
# These defines must match the ones used to build lib/libtorrent.a.
TorrentStream_CCFLAGS = -std=c++14 -isystem lib/libtorrent-include -isystem lib/boost-include -isystem lib/ffmpeg-include \
	-DTORRENT_ABI_VERSION=2 -DTORRENT_NO_DEPRECATE -DTORRENT_DISABLE_LOGGING \
	-DBOOST_ASIO_ENABLE_CANCELIO -DBOOST_ASIO_HAS_STD_CHRONO \
	-DBOOST_MULTI_INDEX_DISABLE_SERIALIZATION -DBOOST_ALL_NO_LIB -D_FILE_OFFSET_BITS=64 -DNDEBUG
# Link against iOS 9.3's own C++ library lists, not the ones from SDK 11.4.
TorrentStream_LDFLAGS = lib/libtorrent.a lib/ff/libavcodec.a lib/ff/libswresample.a lib/ff/libavutil.a -lz -nostdlib++ lib/libc++abi.tbd lib/libc++.tbd -Wl,-dead_strip

include $(THEOS_MAKE_PATH)/application.mk
