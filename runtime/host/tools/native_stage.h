// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --native-stage: TTT's VU1 meshes (the stage, its objects and the players' VU1 parts) off the
// guest thread. Every VU1 model is drawn by `vu1_mesh_send` 0x341f18 (FUN_00341f18): it
// sends the mesh's static VIF1 stream (REF DMAtags into the model's data in EE memory: UNPACKs
// of records and MSCALF 0x0280, each start drawing a few strips) through the scratchpad into the
// VIF1 MFIFO ring, and VU1 kicks the strips to the GS. The override (rc-codegen --override
// 0x341f18) checks the stream once per mesh (only the VIFcodes such a stream holds, every MSCAL
// with a translated VU1 function) and, instead of sending it, hands it to second VIF1/VU1 units
// on worker threads: the same rt_vif and the same translated VU1 programs (bit-exact), started
// from the guest VU1's registers and memory at that point, their XGKICK packets collected. A
// long stream (the stage: 714 starts in one call) is cut at starts into parts that run in
// parallel; a part ends by kicking its last start's output, the next part drops its first kick
// (which would be that output), so the packets are those of one unit, except for VU1 state a
// start inherits from the one before it in another part (the clipping flags of the first two
// vertices, whose ADC bits the GS does not use).
//
// With --gs metal the stream's packets reach the GS thread at their place in the GIF stream: the
// override sends a marker (one A+D write to the external-draw register) through the game's own
// scratchpad/MFIFO path, and the GS thread hands the workers' packets to the renderer's PATH1
// parser when it reaches the marker (rt_gs_hw stage_push). Without a GS thread
// (SoftGs, --gs count, or RT_NATIVE_STAGE_SYNC=1) the stream runs here, whole, and its packets go
// to rt_gif's PATH1 at once: the reference.
//
// The guest VU1 no longer runs these programs (its start count drops by theirs); the override
// leaves the guest VIF1 and VU1 as the mesh would, as far as later programs see them (VIF1's
// registers, the absolute UNPACKs, the pending end-record output and VI7, and the floating-point
// values VF16 and VF18 a later program reads before writing: the last three starts run again
// on the guest thread for them, `leftovers`). Guest time: the override charges what
// the translated function costs (--native-stage-measure: 345 cycles with one REF chunk, 86 more
// per further chunk); VIF1 and VU1 work never charged the EE.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "rt_host/host.h"
#include "rt_native/stage_gpu.h"
#include "rt_vif/vif.h"
#include "rt_vu/vu.h"

namespace rt::gs {
class PinGsHw;
}

namespace rt::boot {

// The guest VU1 at a mesh's call, shared by the mesh's parts.
struct StageSnap {
	RcVu0 regs{};
	uint8_t data[rt::vu::kMemSize] = {};
	std::shared_ptr<const std::vector<uint8_t>> micro;  // VU1 micro memory as of the call
	std::vector<std::pair<uint32_t, RcVu1Fn>> fns;      // byte pc -> the translated program
};

// One part of a mesh for a second VIF1/VU1: the stream's words [begin, end).
struct StageJob {
	std::shared_ptr<const StageSnap> snap;
	const uint8_t* stream = nullptr;  // the mesh's VIF1 stream (static model data in EE memory)
	uint32_t begin = 0, end = 0;      // words
	rt::vif::Vif::Regs vif{};
	bool drop_first_kick = false;  // the previous part kicks it
	bool kick_last = false;        // kick the last start's output (VI7) at the end
	bool want_vf = false;          // keep the registers as the job leaves them (leftovers)
	RcVu0 vf_regs{};               // ... here (only VF16 and VF18 are used)
	// Output: the XGKICK packets in order, and each kick's size in qwords.
	std::vector<rt::gif::Qword> packets;
	std::vector<uint32_t> kicks;
	uint32_t errors = 0, starts = 0;
	std::function<void(StageJob&)> done;  // called on the thread that ran the job
};

// A second VIF1 and VU1 (one per worker thread).
class StageUnit final : public rt::vif::VifHost, public rt::vu::VuHost {
public:
	StageUnit();
	void run(StageJob& j);
	rt::vu::Vu1& vu() { return vu_; }
	rt::vif::Vif& vif() { return vif_; }

	// VifHost
	uint8_t* vu_memory(int unit, rt::vif::VuMem m, uint32_t& size) override;
	void vu_start(int unit, rt::vif::Start kind, uint32_t pc) override;
	size_t gif_path2(const rt::gif::Qword* q, size_t n, bool hl) override;
	// VuHost
	void xgkick(const rt::gif::Qword* q, size_t n) override;
	uint32_t vif_top() override { return vif_.read32(rt::vif::reg::kTop); }
	uint32_t vif_itop() override { return vif_.read32(rt::vif::reg::kItop); }
	// Set: every start's pc and the half of data memory from its TOP, before it runs (the
	// reference run of a mesh's GPU form, --native-stage-gpu).
	std::vector<rt::native::StageStartCapture>* capture = nullptr;

private:
	rt::vu::Vu1 vu_;
	rt::vif::Vif vif_;
	StageJob* job_ = nullptr;
	const std::vector<uint8_t>* micro_ = nullptr;  // the micro memory copied last
	bool first_kick_ = false;
};

class ViewFlip;

class NativeStage {
public:
	enum class Mode { kNative, kMeasure };
	NativeStage(rt::host::Host& h, Mode mode) : h_(h), mode_(mode) {}
	~NativeStage();
	bool install();
	std::string report() const;
	// --gs metal: the packets go to rt_gs_hw's GS thread at a marker (before install; null keeps
	// the inline reference path).
	void set_gpu(rt::gs::PinGsHw* gs) { gpu_ = gs; }
	// --native-stage-gpu (with set_gpu): meshes of VU1 0x0280 drawn from their static form on the
	// GPU (rt_native/stage_gpu.h, gs_hw.h StageGpuBatch) once the reference GS core's kernels are ready; any
	// other mesh, and every mesh before then, keeps the workers.
	void set_stage_gpu(bool on) { stage_gpu_ = on; }
	// --view-flip (O3c): the meshes' matrices (VU1 VF10-VF13) turned in the workers' copy of the
	// registers (view_flip.h); the guest VU1 and the leftovers keep the game's.
	void set_view_flip(ViewFlip* f) { flip_ = f; }
	// The workers' time in jobs so far (--trace-speed).
	uint64_t worker_ns() const { return worker_ns_.load(std::memory_order_relaxed); }

	static constexpr uint32_t kMeshSend = 0x00341f18u;

	// A mesh as the scan of its stream found it (once per model load).
	struct Mesh {
		uint8_t header[0x70] = {};
		uint32_t data = 0, qwc = 0, chunks = 0, starts = 0;
		bool ok = false;
		std::vector<uint32_t> pcs;  // the byte pcs its MSCALs start
		std::string why;
		// What the guest VIF1 and VU1 hold after the mesh, for the programs that run after it
		// (they may kick VI7's pending packet): VIF1's register writes in order (OFFSET, BASE,
		// ITOP, STMOD, STMASK, STROW, STCOL; runs of MSCALs as a count), the last STCYCL, VU1's
		// absolute V4-32 UNPACKs, and the last start's pending output when that start holds only
		// an end record (0x0280's convention: its five qwords copied to TOP + 262, VI7 = TOP + 262).
		struct VifOp {
			uint8_t cmd = 0;
			uint32_t v[4] = {};
		};
		std::vector<VifOp> ops;
		bool has_cycle = false;
		uint32_t cl = 0, wl = 0;
		struct AbsUnpack {
			uint32_t off, addr, n;  // stream byte offset of the data, VU qword address, qwords
		};
		std::vector<AbsUnpack> abs;
		bool tail = false;      // the last start is an end record only
		uint32_t tail_off = 0;  // stream byte offset of its five qwords
		// Where the stream can be cut (after each start; only when an OFFSET precedes the first
		// start and no ITOP, STMOD, STMASK, STROW or STCOL occurs): the word after the MSCAL and
		// VIF1's CYCLE and double buffer there.
		struct Cut {
			uint32_t word = 0;
			uint8_t cl = 0, wl = 0;
			bool dbf = false;
		};
		std::vector<Cut> cuts;
		// Every start's word after its MSCAL and the CYCLE there (cycle_known: a STCYCL came
		// before it), cuttable or not: where `leftovers` starts its last three starts.
		struct StartAt {
			uint32_t word = 0;
			uint8_t cl = 0, wl = 0;
			bool cycle_known = false;
		};
		std::vector<StartAt> starts_at;
		uint32_t base = 0, ofst = 0;
		// --native-stage-gpu: a sparse hash of the stream (every 64th qword: a change of the model
		// data under the same header rebuilds the mesh), the GPU form (built once, at the first
		// call after the kernels are ready) or why there is none.
		uint64_t sample = 0;
		mutable bool gpu_tried = false;
		mutable std::shared_ptr<const rt::native::StageGpuMesh> gpu;
		mutable std::string gpu_why;
	};
	// The scan (static model data: once per mesh).
	static bool scan(const uint8_t* stream, uint32_t qwc, Mesh* m);

	// N12a step 4 (native_vu1x.h): a VIF1 stream the game builds elsewhere (`flat`: the DMA
	// chain's VIF words in qwords), run as a mesh is: with workers, queued for them and `send`
	// called with the marker value to put in the GIF stream in its place; without, run here and
	// its kicks given to rt_gif's PATH1 (`send` called with 0). The guest units are left as the
	// stream leaves them (apply_after). False when the scan refuses it (nothing done; `why` says
	// why): the caller sends the stream itself. vf_exact (PI5b's objects): VF16 and VF18 settled
	// before the snapshot and left in the guest VU1 as the stream leaves them, as a mesh's are.
	bool run_stream(const std::shared_ptr<const std::vector<uint8_t>>& flat, const std::function<bool(uint64_t)>& send,
	                std::string* why, bool vf_exact = false);
	// The same stream on the reference unit only (the guest untouched, nothing sent): the check.
	bool run_check(const std::vector<uint8_t>& flat, std::vector<rt::gif::Qword>* packets, std::vector<uint32_t>* kicks,
	               uint32_t* starts = nullptr, RcVu0* end_regs = nullptr);
	bool threaded() const { return !threads_.empty(); }
	// The VF16/VF18 hand-back of the last call written into the guest VU1 now (the in-process machine
	// snapshot, O3d: before a save, so that the copy holds it, and before a load).
	void sync_guest() { settle(); }
	// The markers' sequence number: it reaches guest memory (the packet in the scratchpad), so the
	// in-process machine snapshot (O3d) saves and restores it with the machine.
	uint32_t seq() const { return seq_; }
	void set_seq(uint32_t s) { seq_ = s; }

private:
	int call(RcEe* c, uint32_t depth);
	int measure(RcEe* c, uint32_t depth);
	int check(RcEe* c, uint32_t depth, uint32_t addr, StageJob& j);
	const Mesh* mesh_for(uint32_t addr, const uint8_t* ram, uint32_t ram_size);
	bool send_marker(RcEe* c, uint32_t depth, uint32_t seq);
	void apply_after(const Mesh& m, const uint8_t* stream);
	// VIF1's registers after the stream's register writes and its first `max_starts` starts.
	static void replay_ops(const Mesh& m, rt::vif::Vif::Regs& r, uint32_t max_starts);
	// The job that runs the last three starts again for VF16 and VF18 (leftovers_job), its run on
	// this thread (leftovers), and on the workers: queued first, applied to the guest VU1 before
	// its next start or the next mesh (settle).
	StageJob leftovers_job(const Mesh& m, const std::shared_ptr<const StageSnap>& snap, const uint8_t* stream,
	                       const rt::vif::Vif::Regs& vif);
	void leftovers(const Mesh& m, const std::shared_ptr<const StageSnap>& snap, const uint8_t* stream,
	               const rt::vif::Vif::Regs& vif, RcVu0* out);
	struct Pending {
		std::atomic<bool> ready{false};
		RcVu0 regs{};
		RcVu0 check{};  // RT_NATIVE_STAGE_VFCHECK: leftovers() on the guest thread
		bool checking = false;
	};
	void settle();
	std::shared_ptr<Pending> pending_;
	// --native-stage-gpu: the mesh's GPU form, built from a reference run of its stream on
	// gpu_unit_ (from the call's snapshot) and checked against it with stage_cpu_run (null when
	// refused: Mesh::gpu_why). gpu_check: the same comparison at a later call (RT_NATIVE_STAGE_GPU_CHECK).
	const rt::native::StageGpuMesh* gpu_mesh(const Mesh& m, const uint8_t* stream, const StageSnap& snap,
	                                         const rt::vif::Vif::Regs& vif);
	bool gpu_compare(const Mesh& m, const rt::native::StageGpuMesh& g, const uint8_t* stream, const StageSnap& snap,
	                 const rt::vif::Vif::Regs& vif, std::vector<rt::native::StageStartCapture>* caps,
	                 std::vector<rt::gif::Qword>* packets, std::vector<uint32_t>* kicks);
	bool micro_is_0280() ;
	bool stage_gpu_ = false;
	StageUnit gpu_unit_;
	uint64_t micro_checked_ = ~0ull;
	bool micro_ok_ = false;
	void worker(int index);
	static std::vector<std::unique_ptr<StageJob>> make_parts(const Mesh& m, const std::shared_ptr<const StageSnap>& snap,
	                                                         const uint8_t* stream, const rt::vif::Vif::Regs& vif,
	                                                         uint32_t per_part);

	rt::host::Host& h_;
	Mode mode_;
	[[maybe_unused]] rt::gs::PinGsHw* gpu_ = nullptr;  // (read only in the RT_BOOT_GS_HW build)
	[[maybe_unused]] ViewFlip* flip_ = nullptr;
	std::unordered_map<uint32_t, Mesh> meshes_;
	uint64_t last_mpg_ = ~0ull;
	std::shared_ptr<const std::vector<uint8_t>> micro_;
	std::shared_ptr<StageSnap> snapshot(const Mesh& m);
	[[maybe_unused]] uint32_t seq_ = 0;  // (the RT_BOOT_GS_HW build)
	StageUnit inline_unit_;  // the reference path
	StageUnit split_unit_;   // RT_NATIVE_STAGE_SPLITCHECK
	StageUnit vf_unit_;      // the last three starts again, for VF16 and VF18 (leftovers)
	std::unordered_map<uint32_t, std::string> refusals_;  // RT_NATIVE_STAGE_LOG_REFUSALS
	// The workers (--gs metal).
	std::vector<std::thread> threads_;
	[[maybe_unused]] uint32_t starts_per_part_ = 96;
	std::mutex m_;
	std::condition_variable cv_;
	std::deque<std::unique_ptr<StageJob>> q_;
	bool stop_ = false;
	struct Stats {
		uint64_t calls = 0, native = 0, refused = 0, streams_extra = 0, parts = 0, qwords = 0, chunks = 0, kicks = 0,
		         kick_qwords = 0, starts = 0, errors = 0, ns = 0, job_ns = 0, ring_waits = 0, unwinds = 0;
		uint64_t measured_calls = 0, measured_cycles = 0, checked = 0, check_bad = 0, check_adc = 0, after_tail = 0,
		         after_skipped = 0, vf_runs = 0, vf_whole = 0, vf_checked = 0, vf_bad = 0, vf_waits = 0, vf_wait_ns = 0;
		// --native-stage-gpu: calls drawn from the GPU form, forms built, meshes refused, the
		// reference runs' time; RT_NATIVE_STAGE_GPU_CHECK calls compared and those that differ.
		uint64_t gpu_calls = 0, gpu_built = 0, gpu_refused = 0, gpu_build_ns = 0, gpu_checked = 0, gpu_check_bad = 0,
		         gpu_not_ready = 0;
		std::string first_refusal, first_gpu_refusal;
	} st_;
	std::atomic<uint64_t> worker_ns_{0}, worker_jobs_{0}, worker_errors_{0};
};

}  // namespace rt::boot
