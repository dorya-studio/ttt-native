// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_sif.hpp -- the EE<->IOP SIF transport skeleton of the host runtime
// (runtime/sif/README.md). C++20; the IOP side is a C++ interface so a fake IOP (tests) or the
// planned rt_iop can sit behind it.
//
// Three layers:
//   Transport   the SIF registers at 0x1000F200-0x1000F26F and DMAC channels 5 (SIF0,
//               IOP->EE, destination chain) and 6 (SIF1, EE->IOP, source chain with TTE) as
//               rt_dmac devices.
//   EeSifCmd    the EE command and RPC layers (sceSifInitCmd, sceSifSendCmd,
//               sceSifAddCmdHandler, sceSifInitRpc, sceSifBindRpc, sceSifCallRpc,
//               sceSifCheckStatRpc) as host HLE that moves every packet through the DMAC.
//   IopSifCmd   a reference IOP side (SIFCMD/SIFRPC services, RPC servers registered by
//               whoever plays the IOP) behind the IopPort interface.
#ifndef RT_SIF_HPP
#define RT_SIF_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <vector>

#include "rt_dmac.h"
#include "rt_mem.h"

namespace rt::host {
struct SnapAccess;
}

namespace rt::sif {

// Register addresses (EE physical). The IOP sees the same registers at 0x1D000000 + offset.
constexpr uint32_t kMscom = 0x1000F200u; // EE writes, both read
constexpr uint32_t kSmcom = 0x1000F210u; // IOP writes, both read
constexpr uint32_t kMsflg = 0x1000F220u; // EE sets bits (OR), IOP clears bits
constexpr uint32_t kSmflg = 0x1000F230u; // IOP sets bits (OR), EE clears bits
constexpr uint32_t kCtrl = 0x1000F240u;
constexpr uint32_t kBd6 = 0x1000F260u;
constexpr uint32_t kRegBase = 0x1000F200u;
constexpr uint32_t kRegSize = 0x70u;
constexpr uint32_t kBd6Reset = 0x1D000060u;

enum class Reg { Mscom, Smcom, Msflg, Smflg, Ctrl, Bd6 };

// SMFLG/MSFLG status bits used by the command layer [T].
constexpr uint32_t kStatSifInit = 0x00010000u;
constexpr uint32_t kStatCmdInit = 0x00020000u;

// IOP DMA tag word 0 (the upper half of a SIF1 EE tag when CHCR.TTE is set).
constexpr uint32_t kIopTagAddrMask = 0x00FFFFFFu;
constexpr uint32_t kIopTagErt = 0x40000000u; // end of transfer
constexpr uint32_t kIopTagIrq = 0x80000000u;

// System command ids.
constexpr uint32_t kCmdChangeSaddr = 0x80000000u;
constexpr uint32_t kCmdSetSreg = 0x80000001u;
constexpr uint32_t kCmdInitCmd = 0x80000002u;
constexpr uint32_t kCmdReset = 0x80000003u;
constexpr uint32_t kCmdRpcEnd = 0x80000008u;
constexpr uint32_t kCmdRpcBind = 0x80000009u;
constexpr uint32_t kCmdRpcCall = 0x8000000Au;
constexpr uint32_t kCmdRpcRdata = 0x8000000Cu;
constexpr uint32_t kSysCmdCount = 16;

// A command packet starts with a 16-byte header (little-endian words):
//   +0 psize (bits 0-7, bytes, header included) | dsize (bits 8-31, extra data bytes)
//   +4 dest (where the extra data went on the other side)
//   +8 cid
//   +12 opt
constexpr uint32_t kHeaderSize = 16;
constexpr uint32_t kMaxPacket = 112; // bytes, header included, multiple of 16

// The IOP side of SIF1: data that the EE sent arrives here, block by block.
struct IopPort {
	virtual ~IopPort() = default;
	// bytes of one block, written at iop_addr (the IOP tag's address, 24 bits).
	virtual void sif1_data(uint32_t iop_addr, const uint8_t *data, uint32_t bytes) = 0;
	// The block that started at iop_addr carried IRQ or ERT in its IOP tag.
	virtual void sif1_block_end(uint32_t iop_addr, uint32_t tag_flags) = 0;
};

// The EE side's interest in SIF0: a destination-chain block with END finished.
struct EeSif0Listener {
	virtual ~EeSif0Listener() = default;
	virtual void sif0_end() = 0;
};

struct TransportStats {
	uint64_t sif0_qwords = 0, sif1_qwords = 0, sif1_tags = 0, sif1_untagged = 0;
};

class Transport {
public:
	Transport(RtMem *mem, RtDmac *dmac);
	~Transport();
private:
	// The in-process machine snapshot (rt::host::Host::save_state) copies and assigns it;
	// nothing else may.
	friend struct rt::host::SnapAccess;
	Transport(const Transport&) = default;
	Transport& operator=(const Transport&) = default;

public:

	// Maps the register window and installs the devices of channels 5 and 6. 0 or -1.
	int attach();
	void reset();
	void set_iop(IopPort *iop) { iop_ = iop; }
	void set_ee_listener(EeSif0Listener *l) { ee_ = l; }
	// Wire from RtDmacHooks.channel_end (the integrator owns the DMAC hooks).
	void dmac_channel_end(int ch);

	uint32_t ee_read(uint32_t paddr) const;
	void ee_write(uint32_t paddr, uint32_t v);
	uint32_t iop_read(Reg r) const;
	void iop_write(Reg r, uint32_t v);

	// IOP -> EE: one destination-chain block to ee_addr (16-aligned). end: the EE tag is END
	// with IRQ (a command packet), else CNT (data that a packet will follow). Runs the DMAC
	// and then delivers finished packets to the EE listener, outside the DMAC's callbacks.
	void iop_send(uint32_t ee_addr, const void *data, uint32_t bytes, bool end);
	std::size_t sif0_pending_qwords() const { return sif0_.size(); }
	const TransportStats &stats() const { return stats_; }
	void deliver(); // hands pending SIF0 ends to the EE listener (iop_send calls it)

private:
	static uint32_t accept_cb(void *u, int ch, const uint8_t *data, uint32_t qwc, uint32_t flags);
	static uint32_t produce_cb(void *u, int ch, uint8_t *out, uint32_t qwc);
	static uint64_t mmio_read(void *u, uint32_t paddr, uint32_t size);
	static void mmio_write(void *u, uint32_t paddr, uint32_t size, uint64_t value);
	uint32_t accept(const uint8_t *data, uint32_t qwc, uint32_t flags);
	uint32_t produce(uint8_t *out, uint32_t qwc);

	RtMem *mem_;
	RtDmac *dmac_;
	IopPort *iop_ = nullptr;
	EeSif0Listener *ee_ = nullptr;
	uint32_t mscom_ = 0, smcom_ = 0, msflg_ = 0, smflg_ = 0, ctrl_ = 0, bd6_ = kBd6Reset;
	std::deque<std::array<uint8_t, 16>> sif0_;
	// SIF1 block state (from the last IOP tag).
	uint32_t s1_start_ = 0, s1_addr_ = 0, s1_left_ = 0, s1_flags_ = 0;
	bool s1_active_ = false;
	int sif0_ends_ = 0;
	bool delivering_ = false;
	TransportStats stats_;
};

// ---- the EE command and RPC layers ----

constexpr uint32_t kRpcNowait = 0x01u; // SIF_RPC_M_NOWAIT

struct RpcClient {
	uint32_t sid = 0;
	uint32_t server = 0; // nonzero once bound (the IOP's server handle)
	uint32_t buff = 0;   // the server's IOP receive buffer
	bool busy = false;
	std::function<void(uint32_t)> end_fn;
	uint32_t end_param = 0;
	uint32_t handle = 0; // ours: the id carried in packets
};

class EeSifCmd final : public EeSif0Listener {
public:
	using Handler = std::function<void(const uint8_t *packet, uint32_t psize)>;

	// work: 16-aligned EE RAM the HLE owns for DMA tags and its own packets (>= 0x400 bytes);
	// recv: 16-aligned EE RAM where the IOP's command packets land (kMaxPacket bytes).
	EeSifCmd(Transport &t, RtMem *mem, RtDmac *dmac, uint32_t work, uint32_t recv);
	~EeSifCmd() override;
	EeSifCmd(const EeSifCmd &) = delete;
	EeSifCmd &operator=(const EeSifCmd &) = delete;

	// sceSifInitCmd: arms SIF0, reads the IOP's command buffer from SMCOM and sends
	// CHANGE_SADDR. -1 while the IOP has not set SMFLG.CMDINIT (callers poll).
	int init_cmd();
	// sceSifSendCmd: packet at pkt (EE addr, psize bytes incl. header, 16..kMaxPacket),
	// optional extra data src -> IOP dest. The header's psize/dsize/dest/cid are filled in.
	// Returns a nonzero id, 0 on error.
	uint32_t send_cmd(uint32_t cid, uint32_t pkt, uint32_t psize, uint32_t src, uint32_t dest, uint32_t size);
	// sceSifAddCmdHandler: system ids (bit 31) index the 16-entry system table, others the
	// user table (set_user_table_size, default 32).
	void add_cmd_handler(uint32_t cid, Handler h);
	void set_user_table_size(uint32_t n) { user_.resize(n); }

	uint32_t get_sreg(uint32_t i) const { return i < sreg_.size() ? sreg_[i] : 0; }
	void set_sreg(uint32_t i, uint32_t v) {
		if (i < sreg_.size()) sreg_[i] = v;
	}

	// sceSifInitRpc (runs init_cmd if needed). -1 while the IOP is not ready.
	int init_rpc();
	// The driver a blocking call runs while it waits (the IOP's thread in tests).
	void set_wait_hook(std::function<void()> h) { wait_ = std::move(h); }
	// sceSifBindRpc: 0 when the request went out (and, without NOWAIT, was answered; the
	// client stays unbound, server == 0, when the server is not registered yet). -1 on error.
	int bind_rpc(RpcClient &c, uint32_t sid, uint32_t mode);
	// sceSifCallRpc: send ssize bytes from EE send to the server, rsize bytes of answer to EE
	// recv. With NOWAIT, returns at once; end_fn(end_param) runs when RPC_END arrives.
	int call_rpc(RpcClient &c, uint32_t fno, uint32_t mode, uint32_t send, uint32_t ssize, uint32_t recv,
	             uint32_t rsize, std::function<void(uint32_t)> end_fn = {}, uint32_t end_param = 0);
	// sceSifCheckStatRpc: 1 while a request is in flight.
	int check_stat_rpc(const RpcClient &c) const { return c.busy ? 1 : 0; }

	void sif0_end() override;
	uint32_t iop_cmd_buffer() const { return iop_buf_; }
	uint64_t packets_received() const { return received_; }
	uint64_t packets_unhandled() const { return unhandled_; }

private:
	void arm_sif0();
	bool wait_for(const RpcClient &c);
	void on_rpc_end(const uint8_t *p, uint32_t psize);
	void on_set_sreg(const uint8_t *p, uint32_t psize);
	uint32_t next_pkt_addr();
	int rpc_request(RpcClient &c, uint32_t mode);

	Transport *t_;  // (a pointer: the snapshot assigns it)
	RtMem *mem_;
	RtDmac *dmac_;
	uint32_t work_, recv_;
	uint32_t iop_buf_ = 0;
	bool inited_ = false;
	std::array<Handler, kSysCmdCount> sys_{};
	std::vector<Handler> user_;
	std::array<uint32_t, 32> sreg_{};
	std::map<uint32_t, RpcClient *> clients_;
	uint32_t next_handle_ = 1, next_id_ = 1;
	std::function<void()> wait_;
	uint64_t received_ = 0, unhandled_ = 0;
	uint32_t slot_ = 0;
};

// ---- a reference IOP side ----

class IopSifCmd final : public IopPort {
	// The snapshot file (rt_snap.hpp) reads and writes the state (the in-process copy is public).
	friend struct rt::host::SnapAccess;

public:
	// An RPC server function: fno, the server's receive buffer (IOP RAM), ssize; returns the
	// IOP address of the answer (rsize bytes are sent back from there), or 0 for none.
	using RpcFn = std::function<uint32_t(uint32_t fno, uint8_t *buf, uint32_t ssize)>;
	using Handler = std::function<void(const uint8_t *packet, uint32_t psize)>;

	explicit IopSifCmd(Transport &t);
	static constexpr uint32_t kRamSize = 2u * 1024u * 1024u;
	static constexpr uint32_t kCmdBuf = 0x0001F000u; // where EE packets land (IOP RAM)

	// The IOP's SIFCMD start: publishes kCmdBuf in SMCOM, sets SMFLG SIFINIT|CMDINIT.
	void init();
	// sceSifRegisterRpc: buff is the server's receive buffer in IOP RAM.
	void register_server(uint32_t sid, uint32_t buff, RpcFn fn);
	void add_cmd_handler(uint32_t cid, Handler h) { handlers_[cid] = std::move(h); }
	// IOP -> EE command (isceSifSendCmd): payload (<= kMaxPacket - 16 bytes) follows the header.
	void send_cmd(uint32_t cid, const void *payload, uint32_t bytes);
	// Processes the packets received so far (the IOP's SIFCMD thread). Returns how many.
	int run();

	uint8_t *ram() { return ram_.data(); }
	uint32_t ee_recv() const { return ee_recv_; }
	std::size_t queued() const { return queue_.size(); }
	uint32_t resets() const { return resets_; }
	// Counters for reports: RPC calls by (server id << 32 | function number), including calls
	// to servers that are not registered; bind requests by server id, and how many of them
	// were answered "not registered" (server 0).
	struct BindCount {
		uint64_t requests = 0, unbound = 0;
	};
	const std::map<uint64_t, uint64_t> &rpc_calls() const { return rpc_calls_; }
	const std::map<uint32_t, BindCount> &binds() const { return binds_; }

	void sif1_data(uint32_t iop_addr, const uint8_t *data, uint32_t bytes) override;
	void sif1_block_end(uint32_t iop_addr, uint32_t tag_flags) override;

private:
	struct Server {
		uint32_t buff;
		RpcFn fn;
	};
	void handle(const std::vector<uint8_t> &p);
	void send_end(const uint8_t *req, uint32_t client, uint32_t cid, uint32_t server, uint32_t buff);

	Transport *t_;  // (a pointer: the snapshot assigns it)
	std::vector<uint8_t> ram_;
	std::deque<std::vector<uint8_t>> queue_;
	std::map<uint32_t, Server> servers_;
	std::map<uint32_t, Handler> handlers_;
	uint32_t ee_recv_ = 0;
	uint32_t resets_ = 0;
	std::map<uint64_t, uint64_t> rpc_calls_;
	std::map<uint32_t, BindCount> binds_;
};

} // namespace rt::sif

#endif // RT_SIF_HPP
