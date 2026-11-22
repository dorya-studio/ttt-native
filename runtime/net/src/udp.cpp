// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_net's UDP layer: udp.h.
#include "rt_net/udp.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace rt::net {

namespace {
#if defined(_WIN32)
using sock_t = SOCKET;
using socklen_type = int;
#else
using sock_t = int;
using socklen_type = socklen_t;
#endif

sockaddr_in to_sa(const Endpoint& e) {
	sockaddr_in a{};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(e.ip);
	a.sin_port = htons(e.port);
	return a;
}
}  // namespace

std::string Endpoint::str() const {
	char b[32];
	std::snprintf(b, sizeof b, "%u.%u.%u.%u:%u", unsigned(ip >> 24), unsigned((ip >> 16) & 255), unsigned((ip >> 8) & 255),
	              unsigned(ip & 255), unsigned(port));
	return b;
}

bool Endpoint::is_private() const {
	const uint32_t a = ip >> 24, b = (ip >> 16) & 255;
	return a == 10 || a == 127 || (a == 172 && b >= 16 && b < 32) || (a == 192 && b == 168) || (a == 169 && b == 254) ||
	       (a == 100 && b >= 64 && b < 128);
}

bool net_init(std::string* err) {
#if defined(_WIN32)
	static const int rc = [] {
		WSADATA wd;
		return WSAStartup(MAKEWORD(2, 2), &wd);
	}();
	if (rc != 0 && err) *err = "WSAStartup: " + std::to_string(rc);
	return rc == 0;
#else
	(void)err;
	return true;
#endif
}

std::string last_error() {
#if defined(_WIN32)
	return "winsock error " + std::to_string(WSAGetLastError());
#else
	return std::strerror(errno);
#endif
}

bool resolve(const std::string& host_port, uint16_t default_port, Endpoint* out, std::string* err) {
	if (!net_init(err)) return false;
	std::string host = host_port;
	uint16_t port = default_port;
	const size_t c = host_port.rfind(':');
	if (c != std::string::npos) {
		host = host_port.substr(0, c);
		char* end = nullptr;
		const unsigned long p = std::strtoul(host_port.c_str() + c + 1, &end, 10);
		if (!end || *end || p == 0 || p > 65535) {
			if (err) *err = "bad port in " + host_port;
			return false;
		}
		port = uint16_t(p);
	}
	if (host.empty() || port == 0) {
		if (err) *err = "want HOST[:PORT], got '" + host_port + "'";
		return false;
	}
	addrinfo hints{}, *res = nullptr;
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	const int rc = ::getaddrinfo(host.c_str(), nullptr, &hints, &res);
	if (rc != 0 || !res) {
#if defined(_WIN32)
		if (err) *err = "cannot resolve " + host + ": error " + std::to_string(rc);
#else
		if (err) *err = "cannot resolve " + host + ": " + ::gai_strerror(rc);
#endif
		return false;
	}
	const auto* sa = reinterpret_cast<const sockaddr_in*>(res->ai_addr);
	out->ip = ntohl(sa->sin_addr.s_addr);
	out->port = port;
	::freeaddrinfo(res);
	return true;
}

uint32_t local_ip_toward(const Endpoint& to) {
	if (!net_init(nullptr)) return 0;
	const sock_t s = ::socket(AF_INET, SOCK_DGRAM, 0);
#if defined(_WIN32)
	if (s == INVALID_SOCKET) return 0;
#else
	if (s < 0) return 0;
#endif
	uint32_t ip = 0;
	const sockaddr_in a = to_sa(to);
	if (::connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0) {
		sockaddr_in me{};
		socklen_type l = sizeof me;
		if (::getsockname(s, reinterpret_cast<sockaddr*>(&me), &l) == 0) ip = ntohl(me.sin_addr.s_addr);
	}
#if defined(_WIN32)
	::closesocket(s);
#else
	::close(s);
#endif
	return ip;
}

UdpSocket::~UdpSocket() { close(); }

UdpSocket::UdpSocket(UdpSocket&& o) noexcept : fd_(o.fd_), port_(o.port_) { o.fd_ = kNone; }

UdpSocket& UdpSocket::operator=(UdpSocket&& o) noexcept {
	if (this != &o) {
		close();
		fd_ = o.fd_;
		port_ = o.port_;
		o.fd_ = kNone;
	}
	return *this;
}

intptr_t UdpSocket::release() {
	const intptr_t f = fd_;
	fd_ = kNone;
	return f;
}

void UdpSocket::close() {
	if (fd_ == kNone) return;
#if defined(_WIN32)
	::closesocket(sock_t(fd_));
#else
	::close(int(fd_));
#endif
	fd_ = kNone;
}

bool UdpSocket::open(uint16_t port, std::string* err) {
	close();
	if (!net_init(err)) return false;
	const sock_t s = ::socket(AF_INET, SOCK_DGRAM, 0);
#if defined(_WIN32)
	if (s == INVALID_SOCKET) {
#else
	if (s < 0) {
#endif
		if (err) *err = "socket: " + last_error();
		return false;
	}
	fd_ = intptr_t(s);
	const sockaddr_in a = to_sa(Endpoint{0, port});
	if (::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {
		if (err) *err = "bind port " + std::to_string(port) + ": " + last_error();
		close();
		return false;
	}
	sockaddr_in me{};
	socklen_type l = sizeof me;
	if (::getsockname(s, reinterpret_cast<sockaddr*>(&me), &l) == 0) port_ = ntohs(me.sin_port);
#if defined(_WIN32)
	u_long on = 1;
	::ioctlsocket(s, FIONBIO, &on);
	// No WSAECONNRESET on reads after a send to a port nobody listens on (punching does that).
	BOOL off = FALSE;
	DWORD n = 0;
	::WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &n, nullptr, nullptr);
#else
	::fcntl(s, F_SETFL, ::fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
	return true;
}

bool UdpSocket::send(const Endpoint& to, const void* p, size_t n) {
	if (fd_ == kNone || !to.valid()) return false;
	const sockaddr_in a = to_sa(to);
	const long long r = ::sendto(sock_t(fd_), static_cast<const char*>(p), int(n), 0, reinterpret_cast<const sockaddr*>(&a),
	                             socklen_type(sizeof a));
	return r == (long long)n;
}

long UdpSocket::recv(Endpoint* from, void* buf, size_t cap) {
	if (fd_ == kNone) return -1;
	sockaddr_in a{};
	socklen_type l = sizeof a;
	const long long r =
	    ::recvfrom(sock_t(fd_), static_cast<char*>(buf), int(cap), 0, reinterpret_cast<sockaddr*>(&a), &l);
	if (r < 0) return -1;
	if (from) {
		from->ip = ntohl(a.sin_addr.s_addr);
		from->port = ntohs(a.sin_port);
	}
	return long(r);
}

void UdpSocket::wait(int timeout_ms) {
	if (fd_ == kNone) return;
#if defined(_WIN32)
	WSAPOLLFD pfd{sock_t(fd_), POLLRDNORM, 0};
	::WSAPoll(&pfd, 1, timeout_ms);
#else
	pollfd pfd{int(fd_), POLLIN, 0};
	::poll(&pfd, 1, timeout_ms);
#endif
}

}  // namespace rt::net
