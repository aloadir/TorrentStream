// Finds and reads subtitles: text tracks inside an MP4, and .srt files.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ts {

struct Cue {
	double start = 0, end = 0;     // seconds
	std::int64_t offset = 0;       // where the text is inside the MP4 file
	int size = 0;
	bool loaded = false;
	bool positioned = false;       // a sign on the picture, not dialogue
	std::string text;
};

struct TextTrack {
	std::string codec;             // tx3g, text, wvtt, stpp...
	std::string language;          // "por", "pt-BR"... may be empty
	std::string name;
	bool supported = false;
	std::int64_t typeOffset = 0;   // position of the 'trak' box name inside the moov
	std::vector<Cue> cues;
};

// `moov` is the whole box, header included.
std::vector<TextTrack> findTextTracks(std::string const& moov);
// One line per track of any kind (video, audio, text...), for the log.
std::vector<std::string> describeTracks(std::string const& moov);
// Turns the bytes of one sample into plain text.
std::string decodeSample(std::string const& codec, std::string const& data);
// Any encoding to UTF-8, without <i>, {\\an8} and the like.
std::string cleanSubtitle(std::string const& text);
std::vector<Cue> parseSrt(std::string const& file);

} // namespace ts
