// Builds the short MPEG-TS files ("segments") that the iOS player asks for.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ts {

// What the H.264 header says.
struct H264Info {
	int profile = 0, level = 0, bitDepth = 8, chroma = 1;
	int reorder = 2;              // pictures shown in a different order than stored
	int lengthSize = 4;
	std::string headers;          // SPS and PPS with start codes
	bool ok = false;
};
H264Info readAvcC(std::string const& avcC);
// Length-prefixed NAL units (MKV, MP4) -> start codes (TS).
std::string toAnnexB(H264Info const& h, std::string const& frame, bool key);

struct AacInfo {
	int profile = 0, rateIndex = 0, channels = 0, rate = 0; // of the ADTS header
	bool ok = false;
};
AacInfo readAacConfig(std::string const& config);
AacInfo makeAacInfo(int rate, int channels);
std::string adtsHeader(AacInfo const& a, size_t frameBytes);

struct VideoFrame { std::int64_t pts = 0, dts = 0; bool key = false; std::string data; };   // ns, start codes
struct AudioFrame { std::int64_t pts = 0; std::string data; };                             // ns, raw AAC

// Fills in the decoding times. `frameNs` = length of one picture.
void setDecodingTimes(std::vector<VideoFrame>& frames, int reorder, std::int64_t frameNs);

class TsWriter {
public:
	using Out = std::function<bool(std::string const&)>; // false = the player went away
	TsWriter(bool hasAudio, Out out) : _hasAudio(hasAudio), _out(std::move(out)) {}

	// Keeps the connection alive while the torrent is slow. At most a few per segment.
	bool keepAlive();
	// Writes a whole segment and frees the frames as it goes.
	bool write(std::vector<VideoFrame>& video, std::vector<AudioFrame>& audio, AacInfo const& aac);

private:
	void tables();
	void pes(int pid, int streamId, std::int64_t pts, std::int64_t dts, std::string const& data, bool pcr, bool key, bool last);
	void section(int pid, std::string body, int& cc);
	bool flush(bool force);

	bool _hasAudio;
	Out _out;
	std::string _buf;
	int _patCc = 0, _pmtCc = 0, _videoCc = 0, _audioCc = 0, _tables = 0;
};

} // namespace ts
