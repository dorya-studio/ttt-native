// SPDX-License-Identifier: GPL-3.0-or-later
//
// PageRing: a ring of snapshots of one
// block of tracked memory (rt::os::WriteTrack) kept by pages. A shadow copy holds the memory as at
// the newest snapshot; a save takes the pages written since (the tracker's list), puts their
// shadow contents (as at the previous snapshot) into that interval's undo log and copies the new
// contents into the shadow. A restore to an older snapshot writes back, for every page written
// since it, its oldest undo-log copy after it (or the shadow's, for pages written only since the
// newest snapshot), into the memory and the shadow; the snapshots after it are dropped.
//
// Saves and restores need the memory quiet (no other thread writing it; WriteTrack).
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

#include "rt_os/write_track.h"

namespace rt::host {

class PageRing {
public:
	// slots: the snapshots kept (at least 2). The tracker must outlive the ring.
	PageRing(rt::os::WriteTrack& track, size_t slots);
	PageRing(const PageRing&) = delete;
	PageRing& operator=(const PageRing&) = delete;

	size_t slots() const { return slots_; }
	// The memory now as the newest snapshot; its id (> 0, increasing). The first save (after the
	// construction or reset()) copies everything into the shadow and arms the tracker.
	uint64_t save();
	bool has(uint64_t id) const;
	uint64_t newest() const { return ids_.empty() ? 0 : ids_.back(); }
	// The memory as at snapshot id; the snapshots after it are dropped (id is the newest then).
	// False, nothing changed, when the ring does not hold id.
	bool restore(uint64_t id);
	// Every snapshot forgotten, the tracker disarmed (the memory may be written freely, e.g. a
	// whole-machine load); the next save starts again with a whole copy.
	void reset();

	struct Stats {
		uint64_t saves = 0, full_saves = 0, pages_saved = 0, restores = 0, pages_restored = 0, restored_frames = 0;
		uint32_t last_save_pages = 0, last_restore_pages = 0;
		uint64_t last_save_ns = 0, last_restore_ns = 0;  // wall time of the last save and restore
	};
	const Stats& stats() const { return st_; }
	size_t page_size() const { return page_; }
	// Bytes held: the shadow and the undo logs' buffers.
	size_t bytes() const;

private:
	struct Log {
		std::vector<uint32_t> pages;
		std::unique_ptr<uint8_t[]> data;  // pages.size() pages, in order
		size_t cap = 0;                   // pages data can hold
	};
	Log take_log();
	void give_log(Log&& l);

	rt::os::WriteTrack& t_;
	size_t slots_, page_;
	std::unique_ptr<uint8_t[]> shadow_;
	std::deque<uint64_t> ids_;  // oldest first
	std::deque<Log> logs_;      // logs_[i]: the pages written between ids_[i] and ids_[i + 1], as at ids_[i]
	std::vector<Log> pool_;
	std::vector<uint32_t> dirty_, touched_;
	std::vector<uint8_t> done_;
	uint64_t next_id_ = 0;
	Stats st_;
};

}  // namespace rt::host
