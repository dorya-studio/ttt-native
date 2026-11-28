// SPDX-License-Identifier: GPL-3.0-or-later
//
// bgm_host.h on synthetic ADPCM sectors (no game data): the host player's music equals the guest limb's
// BGM bus sample for sample when nothing stalls (type 1 with its loop, type 2), it goes on while nothing
// is followed (a stalled simulation), a stop fades out; the device mix fades at a gap instead of stepping.
#include "bgm_host.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "rt_test.h"

using rt::boot::AudioMix;
using rt::boot::BgmHost;
using rt::boot::BgmState;

namespace {

// A sector of valid ADPCM blocks (filters 0-4), different for every LSN.
void make_sector(uint32_t lsn, uint8_t *out) {
	uint32_t x = lsn * 2654435761u + 12345u;
	for (uint32_t b = 0; b < 2048; b += 16) {
		x = x * 1664525u + 1013904223u;
		out[b] = static_cast<uint8_t>(((x >> 8) % 5) << 4 | ((x >> 16) % 10 + 2));
		out[b + 1] = 0;
		for (int i = 2; i < 16; ++i) {
			x = x * 1664525u + 1013904223u;
			out[b + i] = static_cast<uint8_t>(x >> 24);
		}
	}
}

bool read_fn(uint32_t lsn, uint32_t n, uint8_t *out) {
	for (uint32_t k = 0; k < n; ++k) make_sector(lsn + k, out + 2048u * k);
	return true;
}

// The guest side as rt_rspu2's audio_tick refills it: 0x40 sectors while less than a second is queued,
// back to the loop point at the end.
struct GuestStream {
	rt::spu2::Spu2 spu;
	uint32_t lsn = 0, left = 0, loop_lsn = 0, loop_left = 0;
	bool active = false;
	void start(uint32_t first, uint32_t n, uint32_t loop_off, int16_t vol) {
		spu.stream_clear();
		lsn = first;
		left = n;
		loop_lsn = first + loop_off;
		loop_left = n - loop_off;
		active = true;
		spu.stream_set(rt::spu2::kPitch441, vol, vol, 0x400, false);
	}
	void tick() {
		std::vector<uint8_t> b;
		for (int g = 0; g < 4 && active && spu.stream_queued() < 44100; ++g) {
			if (left == 0) {
				lsn = loop_lsn;
				left = loop_left;
			}
			const uint32_t n = std::min<uint32_t>(left, 0x40);
			b.resize(size_t(n) * 2048);
			read_fn(lsn, n, b.data());
			spu.stream_push(b);
			lsn += n;
			left -= n;
		}
	}
};

BgmState type1(uint64_t epoch, uint32_t first, uint32_t n, uint32_t loop_off, int16_t vol) {
	BgmState s;
	s.own = true;
	s.v.epoch = epoch;
	s.v.track = 4;
	s.v.type = 1;
	s.v.active = true;
	s.v.loop = true;
	s.v.first_lsn = first;
	s.v.sectors = n;
	s.v.loop_lsn = first + loop_off;
	s.v.loop_sectors = n - loop_off;
	s.v.left = n;
	s.v.vol = vol;
	return s;
}

constexpr size_t kVb = 800;  // device frames a VBLANK (about)

}  // namespace

// No stall: the host's music is the guest's BGM bus, across the loop point and a volume change.
RT_TEST(type1_matches_guest_bus) {
	GuestStream g;
	BgmHost h(read_fn, false);
	g.start(1000, 150, 40, 0x3000);  // 150 sectors (about 6 s), looping from sector 40
	BgmState s = type1(1, 1000, 150, 40, 0x3000);
	std::vector<int16_t> full(2 * kVb), bus(2 * kVb), rest(2 * kVb), host(2 * kVb);
	rt::spu2::Spu2::Split sp;
	sp.rest = rest.data();
	sp.bus = bus.data();
	sp.stream = true;
	bool sounds = false;
	for (int vb = 0; vb < 900; ++vb) {  // 15 s: two loops
		g.tick();
		if (vb == 300) {
			s.v.vol = 0x1800;
			g.spu.stream_set(rt::spu2::kPitch441, 0x1800, 0x1800, 0x400, false);
		}
		s.vb = uint64_t(vb);
		h.follow(s, nullptr);
		g.spu.render(full.data(), kVb, &sp);
		while (h.pump()) {
		}
		h.render(host.data(), kVb);
		RT_CHECK(host == bus);
		for (int16_t v : host) sounds |= v != 0;
	}
	RT_CHECK(sounds);
	RT_CHECK(h.stats().loops >= 2);
	RT_CHECK_EQ(h.stats().underruns, 0u);
	RT_CHECK_EQ(h.position(), g.spu.stats().stream_frames);
}

// The simulation stalls (nothing followed for 3 s): the worker keeps the music going without a gap.
RT_TEST(type1_plays_through_a_stall) {
	BgmHost h(read_fn, true);
	h.follow(type1(1, 500, 400, 0, 0x3000), nullptr);
	std::vector<int16_t> out(2 * kVb);
	uint64_t silent_runs = 0;
	for (int vb = 0; vb < 180; ++vb) {
		h.render(out.data(), kVb);
		bool any = false;
		for (int16_t v : out) any |= v != 0;
		if (!any) ++silent_runs;
		// (the device's pace: the worker has time to read)
		if (vb % 20 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	RT_CHECK_EQ(silent_runs, 0u);
	RT_CHECK_EQ(h.stats().underruns, 0u);
	RT_CHECK(h.position() > 170u * 735u);
}

// A stop by command fades out over kRampFrames; a new epoch starts the next track at once.
RT_TEST(stop_fades_and_restart) {
	BgmHost h(read_fn, false);
	BgmState s = type1(1, 500, 400, 0, 0x3FFF);
	h.follow(s, nullptr);
	std::vector<int16_t> out(2 * kVb);
	h.render(out.data(), kVb);
	s.v.active = false;
	s.v.left = 300;
	h.follow(s, nullptr);
	RT_CHECK(h.playing());
	h.render(out.data(), kVb);
	for (size_t i = BgmHost::kRampFrames; i < kVb; ++i) RT_CHECK(out[2 * i] == 0 && out[2 * i + 1] == 0);
	RT_CHECK(!h.playing());
	RT_CHECK_EQ(h.stats().stops, 1u);
	h.follow(type1(2, 900, 100, 0, 0x3FFF), nullptr);
	RT_CHECK(h.playing());
	RT_CHECK_EQ(h.epoch(), 2u);
	// Not the host's (--bgm-host off when it began): nothing plays.
	BgmState o = type1(3, 900, 100, 0, 0x3FFF);
	o.own = false;
	h.follow(o, nullptr);
	h.render(out.data(), kVb);
	h.render(out.data(), kVb);
	RT_CHECK(!h.playing());
}

// Type 2: the two halves in SPU2 RAM on voices 22/23 of core 0, copied from the guest's RAM at the start.
RT_TEST(type2_matches_guest_voices) {
	rt::spu2::Spu2 g;
	std::vector<uint8_t> blocks(16 * 64);
	for (uint32_t b = 0; b < 64; ++b) {
		std::vector<uint8_t> sec(2048);
		make_sector(b, sec.data());
		std::memcpy(&blocks[16 * b], sec.data(), 16);
		blocks[16 * b + 1] = b == 0 ? 4 : (b == 63 ? 3 : 0);  // loop start, loop end + repeat
	}
	g.write_ram(0x128040, blocks);
	g.write_ram(0x18a290, blocks);
	rt::spu2::VoiceAttr a;
	a.mask = 0xFF93u;
	a.pitch = rt::spu2::kPitch441;
	a.a_mode = 1;
	a.s_mode = 1;
	a.r_mode = 3;
	a.rr = 3;
	a.sl = 0xF;
	a.voice = 1u << 22;
	a.addr = 0x128040;
	a.vol_l = 0x2000;
	g.set_voice_attr(0, a);
	a.voice = 1u << 23;
	a.addr = 0x18a290;
	a.vol_l = 0;
	a.vol_r = 0x2000;
	g.set_voice_attr(0, a);
	g.key_on(0, rt::rspu2::kBgmVoices);
	BgmState s;
	s.own = true;
	s.v.epoch = 1;
	s.v.type = 2;
	s.v.active = true;
	s.v.loop = true;
	for (uint32_t k = 0; k < 2; ++k) {
		const auto &v = g.voice(0, 22 + k);
		s.voice[k] = {v.ssa, v.pitch, v.env.r1, v.env.r2, v.vol_l, v.vol_r};
	}
	BgmHost h(read_fn, false);
	h.follow(s, g.ram());
	std::vector<int16_t> full(2 * kVb), bus(2 * kVb), host(2 * kVb);
	rt::spu2::Spu2::Split sp;
	sp.bus = bus.data();
	sp.voices0 = rt::rspu2::kBgmVoices;
	for (int vb = 0; vb < 120; ++vb) {
		g.render(full.data(), kVb, &sp);
		h.render(host.data(), kVb);
		RT_CHECK(host == bus);
	}
	// Stopped: both key the voices off; the releases match too.
	g.key_off(0, rt::rspu2::kBgmVoices);
	s.v.active = false;
	h.follow(s, g.ram());
	for (int vb = 0; vb < 30; ++vb) {
		g.render(full.data(), kVb, &sp);
		h.render(host.data(), kVb);
		RT_CHECK(host == bus);
	}
	RT_CHECK(!h.playing());
}

// The device ring: a gap fades instead of stepping (the largest step between neighbouring samples stays
// small), the samples after it fade in, padded silence fades the queued tail first; the host's BGM adds in.
RT_TEST(mix_fades_at_gaps) {
	AudioMix m;
	std::vector<int16_t> c(2 * kVb, 12000), out(2 * 3000);
	m.push(c.data(), kVb);
	m.pull(out.data(), 3000);  // 800 frames, then dry
	int max_step = 0;
	for (size_t i = 1; i < 3000; ++i) max_step = std::max(max_step, std::abs(out[2 * i] - out[2 * (i - 1)]));
	RT_CHECK(max_step <= 12000 / int(AudioMix::kFade) * 2 + 700);  // (the fade-in at the start, the decay)
	RT_CHECK_EQ(out[2 * 2999], 0);
	RT_CHECK_EQ(m.stats().underruns, 1u);
	// Back: fades in.
	m.push(c.data(), kVb);
	m.pull(out.data(), 200);
	RT_CHECK(out[0] < 12000 / 8);
	RT_CHECK_EQ(out[2 * 150], 12000);
	// Padding: the queued tail fades out, the samples after the silence fade in.
	m.push(c.data(), 300);
	m.pad(500);
	m.push(c.data(), 300);
	std::vector<int16_t> p(2 * 1700);
	m.pull(p.data(), 1700);  // 600 left of the first push, 300, 500 of silence, 300
	max_step = 0;
	for (size_t i = 1; i < 1700; ++i) max_step = std::max(max_step, std::abs(p[2 * i] - p[2 * (i - 1)]));
	RT_CHECK(max_step <= 12000 / int(AudioMix::kFade) + 2);
	RT_CHECK_EQ(m.stats().pads, 1u);
	// With the host's BGM.
	BgmHost h(read_fn, false);
	h.follow(type1(1, 500, 400, 0, 0x3000), nullptr);
	m.set_bgm(&h);
	m.push(c.data(), kVb);
	m.pull(out.data(), kVb);
	bool differs = false;
	for (size_t i = 200; i < kVb; ++i) differs |= out[2 * i] != 12000;
	RT_CHECK(differs);
}

RT_TEST_MAIN()
