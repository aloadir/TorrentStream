// Torrent streaming engine: no iOS code in here, so it can also be tested on Linux.
// magnet link -> libtorrent -> http://127.0.0.1:<port>/... that a video player can open.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ts {

enum class State { Idle, Metadata, ChooseFile, Buffering, Ready, Error };

struct FileItem {
	int index;
	std::string name;
	std::string folder;     // inside the torrent, empty for the main folder
	std::int64_t size;
	bool playable;          // false for MKV, AVI...: shown, but cannot be chosen
};

struct SubtitleInfo {
	int id;
	std::string language;   // "por", "pt-BR"... or empty
	std::string name;       // track name, or file name for .srt files
	bool isFile;            // a separate .srt file in the torrent
};

struct AudioInfo {
	std::string language, name, codec;
};

struct Status {
	State state = State::Idle;
	std::string title;       // the chosen video, or the torrent until one is chosen
	std::string torrentName; // empty until it is known
	std::string hash;        // identifies the torrent, whatever the rest of the link says
	int videoCount = 0;      // how many videos of this torrent can be chosen
	int file = -1;           // the chosen one
	std::string error;      // set when state == Error
	std::string videoInfo;  // e.g. "1280x720 H.264 + AAC"
	int peers = 0;
	int seeds = 0;
	int downRate = 0;       // bytes per second
	int upRate = 0;
	float fileProgress = 0; // 0..1 of the chosen file
	float buffer = 0;       // 0..1 of what is needed before playback starts
};

class StreamCore {
public:
	using LogFn = std::function<void(std::string const&)>;

	StreamCore(std::string downloadDir, LogFn log);
	~StreamCore();

	// Starts a new magnet link and drops the previous one. Returns "" or an error text.
	std::string start(std::string const& magnet);
	// Stops and deletes what was downloaded.
	void stop();

	std::vector<FileItem> videoFiles() const;
	// Can be called again to change to another video; what was downloaded is kept.
	void selectFile(int index);

	// Subtitles of the chosen video; complete once the state is Ready.
	std::vector<SubtitleInfo> subtitles() const;
	void selectSubtitle(int id); // -1 = off
	// Text to show at this moment (seconds). Never blocks: the text is loaded in the background.
	std::string subtitleAt(double seconds);
	bool subtitleLoading() const;

	// Sound tracks that can be chosen (MKV only). After a change, open url() again.
	std::vector<AudioInfo> audioTracks() const;
	int audioTrack() const;
	void selectAudio(int index);

	Status status() const;
	std::string url() const;

	// iOS can kill the listening socket while the app is suspended; call on return.
	void restartServer();

	// Gives back the memory that is only there for speed. Playback can go on afterwards.
	void freeMemory();
	// While the app is not on screen: almost no download, and as little memory as possible.
	void setBackground(bool on);

private:
	struct Impl;
	std::unique_ptr<Impl> d;
};

} // namespace ts
