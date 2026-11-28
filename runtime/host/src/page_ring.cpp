// SPDX-License-Identifier: GPL-3.0-or-later
//
// PageRing (include/rt_host/page_ring.h): the incremental snapshot ring of O5b.
#include "rt_host/page_ring.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace rt::host {

namespace {
uint64_t ns_since(std::chrono::steady_clock::time_point t) {
	return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t).count());
}
}  // namespace

PageRing::PageRing(rt::os::WriteTrack& track, size_t slots)
    : t_(track), slots_(std::max<size_t>(slots, 2)), page_(track.page_size()) {
	done_.assign(t_.pages(), 0);
}

PageRing::Log PageRing::take_log() {
	if (pool_.empty()) return Log{};
	Log l = std::move(pool_.back());
	pool_.pop_back();
	l.pages.clear();
	return l;
}

void PageRing::give_log(Log&& l) { pool_.push_back(std::move(l)); }

size_t PageRing::bytes() const {
	size_t n = shadow_ ? t_.size() : 0;
	for (const Log& l : logs_) n += l.cap * page_;
	for (const Log& l : pool_) n += l.cap * page_;
	return n;
}

uint64_t PageRing::save() {
	const auto t0 = std::chrono::steady_clock::now();
	uint8_t* mem = t_.data();
	++st_.saves;
	if (ids_.empty()) {
		if (!shadow_) shadow_.reset(new uint8_t[t_.size()]);
		std::memcpy(shadow_.get(), mem, t_.size());
		t_.arm();
		ids_.push_back(++next_id_);
		++st_.full_saves;
		st_.last_save_pages = uint32_t(t_.pages());
		st_.last_save_ns = ns_since(t0);
		return ids_.back();
	}
	t_.collect(&dirty_);
	Log l = take_log();
	if (l.cap < dirty_.size()) {
		l.cap = std::max(dirty_.size(), l.cap * 2);
		l.data.reset(new uint8_t[l.cap * page_]);
	}
	uint8_t* out = l.data.get();
	// A page written but as at the previous snapshot (the same values written again, or reported
	// without a write: WriteTrack's hot pages) needs no copy: its content there is its content now,
	// which a restore finds in a later interval's log or in the shadow.
	l.pages.clear();
	size_t logged = 0;
	for (uint32_t p : dirty_) {
		uint8_t* s = shadow_.get() + size_t(p) * page_;
		const uint8_t* m = mem + size_t(p) * page_;
		if (std::memcmp(s, m, page_) == 0) continue;
		std::memcpy(out, s, page_);
		std::memcpy(s, m, page_);
		out += page_;
		l.pages.push_back(p);
		++logged;
	}
	logs_.push_back(std::move(l));
	ids_.push_back(++next_id_);
	while (ids_.size() > slots_) {
		ids_.pop_front();
		give_log(std::move(logs_.front()));
		logs_.pop_front();
	}
	st_.pages_saved += logged;
	st_.last_save_pages = uint32_t(logged);
	st_.last_save_ns = ns_since(t0);
	return ids_.back();
}

bool PageRing::has(uint64_t id) const { return std::find(ids_.begin(), ids_.end(), id) != ids_.end(); }

bool PageRing::restore(uint64_t id) {
	const auto it = std::find(ids_.begin(), ids_.end(), id);
	if (it == ids_.end()) return false;
	const auto t0 = std::chrono::steady_clock::now();
	const size_t i = size_t(it - ids_.begin());
	uint8_t* mem = t_.data();
	uint8_t* sh = shadow_.get();
	t_.collect(&dirty_);  // written since the newest snapshot
	t_.disarm();          // the writes below are not the guest's
	touched_.clear();
	// Oldest log first: a page's first copy after the target is its content there.
	for (size_t j = i; j < logs_.size(); ++j) {
		const Log& l = logs_[j];
		const uint8_t* src = l.data.get();
		for (uint32_t p : l.pages) {
			if (!done_[p]) {
				done_[p] = 1;
				touched_.push_back(p);
				std::memcpy(mem + size_t(p) * page_, src, page_);
				std::memcpy(sh + size_t(p) * page_, src, page_);
			}
			src += page_;
		}
	}
	// Written only since the newest snapshot: the shadow holds them as at the target too.
	for (uint32_t p : dirty_) {
		if (done_[p]) continue;
		done_[p] = 1;
		touched_.push_back(p);
		std::memcpy(mem + size_t(p) * page_, sh + size_t(p) * page_, page_);
	}
	for (uint32_t p : touched_) done_[p] = 0;
	st_.restored_frames += logs_.size() - i;
	while (logs_.size() > i) {
		give_log(std::move(logs_.back()));
		logs_.pop_back();
	}
	ids_.resize(i + 1);
	t_.arm();
	++st_.restores;
	st_.pages_restored += touched_.size();
	st_.last_restore_pages = uint32_t(touched_.size());
	st_.last_restore_ns = ns_since(t0);
	return true;
}

void PageRing::reset() {
	t_.disarm();
	while (!logs_.empty()) {
		give_log(std::move(logs_.back()));
		logs_.pop_back();
	}
	ids_.clear();
}

}  // namespace rt::host
