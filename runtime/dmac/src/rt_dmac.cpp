// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_dmac: the EE DMA controller (rt_dmac.h).
// Written from the register and tag descriptions as public sources give them (the EE User's
// Manual as summarised in ARMSX2's pcsx2/Dmac.h and pcsx2/Hw.cpp; the comments cite file:line
// where a rule was checked). No code is taken from them.

#include "rt_snap.hpp"
#include "rt_dmac.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <new>

namespace {

constexpr uint32_t kChBase[RT_DMAC_NCH] = {
	RT_DMAC_CH_VIF0, RT_DMAC_CH_VIF1, RT_DMAC_CH_GIF, RT_DMAC_CH_FROM_IPU, RT_DMAC_CH_TO_IPU,
	RT_DMAC_CH_SIF0, RT_DMAC_CH_SIF1, RT_DMAC_CH_SIF2, RT_DMAC_CH_FROM_SPR, RT_DMAC_CH_TO_SPR,
};
constexpr uint32_t kChWindow = 0x100u;
constexpr uint32_t kSprMask = 0x3FF0u;
constexpr int kMaxRings = 8;

enum class Phase : uint8_t { Idle, Tag, TagOut, Data };

struct Chan {
	uint32_t chcr = 0, madr = 0, qwc = 0, tadr = 0, asr0 = 0, asr1 = 0, sadr = 0;
	std::array<uint32_t, kChWindow / 16> other{}; // offsets without a register: latched
	Phase phase = Phase::Idle;
	bool end_after = false;    // end the channel when the current data is done
	bool in_ring = false;      // the current data lies in the latched MFIFO ring
	bool refs = false;         // the current tag is refs (stall control applies)
	uint32_t tag_id = 0;       // the current tag's ID (post-data action, stall source)
	uint32_t ilv = 0;          // interleave: quadwords moved in the current block
	int ring = -1;             // MFIFO drain: the ring latched at the kick
	uint8_t tag_qw[16]{};      // TTE: the tag waiting for the device
	uint32_t wait = RT_DMAC_IDLE;
	bool sis_raised = false, meis_raised = false;
	uint32_t tags_this_run = 0;
	RtDmacDevice dev{};
	bool has_dev = false;
};

struct Ring {
	uint32_t base = 0, rmsk = 0, write = 0;
	uint32_t stamp = 0;
	bool used = false;
};

uint32_t mode_of(uint32_t chcr) { return (chcr & RT_DMAC_CHCR_MOD_MASK) >> RT_DMAC_CHCR_MOD_SHIFT; }

uint64_t load64(const uint8_t *p) {
	uint64_t v;
	std::memcpy(&v, p, 8);
	return v;
}

} // namespace

struct RtDmac {
	RtMem *mem;
	std::array<Chan, RT_DMAC_NCH> ch{};
	uint32_t ctrl = 0, stat = 0, pcr = 0, sqwc = 0, rbsr = 0, rbor = 0, stadr = 0;
	uint32_t enabler = RT_DMAC_ENABLE_RESET, enablew = RT_DMAC_ENABLE_RESET;
	std::array<Ring, kMaxRings> rings{};
	uint32_t ring_clock = 0;
	RtDmacHooks hooks{};
	int irq_level = 0;
	bool in_run = false, again = false;
	RtDmacStats stats{};

	explicit RtDmac(RtMem *m) : mem(m) {}

	void reset() {
		for (Chan &c : ch) {
			RtDmacDevice dev = c.dev;
			bool has = c.has_dev;
			c = Chan{};
			c.dev = dev;
			c.has_dev = has;
		}
		ctrl = stat = pcr = sqwc = rbsr = rbor = stadr = 0;
		enabler = enablew = RT_DMAC_ENABLE_RESET;
		rings = {};
		ring_clock = 0;
		irq_level = 0;
		stats = {};
	}

	// ---- channel roles ---------------------------------------------------------------------
	bool from_mem(int n) const {
		switch (n) {
		case RT_DMAC_VIF0: case RT_DMAC_GIF: case RT_DMAC_TO_IPU: case RT_DMAC_SIF1: case RT_DMAC_TO_SPR:
			return true;
		case RT_DMAC_VIF1: case RT_DMAC_SIF2:
			return (ch[n].chcr & RT_DMAC_CHCR_DIR) != 0;
		default:
			return false;
		}
	}
	static bool has_stack(int n) { return n == RT_DMAC_VIF0 || n == RT_DMAC_VIF1 || n == RT_DMAC_GIF; }
	int mfd_channel() const {
		switch ((ctrl >> RT_DMAC_CTRL_MFD_SHIFT) & 3u) {
		case 2: return RT_DMAC_VIF1;
		case 3: return RT_DMAC_GIF;
		default: return -1;
		}
	}
	int sts_channel() const {
		static constexpr int map[4] = {-1, RT_DMAC_SIF0, RT_DMAC_FROM_SPR, RT_DMAC_FROM_IPU};
		return map[(ctrl >> RT_DMAC_CTRL_STS_SHIFT) & 3u];
	}
	int std_channel() const {
		static constexpr int map[4] = {-1, RT_DMAC_VIF1, RT_DMAC_GIF, RT_DMAC_SIF1};
		return map[(ctrl >> RT_DMAC_CTRL_STD_SHIFT) & 3u];
	}
	bool enabled(int n) const {
		if (!(ctrl & RT_DMAC_CTRL_DMAE) || (enabler & RT_DMAC_ENABLE_CPND)) return false;
		if ((pcr & 0x80000000u) && !(pcr & (1u << (16 + n)))) return false;
		return true;
	}

	// ---- interrupts --------------------------------------------------------------------------
	void update_irq() {
		const int level = (((stat & 0xFFFFu) & (stat >> 16)) != 0 || (stat & RT_DMAC_STAT_BEIS)) ? 1 : 0;
		if (level != irq_level) {
			irq_level = level;
			if (hooks.irq) hooks.irq(hooks.user, level);
		}
	}
	void raise(uint32_t bits) {
		stat |= bits;
		update_irq();
	}

	// ---- MFIFO rings -------------------------------------------------------------------------
	uint32_t ring_size(const Ring &r) const { return r.rmsk + 16u; }
	uint32_t ring_wrap(const Ring &r, uint32_t a) const { return r.base + (a & r.rmsk); }
	Ring &ring_for(uint32_t base, uint32_t rmsk, uint32_t initial_write, int *index) {
		int victim = 0;
		for (int i = 0; i < kMaxRings; ++i) {
			Ring &r = rings[static_cast<size_t>(i)];
			if (r.used && r.base == base && r.rmsk == rmsk) {
				*index = i;
				return r;
			}
		}
		// A new ring: take a free slot, else the least recently used one no drain holds.
		uint32_t oldest = UINT32_MAX;
		for (int i = 0; i < kMaxRings; ++i) {
			const Ring &r = rings[static_cast<size_t>(i)];
			bool held = false;
			for (const Chan &c : ch) held = held || c.ring == i;
			if (!r.used) { victim = i; break; }
			if (!held && r.stamp < oldest) { oldest = r.stamp; victim = i; }
		}
		Ring &r = rings[static_cast<size_t>(victim)];
		r = Ring{base, rmsk, 0, ++ring_clock, true};
		r.write = ring_wrap(r, initial_write);
		*index = victim;
		return r;
	}
	// Quadwords a drain may read at a (in the ring) before it meets the write pointer.
	uint32_t ring_avail(const Ring &r, uint32_t a) const {
		const uint32_t size = ring_size(r);
		const uint32_t w = (r.write - r.base) % size, p = (a - r.base) % size;
		return ((w + size - p) % size) / 16u;
	}
	// Quadwords from a to the ring's end.
	uint32_t ring_to_end(const Ring &r, uint32_t a) const { return (ring_size(r) - ((a - r.base) % ring_size(r))) / 16u; }
	// fromSPR writes into the current ring when MFIFO is on and MADR lies inside it.
	bool spr_in_ring() const {
		const uint32_t mfd = (ctrl >> RT_DMAC_CTRL_MFD_SHIFT) & 3u;
		const Chan &c = ch[RT_DMAC_FROM_SPR];
		return (mfd == 2 || mfd == 3) && rbsr != 0 && c.madr >= rbor && c.madr - rbor < rbsr + 16u;
	}

	// ---- channel control ---------------------------------------------------------------------
	void end_channel(int n) {
		Chan &c = ch[n];
		c.chcr &= ~RT_DMAC_CHCR_STR;
		c.phase = Phase::Idle;
		c.ring = -1;
		c.wait = RT_DMAC_IDLE;
		stat |= 1u << n;
		if (hooks.channel_end) hooks.channel_end(hooks.user, n);
		update_irq();
	}
	void bus_error(int n) {
		Chan &c = ch[n];
		c.chcr &= ~RT_DMAC_CHCR_STR;
		c.phase = Phase::Idle;
		c.ring = -1;
		c.wait = RT_DMAC_IDLE;
		++stats.bus_errors;
		raise(RT_DMAC_STAT_BEIS);
	}
	void kick(int n) {
		Chan &c = ch[n];
		const uint32_t mode = mode_of(c.chcr);
		c.ilv = 0;
		c.ring = -1;
		c.refs = false;
		c.in_ring = false;
		c.sis_raised = c.meis_raised = false;
		c.wait = RT_DMAC_READY;
		if (mode == RT_DMAC_MODE_CHAIN) {
			if (from_mem(n) && n == mfd_channel() && rbsr != 0) {
				int idx;
				ring_for(rbor, rbsr, c.tadr, &idx);
				c.ring = idx;
				const Ring &r = rings[static_cast<size_t>(idx)];
				c.tadr = ring_wrap(r, c.tadr);
			}
			if (c.qwc > 0) {
				// Started with data left (a resume after an IRQ/TIE stop or a suspend): move
				// it, then follow CHCR.TAG's ID [I].
				c.tag_id = (c.chcr >> 28) & 7u;
				c.end_after = from_mem(n) ? (c.tag_id == RT_DMAC_TAG_REFE || c.tag_id == RT_DMAC_TAG_END)
				                          : (c.tag_id == RT_DMAC_DTAG_END);
				if ((c.chcr & 0x80000000u) && (c.chcr & RT_DMAC_CHCR_TIE)) c.end_after = true;
				c.in_ring = c.ring >= 0 && c.tag_id != RT_DMAC_TAG_REFE && c.tag_id != RT_DMAC_TAG_REF &&
				            c.tag_id != RT_DMAC_TAG_REFS;
				c.refs = c.tag_id == RT_DMAC_TAG_REFS;
				c.phase = Phase::Data;
			} else {
				c.phase = Phase::Tag;
			}
		} else {
			c.tag_id = 0;
			c.end_after = true;
			c.phase = Phase::Data;
		}
	}

	bool wait(int n, uint32_t why) {
		ch[n].wait = why;
		return false;
	}

	// After the current data: the post-data step of the tag, then the next tag or the end.
	void finish_data(int n) {
		Chan &c = ch[n];
		if (mode_of(c.chcr) == RT_DMAC_MODE_CHAIN) {
			if (from_mem(n) && c.tag_id == RT_DMAC_TAG_CNT) c.tadr = c.madr; // next tag follows the data
			if (!c.end_after) {
				c.phase = Phase::Tag;
				return;
			}
		}
		end_channel(n);
	}

	// ---- tags ----------------------------------------------------------------------------------
	bool read_source_tag(int n) {
		Chan &c = ch[n];
		const Ring *r = c.ring >= 0 ? &rings[static_cast<size_t>(c.ring)] : nullptr;
		if (r && ring_avail(*r, c.tadr) == 0) {
			if (!c.meis_raised) {
				c.meis_raised = true;
				++stats.mfifo_empty;
				raise(RT_DMAC_STAT_MEIS);
			}
			return wait(n, RT_DMAC_WAIT_MFIFO);
		}
		if (++c.tags_this_run > RT_DMAC_TAG_BUDGET) return wait(n, RT_DMAC_WAIT_RUNAWAY);
		uint32_t contig;
		const uint8_t *p = rt_mem_dma_span(mem, c.tadr, &contig);
		if (!p || contig < 16) {
			bus_error(n);
			return true;
		}
		std::memcpy(c.tag_qw, p, 16);
		const uint64_t tag = load64(p);
		++stats.tags[n];
		const uint32_t qwc = static_cast<uint32_t>(tag & 0xFFFFu);
		const uint32_t id = static_cast<uint32_t>(tag >> 28) & 7u;
		const bool irq = (tag >> 31) & 1u;
		const uint32_t addr = static_cast<uint32_t>(tag >> 32) & ~15u; // bit 31 = SPR
		c.chcr = (c.chcr & 0xFFFFu) | (static_cast<uint32_t>(tag) & 0xFFFF0000u);
		c.qwc = qwc;
		c.tag_id = id;
		c.end_after = false;
		c.in_ring = false;
		c.refs = false;
		uint32_t asp = (c.chcr & RT_DMAC_CHCR_ASP_MASK) >> RT_DMAC_CHCR_ASP_SHIFT;
		switch (id) {
		case RT_DMAC_TAG_REFE:
			c.madr = addr;
			c.tadr += 16;
			c.end_after = true;
			break;
		case RT_DMAC_TAG_CNT:
			c.madr = c.tadr + 16;
			c.in_ring = true;
			break;
		case RT_DMAC_TAG_NEXT:
			c.madr = c.tadr + 16;
			c.tadr = addr;
			c.in_ring = true;
			break;
		case RT_DMAC_TAG_REF:
		case RT_DMAC_TAG_REFS:
			c.madr = addr;
			c.tadr += 16;
			c.refs = id == RT_DMAC_TAG_REFS;
			break;
		case RT_DMAC_TAG_CALL:
			c.madr = c.tadr + 16;
			c.in_ring = true;
			if (!has_stack(n) || asp >= 2) {
				c.end_after = true; // no stack on this channel, or the stack is full: end
			} else {
				(asp == 0 ? c.asr0 : c.asr1) = c.madr + qwc * 16u;
				++asp;
				c.tadr = addr;
			}
			break;
		case RT_DMAC_TAG_RET:
			c.madr = c.tadr + 16;
			c.in_ring = true;
			if (!has_stack(n) || asp == 0) {
				c.end_after = true; // an empty stack ends the chain; TADR stays
			} else {
				--asp;
				c.tadr = asp == 1 ? c.asr1 : c.asr0;
			}
			break;
		case RT_DMAC_TAG_END:
		default:
			c.madr = c.tadr + 16;
			c.in_ring = true;
			c.end_after = true; // TADR stays at the end tag
			break;
		}
		c.chcr = (c.chcr & ~RT_DMAC_CHCR_ASP_MASK) | (asp << RT_DMAC_CHCR_ASP_SHIFT);
		if (irq && (c.chcr & RT_DMAC_CHCR_TIE)) c.end_after = true;
		if (r) {
			if (c.in_ring) c.madr = ring_wrap(*r, c.madr);
			c.tadr = ring_wrap(*r, c.tadr);
		}
		if ((c.chcr & RT_DMAC_CHCR_TTE) && n == RT_DMAC_TO_SPR) {
			// toSPR with TTE writes the tag quadword into the scratchpad at SADR, before its data
			// [V pcsx2/SPR.cpp:451-456, 348-358] (review probe R4).
			uint32_t sprsize;
			uint8_t *spr = rt_mem_region(mem, RT_MEM_SPR, &sprsize);
			std::memcpy(spr + (c.sadr & kSprMask), c.tag_qw, 16);
			c.sadr = (c.sadr + 16u) & kSprMask;
		}
		const bool tte = (c.chcr & RT_DMAC_CHCR_TTE) && n != RT_DMAC_TO_SPR;
		// VIF channels see the tag with its low 64 bits zeroed (the DMAtag proper); only the upper
		// 64 bits (two VIFcodes) are meant for the VIF [V pcsx2/Vif1_MFIFO.cpp:197-202].
		if (tte && (n == RT_DMAC_VIF0 || n == RT_DMAC_VIF1)) std::memset(c.tag_qw, 0, 8);
		c.phase = tte ? Phase::TagOut : Phase::Data;
		return true;
	}

	bool read_dest_tag(int n) {
		Chan &c = ch[n];
		if (++c.tags_this_run > RT_DMAC_TAG_BUDGET) return wait(n, RT_DMAC_WAIT_RUNAWAY);
		uint8_t q[16];
		if (n == RT_DMAC_FROM_SPR) {
			uint32_t size;
			const uint8_t *spr = rt_mem_region(mem, RT_MEM_SPR, &size);
			std::memcpy(q, spr + (c.sadr & kSprMask), 16);
			c.sadr = (c.sadr + 16u) & kSprMask;
		} else {
			if (!c.has_dev || !c.dev.produce || c.dev.produce(c.dev.user, n, q, 1) != 1)
				return wait(n, RT_DMAC_WAIT_DEVICE);
		}
		const uint64_t tag = load64(q);
		++stats.tags[n];
		const uint32_t id = static_cast<uint32_t>(tag >> 28) & 7u;
		c.chcr = (c.chcr & 0xFFFFu) | (static_cast<uint32_t>(tag) & 0xFFFF0000u);
		c.qwc = static_cast<uint32_t>(tag & 0xFFFFu);
		c.madr = static_cast<uint32_t>(tag >> 32) & ~15u;
		c.tag_id = id;
		c.in_ring = false;
		c.refs = false;
		c.end_after = !(id == RT_DMAC_DTAG_CNT || id == RT_DMAC_DTAG_CNTS); // end, or unknown: end
		if (((tag >> 31) & 1u) && (c.chcr & RT_DMAC_CHCR_TIE)) c.end_after = true;
		c.phase = Phase::Data;
		return true;
	}

	bool push_tag(int n) {
		Chan &c = ch[n];
		if (!c.has_dev || !c.dev.accept || c.dev.accept(c.dev.user, n, c.tag_qw, 1, RT_DMAC_XFER_TAG) != 1)
			return wait(n, RT_DMAC_WAIT_DEVICE);
		c.phase = Phase::Data;
		return true;
	}

	// ---- data ----------------------------------------------------------------------------------
	bool move_data(int n) {
		Chan &c = ch[n];
		if (c.qwc == 0) {
			finish_data(n);
			return true;
		}
		const uint32_t mode = mode_of(c.chcr);
		const bool interleave = mode == RT_DMAC_MODE_INTERLEAVE && (n == RT_DMAC_FROM_SPR || n == RT_DMAC_TO_SPR);
		const bool src = from_mem(n);
		uint32_t want = c.qwc;
		if (interleave) {
			const uint32_t tqwc = (sqwc >> 16) & 0xFFu;
			if (tqwc) want = std::min(want, tqwc - c.ilv);
		}
		// Stall control: the drain stops at D_STADR (normal mode and refs tags).
		if (src && n == std_channel() && (mode == RT_DMAC_MODE_NORMAL || c.refs)) {
			const uint32_t limit = stadr & ~15u;
			if (c.madr >= limit) {
				if (!c.sis_raised) {
					c.sis_raised = true;
					++stats.stalls;
					raise(RT_DMAC_STAT_SIS);
				}
				return wait(n, RT_DMAC_WAIT_STALL);
			}
			want = std::min(want, (limit - c.madr) / 16u);
		}
		// MFIFO drain: never past the fromSPR write pointer; split at the ring's end.
		const Ring *dr = (src && c.ring >= 0 && c.in_ring) ? &rings[static_cast<size_t>(c.ring)] : nullptr;
		if (dr) {
			const uint32_t avail = ring_avail(*dr, c.madr);
			if (avail == 0) {
				if (!c.meis_raised) {
					c.meis_raised = true;
					++stats.mfifo_empty;
					raise(RT_DMAC_STAT_MEIS);
				}
				return wait(n, RT_DMAC_WAIT_MFIFO);
			}
			want = std::min({want, avail, ring_to_end(*dr, c.madr)});
		}
		// MFIFO fill: fromSPR into the current ring, wrapping.
		Ring *wr = nullptr;
		if (n == RT_DMAC_FROM_SPR && spr_in_ring()) {
			int idx;
			wr = &ring_for(rbor, rbsr, c.madr, &idx);
			want = std::min(want, ring_to_end(*wr, c.madr));
		}
		uint32_t contig;
		uint8_t *mp = rt_mem_dma_span(mem, c.madr, &contig);
		if (!mp || contig < 16) {
			bus_error(n);
			return true;
		}
		want = std::min(want, contig / 16u);
		uint32_t sprsize;
		uint8_t *spr = rt_mem_region(mem, RT_MEM_SPR, &sprsize);
		uint32_t moved = 0;
		if (n == RT_DMAC_TO_SPR || n == RT_DMAC_FROM_SPR) {
			moved = std::min(want, (sprsize - (c.sadr & kSprMask)) / 16u);
			uint8_t *sp = spr + (c.sadr & kSprMask);
			if (n == RT_DMAC_TO_SPR)
				std::memmove(sp, mp, moved * 16u);
			else
				std::memmove(mp, sp, moved * 16u);
			c.sadr = (c.sadr + moved * 16u) & kSprMask;
		} else if (src) {
			if (c.has_dev && c.dev.accept) moved = c.dev.accept(c.dev.user, n, mp, want, 0);
		} else {
			if (c.has_dev && c.dev.produce) moved = c.dev.produce(c.dev.user, n, mp, want);
		}
		if (moved > want) moved = want;
		if (moved == 0) return wait(n, RT_DMAC_WAIT_DEVICE);
		if (dr) {
			c.madr = ring_wrap(*dr, c.madr + moved * 16u);
		} else if (wr) {
			c.madr = ring_wrap(*wr, c.madr + moved * 16u);
			wr->write = c.madr;
			wr->stamp = ++ring_clock;
		} else {
			c.madr += moved * 16u;
		}
		c.qwc -= moved;
		stats.qwords[n] += moved;
		if (interleave) {
			c.ilv += moved;
			const uint32_t tqwc = (sqwc >> 16) & 0xFFu;
			if (tqwc && c.ilv >= tqwc) {
				c.madr += (sqwc & 0xFFu) * 16u; // skip on the memory side
				c.ilv = 0;
			}
		}
		// Stall control: the source publishes how far it has written.
		if (!src && n == sts_channel() &&
		    (mode == RT_DMAC_MODE_NORMAL || (mode == RT_DMAC_MODE_CHAIN && c.tag_id == RT_DMAC_DTAG_CNTS)))
			stadr = c.madr;
		c.sis_raised = c.meis_raised = false;
		if (c.qwc == 0) finish_data(n);
		return true;
	}

	bool step(int n) {
		Chan &c = ch[n];
		if (!(c.chcr & RT_DMAC_CHCR_STR) || c.phase == Phase::Idle) return false;
		if (!enabled(n)) return wait(n, RT_DMAC_WAIT_DISABLED);
		bool moved;
		switch (c.phase) {
		case Phase::Tag: moved = from_mem(n) ? read_source_tag(n) : read_dest_tag(n); break;
		case Phase::TagOut: moved = push_tag(n); break;
		case Phase::Data: moved = move_data(n); break;
		default: moved = false; break;
		}
		if (moved && (c.chcr & RT_DMAC_CHCR_STR)) c.wait = RT_DMAC_READY;
		return moved;
	}

	void run() {
		if (in_run) {
			again = true;
			return;
		}
		in_run = true;
		for (Chan &c : ch) c.tags_this_run = 0;
		do {
			again = false;
			bool any;
			do {
				any = false;
				for (int n = 0; n < RT_DMAC_NCH; ++n) any = step(n) || any;
			} while (any);
		} while (again);
		in_run = false;
	}

	// ---- registers -----------------------------------------------------------------------------
	int channel_at(uint32_t paddr) const {
		for (int n = 0; n < RT_DMAC_NCH; ++n)
			if (paddr >= kChBase[n] && paddr < kChBase[n] + kChWindow) return n;
		return -1;
	}

	uint32_t read32(uint32_t a) const {
		a &= ~3u;
		const int n = channel_at(a & ~15u);
		if (n >= 0) {
			const Chan &c = ch[n];
			const uint32_t off = a - kChBase[n];
			if (off & 15u) return 0;
			switch (off) {
			case RT_DMAC_CHCR: return c.chcr;
			case RT_DMAC_MADR: return c.madr;
			case RT_DMAC_QWC: return c.qwc;
			case RT_DMAC_TADR: return c.tadr;
			case RT_DMAC_ASR0: return c.asr0;
			case RT_DMAC_ASR1: return c.asr1;
			case RT_DMAC_SADR: return c.sadr;
			default: return c.other[off / 16u];
			}
		}
		switch (a) {
		case RT_DMAC_D_CTRL: return ctrl;
		case RT_DMAC_D_STAT: return stat;
		case RT_DMAC_D_PCR: return pcr;
		case RT_DMAC_D_SQWC: return sqwc;
		case RT_DMAC_D_RBSR: return rbsr;
		case RT_DMAC_D_RBOR: return rbor;
		case RT_DMAC_D_STADR: return stadr;
		case RT_DMAC_D_ENABLER: return enabler;
		case RT_DMAC_D_ENABLEW: return enablew;
		default: return 0;
		}
	}

	void write32(uint32_t a, uint32_t v) {
		a &= ~3u;
		const int n = channel_at(a & ~15u);
		if (n >= 0) {
			Chan &c = ch[n];
			const uint32_t off = a - kChBase[n];
			if (off & 15u) return;
			switch (off) {
			case RT_DMAC_CHCR: {
				const bool was = (c.chcr & RT_DMAC_CHCR_STR) != 0;
				const bool now = (v & RT_DMAC_CHCR_STR) != 0;
				if (was) {
					// A running channel takes only STR = 0; every other field stays
					// [V pcsx2/Dmac.cpp:219-248] (review probe R1).
					if (now) return;
					c.chcr &= ~RT_DMAC_CHCR_STR;
					c.phase = Phase::Idle; // stopped by the CPU: no interrupt; registers stay
					c.ring = -1;
					c.wait = RT_DMAC_IDLE;
					break;
				}
				c.chcr = v;
				// MOD 3 does not exist; it is taken as chain [V pcsx2/Dmac.cpp:256-266] (R2).
				if (mode_of(c.chcr) == 3u)
					c.chcr = (c.chcr & ~RT_DMAC_CHCR_MOD_MASK) | (RT_DMAC_MODE_CHAIN << RT_DMAC_CHCR_MOD_SHIFT);
				if (now) {
					// Normal mode started with QWC 0 underflows: 0x10000 quadwords
					// [V pcsx2/Dmac.cpp:268-271] (R3).
					if (mode_of(c.chcr) == RT_DMAC_MODE_NORMAL && c.qwc == 0) c.qwc = 0x10000u;
					kick(n);
				}
				break;
			}
			case RT_DMAC_MADR:
				c.madr = v & ~15u;
				if (n == RT_DMAC_FROM_SPR && spr_in_ring()) {
					// The producer's position in the current ring: the drain compares against
					// fromSPR's MADR [V pcsx2/Vif1_MFIFO.cpp:14-29, pcsx2/Gif.cpp:494-504], kept per
					// ring here.
					int idx;
					Ring &r = ring_for(rbor, rbsr, c.madr, &idx);
					r.write = ring_wrap(r, c.madr);
				}
				break;
			case RT_DMAC_QWC: c.qwc = v & 0xFFFFu; break;
			case RT_DMAC_TADR: c.tadr = v & ~15u; break;
			case RT_DMAC_ASR0: c.asr0 = v & ~15u; break;
			case RT_DMAC_ASR1: c.asr1 = v & ~15u; break;
			case RT_DMAC_SADR: c.sadr = v & kSprMask; break;
			default: c.other[off / 16u] = v; return;
			}
			run();
			return;
		}
		switch (a) {
		case RT_DMAC_D_CTRL: ctrl = v; break;
		case RT_DMAC_D_STAT:
			stat &= ~(v & 0xFFFFu);
			stat ^= v & 0xFFFF0000u;
			update_irq();
			return;
		case RT_DMAC_D_PCR: pcr = v; break;
		case RT_DMAC_D_SQWC: sqwc = v; return;
		case RT_DMAC_D_RBSR: rbsr = v & 0x7FFFFFF0u; return;
		case RT_DMAC_D_RBOR: rbor = v & 0x7FFFFFF0u; return;
		case RT_DMAC_D_STADR: stadr = v; break;
		case RT_DMAC_D_ENABLEW: enablew = enabler = v; break; // read back through D_ENABLER
		default: return; // D_ENABLER is read-only
		}
		run();
	}

	// rt_mem adapters: sub-word and 64-bit accesses onto the 32-bit registers.
	static uint64_t mmio_read(void *user, uint32_t paddr, uint32_t size) {
		auto *d = static_cast<RtDmac *>(user);
		const uint32_t w = d->read32(paddr & ~3u);
		if (size >= 4) return w; // 64-bit: the upper word is reserved, reads 0
		const uint32_t shift = (paddr & 3u) * 8u;
		const uint32_t mask = size == 1 ? 0xFFu : 0xFFFFu;
		return (w >> shift) & mask;
	}
	static void mmio_write(void *user, uint32_t paddr, uint32_t size, uint64_t value) {
		auto *d = static_cast<RtDmac *>(user);
		const uint32_t a = paddr & ~3u;
		if (size >= 4) {
			d->write32(a, static_cast<uint32_t>(value));
			return;
		}
		const uint32_t shift = (paddr & 3u) * 8u;
		const uint32_t mask = (size == 1 ? 0xFFu : 0xFFFFu) << shift;
		const uint32_t part = (static_cast<uint32_t>(value) << shift) & mask;
		if (a == RT_DMAC_D_STAT) {
			d->write32(a, part); // clear/toggle semantics: untouched bytes write 0
			return;
		}
		d->write32(a, (d->read32(a) & ~mask) | part);
	}
};

extern "C" {

RtDmac *rt_dmac_create(RtMem *mem) {
	if (!mem) return nullptr;
	return new (std::nothrow) RtDmac(mem);
}

void rt_dmac_destroy(RtDmac *d) { delete d; }

RtDmac *rt_dmac_clone(const RtDmac *d) { return new (std::nothrow) RtDmac(*d); }

void rt_dmac_assign(RtDmac *to, const RtDmac *from) { *to = *from; }

void rt_dmac_reset(RtDmac *d) { d->reset(); }

int rt_dmac_attach(RtDmac *d) {
	static const RtMmioOps ops = {&RtDmac::mmio_read, &RtDmac::mmio_write, nullptr, nullptr};
	for (uint32_t base : kChBase)
		if (rt_mem_map_io(d->mem, base, kChWindow, &ops, d) != 0) return -1;
	if (rt_mem_map_io(d->mem, RT_DMAC_D_CTRL, 0x70u, &ops, d) != 0) return -1;
	if (rt_mem_map_io(d->mem, RT_DMAC_D_ENABLER, 16u, &ops, d) != 0) return -1;
	if (rt_mem_map_io(d->mem, RT_DMAC_D_ENABLEW, 16u, &ops, d) != 0) return -1;
	return 0;
}

void rt_dmac_set_device(RtDmac *d, int n, const RtDmacDevice *dev) {
	if (n < 0 || n >= RT_DMAC_NCH) return;
	d->ch[n].has_dev = dev != nullptr;
	d->ch[n].dev = dev ? *dev : RtDmacDevice{};
}

void rt_dmac_set_hooks(RtDmac *d, const RtDmacHooks *hooks) { d->hooks = hooks ? *hooks : RtDmacHooks{}; }

uint32_t rt_dmac_read32(RtDmac *d, uint32_t paddr) { return d->read32(paddr); }
void rt_dmac_write32(RtDmac *d, uint32_t paddr, uint32_t value) { d->write32(paddr, value); }
void rt_dmac_run(RtDmac *d) { d->run(); }
int rt_dmac_irq_level(const RtDmac *d) { return d->irq_level; }

uint32_t rt_dmac_channel_state(const RtDmac *d, int n) {
	if (n < 0 || n >= RT_DMAC_NCH) return RT_DMAC_IDLE;
	const Chan &c = d->ch[n];
	if (!(c.chcr & RT_DMAC_CHCR_STR)) return RT_DMAC_IDLE;
	return c.wait;
}

void rt_dmac_stats(const RtDmac *d, RtDmacStats *out) {
	if (out) *out = d->stats;
}

} // extern "C"

// The state as bytes (outside the C linkage: a C++ archive).
void rt_dmac_snap(RtDmac *d, rt::snap::Archive &a) {
	a.tag("DMAC");
	for (Chan &c : d->ch) {
		// Not the device (callbacks, the live object's); has_dev must agree.
		rt::snap::fields(a, c.chcr, c.madr, c.qwc, c.tadr, c.asr0, c.asr1, c.sadr, c.other, c.phase, c.end_after, c.in_ring,
		                 c.refs, c.tag_id, c.ilv, c.ring, c.tag_qw, c.wait, c.sis_raised, c.meis_raised, c.tags_this_run);
		a.same(c.has_dev, "a DMAC channel's device");
	}
	rt::snap::fields(a, d->ctrl, d->stat, d->pcr, d->sqwc, d->rbsr, d->rbor, d->stadr, d->enabler, d->enablew, d->rings,
	                 d->ring_clock, d->irq_level, d->in_run, d->again, d->stats);
}
