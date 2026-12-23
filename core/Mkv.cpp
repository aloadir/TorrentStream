#include "Mkv.hpp"
#include "Subtitles.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <zlib.h>

namespace ts {
namespace {

using std::int64_t;
using std::uint32_t;
using std::uint64_t;

int64_t const kUnknown = -1;
int64_t const kMaxBlock = 32 << 20;

enum Id : uint32_t {
	Ebml = 0x1A45DFA3, SegmentId = 0x18538067, SeekHead = 0x114D9B74, Seek = 0x4DBB, SeekID = 0x53AB, SeekPos = 0x53AC,
	Info = 0x1549A966, TimeScale = 0x2AD7B1, Duration = 0x4489,
	Tracks = 0x1654AE6B, TrackEntry = 0xAE, TrackNumber = 0xD7, TrackType = 0x83, CodecID = 0x86, CodecPrivate = 0x63A2,
	Language = 0x22B59C, LanguageBcp = 0x22B59D, Name = 0x536E, FlagEnabled = 0xB9, FlagDefault = 0x88, FlagForced = 0x55AA,
	DefaultDuration = 0x23E383, CodecDelay = 0x56AA, VideoId = 0xE0, PixelWidth = 0xB0, PixelHeight = 0xBA, AudioId = 0xE1, Rate = 0xB5,
	Channels = 0x9F, BitDepth = 0x6264, Encodings = 0x6D80, Encoding = 0x6240, EncType = 0x5033, Compression = 0x5034,
	CompAlgo = 0x4254, CompSettings = 0x4255, EncScope = 0x5032,
	Cues = 0x1C53BB6B, CuePoint = 0xBB, CueTime = 0xB3, CueTrackPositions = 0xB7, CueTrack = 0xF7, CueCluster = 0xF1,
	Cluster = 0x1F43B675, ClusterTime = 0xE7, SimpleBlock = 0xA3, BlockGroup = 0xA0, Block = 0xA1, BlockDuration = 0x9B,
	ReferenceBlock = 0xFB
};

unsigned at(char const* p) { return (unsigned char)*p; }

// EBML number. Returns its length in bytes, 0 if damaged. `keep` leaves the marker bit (IDs).
int vint(char const* p, char const* end, bool keep, int64_t& out) {
	if (p >= end || at(p) == 0) return 0;
	int n = 1;
	unsigned mask = 0x80;
	while (!(at(p) & mask)) { mask >>= 1; ++n; }
	if (end - p < n) return 0;
	uint64_t v = keep ? at(p) : at(p) & (mask - 1);
	bool ones = (at(p) & (mask - 1)) == mask - 1;
	for (int i = 1; i < n; ++i) { v = (v << 8) | at(p + i); ones = ones && at(p + i) == 0xFF; }
	out = !keep && ones ? kUnknown : int64_t(v);
	return n;
}

struct Item { uint32_t id; char const* p; char const* end; };

uint64_t number(Item const& e) {
	uint64_t v = 0;
	for (char const* p = e.p; p < e.end && e.end - e.p <= 8; ++p) v = (v << 8) | at(p);
	return v;
}
double real(Item const& e) {
	uint64_t v = number(e);
	if (e.end - e.p == 4) { uint32_t w = uint32_t(v); float f; memcpy(&f, &w, 4); return f; }
	if (e.end - e.p == 8) { double d; memcpy(&d, &v, 8); return d; }
	return 0;
}
std::string text(Item const& e) {
	std::string s(e.p, e.end);
	return s.substr(0, s.find('\0'));
}

template <class F> void each(char const* p, char const* end, F f) {
	while (p < end) {
		int64_t id = 0, size = 0;
		int a = vint(p, end, true, id);
		if (!a || a > 4) return;
		int b = vint(p + a, end, false, size);
		if (!b) return;
		p += a + b;
		if (size == kUnknown || size > end - p) size = end - p;
		f(Item{uint32_t(id), p, p + size});
		p += size;
	}
}

// Reads forward through the source, a little at a time.
class Cursor {
public:
	Cursor(ByteSource& s, int64_t pos, int64_t chunk) : _s(s), _pos(pos), _chunk(chunk) {}
	int64_t pos() const { return _pos; }
	bool stopped() const { return _stopped; }
	void go(int64_t pos) { _pos = pos; }

	bool take(int64_t n, std::string& out) {
		char const* p = look(n);
		if (!p) return false;
		out.assign(p, size_t(n));
		_pos += n;
		return true;
	}

	// The header of the next element; leaves the cursor at its contents.
	bool header(uint32_t& id, int64_t& size) {
		int64_t left = _s.size() - _pos;
		if (left < 2) return false;
		int64_t n = std::min<int64_t>(12, left), i = 0;
		char const* p = look(n);
		if (!p) return false;
		int a = vint(p, p + n, true, i);
		if (!a || a > 4) return false;
		int b = vint(p + a, p + n, false, size);
		if (!b) return false;
		id = uint32_t(i);
		_pos += a + b;
		return true;
	}

private:
	char const* look(int64_t n) {
		if (n < 0 || _pos < 0 || _pos + n > _s.size()) return nullptr;
		int64_t end = _start + int64_t(_buf.size());
		if (_pos < _start || _pos > end) { _buf.clear(); _start = end = _pos; }
		if (_pos + n > end) {
			_buf.erase(0, size_t(_pos - _start));
			_start = _pos;
			int64_t have = int64_t(_buf.size());
			int64_t want = std::min(std::max(n - have, _chunk), _s.size() - _start - have);
			std::string more;
			if (!_s.read(_start + have, want, more) || int64_t(more.size()) != want) { _stopped = true; return nullptr; }
			_buf += more;
		}
		return _buf.data() + (_pos - _start);
	}

	ByteSource& _s;
	int64_t _pos, _chunk, _start = 0;
	std::string _buf;
	bool _stopped = false;
};

void readTrack(Item const& entry, MkvTrack& t) {
	std::string bcp;
	t.language = "eng"; // what the format says when it is missing
	each(entry.p, entry.end, [&](Item const& e) {
		switch (e.id) {
			case TrackNumber: t.number = int(number(e)); break;
			case TrackType: t.kind = int(number(e)); break;
			case CodecID: t.codec = text(e); break;
			case CodecPrivate: t.priv.assign(e.p, e.end); break;
			case Language: t.language = text(e); break;
			case LanguageBcp: bcp = text(e); break;
			case Name: t.name = text(e); break;
			case FlagEnabled: t.enabled = number(e) != 0; break;
			case FlagDefault: t.isDefault = number(e) != 0; break;
			case FlagForced: t.forced = number(e) != 0; break;
			case DefaultDuration: t.frameNs = int64_t(std::min<uint64_t>(number(e), 10000000000ull)); break;
			case CodecDelay: t.delayNs = int64_t(std::min<uint64_t>(number(e), 500000000ull)); break;
			case VideoId: each(e.p, e.end, [&](Item const& v) {
				if (v.id == PixelWidth) t.width = int(number(v));
				if (v.id == PixelHeight) t.height = int(number(v)); }); break;
			case AudioId: each(e.p, e.end, [&](Item const& v) {
				if (v.id == Rate) t.rate = real(v);
				if (v.id == Channels) t.channels = int(number(v));
				if (v.id == BitDepth) t.bits = int(number(v)); }); break;
			case Encodings: each(e.p, e.end, [&](Item const& enc) {
				if (enc.id != Encoding) return;
				int scope = 1, algo = 0;
				bool encrypted = false;
				std::string settings;
				each(enc.p, enc.end, [&](Item const& v) {
					if (v.id == EncScope) scope = int(number(v));
					if (v.id == EncType) encrypted = number(v) == 1;
					if (v.id == Compression) each(v.p, v.end, [&](Item const& c) {
						if (c.id == CompAlgo) algo = int(number(c));
						if (c.id == CompSettings) settings.assign(c.p, c.end); });
				});
				if (encrypted) t.encrypted = true;
				else if (scope & 1) { t.compression = algo; t.removedHeader = settings; } }); break;
			default: break;
		}
	});
	if (!bcp.empty()) t.language = bcp;
	if (t.language == "und") t.language.clear();
	if (!(t.rate >= 1000 && t.rate <= 768000)) t.rate = 48000;
}

// Splits a block into frames ("lacing").
bool unlace(char const* p, char const* end, int lacing, std::vector<std::string>& out) {
	out.clear();
	if (lacing == 0) { out.emplace_back(p, end); return true; }
	if (p >= end) return false;
	int count = int(at(p++)) + 1;
	std::vector<int64_t> sizes;
	if (lacing == 2) {
		if ((end - p) % count) return false;
		sizes.assign(size_t(count), (end - p) / count);
	} else {
		int64_t total = 0, last = 0;
		for (int i = 0; i + 1 < count; ++i) {
			int64_t s = 0;
			if (lacing == 1) {
				unsigned b;
				do { if (p >= end) return false; b = at(p++); s += b; } while (b == 255);
			} else {
				int n = vint(p, end, false, s);
				if (!n || s == kUnknown) return false;
				if (i > 0) s = last + s - ((int64_t(1) << (7 * n - 1)) - 1);
				p += n;
			}
			if (s < 0 || s > end - p) return false;
			last = s;
			total += s;
			sizes.push_back(s);
		}
		if (total > end - p) return false;
		sizes.push_back(end - p - total);
	}
	for (int64_t s : sizes) { out.emplace_back(p, p + s); p += s; }
	return true;
}

} // namespace

MkvTrack const* Mkv::find(int n) const {
	for (MkvTrack const& t : tracks) if (t.number == n) return &t;
	return nullptr;
}

MkvTrack const* Mkv::video() const {
	for (MkvTrack const& t : tracks) if (t.kind == MkvTrack::Video) return &t;
	return nullptr;
}

bool Mkv::unpack(MkvTrack const& t, std::string& data) const {
	if (t.compression < 0) return true;
	if (t.compression == 3) { data.insert(0, t.removedHeader); return true; }
	if (t.compression != 0) return false;
	z_stream z;
	memset(&z, 0, sizeof(z));
	if (inflateInit(&z) != Z_OK) return false;
	std::string out;
	char buf[16384];
	z.next_in = reinterpret_cast<Bytef*>(&data[0]);
	z.avail_in = uInt(data.size());
	int r;
	do {
		z.next_out = reinterpret_cast<Bytef*>(buf);
		z.avail_out = sizeof(buf);
		r = inflate(&z, Z_NO_FLUSH);
		out.append(buf, sizeof(buf) - z.avail_out);
	} while (r == Z_OK && out.size() < size_t(kMaxBlock) && (z.avail_in || !z.avail_out));
	inflateEnd(&z);
	if (r != Z_STREAM_END) return false;
	data.swap(out);
	return true;
}

std::string Mkv::open(ByteSource& src) {
	std::string const damaged = "This MKV file is damaged or incomplete.";
	Cursor c(src, 0, 32 * 1024);
	uint32_t id;
	int64_t size;
	if (!c.header(id, size)) return c.stopped() ? "stopped" : damaged;
	if (id != Ebml || size < 0 || size > 4096) return "This file is named MKV but it is not a real MKV video.";
	c.go(c.pos() + size);
	if (!c.header(id, size) || id != SegmentId) return c.stopped() ? "stopped" : damaged;
	int64_t const base = c.pos(), end = size == kUnknown ? src.size() : std::min(src.size(), base + size);

	int64_t infoAt = 0, tracksAt = 0, cuesAt = 0;
	std::vector<int64_t> heads;
	bool gotInfo = false, gotTracks = false, gotCues = false;
	struct Cue { int64_t time, cluster; int track; };
	std::vector<Cue> cues;
	double duration = 0;

	// Reads one of the header elements, whose contents start at the cursor.
	auto parse = [&](uint32_t what, int64_t len) -> bool {
		if (len < 0 || len > (24 << 20)) return false;
		std::string s;
		if (!c.take(len, s)) return false;
		char const *p = s.data(), *e = p + s.size();
		if (what == SeekHead) each(p, e, [&](Item const& k) {
			if (k.id != Seek) return;
			uint32_t target = 0;
			int64_t where = 0;
			each(k.p, k.end, [&](Item const& v) {
				if (v.id == SeekID) target = uint32_t(number(v));
				if (v.id == SeekPos) where = int64_t(number(v)); });
			if (where <= 0 || where >= src.size() - base) return;
			where += base;
			if (target == Info) infoAt = where;
			if (target == Tracks) tracksAt = where;
			if (target == Cues) cuesAt = where;
			if (target == SeekHead && heads.size() < 4) heads.push_back(where); });
		if (what == Info) { gotInfo = true; each(p, e, [&](Item const& v) {
			if (v.id == TimeScale && number(v) > 0 && number(v) <= 1000000000ull) _scale = int64_t(number(v));
			if (v.id == Duration) duration = real(v); }); }
		if (what == Tracks) { gotTracks = true; each(p, e, [&](Item const& v) {
			if (v.id != TrackEntry || tracks.size() >= 200) return;
			tracks.emplace_back();
			readTrack(v, tracks.back()); }); }
		if (what == Cues) { gotCues = true; each(p, e, [&](Item const& v) {
			if (v.id != CuePoint) return;
			int64_t time = 0;
			each(v.p, v.end, [&](Item const& w) {
				if (w.id == CueTime) time = int64_t(number(w));
				if (w.id != CueTrackPositions) return;
				Cue q{time, 0, 0};
				each(w.p, w.end, [&](Item const& x) {
					if (x.id == CueTrack) q.track = int(number(x));
					if (x.id == CueCluster) q.cluster = int64_t(number(x)); });
				if (q.cluster >= 0 && q.cluster < end - base) { q.cluster += base; cues.push_back(q); }
			}); }); }
		return true;
	};

	// Everything up to the first cluster. Attachments (fonts) are jumped over, not downloaded.
	for (int i = 0; i < 200 && c.pos() < end; ++i) {
		int64_t start = c.pos();
		if (!c.header(id, size)) break;
		if (id == Cluster) { firstCluster = start; break; }
		int64_t next = size == kUnknown ? end : c.pos() + size;
		if (id == SeekHead || (id == Info && !gotInfo) || (id == Tracks && !gotTracks) || (id == Cues && !gotCues))
			if (!parse(id, size)) return c.stopped() ? "stopped" : damaged;
		c.go(next);
	}
	if (c.stopped()) return "stopped";

	auto jump = [&](int64_t where, uint32_t what) {
		c.go(where);
		return c.header(id, size) && id == what && parse(what, size);
	};
	for (size_t i = 0; i < heads.size(); ++i) if (!gotCues && !cuesAt) jump(heads[i], SeekHead);
	if (!gotInfo && infoAt) jump(infoAt, Info);
	if (!gotTracks && tracksAt) jump(tracksAt, Tracks);
	if (!gotCues && cuesAt) jump(cuesAt, Cues);
	if (c.stopped()) return "stopped";
	if (!gotTracks || !firstCluster) return damaged;
	MkvTrack const* v = video();
	if (!v) return "There is no video in this MKV file.";

	std::map<int64_t, int64_t> points; // time -> cluster
	for (Cue const& q : cues)
		if (q.track == v->number && q.time >= 0 && q.time < INT64_MAX / _scale) points.emplace(q.time * _scale, q.cluster);
	if (points.empty()) return "This MKV file has no index, so it cannot be streamed.";

	seconds = duration > 0 && duration < 1e15 ? duration * double(_scale) / 1e9 : 0;
	double lastCue = double(points.rbegin()->first) / 1e9;
	if (!(seconds > lastCue && seconds < lastCue + 3600)) seconds = lastCue + 5;

	// Segments of about 5 seconds.
	int64_t previous = 0;
	for (auto const& p : points) {
		if (p.second < firstCluster || p.second < previous) continue; // a wrong index entry
		if (!segments.empty() && p.first - segments.back().time < 4500000000ll) continue;
		segments.push_back({segments.empty() ? firstCluster : p.second, p.first, 0});
		previous = p.second;
	}
	for (size_t i = 0; i < segments.size(); ++i) {
		double a = double(segments[i].time) / 1e9;
		double b = i + 1 < segments.size() ? double(segments[i + 1].time) / 1e9 : seconds;
		segments[i].seconds = std::max(0.05, b - a);
	}
	if (segments.empty()) return damaged;
	// Subtitles can make the file "longer" than its video: do not wait for pictures that never come.
	double longest = 12;
	for (size_t i = 0; i + 1 < segments.size(); ++i) longest = std::max(longest, segments[i].seconds);
	segments.back().seconds = std::min(segments.back().seconds, longest);
	return "";
}

bool Mkv::readSegment(ByteSource& src, size_t index, std::function<void(MkvFrame&&)> const& onFrame) const {
	MkvTrack const* v = video();
	if (index >= segments.size() || !v) return false;
	// The same test ends one segment and begins the next one.
	int64_t const from = index == 0 ? INT64_MIN : segments[index].time - _scale;
	int64_t const to = index + 1 < segments.size() ? segments[index + 1].time - _scale : INT64_MAX;
	bool inside = false, done = false;
	int64_t clusterTime = 0;
	std::vector<std::string> frames;

	auto block = [&](char const* p, char const* e, bool simple, bool key, int64_t duration) {
		int64_t number = 0;
		int n = vint(p, e, false, number);
		if (!n || e - p < n + 3) return;
		MkvTrack const* t = find(int(number));
		if (!t) return;
		int rel = std::int16_t((at(p + n) << 8) | at(p + n + 1));
		unsigned flags = at(p + n + 2);
		if (simple) key = (flags & 0x80) != 0;
		int64_t time = (clusterTime + rel) * _scale;
		if (t == v && key) {
			if (time >= to) { done = true; return; }
			if (time >= from) inside = true;
		}
		// Sound can come a little before the first picture of the file: keep it.
		if (!inside && !(index == 0 && t != v)) return;
		if (t->encrypted || !unlace(p + n + 3, e, (flags >> 1) & 3, frames)) return;
		int64_t step = t->frameNs;
		if (!step && frames.size() > 1 && duration) step = duration / int64_t(frames.size());
		if (!step && t->codec.compare(0, 5, "A_AAC") == 0) step = int64_t(1024e9 / t->rate);
		for (size_t i = 0; i < frames.size(); ++i) {
			MkvFrame f;
			if (!unpack(*t, frames[i])) continue;
			f.track = t->number;
			f.time = time + int64_t(i) * step - (t->kind == MkvTrack::Audio ? t->delayNs : 0);
			f.duration = frames.size() == 1 && duration ? duration : step;
			f.key = key;
			f.data.swap(frames[i]);
			onFrame(std::move(f));
		}
	};

	Cursor c(src, segments[index].cluster, 256 * 1024);
	std::string data;
	uint32_t id;
	int64_t size;
	while (!done && c.pos() < src.size()) {
		if (!c.header(id, size)) return !c.stopped() && inside;
		if (id == Cluster) { clusterTime = 0; continue; } // go inside
		if (size == kUnknown) return inside;
		if (id == ClusterTime || id == SimpleBlock || id == BlockGroup) {
			if (size > kMaxBlock || !c.take(size, data)) return !c.stopped() && inside;
			char const *p = data.data(), *e = p + data.size();
			if (id == ClusterTime) {
				uint64_t t = number(Item{id, p, e});
				clusterTime = int64_t(std::min<uint64_t>(t, uint64_t(INT64_MAX / _scale / 4)));
			}
			if (id == SimpleBlock) block(p, e, true, false, 0);
			if (id == BlockGroup) {
				Item b{0, nullptr, nullptr};
				bool key = true;
				int64_t duration = 0;
				each(p, e, [&](Item const& x) {
					if (x.id == Block) b = x;
					if (x.id == ReferenceBlock) key = false;
					if (x.id == BlockDuration) duration = int64_t(std::min<uint64_t>(number(x), 100000000)) * _scale; });
				if (b.p) block(b.p, b.end, false, key, duration);
			}
		} else {
			c.go(c.pos() + size); // void, tags, position...
		}
	}
	return inside;
}

bool mkvSubtitleSupported(std::string const& c) {
	return c == "S_TEXT/UTF8" || c == "S_TEXT/ASCII" || c == "S_TEXT/ASS" || c == "S_TEXT/SSA" || c == "S_ASS" || c == "S_SSA"
		|| c == "S_TEXT/WEBVTT";
}

std::string mkvSubtitleText(std::string const& codec, std::string const& data, bool& positioned) {
	positioned = false;
	if (codec.find("ASS") == std::string::npos && codec.find("SSA") == std::string::npos) return cleanSubtitle(data);
	// ReadOrder, Layer, Style, Name, MarginL, MarginR, MarginV, Effect, Text
	size_t p = 0;
	for (int i = 0; i < 8; ++i) {
		p = data.find(',', p);
		if (p == std::string::npos) return "";
		++p;
	}
	std::string out;
	for (size_t i = p; i < data.size(); ++i) {
		char c = data[i];
		if (c == '{') {
			size_t e = data.find('}', i);
			if (e != std::string::npos) {
				std::string tags = data.substr(i, e - i);
				for (size_t k = tags.find("\\p"); k != std::string::npos; k = tags.find("\\p", k + 1))
					if (k + 2 < tags.size() && tags[k + 2] >= '1' && tags[k + 2] <= '9') return ""; // a drawing, not text
				if (tags.find("\\pos") != std::string::npos || tags.find("\\move") != std::string::npos) positioned = true;
				i = e;
				continue;
			}
		}
		if (c == '\\' && i + 1 < data.size()) {
			char n = data[i + 1];
			if (n == 'N' || n == 'n') { out += '\n'; ++i; continue; }
			if (n == 'h') { out += ' '; ++i; continue; }
		}
		out += c;
	}
	return cleanSubtitle(out);
}

} // namespace ts
