// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt-boot --rollback-bench FROM:TO:DEPTH[:EVERY[:alloc|reuse|ring]] (measurement only, off by default; the
// rollback study). From VBLANK FROM to TO the
// in-process machine snapshot (Host::save_state and rt-boot's parts) is taken after every
// VBLANK's work into a ring of DEPTH + 1 snapshots, as a rollback session would; every EVERY VBLANKs
// (default 4 * DEPTH) the snapshot of DEPTH VBLANKs ago is loaded and those DEPTH VBLANKs run again
// with the same inputs (the replay's position travels with the snapshot), as a rollback after a
// misprediction would. It prints one line per rollback and a summary at the end: the save, the load
// and the re-simulation's wall time. The --state-hash lines of the re-run VBLANKs come twice (they
// must equal their first pass; tools/state_hash_cmp.py on the deduplicated file against a run
// without the bench must find no difference). `alloc`: every save allocates a new snapshot (the earlier
// way) instead of assigning into the ring's old one. `ring`: the incremental ring (Host::save_state_ring, HostConfig::track_ram):
// main RAM by the pages written since the previous snapshot, max(8, DEPTH + 1) snapshots kept.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace rt::boot {

struct RollbackBench {
	uint64_t from = 0, to = 0, depth = 0, every = 0;
	bool reuse = true;
	bool incremental = false;  // O5b: the incremental ring (implies reuse)
	// The run's state.
	uint64_t save_due = 0;  // the VBLANK whose snapshot is due at the next checkpoint outside a handler
	uint64_t target = 0;    // a rollback in progress: re-simulating up to this VBLANK
	uint64_t done = 0;      // the last VBLANK a rollback was started at
	std::chrono::steady_clock::time_point t_load{};
	double resim_save_ms = 0;  // the saves inside the re-simulation in progress
	std::vector<double> save_ms, save_resim_ms, drain_ms, load_ms, resim_ms, resim_net_ms;
	// O5b: the ring's part of each save and load (PageRing's own wall time) and its pages.
	std::vector<double> ring_save_ms, ring_save_pages, ring_load_ms, ring_load_pages;
	size_t ring_page = 0, ring_bytes = 0;
	uint64_t ring_faults = 0, ring_saves = 0;  // the tracker's faults (POSIX) and the ring's saves, at the last save
	const char* ring_method = "";

	bool on() const { return depth != 0; }
	size_t ring() const { return size_t(depth + 1); }
	size_t ring_slots() const { return std::max<size_t>(8, ring()); }

	bool parse(const std::string& v, std::string* why) {
		uint64_t f[4] = {0, 0, 0, 0};
		size_t p = 0;
		int n = 0;
		for (; n < 5 && p <= v.size(); ++n) {
			size_t e = v.find(':', p);
			if (e == std::string::npos) e = v.size();
			const std::string it = v.substr(p, e - p);
			p = e + 1;
			if (n == 4) {
				if (it == "alloc") reuse = false;
				else if (it == "ring") incremental = true;
				else if (it != "reuse") {
					*why = "the fifth field is alloc, reuse or ring";
					return false;
				}
			} else f[n] = std::strtoull(it.c_str(), nullptr, 0);
		}
		from = f[0];
		to = f[1];
		depth = f[2];
		every = f[3] ? f[3] : 4 * depth;
		if (!from || to <= from || !depth || depth > 60 || every <= depth) {
			*why = "want FROM:TO:DEPTH[:EVERY[:alloc|reuse|ring]] with 0 < FROM < TO, 1 <= DEPTH <= 60, EVERY > DEPTH";
			return false;
		}
		return true;
	}
	// At a VBLANK's work: its snapshot is due.
	void on_vblank(uint64_t vb) {
		if (on() && vb >= from && vb <= to) save_due = vb;
	}
	// A rollback is due after this VBLANK's snapshot.
	bool trigger(uint64_t vb) const {
		return on() && target == 0 && vb > done && vb >= from + depth && (vb - from) % every == 0;
	}
	static double ms_since(std::chrono::steady_clock::time_point t) {
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
	}
	static void stats(const char* what, std::vector<double> v, const char* unit = "ms") {
		if (v.empty()) return;
		std::sort(v.begin(), v.end());
		double sum = 0;
		for (double x : v) sum += x;
		auto q = [&](double f) { return v[std::min(v.size() - 1, size_t(f * double(v.size())))]; };
		std::printf("rollback-bench %s n %zu mean %.3f median %.3f p90 %.3f max %.3f %s\n", what, v.size(),
		            sum / double(v.size()), q(0.5), q(0.9), v.back(), unit);
	}
	void summary() const {
		if (!on()) return;
		std::printf("rollback-bench from %llu to %llu depth %llu every %llu %s\n", (unsigned long long)from,
		            (unsigned long long)to, (unsigned long long)depth, (unsigned long long)every,
		            incremental ? "ring" : reuse ? "reuse" : "alloc");
		stats("save", save_ms);
		stats("save_in_resim", save_resim_ms);
		stats("gs_drain_before_load", drain_ms);
		stats("load", load_ms);
		stats("resim_total", resim_ms);
		stats("resim_without_saves", resim_net_ms);
		std::vector<double> per;
		for (double x : resim_net_ms) per.push_back(x / double(depth));
		stats("resim_per_frame", per);
		if (incremental) {
			std::printf("rollback-bench ring method %s page %zu bytes %zu slots %zu saves %llu faults %llu\n", ring_method,
			            ring_page, ring_bytes, ring_slots(), (unsigned long long)ring_saves,
			            (unsigned long long)ring_faults);
			stats("ring_save", ring_save_ms);
			stats("ring_save_pages", ring_save_pages, "pages");
			stats("ring_load", ring_load_ms);
			stats("ring_load_pages", ring_load_pages, "pages");
		}
	}
};

}  // namespace rt::boot
