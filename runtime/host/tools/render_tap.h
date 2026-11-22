// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --render native|auto: rt_render as the second consumer of rt_gs_hw's GS-thread ring
// (rt::gs::RingTap). Every GIF packet, privileged write, VBLANK and asset note the GS thread takes
// goes to the Renderer too, on the GS thread and in
// the same order. --render native: rt_render presents every VBLANK and the pin (the optional
// reference GS core of a development build) takes nothing (HwOptions::pin_off); --render auto:
// rt_render presents the VBLANKs whose scene key (0x5f2420's scene id and substate, the movie
// flag; gs_census.h's key) is on the list, the pin the others.
//
// The native producers' input (the fighters' batches of --native-chars, the HUD sprites of
// --native-hud, the stage streams of --native-stage) reaches the tap as it is queued for the pin
// (tap_native, tap_hud, tap_stage on the guest thread) and is drawn by rt_render at its marker
// (the marker handler, on the GS thread): the fighters as skinned runs (Renderer::draw_skinned),
// the HUD sprites through the sprite path (draw_sprites), a stage stream's packets through the
// packet front end (PATH1), as the reference GS core's handler hands them to its GIF parser.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "rt_gs_hw/gs_hw.h"
#include "rt_native/chars_gpu.h"
#include "rt_render/render.h"

namespace rt::boot {

class RenderTap final : public rt::gs::RingTap {
public:
	rt::render::Renderer ren;
	rt::gs::PinGsHw* pin = nullptr;  // set_native_skip in --render auto
	bool auto_mode = false;
	std::set<uint32_t> scenes;  // --render auto: the scene keys rt_render presents

	// Counters (GS thread; read after a sync).
	struct Stats {
		uint64_t batches = 0, char_markers = 0, char_missing = 0, char_cpu = 0, hud_markers = 0, hud_missing = 0,
		         stage_markers = 0, stage_missing = 0, stage_gpu = 0, stage_qwords = 0, other = 0;
		uint64_t stage_waits = 0;  // R7b: streams not finished when the GS thread reached their marker
		double stage_wait_ms = 0;  // ... and the GS thread's time waiting for them
	} st;
	// The same wait for --trace-speed (read on the guest thread while the GS thread runs).
	std::atomic<uint64_t> stage_wait_ns{0};

	RenderTap() {
		hud_.resize(kHudRing);
		ren.set_marker_handler([this](uint64_t v) { marker(v); });
		rt::render::PresentHook h;
		h.frame = [] { return rt::gs::PinGsHw::presenting_frame(); };
		h.gpu_done = [](uint64_t f, double t) { rt::gs::PinGsHw::mark_gpu_done(f, t); };
		// PI4: D3D11's swap chain reports its frames' presents and display times (Metal's drawables
		// are followed by rt_gs_hw's hooks: the backend never calls it there).
		static_assert(rt::render::kPresentHanded == 0 && rt::render::kPresentNeverShown == 4, "PinGsHw::mark_present_step's steps");
		h.present_step = [](uint64_t f, int s, double t) { rt::gs::PinGsHw::mark_present_step(f, s, t); };
		ren.set_present_hook(std::move(h));
	}

	void tap_packets(int index, const rt::gif::Qword* data, size_t qwords) override {
		// RT_RENDER_GIFDECODE=1 (debugging): the packets decoded by an rt_gif GifUnit (SoftGs's
		// decoder) instead of rt_render's packet front end.
		static const bool gifdecode = std::getenv("RT_RENDER_GIFDECODE") != nullptr;
		if (gifdecode) {
			if (!gif_) {
				gif_priv_ = std::make_unique<rt::gif::GsPrivRegs>(nullptr);
				gif_ = std::make_unique<rt::gif::GifUnit>(ren, *gif_priv_);
			}
			const rt::gif::Path p = index == 1 ? rt::gif::Path::P2 : index == 2 ? rt::gif::Path::P3 : rt::gif::Path::P1;
			gif_->push(p, data, qwords);
			gif_->run();
			return;
		}
		ren.packets(index, data, qwords);
	}
	void tap_priv(uint32_t offset, uint64_t value) override { ren.gs_priv_write(offset, value); }
	void tap_vsync(uint32_t field) override { ren.vsync(field); }
	void tap_asset(const rt::gs::AssetNote& n) override {
		rt::render::AssetNote a;
		a.dbp = n.dbp;
		a.dbw = n.dbw;
		a.dpsm = n.dpsm;
		a.dsax = n.dsax;
		a.dsay = n.dsay;
		a.w = n.w;
		a.h = n.h;
		a.file = n.file;
		a.offset = n.offset;
		ren.asset_note(a);
	}
	// O3d: the in-process machine snapshot was loaded: the producers' sequence numbers went back, so
	// the queued draws (of the state left) go (GS thread, after a drain).
	void drop_queues() {
		std::lock_guard<std::mutex> l(m_);
		batches_.clear();
		streams_.clear();
		std::fill(hud_.begin(), hud_.end(), rt::gs::HudSprite{});
		cur_.reset();
	}
	// Guest thread.
	void tap_native(std::shared_ptr<const rt::gs::NativeBatch> b) override {
		std::lock_guard<std::mutex> l(m_);
		batches_.push_back(std::move(b));
	}
	void tap_hud(const rt::gs::HudSprite& s) override {
		std::lock_guard<std::mutex> l(m_);
		hud_[s.seq & (kHudRing - 1)] = s;
	}
	void tap_stage(std::shared_ptr<rt::gs::NativeStream> s) override {
		std::lock_guard<std::mutex> l(m_);
		streams_.push_back(std::move(s));
	}

	// On the GS thread (PinGsHw::call), before the VBLANK of the new key.
	void scene(uint32_t key) {
		ren.set_scene(key);
		if (auto_mode) {
			const bool ours = listed(key);
			ren.set_presenting(ours);
			// The pin's own drawers of the native producers draw nothing while we present.
			if (pin) pin->set_native_skip(ours);
		}
	}
	// A key on the list; 0x10000 on the list stands for every movie (R3: whatever scene plays it).
	bool listed(uint32_t key) const { return scenes.count(key) != 0 || ((key & 0x10000u) && scenes.count(0x10000u)); }

	// "0x0200,0x0300,..." (scene id | substate << 8 | movie << 16); false on a bad list.
	static bool parse_scenes(const std::string& s, std::set<uint32_t>* out) {
		out->clear();
		size_t at = 0;
		while (at < s.size()) {
			const size_t e = s.find(',', at);
			const std::string item = s.substr(at, e == std::string::npos ? std::string::npos : e - at);
			char* end = nullptr;
			const unsigned long v = std::strtoul(item.c_str(), &end, 0);
			if (item.empty() || !end || *end) return false;
			out->insert(uint32_t(v));
			if (e == std::string::npos) break;
			at = e + 1;
		}
		return true;
	}

	void print(std::FILE* f) const {
		std::fprintf(f,
		             "render-tap batches %llu char_markers %llu char_missing %llu char_cpu %llu hud_markers %llu hud_missing %llu "
		             "stage_markers %llu stage_missing %llu stage_gpu %llu stage_qwords %llu other %llu stage_waits %llu stage_wait_ms %.1f\n",
		             (unsigned long long)st.batches, (unsigned long long)st.char_markers, (unsigned long long)st.char_missing,
		             (unsigned long long)st.char_cpu, (unsigned long long)st.hud_markers, (unsigned long long)st.hud_missing,
		             (unsigned long long)st.stage_markers, (unsigned long long)st.stage_missing, (unsigned long long)st.stage_gpu,
		             (unsigned long long)st.stage_qwords, (unsigned long long)st.other, (unsigned long long)st.stage_waits,
		             st.stage_wait_ms);
	}

private:
	static constexpr uint32_t kHudRing = 4096;  // (rt_gs_hw's NativeHud keeps the same)
	static constexpr uint32_t kMaxHudBatch = 256;

	// A marker write of the stream (GS thread, inside tap_packets).
	void marker(uint64_t v) {
		const uint32_t magic = uint32_t(v >> 56);
		if (magic == (rt::gs::kStageMarkerMagic >> 56)) return stage(uint32_t(v));
		if (magic == (rt::gs::kHudMarkerMagic >> 56)) return hud(uint32_t(v), uint32_t(v >> 32) & 0xffffu);
		uint32_t seq = 0, run = 0;
		if (rt::native::marker_parse(v, &seq, &run)) return chars(seq, run);
		++st.other;
	}

	void chars(uint32_t seq, uint32_t run) {
		++st.char_markers;
		if (!cur_ || cur_->seq != seq) {
			cur_.reset();
			std::lock_guard<std::mutex> l(m_);
			while (!batches_.empty()) {
				std::shared_ptr<const rt::gs::NativeBatch> b = std::move(batches_.front());
				batches_.pop_front();
				if (b->seq == seq) {
					cur_ = std::move(b);
					++st.batches;
					break;
				}
			}
		}
		if (!cur_ || !cur_->list || run >= cur_->list->runs.size()) {
			++st.char_missing;
			return;
		}
		if (!cur_->cpu.empty()) {  // RT_NATIVE_CHARS_CPU: the pin's check only
			++st.char_cpu;
			return;
		}
		const rt::native::GpuList& L = *cur_->list;
		const rt::native::GpuRun& R = L.runs[run];
		rt::render::SkinRun r;
		r.model = &L;
		r.model_key = L.key;
		r.verts = L.verts.data();
		r.verts_bytes = L.verts.size() * sizeof(rt::native::GpuVertex);
		r.tris = L.tris.data();
		r.tris_bytes = L.tris.size() * sizeof(rt::native::GpuTri);
		r.strips = L.strips.data();
		r.strips_bytes = L.strips.size() * sizeof(rt::native::GpuStrip);
		r.batch = cur_.get();
		r.bones = cur_->bones.data();
		r.bone_floats = cur_->bones.size();
		r.pass = cur_->pass.data();
		r.first_tri = R.first_tri;
		r.tris_n = R.tris;
		uint32_t adcw = 0;
		if (cur_->pass.size() > 7) std::memcpy(&adcw, &cur_->pass[7], 4);  // GpuPass::q1.w
		r.adc = (adcw & 0x8000u) != 0;
		ren.draw_skinned(r);
	}

	void hud(uint32_t seq, uint32_t count) {
		++st.hud_markers;
		count = count == 0 ? 1 : count > kMaxHudBatch ? kMaxHudBatch : count;
		rt::render::ExtSprite sp[kMaxHudBatch];
		{
			std::lock_guard<std::mutex> l(m_);
			for (uint32_t k = 0; k < count; ++k) {
				const rt::gs::HudSprite& s = hud_[(seq + k) & (kHudRing - 1)];
				if (s.seq != seq + k || seq == 0) {
					++st.hud_missing;
					return;
				}
				sp[k] = rt::render::ExtSprite{s.x0, s.y0, s.x1, s.y1, s.u0, s.v0, s.u1, s.v1, s.z, s.rgba,
				                              (s.flags & rt::gs::kHudGlyph) != 0};
			}
		}
		ren.draw_sprites(sp, count);
	}

	void stage(uint32_t seq) {
		++st.stage_markers;
		std::shared_ptr<rt::gs::NativeStream> s;
		{
			std::lock_guard<std::mutex> l(m_);
			while (!streams_.empty() && int32_t(streams_.front()->seq - seq) < 0) {
				streams_.pop_front();
				++st.stage_missing;
			}
			if (!streams_.empty() && streams_.front()->seq == seq) {
				s = std::move(streams_.front());
				streams_.pop_front();
			}
		}
		if (!s) {
			++st.stage_missing;
			return;
		}
		if (s->gpu) {  // --native-stage-gpu: drawn from the static form by the pin only (R4)
			++st.stage_gpu;
			return;
		}
		if (!s->done()) {
			const auto w0 = std::chrono::steady_clock::now();
			s->wait();
			++st.stage_waits;
			const auto wn = std::chrono::steady_clock::now() - w0;
			st.stage_wait_ms += std::chrono::duration<double, std::milli>(wn).count();
			stage_wait_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(wn).count()), std::memory_order_relaxed);
		}
		for (const std::vector<rt::gif::Qword>& p : s->parts) {
			if (p.empty()) continue;
			// PATH1 on its own path state, as the pin's handler hands the parts to Transfer<3>.
			ren.packets(3, p.data(), p.size());
			st.stage_qwords += p.size();
		}
		// R7b: the buffers go back to the workers' pool instead of being freed here (when nothing
		// else holds the stream: with --render auto the pin's parser reads it too).
		if (s.use_count() == 1)
			for (std::vector<rt::gif::Qword>& p : s->parts) rt::gs::qword_pool().give(std::move(p));
	}

	std::mutex m_;
	std::deque<std::shared_ptr<const rt::gs::NativeBatch>> batches_;
	std::deque<std::shared_ptr<rt::gs::NativeStream>> streams_;
	std::vector<rt::gs::HudSprite> hud_;
	std::shared_ptr<const rt::gs::NativeBatch> cur_;  // (GS thread)
	std::unique_ptr<rt::gif::GsPrivRegs> gif_priv_;    // RT_RENDER_GIFDECODE
	std::unique_ptr<rt::gif::GifUnit> gif_;
};

// The scene keys --render auto gives rt_render by default: the boot logos and the main menu,
// the loads between scenes, the character select and the VS screen of replay 184306, the movies
// (0x10000: every movie) and the fight: the stage load and intro (0x0204, 0x0604, 0x0704), the
// fight with its rounds (0x0804) and the round and match end (0x0904) of replays 184306 and
// 124104. The fight's keys (kRenderFightScenes) are on the default list too (rt-boot adds
// kRenderFightScenes to kRenderAutoScenes unless --render-scenes nofight).
inline const char* kRenderAutoScenes =
	"0x0200,0x0300,0x0500,0x0103,0x0001,0x0a01,0x0003,0x0303,0x0403,0x0004,0x0005,0x0205,0x0305,0x0405,0x0505,0x0104,"
	"0x0304,0x0404,0x10000";
inline const char* kRenderFightScenes = "0x0204,0x0604,0x0704,0x0804,0x0904";

}  // namespace rt::boot
