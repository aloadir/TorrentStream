// Presents an MKV as a list of short segments (HLS), made on demand.
#pragma once
#include "AudioConverter.hpp"
#include "Mkv.hpp"
#include "TsWriter.hpp"
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ts {

struct MkvAudio {
	int track = 0;               // number in the file
	std::string language, name, codec;
	bool convert = false;        // needs to be turned into AAC
	AacInfo aac;                 // when it can stay as it is
};

class MkvPlayer {
public:
	Mkv mkv;
	H264Info h264;
	std::vector<MkvAudio> audio;
	int defaultAudio = -1;

	// "" = playable, "stopped", or a text for the user.
	std::string open(ByteSource& src);
	std::string playlist() const;
	// Makes segment i with the given sound (-1 = none). Subtitle frames go to onText.
	bool segment(ByteSource& src, size_t i, int audioIndex, TsWriter& out, std::function<void(MkvFrame&&)> const& onText);
	std::string note;            // for the log: how the last sound conversion went
	double startTime() const { return mkv.segments.empty() ? 0 : double(mkv.segments[0].time) / 1e9; }

private:
	std::int64_t _frameNs = 0;
	std::unique_ptr<AudioConverter> _converter; // carries on from one segment to the next
	int _converterAudio = -1;
	size_t _converterNext = 0;
};

} // namespace ts
