// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --native-chars: native_chars.h. The scratchpad variables and the DMA steps follow the
// decompiled game code (FUN_00343bd0 and its helpers 0x35daa0,
// 0x3431f8, 0x3433b8; TTT SCPS-560.02).
#include "native_chars.h"
#include "view_flip.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "rt_native/chars.h"
#include "rt_native/chars_gpu.h"
#include "rt_vu/vu.h"
#if RT_BOOT_GS_HW
#include "rt_gs_hw/gs_hw.h"
#endif

namespace rt::boot {

namespace {

namespace nat = rt::native;

// The scratchpad block the game's DMA helpers keep at 0x70000000 (FUN_0035daa0 sets it up).
constexpr uint32_t kSpr = 0x70000000u;
constexpr uint32_t kSprCur = 0x00;     // u32: the buffer being walked (FUN_003431f8 swaps it with kSprNext)
constexpr uint32_t kSprNext = 0x04;    // u32: the buffer being filled by toSPR
constexpr uint32_t kSprThird = 0x08;   // u32: mode 3 only
constexpr uint32_t kSprSize = 0x0c;    // u16: bytes per buffer
constexpr uint32_t kSprMode = 0x0e;    // u8: buffers (2 here)
constexpr uint32_t kSprRingLog = 0x0f; // u8: log2 of the MFIFO ring's bytes
constexpr uint32_t kSprFree = 0x10;    // u32: qwords the game believes free in the ring
constexpr uint32_t kSprDrain = 0x14;   // u32: the draining channel's registers (GIF, 0x1000a000)
constexpr uint32_t kBufBase = 0x70000100u;  // FUN_0035daa0(2, 0): two buffers of 0x1f80 bytes
constexpr uint32_t kBufBytes = 0x1f80u;
constexpr uint32_t kOutOff = 0x1700u;  // the packet's DMAtag in a buffer (puVar1 + 0x2e0), data after it
constexpr uint32_t kRingWait = 0x0035e7b0u;  // the game's wait for ring space (FUN_0035e7b0)

constexpr uint32_t kFromSprChcr = 0x1000d000u, kFromSprMadr = 0x1000d010u, kFromSprQwc = 0x1000d020u,
                   kFromSprSadr = 0x1000d080u;

// Guest cost of the translated skin_mesh_draw, in budget units (1/8 cycle): the least-squares fit
// of --native-chars-measure's 3,167 calls up to VBLANK 3600 of the scripted path (character
// select and fight) to the record qwords streamed in (entry word 1) and the packet qwords sent
// (entry word 2): cycles = 4.53 in + 9.40 out + 171 per call (median error 2%, 95th percentile
// 8%; vertices and entries fit worse: the per-vertex VU0 work is not charged to the EE).
constexpr uint64_t kUnitsPerInQword = 36;   // 4.53 cycles
constexpr uint64_t kUnitsPerOutQword = 75;  // 9.40 cycles
constexpr uint64_t kUnitsPerCall = 1368;    // 171 cycles

uint32_t rd32(const uint8_t* p) {
	uint32_t v;
	std::memcpy(&v, p, 4);
	return v;
}
void wr32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }

uint64_t now_ns() {
	return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                    std::chrono::steady_clock::now().time_since_epoch())
	                    .count());
}

struct View {
	uint8_t* ram = nullptr;
	uint8_t* spr = nullptr;
	uint8_t* vu0d = nullptr;
	uint8_t* vu0c = nullptr;  // micro memory
	uint32_t ram_size = 0;
	bool ok() const { return ram && spr && vu0d; }
};

View view(RtMem* mem) {
	View v;
	uint32_t n = 0;
	v.ram = rt_mem_region(mem, RT_MEM_RAM, &v.ram_size);
	v.spr = rt_mem_region(mem, RT_MEM_SPR, &n);
	if (n < 0x4000u) v.spr = nullptr;
	v.vu0d = rt_mem_region(mem, RT_MEM_VU0_DATA, &n);
	if (n < 0x1000u) v.vu0d = nullptr;
	v.vu0c = rt_mem_region(mem, RT_MEM_VU0_CODE, &n);
	if (n < 0x1000u) v.vu0c = nullptr;
	return v;
}

// What render_player_pass left for the skinning programs: VU0 data memory and VF8-VF11.
void load_pass(const View& v, const RcEe* c, nat::Vu0Mem& m, nat::SkinRegs& r) {
	std::memcpy(m.w, v.vu0d, sizeof m.w);
	std::memcpy(r.vf8, &c->vu0.vf[8], 16);
	std::memcpy(r.vf9, &c->vu0.vf[9], 16);
	std::memcpy(r.vf10, &c->vu0.vf[10], 16);
	std::memcpy(r.vf11, &c->vu0.vf[11], 16);
	r.clip = c->vu0.vi[18] & 0x3ffffu;  // CLIP: the judgements of the vertices before
	r.spec_is_diffuse = nat::spec_is_diffuse_overlay(v.vu0c);
}

}  // namespace

bool NativeChars::install() {
	return h_.set_override(kSkinMeshDraw, [this](RcEe* c, uint32_t depth) {
		if (mode_ == Mode::kMeasure) return measure(c, depth);
#if RT_BOOT_GS_HW
		if (gpu_ && gpu_->native_enabled()) return call_gpu(c, depth);
#endif
		return call(c, depth);
	});
}

// FUN_003433b8: wait for fromSPR, keep the game's count of free ring qwords, send qwc qwords from
// the scratchpad at spr_addr. The ring wait calls the game's own function (it may restart the
// GIF's drain) as a callee; false when that unwound.
bool NativeChars::kick_from_spr(RcEe* c, uint32_t depth, uint32_t spr_addr, uint32_t qwc) {
	const RcHostApi* api = c->api;
	uint8_t* spr = view(h_.mem()).spr;
	if (api->mem_read(c, kFromSprChcr, 4) & 0x100u) {  // the instant DMAC finishes fromSPR at once
		++st_.errors;
		if (st_.first_error.empty()) st_.first_error = "fromSPR busy";
	}
	const uint32_t madr = uint32_t(api->mem_read(c, kFromSprMadr, 4));
	for (int guard = 0; rd32(spr + kSprFree) <= qwc; ++guard) {
		const uint32_t tadr = uint32_t(api->mem_read(c, rd32(spr + kSprDrain) + 0x30u, 4));
		const uint32_t d = tadr <= madr ? tadr + (1u << (spr[kSprRingLog] & 31u)) - madr : tadr - madr;
		wr32(spr + kSprFree, d >> 4);
		if (rd32(spr + kSprFree) > qwc) break;
		++st_.ring_waits;
		if (guard > 100000) {
			++st_.errors;
			if (st_.first_error.empty()) st_.first_error = "ring never drains";
			return false;
		}
		if (!h_.call_translated(c, kRingWait, depth)) return false;
	}
	wr32(spr + kSprFree, rd32(spr + kSprFree) - qwc);
	api->mem_write(c, kFromSprSadr, 4, spr_addr & 0x3ff0u);
	api->mem_write(c, kFromSprQwc, 4, qwc);
	api->mem_write(c, kFromSprChcr, 4, 0x101u);
	return true;
}

int NativeChars::call(RcEe* c, uint32_t depth) {
	const uint64_t t0 = now_ns();
	const View v = view(h_.mem());
	if (!v.ok()) return 1;
	const uint32_t list = uint32_t(c->gpr[4].lo), bones = uint32_t(c->gpr[5].lo);
	const nat::EeImage ee(v.ram, v.ram_size);
	static nat::Vu0Mem m;
	nat::SkinRegs r;
	load_pass(v, c, m, r);
	++st_.calls;

	// FUN_0035daa0(2, 0): two scratchpad buffers.
	wr32(v.spr + kSprCur, kBufBase);
	wr32(v.spr + kSprNext, kBufBase + kBufBytes);
	wr32(v.spr + kSprThird, 0);
	const uint16_t size = uint16_t(kBufBytes);
	std::memcpy(v.spr + kSprSize, &size, 2);
	v.spr[kSprMode] = 2;

	const uint32_t count = ee.u32(list);
	const uint32_t table = list + ee.u32(list + 4);
	nat::WalkState ws;
	nat::WalkStats ws_st;
	std::vector<nat::Qw> pk;
	uint32_t vertices = 0, entries = 0;
	uint64_t in_qwc = 0, out_qwc = 0;
	for (uint32_t e = 0; e < count; ++e) {
		const uint32_t cur = rd32(v.spr + kSprNext);  // FUN_003431f8 (mode 2): swap, walk the new current
		wr32(v.spr + kSprNext, rd32(v.spr + kSprCur));
		wr32(v.spr + kSprCur, cur);
		const uint32_t ent = table + 12 * e;
		pk.clear();
		const uint32_t before = ws_st.vertices;
		const uint64_t s0 = now_ns();
		// The ports in Tier C's FP mode (flush to zero, as the translated VU0 programs run), so the
		// skinned values round as the emulated path's.
		const uint64_t fp = fp_tier_c_ ? rt::vu::Vu1::fp_mode_enter() : 0;
		const bool walked = nat::skin_mesh_entry(ee, ent, bones, m, r, ws, pk, ws_st);
		if (fp_tier_c_) rt::vu::Vu1::fp_mode_leave(fp);
		st_.skin_ns += now_ns() - s0;
		if (!walked) {
			++st_.errors;
			if (st_.first_error.empty()) st_.first_error = ws_st.error;
			if (e == 0) return 1;  // nothing sent yet: the translated function does it
			break;
		}
		vertices += ws_st.vertices - before;
		++entries;
		const uint32_t want = ee.u32(ent + 8);
		in_qwc += ee.u32(ent + 4);
		out_qwc += want;
		const uint32_t n = uint32_t(pk.size());
		if (n != want) ++st_.qwc_mismatch;
		if (n == 0) continue;
		const uint32_t off = cur - kSpr + kOutOff;
		if (off + 16u * (n + 1u) > 0x4000u) {
			++st_.errors;
			if (st_.first_error.empty()) st_.first_error = "packet larger than its scratchpad buffer";
			break;
		}
		const uint32_t tag[4] = {n | 0x10000000u, 0, 0, 0};  // CNT, QWC = n
		std::memcpy(v.spr + off, tag, 16);
		std::memcpy(v.spr + off + 16, pk.data(), 16u * n);
		if (!kick_from_spr(c, depth, cur + kOutOff, n + 1u)) {
			++st_.unwinds;
			return 0;  // the guest unwound inside the ring wait: c->pc carries it on
		}
		++st_.chunks;
		st_.qwords += n + 1u;
	}
	std::memcpy(v.vu0d + 0xc0, reinterpret_cast<const uint8_t*>(m.w) + 0xc0, 0x1000 - 0xc0 - 0x40);  // the palette left
	st_.entries += entries;
	st_.vertices += vertices;
	c->budget -= int64_t(kUnitsPerInQword * in_qwc + kUnitsPerOutQword * out_qwc + kUnitsPerCall);
	c->pc = uint32_t(c->gpr[31].lo);  // jr $ra
	st_.ns += now_ns() - t0;
	return 0;
}

// --gs metal: the list's marker stream instead of its packets, and a batch for the GS thread.
int NativeChars::call_gpu(RcEe* c, uint32_t depth) {
#if RT_BOOT_GS_HW
	const uint64_t t0 = now_ns();
	const View v = view(h_.mem());
	if (!v.ok()) return 1;
	const uint32_t list = uint32_t(c->gpr[4].lo), bones = uint32_t(c->gpr[5].lo);
	const nat::EeImage ee(v.ram, v.ram_size);

	// The static form, read again when the list's key changes (a character load).
	std::shared_ptr<const nat::GpuList>& slot = lists_[list];
	const uint64_t key = nat::gpu_list_key(ee, list);
	if (!slot || slot->key != key) {
		auto g = std::make_shared<nat::GpuList>();
		++st_.gpu_builds;
		if (!nat::build_gpu_list(ee, list, g.get())) {
			++st_.gpu_fallbacks;
			if (st_.first_error.empty()) st_.first_error = "gpu list: " + g->stats.error;
			slot.reset();
			lists_.erase(list);
			return call(c, depth);  // the packets, as without --gs metal
		}
		slot = std::move(g);
	}
	const std::shared_ptr<const nat::GpuList> g = slot;
	static nat::Vu0Mem m;
	nat::SkinRegs r;
	load_pass(v, c, m, r);
	++st_.calls;
	++st_.gpu_calls;

	auto b = std::make_unique<rt::gs::NativeBatch>();
	b->seq = ++seq_;
	b->list = g;
	{
		const nat::GpuPass pass = nat::gpu_pass_from(m, r);
		b->pass.resize(sizeof pass / sizeof(float));
		std::memcpy(b->pass.data(), &pass, sizeof pass);
	}
	const uint32_t nbones = g->max_bone + 1;
	b->bones.resize(size_t(nbones) * 48);
	for (uint32_t i = 0; i < nbones; ++i) {
		for (uint32_t q = 0; q < 12; ++q) {
			const nat::Qw w = ee.qw(bones + 0xc0u * i + 16u * q);
			std::memcpy(&b->bones[(size_t(i) * 12 + q) * 4], w.w, 16);
		}
	}
	st_.gpu_bone_bytes += b->bones.size() * 4;
	if (gpu_cpu_skin_) {
		// The check of the GS-thread half: the vertices skinned here (Tier C FP mode), three per
		// triangle, a triangle dropped when its last vertex has ADC.
		std::vector<nat::Qw> pk;
		nat::WalkStats ws;
		const uint64_t s0 = now_ns();
		const uint64_t fp = fp_tier_c_ ? rt::vu::Vu1::fp_mode_enter() : 0;
		nat::skin_mesh_list(ee, list, bones, m, r, pk, ws);
		if (fp_tier_c_) rt::vu::Vu1::fp_mode_leave(fp);
		st_.skin_ns += now_ns() - s0;
		if (pk.size() != g->packet_qwords) {
			++st_.errors;
			if (st_.first_error.empty()) st_.first_error = "cpu skin: packet size";
			return call(c, depth);
		}
		b->cpu.resize(g->tris.size() * 3);
		for (size_t t = 0; t < g->tris.size(); ++t) {
			const nat::GpuTri& tri = g->tris[t];
			const uint32_t first = g->strips[tri.strip].first, base = g->packet_first[tri.strip];
			const bool drop = (pk[base + 3 * (tri.v[2] - first) + 2].w[3] >> 15) & 1u;
			for (uint32_t k = 0; k < 3; ++k) {
				const uint32_t q = base + 3 * (tri.v[k] - first);
				rt::gs::NativeCpuVertex& o = b->cpu[3 * t + k];
				std::memcpy(&o.s, &pk[q].w[0], 4);
				std::memcpy(&o.t, &pk[q].w[1], 4);
				std::memcpy(&o.q, &pk[q].w[2], 4);
				o.rgba = (pk[q + 1].w[0] & 0xffu) | (pk[q + 1].w[1] & 0xffu) << 8 | (pk[q + 1].w[2] & 0xffu) << 16 |
				         (pk[q + 1].w[3] & 0xffu) << 24;
				o.x = float(pk[q + 2].w[0] & 0xffffu);
				o.y = float(pk[q + 2].w[1] & 0xffffu);
				o.z = (pk[q + 2].w[2] >> 4) & 0xffffffu;
				o.drop = drop ? 1u : 0u;
			}
		}
	} else {
		// The palette the walk would have left in VU0 data memory (skin_mesh_draw's bone lists).
		for (uint32_t k = 0; k < 20; ++k) {
			if (g->slot_bone[k] < 0) continue;
			const uint32_t id = uint32_t(g->slot_bone[k]);
			uint32_t* pal = m.qu(12 + 12 * k);
			for (uint32_t q = 0; q < 11; ++q) {
				const uint32_t src = q < 4 ? q + 4 : q < 8 ? q - 4 : q;
				std::memcpy(pal + 4 * q, &b->bones[(size_t(id) * 12 + src) * 4], 16);
			}
		}
	}
	if (flip_ && !gpu_cpu_skin_) {
		// --view-flip: qwords 4-7 of every bone (its local-to-screen matrix; 0-3 are its
		// local-to-world) in the batch's copy; guest memory keeps the game's. Bone 0's world
		// position feeds the pivot.
		for (uint32_t i = 0; i < nbones; ++i) flip_->apply(&b->bones[size_t(i) * 48 + 16], i == 0);
	}
	gpu_->native_push(std::move(b));

	// FUN_0035daa0(2, 0): two scratchpad buffers, swapped per chunk as per entry.
	wr32(v.spr + kSprCur, kBufBase);
	wr32(v.spr + kSprNext, kBufBase + kBufBytes);
	wr32(v.spr + kSprThird, 0);
	const uint16_t size = uint16_t(kBufBytes);
	std::memcpy(v.spr + kSprSize, &size, 2);
	v.spr[kSprMode] = 2;
	// The marker stream in GIF packets of at most 120 A+D qwords, each behind a CNT DMAtag.
	constexpr uint32_t kChunk = 120;
	const uint32_t seq = seq_;
	for (size_t done = 0; done < g->ad.size();) {
		const uint32_t n = uint32_t(std::min<size_t>(kChunk, g->ad.size() - done));
		const uint32_t cur = rd32(v.spr + kSprNext);
		wr32(v.spr + kSprNext, rd32(v.spr + kSprCur));
		wr32(v.spr + kSprCur, cur);
		const uint32_t off = cur - kSpr + kOutOff;
		const uint32_t dma[4] = {(n + 1) | 0x10000000u, 0, 0, 0};  // CNT, QWC = GIF tag + n
		const uint64_t lo = uint64_t(n) | (1ull << 15) | (1ull << 60);  // NLOOP n, EOP, PACKED, NREG 1
		const uint32_t gif[4] = {uint32_t(lo), uint32_t(lo >> 32), 0xeu, 0};  // REGS A+D
		std::memcpy(v.spr + off, dma, 16);
		std::memcpy(v.spr + off + 16, gif, 16);
		for (uint32_t i = 0; i < n; ++i) {
			nat::Qw q = g->ad[done + i];
			if (q.w[2] == nat::kMarkerReg) {
				uint32_t s0 = 0, run = 0;
				nat::marker_parse(uint64_t(q.w[0]) | uint64_t(q.w[1]) << 32, &s0, &run);
				const uint64_t mv = nat::marker_value(seq, run);
				q.w[0] = uint32_t(mv);
				q.w[1] = uint32_t(mv >> 32);
				++st_.gpu_markers;
			}
			std::memcpy(v.spr + off + 32 + 16 * i, q.w, 16);
		}
		if (!kick_from_spr(c, depth, cur + kOutOff, n + 2u)) {
			++st_.unwinds;
			return 0;
		}
		++st_.chunks;
		st_.qwords += n + 2u;
		st_.gpu_qwords += n + 2u;
		done += n;
	}
	st_.gpu_runs += g->runs.size();
	std::memcpy(v.vu0d + 0xc0, reinterpret_cast<const uint8_t*>(m.w) + 0xc0, 0x1000 - 0xc0 - 0x40);  // the palette left
	st_.entries += g->entries;
	st_.vertices += g->verts.size();
	c->budget -= int64_t(kUnitsPerInQword * g->in_qwc + kUnitsPerOutQword * g->out_qwc + kUnitsPerCall);
	c->pc = uint32_t(c->gpr[31].lo);  // jr $ra
	st_.ns += now_ns() - t0;
	return 0;
#else
	return call(c, depth);
#endif
}

int NativeChars::measure(RcEe* c, uint32_t depth) {
	const View v = view(h_.mem());
	if (!v.ok()) return 1;
	const uint32_t list = uint32_t(c->gpr[4].lo), bones = uint32_t(c->gpr[5].lo);
	const nat::EeImage ee(v.ram, v.ram_size);
	static nat::Vu0Mem m;
	nat::SkinRegs r;
	load_pass(v, c, m, r);
	nat::WalkStats ws_st;
	std::vector<nat::Qw> pk;
	nat::skin_mesh_list(ee, list, bones, m, r, pk, ws_st);  // the counts only
	uint64_t in_qwc = 0, out_qwc = 0;
	for (uint32_t e = 0, n = ee.u32(list), t = list + ee.u32(list + 4); e < n; ++e) {
		in_qwc += ee.u32(t + 12 * e + 4);
		out_qwc += ee.u32(t + 12 * e + 8);
	}
	const uint64_t c0 = h_.clock_cycles(), t0 = now_ns();
	const bool returned = h_.call_translated(c, kSkinMeshDraw, depth);
	const uint64_t t1 = now_ns(), c1 = h_.clock_cycles();
	if (!returned) {
		++st_.unwinds;
		return 0;
	}
	++st_.measured_calls;
	st_.measured_cycles += c1 - c0;
	st_.measured_ns += t1 - t0;
	st_.measured_vertices += ws_st.vertices;
	st_.measured_entries += ws_st.entries;
	// One line per call for the fit (vertices, entries, guest cycles, wall ns).
	if (std::getenv("RT_NATIVE_CHARS_LOG"))
		std::fprintf(stderr, "native_chars_call %u %u %llu %llu %llu %llu %u\n", ws_st.vertices, ws_st.entries,
		             (unsigned long long)(c1 - c0), (unsigned long long)(t1 - t0), (unsigned long long)in_qwc,
		             (unsigned long long)out_qwc, ws_st.strips);
	return 0;
}

std::string NativeChars::report() const {
	char b[640];
	std::snprintf(b, sizeof b,
	              "native_chars mode %s bound %d calls %llu entries %llu chunks %llu qwords %llu vertices %llu "
	              "qwc_mismatch %llu ring_waits %llu unwinds %llu errors %llu cpu_ms %.1f skin_ms %.1f fp %s%s%s\n"
	              "native_chars measured calls %llu vertices %llu entries %llu guest_cycles %llu cpu_ms %.1f\n",
	              mode_ == Mode::kMeasure ? "measure" : "native", h_.override_bound(kSkinMeshDraw) ? 1 : 0,
	              (unsigned long long)st_.calls, (unsigned long long)st_.entries, (unsigned long long)st_.chunks,
	              (unsigned long long)st_.qwords, (unsigned long long)st_.vertices,
	              (unsigned long long)st_.qwc_mismatch, (unsigned long long)st_.ring_waits,
	              (unsigned long long)st_.unwinds, (unsigned long long)st_.errors, double(st_.ns) * 1e-6,
	              double(st_.skin_ns) * 1e-6, fp_tier_c_ ? "tier_c" : "ieee",
	              st_.first_error.empty() ? "" : " first_error ", st_.first_error.c_str(),
	              (unsigned long long)st_.measured_calls, (unsigned long long)st_.measured_vertices,
	              (unsigned long long)st_.measured_entries, (unsigned long long)st_.measured_cycles,
	              double(st_.measured_ns) * 1e-6);
	std::string out = b;
	if (st_.gpu_calls || st_.gpu_fallbacks) {
		char g[400];
		std::snprintf(g, sizeof g,
		              "native_chars gpu calls %llu lists_built %llu fallbacks %llu markers %llu runs %llu qwords %llu "
		              "bone_bytes %llu skin %s\n",
		              (unsigned long long)st_.gpu_calls, (unsigned long long)st_.gpu_builds,
		              (unsigned long long)st_.gpu_fallbacks, (unsigned long long)st_.gpu_markers,
		              (unsigned long long)st_.gpu_runs, (unsigned long long)st_.gpu_qwords,
		              (unsigned long long)st_.gpu_bone_bytes, gpu_cpu_skin_ ? "cpu" : "gpu");
		out += g;
	}
	return out;
}

}  // namespace rt::boot
