// SPDX-License-Identifier: GPL-3.0-or-later
//
// The broker (runtime/net/PROTOCOL.md): a small UDP program players run themselves
// that introduces peers and nothing more. Clients register (nickname, simulation profile id,
// version), list, create and join rooms of two; when a room is full the broker sends each side
// the other's addresses (as the broker sees it, and its own LAN addresses) and both punch
// through their NATs at once; when punching fails within a few seconds the broker relays the
// room's datagrams. When both are ready it sends START; the match itself is peer to peer
// (runtime/host/tools/net_session.h) or relayed. No accounts, no storage.
//
// The class is a state machine without sockets or clocks: datagrams in (on_packet), timers
// (tick), datagrams out (the send callback), so the tests drive it on a simulated network with
// NATs (tests/test_net.cpp) and tools/ttt_broker.cpp on a real socket.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "rt_net/proto.h"
#include "rt_net/udp.h"

namespace rt::net {

struct BrokerConfig {
	double keepalive_s = 2.0;        // clients ping this often
	double client_timeout_s = 20.0;  // a silent client is dropped (and leaves its room)
	double punch_s = 3.0;            // clients give up punching after this and report a failure
	double link_deadline_s = 5.0;    // no report from both by then: relay
	double room_push_s = 2.0;        // a room's state is resent this often to its members
	size_t max_clients = 512, max_rooms = 256, max_per_ip = 16;
	// Token buckets: control messages per source address, relayed datagrams per client.
	double ctrl_rate = 40, ctrl_burst = 80;
	double relay_rate = 400, relay_burst = 800;
	double relay_bytes_rate = 96 * 1024;  // bytes per second per client
	bool log = false;                     // a line per event on stderr
	uint32_t seed = 0;                    // ids and keys (0: from the clock)
};

struct BrokerStats {
	uint64_t received = 0, sent = 0, bad = 0, rate_dropped = 0, relayed = 0, relayed_bytes = 0;
	uint64_t registered = 0, timed_out = 0, rooms_created = 0, matches_started = 0;
	uint64_t links_direct = 0, links_relay = 0;
};

class Broker {
public:
	using SendFn = std::function<void(const Endpoint& to, const uint8_t* p, size_t n)>;
	Broker(const BrokerConfig& cfg, SendFn send);

	void on_packet(const Endpoint& from, const uint8_t* p, size_t n, double now);
	void tick(double now);

	const BrokerStats& stats() const { return st_; }
	size_t clients() const { return clients_.size(); }
	size_t rooms() const { return rooms_.size(); }

private:
	struct Bucket {
		double tokens = 0, at = -1;
		bool take(double now, double rate, double burst, double n = 1);
	};
	struct Client {
		uint32_t cid = 0, token = 0, nonce = 0;
		Endpoint ep;
		std::string nick, version;
		uint64_t profile = 0;
		std::vector<Endpoint> candidates;
		double last_seen = 0;
		uint16_t rtt_ms = 0, peer_rtt_ms = 0;
		uint32_t room = 0;
		uint8_t slot = 0;
		bool ready = false;
		int8_t link = -1;  // the last link report for the room's key: -1 none, 0 failed, 1 direct
		Endpoint link_path;
		bool start_acked = false;
		Bucket relay, relay_bytes;
	};
	struct Room {
		uint32_t id = 0;
		std::string name;
		uint64_t profile = 0;
		uint8_t delay = 2;
		uint8_t rounds = 0;  // rounds to win (CREATE's optional field; 0: not given)
		uint32_t members[2] = {0, 0};
		uint8_t state = kRoomOpen, mode = kLinkNone;
		uint32_t key = 0, session = 0;
		double punch_at = 0, peer_sent_at = 0, start_at = 0, start_sent_at = 0, pushed_at = 0;
	};

	uint32_t rnd();
	void send(const Endpoint& to, const Writer& w);
	void error(const Endpoint& to, uint32_t cid, uint8_t code);
	void handle_register(const Endpoint& from, Reader& r, double now);
	Client* find(uint32_t cid);
	Room* room_of(const Client& c);
	Client* other(const Room& rm, const Client& c);
	void push_room(Room& rm, double now);
	void send_room(const Client& c, const Room* rm);
	void send_peer(Room& rm, double now);
	void start_link(Room& rm, double now);
	void maybe_start(Room& rm, double now);
	void send_start(Room& rm, Client& c);
	void leave(Client& c, double now);
	void drop(uint32_t cid, double now);
	void list(const Client& c, uint16_t offset);
	void log(const char* fmt, ...);

	BrokerConfig cfg_;
	SendFn send_;
	BrokerStats st_;
	std::map<uint32_t, Client> clients_;
	std::map<uint32_t, Room> rooms_;
	std::map<uint32_t, Bucket> ctrl_;  // by source IP
	std::map<Endpoint, uint32_t> by_ep_;
	uint32_t rng_ = 1;
	double last_gc_ = 0;
};

}  // namespace rt::net
