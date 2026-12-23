#include "Subtitles.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>

namespace ts {
namespace {

using std::int64_t;
using std::uint32_t;
using std::uint64_t;
size_t const kMaxCues = 100000;

struct Span {
	char const* p = nullptr;
	char const* end = nullptr;
	size_t size() const { return size_t(end - p); }
	uint32_t u16(size_t o) const {
		if (o + 2 > size()) return 0;
		auto u = reinterpret_cast<unsigned char const*>(p + o);
		return (uint32_t(u[0]) << 8) | u[1];
	}
	uint32_t u32(size_t o) const { return (u16(o) << 16) | u16(o + 2); }
	uint64_t u64(size_t o) const { return (uint64_t(u32(o)) << 32) | u32(o + 4); }
	explicit operator bool() const { return p != nullptr; }
};

// Calls f(type, body, start-of-box) for each box in s.
template <class F> void eachBox(Span s, F f) {
	while (s.size() >= 8) {
		uint64_t size = s.u32(0);
		size_t header = 8;
		if (size == 1) { size = s.u64(8); header = 16; }
		if (size == 0) size = s.size();
		if (size < header || size > s.size()) return;
		f(std::string(s.p + 4, 4), Span{s.p + header, s.p + size}, s.p);
		s.p += size;
	}
}

Span child(Span s, char const* type) {
	Span out;
	eachBox(s, [&](std::string const& t, Span b, char const*) { if (!out && t == type) out = b; });
	return out;
}

bool validUtf8(std::string const& s) {
	size_t i = 0;
	while (i < s.size()) {
		unsigned char c = (unsigned char)s[i];
		int n = c < 0x80 ? 0 : (c >= 0xC2 && c < 0xE0) ? 1 : (c >= 0xE0 && c < 0xF0) ? 2 : (c >= 0xF0 && c < 0xF5) ? 3 : -1;
		if (n < 0 || i + size_t(n) >= s.size() + (n == 0 ? 1 : 0)) return false;
		for (int k = 1; k <= n; ++k) if (((unsigned char)s[i + size_t(k)] & 0xC0) != 0x80) return false;
		i += size_t(n) + 1;
	}
	return true;
}

void putUtf8(std::string& o, uint32_t c) {
	if (c < 0x80) o += char(c);
	else if (c < 0x800) { o += char(0xC0 | (c >> 6)); o += char(0x80 | (c & 63)); }
	else if (c < 0x10000) { o += char(0xE0 | (c >> 12)); o += char(0x80 | ((c >> 6) & 63)); o += char(0x80 | (c & 63)); }
	else { o += char(0xF0 | (c >> 18)); o += char(0x80 | ((c >> 12) & 63)); o += char(0x80 | ((c >> 6) & 63)); o += char(0x80 | (c & 63)); }
}

// Any of the usual encodings -> UTF-8.
std::string toUtf8(std::string const& s) {
	auto b = [&](size_t i) { return uint32_t((unsigned char)s[i]); };
	if (s.size() >= 2 && ((b(0) == 0xFF && b(1) == 0xFE) || (b(0) == 0xFE && b(1) == 0xFF))) {
		bool le = b(0) == 0xFF;
		auto unit = [&](size_t i) { return le ? b(i) | (b(i + 1) << 8) : (b(i) << 8) | b(i + 1); };
		std::string o;
		for (size_t i = 2; i + 1 < s.size(); i += 2) {
			uint32_t c = unit(i);
			if (c >= 0xD800 && c < 0xDC00 && i + 3 < s.size()) {
				c = 0x10000 + ((c - 0xD800) << 10) + (unit(i + 2) - 0xDC00);
				i += 2;
			}
			putUtf8(o, c);
		}
		return o;
	}
	if (s.compare(0, 3, "\xEF\xBB\xBF") == 0) return s.substr(3);
	if (validUtf8(s)) return s;
	// Old Windows files (Portuguese, Spanish, English...).
	static uint32_t const cp1252[32] = {0x20AC, 0x81, 0x201A, 0x192, 0x201E, 0x2026, 0x2020, 0x2021, 0x2C6, 0x2030,
		0x160, 0x2039, 0x152, 0x8D, 0x17D, 0x8F, 0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
		0x2DC, 0x2122, 0x161, 0x203A, 0x153, 0x9D, 0x17E, 0x178};
	std::string o;
	for (size_t i = 0; i < s.size(); ++i) putUtf8(o, b(i) >= 0x80 && b(i) < 0xA0 ? cp1252[b(i) - 0x80] : b(i));
	return o;
}

// Removes <i>, <font ...>, {\an8} and spare spaces; keeps the line breaks.
std::string clean(std::string const& s) {
	std::string o;
	for (size_t i = 0; i < s.size(); ++i) {
		char c = s[i];
		if (c == '<' && i + 1 < s.size() && (s[i + 1] == '/' || (s[i + 1] >= 'a' && s[i + 1] <= 'z') || (s[i + 1] >= 'A' && s[i + 1] <= 'Z'))) {
			size_t e = s.find('>', i);
			if (e != std::string::npos) { i = e; continue; }
		}
		if (c == '{' && i + 1 < s.size() && s[i + 1] == '\\') {
			size_t e = s.find('}', i);
			if (e != std::string::npos) { i = e; continue; }
		}
		if (c == '\r' || c == '\0') continue;
		o += c;
	}
	size_t a = o.find_first_not_of(" \t\n"), z = o.find_last_not_of(" \t\n");
	return a == std::string::npos ? "" : o.substr(a, z - a + 1);
}

bool readTrack(Span trak, double movieScale, TextTrack& out, uint32_t& id) {
	Span mdia = child(trak, "mdia");
	Span hdlr = child(mdia, "hdlr"), mdhd = child(mdia, "mdhd"), tkhd = child(trak, "tkhd");
	Span stbl = child(child(mdia, "minf"), "stbl"), stsd = child(stbl, "stsd");
	if (hdlr.size() < 12 || mdhd.size() < 22 || stsd.size() < 16 || !tkhd) return false;
	std::string handler(hdlr.p + 8, 4);
	if (handler != "sbtl" && handler != "text" && handler != "subt" && handler != "subp") return false;
	id = tkhd.u32(tkhd.p[0] == 1 ? 20 : 12);

	out.codec.assign(stsd.p + 12, 4);
	out.supported = out.codec == "tx3g" || out.codec == "text" || out.codec == "wvtt";

	bool v1 = mdhd.p[0] == 1;
	double scale = mdhd.u32(v1 ? 20 : 12);
	uint32_t l = mdhd.u16(v1 ? 32 : 20);
	if (l >= 0x400 && l < 0x7FFF)
		for (int s : {10, 5, 0}) out.language += char(0x60 + ((l >> s) & 31));
	if (out.language == "und") out.language.clear();
	Span elng = child(mdia, "elng"); // "pt-BR" and the like
	if (elng.size() > 5) out.language = std::string(elng.p + 4, strnlen(elng.p + 4, elng.size() - 4));

	Span name = child(child(trak, "udta"), "name");
	if (name) out.name = clean(toUtf8(std::string(name.p, name.size())));
	if (out.name.empty() && hdlr.size() > 24) {
		out.name = clean(toUtf8(std::string(hdlr.p + 24, strnlen(hdlr.p + 24, hdlr.size() - 24))));
		if (out.name.find("andler") != std::string::npos || out.name.find("Media") != std::string::npos
			|| out.name.find("GPAC") != std::string::npos || out.name.find('@') != std::string::npos) out.name.clear();
	}
	if (!out.supported || scale <= 0) return true;

	// A track can start later than the video, or skip its first moments.
	double shift = 0;
	Span elst = child(child(trak, "edts"), "elst");
	if (elst.size() >= 8) {
		bool e1 = elst.p[0] == 1;
		size_t o = 8, step = e1 ? 20 : 12;
		for (uint32_t i = 0; i < elst.u32(4) && o + step <= elst.size(); ++i, o += step) {
			double dur = e1 ? double(elst.u64(o)) : double(elst.u32(o));
			int64_t media = e1 ? int64_t(elst.u64(o + 8)) : int64_t(std::int32_t(elst.u32(o + 4)));
			if (media >= 0) { shift -= double(media) / scale; break; }
			if (movieScale > 0) shift += dur / movieScale;
		}
	}

	Span stts = child(stbl, "stts"), stsc = child(stbl, "stsc"), stsz = child(stbl, "stsz");
	Span stco = child(stbl, "stco"), co64 = child(stbl, "co64");
	uint32_t count = stsz.u32(8), fixed = stsz.u32(4);
	if (count > kMaxCues || (fixed == 0 && stsz.size() < 12 + size_t(count) * 4)) return true;
	out.cues.resize(count);

	size_t n = 0;
	uint64_t t = 0;
	for (uint32_t i = 0; i < stts.u32(4) && n < count; ++i) {
		uint32_t c = stts.u32(8 + i * 8), d = stts.u32(12 + i * 8);
		if (8 + size_t(i) * 8 + 8 > stts.size()) break;
		for (uint32_t k = 0; k < c && n < count; ++k, ++n) {
			out.cues[n].start = double(t) / scale + shift;
			t += d;
			out.cues[n].end = double(t) / scale + shift;
		}
	}
	out.cues.resize(n);

	Span co = co64 ? co64 : stco;
	uint32_t chunks = co.u32(4), runs = stsc.u32(4), run = 0;
	size_t s = 0;
	for (uint32_t c = 1; c <= chunks && s < n; ++c) {
		if (8 + size_t(c) * (co64 ? 8 : 4) > co.size()) break;
		while (run + 1 < runs && stsc.u32(8 + (run + 1) * 12) <= c && 8 + size_t(run + 2) * 12 <= stsc.size()) ++run;
		int64_t pos = co64 ? int64_t(co.u64(8 + (c - 1) * 8)) : int64_t(co.u32(8 + (c - 1) * 4));
		for (uint32_t k = stsc.u32(12 + run * 12); k > 0 && s < n; --k, ++s) {
			out.cues[s].offset = pos;
			out.cues[s].size = int(fixed ? fixed : stsz.u32(12 + s * 4));
			pos += out.cues[s].size;
		}
	}
	out.cues.resize(s);
	// Two bytes or less is just an empty gap between two lines.
	out.cues.erase(std::remove_if(out.cues.begin(), out.cues.end(), [](Cue const& c) {
		return c.size <= 2 || c.size > 65536 || c.end <= c.start; }), out.cues.end());
	return true;
}

bool parseTime(char const*& p, double& out) {
	int h = 0, m = 0, s = 0, ms = 0, used = 0;
	if (sscanf(p, " %d:%d:%d%*1[,.]%d%n", &h, &m, &s, &ms, &used) < 4) return false;
	out = h * 3600 + m * 60 + s + ms / 1000.0;
	p += used;
	return true;
}

} // namespace

std::vector<TextTrack> findTextTracks(std::string const& moov) {
	std::vector<std::pair<uint32_t, TextTrack>> found;
	std::set<uint32_t> chapters;
	std::vector<TextTrack> out;
	if (moov.size() < 8) return out;
	Span box{moov.data(), moov.data() + moov.size()};
	Span body;
	eachBox(box, [&](std::string const& t, Span b, char const*) { if (t == "moov") body = b; });
	Span mvhd = child(body, "mvhd");
	double scale = mvhd.size() > 24 ? mvhd.u32(mvhd.p[0] == 1 ? 20 : 12) : 0;
	eachBox(body, [&](std::string const& type, Span b, char const* start) {
		if (type != "trak") return;
		Span chap = child(child(b, "tref"), "chap");
		for (size_t o = 0; o + 4 <= chap.size(); o += 4) chapters.insert(chap.u32(o));
		TextTrack t;
		uint32_t id = 0;
		if (!readTrack(b, scale, t, id)) return;
		t.typeOffset = start - moov.data() + 4;
		found.emplace_back(id, std::move(t));
	});
	for (auto& f : found)
		if (!chapters.count(f.first) && (!f.second.supported || !f.second.cues.empty())) out.push_back(std::move(f.second));
	return out;
}

std::vector<std::string> describeTracks(std::string const& moov) {
	std::vector<std::string> out;
	Span body = child(Span{moov.data(), moov.data() + moov.size()}, "moov");
	eachBox(body, [&](std::string const& type, Span b, char const*) {
		if (type != "trak" || out.size() >= 60) return;
		Span mdia = child(b, "mdia"), hdlr = child(mdia, "hdlr"), mdhd = child(mdia, "mdhd");
		Span stbl = child(child(mdia, "minf"), "stbl"), stsd = child(stbl, "stsd"), stsz = child(stbl, "stsz");
		std::string kind = hdlr.size() >= 12 ? std::string(hdlr.p + 8, 4) : "?";
		std::string codec = stsd.size() >= 16 ? std::string(stsd.p + 12, 4) : "?";
		std::string lang;
		uint32_t l = mdhd.size() >= 22 ? mdhd.u16(mdhd.p[0] == 1 ? 32 : 20) : 0;
		if (l >= 0x400 && l < 0x7FFF) for (int s : {10, 5, 0}) lang += char(0x60 + ((l >> s) & 31));
		std::string line = kind + " " + codec + " " + lang + ", " + std::to_string(stsz.u32(8)) + " samples";
		for (char& c : line) if ((unsigned char)c < 32 || (unsigned char)c > 126) c = '?';
		out.push_back(line);
	});
	return out;
}

std::string cleanSubtitle(std::string const& text) { return clean(toUtf8(text)); }

std::string decodeSample(std::string const& codec, std::string const& data) {
	Span s{data.data(), data.data() + data.size()};
	if (codec == "wvtt") {
		std::string o;
		eachBox(s, [&](std::string const& t, Span b, char const*) {
			Span payload = t == "vttc" ? child(b, "payl") : Span();
			if (!payload) return;
			if (!o.empty()) o += '\n';
			o += clean(std::string(payload.p, payload.size()));
		});
		return o;
	}
	size_t n = std::min<size_t>(s.u16(0), data.size() < 2 ? 0 : data.size() - 2);
	return n ? clean(toUtf8(data.substr(2, n))) : "";
}

std::vector<Cue> parseSrt(std::string const& file) {
	std::vector<Cue> out;
	std::string s = toUtf8(file);
	s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
	std::vector<std::string> lines;
	for (size_t a = 0; a <= s.size();) {
		size_t e = s.find('\n', a);
		if (e == std::string::npos) e = s.size();
		lines.push_back(s.substr(a, e - a));
		a = e + 1;
	}
	auto times = [&](size_t i, double& a, double& b) {
		if (i >= lines.size() || lines[i].find("-->") == std::string::npos) return false;
		char const* p = lines[i].c_str();
		if (!parseTime(p, a)) return false;
		p = strstr(p, "-->");
		if (!p) return false;
		p += 3;
		return parseTime(p, b);
	};
	for (size_t i = 0; i < lines.size() && out.size() < kMaxCues; ++i) {
		Cue c;
		if (!times(i, c.start, c.end)) continue;
		std::string text;
		double x, y;
		size_t k = i + 1;
		// The text ends at an empty line, or right before the next number + time.
		for (; k < lines.size() && !lines[k].empty(); ++k) {
			if (times(k, x, y) || (times(k + 1, x, y) && lines[k].find_first_not_of("0123456789 ") == std::string::npos)) break;
			text += lines[k] + "\n";
		}
		i = k - 1;
		c.text = clean(text);
		c.loaded = true;
		if (!c.text.empty() && c.end > c.start) out.push_back(c);
	}
	std::stable_sort(out.begin(), out.end(), [](Cue const& a, Cue const& b) { return a.start < b.start; });
	return out;
}

} // namespace ts
