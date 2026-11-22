// SPDX-License-Identifier: GPL-3.0-or-later
//
// online.ini (O3 phase B): the lobby's settings beside the program, `key=value` lines (UTF-8;
// '#' starts a comment). Keys: broker (the last broker address), recent (up to 5 addresses,
// comma-separated, newest first), nick, delay_mode (auto or fixed), delay_adjust (-1-1) or delay
// (1-8, for rooms this player creates), side (left or right: the view this player wants),
// fullscreen (0 or 1), rollback (off, auto or 1-7; also a settings item), and the resume keys rt-boot
// writes when a match ends so that the next start goes back to the room (resume_room,
// resume_host, resume_broker; cleared once used).
#pragma once

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace rt::boot::lobby {

class OnlineIni {
public:
	bool load(const std::string& path) {
		path_ = path;
		kv_.clear();
		std::ifstream in(path, std::ios::binary);
		if (!in) return false;
		std::string line;
		while (std::getline(in, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.size() >= 3 && uint8_t(line[0]) == 0xef && uint8_t(line[1]) == 0xbb && uint8_t(line[2]) == 0xbf) line.erase(0, 3);
			if (line.empty() || line[0] == '#' || line[0] == '[') continue;
			const size_t eq = line.find('=');
			if (eq == std::string::npos) continue;
			kv_[trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
		}
		return true;
	}
	bool save() const {
		if (path_.empty()) return false;
		const std::string tmp = path_ + ".tmp";
		{
			std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
			if (!out) return false;
			out << "# online.ini: rt-boot --lobby's settings (O3 phase B); written by the program\n";
			for (const auto& [k, v] : kv_) out << k << '=' << v << '\n';
			if (!out) return false;
		}
		std::remove(path_.c_str());
		return std::rename(tmp.c_str(), path_.c_str()) == 0;
	}
	const std::string& path() const { return path_; }
	void set_path(const std::string& p) { path_ = p; }

	std::string get(const std::string& k, const std::string& def = "") const {
		const auto it = kv_.find(k);
		return it == kv_.end() ? def : it->second;
	}
	int get_int(const std::string& k, int def) const {
		const std::string v = get(k);
		if (v.empty()) return def;
		char* e = nullptr;
		const long x = std::strtol(v.c_str(), &e, 10);
		return (e && *e == 0) ? int(x) : def;
	}
	void set(const std::string& k, const std::string& v) { kv_[k] = sanitize(v); }
	void set_int(const std::string& k, int v) { kv_[k] = std::to_string(v); }
	void erase(const std::string& k) { kv_.erase(k); }

	std::vector<std::string> recent() const {
		std::vector<std::string> out;
		std::stringstream ss(get("recent"));
		std::string item;
		while (std::getline(ss, item, ',')) {
			item = trim(item);
			if (!item.empty() && std::find(out.begin(), out.end(), item) == out.end()) out.push_back(item);
		}
		return out;
	}
	// `addr` first in the recent list (at most 5).
	void add_recent(const std::string& addr) {
		std::vector<std::string> r = recent();
		r.erase(std::remove(r.begin(), r.end(), addr), r.end());
		r.insert(r.begin(), addr);
		if (r.size() > 5) r.resize(5);
		std::string s;
		for (const std::string& a : r) s += (s.empty() ? "" : ",") + a;
		set("recent", s);
	}

	static std::string trim(const std::string& s) {
		size_t a = 0, b = s.size();
		while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
		while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
		return s.substr(a, b - a);
	}

private:
	// One line per value: no line breaks or control characters.
	static std::string sanitize(const std::string& v) {
		std::string o;
		for (char c : v)
			if (uint8_t(c) >= 0x20 && c != 0x7f) o.push_back(c);
		return trim(o);
	}
	std::string path_;
	std::map<std::string, std::string> kv_;
};

}  // namespace rt::boot::lobby
