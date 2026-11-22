// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_vu_gpu's Metal backend: the source compiled at run time (no Metal toolchain needed), one
// thread per job, shared (unified memory) buffers, GPU time from the command buffer.
#include "vu_gpu.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <chrono>
#include <cstring>

namespace rt::vugpu {
namespace {

// The kernel entry, after the helper header and the module. RcVu1GIn / RcVu1GOut match In / Out
// below (688 bytes each).
const char* const kEntry = R"MSL(
struct RcVu1GIn { RcVu1GRegs r; uint entry_pc, hash_lo, hash_hi, top, itop, budget, pad0, pad1; };
struct RcVu1GOut { RcVu1GRegs r; int ret; uint cycles, kicks, kick_used, kick_overflow, pad0, pad1, pad2; };
kernel void rc_vu1_gpu_main(device const RcVu1GIn *in [[buffer(0)]], device RcVu1GOut *out [[buffer(1)]],
                            device uint *mem [[buffer(2)]], device uint *kick [[buffer(3)]],
                            constant uint2 &nk [[buffer(4)]], uint id [[thread_position_in_grid]])
{
	if (id >= nk.x) return;
	RcVu1G s;
	s.r = in[id].r;
	s.cycles = 0u; s.budget_end = in[id].budget; s.pairs = 0u; s.q_stalls = 0u; s.p_stalls = 0u;
	s.q_pending = 0u; s.q_left = 0u; s.q_status = 0u; s.p_pending = 0u; s.p_left = 0u;
	s.pend_w = uint4(0u); s.pend_stk = uint4(0u); s.pend_dest = 0u; s.pend_valid = 0u;
	s.top = in[id].top; s.itop = in[id].itop;
	s.mem = mem + id * 4096u;
	s.kick = kick + id * nk.y;
	s.kick_used = 0u; s.kick_cap = nk.y; s.kicks = 0u; s.kick_overflow = 0u;
	const int ret = rc_vu1_gpu_call(s, in[id].entry_pc, in[id].hash_lo, in[id].hash_hi);
	if (ret == RC_VU1_END) rc_vu1_flush_flags(s);
	out[id].r = s.r;
	out[id].ret = ret;
	out[id].cycles = s.cycles;
	out[id].kicks = s.kicks;
	out[id].kick_used = s.kick_used;
	out[id].kick_overflow = s.kick_overflow;
}
)MSL";

const char* const kLiftEntry = R"MSL(
struct RcLiftStrip { RcVu1GRegs r; uint call, base, out, n, pad0, pad1, pad2, pad3; };
kernel void rc_lift_main(device const RcLiftStrip *strips [[buffer(0)]], device const uint2 *tv [[buffer(1)]],
                         device uint *mem [[buffer(2)]], device uint *outv [[buffer(3)]],
                         constant uint &n [[buffer(4)]], uint id [[thread_position_in_grid]])
{
	if (id >= n) return;
	const uint si = tv[id].x, k = tv[id].y;
	RcVu1G s;
	s.r = strips[si].r;
	s.cycles = 0u; s.budget_end = 0xffffffffu; s.pairs = 0u; s.q_stalls = 0u; s.p_stalls = 0u;
	s.q_pending = 0u; s.q_left = 0u; s.q_status = 0u; s.p_pending = 0u; s.p_left = 0u;
	s.pend_w = uint4(0u); s.pend_stk = uint4(0u); s.pend_dest = 0u; s.pend_valid = 0u;
	s.top = 0u; s.itop = 0u;
	s.mem = mem + strips[si].call * 4096u;
	s.kick = outv; s.kick_used = 0u; s.kick_cap = 0u; s.kicks = 0u; s.kick_overflow = 0u;
	rc_lift_vertex(s, strips[si].base, strips[si].out, strips[si].n, k, outv + id * 12u);
}
)MSL";

struct alignas(16) LiftIn {
	RcVu0 r;
	uint32_t call, base, out, n, pad0, pad1, pad2, pad3;
};
static_assert(sizeof(LiftIn) == 688, "lift struct");

struct alignas(16) In {
	RcVu0 r;
	uint32_t entry_pc, hash_lo, hash_hi, top, itop, budget, pad0, pad1;
};
struct alignas(16) Out {
	RcVu0 r;
	int32_t ret;
	uint32_t cycles, kicks, kick_used, kick_overflow, pad0, pad1, pad2;
};
static_assert(sizeof(RcVu0) == 656, "RcVu0 layout");
static_assert(sizeof(In) == 688 && sizeof(Out) == 688, "kernel structs");

double ms_since(std::chrono::steady_clock::time_point t0) {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

class MetalBackend final : public Backend {
public:
	MetalBackend() {
		dev_ = MTLCreateSystemDefaultDevice();
		if (dev_) queue_ = [dev_ newCommandQueue];
	}
	const char* name() const override { return "metal"; }
	bool ok() const { return dev_ != nil && queue_ != nil; }

	bool compile(const std::string& helper, const std::string& module, std::string* err) override {
		return build(helper + "\n" + module + "\n" + kEntry, "rc_vu1_gpu_main", &pso_, err);
	}
	bool compile_lift(const std::string& helper, const std::string& lift, std::string* err) override {
		return build(helper + "\n" + lift + "\n" + kLiftEntry, "rc_lift_main", &lift_pso_, err);
	}

	bool build(const std::string& src, const char* entry, id<MTLComputePipelineState> __strong* pso, std::string* err) {
		@autoreleasepool {
			MTLCompileOptions* opt = [[MTLCompileOptions alloc] init];
			opt.languageVersion = MTLLanguageVersion2_4;
			// No fast math: the RZ corrections need IEEE operations in the written order.
			if (@available(macOS 15.0, *)) {
				opt.mathMode = MTLMathModeSafe;
			} else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
				opt.fastMathEnabled = NO;
#pragma clang diagnostic pop
			}
			NSError* e = nil;
			NSString* s = [[NSString alloc] initWithBytes:src.data() length:src.size() encoding:NSUTF8StringEncoding];
			id<MTLLibrary> lib = [dev_ newLibraryWithSource:s options:opt error:&e];
			if (!lib) {
				if (err) *err = e ? [[e localizedDescription] UTF8String] : "compile failed";
				return false;
			}
			id<MTLFunction> fn = [lib newFunctionWithName:@(entry)];
			*pso = fn ? [dev_ newComputePipelineStateWithFunction:fn error:&e] : nil;
			if (!*pso) {
				if (err) *err = e ? [[e localizedDescription] UTF8String] : "no pipeline";
				return false;
			}
			return true;
		}
	}

	bool run(const std::vector<Job>& jobs, uint32_t kick_words, std::vector<Result>* out, Timing* t,
	         std::string* err) override {
		@autoreleasepool {
			const uint32_t n = uint32_t(jobs.size());
			if (!pso_ || n == 0) {
				if (err) *err = "not compiled or no jobs";
				return false;
			}
			const auto t0 = std::chrono::steady_clock::now();
			id<MTLBuffer> bin = [dev_ newBufferWithLength:sizeof(In) * n options:MTLResourceStorageModeShared];
			id<MTLBuffer> bout = [dev_ newBufferWithLength:sizeof(Out) * n options:MTLResourceStorageModeShared];
			id<MTLBuffer> bmem = [dev_ newBufferWithLength:size_t(kDataBytes) * n options:MTLResourceStorageModeShared];
			id<MTLBuffer> bkick = [dev_ newBufferWithLength:size_t(kick_words) * 4u * n options:MTLResourceStorageModeShared];
			if (!bin || !bout || !bmem || !bkick) {
				if (err) *err = "buffer allocation failed";
				return false;
			}
			auto* in = static_cast<In*>([bin contents]);
			auto* mem = static_cast<uint8_t*>([bmem contents]);
			for (uint32_t i = 0; i < n; ++i) {
				const Job& j = jobs[i];
				std::memset(&in[i], 0, sizeof(In));
				in[i].r = j.regs;
				in[i].entry_pc = j.entry_pc;
				in[i].hash_lo = uint32_t(j.hash);
				in[i].hash_hi = uint32_t(j.hash >> 32);
				in[i].top = j.top;
				in[i].itop = j.itop;
				in[i].budget = 1u << 30;
				std::memcpy(mem + size_t(i) * kDataBytes, j.data, kDataBytes);
			}
			const uint32_t nk[2] = {n, kick_words};
			const auto t1 = std::chrono::steady_clock::now();
			if (t) t->upload_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
			id<MTLCommandBuffer> cb = [queue_ commandBuffer];
			id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
			[enc setComputePipelineState:pso_];
			[enc setBuffer:bin offset:0 atIndex:0];
			[enc setBuffer:bout offset:0 atIndex:1];
			[enc setBuffer:bmem offset:0 atIndex:2];
			[enc setBuffer:bkick offset:0 atIndex:3];
			[enc setBytes:nk length:sizeof nk atIndex:4];
			const NSUInteger w = pso_.threadExecutionWidth;
			[enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(w, 1, 1)];
			[enc endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			if (t) {
				t->wall_ms = ms_since(t1);
				t->gpu_ms = ([cb GPUEndTime] - [cb GPUStartTime]) * 1000.0;
			}
			if (cb.status != MTLCommandBufferStatusCompleted) {
				if (err) *err = cb.error ? [[cb.error localizedDescription] UTF8String] : "command buffer failed";
				return false;
			}
			const auto t2 = std::chrono::steady_clock::now();
			const auto* o = static_cast<const Out*>([bout contents]);
			const auto* kick = static_cast<const uint32_t*>([bkick contents]);
			out->assign(n, Result{});
			for (uint32_t i = 0; i < n; ++i) {
				Result& r = (*out)[i];
				r.ret = o[i].ret;
				r.regs = o[i].r;
				r.cycles = o[i].cycles;
				r.nkicks = o[i].kicks;
				r.kick_overflow = o[i].kick_overflow != 0;
				r.data.assign(mem + size_t(i) * kDataBytes, mem + size_t(i + 1) * kDataBytes);
				const uint32_t used = std::min(o[i].kick_used, kick_words);
				r.kicks.assign(kick + size_t(i) * kick_words, kick + size_t(i) * kick_words + used);
			}
			if (t) t->readback_ms = ms_since(t2);
			return true;
		}
	}

	bool run_lift(const std::vector<LiftStrip>& strips, const std::vector<const uint8_t*>& call_data,
	              std::vector<uint32_t>* out, Timing* t, std::string* err) override {
		@autoreleasepool {
			if (!lift_pso_ || strips.empty()) {
				if (err) *err = "lift not compiled or no strips";
				return false;
			}
			const auto t0 = std::chrono::steady_clock::now();
			std::vector<uint32_t> tv;
			for (size_t i = 0; i < strips.size(); ++i)
				for (uint32_t k = 0; k < strips[i].n; ++k) {
					tv.push_back(uint32_t(i));
					tv.push_back(k);
				}
			const uint32_t n = uint32_t(tv.size() / 2);
			id<MTLBuffer> bs = [dev_ newBufferWithLength:sizeof(LiftIn) * strips.size() options:MTLResourceStorageModeShared];
			id<MTLBuffer> btv = [dev_ newBufferWithBytes:tv.data() length:tv.size() * 4 options:MTLResourceStorageModeShared];
			id<MTLBuffer> bmem = [dev_ newBufferWithLength:size_t(kDataBytes) * call_data.size() options:MTLResourceStorageModeShared];
			id<MTLBuffer> bout = [dev_ newBufferWithLength:size_t(n) * 48u options:MTLResourceStorageModeShared];
			auto* in = static_cast<LiftIn*>([bs contents]);
			for (size_t i = 0; i < strips.size(); ++i) {
				std::memset(&in[i], 0, sizeof(LiftIn));
				in[i].r = strips[i].regs;
				in[i].call = strips[i].call;
				in[i].base = strips[i].base;
				in[i].out = strips[i].out;
				in[i].n = strips[i].n;
			}
			auto* mem = static_cast<uint8_t*>([bmem contents]);
			for (size_t c = 0; c < call_data.size(); ++c) std::memcpy(mem + c * kDataBytes, call_data[c], kDataBytes);
			const auto t1 = std::chrono::steady_clock::now();
			if (t) t->upload_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
			id<MTLCommandBuffer> cb = [queue_ commandBuffer];
			id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
			[enc setComputePipelineState:lift_pso_];
			[enc setBuffer:bs offset:0 atIndex:0];
			[enc setBuffer:btv offset:0 atIndex:1];
			[enc setBuffer:bmem offset:0 atIndex:2];
			[enc setBuffer:bout offset:0 atIndex:3];
			[enc setBytes:&n length:sizeof n atIndex:4];
			[enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(lift_pso_.threadExecutionWidth, 1, 1)];
			[enc endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			if (t) {
				t->wall_ms = ms_since(t1);
				t->gpu_ms = ([cb GPUEndTime] - [cb GPUStartTime]) * 1000.0;
			}
			if (cb.status != MTLCommandBufferStatusCompleted) {
				if (err) *err = cb.error ? [[cb.error localizedDescription] UTF8String] : "command buffer failed";
				return false;
			}
			const auto t2 = std::chrono::steady_clock::now();
			const auto* o = static_cast<const uint32_t*>([bout contents]);
			out->assign(o, o + size_t(n) * 12u);
			if (t) t->readback_ms = ms_since(t2);
			return true;
		}
	}

private:
	id<MTLComputePipelineState> lift_pso_ = nil;
	id<MTLDevice> dev_ = nil;
	id<MTLCommandQueue> queue_ = nil;
	id<MTLComputePipelineState> pso_ = nil;
};

}  // namespace

std::unique_ptr<Backend> make_metal_backend() {
	auto b = std::make_unique<MetalBackend>();
	if (!b->ok()) return nullptr;
	return b;
}

}  // namespace rt::vugpu
