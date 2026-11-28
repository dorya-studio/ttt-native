// SPDX-License-Identifier: GPL-3.0-or-later
//
// The lockstep session (net_session.h) with two sessions in one process on the loopback
// interface: inputs and state hashes agree frame by frame, with and without a simulated lossy,
// jittery network; differing profiles are refused; a forced hash difference is found. Also the
// profile (sim_profile.h) and the state hash (state_hash.h) on synthetic data; the pause and the
// start points of O3d.
#include "net_session.h"
#include "rt_net/broker.h"
#include "rt_net/rendezvous.h"
#include "sim_profile.h"
#include "logic_hash.h"
#include "state_hash.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include <filesystem>
#include "rt_test.h"

using rt::boot::net::Config;
using rt::boot::net::Result;
using rt::boot::net::Session;

namespace {

uint16_t input_of(int side, uint64_t f) {
	uint64_t x = (f + 1) * 0x9e3779b97f4a7c15ull ^ uint64_t(side + 1) * 0xbf58476d1ce4e5b9ull;
	x ^= x >> 31;
	return (x % 5 == 0) ? uint16_t(x >> 16) : 0;  // idle most frames, as a pad is
}

struct Side {
	std::vector<uint16_t> p1, p2;  // the inputs applied at each frame
	Result end = Result::Ok;
	bool desync = false;
	uint64_t desync_vb = 0;
	rt::boot::net::Stats st;
};

// One side's loop: hash the state, exchange, fold the inputs into the state (rt-boot's order).
void play(Session& s, int side, uint64_t frames, uint64_t corrupt_from, Side* out) {
	uint64_t state = 0x1234;
	for (uint64_t vb = 1; vb <= frames; ++vb) {
		s.local_hash(vb, state ^ (vb >= corrupt_from ? 0xdeadull : 0));
		uint16_t io[2];
		double waited = 0, hint = 0;
		const Result r = s.exchange(vb, input_of(side, vb), io, {}, &waited, &hint);
		if (r != Result::Ok) {
			out->end = r;
			break;
		}
		out->p1.push_back(io[0]);
		out->p2.push_back(io[1]);
		state = rt::boot::fnv1a64(io, sizeof io, state);
	}
	uint64_t m = 0, t = 0;
	out->desync = s.desync(&out->desync_vb, &m, &t);
	// The last frames' hashes travel with inputs the peer may not wait for: give them a moment.
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	out->st = s.stats();
}

bool connect(Session& a, Session& b, Config ca, Config cb) {
	std::string err;
	ca.host = true;
	ca.port = 0;
	if (!a.start(ca, &err)) return false;
	cb.host = false;
	cb.peer_host = "127.0.0.1";
	cb.peer_port = a.bound_port();
	if (!b.start(cb, &err)) return false;
	bool ok_a = false, ok_b = false;
	std::thread ta([&] { ok_a = a.handshake({}, 5, &err); });
	std::string err_b;
	ok_b = b.handshake({}, 5, &err_b);
	ta.join();
	return ok_a && ok_b;
}

Config base(uint64_t profile) {
	Config c;
	c.delay = 2;
	c.profile_id = profile;
	c.profile_text = "a=1\n";
	c.peer_timeout_s = 5;
	return c;
}

void check_agree(const Side& h, const Side& j, uint64_t frames, int delay) {
	RT_CHECK(h.end == Result::Ok);
	RT_CHECK(j.end == Result::Ok);
	RT_CHECK_EQ(h.p1.size(), frames);
	RT_CHECK_EQ(j.p1.size(), frames);
	RT_CHECK(h.p1 == j.p1);
	RT_CHECK(h.p2 == j.p2);
	// Frame vb carries the input sampled at vb - delay (frames up to the delay are idle).
	for (uint64_t vb = 1; vb <= frames; ++vb) {
		const uint16_t w1 = vb <= uint64_t(delay) ? 0 : input_of(0, vb - uint64_t(delay));
		const uint16_t w2 = vb <= uint64_t(delay) ? 0 : input_of(1, vb - uint64_t(delay));
		if (h.p1[size_t(vb - 1)] != w1 || h.p2[size_t(vb - 1)] != w2) {
			RT_CHECK(false);
			break;
		}
	}
	RT_CHECK(!h.desync);
	RT_CHECK(!j.desync);
	RT_CHECK(h.st.hashes_compared > frames / 2);
	RT_CHECK(j.st.hashes_compared > frames / 2);
}

// O3: the broker on the loopback interface; two clients find each other in a room, then the
// lockstep session takes over each client's socket (the punched path, or the broker's relay).
void broker_match(bool relay) {
	rt::net::UdpSocket bs;
	std::string err;
	RT_CHECK(bs.open(0, &err));
	if (!bs.is_open()) return;
	rt::net::Broker broker(rt::net::BrokerConfig{}, [&](const rt::net::Endpoint& to, const uint8_t* p, size_t n) {
		bs.send(to, p, n);
	});
	std::atomic<bool> stop{false};
	std::thread bt([&] {
		uint8_t buf[2048];
		while (!stop) {
			bs.wait(2);
			for (;;) {
				rt::net::Endpoint f;
				const long n = bs.recv(&f, buf, sizeof buf);
				if (n < 0) break;
				broker.on_packet(f, buf, size_t(n), rt::net::steady_now());
			}
			broker.tick(rt::net::steady_now());
		}
	});
	rt::net::Endpoint be;
	RT_CHECK(rt::net::resolve("127.0.0.1", bs.port(), &be, &err));
	rt::net::UdpSocket sk[2];
	std::unique_ptr<rt::net::LobbyClient> lc[2];
	std::unique_ptr<rt::net::AutoMatch> am[2];
	for (int i = 0; i < 2; ++i) {
		RT_CHECK(sk[i].open(0, &err));
		rt::net::ClientConfig cc;
		cc.broker = be;
		cc.nick = i ? "joiner" : "host";
		cc.profile_id = 77;
		cc.force_relay = relay;
		rt::net::UdpSocket* s = &sk[i];
		lc[i] = std::make_unique<rt::net::LobbyClient>(
		    cc, [s](const rt::net::Endpoint& to, const uint8_t* p, size_t n) { s->send(to, p, n); });
		am[i] = std::make_unique<rt::net::AutoMatch>("t", 3, cc.nick);
	}
	const double t_end = rt::net::steady_now() + 10;
	auto started = [&] { return lc[0]->phase() == rt::net::Phase::Started && lc[1]->phase() == rt::net::Phase::Started; };
	while (!started() && rt::net::steady_now() < t_end)
		for (int i = 0; i < 2; ++i) {
			rt::net::pump(*lc[i], sk[i], 2, 0);
			if (lc[i]->phase() != rt::net::Phase::Started) am[i]->step(*lc[i], rt::net::steady_now());
		}
	RT_CHECK(started());
	if (!started()) {
		stop = true;
		bt.join();
		return;
	}
	RT_CHECK_EQ(lc[0]->start().mode, relay ? rt::net::kLinkRelay : rt::net::kLinkDirect);
	Config cf[2];
	for (int i = 0; i < 2; ++i) {
		cf[i] = base(77);
		const rt::net::StartMsg& st = lc[i]->start();
		cf[i].host = st.your_slot == 0;
		cf[i].delay = st.delay;
		cf[i].session_key = st.session;
		const rt::net::Endpoint peer = lc[i]->session_peer();
		cf[i].peer_host = "127.0.0.1";
		cf[i].peer_port = peer.port;
		cf[i].relay_prefix = lc[i]->relay_prefix();
		cf[i].keepalive = lc[i]->keepalive_packet();
		cf[i].keepalive_host = "127.0.0.1";
		cf[i].keepalive_port = be.port;
		cf[i].keepalive_s = 0.2;
		cf[i].adopt_fd = sk[i].release();
	}
	// Whoever created the room is P1 (the order the two listed in): play() wants the host first.
	if (!cf[0].host) std::swap(cf[0], cf[1]);
	RT_CHECK(cf[0].host && !cf[1].host);
	Session a, b;
	RT_CHECK(a.start(cf[0], &err));
	RT_CHECK(b.start(cf[1], &err));
	bool ok_a = false;
	std::thread ta([&] { ok_a = a.handshake({}, 5, &err); });
	std::string err_b;
	const bool ok_b = b.handshake({}, 5, &err_b);
	ta.join();
	RT_CHECK(ok_a && ok_b);
	RT_CHECK_EQ(b.delay(), 3);
	Side h, j;
	std::thread t([&] { play(a, 0, 300, ~0ull, &h); });
	play(b, 1, 300, ~0ull, &j);
	t.join();
	check_agree(h, j, 300, 3);
	const bool swapped = lc[0]->start().your_slot != 0;
	a.send_aux(lc[swapped ? 1 : 0]->bye_packet());
	b.send_aux(lc[swapped ? 0 : 1]->bye_packet());
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	a.stop();
	b.stop();
	stop = true;
	bt.join();
	// (The broker's counters are read after its thread ends.)
	const uint64_t relayed = broker.stats().relayed;
	if (relay) RT_CHECK(relayed > 300);
	else RT_CHECK(relayed == 0);
	RT_CHECK_EQ(broker.stats().timed_out, 0);
	RT_CHECK_EQ(broker.clients(), 0);  // both said BYE
	std::printf("  %s: session rtt %.2f ms, relayed %llu\n", relay ? "relay" : "direct", h.st.rtt_ms,
	            (unsigned long long)relayed);
}

}  // namespace

RT_TEST(broker_direct) { broker_match(false); }

RT_TEST(broker_relay) { broker_match(true); }

RT_TEST(lockstep_agree) {
	Session a, b;
	RT_CHECK(connect(a, b, base(7), base(7)));
	RT_CHECK_EQ(b.delay(), 2);
	RT_CHECK_EQ(a.local_port(), 0);
	RT_CHECK_EQ(b.local_port(), 1);
	Side h, j;
	std::thread t([&] { play(a, 0, 400, ~0ull, &h); });
	play(b, 1, 400, ~0ull, &j);
	t.join();
	check_agree(h, j, 400, 2);
	RT_CHECK(h.st.rtt_ms >= 0);
}

RT_TEST(lockstep_loss_jitter) {
	Config ca = base(9), cb = base(9);
	ca.delay = 3;  // the host's delay is the session's
	RT_CHECK(rt::boot::net::parse_sim("delay=4,jitter=8,loss=25", &ca.sim));
	RT_CHECK(rt::boot::net::parse_sim("delay=2,jitter=12,loss=25,seed=99", &cb.sim));
	Session a, b;
	RT_CHECK(connect(a, b, ca, cb));
	RT_CHECK_EQ(b.delay(), 3);
	Side h, j;
	std::thread t([&] { play(a, 0, 240, ~0ull, &h); });
	play(b, 1, 240, ~0ull, &j);
	t.join();
	check_agree(h, j, 240, 3);
	RT_CHECK(h.st.sim_dropped > 0);
	RT_CHECK(j.st.sim_dropped > 0);
	RT_CHECK(h.st.stalls > 0);
}

// O5c: one side of a rollback session with a toy game: state[f] is the state at frame f's VBLANK
// (before f's inputs); a wrong prediction goes back to its frame and runs the frames up to now again
// with the inputs the session hands (rt-boot's order: hash, inputs, step). `window_from`: frames
// before it play lockstep (window 0), as rt-boot outside rounds.
struct RbSide {
	std::vector<uint16_t> p1, p2;  // the inputs each frame ran on at the end (index vb - 1)
	Result end = Result::Ok;
	bool desync = false;
	uint64_t desync_vb = 0, rollbacks = 0, rerun = 0, max_depth = 0;
	rt::boot::net::Stats st;
};

void play_rb(Session& s, int side, uint64_t frames, int window, uint64_t window_from, uint64_t corrupt_from, RbSide* out) {
	std::vector<uint64_t> state(frames + 2, 0);
	state[1] = 0x1234;
	out->p1.assign(frames, 0);
	out->p2.assign(frames, 0);
	auto step = [&](uint64_t f, const uint16_t io[2]) {
		out->p1[size_t(f - 1)] = io[0];
		out->p2[size_t(f - 1)] = io[1];
		state[f + 1] = rt::boot::fnv1a64(io, 4, state[f]);
	};
	const auto t0 = std::chrono::steady_clock::now();
	for (uint64_t vb = 1; vb <= frames; ++vb) {
		std::this_thread::sleep_until(t0 + std::chrono::microseconds(4000 * vb));  // about 250 frames a second
		s.local_hash(vb, state[vb] ^ (vb >= corrupt_from ? 0xdeadull : 0));
		uint16_t io[2];
		double waited = 0, hint = 0;
		bool pred = false;
		const Result r = s.advance(vb, input_of(side, vb), vb >= window_from ? window : 0, io, {}, &waited, &hint, &pred);
		if (r != Result::Ok) {
			out->end = r;
			break;
		}
		step(vb, io);
		const uint64_t w = s.take_rollback();
		if (w == rt::boot::rb::kNone) continue;
		RT_CHECK(w <= vb);
		RT_CHECK(vb - w + 1 <= uint64_t(window) + 1);
		++out->rollbacks;
		out->max_depth = std::max(out->max_depth, vb - w + 1);
		for (uint64_t f = w; f <= vb; ++f) {
			if (f > w) s.local_hash(f, state[f] ^ (f >= corrupt_from ? 0xdeadull : 0));
			s.rerun_inputs(f, io);
			step(f, io);
			++out->rerun;
		}
	}
	// The last frames: lockstep until every input is in (rt-boot's lockstep after a round), the last
	// rollback taken.
	if (out->end == Result::Ok) {
		uint16_t io[2];
		double waited = 0, hint = 0;
		bool pred = false;
		const uint64_t vb = frames;
		(void)s.advance(vb, input_of(side, vb), 0, io, {}, &waited, &hint, &pred);
		const uint64_t w = s.take_rollback();
		if (w != rt::boot::rb::kNone) {
			++out->rollbacks;
			for (uint64_t f = w; f <= vb; ++f) {
				s.rerun_inputs(f, io);
				step(f, io);
			}
		}
	}
	uint64_t m = 0, t = 0;
	std::this_thread::sleep_for(std::chrono::milliseconds(80));
	out->desync = s.desync(&out->desync_vb, &m, &t);
	out->st = s.stats();
}

RT_TEST(rollback_agree) {
	Config ca = base(11), cb = base(11);
	ca.delay = 3;
	ca.rollback = 2;
	cb.rollback = 3;  // the session takes the smaller window
	RT_CHECK(rt::boot::net::parse_sim("delay=20,jitter=10", &ca.sim));
	RT_CHECK(rt::boot::net::parse_sim("delay=20,jitter=10,seed=7", &cb.sim));
	Session a, b;
	RT_CHECK(connect(a, b, ca, cb));
	RT_CHECK_EQ(a.rollback_window(), 2);
	RT_CHECK_EQ(b.rollback_window(), 2);
	RT_CHECK_EQ(b.delay_lockstep(), 3);
	RT_CHECK_EQ(b.rollback_delay(), 1);
	a.set_delay(a.rollback_delay());
	b.set_delay(b.rollback_delay());
	RbSide h, j;
	std::thread t([&] { play_rb(a, 0, 400, 2, 40, ~0ull, &h); });
	play_rb(b, 1, 400, 2, 40, ~0ull, &j);
	t.join();
	RT_CHECK(h.end == Result::Ok);
	RT_CHECK(j.end == Result::Ok);
	RT_CHECK(h.p1 == j.p1);  // every frame ran on the same inputs in the end
	RT_CHECK(h.p2 == j.p2);
	RT_CHECK(!h.desync);
	RT_CHECK(!j.desync);
	RT_CHECK(h.st.predicted > 0);
	RT_CHECK(h.rollbacks + j.rollbacks > 0);
	RT_CHECK(h.st.hashes_compared > 300);
	RT_CHECK(j.st.hashes_compared > 300);
	RT_CHECK(h.max_depth <= 3);
	std::printf("rollback_agree: rollbacks %llu / %llu, re-run %llu / %llu, max depth %llu / %llu, predicted %llu / %llu\n",
	            (unsigned long long)h.rollbacks, (unsigned long long)j.rollbacks, (unsigned long long)h.rerun,
	            (unsigned long long)j.rerun, (unsigned long long)h.max_depth, (unsigned long long)j.max_depth,
	            (unsigned long long)h.st.predicted, (unsigned long long)j.st.predicted);
}

// O5g: delay 0 in rounds on a LAN (window 1): the local input is used at once, the peer's of the current frame
// is always predicted and confirmed a frame or two later; both end with the same inputs, no desync, rollbacks of
// at most 2 frames. The rounds' delay comes from the session's own round trip.
RT_TEST(rollback_round_delay) {
	Config ca = base(14), cb = base(14);
	ca.delay = 1;
	ca.rollback = cb.rollback = 1;
	Session a, b;
	RT_CHECK(connect(a, b, ca, cb));
	RT_CHECK_EQ(a.rollback_window(), 1);
	RT_CHECK_EQ(b.delay_lockstep(), 1);
	RT_CHECK_EQ(a.round_delay(1), 1);  // no round trip measured yet
	RbSide h, j;
	// 40 lockstep frames at delay 1 on the loopback: the round trip measured (on Windows a thread's wake-up can
	// take a timer tick of 15.6 ms, so the delay is checked against the estimate, the rule in rollback_queue).
	std::thread t([&] { play_rb(a, 0, 40, 1, ~0ull, ~0ull, &h); });
	play_rb(b, 1, 40, 1, ~0ull, ~0ull, &j);
	t.join();
	const double ra = a.rtt_estimate_ms(), rb = b.rtt_estimate_ms();
	RT_CHECK(ra >= 0 && rb >= 0);
	RT_CHECK_EQ(a.round_delay(1), ra <= 17.3 ? 0 : 1);
	RT_CHECK_EQ(b.round_delay(1), rb <= 17.3 ? 0 : 1);
	RT_CHECK_EQ(a.round_delay(0), 1);
	std::printf("rollback_round_delay: rtt estimate %.2f / %.2f ms, round delay %d / %d\n", ra, rb, a.round_delay(1),
	            b.round_delay(1));
}

// O5g: the lobby's auto delay (2 here, as a LAN read one UI frame coarse) is corrected from the session's own
// round trip on both sides; a fixed delay is not.
RT_TEST(lockstep_auto) {
	Config ca = base(18), cb = base(18);
	ca.delay = 2;
	ca.delay_adjust = 0;
	ca.rollback = cb.rollback = 1;
	Session a, b;
	RT_CHECK(connect(a, b, ca, cb));
	RT_CHECK_EQ(b.delay_lockstep(), 2);
	RT_CHECK_EQ(a.lockstep_auto(), 2);  // too few round trips yet
	RbSide h, j;
	std::thread t([&] { play_rb(a, 0, 150, 1, ~0ull, ~0ull, &h); });
	play_rb(b, 1, 150, 1, ~0ull, ~0ull, &j);
	t.join();
	RT_CHECK_EQ(a.lockstep_auto(), rt::boot::rb::auto_lockstep(a.rtt_estimate_ms(), 0));
	RT_CHECK_EQ(b.lockstep_auto(), rt::boot::rb::auto_lockstep(b.rtt_estimate_ms(), 0));
	RT_CHECK(b.rtt_estimate_ms() > 17.3 || b.lockstep_auto() == 1);
	Config cc = base(19), cd = base(19);
	cc.delay = 2;  // fixed
	Session c, d;
	RT_CHECK(connect(c, d, cc, cd));
	RbSide k, m;
	std::thread t2([&] { play_rb(c, 0, 150, 0, ~0ull, ~0ull, &k); });
	play_rb(d, 1, 150, 0, ~0ull, ~0ull, &m);
	t2.join();
	RT_CHECK_EQ(c.lockstep_auto(), 2);
	RT_CHECK_EQ(d.lockstep_auto(), 2);
}

// The same session from its start at delay 0 (frames 1..base are idle): 400 frames, both sides mispredicting.
RT_TEST(rollback_delay0_agree) {
	Config ca = base(15), cb = base(15);
	ca.delay = 1;
	ca.rollback = cb.rollback = 1;
	RT_CHECK(rt::boot::net::parse_sim("delay=1,jitter=1", &ca.sim));
	RT_CHECK(rt::boot::net::parse_sim("delay=1,jitter=1,seed=5", &cb.sim));
	Session a, b;
	RT_CHECK(connect(a, b, ca, cb));
	a.set_delay(0);
	b.set_delay(0);
	RT_CHECK_EQ(a.delay(), 0);
	RbSide h, j;
	std::thread t([&] { play_rb(a, 0, 400, 1, 20, ~0ull, &h); });
	play_rb(b, 1, 400, 1, 20, ~0ull, &j);
	t.join();
	RT_CHECK(h.end == Result::Ok);
	RT_CHECK(j.end == Result::Ok);
	RT_CHECK(h.p1 == j.p1);
	RT_CHECK(h.p2 == j.p2);
	RT_CHECK(!h.desync);
	RT_CHECK(!j.desync);
	RT_CHECK(h.st.predicted > 100);  // the peer's input of the current frame is predicted
	RT_CHECK(h.rollbacks + j.rollbacks > 0);
	RT_CHECK(h.max_depth <= 2);
	RT_CHECK(j.max_depth <= 2);
	RT_CHECK(h.st.hashes_compared > 300);
	std::printf("rollback_delay0_agree: rollbacks %llu / %llu, max depth %llu / %llu, predicted %llu / %llu, stalls %llu / %llu\n",
	            (unsigned long long)h.rollbacks, (unsigned long long)j.rollbacks, (unsigned long long)h.max_depth,
	            (unsigned long long)j.max_depth, (unsigned long long)h.st.predicted, (unsigned long long)j.st.predicted,
	            (unsigned long long)h.st.stalls, (unsigned long long)j.st.stalls);
}

// O5g: a session whose window starts at 0 (one side measured none) can roll back later: the cap is the
// smaller "most allowed", and each side's affordance travels with its inputs (window_now()).
RT_TEST(rollback_window_rises) {
	Config ca = base(16), cb = base(16);
	ca.rollback = 0;  // measured 0 before the match
	ca.rollback_cap = 7;  // "auto"
	cb.rollback = 2;
	cb.rollback_cap = 7;
	Session a, b;
	RT_CHECK(connect(a, b, ca, cb));
	RT_CHECK_EQ(a.rollback_window(), 0);
	RT_CHECK(a.rollback_capable());
	RT_CHECK(b.rollback_capable());
	RT_CHECK_EQ(a.rollback_cap(), 7);
	RT_CHECK_EQ(a.window_now(), 0);
	RT_CHECK_EQ(b.window_now(), 0);
	a.set_afford(1, 20);  // the match's rounds measured 1: from frame 20 on
	RbSide h, j;
	std::thread t([&] { play_rb(a, 0, 30, 0, ~0ull, ~0ull, &h); });
	play_rb(b, 1, 30, 0, ~0ull, ~0ull, &j);
	t.join();
	RT_CHECK_EQ(a.afford_peer(), 2);
	RT_CHECK_EQ(b.afford_peer(), 1);
	RT_CHECK_EQ(a.window_now(19), 0);  // both switch at frame 20
	RT_CHECK_EQ(b.window_now(19), 0);
	RT_CHECK_EQ(a.window_now(20), 1);
	RT_CHECK_EQ(b.window_now(20), 1);
	// A side that allows none ("off", or an older build) keeps the session lockstep.
	Config cc = base(17), cd = base(17);
	cc.rollback = 2;
	cc.rollback_cap = 7;
	Session c, d;
	RT_CHECK(connect(c, d, cc, cd));
	RT_CHECK(!c.rollback_capable());
	RT_CHECK_EQ(c.window_now(), 0);
}

// A wrong hash on one side is found (only confirmed frames' hashes travel).
RT_TEST(rollback_desync_found) {
	Config ca = base(12), cb = base(12);
	ca.rollback = cb.rollback = 2;
	RT_CHECK(rt::boot::net::parse_sim("delay=12,jitter=6", &ca.sim));
	Session a, b;
	RT_CHECK(connect(a, b, ca, cb));
	a.set_delay(a.rollback_delay());
	b.set_delay(b.rollback_delay());
	RbSide h, j;
	std::thread t([&] { play_rb(a, 0, 200, 2, 1, 150, &h); });
	play_rb(b, 1, 200, 2, 1, ~0ull, &j);
	t.join();
	RT_CHECK(h.desync || j.desync);
	if (h.desync) RT_CHECK_EQ(h.desync_vb, 150u);
}

// A peer that offers no rollback (or a protocol-2 build: the same byte missing) makes a lockstep session.
RT_TEST(rollback_needs_both) {
	Config ca = base(13), cb = base(13);
	ca.rollback = 2;
	Session a, b;
	RT_CHECK(connect(a, b, ca, cb));
	RT_CHECK_EQ(a.rollback_window(), 0);
	RT_CHECK_EQ(b.rollback_window(), 0);
	RT_CHECK_EQ(a.rollback_delay(), 2);
}

RT_TEST(rollback_queue) {
	using rt::boot::rb::InputQueue;
	InputQueue q;
	q.reset(3);
	RT_CHECK_EQ(q.have(), 3u);
	RT_CHECK_EQ(q.use(3), 0);  // predicted: the last confirmed (idle)
	RT_CHECK(q.put(3, 0));     // as predicted
	RT_CHECK_EQ(q.wrong(), rt::boot::rb::kNone);
	RT_CHECK_EQ(q.use(4), 0);
	RT_CHECK_EQ(q.use(5), 0);
	RT_CHECK(q.put(5, 7));  // out of order: 4 still missing, 5 wrong
	RT_CHECK_EQ(q.wrong(), 5u);
	RT_CHECK_EQ(q.verified(), 4u);
	RT_CHECK(q.put(4, 9));  // 4 wrong too: the first wrong frame
	RT_CHECK_EQ(q.wrong(), 4u);
	RT_CHECK(!q.put(4, 1));  // a repeat changes nothing
	RT_CHECK_EQ(q.take_wrong(), 4u);
	RT_CHECK_EQ(q.wrong(), rt::boot::rb::kNone);
	RT_CHECK_EQ(q.use(4), 9);
	RT_CHECK_EQ(q.use(6), 7);  // predicted from the last confirmed
	RT_CHECK(q.put(6, 7));
	RT_CHECK_EQ(q.verified(), 7u);
	// A confirmation that arrives for a frame the rollback has not run again yet is no new rollback.
	RT_CHECK_EQ(q.use(7), 7);
	RT_CHECK_EQ(q.use(8), 7);
	RT_CHECK(q.put(7, 1));
	RT_CHECK_EQ(q.take_wrong(), 7u);
	RT_CHECK(q.put(8, 2));  // 8 not used since the rollback
	RT_CHECK_EQ(q.wrong(), rt::boot::rb::kNone);
	// The sync test's forced mode: every prediction is wrong.
	InputQueue fq;
	fq.reset(2);
	fq.set_predict_xor(0x40);
	RT_CHECK_EQ(fq.use(2), 0x40);
	RT_CHECK(fq.put(2, 0));
	RT_CHECK_EQ(fq.take_wrong(), 2u);
	RT_CHECK_EQ(fq.use(2), 0);  // confirmed: no xor
	// Deferred lines: hashes (before) and inputs (after).
	rt::boot::rb::Deferred dh(true), di(false);
	std::string got;
	for (uint64_t f = 10; f < 15; ++f) {
		dh.put(f, "h" + std::to_string(f));
		di.put(f, "i" + std::to_string(f));
	}
	dh.drop_from(12);  // h12 stays (it depends on frames below 12)
	di.drop_from(12);
	RT_CHECK_EQ(dh.size(), 3u);
	RT_CHECK_EQ(di.size(), 2u);
	dh.flush(11, [&](const std::string& l) { got += l; });
	di.flush(11, [&](const std::string& l) { got += l; });
	RT_CHECK(got == "h10h11i10");
	dh.put(11, "again");  // written already: a rollback to 11 puts its hash line again
	dh.flush(20, [&](const std::string& l) { got += l; });
	RT_CHECK(got == "h10h11i10h12");
	RT_CHECK_EQ(rt::boot::rb::window_for(4.6, 0.6, 2.8), 4);
	RT_CHECK_EQ(rt::boot::rb::window_for(12.5, 1.2, 3.6), 0);
	RT_CHECK_EQ(rt::boot::rb::window_for(9.41, 2.33, 4.54), 1);  // a Windows test PC (0 with a 1.5 ms margin)
	RT_CHECK_EQ(rt::boot::rb::window_for(9.5, 1.2, 3.6), 1);
	RT_CHECK_EQ(rt::boot::rb::rollback_delay(4, 2), 2);
	RT_CHECK_EQ(rt::boot::rb::rollback_delay(2, 3), 1);
	// O5g: the frames an input needs, and the rounds' delay 0 only on a LAN with a window and lockstep delay 1.
	using rt::boot::rb::needed_frames;
	using rt::boot::rb::round_delay;
	RT_CHECK_EQ(needed_frames(0), 1);
	RT_CHECK_EQ(needed_frames(5), 1);
	RT_CHECK_EQ(needed_frames(17.3), 1);
	RT_CHECK_EQ(needed_frames(17.5), 2);
	RT_CHECK_EQ(needed_frames(110), 4);  // as the lobby's auto delay
	RT_CHECK_EQ(needed_frames(-1), rt::boot::rb::kMaxWindow + 1);
	RT_CHECK_EQ(round_delay(1, 1, 5, true), 0);
	RT_CHECK_EQ(round_delay(1, 3, 12, true), 0);
	RT_CHECK_EQ(round_delay(1, 0, 5, true), 1);    // no window: lockstep's
	RT_CHECK_EQ(round_delay(1, 1, 5, false), 1);   // an older peer (or --net-delay0 off)
	RT_CHECK_EQ(round_delay(1, 2, 25, true), 1);   // the session's round trip is too long
	RT_CHECK_EQ(round_delay(1, 2, -1, true), 1);   // not measured yet
	RT_CHECK_EQ(round_delay(2, 2, 5, true), 1);    // lockstep delay 2 (a +1 adjustment, a fixed 2): O5c's
	RT_CHECK_EQ(round_delay(4, 2, 110, true), 2);
}

// O5d: the window measured before the first match (FILE.window): written, read back, refused for another
// build or profile.
RT_TEST(rollback_window_file) {
	const std::string path = (std::filesystem::temp_directory_path() / "rt_boot_test.snap.window").string();
	std::remove(path.c_str());
	rt::boot::rb::WindowFile w, r;
	std::string why;
	RT_CHECK(!rt::boot::rb::read_window_file(path, 1, 2, "", &r, &why));
	w.build = 0x1234;
	w.profile = 0xabcd;
	w.window = 2;
	w.live_ms = 7.5;
	w.load_ms = 0.6;
	w.rerun_ms = 3.3;
	w.frames = 600;
	w.rollbacks = 200;
	w.machine = "box/12";
	w.save_ms = 0.9;
	RT_CHECK(rt::boot::rb::write_window_file(path, w));
	RT_CHECK(rt::boot::rb::read_window_file(path, 0x1234, 0xabcd, "box/12", &r, &why));
	RT_CHECK_EQ(r.window, 2);
	RT_CHECK_EQ(r.rollbacks, 200u);
	RT_CHECK(r.live_ms > 7.4 && r.live_ms < 7.6);
	RT_CHECK(r.save_ms > 0.8 && r.save_ms < 1.0);
	RT_CHECK(r.machine == "box/12");
	RT_CHECK(!rt::boot::rb::read_window_file(path, 0x1235, 0xabcd, "box/12", &r, &why));
	RT_CHECK(!rt::boot::rb::read_window_file(path, 0x1234, 0xabce, "box/12", &r, &why));
	// O5g: a file copied from another machine is not used.
	RT_CHECK(!rt::boot::rb::read_window_file(path, 0x1234, 0xabcd, "laptop/8", &r, &why));
	RT_CHECK(why.find("another machine") != std::string::npos);
	std::remove(path.c_str());
}

// O5d: two O5d sessions compare the logic hash (extension block version 4), lockstep included.
RT_TEST(logic_hash_session) {
	Session a, b;
	RT_CHECK(connect(a, b, base(13), base(13)));
	RT_CHECK(a.logic_hash_session());
	RT_CHECK(b.logic_hash_session());
	RT_CHECK_EQ(a.rollback_window(), 0);
}

RT_TEST(profile_refused) {
	Session a, b;
	Config ca = base(1), cb = base(2);
	cb.profile_text = "a=2\n";
	RT_CHECK(!connect(a, b, ca, cb));
	RT_CHECK(b.peer_profile_text() == "a=1\n");
	// With --net-ignore-profile on one side the match goes ahead.
	Session c, d;
	cb.ignore_profile = true;
	RT_CHECK(connect(c, d, ca, cb));
}

// O3e: the CPU player's option travels in the handshake; the joiner adopts the host's ports and
// level; a peer without the extension block (a build before O3e) is refused, not desynced.
RT_TEST(cpu_option) {
	{
		Session h, j;
		Config ch = base(1), cj = base(1);
		ch.cpu_local = true;
		ch.cpu_level = (2 << 8) | 5;
		RT_CHECK(connect(h, j, ch, cj));
		RT_CHECK_EQ(h.cpu_mask(), 1);
		RT_CHECK_EQ(j.cpu_mask(), 1);
		RT_CHECK_EQ(j.cpu_level(), (2 << 8) | 5);
	}
	{
		Session h, j;  // the joiner is the CPU player
		Config ch = base(1), cj = base(1);
		cj.cpu_local = true;
		RT_CHECK(connect(h, j, ch, cj));
		RT_CHECK_EQ(h.cpu_mask(), 2);
		RT_CHECK_EQ(j.cpu_mask(), 2);
		RT_CHECK_EQ(h.cpu_level(), -1);
	}
	{
		Session h, j;  // no CPU: nothing set
		RT_CHECK(connect(h, j, base(1), base(1)));
		RT_CHECK_EQ(h.cpu_mask(), 0);
		RT_CHECK_EQ(j.cpu_mask(), 0);
	}
	{
		// An old joiner (no extension block: its HELLO is cut before it) against a CPU host.
		Session h;
		Config ch = base(1);
		ch.cpu_local = true;
		ch.host = true;
		std::string err;
		RT_CHECK(h.start(ch, &err));
		rt::net::UdpSocket old;
		RT_CHECK(old.open(0, &err));
		// HELLO as O3d wrote it: header, profile, build, delay, ignore, refused, text, nick, 0 points.
		std::vector<uint8_t> b = {'T', 'T', 'N', '1', 2, 1, 0, 0, 0, 0, 0, 0};
		for (int i = 0; i < 8; ++i) b.push_back(i == 0 ? 1 : 0);
		for (int i = 0; i < 8; ++i) b.push_back(0);
		b.insert(b.end(), {2, 0, 0, 0, 0, 0, 0});  // delay, ignore, refused, text (0), nick (0), points (0)
		rt::net::Endpoint to;
		RT_CHECK(rt::net::resolve("127.0.0.1", h.bound_port(), &to, &err));
		bool ok = true;
		std::thread th([&] { ok = h.handshake({}, 2, &err); });
		for (int i = 0; i < 10; ++i) {
			old.send(to, b.data(), b.size());
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		th.join();
		RT_CHECK(!ok);
		RT_CHECK(err.find("O3e") != std::string::npos);
		// The answer it got says refused (byte 30 of a HELLO_ACK: after the header, two u64s, delay, ignore).
		uint8_t buf[1500];
		rt::net::Endpoint from;
		bool refused = false;
		for (int i = 0; i < 50 && !refused; ++i) {
			const long n = old.recv(&from, buf, sizeof buf);
			if (n > 30 && buf[5] == 2) refused = buf[30] == 1;
			if (n <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		RT_CHECK(refused);
		h.stop();
	}
}

// The room's match length (extension block 6): the host's value is the session's; a joiner that knows another
// one is refused; a peer of block version 5 gets 0 (neither side writes it: the game's own setting).
RT_TEST(rounds_option) {
	struct Case {
		int host, join, session;
		bool ok;
	};
	for (const Case& k : {Case{3, 3, 3, true}, Case{3, 0, 3, true}, Case{2, 0, 2, true}, Case{0, 3, 0, true},
	                      Case{0, 0, 0, true}, Case{3, 2, 0, false}}) {
		Session h, j;
		Config ch = base(1), cj = base(1);
		ch.rounds = k.host;
		cj.rounds = k.join;
		const bool ok = connect(h, j, ch, cj);
		RT_CHECK_EQ(ok, k.ok);
		if (!ok) continue;
		RT_CHECK_EQ(h.rounds(), k.session);
		RT_CHECK_EQ(j.rounds(), k.session);
	}
	{
		// An O5g joiner (extension block version 5) against a host with a match length: 0 on the host.
		Session h;
		Config ch = base(1);
		ch.host = true;
		ch.rounds = 3;
		std::string err;
		RT_CHECK(h.start(ch, &err));
		rt::net::UdpSocket old;
		RT_CHECK(old.open(0, &err));
		std::vector<uint8_t> b = {'T', 'T', 'N', '1', 2, 1, 0, 0, 0, 0, 0, 0};
		for (int i = 0; i < 8; ++i) b.push_back(i == 0 ? 1 : 0);
		for (int i = 0; i < 8; ++i) b.push_back(0);
		b.insert(b.end(), {2, 0, 0, 0, 0, 0, 0});
		b.insert(b.end(), {'E', 5, 0, 0xff, 0xff, 0, 0});  // version 5: flags, level -1, window 0, cap 0
		rt::net::Endpoint to;
		RT_CHECK(rt::net::resolve("127.0.0.1", h.bound_port(), &to, &err));
		bool ok = false;
		std::thread th([&] { ok = h.handshake({}, 2, &err); });
		for (int i = 0; i < 10; ++i) {
			old.send(to, b.data(), b.size());
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		th.join();
		RT_CHECK(ok);
		RT_CHECK_EQ(h.rounds(), 0);
		h.stop();
	}
}

// O3f: the turned ports (--net-view left) are agreed at the handshake; a version 1 (O3e) peer gets none.
RT_TEST(turned_option) {
	struct Case {
		bool host_turned, join_turned;
		uint8_t mask;
	};
	for (const Case& k : {Case{false, true, 2}, Case{true, false, 1}, Case{true, true, 3}, Case{false, false, 0}}) {
		Session h, j;
		Config ch = base(1), cj = base(1);
		ch.view_turned = k.host_turned;
		cj.view_turned = k.join_turned;
		cj.cpu_local = true;  // the CPU bits stay apart from the turned ones
		RT_CHECK(connect(h, j, ch, cj));
		RT_CHECK_EQ(h.turned_mask(), k.mask);
		RT_CHECK_EQ(j.turned_mask(), k.mask);
		RT_CHECK_EQ(h.cpu_mask(), 2);
		RT_CHECK_EQ(j.cpu_mask(), 2);
	}
	{
		// An O3e joiner (extension block version 1) that would turn: the session has no turned port.
		Session h;
		Config ch = base(1);
		ch.host = true;
		ch.view_turned = true;
		std::string err;
		RT_CHECK(h.start(ch, &err));
		rt::net::UdpSocket old;
		RT_CHECK(old.open(0, &err));
		std::vector<uint8_t> b = {'T', 'T', 'N', '1', 2, 1, 0, 0, 0, 0, 0, 0};
		for (int i = 0; i < 8; ++i) b.push_back(i == 0 ? 1 : 0);
		for (int i = 0; i < 8; ++i) b.push_back(0);
		b.insert(b.end(), {2, 0, 0, 0, 0, 0, 0});
		b.insert(b.end(), {'E', 1, 2, 0xff, 0xff});  // version 1, flag 2 (unknown to O3e), level -1
		rt::net::Endpoint to;
		RT_CHECK(rt::net::resolve("127.0.0.1", h.bound_port(), &to, &err));
		bool ok = false;
		std::thread th([&] { ok = h.handshake({}, 2, &err); });
		for (int i = 0; i < 10; ++i) {
			old.send(to, b.data(), b.size());
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		th.join();
		RT_CHECK(ok);
		RT_CHECK_EQ(h.turned_mask(), 0);
		RT_CHECK(h.guest_hash());  // still an O3e peer
		h.stop();
	}
}

RT_TEST(desync_found) {
	Session a, b;
	RT_CHECK(connect(a, b, base(5), base(5)));
	Side h, j;
	std::thread t([&] { play(a, 0, 200, 120, &h); });  // the host's hash goes wrong at frame 120
	play(b, 1, 200, ~0ull, &j);
	t.join();
	RT_CHECK(h.desync);
	RT_CHECK(j.desync);
	RT_CHECK_EQ(h.desync_vb, 120);
	RT_CHECK_EQ(j.desync_vb, 120);
}

RT_TEST(sim_parse) {
	rt::boot::net::SimNet s;
	RT_CHECK(rt::boot::net::parse_sim("delay=30,jitter=20,loss=5", &s));
	RT_CHECK(s.delay_ms == 30 && s.jitter_ms == 20 && s.loss > 0.049 && s.loss < 0.051);
	RT_CHECK(!rt::boot::net::parse_sim("delay=x", &s));
	RT_CHECK(!rt::boot::net::parse_sim("speed=3", &s));
	RT_CHECK(!rt::boot::net::parse_sim("loss", &s));
}

RT_TEST(profile_text) {
	rt::boot::SimProfile p, q;
	p.set("native_hud", 1);
	p.set("audio", "off");
	q.set("audio", "off");
	q.set("native_hud", 1);
	RT_CHECK(p.text() == "audio=off\nnative_hud=1\n");
	RT_CHECK_EQ(p.id(), q.id());
	q.set("native_hud", 0);
	RT_CHECK(p.id() != q.id());
	RT_CHECK(p.diff(q) == "native_hud: 1 / 0\n");
	RT_CHECK(rt::boot::SimProfile::parse(p.text()).id() == p.id());
}

RT_TEST(state_hash) {
	std::vector<uint8_t> ram(0x400000, 0), spr(0x4000, 7);
	for (size_t i = 0; i < ram.size(); ++i) ram[i] = uint8_t(i * 31 + (i >> 9));
	rt::boot::StateHash s;
	s.add_ee_ram(ram.data(), ram.size());
	s.add(spr.data(), spr.size());
	RT_CHECK_EQ(s.bytes(), ram.size() - (0x340000 - 0x200000) + spr.size());
	RcEe c;
	std::memset(&c, 0, sizeof c);
	const uint64_t h0 = s.compute(100, c);
	RT_CHECK_EQ(s.compute(100, c), h0);
	RT_CHECK(s.compute(101, c) != h0);  // the clock
	c.pc = 0x1234;
	RT_CHECK_EQ(s.compute(100, c), h0);  // pc is not hashed
	c.gpr[3].lo = 1;
	RT_CHECK(s.compute(100, c) != h0);
	c.gpr[3].lo = 0;
	ram[0x250000] ^= 1;  // the MFIFO rings: render packets only
	RT_CHECK_EQ(s.compute(100, c), h0);
	ram[0x3ffff1] ^= 1;  // the tail after the last 64-byte block of a region
	RT_CHECK(s.compute(100, c) != h0);
	ram[0x3ffff1] ^= 1;
	spr[5] ^= 0x80;
	RT_CHECK(s.compute(100, c) != h0);
	spr[5] ^= 0x80;
	// Slices: a byte changes the hash of the one slice that holds it; the clock changes every slice.
	uint64_t before[4], after[4];
	for (uint32_t k = 0; k < 4; ++k) before[k] = s.compute(100, c, k, 4);
	ram[0x10] ^= 1;  // in slice 0
	for (uint32_t k = 0; k < 4; ++k) after[k] = s.compute(100, c, k, 4);
	RT_CHECK(after[0] != before[0]);
	RT_CHECK(after[1] == before[1] && after[2] == before[2] && after[3] == before[3]);
	spr[0x3ff0] ^= 1;  // the last region: the last slice
	RT_CHECK(s.compute(100, c, 3, 4) != after[3]);
	RT_CHECK(s.compute(100, c, 2, 4) == after[2]);
	for (uint32_t k = 0; k < 4; ++k) RT_CHECK(s.compute(101, c, k, 4) != s.compute(100, c, k, 4));
	RT_CHECK(s.compute(100, c, 0, 4) != s.compute(100, c, 1, 4));
}

// OPT1b: the logic hash covers its ranges, rand()'s state as given (not the RAM copy), the clock
// and the registers but the temporaries; nothing else.
RT_TEST(logic_hash) {
	std::vector<uint8_t> ram(0x2000000, 0);
	for (size_t i = 0; i < ram.size(); i += 4097) ram[i] = uint8_t(i);
	const uint32_t impure = 0x4f1ff0;  // _impure_ptr's value; rand()'s state at +0xa8
	std::memcpy(&ram[rt::boot::LogicHash::kImpurePtr], &impure, 4);
	rt::boot::LogicHash l;
	RT_CHECK(!l.ranges().empty());
	RcEe c;
	std::memset(&c, 0, sizeof c);
	const uint32_t n = uint32_t(ram.size());
	std::string parts;
	const uint64_t h0 = l.compute(100, c, ram.data(), n, 7, &parts);
	RT_CHECK(parts.substr(0, 2) == " l");
	RT_CHECK(l.compute(101, c, ram.data(), n, 7) != h0);  // the clock
	RT_CHECK(l.compute(100, c, ram.data(), n, 8) != h0);  // the game's rand() state
	ram[impure + 0xa8] ^= 1;  // the RAM copy (the render phase's inside its window) is not hashed
	RT_CHECK_EQ(l.compute(100, c, ram.data(), n, 7), h0);
	ram[impure + 0xa8] ^= 1;
	c.hi.lo = 5;  // temporaries and the host's note
	c.fpr[3] = 9;
	c.xfer_from = 0x1234;
	c.gpr[5].hi = 3;  // a GPR's upper half
	c.gpr[17].lo = 4;  // even a callee-saved one: dead at the vsync wait
	c.facc = 1;
	RT_CHECK_EQ(l.compute(100, c, ram.data(), n, 7), h0);
	c.gpr[29].lo = 0x1fff0;  // sp: where main stands
	RT_CHECK(l.compute(100, c, ram.data(), n, 7) != h0);
	c.gpr[29].lo = 0;
	ram[0x875e40 + 0x1234] ^= 0x10;  // a fighter struct
	RT_CHECK(l.compute(100, c, ram.data(), n, 7) != h0);
	ram[0x875e40 + 0x1234] ^= 0x10;
	ram[0x41e9d4] ^= 1;  // the MFIFO block: render
	ram[0x765200] ^= 1;  // a render buffer
	ram[0x250000] ^= 1;  // the rings
	RT_CHECK_EQ(l.compute(100, c, ram.data(), n, 7), h0);
}


// O3d: one side asks for a pause; both stop at the hook of the same VBLANK with the same inputs
// applied; then a second session from that point (offered by both, one hash) starts there, and
// one whose hashes differ falls back to a boot (1).
namespace {
void play_to_pause(Session& s, int side, uint64_t ask_at, Side* out, uint64_t* stopped) {
	for (uint64_t vb = 1; vb <= 2000; ++vb) {
		if (side == 1 && vb == ask_at) s.request_pause(vb + uint64_t(s.delay()) + 1);
		if (s.pause_frame() && vb == s.pause_frame()) {
			const Result r = s.wait_pause(vb, {});
			if (r != Result::Ok) {
				out->end = r;
				return;
			}
			if (s.pause_frame() == vb) {
				*stopped = vb;
				return;
			}
		}
		uint16_t io[2];
		double waited = 0, hint = 0;
		const Result r = s.exchange(vb, input_of(side, vb), io, {}, &waited, &hint);
		if (r != Result::Ok) {
			out->end = r;
			return;
		}
		out->p1.push_back(io[0]);
		out->p2.push_back(io[1]);
	}
}
}  // namespace

RT_TEST(pause_and_start_points) {
	Session h, j;
	RT_CHECK(connect(h, j, base(7), base(7)));
	RT_CHECK_EQ(h.base(), 1);
	Side sh, sj;
	uint64_t ph = 0, pj = 0;
	std::thread th([&] { play_to_pause(h, 0, 0, &sh, &ph); });
	play_to_pause(j, 1, 150, &sj, &pj);
	th.join();
	RT_CHECK(sh.end == Result::Ok);
	RT_CHECK(sj.end == Result::Ok);
	RT_CHECK_EQ(ph, 153);
	RT_CHECK_EQ(pj, 153);
	RT_CHECK(sh.p1 == sj.p1);
	RT_CHECK(sh.p2 == sj.p2);
	RT_CHECK_EQ(sh.p1.size(), 152);
	h.stop();
	j.stop();
	// The next session: both offer the pause point (one hash) and a select point.
	Config ch = base(7), cj = base(7);
	ch.bases = {{376, 0xaa}, {153, 0x55}};
	cj.bases = {{376, 0xaa}, {153, 0x55}, {900, 1}};
	Session h2, j2;
	RT_CHECK(connect(h2, j2, ch, cj));
	RT_CHECK_EQ(h2.base(), 376);
	RT_CHECK_EQ(j2.base(), 376);
	RT_CHECK_EQ(j2.base_hash(), 0xaa);
	// Inputs from the base on: the first exchange at the base hands base + delay.
	Side a, b;
	std::thread t2([&] {
		for (uint64_t vb = 376; vb < 400; ++vb) {
			uint16_t io[2];
			double w = 0, hi = 0;
			if (h2.exchange(vb, uint16_t(vb), io, {}, &w, &hi) != Result::Ok) break;
			a.p1.push_back(io[0]);
			a.p2.push_back(io[1]);
		}
	});
	for (uint64_t vb = 376; vb < 400; ++vb) {
		uint16_t io[2];
		double w = 0, hi = 0;
		if (j2.exchange(vb, uint16_t(vb + 1000), io, {}, &w, &hi) != Result::Ok) break;
		b.p1.push_back(io[0]);
		b.p2.push_back(io[1]);
	}
	t2.join();
	RT_CHECK_EQ(a.p1.size(), 24);
	RT_CHECK(a.p1 == b.p1);
	RT_CHECK(a.p2 == b.p2);
	RT_CHECK_EQ(a.p1[0], 0);
	RT_CHECK_EQ(a.p1[1], 0);
	RT_CHECK_EQ(a.p1[2], 376);
	RT_CHECK_EQ(a.p2[2], 1376);
	h2.stop();
	j2.stop();
	// Hashes that differ: a boot.
	Config ch3 = base(7), cj3 = base(7);
	ch3.bases = {{376, 0xaa}};
	cj3.bases = {{376, 0xab}};
	Session h3, j3;
	RT_CHECK(connect(h3, j3, ch3, cj3));
	RT_CHECK_EQ(h3.base(), 1);
	RT_CHECK_EQ(j3.base(), 1);
}

RT_TEST_MAIN()
