// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_net's tests: the protocol's encoding; the broker and its clients on a simulated network
// with NATs of the usual kinds (open, port-restricted cone, symmetric, two clients behind one NAT
// without hairpinning), on a simulated clock; and the real thing on the loopback interface.
#include <atomic>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "rt_net/broker.h"
#include "rt_net/proto.h"
#include "rt_net/rendezvous.h"
#include "rt_net/udp.h"
#include "rt_test.h"

using namespace rt::net;

namespace {

Endpoint ep(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint16_t port) {
	Endpoint e;
	e.ip = (uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(c) << 8) | d;
	e.port = port;
	return e;
}

// ---- a simulated IPv4 network with NATs ----

enum class NatKind { Cone, PortRestricted, Symmetric };

struct Nat {
	uint32_t public_ip = 0;
	NatKind kind = NatKind::PortRestricted;
	bool hairpin = false;
	uint16_t next_port = 40000;
	// Mapping: (inner, destination or 0) -> public port; public port -> inner; the remote
	// endpoints each public port has sent to (filtering).
	std::map<std::pair<Endpoint, Endpoint>, uint16_t> out;
	std::map<uint16_t, Endpoint> in;
	std::map<uint16_t, std::set<Endpoint>> sent_to;
	uint64_t dropped = 0;
	uint16_t map(const Endpoint& inner, const Endpoint& dst) {
		const Endpoint key_dst = kind == NatKind::Symmetric ? dst : Endpoint{};
		const auto k = std::make_pair(inner, key_dst);
		auto it = out.find(k);
		if (it == out.end()) {
			const uint16_t p = next_port++;
			it = out.emplace(k, p).first;
			in[p] = inner;
		}
		sent_to[it->second].insert(dst);
		return it->second;
	}
};

struct Packet {
	double due;
	Endpoint from, to;
	std::vector<uint8_t> bytes;
	const Nat* lan = nullptr;  // sent inside this NAT's LAN
};

class SimNet {
public:
	using RecvFn = std::function<void(const Endpoint& from, const uint8_t* p, size_t n)>;
	double now = 0, hop_s = 0.010;
	double loss = 0;
	uint32_t rng = 7;
	uint64_t delivered = 0;

	Nat* add_nat(uint32_t public_ip, NatKind k, bool hairpin = false) {
		nats_.push_back(std::make_unique<Nat>());
		nats_.back()->public_ip = public_ip;
		nats_.back()->kind = k;
		nats_.back()->hairpin = hairpin;
		return nats_.back().get();
	}
	// A host at `addr` (its own address), behind `nat` (or public), receiving with `rx`.
	void add_host(const Endpoint& addr, Nat* nat, RecvFn rx) { hosts_[addr] = Host{nat, std::move(rx)}; }
	std::function<void(const Endpoint&, const uint8_t*, size_t)> sender(const Endpoint& self) {
		return [this, self](const Endpoint& to, const uint8_t* p, size_t n) { send(self, to, p, n); };
	}

	void send(const Endpoint& self, const Endpoint& to, const uint8_t* p, size_t n) {
		const Host& h = hosts_.at(self);
		Endpoint src = self;
		const Nat* lan = nullptr;
		if (h.nat) {
			const bool same_lan = lan_peer(h.nat, to);
			if (same_lan) lan = h.nat;
			else {
				if (to.ip == h.nat->public_ip && !h.nat->hairpin) {
					++h.nat->dropped;
					return;
				}
				src = Endpoint{h.nat->public_ip, h.nat->map(self, to)};
			}
		}
		if (loss > 0) {
			rng ^= rng << 13;
			rng ^= rng >> 17;
			rng ^= rng << 5;
			if (double(rng) / 4294967296.0 < loss) return;
		}
		q_.push_back(Packet{now + hop_s, src, to, std::vector<uint8_t>(p, p + n), lan});
	}

	void run_until(double t, const std::function<void(double)>& tick) {
		while (now < t) {
			now += 0.001;
			deliver();
			tick(now);
		}
	}

private:
	struct Host {
		Nat* nat = nullptr;
		RecvFn rx;
	};
	bool lan_peer(const Nat* nat, const Endpoint& to) const {
		const auto it = hosts_.find(to);
		return it != hosts_.end() && it->second.nat == nat;
	}
	void deliver() {
		std::deque<Packet> keep;
		std::vector<Packet> due;
		for (Packet& p : q_) {
			if (p.due <= now) due.push_back(std::move(p));
			else keep.push_back(std::move(p));
		}
		q_.swap(keep);
		for (const Packet& p : due) route(p);
	}
	void route(const Packet& p) {
		for (const auto& n : nats_) {
			if (p.to.ip != n->public_ip) continue;
			const auto it = n->in.find(p.to.port);
			if (it == n->in.end()) {
				++n->dropped;
				return;
			}
			if (n->kind != NatKind::Cone && !n->sent_to[p.to.port].count(p.from)) {
				++n->dropped;  // filtered: this mapping never sent to that endpoint
				return;
			}
			give(it->second, p.from, p.bytes);
			return;
		}
		// A private address is reachable only from its own LAN.
		const auto h = hosts_.find(p.to);
		if (h != hosts_.end() && h->second.nat && h->second.nat != p.lan) return;
		give(p.to, p.from, p.bytes);
	}
	void give(const Endpoint& to, const Endpoint& from, const std::vector<uint8_t>& b) {
		const auto it = hosts_.find(to);
		if (it == hosts_.end()) return;
		++delivered;
		it->second.rx(from, b.data(), b.size());
	}
	std::map<Endpoint, Host> hosts_;
	std::vector<std::unique_ptr<Nat>> nats_;
	std::deque<Packet> q_;
};

const Endpoint kBroker = ep(1, 0, 0, 1, kDefaultBrokerPort);

// A client on the simulated network: its lobby client, an AutoMatch and the datagrams that were
// not the broker protocol's (the lockstep session's).
struct SimClient {
	std::unique_ptr<LobbyClient> c;
	std::unique_ptr<AutoMatch> am;
	std::vector<std::pair<Endpoint, std::string>> other;
	std::vector<std::string> log;
	Endpoint self;
	bool ticking = true;
};

struct World {
	SimNet net;
	std::unique_ptr<Broker> broker;
	std::vector<std::unique_ptr<SimClient>> clients;
	BrokerConfig bcfg;

	World() {
		bcfg.seed = 99;
		broker = std::make_unique<Broker>(bcfg, net.sender(kBroker));
		net.add_host(kBroker, nullptr, [this](const Endpoint& f, const uint8_t* p, size_t n) {
			broker->on_packet(f, p, n, net.now);
		});
	}
	SimClient* add(const Endpoint& self, Nat* nat, const std::string& nick, uint64_t profile, const std::string& room,
	               bool force_relay = false, bool lan_candidate = true, int rounds = 0) {
		auto sc = std::make_unique<SimClient>();
		sc->self = self;
		ClientConfig cc;
		cc.broker = kBroker;
		cc.nick = nick;
		cc.profile_id = profile;
		cc.version = "test";
		cc.force_relay = force_relay;
		cc.seed = uint32_t(self.ip ^ self.port);
		if (lan_candidate) cc.candidates.push_back(self);
		sc->c = std::make_unique<LobbyClient>(cc, net.sender(self));
		sc->am = std::make_unique<AutoMatch>(room, 2, nick, rounds);
		SimClient* raw = sc.get();
		net.add_host(self, nat, [this, raw](const Endpoint& f, const uint8_t* p, size_t n) {
			if (!raw->c->on_packet(f, p, n, net.now)) raw->other.emplace_back(f, std::string(p, p + n));
		});
		clients.push_back(std::move(sc));
		return raw;
	}
	void run(double seconds, bool automatch = true) {
		net.run_until(net.now + seconds, [&](double now) {
			broker->tick(now);
			for (auto& sc : clients) {
				if (!sc->ticking) continue;
				sc->c->tick(now);
				if (automatch && sc->c->phase() != Phase::Started) {
					const std::string line = sc->am->step(*sc->c, now);
					if (!line.empty()) sc->log.push_back(line);
				}
			}
		});
	}
	bool started(double max_s) {
		for (double t = 0; t < max_s; t += 0.1) {
			run(0.1);
			bool all = true;
			for (auto& sc : clients) all = all && sc->c->phase() == Phase::Started;
			if (all) return true;
		}
		return false;
	}
};

void dump(const World& w) {
	for (const auto& sc : w.clients) {
		std::fprintf(stderr, "  client %s phase %s mode %s\n", sc->self.str().c_str(), phase_name(sc->c->phase()),
		             link_mode_name(sc->c->link_mode()));
		for (const auto& l : sc->log) std::fprintf(stderr, "    %s\n", l.c_str());
	}
}

// After START: a session datagram from a to b over the link START chose arrives at b, from the
// address b's session expects (the peer's path, or the broker when relayed).
bool session_datagram(World& w, SimClient* a, SimClient* b) {
	std::vector<uint8_t> d = a->c->relay_prefix();
	const char msg[] = "TTN1 lockstep";
	d.insert(d.end(), msg, msg + sizeof msg - 1);
	w.net.send(a->self, a->c->session_peer(), d.data(), d.size());
	b->other.clear();
	w.run(0.05, false);
	for (const auto& [from, s] : b->other)
		if (s == "TTN1 lockstep") return from == b->c->session_peer() || (b->c->start().mode == kLinkDirect);
	return false;
}

}  // namespace

RT_TEST(proto_roundtrip) {
	RoomMsg m;
	m.id = 0x1234;
	m.name = "방 one";
	m.state = kRoomFull;
	m.delay = 3;
	m.mode = kLinkRelay;
	m.your_slot = 1;
	m.key = 0xabcdef01;
	Member a;
	a.slot = 0;
	a.cid = 5;
	a.nick = "철권";
	a.ready = 1;
	a.broker_rtt_ms = 12;
	a.peer_rtt_ms = 34;
	m.members = {a, a};
	m.members[1].slot = 1;
	Writer w = begin(kRoom, 9, 10);
	m.write(w);
	Reader r(w.b.data(), w.b.size());
	Header h;
	RT_CHECK(read_header(r, &h));
	RT_CHECK_EQ(h.type, kRoom);
	RT_CHECK_EQ(h.cid, 9);
	RT_CHECK_EQ(h.token, 10);
	RoomMsg back;
	RT_CHECK(back.read(r));
	RT_CHECK(back.name == m.name);
	RT_CHECK(back.members.size() == 2 && back.members[0].nick == "철권" && back.members[1].slot == 1);
	RT_CHECK_EQ(back.key, m.key);
	// Names: control characters dropped, cut at a UTF-8 boundary.
	RT_CHECK(clean_name("  a\tb\x01  ", 24) == "ab");
	const std::string k = clean_name("가나다라마바사아자차카타파하", 10);  // 3 bytes each
	RT_CHECK_EQ(k.size(), 9);
}

// The match length: optional trailing fields in ROOM, START and CREATE, a trailing block in ROOMS; an
// older writer's datagram (without them) reads as 0, not given.
RT_TEST(proto_rounds) {
	RoomMsg m;
	m.id = 7;
	m.name = "r";
	m.rounds = 3;
	Writer w = begin(kRoom, 1, 2);
	m.write(w);
	{
		Reader r(w.b.data(), w.b.size());
		Header h;
		RoomMsg back;
		RT_CHECK(read_header(r, &h) && back.read(r));
		RT_CHECK_EQ(back.rounds, 3);
	}
	{
		Reader r(w.b.data(), w.b.size() - 1);  // as an older broker writes it
		Header h;
		RoomMsg back;
		RT_CHECK(read_header(r, &h) && back.read(r));
		RT_CHECK_EQ(back.rounds, 0);
	}
	StartMsg s;
	s.peer_nick = "p";
	s.rounds = 2;
	Writer ws = begin(kStart, 1, 2);
	s.write(ws);
	{
		Reader r(ws.b.data(), ws.b.size());
		Header h;
		StartMsg back;
		RT_CHECK(read_header(r, &h) && back.read(r));
		RT_CHECK_EQ(back.rounds, 2);
		RT_CHECK(back.peer_nick == "p");
	}
	{
		Reader r(ws.b.data(), ws.b.size() - 1);
		Header h;
		StartMsg back;
		RT_CHECK(read_header(r, &h) && back.read(r));
		RT_CHECK_EQ(back.rounds, 0);
	}
	RoomsMsg l;
	l.total = 2;
	l.rooms.resize(2);
	l.rooms[0].name = "a";
	l.rooms[0].rounds = 3;
	l.rooms[1].name = "b";
	l.rooms[1].rounds = 2;
	Writer wl = begin(kRooms, 1, 0);
	l.write(wl);
	{
		Reader r(wl.b.data(), wl.b.size());
		Header h;
		RoomsMsg back;
		RT_CHECK(read_header(r, &h) && back.read(r));
		RT_CHECK(back.rooms.size() == 2 && back.rooms[0].rounds == 3 && back.rooms[1].rounds == 2);
	}
	{
		Reader r(wl.b.data(), wl.b.size() - 4);  // without the block (an older broker)
		Header h;
		RoomsMsg back;
		RT_CHECK(read_header(r, &h) && back.read(r));
		RT_CHECK(back.rooms.size() == 2 && back.rooms[0].rounds == 0 && back.rooms[1].rounds == 0);
	}
	RT_CHECK_EQ(clean_rounds(6), 0);
	RT_CHECK_EQ(clean_rounds(-1), 0);
	RT_CHECK_EQ(clean_rounds(5), 5);
}

// The room's match length goes from CREATE to the room list, ROOM and both STARTs; a CREATE without it
// (an older client) gives 0.
RT_TEST(room_rounds) {
	{
		World w;
		SimClient* a = w.add(ep(1, 1, 1, 1, 5000), nullptr, "alice", 42, "dojo", false, true, 2);
		w.run(1.0);
		SimClient* b = w.add(ep(2, 2, 2, 2, 6000), nullptr, "bob", 42, "dojo", false, true, 3);  // joins: its own unused
		const bool ok = w.started(10);
		RT_CHECK(ok);
		if (!ok) return dump(w);
		RT_CHECK_EQ(a->c->start().rounds, 2);
		RT_CHECK_EQ(b->c->start().rounds, 2);
		RT_CHECK_EQ(a->c->room().rounds, 2);
		RT_CHECK_EQ(b->c->room().rounds, 2);
		// b listed the room before joining it
		bool listed = false;
		for (const RoomInfo& ri : b->c->rooms()) listed = listed || (ri.name == "dojo" && ri.rounds == 2);
		RT_CHECK(listed);
	}
	{
		World w;
		SimClient* a = w.add(ep(1, 1, 1, 1, 5000), nullptr, "alice", 42, "old");  // no rounds: an older client
		w.run(1.0);
		SimClient* b = w.add(ep(2, 2, 2, 2, 6000), nullptr, "bob", 42, "old", false, true, 3);
		RT_CHECK(w.started(10));
		RT_CHECK_EQ(a->c->start().rounds, 0);
		RT_CHECK_EQ(b->c->start().rounds, 0);
	}
}

RT_TEST(proto_fuzz) {
	// Random and truncated datagrams must neither crash the broker or a client nor change state.
	World w;
	SimClient* a = w.add(ep(10, 0, 0, 2, 5000), nullptr, "a", 1, "");
	w.run(0.5);
	uint32_t x = 1;
	auto rnd = [&] {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		return x;
	};
	std::vector<uint8_t> valid;
	{
		Writer v = begin(kCreate, a->c->cid(), 0);
		v.str("room", kMaxRoomName);
		v.u8(2);
		valid = v.b;
	}
	for (int i = 0; i < 20000; ++i) {
		std::vector<uint8_t> b(rnd() % 80);
		for (auto& c : b) c = uint8_t(rnd());
		if (i % 3 == 0 && b.size() >= 6) {
			b[0] = 'T';
			b[1] = 'T';
			b[2] = 'B';
			b[3] = '1';
			b[4] = kProtoVersion;
			b[5] = uint8_t(rnd() % 26);
		}
		if (i % 7 == 0) b.assign(valid.begin(), valid.begin() + long(rnd() % valid.size()));
		w.broker->on_packet(ep(9, 9, 9, uint8_t(i), 1), b.data(), b.size(), w.net.now);
		a->c->on_packet(kBroker, b.data(), b.size(), w.net.now);
	}
	RT_CHECK_EQ(w.broker->rooms(), 1);  // a's own room only
	RT_CHECK(w.broker->stats().bad > 0);
}

RT_TEST(lobby_create_join_start) {
	World w;
	SimClient* a = w.add(ep(1, 1, 1, 1, 5000), nullptr, "alice", 42, "dojo");
	w.run(1.0);
	SimClient* b = w.add(ep(2, 2, 2, 2, 6000), nullptr, "bob", 42, "dojo");
	const bool ok = w.started(10);
	RT_CHECK(ok);
	if (!ok) return dump(w);
	const StartMsg& sa = a->c->start();
	const StartMsg& sb = b->c->start();
	RT_CHECK_EQ(sa.your_slot, 0);  // the creator is P1
	RT_CHECK_EQ(sb.your_slot, 1);
	RT_CHECK_EQ(sa.session, sb.session);
	RT_CHECK_EQ(sa.key, sb.key);
	RT_CHECK_EQ(sa.delay, 2);
	RT_CHECK_EQ(sa.mode, kLinkDirect);
	RT_CHECK(sa.peer_nick == "bob" && sb.peer_nick == "alice");
	RT_CHECK(sa.peer == b->self && sb.peer == a->self);
	RT_CHECK(session_datagram(w, a, b));
	RT_CHECK(session_datagram(w, b, a));
	RT_CHECK_EQ(w.broker->stats().links_direct, 1);
	RT_CHECK(a->c->relay_prefix().empty());
}

RT_TEST(punch_open) {
	// One side behind a port-restricted NAT, the other public: the public side's first packets
	// are filtered until the NATed side has sent to it; punching gets through.
	World w;
	Nat* n = w.net.add_nat(ep(3, 3, 3, 3, 0).ip, NatKind::PortRestricted);
	SimClient* a = w.add(ep(192, 168, 1, 10, 5000), n, "a", 7, "r");
	w.run(0.5);
	SimClient* b = w.add(ep(4, 4, 4, 4, 6000), nullptr, "b", 7, "r");
	RT_CHECK(w.started(10));
	RT_CHECK_EQ(a->c->start().mode, kLinkDirect);
	RT_CHECK_EQ(b->c->start().peer.ip, n->public_ip);
	RT_CHECK(session_datagram(w, a, b));
	RT_CHECK(session_datagram(w, b, a));
}

RT_TEST(punch_cone_nats) {
	// Both behind port-restricted cone NATs (most home routers [T]): the simultaneous punch opens
	// both; the path is each other's public mapping.
	World w;
	Nat* na = w.net.add_nat(ep(5, 5, 5, 5, 0).ip, NatKind::PortRestricted);
	Nat* nb = w.net.add_nat(ep(6, 6, 6, 6, 0).ip, NatKind::PortRestricted);
	SimClient* a = w.add(ep(192, 168, 1, 10, 5000), na, "a", 7, "r");
	SimClient* b = w.add(ep(192, 168, 1, 10, 5001), nb, "b", 7, "r");
	const bool ok = w.started(10);
	RT_CHECK(ok);
	if (!ok) return dump(w);
	RT_CHECK_EQ(a->c->start().mode, kLinkDirect);
	RT_CHECK_EQ(a->c->start().peer.ip, nb->public_ip);
	RT_CHECK_EQ(b->c->start().peer.ip, na->public_ip);
	RT_CHECK(session_datagram(w, a, b));
	RT_CHECK(session_datagram(w, b, a));
	RT_CHECK(a->c->peer_rtt_ms() > 0);
}

// O5g: the room's round trip for the input delay: the smallest sample (the lobby's samples err upward by its
// UI frames); one spike (Wi-Fi) does not move it.
RT_TEST(robust_rtt) {
	std::deque<std::pair<double, double>> s;
	RT_CHECK(robust_rtt_ms(s) < 0);
	s.emplace_back(0.0, 33.6);  // two UI frames
	RT_CHECK(robust_rtt_ms(s) > 33);
	s.emplace_back(0.5, 17.4);
	s.emplace_back(1.0, 78.0);  // a spike
	s.emplace_back(1.5, 16.8);
	RT_CHECK(robust_rtt_ms(s) < 17.0);
}

RT_TEST(punch_same_nat_lan) {
	// Two players behind one router that does not hairpin: their LAN addresses connect them.
	World w;
	Nat* n = w.net.add_nat(ep(7, 7, 7, 7, 0).ip, NatKind::PortRestricted, false);
	SimClient* a = w.add(ep(192, 168, 0, 2, 5000), n, "a", 7, "r");
	SimClient* b = w.add(ep(192, 168, 0, 3, 5000), n, "b", 7, "r");
	RT_CHECK(w.started(10));
	RT_CHECK_EQ(a->c->start().mode, kLinkDirect);
	RT_CHECK(a->c->start().peer == b->self);
	RT_CHECK(b->c->start().peer == a->self);
	RT_CHECK(session_datagram(w, a, b));
	RT_CHECK(session_datagram(w, b, a));
}

RT_TEST(symmetric_nat_relays) {
	// A symmetric NAT (a new public port per destination) against a port-restricted one: no
	// punch can succeed; after the punch time the broker relays.
	World w;
	Nat* na = w.net.add_nat(ep(8, 8, 8, 8, 0).ip, NatKind::Symmetric);
	Nat* nb = w.net.add_nat(ep(9, 9, 9, 9, 0).ip, NatKind::PortRestricted);
	SimClient* a = w.add(ep(10, 0, 0, 5, 5000), na, "a", 7, "r");
	SimClient* b = w.add(ep(10, 0, 1, 5, 5000), nb, "b", 7, "r");
	const bool ok = w.started(15);
	RT_CHECK(ok);
	if (!ok) return dump(w);
	RT_CHECK_EQ(a->c->start().mode, kLinkRelay);
	RT_CHECK_EQ(b->c->start().mode, kLinkRelay);
	RT_CHECK(a->c->session_peer() == kBroker);
	RT_CHECK(!a->c->relay_prefix().empty());
	RT_CHECK(session_datagram(w, a, b));
	RT_CHECK(session_datagram(w, b, a));
	RT_CHECK(w.broker->stats().relayed >= 2);
	RT_CHECK_EQ(w.broker->stats().links_relay, 1);
	// Peer pings went through the relay while the room waited.
	RT_CHECK(a->c->peer_rtt_ms() >= 0.02 * 1000 - 1);
}

RT_TEST(force_relay) {
	World w;
	SimClient* a = w.add(ep(1, 1, 1, 1, 5000), nullptr, "a", 7, "r", true);
	SimClient* b = w.add(ep(2, 2, 2, 2, 6000), nullptr, "b", 7, "r");
	RT_CHECK(w.started(10));
	RT_CHECK_EQ(a->c->start().mode, kLinkRelay);
	RT_CHECK_EQ(b->c->start().mode, kLinkRelay);
	RT_CHECK(session_datagram(w, a, b));
	RT_CHECK(session_datagram(w, b, a));
	// Without a punch, the relay is chosen at once, not after the punch time.
	RT_CHECK(w.net.now < 3.0);
}

RT_TEST(profile_refused) {
	World w;
	SimClient* a = w.add(ep(1, 1, 1, 1, 5000), nullptr, "a", 7, "r");
	w.run(1.0);
	SimClient* b = w.add(ep(2, 2, 2, 2, 6000), nullptr, "b", 8, "r");
	w.run(0.5, false);
	b->c->list();
	w.run(0.5, false);
	RT_CHECK_EQ(b->c->rooms().size(), 1);
	RT_CHECK_EQ(b->c->rooms()[0].compatible, 0);
	b->c->join(b->c->rooms()[0].id);
	w.run(0.5, false);
	RT_CHECK_EQ(b->c->error_code(), kErrProfile);
	RT_CHECK(b->c->phase() == Phase::Lobby);
	RT_CHECK(a->c->phase() == Phase::Room);
	RT_CHECK_EQ(a->c->room().members.size(), 1);
}

RT_TEST(leave_and_timeout) {
	World w;
	SimClient* a = w.add(ep(1, 1, 1, 1, 5000), nullptr, "a", 7, "r");
	w.run(1.0);
	SimClient* b = w.add(ep(2, 2, 2, 2, 6000), nullptr, "b", 7, "r");
	w.run(0.5, false);
	b->c->join(a->c->room().id);
	w.run(1.0, false);
	RT_CHECK_EQ(a->c->room().members.size(), 2);
	RT_CHECK(b->c->phase() == Phase::Room);
	b->c->leave();
	w.run(0.5, false);
	RT_CHECK(b->c->phase() == Phase::Lobby);
	RT_CHECK_EQ(a->c->room().members.size(), 1);
	RT_CHECK_EQ(a->c->room().state, kRoomOpen);
	// b joins again, then falls silent: the broker drops it and a's room opens again.
	b->c->join(a->c->room().id);
	w.run(1.0, false);
	RT_CHECK_EQ(a->c->room().members.size(), 2);
	b->ticking = false;
	w.net.add_host(b->self, nullptr, [](const Endpoint&, const uint8_t*, size_t) {});
	w.run(w.bcfg.client_timeout_s + 3, false);
	RT_CHECK_EQ(w.broker->clients(), 1);
	RT_CHECK_EQ(a->c->room().members.size(), 1);
	RT_CHECK_EQ(a->c->room().members[0].slot, 0);
	RT_CHECK(w.broker->stats().timed_out >= 1);
	// a leaves: the room closes.
	a->c->leave();
	w.run(0.5, false);
	RT_CHECK_EQ(w.broker->rooms(), 0);
}

RT_TEST(rate_limit) {
	World w;
	SimClient* a = w.add(ep(1, 1, 1, 1, 5000), nullptr, "a", 7, "");
	w.run(1.0);
	// A flood of requests from one address: most are dropped; another client is unaffected.
	const Endpoint flood = ep(66, 6, 6, 6, 1);
	std::vector<uint8_t> b = begin(kList, 1, 2).b;
	b.push_back(0);
	b.push_back(0);
	for (int i = 0; i < 2000; ++i) w.broker->on_packet(flood, b.data(), b.size(), w.net.now);
	RT_CHECK(w.broker->stats().rate_dropped >= 1800);
	const uint32_t seq = a->c->rooms_seq();
	a->c->list();
	w.run(0.2, false);
	RT_CHECK(a->c->rooms_seq() > seq);
}

RT_TEST(duplicate_rooms_merge) {
	// Two players start at the same moment with the same room name: both create one; the room
	// with the higher id is given up for the other.
	World w;
	SimClient* a = w.add(ep(1, 1, 1, 1, 5000), nullptr, "a", 7, "same");
	SimClient* b = w.add(ep(2, 2, 2, 2, 6000), nullptr, "b", 7, "same");
	const bool ok = w.started(20);
	RT_CHECK(ok);
	if (!ok) return dump(w);
	RT_CHECK(a->c->start().room == b->c->start().room);
	RT_CHECK_EQ(w.broker->rooms(), 1);
}

RT_TEST(rematch) {
	World w;
	SimClient* a = w.add(ep(1, 1, 1, 1, 5000), nullptr, "a", 7, "r");
	SimClient* b = w.add(ep(2, 2, 2, 2, 6000), nullptr, "b", 7, "r");
	RT_CHECK(w.started(10));
	const uint32_t s1 = a->c->start().session;
	a->c->match_end();
	b->c->match_end();
	w.run(0.5, false);
	RT_CHECK(a->c->phase() == Phase::Room);
	RT_CHECK_EQ(a->c->room().state, kRoomFull);
	RT_CHECK_EQ(a->c->room().mode, kLinkDirect);  // the link stays
	a->c->ready(true);
	b->c->ready(true);
	w.run(0.5, false);
	RT_CHECK(a->c->phase() == Phase::Started && b->c->phase() == Phase::Started);
	RT_CHECK(a->c->start().session != s1);
	RT_CHECK_EQ(a->c->start().session, b->c->start().session);
	RT_CHECK_EQ(w.broker->stats().matches_started, 2);
}

RT_TEST(loopback_sockets) {
	// The broker and two clients on real sockets on 127.0.0.1: direct, then relayed; a session
	// datagram each way over the chosen path.
	for (int relay = 0; relay < 2; ++relay) {
		UdpSocket bs;
		std::string err;
		RT_CHECK(bs.open(0, &err));
		if (!bs.is_open()) return;
		BrokerConfig bc;
		Broker broker(bc, [&](const Endpoint& to, const uint8_t* p, size_t n) { bs.send(to, p, n); });
		std::atomic<bool> stop{false};
		std::thread bt([&] {
			uint8_t buf[2048];
			while (!stop) {
				bs.wait(5);
				for (;;) {
					Endpoint f;
					const long n = bs.recv(&f, buf, sizeof buf);
					if (n < 0) break;
					broker.on_packet(f, buf, size_t(n), steady_now());
				}
				broker.tick(steady_now());
			}
		});
		const Endpoint be = ep(127, 0, 0, 1, bs.port());
		struct Side {
			UdpSocket s;
			std::unique_ptr<LobbyClient> c;
			std::unique_ptr<AutoMatch> am;
			std::string got;
			Endpoint got_from;
			std::vector<std::string> log;
		} sd[2];
		for (int i = 0; i < 2; ++i) {
			RT_CHECK(sd[i].s.open(0, &err));
			ClientConfig cc;
			cc.broker = be;
			cc.nick = i ? "joiner" : "host";
			cc.profile_id = 5;
			cc.force_relay = relay && i == 1;
			cc.candidates.push_back(ep(127, 0, 0, 1, sd[i].s.port()));
			UdpSocket* s = &sd[i].s;
			sd[i].c = std::make_unique<LobbyClient>(cc, [s](const Endpoint& to, const uint8_t* p, size_t n) { s->send(to, p, n); });
			sd[i].am = std::make_unique<AutoMatch>("loop", 2, cc.nick);
		}
		const double t_end = steady_now() + 20;
		while (steady_now() < t_end && !(sd[0].c->phase() == Phase::Started && sd[1].c->phase() == Phase::Started))
			for (auto& s : sd) {
				pump(*s.c, s.s, 2, 0);
				if (s.c->phase() != Phase::Started) {
					const std::string line = s.am->step(*s.c, steady_now());
					if (!line.empty()) s.log.push_back(line);
				}
			}
		const bool both = sd[0].c->phase() == Phase::Started && sd[1].c->phase() == Phase::Started;
		RT_CHECK(both);
		if (!both)
			for (auto& s : sd) {
				std::fprintf(stderr, "  side phase %s room %08x members %zu mode %s\n", phase_name(s.c->phase()),
				             s.c->room().id, s.c->room().members.size(), link_mode_name(s.c->room().mode));
				for (const auto& l : s.log) std::fprintf(stderr, "    %s\n", l.c_str());
			}
		RT_CHECK_EQ(sd[0].c->start().mode, relay ? kLinkRelay : kLinkDirect);
		for (int i = 0; i < 2; ++i) {
			std::vector<uint8_t> d = sd[i].c->relay_prefix();
			const std::string msg = "TTN1 from " + std::to_string(i);
			d.insert(d.end(), msg.begin(), msg.end());
			sd[i].s.send(sd[i].c->session_peer(), d);
		}
		const double t2 = steady_now() + 2;
		while (steady_now() < t2 && (sd[0].got.empty() || sd[1].got.empty()))
			for (auto& s : sd)
				pump(*s.c, s.s, 2, 0, [&](const Endpoint& f, const uint8_t* p, size_t n) {
					s.got.assign(reinterpret_cast<const char*>(p), n);
					s.got_from = f;
				});
		RT_CHECK(sd[0].got == "TTN1 from 1");
		RT_CHECK(sd[1].got == "TTN1 from 0");
		RT_CHECK(sd[0].got_from == sd[0].c->session_peer());
		RT_CHECK(sd[1].got_from == sd[1].c->session_peer());
		std::printf("  %s: peer rtt %.2f ms, broker rtt %.2f ms\n", relay ? "relay" : "direct", sd[0].c->peer_rtt_ms(),
		            sd[0].c->broker_rtt_ms());
		stop = true;
		bt.join();
	}
}

RT_TEST_MAIN()
