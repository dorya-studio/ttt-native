// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_vu_gpu's VU0 batch on Metal (vu0_gpu.h): the source compiled at run time, one thread per
// VU0 call, shared (unified memory) buffers kept between runs, GPU time from the command buffer.
#include "vu0_gpu.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace rt::vugpu {
namespace {

// The kernel entry, after the helper header and the module. A call: entry, hash, image; cfg:
// calls, in slots, out slots, whether each call has its own image (unused here: the image index
// says which). slots: the in slot list, then the out slot list.
const char* const kEntry = R"MSL(
struct RcVu0GCall { uint entry_pc, hash_lo, hash_hi, image; };
RC_GPU_FN uint4 rc_g_slot_get(thread const RcVu1GRegs &r, uint k)
{
	if (k < 32u) return r.vf[k];
	if (k == 32u) return r.acc;
	const uint b = (k - 33u) * 4u;
	return uint4(r.vi[b], r.vi[b + 1u], r.vi[b + 2u], r.vi[b + 3u]);
}
RC_GPU_FN void rc_g_slot_set(thread RcVu1GRegs &r, uint k, uint4 v)
{
	if (k < 32u) { r.vf[k] = v; return; }
	if (k == 32u) { r.acc = v; return; }
	const uint b = (k - 33u) * 4u;
	r.vi[b] = v.x; r.vi[b + 1u] = v.y; r.vi[b + 2u] = v.z; r.vi[b + 3u] = v.w;
}
kernel void rc_vu0_gpu_main(device const RcVu0GCall *calls [[buffer(0)]], device const RcVu1GRegs *base [[buffer(1)]],
                            device const uint4 *in [[buffer(2)]], device uint *images [[buffer(3)]],
                            device uint4 *outq [[buffer(4)]], device int2 *ret [[buffer(5)]],
                            constant uint4 &cfg [[buffer(6)]], constant uchar *slots [[buffer(7)]],
                            uint id [[thread_position_in_grid]])
{
	if (id >= cfg.x) return;
	RcVu1G s;
	s.r = base[0];
	for (uint k = 0u; k < cfg.y; ++k) rc_g_slot_set(s.r, uint(slots[k]), in[id * cfg.y + k]);
	s.cycles = 0u; s.budget_end = 0xffffffffu; s.pairs = 0u; s.q_stalls = 0u; s.p_stalls = 0u;
	s.q_pending = 0u; s.q_left = 0u; s.q_status = 0u; s.p_pending = 0u; s.p_left = 0u;
	s.pend_w = uint4(0u); s.pend_stk = uint4(0u); s.pend_dest = 0u; s.pend_valid = 0u;
	s.top = 0u; s.itop = 0u;
	s.mem = images + calls[id].image * 1024u;
	s.kick = images; s.kick_used = 0u; s.kick_cap = 0u; s.kicks = 0u; s.kick_overflow = 0u;
	const int r = rc_vu0_gpu_call(s, calls[id].entry_pc, calls[id].hash_lo, calls[id].hash_hi);
	if (r == RC_VU1_END) rc_vu1_flush_flags(s);
	for (uint k = 0u; k < cfg.z; ++k) outq[id * cfg.z + k] = rc_g_slot_get(s.r, uint(slots[cfg.y + k]));
	ret[id] = int2(r, int(s.cycles));
}
)MSL";

struct GCall {
	uint32_t entry_pc, hash_lo, hash_hi, image;
};
static_assert(sizeof(RcVu0) == 16u * kRegSlots, "RcVu0 layout");

double ms_since(std::chrono::steady_clock::time_point t0) {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

class MetalVu0 final : public Vu0Backend {
public:
	MetalVu0() {
		dev_ = MTLCreateSystemDefaultDevice();
		if (dev_) queue_ = [dev_ newCommandQueue];
	}
	const char* name() const override { return "metal"; }
	bool ok() const { return dev_ != nil && queue_ != nil; }

	bool compile(const std::string& helper, const std::string& module, std::string* err) override {
		@autoreleasepool {
			const std::string src = "#define RC_VU1_DMASK 0xff0u\n" + helper + "\n" + module + "\n" + kEntry;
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
			id<MTLFunction> fn = [lib newFunctionWithName:@"rc_vu0_gpu_main"];
			pso_ = fn ? [dev_ newComputePipelineStateWithFunction:fn error:&e] : nil;
			if (!pso_) {
				if (err) *err = e ? [[e localizedDescription] UTF8String] : "no pipeline";
				return false;
			}
			return true;
		}
	}

	// A shared buffer of at least n bytes, reused between runs.
	id<MTLBuffer> buf(id<MTLBuffer> __strong& b, size_t n) {
		n = std::max<size_t>(n, 16);
		if (!b || [b length] < n) b = [dev_ newBufferWithLength:n options:MTLResourceStorageModeShared];
		return b;
	}

	bool run(const Vu0Batch& bt, Vu0Results* out, Vu0Timing* t, std::string* err) override {
		@autoreleasepool {
			const uint32_t n = uint32_t(bt.calls.size());
			const uint32_t ni = uint32_t(bt.in_slots.size()), no = uint32_t(bt.out_slots.size());
			const size_t nimg = bt.images.size() / kVu0DataBytes;
			if (!pso_ || n == 0 || nimg == 0 || bt.in.size() != size_t(n) * ni * 4u || ni + no > 2u * kRegSlots) {
				if (err) *err = "not compiled, or an inconsistent batch";
				return false;
			}
			const auto t0 = std::chrono::steady_clock::now();
			if (!buf(calls_, sizeof(GCall) * n) || !buf(base_, sizeof(RcVu0)) || !buf(in_, bt.in.size() * 4u) ||
			    !buf(img_, bt.images.size()) || !buf(out_, size_t(n) * std::max(no, 1u) * 16u) || !buf(ret_, size_t(n) * 8u) ||
			    !buf(slots_, ni + no)) {
				if (err) *err = "buffer allocation failed";
				return false;
			}
			auto* gc = static_cast<GCall*>([calls_ contents]);
			for (uint32_t i = 0; i < n; ++i) {
				const Vu0Call& c = bt.calls[i];
				gc[i] = {c.entry_pc, uint32_t(c.hash), uint32_t(c.hash >> 32), c.image};
			}
			std::memcpy([base_ contents], &bt.base, sizeof(RcVu0));
			std::memcpy([in_ contents], bt.in.data(), bt.in.size() * 4u);
			std::memcpy([img_ contents], bt.images.data(), bt.images.size());
			auto* sl = static_cast<uint8_t*>([slots_ contents]);
			std::memcpy(sl, bt.in_slots.data(), ni);
			std::memcpy(sl + ni, bt.out_slots.data(), no);
			const uint32_t cfg[4] = {n, ni, no, 0};
			const auto t1 = std::chrono::steady_clock::now();
			if (t) t->upload_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
			id<MTLCommandBuffer> cb = [queue_ commandBuffer];
			id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
			[enc setComputePipelineState:pso_];
			[enc setBuffer:calls_ offset:0 atIndex:0];
			[enc setBuffer:base_ offset:0 atIndex:1];
			[enc setBuffer:in_ offset:0 atIndex:2];
			[enc setBuffer:img_ offset:0 atIndex:3];
			[enc setBuffer:out_ offset:0 atIndex:4];
			[enc setBuffer:ret_ offset:0 atIndex:5];
			[enc setBytes:cfg length:sizeof cfg atIndex:6];
			[enc setBuffer:slots_ offset:0 atIndex:7];
			[enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(pso_.threadExecutionWidth, 1, 1)];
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
			const auto* rv = static_cast<const int32_t*>([ret_ contents]);
			out->ret.resize(n);
			out->cycles.resize(n);
			for (uint32_t i = 0; i < n; ++i) {
				out->ret[i] = rv[2 * i];
				out->cycles[i] = uint32_t(rv[2 * i + 1]);
			}
			const auto* ov = static_cast<const uint32_t*>([out_ contents]);
			out->out.assign(ov, ov + size_t(n) * no * 4u);
			const auto* iv = static_cast<const uint8_t*>([img_ contents]);
			out->images.assign(iv, iv + bt.images.size());
			if (t) t->readback_ms = ms_since(t2);
			return true;
		}
	}

private:
	id<MTLDevice> dev_ = nil;
	id<MTLCommandQueue> queue_ = nil;
	id<MTLComputePipelineState> pso_ = nil;
	id<MTLBuffer> calls_ = nil, base_ = nil, in_ = nil, img_ = nil, out_ = nil, ret_ = nil, slots_ = nil;
};

}  // namespace

std::unique_ptr<Vu0Backend> make_metal_vu0_backend() {
	auto b = std::make_unique<MetalVu0>();
	if (!b->ok()) return nullptr;
	return b;
}

}  // namespace rt::vugpu
