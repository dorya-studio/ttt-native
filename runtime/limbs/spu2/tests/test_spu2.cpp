// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_spu2 tests: hand-made ADPCM blocks and voice attributes only (no game data).

#include "rt_spu2/spu2.h"
#include "rt_test.h"

#include <cstring>
#include <vector>

using namespace rt::spu2;

namespace {

// A block of 28 samples of the nibble n, filter 0, the given shift and flags.
void block(uint8_t *b, uint8_t nib, uint8_t shift, uint8_t flags, uint8_t filter = 0) {
	b[0] = static_cast<uint8_t>((filter << 4) | shift);
	b[1] = flags;
	for (int i = 2; i < 16; ++i) b[i] = static_cast<uint8_t>((nib << 4) | nib);
}

void put16(uint8_t *p, uint16_t v) {
	p[0] = uint8_t(v);
	p[1] = uint8_t(v >> 8);
}
void put32(uint8_t *p, uint32_t v) {
	for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}

// A playing voice: fastest attack, full sustain, the given pitch.
VoiceAttr play_attr(uint32_t voice_mask, uint32_t addr, uint16_t pitch) {
	VoiceAttr a;
	a.voice = voice_mask;
	a.mask = attr::VolL | attr::VolR | attr::Pitch | attr::Wdsa | attr::Adsr1 | attr::Adsr2;
	a.vol_l = 0x3FFF;
	a.vol_r = 0x1FFF;
	a.pitch = pitch;
	a.addr = addr;
	a.adsr1 = 0x000F; // attack shift 0 step 0, sustain level 15
	a.adsr2 = 0x0000; // sustain linear increase rate 0 (hold), release shift 0
	return a;
}

} // namespace

RT_TEST(adpcm_decode) {
	uint8_t b[16];
	block(b, 1, 0, 0); // nibble 1, shift 16 - 16 = 0: 0x10000000 >> 16 = 0x1000
	int16_t out[28];
	int32_t p1 = 0, p2 = 0;
	decode_block(b, out, p1, p2);
	RT_CHECK_EQ(out[0], 0x1000);
	RT_CHECK_EQ(out[27], 0x1000);
	block(b, 0xF, 12, 0); // nibble -1, shift 28: -1
	decode_block(b, out, p1, p2);
	RT_CHECK_EQ(out[0], -1);
	// filter 1 (60/64 of the previous sample) from prev1 = 0x1000, nibble 0
	block(b, 0, 0, 0, 1);
	p1 = 0x1000;
	p2 = 0;
	decode_block(b, out, p1, p2);
	RT_CHECK_EQ(out[0], (60 * 0x1000 + 32) >> 6);
	RT_CHECK(out[27] < out[0] && out[27] > 0);
}

RT_TEST(adsr_attack_release) {
	Adsr e;
	e.r1 = 0x000F; // attack shift 0 step 0: +7 << 11 per tick
	e.r2 = 0x001F; // release linear, shift 31: slowest
	e.phase = Adsr::Attack;
	for (int i = 0; i < 3; ++i) e.step();
	RT_CHECK_EQ(int(e.phase), int(Adsr::Decay));
	RT_CHECK_EQ(e.value, 0x7FFF);
	// decay to sustain level 15 ((15 + 1) << 11 = 0x8000) is immediate
	e.step();
	RT_CHECK_EQ(int(e.phase), int(Adsr::Sustain));
	e.r2 = 0x0000; // release shift 0: fast
	e.phase = Adsr::Release;
	int n = 0;
	while (e.step() && n < 100) ++n;
	RT_CHECK_EQ(int(e.phase), int(Adsr::Stopped));
	RT_CHECK(n < 100);
}

RT_TEST(voice_plays_and_loops) {
	Spu2 s;
	std::vector<uint8_t> w(64);
	block(w.data(), 1, 0, 4);       // loop start
	block(w.data() + 16, 1, 0, 0);
	block(w.data() + 32, 1, 0, 3);  // loop end + repeat
	s.write_ram(0x5000, w);
	s.set_voice_attr(1, play_attr(1u << 3, 0x5000, 0x1000));
	s.key_on(1, 1u << 3);
	RT_CHECK_EQ(s.active_mask(1), 1u << 3);
	std::vector<int16_t> out(2 * 400);
	s.render(out.data(), 400); // 400 samples > 84: the loop must repeat
	RT_CHECK_EQ(s.active_mask(1), 1u << 3);
	RT_CHECK(out[2 * 399] > 0x800);           // left: sample 0x1000 at full volume, env 0x7fff
	RT_CHECK(out[2 * 399 + 1] < out[2 * 399]); // right at half volume
	RT_CHECK(s.voice(1, 3).nax >= 0x5000 && s.voice(1, 3).nax < 0x5030);
	s.key_off(1, 1u << 3);
	s.render(out.data(), 400);
	RT_CHECK_EQ(s.active_mask(1), 0u);
	RT_CHECK_EQ(s.stats().key_ons, 1u);
}

RT_TEST(voice_end_stops) {
	Spu2 s;
	std::vector<uint8_t> w(32);
	block(w.data(), 1, 0, 0);
	block(w.data() + 16, 1, 0, 1); // end without repeat
	s.write_ram(0x6000, w);
	s.set_voice_attr(0, play_attr(1u, 0x6000, 0x1000));
	s.key_on(0, 1u);
	std::vector<int16_t> out(2 * 200);
	s.render(out.data(), 200);
	RT_CHECK_EQ(s.active_mask(0), 0u);
	RT_CHECK_EQ(out[2 * 199], 0);
}

// libspu2's key status (0x6418): keyed and sounding 1, keyed after the sample's end 3, released
// with the envelope still up 2, off 0; a key-on over a sounding voice counts as a restart.
RT_TEST(voice_key_status) {
	Spu2 s;
	std::vector<uint8_t> w(64);
	block(w.data(), 1, 0, 4);
	block(w.data() + 16, 1, 0, 0);
	block(w.data() + 32, 1, 0, 3); // loops
	block(w.data() + 48, 1, 0, 1); // a one-block sound that ends
	s.write_ram(0x5000, w);
	RT_CHECK_EQ(s.key_status(1, 3), 0);
	s.set_voice_attr(1, play_attr(1u << 3, 0x5000, 0x1000));
	s.key_on(1, 1u << 3);
	RT_CHECK_EQ(s.key_status(1, 3), 1); // keyed, in its attack (ENVX 0 until the first sample)
	std::vector<int16_t> out(2 * 100);
	s.render(out.data(), 100);
	RT_CHECK_EQ(s.key_status(1, 3), 1);
	s.key_on(1, 1u << 3);
	RT_CHECK_EQ(s.stats().restarts, 1u);
	s.render(out.data(), 100);
	VoiceAttr slow = play_attr(1u << 3, 0x5000, 0x1000);
	slow.adsr2 = 0x001F; // the slowest release: still sounding after a few samples
	s.set_voice_attr(1, slow);
	s.key_off(1, 1u << 3);
	s.render(out.data(), 4);
	RT_CHECK_EQ(s.key_status(1, 3), 2);
	RT_CHECK_EQ(s.keyed_mask(1), 0u);
	s.set_voice_attr(1, play_attr(1u << 4, 0x5030, 0x1000));
	s.key_on(1, 1u << 4);
	s.render(out.data(), 100);
	RT_CHECK_EQ(s.key_status(1, 4), 3); // the sample ended; libspu2 still has its key-on bit
	RT_CHECK_EQ(s.stats().key_ons_by_voice[1][4], 1u);
	RT_CHECK_EQ(s.key_status(0, 4), 0);
}

RT_TEST(voice_attr_parse) {
	uint8_t p[64] = {};
	put32(p + 0, 0x400000);
	put32(p + 4, 0xFF93);
	put16(p + 8, 0x1234);
	put16(p + 10, 0x0567);
	put16(p + 20, 0x0EB3);
	put32(p + 28, 0x1EE000);
	put32(p + 36, 1);
	put32(p + 40, 1);
	put32(p + 44, 3);
	put16(p + 54, 3);
	put16(p + 56, 0xF);
	const VoiceAttr a = VoiceAttr::parse(p);
	RT_CHECK_EQ(a.voice, 0x400000u);
	RT_CHECK_EQ(a.vol_l, 0x1234);
	RT_CHECK_EQ(a.pitch, 0x0EB3);
	RT_CHECK_EQ(a.addr, 0x1EE000u);
	RT_CHECK_EQ(a.r_mode, 3);
	Spu2 s;
	s.set_voice_attr(0, a);
	const Voice &v = s.voice(0, 22);
	RT_CHECK_EQ(v.pitch, 0x0EB3);
	RT_CHECK_EQ(v.ssa, 0x1EE000u);
	RT_CHECK_EQ(v.env.r1 & 0xF, 0xF);           // sustain level
	RT_CHECK_EQ(v.env.r2 & 0x1F, 3);            // release rate
	RT_CHECK_EQ(v.env.r2 & 0x4000, 0);          // sustain increase
	RT_CHECK_EQ(s.voice(0, 21).pitch, 0);       // other voices untouched
}

RT_TEST(stream_interleave_and_rate) {
	Spu2 s;
	s.stream_set(kPitch441, 0x3FFF, 0x3FFF, 0x400);
	// one L/R pair: left blocks nibble 1 (0x1000), right nibble -1 at shift 16 (-0x1000)
	std::vector<uint8_t> d(0x800);
	for (uint32_t b = 0; b < 0x400; b += 16) {
		block(d.data() + b, 1, 0, 0);
		block(d.data() + 0x400 + b, 0xF, 0, 0);
	}
	s.stream_push(std::span<const uint8_t>(d.data(), 0x500)); // a partial pair waits
	RT_CHECK_EQ(s.stream_queued(), 0u);
	s.stream_push(std::span<const uint8_t>(d.data() + 0x500, 0x300));
	RT_CHECK_EQ(s.stream_queued(), 64u * 28u);
	std::vector<int16_t> out(2 * 1000);
	s.render(out.data(), 1000);
	RT_CHECK(out[2 * 500] > 0x800);
	RT_CHECK(out[2 * 500 + 1] < -0x800);
	// 1000 output frames at 44.1/48 consume about 919 stream frames
	const uint64_t used = s.stats().stream_frames;
	RT_CHECK(used >= 915 && used <= 922);
	RT_CHECK(s.rms(0) > 1000.0);
}

// The snapshot copies: an assignment copies the RAM only when its content changed (SnapBytes), and it
// carries every write, through write_ram() or the writable ram() pointer.
RT_TEST(snapshot_copies_ram_when_changed) {
	using rt::spu2::Spu2;
	Spu2 live;
	const uint8_t a[4] = {1, 2, 3, 4};
	live.write_ram(0x100, a);
	Spu2 snap(live);
	RT_CHECK(snap.ram()[0x101] == 2);
	const uint8_t b[2] = {9, 9};
	live.write_ram(0x100, b);
	snap = live;
	RT_CHECK(static_cast<const Spu2 &>(snap).ram()[0x100] == 9);
	live.ram()[0x200] = 7;  // a write through the pointer
	snap = live;
	RT_CHECK(static_cast<const Spu2 &>(snap).ram()[0x200] == 7);
	Spu2 other(live);  // back: the old content comes back with the assignment
	live.write_ram(0x100, a);
	live = other;
	RT_CHECK(static_cast<const Spu2 &>(live).ram()[0x100] == 9);
	// The same content (the same number): nothing to copy, the bytes equal.
	snap = live;
	RT_CHECK(std::memcmp(static_cast<const Spu2 &>(snap).ram(), static_cast<const Spu2 &>(live).ram(),
	                     rt::spu2::kRamBytes) == 0);
	// Diagnostics: a copy holds them, an assignment keeps the target's.
	rt::spu2::SnapDiag<int> d1, d2;
	d1.v = 5;
	rt::spu2::SnapDiag<int> d3(d1);
	d2 = d1;
	RT_CHECK(d3.v == 5 && d2.v == 0);
}

// The split render (rt-boot's host BGM player): the full mix equals the render without a split, sample for
// sample, and the bus plus the rest sum to it (no clipping here); the state advances the same.
RT_TEST(render_split_sums) {
	auto setup = [](Spu2 &s) {
		std::vector<uint8_t> w(64);
		block(w.data(), 1, 0, 4);
		block(w.data() + 16, 2, 1, 0);
		block(w.data() + 32, 3, 2, 3);
		s.write_ram(0x5000, w);
		s.set_voice_attr(1, play_attr(1u << 3, 0x5000, 0x0E00));      // an effect on core 1
		s.set_voice_attr(0, play_attr(1u << 22 | 1u << 23, 0x5000, 0x0EB3)); // the resident BGM voices
		s.key_on(1, 1u << 3);
		s.key_on(0, 1u << 22 | 1u << 23);
		s.stream_set(kPitch441, 0x2000, 0x1800, 0x400);
		std::vector<uint8_t> d(0x1000);
		for (uint32_t b = 0; b < 0x1000; b += 16) block(d.data() + b, uint8_t((b >> 4) & 7), 2, 0, uint8_t((b >> 6) % 5));
		s.stream_push(d);
	};
	Spu2 a, b;
	setup(a);
	setup(b);
	const size_t n = 3000;
	std::vector<int16_t> oa(2 * n), ob(2 * n), rest(2 * n), bus(2 * n);
	a.render(oa.data(), n);
	Spu2::Split sp;
	sp.rest = rest.data();
	sp.bus = bus.data();
	sp.stream = true;
	sp.voices0 = 1u << 22 | 1u << 23;
	b.render(ob.data(), n, &sp);
	RT_CHECK(oa == ob);
	bool bus_sounds = false, rest_sounds = false;
	for (size_t i = 0; i < 2 * n; ++i) {
		RT_CHECK_EQ(int32_t(rest[i]) + int32_t(bus[i]), int32_t(ob[i]));
		bus_sounds |= bus[i] != 0;
		rest_sounds |= rest[i] != 0;
	}
	RT_CHECK(bus_sounds && rest_sounds);
	RT_CHECK_EQ(a.stats().stream_frames, b.stats().stream_frames);
	RT_CHECK_EQ(a.stream_queued(), b.stream_queued());
	RT_CHECK_EQ(a.voice(0, 22).nax, b.voice(0, 22).nax);
	// The stream's parameters read back as set.
	RT_CHECK_EQ(b.stream_params().vol_l, int16_t(0x2000));
	RT_CHECK_EQ(b.stream_params().vol_r, int16_t(0x1800));
	RT_CHECK(!b.stream_params().mono);
}

RT_TEST_MAIN()
