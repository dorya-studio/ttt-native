// SPDX-License-Identifier: GPL-3.0-or-later
//
// The packet front end of rt_render: GIF packets of each path as the
// GIF moved them (tags and data, possibly split across calls) parsed into the decoded stream an
// rt::gif::GsSink takes, with rt_gif's own GifTag::parse and expand_packed and the same rules as
// rt_gif's decoder (GifUnit::step_body, emit: the Q latch, PRE, PACKED A+D, REGLIST, IMAGE, the
// TEX0/TEX2 CLUT-load flag by CLD with CBP0/CBP1). Arbitration, PATH3 masking, SIGNAL stalls and
// their CSR effects stay in rt_gif (the guest side), which delivers the spans already arbitrated.
#pragma once

#include <cstddef>
#include <cstdint>

#include "rt_gif/gif.h"

namespace rt::render {

// R7b: a sink that takes whole PACKED loops of vertex registers at once (PacketFrontEnd::push
// hands it the loops of a tag whose descriptors are all RGBAQ, STQ, UV, FOG, XYZ(F)2/3 or NOP); the
// writes are the ones the per-register path would make, in order (rt::gif::expand_packed).
class PackedVertexSink {
public:
	virtual ~PackedVertexSink() = default;
	virtual void gs_packed_vertices(const rt::gif::GifTag& tag, const rt::gif::Qword* data, uint32_t loops,
	                                uint32_t& q_latch) = 0;
};

class PacketFrontEnd {
public:
	explicit PacketFrontEnd(rt::gif::GsSink& out, PackedVertexSink* fast = nullptr) : out_(out), fast_(fast) {}
	// `index`: 0..3, one packet state each (rt_gs_hw's ring numbers 1 PATH2, 2 PATH3, 3 PATH1).
	void push(int index, const rt::gif::Qword* data, size_t qwords);
	void reset();
	uint64_t packets() const { return packets_; }

private:
	enum class St : uint8_t { Idle, Packed, Reglist, Image };
	struct PathState {
		St st = St::Idle;
		rt::gif::GifTag tag;
		uint32_t loop_left = 0, reg_idx = 0;
		uint64_t values_left = 0;
		bool vertex_only = false;  // R7b: PACKED with vertex descriptors only (PackedVertexSink)
	};
	void emit(rt::gif::Path p, uint8_t r, uint64_t v, uint32_t flags);
	rt::gif::GsSink& out_;
	PackedVertexSink* fast_ = nullptr;
	PathState paths_[4];
	uint32_t q_latch_ = 0x3f800000u;
	uint64_t tex0_[2] = {};
	uint32_t cbp_[2] = {};
	uint64_t packets_ = 0;
};

}  // namespace rt::render
