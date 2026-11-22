// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_iop_hle -- a fake, already booted IOP behind rt_sif (runtime/iop/README.md). It
// registers the RPC servers the EE libraries bind to on an rt::sif::IopSifCmd and answers them
// with the runtime's device models:
//   cdvdfsv   0x80000592/593/595/597/59C  -> rt::cdvd::Drive
//   loadfile  0x80000006                  -> a list of accepted module names (recorded)
//   padman    0x80000100/101              -> rt::pad::Pad (the DMA buffer path)
//   mcserv    0x80000400                  -> rt::mc::Mc
// plus the SIF RESET command (sceSifRebootIop with an IOPRP image name) answered by setting
// SMFLG.BOOTEND (what sceSifSyncIop polls).
//
// The server ids, function numbers and argument offsets follow Play!'s Source/iop/Iop_*.cpp
// (cited in the README); where Play! does not say, the layout is ours and tagged [I].
//
// Thread rule RT3: one guest thread owns the IOP side; nothing here locks.
#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "rt_cdvd/cdvd.h"
#include "rt_mc/mc.h"
#include "rt_mem.h"
#include "rt_pad/pad.h"
#include "rt_sif.hpp"

namespace rt::host {
struct SnapAccess;
}

namespace rt::iop {

// RPC server ids.
constexpr uint32_t kSidCdInit = 0x80000592u;
constexpr uint32_t kSidCdS = 0x80000593u;      // S commands (status, error, media mode, ...)
constexpr uint32_t kSidCdN = 0x80000595u;      // N commands (read, ...)
constexpr uint32_t kSidCdSearch = 0x80000597u;
constexpr uint32_t kSidCdDiskReady = 0x8000059Cu;
constexpr uint32_t kSidLoadFile = 0x80000006u;
constexpr uint32_t kSidPad = 0x80000100u;
constexpr uint32_t kSidPadExt = 0x80000101u;
constexpr uint32_t kSidMc = 0x80000400u;
// mtapman: one server per call, function 1, a 0x80-byte buffer both ways (word 0 the port in,
// the result in word 1; GetModVersion's in word 0) [V the game's code at 0x40e1b0 binds the five ids,
// 0x40e430 PortOpen, 0x40e510 GetConnection, 0x40e5f0 GetModVersion]. Names of 0x902/0x904 [T].
constexpr uint32_t kSidMtapPortOpen = 0x80000901u;
constexpr uint32_t kSidMtapPortClose = 0x80000902u;
constexpr uint32_t kSidMtapGetConnection = 0x80000903u;
constexpr uint32_t kSidMtapSlotMax = 0x80000904u;
constexpr uint32_t kSidMtapModVersion = 0x80000905u;
// The game's sceMtapInit accepts only major version 3 (version >> 8 == 3) [V the game's code at 0x40e1b0].
constexpr int32_t kMtapModVersion = 0x0300;

// cdvdfsv function numbers.
namespace cdfn {
constexpr uint32_t kInit = 0x00;           // on 592
constexpr uint32_t kGetDiskType = 0x03;    // on 593
constexpr uint32_t kGetError = 0x04;
constexpr uint32_t kTrayReq = 0x05;
constexpr uint32_t kStatus = 0x0C;
constexpr uint32_t kMmode = 0x22;
constexpr uint32_t kRead = 0x01;           // on 595
constexpr uint32_t kNDiskReady = 0x0E;
constexpr uint32_t kSearchFile = 0x00;     // on 597
constexpr uint32_t kDiskReady = 0x00;      // on 59C
} // namespace cdfn

// loadfile function numbers.
namespace lffn {
constexpr uint32_t kLoadModule = 0x00;
constexpr uint32_t kLoadModuleBuffer = 0x06;
constexpr uint32_t kSearchModule = 0x09;
constexpr uint32_t kInitialize = 0xFF;
constexpr uint32_t kPathMax = 252; // the name field after the 8-byte head [T]
} // namespace lffn

// padman function numbers.
namespace padfn {
constexpr uint32_t kOpen = 0x00000001u;
constexpr uint32_t kOpenAlt = 0x80000100u;
constexpr uint32_t kSetMainMode = 0x80000105u;
constexpr uint32_t kClose = 0x8000010Du;
constexpr uint32_t kSetActAlign = 0x00000008u;
constexpr uint32_t kInit = 0x00000010u;
constexpr uint32_t kGetModVersion = 0x00000012u;
} // namespace padfn

// mcserv: the function number is the libmc command id (rt::mc::Func); the argument is the
// 0x414-byte CMD block below (port, slot, flags, maxEntries, tableAddress, name[0x400]).
namespace mcfn {
constexpr uint32_t kCmdSize = 0x414;
constexpr uint32_t kNameOff = 0x14;
// The SCE libmc (the one games link) speaks another layout [V the game's code: 0x40e658 sceMcInit,
// 0x40f190 sceMcGetInfo, 0x40f138 its end function]:
//   0xFE Init: reply words {result, mcserv version, mcman version}; the library refuses
//        mcserv < 0x20A and mcman < 0x20E.
//   1 GetInfo: request +4 port, +8 slot, +0xC/+0x10/+0x14 "want type/free/format" flags, +0x1C
//        the EE result buffer, where type goes at +0, free clusters at +4, format at +0x90;
//        reply word 0 = the result.
//   The file commands send a 0x30-byte FILECMD [V the game's code at 0x40eb28 Close, 0x40ebe0 Seek,
//   0x40ed48 Read, 0x40ee68 Write, 0x40f648 Format]: +0 fd, +0xC size, +0x10 offset, +0x14
//   origin (Write: the 0-16 unaligned head bytes, sent inline at +0x20), +0x18 the EE buffer,
//   +0x1C Read's alignment block (size1, size2, dest1, dest2, 64 + 64 bytes; 0x40ecb8);
//   Format puts port and slot at +4/+8. Mkdir is Open (2) with mode 0x40 (0x40eaf0); ChDir
//   (12) is the CMD with the EE address for the old directory at +0x10 (0x40f4f8, 0x40f470).
//   Open, GetDir and Delete use the CMD layout above.
constexpr uint32_t kFileSize = 0x0C;
constexpr uint32_t kFileOffset = 0x10;
constexpr uint32_t kFileOrigin = 0x14;
constexpr uint32_t kFileBuf = 0x18;
constexpr uint32_t kFileParam = 0x1C;
constexpr uint32_t kFileData = 0x20;
constexpr uint32_t kInit = 0xFE;
constexpr int32_t kSceMcServVersion = 0x20A;
constexpr int32_t kSceMcManVersion = 0x20E;
} // namespace mcfn
enum class McAbi : uint8_t { Play, Sce };

// SIF status bit the EE's sceSifSyncIop polls [T].
constexpr uint32_t kStatBootEnd = 0x00040000u;

// Error ids returned by loadfile [T IOP kernel error codes].
constexpr int32_t kErrNoFile = -203;
constexpr int32_t kErrUnknownModule = -202;

struct HleStats {
	uint64_t calls = 0, unknown_fn = 0;
};

class IopHle {
public:
	// ee: EE memory (the target of DMA-like writes: CdlFile, card tables, pad buffers).
	// Any device may be null; its servers are then not registered.
	IopHle(rt::sif::Transport &t, rt::sif::IopSifCmd &iop, RtMem *ee, rt::cdvd::Drive *cd, rt::pad::Pad *pad,
	       rt::mc::Mc *mc);
private:
	// The in-process machine snapshot (rt::host::Host::save_state) copies and assigns it;
	// nothing else may.
	friend struct rt::host::SnapAccess;
	IopHle(const IopHle&) = default;
	IopHle& operator=(const IopHle&) = default;

public:

	// Starts SIFCMD (iop.init()), registers every server and sets SMFLG.BOOTEND.
	void boot();

	// Module names loadfile accepts, compared by the basename without device, path, ";1" and
	// ".IRX", case-insensitively (e.g. "SIO2MAN" accepts "rom0:SIO2MAN" and "cdrom0:\\M\\SIO2MAN.IRX;1").
	void accept_module(std::string_view base);
	const std::vector<std::string> &loaded_modules() const { return loaded_; } // as the EE named them
	const std::vector<std::string> &reboot_images() const { return reboots_; } // IOPRP names, in order
	const HleStats &stats() const { return stats_; }

	static std::string module_base(std::string_view path);
	// The four characters loadfile's Initialize (fno 0xFF) answers. The EE's loadfile library
	// compares them with its own SDK version and refuses to load modules on a mismatch [V
	// the game's code at 0x40adf0 compares 4 bytes]. Default "2020" (the boot ROM's); a reboot with
	// "IOPRPnnn.IMG" switches to "nnn0" ("IOPRPnn" to "nn00"), a bare reset back to the default [I].
	void set_loadfile_version(std::string_view v4);
	// Which libmc request layout mcserv reads (default Play: the layout of Play!'s McServ).
	void set_mc_abi(McAbi a) { mc_abi_ = a; }
	std::string loadfile_version() const;
	static uint32_t version_from_image(std::string_view image); // 0: not an IOPRPnn(n) name

private:
	uint32_t cd_init(uint32_t fno, uint8_t *b, uint32_t n);
	uint32_t cd_s(uint32_t fno, uint8_t *b, uint32_t n);
	uint32_t cd_n(uint32_t fno, uint8_t *b, uint32_t n);
	uint32_t cd_search(uint32_t fno, uint8_t *b, uint32_t n);
	uint32_t cd_ready(uint32_t fno, uint8_t *b, uint32_t n);
	uint32_t loadfile(uint32_t fno, uint8_t *b, uint32_t n);
	uint32_t padman(uint32_t fno, uint8_t *b, uint32_t n);
	uint32_t mcserv(uint32_t fno, uint8_t *b, uint32_t n);
	bool mc_sce(uint32_t fno, uint8_t *b, uint32_t n, int32_t *result);
	uint32_t mtap(uint32_t sid, uint32_t fno, uint8_t *b, uint32_t n);
	void on_reset(const uint8_t *p, uint32_t psize);
	uint32_t answer(uint32_t slot, const int32_t *w, uint32_t words);
	void ee_put(uint32_t ee_addr, const void *src, uint32_t bytes);

	rt::sif::Transport *t_;  // (pointers: the snapshot assigns an IopHle)
	rt::sif::IopSifCmd *iop_;
	RtMem *ee_;
	rt::cdvd::Drive *cd_;
	rt::pad::Pad *pad_;
	rt::mc::Mc *mc_;
	std::set<std::string> accepted_;
	std::vector<std::string> loaded_;
	std::vector<std::string> reboots_;
	int32_t next_module_id_ = 1;
	static constexpr uint32_t kDefaultLfVersion = 0x30323032u; // "2020", little-endian
	uint32_t lf_version_ = kDefaultLfVersion;
	McAbi mc_abi_ = McAbi::Play;
	HleStats stats_;
};

// ---- the EE side of reset and sync (host HLE of sceSifRebootIop / sceSifSyncIop) ----

// Clears SMFLG.BOOTEND and sends the RESET command with "rom0:UDNL <image>" as its argument
// (packet at pkt, 16-aligned EE RAM of rt::sif::kMaxPacket bytes). False when the image name
// does not fit the 80-byte argument [T].
bool ee_reboot_iop(rt::sif::EeSifCmd &ee, rt::sif::Transport &t, RtMem *mem, uint32_t pkt, std::string_view image);
// sceSifSyncIop: true once the IOP has set SMFLG.BOOTEND.
bool ee_sync_iop(const rt::sif::Transport &t);

} // namespace rt::iop
