// SPDX-License-Identifier: GPL-3.0-or-later
//
// Local translation in rt-boot:
// the release ships no game-derived code, so on the first run rt-boot builds the game module
// and the VU modules from the player's own disc image (recomp/src/build/modbuild.h, in process)
// into a data folder, and from then on takes the module, the VU modules, the image and the
// memory card from there when no --module is given.
//
//   data folder   --data-dir DIR; else DIR/data beside the program when a file "portable.txt"
//                 lies beside it (the Windows zip); else per user: macOS ~/Library/Application
//                 Support/TTT-Native, Windows %LOCALAPPDATA%\TTT-Native, Linux
//                 $XDG_DATA_HOME/ttt-native (~/.local/share/ttt-native)
//   DIR/module/   ttt.dylib|dll + .id, vu1.*, vu0.* (game-derived: never shared)
//   DIR/card/     the memory card folder of single play
//   DIR/setup.txt "iso=PATH": the image the module was built from (and the game reads)
//
// `rt-boot --setup IMAGE` builds without a window (progress lines on stdout); without a module,
// `rt-boot --window ...` opens the setup screen first (Screen): a list of the disc images found
// in the usual folders, drag and drop of a file onto the window, or a pasted path; then the
// build's progress; then rt-boot starts again with the same arguments.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rt::boot::lobby {
class Canvas;
struct UiInput;
}  // namespace rt::boot::lobby

namespace rt::boot::setup {

struct Paths {
	std::string data_dir, module_dir, card_dir, setup_file;
	std::string recipe_dir;  // "" when the program has none beside it
};
// `data_dir`: --data-dir ("" for the default above).
Paths paths(const std::string& data_dir);

struct Installed {
	bool ok = false;
	std::string module, vu1, vu0, iso;
	std::string why;  // when !ok: a sentence for the player (shown on the setup screen)
	// When !ok: the module is there but was made for another version, and the disc image it was
	// built from still exists: the setup screen builds again from it without asking.
	bool rebuild = false;
};
// The data folder's module, when it is there, matches the recipe's identities (a newer release
// with another recipe builds again) and its disc image still exists.
Installed installed(const Paths& p);

// The ELF a disc image boots (SYSTEM.CNF's BOOT2), read with rt_cdvd (an .iso, .bin or .cue);
// boot_path gets the disc path ("cdrom0:\\SCPS_560.02;1"). false with err.
bool read_boot_elf(const std::string& image, std::vector<uint8_t>& elf, std::string& boot_path, std::string& err);

// rt-boot --setup IMAGE: builds into the data folder, prints progress; the exit code.
int run_cli(const Paths& p, const std::string& image, const std::string& cc, int jobs);

// Disc images in the usual folders (beside the program, its parent and game/ folder, Downloads,
// Desktop, Documents, the home folder): .iso, .bin, .cue of at least 100 MB, the recorded one first.
std::vector<std::string> find_images(const Paths& p);

// Starts this program again with the same arguments (after the setup screen built the module).
// Returns only on failure.
void restart_self(int argc, char** argv);

class Screen {
public:
	enum class Result { None, Quit, Done };
	// `auto_image`: an image to build from at once (Installed::rebuild); "" to let the player pick.
	Screen(Paths p, std::string why, std::string auto_image = std::string());
	~Screen();
	// One frame: the edges of this frame's input, a file dropped on the window or a pasted path
	// ("" for none), the time in seconds.
	Result step(const lobby::UiInput& in, const std::string& dropped, double now);
	void draw(lobby::Canvas& c, double now) const;
	bool building() const { return state_ == State::Building; }
	int state() const { return int(state_); }  // 0 pick, 1 building, 2 failed, 3 done

private:
	enum class State { Pick, Building, Failed, Done };
	void start(const std::string& image, double now);
	Paths p_;
	std::string why_;
	std::vector<std::string> images_;
	int sel_ = 0, top_ = 0;
	State state_ = State::Pick;
	std::string image_, error_;
	std::string auto_image_;  // built from at the first step (an upgrade)
	std::string note_;        // a line on the picker ("Cancelled")
	double t_start_ = 0, t_done_ = 0;
	// The build's thread and what it reports.
	std::thread worker_;
	std::atomic<bool> cancel_{false}, finished_{false};
	bool ok_ = false;
	mutable std::mutex mu_;
	double frac_ = 0;
	std::string stage_, result_err_;
};

}  // namespace rt::boot::setup
