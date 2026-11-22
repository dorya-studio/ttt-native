// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_mc: libmc HLE over a host directory per card (runtime/mc/README.md).
#include "rt_mc/mc.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace rt::mc {

namespace {

constexpr size_t kMaxName = 31;

bool valid_component(const std::string &c) {
	if (c.empty() || c.size() > kMaxName) return false;
	for (unsigned char ch : c)
		if (ch < 0x20 || ch == 0x7f || ch == '\\' || ch == ':' || ch == '*' || ch == '?') return false;
	return true;
}

// '*' matches any run, '?' one character.
bool wild_match(const char *p, const char *s) {
	if (*p == '\0') return *s == '\0';
	if (*p == '*') return wild_match(p + 1, s) || (*s && wild_match(p, s + 1));
	if (*s && (*p == '?' || *p == *s)) return wild_match(p + 1, s + 1);
	return false;
}

// Splits a card path into components; resolves "." and ".." without leaving the root. A name
// without a leading '/' starts from `base` (the current directory).
bool split_path(const char *name, std::vector<std::string> *out, bool last_may_wild,
                const std::vector<std::string> &base = {}) {
	std::string path(name ? name : "");
	if (path.empty() || path[0] != '/') *out = base;
	else out->clear();
	std::string cur;
	path.push_back('/');
	for (size_t i = 0; i < path.size(); ++i) {
		if (path[i] != '/') {
			cur.push_back(path[i]);
			continue;
		}
		if (cur.empty() || cur == ".") {
		} else if (cur == "..") {
			if (!out->empty()) out->pop_back();
		} else {
			out->push_back(cur);
		}
		cur.clear();
	}
	for (size_t i = 0; i < out->size(); ++i) {
		const std::string &c = (*out)[i];
		if (last_may_wild && i + 1 == out->size()) {
			if (c.empty() || c.size() > kMaxName) return false;
			continue;
		}
		if (!valid_component(c)) return false;
	}
	return true;
}

DirEntry make_entry(const char *name, uint16_t attr, uint32_t size) {
	DirEntry e;
	std::memset(&e, 0, sizeof e);
	std::strncpy(e.name, name, sizeof e.name - 1);
	e.attr = attr;
	e.size = size;
	return e;
}

constexpr uint16_t kDirAttr = kAttrReadable | kAttrWriteable | kAttrExecutable | kAttrSubdir |
                              kAttrClosed | kAttr0400 | kAttrExists;
// [V Play! Source/iop/Iop_McServ.cpp:1306, the attributes of a file entry]
constexpr uint16_t kFileAttr = kAttr0400 | kAttrExists | kAttrClosed | kAttrFile | kAttrReadable |
                               kAttrWriteable | kAttrExecutable;

} // namespace

Mc::~Mc() {
	for (File &f : files_)
		if (f.fp) std::fclose(f.fp);
}

void Mc::SetCardDir(int port, std::string dir) {
	if (port < 0 || port >= kPorts) return;
	cards_[static_cast<size_t>(port)] = Card{std::move(dir), false, {}};
}

int Mc::Init() {
	inited_ = true;
	return 0;
}

int Mc::issue(int func, int result) {
	pending_ = true;
	pending_func_ = func;
	pending_result_ = result;
	return 0;
}

int Mc::Sync(int /*mode*/, int *cmd, int *result) {
	if (!pending_) return kSyncNone;
	pending_ = false;
	if (cmd) *cmd = pending_func_;
	if (result) *result = pending_result_;
	return kSyncFinished;
}

bool Mc::card_ready(int port, int slot, int *err) const {
	if (port < 0 || port >= kPorts || slot != 0 || cards_[static_cast<size_t>(port)].dir.empty()) {
		*err = kResNoCard;
		return false;
	}
	std::error_code ec;
	if (!fs::is_directory(cards_[static_cast<size_t>(port)].dir, ec)) {
		*err = kResNoFormat;
		return false;
	}
	return true;
}

bool Mc::card_parts(int port, const char *name, std::vector<std::string> *out, bool last_may_wild) const {
	return split_path(name, out, last_may_wild, cards_[static_cast<size_t>(port)].cwd);
}

bool Mc::host_path(int port, const char *name, std::string *out) const {
	std::vector<std::string> parts;
	if (!card_parts(port, name, &parts, false)) return false;
	fs::path p(cards_[static_cast<size_t>(port)].dir);
	for (const std::string &c : parts) p /= c;
	*out = p.string();
	return true;
}

uint32_t Mc::used_clusters(int port) const {
	uint32_t used = 0;
	std::error_code ec;
	for (auto it = fs::recursive_directory_iterator(cards_[static_cast<size_t>(port)].dir, ec);
	     !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
		std::error_code ec2;
		if (it->is_directory(ec2)) {
			used += 1;
		} else {
			const auto sz = it->file_size(ec2);
			if (!ec2) used += static_cast<uint32_t>((sz + kClusterSize - 1) / kClusterSize);
		}
	}
	return used;
}

int Mc::GetInfo(int port, int slot, int *type, int *free_clusters, int *format) {
	if (!inited_) return -1;
	int err = 0;
	if (!card_ready(port, slot, &err)) {
		if (type) *type = err == kResNoFormat ? 2 : 0;
		if (free_clusters) *free_clusters = 0;
		if (format) *format = 0;
		return issue(kFuncGetInfo, err);
	}
	Card &c = cards_[static_cast<size_t>(port)];
	const uint32_t used = std::min(used_clusters(port), kCardClusters);
	if (type) *type = 2; // PS2 card [V Play! Iop_McServ.cpp:397]
	if (free_clusters) *free_clusters = static_cast<int>(kCardClusters - used);
	if (format) *format = 1;
	const int r = c.known ? kResSucceed : kResChangedCard;
	c.known = true;
	return issue(kFuncGetInfo, r);
}

int Mc::Open(int port, int slot, const char *name, int mode) {
	if (!inited_) return -1;
	if (mode & kDir) { // the SCE libmc's sceMcMkdir
		Mkdir(port, slot, name);
		pending_func_ = kFuncOpen;
		return 0;
	}
	int err = 0;
	if (!card_ready(port, slot, &err)) return issue(kFuncOpen, err);
	std::string path;
	if (!host_path(port, name, &path)) return issue(kFuncOpen, kResNoEntry);
	std::error_code ec;
	if (fs::is_directory(path, ec)) return issue(kFuncOpen, kResDeniedPermit);
	const bool exists = fs::exists(path, ec);
	if (!exists && !(mode & kCreat)) return issue(kFuncOpen, kResNoEntry);
	if (!exists && !fs::is_directory(fs::path(path).parent_path(), ec)) return issue(kFuncOpen, kResNoEntry);
	int fd = -1;
	for (int i = 0; i < kMaxFiles; ++i)
		if (!files_[static_cast<size_t>(i)].fp) { fd = i; break; }
	if (fd < 0) return issue(kFuncOpen, kResUpLimitHandle);
	if (!exists || (mode & kTrunc)) {
		std::FILE *c = std::fopen(path.c_str(), "wb");
		if (!c) return issue(kFuncOpen, kResNoEntry);
		std::fclose(c);
	}
	std::FILE *fp = std::fopen(path.c_str(), "r+b");
	if (!fp) return issue(kFuncOpen, kResNoEntry);
	File &f = files_[static_cast<size_t>(fd)];
	f.fp = fp;
	f.port = port;
	f.can_read = (mode & kRdOnly) != 0;
	f.can_write = (mode & kWrOnly) != 0;
	return issue(kFuncOpen, fd);
}

int Mc::Close(int fd) {
	if (fd < 0 || fd >= kMaxFiles || !files_[static_cast<size_t>(fd)].fp) return issue(kFuncClose, kResNoEntry);
	File &f = files_[static_cast<size_t>(fd)];
	std::fclose(f.fp);
	f = File{};
	return issue(kFuncClose, kResSucceed);
}

int Mc::Read(int fd, void *buf, int size) {
	if (fd < 0 || fd >= kMaxFiles || !files_[static_cast<size_t>(fd)].fp || size < 0 || (!buf && size))
		return issue(kFuncRead, kResNoEntry);
	File &f = files_[static_cast<size_t>(fd)];
	if (!f.can_read) return issue(kFuncRead, kResDeniedPermit);
	std::fflush(f.fp);
	// Through a buffer of ours: buf may be guest memory under write tracking (rt_os
	// WriteTrack), where a read() by the system into a clean page fails instead of faulting.
	std::vector<uint8_t> tmp(static_cast<size_t>(size));
	const size_t n = std::fread(tmp.data(), 1, tmp.size(), f.fp);
	if (n) std::memcpy(buf, tmp.data(), n);
	return issue(kFuncRead, static_cast<int>(n));
}

int Mc::Write(int fd, const void *buf, int size) {
	if (fd < 0 || fd >= kMaxFiles || !files_[static_cast<size_t>(fd)].fp || size < 0 || (!buf && size))
		return issue(kFuncWrite, kResNoEntry);
	File &f = files_[static_cast<size_t>(fd)];
	if (!f.can_write) return issue(kFuncWrite, kResDeniedPermit);
	// Space check: the clusters this write adds past the current end of file.
	const long pos = std::ftell(f.fp);
	std::fseek(f.fp, 0, SEEK_END);
	const long end = std::ftell(f.fp);
	std::fseek(f.fp, pos, SEEK_SET);
	const long new_end = std::max(end, pos + size);
	const auto clusters = [](long b) { return static_cast<uint32_t>((b + kClusterSize - 1) / kClusterSize); };
	const uint32_t used = used_clusters(f.port);
	const uint32_t free_now = used >= kCardClusters ? 0 : kCardClusters - used;
	if (clusters(new_end) - clusters(end) > free_now) return issue(kFuncWrite, kResFullDevice);
	const size_t n = std::fwrite(buf, 1, static_cast<size_t>(size), f.fp);
	std::fflush(f.fp);
	return issue(kFuncWrite, static_cast<int>(n));
}

int Mc::Seek(int fd, int offset, int origin) {
	if (fd < 0 || fd >= kMaxFiles || !files_[static_cast<size_t>(fd)].fp || origin < 0 || origin > 2)
		return issue(kFuncSeek, kResNoEntry);
	File &f = files_[static_cast<size_t>(fd)];
	const int whence = origin == 0 ? SEEK_SET : origin == 1 ? SEEK_CUR : SEEK_END;
	if (std::fseek(f.fp, offset, whence) != 0) return issue(kFuncSeek, kResNoEntry);
	return issue(kFuncSeek, static_cast<int>(std::ftell(f.fp)));
}

int Mc::Mkdir(int port, int slot, const char *name) {
	if (!inited_) return -1;
	int err = 0;
	if (!card_ready(port, slot, &err)) return issue(kFuncMkdir, err);
	std::string path;
	if (!host_path(port, name, &path)) return issue(kFuncMkdir, kResNoEntry);
	std::error_code ec;
	if (fs::exists(path, ec)) return issue(kFuncMkdir, kResNoEntry); // already exists [T]
	if (!fs::is_directory(fs::path(path).parent_path(), ec)) return issue(kFuncMkdir, kResNoEntry);
	if (!fs::create_directory(path, ec)) return issue(kFuncMkdir, kResNoEntry);
	return issue(kFuncMkdir, kResSucceed);
}

int Mc::Delete(int port, int slot, const char *name) {
	if (!inited_) return -1;
	int err = 0;
	if (!card_ready(port, slot, &err)) return issue(kFuncDelete, err);
	std::string path;
	if (!host_path(port, name, &path) || path == fs::path(cards_[static_cast<size_t>(port)].dir).string())
		return issue(kFuncDelete, kResNoEntry);
	std::error_code ec;
	if (!fs::exists(path, ec)) return issue(kFuncDelete, kResNoEntry);
	if (fs::is_directory(path, ec) && !fs::is_empty(path, ec)) return issue(kFuncDelete, kResNotEmpty);
	if (!fs::remove(path, ec)) return issue(kFuncDelete, kResNoEntry);
	return issue(kFuncDelete, kResSucceed);
}

int Mc::GetDir(int port, int slot, const char *name, unsigned mode, int maxent, DirEntry *table) {
	if (!inited_) return -1;
	int err = 0;
	if (!card_ready(port, slot, &err)) return issue(kFuncGetDir, err);
	if (mode == 0) {
		dir_list_.clear();
		dir_next_ = 0;
		std::vector<std::string> parts;
		if (!card_parts(port, name, &parts, true)) return issue(kFuncGetDir, kResNoEntry);
		std::string pattern = "*";
		if (!parts.empty()) {
			pattern = parts.back();
			parts.pop_back();
		}
		fs::path dir(cards_[static_cast<size_t>(port)].dir);
		for (const std::string &c : parts) dir /= c;
		std::error_code ec;
		if (!fs::is_directory(dir, ec)) return issue(kFuncGetDir, kResNoEntry);
		std::vector<DirEntry> found;
		if (!parts.empty()) {
			if (wild_match(pattern.c_str(), ".")) dir_list_.push_back(make_entry(".", kDirAttr, 0));
			if (wild_match(pattern.c_str(), "..")) dir_list_.push_back(make_entry("..", kDirAttr, 0));
		}
		for (auto it = fs::directory_iterator(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
			const std::string n = it->path().filename().string();
			if (!valid_component(n) || !wild_match(pattern.c_str(), n.c_str())) continue;
			std::error_code ec2;
			if (it->is_directory(ec2)) {
				uint32_t count = 2;
				for (auto sub = fs::directory_iterator(it->path(), ec2); !ec2 && sub != fs::directory_iterator();
				     sub.increment(ec2))
					++count;
				found.push_back(make_entry(n.c_str(), kDirAttr, count));
			} else {
				const auto sz = it->file_size(ec2);
				found.push_back(make_entry(n.c_str(), kFileAttr, ec2 ? 0u : static_cast<uint32_t>(sz)));
			}
		}
		std::sort(found.begin(), found.end(),
		          [](const DirEntry &a, const DirEntry &b) { return std::strcmp(a.name, b.name) < 0; });
		dir_list_.insert(dir_list_.end(), found.begin(), found.end());
	}
	int n = 0;
	while (n < maxent && dir_next_ < dir_list_.size()) {
		if (table) table[n] = dir_list_[dir_next_];
		++n;
		++dir_next_;
	}
	return issue(kFuncGetDir, n);
}

int Mc::Format(int port, int slot) {
	if (!inited_) return -1;
	if (port < 0 || port >= kPorts || slot != 0 || cards_[static_cast<size_t>(port)].dir.empty())
		return issue(kFuncFormat, kResNoCard);
	const fs::path root(cards_[static_cast<size_t>(port)].dir);
	std::error_code ec;
	if (fs::is_directory(root, ec)) {
		for (auto it = fs::directory_iterator(root, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
			std::error_code ec2;
			fs::remove_all(it->path(), ec2);
		}
	} else if (!fs::create_directories(root, ec)) {
		return issue(kFuncFormat, -1);
	}
	cards_[static_cast<size_t>(port)].cwd.clear();
	return issue(kFuncFormat, kResSucceed);
}

std::string Mc::CurrentDir(int port) const {
	if (port < 0 || port >= kPorts) return "/";
	std::string s;
	for (const std::string &c : cards_[static_cast<size_t>(port)].cwd) s += "/" + c;
	return s.empty() ? "/" : s;
}

int Mc::ChDir(int port, int slot, const char *name, std::string *old_dir) {
	if (!inited_) return -1;
	int err = 0;
	if (!card_ready(port, slot, &err)) return issue(kFuncChDir, err);
	if (old_dir) *old_dir = CurrentDir(port);
	std::vector<std::string> parts;
	if (!card_parts(port, name, &parts, false)) return issue(kFuncChDir, kResNoEntry);
	fs::path p(cards_[static_cast<size_t>(port)].dir);
	for (const std::string &c : parts) p /= c;
	std::error_code ec;
	if (!fs::is_directory(p, ec)) return issue(kFuncChDir, kResNoEntry);
	cards_[static_cast<size_t>(port)].cwd = std::move(parts);
	return issue(kFuncChDir, kResSucceed);
}

} // namespace rt::mc
