// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_vu_gpu, VU0 micro mode (an experiment): a batch
// of VU0 micro calls (VCALLMS/VCALLMSR) on the GPU, one call per thread, running
// rc-vucodegen --vu0 --gpu's code over include/rc_vu1_gpu.h with VU0's 4 KiB data memory.
//
// A call is independent of the others when the program's live-in registers are all set by the
// EE before the call (TTT's skinning: the vertex's inputs and the frame's matrices), so a whole
// VBLANK of calls is one dispatch. What crosses the CPU-GPU boundary is chosen by slot lists:
// a register file is 41 qwords (VF0-31, ACC, then VI0-31 four to a qword, rc_abi.h's RcVu0 order);
// each call uploads its in_slots and reads back its out_slots, the other slots come from one
// base file. With every slot in both lists the batch moves whole register files (the check);
// with the live-in and live-out slots only it moves what the runtime would move.
//
// Data memory: images of 4 KiB that calls share by index (read-only programs: many calls per
// image), or one per call (a program that stores, the ctest). Images are read back after the
// run. Backend-neutral; Metal is vu0_gpu_metal.mm.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "rc_abi.h"

namespace rt::vugpu {

inline constexpr uint32_t kVu0DataBytes = 4096;
inline constexpr uint32_t kRegSlots = 41;  // sizeof(RcVu0) / 16

struct Vu0Call {
	uint32_t entry_pc = 0;  // byte address
	uint64_t hash = 0;      // rc_vu1_code_hash of the entry's pairs (selects the function)
	uint32_t image = 0;     // the data memory image it runs on
};

struct Vu0Batch {
	std::vector<Vu0Call> calls;
	std::vector<uint8_t> images;     // kVu0DataBytes each
	RcVu0 base{};                    // the slots not in in_slots
	std::vector<uint8_t> in_slots;   // register slots uploaded per call (0-40)
	std::vector<uint8_t> out_slots;  // register slots read back per call
	std::vector<uint32_t> in;        // calls.size() * in_slots.size() qwords (4 words each)
};

struct Vu0Results {
	std::vector<int32_t> ret;        // RC_VU1_END, RC_VU1_EXIT, RC_VU1_GPU_NONE (2), per call
	std::vector<uint32_t> cycles;    // VU0 cycles of the call
	std::vector<uint32_t> out;       // calls.size() * out_slots.size() qwords
	std::vector<uint8_t> images;     // the images after the run
};

struct Vu0Timing {
	double gpu_ms = 0;       // command buffer GPUStartTime..GPUEndTime
	double upload_ms = 0;    // CPU: the batch into the shared buffers
	double wall_ms = 0;      // CPU: encode, commit, wait
	double readback_ms = 0;  // CPU: results out of the shared buffers
};

class Vu0Backend {
public:
	virtual ~Vu0Backend() = default;
	virtual const char* name() const = 0;
	// helper: include/rc_vu1_gpu.h; module: rc-vucodegen --vu0 --gpu's output (it defines
	// rc_vu0_gpu_call). The backend defines RC_VU1_DMASK 0xff0u first. false and *err on error.
	virtual bool compile(const std::string& helper, const std::string& module, std::string* err) = 0;
	virtual bool run(const Vu0Batch& batch, Vu0Results* out, Vu0Timing* t, std::string* err) = 0;
};

// nullptr where the platform has no such backend.
std::unique_ptr<Vu0Backend> make_metal_vu0_backend();

// Register slot k of a register file (16 bytes).
inline const uint32_t* reg_slot(const RcVu0& r, uint32_t k) { return reinterpret_cast<const uint32_t*>(&r) + 4u * k; }
inline uint32_t* reg_slot(RcVu0& r, uint32_t k) { return reinterpret_cast<uint32_t*>(&r) + 4u * k; }

}  // namespace rt::vugpu
