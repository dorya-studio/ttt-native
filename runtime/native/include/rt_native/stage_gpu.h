// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_native: TTT's stage meshes drawn on the GPU. A VU1 mesh
// (vu1_mesh_send 0x341f18: a static VIF1 stream of records and MSCALs of VU1 0x0280) is run once
// on a second VIF1/VU1 (rt-boot's StageUnit) to capture what each start sees in VU1 data memory
// and the GIF packets the starts kick; build_stage_gpu turns that into a static form:
//
//   - every start's input image (the records VIF1 unpacked at TOP), uploaded once;
//   - every record (one triangle strip each) with the vertex loop its flags pick, where it lies in
//     its start's image and where its output lies in the mesh's output (every start's packet in
//     kick order);
//   - the strips' triangles as output qword offsets, and the strips grouped into runs of equal GS
//     state with the state writes (A+D) before each run.
//
// Per call only the VU1 registers change (the matrices and lights 0x0190 left, 656 bytes). A GPU
// kernel per vertex loop runs each record of the mesh with stage_vertex.inc (the stage vertex
// program, a clean-room implementation of its specification, on the rc_vu1_gpu.h helpers: Tier C)
// and writes the packet qwords VU1 would have written; the draws read their vertices (ST with Q,
// RGBAQ, XYZF2 with ADC) from there. stage_cpu_run is the same program on the CPU
// (stage_vertex_cpu.c): the check of the static form against the reference run's packets, and the
// reference of the kernel.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "rt_native/chars.h"

namespace rt::native {

// The vertex loops of VU1 0x0280 (entry pcs), indexed as StageGpuMesh::recs.
constexpr uint32_t kStageLoops = 8;
constexpr uint32_t kStageLoopPc[kStageLoops] = {0x0458, 0x05b0, 0x06e0, 0x0810, 0x0940, 0x0b70, 0x0ca8, 0x0de0};
// The loop a record's flags (header qword 0, x) select, as 0x0280's branch chain does (0x0328-0x0448).
uint32_t stage_loop_of(uint32_t flags);

// The input half of VU1 data memory a start reads: from its TOP, kStageImage qwords (the output
// starts at TOP + 262).
constexpr uint32_t kStageImage = 262;

// What a start of the reference run saw.
struct StageStartCapture {
	uint32_t pc = 0;      // the MSCAL's byte pc
	std::vector<Qw> img;  // kStageImage qwords from TOP
};

// One record for the kernel (16 bytes): its start's image at in[in_w / 4], the start's packet at
// out[out_w / 4] (qword kStageImage of the start's virtual memory), VI5 and VI6 at the record.
struct StageRec {
	uint32_t in_w = 0, out_w = 0, vi5 = 0, vi6 = 0;
};
static_assert(sizeof(StageRec) == 16, "the kernel's layout");

// One kernel thread (16 bytes): vertex k of a record (VI5 | VI6 << 16 at the record: its header and
// output qwords). The thread rebuilds what vertex k inherits from the vertices before it (the
// clip history, and for the reflection and angle-map modes the values a clipped vertex carries
// over) and stores only vertex k's three qwords and, for k 0, the record's five header qwords: the
// same words as the whole record run in order. A record without
// vertices has one item (k 0: its header).
struct StageItem {
	uint32_t in_w = 0, out_w = 0, vi56 = 0, k = 0;
};
static_assert(sizeof(StageItem) == 16, "the kernel's layout");

// One triangle: the first output qword (ST) of its three vertices in the mesh's output; the
// third is the one whose ADC bit decides the triangle, as the GS's kick does.
struct StageTri {
	uint32_t q[3] = {0, 0, 0};
	uint32_t strip = 0;
};
static_assert(sizeof(StageTri) == 16, "the shader's layout");

// A run of strips drawn with one GS state: the state writes before it (ad[ad_first, +ad_n)),
// then its triangles (none: only writes, after the last drawn strip).
struct StageRun {
	uint32_t ad_first = 0, ad_n = 0, first_tri = 0, tris = 0;
	// The range of its vertices' alpha (RGBAQ A) in the reference run: VU1 0x0280 copies it from
	// the record (the matrices and lights do not change it), so the drawer can tell an alpha test
	// that always passes or always fails, as the reference emulator (ARMSX2) does from its vertex
	// trace.
	uint32_t va_min = 0, va_max = 255;
};

struct StageGpuMesh {
	std::vector<Qw> in;  // the starts' images, kStageImage qwords each, then kStageImage of zeros
	uint32_t out_qwords = 0;
	std::vector<StageRec> recs[kStageLoops];
	std::vector<StageItem> items[kStageLoops];  // the kernels' threads, by loop
	// Every record in stream order (the CPU form): its kernel record, loop and 0x0280's answer
	// after it (1: another record follows in the start).
	struct Order {
		StageRec rec;
		uint32_t loop = 0, more = 0, out_q = 0, out_n = 0;  // out_q, out_n: its packet qwords in the output
	};
	std::vector<Order> order;
	std::vector<StageTri> tris;
	std::vector<StageRun> runs;
	std::vector<Qw> ad;  // A+D writes: w[0], w[1] the value, w[2] the register
	uint32_t starts = 0, records = 0, strips = 0, verts = 0, max_verts = 0;
	uint32_t loop_records[kStageLoops] = {};
	// The VU1 registers of the reference run (RcVu0 words): a call whose VF8 (0x0280's vertex
	// alpha comes from VF8.w) differs does not use the runs' alpha ranges (StageRun::va_min).
	uint32_t ref_vf8[4] = {};
	// The last vertex the mesh sends the GS (the last vertex of its last strip): the GS's ST, Q and
	// RGBAQ hold it after the mesh, which later packets may read (stage_last_vertex).
	bool has_last = false;
	StageItem last;
};

// The reference run's packets: `packets` all kicks in order, `kicks` their sizes in qwords;
// kicks[0] is the output pending before the mesh (another program's), kicks[i] the output of
// start i - 1; the last start's output is not kicked. vi12: VU1's VI12 (the strip tag's NLOOP
// mask). Every start must be 0x0280; every packet a sequence of {A+D tag, three A+D, triangle
// strip tag (PRE, PACKED ST RGBAQ XYZF2), its vertices} that matches the records of the start's
// image. False (with `why`) otherwise.
bool build_stage_gpu(const std::vector<StageStartCapture>& starts, const std::vector<Qw>& packets,
                     const std::vector<uint32_t>& kicks, uint32_t vi12, StageGpuMesh* out, std::string* why);

// The kernel on the CPU: every record of `m` run from `regs` (VU1's registers, rc_abi.h RcVu0:
// 656 bytes) into `out` (m.out_qwords; the records' packets; the qwords between records are
// left), in Tier C's floating-point mode (set and restored here; _in_mode: the caller holds it).
// Returns the records whose loop did not end as the record's flags say (0).
// per_vertex: as the kernels run it (one StageItem at a time, only its qwords kept); else a whole
// record at a time (the program's own order within a record).
uint32_t stage_cpu_run(const StageGpuMesh& m, const void* regs, std::vector<Qw>* out, bool per_vertex = true);
uint32_t stage_cpu_run_in_mode(const StageGpuMesh& m, const void* regs, std::vector<Qw>* out, bool per_vertex = true);

// The mesh's last vertex with `regs` on the CPU (Tier C mode set here): its ST qword (S, T, Q) and
// RGBAQ qword as the kernel writes them. False when the mesh draws no vertex.
bool stage_last_vertex(const StageGpuMesh& m, const void* regs, Qw* st, Qw* rgbaq);

// The size of rc_abi.h's RcVu0 (the kernel's register file).
constexpr uint32_t kStageRegsBytes = 656;

}  // namespace rt::native
