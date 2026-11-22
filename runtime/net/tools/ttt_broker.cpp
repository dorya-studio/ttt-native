// SPDX-License-Identifier: GPL-3.0-or-later
//
// ttt-broker: the online versus broker (runtime/net/README.md, PROTOCOL.md). One UDP
// port; introduces peers (rooms, their addresses, the hole punch) and relays a room's datagrams
// when punching fails. Runs on Linux, macOS and Windows; no state on disk.
//
//   ttt-broker [--port 47700] [--log] [--stats S] [--max-clients N] [--timeout S] [--punch S]
//   ttt-broker --client HOST[:PORT] [--name N] [--room R] [--relay] [--seconds S]
// The second form is a test client: it finds an opponent through the broker like rt-boot
// --net-broker does, then measures the round trip over the chosen link (direct or relayed) with
// 30 probes a second for S seconds and prints it (the relay's cost, NAT checks without the game).
#include <algorithm>
#include <atomic>
#include <clocale>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "rt_net/broker.h"
#include "rt_net/rendezvous.h"
#include "rt_net/udp.h"

namespace {
std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

void usage() {
	std::fprintf(stderr,
	             "usage: ttt-broker [options]\n"
	             "  --port N          UDP port (default %u)\n"
	             "  --log             a line per event (registrations, rooms, links, matches)\n"
	             "  --stats S         print the counters every S seconds (default 60; 0: never)\n"
	             "  --max-clients N   at most N registered clients (default 512)\n"
	             "  --timeout S       drop a client silent for S seconds (default 20)\n"
	             "  --punch S         clients punch for S seconds before the relay (default 3)\n"
	             "test client: ttt-broker --client HOST[:PORT] [--name N] [--room R] [--relay] [--seconds S]\n",
	             unsigned(rt::net::kDefaultBrokerPort));
}

void print_stats(const rt::net::Broker& b) {
	const rt::net::BrokerStats& s = b.stats();
	std::printf("broker stats clients %zu rooms %zu registered %llu timed_out %llu rooms_created %llu matches %llu "
	            "links_direct %llu links_relay %llu received %llu sent %llu relayed %llu relayed_bytes %llu bad %llu "
	            "rate_dropped %llu\n",
	            b.clients(), b.rooms(), (unsigned long long)s.registered, (unsigned long long)s.timed_out,
	            (unsigned long long)s.rooms_created, (unsigned long long)s.matches_started,
	            (unsigned long long)s.links_direct, (unsigned long long)s.links_relay, (unsigned long long)s.received,
	            (unsigned long long)s.sent, (unsigned long long)s.relayed, (unsigned long long)s.relayed_bytes,
	            (unsigned long long)s.bad, (unsigned long long)s.rate_dropped);
	std::fflush(stdout);
}
// The test client: AutoMatch, then probes over the link ("TTP?" datagrams: 'q' asks, 'a' answers).
int run_client(const std::string& broker, const std::string& name, const std::string& room, bool relay, double seconds) {
	using namespace rt::net;
	Endpoint be;
	std::string err;
	UdpSocket s;
	if (!resolve(broker, kDefaultBrokerPort, &be, &err) || !s.open(0, &err)) {
		std::fprintf(stderr, "ttt-broker: %s\n", err.c_str());
		return 1;
	}
	ClientConfig cc;
	cc.broker = be;
	cc.nick = name;
	cc.profile_id = 0x7e57;
	cc.version = "ttt-broker client";
	cc.force_relay = relay;
	if (const uint32_t lip = local_ip_toward(be)) cc.candidates.push_back(Endpoint{lip, s.port()});
	LobbyClient c(cc, [&s](const Endpoint& to, const uint8_t* p, size_t n) { s.send(to, p, n); });
	AutoMatch am(room, 2, name);
	const double t_end = steady_now() + 300;
	while (c.phase() != Phase::Started && !g_stop && steady_now() < t_end) {
		pump(c, s, 10, 0);
		const std::string line = am.step(c, steady_now());
		if (!line.empty()) std::printf("%s\n", line.c_str());
		std::fflush(stdout);
	}
	if (c.phase() != Phase::Started) return 3;
	const StartMsg& st = c.start();
	const Endpoint peer = c.session_peer();
	std::printf("start: P%d vs %s, link %s, peer %s, lobby peer rtt %.2f ms, broker rtt %.2f ms\n", st.your_slot + 1,
	            st.peer_nick.c_str(), link_mode_name(st.mode), peer.str().c_str(), c.peer_rtt_ms(), c.broker_rtt_ms());
	const std::vector<uint8_t> prefix = c.relay_prefix(), keep = c.keepalive_packet();
	std::vector<double> rtts;
	uint64_t sent = 0;
	const double t0 = steady_now();
	double next = t0, last_keep = t0;
	uint8_t buf[2048];
	while (!g_stop && steady_now() - t0 < seconds + 1.0) {
		const double now = steady_now();
		if (now - t0 < seconds && now >= next) {
			next += 1.0 / 30;
			std::vector<uint8_t> d(prefix);
			const uint8_t h[4] = {'T', 'T', 'P', 'q'};
			d.insert(d.end(), h, h + 4);
			d.insert(d.end(), reinterpret_cast<const uint8_t*>(&now), reinterpret_cast<const uint8_t*>(&now) + sizeof now);
			s.send(peer, d);
			++sent;
		}
		if (now - last_keep > 3) {
			last_keep = now;
			s.send(be, keep);
		}
		s.wait(2);
		for (;;) {
			Endpoint f;
			const long n = s.recv(&f, buf, sizeof buf);
			if (n < 0) break;
			if (n != 4 + long(sizeof(double)) || buf[0] != 'T' || buf[1] != 'T' || buf[2] != 'P') continue;
			if (buf[3] == 'q') {
				std::vector<uint8_t> d(prefix);
				buf[3] = 'a';
				d.insert(d.end(), buf, buf + n);
				s.send(peer, d);
			} else if (buf[3] == 'a') {
				double t;
				std::memcpy(&t, buf + 4, sizeof t);
				rtts.push_back((steady_now() - t) * 1e3);
			}
		}
	}
	s.send(be, c.bye_packet());
	std::sort(rtts.begin(), rtts.end());
	double sum = 0;
	for (const double r : rtts) sum += r;
	auto pct = [&](double q) { return rtts.empty() ? -1.0 : rtts[size_t(q * double(rtts.size() - 1))]; };
	std::printf("probe link %s sent %llu answered %zu rtt_ms mean %.2f min %.2f p50 %.2f p95 %.2f max %.2f\n",
	            link_mode_name(st.mode), (unsigned long long)sent, rtts.size(), rtts.empty() ? -1.0 : sum / double(rtts.size()),
	            pct(0), pct(0.5), pct(0.95), pct(1));
	return rtts.empty() ? 4 : 0;
}

}  // namespace

extern "C" const char rc_provenance[];  // "TTT-PROVENANCE <commit> <clean|dirty>" (recomp/cmake/provenance.cmake)

int main(int argc, char** argv) {
	std::setlocale(LC_ALL, "C");
	if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {
		std::printf("ttt-broker %s\n", rc_provenance + sizeof("TTT-PROVENANCE ") - 1);
		return 0;
	}
	uint16_t port = rt::net::kDefaultBrokerPort;
	double stats_s = 60;
	rt::net::BrokerConfig cfg;
	std::string client, name = "probe", room;
	bool relay = false;
	double seconds = 10;
	for (int i = 1; i < argc; ++i) {
		const std::string a = argv[i];
		auto next = [&]() -> const char* {
			if (i + 1 >= argc) {
				std::fprintf(stderr, "ttt-broker: %s needs a value\n", a.c_str());
				std::exit(2);
			}
			return argv[++i];
		};
		if (a == "--port") port = uint16_t(std::strtoul(next(), nullptr, 10));
		else if (a == "--log") cfg.log = true;
		else if (a == "--stats") stats_s = std::atof(next());
		else if (a == "--max-clients") cfg.max_clients = size_t(std::strtoul(next(), nullptr, 10));
		else if (a == "--timeout") cfg.client_timeout_s = std::atof(next());
		else if (a == "--punch") cfg.punch_s = std::atof(next());
		else if (a == "--client") client = next();
		else if (a == "--name") name = next();
		else if (a == "--room") room = next();
		else if (a == "--relay") relay = true;
		else if (a == "--seconds") seconds = std::atof(next());
		else if (a == "-h" || a == "--help") {
			usage();
			return 0;
		} else {
			std::fprintf(stderr, "ttt-broker: unknown option %s\n", a.c_str());
			usage();
			return 2;
		}
	}
	std::signal(SIGINT, on_signal);
	std::signal(SIGTERM, on_signal);
	if (!client.empty()) return run_client(client, name, room, relay, seconds);
	cfg.link_deadline_s = cfg.punch_s + 2;
	rt::net::UdpSocket sock;
	std::string err;
	if (!sock.open(port, &err)) {
		std::fprintf(stderr, "ttt-broker: %s\n", err.c_str());
		return 1;
	}
	std::signal(SIGINT, on_signal);
	std::signal(SIGTERM, on_signal);
	rt::net::Broker broker(cfg, [&](const rt::net::Endpoint& to, const uint8_t* p, size_t n) { sock.send(to, p, n); });
	std::printf("ttt-broker: listening on UDP port %u (protocol %u)\n", unsigned(sock.port()), unsigned(rt::net::kProtoVersion));
	{
		// The address players type on this network (the interface toward the internet; nothing is sent).
		rt::net::Endpoint out;
		std::string rerr;
		const uint32_t lip = rt::net::resolve("8.8.8.8", 53, &out, &rerr) ? rt::net::local_ip_toward(out) : 0;
		if (lip) {
			const std::string a = rt::net::Endpoint{lip, sock.port()}.str();
			std::printf("ttt-broker: on this network, players enter %s as the broker\n"
			            "ttt-broker: over the internet: this network's public address, with UDP port %u forwarded to "
			            "this computer\n",
			            (sock.port() == rt::net::kDefaultBrokerPort ? a.substr(0, a.rfind(':')) : a).c_str(),
			            unsigned(sock.port()));
		}
		std::printf("ttt-broker: keep this window open while you play; Ctrl+C stops it\n");
	}
	std::fflush(stdout);
	uint8_t buf[2048];
	double last_stats = rt::net::steady_now();
	while (!g_stop) {
		sock.wait(20);
		const double now = rt::net::steady_now();
		for (int k = 0; k < 4096; ++k) {
			rt::net::Endpoint from;
			const long n = sock.recv(&from, buf, sizeof buf);
			if (n < 0) break;
			broker.on_packet(from, buf, size_t(n), now);
		}
		broker.tick(now);
		if (stats_s > 0 && now - last_stats >= stats_s) {
			last_stats = now;
			print_stats(broker);
		}
	}
	print_stats(broker);
	return 0;
}
