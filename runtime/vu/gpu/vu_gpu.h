// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_vu_gpu: VU1 programs on the GPU (an experiment).
// One VU1 start (MSCAL) per GPU thread, each on its own copy of the registers and the 16 KiB
// data memory, running rc-vucodegen --gpu's code over include/rc_vu1_gpu.h. The interface is
// backend-neutral: a backend compiles the source (the helper header, the generated module and
// its own kernel entry) and runs a batch of jobs. Metal is the first backend
// (vu_gpu_metal.mm); a D3D12 or Vulkan one implements the same class.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "rc_abi.h"

namespace rt::vugpu {

inline constexpr uint32_t kDataBytes = 16384;

struct Job {
	uint32_t entry_pc = 0;   // byte address
	uint64_t hash = 0;       // rc_vu1_code_hash of the entry's pairs (selects the function)
	uint32_t top = 0, itop = 0;
	RcVu0 regs{};            // the register file at the start
	const uint8_t* data = nullptr;  // kDataBytes of VU1 data memory at the start
};

struct Result {
	int ret = -1;            // RC_VU1_END, RC_VU1_EXIT, RC_VU1_GPU_NONE (2)
	RcVu0 regs{};
	std::vector<uint8_t> data;       // kDataBytes after the run
	std::vector<uint32_t> kicks;     // per XGKICK: qword count, then the qwords (4 words each)
	uint32_t cycles = 0, nkicks = 0;
	bool kick_overflow = false;
};

// A lifted vertex loop: one GPU thread per loop iteration. regs: the register file when
// the loop is entered; base, out, n: the loop's input and output qword addresses and count; call:
// which data memory image (the start's) it reads.
struct LiftStrip {
	RcVu0 regs{};
	uint32_t call = 0, base = 0, out = 0, n = 0;
};

struct Timing {
	double gpu_ms = 0;       // command buffer GPUStartTime..GPUEndTime
	double upload_ms = 0;    // CPU: jobs into the shared buffers
	double wall_ms = 0;      // CPU: encode, commit, wait
	double readback_ms = 0;  // CPU: results out of the shared buffers
};

class Backend {
public:
	virtual ~Backend() = default;
	virtual const char* name() const = 0;
	// helper: include/rc_vu1_gpu.h; module: rc-vucodegen --gpu's output. false and *err on error.
	virtual bool compile(const std::string& helper, const std::string& module, std::string* err) = 0;
	// kick_words: the XGKICK area per thread, in 32-bit words.
	virtual bool run(const std::vector<Job>& jobs, uint32_t kick_words, std::vector<Result>* out, Timing* t,
	                 std::string* err) = 0;
	// A lifted loop: lift defines rc_lift_vertex(s, base, out, n, k, o), which writes the 12 words
	// (three qwords) of iteration k's output to o. out: 12 words per iteration, strip by strip.
	virtual bool compile_lift(const std::string& helper, const std::string& lift, std::string* err) = 0;
	virtual bool run_lift(const std::vector<LiftStrip>& strips, const std::vector<const uint8_t*>& call_data,
	                      std::vector<uint32_t>* out, Timing* t, std::string* err) = 0;
};

// nullptr where the platform has no such backend.
std::unique_ptr<Backend> make_metal_backend();

}  // namespace rt::vugpu
