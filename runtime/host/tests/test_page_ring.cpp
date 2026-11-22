// SPDX-License-Identifier: GPL-3.0-or-later
//
// PageRing tests (O5b): frames of random writes, a snapshot after each, restores of every depth the
// ring holds, compared with whole copies taken at the same points.
#include "rt_host/page_ring.h"
#include "rt_test.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <random>
#include <thread>
#include <vector>

namespace {
using rt::host::PageRing;
using rt::os::WriteTrack;

// One frame: n writes of a few bytes on a hot set of pages, some from a second thread.
void frame(WriteTrack& t, std::mt19937& rng, int n, bool threads) {
	const size_t hot = std::max<size_t>(4, t.pages() / 3);
	auto one = [&t, hot](uint32_t r) {
		const size_t page = r % hot;
		const size_t off = (r >> 8) % (t.page_size() - 8);
		t.data()[page * t.page_size() + off] = uint8_t(r >> 24 | 1);
	};
	std::vector<uint32_t> rs;
	for (int i = 0; i < n; ++i) rs.push_back(uint32_t(rng()));
	if (!threads) {
		for (uint32_t r : rs) one(r);
		return;
	}
	std::thread w([&] {
		for (size_t i = 0; i < rs.size(); i += 2) one(rs[i]);
	});
	for (size_t i = 1; i < rs.size(); i += 2) one(rs[i]);
	w.join();
}

bool same(const WriteTrack& t, const std::vector<uint8_t>& want) {
	return want.size() == t.size() && std::memcmp(t.data(), want.data(), t.size()) == 0;
}

void run(size_t slots, bool threads, uint32_t seed) {
	WriteTrack t(48 * 16384);
	RT_CHECK(t.ok());
	if (!t.ok()) return;
	PageRing ring(t, slots);
	std::mt19937 rng(seed);
	std::map<uint64_t, std::vector<uint8_t>> copy;  // id -> the memory at that snapshot
	std::vector<uint64_t> held;                       // the ids the ring should hold, oldest first
	auto save = [&] {
		const uint64_t id = ring.save();
		copy[id].assign(t.data(), t.data() + t.size());
		held.push_back(id);
		if (held.size() > slots) {
			RT_CHECK(!ring.has(held.front()));  // fell out of the ring
			held.erase(held.begin());
		}
		return id;
	};
	auto back_to = [&](size_t back) {  // restore `back` snapshots before the newest
		const uint64_t to = held[held.size() - 1 - back];
		RT_CHECK(ring.restore(to));
		RT_CHECK(same(t, copy[to]));
		RT_CHECK_EQ(ring.newest(), to);
		for (size_t k = held.size() - back; k < held.size(); ++k) RT_CHECK(!ring.has(held[k]));
		held.resize(held.size() - back);
		return to;
	};
	frame(t, rng, 50, false);
	save();
	RT_CHECK_EQ(ring.stats().full_saves, 1u);
	uint64_t restores = 0;
	for (int f = 0; f < 300; ++f) {
		frame(t, rng, 1 + int(rng() % 40), threads);
		const uint64_t id = save();
		RT_CHECK_EQ(ring.newest(), id);
		for (uint64_t h : held) RT_CHECK(ring.has(h));
		if (f % 7 == 6) {
			// Writes after the last save, then back by 0 .. held - 1 snapshots; the next
			// snapshots follow the restored one (a re-run).
			frame(t, rng, 20, threads);
			back_to(size_t(rng() % held.size()));
			++restores;
		}
	}
	RT_CHECK(restores > 30);
	RT_CHECK_EQ(ring.stats().full_saves, 1u);
	RT_CHECK(ring.stats().pages_saved > 0);
	RT_CHECK(held.front() == 1 || !ring.restore(1));  // long gone
	// The newest twice (no change between), then the oldest of a full ring.
	frame(t, rng, 10, false);
	back_to(0);
	back_to(0);
	for (size_t k = 0; k < slots + 2; ++k) {
		frame(t, rng, 30, false);
		save();
	}
	RT_CHECK_EQ(held.size(), slots);
	frame(t, rng, 30, false);
	const uint64_t oldest = back_to(slots - 1);
	// reset: forgotten; the memory is writable untracked; the next save is whole again.
	ring.reset();
	held.clear();
	RT_CHECK(!ring.has(oldest));
	RT_CHECK(!t.armed());
	frame(t, rng, 30, false);
	const uint64_t again = save();
	RT_CHECK_EQ(ring.stats().full_saves, 2u);
	frame(t, rng, 30, false);
	RT_CHECK(ring.restore(again));
	RT_CHECK(same(t, copy[again]));
}
}  // namespace

RT_TEST(page_ring_round_trip) { run(8, false, 1); }
RT_TEST(page_ring_two_slots) { run(2, false, 2); }
RT_TEST(page_ring_threads) { run(8, true, 3); }

RT_TEST_MAIN()
