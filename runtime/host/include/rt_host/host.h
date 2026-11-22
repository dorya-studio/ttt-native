// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_host: the first host integration of the native runtime (runtime/host/README.md). Headless: no GS limb, no window, no audio, no IOP.
//
// A Host loads one generated module (a shared object built by rc-codegen and clang, exactly as
// recomp/tests' pipeline builds it) and one ELF image, and runs the module's code on:
//   - rt_mem as guest memory (the vtab fast path from rt_mem_page, everything else through
//     RcHostApi.mem_* into rt_mem's MMIO dispatch),
//   - rt_kernel as the syscall and interrupt layer (KernelHooks::call_guest is a nested
//     dispatcher loop that stops at kHandlerReturnPc; the sentinel PCs go to Kernel::sentinel;
//     EI/DI and COP0 Status reach the kernel's copy; the budget is capped to 0 whenever an
//     interrupt becomes deliverable, so the next checkpoint delivers it),
//   - rt_time as the clock (every host call charges the budget consumed since the last one; the
//     refill is capped at the next deadline, so VBLANK and timer events arrive on time),
//   - rt_dmac with rt_vif (channel 1, VIF1 and its BasicHost) and rt_gif (channel 2, PATH3),
//     the GIF and GS privileged register windows mapped into rt_mem,
//   - rt_vu as VU1 (a temporary device, to be replaced by native code): VIF1's MPG writes rt_mem's VU1 micro memory, which
//     rt_vu executes; MSCAL/MSCALF/MSCNT run it to its E bit at once, inside the VIF command
//     (the VIF is in effect stalled on VEW for the whole program); XTOP/XITOP read VIF1's
//     TOP/ITOP; XGKICK feeds rt_gif PATH1. A program that does not end within HostConfig::vu_slice cycles
//     stays running (VIF1's vu_busy is true, so FLUSH*/MSCAL*/MPG stall) and continues at each
//     checkpoint (runtime/host/README.md),
//   - a GsSink that only counts the decoded GS writes and hashes them (FNV-1a 64 over
//     path, register and value), the stand-in for the GS limb,
//   - rt_ipu (a temporary device, to be replaced by native code) on DMAC channels 3 and 4 and its registers and FIFO
//     windows, raising INTC line 8 (IPU),
//   - rt_sif's Transport (SIF registers, DMAC channels 5 and 6) with a fake, booted IOP:
//     rt::sif::IopSifCmd plus rt_iop_hle's RPC servers (cdvdfsv, loadfile, padman, mcserv,
//     RESET/BOOTEND) over an rt_cdvd Drive, an rt_pad Pad and an rt_mc Mc (runtime/iop/README.md).
//
// Thread rule RT3: one guest thread owns the host; nothing here locks.
#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <memory>
#include <string>
#include <vector>

#include "rc_abi.h"
#include "rt_dmac.h"
#include "rt_gif/gif.h"
#include "rt_iop/iop_hle.h"
#include "rt_ipu.h"
#include "rt_kernel/kernel.h"
#include "rt_mem.h"
#include "rt_time/time.h"
#include "rt_vif/vif.h"
#include "rt_vu/vu.h"

namespace rt::os {
class WriteTrack;
}
namespace rt::snap {
class Archive;
}

namespace rt::host {

class PageRing;

// The headless GS: counts and hashes what the GIF decoded (no rendering).
class CountingSink : public rt::gif::GsSink {
public:
	void gs_write(const rt::gif::GsWrite& w) override;
	void gs_image(rt::gif::Path p, const rt::gif::Qword* data, size_t qwords) override;
	void gs_packet_end(rt::gif::Path p) override;
	void gs_priv_write(uint32_t offset, uint64_t value) override;

	uint64_t writes = 0, image_qwords = 0, packets = 0, priv_writes = 0;
	uint64_t writes_by_path[4] = {0, 0, 0, 0};  // index = rt::gif::Path (P1 = 1, P2 = 2, P3 = 3)
	uint64_t hash = kFnvBasis;  // over (path, reg, value) of every gs_write, in order
	rt::gif::GsSink* next = nullptr;  // HostConfig::gs_sink: every call is forwarded after counting
	static constexpr uint64_t kFnvBasis = 0xcbf29ce484222325ull;
	static uint64_t mix(uint64_t h, uint8_t path, uint8_t reg, uint64_t value);
};

enum class Stop : uint8_t {
	None = 0,
	Exit,       // the Exit syscall (exit_code)
	Idle,       // no thread can ever run again
	Miss,       // a dispatched transfer found no entry (miss_target, miss_from)
	Fatal,      // RcHostApi.fatal, or a COP0/COP2 operation this host does not serve
	Limit,      // max_dispatches reached
	Smc,        // a guest store into a page of translated code (smc())
};

// What a dispatch miss (a guest PC with no entry) does after it is recorded (RUNTIME.md 10.5).
enum class MissPolicy : uint8_t {
	EndThread,  // record it, end the current thread as ExitThread would, keep running (default)
	Stop,       // record it and stop with Stop::Miss
};

// A guest PC that had no entry, for the learned-entries list (FACTS.md [[learned]]).
struct LearnedEntry {
	uint32_t address = 0;
	uint32_t kind = 0;   // RC_XFER_* of the first miss
	uint32_t from = 0;   // the transfer's guest PC (first miss)
	uint32_t hits = 0;
};

// The self-modifying-code event: the first store into a write-protected code page.
struct SmcEvent {
	uint32_t address = 0, size = 0;
	uint64_t value = 0;      // low 64 bits for a 128-bit store
	uint32_t near_pc = 0;    // c->xfer_from: the last dispatched transfer before the store
};

// What LoadExecPS2 runs next: the paired module and ELF image of `filename`.
struct ExecImage {
	std::string module_path;
	std::vector<uint8_t> elf;
};
// Resolves LoadExecPS2's file name (as the guest wrote it) to a module and an ELF. false: the
// call returns -1 to the guest.
using ExecResolver = std::function<bool(const std::string& filename, ExecImage& out)>;

struct HostConfig {
	int64_t quantum = 1 << 20;        // budget units (1/8 cycle) per refill, before the deadline cap
	uint64_t max_dispatches = 50'000'000;
	uint32_t main_sp = 0x01F00000u;   // the main thread's $sp at boot
	rt::time::VideoMode video{};      // NTSC interlaced by default
	uint64_t vu_slice = 1u << 20;     // VU1 cycles run per start or checkpoint before yielding
	// rt_vu's arithmetic for VU1 and VU0 micro mode: Tier::A bit-exact (tests), Tier::C host
	// float (play; runtime/vu/README.md "Tier C").
	rt::vu::Tier vu_tier = rt::vu::Tier::A;
	// VU1 AOT (N6): a VU1 module's rc_vu1_table (not owned; it must outlive the Host). With
	// vu_tier C, an MSCAL/MSCALF/MSCNT whose start PC and current micro code match an entry runs
	// the translated function; anything else runs rt_vu (HostStats::vu1_aot_fallbacks).
	const RcVu1Entry* vu1_aot = nullptr;
	uint32_t vu1_aot_count = 0;
	// Record every VU1 MPG upload and every (micro image, start PC) for rc-vucodegen; written by
	// Host::write_vu1_dump into this folder (game-derived: keep it outside every work tree).
	std::string vu1_dump_dir;
	// VU0 AOT (N6): a VU0 module's rc_vu0_table (rc-vucodegen --vu0; not owned). With vu_tier C,
	// a VCALLMS/VCALLMSR whose start pair and current VU0 micro code match an entry runs the
	// translated function on the EE context's VU0 registers in place; anything else runs rt_vu
	// (HostStats::vu0_aot_fallbacks).
	const RcVu1Entry* vu0_aot = nullptr;
	uint32_t vu0_aot_count = 0;
	// Direct VU0 calls (RcHostApi::vu0_direct, translator 0.4.3): a module's VCALLMS calls the
	// verified translated function itself while the host has armed it. false: every VCALLMS
	// goes through cop2_op (A/B measurements; rt-boot --no-vu0-direct).
	bool vu0_direct = true;
	// As vu1_dump_dir for VU0 micro mode: every VIF0 MPG upload, every VU0 micro image seen at a
	// VCALLMS/VCALLMSR and its start PCs with call counts (Host::write_vu0_dump).
	std::string vu0_dump_dir;
	// argv of the main thread (argv[0] is the program name, as the console's ExecPS2 passes the
	// boot path [T]); written into SetupThread's argument block and at args_base.
	std::vector<std::string> argv{"cdrom0:\\MAIN.ELF;1"};
	uint32_t args_base = 0x01F00000u;  // where the boot argument block goes ($a0/$a1 at entry)
	MissPolicy miss_policy = MissPolicy::EndThread;
	ExecResolver exec;                // LoadExecPS2; unset: LoadExecPS2 returns -1
	// A second GS sink (the GS limb, rt_gs::SoftGs) that receives everything the counting sink
	// sees, after it is counted. Not owned; it must outlive the Host.
	rt::gif::GsSink* gs_sink = nullptr;
	// The GIF's raw packet output (rt::gif::GifUnit::set_output): a GS that parses GIF packets
	// itself (rt_gs_hw). With gs_decode false the GIF only walks the tags, and the
	// counting sink and gs_sink see packet ends and privileged writes but no decoded writes.
	rt::gif::GsRawSink* gs_raw_sink = nullptr;
	bool gs_decode = true;
	// O5b: main RAM in memory whose written pages the system reports (rt_os WriteTrack), for the
	// incremental snapshot ring (save_state_ring). Off: RAM as always (nothing else changes).
	bool track_ram = false;
	// Called for every data span the GIF DMA channel hands to PATH3, before it is queued: the
	// span's DMA address (RAM physical address, 0x80000000 | offset for the scratchpad, or
	// 0xffffffff when it is neither) and its quadwords (provenance logs, rt-boot --asset-log).
	std::function<void(uint32_t dma_addr, uint32_t qwc)> on_gif_dma;
	// Called at every EE checkpoint after the kernel ran, and at every idle step of the kernel's
	// sentinel (all threads waiting); returning true stops the run with
	// Stop::Limit (a cycle, vsync or wall-clock limit of a tool such as rt-boot).
	std::function<bool()> on_checkpoint;
};

struct HostStats {
	uint64_t dispatches = 0, nested_dispatches = 0, unwinds = 0, checkpoints = 0, syscalls = 0,
	         slow_reads = 0, slow_writes = 0, cop0_calls = 0, budget_caps = 0, sentinel_steps = 0,
	         flush_cache = 0, unknown_syscalls = 0, status_writes = 0, misses = 0, threads_ended = 0,
	         code_pages = 0, execs = 0,
	         vu1_starts = 0, vu1_ends = 0, vu1_slices = 0, vu1_unknown = 0, vu1_xgkicks = 0,
	         vu1_mpg_bytes = 0, vu0_starts_ignored = 0, vu0_calls = 0, vu0_unfinished = 0, iop_packets = 0, sif_dma = 0, kernel_patches = 0, iop_reinits = 0, vu_fbrst = 0, deci2_calls = 0,
	         vu1_aot_runs = 0, vu1_aot_fallbacks = 0, vu1_aot_exits = 0, vu1_aot_verifies = 0,
	         vu0_mpgs = 0, vu0_mpg_bytes = 0, vu0_aot_runs = 0, vu0_aot_fallbacks = 0, vu0_aot_exits = 0,
	         vu0_aot_verifies = 0,
	         // VU0 micro-memory changes (VIF0 MPG or EE stores into 0x11000000, each one clears
	         // the direct-call table), and the VCALLMS/VCALLMSR that the EE module ran as direct
	         // calls (RcVu0Direct; counted in vu0_calls and vu0_aot_runs too)
	         vu0_code_changes = 0, vu0_direct_calls = 0;
};

// One record of Host::vu1_capture_begin's calls.bin (little-endian, packed as declared).
struct Vu1CaptureHeader {
	char magic[4] = {'V', 'C', 'A', '1'};
	uint32_t start_pc = 0;     // byte address of the first pair
	uint32_t regs_bytes = 0;   // sizeof(RcVu0)
	uint32_t data_bytes = 0;   // 16384
	uint32_t nkicks = 0;
	uint32_t kick_bytes = 0;   // bytes of the XGKICK list after the two states
	uint64_t index = 0;        // the start's number since vu1_capture_begin
	uint32_t top = 0;          // VIF1 TOP and ITOP at the start (what XTOP / XITOP read)
	uint32_t itop = 0;
};

// One record of Host::vu0_capture_begin's calls.bin (little-endian, packed as declared), followed
// by the register file before and after the VU0 micro call. The 4 KiB data and micro memories
// are written once per change, to data.bin and micro.bin; data_id and micro_id index them.
struct Vu0CaptureHeader {
	char magic[4] = {'V', 'C', 'A', '0'};
	uint32_t start_pc = 0;     // byte address of the first pair
	uint32_t regs_bytes = 0;   // sizeof(RcVu0)
	uint32_t data_id = 0;      // the data memory at the call: record data_id of data.bin
	uint32_t micro_id = 0;     // the micro memory: record micro_id of micro.bin
	uint32_t from = 0;         // RcEe::xfer_from: the EE block the VCALLMS is in (call site)
	uint64_t index = 0;        // the call's number since vu0_capture_begin
	uint64_t vu1_starts = 0;   // HostStats::vu1_starts at the call (interleaving with VU1)
	uint32_t spr_from_madr = 0;  // D8_MADR (SPR_FROM: where the scratchpad packets go next)
	uint32_t vif1_madr = 0;      // D1_MADR (VIF1: how far VIF1 has read them)
};

// Copies of the runtime's objects for the in-process machine snapshot (Host::save_state, O3d): the
// device classes keep their copy constructor and assignment private and befriend this; a copy is
// meant to be assigned back into the object it was made from, in the same process (its pointers,
// hooks and callbacks are that object's).
struct SnapAccess {
	template <class T>
	static std::unique_ptr<T> copy(const T& o) {
		return std::unique_ptr<T>(new T(o));
	}
	template <class T>
	static void assign(T& to, const T& from) {
		to = from;
	}
	// O3g: the object's state as bytes, both ways (rt_snap.hpp); specialised per class (snap_file.cpp,
	// and rt-boot's vs_snap.h for its own parts).
	template <class T>
	static void io(rt::snap::Archive& a, T& o);
};

class Host {
public:
	explicit Host(HostConfig cfg = {});
	~Host();
	Host(const Host&) = delete;
	Host& operator=(const Host&) = delete;

	// dlopen the module and check its ABI. Returns false with error() set.
	bool load_module(const std::string& path);
	// Copy an ELF32 LE file's PT_LOAD segments into rt_mem (filesz bytes, then zeros up to
	// memsz: the bss); remembers the entry point, the segments and the file's SHA-256.
	bool load_elf(const std::string& path);
	bool load_elf_bytes(const std::vector<uint8_t>& bytes);
	// The module and ELF belong together: the module's elf_sha256 is the ELF's, the ELF entry
	// is an entry, and every entry lies in an executable PT_LOAD segment. run() calls it.
	bool check_pair();
	// Boot thread 1 at the ELF entry and run until a stop. Returns the reason.
	Stop run();

	// The learned entries (sorted by address) and their text in the facts format
	// ([[learned]] tables; rc-analyze merges them into facts.toml).
	std::vector<LearnedEntry> learned() const;
	std::string learned_facts() const;
	const SmcEvent& smc() const { return smc_; }
	bool is_code_page(uint32_t va) const;
	bool is_code_addr(uint32_t va, uint32_t size) const;  // inside an executable segment's bytes

	const std::string& error() const { return err_; }
	Stop stop_reason() const { return stop_; }
	int32_t exit_code() const { return exit_code_; }
	uint32_t miss_target() const { return miss_target_; }
	uint32_t miss_from() const { return miss_from_; }
	uint32_t fatal_pc() const { return fatal_pc_; }
	uint32_t fatal_code() const { return fatal_code_; }

	// ---- function overrides (translator 0.5.0, TRANSLATOR.md 4.11) ----
	// fn replaces the guest function at pc in every module this host loads that has an override
	// slot for pc (rc-codegen --override); it runs on the guest thread with c->pc = the guest's
	// return address and the host's FP mode, and returns 0 when it did the call (c->pc is then
	// the continuation) or nonzero to run the translated function after all (rc_abi.h). An empty
	// fn removes the override. Returns whether the current module has a slot for pc.
	using OverrideFn = std::function<int(RcEe* c, uint32_t depth)>;
	bool set_override(uint32_t pc, OverrideFn fn);
	bool override_bound(uint32_t pc) const;
	uint64_t override_calls(uint32_t pc) const;
	// From inside an override: runs the translated function at pc (its slot cleared meanwhile)
	// as a callee at depth + 1. Returns true when the guest returned to $ra (c->pc == $ra);
	// false when it unwound (c->pc carries RC_PC_UNWIND or another PC: pass it on).
	bool call_translated(RcEe* c, uint32_t pc, uint32_t depth);
	// The guest clock in cycles with the budget used so far charged (from guest-thread code).
	uint64_t clock_cycles() {
		sync();
		return time_.now();
	}
	const RcModule* module() const { return mod_; }

	RtMem* mem() { return mem_; }
	RcEe& ctx() { return c_; }
	rt::kernel::Kernel& kernel() { return *kernel_; }
	rt::time::TimeModel& time() { return time_; }
	rt::gif::GifUnit& gif() { return *gif_; }
	rt::vif::Vif& vif1() { return *vif1_; }
	rt::vu::Vu1& vu1() { return *vu1_; }
	// The VU1 module's function for a start at byte address byte_pc of the micro memory as it
	// is now (null without a module or a matching entry); what vu_start would run.
	// A tap on VU1's XGKICKs (each packet before rt_gif takes it); empty: none. For checks.
	std::function<void(const rt::gif::Qword* q, size_t n)> on_xgkick;
	// Called before every guest VU1 start (a VIF1 MSCAL*) with the program's byte address:
	// rt-boot --native-stage hands the guest VU1 what a replaced mesh left in it before a program
	// that reads it runs. Empty: none.
	std::function<void(uint32_t byte_pc)> before_vu1_start;
	// Called before a guest read of an EE timer register (0x10000000-0x10001fff), with the clock
	// synced to the reading instruction; the hook may charge the guest's budget (rt-boot
	// --render-model's frame end), and the read then sees the charged clock. Empty: none.
	std::function<void(RcEe* c, uint32_t addr)> before_timer_read;
	// Called before a guest write of an EE timer register, with the clock synced and the value to
	// be written (rt-boot --render-model: main's RCNT0 reset at the end of the vsync wait opens the
	// render phase's window). Empty: none.
	std::function<void(RcEe* c, uint32_t addr, uint64_t value)> before_timer_write;
	RcVu1Fn vu1_aot_fn(uint32_t byte_pc) {
		return cfg_.vu1_aot_count && vu1_->aot_usable() ? vu1_aot_lookup(byte_pc & 0x3ff8u) : nullptr;
	}
	const CountingSink& sink() const { return sink_; }
	// The counters; vu0_calls, vu0_aot_runs and vu0_direct_calls include the EE module's direct
	// VU0 calls (counted in the RcVu0Direct table, folded in here).
	const HostStats& stats() const {
		stats_view_ = stats_;
		stats_view_.vu0_direct_calls = direct_.calls;
		stats_view_.vu0_calls += direct_.calls;
		stats_view_.vu0_aot_runs += direct_.calls;
		return stats_view_;
	}
	// Syscall numbers rt_kernel does not serve (the low 8 bits, as the kernel decodes them),
	// with their call counts and the PC of the first call.
	struct UnknownSyscall {
		uint64_t calls = 0;
		uint32_t first_pc = 0;
	};
	const std::map<uint32_t, UnknownSyscall>& unknown_syscalls() const { return unknown_sc_; }
	RtDmac* dmac() { return dmac_; }
	// The IOP side (runtime/iop/README.md). The disc is inserted with cdvd().insert(), cards
	// with mc().SetCardDir(); iop().run() is the IOP's SIFCMD thread.
	rt::sif::Transport& sif() { return *sif_; }
	rt::sif::IopSifCmd& iop() { return *iop_; }
	rt::iop::IopHle& iop_hle() { return *hle_; }
	rt::cdvd::Drive& cdvd() { return *cd_; }
	rt::pad::Pad& pad() { return pad_; }
	rt::mc::Mc& mc() { return mc_; }
	RtIpu* ipu() { return ipu_; }
	uint32_t read32(uint32_t va) { return static_cast<uint32_t>(rt_mem_read(mem_, va, 4)); }
	// HostConfig::vu1_dump_dir: writes micro_<hash>.bin per micro image seen at a VU1 start and
	// manifest.txt (rc-vucodegen's input); returns a numbers-only summary (uploads, images,
	// starts) and the MPG upload list (address, size, FNV-1a 64 of the bytes, count).
	std::string write_vu1_dump();
	// HostConfig::vu0_dump_dir: the same for VU0 (vu0_micro_<hash>.bin, 4 KiB, and manifest.txt
	// for rc-vucodegen --vu0); the summary adds the VIF0 MPG list, the image changes that no
	// MPG explains (EE stores into micro memory) and the calls per start PC.
	std::string write_vu0_dump();
	// VU1 profile (rt-boot --vu1-profile, N12b): from vu1_profile_begin() on, per start PC: calls,
	// wall time of the start (translated code or rt_vu, XGKICK included) and of its XGKICKs
	// (rt_gif and the GS sink behind it), VU1 cycles, XGKICK qwords, and the VIF1 UNPACKs since
	// the previous start by format. vu1_profile_report() returns the table (numbers only) and
	// stops profiling.
	void vu1_profile_begin();
	std::string vu1_profile_report();
	// VU1 capture (rt-boot --vu1-capture, N12b): from vu1_capture_begin(dir) to
	// vu1_capture_end(), every VU1 start is appended to dir/calls.bin (Vu1CaptureHeader, the
	// register file and the 16 KiB data memory before and after, then each XGKICK as a u32 qword
	// count and its qwords); dir/micro.bin is the micro memory at the first start. Game-derived:
	// keep dir outside every work tree. false when the files cannot be opened.
	bool vu1_capture_begin(const std::string& dir);
	void vu1_capture_end();
	// VU0 capture (rt-boot --vu0-capture, N12b-2): from vu0_capture_begin(dir) to
	// vu0_capture_end(), every VU0 micro call (VCALLMS/VCALLMSR) is appended to dir/calls.bin
	// (Vu0CaptureHeader, the register file before and after); the data and micro memories go to
	// dir/data.bin and dir/micro.bin (4 KiB records) when they change. Direct calls are off
	// meanwhile, so every call goes through the host. Game-derived: keep dir outside every work
	// tree. false when the files cannot be opened.
	bool vu0_capture_begin(const std::string& dir);
	void vu0_capture_end();
	// The state dump (rt-boot's SIGINFO/SIGUSR1 and no-progress dumps; host README "State
	// dump"): VBLANK and cycle counts, misses and ended threads, every EE thread (state, wait
	// object, PC/RA, priority, wakeup count), semaphores with waiters, INTC, alarms, DMAC
	// channels and MFIFO, VIF0/VIF1/GIF/GS status, the IOP's SIF queue and the last syscalls.
	// Numbers only. Call it from the guest thread between dispatches (on_checkpoint).
	std::string state_dump();
	// The thread a dispatch miss ended last (0: none; MissPolicy::EndThread).
	int last_ended_thread() const { return ended_thread_; }

	// ---- the in-process machine snapshot (O3d: online play's next opponent starts from the state
	// both machines had at VS character select, without a boot) ----
	// The whole machine: main RAM and the other memories, the EE context, the kernel, the clock, the
	// DMAC, GIF, VIF0/1, VU0/1, IPU, the SIF, the IOP side (SIFCMD, the HLE servers, the drive, the
	// pad and the card) as copies of their objects, for this Host and this process only. Taken from
	// on_checkpoint outside an interrupt handler (null otherwise: in_handler, a pending exec).
	struct Snapshot;
	std::shared_ptr<const Snapshot> save_state();
	// The same into `reuse` when this is its only owner (a ring of snapshots, the rollback study's
	// --rollback-bench): its memories and objects are assigned in place, no allocation; else a new one.
	std::shared_ptr<const Snapshot> save_state(std::shared_ptr<const Snapshot> reuse);
	// Back to `s`: every copy is assigned back, the VU translated-code caches are dropped and the
	// guest code running now unwinds, so that the dispatcher resumes at the saved PC. From
	// on_checkpoint outside an interrupt handler; false otherwise. The counters (stats()) go on.
	bool load_state(const Snapshot& s);
	// The incremental snapshot ring (HostConfig::track_ram): as save_state(reuse), but main RAM is not copied: the ring
	// (PageRing, `slots` snapshots, made at the first call) keeps the pages written since its
	// previous snapshot. load_state takes such a snapshot while the ring still holds it (the newest
	// `slots`; a load drops the ones after it) and is refused otherwise. A whole snapshot's load
	// empties the ring (the next ring save copies all of RAM again). Null without track_ram.
	std::shared_ptr<const Snapshot> save_state_ring(std::shared_ptr<const Snapshot> reuse, size_t slots = 8);
	bool ring_holds(const Snapshot& s) const;
	// O5c: the ring forgets its snapshots and stops tracking RAM (the session left rollback); the next
	// ring save copies all of RAM again. Needs the memory quiet (no other thread writing it).
	void ring_reset();
	const PageRing* ring() const { return ring_.get(); }
	bool tracks_ram() const { return ram_track_ != nullptr; }
	const rt::os::WriteTrack* ram_track() const { return ram_track_.get(); }
	// O3g: a snapshot as bytes (the VS-select snapshot file; rt_snap.hpp, snap_file.cpp): everything a
	// load assigns except host pointers and callbacks. read_state fills a fresh copy of this Host's
	// state (save_state's conditions; false with *err otherwise, or when the bytes do not fit this
	// build: another table of servers, handlers or devices).
	void write_state(const Snapshot& s, rt::snap::Archive& a) const;
	std::shared_ptr<const Snapshot> read_state(rt::snap::Archive& a, std::string* err);
	// What the state hash reads (rt-boot's state_hash.h) in a snapshot: its memories, its IOP RAM,
	// its EE context and its clock.
	static RtMem* snapshot_mem(const Snapshot& s);
	static const uint8_t* snapshot_iop_ram(const Snapshot& s);
	static const RcEe& snapshot_ctx(const Snapshot& s);
	static uint64_t snapshot_now(const Snapshot& s);
	struct SyscallRec {
		uint64_t vblank = 0;
		uint32_t num = 0, pc = 0, a0 = 0, a1 = 0, a2 = 0, a3 = 0;
		int thread = 0;
	};
	static constexpr size_t kSyscallRing = 64;

private:
	struct Api;  // the RcHostApi entries (host.cpp)
	friend struct Api;
	struct VuBridge;  // rt_vu's VuHost: XGKICK to PATH1, XTOP/XITOP from VIF1 (host.cpp)
	friend struct VuBridge;

	void vu_start(int unit, rt::vif::Start kind, uint32_t pc);
	void vu_start_run(uint32_t bpc);    // the AOT or interpreter run of vu_start
	struct Vu1Prof {
		uint64_t calls = 0, ns = 0, kick_ns = 0, kicks = 0, kick_qw = 0, cycles = 0, unpacks = 0;
		uint64_t unpack_qw[32] = {};    // by UNPACK command & 0x1f (m, vn, vl)
	};
	struct Vu0Prof {
		uint64_t calls = 0, ns = 0, cycles = 0;
	};
	std::map<uint64_t, Vu0Prof> prof0_;  // VU0 by (start byte PC << 32 | RcEe::xfer_from)
	void vu0_run(uint32_t bpc);         // the AOT or interpreter run of vu0_call
	bool prof_on_ = false;
	std::map<uint32_t, Vu1Prof> prof_;  // by start byte PC
	uint64_t prof_pending_unpack_qw_[32] = {}, prof_pending_unpacks_ = 0, prof_kick_ns_ = 0;
	uint64_t prof_kick_qw_ = 0, prof_kicks_ = 0;
	std::FILE* cap_ = nullptr;          // vu1_capture_begin's calls.bin
	std::string cap_dir_;
	bool cap_micro_written_ = false;
	std::vector<uint8_t> cap_kicks_;    // XGKICKs of the start being captured
	uint32_t cap_nkicks_ = 0;
	uint64_t cap_index_ = 0;
	std::vector<uint8_t> cap_before_;   // registers and data memory at the start
	std::FILE* cap0_ = nullptr;         // vu0_capture_begin's calls.bin, data.bin, micro.bin
	std::FILE* cap0_data_ = nullptr;
	std::FILE* cap0_micro_ = nullptr;
	std::vector<uint8_t> cap0_last_data_, cap0_last_micro_;
	uint32_t cap0_data_id_ = 0, cap0_micro_id_ = 0;
	uint64_t cap0_index_ = 0;
	void vu0_capture_call(RcEe* c, uint32_t bpc);  // the run of vu0_call while capturing
	void vu_slice();                    // run VU1 up to cfg_.vu_slice cycles
	void pump_vu();                     // continue a running VU1, then let VIF1 and the DMAC go on
	RcVu1Fn vu1_aot_lookup(uint32_t byte_pc);
	void vu1_dump_start(uint32_t byte_pc);
	void vu1_dump_mpg(uint32_t addr, uint32_t bytes);
	uint64_t vu1_gen_ = 1;              // bumped by every VU1 MPG upload
	struct AotSlot {
		uint64_t gen = 0;
		RcVu1Fn fn = nullptr;
	};
	std::vector<AotSlot> aot_slots_;    // per start pair: the verified function for vu1_gen_
	std::multimap<uint32_t, const RcVu1Entry*> aot_by_pc_;
	uint64_t dump_gen_ = 0, dump_img_ = 0;
	std::map<uint64_t, std::vector<uint8_t>> dump_images_;
	std::map<uint64_t, std::set<uint32_t>> dump_starts_;
	std::map<std::tuple<uint32_t, uint32_t, uint64_t>, uint64_t> dump_mpg_;
	// VU0 micro mode AOT and dump.
	RcVu1Fn vu0_aot_lookup(uint32_t byte_pc);
	void vu0_dump_start(uint32_t byte_pc);
	// VU0 micro memory's generation: bumped by every VIF0 MPG upload and every EE store into
	// it (the slow path: VU memory has no vtab page), which also clears direct_.fn.
	uint64_t vu0_gen_ = 1;
	void vu0_code_changed();
	struct Aot0Slot {
		uint64_t gen = 0;               // vu0_gen_ the lookup was made for
		RcVu1Fn fn = nullptr;           // the verified function at that generation, or none
	};
	std::vector<Aot0Slot> aot0_slots_;  // per start pair
	std::multimap<uint32_t, const RcVu1Entry*> aot0_by_pc_;
	std::vector<uint8_t> dump0_last_;   // the micro image at the previous call (dump mode)
	uint64_t dump0_gen_ = 0, dump0_img_ = 0, dump0_unexplained_ = 0;
	std::map<uint64_t, std::vector<uint8_t>> dump0_images_;
	std::map<uint64_t, std::map<uint32_t, uint64_t>> dump0_starts_;  // image -> pc -> calls
	std::map<std::tuple<uint32_t, uint32_t, uint64_t>, uint64_t> dump0_mpg_;

	struct Override {
		Host* host = nullptr;
		uint32_t pc = 0;
		OverrideFn fn;
		RcOverride* slot = nullptr;     // in the current module, or NULL
		uint64_t calls = 0;
	};
	std::map<uint32_t, std::unique_ptr<Override>> overrides_;
	void bind_overrides();              // after every module load
	static int override_entry(RcEe* c, uint32_t depth, void* user);

	void sync();                        // charge the budget used since the last host call
	void set_budget(int64_t b);
	int64_t cap() const;                // 0 when an interrupt is deliverable, else min(quantum, deadline)
	void recap();                       // lower the budget to cap() after a host call
	void halt(Stop why);
	bool resumable(uint32_t pc) const;  // the module's entry table
	void dispatch_loop(bool nested);
	void build_vtab();
	void protect_code();                // vtab_w = NULL on every mirror of a code page
	void make_kernel();
	void write_args(uint32_t at, const std::vector<std::string>& argv, uint32_t& argv_ptr);
	void on_miss(RcEe* c, uint32_t target, uint32_t from, uint32_t kind);
	void on_smc(RcEe* c, uint32_t a, uint32_t size, uint64_t v);
	bool load_exec(RcEe* c);            // the LoadExecPS2 syscall (sets up pending_exec_)
	bool do_exec();                     // at depth 0: replace module, ELF, kernel
	void boot(const std::vector<std::string>& argv);
	void reset_ctx();
	void pump_iop();                    // the IOP's SIFCMD thread: process what the EE sent
	bool host_syscall(RcEe* c, uint32_t num);  // the SIF syscalls and the kernel-patch calls

	struct Seg {
		uint32_t vaddr, memsz, flags;
	};
	HostConfig cfg_;
	mutable HostStats stats_view_;      // stats(): stats_ with the direct VU0 calls folded in
	RtMem* mem_ = nullptr;
	std::unique_ptr<rt::os::WriteTrack> ram_track_;  // O5b: main RAM's block (track_ram); outlives mem_
	std::unique_ptr<PageRing> ring_;                 // O5b: made by save_state_ring
	bool save_objects(Snapshot& s, bool reuse);      // everything save_state copies but rt_mem
	RtDmac* dmac_ = nullptr;
	rt::time::TimeModel time_;
	CountingSink sink_;
	std::unique_ptr<rt::gif::GsPrivRegs> gs_;
	std::unique_ptr<rt::gif::GifUnit> gif_;
	std::shared_ptr<void> gif_observed_;  // gif_accept_observed's user (HostConfig::on_gif_dma)
	std::unique_ptr<rt::vif::BasicHost> vif_host_;
	std::unique_ptr<rt::vif::Vif> vif0_, vif1_;
	std::unique_ptr<VuBridge> vu_host_;
	std::unique_ptr<rt::vu::Vu1> vu1_;
	rt::vu::VuHost vu0_host_;           // VU0 micro mode: no XGKICK, no VIF registers
	std::unique_ptr<rt::vu::Vu1> vu0_;  // rt_vu's interpreter in place on VU0's memories and vu0_ctx_
	RcEe* vu0_ctx_ = nullptr;           // the EE context whose vu0 is VU0's register file
	// VU0's pipeline state (Q, P, deferred flags, cycles) between calls, the argument of every
	// translated VU0 function (Vu1::run_aot_on) and of the EE module's direct calls.
	RcVu1Aot vu0s_{};
	// The direct-call table the EE module reads through RcHostApi::vu0_direct (rc_abi.h). Armed
	// (ctx set) only while Tier C's FP mode is held for VU0 (fp_live_); every host entry from
	// generated code gives the FP mode back first (fp_leave), which disarms it.
	RcVu0Direct direct_{};
	bool fp_live_ = false;
	uint64_t fp_saved_ = 0;             // the host's FP mode while fp_live_
	void fp_enter() {
		if (!fp_live_) {
			fp_saved_ = rt::vu::Vu1::fp_mode_enter();
			fp_live_ = true;
		}
	}
	void fp_leave() {
		if (fp_live_) {
			rt::vu::Vu1::fp_mode_leave(fp_saved_);
			fp_live_ = false;
			direct_.ctx = nullptr;
		}
	}
	void vu0_call(RcEe* c, uint32_t pc_index);  // VCALLMS/VCALLMSR: run to the E bit
	void vu0_resume(RcEe* c);           // RcVu0Direct::resume
	rt::vif::DmacPort port_;
	RtDmacDevice vif_dev_{};
	std::unique_ptr<rt::kernel::Kernel> kernel_;
	std::unique_ptr<rt::sif::Transport> sif_;
	std::unique_ptr<rt::sif::IopSifCmd> iop_;
	std::unique_ptr<rt::cdvd::Drive> cd_;
	rt::pad::Pad pad_;
	rt::mc::Mc mc_;
	std::unique_ptr<rt::iop::IopHle> hle_;
	RtIpu* ipu_ = nullptr;
	bool ipu_kick_ = false;             // IPU output became ready inside a DMAC callback
	void run_dmac();                    // rt_dmac_run, again while the IPU asks for it

	RcHostApi api_{};
	RcEe c_{};
	std::vector<uint8_t*> vtab_r_, vtab_w_;
	void* dl_ = nullptr;
	const RcModule* mod_ = nullptr;
	uint32_t entry_ = 0;
	std::vector<Seg> segs_;
	uint8_t elf_sha_[32]{};
	std::vector<bool> code_page_;       // per physical 4 KiB RAM page
	std::map<uint32_t, LearnedEntry> learned_;
	std::map<uint32_t, UnknownSyscall> unknown_sc_;
	std::map<uint32_t, uint32_t> sif_sreg_;  // the kernel's software SIF registers (0x80000000 + n)
	uint32_t sif_dma_id_ = 0;
	SmcEvent smc_;
	bool exec_pending_ = false, elf_loaded_ = false;
	uint32_t args_argc_ = 0;
	ExecImage exec_img_;
	std::vector<std::string> exec_argv_;

	SyscallRec sc_ring_[kSyscallRing]{};
	uint64_t sc_ring_n_ = 0;
	int ended_thread_ = 0;
	int64_t last_budget_ = 0;
	Stop stop_ = Stop::None;
	int32_t exit_code_ = 0;
	uint32_t miss_target_ = 0, miss_from_ = 0, fatal_pc_ = 0, fatal_code_ = 0;
	std::string err_;
	HostStats stats_;
};

const char* stop_name(Stop s);

}  // namespace rt::host
