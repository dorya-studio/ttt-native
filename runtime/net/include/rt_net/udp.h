// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_net's UDP layer (O3, runtime/net/README.md): an IPv4 endpoint and a non-blocking UDP socket
// on POSIX and Winsock, the few calls the broker (broker.h) and the rendezvous client
// (rendezvous.h) need. C++17, no dependency.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rt::net {

// An IPv4 address and port, both in host byte order. ip 0 = unset.
struct Endpoint {
	uint32_t ip = 0;
	uint16_t port = 0;
	bool valid() const { return ip != 0 && port != 0; }
	bool operator==(const Endpoint& o) const { return ip == o.ip && port == o.port; }
	bool operator!=(const Endpoint& o) const { return !(*this == o); }
	bool operator<(const Endpoint& o) const { return ip != o.ip ? ip < o.ip : port < o.port; }
	std::string str() const;  // "a.b.c.d:port"
	// A private (RFC 1918), loopback, link-local or CGNAT (100.64/10) address.
	bool is_private() const;
};

// "HOST[:PORT]" with HOST a dotted address or a name (resolved, IPv4); default_port when no port.
bool resolve(const std::string& host_port, uint16_t default_port, Endpoint* out, std::string* err);
// The local address the system would send from towards `to` (a connected UDP socket's name, no
// packet sent); 0 when unknown. The rendezvous client offers it to its peer as a LAN candidate.
uint32_t local_ip_toward(const Endpoint& to);

class UdpSocket {
public:
	UdpSocket() = default;
	~UdpSocket();
	UdpSocket(const UdpSocket&) = delete;
	UdpSocket& operator=(const UdpSocket&) = delete;
	UdpSocket(UdpSocket&& o) noexcept;
	UdpSocket& operator=(UdpSocket&& o) noexcept;

	// Binds 0.0.0.0:port (0: any) and makes the socket non-blocking.
	bool open(uint16_t port, std::string* err);
	bool is_open() const { return fd_ != kNone; }
	uint16_t port() const { return port_; }
	// The OS handle (an int on POSIX, a SOCKET on Windows), e.g. to hand to the lockstep session.
	intptr_t fd() const { return fd_; }
	// Gives the handle away (the socket no longer closes it).
	intptr_t release();
	void close();

	bool send(const Endpoint& to, const void* p, size_t n);
	bool send(const Endpoint& to, const std::vector<uint8_t>& b) { return send(to, b.data(), b.size()); }
	// One datagram, or -1 when none is waiting.
	long recv(Endpoint* from, void* buf, size_t cap);
	// Waits until a datagram is readable or timeout_ms passes.
	void wait(int timeout_ms);

	static constexpr intptr_t kNone = -1;

private:
	intptr_t fd_ = kNone;
	uint16_t port_ = 0;
};

// Winsock start-up (a no-op elsewhere); safe to call more than once.
bool net_init(std::string* err);
// The last socket error as text.
std::string last_error();

}  // namespace rt::net
