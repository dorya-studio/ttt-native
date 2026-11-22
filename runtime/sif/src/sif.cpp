// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_sif: the SIF registers, DMAC channels 5 and 6 as devices, the EE command/RPC HLE and a
// reference IOP side. Behaviour notes and sources: runtime/sif/README.md. Written from the
// reference emulator ARMSX2's described behaviour and the PS2 SIF protocol as commonly
// documented; no ARMSX2, Play!, ps2sdk or gsKit code was copied.

#include "rt_sif.hpp"

#include <algorithm>
#include <cstring>

namespace rt::sif {

namespace {

uint32_t ld32(const uint8_t *p) {
	uint32_t v;
	std::memcpy(&v, p, 4);
	return v;
}
void st32(uint8_t *p, uint32_t v) { std::memcpy(p, &v, 4); }

uint32_t qw_of(uint32_t bytes) { return (bytes + 15u) / 16u; }

} // namespace

// ============================== Transport ==============================

Transport::Transport(RtMem *mem, RtDmac *dmac) : mem_(mem), dmac_(dmac) {}

// The DMAC and memory are the integrator's: destroy them with (or after) the Transport, or
// detach channels 5 and 6 first; the destructor touches neither (they may be gone already).
Transport::~Transport() = default;

int Transport::attach() {
	static const RtMmioOps ops = {&Transport::mmio_read, &Transport::mmio_write, nullptr, nullptr};
	if (rt_mem_map_io(mem_, kRegBase, kRegSize, &ops, this) != 0) return -1;
	const RtDmacDevice s0 = {nullptr, &Transport::produce_cb, this};
	const RtDmacDevice s1 = {&Transport::accept_cb, nullptr, this};
	rt_dmac_set_device(dmac_, RT_DMAC_SIF0, &s0);
	rt_dmac_set_device(dmac_, RT_DMAC_SIF1, &s1);
	return 0;
}

void Transport::reset() {
	mscom_ = smcom_ = msflg_ = smflg_ = ctrl_ = 0;
	bd6_ = kBd6Reset; // pcsx2/Hw.cpp:35 [V]
	sif0_.clear();
	s1_active_ = false;
	s1_start_ = s1_addr_ = s1_left_ = s1_flags_ = 0;
	sif0_ends_ = 0;
	stats_ = {};
}

uint64_t Transport::mmio_read(void *u, uint32_t paddr, uint32_t) {
	return static_cast<Transport *>(u)->ee_read(paddr & ~0xFu);
}

void Transport::mmio_write(void *u, uint32_t paddr, uint32_t, uint64_t value) {
	static_cast<Transport *>(u)->ee_write(paddr & ~0xFu, static_cast<uint32_t>(value));
}

uint32_t Transport::ee_read(uint32_t paddr) const {
	switch (paddr) {
	case kMscom: return mscom_;
	case kSmcom: return smcom_;
	case kMsflg: return msflg_;
	case kSmflg: return smflg_;
	case kCtrl: return ctrl_ | 0xF0000102u; // pcsx2/HwRead.cpp:153 [V]
	case kBd6: return bd6_;
	default: return 0;
	}
}

void Transport::ee_write(uint32_t paddr, uint32_t v) {
	switch (paddr) {
	case kMscom: mscom_ = v; break;  // plain store, pcsx2/HwWrite.cpp:159-162 [V]
	case kSmcom: break;              // the IOP's register: the EE cannot write it [I]
	case kMsflg: msflg_ |= v; break; // pcsx2/HwWrite.cpp:164-166 [V]
	case kSmflg: smflg_ &= ~v; break; // pcsx2/HwWrite.cpp:168-170 [V]
	case kCtrl:
		// Bit 8 follows the written value; bits 18 (IOP interrupt) and 19 (IOP reset) are
		// actions, pcsx2/HwWrite.cpp:172-194 [V]. The actions belong to rt_iop (planned).
		ctrl_ = (v & 0x100u) ? (ctrl_ | 0x100u) : (ctrl_ & ~0x100u);
		break;
	case kBd6: bd6_ = v; break; // pcsx2/HwWrite.cpp:199-203 [V]
	default: break;
	}
}

uint32_t Transport::iop_read(Reg r) const {
	switch (r) {
	case Reg::Mscom: return mscom_;
	case Reg::Smcom: return smcom_;
	case Reg::Msflg: return msflg_;
	case Reg::Smflg: return smflg_;
	case Reg::Ctrl: return ctrl_ | 0xF0000002u; // pcsx2/IopMem.cpp:349 [V]
	case Reg::Bd6: return bd6_;
	}
	return 0;
}

void Transport::iop_write(Reg r, uint32_t v) {
	switch (r) {
	case Reg::Mscom: break;               // read-only for the IOP, pcsx2/IopMem.cpp:532-533 [V]
	case Reg::Smcom: smcom_ = v; break;   // pcsx2/IopMem.cpp:535-537 [V]
	case Reg::Msflg: msflg_ &= ~v; break; // pcsx2/IopMem.cpp:539-541 [V]
	case Reg::Smflg: smflg_ |= v; break;  // pcsx2/IopMem.cpp:543-545 [V]
	case Reg::Ctrl: {
		// pcsx2/IopMem.cpp:547-562 [V]: bits 4-7 toggle as a group; bit 5 or 7 also replaces
		// bits 12-15 with 0x2000.
		const uint32_t t = v & 0xF0u;
		if (v & 0xA0u) ctrl_ = (ctrl_ & ~0xF000u) | 0x2000u;
		if (ctrl_ & t) ctrl_ &= ~t;
		else ctrl_ |= t;
		break;
	}
	case Reg::Bd6: bd6_ = 0; break; // pcsx2/IopMem.cpp:564-566 [V]
	}
}

void Transport::dmac_channel_end(int ch) {
	if (ch == RT_DMAC_SIF0) ++sif0_ends_;
}

void Transport::deliver() {
	if (delivering_) return; // an EE handler that makes the IOP answer: the outer loop goes on
	delivering_ = true;
	while (sif0_ends_ > 0) {
		--sif0_ends_;
		if (ee_) ee_->sif0_end();
	}
	delivering_ = false;
}

void Transport::iop_send(uint32_t ee_addr, const void *data, uint32_t bytes, bool end) {
	const uint32_t qwc = qw_of(bytes);
	std::array<uint8_t, 16> tag{};
	const uint64_t t = rt_dmac_tag(end ? RT_DMAC_DTAG_END : RT_DMAC_DTAG_CNT, qwc, ee_addr, end ? 1 : 0);
	std::memcpy(tag.data(), &t, 8);
	sif0_.push_back(tag);
	const auto *src = static_cast<const uint8_t *>(data);
	for (uint32_t i = 0; i < qwc; ++i) {
		std::array<uint8_t, 16> q{};
		const uint32_t off = i * 16u;
		std::memcpy(q.data(), src + off, std::min(16u, bytes - off));
		sif0_.push_back(q);
	}
	rt_dmac_run(dmac_);
	deliver();
}

uint32_t Transport::produce_cb(void *u, int, uint8_t *out, uint32_t qwc) {
	return static_cast<Transport *>(u)->produce(out, qwc);
}

uint32_t Transport::produce(uint8_t *out, uint32_t qwc) {
	uint32_t n = 0;
	while (n < qwc && !sif0_.empty()) {
		std::memcpy(out + 16u * n, sif0_.front().data(), 16);
		sif0_.pop_front();
		++n;
	}
	stats_.sif0_qwords += n;
	return n;
}

uint32_t Transport::accept_cb(void *u, int, const uint8_t *data, uint32_t qwc, uint32_t flags) {
	return static_cast<Transport *>(u)->accept(data, qwc, flags);
}

uint32_t Transport::accept(const uint8_t *data, uint32_t qwc, uint32_t flags) {
	if (flags & RT_DMAC_XFER_TAG) {
		// The upper 64 bits of the EE tag are the IOP tag: address and flags, then the word
		// count (pcsx2/Sif1.cpp:85-89 puts them in the FIFO; :108-122 reads them) [V].
		const uint32_t w0 = ld32(data + 8), w1 = ld32(data + 12);
		s1_start_ = s1_addr_ = w0 & kIopTagAddrMask;
		s1_flags_ = w0 & (kIopTagErt | kIopTagIrq);
		s1_left_ = (w1 & 0xFFFFCu) * 4u; // pcsx2/Sif1.cpp:120 masks the count [V]
		s1_active_ = true;
		++stats_.sif1_tags;
		if (s1_left_ == 0 && s1_flags_ && iop_) iop_->sif1_block_end(s1_start_, s1_flags_);
		return qwc;
	}
	stats_.sif1_qwords += qwc;
	if (!s1_active_) {
		stats_.sif1_untagged += qwc; // no IOP tag (CHCR.TTE clear): nowhere to put it [I]
		return qwc;
	}
	const uint32_t bytes = std::min(qwc * 16u, s1_left_);
	if (bytes && iop_) iop_->sif1_data(s1_addr_, data, bytes);
	s1_addr_ += bytes;
	s1_left_ -= bytes;
	if (s1_left_ == 0) {
		s1_active_ = false;
		if (s1_flags_ && iop_) iop_->sif1_block_end(s1_start_, s1_flags_);
	}
	return qwc;
}

// ============================== EeSifCmd ==============================

EeSifCmd::EeSifCmd(Transport &t, RtMem *mem, RtDmac *dmac, uint32_t work, uint32_t recv)
    : t_(&t), mem_(mem), dmac_(dmac), work_(work), recv_(recv), user_(32) {
	t_->set_ee_listener(this);
	sys_[kCmdSetSreg & 0xFu] = [this](const uint8_t *p, uint32_t n) { on_set_sreg(p, n); };
	sys_[kCmdRpcEnd & 0xFu] = [this](const uint8_t *p, uint32_t n) { on_rpc_end(p, n); };
}

EeSifCmd::~EeSifCmd() { t_->set_ee_listener(nullptr); }

void EeSifCmd::arm_sif0() {
	// Destination chain, to memory; the IOP's tags say where each block lands.
	rt_dmac_write32(dmac_, RT_DMAC_CH_SIF0 + RT_DMAC_CHCR,
	                (RT_DMAC_MODE_CHAIN << RT_DMAC_CHCR_MOD_SHIFT) | RT_DMAC_CHCR_STR);
}

int EeSifCmd::init_cmd() {
	if (inited_) return 0;
	if (!(t_->ee_read(kSmflg) & kStatCmdInit)) return -1;
	iop_buf_ = t_->ee_read(kSmcom);
	arm_sif0();
	inited_ = true;
	// CHANGE_SADDR tells the IOP where the EE's receive buffer is [T].
	const uint32_t p = next_pkt_addr();
	rt_mem_write(mem_, p + 16, 4, recv_);
	if (!send_cmd(kCmdChangeSaddr, p, 32, 0, 0, 0)) return -1;
	t_->ee_write(kMsflg, kStatCmdInit);
	return 0;
}

uint32_t EeSifCmd::next_pkt_addr() {
	const uint32_t a = work_ + 0x100u + (slot_ % 6u) * kMaxPacket;
	++slot_;
	return a;
}

uint32_t EeSifCmd::send_cmd(uint32_t cid, uint32_t pkt, uint32_t psize, uint32_t src, uint32_t dest,
                            uint32_t size) {
	if (!inited_ || psize < kHeaderSize || psize > kMaxPacket || (psize & 15u) || (pkt & 15u)) return 0;
	rt_mem_write(mem_, pkt + 0, 4, (psize & 0xFFu) | ((size & 0xFFFFFFu) << 8));
	rt_mem_write(mem_, pkt + 4, 4, dest);
	rt_mem_write(mem_, pkt + 8, 4, cid);
	// Two-entry chain in the work area: REF (extra data, no IOP flags) then REFE (the packet,
	// IRQ|ERT to the IOP's command buffer).
	uint32_t tags = work_;
	auto put_tag = [&](uint32_t id, uint32_t qwc, uint32_t addr, uint32_t iop_w0, uint32_t iop_words) {
		const uint64_t lo = rt_dmac_tag(id, qwc, addr, 0);
		const uint64_t hi = uint64_t(iop_w0) | (uint64_t(iop_words) << 32);
		const uint64_t q[2] = {lo, hi};
		rt_mem_write128(mem_, tags, q);
		tags += 16;
	};
	// The IOP side masks the word count to whole quadwords (pcsx2/Sif1.cpp:120) [V].
	if (size) put_tag(RT_DMAC_TAG_REF, qw_of(size), src, dest & kIopTagAddrMask, qw_of(size) * 4u);
	put_tag(RT_DMAC_TAG_REFE, psize / 16u, pkt, (iop_buf_ & kIopTagAddrMask) | kIopTagIrq | kIopTagErt, psize / 4u);
	rt_dmac_write32(dmac_, RT_DMAC_CH_SIF1 + RT_DMAC_TADR, work_);
	rt_dmac_write32(dmac_, RT_DMAC_CH_SIF1 + RT_DMAC_QWC, 0);
	rt_dmac_write32(dmac_, RT_DMAC_CH_SIF1 + RT_DMAC_CHCR,
	                RT_DMAC_CHCR_DIR | (RT_DMAC_MODE_CHAIN << RT_DMAC_CHCR_MOD_SHIFT) | RT_DMAC_CHCR_TTE |
	                    RT_DMAC_CHCR_STR);
	if (rt_dmac_read32(dmac_, RT_DMAC_CH_SIF1 + RT_DMAC_CHCR) & RT_DMAC_CHCR_STR) return 0; // stuck
	const uint32_t id = next_id_++;
	return id ? id : next_id_++;
}

void EeSifCmd::add_cmd_handler(uint32_t cid, Handler h) {
	if (cid & 0x80000000u) {
		if ((cid & 0x7FFFFFFFu) < kSysCmdCount) sys_[cid & 0xFu] = std::move(h);
	} else if (cid < user_.size()) {
		user_[cid] = std::move(h);
	}
}

void EeSifCmd::sif0_end() {
	uint8_t p[kMaxPacket];
	for (uint32_t i = 0; i < kMaxPacket; i += 4) st32(p + i, static_cast<uint32_t>(rt_mem_read(mem_, recv_ + i, 4)));
	const uint32_t psize = std::min<uint32_t>(ld32(p) & 0xFFu, kMaxPacket);
	const uint32_t cid = ld32(p + 8);
	++received_;
	const Handler *h = nullptr;
	if (cid & 0x80000000u) {
		if ((cid & 0x7FFFFFFFu) < kSysCmdCount) h = &sys_[cid & 0xFu];
	} else if (cid < user_.size()) {
		h = &user_[cid];
	}
	arm_sif0(); // ready for the next packet before the handler runs (it may make the IOP answer)
	if (h && *h) (*h)(p, psize);
	else ++unhandled_;
}

void EeSifCmd::on_set_sreg(const uint8_t *p, uint32_t psize) {
	if (psize < 24) return;
	set_sreg(ld32(p + 16), ld32(p + 20));
}

void EeSifCmd::on_rpc_end(const uint8_t *p, uint32_t psize) {
	// RPC_END (SifRpcRendPkt): +16 rec_id, +20 pkt_addr, +24 rpc_id, +28 client, +32 the cid it
	// answers, +36 server, +40 server buffer, +44 cbuff [V the game's _request_end
	// reads +0x1c, +0x20, +0x24, +0x28, +0x2c].
	if (psize < 48) return;
	const auto it = clients_.find(ld32(p + 28));
	if (it == clients_.end()) return;
	RpcClient &c = *it->second;
	if (ld32(p + 32) == kCmdRpcBind) {
		c.server = ld32(p + 36);
		c.buff = ld32(p + 40);
	}
	c.busy = false;
	if (c.end_fn) {
		auto fn = std::move(c.end_fn);
		c.end_fn = {};
		fn(c.end_param);
	}
}

int EeSifCmd::init_rpc() { return init_cmd(); }

bool EeSifCmd::wait_for(const RpcClient &c) {
	for (int i = 0; c.busy && i < 1024; ++i) {
		if (!wait_) break;
		wait_();
	}
	return !c.busy;
}

int EeSifCmd::rpc_request(RpcClient &c, uint32_t) {
	if (!inited_ || c.busy) return -1;
	if (!c.handle) c.handle = next_handle_++;
	clients_[c.handle] = &c;
	c.busy = true;
	return 0;
}

int EeSifCmd::bind_rpc(RpcClient &c, uint32_t sid, uint32_t mode) {
	if (rpc_request(c, mode) != 0) return -1;
	c.sid = sid;
	c.server = 0;
	const uint32_t p = next_pkt_addr();
	// RPC_BIND (SifRpcBindPkt): +16 rec_id, +20 pkt_addr, +24 rpc_id, +28 client, +32 sid.
	for (uint32_t i = 16; i < 48; i += 4) rt_mem_write(mem_, p + i, 4, 0);
	rt_mem_write(mem_, p + 20, 4, p);
	rt_mem_write(mem_, p + 28, 4, c.handle);
	rt_mem_write(mem_, p + 32, 4, sid);
	if (!send_cmd(kCmdRpcBind, p, 48, 0, 0, 0)) {
		c.busy = false;
		return -1;
	}
	if (mode & kRpcNowait) return 0;
	return wait_for(c) ? 0 : -1;
}

int EeSifCmd::call_rpc(RpcClient &c, uint32_t fno, uint32_t mode, uint32_t send, uint32_t ssize, uint32_t recv,
                       uint32_t rsize, std::function<void(uint32_t)> end_fn, uint32_t end_param) {
	if (!c.server) return -1;
	if (rpc_request(c, mode) != 0) return -1;
	c.end_fn = std::move(end_fn);
	c.end_param = end_param;
	const uint32_t p = next_pkt_addr();
	// RPC_CALL (SifRpcCallPkt): +16 rec_id, +20 pkt_addr, +24 rpc_id, +28 client, +32 fno,
	// +36 ssize, +40 recv, +44 rsize, +48 mode, +52 server.
	const uint32_t f[12] = {0, p, 0, c.handle, fno, ssize, recv, rsize, mode, c.server, 0, 0};
	for (uint32_t i = 0; i < 12; ++i) rt_mem_write(mem_, p + 16 + 4 * i, 4, f[i]);
	if (!send_cmd(kCmdRpcCall, p, 64, send, c.buff, ssize)) {
		c.busy = false;
		c.end_fn = {};
		return -1;
	}
	if (mode & kRpcNowait) return 0;
	return wait_for(c) ? 0 : -1;
}

// ============================== IopSifCmd ==============================

IopSifCmd::IopSifCmd(Transport &t) : t_(&t), ram_(kRamSize, 0) { t_->set_iop(this); }

void IopSifCmd::init() {
	t_->iop_write(Reg::Smcom, kCmdBuf);
	t_->iop_write(Reg::Smflg, kStatSifInit | kStatCmdInit);
}

void IopSifCmd::register_server(uint32_t sid, uint32_t buff, RpcFn fn) { servers_[sid] = {buff, std::move(fn)}; }

void IopSifCmd::sif1_data(uint32_t iop_addr, const uint8_t *data, uint32_t bytes) {
	if (iop_addr >= kRamSize) return;
	std::memcpy(ram_.data() + iop_addr, data, std::min(bytes, kRamSize - iop_addr));
}

void IopSifCmd::sif1_block_end(uint32_t iop_addr, uint32_t) {
	if (iop_addr != kCmdBuf) return;
	const uint8_t *p = ram_.data() + kCmdBuf;
	const uint32_t psize = std::min<uint32_t>(ld32(p) & 0xFFu, kMaxPacket);
	queue_.emplace_back(p, p + psize);
}

int IopSifCmd::run() {
	int n = 0;
	while (!queue_.empty()) {
		const std::vector<uint8_t> p = std::move(queue_.front());
		queue_.pop_front();
		handle(p);
		++n;
	}
	return n;
}

// RPC_END in the console's layout (SifRpcRendPkt [T], the offsets confirmed by the game's own
// _request_end, 0x406a08 [V]): rec_id, pkt_addr and rpc_id echo the request; then the
// client, the cid answered, the server, its buffer and cbuff.
void IopSifCmd::send_end(const uint8_t *req, uint32_t client, uint32_t cid, uint32_t server, uint32_t buff) {
	const uint32_t w[8] = {ld32(req + 16), ld32(req + 20), ld32(req + 24), client, cid, server, buff, 0};
	send_cmd(kCmdRpcEnd, w, sizeof w);
}

void IopSifCmd::send_cmd(uint32_t cid, const void *payload, uint32_t bytes) {
	if (!ee_recv_) return; // the EE has not told us where (CHANGE_SADDR)
	uint8_t p[kMaxPacket] = {};
	const uint32_t body = std::min(bytes, kMaxPacket - kHeaderSize);
	const uint32_t psize = (kHeaderSize + body + 15u) & ~15u;
	st32(p + 0, psize);
	st32(p + 8, cid);
	std::memcpy(p + kHeaderSize, payload, body);
	t_->iop_send(ee_recv_, p, psize, true);
}

void IopSifCmd::handle(const std::vector<uint8_t> &p) {
	if (p.size() < kHeaderSize) return;
	const uint8_t *d = p.data();
	const uint32_t cid = ld32(d + 8);
	auto field = [&](uint32_t off) { return off + 4 <= p.size() ? ld32(d + off) : 0u; };
	switch (cid) {
	case kCmdChangeSaddr: ee_recv_ = field(16); return;
	case kCmdInitCmd:
		// sceSifInitCmd sends INIT_CMD with opt 0 and its receive buffer at +16 (as CHANGE_SADDR);
		// sceSifInitRpc sends it with opt 1 and polls software register 0, which the IOP sets
		// by SET_SREG [V the game's code at 0x406038, 0x406708; T for the IOP side].
		if (field(12) == 0) {
			ee_recv_ = field(16);
		} else {
			const uint32_t w[2] = {0, 1};
			send_cmd(kCmdSetSreg, w, sizeof w);
		}
		return;
	case kCmdReset:
		++resets_;
		break; // then a handler the IOP's owner added (rt_iop_hle's reboot)
	case kCmdRpcBind: {
		// SifRpcBindPkt: +28 client, +32 sid [V the game's 0x406d78 writes +0x1c, +0x20].
		const uint32_t client = field(28), sid = field(32);
		const auto it = servers_.find(sid);
		BindCount &bc = binds_[sid];
		++bc.requests;
		// Not registered yet: answer with server 0, the client stays unbound [T].
		if (it == servers_.end()) {
			++bc.unbound;
			send_end(d, client, kCmdRpcBind, 0, 0);
		}
		else send_end(d, client, kCmdRpcBind, sid, it->second.buff);
		return;
	}
	case kCmdRpcCall: {
		// SifRpcCallPkt: +28 client, +32 fno, +36 ssize, +40 recv, +44 rsize, +48 mode, +52 server
		// [V the game's 0x406f48 writes +0x1c-+0x2c and +0x34].
		const uint32_t client = field(28), fno = field(32), ssize = field(36), recv = field(40),
		               rsize = field(44), server = field(52);
		const auto it = servers_.find(server);
		++rpc_calls_[(uint64_t(server) << 32) | fno];
		if (it == servers_.end()) {
			send_end(d, client, kCmdRpcCall, 0, 0);
			return;
		}
		const Server &s = it->second;
		const uint32_t buff = std::min(s.buff, kRamSize - 1u);
		const uint32_t ret = s.fn ? s.fn(fno, ram_.data() + buff, ssize) : 0;
		if (ret && rsize && recv && ret < kRamSize)
			t_->iop_send(recv, ram_.data() + ret, std::min(rsize, kRamSize - ret), false);
		send_end(d, client, kCmdRpcCall, server, s.buff);
		return;
	}
	default: break;
	}
	const auto h = handlers_.find(cid);
	if (h != handlers_.end() && h->second) h->second(d, static_cast<uint32_t>(p.size()));
}

} // namespace rt::sif
