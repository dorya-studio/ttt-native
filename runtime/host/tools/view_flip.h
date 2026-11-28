// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --view-flip and --net-view left: the
// opposite camera. The picture is drawn as if the fight camera were turned 180 degrees about the
// vertical axis through the fight, so that the player on the right sees the fight from the other
// side (each player on the left, without a mirror).
//
// Every 3D draw the native producers make carries a local-to-screen matrix M = S V W (S the
// guest's view-screen matrix 0x43be40 or 0x43be80, V the camera matrix 0x43be00, W the model's
// local-to-world; qwords are columns, p = sum M[i] * v[i], as sceVu0 does). The flip replaces it,
// in the host's private copy only, with K M, K = C R C^-1, C = S V and R the half turn about the
// world's vertical axis through the pivot. Which S a draw used is found from M itself: C^-1 M
// must be affine (last row 0 0 0 1); a matrix that is affine under neither is left alone.
// Users: the fighters (native_chars), the stage meshes (native_stage: VF10-VF13), the matrices in
// the --native-vu1x streams (flip_stream), the stage grid cells the game culled for its camera
// (grid_ghosts), the projected effects (install_fx), through active_now the pad swap (rt-boot
// --net-view left) and, through hud_turned, the HUD swap (native_hud).
//
// Render-only by construction: guest memory, the guest's VU registers and everything the guest
// later reads stay as they were; only the copies handed to the GS thread or to the stage workers
// change (the effects: section on install_fx). The pivot is the point of the camera's axis nearest
// to the fighters' midpoint (the mean world position of their bone 0 in the frame before).
#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "rt_host/host.h"
#include "rt_mem.h"

namespace rt::boot {

class ViewFlip {
public:
	// The guest addresses.
	static constexpr uint32_t kView = 0x0043be00u;      // camera (world to view)
	static constexpr uint32_t kScreen1 = 0x0043be40u;   // view to screen, zmax 262140
	static constexpr uint32_t kScreen2 = 0x0043be80u;   // view to screen, zmax 196604
	static constexpr uint32_t kDirector = 0x005f26f0u;  // the camera director's state
	static constexpr uint32_t kGridBase = 0x005f2f80u;  // the stage grid's block (pointer)
	static constexpr uint32_t kModelSet = 0x01fc0e80u;  // the model sets (0x357438)
	static constexpr uint32_t kLodDefault = 0x005f1b84u;  // 0x340518's depth when no corner is in front
	static constexpr uint32_t kFocus = 0x00875c60u;       // 0x367dd8's matrix: the grid's focus (+0x30 x, +0x38 z)
	// The grid's cell records: grid + 0x300, 0x150 bytes each, up to the order list at grid + 0x19300.
	static constexpr int32_t kMaxCells = (0x19300 - 0x300) / 0x150;

	enum class Gate { kAlways, kFight };

	ViewFlip(rt::host::Host& h, Gate gate) : h_(h), gate_(gate) {
		if (const char* u = std::getenv("RT_VIEW_FLIP_UP")) up_ = std::atoi(u) % 3;
		log_ = std::getenv("RT_VIEW_FLIP_LOG") != nullptr;
		if (const char* g = std::getenv("RT_VIEW_FLIP_GRID_AT")) grid_dbg_ = std::strtoull(g, nullptr, 0);
		if (const char* o = std::getenv("RT_VIEW_FLIP_OBJ_NEAR")) obj_near_ = std::atof(o);
		if (const char* o = std::getenv("RT_VIEW_FLIP_OBJ_PIVOT")) obj_pivot_ = std::atof(o);
	}

	// Whether the view is turned now (the HUD swap, the input swap).
	bool active_now() {
		refresh();
		return active_ && have_pivot_;
	}
	// Whether the HUD's sided elements trade sides (native_hud): whenever this side's view is turned,
	// in every state of the fight, not only while the camera is. The win poses (director 0x10),
	// intros and the time between rounds keep the game's camera (the win pose is staged at fixed
	// places whichever side won, so it is the same picture either way), but the HUD still shows
	// this player's bar, marks and WINS on his side.
	bool hud_turned() const { return enabled_; }
	// Off: as without --view-flip (the online side decides; rt-boot --net-view).
	void set_enabled(bool on) { enabled_ = on; }
	bool enabled() const { return enabled_; }

	// The matrix's four columns (16 floats, x y z w each) in place. pivot_source: a fighter's
	// first bone (its world position feeds the next frame's pivot). True when changed.
	bool apply(float* cols, bool pivot_source) {
		refresh();
		if (!active_) {
			++st_.skipped;
			return false;
		}
		double m[4][4], w[4][4];
		for (int c = 0; c < 4; ++c)
			for (int r = 0; r < 4; ++r) m[c][r] = cols[4 * c + r];
		double best_err = 0;
		const int best = pick(m, w, &best_err);
		if (best < 0 || best_err > 1e-2) {
			++st_.not_affine;
			return false;
		}
		if (pivot_source) {
			for (int i = 0; i < 3; ++i) acc_[i] += w[3][i];
			++acc_n_;
		}
		if (!have_pivot_) {
			++st_.skipped;
			return false;
		}
		double out[4][4];
		mul(cand_[best].k, m, out);
		for (int c = 0; c < 4; ++c)
			for (int r = 0; r < 4; ++r) cols[4 * c + r] = float(out[c][r]);
		++st_.flipped[best];
		return true;
	}

	// The stage grid (O3c step 2, `render_stage_grid` 0x341420): the game culls its cells against
	// its own camera (0x3409c8), so cells behind it, which the turned camera sees, are never sent.
	// At the frame's first grid cell (the first of the sorted list 0x19300 the game draws,
	// 0x340fb0), the grid is walked here as 0x341420 walks it, and every cell that is not in the
	// game's list but the turned camera sees comes back as a ghost: its mesh (the model set
	// whose mesh this call is, by level of detail and cell type, as 0x341d58 picks it) and its VF10-VF13
	// (this call's matrix moved to the cell, then turned). Reads guest memory only.
	struct Ghost {
		uint32_t mesh = 0;
		float cols[16];
	};
	bool grid_ghosts(uint32_t addr, const float* cols, std::vector<Ghost>* out) {
		refresh();
		if (!active_ || !have_pivot_) return false;
		if (ghost_vb_ != vb_) {
			ghost_vb_ = vb_;
			ghost_sets_ = 0;
		}
		const uint32_t base = rd32(kGridBase);
		if (!base || base + 0x19300u + 8u * uint32_t(kMaxCells) > ram_size()) return false;
		const int32_t count = int32_t(rd32(base + 0x2f4));
		if (log_ && vb_ % 30 == 0 && vb_ != log_vb_) {
			log_vb_ = vb_;
			std::fprintf(stderr, "view_flip grid vb %llu count %d\n", (unsigned long long)vb_, count);
		}
		if (count <= 0 || count > kMaxCells) return false;
		// The first cell drawn and its mesh: is this call it?
		const uint32_t first = rd32(base + 0x19304);
		if (first >= uint32_t(count)) return false;
		const uint32_t rec0 = base + 0x300 + first * 0x150;
		// The model set (0x357438: 0x1fc0e80 + 0x70 * set). The grid is drawn once per layer, each
		// layer from its own set (stage 5: set 1, then set 0's floor panels): ghosts once per set.
		set_ = 0;
		uint32_t set_bit = 0;
		for (uint32_t k = 0; k < 4 && !set_; ++k)
			if (!(ghost_sets_ & (1u << k)) &&
			    mesh_of(rd32(rec0 + 0x140), rd32(rec0 + 0x144), kModelSet + 0x70 * k) == addr) {
				set_ = kModelSet + 0x70 * k;
				set_bit = 1u << k;
			}
		if (!set_) return false;
		double m[4][4], w[4][4], err = 0;
		for (int c = 0; c < 4; ++c)
			for (int r = 0; r < 4; ++r) m[c][r] = cols[4 * c + r];
		const int k = pick(m, w, &err);
		if (k < 0 || err > 1e-2) return false;
		const float p0[3] = {rdf(rec0 + 0xb0), rdf(rec0 + 0xb4), rdf(rec0 + 0xb8)};
		if (std::fabs(w[3][0] - p0[0]) > 1 || std::fabs(w[3][2] - p0[2]) > 1) return false;
		ghost_sets_ |= set_bit;
		// The game's cells (their positions), the grid's shape and its levels of detail.
		std::vector<std::pair<float, float>> have;
		for (int32_t i = 0; i < count; ++i) {
			const uint32_t r = base + 0x300 + uint32_t(i) * 0x150;
			have.emplace_back(rdf(r + 0xb0), rdf(r + 0xb8));
		}
		const int ncols = int16_t(rd16(base + 6)), nrows = int16_t(rd16(base + 8));
		const int col0 = int16_t(rd16(base + 10)), row0 = int16_t(rd16(base + 0xc));
		const bool tall = rd16(base + 0x10) != 0;
		const double sx = rdf(base + 0x14), sz = rdf(base + 0x18), radius = rdf(base + 0x20);
		const double c0[3] = {rdf(base + 0x40), rdf(base + 0x44), rdf(base + 0x48)};
		if (ncols <= 0 || nrows <= 0 || ncols > 16 || nrows > 32 || !(sx > 0) || !(sz > 0)) return false;
		double corner[8][4];
		const int ncorner = tall ? 8 : 4;
		for (int i = 0; i < 8; ++i)
			for (int j = 0; j < 4; ++j) corner[i][j] = rdf(base + 0x60 + 0x10 * uint32_t(i) + 4 * uint32_t(j));  // 0x60: the ground's, 0xa0: the top's
		if (grid_dbg_ && vb_ == grid_dbg_) {
			for (int32_t i = 0; i < count; ++i) {
				const uint32_t r = base + 0x300 + uint32_t(i) * 0x150;
				std::fprintf(stderr, "grec %d p %.0f %.0f %.0f lod %u type %u flags 0x%x\n", i, rdf(r + 0xb0), rdf(r + 0xb4),
				             rdf(r + 0xb8), rd32(r + 0x140), rd32(r + 0x144), rd32(r + 0x148));
			}
			for (int i = 0; i < 8; ++i)
				std::fprintf(stderr, "gcorner %d %.1f %.1f %.1f %.1f\n", i, corner[i][0], corner[i][1], corner[i][2], corner[i][3]);
		}
		const double focus[2] = {rdf(kFocus + 0x30), rdf(kFocus + 0x38)};
		const double focus_t[2] = {2 * piv_used_[0] - focus[0], 2 * piv_used_[2] - focus[1]};
		const int ua = (up_ + 1) % 3, ub = (up_ + 2) % 3;
		const double eye[3] = {eye_[0], eye_[1], eye_[2]};
		double eye_t[3] = {eye[0], eye[1], eye[2]};  // the turned camera's eye
		eye_t[ua] = 2 * piv_used_[ua] - eye[ua];
		eye_t[ub] = 2 * piv_used_[ub] - eye[ub];
		for (int r = 0; r < nrows; ++r) {
			for (int c = 0; c < ncols; ++c) {
				const double p[3] = {c0[0] + (-sx * ncols * 0.5 + sx * c), c0[1], c0[2] + (-sz * nrows * 0.5 + sz * r)};
				bool dup = false;
				for (const auto& h : have)
					if (std::fabs(h.first - p[0]) < 1 && std::fabs(h.second - p[2]) < 1) dup = true;
				const bool dbg = grid_dbg_ && vb_ == grid_dbg_;
				if (dup) {
					if (dbg) std::fprintf(stderr, "gcell %d %d p %.0f %.0f game\n", r, c, p[0], p[2]);
					continue;
				}
				if (radius > 0) {
					// 0x341420 keeps the cells within the radius of the focus (the translation of the
					// matrix 0x875c60, x and z), not of the eye; the turned camera's are those within
					// the radius of the focus turned about the pivot (O3h: measured from the turned eye,
					// the far half of the ground was cut off).
					const double dx = p[0] - focus_t[0], dz = p[2] - focus_t[1];
					if (std::sqrt(dx * dx + dz * dz) > radius) {
						if (dbg) std::fprintf(stderr, "gcell %d %d p %.0f %.0f radius\n", r, c, p[0], p[2]);
						continue;
					}
				}
				// M for the cell: this call's matrix moved by p - p0; then turned.
				double mg[4][4];
				std::memcpy(mg, m, sizeof mg);
				const double d[3] = {p[0] - p0[0], p[1] - p0[1], p[2] - p0[2]};
				for (int q = 0; q < 4; ++q) mg[3][q] = m[3][q] + d[0] * m[0][q] + d[1] * m[1][q] + d[2] * m[2][q];
				double mt[4][4];
				mul(cand_[k].k, mg, mt);
				// Seen by the turned camera: a corner in front and the corners' box on the screen
				// (with a margin); the level of detail from their mean depth, as 0x340518.
				double x0 = 1e30, x1 = -1e30, y0 = 1e30, y1 = -1e30, wsum = 0;
				int front = 0, nw = 0;
				for (int i = 0; i < ncorner; ++i) {
					double v[4] = {0, 0, 0, 0};
					for (int q = 0; q < 4; ++q)
						for (int j = 0; j < 4; ++j) v[q] += mt[j][q] * corner[i][j];
					if (i < 4 && v[3] > 0) {
						wsum += v[3];
						++nw;
					}
					if (v[3] <= 1) continue;
					++front;
					const double sxp = v[0] / v[3], syp = v[1] / v[3];
					x0 = std::fmin(x0, sxp);
					x1 = std::fmax(x1, sxp);
					y0 = std::fmin(y0, syp);
					y1 = std::fmax(y1, syp);
				}
				if (!front || x1 < 2048 - 420 || x0 > 2048 + 420 || y1 < 2048 - 330 || y0 > 2048 + 330) {
					if (dbg)
						std::fprintf(stderr, "gcell %d %d p %.0f %.0f off front %d box %.0f %.0f %.0f %.0f\n", r, c, p[0], p[2], front,
						             x0, x1, y0, y1);
					continue;
				}
				const int lod = lod_of(nw ? wsum / nw : rdf(kLodDefault), base);
				const int ri = (row0 + r) % nrows, ci = (col0 + c) % ncols;
				const uint32_t type = uint32_t(int16_t(rd16(base + 0xf0 + uint32_t(ri) * 0x20 + uint32_t(ci) * 2)));
				Ghost g;
				g.mesh = mesh_of(uint32_t(lod), type, set_);
				if (!g.mesh) {
					if (dbg) std::fprintf(stderr, "gcell %d %d p %.0f %.0f nomesh lod %d\n", r, c, p[0], p[2], lod);
					continue;
				}
				if (dbg) std::fprintf(stderr, "gcell %d %d p %.0f %.0f ghost lod %d\n", r, c, p[0], p[2], lod);
				for (int cc = 0; cc < 4; ++cc)
					for (int q = 0; q < 4; ++q) g.cols[4 * cc + q] = float(mt[cc][q]);
				out->push_back(g);
				++st_.ghosts;
			}
		}
		++st_.ghost_frames;
		if (log_ && vb_ % 30 == 0)
			std::fprintf(stderr,
			             "view_flip grid vb %llu kind %d levels %d set 0x%x count %d cols %d rows %d start %d %d size %.0f %.0f radius %.0f "
			             "centre %.0f %.0f %.0f eye %.0f %.0f %.0f turned eye %.0f %.0f ghosts %zu\n",
			             (unsigned long long)vb_, int16_t(rd16(base + 2)), int16_t(rd16(base + 4)), set_, count, ncols, nrows, col0, row0, sx, sz, radius, c0[0], c0[1], c0[2],
			             eye[0], eye[1], eye[2], eye_t[0], eye_t[2], out->size());
		return true;
	}

	// A VIF1 stream (the `--native-vu1x` chains, flattened): every 4-qword window of a V4-32
	// UNPACK that is a local-to-screen matrix (C^-1 M affine, tighter than apply's test) is
	// turned in place. True when something changed.
	//
	// objects (PI5b's VU1 0x2b20 objects: the crowds of stages 3, 5 and others): the game draws only
	// the objects its own camera sees (0x3de068 sets the record's skip flags +0x83/+0x84 for the
	// others), so in the turned view most of them lie behind the camera. VU1 0x2b20 does not clip
	// (its objects are always far in front of the game's camera: w 7,600 and more on stage 5), and a
	// vertex behind the eye (w < 0) projects through the point opposite: the crowd drawn upside down
	// and mirrored across the picture (the "monks"). Such an object (any of its matrices'
	// origin closer than kObjectNearW in front of the turned eye, or behind it) is not drawn: its
	// matrices are collapsed to one point, the game's projection of the first one's origin
	// (zero-area triangles; the program's GS register writes and the guest's bookkeeping stay as
	// they are).
	// The same for an object nearer to the turned eye than the fighters (an origin's turned w below
	// kObjectPivotFrac times the pivot's w): the game places these objects (crowds, birds, flags)
	// outside the fight, so under its own camera they are always beyond the fighters (w 7,600 and
	// more), but the turned eye stands where the game's camera looks past the fighters, among
	// them. Drawn there, without clipping, one covered the whole picture: stage 4's 17-bone object
	// flying past the turned eye (turned w 2,070 down to 5 in 17 VBLANKs, game w 17,000).
	static constexpr double kObjectNearW = 100.0;
	static constexpr double kObjectPivotFrac = 1.0;
	bool flip_stream(std::vector<uint8_t>* flat, bool objects = false) {
		refresh();
		if (!active_ || !have_pivot_) return false;
		uint8_t* d = flat->data();
		const size_t nw = flat->size() / 4;
		size_t i = 0;
		bool changed = false;
		std::vector<std::pair<size_t, std::array<float, 4>>> turned;  // objects: each matrix's byte offset, game's origin
		double min_w = 1e300;
		auto rdw = [&](size_t w) {
			uint32_t v;
			std::memcpy(&v, d + 4 * w, 4);
			return v;
		};
		while (i < nw) {
			const uint32_t code = rdw(i);
			const uint32_t cmd = (code >> 24) & 0x7fu, imm = code & 0xffffu, num = (code >> 16) & 0xffu;
			++i;
			if (cmd >= 0x60) {
				const uint32_t vn = (cmd >> 2) & 3u, vl = cmd & 3u, n = num ? num : 256u;
				const uint32_t bits = (32u >> vl) * (vn + 1u) * n;
				const size_t words = (bits + 31u) / 32u;
				if (vn == 3 && vl == 0) {
					for (uint32_t q = 0; q + 4 <= n && i + 4 * (q + 4) <= nw;) {
						float cols[16];
						std::memcpy(cols, d + 4 * (i + 4 * q), 64);
						double m[4][4], w[4][4], err = 0;
						bool finite = true;
						for (int c = 0; c < 4; ++c)
							for (int r = 0; r < 4; ++r) {
								m[c][r] = cols[4 * c + r];
								if (!std::isfinite(m[c][r]) || std::fabs(m[c][r]) > 1e12) finite = false;
							}
						const int k = finite ? pick(m, w, &err) : -1;
						if (k >= 0 && err < 1e-3 && std::fabs(m[2][3]) + std::fabs(m[0][3]) + std::fabs(m[1][3]) > 1e-6) {
							double out[4][4];
							mul(cand_[k].k, m, out);
							if (objects) {
								turned.push_back({4 * (i + 4 * q), {cols[12], cols[13], cols[14], cols[15]}});
								min_w = std::fmin(min_w, out[3][3]);
							}
							for (int c = 0; c < 4; ++c)
								for (int r = 0; r < 4; ++r) cols[4 * c + r] = float(out[c][r]);
							std::memcpy(d + 4 * (i + 4 * q), cols, 64);
							++st_.stream_matrices;
							changed = true;
							q += 4;
						} else {
							++q;
						}
					}
				}
				i += words;
				continue;
			}
			switch (cmd) {
			case 0x20: i += 1; break;                       // STMASK
			case 0x30: case 0x31: i += 4; break;            // STROW, STCOL
			case 0x4a: i += 2u * (num ? num : 256u); break;  // MPG
			case 0x50: case 0x51: i += 4u * (imm ? imm : 65536u); break;  // DIRECT, DIRECTHL
			default: break;                                 // no data
			}
		}
		if (objects && !turned.empty() && log_ && min_w < 4000)
			std::fprintf(stderr, "view_flip obj vb %llu n %zu turned_w %.0f game_w %.0f pivot_w %.0f\n", (unsigned long long)vb_,
			             turned.size(), min_w, double(turned.front().second[3]), piv_w_);
		const bool near = min_w < obj_pivot_ * piv_w_;  // between the turned eye and the fighters
		if (objects && !turned.empty() && (!(min_w >= obj_near_) || near)) {
			// One point for all of them (the first matrix's origin as the game projects it): a
			// vertex skinned to several bones lands there too.
			float cols[16] = {};
			std::memcpy(cols + 12, turned.front().second.data(), 16);
			for (const auto& t : turned) std::memcpy(d + t.first, cols, 64);
			++st_.objects_hidden;
			if (min_w >= obj_near_) ++st_.objects_near;
		} else if (objects && !turned.empty()) {
			++st_.objects_turned;
		}
		return changed;
	}

	// The projected effects (O3c step 3): `fx_billboard_draw` 0x345cc8 projects a world point
	// (object +0x80 through its matrix in the scratchpad, 0x70000250) to a screen rectangle at
	// 0x700002f0, and `spr_sprite_emit` 0x345a68 builds the sprite's packet from it in the
	// scratchpad and sends it into the MFIFO ring. While the view is turned, the rectangle is moved
	// by the turned projection's offset for that call only; afterwards the rectangle and the
	// packet in the scratchpad are moved back, so guest memory is as the game left it (the ring's
	// copy, render data the state hash leaves out, is the only difference). Needs the override
	// slots of both functions (false without).
	static constexpr uint32_t kFxBillboard = 0x00345cc8u, kSprSpriteEmit = 0x00345a68u;
	bool install_fx() {
		const bool a = h_.set_override(kFxBillboard, [this](RcEe* c, uint32_t depth) {
			const uint32_t prev = fx_obj_;
			fx_obj_ = uint32_t(c->gpr[4].lo) & 0x1ffffffu;
			const bool ok = h_.call_translated(c, kFxBillboard, depth);
			fx_obj_ = prev;
			if (!ok) ++st_.fx_unwinds;
			return 0;
		});
		const bool b = a && h_.set_override(kSprSpriteEmit, [this](RcEe* c, uint32_t depth) { return fx_emit(c, depth); });
		if (!b) {
			h_.set_override(kFxBillboard, nullptr);
			h_.set_override(kSprSpriteEmit, nullptr);
		}
		return b;
	}

	// Yoshimitsu's sword: `render_player_vu`
	// 0x351108 (Yoshimitsu, or Mokujin copying him) projects on the EE, not on VU1: the trail (a
	// ring of 75 samples of three world points per side, sceVu0RotTransPersN 0x34b7a0 through the
	// world-to-screen matrix 0x43bec0, strips built by 0x350658: ST, RGBAQ, XYZF2 per vertex, the ST
	// being the vertex's own screen position: it samples the frame) and the glow (three sword points
	// projected through the player's local-to-screen matrix +0x3d30, quads of screen offsets around
	// them, built by 0x3504a0: RGBAQ, XYZF2, depth from the middle point's view depth). Every packet
	// goes out through spr_to_mfifo_send 0x3433b8 from the scratchpad. While the view is turned and
	// a send comes from inside 0x351108, the packet's vertices are turned (K on the screen point,
	// the trail's ST moved with it, the glow about its sword point with that point's depth), the
	// ADC bits set again from the turned positions as the game sets them, the packet sent, and the
	// scratchpad put back: the ring's copy (outside the state hash) is the only difference.
	// own_send: install the slot of 0x3433b8 here (false: NativeVu1x owns it and calls sword_send).
	static constexpr uint32_t kRenderPlayerVu = 0x00351108u, kSprToMfifo = 0x003433b8u, kTrailMatrix = 0x0043bec0u;
	bool install_sword(bool own_send) {
		const bool a = h_.set_override(kRenderPlayerVu, [this](RcEe* c, uint32_t depth) {
			const uint32_t prev_player = sw_player_;
			const int prev_glow = sw_glow_;
			const bool prev_in = sw_in_;
			sw_player_ = uint32_t(c->gpr[4].lo) & 0x1ffffffu;
			sw_glow_ = 0;
			sw_in_ = true;
			const bool ok = h_.call_translated(c, kRenderPlayerVu, depth);
			sw_in_ = prev_in;
			sw_player_ = prev_player;
			sw_glow_ = prev_glow;
			if (!ok) ++st_.fx_unwinds;
			return 0;
		});
		if (!a) return false;
		if (own_send && !h_.set_override(kSprToMfifo, [this](RcEe* c, uint32_t depth) { return sword_send(c, depth); })) {
			h_.set_override(kRenderPlayerVu, nullptr);
			return false;
		}
		return true;
	}
	int sword_send(RcEe* c, uint32_t depth) {
		if (!sw_in_ || !active_now()) return 1;
		uint32_t spr_size = 0;
		uint8_t* spr = rt_mem_region(h_.mem(), RT_MEM_SPR, &spr_size);
		const uint32_t a0 = uint32_t(c->gpr[4].lo), qwc = uint32_t(c->gpr[5].lo);
		if (!spr || spr_size < 0x4000u || (a0 >> 28) != 7 || qwc < 3 || qwc > 64) return 1;
		const uint32_t off = a0 & 0x3ff0u;
		if (off + 16 * qwc > spr_size) return 1;
		uint8_t* pkt = spr + off;
		// The GIF tag after the DMA tag: PACKED, one loop, a triangle strip, registers ST/RGBAQ/XYZF2.
		uint64_t tag_lo, regs;
		std::memcpy(&tag_lo, pkt + 16, 8);
		std::memcpy(&regs, pkt + 24, 8);
		const uint32_t nloop = uint32_t(tag_lo & 0x7fffu), flg = uint32_t(tag_lo >> 58) & 3u;
		const uint32_t nreg = uint32_t(tag_lo >> 60) ? uint32_t(tag_lo >> 60) : 16u;
		const uint32_t prim = uint32_t(tag_lo >> 47) & 0x7ffu;
		if (flg != 0 || nloop != 1 || !(tag_lo >> 46 & 1u) || (prim & 7u) != 4u || 2 + nreg > qwc) return 1;
		struct Vx {
			uint32_t xyz, st;  // byte offsets in the packet (st 0: none)
		};
		std::vector<Vx> vx;
		uint32_t st_at = 0;
		for (uint32_t r = 0; r < nreg; ++r) {
			const uint32_t reg = uint32_t(regs >> (4 * r)) & 0xfu, at = 32 + 16 * r;
			if (reg == 2) st_at = at;
			else if (reg == 4 || reg == 5) {
				vx.push_back({at, st_at});
				st_at = 0;
			} else if (reg != 1) return 1;  // ST, RGBAQ and XYZ(F)2 only
		}
		if (vx.size() < 3) return 1;
		const bool glow = !(prim & 0x10u);  // the trail is textured, the glow is not
		auto rdi = [&](uint32_t at) {
			int32_t v;
			std::memcpy(&v, pkt + at, 4);
			return v;
		};
		auto wri = [&](uint32_t at, int32_t v) { std::memcpy(pkt + at, &v, 4); };
		double m[4][4], w[4][4], err = 0;
		int k = -1;
		double zc = 0, cx = 0, cy = 0;
		int32_t glow_z = 0;
		bool glow_z_ok = false;
		if (glow) {
			// The sword point of this quad: 12 quads about the first, 8 about each of the others.
			const int g = sw_glow_ < 12 ? 0 : sw_glow_ < 20 ? 1 : 2;
			++sw_glow_;
			if (!read_mat(sw_player_ + 0x3d30u, m)) return 1;
			k = pick(m, w, &err);
			if (k < 0 || err > 1e-2) {
				++st_.sword_unknown;
				return 1;
			}
			int32_t p[3];
			std::memcpy(p, spr + 0x100 + 16 * g, 12);
			cx = p[0] / 16.0;
			cy = p[1] / 16.0;
			zc = p[2] / 16.0;
			// The quads' depth (0x351108: 2.62144e8 / (z - 350), z the middle point's view depth,
			// at most 0xffff0): from the middle point's world position, turned, in view space.
			int32_t p1[3];
			std::memcpy(p1, spr + 0x110, 12);
			double v[4][4];
			const double s1[4] = {p1[0] / 16.0, p1[1] / 16.0, p1[2] / 16.0, 1.0};
			double wp[4] = {0, 0, 0, 0};
			for (int r = 0; r < 4; ++r)
				for (int j = 0; j < 4; ++j) wp[r] += cand_[k].cinv[j][r] * s1[j];
			if (std::fabs(wp[3]) > 1e-9 && read_mat(kView, v)) {
				for (int r = 0; r < 3; ++r) wp[r] /= wp[3];
				wp[3] = 1;
				const int a = (up_ + 1) % 3, b = (up_ + 2) % 3;
				wp[a] = 2 * piv_used_[a] - wp[a];
				wp[b] = 2 * piv_used_[b] - wp[b];
				double zv = 0;
				for (int j = 0; j < 4; ++j) zv += v[j][2] * wp[j];
				const float f = float(2.62144e8 / (zv - 350.0));
				if (std::isfinite(f) && std::fabs(f) < 2e9f) {
					glow_z = 0xffff0 < int32_t(f) ? 0xffff0 : int32_t(f);
					glow_z_ok = true;
				}
			}
		} else {
			if (!read_mat(kTrailMatrix, m)) return 1;
			k = pick(m, w, &err);
			if (k < 0 || err > 1e-2) {
				++st_.sword_unknown;
				return 1;
			}
		}
		const double(&kk)[4][4] = cand_[k].k;
		auto turn = [&](double x, double y, double z, double* o) {
			const double s[4] = {x, y, z, 1.0};
			double t[4] = {0, 0, 0, 0};
			for (int r = 0; r < 4; ++r)
				for (int j = 0; j < 4; ++j) t[r] += kk[j][r] * s[j];
			if (!(t[3] > 1e-9)) return false;
			for (int r = 0; r < 3; ++r) o[r] = t[r] / t[3];
			return true;
		};
		std::vector<uint8_t> saved(pkt, pkt + 16 * qwc);
		std::vector<bool> out(vx.size(), false);
		double gc[3] = {0, 0, 0};
		const bool gc_ok = glow && turn(cx, cy, zc, gc);
		for (size_t i = 0; i < vx.size(); ++i) {
			const int32_t x = rdi(vx[i].xyz), y = rdi(vx[i].xyz + 4), z = rdi(vx[i].xyz + 8);
			double o[3];
			bool ok;
			if (glow) {
				// About the sword point: its offset turned with the point's own depth.
				ok = gc_ok && turn(x / 16.0, y / 16.0, zc, o);
				o[2] = 0;
			} else {
				ok = turn(x / 16.0, y / 16.0, z / 16.0, o);
			}
			const double nx = ok ? std::round(o[0] * 16.0) : -1.0, ny = ok ? std::round(o[1] * 16.0) : -1.0;
			if (!ok || !(nx >= -0x8000 && nx <= 0x18000 && ny >= -0x8000 && ny <= 0x18000)) {
				out[i] = true;
				continue;
			}
			const int32_t nz = glow ? (glow_z_ok ? glow_z : z) : int32_t(std::lround(o[2] * 16.0));
			wri(vx[i].xyz, int32_t(nx));
			wri(vx[i].xyz + 4, int32_t(ny));
			wri(vx[i].xyz + 8, nz);
			out[i] = nx < 0 || nx > 0x10000 || ny < 0 || ny > 0x10000 || uint32_t(nz) > 0xfff00u;
			// The trail's ST is its screen position (S = x / 2^14 - 1.6875, T = y / 2^14 - 1.78125):
			// moved with the vertex, so it samples the turned frame where it now stands.
			if (vx[i].st) {
				float s, t;
				std::memcpy(&s, pkt + vx[i].st, 4);
				std::memcpy(&t, pkt + vx[i].st + 4, 4);
				const double k14 = 1.0 / 16384.0;
				if (std::fabs(s - (x * k14 - 1.6875)) < 1e-3 && std::fabs(t - (y * k14 - 1.78125)) < 1e-3) {
					s = float(s + (nx - x) * k14);
					t = float(t + (ny - y) * k14);
					std::memcpy(pkt + vx[i].st, &s, 4);
					std::memcpy(pkt + vx[i].st + 4, &t, 4);
				}
			}
		}
		// ADC (no drawing kick) as the game sets it: from the third vertex on, when any vertex so
		// far is off the GS's range; a vertex that could not be turned is left where the game put
		// it and counts as off.
		bool any = false;
		for (size_t i = 0; i < vx.size(); ++i) {
			any = any || out[i];
			if (i < 2) continue;
			uint32_t w3;
			std::memcpy(&w3, pkt + vx[i].xyz + 12, 4);
			w3 = any ? (w3 | 0x8000u) : (w3 & ~0x8000u);
			std::memcpy(pkt + vx[i].xyz + 12, &w3, 4);
		}
		const bool ok = h_.call_translated(c, kSprToMfifo, depth);
		std::memcpy(pkt, saved.data(), saved.size());
		++(glow ? st_.sword_glow : st_.sword_trail);
		if (!ok) ++st_.fx_unwinds;
		return 0;
	}

	// The game's own grid cells (O3c step 3): their level of detail was picked for the game's
	// camera, so a cell near the turned camera may be a coarse one next to a fine ghost (a seam).
	// For a grid cell call, the mesh of the level the turned camera would pick (0 when it is the
	// game's own, or the call is not a grid cell); the caller draws that one instead and lets the
	// guest see the game's.
	uint32_t grid_lod_swap(uint32_t addr, const float* cols) {
		refresh();
		if (!active_ || !have_pivot_) return 0;
		const uint32_t base = rd32(kGridBase);
		if (!base || base + 0x19300u + 8u * uint32_t(kMaxCells) > ram_size()) return 0;
		const int32_t count = int32_t(rd32(base + 0x2f4));
		if (count <= 0 || count > kMaxCells) return 0;
		double m[4][4], w[4][4], err = 0;
		for (int c = 0; c < 4; ++c)
			for (int r = 0; r < 4; ++r) m[c][r] = cols[4 * c + r];
		const int k = pick(m, w, &err);
		if (k < 0 || err > 1e-2) return 0;
		for (int32_t i = 0; i < count; ++i) {
			const uint32_t rec = base + 0x300 + uint32_t(i) * 0x150;
			if (std::fabs(rdf(rec + 0xb0) - w[3][0]) > 1 || std::fabs(rdf(rec + 0xb8) - w[3][2]) > 1) continue;
			const uint32_t lod = rd32(rec + 0x140), type = rd32(rec + 0x144);
			uint32_t set = 0;
			for (uint32_t q = 0; q < 4 && !set; ++q)
				if (mesh_of(lod, type, kModelSet + 0x70 * q) == addr) set = kModelSet + 0x70 * q;
			if (!set) return 0;
			double mt[4][4];
			mul(cand_[k].k, m, mt);
			double wsum = 0;
			int nw = 0;
			for (int c = 0; c < 4; ++c) {
				double v3 = 0;
				for (int j = 0; j < 4; ++j) v3 += mt[j][3] * rdf(base + 0x60 + 0x10 * uint32_t(c) + 4 * uint32_t(j));
				if (v3 > 0) {
					wsum += v3;
					++nw;
				}
			}
			const int nl = lod_of(nw ? wsum / nw : rdf(kLodDefault), base);
			if (uint32_t(nl) == lod) return 0;
			const uint32_t other = mesh_of(uint32_t(nl), type, set);
			if (other) ++st_.lod_swaps;
			return other;
		}
		return 0;
	}

	struct Stats {
		uint64_t flipped[2] = {}, not_affine = 0, skipped = 0, frames = 0, frames_active = 0, ghosts = 0, ghost_frames = 0, stream_matrices = 0, objects_turned = 0, objects_hidden = 0, objects_near = 0, fx_moved = 0, fx_unknown = 0, fx_unwinds = 0, fx_kept = 0, lod_swaps = 0, sword_trail = 0, sword_glow = 0, sword_unknown = 0;
	};
	const Stats& stats() const { return st_; }
	std::string report() const {
		char b[512];
		std::snprintf(b, sizeof b,
		              "view_flip matrices %llu (screen 0x43be40) %llu (0x43be80) not_affine %llu skipped %llu "
		              "lod_swaps %llu sword %llu/%llu/%llu fx_moved %llu fx_kept %llu fx_unknown %llu stream_matrices %llu objects %llu/%llu (near %llu) ghost_cells %llu in %llu frames frames %llu active %llu midpoint %.1f %.1f %.1f pivot %.1f %.1f %.1f up %d\n",
		              (unsigned long long)st_.flipped[0], (unsigned long long)st_.flipped[1],
		              (unsigned long long)st_.not_affine, (unsigned long long)st_.skipped,
		              (unsigned long long)st_.lod_swaps, (unsigned long long)st_.sword_trail, (unsigned long long)st_.sword_glow,
		              (unsigned long long)st_.sword_unknown, (unsigned long long)st_.fx_moved, (unsigned long long)st_.fx_kept, (unsigned long long)st_.fx_unknown,
		              (unsigned long long)st_.stream_matrices, (unsigned long long)st_.objects_turned,
		              (unsigned long long)st_.objects_hidden, (unsigned long long)st_.objects_near, (unsigned long long)st_.ghosts,
		              (unsigned long long)st_.ghost_frames,
		              (unsigned long long)st_.frames, (unsigned long long)st_.frames_active, pivot_[0], pivot_[1],
		              pivot_[2], piv_used_[0], piv_used_[1], piv_used_[2], up_);
		return b;
	}

private:
	// 0x340518: the level of detail from the cell corners' mean depth.
	int lod_of(double wm, uint32_t base) {
		const int levels = int16_t(rd16(base + 4));
		if (levels >= 6 && wm > rdf(base + 0x3c)) return 5;
		if (levels >= 5 && wm > rdf(base + 0x38)) return 4;
		if (levels >= 4 && wm > rdf(base + 0x34)) return 3;
		if (levels > 2 && wm > rdf(base + 0x30)) return 2;
		return 1;
	}
	int fx_emit(RcEe* c, uint32_t depth) {
		int32_t dx = 0, dy = 0;
		uint8_t* spr = nullptr;
		uint32_t spr_size = 0, buf = 0, rect = 0;
		if (fx_obj_ && active_now()) fx_offset(c, &dx, &dy, &spr, &spr_size, &buf, &rect);
		if (!dx && !dy) {
			const bool ok = h_.call_translated(c, kSprSpriteEmit, depth);
			if (!ok) ++st_.fx_unwinds;
			return 0;
		}
		// Only when the moved rectangle stays inside the 16-bit range (else the strip count the
		// function derives from it, and so the packet's size, could change).
		auto rd16s = [&](uint32_t off) {
			uint16_t v;
			std::memcpy(&v, spr + off, 2);
			return int32_t(v);
		};
		const int32_t rx0 = rd16s(rect), ry0 = rd16s(rect + 2), rx1 = rd16s(rect + 0x20), ry1 = rd16s(rect + 0x22);
		auto inside = [](int32_t v) { return v >= 0x0400 && v <= 0xfc00; };
		if (!inside(rx0 + dx) || !inside(rx1 + dx) || !inside(ry0 + dy) || !inside(ry1 + dy) || !inside(rx0) || !inside(rx1)) {
			++st_.fx_kept;
			const bool ok = h_.call_translated(c, kSprSpriteEmit, depth);
			if (!ok) ++st_.fx_unwinds;
			return 0;
		}
		auto add16 = [&](uint32_t off, int32_t d) {
			uint16_t v;
			std::memcpy(&v, spr + off, 2);
			v = uint16_t(int32_t(v) + d);
			std::memcpy(spr + off, &v, 2);
		};
		add16(rect + 0, dx);
		add16(rect + 2, dy);
		add16(rect + 0x20, dx);
		add16(rect + 0x22, dy);
		const bool ok = h_.call_translated(c, kSprSpriteEmit, depth);
		// Back as the game would have left them: the rectangle and the packet's XYZ2 pairs.
		add16(rect + 0, -dx);
		add16(rect + 2, -dy);
		add16(rect + 0x20, -dx);
		add16(rect + 0x22, -dy);
		uint16_t hdr;
		std::memcpy(&hdr, spr + buf, 2);
		const uint32_t strips = hdr >= 7 ? (hdr - 7u) / 2u : 0;
		for (uint32_t k = 0; k < strips && buf + 0x80 + 32 * k + 28 <= spr_size; ++k) {
			const uint32_t q = buf + 0x80 + 32 * k;
			add16(q + 8, -dx);
			add16(q + 10, -dy);
			add16(q + 24, -dx);
			add16(q + 26, -dy);
		}
		++st_.fx_moved;
		if (!ok) ++st_.fx_unwinds;
		return 0;
	}
	// The offset (12.4 GS units) of the effect fx_obj_ under the turned camera; 0 when unknown.
	void fx_offset(RcEe* c, int32_t* dx, int32_t* dy, uint8_t** spr_out, uint32_t* spr_size, uint32_t* buf,
	               uint32_t* rect) {
		uint8_t* spr = rt_mem_region(h_.mem(), RT_MEM_SPR, spr_size);
		if (!spr || *spr_size < 0x4000u) return;
		const uint32_t a0 = uint32_t(c->gpr[4].lo), a1 = uint32_t(c->gpr[5].lo);
		if ((a0 >> 28) != 7 || (a1 >> 28) != 7) return;  // both in the scratchpad (0x70000000)
		*buf = a0 & 0x3fffu;
		*rect = a1 & 0x3fffu;
		if (*rect + 0x40 > *spr_size || *buf + 0x80 > *spr_size) return;
		if (rd32(fx_obj_ + 0x14) & 0x80u) return;  // a screen position already
		float mf[16], vf[4];
		std::memcpy(mf, spr + 0x250, 64);
		for (int i = 0; i < 4; ++i) vf[i] = rdf(fx_obj_ + 0x80 + 4 * uint32_t(i));
		double m[4][4], w[4][4], err = 0;
		for (int cc = 0; cc < 4; ++cc)
			for (int r = 0; r < 4; ++r) m[cc][r] = mf[4 * cc + r];
		const int k = pick(m, w, &err);
		if (k < 0 || err > 1e-2) {
			++st_.fx_unknown;
			return;
		}
		double mt[4][4];
		mul(cand_[k].k, m, mt);
		const double v[4] = {vf[0], vf[1], vf[2], vf[3] != 0 ? double(vf[3]) : 1.0};
		double o[4] = {0, 0, 0, 0}, n[4] = {0, 0, 0, 0};
		for (int r = 0; r < 4; ++r)
			for (int j = 0; j < 4; ++j) {
				o[r] += m[j][r] * v[j];
				n[r] += mt[j][r] * v[j];
			}
		if (o[3] <= 1 || n[3] <= 1) return;  // behind one of the cameras: as it is
		*dx = int32_t(std::lround(16.0 * (n[0] / n[3] - o[0] / o[3])));
		*dy = int32_t(std::lround(16.0 * (n[1] / n[3] - o[1] / o[3])));
		*spr_out = spr;
	}

	// Which screen matrix M was built with (C^-1 M affine): its index, W = C^-1 M and the error.
	int pick(const double m[4][4], double w[4][4], double* err) const {
		int best = -1;
		double best_err = 0;
		for (int k = 0; k < 2; ++k) {
			if (!cand_[k].ok) continue;
			double t[4][4];
			mul(cand_[k].cinv, m, t);
			double scale = 0;
			for (int c = 0; c < 3; ++c)
				for (int r = 0; r < 3; ++r) scale = std::fmax(scale, std::fabs(t[c][r]));
			const double e = (std::fabs(t[0][3]) + std::fabs(t[1][3]) + std::fabs(t[2][3])) / (scale > 0 ? scale : 1) +
			                 std::fabs(t[3][3] - 1.0);
			if (best < 0 || e < best_err) {
				best = k;
				best_err = e;
				std::memcpy(w, t, 16 * sizeof(double));
			}
		}
		*err = best_err;
		return best;
	}

	struct Cand {
		bool ok = false;
		double cinv[4][4], k[4][4];
	};

	// Matrices as m[column][row].
	static void mul(const double a[4][4], const double b[4][4], double o[4][4]) {
		double t[4][4];
		for (int c = 0; c < 4; ++c)
			for (int r = 0; r < 4; ++r) {
				double s = 0;
				for (int i = 0; i < 4; ++i) s += a[i][r] * b[c][i];
				t[c][r] = s;
			}
		std::memcpy(o, t, sizeof t);
	}
	static bool inverse(const double a[4][4], double o[4][4]) {
		double m[4][8];
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				m[r][c] = a[c][r];
				m[r][c + 4] = r == c ? 1.0 : 0.0;
			}
		for (int p = 0; p < 4; ++p) {
			int piv = p;
			for (int r = p + 1; r < 4; ++r)
				if (std::fabs(m[r][p]) > std::fabs(m[piv][p])) piv = r;
			if (std::fabs(m[piv][p]) < 1e-12) return false;
			if (piv != p)
				for (int c = 0; c < 8; ++c) std::swap(m[p][c], m[piv][c]);
			const double d = m[p][p];
			for (int c = 0; c < 8; ++c) m[p][c] /= d;
			for (int r = 0; r < 4; ++r) {
				if (r == p) continue;
				const double f = m[r][p];
				if (f == 0) continue;
				for (int c = 0; c < 8; ++c) m[r][c] -= f * m[p][c];
			}
		}
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) o[c][r] = m[r][c + 4];
		return true;
	}
	bool read_mat(uint32_t addr, double o[4][4]) {
		uint32_t n = 0;
		const uint8_t* ram = rt_mem_region(h_.mem(), RT_MEM_RAM, &n);
		if (!ram || addr + 64 > n) return false;
		float f[16];
		std::memcpy(f, ram + addr, 64);
		for (int c = 0; c < 4; ++c)
			for (int r = 0; r < 4; ++r) {
				if (!std::isfinite(f[4 * c + r])) return false;
				o[c][r] = f[4 * c + r];
			}
		return true;
	}
	uint32_t ram_size() {
		uint32_t n = 0;
		rt_mem_region(h_.mem(), RT_MEM_RAM, &n);
		return n;
	}
	uint16_t rd16(uint32_t addr) { return uint16_t(rd32(addr & ~3u) >> (8 * (addr & 2u))); }
	float rdf(uint32_t addr) {
		const uint32_t u = rd32(addr);
		float f;
		std::memcpy(&f, &u, 4);
		return std::isfinite(f) ? f : 0.0f;
	}
	// 0x341d58: model set `set`, its level `lod`, its mesh of cell type `type` (0: none).
	uint32_t mesh_of(uint32_t lod, uint32_t type, uint32_t set) {
		if (lod > 8 || type > 0x100) return 0;
		const uint32_t lv = rd32(set + 4 + 4 * lod) & 0x1ffffffu;
		if (!lv || lv >= ram_size()) return 0;
		const uint32_t tab = rd32(lv + 4) & 0x1ffffffu;
		if (!tab || tab >= ram_size()) return 0;
		return rd32(tab + 4 * type) & 0x1ffffffu;
	}
	uint32_t rd32(uint32_t addr) {
		uint32_t n = 0, v = 0;
		const uint8_t* ram = rt_mem_region(h_.mem(), RT_MEM_RAM, &n);
		if (ram && addr + 4 <= n) std::memcpy(&v, ram + addr, 4);
		return v;
	}

	// Once per guest VBLANK: the pivot from the frame before, the gate, and the camera now. The
	// matrices are read again at every draw (cheap), as the game may rebuild them in a frame.
	void refresh() {
		const uint64_t vb = h_.time().vblank_count();
		if (vb != vb_) {
			vb_ = vb;
			++st_.frames;
			if (acc_n_) {
				for (int i = 0; i < 3; ++i) pivot_[i] = acc_[i] / double(acc_n_);
				have_pivot_ = true;
			}
			acc_[0] = acc_[1] = acc_[2] = 0;
			acc_n_ = 0;
			const uint32_t dir = rd32(kDirector);
			gate_open_ = gate_ == Gate::kAlways || dir == 1u || dir == 3u || dir == 0xdu;  // round start, fight, K.O.
			if (log_ && (vb % 30 == 0 || dir != last_dir_))
				std::fprintf(stderr, "view_flip vb %llu director %u midpoint %.1f %.1f %.1f pivot %.1f %.1f %.1f gate %d\n",
				             (unsigned long long)vb, dir, pivot_[0], pivot_[1], pivot_[2], piv_used_[0], piv_used_[1],
				             piv_used_[2], gate_open_ ? 1 : 0);
			last_dir_ = dir;
			if (gate_open_) ++st_.frames_active;
		}
		active_ = false;
		if (!gate_open_ || !enabled_) return;
		double v[4][4], s[4][4];
		if (!read_mat(kView, v)) return;
		// R: the half turn about the vertical axis through the pivot: the point of the camera's
		// axis nearest (horizontally) to the fighters' midpoint, so the picture's centre stays
		// where it is and the fighters trade places about it (before the first fighter is seen, no
		// flip: apply only gathers the midpoint).
		const int a = (up_ + 1) % 3, b = (up_ + 2) % 3;
		double piv[3] = {pivot_[0], pivot_[1], pivot_[2]};
		{
			double vi[4][4];
			if (inverse(v, vi)) {
				// The eye (view origin) and the forward direction (view +z) in the world.
				const double e[3] = {vi[3][0], vi[3][1], vi[3][2]};
				std::memcpy(eye_, e, sizeof e);
				const double f[3] = {vi[2][0], vi[2][1], vi[2][2]};
				const double fh = f[a] * f[a] + f[b] * f[b];
				if (fh > 1e-12) {
					const double t = ((pivot_[a] - e[a]) * f[a] + (pivot_[b] - e[b]) * f[b]) / fh;
					piv[a] = e[a] + t * f[a];
					piv[b] = e[b] + t * f[b];
				}
			}
		}
		std::memcpy(piv_used_, piv, sizeof piv);
		double r[4][4] = {};
		r[3][3] = 1;
		r[up_][up_] = 1;
		r[a][a] = -1;
		r[b][b] = -1;
		r[3][a] = 2 * piv[a];
		r[3][b] = 2 * piv[b];
		const uint32_t sa[2] = {kScreen1, kScreen2};
		for (int k = 0; k < 2; ++k) {
			Cand& c = cand_[k];
			c.ok = false;
			double cm[4][4], t[4][4];
			if (!read_mat(sa[k], s)) continue;
			mul(s, v, cm);
			if (!inverse(cm, c.cinv)) continue;
			// The fighters' depth (the pivot's w: the same under the game's camera and the turned one).
			if (k == 0) piv_w_ = cm[0][3] * piv[0] + cm[1][3] * piv[1] + cm[2][3] * piv[2] + cm[3][3];
			mul(r, c.cinv, t);
			mul(cm, t, c.k);
			c.ok = true;
		}
		active_ = cand_[0].ok || cand_[1].ok;
	}

	rt::host::Host& h_;
	Gate gate_;
	int up_ = 1;  // the world's vertical axis (TTT: y)
	bool log_ = false, enabled_ = true;
	double obj_near_ = kObjectNearW;
	double obj_pivot_ = kObjectPivotFrac;  // RT_VIEW_FLIP_OBJ_PIVOT
	double piv_w_ = 0;  // the pivot's depth (w) in this frame
	uint64_t vb_ = ~0ull;
	uint32_t last_dir_ = ~0u;
	bool gate_open_ = false, active_ = false, have_pivot_ = false;
	double pivot_[3] = {0, 0, 0}, acc_[3] = {0, 0, 0}, piv_used_[3] = {0, 0, 0}, eye_[3] = {0, 0, 0};
	uint64_t ghost_vb_ = ~0ull, log_vb_ = ~0ull, grid_dbg_ = 0;
	uint32_t ghost_sets_ = 0;
	uint32_t set_ = 0, fx_obj_ = 0;
	uint32_t sw_player_ = 0;  // render_player_vu's player (O3h)
	int sw_glow_ = 0;         // the glow quads sent so far in this call
	bool sw_in_ = false;
	uint64_t acc_n_ = 0;
	Cand cand_[2];
	Stats st_;
};

}  // namespace rt::boot
