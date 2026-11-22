// SPDX-License-Identifier: GPL-3.0-or-later
//
// The D3D11 backend of rt_render (backend.h; R7): the Windows
// counterpart of backend_metal.mm. D3D11 has no framebuffer fetch, so the GS pixel pipeline's
// last steps are the hardware's (backend_d3d11_hlsl.h): colour targets are RGBA8 UNORM render
// targets (read as RGBA8 UINT where a draw samples one), the GS blend is fixed-function with
// dual-source blending, Z is a D32_FLOAT depth buffer holding z * 2^-32 written by SV_Depth and
// tested by the hardware, AFAIL is two passes. Above scale 1 the renderer may approximate the GS;
// at 1x the frames are checked against the Mac's (99.9% of pixels within 8).
//
// The shaders are HLSL compiled at run time by D3DCompiler_47 (part of Windows 10 and 11: no
// dependency beyond the OS), the specialised variants on worker threads (the generic shader
// draws until they are ready, as on Metal), and kept as bytecode in a cache folder
// (%LOCALAPPDATA%\rt-render\d3d11, or RT_RENDER_SHADER_CACHE) so a second run compiles nothing.
// Images (the replacement pack's, the HUD font) are decoded with WIC.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "backend.h"
#include "backend_d3d11_hlsl.h"

namespace rt::render {

namespace {

using Microsoft::WRL::ComPtr;

uint64_t fnv(const void* p, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
	const auto* b = static_cast<const uint8_t*>(p);
	for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
	return h;
}

// Shader bytecode: from the cache folder, else compiled (and stored there).
class ShaderCompiler {
public:
	ShaderCompiler() {
		std::string dir;
		if (const char* e = std::getenv("RT_RENDER_SHADER_CACHE"); e && *e) dir = e;
		else if (const char* l = std::getenv("LOCALAPPDATA"); l && *l) dir = std::string(l) + "\\rt-render\\d3d11";
		if (!dir.empty() && dir != "off") {
			std::error_code ec;
			std::filesystem::create_directories(dir, ec);
			if (!ec) dir_ = dir;
		}
	}
	// `defs`: "NAME=VALUE" pairs. `relaxed` (R7b: the shaders above scale 1): without IEEE
	// strictness, so the compiler may reorder and contract float arithmetic (Metal's fast math).
	ComPtr<ID3DBlob> compile(const char* src, const char* entry, const char* target,
	                         const std::vector<std::pair<std::string, std::string>>& defs, std::string* err, bool relaxed = false) {
		const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | (relaxed ? 0u : UINT(D3DCOMPILE_IEEE_STRICTNESS));
		std::string key = std::string(entry) + "|" + target + "|" + std::to_string(flags) + "|";
		if (const char* dbg = std::getenv("RT_RENDER_D3D11_DEFINE")) key += std::string("dbg=") + dbg + ";";
		for (const auto& [k, v] : defs) key += k + "=" + v + ";";
		const uint64_t h = fnv(key.data(), key.size(), fnv(src, std::strlen(src)));
		char name[32];
		std::snprintf(name, sizeof name, "%016llx.cso", (unsigned long long)h);
		const std::string path = dir_.empty() ? std::string() : dir_ + "\\" + name;
		if (!path.empty()) {
			if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
				std::fseek(f, 0, SEEK_END);
				const long n = std::ftell(f);
				std::fseek(f, 0, SEEK_SET);
				ComPtr<ID3DBlob> b;
				bool ok = n > 0 && SUCCEEDED(D3DCreateBlob(size_t(n), &b)) && std::fread(b->GetBufferPointer(), 1, size_t(n), f) == size_t(n);
				std::fclose(f);
				if (ok) return b;
			}
		}
		std::vector<D3D_SHADER_MACRO> m;
		for (const auto& [k, v] : defs) m.push_back({k.c_str(), v.c_str()});
		static const char* dbg = std::getenv("RT_RENDER_D3D11_DEFINE");  // (debugging: one NAME=1)
		std::string dbg_name;
		if (dbg && *dbg) {
			dbg_name = dbg;
			m.push_back({dbg_name.c_str(), "1"});
		}
		m.push_back({nullptr, nullptr});
		ComPtr<ID3DBlob> code, log;
		const HRESULT hr = D3DCompile(src, std::strlen(src), "rt_render", m.data(), nullptr, entry, target, flags, 0, &code, &log);
		if (FAILED(hr)) {
			if (err) {
				*err = std::string("rt_render d3d11: ") + entry + ": ";
				if (log) *err += std::string(static_cast<const char*>(log->GetBufferPointer()), log->GetBufferSize());
			}
			return nullptr;
		}
		if (!path.empty()) {
			const std::string tmp = path + ".tmp" + std::to_string(GetCurrentThreadId());
			if (std::FILE* f = std::fopen(tmp.c_str(), "wb")) {
				const bool ok = std::fwrite(code->GetBufferPointer(), 1, code->GetBufferSize(), f) == code->GetBufferSize();
				std::fclose(f);
				std::error_code ec;
				if (ok) std::filesystem::rename(tmp, path, ec);
				else std::filesystem::remove(tmp, ec);
			}
		}
		return code;
	}

private:
	std::string dir_;
};

struct Img {
	ComPtr<ID3D11Texture2D> t;
	ComPtr<ID3D11ShaderResourceView> srv;
	uint32_t w = 0, h = 0;
};

class D3D11Backend final : public Backend {
public:
	~D3D11Backend() override {
		{
			std::lock_guard<std::mutex> l(q_m_);
			stop_ = true;
		}
		q_cv_.notify_all();
		for (std::thread& t : workers_) t.join();
		if (ctx_) flush_draws();
		if (ctx_) {
			ctx_->ClearState();
			ctx_->Flush();
		}
		if (present_step_)
			std::printf("render d3d11 presents shown %llu interpolated %llu never_shown %llu unknown %llu left_out %llu\n",
			            (unsigned long long)ps_shown_, (unsigned long long)ps_interp_, (unsigned long long)ps_never_,
			            (unsigned long long)ps_unknown_, (unsigned long long)skipped_presents_);
	}

	const char* name() const override { return "d3d11"; }

	bool open(void* layer, bool vsync, bool overlay, std::string* err) override {
		(void)overlay;  // (no reference layer to stack over on Windows)
		vsync_ = vsync;
		UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
		if (std::getenv("RT_RENDER_D3D11_DEBUG")) flags |= D3D11_CREATE_DEVICE_DEBUG;
		const D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
		ComPtr<ID3D11Device> dev;
		ComPtr<ID3D11DeviceContext> ctx;
		const bool warp = std::getenv("RT_RENDER_D3D11_WARP") != nullptr;
		HRESULT hr = D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, fl, 2,
		                               D3D11_SDK_VERSION, &dev, nullptr, &ctx);
		if (FAILED(hr) && !warp) {
			std::fprintf(stderr, "rt_render d3d11: no hardware device (0x%08lx), using WARP\n", (unsigned long)hr);
			hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, fl, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
		}
		if (FAILED(hr)) {
			if (err) *err = "rt_render: no D3D11 device";
			return false;
		}
		dev_ = dev;
		ctx_ = ctx;
		if (flags & D3D11_CREATE_DEVICE_DEBUG) dev_.As(&info_);
		// 1x exactness (SoftGs's 64-bit barycentrics) needs doubles in shaders (RT_RENDER_D3D11_NO_EXACT=1: off).
		D3D11_FEATURE_DATA_DOUBLES dbl = {};
		exact_ = SUCCEEDED(dev_->CheckFeatureSupport(D3D11_FEATURE_DOUBLES, &dbl, sizeof dbl)) &&
		         dbl.DoublePrecisionFloatShaderOps && !std::getenv("RT_RENDER_D3D11_NO_EXACT");
		D3D11_FEATURE_DATA_D3D11_OPTIONS o = {};
		if (SUCCEEDED(dev_->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof o)))
			no_overwrite_srv_ = o.MapNoOverwriteOnDynamicBufferSRV != 0;
		{
			ComPtr<IDXGIDevice> dd;
			ComPtr<IDXGIAdapter> ad;
			DXGI_ADAPTER_DESC desc = {};
			if (SUCCEEDED(dev_.As(&dd)) && SUCCEEDED(dd->GetAdapter(&ad)) && SUCCEEDED(ad->GetDesc(&desc))) {
				char nm[256] = {};
				WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nm, sizeof nm - 1, nullptr, nullptr);
				adapter_ = nm;
			}
		}
		if (!make_shaders(err) || !make_states(err)) return false;
		make_ring();
		record_ = !std::getenv("RT_RENDER_D3D11_NO_RECORD");
		if (layer) {
			hwnd_ = static_cast<HWND>(layer);
			if (!make_swapchain(err)) return false;
			// PI4 fix: a paced window keeps at most one frame queued for the display (DXGI's default
			// of 3 let an exclusive mode queue frames: 100 ms from vsync() to the display at 60 Hz).
			// Present then waits on the render thread (backend_queue.cpp), not the GS thread.
			// RT_RENDER_D3D11_LATENCY=N (1-16) to change it.
			if (vsync_) {
				ComPtr<IDXGIDevice1> d1;
				UINT lat = 1;
				if (const char* e = std::getenv("RT_RENDER_D3D11_LATENCY")) lat = UINT(std::clamp(std::atoi(e), 1, 16));
				if (SUCCEEDED(dev_.As(&d1))) d1->SetMaximumFrameLatency(lat);
			}
		}
		const unsigned nw = std::max(1u, std::min(3u, std::thread::hardware_concurrency() / 4));
		for (unsigned i = 0; i < nw; ++i) workers_.emplace_back([this] { worker(); });
		std::printf("render d3d11 device \"%s\"%s no_overwrite_srv %d exact %d constant ring %zu KiB record %d\n", adapter_.c_str(),
		            hwnd_ ? " window" : " offscreen", no_overwrite_srv_ ? 1 : 0, exact_ ? 1 : 0, ring_size_ >> 10, record_ ? 1 : 0);
		return true;
	}

	int create_texture(uint32_t w, uint32_t h, TexFmt f, bool target, const void* data, size_t row_bytes) override {
		flush_draws();  // (the recorded draws first: the context's calls stay in order)
		w = std::max(1u, w);
		h = std::max(1u, h);
		Tex t;
		t.w = w;
		t.h = h;
		t.f = f;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = w;
		td.Height = h;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		std::vector<uint8_t> zero;
		D3D11_SUBRESOURCE_DATA sd = {};
		const size_t bp = bpt(f);
		if (target && f == TexFmt::R32U) {
			// A depth target: D32_FLOAT holding z * 2^-32, read as R32_FLOAT.
			t.depth = true;
			td.Format = DXGI_FORMAT_R32_TYPELESS;
			td.BindFlags |= D3D11_BIND_DEPTH_STENCIL;
			if (FAILED(dev_->CreateTexture2D(&td, nullptr, &t.t))) return 0;
			D3D11_DEPTH_STENCIL_VIEW_DESC dv = {};
			dv.Format = DXGI_FORMAT_D32_FLOAT;
			dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
			sv.Format = DXGI_FORMAT_R32_FLOAT;
			sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			sv.Texture2D.MipLevels = 1;
			if (FAILED(dev_->CreateDepthStencilView(t.t.Get(), &dv, &t.dsv)) ||
			    FAILED(dev_->CreateShaderResourceView(t.t.Get(), &sv, &t.srv)))
				return 0;
			const int id = ++next_;
			tex_[id] = t;
			if (data) update_texture(id, Rect{0, 0, int(w), int(h)}, data, row_bytes);
			else ctx_->ClearDepthStencilView(tex_[id].dsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
			return id;
		}
		if (target) {
			// A colour target: RGBA8 UNORM to draw (fixed-function blending), RGBA8 UINT to sample.
			td.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
			td.BindFlags |= D3D11_BIND_RENDER_TARGET;
		} else {
			td.Format = f == TexFmt::R8U    ? DXGI_FORMAT_R8_UINT
			            : f == TexFmt::R32U ? DXGI_FORMAT_R32_UINT
			            : f == TexFmt::RGBA8 ? DXGI_FORMAT_R8G8B8A8_UNORM
			                                 : DXGI_FORMAT_R8G8B8A8_TYPELESS;
		}
		if (data) {
			sd.pSysMem = data;
			sd.SysMemPitch = UINT(row_bytes);
		} else {
			zero.assign(size_t(w) * h * bp, 0);
			sd.pSysMem = zero.data();
			sd.SysMemPitch = UINT(size_t(w) * bp);
		}
		if (FAILED(dev_->CreateTexture2D(&td, &sd, &t.t))) return 0;
		D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
		sv.Format = td.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UINT : td.Format;
		sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		sv.Texture2D.MipLevels = 1;
		if (FAILED(dev_->CreateShaderResourceView(t.t.Get(), &sv, &t.srv))) return 0;
		if (target) {
			D3D11_RENDER_TARGET_VIEW_DESC rv = {};
			rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			if (FAILED(dev_->CreateRenderTargetView(t.t.Get(), &rv, &t.rtv))) return 0;
		}
		tex_[++next_] = t;
		return next_;
	}

	int create_scratch_depth(uint32_t w, uint32_t h) override {
		// Draws without Z need no depth buffer at all here.
		Tex t;
		t.w = std::max(1u, w);
		t.h = std::max(1u, h);
		t.f = TexFmt::R32U;
		t.scratch = true;
		tex_[++next_] = t;
		return next_;
	}

	void release_texture(int id) override {
		flush_draws();  // (the recorded draws first: the context's calls stay in order)
		auto it = tex_.find(id);
		if (it == tex_.end()) return;
		if (it->second.rtv && it->second.rtv.Get() == cur_rtv_) unbind_targets();
		if (it->second.dsv && it->second.dsv.Get() == cur_dsv_) unbind_targets();
		tex_.erase(it);
		bound_.valid = false;
	}

	std::shared_ptr<void> make_image(uint32_t w, uint32_t h, const void* rgba) override {
		auto im = std::make_shared<Img>();
		im->w = std::max(1u, w);
		im->h = std::max(1u, h);
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = im->w;
		td.Height = im->h;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.SampleDesc.Count = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA sd = {rgba, UINT(im->w * 4), 0};
		if (FAILED(dev_->CreateTexture2D(&td, &sd, &im->t)) || FAILED(dev_->CreateShaderResourceView(im->t.Get(), nullptr, &im->srv)))
			return nullptr;
		return im;
	}
	int adopt_image(const std::shared_ptr<void>& img) override {
		if (!img) return 0;
		const Img* im = static_cast<const Img*>(img.get());
		Tex t;
		t.t = im->t;
		t.srv = im->srv;
		t.w = im->w;
		t.h = im->h;
		t.f = TexFmt::RGBA8;
		tex_[++next_] = t;
		return next_;
	}

	bool decode_image(const std::string& path, uint32_t* w, uint32_t* h, std::vector<uint8_t>* rgba) override {
		const HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		bool ok = false;
		{
			ComPtr<IWICImagingFactory> f;
			ComPtr<IWICBitmapDecoder> dec;
			ComPtr<IWICBitmapFrameDecode> fr;
			ComPtr<IWICFormatConverter> cv;
			std::wstring wp(path.size() + 1, L'\0');
			wp.resize(size_t(MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wp.data(), int(wp.size()))));
			if (!wp.empty() && wp.back() == L'\0') wp.pop_back();
			UINT iw = 0, ih = 0;
			if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
			    SUCCEEDED(f->CreateDecoderFromFilename(wp.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
			    SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(f->CreateFormatConverter(&cv)) &&
			    SUCCEEDED(cv->Initialize(fr.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
			                             WICBitmapPaletteTypeCustom)) &&
			    SUCCEEDED(cv->GetSize(&iw, &ih))) {
				rgba->assign(size_t(iw) * ih * 4, 0);
				ok = SUCCEEDED(cv->CopyPixels(nullptr, iw * 4, UINT(rgba->size()), rgba->data()));
				*w = iw;
				*h = ih;
			}
		}
		if (SUCCEEDED(ci)) CoUninitialize();
		return ok;
	}
	void set_font(int src, int cls, int map) override {
		flush_draws();  // (the recorded draws first: the context's calls stay in order)
		font_[0] = src;
		font_[1] = cls;
		font_[2] = map;
		bound_.valid = false;
	}

	void update_texture(int id, Rect r, const void* data, size_t row_bytes) override {
		flush_draws();  // (the recorded draws first: the context's calls stay in order)
		gpu_frame_begin();
		Tex* t = get(id);
		if (!t || !t->t || r.w <= 0 || r.h <= 0) return;
		if (!t->depth) {
			const D3D11_BOX b = {UINT(r.x), UINT(r.y), 0, UINT(r.x + r.w), UINT(r.y + r.h), 1};
			ctx_->UpdateSubresource(t->t.Get(), 0, &b, data, UINT(row_bytes), 0);
			return;
		}
		// Depth: the integers through a temporary R32_UINT texture and a pass that writes SV_Depth.
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = UINT(r.w);
		td.Height = UINT(r.h);
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.SampleDesc.Count = 1;
		td.Format = DXGI_FORMAT_R32_UINT;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA sd = {data, UINT(row_bytes), 0};
		ComPtr<ID3D11Texture2D> tmp;
		ComPtr<ID3D11ShaderResourceView> sv;
		if (FAILED(dev_->CreateTexture2D(&td, &sd, &tmp)) || FAILED(dev_->CreateShaderResourceView(tmp.Get(), nullptr, &sv))) return;
		depth_blit(*t, r, sv.Get(), nullptr, 1.0f, 1.0f, -float(r.x), -float(r.y));
	}

	void copy_texture(int dst, int src, Rect r, int dx, int dy) override {
		flush_draws();  // (the recorded draws first: the context's calls stay in order)
		gpu_frame_begin();
		Tex* d = get(dst);
		Tex* s = get(src);
		if (!d || !s || !d->t || !s->t || r.w <= 0 || r.h <= 0) return;
		const int w = std::min({r.w, int(s->w) - r.x, int(d->w) - dx}), h = std::min({r.h, int(s->h) - r.y, int(d->h) - dy});
		if (w <= 0 || h <= 0) return;
		if (d->depth || s->depth) {
			if (d->depth && s->depth) depth_blit(*d, Rect{dx, dy, w, h}, nullptr, s->srv.Get(), 1.0f, 1.0f, float(r.x - dx), float(r.y - dy));
			return;
		}
		const D3D11_BOX b = {UINT(r.x), UINT(r.y), 0, UINT(r.x + w), UINT(r.y + h), 1};
		ctx_->CopySubresourceRegion(d->t.Get(), 0, UINT(dx), UINT(dy), 0, s->t.Get(), 0, &b);
	}

	void stretch_texture(int dst, int src) override {
		flush_draws();  // (the recorded draws first: the context's calls stay in order)
		gpu_frame_begin();
		Tex* d = get(dst);
		Tex* s = get(src);
		if (!d || !s || !d->t || !s->t) return;
		const float kx = float(s->w) / float(d->w), ky = float(s->h) / float(d->h);
		if (d->depth) {
			if (s->depth) depth_blit(*d, Rect{0, 0, int(d->w), int(d->h)}, nullptr, s->srv.Get(), kx, ky, 0.0f, 0.0f);
			return;
		}
		if (!d->rtv) return;
		unbind_targets();
		ID3D11RenderTargetView* rtv = d->rtv.Get();
		ctx_->OMSetRenderTargets(1, &rtv, nullptr);
		util_state(float(d->w), float(d->h), Rect{0, 0, int(d->w), int(d->h)});
		ctx_->OMSetDepthStencilState(ds_off_.Get(), 0);
		ctx_->OMSetBlendState(bs_copy_.Get(), nullptr, 0xffffffff);
		set_bu(kx, ky, 0.0f, 0.0f);
		ID3D11ShaderResourceView* sv = s->srv.Get();
		ctx_->PSSetShaderResources(1, 1, &sv);
		ctx_->VSSetShader(vs_full_.Get(), nullptr, 0);
		ctx_->PSSetShader(ps_stretch4_.Get(), nullptr, 0);
		ctx_->Draw(4, 0);
		end_util();
	}

	void draw(const DrawCall& d) override {
		const uint64_t t0 = prof_ ? pnow() : 0;
		const uint64_t f0 = pr_flush_;
		ring_room(kDrawRing);  // (a draw's constants in one ring generation, as a rule)
		draw_inner(d);
		// A chunk: up to kChunkDraws draws (RT_RENDER_D3D11_NO_RECORD: each draw by itself).
		if (!record_ || chunk_draws_ >= kChunkDraws || rc_.size() >= kChunkCmds) flush_draws();
		if (prof_) {
			pr_draw_ += pnow() - t0;
			pr_flush_in_draw_ += pr_flush_ - f0;
		}
	}
	static constexpr uint64_t kChunkDraws = 1024;
	static constexpr size_t kDrawRing = 8192;
	static constexpr size_t kChunkCmds = 16384;
	void draw_inner(const DrawCall& d) {
		gpu_frame_begin();
		Tex* ct = get(d.color);
		Tex* zt = get(d.depth);
		if (!ct || !ct->rtv || d.nv == 0) return;
		const DrawU& u = d.u;
		const bool zte = (u.flags & DrawU::kZte) != 0;
		if (zte && u.ztst == 0) return;  // ZTST NEVER: nothing passes
		const bool use_depth = zt && zt->dsv && zt->w == ct->w && zt->h == ct->h;
		if (zt && zt->dsv && !use_depth && !warned_size_) {
			std::fprintf(stderr, "rt_render d3d11: colour %ux%u and depth %ux%u differ: drawn without Z\n", ct->w, ct->h, zt->w, zt->h);
			warned_size_ = true;
		}
		if (try_clear(d, *ct, use_depth ? zt : nullptr)) return;
		// The passes (AFAIL): each with its colour write mask and Z write.
		const uint8_t full = write_mask(u.fbmsk);
		const bool zw = zte && (u.flags & DrawU::kZmsk) == 0;
		struct Pass {
			uint32_t apass;
			uint8_t mask;
			bool zw;
		} passes[2];
		int np = 0;
		const bool ate = (u.flags & DrawU::kAte) != 0 && u.atst != 1;
		if (!ate) {
			passes[np++] = {0, full, zw};
		} else {
			Pass fail = {2, 0, false};
			bool fail_draws = true;
			switch (u.afail) {
			case 0: fail_draws = false; break;          // KEEP
			case 1: fail = {2, full, false}; break;     // FB_ONLY
			case 2: fail = {2, 0, zw}; break;           // ZB_ONLY
			default: fail = {2, uint8_t(full & 7u), false}; break;  // RGB_ONLY
			}
			if (fail_draws && fail.mask == 0 && !fail.zw) fail_draws = false;
			if (u.atst == 0) {  // NEVER: every pixel fails
				if (fail_draws) passes[np++] = fail;
			} else if (!fail_draws) {
				passes[np++] = {0, full, zw};  // (the shader discards the failing pixels)
			} else if (fail.mask == full && fail.zw == zw) {
				passes[np++] = {0, full, zw};  // (the same writes either way)
			} else {
				passes[np++] = {1, full, zw};
				passes[np++] = fail;
			}
		}
		if (np == 0) return;
		// Targets.
		ID3D11RenderTargetView* rtv = ct->rtv.Get();
		ID3D11DepthStencilView* dsv = use_depth ? zt->dsv.Get() : nullptr;
		if (rtv != cur_rtv_ || dsv != cur_dsv_) {
			rec_targets(1, rtv, nullptr, dsv, float(ct->w), float(ct->h));
			cur_rtv_ = rtv;
			cur_dsv_ = dsv;
			bound_.valid = false;
			++passes_;
		}
		if (!bound_.valid) bind_common();
		// The draw's data in the arena.
		const bool fast = u.scale_x != 1.0f || u.scale_y != 1.0f;
		UINT start = 0;
		uint32_t tbase = 0, bones = 0;
		if (d.skin) {
			if (!skin_buffers(*d.skin, *ct, u, &bones)) return;
		} else if (d.fv) {
			const size_t vb = size_t(d.nv) * sizeof(FastVtx);
			uint8_t* p = arena_map(vb, 0, nullptr);
			if (!p) return;
			std::memcpy(p, d.fv, vb);
			start = UINT(arena_v_ / sizeof(FastVtx));
			arena_unmap();
		} else {
			const size_t vb = size_t(d.nv) * sizeof(GpuVertex), tb = size_t(d.nv / 3) * sizeof(TriRec);
			size_t toff = 0;
			uint8_t* p = arena_map(vb, tb, &toff);
			if (!p) return;
			std::memcpy(p, d.v, vb);
			std::memcpy(p + (toff - arena_v_), d.tris, tb);
			start = UINT(arena_v_ / sizeof(GpuVertex));
			tbase = uint32_t(toff);
			arena_unmap();
		}
		// Constants and resources (only what changed).
		DrawCB cb = {};
		cb.u = u;
		for (int i = 0; i < kMaxReps; ++i) cb.rr[i] = d.rep_rect[i];
		cb.tgt_w = float(ct->w);
		cb.tgt_h = float(ct->h);
		if (!bound_.valid_cb || std::memcmp(&bound_.cb, &cb, sizeof cb) != 0) {
			cb_put(0, &cb, sizeof cb);
			bound_.cb = cb;
			bound_.valid_cb = true;
		}
		static const uint32_t kZeroPal[256] = {};
		const uint32_t* pal = d.palette ? d.palette : kZeroPal;
		if (!bound_.valid_pal || std::memcmp(bound_.pal, pal, sizeof bound_.pal) != 0) {
			cb_put(1, pal, sizeof bound_.pal);
			std::memcpy(bound_.pal, pal, sizeof bound_.pal);
			bound_.valid_pal = true;
		}
		if (bound_.src != d.src) {
			Tex* s = d.src ? get(d.src) : nullptr;
			ID3D11ShaderResourceView* sv = s ? s->srv.Get() : dummy_u_.Get();
			rec_srv(true, 0, 1, &sv);
			bound_.src = d.src;
		}
		if (std::memcmp(bound_.rep, d.rep_tex, sizeof bound_.rep) != 0) {
			ID3D11ShaderResourceView* sv[kMaxReps];
			for (int i = 0; i < kMaxReps; ++i) {
				Tex* s = d.rep_tex[i] ? get(d.rep_tex[i]) : nullptr;
				sv[i] = s ? s->srv.Get() : dummy_f_.Get();
			}
			rec_srv(true, 1, kMaxReps, sv);
			std::memcpy(bound_.rep, d.rep_tex, sizeof bound_.rep);
		}
		if (bound_.rgba != d.rgba) {
			Tex* s = d.rgba ? get(d.rgba) : nullptr;
			ID3D11ShaderResourceView* sv = s ? s->srv.Get() : dummy_f_.Get();
			rec_srv(true, 12, 1, &sv);
			bound_.rgba = d.rgba;
		}
		D3D11_RECT sr;
		sr.left = std::max(0, d.scissor.x);
		sr.top = std::max(0, d.scissor.y);
		sr.right = std::min(d.scissor.x + d.scissor.w, int(ct->w));
		sr.bottom = std::min(d.scissor.y + d.scissor.h, int(ct->h));
		if (sr.right <= sr.left || sr.bottom <= sr.top) return;
		if (std::memcmp(&sr, &bound_.sr, sizeof sr) != 0) {
			rec(RCmd::kScissor).r = sr;
			bound_.sr = sr;
		}
		// Shaders.
		const int kind = d.skin ? (fast ? 3 : 2) : (d.fv ? 1 : 0);  // vs_main, vs_fast, vs_skin, vs_skin_fast
		ID3D11VertexShader* vs = vs_[kind].Get();
		if (vs != bound_.vs) {
			rec(RCmd::kVs).p0 = vs;
			bound_.vs = vs;
		}
		// AFAIL's two passes keep the GS's primitive order where it shows (backend_d3d11_hlsl.h
		// pixel()): the first pass records, per pixel, the last primitive that passed; the second
		// does not draw a failing pixel under a later passing one. For TTT's alpha tests on its CT24
		// frame (GEQUAL 0x80 or GREATER 0 with FB_ONLY, no blend or (Cs - Cd) As + Cd) a passing
		// pixel replaces what is under it, so this is the GS's picture; elsewhere the passes keep
		// their plain order. The first pass then blends without a second source (the factor in the
		// colour's alpha; a CT24 target's alpha is not written).
		const bool abe = (u.flags & DrawU::kAbe) != 0;
		// The passing pixels of an alpha test GEQUAL 0x80 under (Cs - Cd) As + Cd have As >= 0x80:
		// Cs As - Cd (As - 1) by a subtracting blend (the GS's 2 Cs - Cd at As 0xff).
		// The same for (Cs - Cd) FIX + Cd with FIX above 0x80 (a constant: every pixel, every pass).
		auto over_of = [&](const Pass& P) {
			return abe && u.ba == 0 && u.bb == 1 && u.bd == 1 &&
			       ((P.apass == 1 && u.bc == 0 && ((u.atst == 5 && u.aref >= 0x80) || (u.atst == 6 && u.aref >= 0x7f))) ||
			        (u.bc == 2 && u.bfix > 0x80));
		};
		// R7b: a (Cs - Cd) C + Cd draw whose C can pass 0x80 (TTT's alpha-tested fight draws, whose
		// alphas stop at 0x80, never; stage 5's sky and hit sparks do): no fixed-function blend gives
		// Cs C / 128 - Cd (C / 128 - 1) for C on both sides of 0x80 or with Cs C / 128 above 255. Such a
		// draw is drawn in the GS's order, a triangle at a time with its passes, each pass after a copy
		// of the rectangle the triangle covers, and its pixels take the GS's blend of the copy's Cd in
		// the shader (d_over 2; the hardware's Cd share 0). RT_RENDER_D3D11_NO_OVERCOPY=1: R7's drawing.
		const bool cd_blend = abe && u.ba == 0 && u.bb == 1 && u.bd == 1 && (u.bc == 0 || u.bc == 2);
		bool over_copy = false;
		{
			static const bool no_overcopy = std::getenv("RT_RENDER_D3D11_NO_OVERCOPY") != nullptr;
			over_copy = cd_blend && !no_overcopy && !d.skin && (d.fv || d.v) &&
			            (u.bc == 2 ? u.bfix > 0x80 : max_source_alpha(d) > 0x80);
		}
		// AFAIL's two passes keep the GS's primitive order where it shows (backend_d3d11_hlsl.h
		// pixel()): the first pass records, per pixel, the last primitive that passed; the second
		// does not draw a failing pixel under a later passing one. For TTT's alpha tests on its CT24
		// frame (GEQUAL 0x80 or GREATER 0 with FB_ONLY, no blend or (Cs - Cd) As + Cd at As 0x80) a
		// passing pixel replaces what is under it, so this is the GS's picture; elsewhere the passes
		// keep their plain order. The first pass then blends without a second source (the factor in
		// the colour's alpha; a CT24 target's alpha is not written).
		static const bool no_order = std::getenv("RT_RENDER_D3D11_NO_ORDER") != nullptr;
		// (R7b: blended, only where every passing pixel has As of 0x80 or more, so that it replaces what
		// is under it: an alpha test LESS with RGB_ONLY, stage 5's hit sparks, was drawn wrongly)
		bool order = !no_order && !over_copy && np == 2 && passes[0].apass == 1 && passes[1].mask != 0 && u.fpsm == 1 &&
		             (!abe || (u.ba == 0 && u.bb == 1 && u.bc == 0 && u.bd == 1 &&
		                       ((u.atst == 5 && u.aref >= 0x80) || (u.atst == 6 && u.aref >= 0x7f))));
		// R7b: above scale 1 with the relaxed shaders, a fighter's skinned run goes without the
		// order buffer: its failing pixels are drawn first and the passing ones over them, so a passing
		// pixel replaces a failing one under it whatever their order (the case the order buffer keeps;
		// a translucent edge of a later triangle over an earlier opaque one is then not drawn). The
		// buffer's target switches, two per such draw, were most of the RX 580's time at 3.214. The
		// stage's draws keep it (drawn plainly their backdrops show R7's sky band).
		// RT_RENDER_D3D11_SCALED_ORDER=1: the order buffer for every draw above 1x too.
		static const bool scaled_order = std::getenv("RT_RENDER_D3D11_SCALED_ORDER") != nullptr;
		if (order && fast && relaxed_ && d.skin && !scaled_order) {
			order = false;
			std::swap(passes[0], passes[1]);
		}
		// A draw whose triangles cover no sample twice keeps the GS's order whatever the
		// passes' order (each pixel has one primitive), so it needs no order buffer: its first pass is
		// drawn as the ordered one (the same shader and blend) without the buffer's target, its second
		// without the buffer's test. Stage 6 (the temple hall) has 1,700-2,200 ordered draws a VBLANK,
		// and each one's switch of targets and of the buffer from target to texture held the RX 580's
		// GPU (above scale 1 only; RT_RENDER_D3D11_ALWAYS_ORDER=1: the buffer for every such draw).
		static const bool always_order = std::getenv("RT_RENDER_D3D11_ALWAYS_ORDER") != nullptr;
		// (Cutting the other draws into runs of such triangles, each run's two passes before the next,
		// was measured too: more draws, no faster on the RX 580.)
		const bool order_free = order && fast && d.fv && !d.skin && !always_order && tris_disjoint(d.fv, d.nv);
		if (order_free) ++order_free_;
		Tex* pb = order && !order_free ? prim_buffer(ct->w, ct->h) : nullptr;
		uint32_t seq = 0;
		if (pb) {
			if (++seq_ >= 4096) {
				seq_ = 1;
				const float zero[4] = {0, 0, 0, 0};  // (all bits zero: 0u in an R32_UINT target)
				for (auto& [k, t] : prims_) {
					RCmd& c = rec(RCmd::kClearRt);
					c.p0 = t.rtv.Get();
					std::memcpy(c.f, zero, sizeof zero);
				}
			}
			seq = seq_;
		}
		static const bool trace = std::getenv("RT_RENDER_D3D11_TRACE") != nullptr;
		if (trace)
			std::fprintf(stderr, "d3d11 draw c%d %ux%u z%d%s nv %u start %u tbase %u kind %d passes %d%s%s flags 0x%x ztst %u atst %u afail %u blend %u%u%u%u scissor %ld,%ld-%ld,%ld\n",
			             d.color, ct->w, ct->h, d.depth, use_depth ? "" : "(none)", d.nv, start, tbase, kind, np, seq ? " ordered" : "",
			             over_copy ? " over-copy" : "", u.flags, u.ztst, u.atst, u.afail, u.ba, u.bb, u.bc, u.bd, long(sr.left),
			             long(sr.top), long(sr.right), long(sr.bottom));
		// A pass's pipeline state; returns whether it is an "over" pass.
		auto bind_pass = [&](int i) {
			const Pass& P = passes[i];
			const bool first_ordered = (seq || order_free) && i == 0;
			if (seq) {
				// The first pass draws into the order buffer too; the second reads it (none without seq).
				rec_targets(first_ordered ? 2 : 1, rtv, first_ordered ? pb->rtv.Get() : nullptr, dsv);
				if (!first_ordered) {
					ID3D11ShaderResourceView* sv = pb->srv.Get();
					rec_srv(true, 14, 1, &sv);
				}
			}
			ID3D11PixelShader* ps = pixel_shader(d, kind, first_ordered);
			if (ps != bound_.ps) {
				rec(RCmd::kPs).p0 = ps;
				bound_.ps = ps;
			}
			const bool over = over_copy ? P.mask != 0 : over_of(P);
			ID3D11BlendState* bs = blend_state(u, P.mask, first_ordered, over && !over_copy, over && over_copy);
			if (bs != bound_.bs) {
				rec(RCmd::kBlend).p0 = bs;
				bound_.bs = bs;
			}
			ID3D11DepthStencilState* ds = depth_state(use_depth && zte, u.ztst, use_depth && P.zw);
			if (ds != bound_.ds) {
				rec(RCmd::kDepth).p0 = ds;
				bound_.ds = ds;
			}
			return over;
		};
		auto set_db = [&](uint32_t apass, uint32_t tb, uint32_t vb, uint32_t ov) {
			const uint32_t db[8] = {tb, bones, apass, vb, seq, ov, 0, 0};
			if (!bound_.valid_db || std::memcmp(bound_.db, db, sizeof db) != 0) {
				cb_put(3, db, sizeof db);
				std::memcpy(bound_.db, db, sizeof db);
				bound_.valid_db = true;
			}
		};
		if (over_copy && fast) {
			// Above 1x: one copy of the draw's rectangle before each pass; the pixels with C up to
			// 0x80 blend in the hardware against the target as it is, the others from the copy (an
			// earlier triangle of the same draw under them is not in it). A triangle at a time with a
			// copy each cost the RX 580 about 900 copies a VBLANK on 124104's stages 2 and 4.
			for (int i = 0; i < np; ++i) {
				const bool over = bind_pass(i);
				const bool copied = over && over_target_copy(d, *ct, sr, 0, d.nv);
				set_db(passes[i].apass, tbase, start, over ? (copied ? 3u : 1u) : 0u);
				rec_draw(d.nv);
			}
		} else if (over_copy) {
			for (uint32_t t = 0; t + 3 <= d.nv; t += 3) {
				const uint32_t tb = tbase + (kind == 0 ? (t / 3) * uint32_t(sizeof(TriRec)) : 0u);
				for (int i = 0; i < np; ++i) {
					const bool over = bind_pass(i);
					const bool copied = over && over_target_copy(d, *ct, sr, t, 3);
					set_db(passes[i].apass, tb, start + t, over ? (copied ? 2u : 1u) : 0u);
					rec_draw(3);
				}
			}
		} else {
			for (int i = 0; i < np; ++i) {
				const bool over = bind_pass(i);
				set_db(passes[i].apass, tbase, start, over ? 1u : 0u);
				rec_draw(d.nv);
			}
		}
		if (seq) ++ordered_;
	}

	void present(const PresentDesc& p) override {
		flush_draws();  // (the recorded draws first: the context's calls stay in order)
		++frames_;
		poll_gpu_done();
		gpu_frame_begin();  // (a frame of no other work: its picture's time)
		Tex* s = p.src ? get(p.src) : nullptr;
		// PI4 fix: a frame left out (skip_next_present): its work is submitted, nothing is shown, so
		// a frame queued for the display leaves without the game losing a VBLANK.
		const bool left_out = skip_present_ && swap_ && p.show;
		skip_present_ = false;
		if (left_out) {
			++skipped_presents_;
			if (p.frame_id && present_step_) present_step_(p.frame_id, kPresentNeverShown, 0);
		}
		if (swap_ && p.show && !left_out) {
			RECT rc = {};
			GetClientRect(hwnd_, &rc);
			uint32_t w = dw_ ? dw_ : uint32_t(std::max<LONG>(1, rc.right - rc.left));
			uint32_t h = dh_ ? dh_ : uint32_t(std::max<LONG>(1, rc.bottom - rc.top));
			if (w != sw_ || h != sh_) {
				unbind_targets();
				ctx_->Flush();
				if (SUCCEEDED(swap_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, swap_flags_))) {
					sw_ = w;
					sh_ = h;
				}
			}
			ComPtr<ID3D11Texture2D> bb;
			ComPtr<ID3D11RenderTargetView> rtv;
			if (SUCCEEDED(swap_->GetBuffer(0, IID_PPV_ARGS(&bb))) && SUCCEEDED(dev_->CreateRenderTargetView(bb.Get(), nullptr, &rtv))) {
				const float black[4] = {0, 0, 0, 1};
				unbind_targets();
				ctx_->ClearRenderTargetView(rtv.Get(), black);
				if (s || (p.ui && !p.ui->empty())) {
					ID3D11RenderTargetView* r = rtv.Get();
					ctx_->OMSetRenderTargets(1, &r, nullptr);
					if (s) encode_picture(*s, p, float(sw_), float(sh_), true);
					encode_ui(p, float(sw_), float(sh_));
					end_util();
				}
			}
			bb.Reset();
			rtv.Reset();
			// Never a blocking sync interval: rt-boot's pacer sets the pace, and a flip-model Present(1)
			// from the GS thread waited about 250 ms a frame on the RX 580's desktop while the window's
			// thread was held by the pacer. Paced (vsync_): interval 0 without tearing, so the
			// compositor shows the newest frame at the display's refresh; unpaced: tearing allowed.
			// PI4 fix: with display pacing at 2+ refreshes per VBLANK (120 Hz) the interval is that
			// count (set_sync_interval; on the render thread of backend_queue.cpp, not the GS thread),
			// so each frame stays its two refreshes even when its work crosses a latch.
			const UINT pf = (!vsync_ && tearing_) ? DXGI_PRESENT_ALLOW_TEARING : 0;
			const double c0 = p.frame_id && present_step_ ? steady_now() : 0;
			gpu_frame_end();  // (before Present: the GPU's wait for a free back buffer is not the frame's work)
			const auto pr0 = std::chrono::steady_clock::now();
			swap_->Present(vsync_ ? UINT(sync_interval_) : 0u, pf);
			present_ns_.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - pr0).count()),
			                      std::memory_order_relaxed);
			// PI4: the frame's way to the display (rt-boot's --pace display and latency records):
			// its present count, matched to the swap chain's frame statistics later.
			if (p.frame_id && present_step_) {
				present_step_(p.frame_id, kPresentCall, c0);
				present_step_(p.frame_id, kPresentReturned, steady_now());
				UINT pc = 0;
				if (SUCCEEDED(swap_->GetLastPresentCount(&pc))) {
					shown_q_.push_back({p.frame_id, pc});
				} else {
					present_step_(p.frame_id, kPresentNeverShown, 0);
					++ps_unknown_;
				}
			}
			poll_presented();
		} else {
			gpu_frame_end();
			ctx_->Flush();
		}
		if (p.frame_id && gpu_done_) {
			D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
			ComPtr<ID3D11Query> q;
			if (SUCCEEDED(dev_->CreateQuery(&qd, &q))) {
				ctx_->End(q.Get());
				pending_.push_back({p.frame_id, q});
			}
		}
		static const bool plog = std::getenv("RT_RENDER_PASSLOG") != nullptr;
		if (plog && frames_ % 100 == 0) {
			std::fprintf(stderr, "render d3d11 per frame: target switches %.1f draws %.1f clears %.1f ordered %.1f over copies %.1f (frames %llu)\n",
			             double(passes_) / 100.0, double(draws_) / 100.0, double(clears_) / 100.0, double(ordered_) / 100.0,
			             double(over_copies_) / 100.0, (unsigned long long)frames_);
			std::fprintf(stderr, "render d3d11 per frame: ordered without the buffer %.1f\n", double(order_free_) / 100.0);
			order_free_ = 0;
			std::fprintf(stderr,
			             "render d3d11 per frame ms: record %.3f (arena %.3f constants %.3f) flush %.3f (Draw %.3f) constant puts %.1f flushes %.1f ring %d\n",
			             double(pr_draw_ - pr_flush_in_draw_) / 1e8, double(pr_arena_) / 1e8, double(pr_cb_) / 1e8, double(pr_flush_) / 1e8,
			             double(pr_dcall_) / 1e8, double(pr_maps_) / 100.0, double(flushes_) / 100.0, ring_ ? 1 : 0);
			passes_ = draws_ = clears_ = ordered_ = over_copies_ = flushes_ = 0;
			pr_draw_ = pr_arena_ = pr_cb_ = pr_flush_ = pr_flush_in_draw_ = pr_dcall_ = pr_maps_ = 0;
		}
	}

	void set_gpu_done(std::function<void(uint64_t, double)> fn) override { gpu_done_ = std::move(fn); }
	void set_present_step(std::function<void(uint64_t, int, double)> fn) override { present_step_ = std::move(fn); }
	bool reports_present_steps() const override { return swap_ != nullptr; }
	void set_sync_interval(int n) override { sync_interval_ = std::clamp(n, 0, 4); }
	void skip_next_present() override { skip_present_ = true; }
	void times(BackendTimes* t) const override {
		t->gpu_ns = gpu_ns_.load(std::memory_order_relaxed);
		t->gpu_frames = gpu_frames_.load(std::memory_order_relaxed);
		t->gpu_idle_ns = gpu_idle_ns_.load(std::memory_order_relaxed);
		t->present_ns = present_ns_.load(std::memory_order_relaxed);
	}
	// R7b: above scale 1 the shaders compiled without IEEE strictness, with the no-op discard
	// (true; rt-boot --render-exact: false, R7's shaders). Scale 1 never draws with them.
	void set_fast_scaled(bool on) override {
		flush_draws();  // (the recorded draws first: the context's calls stay in order)
		if (on == relaxed_) return;
		{
			std::lock_guard<std::mutex> l(q_m_);
			relaxed_ = on;
			variants_.clear();  // (compiled again with the new flags)
			ready_.clear();
			last_key_ = ~uint64_t(0);
			last_ps_ = nullptr;
		}
		std::string err;
		const char* vsn[2] = {"vs_fast", "vs_skin_fast"};
		for (int i = 0; i < 2; ++i) {
			ComPtr<ID3DBlob> b = sc_.compile(d3d11::kHlsl, vsn[i], "vs_5_0", {}, &err, on);
			ComPtr<ID3D11VertexShader> v;
			if (b && SUCCEEDED(dev_->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &v))) vs_[1 + 2 * i] = v;
		}
		for (int i : {1, 4}) {
			std::vector<std::pair<std::string, std::string>> defs = gen_defs(i >= 3);
			if (on && !std::getenv("RT_RENDER_D3D11_NO_HWZ")) defs.push_back({"HWZ", "1"});
			ComPtr<ID3DBlob> b = sc_.compile(d3d11::kHlsl, "ps_fast", "ps_5_0", defs, &err, on);
			ComPtr<ID3D11PixelShader> ps;
			if (b && SUCCEEDED(dev_->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps))) ps_gen_[i] = ps;
		}
		if (!err.empty()) std::fprintf(stderr, "%s\n", err.c_str());
		bound_.valid = false;
	}
	// RT_RENDER_D3D11_DEBUG=1: the debug layer's messages to stderr.
	void debug_messages() {
		if (!info_) return;
		const UINT64 n = info_->GetNumStoredMessages();
		for (UINT64 i = 0; i < n && i < 50; ++i) {
			SIZE_T len = 0;
			info_->GetMessage(i, nullptr, &len);
			std::vector<uint8_t> buf(len);
			auto* m = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
			if (SUCCEEDED(info_->GetMessage(i, m, &len))) std::fprintf(stderr, "d3d11: %.*s\n", int(m->DescriptionByteLength), m->pDescription);
		}
		info_->ClearStoredMessages();
	}

	bool read_picture(const PresentDesc& p, uint32_t w, uint32_t h, std::vector<uint8_t>* out) override {
		flush_draws();  // (the recorded draws first: the context's calls stay in order)
		Tex* s = p.src ? get(p.src) : nullptr;
		if ((!s && !p.screen) || w == 0 || h == 0) return false;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = w;
		td.Height = h;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.SampleDesc.Count = 1;
		td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_RENDER_TARGET;
		ComPtr<ID3D11Texture2D> t, st;
		ComPtr<ID3D11RenderTargetView> rtv;
		if (FAILED(dev_->CreateTexture2D(&td, nullptr, &t)) || FAILED(dev_->CreateRenderTargetView(t.Get(), nullptr, &rtv))) return false;
		td.Usage = D3D11_USAGE_STAGING;
		td.BindFlags = 0;
		td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		if (FAILED(dev_->CreateTexture2D(&td, nullptr, &st))) return false;
		unbind_targets();
		const float black[4] = {0, 0, 0, 1};
		ctx_->ClearRenderTargetView(rtv.Get(), black);
		ID3D11RenderTargetView* r = rtv.Get();
		ctx_->OMSetRenderTargets(1, &r, nullptr);
		if (s) encode_picture(*s, p, float(w), float(h), p.screen);
		if (p.screen) encode_ui(p, float(w), float(h));
		end_util();
		ctx_->CopyResource(st.Get(), t.Get());
		D3D11_MAPPED_SUBRESOURCE m;
		if (FAILED(ctx_->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
		out->resize(size_t(w) * h * 4);
		for (uint32_t y = 0; y < h; ++y) {
			const uint8_t* q = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
			uint8_t* o = out->data() + size_t(y) * w * 4;
			for (uint32_t x = 0; x < w; ++x) {  // BGRA -> RGBA
				o[4 * x] = q[4 * x + 2];
				o[4 * x + 1] = q[4 * x + 1];
				o[4 * x + 2] = q[4 * x];
				o[4 * x + 3] = 0xff;
			}
		}
		ctx_->Unmap(st.Get(), 0);
		return true;
	}

	void set_drawable_size(uint32_t w, uint32_t h) override {
		dw_ = w;
		dh_ = h;
	}

	bool read_texture(int id, Rect r, std::vector<uint8_t>* out) override {
		flush_draws();  // (the recorded draws first: the context's calls stay in order)
		debug_messages();
		Tex* t = get(id);
		if (!t || !t->t || r.w <= 0 || r.h <= 0) return false;
		D3D11_TEXTURE2D_DESC td;
		t->t->GetDesc(&td);
		td.Usage = D3D11_USAGE_STAGING;
		td.BindFlags = 0;
		td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		td.MiscFlags = 0;
		const bool whole = t->depth;  // (a depth resource is copied whole)
		if (!whole) {
			td.Width = UINT(r.w);
			td.Height = UINT(r.h);
		}
		ComPtr<ID3D11Texture2D> st;
		if (FAILED(dev_->CreateTexture2D(&td, nullptr, &st))) return false;
		unbind_targets();
		if (whole) {
			ctx_->CopyResource(st.Get(), t->t.Get());
		} else {
			const D3D11_BOX b = {UINT(r.x), UINT(r.y), 0, UINT(r.x + r.w), UINT(r.y + r.h), 1};
			ctx_->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, t->t.Get(), 0, &b);
		}
		D3D11_MAPPED_SUBRESOURCE m;
		if (FAILED(ctx_->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
		const size_t bp = bpt(t->f), row = size_t(r.w) * bp;
		out->resize(row * size_t(r.h));
		for (int y = 0; y < r.h; ++y) {
			const uint8_t* q = static_cast<const uint8_t*>(m.pData) + size_t(whole ? y + r.y : y) * m.RowPitch + (whole ? size_t(r.x) * 4 : 0);
			if (!t->depth) {
				std::memcpy(out->data() + size_t(y) * row, q, row);
				continue;
			}
			for (int x = 0; x < r.w; ++x) {
				float f;
				std::memcpy(&f, q + size_t(x) * 4, 4);
				const double z = std::min(4294967295.0, std::max(0.0, std::round(double(f) * 4294967296.0)));
				const uint32_t zi = uint32_t(z);
				std::memcpy(out->data() + size_t(y) * row + size_t(x) * 4, &zi, 4);
			}
		}
		ctx_->Unmap(st.Get(), 0);
		if (std::getenv("RT_RENDER_D3D11_TRACE"))
			std::fprintf(stderr, "d3d11 read t%d %ux%u rect %d,%d %dx%d first %02x%02x%02x%02x mid %02x%02x%02x%02x\n", id, t->w, t->h, r.x,
			             r.y, r.w, r.h, (*out)[0], (*out)[1], (*out)[2], (*out)[3], (*out)[out->size() / 2], (*out)[out->size() / 2 + 1],
			             (*out)[out->size() / 2 + 2], (*out)[out->size() / 2 + 3]);
		return true;
	}

private:
	struct Tex {
		ComPtr<ID3D11Texture2D> t;
		ComPtr<ID3D11ShaderResourceView> srv;
		ComPtr<ID3D11RenderTargetView> rtv;
		ComPtr<ID3D11DepthStencilView> dsv;
		uint32_t w = 0, h = 0;
		TexFmt f = TexFmt::RGBA8U;
		bool depth = false, scratch = false;
	};
	// backend_d3d11_hlsl.h DrawCB.
	struct DrawCB {
		DrawU u;
		RepRect rr[kMaxReps];
		float tgt_w = 0, tgt_h = 0, pad0 = 0, pad1 = 0;
	};
	static_assert(sizeof(DrawCB) == 304, "DrawCB layout");

	// ---- the draws' recorder (the D3D11 draw cost) ----
	// draw() records its context calls here and writes its vertices and constants straight into
	// the arena and the constant ring, both mapped once per chunk of draws (NO_OVERWRITE); flush()
	// unmaps them and makes the calls. Each Map was 0.2-0.5 us on the RX 580's driver, four or five a
	// draw (stage 6: 24,000 a VBLANK). Every other entry point flushes first, so the context sees
	// the same calls in the same order as before. RT_RENDER_D3D11_NO_RECORD=1: one draw a chunk.
	struct RCmd {
		enum K : uint8_t { kTargets, kCommon, kPsSrv, kVsSrv, kScissor, kVs, kPs, kBlend, kDepth, kCb, kDraw, kClearRt, kClearDs, kCopy };
		K k = kDraw;
		uint8_t slot = 0, n = 0;
		uint32_t a = 0, b = 0;
		void* p0 = nullptr;
		void* p1 = nullptr;
		void* p2 = nullptr;
		float f[4] = {};
		D3D11_RECT r = {};
	};
	std::vector<RCmd> rc_;
	std::vector<ID3D11ShaderResourceView*> rsrv_;  // kPsSrv/kVsSrv's views (a: first index)
	RCmd& rec(RCmd::K k) {
		rc_.emplace_back();
		RCmd& c = rc_.back();
		c.k = k;
		return c;
	}
	void rec_srv(bool ps, uint32_t slot, uint32_t n, ID3D11ShaderResourceView* const* v) {
		RCmd& c = rec(ps ? RCmd::kPsSrv : RCmd::kVsSrv);
		c.slot = uint8_t(slot);
		c.n = uint8_t(n);
		c.a = uint32_t(rsrv_.size());
		rsrv_.insert(rsrv_.end(), v, v + n);
	}
	void rec_targets(uint32_t n, ID3D11RenderTargetView* r0, ID3D11RenderTargetView* r1, ID3D11DepthStencilView* ds, float vw = 0,
	                 float vh = 0) {
		RCmd& c = rec(RCmd::kTargets);
		c.n = uint8_t(n);
		c.p0 = r0;
		c.p1 = r1;
		c.p2 = ds;
		c.f[0] = vw;
		c.f[1] = vh;
	}
	void rec_draw(UINT n) {
		RCmd& c = rec(RCmd::kDraw);
		c.a = n;
		++draws_;
		++chunk_draws_;
	}
	// The constant ring (D3D11.1: constant buffer offsets and NO_OVERWRITE maps of dynamic constant
	// buffers), or without it each slot's buffer written at its turn (Map DISCARD, as before).
	static constexpr size_t kRingBytes = size_t(4) << 20;
	ComPtr<ID3D11DeviceContext1> ctx1_;
	ComPtr<ID3D11Buffer> ring_;
	size_t ring_size_ = 0, ring_off_ = 0;
	uint8_t* ring_ptr_ = nullptr;  // mapped for the chunk
	bool ring_discard_ = true;
	std::vector<uint8_t> cbstage_;  // without the ring: the chunk's constants
	// What each draw slot (b0 DrawCB, b1 PalCB, b2 SkinCB, b3 DrawB) holds, for a wrap of the ring.
	uint8_t slot_cpu_[4][1024] = {};
	uint32_t slot_bytes_[4] = {};
	uint32_t slot_at_[4] = {};
	// The arena mapped for the chunk.
	uint8_t* arena_ptr_ = nullptr;
	uint64_t chunk_draws_ = 0, flushes_ = 0;
	bool flushing_ = false;
	bool record_ = true;
	ID3D11Buffer* slot_buffer(uint32_t s) const {
		return s == 0 ? cb_draw_.Get() : s == 1 ? cb_pal_.Get() : s == 2 ? cb_skin_.Get() : cb_db_.Get();
	}
	// The ring, where the device has D3D11.1's constant buffer offsets and NO_OVERWRITE maps of
	// dynamic constant and shader-resource buffers (RT_RENDER_D3D11_NO_RING=1: without it).
	void make_ring() {
		if (std::getenv("RT_RENDER_D3D11_NO_RING") || !no_overwrite_srv_) return;
		D3D11_FEATURE_DATA_D3D11_OPTIONS o = {};
		if (FAILED(dev_->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof o)) || !o.ConstantBufferOffsetting ||
		    !o.MapNoOverwriteOnDynamicConstantBuffer || FAILED(ctx_.As(&ctx1_)))
			return;
		for (size_t bytes : {kRingBytes, size_t(64) << 10}) {
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = UINT(bytes);
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			if (SUCCEEDED(dev_->CreateBuffer(&bd, nullptr, &ring_))) {
				ring_size_ = bytes;
				ring_off_ = 0;
				ring_discard_ = true;
				return;
			}
		}
		ctx1_.Reset();
	}
	static uint32_t cb_round(size_t n) { return uint32_t((n + 255) & ~size_t(255)); }
	// Room in the ring for `bytes` more (a wrap flushes the chunk, then puts every slot's contents in
	// the new ring and binds them again).
	void ring_room(size_t bytes) {
		if (!ring_ || ring_off_ + bytes <= ring_size_) return;
		flush_draws();
		ring_off_ = 0;
		ring_discard_ = true;
		for (uint32_t s = 0; s < 4; ++s)
			if (slot_bytes_[s]) cb_put(s, slot_cpu_[s], slot_bytes_[s]);
	}
	// Slot `s`'s constants for the draws recorded next.
	void cb_put(uint32_t s, const void* p, size_t n) {
		const uint64_t t0 = prof_ ? pnow() : 0;
		if (prof_) ++pr_maps_;
		if (p != slot_cpu_[s]) std::memcpy(slot_cpu_[s], p, n);
		slot_bytes_[s] = uint32_t(n);
		RCmd& c = rec(RCmd::kCb);
		c.slot = uint8_t(s);
		c.b = uint32_t(n);
		if (ring_) {
			const uint32_t need = cb_round(n);
			if (ring_off_ + need > ring_size_) {
				rc_.pop_back();
				ring_room(need);
				cb_put(s, slot_cpu_[s], n);
				return;
			}
			if (!ring_ptr_) {
				D3D11_MAPPED_SUBRESOURCE m;
				if (FAILED(ctx_->Map(ring_.Get(), 0, ring_discard_ ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m))) {
					rc_.pop_back();
					return;
				}
				ring_discard_ = false;
				ring_ptr_ = static_cast<uint8_t*>(m.pData);
			}
			std::memcpy(ring_ptr_ + ring_off_, p, n);
			c.a = uint32_t(ring_off_);
			slot_at_[s] = c.a;
			ring_off_ += need;
		} else {
			c.a = uint32_t(cbstage_.size());
			cbstage_.insert(cbstage_.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
		}
		if (prof_) pr_cb_ += pnow() - t0;
	}
	// The slots bound again (after a utility pass bound its own buffers).
	void cb_rebind() {
		for (uint32_t s = 0; s < 4; ++s) {
			if (!slot_bytes_[s]) continue;
			if (ring_) {
				RCmd& c = rec(RCmd::kCb);
				c.slot = uint8_t(s);
				c.a = slot_at_[s];
				c.b = slot_bytes_[s];
			} else {
				cb_put(s, slot_cpu_[s], slot_bytes_[s]);
			}
		}
	}
	// The recorded calls made: the arena and the ring unmapped, then each call in order.
	void flush_draws() {
		if (flushing_) return;
		if (arena_ptr_) {
			ctx_->Unmap(arena_.Get(), 0);
			arena_ptr_ = nullptr;
		}
		if (ring_ptr_) {
			ctx_->Unmap(ring_.Get(), 0);
			ring_ptr_ = nullptr;
		}
		if (rc_.empty()) return;
		flushing_ = true;
		const uint64_t t0 = prof_ ? pnow() : 0;
		++flushes_;
		for (const RCmd& c : rc_) {
			switch (c.k) {
			case RCmd::kTargets: {
				ID3D11RenderTargetView* r[2] = {static_cast<ID3D11RenderTargetView*>(c.p0), static_cast<ID3D11RenderTargetView*>(c.p1)};
				ctx_->OMSetRenderTargets(c.n, c.n ? r : nullptr, static_cast<ID3D11DepthStencilView*>(c.p2));
				if (c.f[0] > 0) {
					const D3D11_VIEWPORT vp = {0, 0, c.f[0], c.f[1], 0, 1};
					ctx_->RSSetViewports(1, &vp);
				}
				break;
			}
			case RCmd::kCommon: exec_common(static_cast<ID3D11ShaderResourceView*>(c.p0)); break;
			case RCmd::kPsSrv: ctx_->PSSetShaderResources(c.slot, c.n, rsrv_.data() + c.a); break;
			case RCmd::kVsSrv: ctx_->VSSetShaderResources(c.slot, c.n, rsrv_.data() + c.a); break;
			case RCmd::kScissor: ctx_->RSSetScissorRects(1, &c.r); break;
			case RCmd::kVs: ctx_->VSSetShader(static_cast<ID3D11VertexShader*>(c.p0), nullptr, 0); break;
			case RCmd::kPs: ctx_->PSSetShader(static_cast<ID3D11PixelShader*>(c.p0), nullptr, 0); break;
			case RCmd::kBlend: ctx_->OMSetBlendState(static_cast<ID3D11BlendState*>(c.p0), nullptr, 0xffffffff); break;
			case RCmd::kDepth: ctx_->OMSetDepthStencilState(static_cast<ID3D11DepthStencilState*>(c.p0), 0); break;
			case RCmd::kCb: {
				ID3D11Buffer* b = slot_buffer(c.slot);
				if (ring_) {
					b = ring_.Get();
					const UINT first = c.a / 16, num = cb_round(c.b) / 16;
					ctx1_->VSSetConstantBuffers1(c.slot, 1, &b, &first, &num);
					ctx1_->PSSetConstantBuffers1(c.slot, 1, &b, &first, &num);
				} else {
					write_cb(b, cbstage_.data() + c.a, c.b);
				}
				break;
			}
			case RCmd::kDraw: {
				const uint64_t d0 = prof_ ? pnow() : 0;
				ctx_->Draw(c.a, 0);
				if (prof_) pr_dcall_ += pnow() - d0;
				break;
			}
			case RCmd::kClearRt: ctx_->ClearRenderTargetView(static_cast<ID3D11RenderTargetView*>(c.p0), c.f); break;
			case RCmd::kClearDs: ctx_->ClearDepthStencilView(static_cast<ID3D11DepthStencilView*>(c.p0), D3D11_CLEAR_DEPTH, c.f[0], 0); break;
			case RCmd::kCopy: {
				const D3D11_BOX box = {UINT(c.r.left), UINT(c.r.top), 0, UINT(c.r.right), UINT(c.r.bottom), 1};
				ctx_->CopySubresourceRegion(static_cast<ID3D11Resource*>(c.p0), 0, UINT(c.r.left), UINT(c.r.top), 0,
				                            static_cast<ID3D11Resource*>(c.p1), 0, &box);
				break;
			}
			}
		}
		rc_.clear();
		rsrv_.clear();
		cbstage_.clear();
		chunk_draws_ = 0;
		flushing_ = false;
		if (prof_) pr_flush_ += pnow() - t0;
	}

	// The order buffer of a colour target's size (R32_UINT, cleared once; draws are told apart by
	// their number).
	Tex* prim_buffer(uint32_t w, uint32_t h) {
		const uint64_t k = uint64_t(w) << 32 | h;
		auto it = prims_.find(k);
		if (it != prims_.end()) return &it->second;
		Tex t;
		t.w = w;
		t.h = h;
		t.f = TexFmt::R32U;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = w;
		td.Height = h;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.SampleDesc.Count = 1;
		td.Format = DXGI_FORMAT_R32_UINT;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(dev_->CreateTexture2D(&td, nullptr, &t.t)) || FAILED(dev_->CreateRenderTargetView(t.t.Get(), nullptr, &t.rtv)) ||
		    FAILED(dev_->CreateShaderResourceView(t.t.Get(), nullptr, &t.srv)))
			return nullptr;
		rec(RCmd::kClearRt).p0 = t.rtv.Get();  // (zero)
		return &prims_.emplace(k, t).first->second;
	}

	// R7b: an upper bound of a draw's source alpha As after TFX (backend_d3d11_hlsl.h pixel()): the
	// vertices' alphas and, with TCC, the texture's (an indexed texture's palette; 255 for others).
	// A replacement image is taken to stay within its palette's alphas (the pack keeps the PS2 range).
	static int max_source_alpha(const DrawCall& d) {
		const DrawU& u = d.u;
		int va = 0;
		if (d.fv) {
			for (uint32_t i = 0; i < d.nv; ++i) va = std::max(va, int(d.fv[i].rgba >> 24));
		} else if (d.tris) {
			for (uint32_t i = 0; i < d.nv / 3; ++i) {
				const TriRec& t = d.tris[i];
				va = std::max({va, int(t.ca >> 24), int(t.cb >> 24), int(t.cc >> 24), int(t.flat_rgba >> 24)});
			}
		} else {
			va = 255;
		}
		if ((u.flags & DrawU::kTme) == 0 || (u.flags & DrawU::kTcc) == 0) return va;
		int ta = 255;
		if (u.tex_kind == DrawU::kIndex && d.palette) {
			ta = 0;
			for (int i = 0; i < 256; ++i) ta = std::max(ta, int(d.palette[i] >> 24));
		}
		switch (u.tfx) {
		case 0: return std::min(255, (ta * va) >> 7);
		case 2: return std::min(255, ta + va);
		default: return ta;
		}
	}
	// R7b: the rectangle of `ct` vertices [first, first + count) of an "over" draw can reach (their box
	// within the scissor)
	// copied into a texture of the target's size bound at t15 (backend_d3d11_hlsl.h dcopy).
	bool over_target_copy(const DrawCall& d, const Tex& ct, const D3D11_RECT& sr, uint32_t first, uint32_t count) {
		float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
		for (uint32_t i = first; i < first + count && i < d.nv; ++i) {
			const float x = d.fv ? d.fv[i].x : d.v[i].x, y = d.fv ? d.fv[i].y : d.v[i].y;
			x0 = std::min(x0, x);
			y0 = std::min(y0, y);
			x1 = std::max(x1, x);
			y1 = std::max(y1, y);
		}
		const LONG l = std::max(sr.left, LONG(std::floor(x0)) - 1), t = std::max(sr.top, LONG(std::floor(y0)) - 1);
		const LONG r = std::min(sr.right, LONG(std::ceil(x1)) + 1), b = std::min(sr.bottom, LONG(std::ceil(y1)) + 1);
		if (r <= l || b <= t) return false;
		const uint64_t k = uint64_t(ct.w) << 32 | ct.h;
		auto it = copies_.find(k);
		if (it == copies_.end()) {
			Tex c;
			c.w = ct.w;
			c.h = ct.h;
			D3D11_TEXTURE2D_DESC td = {};
			td.Width = ct.w;
			td.Height = ct.h;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.SampleDesc.Count = 1;
			td.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
			sv.Format = DXGI_FORMAT_R8G8B8A8_UINT;
			sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			sv.Texture2D.MipLevels = 1;
			if (FAILED(dev_->CreateTexture2D(&td, nullptr, &c.t)) || FAILED(dev_->CreateShaderResourceView(c.t.Get(), &sv, &c.srv)))
				return false;
			it = copies_.emplace(k, c).first;
		}
		RCmd& c = rec(RCmd::kCopy);
		c.p0 = it->second.t.Get();
		c.p1 = ct.t.Get();
		c.r = D3D11_RECT{l, t, r, b};
		ID3D11ShaderResourceView* v = it->second.srv.Get();
		rec_srv(true, 15, 1, &v);
		++over_copies_;
		return true;
	}

	static size_t bpt(TexFmt f) { return f == TexFmt::R8U ? 1 : 4; }
	Tex* get(int id) {
		const auto it = tex_.find(id);
		return it == tex_.end() ? nullptr : &it->second;
	}
	static uint8_t write_mask(uint32_t fbmsk) {
		uint8_t m = 0;
		for (int c = 0; c < 4; ++c)
			if (((fbmsk >> (8 * c)) & 0xffu) != 0xffu) m |= uint8_t(1u << c);
		return m;
	}

	// ---- shaders ----
	bool make_shaders(std::string* err) {
		const std::vector<std::pair<std::string, std::string>> none;
		const char* vsn[4] = {"vs_main", "vs_fast", "vs_skin", "vs_skin_fast"};
		for (int i = 0; i < 4; ++i) {
			ComPtr<ID3DBlob> b = sc_.compile(d3d11::kHlsl, vsn[i], "vs_5_0", none, err);
			if (!b || FAILED(dev_->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs_[i]))) return false;
		}
		const char* psn[3] = {"ps_main", "ps_fast", "ps_skin"};
		for (int i = 0; i < 6; ++i) {
			ComPtr<ID3DBlob> b = sc_.compile(d3d11::kHlsl, psn[i % 3], "ps_5_0", gen_defs(i >= 3), err);
			if (!b || FAILED(dev_->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps_gen_[i]))) return false;
		}
		auto vs = [&](const char* e, ComPtr<ID3D11VertexShader>* o) {
			ComPtr<ID3DBlob> b = sc_.compile(d3d11::kHlslUtil, e, "vs_5_0", none, err);
			return b && SUCCEEDED(dev_->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, o->GetAddressOf()));
		};
		auto ps = [&](const char* e, ComPtr<ID3D11PixelShader>* o) {
			ComPtr<ID3DBlob> b = sc_.compile(d3d11::kHlslUtil, e, "ps_5_0", none, err);
			return b && SUCCEEDED(dev_->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, o->GetAddressOf()));
		};
		return vs("vs_present", &vs_present_) && ps("ps_present", &ps_present_) && vs("vs_full", &vs_full_) &&
		       ps("ps_stretch4", &ps_stretch4_) && ps("ps_zfrom_uint", &ps_zuint_) && ps("ps_zfrom_depth", &ps_zdepth_);
	}
	std::vector<std::pair<std::string, std::string>> gen_defs(bool prim) const {
		std::vector<std::pair<std::string, std::string>> d = {{"EXACT", exact_ ? "1" : "0"}};
		if (prim) d.push_back({"PRIMID", "1"});
		return d;
	}
	// The draw's pixel shader: the variant specialised for its state once compiled (on the
	// workers), the generic one until then.
	ID3D11PixelShader* pixel_shader(const DrawCall& d, int kind, bool prim) {
		const int entry = kind == 0 ? 0 : (kind == 2 ? 2 : 1);  // ps_main, ps_fast, ps_skin
		const int gi = entry + (prim ? 3 : 0);                   // (+3: PRIMID, the first ordered pass)
		static const bool generic = std::getenv("RT_RENDER_GENERIC") != nullptr;
		if (generic) return ps_gen_[gi].Get();
		const DrawU& u = d.u;
		const uint32_t a = (u.flags & 0xffffu) | (u.tex_kind & 7u) << 16 | (u.tfx & 3u) << 19 | (u.fpsm & 3u) << 21 |
		                   (u.ztst & 3u) << 23 | (u.atst & 7u) << 25 | (u.afail & 3u) << 28;
		const uint32_t b = (u.ba & 3u) | (u.bb & 3u) << 2 | (u.bc & 3u) << 4 | (u.bd & 3u) << 6;
		const uint64_t key = uint64_t(a) | uint64_t(b) << 32 | uint64_t(entry) << 40 | (prim ? 1ull << 43 : 0);
		if (key == last_key_ && last_ps_) return last_ps_;
		// (the compiled variants this thread has seen: no lock; stage 6 alternates three states a draw)
		if (auto r = ready_.find(key); r != ready_.end()) {
			last_key_ = key;
			last_ps_ = r->second;
			return last_ps_;
		}
		std::lock_guard<std::mutex> l(q_m_);
		auto it = variants_.find(key);
		if (it == variants_.end()) {
			variants_[key] = nullptr;
			queue_.push_back(key);
			q_cv_.notify_one();
			return ps_gen_[gi].Get();
		}
		if (!it->second) return ps_gen_[gi].Get();
		last_key_ = key;
		last_ps_ = it->second.Get();
		ready_[key] = last_ps_;
		return last_ps_;
	}
	void worker() {
		for (;;) {
			uint64_t key;
			{
				std::unique_lock<std::mutex> l(q_m_);
				q_cv_.wait(l, [&] { return stop_ || !queue_.empty(); });
				if (stop_) return;
				key = queue_.front();
				queue_.pop_front();
			}
			const int entry = int((key >> 40) & 7u);
			const bool prim = ((key >> 43) & 1u) != 0;
			char a[16], b[16];
			std::snprintf(a, sizeof a, "0x%xu", unsigned(key & 0xffffffffu));
			std::snprintf(b, sizeof b, "0x%xu", unsigned((key >> 32) & 0xffu));
			// (R7b: above scale 1, ps_fast's variants relaxed)
			bool relaxed;
			{
				std::lock_guard<std::mutex> l(q_m_);
				relaxed = relaxed_ && entry == 1;
			}
			static const bool no_noop = std::getenv("RT_RENDER_NO_NOOP") != nullptr;
			std::vector<std::pair<std::string, std::string>> defs = {
				{"SPEC", "1"}, {"FC_A", a}, {"FC_B", b}, {"FAST", entry == 1 ? "1" : "0"}, {"EXACT", exact_ ? "1" : "0"},
				{"PRIMID", prim ? "1" : "0"}};
			if (relaxed && !no_noop) defs.push_back({"NOOP", "1"});
			static const bool no_hwz = std::getenv("RT_RENDER_D3D11_NO_HWZ") != nullptr;
			if (relaxed && !no_hwz) defs.push_back({"HWZ", "1"});
			std::string err;
			const char* en[3] = {"ps_main", "ps_fast", "ps_skin"};
			ComPtr<ID3DBlob> code = sc_.compile(d3d11::kHlsl, en[entry], "ps_5_0", defs, &err, relaxed);
			ComPtr<ID3D11PixelShader> ps;
			if (code) dev_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ps);
			else std::fprintf(stderr, "%s\n", err.c_str());
			std::lock_guard<std::mutex> l(q_m_);
			if (ps) variants_[key] = ps;
		}
	}

	// ---- fixed state ----
	bool make_states(std::string* err) {
		D3D11_RASTERIZER_DESC rd = {};
		rd.FillMode = D3D11_FILL_SOLID;
		rd.CullMode = D3D11_CULL_NONE;
		rd.DepthClipEnable = FALSE;
		rd.ScissorEnable = TRUE;
		if (FAILED(dev_->CreateRasterizerState(&rd, &rs_))) return fail(err, "rasterizer state");
		rd.ScissorEnable = FALSE;
		if (FAILED(dev_->CreateRasterizerState(&rd, &rs_noscissor_))) return fail(err, "rasterizer state");
		// s0-s7: kSmpL00..kSmpN11 (filter, then s/t repeat); s8, s9: the replacement images'.
		for (int i = 0; i < 10; ++i) {
			D3D11_SAMPLER_DESC sd = {};
			const bool lin = i < 4 || i == 8;
			sd.Filter = lin ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
			const int w = i < 8 ? (i & 3) : 0;
			sd.AddressU = (w & 1) ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.AddressV = (w & 2) ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
			sd.MaxLOD = D3D11_FLOAT32_MAX;
			if (FAILED(dev_->CreateSamplerState(&sd, &smp_[i]))) return fail(err, "sampler");
		}
		auto cb = [&](UINT bytes, ComPtr<ID3D11Buffer>* o) {
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = (bytes + 15) & ~15u;
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			return SUCCEEDED(dev_->CreateBuffer(&bd, nullptr, o->GetAddressOf()));
		};
		if (!cb(sizeof(DrawCB), &cb_draw_) || !cb(1024, &cb_pal_) || !cb(272, &cb_skin_) || !cb(32, &cb_db_) || !cb(48, &cb_pu_) ||
		    !cb(16, &cb_bu_))
			return fail(err, "constant buffers");
		D3D11_DEPTH_STENCIL_DESC dd = {};
		dd.DepthEnable = FALSE;
		dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
		if (FAILED(dev_->CreateDepthStencilState(&dd, &ds_off_))) return fail(err, "depth state");
		dd.DepthEnable = TRUE;
		dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		if (FAILED(dev_->CreateDepthStencilState(&dd, &ds_write_))) return fail(err, "depth state");
		D3D11_BLEND_DESC bd = {};
		bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(dev_->CreateBlendState(&bd, &bs_copy_))) return fail(err, "blend state");
		// Dummies for unbound slots.
		const uint32_t zero = 0;
		Tex du, df;
		du.t = nullptr;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = td.Height = 1;
		td.MipLevels = td.ArraySize = 1;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA sd = {&zero, 4, 0};
		ComPtr<ID3D11Texture2D> t1, t2;
		td.Format = DXGI_FORMAT_R32_UINT;
		if (FAILED(dev_->CreateTexture2D(&td, &sd, &t1)) || FAILED(dev_->CreateShaderResourceView(t1.Get(), nullptr, &dummy_u_)))
			return fail(err, "dummy texture");
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		if (FAILED(dev_->CreateTexture2D(&td, &sd, &t2)) || FAILED(dev_->CreateShaderResourceView(t2.Get(), nullptr, &dummy_f_)))
			return fail(err, "dummy texture");
		return arena_grow(size_t(32) << 20);
	}
	static bool fail(std::string* err, const char* what) {
		if (err) *err = std::string("rt_render d3d11: ") + what;
		return false;
	}
	bool make_swapchain(std::string* err) {
		ComPtr<IDXGIDevice> dd;
		ComPtr<IDXGIAdapter> ad;
		ComPtr<IDXGIFactory2> f;
		if (FAILED(dev_.As(&dd)) || FAILED(dd->GetAdapter(&ad)) || FAILED(ad->GetParent(IID_PPV_ARGS(&f)))) return fail(err, "DXGI factory");
		ComPtr<IDXGIFactory5> f5;
		BOOL tear = FALSE;
		if (SUCCEEDED(f.As(&f5)) && SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof tear)))
			tearing_ = tear != FALSE;
		swap_flags_ = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
		RECT rc = {};
		GetClientRect(hwnd_, &rc);
		DXGI_SWAP_CHAIN_DESC1 sd = {};
		sd.Width = UINT(std::max<LONG>(1, rc.right - rc.left));
		sd.Height = UINT(std::max<LONG>(1, rc.bottom - rc.top));
		sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		sd.SampleDesc.Count = 1;
		sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		sd.BufferCount = 2;
		sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		sd.Flags = swap_flags_;
		if (FAILED(f->CreateSwapChainForHwnd(dev_.Get(), hwnd_, &sd, nullptr, nullptr, &swap_))) return fail(err, "swap chain");
		f->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);
		sw_ = sd.Width;
		sh_ = sd.Height;
		return true;
	}

	// The blend state of a draw's pass (backend_d3d11_hlsl.h pixel(): the shader gives Cs's share
	// and C / 128 as the second source's alpha).
	// `prim`: the first of AFAIL's ordered passes: the factor in the first source's alpha (no second
	// source with two targets), the colour's alpha not written, the order buffer written as is.
	// `mixed` (R7b, the copy-blended draws): Cs's share plus Cd times the second source's alpha, which
	// the shader makes 1 - C / 128 or, where it blends from the target copy itself, 0.
	ID3D11BlendState* blend_state(const DrawU& u, uint8_t mask, bool prim = false, bool over = false, bool mixed = false) {
		const bool abe = (u.flags & DrawU::kAbe) != 0;
		if (prim) mask &= 7u;
		const uint32_t key = (abe ? 1u : 0u) | (abe ? (u.ba & 3u) << 1 | (u.bb & 3u) << 3 | (u.bd & 3u) << 5 : 0u) | uint32_t(mask) << 8 |
		                     (prim ? 1u << 16 : 0u) | (over ? 1u << 17 : 0u) | (mixed ? 1u << 18 : 0u);
		auto it = blends_.find(key);
		if (it != blends_.end()) return it->second.Get();
		D3D11_BLEND_DESC bd = {};
		D3D11_RENDER_TARGET_BLEND_DESC& r = bd.RenderTarget[0];
		r.RenderTargetWriteMask = mask;
		if (abe) {
			const bool sA = u.ba == 0, sB = u.bb == 0, sD = u.bd == 0;
			const bool dA = u.ba == 1, dB = u.bb == 1, dD = u.bd == 1;
			r.BlendEnable = TRUE;
			r.SrcBlend = D3D11_BLEND_ONE;
			const D3D11_BLEND f = prim ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC1_ALPHA;
			const D3D11_BLEND nf = prim ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC1_ALPHA;
			if (dA == dB) r.DestBlend = dD ? D3D11_BLEND_ONE : D3D11_BLEND_ZERO;
			else if (dA) r.DestBlend = dD ? D3D11_BLEND_ONE : f;  // (1 + C: taken as 1)
			else r.DestBlend = dD ? nf : f;
			if (!sA && sB && !sD) r.BlendOp = D3D11_BLEND_OP_REV_SUBTRACT;  // Cd's share minus C Cs
			else if (dB && !dA && !dD) r.BlendOp = D3D11_BLEND_OP_SUBTRACT;  // Cs's share minus C Cd
			else r.BlendOp = D3D11_BLEND_OP_ADD;
			if (sA == sB && !sD && dA && !dB && !prim) {
				// Cd C (+ Cd), C up to 255/128 (the shader: min(C, 1) as the colour, the rest as the
				// second source's alpha).
				r.SrcBlend = D3D11_BLEND_DEST_COLOR;
				r.DestBlend = dD ? D3D11_BLEND_ONE : D3D11_BLEND_SRC1_ALPHA;
				r.BlendOp = D3D11_BLEND_OP_ADD;
			}
			if (over) {
				r.DestBlend = f;
				r.BlendOp = D3D11_BLEND_OP_SUBTRACT;
			}
			if (mixed) {
				r.SrcBlend = D3D11_BLEND_ONE;
				r.DestBlend = D3D11_BLEND_SRC1_ALPHA;
				r.BlendOp = D3D11_BLEND_OP_ADD;
			}
			r.SrcBlendAlpha = D3D11_BLEND_ONE;
			r.DestBlendAlpha = D3D11_BLEND_ZERO;
			r.BlendOpAlpha = D3D11_BLEND_OP_ADD;
		}
		if (prim) {
			bd.IndependentBlendEnable = TRUE;
			bd.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		}
		ComPtr<ID3D11BlendState> bs;
		dev_->CreateBlendState(&bd, &bs);
		blends_[key] = bs;
		return bs.Get();
	}
	ID3D11DepthStencilState* depth_state(bool test, uint32_t ztst, bool write) {
		const uint32_t key = (test ? 1u : 0u) | (ztst & 3u) << 1 | (write ? 8u : 0u);
		auto it = depths_.find(key);
		if (it != depths_.end()) return it->second.Get();
		D3D11_DEPTH_STENCIL_DESC dd = {};
		dd.DepthEnable = test || write ? TRUE : FALSE;
		dd.DepthWriteMask = write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
		dd.DepthFunc = !test ? D3D11_COMPARISON_ALWAYS
		               : ztst == 2 ? D3D11_COMPARISON_GREATER_EQUAL
		               : ztst == 3 ? D3D11_COMPARISON_GREATER
		                           : D3D11_COMPARISON_ALWAYS;
		ComPtr<ID3D11DepthStencilState> ds;
		dev_->CreateDepthStencilState(&dd, &ds);
		depths_[key] = ds;
		return ds.Get();
	}

	// Every binding a draw needs that is not per draw (after the targets change or a utility pass).
	// (recorded: the calls are made by exec_common and the views' records at the chunk's flush)
	void bind_common() {
		rec(RCmd::kCommon).p0 = arena_srv_.Get();
		ID3D11ShaderResourceView* f[3];
		for (int i = 0; i < 3; ++i) {
			Tex* t = font_[i] ? get(font_[i]) : nullptr;
			f[i] = t ? t->srv.Get() : dummy_f_.Get();
		}
		rec_srv(true, 9, 3, f);
		ID3D11ShaderResourceView* z = dummy_u_.Get();
		rec_srv(true, 0, 1, &z);
		ID3D11ShaderResourceView* r[kMaxReps];
		for (int i = 0; i < kMaxReps; ++i) r[i] = dummy_f_.Get();
		rec_srv(true, 1, kMaxReps, r);
		ID3D11ShaderResourceView* g = dummy_f_.Get();
		rec_srv(true, 12, 1, &g);
		cb_rebind();  // (the slots' constants as last put)
		const bool cb_ok = bound_.valid_cb, pal_ok = bound_.valid_pal, db_ok = bound_.valid_db;
		const DrawCB cb = bound_.cb;
		uint32_t pal[256], db[8];
		std::memcpy(pal, bound_.pal, sizeof pal);
		std::memcpy(db, bound_.db, sizeof db);
		bound_ = Bound();
		bound_.valid = true;
		// (the constant buffers keep their contents)
		bound_.valid_cb = cb_ok;
		bound_.cb = cb;
		bound_.valid_pal = pal_ok;
		std::memcpy(bound_.pal, pal, sizeof pal);
		bound_.valid_db = db_ok;
		std::memcpy(bound_.db, db, sizeof db);
	}
	void exec_common(ID3D11ShaderResourceView* a) {
		ctx_->RSSetState(rs_.Get());
		ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx_->IASetInputLayout(nullptr);
		ID3D11SamplerState* s[10];
		for (int i = 0; i < 10; ++i) s[i] = smp_[i].Get();
		ctx_->PSSetSamplers(0, 10, s);
		if (!ring_) {
			ID3D11Buffer* cbs[4] = {cb_draw_.Get(), cb_pal_.Get(), cb_skin_.Get(), cb_db_.Get()};
			ctx_->PSSetConstantBuffers(0, 4, cbs);
			ctx_->VSSetConstantBuffers(0, 4, cbs);
		}
		ctx_->VSSetShaderResources(0, 1, &a);
		ctx_->PSSetShaderResources(13, 1, &a);
	}
	void unbind_targets() {
		if (!cur_rtv_ && !cur_dsv_) return;
		ctx_->OMSetRenderTargets(0, nullptr, nullptr);
		cur_rtv_ = nullptr;
		cur_dsv_ = nullptr;
		bound_.valid = false;
	}
	void write_cb(ID3D11Buffer* b, const void* p, size_t n) {
		const uint64_t t0 = prof_ ? pnow() : 0;
		if (prof_) ++pr_maps_;
		D3D11_MAPPED_SUBRESOURCE m;
		if (FAILED(ctx_->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
		std::memcpy(m.pData, p, n);
		ctx_->Unmap(b, 0);
		if (prof_) pr_cb_ += pnow() - t0;
	}
	// RT_RENDER_PASSLOG: the draws' time split (nanoseconds; QueryPerformanceCounter)
	static uint64_t pnow() {
		static const double k = [] {
			LARGE_INTEGER f;
			QueryPerformanceFrequency(&f);
			return 1e9 / double(f.QuadPart);
		}();
		LARGE_INTEGER c;
		QueryPerformanceCounter(&c);
		return uint64_t(double(c.QuadPart) * k);
	}

	// ---- the arena: a dynamic raw buffer for vertices, triangle records and bones ----
	bool arena_grow(size_t bytes) {
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = UINT(bytes);
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		ComPtr<ID3D11Buffer> b;
		ComPtr<ID3D11ShaderResourceView> sv;
		D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
		sd.Format = DXGI_FORMAT_R32_TYPELESS;
		sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		sd.BufferEx.NumElements = UINT(bytes / 4);
		sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
		if (FAILED(dev_->CreateBuffer(&bd, nullptr, &b)) || FAILED(dev_->CreateShaderResourceView(b.Get(), &sd, &sv))) return false;
		arena_ = b;
		arena_srv_ = sv;
		arena_size_ = bytes;
		arena_off_ = bytes;  // (the next map discards)
		bound_.valid = false;
		return true;
	}
	// Maps room for `a` bytes (48-byte aligned: GpuVertex and FastVtx elements) and `b` more
	// (16-byte aligned, offset in *b_off); arena_v_ is the first part's offset.
	uint8_t* arena_map(size_t a, size_t b, size_t* b_off) {
		if (prof_) {
			pr_a0_ = pnow();
			++pr_maps_;
		}
		const size_t need = a + b + 64;
		if (need > arena_size_) {
			flush_draws();  // (the recorded draws use the arena being replaced)
			if (!arena_grow(std::max(need * 2, arena_size_ * 2))) return nullptr;
		}
		size_t off = (arena_off_ + 47) / 48 * 48;
		// One map a chunk (the recorder): NO_OVERWRITE after what earlier chunks wrote, DISCARD when
		// the arena is full (the chunk is flushed first) or the driver cannot map a buffer with a view
		// NO_OVERWRITE (each chunk's first map then discards).
		bool discard = false;
		if (off + need > arena_size_) {
			flush_draws();
			discard = true;
		} else if (!no_overwrite_srv_ && !arena_ptr_) {
			discard = true;
		}
		if (discard) {
			off = 0;
			++arena_discards_;
		}
		if (!arena_ptr_) {
			D3D11_MAPPED_SUBRESOURCE m;
			if (FAILED(ctx_->Map(arena_.Get(), 0, discard ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m))) return nullptr;
			arena_ptr_ = static_cast<uint8_t*>(m.pData);
		}
		arena_v_ = off;
		size_t end = off + a;
		if (b_off) {
			end = (end + 15) & ~size_t(15);
			*b_off = end;
			end += b;
		}
		arena_off_ = end;
		return arena_ptr_ + off;
	}
	void arena_unmap() {  // (the chunk's map stays until flush_draws)
		if (prof_) pr_arena_ += pnow() - pr_a0_;
	}

	// A skinned draw's buffers: the list's static arrays (once per list), the batch's bones in the
	// arena (once per batch and frame), the stage's constants.
	bool skin_buffers(const SkinDraw& k, const Tex& ct, const DrawU& du, uint32_t* bones) {
		auto it = models_.find(k.model);
		if (it == models_.end() || it->second.key != k.model_key || it->second.vbytes != k.verts_bytes || it->second.tbytes != k.tris_bytes) {
			Model m;
			m.key = k.model_key;
			m.vbytes = k.verts_bytes;
			m.tbytes = k.tris_bytes;
			auto buf = [&](const void* p, size_t n, UINT stride, ComPtr<ID3D11ShaderResourceView>* sv) {
				n = std::max<size_t>(n, stride);
				std::vector<uint8_t> tmp;
				if (!p || n == stride) {
					tmp.assign(n, 0);
					if (p) std::memcpy(tmp.data(), p, std::min<size_t>(n, stride));
					p = tmp.data();
				}
				D3D11_BUFFER_DESC bd = {};
				bd.ByteWidth = UINT(n / stride * stride);
				bd.Usage = D3D11_USAGE_IMMUTABLE;
				bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				bd.StructureByteStride = stride;
				D3D11_SUBRESOURCE_DATA sd = {p, 0, 0};
				ComPtr<ID3D11Buffer> b;
				return SUCCEEDED(dev_->CreateBuffer(&bd, &sd, &b)) && SUCCEEDED(dev_->CreateShaderResourceView(b.Get(), nullptr, sv->GetAddressOf()));
			};
			if (!buf(k.verts, k.verts_bytes, 160, &m.verts) || !buf(k.tris, k.tris_bytes, 16, &m.tris) ||
			    !buf(k.strips, k.strips_bytes, 16, &m.strips))
				return false;
			if (models_.size() > 64) {
				flush_draws();  // (recorded draws may use a list's views)
				for (auto o = models_.begin(); o != models_.end();) {
					if (frames_ - o->second.used > 600) o = models_.erase(o);
					else ++o;
				}
			}
			it = models_.insert_or_assign(k.model, m).first;
		}
		it->second.used = frames_;
		if (k.batch != bones_batch_ || bones_frame_ != frames_ || bones_gen_ != arena_gen()) {
			const size_t n = std::max<size_t>(k.bone_floats * sizeof(float), 16);
			uint8_t* p = arena_map(n, 0, nullptr);
			if (!p) return false;
			std::memcpy(p, k.bones, k.bone_floats * sizeof(float));
			arena_unmap();
			bones_off_ = uint32_t(arena_v_);
			bones_batch_ = k.batch;
			bones_frame_ = frames_;
			bones_gen_ = arena_gen();
		}
		*bones = bones_off_;
		ID3D11ShaderResourceView* sv[3] = {it->second.verts.Get(), it->second.tris.Get(), it->second.strips.Get()};
		rec_srv(false, 1, 3, sv);
		struct {
			float sx, sy, w, h;
			int32_t ofx, ofy, yoff16;
			uint32_t first_tri, quantize, adc, iip, rep;
			float pass[56];
		} su = {du.scale_x, du.scale_y, float(ct.w), float(ct.h), k.ofx, k.ofy, k.yoff16, k.first_tri, k.quantize, k.adc, k.iip, du.rep, {}};
		std::memcpy(su.pass, k.pass, sizeof su.pass);
		static_assert(sizeof su == 272, "SkinCB layout");
		cb_put(2, &su, sizeof su);
		return true;
	}
	// The arena's discards so far (a bone upload before the last discard is gone).
	uint64_t arena_gen() const { return arena_discards_; }

	// ---- clears ----
	// A draw that writes one value to every pixel of its colour target (and Z where it writes Z):
	// above 1x as Metal's defer_clear, made a ClearRenderTargetView (and ClearDepthStencilView).
	bool try_clear(const DrawCall& d, const Tex& ct, const Tex* zt) {
		static const bool off = std::getenv("RT_RENDER_NO_CLEAR") != nullptr;
		const DrawU& u = d.u;
		if (off || !d.fv || d.skin || d.nv < 3) return false;
		if ((u.flags & (DrawU::kTme | DrawU::kAbe | DrawU::kFge)) != 0 || u.fbmsk != 0) return false;
		if ((u.flags & DrawU::kAte) != 0 && u.atst != 1) return false;
		const bool zte = (u.flags & DrawU::kZte) != 0;
		if (zte && u.ztst != 1) return false;
		if (d.scissor.x != 0 || d.scissor.y != 0 || d.scissor.w != int(ct.w) || d.scissor.h != int(ct.h)) return false;
		const FastVtx& f0 = d.fv[0];
		double area = 0;
		for (uint32_t i = 0; i < d.nv; ++i) {
			if (d.fv[i].rgba != f0.rgba || d.fv[i].z != f0.z) return false;
			if (i % 3 == 2) {
				const FastVtx &a = d.fv[i - 2], &b = d.fv[i - 1], &c = d.fv[i];
				// (triangles inside the target: the area of the pair that covers it)
				const double ax = std::clamp(double(a.x), 0.0, double(ct.w)), ay = std::clamp(double(a.y), 0.0, double(ct.h));
				const double bx = std::clamp(double(b.x), 0.0, double(ct.w)), by = std::clamp(double(b.y), 0.0, double(ct.h));
				const double cx = std::clamp(double(c.x), 0.0, double(ct.w)), cy = std::clamp(double(c.y), 0.0, double(ct.h));
				area += std::fabs((bx - ax) * (cy - ay) - (by - ay) * (cx - ax)) * 0.5;
			}
		}
		if (std::fabs(area - double(ct.w) * double(ct.h)) > 0.5) return false;
		uint32_t c = f0.rgba;
		if ((u.flags & DrawU::kFba) != 0) c |= 0x80000000u;
		if (u.fpsm == 2) {
			const uint32_t r = (c >> 3) & 31u, g = (c >> 11) & 31u, b = (c >> 19) & 31u, a = c >> 31;
			auto x5 = [](uint32_t v) { return (v << 3) | (v >> 2); };
			c = x5(r) | x5(g) << 8 | x5(b) << 16 | (a ? 0x80000000u : 0u);
		}
		const float col[4] = {float(c & 255u) / 255.0f, float((c >> 8) & 255u) / 255.0f, float((c >> 16) & 255u) / 255.0f,
		                      float(c >> 24) / 255.0f};
		{
			RCmd& rc = rec(RCmd::kClearRt);
			rc.p0 = ct.rtv.Get();
			std::memcpy(rc.f, col, sizeof col);
		}
		if (zt && zte && (u.flags & DrawU::kZmsk) == 0) {
			const float zf = f0.z;
			const uint32_t z = std::min(zf <= 0.0f ? 0u : zf >= 4294967040.0f ? 0xffffffffu : uint32_t(zf + 1e-3f), u.zmax);
			RCmd& rc = rec(RCmd::kClearDs);
			rc.p0 = zt->dsv.Get();
			rc.f[0] = float(double(z) / 4294967296.0);
		}
		++clears_;
		return true;
	}

	// ---- utility passes ----
	void util_state(float w, float h, Rect scissor) {
		D3D11_VIEWPORT vp = {0, 0, w, h, 0, 1};
		ctx_->RSSetViewports(1, &vp);
		const D3D11_RECT sr = {scissor.x, scissor.y, scissor.x + scissor.w, scissor.y + scissor.h};
		ctx_->RSSetState(rs_.Get());
		ctx_->RSSetScissorRects(1, &sr);
		ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		ctx_->IASetInputLayout(nullptr);
	}
	void set_bu(float kx, float ky, float ox, float oy) {
		const float bu[4] = {kx, ky, ox, oy};
		write_cb(cb_bu_.Get(), bu, sizeof bu);
		ID3D11Buffer* b = cb_bu_.Get();
		ctx_->PSSetConstantBuffers(1, 1, &b);
	}
	// After a utility pass: the draw state is bound again on the next draw.
	void end_util() {
		ID3D11ShaderResourceView* none[3] = {nullptr, nullptr, nullptr};
		ctx_->PSSetShaderResources(0, 3, none);
		ctx_->OMSetRenderTargets(0, nullptr, nullptr);
		cur_rtv_ = nullptr;
		cur_dsv_ = nullptr;
		bound_.valid = false;
	}
	// A rectangle of a depth texture written from integers (`from_uint`) or another depth texture.
	void depth_blit(Tex& d, Rect r, ID3D11ShaderResourceView* from_uint, ID3D11ShaderResourceView* from_depth, float kx, float ky,
	                float ox, float oy) {
		unbind_targets();
		ctx_->OMSetRenderTargets(0, nullptr, d.dsv.Get());
		util_state(float(d.w), float(d.h), r);
		ctx_->OMSetDepthStencilState(ds_write_.Get(), 0);
		ctx_->OMSetBlendState(bs_copy_.Get(), nullptr, 0xffffffff);
		set_bu(kx, ky, ox, oy);
		ID3D11ShaderResourceView* sv[2] = {from_uint ? from_uint : dummy_u_.Get(), from_depth};
		ctx_->PSSetShaderResources(1, from_depth ? 2 : 1, sv);
		ctx_->VSSetShader(vs_full_.Get(), nullptr, 0);
		ctx_->PSSetShader(from_uint ? ps_zuint_.Get() : ps_zdepth_.Get(), nullptr, 0);
		ctx_->Draw(4, 0);
		end_util();
	}
	// The picture of `p` from `s` into the bound target of vw x vh pixels: the 4:3 rectangle as
	// large as it allows, centred (fit43), or the whole target.
	void encode_picture(Tex& s, const PresentDesc& p, float vw, float vh, bool fit43) {
		if (p.rect.w <= 0 || p.rect.h <= 0 || !s.srv) return;
		float w = vw, h = vh;
		if (fit43) {
			h = vw * 3.0f / 4.0f;
			if (h > vh) {
				h = vh;
				w = vh * 4.0f / 3.0f;
			}
		}
		struct {
			float sx, sy, sw, sh, dx, dy, dw, dh, vw, vh;
			uint32_t ld, packed;
		} pu = {float(p.rect.x), float(p.rect.y), float(p.rect.w), float(p.rect.h),
		        (vw - w) * 0.5f, (vh - h) * 0.5f, w, h, vw, vh, p.line_double ? 1u : 0u, p.packed32 ? 1u : 0u};
		write_cb(cb_pu_.Get(), &pu, sizeof pu);
		util_state(vw, vh, Rect{0, 0, int(vw), int(vh)});
		ctx_->RSSetState(rs_noscissor_.Get());
		ctx_->OMSetDepthStencilState(ds_off_.Get(), 0);
		ctx_->OMSetBlendState(bs_copy_.Get(), nullptr, 0xffffffff);
		ID3D11Buffer* b = cb_pu_.Get();
		ctx_->VSSetConstantBuffers(0, 1, &b);
		ctx_->PSSetConstantBuffers(0, 1, &b);
		ID3D11ShaderResourceView* sv = s.srv.Get();
		ctx_->PSSetShaderResources(0, 1, &sv);
		ctx_->VSSetShader(vs_present_.Get(), nullptr, 0);
		ctx_->PSSetShader(ps_present_.Get(), nullptr, 0);
		ctx_->Draw(4, 0);
	}
	// O3 phase B: the overlay's triangles over the bound target (vw x vh pixels).
	bool make_ui() {
		std::string err;
		const std::vector<std::pair<std::string, std::string>> none;
		ComPtr<ID3DBlob> vb = sc_.compile(d3d11::kHlslUi, "vs_ui", "vs_5_0", none, &err);
		ComPtr<ID3DBlob> pb = sc_.compile(d3d11::kHlslUi, "ps_ui", "ps_5_0", none, &err);
		const D3D11_INPUT_ELEMENT_DESC il[] = {
		    {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
		    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
		    {"TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
		    {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
		    {"COLOR", 1, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 36, D3D11_INPUT_PER_VERTEX_DATA, 0},
		    {"BLENDINDICES", 0, DXGI_FORMAT_R32_UINT, 0, 40, D3D11_INPUT_PER_VERTEX_DATA, 0},
		};
		if (!vb || !pb || FAILED(dev_->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs_ui_)) ||
		    FAILED(dev_->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps_ui_)) ||
		    FAILED(dev_->CreateInputLayout(il, 6, vb->GetBufferPointer(), vb->GetBufferSize(), &il_ui_))) {
			std::fprintf(stderr, "rt_render: the overlay's shaders: %s\n", err.c_str());
			return false;
		}
		D3D11_BLEND_DESC bd = {};
		auto& rt = bd.RenderTarget[0];
		rt.BlendEnable = TRUE;
		rt.SrcBlend = rt.SrcBlendAlpha = D3D11_BLEND_ONE;
		rt.DestBlend = rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
		rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
		rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		D3D11_SAMPLER_DESC sd = {};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		D3D11_BUFFER_DESC cd = {};
		cd.ByteWidth = 16;
		cd.Usage = D3D11_USAGE_DYNAMIC;
		cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		return SUCCEEDED(dev_->CreateBlendState(&bd, &bs_ui_)) && SUCCEEDED(dev_->CreateSamplerState(&sd, &smp_ui_)) &&
		       SUCCEEDED(dev_->CreateBuffer(&cd, nullptr, &cb_ui_));
	}
	void encode_ui(const PresentDesc& p, float vw, float vh) {
		if (!p.ui || p.ui->empty()) return;
		if (!ui_tried_) {
			ui_tried_ = true;
			ui_ok_ = make_ui();
		}
		if (!ui_ok_) return;
		const size_t bytes = p.ui->size() * sizeof(UiVertex);
		if (bytes > vb_ui_size_) {
			vb_ui_.Reset();
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = UINT(std::max<size_t>(bytes, size_t(256) << 10));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			if (FAILED(dev_->CreateBuffer(&bd, nullptr, &vb_ui_))) {
				vb_ui_size_ = 0;
				return;
			}
			vb_ui_size_ = bd.ByteWidth;
		}
		D3D11_MAPPED_SUBRESOURCE m;
		if (FAILED(ctx_->Map(vb_ui_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
		std::memcpy(m.pData, p.ui->data(), bytes);
		ctx_->Unmap(vb_ui_.Get(), 0);
		const float uu[4] = {vw, vh, 0, 0};
		write_cb(cb_ui_.Get(), uu, sizeof uu);
		D3D11_VIEWPORT vp = {0, 0, vw, vh, 0, 1};
		ctx_->RSSetViewports(1, &vp);
		ctx_->RSSetState(rs_noscissor_.Get());
		ctx_->OMSetDepthStencilState(ds_off_.Get(), 0);
		ctx_->OMSetBlendState(bs_ui_.Get(), nullptr, 0xffffffff);
		ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx_->IASetInputLayout(il_ui_.Get());
		const UINT stride = sizeof(UiVertex), off = 0;
		ID3D11Buffer* vbuf = vb_ui_.Get();
		ctx_->IASetVertexBuffers(0, 1, &vbuf, &stride, &off);
		ID3D11Buffer* cbuf = cb_ui_.Get();
		ctx_->VSSetConstantBuffers(0, 1, &cbuf);
		ctx_->PSSetConstantBuffers(0, 1, &cbuf);
		Tex* at = p.ui_atlas ? get(p.ui_atlas) : nullptr;
		ID3D11ShaderResourceView* sv = at && at->srv ? at->srv.Get() : dummy_f_.Get();
		ctx_->PSSetShaderResources(0, 1, &sv);
		ID3D11SamplerState* ss = smp_ui_.Get();
		ctx_->PSSetSamplers(0, 1, &ss);
		ctx_->VSSetShader(vs_ui_.Get(), nullptr, 0);
		ctx_->PSSetShader(ps_ui_.Get(), nullptr, 0);
		ctx_->Draw(UINT(p.ui->size()), 0);
		// The draws' own state is bound again on their next draw (samplers, layout, buffers).
		ID3D11Buffer* nb = nullptr;
		const UINT z = 0;
		ctx_->IASetVertexBuffers(0, 1, &nb, &z, &z);
		ctx_->IASetInputLayout(nullptr);
		bound_.valid = false;
	}
	static double steady_now() {
		return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}
	static double qpc_to_steady(int64_t q) {
		static const double freq = [] {
			LARGE_INTEGER f;
			QueryPerformanceFrequency(&f);
			return double(f.QuadPart);
		}();
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		return steady_now() - double(now.QuadPart - q) / freq;
	}
	// PI4: the presents' display times from the swap chain's frame statistics (flip model: the
	// present count of the latest frame on the display and the refresh that showed it). A present
	// whose count the statistics name is shown at that refresh; presents between two statistics
	// are placed on the refreshes between them when each took the same whole number of refreshes,
	// else unknown (another frame may have replaced one); presents before the first statistics
	// were never seen. Called after each present (the presenter's thread, as Present itself).
	void poll_presented() {
		if (!present_step_ || shown_q_.empty()) return;
		DXGI_FRAME_STATISTICS fs = {};
		const HRESULT hr = swap_->GetFrameStatistics(&fs);
		if (FAILED(hr) || fs.PresentCount == 0) {
			if (!stat_warned_ && ++stat_fails_ == 600) {  // (a disconnected session has no display: no statistics)
				stat_warned_ = true;
				std::fprintf(stderr, "rt_render d3d11: no frame statistics (0x%08lx): presented times unknown\n", (unsigned long)hr);
			}
			while (shown_q_.size() > 64) {  // (an occluded window: no statistics)
				present_step_(shown_q_.front().frame, kPresentNeverShown, 0);
				shown_q_.pop_front();
				++ps_unknown_;
			}
			return;
		}
		const double t = qpc_to_steady(int64_t(fs.SyncQPCTime.QuadPart));
		while (!shown_q_.empty() && int32_t(shown_q_.front().count - fs.PresentCount) <= 0) {
			const ShownRec r = shown_q_.front();
			shown_q_.pop_front();
			if (r.count == fs.PresentCount) {
				present_step_(r.frame, kPresentShown, t);
				++ps_shown_;
			} else if (stat_seen_ && int32_t(r.count - stat_count_) > 0) {
				const uint32_t dc = fs.PresentCount - stat_count_, dr = fs.SyncRefreshCount - stat_refresh_;
				if (dc > 0 && dr >= dc && dr % dc == 0) {
					present_step_(r.frame, kPresentShown, stat_t_ + double(r.count - stat_count_) * (t - stat_t_) / double(dc));
					++ps_interp_;
				} else {
					present_step_(r.frame, kPresentNeverShown, 0);
					++ps_unknown_;
				}
			} else {
				present_step_(r.frame, kPresentNeverShown, 0);
				++ps_never_;
			}
		}
		if (!stat_seen_ || fs.PresentCount != stat_count_) {
			stat_seen_ = true;
			stat_count_ = fs.PresentCount;
			stat_refresh_ = fs.SyncRefreshCount;
			stat_t_ = t;
		}
	}
	// The frame's GPU time: a disjoint query around two timestamps, the first at the frame's first
	// command, the second after its picture, just before Present. Read back a few frames later without waiting
	// (GETDATA_DONOTFLUSH); when every slot is still in flight the frame goes untimed. Between two
	// timed frames in a row, the GPU's time from the end of one to the start of the next is its
	// idle time (gpu_idle_ns): about 0 when the next frame's commands were already waiting (the GPU
	// is the limit), a large share of the frame when it waits for them (the CPU side is).
	struct GpuSlot {
		ComPtr<ID3D11Query> dis, t0, t1;
		uint64_t frame = 0;
	};
	static constexpr size_t kGpuSlots = 8;
	void gpu_frame_begin() {
		if (gpu_open_ >= 0 || !dev_ || gpu_off_) return;
		if (gpu_slots_.empty()) {
			gpu_slots_.resize(kGpuSlots);
			for (GpuSlot& s : gpu_slots_) {
				const D3D11_QUERY_DESC qd = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, qt = {D3D11_QUERY_TIMESTAMP, 0};
				if (FAILED(dev_->CreateQuery(&qd, &s.dis)) || FAILED(dev_->CreateQuery(&qt, &s.t0)) || FAILED(dev_->CreateQuery(&qt, &s.t1))) {
					gpu_off_ = true;  // (no timestamps on this device)
					gpu_slots_.clear();
					return;
				}
			}
		}
		if (gpu_inflight_.size() >= kGpuSlots) return;
		size_t slot = 0;
		while (std::find(gpu_inflight_.begin(), gpu_inflight_.end(), slot) != gpu_inflight_.end()) ++slot;
		GpuSlot& s = gpu_slots_[slot];
		ctx_->Begin(s.dis.Get());
		ctx_->End(s.t0.Get());
		s.frame = gpu_seq_;
		gpu_open_ = int(slot);
	}
	void gpu_frame_end() {
		++gpu_seq_;  // (frames timed or not: two slots in a row are consecutive frames)
		if (gpu_open_ >= 0) {
			GpuSlot& s = gpu_slots_[size_t(gpu_open_)];
			ctx_->End(s.t1.Get());
			ctx_->End(s.dis.Get());
			gpu_inflight_.push_back(size_t(gpu_open_));
			gpu_open_ = -1;
		}
		while (!gpu_inflight_.empty()) {
			GpuSlot& s = gpu_slots_[gpu_inflight_.front()];
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
			if (ctx_->GetData(s.dis.Get(), &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) break;
			UINT64 a = 0, b = 0;
			if (ctx_->GetData(s.t0.Get(), &a, sizeof a, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
			    ctx_->GetData(s.t1.Get(), &b, sizeof b, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && !dj.Disjoint &&
			    dj.Frequency && b >= a) {
				gpu_ns_.fetch_add(uint64_t(double(b - a) * 1e9 / double(dj.Frequency)), std::memory_order_relaxed);
				gpu_frames_.fetch_add(1, std::memory_order_relaxed);
				if (gpu_last_frame_ + 1 == s.frame && a >= gpu_last_t1_ && gpu_last_freq_ == dj.Frequency)
					gpu_idle_ns_.fetch_add(uint64_t(double(a - gpu_last_t1_) * 1e9 / double(dj.Frequency)), std::memory_order_relaxed);
				gpu_last_frame_ = s.frame;
				gpu_last_t1_ = b;
				gpu_last_freq_ = dj.Frequency;
			}
			gpu_inflight_.pop_front();
		}
	}
	void poll_gpu_done() {
		while (!pending_.empty()) {
			BOOL done = FALSE;
			if (ctx_->GetData(pending_.front().second.Get(), &done, sizeof done, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) break;
			const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
			if (gpu_done_) gpu_done_(pending_.front().first, now);
			pending_.pop_front();
		}
	}

	ComPtr<ID3D11Device> dev_;
	ComPtr<ID3D11DeviceContext> ctx_;
	ComPtr<ID3D11InfoQueue> info_;
	std::string adapter_;
	bool no_overwrite_srv_ = false, vsync_ = false, tearing_ = false, warned_size_ = false, exact_ = false;
	HWND hwnd_ = nullptr;
	ComPtr<IDXGISwapChain1> swap_;
	UINT swap_flags_ = 0;
	uint32_t sw_ = 0, sh_ = 0, dw_ = 0, dh_ = 0;
	ShaderCompiler sc_;
	ComPtr<ID3D11VertexShader> vs_[4], vs_present_, vs_full_;
	ComPtr<ID3D11PixelShader> ps_gen_[6], ps_present_, ps_stretch4_, ps_zuint_, ps_zdepth_;
	ComPtr<ID3D11RasterizerState> rs_, rs_noscissor_;
	ComPtr<ID3D11SamplerState> smp_[10];
	ComPtr<ID3D11Buffer> cb_draw_, cb_pal_, cb_skin_, cb_db_, cb_pu_, cb_bu_;
	ComPtr<ID3D11DepthStencilState> ds_off_, ds_write_;
	ComPtr<ID3D11BlendState> bs_copy_;
	// O3 phase B: the overlay (made at its first use).
	ComPtr<ID3D11VertexShader> vs_ui_;
	ComPtr<ID3D11PixelShader> ps_ui_;
	ComPtr<ID3D11InputLayout> il_ui_;
	ComPtr<ID3D11BlendState> bs_ui_;
	ComPtr<ID3D11SamplerState> smp_ui_;
	ComPtr<ID3D11Buffer> cb_ui_, vb_ui_;
	size_t vb_ui_size_ = 0;
	bool ui_tried_ = false, ui_ok_ = false;
	ComPtr<ID3D11ShaderResourceView> dummy_u_, dummy_f_;
	std::unordered_map<uint32_t, ComPtr<ID3D11BlendState>> blends_;
	std::unordered_map<uint32_t, ComPtr<ID3D11DepthStencilState>> depths_;
	// Variants: compiled on the workers.
	std::mutex q_m_;
	std::condition_variable q_cv_;
	std::deque<uint64_t> queue_;
	std::unordered_map<uint64_t, ComPtr<ID3D11PixelShader>> variants_;
	std::vector<std::thread> workers_;
	bool stop_ = false, relaxed_ = false;
	uint64_t last_key_ = ~uint64_t(0);
	ID3D11PixelShader* last_ps_ = nullptr;
	std::unordered_map<uint64_t, ID3D11PixelShader*> ready_;  // (the drawing thread's; variants_ keeps them alive)
	// The arena.
	ComPtr<ID3D11Buffer> arena_;
	ComPtr<ID3D11ShaderResourceView> arena_srv_;
	size_t arena_size_ = 0, arena_off_ = 0, arena_v_ = 0;
	uint64_t arena_discards_ = 0;
	// Skinned lists.
	struct Model {
		uint64_t key = 0, used = 0;
		size_t vbytes = 0, tbytes = 0;
		ComPtr<ID3D11ShaderResourceView> verts, tris, strips;
	};
	std::map<const void*, Model> models_;
	const void* bones_batch_ = nullptr;
	uint64_t bones_frame_ = ~uint64_t(0), bones_gen_ = 0;
	uint32_t bones_off_ = 0;
	// What the context has bound (draw()).
	struct Bound {
		bool valid = false, valid_cb = false, valid_pal = false, valid_db = false;
		DrawCB cb;
		uint32_t pal[256] = {};
		uint32_t db[8] = {};
		int src = -1, rgba = -1;
		int rep[kMaxReps] = {-1, -1, -1, -1, -1, -1, -1, -1};
		D3D11_RECT sr = {-1, -1, -1, -1};
		ID3D11VertexShader* vs = nullptr;
		ID3D11PixelShader* ps = nullptr;
		ID3D11BlendState* bs = nullptr;
		ID3D11DepthStencilState* ds = nullptr;
	} bound_;
	ID3D11RenderTargetView* cur_rtv_ = nullptr;
	ID3D11DepthStencilView* cur_dsv_ = nullptr;
	std::unordered_map<int, Tex> tex_;  // (element pointers stay valid as it grows)
	int next_ = 0;
	int font_[3] = {};
	std::function<void(uint64_t, double)> gpu_done_;
	std::function<void(uint64_t, int, double)> present_step_;
	struct ShownRec {
		uint64_t frame;
		UINT count;
	};
	std::deque<ShownRec> shown_q_;
	int sync_interval_ = 0;
	bool skip_present_ = false;
	uint64_t skipped_presents_ = 0;
	bool stat_seen_ = false, stat_warned_ = false;
	uint32_t stat_fails_ = 0;
	UINT stat_count_ = 0, stat_refresh_ = 0;
	double stat_t_ = 0;
	uint64_t ps_shown_ = 0, ps_interp_ = 0, ps_never_ = 0, ps_unknown_ = 0;
	std::deque<std::pair<uint64_t, ComPtr<ID3D11Query>>> pending_;
	std::vector<GpuSlot> gpu_slots_;
	std::deque<size_t> gpu_inflight_;
	int gpu_open_ = -1;
	bool gpu_off_ = false;
	uint64_t gpu_seq_ = 0, gpu_last_frame_ = 0, gpu_last_t1_ = 0, gpu_last_freq_ = 0;
	std::atomic<uint64_t> gpu_ns_{0}, gpu_frames_{0}, gpu_idle_ns_{0}, present_ns_{0};
	uint64_t frames_ = 0, passes_ = 0, draws_ = 0, clears_ = 0, ordered_ = 0;
	const bool prof_ = std::getenv("RT_RENDER_PASSLOG") != nullptr;
	uint64_t pr_draw_ = 0, pr_arena_ = 0, pr_cb_ = 0, pr_flush_ = 0, pr_flush_in_draw_ = 0, pr_dcall_ = 0, pr_maps_ = 0, pr_a0_ = 0;
	std::unordered_map<uint64_t, Tex> prims_;  // AFAIL's order buffers by target size
	std::unordered_map<uint64_t, Tex> copies_;  // R7b: the "over" draws' target copies by target size
	uint64_t over_copies_ = 0, order_free_ = 0;
	// Whether no hardware sample is inside two of the triangles [v, v + nv). The
	// rasterizer snaps positions to 1/256 pixel (round to nearest) and its top-left rule is a sample
	// moved by an infinitesimal, so two triangles cover a common sample only when their snapped
	// interiors meet: tested exactly (integers) by separating axes, each triangle's edge normals. A
	// coordinate too near a rounding tie (the vertex shader's NDC round trip moves it by about 0.04
	// of a step), a degenerate triangle's neighbour or more than kMaxTris triangles: false.
	static constexpr uint32_t kMaxTris = 256;
	bool tris_disjoint(const FastVtx* v, uint32_t nv) {
		const uint32_t n = nv / 3;
		if (n <= 1) return true;
		if (n > kMaxTris || nv % 3 != 0) return false;
		int64_t* X = dj_x_;
		int64_t* Y = dj_y_;
		for (uint32_t i = 0; i < nv; ++i) {
			const double fx = double(v[i].x) * 256.0, fy = double(v[i].y) * 256.0;
			if (!(std::fabs(fx) < 1e9 && std::fabs(fy) < 1e9)) return false;
			const double rx = std::nearbyint(fx), ry = std::nearbyint(fy);
			if (std::fabs(fx - rx) > 0.3 || std::fabs(fy - ry) > 0.3) return false;
			X[i] = int64_t(rx);
			Y[i] = int64_t(ry);
		}
		int64_t* bx0 = dj_b_[0];
		int64_t* by0 = dj_b_[1];
		int64_t* bx1 = dj_b_[2];
		int64_t* by1 = dj_b_[3];
		for (uint32_t t = 0; t < n; ++t) {
			const uint32_t a = 3 * t;
			bx0[t] = std::min({X[a], X[a + 1], X[a + 2]});
			bx1[t] = std::max({X[a], X[a + 1], X[a + 2]});
			by0[t] = std::min({Y[a], Y[a + 1], Y[a + 2]});
			by1[t] = std::max({Y[a], Y[a + 1], Y[a + 2]});
		}
		// Separated along the normal of edge k of triangle e: the projections of triangles ta and tb
		// meet at most at a point.
		auto separated = [&](uint32_t e, uint32_t k, uint32_t ta, uint32_t tb) {
			const uint32_t p = 3 * e + k, q = 3 * e + (k + 1) % 3;
			const int64_t nx = Y[q] - Y[p], ny = X[p] - X[q];
			if (nx == 0 && ny == 0) return false;
			int64_t amin = INT64_MAX, amax = INT64_MIN, bmin = INT64_MAX, bmax = INT64_MIN;
			for (uint32_t j = 0; j < 3; ++j) {
				const int64_t pa = nx * X[3 * ta + j] + ny * Y[3 * ta + j], pb = nx * X[3 * tb + j] + ny * Y[3 * tb + j];
				amin = std::min(amin, pa);
				amax = std::max(amax, pa);
				bmin = std::min(bmin, pb);
				bmax = std::max(bmax, pb);
			}
			return amax <= bmin || bmax <= amin;
		};
		auto apart = [&](uint32_t a, uint32_t b) {
			if (bx1[a] <= bx0[b] || bx1[b] <= bx0[a] || by1[a] <= by0[b] || by1[b] <= by0[a]) return true;
			for (uint32_t k = 0; k < 3; ++k)
				if (separated(a, k, a, b) || separated(b, k, a, b)) return true;
			return false;
		};
		for (uint32_t b = 1; b < n; ++b)
			for (uint32_t a = 0; a < b; ++a)
				if (!apart(a, b)) return false;
		return true;
	}
	int64_t dj_x_[kMaxTris * 3], dj_y_[kMaxTris * 3], dj_b_[4][kMaxTris];
	uint32_t seq_ = 0;
};

}  // namespace

// R7b: the context's calls on a render thread of their own (backend_queue.cpp); the GS thread only
// records. RT_RENDER_D3D11_SYNC=1 calls the context on the renderer's thread as R7 did.
std::unique_ptr<Backend> make_d3d11_backend() {
	if (std::getenv("RT_RENDER_D3D11_SYNC")) return std::make_unique<D3D11Backend>();
	return make_queued_backend(std::make_unique<D3D11Backend>());
}

}  // namespace rt::render
