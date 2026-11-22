// SPDX-License-Identifier: GPL-3.0-or-later
//
// The simulation profile (online versus): the settings of an rt-boot run that change guest state, as sorted
// "key=value" lines, and a 64-bit id over them. Two runs with the same profile id and the same
// inputs give the same guest state at every VBLANK (the study's runs A-C); two peers of a match
// compare the ids at HELLO and refuse to play when they differ. Render-only settings (scale,
// packs, display FBP, the window, the renderer, stage worker count) are not in it.
//
// The files (ELF, module, VU AOT modules) enter by a hash of their bytes, or a compiled module by
// the identity of its sources in PATH.id (R7, set_file). `build` (the rt-boot
// executable's own hash) is kept apart: it is reported and compared as a warning only, since a
// Mac and a Windows build of the same source differ in bytes (cross-play, O3).
#pragma once

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace rt::boot {

// FNV-1a 64 over bytes (the profile's text and small things; not for bulk memory).
inline uint64_t fnv1a64(const void* p, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
	const auto* b = static_cast<const uint8_t*>(p);
	for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
	return h;
}

// A file's bytes hashed in 1 MiB pieces; 0 when it cannot be read.
inline uint64_t file_hash(const std::string& path) {
	if (path.empty()) return 0;
	std::FILE* f = std::fopen(path.c_str(), "rb");
	if (!f) return 0;
	std::vector<uint8_t> buf(size_t(1) << 20);
	uint64_t h = 0xcbf29ce484222325ull, total = 0;
	for (;;) {
		const size_t n = std::fread(buf.data(), 1, buf.size(), f);
		if (!n) break;
		h = fnv1a64(buf.data(), n, h);
		total += n;
	}
	std::fclose(f);
	h = fnv1a64(&total, sizeof total, h);
	return h ? h : 1;
}

class SimProfile {
public:
	void set(const std::string& key, const std::string& value) { kv_[key] = value; }
	void set(const std::string& key, long long value) { kv_[key] = std::to_string(value); }
	// R7: a compiled module (the game's, the VU AOT modules) enters by its sources' identity when
	// PATH.id exists (written by its build: tools/module_id.py, scripts/windows/build-module.ps1),
	// so a Mac .dylib and a Windows .dll built from the same C have one profile (cross-play).
	void set_file(const std::string& key, const std::string& path) {
		if (path.empty()) {
			kv_[key] = "none";
			return;
		}
		if (std::FILE* f = std::fopen((path + ".id").c_str(), "rb")) {
			char line[80] = {};
			const bool got = std::fgets(line, sizeof line, f) != nullptr;
			std::fclose(f);
			std::string id = got ? line : "";
			while (!id.empty() && (id.back() == '\n' || id.back() == '\r' || id.back() == ' ')) id.pop_back();
			if (!id.empty()) {
				kv_[key] = "id-" + id;
				return;
			}
		}
		char b[24];
		std::snprintf(b, sizeof b, "%016llx", (unsigned long long)file_hash(path));
		kv_[key] = b;
	}
	const std::map<std::string, std::string>& entries() const { return kv_; }
	std::string get(const std::string& key) const {
		const auto it = kv_.find(key);
		return it == kv_.end() ? std::string() : it->second;
	}
	// "key=value" lines in key order, one per line.
	std::string text() const {
		std::string t;
		for (const auto& [k, v] : kv_) t += k + "=" + v + "\n";
		return t;
	}
	uint64_t id() const {
		const std::string t = text();
		return fnv1a64(t.data(), t.size());
	}
	// The keys whose values differ between this profile and `other` ("key: ours / theirs" lines).
	std::string diff(const SimProfile& other) const {
		std::string d;
		std::map<std::string, std::pair<std::string, std::string>> all;
		for (const auto& [k, v] : kv_) all[k].first = v;
		for (const auto& [k, v] : other.kv_) all[k].second = v;
		for (const auto& [k, p] : all)
			if (p.first != p.second)
				d += k + ": " + (p.first.empty() ? "-" : p.first) + " / " + (p.second.empty() ? "-" : p.second) + "\n";
		return d;
	}
	// Parses text() back (the peer's profile as sent in HELLO).
	static SimProfile parse(const std::string& t) {
		SimProfile p;
		size_t at = 0;
		while (at < t.size()) {
			size_t e = t.find('\n', at);
			if (e == std::string::npos) e = t.size();
			const std::string line = t.substr(at, e - at);
			const size_t eq = line.find('=');
			if (eq != std::string::npos) p.kv_[line.substr(0, eq)] = line.substr(eq + 1);
			at = e + 1;
		}
		return p;
	}

private:
	std::map<std::string, std::string> kv_;
};

}  // namespace rt::boot
