// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-vu1-gpu-bench CAPTURE_DIR VU1_MODULE GPU_MODULE [--only PC] [--repeat N] [--cpu-only] [--no-livein] [--lift FILE] [--outline] [--lift FILE]
//
// The GPU experiment's check and timing: every VU1
// start of an rt-boot --vu1-capture (one VBLANK of the game) is run
//   1. on the CPU by rt_vu's run_aot with the VU1 module (rc-vucodegen's C as a shared library),
//      which must give the captured state back exactly (the capture's own check);
//   2. on the GPU, one start per thread, by rc-vucodegen --gpu's code (GPU_MODULE) over
//      include/rc_vu1_gpu.h, compared word for word with 1 (registers, data memory, XGKICKs);
//   3. on the CPU again with the float registers (VF1-31, ACC), then the integer registers
//      (VI1-15), replaced by garbage: whether a start depends on what the previous one left.
// Prints numbers only. The inputs are game-derived and stay in the work folder.
#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "rc_vu1_aot.h"
#include "rt_vu/vu.h"
#include "vu_gpu.h"

namespace {

struct CapHeader {  // rt_host's Vu1CaptureHeader
	char magic[4];
	uint32_t start_pc, regs_bytes, data_bytes, nkicks, kick_bytes;
	uint64_t index;
	uint32_t top, itop;
};
static_assert(sizeof(CapHeader) == 40, "capture header");

struct Call {
	CapHeader h{};
	RcVu0 before{}, after{};
	std::vector<uint8_t> data_before, data_after;
	std::vector<uint32_t> kicks;  // {qwords, words...} per XGKICK
};

bool read_file(const std::string& p, std::string* out) {
	std::ifstream f(p, std::ios::binary);
	if (!f) return false;
	std::stringstream ss;
	ss << f.rdbuf();
	*out = ss.str();
	return true;
}

struct BenchHost : rt::vu::VuHost {
	uint32_t top = 0, itop = 0;
	std::vector<uint32_t> kicks;
	void xgkick(const rt::gif::Qword* q, size_t n) override {
		kicks.push_back(uint32_t(n));
		const auto* w = reinterpret_cast<const uint32_t*>(q);
		kicks.insert(kicks.end(), w, w + 4 * n);
	}
	uint32_t vif_top() override { return top; }
	uint32_t vif_itop() override { return itop; }
};

// --lift: the instrumented VU1 module calls rc_loop_hook_fn where the lifted loop is entered.
std::vector<rt::vugpu::LiftStrip>* g_strips = nullptr;
uint32_t g_call = 0;
void loop_hook(RcVu1Aot* s) {
	if (!g_strips) return;
	rt::vugpu::LiftStrip st;
	st.regs = s->ee->vu0;
	st.call = g_call;
	st.base = s->ee->vu0.vi[5] & 0xffffu;
	st.out = s->ee->vu0.vi[6] & 0xffffu;
	st.n = s->ee->vu0.vi[8] & 0xffffu;
	if (s->q_left == 0 && s->p_left == 0) g_strips->push_back(st);
}

struct CpuOut {
	RcVu0 regs{};
	std::vector<uint8_t> data;
	std::vector<uint32_t> kicks;
	double ms = 0;
	bool end = false;
};

CpuOut run_cpu(const Call& c, const RcVu0& regs, RcVu1Fn fn, const std::vector<uint8_t>& micro) {
	BenchHost host;
	host.top = c.h.top;
	host.itop = c.h.itop;
	rt::vu::Vu1 vu(host);
	vu.set_tier(rt::vu::Tier::C);
	std::memcpy(vu.micro(), micro.data(), rt::vu::kMemSize);
	std::memcpy(vu.data(), c.data_before.data(), rt::vu::kMemSize);
	vu.regs() = regs;
	vu.start(c.h.start_pc / 8u);
	const auto t0 = std::chrono::steady_clock::now();
	const rt::vu::Stop st = vu.run_aot(fn, 1u << 30);
	CpuOut o;
	o.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	o.end = st == rt::vu::Stop::Ebit;
	o.regs = vu.regs();
	o.data.assign(vu.data(), vu.data() + rt::vu::kMemSize);
	o.kicks = std::move(host.kicks);
	return o;
}

// Differing 32-bit words, and the largest difference in units in the last place among them.
struct Diff {
	size_t words = 0;
	uint32_t max_ulp = 0;
	void add(const uint32_t* a, const uint32_t* b, size_t n) {
		for (size_t i = 0; i < n; ++i) {
			if (a[i] == b[i]) continue;
			++words;
			const uint32_t d = a[i] > b[i] ? a[i] - b[i] : b[i] - a[i];
			if ((a[i] ^ b[i]) < 0x80000000u) max_ulp = std::max(max_ulp, d);  // same sign: the ULP distance
			else max_ulp = 0xffffffffu;
		}
	}
};

}  // namespace

int main(int argc, char** argv) {
	if (argc < 4) {
		std::fprintf(stderr, "usage: rt-vu1-gpu-bench CAPTURE_DIR VU1_MODULE GPU_MODULE [--only PC] [--repeat N] [--cpu-only] [--no-livein]\n");
		return 2;
	}
	const std::string dir = argv[1];
	int64_t only = -1;
	int repeat = 3;
	bool cpu_only = false, livein = true;
	std::string lift_path;
	bool outline = false;
	for (int i = 4; i < argc; ++i) {
		const std::string a = argv[i];
		if (a == "--cpu-only") cpu_only = true;
		else if (a == "--no-livein") livein = false;
		else if (a == "--lift" && i + 1 < argc) lift_path = argv[++i];
		else if (a == "--outline") outline = true;
		else if (a == "--only" && i + 1 < argc) only = std::strtol(argv[++i], nullptr, 0);
		else if (a == "--repeat" && i + 1 < argc) repeat = std::atoi(argv[++i]);
	}
	std::string micro_s, calls_s, gpu_module;
	if (!read_file(dir + "/micro.bin", &micro_s) || !read_file(dir + "/calls.bin", &calls_s) || !read_file(argv[3], &gpu_module)) {
		std::fprintf(stderr, "rt-vu1-gpu-bench: cannot read the capture or the GPU module\n");
		return 1;
	}
	const std::vector<uint8_t> micro(micro_s.begin(), micro_s.end());
	std::vector<Call> calls;
	for (size_t o = 0; o + sizeof(CapHeader) <= calls_s.size();) {
		Call c;
		std::memcpy(&c.h, calls_s.data() + o, sizeof c.h);
		o += sizeof c.h;
		if (std::memcmp(c.h.magic, "VCA1", 4) != 0 || c.h.regs_bytes != sizeof(RcVu0) || c.h.data_bytes != rt::vu::kMemSize) {
			std::fprintf(stderr, "rt-vu1-gpu-bench: bad record at %zu\n", o);
			return 1;
		}
		std::memcpy(&c.before, calls_s.data() + o, sizeof(RcVu0));
		o += sizeof(RcVu0);
		c.data_before.assign(calls_s.data() + o, calls_s.data() + o + rt::vu::kMemSize);
		o += rt::vu::kMemSize;
		std::memcpy(&c.after, calls_s.data() + o, sizeof(RcVu0));
		o += sizeof(RcVu0);
		c.data_after.assign(calls_s.data() + o, calls_s.data() + o + rt::vu::kMemSize);
		o += rt::vu::kMemSize;
		c.kicks.resize(c.h.kick_bytes / 4);
		std::memcpy(c.kicks.data(), calls_s.data() + o, c.h.kick_bytes);
		o += c.h.kick_bytes;
		if (only < 0 || c.h.start_pc == uint32_t(only)) calls.push_back(std::move(c));
	}

	void* dl = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
	const auto* tab = dl ? static_cast<const RcVu1Entry*>(dlsym(dl, "rc_vu1_table")) : nullptr;
	const auto* cnt = dl ? static_cast<const uint32_t*>(dlsym(dl, "rc_vu1_table_count")) : nullptr;
	if (!tab || !cnt) {
		std::fprintf(stderr, "rt-vu1-gpu-bench: %s is not a VU1 module\n", argv[2]);
		return 1;
	}
	std::map<uint32_t, const RcVu1Entry*> entry;
	for (uint32_t i = 0; i < *cnt; ++i)
		if (tab[i].fn && rc_vu1_code_hash(micro.data(), tab[i].pcs, tab[i].npcs) == tab[i].hash) entry[tab[i].entry_pc] = &tab[i];

	std::vector<rt::vugpu::LiftStrip> strips;
	if (!lift_path.empty()) {
		auto** hook = static_cast<void (**)(RcVu1Aot*)>(dlsym(dl, "rc_loop_hook_fn"));
		if (!hook) {
			std::fprintf(stderr, "rt-vu1-gpu-bench: --lift needs a module that exports rc_loop_hook_fn\n");
			return 1;
		}
		*hook = &loop_hook;
	}

	// 1. CPU replay against the capture.
	std::vector<CpuOut> cpu(calls.size());
	std::map<uint32_t, std::pair<uint64_t, double>> per_pc;  // calls, CPU ms
	size_t replay_bad = 0, missing = 0;
	double cpu_ms = 0;
	for (int rep = 0; rep < repeat; ++rep) {
		double total = 0;
		for (size_t i = 0; i < calls.size(); ++i) {
			auto it = entry.find(calls[i].h.start_pc);
			if (it == entry.end()) {
				if (rep == 0) ++missing;
				continue;
			}
			g_strips = (!lift_path.empty() && rep == repeat - 1) ? &strips : nullptr;
			g_call = uint32_t(i);
			cpu[i] = run_cpu(calls[i], calls[i].before, it->second->fn, micro);
			g_strips = nullptr;
			total += cpu[i].ms;
			if (rep == repeat - 1) {
				per_pc[calls[i].h.start_pc].first++;
				per_pc[calls[i].h.start_pc].second += cpu[i].ms;
			}
		}
		cpu_ms = rep == 0 ? total : std::min(cpu_ms, total);
	}
	for (size_t i = 0; i < calls.size(); ++i) {
		if (!entry.count(calls[i].h.start_pc)) continue;
		if (std::memcmp(&cpu[i].regs, &calls[i].after, sizeof(RcVu0)) != 0 || cpu[i].data != calls[i].data_after ||
		    cpu[i].kicks != calls[i].kicks)
			++replay_bad;
	}
	std::printf("capture: starts %zu without module entry %zu; cpu replay differs from capture %zu\n", calls.size(),
	            missing, replay_bad);
	std::printf("cpu: run_aot total %.3f ms (best of %d)\n", cpu_ms, repeat);
	for (const auto& [pc, v] : per_pc)
		std::printf("cpu: pc 0x%04x starts %llu ms %.3f us/start %.2f\n", pc, (unsigned long long)v.first, v.second,
		            v.first ? 1000.0 * v.second / double(v.first) : 0.0);

	// 3. Which registers carry over from the previous start.
	if (livein) {
		size_t vf_same = 0, vi_same = 0, n = 0;
		for (size_t i = 0; i < calls.size(); ++i) {
			auto it = entry.find(calls[i].h.start_pc);
			if (it == entry.end()) continue;
			++n;
			RcVu0 r = calls[i].before;
			for (int k = 1; k < 32; ++k) {
				r.vf[k].lo = 0x3f8000003f800000ull + uint64_t(k);
				r.vf[k].hi = 0x4000000040000000ull + uint64_t(k);
			}
			r.acc.lo = r.acc.hi = 0x4040000040400000ull;
			CpuOut a = run_cpu(calls[i], r, it->second->fn, micro);
			if (a.kicks == cpu[i].kicks && a.data == cpu[i].data) ++vf_same;
			r = calls[i].before;
			for (int k = 1; k < 16; ++k) r.vi[k] = 0x1234u + uint32_t(k) * 0x101u;
			CpuOut b = run_cpu(calls[i], r, it->second->fn, micro);
			if (b.kicks == cpu[i].kicks && b.data == cpu[i].data) ++vi_same;
		}
		std::printf("live-in: starts %zu; same output with VF1-31/ACC garbage %zu, with VI1-15 garbage %zu\n", n, vf_same,
		            vi_same);
	}

	if (!lift_path.empty()) {
		// 4. The lifted loop, one thread per vertex, against the CPU's output words.
		std::string helper, lift;
		if (!read_file(RT_VU_GPU_HELPER, &helper) || !read_file(lift_path, &lift)) {
			std::fprintf(stderr, "rt-vu1-gpu-bench: cannot read the helper or %s\n", lift_path.c_str());
			return 1;
		}
		std::unique_ptr<rt::vugpu::Backend> lb = rt::vugpu::make_metal_backend();
		std::string err;
		const auto tc = std::chrono::steady_clock::now();
		if (!lb || !lb->compile_lift(helper, lift, &err)) {
			std::fprintf(stderr, "rt-vu1-gpu-bench: lift: %s\n", err.c_str());
			return 1;
		}
		std::printf("lift: compile %.1f ms\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tc).count());
		std::vector<const uint8_t*> call_data;
		for (const Call& c : calls) call_data.push_back(c.data_before.data());
		std::vector<uint32_t> out;
		rt::vugpu::Timing best{};
		for (int rep = 0; rep < repeat + 1; ++rep) {
			rt::vugpu::Timing t{};
			if (!lb->run_lift(strips, call_data, &out, &t, &err)) {
				std::fprintf(stderr, "rt-vu1-gpu-bench: lift: %s\n", err.c_str());
				return 1;
			}
			if (rep == 1 || (rep > 1 && t.gpu_ms < best.gpu_ms)) best = t;
		}
		size_t verts = 0, bad = 0;
		Diff d;
		for (const rt::vugpu::LiftStrip& st : strips)
			for (uint32_t k = 0; k < st.n; ++k, ++verts) {
				const uint32_t w = (((st.out + 3u * k) * 16u) & 0x3ff0u) / 4u;
				const auto* ref = reinterpret_cast<const uint32_t*>(cpu[st.call].data.data()) + w;
				if (std::memcmp(ref, out.data() + verts * 12u, 48) != 0) {
					++bad;
					d.add(ref, out.data() + verts * 12u, 12);
				}
			}
		std::printf("lift: strips %zu vertices %zu gpu %.3f ms wall %.3f ms upload %.3f ms readback %.3f ms (best of %d)\n",
		            strips.size(), verts, best.gpu_ms, best.wall_ms, best.upload_ms, best.readback_ms, repeat);
		std::printf("lift: vertices differing from the cpu %zu (words %zu, max ulp %u)\n", bad, d.words, d.max_ulp);
	}
	if (cpu_only || !lift_path.empty()) return 0;

	// 2. The GPU.
	std::string helper;
	if (!read_file(RT_VU_GPU_HELPER, &helper)) {
		std::fprintf(stderr, "rt-vu1-gpu-bench: cannot read %s\n", RT_VU_GPU_HELPER);
		return 1;
	}
	std::unique_ptr<rt::vugpu::Backend> be = rt::vugpu::make_metal_backend();
	if (!be) {
		std::printf("gpu: no backend on this machine\n");
		return 0;
	}
	std::string err;
	const auto tc = std::chrono::steady_clock::now();
	if (outline) helper = "#define RC_GPU_OUTLINE __attribute__((noinline))\n" + helper;
	if (!be->compile(helper, gpu_module, &err)) {
		std::fprintf(stderr, "rt-vu1-gpu-bench: %s: %s\n", be->name(), err.c_str());
		return 1;
	}
	std::printf("gpu: %s compile %.1f ms\n", be->name(),
	            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tc).count());
	std::vector<rt::vugpu::Job> jobs;
	std::vector<size_t> idx;
	for (size_t i = 0; i < calls.size(); ++i) {
		auto it = entry.find(calls[i].h.start_pc);
		if (it == entry.end()) continue;
		rt::vugpu::Job j;
		j.entry_pc = calls[i].h.start_pc;
		j.hash = it->second->hash;
		j.top = calls[i].h.top;
		j.itop = calls[i].h.itop;
		j.regs = calls[i].before;
		j.data = calls[i].data_before.data();
		jobs.push_back(j);
		idx.push_back(i);
	}
	std::vector<rt::vugpu::Result> res;
	rt::vugpu::Timing best{};
	for (int rep = 0; rep < repeat + 1; ++rep) {
		rt::vugpu::Timing t{};
		if (!be->run(jobs, 4096u, &res, &t, &err)) {
			std::fprintf(stderr, "rt-vu1-gpu-bench: %s\n", err.c_str());
			return 1;
		}
		if (rep == 1 || (rep > 1 && t.gpu_ms < best.gpu_ms)) best = t;  // rep 0 warms up
	}
	std::printf("gpu: jobs %zu gpu %.3f ms wall %.3f ms upload %.3f ms readback %.3f ms (best of %d)\n", jobs.size(),
	            best.gpu_ms, best.wall_ms, best.upload_ms, best.readback_ms, repeat);
	std::map<uint32_t, std::array<size_t, 4>> cmp;  // pc: starts, regs differ, data differ, kicks differ
	Diff dregs, ddata, dkick;
	size_t bad_ret = 0, overflow = 0;
	for (size_t k = 0; k < jobs.size(); ++k) {
		const size_t i = idx[k];
		const rt::vugpu::Result& g = res[k];
		auto& c = cmp[calls[i].h.start_pc];
		++c[0];
		if (g.ret != RC_VU1_END) ++bad_ret;
		if (g.kick_overflow) ++overflow;
		RcVu0 a = cpu[i].regs, b = g.regs;
		if (std::memcmp(&a, &b, sizeof a) != 0) {
			++c[1];
			dregs.add(reinterpret_cast<const uint32_t*>(&a), reinterpret_cast<const uint32_t*>(&b), sizeof a / 4);
		}
		if (g.data != cpu[i].data) {
			++c[2];
			ddata.add(reinterpret_cast<const uint32_t*>(cpu[i].data.data()), reinterpret_cast<const uint32_t*>(g.data.data()),
			          rt::vu::kMemSize / 4);
		}
		if (g.kicks != cpu[i].kicks) {
			++c[3];
			const size_t n = std::min(g.kicks.size(), cpu[i].kicks.size());
			dkick.add(cpu[i].kicks.data(), g.kicks.data(), n);
			dkick.words += std::max(g.kicks.size(), cpu[i].kicks.size()) - n;
		}
	}
	std::printf("gpu vs cpu: not ended %zu, kick overflow %zu\n", bad_ret, overflow);
	for (const auto& [pc, c] : cmp)
		std::printf("gpu vs cpu: pc 0x%04x starts %zu regs differ %zu data differ %zu kicks differ %zu\n", pc, c[0], c[1], c[2], c[3]);
	std::printf("gpu vs cpu: differing words regs %zu (max ulp %u) data %zu (max ulp %u) kicks %zu (max ulp %u)\n",
	            dregs.words, dregs.max_ulp, ddata.words, ddata.max_ulp, dkick.words, dkick.max_ulp);
	return 0;
}
