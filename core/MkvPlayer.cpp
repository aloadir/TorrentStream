#include "MkvPlayer.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace ts {

std::string MkvPlayer::open(ByteSource& src) {
	std::string error = mkv.open(src);
	if (!error.empty()) return error;
	MkvTrack const* v = mkv.video();
	std::string c = v->codec;
	if (c != "V_MPEG4/ISO/AVC") {
		if (c.compare(0, 6, "V_MPEG") == 0 && c.find("HEVC") != std::string::npos) c = "H.265 (HEVC)";
		else if (c.compare(0, 2, "V_") == 0) c = c.substr(2);
		return "The iPad 2 cannot play this video format: " + c + ". Look for an H.264 (x264) version.";
	}
	h264 = readAvcC(v->priv);
	if (!h264.ok) return "The video information in this MKV file is damaged.";
	if (h264.bitDepth > 8 || h264.profile == 110)
		return "This video is 10-bit H.264, which the iPad 2 cannot play. Look for an 8-bit version.";
	if (h264.chroma != 1) return "This kind of H.264 video (4:2:2 or 4:4:4) cannot be played on the iPad 2.";
	if (v->encrypted || (v->compression >= 0 && v->compression != 3 && v->compression != 0))
		return "This MKV file is packed in a way that the app cannot read.";
	_frameNs = v->frameNs > 1000000 && v->frameNs < 1000000000 ? v->frameNs : 41708333;

	for (MkvTrack const& t : mkv.tracks) {
		if (t.kind != MkvTrack::Audio || !t.enabled || t.encrypted) continue;
		MkvAudio a;
		a.track = t.number;
		a.language = t.language;
		a.name = t.name;
		a.codec = t.codec.compare(0, 2, "A_") == 0 ? t.codec.substr(2) : t.codec;
		if (t.codec.compare(0, 5, "A_AAC") == 0) {
			a.aac = t.priv.size() >= 2 ? readAacConfig(t.priv) : makeAacInfo(int(t.rate), t.channels);
			if (!a.aac.ok) continue;
		} else if (AudioConverter::supported(t.codec)) {
			a.convert = true;
		} else {
			continue;
		}
		if (defaultAudio < 0 && t.isDefault) defaultAudio = int(audio.size());
		audio.push_back(a);
	}
	if (defaultAudio < 0 && !audio.empty()) defaultAudio = 0;
	return "";
}

std::string MkvPlayer::playlist() const {
	double longest = 1;
	for (MkvSegment const& s : mkv.segments) longest = std::max(longest, s.seconds);
	char line[80];
	snprintf(line, sizeof(line), "#EXT-X-TARGETDURATION:%d\n", int(std::ceil(longest)));
	std::string o = "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-PLAYLIST-TYPE:VOD\n";
	o += line;
	o += "#EXT-X-MEDIA-SEQUENCE:0\n";
	for (size_t i = 0; i < mkv.segments.size(); ++i) {
		snprintf(line, sizeof(line), "#EXTINF:%.5f,\n%u.ts\n", mkv.segments[i].seconds, unsigned(i));
		o += line;
	}
	return o + "#EXT-X-ENDLIST\n";
}

bool MkvPlayer::segment(ByteSource& src, size_t i, int audioIndex, TsWriter& out,
	std::function<void(MkvFrame&&)> const& onText) {
	if (i >= mkv.segments.size()) return false;
	MkvAudio const* a = audioIndex >= 0 && audioIndex < int(audio.size()) ? &audio[size_t(audioIndex)] : nullptr;
	int const videoTrack = mkv.video()->number;
	bool const lastOne = i + 1 == mkv.segments.size();

	std::unique_ptr<AudioConverter> converter;
	if (a && a->convert) {
		if (_converter && _converterAudio == audioIndex && _converterNext == i) converter = std::move(_converter);
		else {
			MkvTrack const* t = mkv.find(a->track);
			converter.reset(new AudioConverter);
			if (!converter->open(t->codec, t->priv, int(t->rate), t->channels, t->bits)) converter.reset();
		}
	}
	_converter.reset();
	AacInfo aac;
	if (a) aac = a->convert ? (converter ? converter->info() : makeAacInfo(48000, 2)) : a->aac;

	std::vector<VideoFrame> video;
	std::vector<AudioFrame> sound;
	double converting = 0;
	bool ok = mkv.readSegment(src, i, [&](MkvFrame&& f) {
		if (f.track == videoTrack) {
			VideoFrame v;
			v.pts = f.time;
			v.key = f.key;
			v.data = toAnnexB(h264, f.data, f.key);
			video.push_back(std::move(v));
		} else if (a && f.track == a->track) {
			if (a->convert) {
				if (!converter) return;
				auto t = std::chrono::steady_clock::now();
				converter->add(f.data, f.time, sound);
				converting += std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
				return;
			}
			if (f.data.empty() || f.data.size() > 8000) return;
			AudioFrame s;
			s.pts = f.time;
			s.data = std::move(f.data);
			sound.push_back(std::move(s));
		} else if (onText) {
			MkvTrack const* t = mkv.find(f.track);
			if (t && t->kind == MkvTrack::Subtitle) onText(std::move(f));
		}
	});
	if (!ok || video.empty()) return false;
	if (converter) {
		char line[120];
		snprintf(line, sizeof(line), "%s to AAC with the %s encoder: %.1f s of sound in %.2f s", a->codec.c_str(),
			converter->encoderName(), mkv.segments[i].seconds, converting);
		note = line;
		if (lastOne) converter->finish(sound);
		else { _converter = std::move(converter); _converterAudio = audioIndex; _converterNext = i + 1; }
	}
	setDecodingTimes(video, h264.reorder, _frameNs);
	return out.write(video, sound, aac);
}

} // namespace ts
