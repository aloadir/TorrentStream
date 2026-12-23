#include "TsWriter.hpp"

#include <algorithm>
#include <cstring>

namespace ts {
namespace {

using std::int64_t;
using std::uint32_t;
int const kPmt = 0x1000, kVideo = 0x100, kAudio = 0x101;
int const kRates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};

// 90 kHz clock, moved 10 seconds forward so that nothing is negative.
int64_t ticks(int64_t ns) { return (ns / 1000 * 9 / 100 + 900000) & 0x1FFFFFFFFll; }

struct Bits {
	std::string const& s;
	size_t pos = 0;
	explicit Bits(std::string const& t) : s(t) {}
	bool end() const { return pos >= s.size() * 8; }
	unsigned bit() {
		if (end()) return 0;
		unsigned b = ((unsigned char)s[pos >> 3] >> (7 - (pos & 7))) & 1;
		++pos;
		return b;
	}
	unsigned get(int n) { unsigned v = 0; while (n-- > 0) v = (v << 1) | bit(); return v; }
	unsigned ue() { int z = 0; while (!end() && !bit() && z < 32) ++z; return z >= 32 ? 0 : (1u << z) - 1 + get(z); }
	int se() { unsigned v = ue(); return (v & 1) ? int((v + 1) / 2) : -int(v / 2); }
};

void skipScaling(Bits& b, int n) {
	int last = 8, next = 8;
	for (int i = 0; i < n && !b.end(); ++i) {
		if (next) next = (last + b.se() + 256) % 256;
		last = next ? next : last;
	}
}

void readSps(std::string const& nal, H264Info& h) {
	std::string s; // without the 00 00 03 protection
	for (size_t i = 1; i < nal.size(); ++i) {
		if (i >= 3 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0) continue;
		s += nal[i];
	}
	Bits b(s);
	h.profile = int(b.get(8));
	b.get(8);
	h.level = int(b.get(8));
	b.ue();
	switch (h.profile) {
		case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128: case 138: case 139: case 134: case 135:
			h.chroma = int(b.ue());
			if (h.chroma == 3) b.bit();
			h.bitDepth = 8 + int(b.ue());
			h.bitDepth = std::max(h.bitDepth, 8 + int(b.ue()));
			b.bit();
			if (b.bit()) for (int i = 0; i < (h.chroma == 3 ? 12 : 8); ++i) if (b.bit()) skipScaling(b, i < 6 ? 16 : 64);
			break;
		default: break;
	}
	b.ue();
	unsigned poc = b.ue();
	if (poc == 0) b.ue();
	else if (poc == 1) {
		b.bit(); b.se(); b.se();
		for (unsigned n = std::min(b.ue(), 255u); n > 0; --n) b.se();
	}
	int refs = int(b.ue());
	b.bit(); b.ue(); b.ue();
	if (!b.bit()) b.bit();
	b.bit();
	if (b.bit()) { b.ue(); b.ue(); b.ue(); b.ue(); }
	h.reorder = poc == 2 || h.profile == 66 ? 0 : std::max(1, std::min(refs, 4));
	if (!b.bit()) return; // no extra information
	if (b.bit() && b.get(8) == 255) b.get(32);
	if (b.bit()) b.bit();
	if (b.bit()) { b.get(4); if (b.bit()) b.get(24); }
	if (b.bit()) { b.ue(); b.ue(); }
	if (b.bit()) { b.get(32); b.get(32); b.bit(); }
	bool hrd = false;
	for (int k = 0; k < 2; ++k) if (b.bit()) {
		hrd = true;
		unsigned n = std::min(b.ue(), 31u) + 1;
		b.get(8);
		while (n-- > 0) { b.ue(); b.ue(); b.bit(); }
		b.get(20);
	}
	if (hrd) b.bit();
	b.bit();
	if (b.bit()) {
		b.bit(); b.ue(); b.ue(); b.ue(); b.ue();
		unsigned reorder = b.ue();
		if (!b.end() && reorder <= 16) h.reorder = int(reorder);
	}
}

uint32_t crc32(std::string const& s) {
	uint32_t c = 0xFFFFFFFF;
	for (char ch : s) {
		c ^= uint32_t((unsigned char)ch) << 24;
		for (int i = 0; i < 8; ++i) c = (c & 0x80000000) ? (c << 1) ^ 0x04C11DB7 : c << 1;
	}
	return c;
}

void putStamp(std::string& o, int mark, int64_t t) {
	o += char((mark << 4) | (int((t >> 30) & 7) << 1) | 1);
	o += char((t >> 22) & 0xFF);
	o += char((((t >> 15) & 0x7F) << 1) | 1);
	o += char((t >> 7) & 0xFF);
	o += char(((t & 0x7F) << 1) | 1);
}

} // namespace

H264Info readAvcC(std::string const& a) {
	H264Info h;
	if (a.size() < 7 || a[0] != 1) return h;
	h.lengthSize = (a[4] & 3) + 1;
	size_t p = 5;
	for (int kind = 0; kind < 2; ++kind) {
		if (p >= a.size()) return h;
		int n = (unsigned char)a[p++] & (kind == 0 ? 31 : 255);
		while (n-- > 0) {
			if (p + 2 > a.size()) return h;
			size_t len = (size_t((unsigned char)a[p]) << 8) | (unsigned char)a[p + 1];
			p += 2;
			if (len < 4 - size_t(kind * 3) || p + len > a.size()) return h;
			std::string nal = a.substr(p, len);
			p += len;
			if (kind == 0 && !h.ok) { readSps(nal, h); h.ok = true; }
			h.headers.append("\0\0\0\1", 4).append(nal);
		}
	}
	return h;
}

std::string toAnnexB(H264Info const& h, std::string const& f, bool key) {
	std::string o("\0\0\0\1\x09\xF0", 6);
	o.reserve(f.size() + h.headers.size() + 64);
	if (key) o += h.headers;
	size_t p = 0;
	while (p + size_t(h.lengthSize) <= f.size()) {
		size_t n = 0;
		for (int i = 0; i < h.lengthSize; ++i) n = (n << 8) | (unsigned char)f[p + size_t(i)];
		p += size_t(h.lengthSize);
		if (n == 0) continue;
		if (n > f.size() - p) break; // damaged frame: keep what is good
		if ((f[p] & 31) != 9) o.append("\0\0\1", 3).append(f, p, n);
		p += n;
	}
	return o;
}

AacInfo makeAacInfo(int rate, int channels) {
	AacInfo a;
	a.profile = 1;
	a.rate = rate;
	a.channels = channels == 8 ? 7 : channels;
	for (int i = 0; i < 13; ++i) if (kRates[i] == rate) { a.rateIndex = i; a.ok = channels >= 1 && channels <= 8; }
	return a;
}

AacInfo readAacConfig(std::string const& c) {
	AacInfo a;
	if (c.size() < 2) return a;
	Bits b(c);
	auto object = [&] { unsigned t = b.get(5); return t == 31 ? 32 + b.get(6) : t; };
	auto rate = [&](int& index) {
		index = int(b.get(4));
		int hz = index < 13 ? kRates[index] : index == 15 ? int(b.get(24)) : 0;
		if (index == 15) for (int i = 0; i < 13; ++i) if (std::abs(kRates[i] - hz) < 50) index = i;
		return hz;
	};
	unsigned type = object();
	a.rate = rate(a.rateIndex);
	a.channels = int(b.get(4));
	if (type == 5 || type == 29) { int ignored; rate(ignored); type = object(); } // HE-AAC: describe its AAC core
	a.profile = int(type) - 1;
	a.ok = type >= 1 && type <= 4 && a.rateIndex < 13 && a.channels >= 1 && a.channels <= 7;
	return a;
}

std::string adtsHeader(AacInfo const& a, size_t bytes) {
	size_t n = bytes + 7;
	char h[7];
	h[0] = char(0xFF);
	h[1] = char(0xF1);
	h[2] = char((a.profile << 6) | (a.rateIndex << 2) | (a.channels >> 2));
	h[3] = char(((a.channels & 3) << 6) | int((n >> 11) & 3));
	h[4] = char((n >> 3) & 0xFF);
	h[5] = char(((n & 7) << 5) | 0x1F);
	h[6] = char(0xFC);
	return std::string(h, 7);
}

void setDecodingTimes(std::vector<VideoFrame>& f, int reorder, int64_t frameNs) {
	std::vector<int64_t> shown;
	for (VideoFrame const& v : f) shown.push_back(v.pts);
	std::sort(shown.begin(), shown.end());
	for (size_t i = 0; i < f.size(); ++i) f[i].dts = std::min(f[i].pts, shown[i] - reorder * frameNs);
	for (size_t i = f.size(); i-- > 1;) f[i - 1].dts = std::min(f[i - 1].dts, f[i].dts - 100000); // always increasing
}

bool TsWriter::flush(bool force) {
	if (!force && _buf.size() < 188 * 700) return true;
	bool ok = _buf.empty() || _out(_buf);
	_buf.clear();
	return ok;
}

void TsWriter::section(int pid, std::string body, int& cc) {
	uint32_t crc = crc32(body);
	for (int s = 24; s >= 0; s -= 8) body += char(crc >> s);
	std::string p;
	p += char(0x47);
	p += char(0x40 | (pid >> 8));
	p += char(pid & 0xFF);
	p += char(0x10 | (cc++ & 15));
	p += '\0';
	p += body;
	p.resize(188, char(0xFF));
	_buf += p;
}

void TsWriter::tables() {
	++_tables;
	std::string pat("\x00\xB0\x0D\x00\x01\xC1\x00\x00\x00\x01", 10);
	pat += char(0xE0 | (kPmt >> 8));
	pat += char(kPmt & 0xFF);
	section(0, pat, _patCc);
	std::string pmt("\x02\xB0\x00\x00\x01\xC1\x00\x00", 8);
	pmt += char(0xE0 | (kVideo >> 8));
	pmt += char(kVideo & 0xFF);
	pmt += std::string("\xF0\x00", 2);
	auto stream = [&](int type, int pid) {
		pmt += char(type);
		pmt += char(0xE0 | (pid >> 8));
		pmt += char(pid & 0xFF);
		pmt += std::string("\xF0\x00", 2);
	};
	stream(0x1B, kVideo);
	if (_hasAudio) stream(0x0F, kAudio);
	pmt[2] = char(pmt.size() - 3 + 4);
	section(kPmt, pmt, _pmtCc);
}

bool TsWriter::keepAlive() {
	if (_tables >= 240) return true;
	tables();
	return flush(true);
}

void TsWriter::pes(int pid, int streamId, int64_t pts, int64_t dts, std::string const& data, bool pcr, bool key, bool last) {
	std::string h("\0\0\1", 3);
	bool both = pts != dts;
	int extra = both ? 10 : 5;
	h += char(streamId);
	size_t len = data.size() + 3 + size_t(extra);
	if (streamId == 0xE0 || len > 65535) len = 0;
	h += char(len >> 8);
	h += char(len & 0xFF);
	h += char(0x84);
	h += char(both ? 0xC0 : 0x80);
	h += char(extra);
	putStamp(h, both ? 3 : 2, pts);
	if (both) putStamp(h, 1, dts);

	int& cc = pid == kVideo ? _videoCc : _audioCc;
	size_t total = h.size() + data.size();
	size_t firstRoom = 184 - (pcr ? 8 : key ? 2 : 0);
	size_t packets = total <= firstRoom ? 1 : 1 + (total - firstRoom + 183) / 184;
	// The counter of each stream must run on from one segment to the next, but segments are made
	// in any order. So every segment ends on a multiple of 16, and the next one starts at 0.
	if (last) packets += size_t((16 - (cc + int(packets)) % 16) % 16);

	size_t done = 0;
	for (size_t i = 0; i < packets; ++i) {
		size_t room = i == 0 ? firstRoom : 184;
		size_t n = std::min(room, total - done - (packets - 1 - i));
		_buf += char(0x47);
		_buf += char((i == 0 ? 0x40 : 0) | (pid >> 8));
		_buf += char(pid & 0xFF);
		size_t field = 184 - n; // everything that is not data goes in the adaptation field
		_buf += char((field ? 0x30 : 0x10) | (cc++ & 15));
		if (field) {
			_buf += char(field - 1);
			if (field > 1) {
				bool p = i == 0 && pcr;
				_buf += char((i == 0 && key ? 0x40 : 0) | (p ? 0x10 : 0));
				size_t used = 2;
				if (p) {
					int64_t c = (dts - 45000) & 0x1FFFFFFFFll;
					_buf += char(c >> 25);
					_buf += char((c >> 17) & 0xFF);
					_buf += char((c >> 9) & 0xFF);
					_buf += char((c >> 1) & 0xFF);
					_buf += char(((c & 1) << 7) | 0x7E);
					_buf += '\0';
					used = 8;
				}
				_buf.append(field - used, char(0xFF));
			}
		}
		for (size_t left = n; left > 0;) {
			std::string const& from = done < h.size() ? h : data;
			size_t o = done < h.size() ? done : done - h.size();
			size_t k = std::min(left, from.size() - o);
			_buf.append(from, o, k);
			done += k;
			left -= k;
		}
	}
}

bool TsWriter::write(std::vector<VideoFrame>& video, std::vector<AudioFrame>& audio, AacInfo const& aac) {
	tables();
	size_t a = 0;
	auto sound = [&]() {
		std::string data;
		int64_t start = audio[a].pts;
		size_t used = 0;
		// Several short frames travel together.
		while (a < audio.size() && used < 6 && (used == 0 || data.size() + audio[a].data.size() < 4000)) {
			data += adtsHeader(aac, audio[a].data.size());
			data += audio[a].data;
			std::string().swap(audio[a].data);
			++a;
			++used;
		}
		int64_t t = ticks(start);
		pes(kAudio, 0xC0, t, t, data, false, true, a >= audio.size());
	};
	for (size_t v = 0; v < video.size(); ++v) {
		while (a < audio.size() && audio[a].pts <= video[v].dts + 100000000) { sound(); if (!flush(false)) return false; }
		pes(kVideo, 0xE0, ticks(video[v].pts), ticks(video[v].dts), video[v].data, true, video[v].key, v + 1 == video.size());
		std::string().swap(video[v].data);
		if (!flush(false)) return false;
	}
	while (a < audio.size()) { sound(); if (!flush(false)) return false; }
	while (_tables % 16) tables();
	return flush(true);
}

} // namespace ts
