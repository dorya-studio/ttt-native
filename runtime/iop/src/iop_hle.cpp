// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_iop_hle: the fake IOP's RPC servers (runtime/iop/README.md). Written for this runtime from
// Play!'s documented behaviour (cited per server in the README); nothing is copied.
#include "rt_iop/iop_hle.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace rt::iop {

namespace {

// IOP RAM layout of the HLE (ours [I]): one receive buffer per server, one answer area each.
constexpr uint32_t kBufBase = 0x00040000u;
constexpr uint32_t kBufStride = 0x00001000u; // >= mcserv's 0x414-byte CMD and SearchFile's 0x12C
constexpr uint32_t kAnsBase = 0x00060000u;
constexpr uint32_t kAnsStride = 0x00000100u;

enum Slot : uint32_t { kSlotCdInit, kSlotCdS, kSlotCdN, kSlotCdSearch, kSlotCdReady, kSlotLoad, kSlotPad, kSlotPadExt, kSlotMc, kSlotMtap0 };

uint32_t ld32(const uint8_t *p) {
	return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
void st32(uint8_t *p, uint32_t v) {
	for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
uint32_t arg(const uint8_t *b, uint32_t n, uint32_t word) { return (word + 1) * 4 <= n ? ld32(b + 4 * word) : 0u; }
std::string cstr(const uint8_t *b, uint32_t n, uint32_t off, uint32_t max) {
	if (off >= n) return {};
	const uint32_t lim = std::min(n - off, max);
	const char *s = reinterpret_cast<const char *>(b + off);
	return std::string(s, strnlen(s, lim));
}
int32_t i32(uint32_t v) { return static_cast<int32_t>(v); }

} // namespace

IopHle::IopHle(rt::sif::Transport &t, rt::sif::IopSifCmd &iop, RtMem *ee, rt::cdvd::Drive *cd, rt::pad::Pad *pad,
               rt::mc::Mc *mc)
    : t_(&t), iop_(&iop), ee_(ee), cd_(cd), pad_(pad), mc_(mc) {
	// The modules a booted IOP has resident or that games commonly load from rom0 [T].
	for (const char *m : {"SIO2MAN", "PADMAN", "MCMAN", "MCSERV", "XSIO2MAN", "XPADMAN", "XMCMAN", "XMCSERV",
	                      "LIBSD", "CDVDMAN", "CDVDFSV"})
		accept_module(m);
}

std::string IopHle::module_base(std::string_view path) {
	std::string_view s = path;
	if (const auto c = s.find(':'); c != std::string_view::npos) s.remove_prefix(c + 1);
	if (const auto sl = s.find_last_of("\\/"); sl != std::string_view::npos) s.remove_prefix(sl + 1);
	if (const auto v = s.find(';'); v != std::string_view::npos) s = s.substr(0, v);
	std::string out(s);
	for (char &ch : out) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
	if (out.size() > 4 && out.compare(out.size() - 4, 4, ".IRX") == 0) out.resize(out.size() - 4);
	return out;
}

void IopHle::accept_module(std::string_view base) { accepted_.insert(module_base(base)); }

void IopHle::set_loadfile_version(std::string_view v4) {
	uint32_t v = 0;
	for (size_t i = 0; i < 4; ++i) v |= uint32_t(static_cast<uint8_t>(i < v4.size() ? v4[i] : '0')) << (8 * i);
	lf_version_ = v;
}

std::string IopHle::loadfile_version() const {
	std::string s;
	for (int i = 0; i < 4; ++i) s += static_cast<char>((lf_version_ >> (8 * i)) & 0xFFu);
	return s;
}

uint32_t IopHle::version_from_image(std::string_view image) {
	const std::string b = module_base(image);
	if (b.size() < 7 || b.compare(0, 5, "IOPRP") != 0) return 0;
	std::string d;
	for (size_t i = 5; i < b.size() && d.size() < 3 && b[i] >= '0' && b[i] <= '9'; ++i) d += b[i];
	if (d.size() < 2) return 0;
	while (d.size() < 4) d += '0';
	uint32_t v = 0;
	for (size_t i = 0; i < 4; ++i) v |= uint32_t(static_cast<uint8_t>(d[i])) << (8 * i);
	return v;
}

void IopHle::boot() {
	iop_->init();
	auto reg = [this](uint32_t sid, uint32_t slot, uint32_t (IopHle::*fn)(uint32_t, uint8_t *, uint32_t)) {
		iop_->register_server(sid, kBufBase + slot * kBufStride, [this, fn](uint32_t f, uint8_t *b, uint32_t n) {
			++stats_.calls;
			return (this->*fn)(f, b, n);
		});
	};
	if (cd_) {
		reg(kSidCdInit, kSlotCdInit, &IopHle::cd_init);
		reg(kSidCdS, kSlotCdS, &IopHle::cd_s);
		reg(kSidCdN, kSlotCdN, &IopHle::cd_n);
		reg(kSidCdSearch, kSlotCdSearch, &IopHle::cd_search);
		reg(kSidCdDiskReady, kSlotCdReady, &IopHle::cd_ready);
	}
	reg(kSidLoadFile, kSlotLoad, &IopHle::loadfile);
	if (pad_) {
		reg(kSidPad, kSlotPad, &IopHle::padman);
		reg(kSidPadExt, kSlotPadExt, &IopHle::padman);
	}
	if (mc_) reg(kSidMc, kSlotMc, &IopHle::mcserv);
	if (pad_) {
		for (uint32_t i = 0; i < 5; ++i) {
			const uint32_t sid = kSidMtapPortOpen + i;
			iop_->register_server(sid, kBufBase + (kSlotMtap0 + i) * kBufStride, [this, sid](uint32_t f, uint8_t *b, uint32_t n) {
				++stats_.calls;
				return mtap(sid, f, b, n);
			});
		}
	}
	iop_->add_cmd_handler(rt::sif::kCmdReset, [this](const uint8_t *p, uint32_t n) { on_reset(p, n); });
	t_->iop_write(rt::sif::Reg::Smflg, kStatBootEnd);
}

uint32_t IopHle::answer(uint32_t slot, const int32_t *w, uint32_t words) {
	const uint32_t at = kAnsBase + slot * kAnsStride;
	uint8_t *p = iop_->ram() + at;
	std::memset(p, 0, kAnsStride);
	for (uint32_t i = 0; i < words && i < kAnsStride / 4; ++i) st32(p + 4 * i, static_cast<uint32_t>(w[i]));
	return at;
}

void IopHle::ee_put(uint32_t ee_addr, const void *src, uint32_t bytes) {
	const auto *s = static_cast<const uint8_t *>(src);
	for (uint32_t i = 0; i < bytes; ++i) rt_mem_write(ee_, ee_addr + i, 1, s[i]);
}

// ---- cdvdfsv ----

uint32_t IopHle::cd_init(uint32_t fno, uint8_t *b, uint32_t n) {
	int32_t r[1] = {0};
	if (fno == cdfn::kInit) r[0] = cd_->sceCdInit(i32(arg(b, n, 0)));
	else ++stats_.unknown_fn;
	return answer(kSlotCdInit, r, 1);
}

uint32_t IopHle::cd_s(uint32_t fno, uint8_t *b, uint32_t n) {
	int32_t r[2] = {0, 0};
	switch (fno) {
	case cdfn::kGetDiskType: r[0] = cd_->sceCdGetDiskType(); break;
	case cdfn::kGetError: r[0] = cd_->sceCdGetError(); break;
	case cdfn::kStatus: r[0] = cd_->sceCdStatus(); break;
	case cdfn::kMmode: r[0] = cd_->sceCdMmode(i32(arg(b, n, 0))); break;
	case cdfn::kTrayReq: {
		uint32_t chk = 0;
		r[0] = cd_->sceCdTrayReq(i32(arg(b, n, 0)), &chk);
		r[1] = i32(chk);
		break;
	}
	default: ++stats_.unknown_fn; break;
	}
	return answer(kSlotCdS, r, 2);
}

uint32_t IopHle::cd_n(uint32_t fno, uint8_t *b, uint32_t n) {
	int32_t r[2] = {0, 0};
	switch (fno) {
	case cdfn::kRead: {
		const uint32_t mode = arg(b, n, 3);
		rt::cdvd::ReadMode rm;
		rm.trycount = static_cast<uint8_t>(mode);
		rm.spindlctrl = static_cast<uint8_t>(mode >> 8);
		rm.datapattern = static_cast<uint8_t>(mode >> 16);
		const int ok = cd_->sceCdRead(arg(b, n, 0), arg(b, n, 1), arg(b, n, 2) & 0x1FFFFFFFu, rm);
		// The reply is the read's end (Play! defers it until the read finished): drain here, so
		// the EE's NOWAIT call stays busy until this IOP thread runs.
		if (ok) cd_->sceCdSync(0);
		r[0] = 0;
		r[1] = ok;
		break;
	}
	case cdfn::kNDiskReady: r[0] = cd_->sceCdDiskReady(i32(arg(b, n, 0))); break;
	default: ++stats_.unknown_fn; break;
	}
	return answer(kSlotCdN, r, 2);
}

uint32_t IopHle::cd_search(uint32_t fno, uint8_t *b, uint32_t n) {
	int32_t r[1] = {0};
	if (fno != cdfn::kSearchFile) {
		++stats_.unknown_fn;
		return answer(kSlotCdSearch, r, 1);
	}
	const uint32_t path_off = n == 0x124u ? 0x20u : 0x24u;
	const std::string path = cstr(b, n, path_off, 256);
	rt::cdvd::CdlFile f;
	r[0] = cd_->sceCdSearchFile(&f, path);
	if (r[0]) {
		st32(b + 0, f.lsn);
		st32(b + 4, f.size);
		std::memcpy(b + 8, f.name, sizeof f.name);
		std::memcpy(b + 24, f.date, sizeof f.date);
		// The 0x128/0x12C layouts carry the EE's sceCdlFILE address at 0x20 [I].
		if (path_off == 0x24u) {
			const uint32_t dst = ld32(b + 0x20) & 0x1FFFFFFFu;
			if (dst) ee_put(dst, &f, sizeof f);
		}
	}
	return answer(kSlotCdSearch, r, 1);
}

uint32_t IopHle::cd_ready(uint32_t fno, uint8_t *b, uint32_t n) {
	int32_t r[1] = {0};
	if (fno == cdfn::kDiskReady) r[0] = cd_->sceCdDiskReady(i32(arg(b, n, 0)));
	else ++stats_.unknown_fn;
	return answer(kSlotCdReady, r, 1);
}

// ---- loadfile ----

uint32_t IopHle::loadfile(uint32_t fno, uint8_t *b, uint32_t n) {
	int32_t r[2] = {0, 0};
	switch (fno) {
	case lffn::kLoadModule: {
		const std::string name = cstr(b, n, 8, lffn::kPathMax);
		if (accepted_.count(module_base(name))) {
			loaded_.push_back(name);
			r[0] = next_module_id_++;
		} else {
			r[0] = kErrNoFile;
		}
		break;
	}
	case lffn::kLoadModuleBuffer: {
		char nm[32];
		std::snprintf(nm, sizeof nm, "iop:0x%06x", arg(b, n, 0));
		loaded_.push_back(nm);
		r[0] = next_module_id_++;
		break;
	}
	case lffn::kSearchModule: {
		const std::string want = module_base(cstr(b, n, 8, lffn::kPathMax));
		r[0] = kErrUnknownModule;
		for (size_t i = 0; i < loaded_.size(); ++i)
			if (module_base(loaded_[i]) == want) r[0] = static_cast<int32_t>(i + 1);
		break;
	}
	case lffn::kInitialize: r[0] = static_cast<int32_t>(lf_version_); break; // "2020" by default
	default: ++stats_.unknown_fn; r[0] = -1; break;
	}
	return answer(kSlotLoad, r, 2);
}

// ---- padman (results in word 3, Play! Iop_PadMan.cpp Open) ----

// libpad calls every function as RPC number 1 with the command in word 0 of the 0x80-byte
// buffer [V the game's code at 0x40d170 scePadPortOpen (word 0 = 1), 0x40e0b8 GetModVersion (word 0 =
// 0x12)]; a zero word 0 falls back to the RPC number (our own callers).
uint32_t IopHle::padman(uint32_t fno, uint8_t *b, uint32_t n) {
	int32_t r[8] = {};
	const int port = i32(arg(b, n, 1)), slot = i32(arg(b, n, 2));
	const uint32_t cmd = arg(b, n, 0) ? arg(b, n, 0) : fno;
	switch (cmd) {
	case padfn::kOpen:
	case padfn::kOpenAlt: {
		// The DMA buffer is the EE RAM bytes at its physical address (main RAM is one host
		// block, so a buffer may cross a 4 KiB page, as the game's 0x100-byte buffers do).
		const uint32_t addr = arg(b, n, 4);
		const RtMemTarget t = rt_mem_translate(addr);
		uint32_t ram_size = 0;
		uint8_t *ram = rt_mem_region(ee_, RT_MEM_RAM, &ram_size);
		if (t.region == RT_MEM_RAM && ram && uint64_t(t.offset) + rt::pad::kDmaBufferSize <= ram_size)
			r[3] = pad_->PortOpen(port, slot, ram + t.offset);
		break;
	}
	case padfn::kClose: r[3] = pad_->PortClose(port, slot); break;
	case padfn::kSetMainMode: r[3] = pad_->SetMainMode(port, slot, i32(arg(b, n, 3)), i32(arg(b, n, 4))); break;
	case padfn::kSetActAlign:
		r[3] = n >= 18 ? pad_->SetActAlign(port, slot, b + 12) : 0;
		break;
	case padfn::kInit: r[3] = pad_->Init(0); break;
	case padfn::kGetModVersion: r[3] = 0x0400; break; // [I]
	default: ++stats_.unknown_fn; break;
	}
	return answer(kSlotPad, r, 8);
}

// ---- mcserv ----

uint32_t IopHle::mcserv(uint32_t fno, uint8_t *b, uint32_t n) {
	if (fno == mcfn::kInit) {
		const int32_t ri[3] = {0, mcfn::kSceMcServVersion, mcfn::kSceMcManVersion};
		return answer(kSlotMc, ri, 3);
	}
	if (mc_abi_ == McAbi::Sce && fno == rt::mc::kFuncGetInfo) {
		int32_t rg[1] = {rt::mc::kResNoCard};
		const int port = i32(arg(b, n, 1)), slot = i32(arg(b, n, 2));
		const uint32_t out = arg(b, n, 7) & 0x1FFFFFFFu;
		int info[3] = {0, 0, 0};
		int cmd = 0, res = 0;
		if (mc_->GetInfo(port, slot, &info[0], &info[1], &info[2]) == 0 &&
		    mc_->Sync(rt::mc::kSyncWait, &cmd, &res) == rt::mc::kSyncFinished)
			rg[0] = res;
		if (out) {
			ee_put(out, &info[0], 4);
			ee_put(out + 4, &info[1], 4);
			ee_put(out + 0x90, &info[2], 4);
		}
		return answer(kSlotMc, rg, 1);
	}
	if (mc_abi_ == McAbi::Sce) {
		int32_t rs[1] = {rt::mc::kResNoEntry};
		if (mc_sce(fno, b, n, &rs[0])) return answer(kSlotMc, rs, 1);
	}
	int32_t r[1] = {rt::mc::kResNoEntry};
	const int port = i32(arg(b, n, 0)), slot = i32(arg(b, n, 1));
	const int flags = i32(arg(b, n, 2)), maxent = i32(arg(b, n, 3));
	const uint32_t table = arg(b, n, 4) & 0x1FFFFFFFu;
	const std::string name = cstr(b, n, mcfn::kNameOff, 0x400);
	int issued = -1;
	switch (static_cast<int>(fno)) {
	case rt::mc::kFuncGetInfo: {
		int info[3] = {0, 0, 0};
		issued = mc_->GetInfo(port, slot, &info[0], &info[1], &info[2]);
		if (table) ee_put(table, info, sizeof info); // type, free clusters, format [I]
		break;
	}
	case rt::mc::kFuncOpen: issued = mc_->Open(port, slot, name.c_str(), flags); break;
	case rt::mc::kFuncClose: issued = mc_->Close(i32(arg(b, n, 0))); break; // the handle at +0 [I]
	case rt::mc::kFuncMkdir: issued = mc_->Mkdir(port, slot, name.c_str()); break;
	case rt::mc::kFuncDelete: issued = mc_->Delete(port, slot, name.c_str()); break;
	case rt::mc::kFuncFormat: issued = mc_->Format(port, slot); break;
	case rt::mc::kFuncGetDir: {
		const int cap = std::clamp(maxent, 0, 1024);
		std::vector<rt::mc::DirEntry> tab(static_cast<size_t>(cap > 0 ? cap : 1));
		issued = mc_->GetDir(port, slot, name.c_str(), static_cast<unsigned>(flags), cap, tab.data());
		int cmd = 0, res = 0;
		if (issued == 0 && mc_->Sync(rt::mc::kSyncWait, &cmd, &res) == rt::mc::kSyncFinished) {
			if (res > 0 && table) ee_put(table, tab.data(), static_cast<uint32_t>(res) * sizeof(rt::mc::DirEntry));
			r[0] = res;
		} else {
			r[0] = issued;
		}
		return answer(kSlotMc, r, 1);
	}
	default: ++stats_.unknown_fn; return answer(kSlotMc, r, 1);
	}
	int cmd = 0, res = 0;
	if (issued == 0 && mc_->Sync(rt::mc::kSyncWait, &cmd, &res) == rt::mc::kSyncFinished) r[0] = res;
	else r[0] = issued;
	return answer(kSlotMc, r, 1);
}

// The SCE libmc's file commands (mcfn in iop_hle.h). Returns false for the commands whose
// layout is Play!'s CMD (Open, GetDir, Delete), which the caller then serves.
bool IopHle::mc_sce(uint32_t fno, uint8_t *b, uint32_t n, int32_t *result) {
	const int fd = i32(arg(b, n, 0));
	int issued = -1;
	int cmd = 0, res = 0;
	const auto sync = [&]() {
		*result = issued == 0 && mc_->Sync(rt::mc::kSyncWait, &cmd, &res) == rt::mc::kSyncFinished ? res : issued;
	};
	switch (static_cast<int>(fno)) {
	case rt::mc::kFuncClose: issued = mc_->Close(fd); break;
	case rt::mc::kFuncSeek:
		issued = mc_->Seek(fd, i32(arg(b, n, mcfn::kFileOffset / 4)), i32(arg(b, n, mcfn::kFileOrigin / 4)));
		break;
	case rt::mc::kFuncRead: {
		const int size = i32(arg(b, n, mcfn::kFileSize / 4));
		const uint32_t buf = arg(b, n, mcfn::kFileBuf / 4) & 0x1FFFFFFFu;
		const uint32_t fix = arg(b, n, mcfn::kFileParam / 4) & 0x1FFFFFFFu;
		std::vector<uint8_t> tmp(static_cast<size_t>(std::clamp(size, 0, 1 << 23)));
		issued = mc_->Read(fd, tmp.data(), static_cast<int>(tmp.size()));
		sync();
		if (*result > 0 && buf) ee_put(buf, tmp.data(), static_cast<uint32_t>(*result));
		// Everything went straight to the buffer: nothing for the EE's alignment fix-up
		// (0x40ecb8 copies size1/size2 bytes from the block at the param address).
		if (fix) {
			const uint32_t zero[2] = {0, 0};
			ee_put(fix, zero, sizeof zero);
		}
		return true;
	}
	case rt::mc::kFuncWrite: {
		const uint32_t head = std::min<uint32_t>(arg(b, n, mcfn::kFileOrigin / 4), 16u);
		const int size = std::clamp(i32(arg(b, n, mcfn::kFileSize / 4)), 0, 1 << 23);
		const uint32_t buf = arg(b, n, mcfn::kFileBuf / 4) & 0x1FFFFFFFu;
		std::vector<uint8_t> tmp;
		for (uint32_t i = 0; i < head && mcfn::kFileData + i < n; ++i) tmp.push_back(b[mcfn::kFileData + i]);
		for (int i = 0; buf && i < size; ++i)
			tmp.push_back(static_cast<uint8_t>(rt_mem_read(ee_, buf + static_cast<uint32_t>(i), 1)));
		issued = mc_->Write(fd, tmp.data(), static_cast<int>(tmp.size()));
		break;
	}
	case rt::mc::kFuncChDir: {
		std::string old;
		issued = mc_->ChDir(i32(arg(b, n, 0)), i32(arg(b, n, 1)), cstr(b, n, mcfn::kNameOff, 0x400).c_str(), &old);
		const uint32_t pwd = arg(b, n, 4) & 0x1FFFFFFFu;
		if (pwd) ee_put(pwd, old.c_str(), static_cast<uint32_t>(old.size() + 1));
		break;
	}
	case rt::mc::kFuncFormat: issued = mc_->Format(i32(arg(b, n, 1)), i32(arg(b, n, 2))); break;
	default: return false;
	}
	sync();
	return true;
}

// ---- mtapman (libmtap over rt::pad::Pad: no multitap is ever connected) ----

uint32_t IopHle::mtap(uint32_t sid, uint32_t fno, uint8_t *b, uint32_t n) {
	int32_t r[32] = {};
	const int port = i32(arg(b, n, 0));
	r[0] = port;
	if (fno != 1) ++stats_.unknown_fn;
	switch (sid) {
	case kSidMtapPortOpen: r[1] = pad_->MtapPortOpen(port); break;
	case kSidMtapPortClose: r[1] = pad_->MtapPortClose(port); break;
	case kSidMtapGetConnection: r[1] = pad_->MtapGetConnection(port); break;
	case kSidMtapSlotMax: r[1] = pad_->GetSlotMax(port); break;
	case kSidMtapModVersion: r[0] = kMtapModVersion; break;
	default: ++stats_.unknown_fn; break;
	}
	return answer(kSlotMtap0 + (sid - kSidMtapPortOpen), r, 32);
}

// ---- RESET (sceSifRebootIop / sceSifResetIop) ----

void IopHle::on_reset(const uint8_t *p, uint32_t psize) {
	// Payload after the header: arg size, mode, arg[80] [T].
	if (psize < rt::sif::kHeaderSize + 8) return;
	const uint32_t size = std::min<uint32_t>(ld32(p + 16), 80u);
	const uint32_t avail = psize - rt::sif::kHeaderSize - 8;
	const char *a = reinterpret_cast<const char *>(p + 24);
	std::string s(a, strnlen(a, std::min(size, avail)));
	// "rom0:UDNL cdrom0:\\IOPRP.IMG;1": the image is the word after UDNL; a bare reset has none.
	if (const auto sp = s.find(' '); sp != std::string::npos) s = s.substr(sp + 1);
	else if (module_base(s) == "UDNL") s.clear();
	reboots_.push_back(s);
	const uint32_t v = version_from_image(s);
	lf_version_ = v ? v : kDefaultLfVersion;
	loaded_.clear();
	next_module_id_ = 1;
	t_->iop_write(rt::sif::Reg::Smflg, kStatBootEnd); // booted again at once (no boot time) [I]
}

bool ee_reboot_iop(rt::sif::EeSifCmd &ee, rt::sif::Transport &t, RtMem *mem, uint32_t pkt, std::string_view image) {
	std::string a = "rom0:UDNL";
	if (!image.empty()) a += " " + std::string(image);
	if (a.size() + 1 > 80) return false;
	t.ee_write(rt::sif::kSmflg, kStatBootEnd); // EE writes clear SMFLG bits
	const uint32_t len = static_cast<uint32_t>(a.size() + 1);
	rt_mem_write(mem, pkt + 16, 4, len);
	rt_mem_write(mem, pkt + 20, 4, 0); // mode
	for (uint32_t i = 0; i < 80; ++i)
		rt_mem_write(mem, pkt + 24 + i, 1, i < a.size() ? static_cast<uint8_t>(a[i]) : 0u);
	return ee.send_cmd(rt::sif::kCmdReset, pkt, rt::sif::kMaxPacket, 0, 0, 0) != 0;
}

bool ee_sync_iop(const rt::sif::Transport &t) { return (t.ee_read(rt::sif::kSmflg) & kStatBootEnd) != 0; }

} // namespace rt::iop
