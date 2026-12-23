// Turns the sound formats that iOS 9 cannot play in a segment (FLAC, AC3, DTS, Opus...) into AAC.
#pragma once
#include "TsWriter.hpp"
#include <memory>
#include <string>
#include <vector>

namespace ts {

class AudioConverter {
public:
	AudioConverter();
	~AudioConverter();
	static bool supported(std::string const& mkvCodec);
	bool open(std::string const& mkvCodec, std::string const& priv, int rate, int channels, int bits);
	AacInfo info() const;
	char const* encoderName() const;
	void add(std::string const& data, std::int64_t time, std::vector<AudioFrame>& out);
	void finish(std::vector<AudioFrame>& out); // only at the end of the video
private:
	struct Impl;
	std::unique_ptr<Impl> d;
};

} // namespace ts
