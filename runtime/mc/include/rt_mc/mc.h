// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_mc: high-level emulation (HLE) of the EE libmc API over one host directory per card
// (runtime/mc/README.md). The translated game's sceMc* stubs forward here instead of running
// libmc's SIF RPC to mcserv/mcman on the IOP.
//
// libmc is asynchronous: each sceMc* call only issues a command (returns 0, or a negative
// value when it cannot be issued), and sceMcSync later returns its result. Here the command
// runs at issue time and its result waits for Sync().
//
// Thread rule RT3: one guest thread owns an Mc; nothing here locks.
#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace rt::host {
struct SnapAccess;
}

namespace rt::mc {

inline constexpr int kPorts = 2;
inline constexpr int kMaxFiles = 16;          // open handles over both cards [?]
inline constexpr uint32_t kClusterSize = 1024; // bytes [V Play! Iop_McServ.cpp:401]
inline constexpr uint32_t kCardClusters = 8192; // an 8 MiB card [V Play! Iop_McServ.cpp:401]

// Results [V Play! Source/iop/Iop_McServ.h RETURN_CODES (0, -4, -5, -6)]; the others [T libmc.h].
enum Result : int {
	kResSucceed = 0,
	kResChangedCard = -1,
	kResNoFormat = -2,
	kResFullDevice = -3,
	kResNoEntry = -4,
	kResDeniedPermit = -5,
	kResNotEmpty = -6,
	kResUpLimitHandle = -7,
	kResFailReplace = -8,
	kResNoCard = -10, // GetInfo: any value below -2 means "no card" [T]
};

// sceMcSync's command ids [V Play! Iop_McServ.h CMD_ID_* (1-6, 12-15)]; the others [T libmc.h].
enum Func : int {
	kFuncNone = 0,
	kFuncGetInfo = 1,
	kFuncOpen = 2,
	kFuncClose = 3,
	kFuncSeek = 4,
	kFuncRead = 5,
	kFuncWrite = 6,
	kFuncMkdir = 11,
	kFuncChDir = 12,
	kFuncGetDir = 13,
	kFuncDelete = 15,
	kFuncFormat = 16,
};

// sceMcOpen flags [V Play! Iop_McServ.h OPEN_FLAGS].
// kDir: the SCE libmc's sceMcMkdir is sceMcOpen with mode 0x40 [V the game's code at 0x40eaf0 calls
// 0x40e9b8 with a3 = 0x40, then reports command id 11].
enum OpenFlag : int { kRdOnly = 1, kWrOnly = 2, kRdWr = 3, kDir = 0x40, kCreat = 0x200, kTrunc = 0x400 };

// Entry attributes [V Play! Iop_McServ.h FILE_ATTRIBUTE_FLAGS].
enum Attr : uint16_t {
	kAttrReadable = 0x0001, kAttrWriteable = 0x0002, kAttrExecutable = 0x0004,
	kAttrFile = 0x0010, kAttrSubdir = 0x0020, kAttrClosed = 0x0080, kAttr0400 = 0x0400,
	kAttrExists = 0x8000,
};

// sceMcSync: mode 0 waits, 1 polls [T libmc.h].
inline constexpr int kSyncWait = 0;
inline constexpr int kSyncNoWait = 1;
inline constexpr int kSyncFinished = 1;
inline constexpr int kSyncNone = -1;

// sceMcTblGetDir, 64 bytes, little-endian [V Play! Iop_McServ.h struct ENTRY].
struct DirEntry {
	struct Time {
		uint8_t unused, sec, min, hour, day, month;
		uint16_t year;
	};
	Time created;
	Time modified;
	uint32_t size;
	uint16_t attr;
	uint16_t reserved0;
	uint32_t reserved1[2];
	char name[32];
};
static_assert(sizeof(DirEntry) == 64, "sceMcTblGetDir is 64 bytes");

class Mc {
	// The snapshot file (rt_snap.hpp) reads and writes the state.
	friend struct rt::host::SnapAccess;

public:
	// The host directory that holds card `port`'s root. An empty path means "no card".
	// The directory need not exist: then the card is present but unformatted (Format creates it).
	void SetCardDir(int port, std::string dir);

	int Init();
	int GetInfo(int port, int slot, int *type, int *free_clusters, int *format);
	int Open(int port, int slot, const char *name, int mode);
	int Close(int fd);
	int Read(int fd, void *buf, int size);
	int Write(int fd, const void *buf, int size);
	int Seek(int fd, int offset, int origin);
	int Mkdir(int port, int slot, const char *name);
	int Delete(int port, int slot, const char *name);
	int GetDir(int port, int slot, const char *name, unsigned mode, int maxent, DirEntry *table);
	int Format(int port, int slot);
	// sceMcChdir: `name` relative to the current directory or absolute; *old_dir (if given)
	// receives the previous directory ("/" or "/A/B"). -4 when it is not a directory.
	int ChDir(int port, int slot, const char *name, std::string *old_dir = nullptr);
	std::string CurrentDir(int port) const;
	// Returns kSyncFinished with *cmd and *result set, or kSyncNone when nothing is pending.
	int Sync(int mode, int *cmd, int *result);

	~Mc();
	// The in-process machine snapshot copies an Mc: the copy drops the open files' handles
	// (they stay the live object's); the live object closes its own before a copy is assigned back.
	void ForgetFiles() {
		for (File &f : files_) f = File{};
	}
	void CloseFiles() {
		for (File &f : files_) {
			if (f.fp) std::fclose(f.fp);
			f = File{};
		}
	}

private:
	struct Card {
		std::string dir;
		bool known = false; // GetInfo has seen this card (0 instead of -1)
		std::vector<std::string> cwd; // sceMcChdir's directory, components from the root
	};
	struct File {
		std::FILE *fp = nullptr;
		bool can_read = false, can_write = false;
		int port = 0;
	};

	int issue(int func, int result);
	bool card_ready(int port, int slot, int *err) const;
	bool host_path(int port, const char *name, std::string *out) const;
	bool card_parts(int port, const char *name, std::vector<std::string> *out, bool last_may_wild) const;
	uint32_t used_clusters(int port) const;

	bool inited_ = false;
	std::array<Card, kPorts> cards_{};
	std::array<File, kMaxFiles> files_{};
	bool pending_ = false;
	int pending_func_ = kFuncNone;
	int pending_result_ = 0;
	// GetDir continuation (mode 1).
	std::vector<DirEntry> dir_list_;
	size_t dir_next_ = 0;
};

} // namespace rt::mc
