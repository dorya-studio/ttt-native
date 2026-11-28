// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_os WriteTrack tests: the pages written are reported once, by any thread, and nothing
// while disarmed.
#include "rt_os/write_track.h"
#include "rt_test.h"

#include <string>
#include <thread>
#include <vector>

namespace {
using rt::os::WriteTrack;

std::vector<uint32_t> collect(WriteTrack& t) {
	std::vector<uint32_t> v;
	t.collect(&v);
	return v;
}
}  // namespace

RT_TEST(reports_written_pages) {
	WriteTrack t(1000);  // rounded up to one page
	RT_CHECK(t.ok());
	if (!t.ok()) return;
	RT_CHECK_EQ(t.size(), t.page_size());
	WriteTrack w(16 * t.page_size());
	RT_CHECK(w.ok() && w.pages() == 16);
	RT_CHECK_EQ(w.data()[5], 0u);
	RT_CHECK(w.arm());
	RT_CHECK(collect(w).empty());
	const size_t ps = w.page_size();
	w.data()[0] = 1;
	w.data()[3 * ps + 7] = 2;
	w.data()[3 * ps + 9] = 3;
	w.data()[15 * ps + ps - 1] = 4;
	const std::vector<uint32_t> d = collect(w);
	RT_CHECK_EQ(d.size(), 3u);
	if (d.size() == 3) {
		RT_CHECK_EQ(d[0], 0u);
		RT_CHECK_EQ(d[1], 3u);
		RT_CHECK_EQ(d[2], 15u);
	}
	RT_CHECK(collect(w).empty());  // clean again
	RT_CHECK_EQ(w.data()[3 * ps + 9], 3u);
	w.data()[3 * ps] = 5;  // tracked again after the collect
	const std::vector<uint32_t> e = collect(w);
	RT_CHECK(e.size() == 1 && e[0] == 3);
	// Reads are not writes.
	unsigned sum = 0;
	for (size_t i = 0; i < w.size(); i += 64) sum += w.data()[i];
	RT_CHECK(sum > 0);
	RT_CHECK(collect(w).empty());
}

RT_TEST(other_threads_seen) {
	WriteTrack w(8 * 65536);
	RT_CHECK(w.ok() && w.arm());
	if (!w.ok()) return;
	const size_t ps = w.page_size();
	std::thread a([&] {
		for (size_t p = 0; p < w.pages(); p += 2) w.data()[p * ps + 1] = uint8_t(p);
	});
	std::thread b([&] {
		for (size_t p = 0; p < w.pages(); p += 2) w.data()[p * ps + 2] = uint8_t(p + 1);  // the same pages at once
	});
	a.join();
	b.join();
	const std::vector<uint32_t> d = collect(w);
	RT_CHECK_EQ(d.size(), (w.pages() + 1) / 2);
	for (size_t i = 0; i < d.size(); ++i) RT_CHECK_EQ(d[i], 2 * i);
	for (size_t p = 0; p < w.pages(); p += 2) {
		RT_CHECK_EQ(w.data()[p * ps + 1], uint8_t(p));
		RT_CHECK_EQ(w.data()[p * ps + 2], uint8_t(p + 1));
	}
}

RT_TEST(disarmed_records_nothing) {
	WriteTrack w(4 * 16384);
	RT_CHECK(w.ok() && w.arm());
	if (!w.ok()) return;
	w.data()[0] = 1;
	w.disarm();
	RT_CHECK(!w.armed());
	w.data()[w.size() - 1] = 2;  // writable, not recorded
	RT_CHECK(collect(w).empty());
	RT_CHECK(w.arm());  // every page clean
	RT_CHECK(collect(w).empty());
	w.data()[w.size() - 1] = 3;
	const std::vector<uint32_t> d = collect(w);
	RT_CHECK(d.size() == 1 && d[0] == w.pages() - 1);
	RT_CHECK(std::string(WriteTrack::method()).size() > 0);
}

// POSIX: a page written in three collects in a row turns hot (writable, reported in every collect);
// the hot pages are tracked again every 240 collects. Windows: no hot pages (the write watch has no faults).
RT_TEST(hot_pages_reported_always) {
	WriteTrack w(8 * 16384);
	RT_CHECK(w.ok() && w.arm());
	if (!w.ok()) return;
	const size_t ps = w.page_size();
	const bool posix = std::string(WriteTrack::method()) == "protect";
	for (int k = 0; k < 3; ++k) {
		w.data()[2 * ps] = uint8_t(k);
		const std::vector<uint32_t> d = collect(w);
		RT_CHECK(d.size() == 1 && d[0] == 2);
	}
	// Not written: reported all the same while hot (POSIX), not at all on Windows.
	const std::vector<uint32_t> e = collect(w);
	RT_CHECK_EQ(e.size(), posix ? 1u : 0u);
	// Every written page is still reported, the hot one with the others; re-arming keeps it.
	w.data()[2 * ps + 1] = 9;
	w.data()[5 * ps] = 1;
	RT_CHECK(w.arm());
	w.data()[2 * ps + 2] = 9;
	w.data()[6 * ps] = 1;
	const std::vector<uint32_t> f = collect(w);
	RT_CHECK(f.size() == 2 && f[0] == 2 && f[1] == 6);
	// The recheck: within 240 collects the page is tracked again and, unwritten, no longer reported.
	size_t last = 1;
	for (int k = 0; k < 300; ++k) last = collect(w).size();
	RT_CHECK_EQ(last, 0u);
	w.data()[2 * ps] = 1;  // tracked by its fault again
	const std::vector<uint32_t> g = collect(w);
	RT_CHECK(g.size() == 1 && g[0] == 2);
}

RT_TEST(two_at_once) {
	WriteTrack a(2 * 16384), b(2 * 16384);
	RT_CHECK(a.ok() && b.ok() && a.arm() && b.arm());
	if (!a.ok() || !b.ok()) return;
	b.data()[b.size() - 1] = 1;
	RT_CHECK(collect(a).empty());
	const std::vector<uint32_t> d = collect(b);
	RT_CHECK(d.size() == 1 && d[0] == b.pages() - 1);
}

RT_TEST_MAIN()
