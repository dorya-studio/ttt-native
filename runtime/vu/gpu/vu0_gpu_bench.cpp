// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-vu0-gpu-bench CAPTURE_DIR VU0_MODULE GPU_MODULE [--repeat N] [--outline] [--no-livein] [--sort] [--outputs 20,22,24]
//
// The VU0 GPU experiment's check and timing: every
// VU0 micro call of an rt-boot --vu0-capture (one VBLANK of the game) is run
//   1. on the CPU by rt_vu's run_aot_on with the VU0 module (rc-vucodegen --vu0's C as a shared
//      library) on one kept state under Tier C's FP mode, as rt_host's direct calls run; it must
//      give the captured registers back exactly (the capture's own check);
//   2. on the CPU again with each register replaced by garbage, one at a time: the live-in set
//      (the registers the calls read before writing), the written set, and whether any live-in
//      value is one a previous call wrote (calls chained through registers cannot be batched);
//   3. on the GPU, one call per thread, by rc-vucodegen --vu0 --gpu's code (GPU_MODULE) over
//      include/rc_vu1_gpu.h, all calls of the VBLANK in one dispatch: with whole register files
//      (every word compared with 1, and the cycle counts) and with only the live-in slots up and
//      the written slots back (what the runtime would move), compared on those slots.
// Also prints how the calls are grouped (call sites, data memory images, VU1 starts and SPR_FROM
// transfers between calls). Prints numbers only; the inputs are game-derived and stay in the
// work folder.
#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "rc_vu1_aot.h"
#include "rt_vu/vu.h"
#include "vu0_gpu.h"

namespace {

using rt::vugpu::kRegSlots;
using rt::vugpu::kVu0DataBytes;

struct CapHeader {  // rt_host's Vu0CaptureHeader
	char magic[4];
	uint32_t start_pc, regs_bytes, data_id, micro_id, from;
	uint64_t index, vu1_starts;
	uint32_t spr_from_madr, vif1_madr;
};
static_assert(sizeof(CapHeader) == 48, "capture header");

struct Call {
	CapHeader h{};
	RcVu0 before{}, after{};
};

bool read_file(const std::string& p, std::string* out) {
	std::ifstream f(p, std::ios::binary);
	if (!f) return false;
	std::stringstream ss;
	ss << f.rdbuf();
	*out = ss.str();
	return true;
}

struct NoHost : rt::vu::VuHost {
	void xgkick(const rt::gif::Qword*, size_t) override {}
	uint32_t vif_top() override { return 0; }
	uint32_t vif_itop() override { return 0; }
};

// The CPU side: one VU0 unit (4 KiB memories, an EE context's registers in place) and a kept
// pipeline state, as rt_host runs VU0.
struct Cpu {
	NoHost host;
	RcEe ee{};
	rt::vu::Vu1 vu{host, nullptr, nullptr, rt::vu::kVu0MemSize, &ee};
	RcVu1Aot s{};
	int64_t micro = -1, data = -1;
	Cpu() {
		vu.set_tier(rt::vu::Tier::C);
		vu.aot_state(s);
	}
	// Runs call c from regs; returns the cycles; *end whether it reached the E bit.
	uint32_t run(const Call& c, const RcVu0& regs, RcVu1Fn fn, const std::string& micro_s, const std::string& data_s,
	             bool* end) {
		if (micro != c.h.micro_id) {
			std::memcpy(vu.micro(), micro_s.data() + size_t(c.h.micro_id) * kVu0DataBytes, kVu0DataBytes);
			micro = c.h.micro_id;
		}
		if (data != c.h.data_id) {
			std::memcpy(vu.data(), data_s.data() + size_t(c.h.data_id) * kVu0DataBytes, kVu0DataBytes);
			data = c.h.data_id;
		}
		ee.vu0 = regs;
		vu.start(c.h.start_pc / 8u);
		const uint64_t c0 = s.cycles;
		const rt::vu::Stop st = vu.run_aot_on(fn, s, 1u << 30);
		*end = st == rt::vu::Stop::Ebit;
		return uint32_t(s.cycles - c0);
	}
};

const char* slot_name(uint32_t k, char* buf, size_t n) {
	if (k < 32) std::snprintf(buf, n, "VF%u", k);
	else if (k == 32) std::snprintf(buf, n, "ACC");
	else std::snprintf(buf, n, "VI%u-%u", (k - 33) * 4, (k - 33) * 4 + 3);
	return buf;
}

}  // namespace

int main(int argc, char** argv) {
	if (argc < 4) {
		std::fprintf(stderr, "usage: rt-vu0-gpu-bench CAPTURE_DIR VU0_MODULE GPU_MODULE [--repeat N] [--outline] [--no-livein] [--sort] [--outputs 20,22,24]\n");
		return 2;
	}
	const std::string dir = argv[1];
	int repeat = 3;
	bool outline = false, livein = true, sort_calls = false;
	std::vector<uint32_t> out_regs = {20, 22, 24};
	for (int i = 4; i < argc; ++i) {
		const std::string a = argv[i];
		if (a == "--outline") outline = true;
		else if (a == "--outputs" && i + 1 < argc) {
			out_regs.clear();
			for (const char* q = argv[++i]; *q;) {
				char* e = nullptr;
				out_regs.push_back(uint32_t(std::strtoul(q, &e, 0)) & 31u);
				q = *e ? e + 1 : e;
			}
		}
		else if (a == "--no-livein") livein = false;
		else if (a == "--sort") sort_calls = true;
		else if (a == "--repeat" && i + 1 < argc) repeat = std::max(1, std::atoi(argv[++i]));
	}
	std::string calls_s, data_s, micro_s, gpu_module;
	if (!read_file(dir + "/calls.bin", &calls_s) || !read_file(dir + "/data.bin", &data_s) ||
	    !read_file(dir + "/micro.bin", &micro_s) || !read_file(argv[3], &gpu_module)) {
		std::fprintf(stderr, "rt-vu0-gpu-bench: cannot read the capture or the GPU module\n");
		return 1;
	}
	const size_t rec = sizeof(CapHeader) + 2 * sizeof(RcVu0);
	std::vector<Call> calls;
	for (size_t o = 0; o + rec <= calls_s.size(); o += rec) {
		Call c;
		std::memcpy(&c.h, calls_s.data() + o, sizeof c.h);
		if (std::memcmp(c.h.magic, "VCA0", 4) != 0 || c.h.regs_bytes != sizeof(RcVu0) ||
		    size_t(c.h.data_id + 1) * kVu0DataBytes > data_s.size() || size_t(c.h.micro_id + 1) * kVu0DataBytes > micro_s.size()) {
			std::fprintf(stderr, "rt-vu0-gpu-bench: bad record at %zu\n", o);
			return 1;
		}
		std::memcpy(&c.before, calls_s.data() + o + sizeof c.h, sizeof(RcVu0));
		std::memcpy(&c.after, calls_s.data() + o + sizeof c.h + sizeof(RcVu0), sizeof(RcVu0));
		calls.push_back(c);
	}
	if (calls.empty()) {
		std::fprintf(stderr, "rt-vu0-gpu-bench: no calls\n");
		return 1;
	}

	void* dl = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
	const auto* tab = dl ? static_cast<const RcVu1Entry*>(dlsym(dl, "rc_vu0_table")) : nullptr;
	const auto* cnt = dl ? static_cast<const uint32_t*>(dlsym(dl, "rc_vu0_table_count")) : nullptr;
	if (!tab || !cnt) {
		std::fprintf(stderr, "rt-vu0-gpu-bench: %s is not a VU0 module\n", argv[2]);
		return 1;
	}
	// The function per (micro image, start PC), verified by its code hash.
	std::map<std::pair<uint32_t, uint32_t>, const RcVu1Entry*> entry;
	for (const Call& c : calls) {
		const auto key = std::make_pair(c.h.micro_id, c.h.start_pc);
		if (entry.count(key)) continue;
		entry[key] = nullptr;
		const auto* micro = reinterpret_cast<const uint8_t*>(micro_s.data()) + size_t(c.h.micro_id) * kVu0DataBytes;
		for (uint32_t i = 0; i < *cnt; ++i)
			if (tab[i].fn && tab[i].entry_pc == c.h.start_pc && rc_vu1_code_hash(micro, tab[i].pcs, tab[i].npcs) == tab[i].hash)
				entry[key] = &tab[i];
	}
	auto fn_of = [&](const Call& c) { return entry[std::make_pair(c.h.micro_id, c.h.start_pc)]; };
	// The same without inserting (thread-safe on the filled map).
	auto fn_of_const = [&](const Call& c) -> const RcVu1Entry* {
		auto it = entry.find(std::make_pair(c.h.micro_id, c.h.start_pc));
		return it == entry.end() ? nullptr : it->second;
	};

	// 0. How the calls are grouped.
	{
		std::map<std::pair<uint32_t, uint32_t>, uint64_t> sites;  // (pc, from)
		std::set<uint32_t> images;
		size_t image_runs = 0, vu1_between = 0, spr_moves = 0, max_lag = 0;
		for (size_t i = 0; i < calls.size(); ++i) {
			const CapHeader& h = calls[i].h;
			++sites[{h.start_pc, h.from}];
			images.insert(h.data_id);
			if (i == 0 || h.data_id != calls[i - 1].h.data_id) ++image_runs;
			if (i && h.vu1_starts != calls[i - 1].h.vu1_starts) ++vu1_between;
			if (i && h.spr_from_madr != calls[i - 1].h.spr_from_madr) ++spr_moves;
			const uint32_t lag = h.spr_from_madr >= h.vif1_madr ? h.spr_from_madr - h.vif1_madr : 0u;
			max_lag = std::max<size_t>(max_lag, lag);
		}
		std::printf("capture: calls %zu, data images %zu (runs of one image %zu, %.1f calls per run), micro images %u\n",
		            calls.size(), images.size(), image_runs, double(calls.size()) / double(image_runs),
		            calls.back().h.micro_id + 1);
		for (const auto& [k, n] : sites)
			std::printf("capture: site pc 0x%04x from 0x%08x calls %llu\n", k.first, k.second, (unsigned long long)n);
		std::printf("capture: VU1 started between two calls %zu times (%.1f calls per gap); SPR_FROM MADR moved %zu times "
		            "(%.1f calls per move); VU1 starts in the VBLANK %llu; largest SPR_FROM-VIF1 MADR distance %zu bytes\n",
		            vu1_between, double(calls.size()) / double(std::max<size_t>(vu1_between, 1)), spr_moves,
		            double(calls.size()) / double(std::max<size_t>(spr_moves, 1)),
		            (unsigned long long)(calls.back().h.vu1_starts - calls.front().h.vu1_starts), max_lag);
	}

	// 1. CPU replay against the capture.
	std::vector<RcVu0> cpu_after(calls.size());
	std::vector<uint32_t> cpu_cycles(calls.size());
	size_t missing = 0, replay_bad = 0, not_ended = 0;
	double cpu_ms = 0;
	{
		Cpu cpu;
		const uint64_t fp = rt::vu::Vu1::fp_mode_enter();
		for (int rep = 0; rep < repeat; ++rep) {
			const auto t0 = std::chrono::steady_clock::now();
			for (size_t i = 0; i < calls.size(); ++i) {
				const RcVu1Entry* e = fn_of(calls[i]);
				if (!e) {
					if (rep == 0) ++missing;
					continue;
				}
				bool end = false;
				cpu_cycles[i] = cpu.run(calls[i], calls[i].before, e->fn, micro_s, data_s, &end);
				cpu_after[i] = cpu.ee.vu0;
				if (rep == 0 && !end) ++not_ended;
			}
			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			cpu_ms = rep == 0 ? ms : std::min(cpu_ms, ms);
		}
		rt::vu::Vu1::fp_mode_leave(fp);
	}
	for (size_t i = 0; i < calls.size(); ++i)
		if (fn_of(calls[i]) && std::memcmp(&cpu_after[i], &calls[i].after, sizeof(RcVu0)) != 0) ++replay_bad;
	uint64_t cyc = 0;
	for (uint32_t c : cpu_cycles) cyc += c;
	std::printf("cpu: calls without module entry %zu, not ended %zu, replay differs from capture %zu\n", missing, not_ended,
	            replay_bad);
	std::printf("cpu: run_aot_on total %.3f ms for %zu calls (%.3f us per call, %.1f VU0 cycles per call; best of %d)\n", cpu_ms,
	            calls.size(), 1000.0 * cpu_ms / double(calls.size()), double(cyc) / double(calls.size()), repeat);

	// 1b. The same batch on worker threads (each with its own unit and kept state, contiguous
	// shares of the calls): the CPU alternative to a GPU dispatch for independent calls.
	for (unsigned nt : {2u, 3u, 4u}) {
		double best = 0;
		size_t differ = 0;
		for (int rep = 0; rep < repeat; ++rep) {
			std::vector<RcVu0> after(calls.size());
			const auto t0 = std::chrono::steady_clock::now();
			std::vector<std::thread> th;
			for (unsigned w = 0; w < nt; ++w)
				th.emplace_back([&, w]() {
					Cpu cpu;
					const uint64_t fp = rt::vu::Vu1::fp_mode_enter();
					const size_t lo = calls.size() * w / nt, hi = calls.size() * (w + 1) / nt;
					for (size_t i = lo; i < hi; ++i) {
						const RcVu1Entry* e = fn_of_const(calls[i]);
						if (!e) continue;
						bool end = false;
						cpu.run(calls[i], calls[i].before, e->fn, micro_s, data_s, &end);
						after[i] = cpu.ee.vu0;
					}
					rt::vu::Vu1::fp_mode_leave(fp);
				});
			for (std::thread& t : th) t.join();
			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			best = rep == 0 ? ms : std::min(best, ms);
			if (rep == 0)
				for (size_t i = 0; i < calls.size(); ++i)
					if (fn_of_const(calls[i]) && std::memcmp(&after[i], &cpu_after[i], sizeof(RcVu0)) != 0) ++differ;
		}
		std::printf("cpu threads %u: %.3f ms wall (thread start included), differing calls %zu (best of %d)\n", nt, best, differ,
		            repeat);
	}

	// 2. Per function (micro image, start PC): the live-in units (VF1-31 and ACC by qword, VI1-31
	// by word) and the written slots. A unit is live-in when garbage in it changes the call's
	// result: any other register, or a lane of the unit that the call writes (a lane it leaves
	// alone keeps the garbage and is not compared). "ee-visible": the garbage changes one of the
	// registers the EE reads after the call (--outputs, default VF20 VF22 VF24).
	struct FnInfo {
		size_t calls = 0;
		std::array<bool, kRegSlots> written{}, live{};
	};
	std::map<uint32_t, FnInfo> fns;  // micro_id << 16 | start_pc
	auto key_of = [](const Call& c) { return (c.h.micro_id << 16) | c.h.start_pc; };
	for (size_t i = 0; i < calls.size(); ++i) {
		FnInfo& f = fns[key_of(calls[i])];
		++f.calls;
		for (uint32_t k = 0; k < kRegSlots; ++k)
			if (std::memcmp(rt::vugpu::reg_slot(calls[i].before, k), rt::vugpu::reg_slot(cpu_after[i], k), 16) != 0) f.written[k] = true;
	}
	std::vector<uint8_t> in_slots, out_slots;
	if (livein) {
		Cpu cpu;
		const uint64_t fp = rt::vu::Vu1::fp_mode_enter();
		for (uint32_t u = 1; u < 32 + 1 + 32; ++u) {
			if (u == 33) continue;  // VI0
			const uint32_t slot = u <= 32 ? u : 33u + (u - 33u) / 4u;
			const uint32_t nw = u <= 32 ? 4u : 1u;
			auto unit = [&](RcVu0& r) { return u <= 32 ? rt::vugpu::reg_slot(r, u) : &r.vi[u - 33]; };
			std::map<uint32_t, std::array<size_t, 3>> per;  // key: calls reading, ee-visible, chained
			for (size_t i = 0; i < calls.size(); ++i) {
				const RcVu1Entry* e = fn_of(calls[i]);
				if (!e) continue;
				RcVu0 r = calls[i].before;
				uint32_t garbage[4];
				for (uint32_t l = 0; l < nw; ++l) {
					garbage[l] = unit(r)[l] ^ (0x5a5a5a5au + l * 0x01010101u);
					unit(r)[l] = garbage[l];
				}
				bool end = false;
				cpu.run(calls[i], r, e->fn, micro_s, data_s, &end);
				RcVu0 a = cpu.ee.vu0, b = cpu_after[i];
				for (uint32_t l = 0; l < nw; ++l)
					if (unit(a)[l] == garbage[l]) unit(a)[l] = unit(b)[l] = 0;
				if (std::memcmp(&a, &b, sizeof a) == 0 && end) continue;
				auto& p = per[key_of(calls[i])];
				++p[0];
				bool vis = !end;
				for (uint32_t o : out_regs)
					vis = vis || std::memcmp(rt::vugpu::reg_slot(a, o), rt::vugpu::reg_slot(b, o), 16) != 0;
				if (vis) ++p[1];
				// The value is one the previous call wrote (a register chain between calls).
				if (i) {
					RcVu0 pa = cpu_after[i - 1], pb = calls[i - 1].before, cb = calls[i].before;
					if (std::memcmp(unit(cb), unit(pa), 4u * nw) == 0 && std::memcmp(unit(pa), unit(pb), 4u * nw) != 0) ++p[2];
				}
			}
			for (const auto& [k, p] : per) {
				fns[k].live[slot] = true;
				char nb[16];
				const std::string name = u <= 32 ? slot_name(u, nb, sizeof nb) : ("VI" + std::to_string(u - 33));
				std::printf("live-in: pc 0x%04x %s: read by %zu of %zu calls, ee-visible in %zu, the previous call's write in %zu\n",
				            k & 0xffffu, name.c_str(), p[0], fns[k].calls, p[1], p[2]);
			}
		}
		rt::vu::Vu1::fp_mode_leave(fp);
	}
	{
		std::array<bool, kRegSlots> any_live{}, any_written{};
		for (const auto& [k, f] : fns) {
			std::string ws;
			for (uint32_t s = 0; s < kRegSlots; ++s) {
				char nb[16];
				if (f.written[s]) ws += std::string(" ") + slot_name(s, nb, sizeof nb);
				any_live[s] = any_live[s] || f.live[s];
				any_written[s] = any_written[s] || f.written[s];
			}
			std::printf("written: pc 0x%04x (%zu calls):%s\n", k & 0xffffu, f.calls, ws.c_str());
		}
		for (uint32_t s = 0; s < kRegSlots; ++s) {
			if (any_live[s]) in_slots.push_back(uint8_t(s));
			if (any_written[s]) out_slots.push_back(uint8_t(s));
		}
	}

	// 3. The GPU.
	std::string helper;
	if (!read_file(RT_VU_GPU_HELPER, &helper)) {
		std::fprintf(stderr, "rt-vu0-gpu-bench: cannot read %s\n", RT_VU_GPU_HELPER);
		return 1;
	}
	std::unique_ptr<rt::vugpu::Vu0Backend> be = rt::vugpu::make_metal_vu0_backend();
	if (!be) {
		std::printf("gpu: no backend on this machine\n");
		return 0;
	}
	if (outline) helper = "#define RC_GPU_OUTLINE __attribute__((noinline))\n" + helper;
	std::string err;
	const auto tc = std::chrono::steady_clock::now();
	if (!be->compile(helper, gpu_module, &err)) {
		std::fprintf(stderr, "rt-vu0-gpu-bench: %s: %s\n", be->name(), err.c_str());
		return 1;
	}
	std::printf("gpu: %s compile %.1f ms\n", be->name(),
	            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tc).count());
	const bool stores = gpu_module.find("rc_vu1_store(") != std::string::npos || gpu_module.find("rc_vu1_iwstore(") != std::string::npos;
	std::vector<uint8_t> all;
	for (uint32_t k = 0; k < kRegSlots; ++k) all.push_back(uint8_t(k));
	struct Mode {
		const char* name;
		std::vector<uint8_t> in, out;
	};
	std::vector<Mode> modes = {{"whole register files", all, all}};
	if (livein) {
		// What the runtime would move: the live-in slots and the EE-visible outputs up (an output
		// lane a call does not write keeps the value it had), the EE-visible outputs back.
		std::vector<uint8_t> up = in_slots, back;
		for (uint32_t o : out_regs) {
			if (std::find(up.begin(), up.end(), uint8_t(o)) == up.end()) up.push_back(uint8_t(o));
			back.push_back(uint8_t(o));
		}
		modes.push_back({"live-in up, ee-visible back", up, back});
	}
	// --sort: the calls ordered by function (fewer divergent threads in a SIMD group); the
	// results go back to the calls' own order.
	std::vector<size_t> order(calls.size());
	for (size_t i = 0; i < calls.size(); ++i) order[i] = i;
	if (sort_calls)
		std::stable_sort(order.begin(), order.end(), [&](size_t x, size_t y) { return key_of(calls[x]) < key_of(calls[y]); });
	for (const Mode& m : modes) {
		rt::vugpu::Vu0Batch b;
		b.in_slots = m.in;
		b.out_slots = m.out;
		b.base = calls[0].before;
		std::vector<size_t> idx;
		std::map<uint32_t, uint32_t> image_of;  // data_id -> batch image
		const auto tp = std::chrono::steady_clock::now();
		for (size_t i : order) {
			const RcVu1Entry* e = fn_of(calls[i]);
			if (!e) continue;
			rt::vugpu::Vu0Call c;
			c.entry_pc = calls[i].h.start_pc;
			c.hash = e->hash;
			auto it = image_of.find(calls[i].h.data_id);
			if (stores || it == image_of.end()) {
				c.image = uint32_t(b.images.size() / kVu0DataBytes);
				const char* p = data_s.data() + size_t(calls[i].h.data_id) * kVu0DataBytes;
				b.images.insert(b.images.end(), p, p + kVu0DataBytes);
				if (!stores) image_of[calls[i].h.data_id] = c.image;
			} else {
				c.image = it->second;
			}
			b.calls.push_back(c);
			for (uint8_t k : m.in) {
				const uint32_t* w = rt::vugpu::reg_slot(calls[i].before, k);
				b.in.insert(b.in.end(), w, w + 4);
			}
			idx.push_back(i);
		}
		const double pack_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp).count();
		rt::vugpu::Vu0Results r;
		rt::vugpu::Vu0Timing best{};
		for (int rep = 0; rep < repeat + 1; ++rep) {
			rt::vugpu::Vu0Timing t{};
			if (!be->run(b, &r, &t, &err)) {
				std::fprintf(stderr, "rt-vu0-gpu-bench: %s\n", err.c_str());
				return 1;
			}
			if (rep == 1 || (rep > 1 && t.gpu_ms < best.gpu_ms)) best = t;  // rep 0 warms up
		}
		size_t bad_ret = 0, bad_regs = 0, bad_cycles = 0, words = 0;
		std::array<size_t, kRegSlots> per_slot{};
		for (size_t k = 0; k < idx.size(); ++k) {
			const size_t i = idx[k];
			if (r.ret[k] != RC_VU1_END) ++bad_ret;
			if (m.out.size() == kRegSlots && r.cycles[k] != cpu_cycles[i]) ++bad_cycles;
			bool differ = false;
			for (size_t j = 0; j < m.out.size(); ++j) {
				const uint32_t* g = r.out.data() + (k * m.out.size() + j) * 4u;
				const uint32_t* c = rt::vugpu::reg_slot(cpu_after[i], m.out[j]);
				for (int l = 0; l < 4; ++l)
					if (g[l] != c[l]) {
						if (words < 16) {
							char nb[16];
							std::printf("gpu [%s] differs: call %zu pc 0x%04x %s lane %d cpu %08x gpu %08x\n", m.name, i,
							            calls[i].h.start_pc, slot_name(m.out[j], nb, sizeof nb), l, c[l], g[l]);
						}
						++words;
						differ = true;
						++per_slot[m.out[j]];
					}
			}
			if (differ) ++bad_regs;
		}
		std::printf("gpu [%s]: calls %zu images %zu, %zu qwords up and %zu back per call\n", m.name, idx.size(),
		            b.images.size() / kVu0DataBytes, m.in.size(), m.out.size());
		std::printf("gpu [%s]: gpu %.3f ms wall %.3f ms upload %.3f ms readback %.3f ms pack %.3f ms (best of %d)\n", m.name,
		            best.gpu_ms, best.wall_ms, best.upload_ms, best.readback_ms, pack_ms, repeat);
		std::printf("gpu [%s] vs cpu: not ended %zu, calls with differing registers %zu (words %zu), cycles differ %zu\n", m.name,
		            bad_ret, bad_regs, words, bad_cycles);
		for (uint32_t k = 0; k < kRegSlots; ++k)
			if (per_slot[k]) {
				char nb[16];
				std::printf("gpu [%s] vs cpu: %s differs in %zu words\n", m.name, slot_name(k, nb, sizeof nb), per_slot[k]);
			}
	}
	return 0;
}
