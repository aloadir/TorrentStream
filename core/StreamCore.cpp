#include "StreamCore.hpp"
#include "MkvPlayer.hpp"
#include "Subtitles.hpp"

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/alert_types.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/torrent_flags.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>

#include <arpa/inet.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>

namespace lt = libtorrent;
using Clock = std::chrono::steady_clock;
using std::int64_t;

namespace ts {
namespace {

int64_t const MB = 1024 * 1024;
int64_t const kPieceCacheBytes = 16 * MB; // the iPad 2 has 512 MB in total
int64_t const kReadAheadBytes = 16 * MB;
int64_t const kMinStartBytes = 2 * MB;
int64_t const kMaxStartBytes = 24 * MB;
double const kStartSeconds = 15;

std::string fmt(char const* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(char const* f, ...) {
	char buf[1024];
	va_list ap;
	va_start(ap, f);
	vsnprintf(buf, sizeof(buf), f, ap);
	va_end(ap);
	return buf;
}

std::uint32_t be32(char const* p) {
	auto u = reinterpret_cast<unsigned char const*>(p);
	return (std::uint32_t(u[0]) << 24) | (u[1] << 16) | (u[2] << 8) | u[3];
}
std::uint64_t be64(char const* p) { return (std::uint64_t(be32(p)) << 32) | be32(p + 4); }
std::uint32_t be16(char const* p) { return be32(p - 2) & 0xffff; }

bool isMkv(std::string const& name) {
	return name.size() > 4 && strcasecmp(name.c_str() + name.size() - 4, ".mkv") == 0;
}

bool hasVideoExtension(std::string const& name) {
	if (isMkv(name)) return true;
	auto dot = name.rfind('.');
	if (dot == std::string::npos) return false;
	std::string ext = name.substr(dot + 1);
	return strcasecmp(ext.c_str(), "mp4") == 0 || strcasecmp(ext.c_str(), "m4v") == 0
		|| strcasecmp(ext.c_str(), "mov") == 0;
}

bool isOtherVideo(std::string const& name) {
	auto dot = name.rfind('.');
	if (dot == std::string::npos) return false;
	std::string ext = name.substr(dot + 1);
	for (char const* e : {"avi", "webm", "wmv", "flv", "ts", "m2ts", "mpg", "mpeg", "ogv", "ogm", "rmvb"})
		if (strcasecmp(ext.c_str(), e) == 0) return true;
	return false;
}

// "Episode 2" goes before "Episode 10".
bool naturalLess(std::string const& a, std::string const& b) {
	auto digit = [](char c) { return c >= '0' && c <= '9'; };
	size_t i = 0, k = 0;
	while (i < a.size() && k < b.size()) {
		if (digit(a[i]) && digit(b[k])) {
			while (i < a.size() && a[i] == '0') ++i;
			while (k < b.size() && b[k] == '0') ++k;
			size_t x = i, y = k;
			while (x < a.size() && digit(a[x])) ++x;
			while (y < b.size() && digit(b[y])) ++y;
			if (x - i != y - k) return x - i < y - k;
			int c = a.compare(i, x - i, b, k, y - k);
			if (c != 0) return c < 0;
			i = x;
			k = y;
			continue;
		}
		int p = tolower((unsigned char)a[i]), q = tolower((unsigned char)b[k]);
		if (p != q) return p < q;
		++i;
		++k;
	}
	if ((i < a.size()) != (k < b.size())) return k < b.size();
	return a < b;
}

// Is this video's name in the path? "Episode 1" must not match "Episode 10.srt".
bool namesVideo(std::string const& path, std::string const& stem) {
	for (size_t p = path.find(stem); p != std::string::npos; p = path.find(stem, p + 1)) {
		size_t next = p + stem.size();
		if (next >= path.size() || !isalnum((unsigned char)path[next])) return true;
	}
	return false;
}

using Piece = std::shared_ptr<std::vector<char> const>;

// Everything that belongs to one magnet link.
struct Job {
	int id = 0;
	lt::torrent_handle handle;
	std::shared_ptr<lt::torrent_info const> info;

	std::mutex mutex;
	std::condition_variable cv;
	std::atomic<bool> cancelled{false};
	bool changed = false; // not the first video opened from this torrent

	State state = State::Metadata;
	std::string title, torrentName, hash, error, videoInfo;
	float buffer = 0;

	int videoCount = 0;
	int file = -1;
	int64_t fileOffset = 0, fileSize = 0; // position of the file inside the torrent
	int pieceLength = 0;

	std::vector<bool> have;
	std::map<int, Clock::time_point> requested;
	std::list<std::pair<int, Piece>> cache; // most recently used first
	int64_t cacheBytes = 0;

	Clock::time_point started = Clock::now();

	// Subtitles: first the tracks inside the MP4, then the .srt files.
	struct Subtitle { TextTrack track; int file; bool loaded; int mkvTrack; };
	std::vector<Subtitle> subs;
	std::vector<std::pair<int64_t, std::string>> patches; // bytes changed in what the player receives
	std::set<std::string> trackersLogged;
	std::shared_ptr<MkvPlayer> mkv;  // set once, before the state is Ready
	std::mutex segmentMutex;         // one segment at a time: they need memory
	int audioChosen = -1;
	int lastPart = -1;
	int subChosen = -1;
	double subTime = 0;

	void fail(std::string const& why) {
		std::lock_guard<std::mutex> l(mutex);
		error = why;
		state = State::Error;
		cv.notify_all();
	}
	int pieceAt(int64_t fileByte) const { return int((fileOffset + fileByte) / pieceLength); }
	int lastPiece() const { return pieceAt(fileSize - 1); }
};
using JobPtr = std::shared_ptr<Job>;

// What the MP4 header says about the video.
struct Mp4Info {
	double seconds = 0;
	std::string video, audio;
	int width = 0, height = 0, profile = 0, level = 0;
};

void walkBoxes(char const* p, char const* end, Mp4Info& out, int depth) {
	while (end - p >= 8 && depth < 8) {
		std::uint64_t size = be32(p);
		std::string type(p + 4, 4);
		int header = 8;
		if (size == 1 && end - p >= 16) { size = be64(p + 8); header = 16; }
		if (size == 0) size = end - p;
		if (size < std::uint64_t(header) || size > std::uint64_t(end - p)) return;
		char const* body = p + header;
		char const* next = p + size;

		if (type == "trak" || type == "mdia" || type == "minf" || type == "stbl") {
			walkBoxes(body, next, out, depth + 1);
		} else if (type == "mvhd" && next - body >= 32) {
			bool v1 = body[0] == 1;
			double scale = be32(body + (v1 ? 20 : 12));
			double dur = v1 ? double(be64(body + 24)) : double(be32(body + 16));
			if (scale > 0) out.seconds = dur / scale;
		} else if (type == "stsd" && next - body >= 16) {
			char const* e = body + 8;
			std::string codec(e + 4, 4);
			static char const* const videoCodecs[] = {"avc1", "avc3", "hvc1", "hev1", "dvh1", "dvhe",
				"av01", "vp09", "vp08", "mp4v", "s263", "jpeg"};
			static char const* const audioCodecs[] = {"mp4a", "ac-3", "ec-3", "alac", "Opus", "fLaC",
				".mp3", "dtsc", "dtsh", "dtsl", "dtse", "mlpa"};
			for (auto c : videoCodecs) if (codec == c && out.video.empty()) {
				out.video = codec;
				if (next - e >= 86) {
					out.width = be16(e + 32);
					out.height = be16(e + 34);
					char const* q = e + 86;
					while (next - q >= 12) {
						std::uint32_t s = be32(q);
						if (s < 8 || s > std::uint32_t(next - q)) break;
						if (memcmp(q + 4, "avcC", 4) == 0) {
							out.profile = (unsigned char)q[9];
							out.level = (unsigned char)q[11];
						}
						q += s;
					}
				}
			}
			for (auto c : audioCodecs) if (codec == c && out.audio.empty()) out.audio = codec;
		}
		p = next;
	}
}

} // namespace

struct StreamCore::Impl {
	std::string dir;
	LogFn logFn;
	std::unique_ptr<lt::session> ses;
	std::thread alertThread;
	std::atomic<bool> quit{false};

	mutable std::mutex mutex; // guards job, port, listenFd, secret
	JobPtr job;
	int nextId = 1;

	int listenFd = -1;
	int port = 0;
	std::string secret;
	std::thread acceptThread;
	std::atomic<int> workers{0};

	void log(std::string const& s) { if (logFn) logFn(s); }

	JobPtr current() const {
		std::lock_guard<std::mutex> l(mutex);
		return job;
	}

	// ---------------------------------------------------------------- session

	void openSession() {
		lt::settings_pack p;
		p.set_int(lt::settings_pack::alert_mask, static_cast<int>(std::uint32_t(
			lt::alert_category::error | lt::alert_category::status | lt::alert_category::storage
			| lt::alert_category::tracker | lt::alert_category::piece_progress)));
		p.set_str(lt::settings_pack::listen_interfaces, "0.0.0.0:6881,[::]:6881");
		p.set_str(lt::settings_pack::dht_bootstrap_nodes,
			"dht.libtorrent.org:25401,router.bittorrent.com:6881,"
			"router.utorrent.com:6881,dht.transmissionbt.com:6881");
		// Small-memory settings.
		p.set_int(lt::settings_pack::cache_size, 512); // x 16 KiB = 8 MB
		p.set_int(lt::settings_pack::aio_threads, 2);
		p.set_int(lt::settings_pack::file_pool_size, 8);
		p.set_int(lt::settings_pack::connections_limit, 60);
		p.set_int(lt::settings_pack::max_queued_disk_bytes, 2 * 1024 * 1024);
		p.set_int(lt::settings_pack::alert_queue_size, 4000);
		// BitTorrent shares while it downloads; keep that from choking the Wi-Fi.
		p.set_int(lt::settings_pack::upload_rate_limit, 100 * 1024);
		// Connect quickly and give up on slow peers quickly: this is for streaming.
		p.set_int(lt::settings_pack::connection_speed, 40);
		p.set_int(lt::settings_pack::peer_connect_timeout, 8);
		p.set_int(lt::settings_pack::request_timeout, 20);
		p.set_int(lt::settings_pack::piece_timeout, 10);
		p.set_int(lt::settings_pack::min_reconnect_time, 10);
		p.set_bool(lt::settings_pack::close_redundant_connections, false);
		p.set_bool(lt::settings_pack::announce_to_all_trackers, true);
		p.set_bool(lt::settings_pack::announce_to_all_tiers, true);
		ses.reset(new lt::session(p));
	}

	void alertLoop() {
		while (!quit) {
			ses->wait_for_alert(std::chrono::milliseconds(300));
			std::vector<lt::alert*> alerts;
			ses->pop_alerts(&alerts);
			JobPtr j = current();
			try {
			for (lt::alert* a : alerts) handleAlert(a, j);
			if (j) {
				bool waiting;
				{
					std::lock_guard<std::mutex> l(j->mutex);
					waiting = j->state == State::Metadata;
				}
				if (waiting && j->handle.is_valid()) onMetadata(j);
			}
			} catch (std::exception const& e) {
				if (j && !j->cancelled) log(fmt("error: %s", e.what()));
			}
		}
	}

	void handleAlert(lt::alert* a, JobPtr const& j) {
		auto mine = [&](lt::torrent_handle const& h) { return j && h == j->handle; };

		if (auto* r = lt::alert_cast<lt::read_piece_alert>(a)) {
			if (!mine(r->handle)) return;
			std::lock_guard<std::mutex> l(j->mutex);
			int p = static_cast<int>(r->piece);
			j->requested.erase(p);
			if (!r->error && r->size > 0) {
				auto data = std::make_shared<std::vector<char>>(r->buffer.get(), r->buffer.get() + r->size);
				putCache(*j, p, data);
			} else {
				// Cancelled by a jump, or a read error: try again in one second.
				j->requested[p] = Clock::now() - std::chrono::seconds(7);
			}
			j->cv.notify_all();
		} else if (auto* f = lt::alert_cast<lt::piece_finished_alert>(a)) {
			if (!mine(f->handle)) return;
			std::lock_guard<std::mutex> l(j->mutex);
			size_t p = size_t(static_cast<int>(f->piece_index));
			if (p < j->have.size()) j->have[p] = true;
			j->cv.notify_all();
		} else if (auto* m = lt::alert_cast<lt::metadata_received_alert>(a)) {
			if (mine(m->handle)) onMetadata(j);
		} else if (auto* e = lt::alert_cast<lt::torrent_error_alert>(a)) {
			if (mine(e->handle)) j->fail("Torrent error: " + e->error.message());
			log(e->message());
		} else if (auto* e = lt::alert_cast<lt::file_error_alert>(a)) {
			if (mine(e->handle)) j->fail("Could not write to the iPad's storage: " + e->error.message());
			log(e->message());
		} else if (auto* t = lt::alert_cast<lt::tracker_reply_alert>(a)) {
			if (mine(t->handle) && t->num_peers > 0) logTracker(*j, t->tracker_url(), fmt("%d peers", t->num_peers), "ok");
		} else if (auto* t = lt::alert_cast<lt::tracker_error_alert>(a)) {
			// One failure per network address is normal; a line for each would hide the rest of the log.
			if (mine(t->handle)) logTracker(*j, t->tracker_url(), t->error.message(), "failed");
		} else if (lt::alert_cast<lt::listen_failed_alert>(a) || lt::alert_cast<lt::metadata_failed_alert>(a)) {
			log(a->message());
		}
	}

	void logTracker(Job& j, std::string const& url, std::string const& text, std::string const& kind) {
		{
			std::lock_guard<std::mutex> l(j.mutex);
			if (!j.trackersLogged.insert(kind + url).second) return;
		}
		log("tracker " + url + ": " + text);
	}

	void onMetadata(JobPtr const& j) {
		auto info = j->handle.torrent_file();
		if (!info) return;
		int count = 0, only = -1;
		{
			std::lock_guard<std::mutex> l(j->mutex);
			if (j->info) return;
			j->info = info;
			j->title = j->torrentName = info->name();
			j->pieceLength = info->piece_length();
			j->have.assign(size_t(info->num_pieces()), false);
			auto const& fs = info->files();
			for (int i = 0; i < fs.num_files(); ++i) {
				if (!hasVideoExtension(fs.file_name(lt::file_index_t(i)).to_string())) continue;
				++count;
				only = i;
			}
			j->videoCount = count;
			if (count > 1) j->state = State::ChooseFile;
		}
		log(fmt("metadata ok: \"%s\", %d files, %d playable videos, pieces of %d KB", info->name().c_str(),
			info->num_files(), count, info->piece_length() / 1024));
		if (count == 0) {
			bool other = false;
			for (int i = 0; i < info->num_files(); ++i)
				other = other || isOtherVideo(info->files().file_name(lt::file_index_t(i)).to_string());
			j->fail(other ? "The videos in this torrent are in a format that this app cannot play. It plays MP4 and MKV."
				: "There is no MP4 or MKV video in this torrent.");
		}
		if (count == 1) select(j, only);
	}

	// ----------------------------------------------------------------- pieces

	static void putCache(Job& j, int p, Piece const& data) {
		for (auto it = j.cache.begin(); it != j.cache.end(); ++it)
			if (it->first == p) { j.cacheBytes -= int64_t(it->second->size()); j.cache.erase(it); break; }
		j.cache.emplace_front(p, data);
		j.cacheBytes += int64_t(data->size());
		while (j.cacheBytes > kPieceCacheBytes && j.cache.size() > 3) {
			j.cacheBytes -= int64_t(j.cache.back().second->size());
			j.cache.pop_back();
		}
	}

	// Waits until the piece is here. Returns null if the job was stopped or `gone` says so.
	Piece getPiece(Job& j, int p, std::function<bool()> const& gone) {
		std::unique_lock<std::mutex> l(j.mutex);
		while (!j.cancelled && !quit && j.state != State::Error) {
			for (auto it = j.cache.begin(); it != j.cache.end(); ++it) {
				if (it->first != p) continue;
				j.cache.splice(j.cache.begin(), j.cache, it);
				return j.cache.front().second;
			}
			auto r = j.requested.find(p);
			if (r == j.requested.end() || Clock::now() - r->second > std::chrono::seconds(8)) {
				j.requested[p] = Clock::now();
				bool have = j.have[size_t(p)];
				l.unlock();
				if (have) j.handle.read_piece(lt::piece_index_t(p));
				else j.handle.set_piece_deadline(lt::piece_index_t(p), 0, lt::torrent_handle::alert_when_available);
				l.lock();
				continue;
			}
			j.cv.wait_for(l, std::chrono::milliseconds(250));
			if (gone) {
				l.unlock();
				bool g = gone();
				l.lock();
				if (g) return nullptr;
			}
		}
		return nullptr;
	}

	// Asks for the next pieces in order, so that playback stays ahead.
	void readAhead(Job& j, int64_t fileByte, int64_t bytes) {
		int first = j.pieceAt(fileByte);
		int last = std::min(j.lastPiece(), j.pieceAt(std::min(j.fileSize - 1, fileByte + bytes)));
		std::vector<int> want;
		{
			std::lock_guard<std::mutex> l(j.mutex);
			for (int p = first + 1; p <= last; ++p)
				if (!j.have[size_t(p)] && !j.requested.count(p)) want.push_back(p);
		}
		for (int p : want) j.handle.set_piece_deadline(lt::piece_index_t(p), 1000 + (p - first) * 500);
	}

	// Reads bytes of a small file or area, given their position in the whole torrent.
	bool readTorrent(Job& j, int64_t pos, int64_t len, std::string& out, std::function<bool()> const& gone) {
		out.clear();
		while (len > 0) {
			int p = int(pos / j.pieceLength);
			Piece data = getPiece(j, p, gone);
			if (!data) return false;
			int64_t in = pos - int64_t(p) * j.pieceLength;
			int64_t n = std::min(len, int64_t(data->size()) - in);
			if (n <= 0) return false;
			out.append(data->data() + in, size_t(n));
			pos += n;
			len -= n;
		}
		return true;
	}

	// -------------------------------------------------------------- subtitles

	void findSubtitles(Job& j, std::string const& moov, int64_t moovPos) {
		std::vector<Job::Subtitle> subs;
		if (j.mkv) for (MkvTrack const& t : j.mkv->mkv.tracks) {
			if (t.kind != MkvTrack::Subtitle) continue;
			bool ok = mkvSubtitleSupported(t.codec) && !t.encrypted;
			log(fmt("subtitle track: %s lang=%s name=\"%s\"%s", t.codec.c_str(), t.language.c_str(), t.name.c_str(),
				ok ? "" : " (format not supported)"));
			if (!ok) continue;
			TextTrack x;
			x.codec = t.codec;
			x.language = t.language;
			x.name = t.name;
			subs.push_back({std::move(x), -1, true, t.number});
		}
		std::vector<std::pair<int64_t, std::string>> patches;
		int n = 0;
		for (std::string const& t : describeTracks(moov)) log(fmt("  track %d: %s", ++n, t.c_str()));
		for (TextTrack& t : findTextTracks(moov)) {
			log(fmt("subtitle track: %s lang=%s name=\"%s\" %d lines%s", t.codec.c_str(), t.language.c_str(),
				t.name.c_str(), int(t.cues.size()), t.supported ? "" : " (format not supported)"));
			if (!t.supported) continue;
			// This app draws the subtitles itself, so hide the track from the iOS player:
			// otherwise it could show the same line twice.
			patches.emplace_back(moovPos + t.typeOffset, "free");
			subs.push_back({std::move(t), -1, false, 0});
		}

		// .srt files. With several videos, keep only those that carry this video's name.
		auto const& fs = j.info->files();
		int videos = 0;
		for (int i = 0; i < fs.num_files(); ++i) videos += hasVideoExtension(fs.file_name(lt::file_index_t(i)).to_string());
		std::string stem = j.title.substr(0, j.title.rfind('.'));
		for (int i = 0; i < fs.num_files() && subs.size() < 100; ++i) {
			lt::file_index_t f(i);
			std::string name = fs.file_name(f).to_string();
			if (name.size() < 5 || strcasecmp(name.c_str() + name.size() - 4, ".srt") != 0) continue;
			if (fs.file_size(f) <= 0 || fs.file_size(f) > 4 * MB) continue;
			if (videos > 1 && !namesVideo(fs.file_path(f), stem)) continue;
			TextTrack t;
			t.name = name.substr(0, name.size() - 4);
			if (t.name.size() > stem.size() + 1 && t.name.compare(0, stem.size(), stem) == 0) t.name = t.name.substr(stem.size() + 1);
			log(fmt("subtitle file: %s", name.c_str()));
			subs.push_back({std::move(t), i, false, 0});
		}
		log(subs.empty() ? "no subtitles: neither in the video file nor as .srt files in the torrent"
			: fmt("subtitles available: %d", int(subs.size())));
		std::lock_guard<std::mutex> l(j.mutex);
		j.videoInfo += subs.empty() ? ", no subtitles in the file" : fmt(", subtitles: %d", int(subs.size()));
		j.subs = std::move(subs);
		j.patches = std::move(patches);
	}

	// Runs while the video is open: keeps the chosen subtitle loaded around the current time.
	void subtitleLoop(Job& j) {
		std::map<int, Clock::time_point> asked;
		for (;;) {
			int id, file = -1;
			std::string codec;
			std::vector<std::pair<size_t, Cue>> todo;
			{
				std::unique_lock<std::mutex> l(j.mutex);
				j.cv.wait_for(l, std::chrono::milliseconds(400));
				if (j.cancelled || quit || j.state == State::Error) return;
				id = j.subChosen;
				if (id < 0) continue;
				Job::Subtitle& s = j.subs[size_t(id)];
				file = s.file;
				codec = s.track.codec;
				if (file >= 0) {
					if (s.loaded) continue;
				} else {
					// Lines from 10 seconds ago up to 60 seconds ahead.
					auto const& cues = s.track.cues;
					auto it = std::lower_bound(cues.begin(), cues.end(), j.subTime - 10,
						[](Cue const& c, double t) { return c.end < t; });
					for (; it != cues.end() && it->start < j.subTime + 60; ++it)
						if (!it->loaded) todo.emplace_back(size_t(it - cues.begin()), *it);
				}
			}
			auto changed = [&] {
				std::lock_guard<std::mutex> l(j.mutex);
				return j.subChosen != id;
			};

			std::string data;
			if (file >= 0) {
				lt::file_index_t f(file);
				auto const& fs = j.info->files();
				j.handle.file_priority(f, lt::top_priority);
				if (!readTorrent(j, fs.file_offset(f), fs.file_size(f), data, changed)) continue;
				std::vector<Cue> cues = parseSrt(data);
				log(fmt("subtitle file loaded: %d lines", int(cues.size())));
				std::lock_guard<std::mutex> l(j.mutex);
				j.subs[size_t(id)].track.cues = std::move(cues);
				j.subs[size_t(id)].loaded = true;
				continue;
			}

			for (auto const& c : todo) {
				if (j.cancelled || quit || changed()) break;
				Cue const& cue = c.second;
				std::string text;
				if (cue.offset >= 0 && cue.offset + cue.size <= j.fileSize) {
					int a = j.pieceAt(cue.offset), b = j.pieceAt(cue.offset + cue.size - 1);
					bool here;
					double now;
					{
						std::lock_guard<std::mutex> l(j.mutex);
						here = j.have[size_t(a)] && j.have[size_t(b)];
						now = j.subTime;
					}
					if (!here) {
						// Normally it arrives together with the video. Ask only if it is needed soon.
						auto t = asked.find(a);
						if (cue.start < now + 20 && (t == asked.end() || Clock::now() - t->second > std::chrono::seconds(8))) {
							asked[a] = Clock::now();
							for (int p = a; p <= b; ++p) j.handle.set_piece_deadline(lt::piece_index_t(p), 1500);
						}
						continue;
					}
					if (!readTorrent(j, j.fileOffset + cue.offset, cue.size, data, changed)) break;
					text = decodeSample(codec, data);
				}
				std::lock_guard<std::mutex> l(j.mutex);
				Cue& stored = j.subs[size_t(id)].track.cues[c.first];
				stored.text = text;
				stored.loaded = true;
			}
		}
	}

	bool readRange(Job& j, int64_t pos, int64_t len, std::string& out) {
		out.clear();
		if (pos < 0 || len < 0 || pos + len > j.fileSize) return false;
		out.reserve(size_t(len));
		while (len > 0) {
			int p = j.pieceAt(pos);
			readAhead(j, pos, len);
			Piece data = getPiece(j, p, nullptr);
			if (!data) return false;
			int64_t in = j.fileOffset + pos - int64_t(p) * j.pieceLength;
			int64_t n = std::min(len, int64_t(data->size()) - in);
			if (n <= 0) return false;
			out.append(data->data() + in, size_t(n));
			pos += n;
			len -= n;
		}
		return true;
	}

	// -------------------------------------------------------------- selection

	void select(JobPtr const& j, int index) {
		{
			std::lock_guard<std::mutex> l(j->mutex);
			if (!j->info || j->file >= 0 || j->state == State::Error) return;
			auto const& fs = j->info->files();
			if (index < 0 || index >= fs.num_files()) return;
			j->file = index;
			j->fileOffset = fs.file_offset(lt::file_index_t(index));
			j->fileSize = fs.file_size(lt::file_index_t(index));
			j->title = fs.file_name(lt::file_index_t(index)).to_string();
			j->state = State::Buffering;
			j->started = Clock::now();
		}
		log(fmt("selected \"%s\" (%.1f MB)", j->title.c_str(), double(j->fileSize) / MB));

		std::vector<lt::download_priority_t> prio(size_t(j->info->num_files()), lt::dont_download);
		prio[size_t(index)] = lt::default_priority;
		j->handle.prioritize_files(prio);
		j->handle.set_flags(lt::torrent_flags::sequential_download);

		++workers;
		std::thread([this, j] {
			try {
				syncPieces(*j);
				if (!enoughSpace(*j)) { --workers; return; }
				prepare(j);
				bool any;
				{
					std::lock_guard<std::mutex> l(j->mutex);
					any = j->state == State::Ready && !j->subs.empty();
				}
				if (any) subtitleLoop(*j);
			}
			catch (std::exception const& e) {
				if (!j->cancelled) { log(fmt("error: %s", e.what())); j->fail(fmt("Internal error: %s", e.what())); }
			}
			--workers;
		}).detach();
	}

	// After changing from another video, some pieces may already be here.
	void syncPieces(Job& j) {
		lt::torrent_status t = j.handle.status(lt::torrent_handle::query_pieces);
		std::lock_guard<std::mutex> l(j.mutex);
		for (int p = 0; p < t.pieces.size() && size_t(p) < j.have.size(); ++p)
			if (t.pieces.get_bit(lt::piece_index_t(p))) j.have[size_t(p)] = true;
	}

	bool enoughSpace(Job& j) {
		struct statvfs v;
		if (statvfs(dir.c_str(), &v) != 0) return true;
		int64_t space = int64_t(v.f_bavail) * int64_t(v.f_frsize), need = 0;
		{
			std::lock_guard<std::mutex> l(j.mutex);
			if (j.fileSize <= 0) return true; // prepare() reports it
			for (int p = j.pieceAt(0); p <= j.lastPiece(); ++p) if (!j.have[size_t(p)]) need += j.pieceLength;
		}
		if (need == 0 || space >= need + 100 * MB) return true;
		j.fail(fmt("Not enough free space: this video still needs %.0f MB and the iPad has %.0f MB free.%s",
			double(need) / MB, double(space) / MB, j.changed
			? " Tap Stop to delete the videos already downloaded, then open the link again." : ""));
		return false;
	}

	// Another video of the same torrent: a new job on the same download.
	JobPtr changeFile(JobPtr const& old) {
		auto j = std::make_shared<Job>();
		{
			std::lock_guard<std::mutex> l(old->mutex);
			if (!old->info) return nullptr;
			j->handle = old->handle;
			j->info = old->info;
			j->title = j->torrentName = old->torrentName;
			j->hash = old->hash;
			j->videoCount = old->videoCount;
			j->pieceLength = old->pieceLength;
			j->have = old->have;
			j->trackersLogged = old->trackersLogged;
			j->state = State::ChooseFile;
			j->changed = true;
		}
		{
			std::lock_guard<std::mutex> l(mutex);
			if (job != old) return nullptr;
			j->id = nextId++;
			job = j;
		}
		old->cancelled = true;
		old->cv.notify_all();
		j->handle.clear_piece_deadlines();
		j->handle.clear_error();
		j->handle.resume();
		return j;
	}

	void prepare(JobPtr const& jp) {
		Job& j = *jp;
		if (j.fileSize < 16) { j.fail("The video file is empty."); return; }
		if (isMkv(j.title)) { prepareMkv(j); return; }

		// Find the MP4 index ("moov"). It may be at the start or at the very end.
		std::string head, moov;
		int64_t pos = 0, mdat = 0;
		bool found = false;
		for (int i = 0; i < 64 && pos + 8 <= j.fileSize; ++i) {
			int64_t n = std::min<int64_t>(16, j.fileSize - pos);
			if (!readRange(j, pos, n, head)) return;
			int64_t size = be32(head.data());
			std::string type = head.substr(4, 4);
			if (size == 1 && n == 16) size = int64_t(be64(head.data() + 8));
			if (size == 0) size = j.fileSize - pos;
			if (i == 0 && type != "ftyp" && type != "wide" && type != "moov" && type != "mdat" && type != "free" && type != "skip") {
				j.fail("This file is named MP4 but it is not a real MP4 video.");
				return;
			}
			if (size < 8 || pos + size > j.fileSize) break;
			if (type == "mdat" && mdat == 0) mdat = pos;
			if (type == "moov") {
				if (size > 48 * MB) break;
				log(fmt("MP4 index at byte %lld (%lld KB)", (long long)pos, (long long)(size / 1024)));
				if (!readRange(j, pos, size, moov)) return;
				found = true;
				if (mdat == 0) mdat = pos + size;
				break;
			}
			pos += size;
		}
		if (!found) { j.fail("The MP4 index is missing or damaged, so this video cannot be streamed."); return; }

		Mp4Info mp4;
		walkBoxes(moov.data() + 8, moov.data() + moov.size(), mp4, 0);
		std::string desc = fmt("%dx%d %s + %s, %.0f min", mp4.width, mp4.height, mp4.video.c_str(),
			mp4.audio.empty() ? "no audio" : mp4.audio.c_str(), mp4.seconds / 60);
		log(fmt("video: %s, H.264 profile %d level %d", desc.c_str(), mp4.profile, mp4.level));
		{
			std::lock_guard<std::mutex> l(j.mutex);
			j.videoInfo = desc;
		}
		bool h264 = mp4.video == "avc1" || mp4.video == "avc3";
		if (!h264 && mp4.video != "mp4v") {
			std::string name = mp4.video;
			if (name == "hvc1" || name == "hev1") name = "H.265 (HEVC)";
			if (name == "av01") name = "AV1";
			if (name == "vp09") name = "VP9";
			j.fail("The iPad 2 cannot play this video format: " + (name.empty() ? "unknown" : name)
				+ ". Look for an H.264 (x264) version.");
			return;
		}
		if (h264 && (mp4.profile == 110 || mp4.profile == 122 || mp4.profile == 244)) {
			j.fail("This video is 10-bit H.264, which the iPad 2 cannot play. Look for an 8-bit version.");
			return;
		}
		if (mp4.width > 1920 || mp4.height > 1920 || (mp4.width > 1088 && mp4.height > 1088)) {
			j.fail(fmt("This video is %dx%d. The iPad 2 plays up to 1920x1080.", mp4.width, mp4.height));
			return;
		}

		findSubtitles(j, moov, pos);
		moov.clear();
		moov.shrink_to_fit();

		// Then buffer the first seconds of the video itself.
		int64_t need = kMinStartBytes;
		if (mp4.seconds > 1) need = int64_t(double(j.fileSize) / mp4.seconds * kStartSeconds);
		need = std::max(kMinStartBytes, std::min(kMaxStartBytes, need));
		int64_t from = std::min(mdat, j.fileSize - 1);
		bufferStart(j, from, std::min(j.fileSize - 1, from + need));
	}

	// The bytes of the chosen file, as the torrent delivers them.
	struct TorrentSource : ByteSource {
		Impl& d;
		Job& j;
		std::function<bool()> gone;
		int planned = -1;
		TorrentSource(Impl& impl, Job& job, std::function<bool()> g) : d(impl), j(job), gone(std::move(g)) {}
		int64_t size() const override { return j.fileSize; }
		bool read(int64_t pos, int64_t len, std::string& out) override {
			if (pos < 0 || len < 0 || pos + len > j.fileSize) return false;
			int p = j.pieceAt(pos);
			if (gone && p != planned) { d.readAhead(j, pos, kReadAheadBytes); planned = p; }
			return d.readTorrent(j, j.fileOffset + pos, len, out, gone);
		}
	};

	void prepareMkv(Job& j) {
		auto m = std::make_shared<MkvPlayer>();
		TorrentSource src(*this, j, nullptr);
		std::string error = m->open(src);
		if (j.cancelled || quit || error == "stopped") return;
		int n = 0;
		for (MkvTrack const& t : m->mkv.tracks)
			log(fmt("  track %d: %s %s %s", ++n, t.kind == 1 ? "video" : t.kind == 2 ? "audio" : t.kind == 17 ? "text" : "other",
				t.codec.c_str(), t.language.c_str()));
		if (!error.empty()) { j.fail(error); return; }
		MkvTrack const& v = *m->mkv.video();
		if (v.width > 1920 || v.height > 1920 || (v.width > 1088 && v.height > 1088)) {
			j.fail(fmt("This video is %dx%d. The iPad 2 plays up to 1920x1080.", v.width, v.height));
			return;
		}
		std::string sound = m->defaultAudio < 0 ? "no audio" : m->audio[size_t(m->defaultAudio)].codec;
		std::string desc = fmt("%dx%d H.264 + %s, %.0f min, MKV", v.width, v.height, sound.c_str(), m->mkv.seconds / 60);
		log(fmt("video: %s, H.264 profile %d level %d, %d parts, %d sound tracks", desc.c_str(), m->h264.profile,
			m->h264.level, int(m->mkv.segments.size()), int(m->audio.size())));
		{
			std::lock_guard<std::mutex> l(j.mutex);
			j.videoInfo = desc;
			j.audioChosen = m->defaultAudio;
			j.mkv = m;
		}
		findSubtitles(j, "", 0);

		int64_t from = m->mkv.firstCluster, to = j.fileSize - 1;
		for (MkvSegment const& s : m->mkv.segments)
			if (double(s.time) / 1e9 >= m->startTime() + kStartSeconds) { to = s.cluster; break; }
		to = std::max(from + kMinStartBytes, std::min(from + kMaxStartBytes, to));
		bufferStart(j, from, std::min(j.fileSize - 1, to));
	}

	void bufferStart(Job& j, int64_t from, int64_t to) {
		int a = j.pieceAt(from), b = j.pieceAt(to);
		for (;;) {
			int got = 0;
			readAhead(j, from, to - from);
			{
				std::unique_lock<std::mutex> l(j.mutex);
				if (j.cancelled || quit || j.state == State::Error) return;
				for (int p = a; p <= b; ++p) got += j.have[size_t(p)] ? 1 : 0;
				j.buffer = float(got) / float(b - a + 1);
				if (got == b - a + 1) { j.state = State::Ready; break; }
				if (!j.have[size_t(a)]) {
					l.unlock();
					j.handle.set_piece_deadline(lt::piece_index_t(a), 0);
					l.lock();
				}
				j.cv.wait_for(l, std::chrono::milliseconds(500));
			}
		}
		log(fmt("ready to play after %.0f s", std::chrono::duration<double>(Clock::now() - j.started).count()));
	}

	// ------------------------------------------------------------ HTTP server

	bool openServer() {
		int fd = ::socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0) return false;
		int one = 1;
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		sockaddr_in a;
		memset(&a, 0, sizeof(a));
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // only this iPad can reach it
		std::lock_guard<std::mutex> l(mutex);
		a.sin_port = htons(std::uint16_t(port));
		if (bind(fd, (sockaddr*)&a, sizeof(a)) != 0) {
			a.sin_port = 0; // the previous port is taken: use any free one
			if (bind(fd, (sockaddr*)&a, sizeof(a)) != 0) { ::close(fd); return false; }
		}
		socklen_t len = sizeof(a);
		if (listen(fd, 16) != 0 || getsockname(fd, (sockaddr*)&a, &len) != 0) { ::close(fd); return false; }
		fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
		port = ntohs(a.sin_port);
		listenFd = fd;
		return true;
	}

	std::atomic<bool> serverStop{false};

	void closeServer() {
		serverStop = true;
		if (acceptThread.joinable()) acceptThread.join();
		std::lock_guard<std::mutex> l(mutex);
		if (listenFd >= 0) ::close(listenFd);
		listenFd = -1;
	}

	void runServer() {
		serverStop = false;
		if (!openServer()) { log(fmt("could not open the local server: %s", strerror(errno))); return; }
		log(fmt("local server on port %d", port));
		int fd = listenFd;
		acceptThread = std::thread([this, fd] {
			while (!serverStop) {
				pollfd p = {fd, POLLIN, 0};
				int r = ::poll(&p, 1, 200);
				if (r == 0) continue;
				int c = r > 0 ? ::accept(fd, nullptr, nullptr) : -1;
				if (c < 0) { usleep(100000); continue; }
				++workers;
				std::thread([this, c] {
					try { serve(c); }
					catch (std::exception const& e) { log(fmt("connection ended: %s", e.what())); }
					::close(c);
					--workers;
				}).detach();
			}
		});
	}

	static bool clientGone(int c) {
		pollfd p = {c, POLLIN, 0};
		if (::poll(&p, 1, 0) <= 0) return false;
		if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) return true;
		char b;
		return (p.revents & POLLIN) && ::recv(c, &b, 1, MSG_PEEK) <= 0;
	}

	bool sendAll(Job* j, int c, char const* data, size_t n) {
		while (n > 0) {
			if (quit || (j && j->cancelled)) return false;
			pollfd p = {c, POLLOUT, 0};
			int r = ::poll(&p, 1, 250);
			if (r == 0) continue; // the player is paused or its buffer is full
			if (r < 0 || (p.revents & (POLLERR | POLLNVAL | POLLHUP))) return false;
#ifdef MSG_NOSIGNAL
			ssize_t s = ::send(c, data, n, MSG_NOSIGNAL);
#else
			ssize_t s = ::send(c, data, n, 0);
#endif
			if (s < 0) {
				if (errno == EINTR || errno == EAGAIN) continue;
				return false;
			}
			data += s;
			n -= size_t(s);
		}
		return true;
	}

	void reply(int c, char const* status) {
		std::string h = fmt("HTTP/1.1 %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", status);
		sendAll(nullptr, c, h.data(), h.size());
	}

	void serve(int c) {
		fcntl(c, F_SETFL, fcntl(c, F_GETFL, 0) | O_NONBLOCK);
		int one = 1;
#ifdef SO_NOSIGPIPE
		setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
		int buf = 128 * 1024;
		setsockopt(c, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
		(void)one;

		std::string req;
		auto deadline = Clock::now() + std::chrono::seconds(10);
		while (req.find("\r\n\r\n") == std::string::npos) {
			if (quit || req.size() > 16384 || Clock::now() > deadline) return;
			pollfd p = {c, POLLIN, 0};
			if (::poll(&p, 1, 250) <= 0) continue;
			char tmp[2048];
			ssize_t n = ::recv(c, tmp, sizeof(tmp), 0);
			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) return;
			if (n > 0) req.append(tmp, size_t(n));
		}

		bool head = req.compare(0, 5, "HEAD ") == 0;
		if (!head && req.compare(0, 4, "GET ") != 0) return reply(c, "405 Method Not Allowed");
		size_t s = req.find(' ') + 1;
		std::string path = req.substr(s, req.find(' ', s) - s);

		JobPtr jp = current();
		if (jp && serveMkv(*jp, c, path, head)) return;
		if (!jp || path != pathFor(*jp)) return reply(c, "404 Not Found");
		Job& j = *jp;
		{
			std::lock_guard<std::mutex> l(j.mutex);
			if (j.file < 0 || j.state == State::Error) { return reply(c, "404 Not Found"); }
		}

		int64_t first = 0, last = j.fileSize - 1;
		bool partial = false;
		std::string lower = req;
		for (char& ch : lower) if (ch >= 'A' && ch <= 'Z') ch = char(ch + 32);
		size_t r = lower.find("\r\nrange:");
		if (r != std::string::npos) {
			size_t eq = lower.find("bytes=", r), eol = lower.find("\r\n", r + 2);
			if (eq != std::string::npos && eq < eol) {
				std::string v = lower.substr(eq + 6, eol - eq - 6);
				size_t dash = v.find('-');
				if (dash != std::string::npos && v.find(',') == std::string::npos) {
					std::string x = v.substr(0, dash), y = v.substr(dash + 1);
					if (x.empty()) {
						first = std::max<int64_t>(0, j.fileSize - strtoll(y.c_str(), nullptr, 10));
					} else {
						first = strtoll(x.c_str(), nullptr, 10);
						if (!y.empty() && y[0] >= '0' && y[0] <= '9')
							last = std::min(last, int64_t(strtoll(y.c_str(), nullptr, 10)));
					}
					partial = true;
				}
			}
		}
		if (first < 0 || first >= j.fileSize || last < first) {
			std::string h = fmt("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%lld\r\n"
				"Content-Length: 0\r\nConnection: close\r\n\r\n", (long long)j.fileSize);
			sendAll(&j, c, h.data(), h.size());
			return;
		}

		std::string h = fmt("HTTP/1.1 %s\r\nContent-Type: video/mp4\r\nAccept-Ranges: bytes\r\n"
			"Content-Length: %lld\r\n", partial ? "206 Partial Content" : "200 OK", (long long)(last - first + 1));
		if (partial) h += fmt("Content-Range: bytes %lld-%lld/%lld\r\n", (long long)first, (long long)last, (long long)j.fileSize);
		h += "Connection: close\r\n\r\n";
		log(fmt("player asks for bytes %lld-%lld", (long long)first, (long long)last));
		if (!sendAll(&j, c, h.data(), h.size()) || head) return;

		// A jump to a part we do not have: forget the old read-ahead plan.
		{
			bool jump;
			{
				std::lock_guard<std::mutex> l(j.mutex);
				jump = !j.have[size_t(j.pieceAt(first))];
			}
			if (jump) forgetPlan(j);
		}

		int64_t pos = first;
		int planned = -1;
		auto gone = [c] { return clientGone(c); };
		while (pos <= last) {
			int p = j.pieceAt(pos);
			if (p != planned) {
				readAhead(j, pos, std::min(kReadAheadBytes, last - pos + 1));
				planned = p;
			}
			Piece data = getPiece(j, p, gone);
			if (!data) return;
			int64_t in = j.fileOffset + pos - int64_t(p) * j.pieceLength;
			int64_t n = std::min(last - pos + 1, int64_t(data->size()) - in);
			if (n <= 0) return;
			std::string changed;
			{
				std::lock_guard<std::mutex> l(j.mutex);
				for (auto const& x : j.patches) {
					if (x.first + int64_t(x.second.size()) <= pos || x.first >= pos + n) continue;
					if (changed.empty()) changed.assign(data->data() + in, size_t(n));
					for (size_t k = 0; k < x.second.size(); ++k) {
						int64_t at = x.first + int64_t(k) - pos;
						if (at >= 0 && at < n) changed[size_t(at)] = x.second[k];
					}
				}
			}
			if (!sendAll(&j, c, changed.empty() ? data->data() + in : changed.data(), size_t(n))) return;
			pos += n;
		}
	}

	std::string pathFor(Job& j) const {
		std::lock_guard<std::mutex> l(j.mutex);
		return j.mkv ? fmt("/%s/%d/a%d/index.m3u8", secret.c_str(), j.id, j.audioChosen)
			: fmt("/%s/%d/video.mp4", secret.c_str(), j.id);
	}

	// Returns false if the request is not for an MKV.
	bool serveMkv(Job& j, int c, std::string const& path, bool head) {
		std::shared_ptr<MkvPlayer> m;
		{
			std::lock_guard<std::mutex> l(j.mutex);
			if (j.file < 0 || j.state == State::Error) return false;
			m = j.mkv;
		}
		if (!m) return false;
		int audio = 0, part = 0, used = 0;
		std::string base = fmt("/%s/%d/", secret.c_str(), j.id);
		if (path.compare(0, base.size(), base) != 0) return false;
		std::string rest = path.substr(base.size());
		if (sscanf(rest.c_str(), "a%d/%n", &audio, &used) != 1 || used == 0) return false;
		rest = rest.substr(size_t(used));

		if (rest == "index.m3u8") {
			std::string list = m->playlist();
			std::string h = fmt("HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\nContent-Length: %d\r\n"
				"Connection: close\r\n\r\n", int(list.size()));
			log("player asks for the list of parts");
			if (sendAll(&j, c, h.data(), h.size()) && !head) sendAll(&j, c, list.data(), list.size());
			return true;
		}
		used = 0;
		if (sscanf(rest.c_str(), "%d.ts%n", &part, &used) != 1 || size_t(used) != rest.size() || part < 0
			|| size_t(part) >= m->mkv.segments.size()) return false;

		// The size is not known in advance, so it goes in chunks.
		std::string h = "HTTP/1.1 200 OK\r\nContent-Type: video/MP2T\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
		if (!sendAll(&j, c, h.data(), h.size()) || head) return true;
		TsWriter writer(audio >= 0 && !m->audio.empty(), [&](std::string const& data) {
			std::string size = fmt("%x\r\n", unsigned(data.size()));
			return sendAll(&j, c, size.data(), size.size()) && sendAll(&j, c, data.data(), data.size()) && sendAll(&j, c, "\r\n", 2);
		});
		auto alive = Clock::now();
		auto gone = [&] {
			if (j.cancelled || quit || clientGone(c)) return true;
			if (Clock::now() - alive < std::chrono::seconds(3)) return false;
			alive = Clock::now(); // the torrent is slow: send something, so that the player keeps waiting
			return !writer.keepAlive();
		};
		std::unique_lock<std::mutex> turn(j.segmentMutex, std::defer_lock);
		while (!turn.try_lock()) {
			if (gone()) return true;
			usleep(30000);
		}

		int64_t at = m->mkv.segments[size_t(part)].cluster;
		log(fmt("player asks for part %d of %d (%.0f s)", part + 1, int(m->mkv.segments.size()),
			double(m->mkv.segments[size_t(part)].time) / 1e9 - m->startTime()));
		bool jump;
		{
			std::lock_guard<std::mutex> l(j.mutex);
			// Anything but the next part is a jump: stop downloading what the viewer skipped.
			jump = !j.have[size_t(j.pieceAt(at))] && part != j.lastPart && part != j.lastPart + 1;
			j.lastPart = part;
		}
		if (jump) forgetPlan(j);

		m->note.clear();
		TorrentSource src(*this, j, gone);
		bool ok = m->segment(src, size_t(part), audio, writer, [&](MkvFrame&& f) { addMkvText(j, *m, f); });
		if (!m->note.empty() && part % 10 == 0) log(m->note);
		if (ok) sendAll(&j, c, "0\r\n\r\n", 5);
		else if (!gone()) log(fmt("part %d could not be made", part + 1));
		return true;
	}

	// Subtitles arrive mixed with the picture; keep each line the first time it is seen.
	void addMkvText(Job& j, MkvPlayer const& m, MkvFrame const& f) {
		std::string codec;
		size_t which = 0;
		{
			std::lock_guard<std::mutex> l(j.mutex);
			while (which < j.subs.size() && j.subs[which].mkvTrack != f.track) ++which;
			if (which == j.subs.size() || j.subs[which].track.cues.size() >= 100000) return;
			codec = j.subs[which].track.codec;
		}
		Cue cue;
		cue.text = mkvSubtitleText(codec, f.data, cue.positioned);
		if (cue.text.empty() || (cue.positioned && cue.text.size() < 3)) return;
		cue.start = double(f.time) / 1e9 - m.startTime();
		cue.end = cue.start + (f.duration > 0 ? double(f.duration) / 1e9 : 3);
		cue.loaded = true;
		std::lock_guard<std::mutex> l(j.mutex);
		auto& cues = j.subs[which].track.cues;
		auto it = std::upper_bound(cues.begin(), cues.end(), cue.start, [](double t, Cue const& x) { return t < x.start; });
		for (auto k = it; k != cues.begin();) {
			--k;
			if (k->start < cue.start - 0.0005) break;
			if (k->text == cue.text) return;
		}
		cues.insert(it, std::move(cue));
	}

	void forgetPlan(Job& j) {
		j.handle.clear_piece_deadlines();
		std::lock_guard<std::mutex> l(j.mutex);
		j.requested.clear();
		j.cv.notify_all();
	}

	void dropJob() {
		JobPtr j;
		{
			std::lock_guard<std::mutex> l(mutex);
			j.swap(job);
		}
		if (!j) return;
		j->cancelled = true;
		j->cv.notify_all();
		if (j->handle.is_valid()) ses->remove_torrent(j->handle, lt::session::delete_files);
	}
};

StreamCore::StreamCore(std::string downloadDir, LogFn log) : d(new Impl) {
	signal(SIGPIPE, SIG_IGN);
	d->dir = std::move(downloadDir);
	d->logFn = std::move(log);
	std::random_device rd;
	d->secret = fmt("%08x%08x", unsigned(rd()), unsigned(rd()));
	d->openSession();
	d->alertThread = std::thread([this] { d->alertLoop(); });
	d->runServer();
}

StreamCore::~StreamCore() {
	d->dropJob();
	d->quit = true;
	d->closeServer();
	while (d->workers > 0) usleep(20000);
	d->alertThread.join();
	d->ses.reset();
}

std::string StreamCore::start(std::string const& magnet) {
	if (strncasecmp(magnet.c_str(), "http", 4) == 0)
		return "This is the address of a web page. Open the page in Safari and tap its magnet link (the magnet icon), "
			"or copy that link and paste it here.";
	lt::error_code ec;
	lt::add_torrent_params p = lt::parse_magnet_uri(magnet, ec);
	if (ec) return "This is not a valid magnet link (" + ec.message() + ").";
	d->dropJob();

	p.save_path = d->dir;
	p.flags &= ~(lt::torrent_flags::paused | lt::torrent_flags::auto_managed);
	p.file_priorities.assign(10000, lt::dont_download); // nothing until a file is chosen
	int https = 0;
	for (auto const& t : p.trackers) https += t.compare(0, 6, "https:") == 0;

	auto j = std::make_shared<Job>();
	j->title = j->torrentName = p.name;
	for (char c : p.info_hash.to_string()) j->hash += fmt("%02x", unsigned((unsigned char)c));
	j->handle = d->ses->add_torrent(p, ec);
	if (ec) return "Could not start the torrent: " + ec.message();
	{
		std::lock_guard<std::mutex> l(d->mutex);
		j->id = d->nextId++;
		d->job = j;
	}
	d->log(fmt("magnet added: \"%s\", %d trackers (%d are https, not supported)", p.name.c_str(),
		int(p.trackers.size()), https));
	return "";
}

void StreamCore::stop() { d->dropJob(); }

std::vector<FileItem> StreamCore::videoFiles() const {
	std::vector<FileItem> out;
	JobPtr j = d->current();
	if (!j) return out;
	std::lock_guard<std::mutex> l(j->mutex);
	if (!j->info) return out;
	auto const& fs = j->info->files();
	for (int i = 0; i < fs.num_files(); ++i) {
		lt::file_index_t f(i);
		std::string name = fs.file_name(f).to_string();
		bool ok = hasVideoExtension(name);
		if (!ok && !isOtherVideo(name)) continue;
		// "Torrent/Season 1/file.mp4" -> "Season 1"
		std::string path = fs.file_path(f), folder;
		size_t a = path.find('/'), z = path.rfind('/');
		if (a != std::string::npos && z > a) folder = path.substr(a + 1, z - a - 1);
		out.push_back({i, name, folder, fs.file_size(f), ok});
	}
	std::sort(out.begin(), out.end(), [](FileItem const& a, FileItem const& b) {
		return a.folder != b.folder ? naturalLess(a.folder, b.folder) : naturalLess(a.name, b.name); });
	return out;
}

void StreamCore::selectFile(int index) {
	JobPtr j = d->current();
	if (!j) return;
	try {
		bool again;
		{
			std::lock_guard<std::mutex> l(j->mutex);
			if (!j->info || index < 0 || index >= j->info->num_files()) return;
			if (j->file == index && j->state != State::Error) return; // already open
			again = j->file >= 0;
		}
		if (again) {
			JobPtr next = d->changeFile(j);
			if (!next) return;
			j = next;
		}
		d->select(j, index);
	}
	catch (std::exception const& e) { j->fail(fmt("Internal error: %s", e.what())); }
}

std::vector<SubtitleInfo> StreamCore::subtitles() const {
	std::vector<SubtitleInfo> out;
	JobPtr j = d->current();
	if (!j) return out;
	std::lock_guard<std::mutex> l(j->mutex);
	for (size_t i = 0; i < j->subs.size(); ++i)
		out.push_back({int(i), j->subs[i].track.language, j->subs[i].track.name, j->subs[i].file >= 0});
	return out;
}

void StreamCore::selectSubtitle(int id) {
	JobPtr j = d->current();
	if (!j) return;
	std::lock_guard<std::mutex> l(j->mutex);
	j->subChosen = id >= 0 && id < int(j->subs.size()) ? id : -1;
	j->cv.notify_all();
}

std::string StreamCore::subtitleAt(double seconds) {
	JobPtr j = d->current();
	if (!j) return "";
	std::lock_guard<std::mutex> l(j->mutex);
	if (std::abs(seconds - j->subTime) > 5) j->cv.notify_all(); // a jump
	j->subTime = seconds;
	if (j->subChosen < 0) return "";
	auto const& cues = j->subs[size_t(j->subChosen)].track.cues;
	auto it = std::upper_bound(cues.begin(), cues.end(), seconds, [](double t, Cue const& c) { return t < c.start; });
	// Lines may overlap. Signs on the picture go above the dialogue, two at most.
	std::vector<std::string> said, signs;
	for (int n = 0; it != cues.begin() && n < 200; ++n) {
		--it;
		if (it->end <= seconds || it->text.empty()) continue;
		auto& list = it->positioned ? signs : said;
		if (list.size() < (it->positioned ? 2u : 4u) && std::find(list.begin(), list.end(), it->text) == list.end()) list.push_back(it->text);
	}
	std::string out;
	for (auto* list : {&signs, &said})
		for (size_t i = list->size(); i-- > 0;) out += (out.empty() ? "" : "\n") + (*list)[i];
	return out;
}

std::vector<AudioInfo> StreamCore::audioTracks() const {
	std::vector<AudioInfo> out;
	JobPtr j = d->current();
	if (!j) return out;
	std::lock_guard<std::mutex> l(j->mutex);
	if (j->mkv) for (MkvAudio const& a : j->mkv->audio) out.push_back({a.language, a.name, a.codec});
	return out;
}

int StreamCore::audioTrack() const {
	JobPtr j = d->current();
	if (!j) return -1;
	std::lock_guard<std::mutex> l(j->mutex);
	return j->audioChosen;
}

void StreamCore::selectAudio(int index) {
	JobPtr j = d->current();
	if (!j) return;
	std::lock_guard<std::mutex> l(j->mutex);
	if (j->mkv && index >= 0 && index < int(j->mkv->audio.size())) j->audioChosen = index;
}

bool StreamCore::subtitleLoading() const {
	JobPtr j = d->current();
	if (!j) return false;
	std::lock_guard<std::mutex> l(j->mutex);
	if (j->subChosen < 0) return false;
	auto const& s = j->subs[size_t(j->subChosen)];
	if (s.file >= 0) return !s.loaded;
	for (Cue const& c : s.track.cues) if (c.start <= j->subTime && c.end > j->subTime) return !c.loaded;
	return false;
}

Status StreamCore::status() const {
	Status s;
	JobPtr j = d->current();
	if (!j) return s;
	{
		std::lock_guard<std::mutex> l(j->mutex);
		s.state = j->state;
		s.title = j->title;
		s.torrentName = j->torrentName;
		s.hash = j->hash;
		s.videoCount = j->videoCount;
		s.file = j->file;
		s.error = j->error;
		s.videoInfo = j->videoInfo;
		s.buffer = j->buffer;
		if (j->file >= 0 && !j->have.empty()) {
			int a = j->pieceAt(0), b = j->lastPiece(), got = 0;
			for (int p = a; p <= b; ++p) got += j->have[size_t(p)] ? 1 : 0;
			s.fileProgress = float(got) / float(b - a + 1);
		}
	}
	try {
		lt::torrent_status t = j->handle.status({});
		s.peers = t.num_peers;
		s.seeds = t.num_seeds;
		s.downRate = t.download_payload_rate;
		s.upRate = t.upload_payload_rate;
	} catch (std::exception const&) {
		// the torrent is being closed
	}
	return s;
}

std::string StreamCore::url() const {
	JobPtr j = d->current();
	if (!j) return "";
	std::string path = d->pathFor(*j);
	std::lock_guard<std::mutex> l(d->mutex);
	return fmt("http://127.0.0.1:%d%s", d->port, path.c_str());
}

void StreamCore::freeMemory() {
	if (JobPtr j = d->current()) {
		{
			std::lock_guard<std::mutex> l(j->mutex);
			j->cache.clear();
			j->cacheBytes = 0;
		}
		// Writes what is waiting to the storage and forgets the rest.
		try { j->handle.flush_cache(); } catch (std::exception const&) {}
	}
#ifdef __APPLE__
	malloc_zone_pressure_relief(nullptr, 0);
#else
	malloc_trim(0);
#endif
}

void StreamCore::setBackground(bool on) {
	lt::settings_pack p;
	p.set_int(lt::settings_pack::download_rate_limit, on ? 16 * 1024 : 0); // 0 = no limit
	p.set_int(lt::settings_pack::upload_rate_limit, on ? 8 * 1024 : 100 * 1024);
	d->ses->apply_settings(p);
	if (on) freeMemory();
}

void StreamCore::restartServer() {
	d->closeServer();
	d->runServer();
}

} // namespace ts
