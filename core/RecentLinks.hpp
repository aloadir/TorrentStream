// The last links that were opened, newest first. Each torrent appears only once.
#pragma once
#include <algorithm>
#include <string>
#include <vector>

namespace ts {

struct RecentLink {
	std::string hash, title, magnet;
};

class RecentLinks {
public:
	static std::size_t const kMax = 8;

	// Used to restore the saved list, oldest first, and when a link is opened.
	void add(RecentLink link) {
		for (std::size_t i = 0; i < _items.size(); ++i) {
			if (_items[i].hash != link.hash) continue;
			if (link.title.empty()) link.title = _items[i].title; // keep the title already known
			_items.erase(_items.begin() + std::ptrdiff_t(i));
			break;
		}
		_items.insert(_items.begin(), std::move(link));
		if (_items.size() > kMax) _items.resize(kMax);
	}

	// The real title arrives after the link is opened. Returns true if something changed.
	bool setTitle(std::string const& hash, std::string const& title) {
		if (hash.empty() || title.empty()) return false;
		for (RecentLink& r : _items) {
			if (r.hash != hash) continue;
			if (r.title == title) return false;
			r.title = title;
			return true;
		}
		return false;
	}

	void remove(std::size_t i) {
		if (i < _items.size()) _items.erase(_items.begin() + std::ptrdiff_t(i));
	}

	std::vector<RecentLink> const& items() const { return _items; }

private:
	std::vector<RecentLink> _items;
};

} // namespace ts
