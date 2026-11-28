// SPDX-License-Identifier: GPL-3.0-or-later
//
// The broker's client (O3; runtime/net/PROTOCOL.md): registration, the room list, rooms, the
// UDP hole punch with the room's peer, the relay fallback and START. Like the broker it is a
// state machine without sockets or clocks (on_packet, tick, a send callback); pump() drives it
// on a real socket. After START the socket, the peer's path (or the broker, relayed), the relay
// prefix and a keepalive packet go to the lockstep session (net_session.h), which keeps using
// the same socket so the NAT mappings punched here stay valid.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "rt_net/proto.h"
#include "rt_net/udp.h"

namespace rt::net {

struct ClientConfig {
	Endpoint broker;
	std::string nick = "player";
	uint64_t profile_id = 0;
	std::string version;
	std::vector<Endpoint> candidates;  // this client's own addresses with the socket's port (LAN)
	bool force_relay = false;          // report a failed punch at once (tests, measurements)
	double broker_timeout_s = 10;      // nothing from the broker for this long: lost (keeps trying)
	uint32_t seed = 0;
};

enum class Phase { Registering, Lobby, Room, Started };

// The peer's round trip for the room: the
// smallest of the round trips of the last kRttWindowS seconds (the punch's, then a PEER_PING every kPeerPingS).
// The lobby reads its socket once a UI frame on both sides, so a sample is the path's round trip rounded up to
// whole UI frames (a LAN's 3-5 ms reads 16.7-17.4 ms, sometimes 33); every error is upward, so the smallest
// sample is the best estimate, and one spike does not move it. -1 with no sample. (The session measures the
// round trip exactly, from its receive thread, and corrects the delay from it: net_session.h lockstep_auto.)
constexpr double kRttWindowS = 30.0, kPeerPingS = 0.5;
double robust_rtt_ms(const std::deque<std::pair<double, double>>& samples);
const char* phase_name(Phase p);

class LobbyClient {
public:
	using SendFn = std::function<void(const Endpoint& to, const uint8_t* p, size_t n)>;
	LobbyClient(const ClientConfig& cfg, SendFn send);

	// A datagram from the socket (broker or peer packets; others are ignored: false).
	bool on_packet(const Endpoint& from, const uint8_t* p, size_t n, double now);
	void tick(double now);

	// Requests (sent at once, repeated until answered).
	void list(uint16_t offset = 0);
	// rounds: the match length (rounds to win, 1-5; 0: not given, the game's own), an optional field an
	// older broker ignores.
	void create(const std::string& name, int delay, int rounds = 0);
	void join(uint32_t room);
	void leave();
	void ready(bool on);
	void match_end();  // after a match: the room is open for READY again
	// After a match whose session had the socket (O3d, rt-boot's room between matches): the broker
	// was kept by the session's keepalive, not heard here; count from now.
	void resume_after_match(double now) {
		last_rx_ = now;
		lost_ = false;
	}
	void bye();        // leaving the broker (sent a few times)

	Phase phase() const { return phase_; }
	bool connected() const { return phase_ != Phase::Registering; }
	bool broker_lost() const { return lost_; }
	const std::vector<RoomInfo>& rooms() const { return rooms_.rooms; }
	uint16_t rooms_total() const { return rooms_.total; }
	uint32_t rooms_seq() const { return rooms_seq_; }  // +1 per ROOMS received
	const RoomMsg& room() const { return room_; }
	uint32_t room_seq() const { return room_seq_; }
	// The last ERROR (code 0: none) and its count.
	uint8_t error_code() const { return err_code_; }
	const std::string& error() const { return err_; }
	uint32_t error_seq() const { return err_seq_; }
	double broker_rtt_ms() const { return broker_rtt_ms_; }
	// O5g: the robust estimate (robust_rtt_ms over the last 30 s of PEER_PINGs); -1 before the first.
	double peer_rtt_ms() const { return peer_rtt_ms_; }
	// The last sample and how many the estimate has.
	double peer_rtt_last_ms() const { return rtt_samples_.empty() ? -1 : rtt_samples_.back().second; }
	size_t peer_rtt_samples() const { return rtt_samples_.size(); }
	uint8_t link_mode() const { return room_.mode; }
	Endpoint observed() const { return observed_; }
	Endpoint peer_path() const { return path_; }  // the punched path (direct links)
	uint32_t cid() const { return cid_; }
	// The last hole punch, for logs: "punch sent N heard N acked N candidates a.b.c.d:p ...".
	std::string punch_info() const;

	// After START.
	const StartMsg& start() const { return start_; }
	// Where the session sends: the peer's path, or the broker when relayed.
	Endpoint session_peer() const { return start_.mode == kLinkRelay ? cfg_.broker : start_.peer; }
	// Prepended to every session datagram when relayed (empty when direct).
	std::vector<uint8_t> relay_prefix() const;
	// A broker PING that keeps this client registered (and its NAT mapping open) during a match.
	std::vector<uint8_t> keepalive_packet() const;
	// The BYE that unregisters this client (sent by the session's owner at the end).
	std::vector<uint8_t> bye_packet() const { return begin(kBye, cid_, token_).b; }

private:
	struct Pending {
		std::vector<uint8_t> bytes;
		double at = -1;
		int tries = 0;
		uint8_t answer = 0;  // the reply type that ends it
	};
	void send(const Endpoint& to, const std::vector<uint8_t>& b);
	void request(uint8_t type, Writer&& w, uint8_t answer);
	void send_register(double now);
	void to_peer(uint8_t type, uint32_t value, const Endpoint* to);
	void on_peer_packet(const Endpoint& from, const Header& h, Reader& r, double now, bool relayed);
	void report_link(double now);
	void rtt_sample(double now, double ms);  // O5g
	// A wrapping microsecond stamp for round trips (differences stay right across the wrap).
	uint32_t now_us(double now) const { return uint32_t(uint64_t(now * 1e6)) | 1u; }

	ClientConfig cfg_;
	SendFn send_;
	Phase phase_ = Phase::Registering;
	bool lost_ = false;
	uint32_t nonce_ = 0, cid_ = 0, token_ = 0;
	Endpoint observed_;
	double keepalive_s_ = 2, last_reg_ = -1, last_ping_ = -1, last_rx_ = 0, now_ = 0;
	double broker_rtt_ms_ = -1, peer_rtt_ms_ = -1;
	std::vector<Pending> pending_;
	RoomsMsg rooms_;
	uint32_t rooms_seq_ = 0, room_seq_ = 0, err_seq_ = 0;
	RoomMsg room_;
	uint8_t err_code_ = 0;
	std::string err_;
	// The link with the room's peer.
	uint32_t key_ = 0, peer_cid_ = 0;
	std::vector<Endpoint> peer_cands_;
	double punch_at_ = 0, punch_s_ = 3, last_punch_ = -1, last_report_ = -1, last_peer_ping_ = -1;
	Endpoint path_;
	bool established_ = false, heard_ = false, punch_failed_ = false;
	uint16_t link_rtt_ms_ = 0;
	std::deque<std::pair<double, double>> rtt_samples_;  // O5g: (time, ms) of the last kRttWindowS
	uint32_t punch_sent_ = 0, punch_heard_ = 0, ack_heard_ = 0;
	StartMsg start_;
	uint32_t rng_ = 1;
};

// Drives a client on a real socket: waits up to wait_ms for datagrams, hands them over, ticks.
// `now` is a steady clock in seconds. Datagrams that are not the broker's go to `other` if set.
void pump(LobbyClient& c, UdpSocket& s, int wait_ms, double now,
          const std::function<void(const Endpoint&, const uint8_t*, size_t)>& other = {});
double steady_now();

// Phase A's automatic matching (rt-boot --net-broker without a lobby screen): join the room
// named `room` (or, with no name, the first open compatible room), create it when there is
// none, and be ready once the link with the peer is up.
class AutoMatch {
public:
	AutoMatch(std::string room, int delay, std::string nick, int rounds = 0)
	    : room_(std::move(room)), delay_(delay), rounds_(rounds), nick_(std::move(nick)) {}
	// Steps the client; returns a line to print when something changed (else empty).
	std::string step(LobbyClient& c, double now);

private:
	enum class S { Init, Listing, Joining, Waiting } s_ = S::Init;
	std::string room_;
	int delay_, rounds_;
	std::string nick_;
	uint32_t seen_rooms_ = 0, seen_err_ = 0, joining_ = 0;
	double listed_at_ = -1;
	uint8_t last_mode_ = 255, last_members_ = 0;
};

}  // namespace rt::net
