// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --native-vu1x: native_vu1x.h. The chains follow the decompiled game code
// (FUN_003426f8, FUN_00342c78, FUN_003ec500 and spr_to_mfifo_send 0x3433b8; TTT SCPS-560.02).
#include "native_vu1x.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "native_stage.h"

namespace rt::boot {

namespace {

struct Wrapped {
	uint32_t pc;
	int kind;  // 0 shadow, 1 weather
};
const Wrapped kWrapped[] = {{0x003426f8u, 0}, {0x00342c78u, 0}, {0x003ec500u, 1}};

uint32_t rd32(const uint8_t* p) {
	uint32_t v;
	std::memcpy(&v, p, 4);
	return v;
}

}  // namespace

std::vector<uint32_t> NativeVu1x::addrs() {
	std::vector<uint32_t> v{kSprToMfifo};
	for (const Wrapped& w : kWrapped) v.push_back(w.pc);
	return v;
}

bool NativeVu1x::install() {
	objects_ = std::getenv("RT_NATIVE_VU1X_NO_OBJECTS") == nullptr;
	if (!h_.set_override(kSprToMfifo, [this](RcEe* c, uint32_t depth) { return send(c, depth); })) return false;
	for (const Wrapped& w : kWrapped)
		if (!h_.set_override(w.pc, [this, w](RcEe* c, uint32_t depth) { return wrap(c, depth, w.pc, w.kind); }))
			return false;
	return true;
}

int NativeVu1x::wrap(RcEe* c, uint32_t depth, uint32_t pc, int kind) {
	++st_.calls[kind];
	const int prev = capture_;
	capture_ = kind;
	const bool ok = h_.call_translated(c, pc, depth);
	capture_ = prev;
	if (!ok) ++st_.unwinds;
	return 0;
}

// The scratchpad chain at spr_off (qwc qwords, as spr_to_mfifo_send sends it) as a flat VIF1
// stream: per tag a qword NOP NOP w2 w3 (the tag's VIF words), then its data.
bool NativeVu1x::flatten(uint32_t spr_off, uint32_t qwc, std::vector<uint8_t>* out, std::string* why) {
	uint32_t ram_size = 0, spr_size = 0;
	const uint8_t* ram = rt_mem_region(h_.mem(), RT_MEM_RAM, &ram_size);
	const uint8_t* spr = rt_mem_region(h_.mem(), RT_MEM_SPR, &spr_size);
	if (!ram || !spr) return false;
	char b[96];
	uint32_t at = spr_off & 0x3ff0u;
	const uint32_t end = at + 16 * qwc;
	out->clear();
	for (int guard = 0; at < end && guard < 4096; ++guard) {
		if (at + 16 > spr_size) return false;
		const uint8_t* t = spr + at;
		const uint32_t lo = rd32(t), addr = rd32(t + 4);
		const uint32_t n = lo & 0xffffu, id = (lo >> 28) & 7u;
		const uint8_t vq[16] = {0, 0, 0, 0, 0, 0, 0, 0, t[8], t[9], t[10], t[11], t[12], t[13], t[14], t[15]};
		out->insert(out->end(), vq, vq + 16);
		at += 16;
		const uint8_t* data = nullptr;
		bool last = false;
		switch (id) {
		case 1:  // CNT: the data follows the tag
		case 7:  // END
			if (at + 16 * n > spr_size) return false;
			data = spr + at;
			at += 16 * n;
			last = id == 7;
			break;
		case 0:  // REFE
		case 3:  // REF
		case 4:  // REFS
			if (addr & 0x80000000u) {
				if ((addr & 0x3fffu) + 16 * n > spr_size) return false;
				data = spr + (addr & 0x3fffu);
			} else {
				if ((addr & 0x1ffffffu) + 16 * n > ram_size) return false;
				data = ram + (addr & 0x1ffffffu);
			}
			last = id == 0;
			break;
		default:
			std::snprintf(b, sizeof b, "DMAtag id %u", id);
			*why = b;
			return false;
		}
		out->insert(out->end(), data, data + 16 * n);
		if (last) break;
	}
	if (at != end) {
		std::snprintf(b, sizeof b, "chain of %u qwords ends at %u", qwc, (at - (spr_off & 0x3ff0u)) / 16);
		*why = b;
		return false;
	}
	return true;
}

int NativeVu1x::send(RcEe* c, uint32_t depth) {
	if (capture_ < 0 && objects_ && (uint32_t(c->gpr[31].lo) == kObjectsRa[0] || uint32_t(c->gpr[31].lo) == kObjectsRa[1])) {
		// PI5b: a VU1 0x2b20 object's chain from FUN_003de5d0 or FUN_003def48 (native_vu1x.h).
		++st_.calls[2];
		capture_ = 2;
		const int r = send(c, depth);
		capture_ = -1;
		return r;
	}
	if (capture_ < 0) return other_send_ ? other_send_(c, depth) : 1;  // not ours: the translated function
	const int kind = capture_;
	capture_ = -1;  // (the sender may run its ring wait, which sends nothing of ours)
	const uint32_t spr_off = uint32_t(c->gpr[4].lo) & 0x3ff0u, qwc = uint32_t(c->gpr[5].lo);
	auto flat = std::make_shared<std::vector<uint8_t>>();
	std::string why;
	if (!flatten(spr_off, qwc, flat.get(), &why)) {
		++st_.refused;
		if (st_.first_refusal.empty()) st_.first_refusal = why.empty() ? "chain outside memory" : why;
		capture_ = kind;
		return 1;
	}
	static const bool check = std::getenv("RT_NATIVE_VU1X_CHECK") != nullptr;
	if (check && !stage_.threaded()) {
		// The second unit's kicks against the guest VU1's for the same stream (sent as before).
		std::vector<rt::gif::Qword> mine, real;
		std::vector<uint32_t> mk, rk;
		uint32_t starts = 0;
		RcVu0 ue{};
		const uint32_t vi7_before = h_.vu1().regs().vi[7];
		if (!stage_.run_check(*flat, &mine, &mk, &starts, &ue)) {
			++st_.refused;
			if (st_.first_refusal.empty()) st_.first_refusal = "the scan refused the stream";
			capture_ = kind;
			return 1;
		}
		h_.on_xgkick = [&](const rt::gif::Qword* q, size_t n) {
			real.insert(real.end(), q, q + n);
			rk.push_back(uint32_t(n));
		};
		const bool ok = h_.call_translated(c, kSprToMfifo, depth);
		h_.on_xgkick = nullptr;
		capture_ = kind;
		++st_.checked;
		static int logn = std::getenv("RT_NATIVE_VU1X_LOG") ? std::atoi(std::getenv("RT_NATIVE_VU1X_LOG")) : 0;
		if (logn > 0) {
			--logn;
			const RcVu0& g = h_.vu1().regs();
			std::fprintf(stderr,
			             "native_vu1x kind %d qwc %zu starts %u kicks %zu/%zu vi7 before %u after guest %u unit %u "
			             "top %u first_kick %u last_kick %u\n",
			             kind, flat->size() / 16, starts, mk.size(), rk.size(), vi7_before, g.vi[7], ue.vi[7],
			             h_.vif1().read32(rt::vif::reg::kTop), mk.empty() ? 0 : mk.front(), mk.empty() ? 0 : mk.back());
			size_t at = 0;
			for (size_t k = 0; k < mk.size() && k < 4; ++k) {
				std::fprintf(stderr, "  kick %zu qw %u tags:", k, mk[k]);
				for (size_t q = at; q < at + mk[k];) {
					const uint64_t lo = mine[q].lo, hi = mine[q].hi;
					const uint32_t nloop = lo & 0x7fff, flg = (lo >> 58) & 3, nreg = ((lo >> 60) & 15) ? (lo >> 60) & 15 : 16;
					std::fprintf(stderr, " [%016llx %016llx]", (unsigned long long)lo, (unsigned long long)hi);
					q += 1 + (flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop);
				}
				std::fprintf(stderr, "\n");
				at += mk[k];
			}
		}
		bool same = mine.size() == real.size() && mk == rk;
		for (size_t i = 0; same && i < mine.size(); ++i) same = mine[i].lo == real[i].lo && mine[i].hi == real[i].hi;
		if (!same) {
			++st_.check_bad;
			if (st_.check_bad <= 10)
				std::fprintf(stderr, "native_vu1x_check kind %d kicks %zu/%zu qwords %zu/%zu\n", kind, rk.size(), mk.size(),
				             real.size(), mine.size());
		}
		if (!ok) ++st_.unwinds;
		return 0;
	}
	uint32_t spr_size = 0;
	uint8_t* spr = rt_mem_region(h_.mem(), RT_MEM_SPR, &spr_size);
	// PI5b: FUN_003de5d0 (and FUN_003def48) build their chains once per frame from a template in the scratchpad and
	// patches only their data per object, so the qwords the marker packet takes are put back after
	// the send (the shadows and the weather build theirs anew for every send).
	uint8_t keep[64];
	const bool restore = kind == 2 && spr && spr_off + sizeof keep <= spr_size;
	if (restore) std::memcpy(keep, spr + spr_off, sizeof keep);
	const bool done = stage_.run_stream(flat, [&](uint64_t marker) {
		if (marker == 0) {
			// The reference ran the stream already: a CNT tag of no data (VIF NOPs) is sent.
			const uint32_t pk[4] = {0x10000000u, 0, 0, 0};
			std::memcpy(spr + spr_off, pk, sizeof pk);
			c->gpr[5].lo = 1;
		} else {
			// The stage's marker packet (NativeStage::send_marker): a CNT tag, [NOP NOP NOP DIRECT 2],
			// a GIF tag (A+D, NLOOP 1, EOP), the marker write.
			const uint64_t lo = 1ull | (1ull << 15) | (1ull << 60);
			const uint32_t pk[16] = {3u | 0x10000000u, 0, 0, 0, 0, 0, 0, 0x50000002u, uint32_t(lo), uint32_t(lo >> 32), 0xeu, 0,
			                         uint32_t(marker), uint32_t(marker >> 32), 0x7eu, 0};
			std::memcpy(spr + spr_off, pk, sizeof pk);
			c->gpr[5].lo = 4;
		}
		return true;
	}, &why, kind == 2);
	if (!done) {
		++st_.refused;
		if (st_.first_refusal.empty()) st_.first_refusal = why;
		capture_ = kind;
		return 1;
	}
	++st_.native[kind];
	st_.qwords += flat->size() / 16;
	capture_ = kind;
	if (restore) {
		// The translated spr_to_mfifo_send sends the marker (its fromSPR transfer moves the data when
		// it starts), then the template's qwords go back.
		if (!h_.call_translated(c, kSprToMfifo, depth)) ++st_.unwinds;
		std::memcpy(spr + spr_off, keep, sizeof keep);
		return 0;
	}
	return 1;  // the translated spr_to_mfifo_send sends what is in the scratchpad now
}

std::string NativeVu1x::report() const {
	char b[480];
	std::snprintf(b, sizeof b,
	              "native_vu1x shadow_calls %llu shadow_native %llu weather_calls %llu weather_native %llu objects_calls %llu "
	              "objects_native %llu refused %llu qwords %llu checked %llu check_bad %llu unwinds %llu%s%s\n",
	              (unsigned long long)st_.calls[0], (unsigned long long)st_.native[0], (unsigned long long)st_.calls[1],
	              (unsigned long long)st_.native[1], (unsigned long long)st_.calls[2], (unsigned long long)st_.native[2],
	              (unsigned long long)st_.refused, (unsigned long long)st_.qwords,
	              (unsigned long long)st_.checked, (unsigned long long)st_.check_bad, (unsigned long long)st_.unwinds,
	              st_.first_refusal.empty() ? "" : " first_refusal ", st_.first_refusal.c_str());
	return b;
}

}  // namespace rt::boot
