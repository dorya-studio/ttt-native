// SPDX-License-Identifier: GPL-3.0-or-later
#include "local_setup.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>

#include "build/iso9660.h"
#include "build/modbuild.h"
#include "build/proc.h"
#include "lobby.h"
#include "lobby_ui.h"
#include "rt_cdvd/cdvd.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace rt::boot::setup {

namespace fs = std::filesystem;
using namespace rt::boot::lobby;

namespace {

std::string env(const char* k) {
	const char* v = std::getenv(k);
	return v && *v ? std::string(v) : std::string();
}

std::string join(const std::string& a, const std::string& b) { return (fs::path(a) / b).string(); }

bool exists_file(const std::string& p) {
	std::error_code ec;
	return !p.empty() && fs::is_regular_file(p, ec);
}

std::string read_line(const std::string& path) {
	std::vector<uint8_t> b;
	if (!rc::build::read_whole(path, b)) return std::string();
	std::string s(b.begin(), b.end());
	while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
	return s;
}

std::string recorded_iso(const Paths& p) {
	std::vector<uint8_t> b;
	if (!rc::build::read_whole(p.setup_file, b)) return std::string();
	const std::string t(b.begin(), b.end());
	size_t at = 0;
	while (at < t.size()) {
		size_t e = t.find('\n', at);
		if (e == std::string::npos) e = t.size();
		std::string line = t.substr(at, e - at);
		at = e + 1;
		while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
		if (line.rfind("iso=", 0) == 0) return line.substr(4);
	}
	return std::string();
}

bool record_iso(const Paths& p, const std::string& iso) {
	std::string abs = iso;
	std::error_code ec;
	const fs::path a = fs::absolute(iso, ec);
	if (!ec) abs = a.string();
	const std::string t = "# rt-boot's local translation: the disc image the module was built from\niso=" + abs + "\n";
	return rc::build::write_whole(p.setup_file, t.data(), t.size());
}

}  // namespace

Paths paths(const std::string& data_dir) {
	Paths p;
	const std::string self = rc::build::self_path();
	const std::string exe_dir = self.empty() ? std::string(".") : fs::path(self).parent_path().string();
	if (!data_dir.empty()) {
		p.data_dir = data_dir;
	} else if (exists_file(join(exe_dir, "portable.txt"))) {
		p.data_dir = join(exe_dir, "data");
	} else {
#if defined(_WIN32)
		const std::string base = env("LOCALAPPDATA").empty() ? env("USERPROFILE") : env("LOCALAPPDATA");
		p.data_dir = join(base, "TTT-Native");
#elif defined(__APPLE__)
		p.data_dir = join(env("HOME"), "Library/Application Support/TTT-Native");
#else
		p.data_dir = env("XDG_DATA_HOME").empty() ? join(env("HOME"), ".local/share/ttt-native") : join(env("XDG_DATA_HOME"), "ttt-native");
#endif
	}
	p.module_dir = join(p.data_dir, "module");
	p.card_dir = join(p.data_dir, "card");
	p.setup_file = join(p.data_dir, "setup.txt");
	p.recipe_dir = rc::build::find_recipe("ttt");
	return p;
}

Installed installed(const Paths& p) {
	Installed in;
	in.module = join(p.module_dir, rc::build::module_file_name("ttt"));
	in.vu1 = join(p.module_dir, rc::build::module_file_name("vu1"));
	in.vu0 = join(p.module_dir, rc::build::module_file_name("vu0"));
	in.iso = recorded_iso(p);
	if (p.recipe_dir.empty()) {
		in.why = "The game recipe (recipe/ttt) is missing beside the program. Extract the whole archive again.";
		return in;
	}
	rc::build::Recipe r;
	std::string err;
	if (!rc::build::load_recipe(p.recipe_dir, r, err)) {
		in.why = err;
		return in;
	}
	if (!exists_file(in.module)) {
		in.why = "First run: the game module is built from your disc image.";
		return in;
	}
	for (const auto& [k, path] : {std::pair<std::string, std::string>{"module", in.module}, {"vu1", in.vu1}, {"vu0", in.vu0}}) {
		const auto it = r.expect.find(k);
		if (!exists_file(path) || (it != r.expect.end() && read_line(path + ".id") != it->second)) {
			in.why = "This version of TTT-Native needs a new game module: it is built again from your disc image.";
			in.rebuild = exists_file(in.iso);
			return in;
		}
	}
	// The modules compile the translator's headers in; a release whose headers differ (the
	// EE FPU model, the VU helpers) needs them compiled again, though their C is the same.
	{
		const std::string inc = rc::build::find_headers();
		const std::string want = inc.empty() ? std::string() : rc::build::helpers_identity(inc);
		if (!want.empty() && read_line(join(p.module_dir, "helpers.id")) != want) {
			in.why = "This version of TTT-Native needs a new game module: it is built again from your disc image.";
			in.rebuild = exists_file(in.iso);
			return in;
		}
	}
	if (!exists_file(in.iso)) {
		in.why = "The disc image was moved or removed (" + in.iso + "): choose it again.";
		return in;
	}
	in.ok = true;
	return in;
}

bool read_boot_elf(const std::string& image, std::vector<uint8_t>& elf, std::string& boot_path, std::string& err) {
	rt::cdvd::Image img;
	if (img.open(image) != rt::cdvd::OpenError::None) {
		err = "cannot open the disc image " + image;
		return false;
	}
	auto read = [&](const std::string& path, std::vector<uint8_t>& out) {
		rt::cdvd::CdlFile f;
		bool dir = false;
		if (!rt::cdvd::search_file(img, path, f, &dir) || dir) return false;
		out.assign(f.size, 0);
		uint8_t sec[2048];
		for (uint32_t done = 0; done < f.size; done += 2048) {
			if (!img.read_user(f.lsn + done / 2048, sec)) return false;
			std::copy(sec, sec + std::min<uint32_t>(2048, f.size - done), out.begin() + done);
		}
		return true;
	};
	std::vector<uint8_t> cnf;
	std::string boot, ver;
	if (!read("\\SYSTEM.CNF;1", cnf) || !rc::build::parse_system_cnf(cnf, boot, ver)) {
		err = image + " has no SYSTEM.CNF with BOOT2 (not a PS2 game disc?)";
		return false;
	}
	if (!read("\\" + boot, elf)) {
		err = image + ": cannot read " + boot;
		return false;
	}
	boot_path = "cdrom0:\\" + boot;
	return true;
}

int run_cli(const Paths& p, const std::string& image, const std::string& cc, int jobs) {
	if (p.recipe_dir.empty()) {
		std::fprintf(stderr, "rt-boot: --setup: the game recipe (recipe/ttt) is missing beside the program\n");
		return 2;
	}
	rc::build::Options o;
	o.iso = image;
	o.recipe_dir = p.recipe_dir;
	o.out_dir = p.module_dir;
	o.work_dir = join(p.data_dir, "build-tmp");
	o.cc = cc;
	o.jobs = jobs;
	std::printf("setup: %s -> %s\n", image.c_str(), p.data_dir.c_str());
	int last = -1;
	rc::build::Result res;
	std::string err;
	const bool ok = rc::build::build_module(
	    o,
	    [&](double f, const std::string& what) {
		    const int pct = int(f * 100);
		    if (pct != last) {
			    last = pct;
			    std::printf("setup progress %3d%% %s\n", pct, what.c_str());
			    std::fflush(stdout);
		    }
	    },
	    res, err);
	if (!ok) {
		std::fprintf(stderr, "rt-boot: --setup: %s\n", err.c_str());
		return 1;
	}
	if (!record_iso(p, image)) {
		std::fprintf(stderr, "rt-boot: --setup: cannot write %s\n", p.setup_file.c_str());
		return 1;
	}
	std::error_code ec;
	fs::create_directories(p.card_dir, ec);
	std::printf("setup done: module %s (id %s), vu1 id %s, vu0 id %s\n", res.module.c_str(), res.module_id.c_str(),
	            res.vu1_id.c_str(), res.vu0_id.c_str());
	std::printf("setup timing: read %.2f s, translate %.2f s, compile %.2f s (%u files), link %.2f s, total %.2f s (%s)\n",
	            res.sec_read, res.sec_translate, res.sec_compile, res.units, res.sec_link, res.sec_total, res.cc.c_str());
	return 0;
}

std::vector<std::string> find_images(const Paths& p) {
	std::vector<std::string> dirs;
	const std::string self = rc::build::self_path();
	if (!self.empty()) {
		const fs::path d = fs::path(self).parent_path();
		dirs.push_back(d.string());
		dirs.push_back((d / "game").string());
		dirs.push_back(d.parent_path().string());
		dirs.push_back((d.parent_path() / "game").string());
	}
#ifdef _WIN32
	const std::string home = env("USERPROFILE");
#else
	const std::string home = env("HOME");
#endif
	if (!home.empty())
		for (const char* sub : {"Downloads", "Desktop", "Documents", ""}) dirs.push_back(join(home, sub));
	std::vector<std::string> out;
	std::set<std::string> seen;
	const std::string rec = recorded_iso(p);
	if (exists_file(rec)) {
		out.push_back(rec);
		seen.insert(fs::weakly_canonical(rec).string());
	}
	std::vector<std::string> found;
	for (const std::string& d : dirs) {
		std::error_code ec;
		for (fs::directory_iterator it(d, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
			std::error_code e2;
			if (!it->is_regular_file(e2)) continue;
			std::string ext = it->path().extension().string();
			for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
			if (ext != ".iso" && ext != ".bin" && ext != ".cue") continue;
			if (ext != ".cue" && it->file_size(e2) < 100u * 1024 * 1024) continue;
			const std::string canon = fs::weakly_canonical(it->path(), e2).string();
			if (!seen.insert(canon).second) continue;
			found.push_back(it->path().string());
		}
	}
	std::sort(found.begin(), found.end());
	out.insert(out.end(), found.begin(), found.end());
	return out;
}

void restart_self(int argc, char** argv) {
	std::fflush(stdout);
	std::fflush(stderr);
#ifdef _WIN32
	(void)argc;
	(void)argv;
	// No exec on Windows: the same command line as a child with our standard handles (the
	// launcher's log), waited for, its exit code ours (TTT.bat's lobby loop reads it).
	STARTUPINFOW si{};
	si.cb = sizeof si;
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
	si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
	PROCESS_INFORMATION pi{};
	std::wstring cmd = GetCommandLineW();
	if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
		CloseHandle(pi.hThread);
		WaitForSingleObject(pi.hProcess, INFINITE);
		DWORD code = 1;
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		std::fflush(stdout);
		std::_Exit(int(code));
	}
#else
	const std::string self = rc::build::self_path();
	std::vector<char*> av(argv, argv + argc);
	av.push_back(nullptr);
	execv(self.empty() ? argv[0] : self.c_str(), av.data());
#endif
	std::fprintf(stderr, "rt-boot: setup: could not start again: run the same command once more\n");
}

// ---- the setup screen ----

Screen::Screen(Paths p, std::string why, std::string auto_image)
    : p_(std::move(p)), why_(std::move(why)), auto_image_(std::move(auto_image)) {
	images_ = find_images(p_);
}

Screen::~Screen() {
	if (worker_.joinable()) {  // the window closed during a build: cancelled, its files removed
		cancel_ = true;
		worker_.join();
		std::error_code ec;
		fs::remove_all(join(p_.data_dir, "build-tmp"), ec);
	}
}

void Screen::start(const std::string& image, double now) {
	image_ = image;
	note_.clear();
	if (!exists_file(image)) {
		state_ = State::Failed;
		error_ = "File not found: " + image;
		std::fprintf(stderr, "rt-boot: setup: %s\n", error_.c_str());
		return;
	}
	state_ = State::Building;
	t_start_ = now;
	cancel_ = false;
	finished_ = false;
	{
		std::lock_guard<std::mutex> l(mu_);
		frac_ = 0;
		stage_ = "Reading the disc";
		result_err_.clear();
	}
	if (worker_.joinable()) worker_.join();
	worker_ = std::thread([this, image] {
		rc::build::Options o;
		o.iso = image;
		o.recipe_dir = p_.recipe_dir;
		o.out_dir = p_.module_dir;
		o.work_dir = join(p_.data_dir, "build-tmp");
		o.cancel = &cancel_;
		rc::build::Result res;
		std::string err;
		const bool ok = rc::build::build_module(
		    o,
		    [this](double f, const std::string& what) {
			    std::lock_guard<std::mutex> l(mu_);
			    frac_ = f;
			    stage_ = what;
		    },
		    res, err);
		bool rec = ok && record_iso(p_, image);
		if (ok && !rec) err = "cannot write " + p_.setup_file;
		if (ok) {
			std::error_code ec;
			fs::create_directories(p_.card_dir, ec);
			std::printf("setup done: module id %s, total %.1f s (compile %.1f s, %u files, %s)\n", res.module_id.c_str(),
			            res.sec_total, res.sec_compile, res.units, res.cc.c_str());
			std::fflush(stdout);
		}
		{
			std::lock_guard<std::mutex> l(mu_);
			ok_ = ok && rec;
			result_err_ = err;
		}
		finished_ = true;
	});
}

Screen::Result Screen::step(const UiInput& in, const std::string& dropped, double now) {
	if (!auto_image_.empty()) {  // an upgrade: built again from the recorded image, nothing to pick
		const std::string img = auto_image_;
		auto_image_.clear();
		std::printf("setup: building again from %s\n", img.c_str());
		std::fflush(stdout);
		start(img, now);
		return Result::None;
	}
	switch (state_) {
	case State::Pick:
		if (!dropped.empty()) {
			start(dropped, now);
			break;
		}
		if (in.back) return Result::Quit;
		if (!images_.empty()) {
			if (in.up) sel_ = (sel_ + int(images_.size()) - 1) % int(images_.size());
			if (in.down) sel_ = (sel_ + 1) % int(images_.size());
			if (sel_ < top_) top_ = sel_;
			if (sel_ >= top_ + 5) top_ = sel_ - 4;
			if (in.ok) start(images_[size_t(sel_)], now);
		}
		if (in.refresh) images_ = find_images(p_);
		break;
	case State::Building:
		if (in.back) cancel_ = true;
		if (finished_) {
			worker_.join();
			std::lock_guard<std::mutex> l(mu_);
			if (ok_) {
				state_ = State::Done;
				t_done_ = now;
			} else if (cancel_) {  // Esc: back to the picker, the half-built files removed
				std::error_code ec;
				fs::remove_all(join(p_.data_dir, "build-tmp"), ec);
				state_ = State::Pick;
				note_ = "Cancelled: nothing was built.";
				images_ = find_images(p_);
				std::fprintf(stderr, "rt-boot: setup: cancelled\n");
			} else {
				state_ = State::Failed;
				error_ = result_err_;
				std::fprintf(stderr, "rt-boot: setup: %s\n", error_.c_str());
			}
		}
		break;
	case State::Failed:
		if (in.ok || in.back || !dropped.empty()) {
			state_ = State::Pick;
			images_ = find_images(p_);
			if (!dropped.empty()) start(dropped, now);
		}
		break;
	case State::Done:
		if (now - t_done_ > 1.0) return Result::Done;
		break;
	}
	return Result::None;
}

namespace {

// The longest UTF-8 prefix of `s` at most `width` wide (at least one character).
size_t fit_prefix(const Canvas& c, const std::string& s, const TextStyle& st, float width) {
	size_t best = 0;
	for (size_t i = 1; i <= s.size(); ++i) {
		if (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) continue;  // inside a character
		if (best && c.measure(s.substr(0, i), st) > width) break;
		best = i;
	}
	return best ? best : s.size();
}

// Lines of at most `width` virtual pixels (breaks at spaces; a word wider than a line, such as a
// long path, is broken anywhere).
std::vector<std::string> wrap(const Canvas& c, const std::string& s, const TextStyle& st, float width) {
	std::vector<std::string> out;
	size_t at = 0;
	while (at < s.size()) {
		size_t nl = s.find('\n', at);
		if (nl == std::string::npos) nl = s.size();
		const std::string para = s.substr(at, nl - at);
		at = nl + 1;
		std::string line;
		size_t i = 0;
		while (i <= para.size()) {
			size_t sp = para.find(' ', i);
			if (sp == std::string::npos) sp = para.size();
			std::string word = para.substr(i, sp - i);
			while (c.measure(word, st) > width) {  // too wide for any line: its pieces
				if (!line.empty()) {
					out.push_back(line);
					line.clear();
				}
				const size_t n = fit_prefix(c, word, st, width);
				out.push_back(word.substr(0, n));
				word.erase(0, n);
			}
			const std::string t = line.empty() ? word : line + " " + word;
			if (!line.empty() && c.measure(t, st) > width) {
				out.push_back(line);
				line = word;
			} else {
				line = t;
			}
			i = sp + 1;
		}
		out.push_back(line);
	}
	return out;
}

// `s` cut to `width` virtual pixels: its end kept ("…" in front) or its start kept ("…" after).
std::string fit(const Canvas& c, const std::string& s, const TextStyle& st, float width, bool keep_end) {
	if (c.measure(s, st) <= width) return s;
	const std::string dots = "…";
	std::vector<uint32_t> cp = utf8_decode(s);
	while (!cp.empty()) {
		if (keep_end) cp.erase(cp.begin());
		else cp.pop_back();
		std::string t;
		for (uint32_t u : cp) utf8_append(&t, u);
		t = keep_end ? dots + t : t + dots;
		if (c.measure(t, st) <= width) return t;
	}
	return dots;
}

}  // namespace

void Screen::draw(Canvas& c, double now) const {
	c.background();
	c.title("Setup", "Building the game from your disc");
	const TextStyle body = TextStyle::plain(34, kSilver), dim = TextStyle::plain(28, kDim);
	const float x0 = 160, x1 = Canvas::kW - 160;
	switch (state_) {
	case State::Pick: {
		float y = 270;
		for (const std::string& l : wrap(c, why_, dim, x1 - x0)) {
			c.text(x0, y, l, dim);
			y += 40;
		}
		y += 10;
		c.text(x0, y, "Choose your Tekken Tag Tournament disc image.", body);
		c.text(x0, y + 48, "Supported: the Korean disc, SCPS-56002 version 1.01.", dim);
		if (!note_.empty()) c.text(x1, y + 48, note_, TextStyle::plain(28, kAmber), H::R);
		y += 120;
		constexpr float kRow = 80;
		c.panel(x0 - 20, y, x1 + 20, y + 5 * kRow + 30);
		if (images_.empty()) {
			c.text(x0 + 20, y + 40, "No disc image found.", body);
			c.text(x0 + 20, y + 90, "Searched: Downloads, Desktop, Documents, and the program's folder and its game folder.", dim);
			c.text(x0 + 20, y + 130, "Drag the .iso file onto this window, or paste its path (Ctrl+V / Cmd+V).", dim);
		}
		for (int i = top_; i < int(images_.size()) && i < top_ + 5; ++i) {
			const float iy = y + 15 + float(i - top_) * kRow;
			if (i == sel_) c.bar(x0, iy, x1, iy + kRow - 6);
			// The file's name large, its folder small below; both kept clear of the bar's arrows.
			const fs::path ip(images_[size_t(i)]);
			const TextStyle nst = TextStyle::plain(32, i == sel_ ? kWhite : kSilver, i == sel_ ? 1 : 0);
			const TextStyle dst = TextStyle::plain(22, i == sel_ ? kSilver : kDim);
			const float tw = x1 - x0 - 140;
			c.text(x0 + 70, iy + 25, fit(c, ip.filename().string(), nst, tw, false), nst, H::L, V::M);
			c.text(x0 + 70, iy + 56, fit(c, ip.parent_path().string(), dst, tw, true), dst, H::L, V::M);
		}
		c.text(x0, y + 5 * kRow + 45, "You can also drop the file on this window or paste its path (Ctrl+V / Cmd+V).", dim);
		c.text(x0, y + 5 * kRow + 85, "Building the game takes about a minute (up to 3 on older computers).", dim);
		c.footer({{"Enter", "Start"}, {"F5", "Rescan"}, {"Esc", "Quit"}});
		break;
	}
	case State::Building:
	case State::Done: {
		double f;
		std::string stage;
		{
			std::lock_guard<std::mutex> l(mu_);
			f = state_ == State::Done ? 1.0 : frac_;
			stage = stage_;
		}
		const bool stopping = state_ == State::Building && cancel_;  // (the compilers running now finish first)
		c.text(x0, 300, state_ == State::Done ? "Done! Starting the game." : stopping ? "Cancelling..." : "Building the game...",
		       TextStyle::menu(48, true));
		c.text(x0, 380, state_ == State::Done ? "The game module is ready." : "Translating and compiling the game's code on this computer.", dim);
		c.text(x0, 440, fit(c, image_, dim, x1 - x0, true), dim);
		const float by = 540, bh = 56;
		c.box(x0, by, x1, by + bh, rgba(30, 30, 48), rgba(30, 30, 48), 12, 2, kEdge);
		const float fw = float(f) * (x1 - x0 - 8);
		if (fw > 2) c.box(x0 + 4, by + 4, x0 + 4 + fw, by + bh - 4, kGoldTop, kGoldBot, 9);
		char pct[32];
		std::snprintf(pct, sizeof pct, "%d%%", int(f * 100));
		c.text((x0 + x1) / 2, by + bh / 2, pct, TextStyle::plain(30, kWhite, 1), H::M, V::M);
		char el[64];
		std::snprintf(el, sizeof el, "%.0f s", (state_ == State::Done ? t_done_ : now) - t_start_);
		c.text(x0, by + bh + 50, stage, body);
		c.text(x1, by + bh + 50, el, body, H::R);
		c.text(x0, by + bh + 120, fit(c, "The game module stays on this computer: " + p_.module_dir, dim, x1 - x0, false), dim);
		if (state_ == State::Building && !stopping) c.footer({{"Esc", "Cancel"}});
		break;
	}
	case State::Failed: {
		c.text(x0, 300, "Setup Failed", TextStyle::menu(48, false));
		c.text(x0, 380, "The game could not be built:", dim);
		float y = 450;
		int n = 0;
		for (const std::string& l : wrap(c, error_, TextStyle::plain(32, kRed), x1 - x0)) {
			if (++n > 12) break;
			c.text(x0, y, l, TextStyle::plain(32, kRed));
			y += 44;
		}
		c.footer({{"Enter / Esc", "Back"}});
		break;
	}
	}
}

}  // namespace rt::boot::setup
