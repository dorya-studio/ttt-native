// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_mc tests: directory and file operations on a card directory in a fresh temp folder
// (synthetic data only; never a real card image).
#include "rt_mc/mc.h"
#include "rt_os/os.h"
#include "rt_test.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;
using namespace rt::mc;

namespace {

struct TempCard {
	fs::path root;
	TempCard() {
		const std::string made = rt::os::make_temp_dir("rt_mc_test_");
		root = made.empty() ? fs::path() : fs::path(made);
	}
	~TempCard() {
		std::error_code ec;
		if (!root.empty()) fs::remove_all(root, ec);
	}
	std::string card(int n) const { return (root / ("card" + std::to_string(n))).string(); }
};

int sync_result(Mc &mc, int want_cmd) {
	int cmd = -99, res = -99;
	RT_CHECK_EQ(mc.Sync(kSyncWait, &cmd, &res), kSyncFinished);
	RT_CHECK_EQ(cmd, want_cmd);
	return res;
}

void formatted(Mc &mc, const TempCard &t) {
	mc.Init();
	mc.SetCardDir(0, t.card(0));
	RT_CHECK_EQ(mc.Format(0, 0), 0);
	RT_CHECK_EQ(sync_result(mc, kFuncFormat), kResSucceed);
}

} // namespace

RT_TEST(getinfo_states) {
	TempCard t;
	RT_CHECK(!t.root.empty());
	Mc mc;
	mc.Init();
	int type = -1, free_c = -1, fmt = -1;
	int cmd = 0, res = 0;
	RT_CHECK_EQ(mc.Sync(kSyncNoWait, &cmd, &res), kSyncNone);
	mc.GetInfo(1, 0, &type, &free_c, &fmt); // no card in port 1
	RT_CHECK(sync_result(mc, kFuncGetInfo) < -2);
	mc.SetCardDir(0, t.card(0));
	mc.GetInfo(0, 0, &type, &free_c, &fmt); // present, unformatted
	RT_CHECK_EQ(sync_result(mc, kFuncGetInfo), kResNoFormat);
	RT_CHECK_EQ(type, 2);
	RT_CHECK_EQ(fmt, 0);
	mc.Format(0, 0);
	RT_CHECK_EQ(sync_result(mc, kFuncFormat), kResSucceed);
	mc.GetInfo(0, 0, &type, &free_c, &fmt);
	RT_CHECK_EQ(sync_result(mc, kFuncGetInfo), kResChangedCard); // first look
	RT_CHECK_EQ(fmt, 1);
	RT_CHECK_EQ(free_c, kCardClusters);
	mc.GetInfo(0, 0, &type, &free_c, &fmt);
	RT_CHECK_EQ(sync_result(mc, kFuncGetInfo), kResSucceed); // same card
	mc.GetInfo(0, 1, &type, &free_c, &fmt); // slot 1: no multitap
	RT_CHECK(sync_result(mc, kFuncGetInfo) < -2);
}

RT_TEST(file_roundtrip) {
	TempCard t;
	Mc mc;
	formatted(mc, t);
	mc.Mkdir(0, 0, "/SAVE01");
	RT_CHECK_EQ(sync_result(mc, kFuncMkdir), kResSucceed);
	mc.Mkdir(0, 0, "/SAVE01");
	RT_CHECK_EQ(sync_result(mc, kFuncMkdir), kResNoEntry); // exists
	mc.Mkdir(0, 0, "/NOPE/SUB");
	RT_CHECK_EQ(sync_result(mc, kFuncMkdir), kResNoEntry); // no parent
	mc.Open(0, 0, "/SAVE01/DATA", kRdOnly);
	RT_CHECK_EQ(sync_result(mc, kFuncOpen), kResNoEntry);
	mc.Open(0, 0, "/SAVE01/DATA", kWrOnly | kCreat);
	const int fd = sync_result(mc, kFuncOpen);
	RT_CHECK(fd >= 0);
	uint8_t pattern[3000];
	for (size_t i = 0; i < sizeof pattern; ++i) pattern[i] = static_cast<uint8_t>(i * 7 + 3);
	mc.Write(fd, pattern, sizeof pattern);
	RT_CHECK_EQ(sync_result(mc, kFuncWrite), sizeof pattern);
	uint8_t back[16];
	mc.Read(fd, back, 16);
	RT_CHECK_EQ(sync_result(mc, kFuncRead), kResDeniedPermit); // write-only
	mc.Close(fd);
	RT_CHECK_EQ(sync_result(mc, kFuncClose), kResSucceed);

	mc.Open(0, 0, "SAVE01/DATA", kRdOnly); // a relative name resolves from the root
	const int rd = sync_result(mc, kFuncOpen);
	RT_CHECK(rd >= 0);
	mc.Seek(rd, 0, 2);
	RT_CHECK_EQ(sync_result(mc, kFuncSeek), sizeof pattern);
	mc.Seek(rd, 1000, 0);
	RT_CHECK_EQ(sync_result(mc, kFuncSeek), 1000);
	mc.Read(rd, back, 16);
	RT_CHECK_EQ(sync_result(mc, kFuncRead), 16);
	RT_CHECK(std::memcmp(back, pattern + 1000, 16) == 0);
	mc.Write(rd, back, 1);
	RT_CHECK_EQ(sync_result(mc, kFuncWrite), kResDeniedPermit);
	mc.Seek(rd, -8, 1);
	RT_CHECK_EQ(sync_result(mc, kFuncSeek), 1008);
	mc.Close(rd);
	sync_result(mc, kFuncClose);

	int type = 0, free_c = 0, fmt = 0;
	mc.GetInfo(0, 0, &type, &free_c, &fmt);
	sync_result(mc, kFuncGetInfo);
	RT_CHECK_EQ(free_c, kCardClusters - 1 - 3); // one directory, three clusters of data

	// Truncate on open.
	mc.Open(0, 0, "/SAVE01/DATA", kRdWr | kTrunc);
	const int tr = sync_result(mc, kFuncOpen);
	mc.Seek(tr, 0, 2);
	RT_CHECK_EQ(sync_result(mc, kFuncSeek), 0);
	mc.Close(tr);
	sync_result(mc, kFuncClose);
}

RT_TEST(directory_listing) {
	TempCard t;
	Mc mc;
	formatted(mc, t);
	const char *dirs[] = {"/BXSAVE-B", "/BXSAVE-A", "/OTHER"};
	for (const char *d : dirs) {
		mc.Mkdir(0, 0, d);
		sync_result(mc, kFuncMkdir);
	}
	mc.Open(0, 0, "/BXSAVE-A/icon.sys", kWrOnly | kCreat);
	const int fd = sync_result(mc, kFuncOpen);
	const uint8_t bytes[5] = {1, 2, 3, 4, 5};
	mc.Write(fd, bytes, 5);
	sync_result(mc, kFuncWrite);
	mc.Close(fd);
	sync_result(mc, kFuncClose);

	DirEntry tab[8];
	mc.GetDir(0, 0, "/BXSAVE-*", 0, 8, tab);
	RT_CHECK_EQ(sync_result(mc, kFuncGetDir), 2);
	RT_CHECK(std::strcmp(tab[0].name, "BXSAVE-A") == 0);
	RT_CHECK(std::strcmp(tab[1].name, "BXSAVE-B") == 0);
	RT_CHECK((tab[0].attr & kAttrSubdir) != 0);
	RT_CHECK_EQ(tab[0].size, 3); // ".", ".." and icon.sys

	mc.GetDir(0, 0, "/BXSAVE-A/*", 0, 8, tab);
	RT_CHECK_EQ(sync_result(mc, kFuncGetDir), 3);
	RT_CHECK(std::strcmp(tab[0].name, ".") == 0);
	RT_CHECK(std::strcmp(tab[1].name, "..") == 0);
	RT_CHECK(std::strcmp(tab[2].name, "icon.sys") == 0);
	RT_CHECK_EQ(tab[2].size, 5);
	RT_CHECK((tab[2].attr & kAttrFile) != 0);

	// Continuation: one entry at a time.
	mc.GetDir(0, 0, "/*", 0, 1, tab);
	RT_CHECK_EQ(sync_result(mc, kFuncGetDir), 1);
	RT_CHECK(std::strcmp(tab[0].name, "BXSAVE-A") == 0);
	mc.GetDir(0, 0, "", 1, 1, tab);
	RT_CHECK_EQ(sync_result(mc, kFuncGetDir), 1);
	RT_CHECK(std::strcmp(tab[0].name, "BXSAVE-B") == 0);
	mc.GetDir(0, 0, "", 1, 8, tab);
	RT_CHECK_EQ(sync_result(mc, kFuncGetDir), 1);
	mc.GetDir(0, 0, "", 1, 8, tab);
	RT_CHECK_EQ(sync_result(mc, kFuncGetDir), 0);

	mc.GetDir(0, 0, "/MISSING/*", 0, 8, tab);
	RT_CHECK_EQ(sync_result(mc, kFuncGetDir), kResNoEntry);
}

RT_TEST(delete_and_format) {
	TempCard t;
	Mc mc;
	formatted(mc, t);
	mc.Mkdir(0, 0, "/D");
	sync_result(mc, kFuncMkdir);
	mc.Open(0, 0, "/D/F", kWrOnly | kCreat);
	const int fd = sync_result(mc, kFuncOpen);
	mc.Close(fd);
	sync_result(mc, kFuncClose);
	mc.Delete(0, 0, "/D");
	RT_CHECK_EQ(sync_result(mc, kFuncDelete), kResNotEmpty);
	mc.Delete(0, 0, "/D/F");
	RT_CHECK_EQ(sync_result(mc, kFuncDelete), kResSucceed);
	mc.Delete(0, 0, "/D/F");
	RT_CHECK_EQ(sync_result(mc, kFuncDelete), kResNoEntry);
	mc.Delete(0, 0, "/D");
	RT_CHECK_EQ(sync_result(mc, kFuncDelete), kResSucceed);
	mc.Delete(0, 0, "/");
	RT_CHECK_EQ(sync_result(mc, kFuncDelete), kResNoEntry);
	mc.Mkdir(0, 0, "/E");
	sync_result(mc, kFuncMkdir);
	mc.Format(0, 0);
	RT_CHECK_EQ(sync_result(mc, kFuncFormat), kResSucceed);
	DirEntry tab[4];
	mc.GetDir(0, 0, "/*", 0, 4, tab);
	RT_CHECK_EQ(sync_result(mc, kFuncGetDir), 0);
}

RT_TEST(path_confinement) {
	TempCard t;
	Mc mc;
	formatted(mc, t);
	// ".." never leaves the card root: this lands in the root, not next to it.
	mc.Mkdir(0, 0, "/../../ESCAPE");
	RT_CHECK_EQ(sync_result(mc, kFuncMkdir), kResSucceed);
	RT_CHECK(fs::is_directory(fs::path(t.card(0)) / "ESCAPE"));
	RT_CHECK(!fs::exists(t.root / "ESCAPE"));
	mc.Open(0, 0, "/bad:name", kWrOnly | kCreat);
	RT_CHECK_EQ(sync_result(mc, kFuncOpen), kResNoEntry);
	mc.Open(0, 0, "/ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456", kWrOnly | kCreat); // 33 chars
	RT_CHECK_EQ(sync_result(mc, kFuncOpen), kResNoEntry);
	mc.Open(0, 0, "/ESCAPE", kRdOnly); // a directory
	RT_CHECK_EQ(sync_result(mc, kFuncOpen), kResDeniedPermit);
}

RT_TEST(handle_limit) {
	TempCard t;
	Mc mc;
	formatted(mc, t);
	int fds[kMaxFiles];
	for (int i = 0; i < kMaxFiles; ++i) {
		const std::string n = "/F" + std::to_string(i);
		mc.Open(0, 0, n.c_str(), kRdWr | kCreat);
		fds[i] = sync_result(mc, kFuncOpen);
		RT_CHECK(fds[i] >= 0);
	}
	mc.Open(0, 0, "/ONEMORE", kRdWr | kCreat);
	RT_CHECK_EQ(sync_result(mc, kFuncOpen), kResUpLimitHandle);
	for (int fd : fds) {
		mc.Close(fd);
		sync_result(mc, kFuncClose);
	}
	mc.Close(fds[0]);
	RT_CHECK_EQ(sync_result(mc, kFuncClose), kResNoEntry);
}

RT_TEST_MAIN()
