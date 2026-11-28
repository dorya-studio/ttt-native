// SPDX-License-Identifier: GPL-3.0-or-later
//
// Delay-based lockstep over UDP (online versus).
//
// Two rt-boot processes run the same simulation (the same simulation profile, sim_profile.h) from
// VBLANK 0. The host is P1 (pad port 0), the joiner P2 (port 1). At each VBLANK checkpoint v each
// side hands its local input, which is applied at frame v + D (D frames of input delay, 1-8), sends
// every input the peer has not acknowledged, and waits (wall time only) until the peer's input for
// frame v is in; then both ports get their inputs for v. Frames 0..D are idle on both sides.
//
// Packets (UDP, little endian; header "TTN1", version, type, session id):
//   HELLO      joiner -> host, repeated until answered: profile id, build id, delay, profile text,
//              nickname, and (version 2, O3d) the start points the joiner offers (VBLANK, state
//              hash; StartPoint). The host answers HELLO_ACK (its own; its delay wins; the start
//              point chosen: the latest both offer with one hash, else a boot at VBLANK 1) or QUIT
//              when the profile ids differ (unless either side allows it: --net-ignore-profile, tests).
//              O3e: both end with an extension block ('E', 1, flags, level u16): in HELLO the
//              joiner's wish (flag 1: its player is the CPU), in HELLO_ACK the session's CPU ports
//              (bit per port) and level, which the joiner adopts. Builds before O3e send no block and
//              skip it; a CPU session with such a peer is refused at the handshake (no desync).
//              O3f: block version 2: HELLO's flag 2 (the joiner's view is turned), HELLO_ACK's flags
//              bits 2-3 (the session's turned ports); a version 1 peer: no turned port.
//   INPUT      every VBLANK and every few ms while waiting: the sender's VBLANK, the last of the
//              receiver's frames it holds (ack), the unacknowledged inputs (up to 64), the sender's
//              last state hashes (up to 8: frame, hash), its frame advantage, (version 2) the pause
//              frame (0: none; request_pause), and three times for the round trip (send time, the
//              echoed time and how long it was held).
//   QUIT       a reason: leave, timeout, profile, desync.
// Session protocol 3: the extension block's
// version 3 adds one byte after the level: in HELLO the rollback window the joiner offers (0: none), in
// HELLO_ACK the session's window (the smaller offer; 0 when either side offers none or is older: a
// protocol-2 peer reads the block as version 2 and plays lockstep, as it always did). INPUT is
// unchanged: its ack (the last of the receiver's frames the sender holds) is the confirmed horizon. In
// a rollback session (window > 0) advance() does not wait for the peer while at most `window` frames up
// to this one lack its input: they use a prediction (the peer's last confirmed input); a confirmed
// input that differs from the value a frame used marks the first wrong frame (take_rollback()), and
// the state hashes go out only for frames whose inputs are all confirmed (verified()). The input delay
// is this side's own choice (the peer reads inputs by frame): rt-boot plays rounds at
// rollback_delay() and the rest at delay_lockstep().
// O5d, extension block version 4 (no new bytes): both sides compare the logic hash (logic_hash.h) in
// every session, lockstep or rollback, so that a rematch can continue from a rollback match's end (the
// peers' render state differs there); with an older peer the hash is as before.
// Extension block version 5: HELLO adds a byte after
// the window, the most this side allows (its cap: rollback "auto" 7, a fixed N, off 0), HELLO_ACK the
// session's (the smaller); the session can roll back when its cap is above 0, even at window 0. INPUT ends
// with this side's affordance (the window it can play, measured in the match's rounds; older builds read
// past it): the old and new value and the frame the new one takes effect at (a second after the change, so
// both sides switch at one VBLANK); before each round both sides play the smallest of the cap and both
// affordances at its first frame (window_now()).
// Each side's window and delay only decide whether it predicts or waits (every prediction is checked against
// the confirmed input), so the two need not switch at one VBLANK; both see the same values long before the
// next round. Between two O5g builds the rounds may play at input delay 0 (rollback.h round_delay).
// Extension block version 6: HELLO adds a byte after the cap, the room's match length as the joiner knows it
// (rounds to win 1-5; 0: not known, e.g. from an older broker), HELLO_ACK a byte after the delay mode, the
// session's (the host's own value). The host refuses a joiner that knows another non-zero value. With a peer
// older than version 6 the session's value is 0: neither side writes it (online_play.h RoundRule), the game
// keeps its own setting, as before.
// A lost packet costs no round trip: the next one repeats everything unacknowledged. A desync is
// a state hash (state_hash.h) for one frame that differs between the two.
//
// The simulated network (--net-sim delay=MS,jitter=MS,loss=PCT) holds every outgoing packet for
// delay + U(0, jitter) ms and drops a share of them (reordering follows from the jitter).
//
// Thread rule: exchange(), local_hash() and the stats are called from the guest thread; one
// receive thread owns the socket's reads and the simulated network's queue. POSIX sockets, and
// Winsock on Windows (R7: the Mac/Windows cross-play check).
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "rollback.h"

namespace rt::boot::net {

struct SimNet {
	double delay_ms = 0, jitter_ms = 0, loss = 0;  // loss: 0-1
	uint32_t seed = 0x5eed1234u;
	bool on() const { return delay_ms > 0 || jitter_ms > 0 || loss > 0; }
};
// "delay=30,jitter=20,loss=5" (loss in percent; any subset); false on a bad item.
bool parse_sim(const std::string& s, SimNet* out);

// O3d: a state both sides may start the session from (the VBLANK of its hook and the whole state
// hash there): the in-process machine snapshots (a boot, VS character select) and the point where
// the last session paused. The host takes the latest one both offer with one hash (else a boot).
struct StartPoint {
	uint64_t frame = 0;
	uint64_t hash = 0;
};

struct Config {
	bool host = true;           // host: listens on `port`; joiner: sends to peer_host:peer_port
	uint16_t port = 0;          // host: the port to listen on (0: any, tests); joiner: local (0: any)
	std::string peer_host;      // joiner: the host's address (IPv4 dotted or a name)
	uint16_t peer_port = 0;
	int delay = 2;              // frames of input delay (the host's value is the session's)
	SimNet sim;
	std::string nickname = "player";
	std::string profile_text;   // SimProfile::text()
	uint64_t profile_id = 0;
	uint64_t build_id = 0;      // warned about when it differs, not refused
	bool ignore_profile = false;
	double peer_timeout_s = 10; // no packet from the peer for this long: the match ends
	// O3, the broker (runtime/net/rendezvous.h): the socket the rendezvous punched with (bound
	// already; the session owns it from start()), the session key both sides got in START (a
	// HELLO with another key is ignored), the prefix of every datagram when the broker relays
	// (peer_host is then the broker), and a datagram sent to the broker every keepalive_s so it
	// keeps this client (and the NAT its mapping) during the match.
	intptr_t adopt_fd = -1;
	uint32_t session_key = 0;
	std::vector<uint8_t> relay_prefix;
	std::string keepalive_host;
	uint16_t keepalive_port = 0;
	std::vector<uint8_t> keepalive;
	double keepalive_s = 3;
	// O3d: the socket stays its owner's (the lobby's): stop() does not close it.
	bool borrow_fd = false;
	// O3d: the start points this side offers (none: a boot, VBLANK 1).
	std::vector<StartPoint> bases;
	// O3e: this side's player is the game's own CPU fighter (online_play.h CpuControl): both
	// simulations set the game's CPU flag for this side's port, so the AI runs inside both from the
	// shared state. cpu_level: the AI's difficulty row and column (0x382230's table) as
	// (level << 8) | column, or -1 for the game's VS value. Carried in HELLO / HELLO_ACK (an
	// extension block old builds skip); a peer without the block cannot play a CPU match: refused.
	bool cpu_local = false;
	int cpu_level = -1;
	// O3f: this side's view is turned (--net-view left, O3c): the session's turned ports
	// (turned_mask()) get the turned sidesteps (turn_steps.h) on both peers. Carried in the extension
	// block (version 2, flag 2 in HELLO; the session's ports in HELLO_ACK's flags bits 2-3); with a
	// peer whose block is version 1 the session has no turned port (as before O3f, no desync).
	bool view_turned = false;
	// O5c: the rollback window this side offers (0-7; 0: lockstep only). Both sides need the rollback
	// simulation (--render-model: the profile ids then agree); the session's window is the smaller.
	int rollback = 0;
	// O5g: the largest window this side allows during the match (-1: `rollback`): rt-boot's "auto" allows the
	// most (kMaxWindow), so that a window measured too small before the match can rise in it.
	int rollback_cap = -1;
	// O5g: the rounds may play at input delay 0 (rollback.h round_delay), with an O5g peer.
	bool delay0 = true;
	// O5g, the host's: the delay is the lobby's "auto" with this adjustment (-1, 0, +1), or fixed (kDelayFixed).
	// Carried in HELLO_ACK (extension block 5): between O5g builds each side then sets its lockstep delay from
	// the session's own round trip (lockstep_auto()), the lobby's measurement being one UI frame coarse.
	int delay_adjust = kDelayFixed;
	static constexpr int kDelayFixed = -9;
	// The room's match length: rounds to win (1-5; 0: not given, the game's own setting). The host's is the
	// session's (HELLO_ACK, extension block 6); the joiner's is checked against it when both are given.
	int rounds = 0;
};

enum class Result { Ok, Timeout, PeerQuit, Aborted, Desync };
const char* result_name(Result r);

struct Stats {
	uint64_t frames = 0;           // exchange() calls
	uint64_t stalls = 0;           // exchanges that waited for the peer more than 1 ms
	double stall_s = 0, stall_max_s = 0;
	uint64_t sent = 0, received = 0, resent = 0, sim_dropped = 0, bad = 0;
	uint64_t hashes_compared = 0;
	double rtt_ms = -1, rtt_min_ms = -1, rtt_max_ms = -1;  // EWMA, min, max of the round trip
	double advantage = 0;          // frames this side is ahead of the peer (time sync), smoothed
	double sync_sleep_s = 0;       // time slept to let the peer catch up
	uint64_t holds = 0;            // VBLANKs held for that (whole frames, O3d)
	uint64_t predicted = 0;        // O5c: frames that ran on a predicted input of the peer
	uint64_t rollbacks = 0;        // O5c: wrong predictions taken (take_rollback)
};

class Session {
public:
	Session();
	~Session();
	Session(const Session&) = delete;
	Session& operator=(const Session&) = delete;

	// Opens the socket (host: bound to cfg.port) and starts the receive thread.
	bool start(const Config& cfg, std::string* err);
	uint16_t bound_port() const { return bound_port_; }
	// Waits until the peer is known and the profiles agree; `pump` is called every ~10 ms and
	// returning false aborts (the window was closed). On a profile mismatch err holds the diff.
	bool handshake(const std::function<bool()>& pump, double timeout_s, std::string* err);
	bool is_host() const { return cfg_.host; }
	int local_port() const { return cfg_.host ? 0 : 1; }  // the pad port this side drives
	int delay() const {
		std::lock_guard<std::mutex> l(m_);
		return delay_;
	}
	// O5c, after the handshake: the session's rollback window (0: a lockstep session), the delay of
	// its rounds and of the rest.
	int rollback_window() const { return rollback_; }
	int rollback_delay() const { return rb_delay_; }
	int delay_lockstep() const { return lock_delay_; }
	// O5c: this side's input delay from the next advance() on (0-8; O5g: 0 in rounds, round_delay()): a
	// smaller one drops the samples for frames already filled, a larger one repeats the sample (the peer
	// reads inputs by frame).
	void set_delay(int d) {
		std::lock_guard<std::mutex> l(m_);
		delay_ = std::clamp(d, 0, 8);
	}
	// O5g, after the handshake: the session may roll back (its cap is above 0; with an older peer: its window
	// is), even while window_now() is 0.
	bool rollback_capable() const {
		std::lock_guard<std::mutex> l(m_);
		return peer_ext_version_ >= 5 ? cap_ > 0 : rollback_ > 0;
	}
	int rollback_cap() const {
		std::lock_guard<std::mutex> l(m_);
		return peer_ext_version_ >= 5 ? cap_ : rollback_;
	}
	// O5g: the window to play a round starting at frame vb with: the smallest of the cap and both sides'
	// affordances at vb (with an older peer: the handshake's window); vb omitted: the latest values.
	int window_now(uint64_t vb = ~uint64_t(0)) const {
		std::lock_guard<std::mutex> l(m_);
		if (peer_ext_version_ < 5) return rollback_;
		return std::max(0, std::min({cap_, al_.at(vb), ap_.at(vb)}));
	}
	// O5g: the window this side affords from frame `from` on (sent with every INPUT); the latest values.
	void set_afford(int w, uint64_t from) {
		std::lock_guard<std::mutex> l(m_);
		al_.set(std::clamp(w, 0, rb::kMaxWindow), from);
	}
	int afford_local() const {
		std::lock_guard<std::mutex> l(m_);
		return al_.now;
	}
	int afford_peer() const {
		std::lock_guard<std::mutex> l(m_);
		return ap_.now;
	}
	// O5g: the round trip as this side sees it in the session: the 75th percentile of the last kRttSamples
	// INPUT round trips (one a VBLANK: about 4 s); -1 before the first.
	double rtt_estimate_ms() const;
	// O5g: the input delay of a round played with `window` (rollback.h round_delay: 0 on a LAN between O5g builds).
	int round_delay(int window) const;
	// O5g: the lockstep delay the session's "auto" asks for now (rollback.h auto_lockstep from rtt_estimate_ms(),
	// once 120 round trips are in); the current one when the delay is fixed, the peer older or too few samples.
	int lockstep_auto() const;
	void set_lockstep(int d) {
		std::lock_guard<std::mutex> l(m_);
		lock_delay_ = std::clamp(d, 1, 8);
	}
	// O3d: the VBLANK the session starts at (its first exchange; 1: a boot) and that state's hash,
	// after the handshake.
	uint64_t base() const { return base_; }
	uint64_t base_hash() const { return base_hash_; }
	// O3d, the pause (a player leaves to the room): both sides stop at the hook of one VBLANK P,
	// before its exchange, with the same state. request_pause(P) offers P (this side's VBLANK +
	// delay + 1 or later: its inputs up to P - 1 are sent already); the later of the two sides'
	// offers wins. pause_frame(): 0, or P. At P's hook, wait_pause() returns Ok once the peer
	// agrees on P and holds this side's inputs up to P - 1 (the session may then stop); a later P
	// from the peer: Ok with pause_frame() moved on (go on running); else Timeout or PeerQuit.
	void request_pause(uint64_t frame);
	uint64_t pause_frame() const {
		std::lock_guard<std::mutex> l(m_);
		return pause_;
	}
	Result wait_pause(uint64_t vb, const std::function<bool()>& pump);
	// O3e, after the handshake: the pad ports the game's CPU plays (bit 0 P1, bit 1 P2) and its level
	// (Config::cpu_level's form; -1 the game's own).
	uint8_t cpu_mask() const { return cpu_mask_; }
	// O3e: both sides are O3e or later (the extension block came both ways): the per-VBLANK state
	// hash leaves out the host's notes (StateHash::compute guest_only), so that a process that loaded
	// a snapshot and a fresh one agree. Older peers compare the hash as it was.
	bool guest_hash() const { return peer_ext_; }
	// O5d: both sides are O5d or later (extension block version 4): the session's state hash is the logic
	// hash (logic_hash.h) in lockstep too, and a rematch's continue point is offered with it.
	bool logic_hash_session() const { return peer_ext_version_ >= 4; }
	int cpu_level() const { return cpu_level_; }
	// O3f, after the handshake: the pad ports whose view is turned (bit 0 P1, bit 1 P2), 0 when the
	// peer is older than O3f.
	uint8_t turned_mask() const { return turned_mask_; }
	// After the handshake: the session's rounds to win (both peers write it, online_play.h RoundRule); 0
	// with a peer older than extension block 6 or when the host gave none (the game's own setting).
	int rounds() const { return rounds_; }
	const std::string& peer_name() const { return peer_name_; }
	const std::string& peer_profile_text() const { return peer_profile_; }
	uint64_t peer_build() const { return peer_build_; }

	// At VBLANK vb: `local` is this side's input, applied at frame vb + delay (and every frame
	// skipped since the last call); sends, then waits until the peer's input for frame vb is in.
	// out[0] = P1, out[1] = P2. `pump` as in handshake (called while waiting). sleep_hint: seconds
	// this side should sleep to let the peer catch up (time sync: one whole VBLANK now and then; 0 when
	// not ahead).
	Result exchange(uint64_t vb, uint16_t local, uint16_t out[2], const std::function<bool()>& pump,
	                double* waited_s, double* sleep_hint_s);
	// O5c: exchange() that waits only while more than `window` frames up to vb lack the peer's input
	// (window 0: exchange()); the missing ones get the prediction. *predicted: vb's own input is one.
	Result advance(uint64_t vb, uint16_t local, int window, uint16_t out[2], const std::function<bool()>& pump,
	               double* waited_s, double* sleep_hint_s, bool* predicted);
	// O5c: a re-run frame's inputs (confirmed, or predicted again): no send, no wait.
	void rerun_inputs(uint64_t vb, uint16_t out[2]);
	// O5c: the first frame whose predicted input was wrong (rb::kNone: none), forgotten with the
	// hashes of the frames after it (they run again).
	uint64_t take_rollback();
	// O5c: frames below this ran on the right inputs.
	uint64_t verified() const {
		std::lock_guard<std::mutex> l(m_);
		return rq_.verified();
	}
	// The peer's inputs for frames 0..confirmed()-1 are in.
	uint64_t confirmed() const {
		std::lock_guard<std::mutex> l(m_);
		return rq_.have();
	}
	// This side's state hash for frame vb (compared with the peer's as both arrive).
	void local_hash(uint64_t vb, uint64_t h);
	// The first frame whose hashes differ (false: none so far).
	bool desync(uint64_t* vb, uint64_t* mine, uint64_t* theirs) const;
	// Tells the peer this side leaves (sent a few times).
	void quit(uint8_t reason);
	// A datagram to the keepalive address (the broker), e.g. its BYE at the end.
	void send_aux(const std::vector<uint8_t>& b);
	void stop();
	// The caller slept `s` on a sleep hint (counted in the stats).
	void note_sync_sleep(double s) {
		std::lock_guard<std::mutex> l(m_);
		st_.sync_sleep_s += s;
	}
	Stats stats() const;

	enum Quit : uint8_t { kLeave = 1, kTimeout = 2, kProfile = 3, kDesync = 4 };

private:
	struct Pending {
		double due;
		std::vector<uint8_t> bytes;
	};
	void rx_loop();
	void on_packet(const uint8_t* p, size_t n, const void* from, uint32_t fromlen);
	void send_bytes(const std::vector<uint8_t>& b);  // through the simulated network
	void send_raw(const uint8_t* p, size_t n);
	void send_input_locked(uint64_t vb);
	void prefill();  // the idle frames before base + delay
	int my_cap() const { return std::clamp(cfg_.rollback_cap < 0 ? cfg_.rollback : cfg_.rollback_cap, 0, rb::kMaxWindow); }
	void hash_locked(uint64_t vb, uint64_t h);  // a final hash: sent and compared
	void flush_hashes_locked();                 // O5c: the pending hashes of verified frames
	std::vector<uint8_t> hello(uint8_t type) const;
	double now_s() const;
	uint32_t now_us32() const;

	Config cfg_;
	intptr_t fd_ = -1;  // (a SOCKET on Windows)
	uint16_t bound_port_ = 0;
	std::thread rx_;
	std::atomic<bool> quit_{false};

	mutable std::mutex m_;
	std::condition_variable cv_;
	// Peer address (sockaddr_storage bytes) once known.
	std::vector<uint8_t> peer_addr_;
	std::vector<uint8_t> aux_addr_;  // the keepalive address (sockaddr bytes)
	double last_keepalive_ = -1;
	bool connected_ = false, refused_ = false, peer_quit_ = false;
	uint8_t peer_quit_reason_ = 0;
	std::string refuse_why_;
	uint32_t session_ = 0;
	int delay_ = 2;
	int lock_delay_ = 2, rb_delay_ = 2, rollback_ = 0;  // O5c
	int cap_ = 0;                                        // O5g
	int adjust_ = Config::kDelayFixed;                   // O5g: the session's delay mode (the host's)
	rb::Afford al_, ap_;                                 // O5g: this side's affordance, the peer's
	std::deque<double> rtt_hist_;                        // O5g: the last INPUT round trips (ms)
	std::map<uint64_t, uint64_t> pending_;              // O5c: hashes of frames not yet verified
	uint64_t hashed_next_ = 0;                          // O5c: the frames below were sent
	std::string peer_name_, peer_profile_;
	uint64_t peer_profile_id_ = 0, peer_build_ = 0;
	// Inputs by frame (-1: unknown).
	std::vector<int32_t> local_in_;
	uint64_t local_filled_ = 0;   // local frames 0..local_filled_-1 are set
	rb::InputQueue rq_;           // the peer's inputs (O5c: and the values the frames used)
	uint64_t peer_acked_ = 0;     // the peer holds our frames 0..peer_acked_-1
	uint64_t local_vb_ = 0, peer_vb_ = 0;
	double peer_vb_at_ = 0;       // when peer_vb_ arrived
	double peer_adv_ = 0;         // the advantage the peer reported
	uint64_t last_hold_vb_ = 0;   // time sync: the last held VBLANK
	uint64_t base_ = 1, base_hash_ = 0;               // O3d: the start point
	uint64_t pause_ = 0, peer_pause_ = 0;             // O3d: the pause frame (this side's, the peer's)
	uint8_t cpu_mask_ = 0;                            // O3e: the session's CPU ports
	uint8_t turned_mask_ = 0;                         // O3f: the session's turned ports
	bool peer_ext_ = false;                           // O3e: the peer sent the extension block
	uint8_t peer_ext_version_ = 0;                    // O5d: its version (4: the logic hash in every session)
	int cpu_level_ = -1;
	int rounds_ = 0;                                  // the session's rounds to win (extension block 6)
	// Hashes by frame (pruned): ours, theirs; the first mismatch.
	std::map<uint64_t, uint64_t> mine_, theirs_;
	std::deque<std::pair<uint64_t, uint64_t>> recent_;  // our last hashes, sent with every input
	bool desync_ = false;
	uint64_t desync_vb_ = 0, desync_mine_ = 0, desync_theirs_ = 0;
	// Round trip: the peer's last send time and when it arrived.
	uint32_t echo_t_ = 0;
	double echo_at_ = 0;
	double last_rx_ = 0;
	Stats st_;
	// Simulated network.
	std::deque<Pending> simq_;
	uint32_t rng_ = 1;
	double t0_ = 0;
};

}  // namespace rt::boot::net
