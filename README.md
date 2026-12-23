# TorrentStream

Plays videos from magnet links while they download, on an **iPad 2 with iOS 9.3.5** (jailbroken).

Built on Linux with [Theos](https://theos.dev); no Mac or Xcode needed.

## Features

- Opens magnet links, pasted or tapped in Safari, and plays before the download ends
- MP4 and MKV with H.264 video, up to 1080p
- Converts sound that iOS 9 cannot play (FLAC, AC3, E-AC3, DTS, Opus, Vorbis, TrueHD, PCM) to AAC
- Subtitles inside the video or in `.srt` files of the same torrent, with size, position and delay
- Choice of sound track, and of the video when a torrent has several
- List of the last 8 links

It cannot play H.265, AV1, VP9 or 10-bit H.264: the iPad 2 has no hardware for them.
Trackers with `https://` addresses are not supported.

Like any BitTorrent app, it uploads to other people while it downloads (100 KB/s at most).
Use it only with content that you have the right to download and share.

## Install

Download the `.deb` from [Releases](https://github.com/aloadir/TorrentStream/releases) and open it with Filza on the iPad.

## Build

On Debian 13:

1. Install Theos and open a new terminal, so that `$THEOS` is set:

       sudo apt install bash curl sudo
       bash -c "$(curl -fsSL https://raw.githubusercontent.com/theos/theos/master/bin/install-theos)"

2. Build the libraries. This is needed only once and takes several minutes:

       sudo apt install git make xz-utils libboost-dev
       ./build-libs.sh

3. Build the app:

       make package FINALPACKAGE=1

The `.deb` appears in `packages/`. Install it on the iPad with Filza, or over SSH:

       export THEOS_DEVICE_IP=<address of the iPad>
       make do

## How it works

```
magnet link -> libtorrent -> local HTTP server (127.0.0.1) -> iOS video player
```

- **MP4** is served as it is, with the pieces that the player asks for downloaded first.
- **MKV** is repackaged into short MPEG-TS parts (HLS) on demand. The picture is not re-encoded.
- Subtitles are drawn by the app, so that size, position and delay can be changed.

| File | What it does |
|---|---|
| `MainViewController.mm` | Main screen, player, recent links, log |
| `SubtitlePanel.m`, `ChoicePanel.m`, `FilePicker.m` | Subtitle, sound and video lists |
| `core/StreamCore.cpp` | Torrent engine and local server |
| `core/Mkv.cpp`, `core/MkvPlayer.cpp` | Reads MKV files and makes the parts |
| `core/TsWriter.cpp` | Writes MPEG-TS |
| `core/AudioConverter.cpp` | Converts sound to AAC |
| `core/Subtitles.cpp` | Reads MP4 text tracks and `.srt` files |
| `build-libs.sh` | Downloads and builds the libraries |

Nothing in `core/` depends on iOS screens, so it also compiles on Linux for testing.

## Notes

- The app is compiled with the iOS 11.4 SDK and targets iOS 9.0. The 9.3 and 10.3 SDKs from Theos are
  incomplete, and linking fails with them.
- Downloaded videos are deleted with **Stop & delete**, when another link is opened, and when the app starts.

## License

The code in this repository is under the [MIT License](LICENSE). The libraries below keep their own licenses.

## Libraries

[libtorrent](https://libtorrent.org) (BSD), [Boost](https://www.boost.org) (Boost Software License) and
[FFmpeg](https://ffmpeg.org) (LGPL 2.1 or later). They are not in this repository; `build-libs.sh` downloads them.
