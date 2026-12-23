// Reads Matroska (.mkv) files: tracks, index, and the frames between two index points.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ts {

// Where the bytes come from: the torrent, or a file in the tests.
struct ByteSource {
	virtual ~ByteSource() {}
	virtual std::int64_t size() const = 0;
	virtual bool read(std::int64_t pos, std::int64_t len, std::string& out) = 0; // false = stop
};

struct MkvTrack {
	enum Kind { Video = 1, Audio = 2, Subtitle = 17 };
	int number = 0, kind = 0;
	std::string codec, priv, language, name;
	bool enabled = true, isDefault = true, forced = false;
	std::int64_t frameNs = 0;     // duration of one frame, 0 if unknown
	std::int64_t delayNs = 0;     // the sound is meant to be heard this much earlier
	int width = 0, height = 0;
	double rate = 8000;
	int channels = 1, bits = 0;
	int compression = -1;         // -1 none, 0 zlib, 3 removed header, other = not supported
	std::string removedHeader;
	bool encrypted = false;
};

// A piece of the video that starts at a key frame.
struct MkvSegment {
	std::int64_t cluster = 0;     // where its cluster starts in the file
	std::int64_t time = 0;        // ns
	double seconds = 0;           // length
};

struct MkvFrame {
	int track = 0;
	std::int64_t time = 0;        // ns
	std::int64_t duration = 0;    // ns, 0 if unknown
	bool key = false;
	std::string data;
};

class Mkv {
public:
	std::vector<MkvTrack> tracks;
	std::vector<MkvSegment> segments;
	double seconds = 0;
	std::int64_t firstCluster = 0;

	// Reads the headers and the index. Returns "" or a text for the user; "stopped" if the source gave up.
	std::string open(ByteSource& src);

	// Calls onFrame for every frame of segment i, in file order. The segments never
	// overlap and leave nothing out. False = stopped or damaged.
	bool readSegment(ByteSource& src, size_t i, std::function<void(MkvFrame&&)> const& onFrame) const;

	MkvTrack const* video() const;
	MkvTrack const* find(int number) const;

private:
	std::int64_t _scale = 1000000; // ns per tick
	bool unpack(MkvTrack const& t, std::string& data) const;
};

// Text of one subtitle block, ready to show. `positioned` = a sign drawn somewhere on the picture.
std::string mkvSubtitleText(std::string const& codec, std::string const& data, bool& positioned);
bool mkvSubtitleSupported(std::string const& codec);

} // namespace ts
