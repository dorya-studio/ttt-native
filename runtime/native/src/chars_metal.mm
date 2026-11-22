// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_native_metal: the offscreen Metal renderer of include/rt_native/chars_metal.h.
#include "rt_native/chars_metal.h"

#import <Metal/Metal.h>

#include <chrono>
#include <cstring>
#include <map>

namespace rt::native {

namespace {

// The GS pixel pipeline for one context's triangles (GS User's Manual; the subset TTT's
// characters use is exact, the rest follows the same equations).
const char* kShader = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VIn { float4 pos; float4 stq; float4 col; };
struct VOut {
	float4 pos [[position]];
	float4 stq [[center_no_perspective]];
	float4 col [[center_no_perspective]];
};
struct U {
	uint tw, th, wms, wmt, minu, maxu, minv, maxv;
	uint tme, tfx, tcc, bilinear, abe, ate, atst, aref;
	uint afail, a, b, c, d, fix, fbmsk, colclamp;
	uint iip, fba, amode, pad1;  // amode: 0 every fragment, 1 those passing the alpha test, 2 those failing it
};

vertex VOut vs(uint vid [[vertex_id]], const device VIn* v [[buffer(0)]]) {
	VOut o;
	o.pos = v[vid].pos;
	o.stq = v[vid].stq;
	o.col = v[vid].col;
	return o;
}

static int wrap(int x, uint mode, uint mn, uint mx, uint size) {
	switch (mode) {
	case 0: return x & int(size - 1u);
	case 1: return clamp(x, 0, int(size) - 1);
	case 2: return clamp(x, int(mn), int(mx));
	default: return (x & int(mn)) | int(mx);
	}
}

static int4 texel(texture2d<uint, access::read> t, constant U& u, int x, int y) {
	const uint2 p = uint2(wrap(x, u.wms, u.minu, u.maxu, u.tw), wrap(y, u.wmt, u.minv, u.maxv, u.th));
	return int4(t.read(min(p, uint2(t.get_width() - 1u, t.get_height() - 1u))));
}

fragment float4 fs(VOut in [[stage_in]], float4 dst [[color(0)]], constant U& u [[buffer(0)]],
                   texture2d<uint, access::read> tex [[texture(0)]]) {
	int4 f = int4(floor(in.col));
	int4 c = f;
	if (u.tme != 0u) {
		const float q = in.stq.z;
		float uu = in.stq.x / q * float(u.tw), vv = in.stq.y / q * float(u.th);
		int4 t;
		if (u.bilinear != 0u) {
			uu -= 0.5f;
			vv -= 0.5f;
			const int x0 = int(floor(uu)), y0 = int(floor(vv));
			const float fx = uu - float(x0), fy = vv - float(y0);
			const float4 a = float4(texel(tex, u, x0, y0)), b = float4(texel(tex, u, x0 + 1, y0));
			const float4 cc = float4(texel(tex, u, x0, y0 + 1)), d = float4(texel(tex, u, x0 + 1, y0 + 1));
			t = int4(floor(mix(mix(a, b, fx), mix(cc, d, fx), fy) + 0.5f));
		} else {
			t = texel(tex, u, int(floor(uu)), int(floor(vv)));
		}
		switch (u.tfx) {
		case 0:  // MODULATE
			c.rgb = min((t.rgb * f.rgb) >> 7, int3(255));
			c.a = u.tcc != 0u ? min((t.a * f.a) >> 7, 255) : f.a;
			break;
		case 1:  // DECAL
			c.rgb = t.rgb;
			c.a = u.tcc != 0u ? t.a : f.a;
			break;
		case 2:  // HIGHLIGHT
			c.rgb = min(((t.rgb * f.rgb) >> 7) + f.a, int3(255));
			c.a = u.tcc != 0u ? min(t.a + f.a, 255) : f.a;
			break;
		default:  // HIGHLIGHT2
			c.rgb = min(((t.rgb * f.rgb) >> 7) + f.a, int3(255));
			c.a = u.tcc != 0u ? t.a : f.a;
			break;
		}
	}
	if (u.ate != 0u) {
		const int r = int(u.aref);
		bool pass;
		switch (u.atst) {
		case 0: pass = false; break;
		case 1: pass = true; break;
		case 2: pass = c.a < r; break;
		case 3: pass = c.a <= r; break;
		case 4: pass = c.a == r; break;
		case 5: pass = c.a >= r; break;
		case 6: pass = c.a > r; break;
		default: pass = c.a != r; break;
		}
		if ((u.amode == 1u && !pass) || (u.amode == 2u && pass)) discard_fragment();
	}
	const int4 d = int4(round(dst * 255.0f));
	int3 rgb = c.rgb;
	if (u.abe != 0u) {
		const int3 cs = c.rgb, cd = d.rgb;
		const int3 A = u.a == 0u ? cs : u.a == 1u ? cd : int3(0);
		const int3 B = u.b == 0u ? cs : u.b == 1u ? cd : int3(0);
		const int C = u.c == 0u ? c.a : u.c == 1u ? 128 : int(u.fix);  // CT24 frames read Ad as 0x80
		const int3 D = u.d == 0u ? cs : u.d == 1u ? cd : int3(0);
		rgb = (((A - B) * C) >> 7) + D;
	}
	rgb = u.colclamp != 0u ? clamp(rgb, 0, 255) : (rgb & 255);
	int a = c.a | (u.fba != 0u ? 0x80 : 0);
	uint4 o = uint4(uint3(rgb), uint(a & 255));
	const uint4 m = uint4(u.fbmsk & 255u, (u.fbmsk >> 8) & 255u, (u.fbmsk >> 16) & 255u, (u.fbmsk >> 24) & 255u);
	o = (o & ~m) | (uint4(d) & m);
	return float4(o) / 255.0f;
}
)MSL";

struct VIn {
	float pos[4];
	float stq[4];
	float col[4];
};

struct U {
	uint32_t tw, th, wms, wmt, minu, maxu, minv, maxv;
	uint32_t tme, tfx, tcc, bilinear, abe, ate, atst, aref;
	uint32_t afail, a, b, c, d, fix, fbmsk, colclamp;
	uint32_t iip, fba, amode, pad1;
};

uint32_t bits(uint64_t v, unsigned lo, unsigned n) { return uint32_t((v >> lo) & ((uint64_t(1) << n) - 1u)); }

double ms_since(std::chrono::steady_clock::time_point t0) {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

bool render_metal(const DrawList& list, const std::vector<const DecodedTexture*>& textures,
                  const MetalRenderOptions& opt, MetalRenderResult* out, std::string* error) {
	@autoreleasepool {
		const auto t0 = std::chrono::steady_clock::now();
		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		if (!dev) {
			*error = "no Metal device";
			return false;
		}
		NSError* err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kShader] options:nil error:&err];
		if (!lib) {
			*error = std::string("shader: ") + (err ? [[err localizedDescription] UTF8String] : "?");
			return false;
		}
		MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
		pd.vertexFunction = [lib newFunctionWithName:@"vs"];
		pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
		pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
		pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
		id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
		if (!pso) {
			*error = std::string("pipeline: ") + (err ? [[err localizedDescription] UTF8String] : "?");
			return false;
		}
		const uint32_t W = opt.width * opt.scale, H = opt.height * opt.scale;
		MTLTextureDescriptor* cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
		                                                                              width:W height:H mipmapped:NO];
		cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		cd.storageMode = MTLStorageModePrivate;
		id<MTLTexture> color = [dev newTextureWithDescriptor:cd];
		MTLTextureDescriptor* dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
		                                                                              width:W height:H mipmapped:NO];
		dd.usage = MTLTextureUsageRenderTarget;
		dd.storageMode = MTLStorageModePrivate;
		id<MTLTexture> depth = [dev newTextureWithDescriptor:dd];

		// Vertices: GS window coordinates (12.4, minus XYOFFSET) to NDC; a GS sample point x maps
		// to the centre of Metal pixel x (+0.5). Depth: Z over the Z buffer format's range.
		std::vector<VIn> vb(list.verts.size());
		for (const DrawRun& run : list.runs) {
			const DrawState& s = list.states[run.state];
			const float ox = float(bits(s.xyoffset, 0, 16)) / 16.0f, oy = float(bits(s.xyoffset, 32, 16)) / 16.0f;
			const uint32_t zpsm = bits(s.zbuf, 24, 4);
			const float zrange = zpsm == 0 ? 4294967296.0f : zpsm == 1 ? 16777216.0f : 65536.0f;
			for (uint32_t i = run.first; i < run.first + run.count; ++i) {
				const DrawVertex& v = list.verts[i];
				VIn& o = vb[i];
				const float x = (float(v.x) / 16.0f - ox + 0.5f) / float(opt.width);
				const float y = (float(v.y) / 16.0f - oy + 0.5f) / float(opt.height);
				const float z = std::min(float(v.z), zrange - 1.0f) / zrange;
				o.pos[0] = x * 2.0f - 1.0f;
				o.pos[1] = 1.0f - y * 2.0f;
				o.pos[2] = z;
				o.pos[3] = 1.0f;
				o.stq[0] = v.s;
				o.stq[1] = v.t;
				o.stq[2] = v.q;
				o.stq[3] = 0;
				for (int k = 0; k < 4; ++k) o.col[k] = float((v.rgba >> (8 * k)) & 0xffu);
			}
		}
		id<MTLBuffer> vbuf = vb.empty() ? nil
		                                : [dev newBufferWithBytes:vb.data() length:vb.size() * sizeof(VIn)
		                                                  options:MTLResourceStorageModeShared];
		std::map<const DecodedTexture*, id<MTLTexture>> texs;
		for (const DecodedTexture* t : textures) {
			if (!t || texs.count(t) || !t->width) continue;
			MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint
			                                                                              width:t->width height:t->height mipmapped:NO];
			td.usage = MTLTextureUsageShaderRead;
			id<MTLTexture> mt = [dev newTextureWithDescriptor:td];
			[mt replaceRegion:MTLRegionMake2D(0, 0, t->width, t->height) mipmapLevel:0 withBytes:t->rgba.data()
			      bytesPerRow:t->width * 4];
			texs[t] = mt;
		}
		MTLTextureDescriptor* dummyd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint
		                                                                                 width:1 height:1 mipmapped:NO];
		id<MTLTexture> dummy = [dev newTextureWithDescriptor:dummyd];
		std::map<uint32_t, id<MTLDepthStencilState>> dss;
		auto depth_state = [&](uint32_t ztst, bool write) {
			const uint32_t key = ztst | (write ? 4u : 0u);
			auto it = dss.find(key);
			if (it != dss.end()) return it->second;
			MTLDepthStencilDescriptor* d = [MTLDepthStencilDescriptor new];
			d.depthCompareFunction = ztst == 0 ? MTLCompareFunctionNever : ztst == 1 ? MTLCompareFunctionAlways
			                         : ztst == 2 ? MTLCompareFunctionGreaterEqual : MTLCompareFunctionGreater;
			d.depthWriteEnabled = write;
			id<MTLDepthStencilState> s = [dev newDepthStencilStateWithDescriptor:d];
			dss[key] = s;
			return s;
		};

		id<MTLCommandQueue> queue = [dev newCommandQueue];
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = color;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.depthAttachment.texture = depth;
		rp.depthAttachment.loadAction = MTLLoadActionClear;
		rp.depthAttachment.clearDepth = 0.0;
		rp.depthAttachment.storeAction = MTLStoreActionDontCare;
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
		[enc setRenderPipelineState:pso];
		[enc setCullMode:MTLCullModeNone];
		if (vbuf) [enc setVertexBuffer:vbuf offset:0 atIndex:0];
		uint32_t draws = 0;
		for (const DrawRun& run : list.runs) {
			const DrawState& s = list.states[run.state];
			U u{};
			const uint64_t t0r = s.tex0;
			u.tw = 1u << std::min(bits(t0r, 26, 4), 10u);
			u.th = 1u << std::min(bits(t0r, 30, 4), 10u);
			u.tcc = bits(t0r, 34, 1);
			u.tfx = bits(t0r, 35, 2);
			u.wms = bits(s.clamp, 0, 2);
			u.wmt = bits(s.clamp, 2, 2);
			u.minu = bits(s.clamp, 4, 10);
			u.maxu = bits(s.clamp, 14, 10);
			u.minv = bits(s.clamp, 24, 10);
			u.maxv = bits(s.clamp, 34, 10);
			u.tme = bits(s.prim, 4, 1);
			u.abe = bits(s.prim, 6, 1);
			u.iip = bits(s.prim, 3, 1);
			u.bilinear = bits(s.tex1, 5, 1);  // MMAG (the characters are not minified: LOD 0)
			u.ate = bits(s.test, 0, 1);
			u.atst = bits(s.test, 1, 3);
			u.aref = bits(s.test, 4, 8);
			u.afail = bits(s.test, 12, 2);
			u.a = bits(s.alpha, 0, 2);
			u.b = bits(s.alpha, 2, 2);
			u.c = bits(s.alpha, 4, 2);
			u.d = bits(s.alpha, 6, 2);
			u.fix = bits(s.alpha, 32, 8);
			u.fbmsk = uint32_t(s.frame >> 32);
			u.colclamp = bits(s.colclamp, 0, 1);
			u.fba = bits(s.fba, 0, 1);
			const bool zte = bits(s.test, 16, 1) != 0;
			const uint32_t ztst = zte ? bits(s.test, 17, 2) : 1u;
			// The alpha test's fail action per fragment (TEST.AFAIL): one draw for the passing
			// fragments (colour and Z), a second for the failing ones (KEEP: none; FB_ONLY: colour;
			// ZB_ONLY: Z; RGB_ONLY: RGB without alpha), as two depth-write states.
			const bool zmsk = bits(s.zbuf, 32, 1) != 0;
			const bool atest = u.ate && u.atst != 1;
			u.amode = atest ? 1u : 0u;
			[enc setDepthStencilState:depth_state(ztst, !zmsk)];
			const DecodedTexture* dt = run.state < textures.size() ? textures[run.state] : nullptr;
			[enc setFragmentTexture:(dt && texs.count(dt) ? texs[dt] : dummy) atIndex:0];
			[enc setFragmentBytes:&u length:sizeof u atIndex:0];
			const uint32_t sx0 = bits(s.scissor, 0, 11), sx1 = bits(s.scissor, 16, 11);
			const uint32_t sy0 = bits(s.scissor, 32, 11), sy1 = bits(s.scissor, 48, 11);
			MTLScissorRect sr;
			sr.x = std::min(sx0, opt.width) * opt.scale;
			sr.y = std::min(sy0, opt.height) * opt.scale;
			sr.width = (std::min(sx1 + 1, opt.width) - std::min(sx0, opt.width)) * opt.scale;
			sr.height = (std::min(sy1 + 1, opt.height) - std::min(sy0, opt.height)) * opt.scale;
			if (sr.width == 0 || sr.height == 0) continue;
			[enc setScissorRect:sr];
			[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:run.first vertexCount:run.count];
			++draws;
			if (atest && u.afail != 0) {
				U f = u;
				f.amode = 2;
				if (u.afail == 2) f.fbmsk = 0xffffffffu;
				if (u.afail == 3) f.fbmsk |= 0xff000000u;
				[enc setDepthStencilState:depth_state(ztst, u.afail == 2 && !zmsk)];
				[enc setFragmentBytes:&f length:sizeof f atIndex:0];
				[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:run.first vertexCount:run.count];
				++draws;
			}
		}
		[enc endEncoding];
		id<MTLBuffer> rb = [dev newBufferWithLength:size_t(W) * H * 4 options:MTLResourceStorageModeShared];
		id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
		[blit copyFromTexture:color sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
		           sourceSize:MTLSizeMake(W, H, 1) toBuffer:rb destinationOffset:0
		  destinationBytesPerRow:W * 4 destinationBytesPerImage:size_t(W) * H * 4];
		[blit endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		if (cb.error) {
			*error = std::string("command buffer: ") + [[cb.error localizedDescription] UTF8String];
			return false;
		}
		out->width = W;
		out->height = H;
		out->rgba.resize(size_t(W) * H);
		std::memcpy(out->rgba.data(), rb.contents, size_t(W) * H * 4);
		out->gpu_ms = (cb.GPUEndTime - cb.GPUStartTime) * 1000.0;
		out->cpu_ms = ms_since(t0);
		out->draws = draws;
		out->pipelines = 1;
		return true;
	}
}

}  // namespace rt::native
