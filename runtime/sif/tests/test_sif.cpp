// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_sif tests: a fake IOP (IopSifCmd plus synthetic RPC servers) and synthetic payloads only.
// Every packet goes through rt_dmac channels 5 and 6.

#include "rt_sif.hpp"
#include "rt_test.h"

#include <cstring>
#include <vector>

using namespace rt::sif;

namespace {

constexpr uint32_t kWork = 0x00100000u;
constexpr uint32_t kRecv = 0x00101000u;
constexpr uint32_t kSend = 0x00102000u; // EE send buffer
constexpr uint32_t kAns = 0x00103000u;  // EE answer buffer
constexpr uint32_t kPkt = 0x00104000u;  // a "game" packet

struct Env {
	RtMem *mem = rt_mem_create();
	RtDmac *dmac = rt_dmac_create(mem);
	Transport t{mem, dmac};
	IopSifCmd iop{t};
	EeSifCmd ee{t, mem, dmac, kWork, kRecv};

	static void end(void *u, int ch) { static_cast<Env *>(u)->t.dmac_channel_end(ch); }

	explicit Env(bool init = true) {
		RT_CHECK(rt_dmac_attach(dmac) == 0);
		RT_CHECK(t.attach() == 0);
		const RtDmacHooks hooks = {nullptr, &Env::end, this};
		rt_dmac_set_hooks(dmac, &hooks);
		rt_dmac_write32(dmac, RT_DMAC_D_CTRL, RT_DMAC_CTRL_DMAE);
		ee.set_wait_hook([this] { iop.run(); });
		if (init) {
			iop.init();
			RT_CHECK(ee.init_rpc() == 0);
			RT_CHECK(iop.run() == 1); // CHANGE_SADDR
			RT_CHECK_EQ(iop.ee_recv(), kRecv);
		}
	}
	~Env() {
		rt_dmac_set_hooks(dmac, nullptr);
		rt_dmac_destroy(dmac);
		rt_mem_destroy(mem);
	}
	Env(const Env &) = delete;
	Env &operator=(const Env &) = delete;

	void put(uint32_t addr, const std::vector<uint32_t> &w) {
		for (size_t i = 0; i < w.size(); ++i) rt_mem_write(mem, addr + 4 * uint32_t(i), 4, w[i]);
	}
	uint32_t get(uint32_t addr) { return static_cast<uint32_t>(rt_mem_read(mem, addr, 4)); }
};

// An "adder" server: buffer holds n words, answers their sum and the fno at 0x30000.
uint32_t adder(IopSifCmd &iop, uint32_t fno, uint8_t *buf, uint32_t ssize) {
	uint32_t sum = 0;
	for (uint32_t i = 0; i + 4 <= ssize; i += 4) {
		uint32_t v;
		std::memcpy(&v, buf + i, 4);
		sum += v;
	}
	const uint32_t out[4] = {sum, fno, ssize, 0xA5A5A5A5u};
	std::memcpy(iop.ram() + 0x30000u, out, sizeof out);
	return 0x30000u;
}

} // namespace

RT_TEST(registers) {
	Env e(false);
	// Reset values: BD6 (pcsx2/Hw.cpp:35), CTRL read masks.
	RT_CHECK_EQ(rt_mem_read(e.mem, kBd6, 4), kBd6Reset);
	RT_CHECK_EQ(rt_mem_read(e.mem, kCtrl, 4), 0xF0000102u);
	RT_CHECK_EQ(e.t.iop_read(Reg::Ctrl), 0xF0000002u);
	// MSCOM: EE writes, both read; the IOP cannot write it.
	rt_mem_write(e.mem, kMscom, 4, 0x1234u);
	e.t.iop_write(Reg::Mscom, 0x9999u);
	RT_CHECK_EQ(e.t.iop_read(Reg::Mscom), 0x1234u);
	// SMCOM: the other way round.
	e.t.iop_write(Reg::Smcom, 0x5678u);
	rt_mem_write(e.mem, kSmcom, 4, 0x1u);
	RT_CHECK_EQ(rt_mem_read(e.mem, kSmcom, 4), 0x5678u);
	// MSFLG: EE ORs, IOP clears.
	rt_mem_write(e.mem, kMsflg, 4, 0x3u);
	rt_mem_write(e.mem, kMsflg, 4, 0x10u);
	RT_CHECK_EQ(e.t.iop_read(Reg::Msflg), 0x13u);
	e.t.iop_write(Reg::Msflg, 0x1u);
	RT_CHECK_EQ(rt_mem_read(e.mem, kMsflg, 4), 0x12u);
	// SMFLG: IOP ORs, EE clears.
	e.t.iop_write(Reg::Smflg, 0x30000u);
	rt_mem_write(e.mem, kSmflg, 4, 0x10000u);
	RT_CHECK_EQ(e.t.iop_read(Reg::Smflg), 0x20000u);
	// CTRL: EE bit 8 follows; IOP bits 4-7 toggle, 5/7 force 0x2000 in bits 12-15.
	rt_mem_write(e.mem, kCtrl, 4, 0x100u);
	RT_CHECK_EQ(e.t.iop_read(Reg::Ctrl) & 0x100u, 0x100u);
	e.t.iop_write(Reg::Ctrl, 0x20u);
	RT_CHECK_EQ(rt_mem_read(e.mem, kCtrl, 4) & 0xF0F0u, 0x2020u);
	e.t.iop_write(Reg::Ctrl, 0x20u);
	RT_CHECK_EQ(rt_mem_read(e.mem, kCtrl, 4) & 0xF0u, 0u);
	// BD6: the IOP's write clears it, the EE's stores.
	e.t.iop_write(Reg::Bd6, 0xFFu);
	RT_CHECK_EQ(rt_mem_read(e.mem, kBd6, 4), 0u);
	rt_mem_write(e.mem, kBd6, 4, 0x77u);
	RT_CHECK_EQ(e.t.iop_read(Reg::Bd6), 0x77u);
}

RT_TEST(init_waits_for_iop) {
	Env e(false);
	RT_CHECK(e.ee.init_cmd() == -1); // SMFLG.CMDINIT not yet set
	e.iop.init();
	RT_CHECK(e.ee.init_cmd() == 0);
	RT_CHECK_EQ(e.ee.iop_cmd_buffer(), IopSifCmd::kCmdBuf);
	RT_CHECK_EQ(e.t.iop_read(Reg::Msflg) & kStatCmdInit, kStatCmdInit);
	RT_CHECK_EQ(e.iop.queued(), 1u);
	e.iop.run();
	RT_CHECK_EQ(e.iop.ee_recv(), kRecv);
}

RT_TEST(sreg_get_set) {
	Env e;
	e.ee.set_sreg(3, 0xDEADu);
	RT_CHECK_EQ(e.ee.get_sreg(3), 0xDEADu);
	RT_CHECK_EQ(e.ee.get_sreg(99), 0u);
	const uint32_t body[2] = {5, 0xCAFEF00Du};
	e.iop.send_cmd(kCmdSetSreg, body, sizeof body);
	RT_CHECK_EQ(e.ee.get_sreg(5), 0xCAFEF00Du);
	RT_CHECK_EQ(e.ee.packets_received(), 1u);
}

RT_TEST(user_cmd_handlers_both_ways) {
	Env e;
	// EE -> IOP, with extra data to an IOP address.
	std::vector<uint32_t> seen;
	e.iop.add_cmd_handler(7, [&](const uint8_t *p, uint32_t n) {
		uint32_t v[8];
		std::memcpy(v, p, 32);
		seen = {n, v[0], v[1], v[2], v[4], v[5]};
	});
	e.put(kSend, {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u, 0x55555555u});
	e.put(kPkt + 16, {0xABCDu, 0x1234u});
	const uint32_t id = e.ee.send_cmd(7, kPkt, 32, kSend, 0x40000u, 20);
	RT_CHECK(id != 0);
	RT_CHECK_EQ(e.iop.run(), 1);
	RT_CHECK_EQ(seen.size(), 6u);
	if (seen.size() == 6) {
		RT_CHECK_EQ(seen[0], 32u);
		RT_CHECK_EQ(seen[1], 32u | (20u << 8)); // psize | dsize
		RT_CHECK_EQ(seen[2], 0x40000u);
		RT_CHECK_EQ(seen[3], 7u);
		RT_CHECK_EQ(seen[4], 0xABCDu);
		RT_CHECK_EQ(seen[5], 0x1234u);
	}
	uint32_t extra[5];
	std::memcpy(extra, e.iop.ram() + 0x40000u, sizeof extra);
	RT_CHECK_EQ(extra[0], 0x11111111u);
	RT_CHECK_EQ(extra[4], 0x55555555u);
	uint32_t after;
	std::memcpy(&after, e.iop.ram() + 0x40014u, 4);
	RT_CHECK_EQ(after, 0u); // whole quadwords move: the padding is the zeroed EE memory after kSend

	// IOP -> EE: a user handler and a system id without a handler.
	uint32_t got = 0;
	e.ee.add_cmd_handler(3, [&](const uint8_t *p, uint32_t) { std::memcpy(&got, p + 16, 4); });
	const uint32_t v = 0x600DBEEFu;
	e.iop.send_cmd(3, &v, 4);
	RT_CHECK_EQ(got, 0x600DBEEFu);
	e.iop.send_cmd(0x8000000Eu, &v, 4);
	RT_CHECK_EQ(e.ee.packets_unhandled(), 1u);
	// Bad packets are refused.
	RT_CHECK_EQ(e.ee.send_cmd(7, kPkt, 8, 0, 0, 0), 0u);
	RT_CHECK_EQ(e.ee.send_cmd(7, kPkt + 4, 32, 0, 0, 0), 0u);
}

RT_TEST(bind_and_call) {
	Env e;
	e.iop.register_server(0x80000F00u, 0x20000u, [&](uint32_t f, uint8_t *b, uint32_t s) { return adder(e.iop, f, b, s); });
	RpcClient c;
	RT_CHECK(e.ee.bind_rpc(c, 0x80000F00u, 0) == 0);
	RT_CHECK_EQ(c.server, 0x80000F00u);
	RT_CHECK_EQ(c.buff, 0x20000u);
	e.put(kSend, {1, 2, 3, 4, 100});
	RT_CHECK(e.ee.call_rpc(c, 9, 0, kSend, 20, kAns, 16) == 0);
	RT_CHECK_EQ(e.ee.check_stat_rpc(c), 0);
	RT_CHECK_EQ(e.get(kAns + 0), 110u);
	RT_CHECK_EQ(e.get(kAns + 4), 9u);
	RT_CHECK_EQ(e.get(kAns + 8), 20u);
	RT_CHECK_EQ(e.get(kAns + 12), 0xA5A5A5A5u);
	RT_CHECK(e.t.stats().sif1_qwords > 0);
	RT_CHECK(e.t.stats().sif0_qwords > 0);
	RT_CHECK_EQ(e.t.sif0_pending_qwords(), 0u);
}

RT_TEST(bind_retries_until_registered) {
	Env e;
	RpcClient c;
	int tries = 0;
	// The loop games run: bind, check server, delay, again.
	while (tries < 10) {
		RT_CHECK(e.ee.bind_rpc(c, 0x1234u, 0) == 0);
		++tries;
		if (c.server) break;
		if (tries == 3)
			e.iop.register_server(0x1234u, 0x21000u, [&](uint32_t f, uint8_t *b, uint32_t s) { return adder(e.iop, f, b, s); });
	}
	RT_CHECK_EQ(tries, 4);
	RT_CHECK_EQ(c.server, 0x1234u);
	// An unbound client cannot call.
	RpcClient u;
	RT_CHECK(e.ee.call_rpc(u, 0, 0, kSend, 4, kAns, 4) == -1);
}

RT_TEST(nowait_calls_and_end_functions) {
	Env e;
	e.iop.register_server(7u, 0x22000u, [&](uint32_t f, uint8_t *b, uint32_t s) { return adder(e.iop, f, b, s); });
	RpcClient c;
	RT_CHECK(e.ee.bind_rpc(c, 7u, kRpcNowait) == 0);
	RT_CHECK_EQ(e.ee.check_stat_rpc(c), 1);
	RT_CHECK_EQ(c.server, 0u);
	e.iop.run();
	RT_CHECK_EQ(e.ee.check_stat_rpc(c), 0);
	RT_CHECK_EQ(c.server, 7u);

	std::vector<uint32_t> ends;
	e.put(kSend, {40, 2});
	RT_CHECK(e.ee.call_rpc(c, 1, kRpcNowait, kSend, 8, kAns, 16, [&](uint32_t p) { ends.push_back(p); }, 0x77u) == 0);
	RT_CHECK_EQ(e.ee.check_stat_rpc(c), 1);
	RT_CHECK(ends.empty());
	// A second request on a busy client is refused.
	RT_CHECK(e.ee.call_rpc(c, 1, kRpcNowait, kSend, 8, kAns, 16) == -1);
	RT_CHECK_EQ(e.iop.run(), 1);
	RT_CHECK_EQ(e.ee.check_stat_rpc(c), 0);
	RT_CHECK_EQ(ends.size(), 1u);
	if (!ends.empty()) RT_CHECK_EQ(ends[0], 0x77u);
	RT_CHECK_EQ(e.get(kAns), 42u);

	// Two clients in flight at once; ends arrive in IOP order.
	RpcClient d;
	RT_CHECK(e.ee.bind_rpc(d, 7u, 0) == 0);
	e.put(kSend + 0x100, {5});
	RT_CHECK(e.ee.call_rpc(c, 2, kRpcNowait, kSend, 8, kAns, 16, [&](uint32_t p) { ends.push_back(p); }, 1) == 0);
	RT_CHECK(e.ee.call_rpc(d, 3, kRpcNowait, kSend + 0x100, 4, kAns + 0x100, 16, [&](uint32_t p) { ends.push_back(p); }, 2) == 0);
	RT_CHECK_EQ(e.iop.run(), 2);
	RT_CHECK_EQ(ends.size(), 3u);
	if (ends.size() == 3) {
		RT_CHECK_EQ(ends[1], 1u);
		RT_CHECK_EQ(ends[2], 2u);
	}
	RT_CHECK_EQ(e.get(kAns + 0x100), 5u);
	RT_CHECK_EQ(e.get(kAns + 0x104), 3u);
}

RT_TEST(blocking_without_iop_fails) {
	Env e;
	e.ee.set_wait_hook({});
	RpcClient c;
	RT_CHECK(e.ee.bind_rpc(c, 1u, 0) == -1); // nobody answers
	RT_CHECK_EQ(e.ee.check_stat_rpc(c), 1);
}

RT_TEST(reset_command) {
	Env e;
	e.put(kPkt + 16, {0});
	RT_CHECK(e.ee.send_cmd(kCmdReset, kPkt, 32, 0, 0, 0) != 0);
	e.iop.run();
	RT_CHECK_EQ(e.iop.resets(), 1u);
}

RT_TEST_MAIN()
