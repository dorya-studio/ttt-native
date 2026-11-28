// SPDX-License-Identifier: GPL-3.0-or-later
//
// Delay-based lockstep over UDP: net_session.h.
#include "net_session.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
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

namespace rt::boot::net {

namespace {

constexpr uint8_t kVersion = 2;  // 2 (O3d): the start points in HELLO/HELLO_ACK, the pause frame in INPUT
enum Type : uint8_t { kHello = 1, kHelloAck = 2, kInput = 3, kQuitMsg = 6 };
constexpr uint8_t kExtMagic = 'E', kExtVersion = 6;  // O3e: the HELLO / HELLO_ACK extension block (2: O3f, 3: O5c, 4: O5d, 5: O5g, 6: rounds)
constexpr uint8_t kExtVersionMin = 1;                // O3e's builds send version 1
constexpr size_t kHeader = 12;
constexpr size_t kMaxInputs = 64;
constexpr size_t kMaxHashes = 8;
constexpr double kFrameS = 1001.0 / 60000.0;
constexpr double kHoldAt = 0.75;     // frames ahead (see exchange) before a whole VBLANK is held
constexpr uint64_t kHoldGap = 120;   // VBLANKs between holds
constexpr size_t kRttSamples = 240;  // O5g: the INPUT round trips the session's estimate looks at

struct Writer {
	std::vector<uint8_t> b;
	void u8(uint8_t v) { b.push_back(v); }
	void u16(uint16_t v) {
		u8(uint8_t(v));
		u8(uint8_t(v >> 8));
	}
	void u32(uint32_t v) {
		u16(uint16_t(v));
		u16(uint16_t(v >> 16));
	}
	void u64(uint64_t v) {
		u32(uint32_t(v));
		u32(uint32_t(v >> 32));
	}
	void str16(const std::string& s) {
		const size_t n = std::min<size_t>(s.size(), 1200);
		u16(uint16_t(n));
		b.insert(b.end(), s.begin(), s.begin() + long(n));
	}
	void str8(const std::string& s) {
		const size_t n = std::min<size_t>(s.size(), 32);
		u8(uint8_t(n));
		b.insert(b.end(), s.begin(), s.begin() + long(n));
	}
};

struct Reader {
	const uint8_t* p;
	size_t n, at = 0;
	bool ok = true;
	bool need(size_t k) {
		if (at + k > n) ok = false;
		return ok;
	}
	uint8_t u8() { return need(1) ? p[at++] : 0; }
	uint16_t u16() {
		const uint16_t lo = u8();
		return uint16_t(lo | (uint16_t(u8()) << 8));
	}
	uint32_t u32() {
		const uint32_t lo = u16();
		return lo | (uint32_t(u16()) << 16);
	}
	uint64_t u64() {
		const uint64_t lo = u32();
		return lo | (uint64_t(u32()) << 32);
	}
	std::string str(size_t k) {
		if (!need(k)) return {};
		std::string s(reinterpret_cast<const char*>(p + at), k);
		at += k;
		return s;
	}
	std::string str16() { return str(u16()); }
	std::string str8() { return str(u8()); }
};

void header(Writer& w, uint8_t type, uint32_t session) {
	w.u8('T');
	w.u8('T');
	w.u8('N');
	w.u8('1');
	w.u8(kVersion);
	w.u8(type);
	w.u16(0);
	w.u32(session);
}

}  // namespace

const char* result_name(Result r) {
	switch (r) {
	case Result::Ok: return "ok";
	case Result::Timeout: return "timeout";
	case Result::PeerQuit: return "peer-quit";
	case Result::Aborted: return "aborted";
	case Result::Desync: return "desync";
	}
	return "?";
}

bool parse_sim(const std::string& s, SimNet* out) {
	SimNet n;
	size_t at = 0;
	while (at < s.size()) {
		size_t e = s.find(',', at);
		if (e == std::string::npos) e = s.size();
		const std::string item = s.substr(at, e - at);
		at = e + 1;
		const size_t eq = item.find('=');
		if (eq == std::string::npos) return false;
		const std::string k = item.substr(0, eq);
		char* end = nullptr;
		const double v = std::strtod(item.c_str() + eq + 1, &end);
		if (!end || *end || v < 0) return false;
		if (k == "delay") n.delay_ms = v;
		else if (k == "jitter") n.jitter_ms = v;
		else if (k == "loss") n.loss = std::min(v, 100.0) / 100.0;
		else if (k == "seed") n.seed = uint32_t(v);
		else return false;
	}
	*out = n;
	return true;
}

Session::Session() { t0_ = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

Session::~Session() { stop(); }

double Session::now_s() const {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() - t0_;
}

uint32_t Session::now_us32() const { return uint32_t(uint64_t(now_s() * 1e6)) | 1u; }

Stats Session::stats() const {
	std::lock_guard<std::mutex> l(m_);
	return st_;
}

double Session::rtt_estimate_ms() const {
	std::vector<double> v;
	{
		std::lock_guard<std::mutex> l(m_);
		v.assign(rtt_hist_.begin(), rtt_hist_.end());
	}
	if (v.empty()) return -1;
	std::sort(v.begin(), v.end());
	return v[(v.size() - 1) * 3 / 4];
}

int Session::lockstep_auto() const {
	size_t n = 0;
	{
		std::lock_guard<std::mutex> l(m_);
		n = rtt_hist_.size();
		if (peer_ext_version_ < 5 || adjust_ < -1 || adjust_ > 1 || n < 120) return lock_delay_;
	}
	const double rtt = rtt_estimate_ms();
	std::lock_guard<std::mutex> l(m_);
	return rb::auto_lockstep(rtt, adjust_);
}

int Session::round_delay(int window) const {
	const double rtt = rtt_estimate_ms();
	std::lock_guard<std::mutex> l(m_);
	return rb::round_delay(lock_delay_, window, rtt, cfg_.delay0 && peer_ext_version_ >= 5);
}

bool Session::desync(uint64_t* vb, uint64_t* mine, uint64_t* theirs) const {
	std::lock_guard<std::mutex> l(m_);
	if (!desync_) return false;
	*vb = desync_vb_;
	*mine = desync_mine_;
	*theirs = desync_theirs_;
	return true;
}

// The socket calls on both systems (R7: Winsock on Windows).
namespace {
#if defined(_WIN32)
using sock_t = SOCKET;
using socklen_type = int;
constexpr intptr_t kNoSocket = intptr_t(INVALID_SOCKET);
bool sock_init(std::string* err) {
	static const int rc = [] {
		WSADATA wd;
		return WSAStartup(MAKEWORD(2, 2), &wd);
	}();
	if (rc != 0 && err) *err = "WSAStartup: " + std::to_string(rc);
	return rc == 0;
}
std::string sock_error() { return "winsock error " + std::to_string(WSAGetLastError()); }
void sock_close(intptr_t fd) { ::closesocket(sock_t(fd)); }
void sock_nonblocking(intptr_t fd) {
	u_long on = 1;
	::ioctlsocket(sock_t(fd), FIONBIO, &on);
	// No WSAECONNRESET on reads after a send to a port nobody listens on yet (the joiner's HELLOs
	// before the host is up).
	BOOL off = FALSE;
	DWORD n = 0;
	::WSAIoctl(sock_t(fd), SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &n, nullptr, nullptr);
}
void sock_wait(intptr_t fd, int timeout_ms) {
	WSAPOLLFD pfd{sock_t(fd), POLLRDNORM, 0};
	::WSAPoll(&pfd, 1, timeout_ms);
}
#else
using sock_t = int;
using socklen_type = socklen_t;
constexpr intptr_t kNoSocket = -1;
bool sock_init(std::string*) { return true; }
std::string sock_error() { return std::strerror(errno); }
void sock_close(intptr_t fd) { ::close(int(fd)); }
void sock_nonblocking(intptr_t fd) { ::fcntl(int(fd), F_SETFL, ::fcntl(int(fd), F_GETFL, 0) | O_NONBLOCK); }
void sock_wait(intptr_t fd, int timeout_ms) {
	pollfd pfd{int(fd), POLLIN, 0};
	::poll(&pfd, 1, timeout_ms);
}
#endif
}  // namespace

bool Session::start(const Config& cfg, std::string* err) {
	cfg_ = cfg;
	delay_ = lock_delay_ = rb_delay_ = std::clamp(cfg.delay, 1, 8);
	rollback_ = cap_ = 0;
	adjust_ = Config::kDelayFixed;
	rounds_ = 0;
	al_ = rb::Afford{};
	al_.old = al_.now = std::clamp(cfg.rollback, 0, rb::kMaxWindow);
	ap_ = rb::Afford{};
	rtt_hist_.clear();
	rng_ = cfg.sim.seed ? cfg.sim.seed : 1;
	session_ = cfg.session_key;
	if (!sock_init(err)) return false;
	auto resolve = [&](const std::string& host, uint16_t port, std::vector<uint8_t>* out) {
		addrinfo hints{}, *res = nullptr;
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_DGRAM;
		const std::string ps = std::to_string(port);
		const int rc = ::getaddrinfo(host.c_str(), ps.c_str(), &hints, &res);
		if (rc != 0 || !res) {
#if defined(_WIN32)
			*err = "cannot resolve " + host + ": error " + std::to_string(rc);
#else
			*err = "cannot resolve " + host + ": " + ::gai_strerror(rc);
#endif
			return false;
		}
		out->assign(reinterpret_cast<const uint8_t*>(res->ai_addr),
		            reinterpret_cast<const uint8_t*>(res->ai_addr) + res->ai_addrlen);
		::freeaddrinfo(res);
		return true;
	};
	sockaddr_in a{};
	socklen_type al = sizeof a;
	if (cfg.adopt_fd >= 0) {
		fd_ = cfg.adopt_fd;  // bound and non-blocking already (rt_net::UdpSocket)
	} else {
		const sock_t s = ::socket(AF_INET, SOCK_DGRAM, 0);
		fd_ = intptr_t(s);
		if (fd_ == kNoSocket) {
			*err = "socket: " + sock_error();
			fd_ = -1;
			return false;
		}
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_ANY);
		a.sin_port = htons(cfg.port);
		if (::bind(sock_t(fd_), reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
			*err = "bind port " + std::to_string(cfg.port) + ": " + sock_error();
			sock_close(fd_);
			fd_ = -1;
			return false;
		}
		sock_nonblocking(fd_);
	}
	if (::getsockname(sock_t(fd_), reinterpret_cast<sockaddr*>(&a), &al) == 0) bound_port_ = ntohs(a.sin_port);
	if ((!cfg.host && !resolve(cfg.peer_host, cfg.peer_port, &peer_addr_)) ||
	    (!cfg.keepalive.empty() && !resolve(cfg.keepalive_host, cfg.keepalive_port, &aux_addr_))) {
		sock_close(fd_);
		fd_ = -1;
		return false;
	}
	base_ = 1;
	prefill();
	last_rx_ = now_s();
	quit_ = false;
	rx_ = std::thread([this] { rx_loop(); });
	return true;
}

void Session::stop() {
	// O5d: what the simulated network still holds is on the wire: it goes out before the session ends (up
	// to 1 s; a pause's last packets, which the peer may still wait for, were lost here).
	for (int i = 0; i < 500 && rx_.joinable(); ++i) {
		{
			std::lock_guard<std::mutex> l(m_);
			if (simq_.empty()) break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	quit_ = true;
	if (rx_.joinable()) rx_.join();
	if (fd_ >= 0 && !cfg_.borrow_fd) sock_close(fd_);
	fd_ = -1;
}

void Session::request_pause(uint64_t frame) {
	std::lock_guard<std::mutex> l(m_);
	if (frame > pause_) pause_ = frame;
	if (connected_) send_input_locked(local_vb_);
}

Result Session::wait_pause(uint64_t vb, const std::function<bool()>& pump) {
	std::unique_lock<std::mutex> l(m_);
	double last_send = -1, last_pump = now_s();
	while (pause_ == vb && !(peer_pause_ == pause_ && peer_acked_ >= pause_)) {
		if (peer_quit_) return Result::PeerQuit;
		if (now_s() - last_rx_ > cfg_.peer_timeout_s) return Result::Timeout;
		if (last_send < 0 || now_s() - last_send >= 0.005) {  // our pause frame and inputs, again
			send_input_locked(local_vb_);
			last_send = now_s();
		}
		cv_.wait_for(l, std::chrono::milliseconds(2));
		if (pump && now_s() - last_pump >= 0.01) {
			l.unlock();
			const bool go = pump();
			l.lock();
			last_pump = now_s();
			if (!go) return Result::Aborted;
		}
	}
	// More of ours for 100 ms: the peer may still wait for the agreement (O5d: three sent at once could
	// all be lost, and the peer then timed out of its pause: no continue point).
	for (int i = 0; i < 20 && pause_ == vb; ++i) {
		send_input_locked(local_vb_);
		cv_.wait_for(l, std::chrono::milliseconds(5));
	}
	return Result::Ok;
}

void Session::send_raw(const uint8_t* p, size_t n) {
	if (fd_ < 0 || peer_addr_.empty()) return;
	if (!cfg_.relay_prefix.empty()) {  // O3: relayed by the broker
		std::vector<uint8_t> b(cfg_.relay_prefix);
		b.insert(b.end(), p, p + n);
		::sendto(sock_t(fd_), reinterpret_cast<const char*>(b.data()), int(b.size()), 0,
		         reinterpret_cast<const sockaddr*>(peer_addr_.data()), socklen_type(peer_addr_.size()));
		return;
	}
	::sendto(sock_t(fd_), reinterpret_cast<const char*>(p), int(n), 0, reinterpret_cast<const sockaddr*>(peer_addr_.data()),
	         socklen_type(peer_addr_.size()));
}

void Session::send_aux(const std::vector<uint8_t>& b) {
	if (fd_ < 0 || aux_addr_.empty() || b.empty()) return;
	::sendto(sock_t(fd_), reinterpret_cast<const char*>(b.data()), int(b.size()), 0,
	         reinterpret_cast<const sockaddr*>(aux_addr_.data()), socklen_type(aux_addr_.size()));
}

// Called with m_ held.
void Session::send_bytes(const std::vector<uint8_t>& b) {
	++st_.sent;
	if (!cfg_.sim.on()) {
		send_raw(b.data(), b.size());
		return;
	}
	auto rnd = [this] {
		rng_ ^= rng_ << 13;
		rng_ ^= rng_ >> 17;
		rng_ ^= rng_ << 5;
		return double(rng_) / 4294967296.0;
	};
	if (cfg_.sim.loss > 0 && rnd() < cfg_.sim.loss) {
		++st_.sim_dropped;
		return;
	}
	const double due = now_s() + (cfg_.sim.delay_ms + cfg_.sim.jitter_ms * rnd()) * 1e-3;
	simq_.push_back({due, b});
}

std::vector<uint8_t> Session::hello(uint8_t type) const {
	Writer w;
	header(w, type, session_);
	w.u64(cfg_.profile_id);
	w.u64(cfg_.build_id);
	w.u8(uint8_t(delay_));
	w.u8(cfg_.ignore_profile ? 1 : 0);
	w.u8(refused_ ? 1 : 0);
	w.str16(cfg_.profile_text);
	w.str8(cfg_.nickname);
	// O3d: the start points this side offers (HELLO), or the one the host chose (HELLO_ACK: one).
	if (type == kHelloAck) {
		w.u8(1);
		w.u32(uint32_t(base_));
		w.u64(base_hash_);
	} else {
		const size_t n = std::min<size_t>(cfg_.bases.size(), 8);
		w.u8(uint8_t(n));
		for (size_t i = 0; i < n; ++i) {
			w.u32(uint32_t(cfg_.bases[i].frame));
			w.u64(cfg_.bases[i].hash);
		}
	}
	// O3e: the extension block (older builds stop reading before it). HELLO: this side's wish;
	// HELLO_ACK: the session's CPU ports and level.
	w.u8(kExtMagic);
	w.u8(kExtVersion);
	if (type == kHelloAck) {
		w.u8(uint8_t(cpu_mask_ | (turned_mask_ << 2)));
		w.u16(uint16_t(int16_t(cpu_level_)));
		w.u8(uint8_t(rollback_));  // O5c (version 3): the session's rollback window
		w.u8(uint8_t(cap_));       // O5g (version 5): the session's cap
		w.u8(uint8_t(adjust_ + 16));  // O5g: the delay mode (auto's adjustment + 16; fixed: kDelayFixed + 16)
		w.u8(uint8_t(rounds_));       // version 6: the session's rounds to win (0: the game's own)
	} else {
		w.u8(uint8_t((cfg_.cpu_local ? 1 : 0) | (cfg_.view_turned ? 2 : 0)));
		w.u16(uint16_t(int16_t(cfg_.cpu_level)));
		w.u8(uint8_t(std::clamp(cfg_.rollback, 0, rb::kMaxWindow)));  // O5c: the window this side offers
		w.u8(uint8_t(my_cap()));                                        // O5g: the most it allows
		w.u8(uint8_t(std::clamp(cfg_.rounds, 0, 5)));                   // version 6: the room's rounds as known here
	}
	return w.b;
}

// Frames before base + delay are idle (input 0) on both sides; the first exchange (at the base)
// hands the input for base + delay. Base 1 (a boot): frames 0..delay, as before O3d.
void Session::prefill() {
	const size_t n = size_t(base_ + uint64_t(delay_));
	local_in_.assign(n, 0);
	rq_.reset(n);
	local_filled_ = peer_acked_ = uint64_t(n);
	pending_.clear();
	hashed_next_ = 0;
}

bool Session::handshake(const std::function<bool()>& pump, double timeout_s, std::string* err) {
	const double t_end = now_s() + timeout_s;
	double next_hello = 0;
	for (;;) {
		{
			std::unique_lock<std::mutex> l(m_);
			if (refused_) {
				*err = refuse_why_;
				return false;
			}
			if (connected_) {
				last_rx_ = now_s();
				return true;
			}
			if (!cfg_.host && now_s() >= next_hello) {
				const std::vector<uint8_t> b = hello(kHello);
				send_raw(b.data(), b.size());  // the handshake bypasses the simulated network
				next_hello = now_s() + 0.1;
			}
			cv_.wait_for(l, std::chrono::milliseconds(10));
		}
		if (pump && !pump()) {
			*err = "aborted";
			return false;
		}
		if (now_s() > t_end) {
			*err = cfg_.host ? "no peer joined in time" : "the host did not answer";
			return false;
		}
	}
}

// Called with m_ held.
void Session::send_input_locked(uint64_t vb) {
	Writer w;
	header(w, kInput, session_);
	w.u32(uint32_t(vb));
	w.u32(uint32_t(rq_.have()));
	const uint64_t first = peer_acked_;
	const uint64_t count = local_filled_ > first ? std::min<uint64_t>(local_filled_ - first, kMaxInputs) : 0;
	w.u32(uint32_t(first));
	w.u8(uint8_t(count));
	for (uint64_t i = 0; i < count; ++i) w.u16(uint16_t(local_in_[size_t(first + i)]));
	w.u8(uint8_t(recent_.size()));
	for (const auto& [f, h] : recent_) {
		w.u32(uint32_t(f));
		w.u64(h);
	}
	w.u16(uint16_t(int16_t(std::clamp(st_.advantage * 100.0, -30000.0, 30000.0))));
	w.u32(uint32_t(pause_));
	const uint32_t t = now_us32();
	w.u32(t);
	w.u32(echo_t_);
	w.u32(echo_t_ ? uint32_t((now_s() - echo_at_) * 1e6) : 0u);
	// O5g: this side's affordance (older builds stop reading before it)
	w.u8(uint8_t(al_.old));
	w.u8(uint8_t(al_.now));
	w.u32(uint32_t(std::min<uint64_t>(al_.from, 0xffffffffu)));
	send_bytes(w.b);
}

Result Session::exchange(uint64_t vb, uint16_t local, uint16_t out[2], const std::function<bool()>& pump,
                         double* waited_s, double* sleep_hint_s) {
	return advance(vb, local, 0, out, pump, waited_s, sleep_hint_s, nullptr);
}

Result Session::advance(uint64_t vb, uint16_t local, int window, uint16_t out[2], const std::function<bool()>& pump,
                        double* waited_s, double* sleep_hint_s, bool* predicted) {
	const double t_start = now_s();
	window = std::clamp(window, 0, rb::kMaxWindow);
	*waited_s = 0;
	*sleep_hint_s = 0;
	std::unique_lock<std::mutex> l(m_);
	local_vb_ = vb;
	const uint64_t upto = vb + uint64_t(delay_);
	if (local_in_.size() <= upto) local_in_.resize(size_t(upto) + 1, -1);
	for (; local_filled_ <= upto; ++local_filled_) local_in_[size_t(local_filled_)] = local;
	send_input_locked(vb);
	double last_send = now_s(), last_pump = last_send;
	// Lockstep (window 0): the peer's input for vb; rollback: at most `window` frames up to vb without it.
	auto ready = [&] { return rq_.have() + uint64_t(window) > vb; };
	while (!ready()) {
		if (peer_quit_) return Result::PeerQuit;
		const double now = now_s();
		if (now - last_rx_ > cfg_.peer_timeout_s) return Result::Timeout;
		cv_.wait_for(l, std::chrono::milliseconds(2));
		if (ready()) break;
		if (now_s() - last_send >= 0.005) {  // repeat for a lost packet
			send_input_locked(vb);
			++st_.resent;
			last_send = now_s();
		}
		if (pump && now_s() - last_pump >= 0.01) {
			l.unlock();
			const bool go = pump();
			l.lock();
			last_pump = now_s();
			if (!go) return Result::Aborted;
		}
	}
	const bool guess = !rq_.known(vb);
	const uint16_t mine = uint16_t(local_in_[size_t(vb)]), theirs = rq_.use(vb);
	out[0] = cfg_.host ? mine : theirs;
	out[1] = cfg_.host ? theirs : mine;
	if (guess) ++st_.predicted;
	if (predicted) *predicted = guess;
	flush_hashes_locked();
	const double w = now_s() - t_start;
	++st_.frames;
	if (w > 0.001) {
		++st_.stalls;
		st_.stall_s += w;
		st_.stall_max_s = std::max(st_.stall_max_s, w);
	}
	*waited_s = w;
	// Time sync (GGPO's idea): the peer's frame now is about its last reported frame plus the time
	// since then and half the round trip; this side's advantage is how far it is ahead of that.
	// When this side is ahead of the peer by more than kHoldAt frames (both advantages compared,
	// halved), it holds one whole VBLANK (sleep_hint = a frame): a window paced by the display
	// keeps its phase (a few ms each VBLANK, as before O3d, made it miss the display's latch, and
	// every such wait slowed the match), and two clocks 0.1 % apart (a 60.00 Hz display against
	// the 59.94 Hz host clock) cost one held VBLANK every 17 s. Not within kHoldGap VBLANKs of the
	// last hold (the advantage is smoothed over about 10 VBLANKs). A side ahead by about the input
	// delay waits for the peer's input at every VBLANK (O3d's first cross run: the Mac 1.9 frames
	// ahead of Windows, a wait of 6.7 ms each VBLANK): the holds bring it back to the middle.
	if (peer_vb_at_ > 0) {
		const double rtt = st_.rtt_ms > 0 ? st_.rtt_ms * 1e-3 : 0;
		const double peer_now = double(peer_vb_) + (now_s() - peer_vb_at_ + rtt * 0.5) / kFrameS;
		const double adv = double(vb) - peer_now;
		st_.advantage = st_.advantage * 0.9 + adv * 0.1;
		const double diff = (st_.advantage - peer_adv_) * 0.5;
		if (diff > kHoldAt && vb >= last_hold_vb_ + kHoldGap) {
			*sleep_hint_s = kFrameS;
			last_hold_vb_ = vb;
			++st_.holds;
		}
	}
	return Result::Ok;
}

void Session::local_hash(uint64_t vb, uint64_t h) {
	std::lock_guard<std::mutex> l(m_);
	if (rollback_ > 0 || cap_ > 0) {  // O5c: kept until the frames below vb are verified (a re-run replaces it)
		if (vb < hashed_next_) return;  // sent already (a rollback to vb computes vb's hash again: the same)
		pending_[vb] = h;
		flush_hashes_locked();
		return;
	}
	hash_locked(vb, h);
}

void Session::flush_hashes_locked() {
	const uint64_t v = rq_.verified();
	auto it = pending_.begin();
	for (; it != pending_.end() && it->first <= v; ++it) {
		hash_locked(it->first, it->second);
		hashed_next_ = it->first + 1;
	}
	pending_.erase(pending_.begin(), it);
}

void Session::rerun_inputs(uint64_t vb, uint16_t out[2]) {
	std::lock_guard<std::mutex> l(m_);
	const uint16_t mine = vb < local_in_.size() && local_in_[size_t(vb)] >= 0 ? uint16_t(local_in_[size_t(vb)]) : 0;
	const uint16_t theirs = rq_.use(vb);
	out[0] = cfg_.host ? mine : theirs;
	out[1] = cfg_.host ? theirs : mine;
}

uint64_t Session::take_rollback() {
	std::lock_guard<std::mutex> l(m_);
	const uint64_t w = rq_.take_wrong();
	if (w != rb::kNone) {
		++st_.rollbacks;
		pending_.erase(pending_.upper_bound(w), pending_.end());  // the hash at w depends on frames below w only
	}
	return w;
}

// Called with m_ held.
void Session::hash_locked(uint64_t vb, uint64_t h) {
	mine_[vb] = h;
	recent_.emplace_back(vb, h);
	while (recent_.size() > kMaxHashes) recent_.pop_front();
	const auto it = theirs_.find(vb);
	if (it != theirs_.end()) {
		++st_.hashes_compared;
		if (it->second != h && !desync_) {
			desync_ = true;
			desync_vb_ = vb;
			desync_mine_ = h;
			desync_theirs_ = it->second;
		}
	}
	if (vb > 1200) {
		mine_.erase(mine_.begin(), mine_.lower_bound(vb - 1200));
		theirs_.erase(theirs_.begin(), theirs_.lower_bound(vb - 1200));
	}
}

void Session::quit(uint8_t reason) {
	Writer w;
	header(w, kQuitMsg, session_);
	w.u8(reason);
	for (int i = 0; i < 3; ++i) send_raw(w.b.data(), w.b.size());
}

void Session::rx_loop() {
	uint8_t buf[2048];
	while (!quit_) {
		// O5g: with the simulated network this thread sends what is due, so it never sleeps more than 1 ms: a
		// packet queued while it waited 20 ms (the queue was empty) went out up to 20 ms late (O5c/O5d's
		// round trips under --net-sim were 10-25 ms above twice the delay).
		const int most = cfg_.sim.on() ? 1 : 20;
		int timeout_ms = most;
		{
			std::lock_guard<std::mutex> l(m_);
			if (!simq_.empty()) {
				double first = simq_.front().due;
				for (const Pending& p : simq_) first = std::min(first, p.due);
				timeout_ms = std::clamp(int((first - now_s()) * 1000.0), 0, most);
			}
		}
		sock_wait(fd_, timeout_ms);
		for (;;) {
			sockaddr_storage from{};
			socklen_type fl = sizeof from;
			const long long n = ::recvfrom(sock_t(fd_), reinterpret_cast<char*>(buf), int(sizeof buf), 0,
			                               reinterpret_cast<sockaddr*>(&from), &fl);
			if (n <= 0) break;
			on_packet(buf, size_t(n), &from, uint32_t(fl));
		}
		// The simulated network: send what is due (in due order, so the jitter reorders).
		std::vector<std::vector<uint8_t>> due;
		{
			std::lock_guard<std::mutex> l(m_);
			const double now = now_s();
			std::stable_sort(simq_.begin(), simq_.end(), [](const Pending& a, const Pending& b) { return a.due < b.due; });
			while (!simq_.empty() && simq_.front().due <= now) {
				due.push_back(std::move(simq_.front().bytes));
				simq_.pop_front();
			}
		}
		for (const auto& b : due) send_raw(b.data(), b.size());
		if (!cfg_.keepalive.empty()) {
			const double now = now_s();
			if (last_keepalive_ < 0 || now - last_keepalive_ >= cfg_.keepalive_s) {
				last_keepalive_ = now;
				send_aux(cfg_.keepalive);
			}
		}
	}
}

void Session::on_packet(const uint8_t* p, size_t n, const void* from, uint32_t fromlen) {
	Reader r{p, n};
	if (n >= 4 && p[0] == 'T' && p[1] == 'T' && p[2] == 'B' && p[3] == '1') return;  // the broker's (O3): not ours
	if (n < kHeader || p[0] != 'T' || p[1] != 'T' || p[2] != 'N' || p[3] != '1' || p[4] != kVersion) {
		std::lock_guard<std::mutex> l(m_);
		++st_.bad;
		return;
	}
	r.at = 5;
	const uint8_t type = r.u8();
	r.u16();
	const uint32_t session = r.u32();
	const auto* fa = static_cast<const uint8_t*>(from);
	const sockaddr_in* fin = static_cast<const sockaddr_in*>(from);
	std::lock_guard<std::mutex> l(m_);
	auto from_peer = [&] {
		if (peer_addr_.size() < sizeof(sockaddr_in) || fromlen < sizeof(sockaddr_in)) return false;
		const auto* pin = reinterpret_cast<const sockaddr_in*>(peer_addr_.data());
		return pin->sin_family == fin->sin_family && pin->sin_port == fin->sin_port &&
		       pin->sin_addr.s_addr == fin->sin_addr.s_addr;
	};
	if (type == kHello || type == kHelloAck) {
		const uint64_t pid = r.u64(), bid = r.u64();
		const uint8_t delay = r.u8(), ignore = r.u8(), refused = r.u8();
		const std::string text = r.str16(), nick = r.str8();
		std::vector<StartPoint> offered(r.u8());
		for (StartPoint& b : offered) {
			b.frame = r.u32();
			b.hash = r.u64();
		}
		if (!r.ok) {
			++st_.bad;
			return;
		}
		// O3e: the extension block (absent from older builds).
		bool ext = false;
		uint8_t ext_flags = 0, ext_version = 0;
		int ext_level = -1, ext_rollback = 0, ext_cap = -1, ext_adjust = Config::kDelayFixed, ext_rounds = 0;
		if (r.at + 5 <= r.n && r.p[r.at] == kExtMagic && r.p[r.at + 1] >= kExtVersionMin) {
			ext_version = r.p[r.at + 1];
			r.at += 2;
			ext = true;
			ext_flags = r.u8();
			ext_level = int16_t(r.u16());
			if (ext_version >= 3 && r.at < r.n) ext_rollback = std::clamp(int(r.u8()), 0, rb::kMaxWindow);  // O5c
			if (ext_version >= 5 && r.at < r.n) ext_cap = std::clamp(int(r.u8()), 0, rb::kMaxWindow);       // O5g
			if (type == kHelloAck && ext_version >= 5 && r.at < r.n) ext_adjust = int(r.u8()) - 16;         // O5g
			if (ext_version >= 6 && r.at < r.n) ext_rounds = int(r.u8());                                   // rounds
			if (ext_rounds < 0 || ext_rounds > 5) ext_rounds = 0;
		}
		if (type == kHello && cfg_.host) {
			if (connected_ && !from_peer()) return;  // a second joiner: ignored
			if (cfg_.session_key && session != cfg_.session_key) return;  // not this match's peer (O3)
			if (!connected_) {
				peer_addr_.assign(fa, fa + fromlen);
				peer_name_ = nick;
				peer_profile_ = text;
				peer_profile_id_ = pid;
				peer_build_ = bid;
				if (pid != cfg_.profile_id && !cfg_.ignore_profile && !ignore) {
					refused_ = true;
					refuse_why_ = "the joiner's simulation profile differs";
				} else if (cfg_.cpu_local && !ext) {
					// O3e: an older joiner would not set the CPU flag: the games would go apart.
					refused_ = true;
					refuse_why_ = "the joiner's rt-boot is older than O3e and cannot play against the CPU player";
				} else if (cfg_.rounds > 0 && ext_rounds > 0 && ext_rounds != cfg_.rounds) {
					// Both know the room's match length and it differs (never between two clients of one room).
					refused_ = true;
					refuse_why_ = "the joiner expects another match length (rounds to win " + std::to_string(ext_rounds) +
					              ", this room " + std::to_string(cfg_.rounds) + ")";
				} else {
					cpu_mask_ = uint8_t((cfg_.cpu_local ? 1 : 0) | ((ext && (ext_flags & 1)) ? 2 : 0));
					// O3f: only a version 2 joiner applies the turned sidesteps.
					turned_mask_ = ext_version >= 2
					                   ? uint8_t((cfg_.view_turned ? 1 : 0) | ((ext_flags & 2) ? 2 : 0))
					                   : 0;
					peer_ext_ = ext;
					peer_ext_version_ = ext ? ext_version : 0;
					cpu_level_ = cfg_.cpu_local ? cfg_.cpu_level : (ext && (ext_flags & 1)) ? ext_level : -1;
					// O5c: the smaller window both offer (a peer older than protocol 3 offers none).
					rollback_ = std::min(std::clamp(cfg_.rollback, 0, rb::kMaxWindow), ext_rollback);
					rb_delay_ = rb::rollback_delay(lock_delay_, rollback_);
					// O5g: the smaller cap; the peer's affordance starts at its offer.
					cap_ = ext_version >= 5 ? std::min(my_cap(), std::max(ext_cap, 0)) : rollback_;
					ap_.old = ap_.now = ext_rollback;
					adjust_ = ext_version >= 5 ? cfg_.delay_adjust : Config::kDelayFixed;
					// The match length is the host's (the room's); a joiner older than version 6 leaves the
					// game's own setting alone, so this side does too.
					rounds_ = ext_version >= 6 ? std::clamp(cfg_.rounds, 0, 5) : 0;
					session_ = cfg_.session_key ? cfg_.session_key
					                            : uint32_t(std::rand()) ^ (uint32_t(now_us32()) << 8) ^ 0x51u;
					// O3d: the latest start point both offer with the same state hash (a joiner of
					// version 1 offers none: a boot).
					base_ = 1;
					base_hash_ = 0;
					for (const StartPoint& mine : cfg_.bases)
						for (const StartPoint& theirs : offered)
							if (mine.frame == theirs.frame && mine.hash == theirs.hash && mine.frame > base_) {
								base_ = mine.frame;
								base_hash_ = mine.hash;
							}
					prefill();
					connected_ = true;
				}
			}
			const std::vector<uint8_t> b = hello(kHelloAck);
			send_raw(b.data(), b.size());
			last_rx_ = now_s();
			cv_.notify_all();
			return;
		}
		if (type == kHelloAck && !cfg_.host && !connected_ && !refused_ && from_peer()) {
			peer_name_ = nick;
			peer_profile_ = text;
			peer_profile_id_ = pid;
			peer_build_ = bid;
			if (refused) {
				refused_ = true;
				refuse_why_ = "the host refused: the simulation profiles differ, the host plays a CPU match (needs O3e "
				              "or later on both sides), or the room's match length differs";
			} else if (cfg_.cpu_local && !ext) {
				// O3e: an older host would not set the CPU flag.
				refused_ = true;
				refuse_why_ = "the host's rt-boot is older than O3e and cannot play against the CPU player";
				Writer q;  // the host took this side as connected: tell it
				header(q, kQuitMsg, session);
				q.u8(kProfile);
				for (int i = 0; i < 3; ++i) send_raw(q.b.data(), q.b.size());
			} else {
				cpu_mask_ = ext ? uint8_t(ext_flags & 3) : 0;
				turned_mask_ = ext_version >= 2 ? uint8_t((ext_flags >> 2) & 3) : 0;  // O3f
				peer_ext_ = ext;
				peer_ext_version_ = ext ? ext_version : 0;
				cpu_level_ = ext ? ext_level : -1;
				session_ = session;
				delay_ = lock_delay_ = std::clamp(int(delay), 1, 8);
				// O5c: the host's window (never above this side's offer: the host took the smaller).
				rollback_ = std::min(std::clamp(cfg_.rollback, 0, rb::kMaxWindow), ext_rollback);
				rb_delay_ = rb::rollback_delay(lock_delay_, rollback_);
				// O5g: the host's cap (never above this side's); the host's affordance starts at the window.
				cap_ = ext_version >= 5 ? std::min(my_cap(), std::max(ext_cap, 0)) : rollback_;
				ap_.old = ap_.now = rollback_;
				adjust_ = ext_version >= 5 ? ext_adjust : Config::kDelayFixed;
				rounds_ = ext_version >= 6 ? ext_rounds : 0;  // the host's (an older host: the game's own)
				base_ = offered.empty() ? 1 : std::max<uint64_t>(1, offered[0].frame);
				base_hash_ = offered.empty() ? 0 : offered[0].hash;
				prefill();
				connected_ = true;
			}
			last_rx_ = now_s();
			cv_.notify_all();
		}
		return;
	}
	if (!connected_ || !from_peer() || session != session_) {
		++st_.bad;
		return;
	}
	last_rx_ = now_s();
	if (type == kQuitMsg) {
		peer_quit_ = true;
		peer_quit_reason_ = r.u8();
		cv_.notify_all();
		return;
	}
	if (type != kInput) {
		++st_.bad;
		return;
	}
	const uint32_t pvb = r.u32(), ack = r.u32(), first = r.u32();
	const uint8_t count = r.u8();
	std::vector<uint16_t> in(count);
	for (auto& v : in) v = r.u16();
	const uint8_t nh = r.u8();
	std::vector<std::pair<uint64_t, uint64_t>> hs(nh);
	for (auto& [f, h] : hs) {
		f = r.u32();
		h = r.u64();
	}
	const int16_t adv = int16_t(r.u16());
	const uint32_t pause = r.u32();
	const uint32_t t_send = r.u32(), t_echo = r.u32(), t_hold = r.u32();
	if (!r.ok) {
		++st_.bad;
		return;
	}
	if (peer_ext_version_ >= 5 && r.at + 6 <= r.n) {  // O5g: the peer's affordance
		ap_.old = std::clamp(int(r.u8()), 0, rb::kMaxWindow);
		ap_.now = std::clamp(int(r.u8()), 0, rb::kMaxWindow);
		ap_.from = r.u32();
	}
	++st_.received;
	// O3d: the peer's pause frame; this side's moves up to it (the later of the two wins).
	if (pause && pause != peer_pause_) {
		peer_pause_ = pause;
		if (pause > pause_) pause_ = pause;
	}
	if (pvb >= peer_vb_) {
		peer_vb_ = pvb;
		peer_vb_at_ = now_s();
		peer_adv_ = double(adv) / 100.0;
	}
	peer_acked_ = std::max<uint64_t>(peer_acked_, ack);
	for (uint32_t i = 0; i < count; ++i) rq_.put(uint64_t(first) + i, in[i]);
	for (const auto& [f, h] : hs) {
		if (!theirs_.emplace(f, h).second) continue;
		const auto it = mine_.find(f);
		if (it == mine_.end()) continue;
		++st_.hashes_compared;
		if (it->second != h && !desync_) {
			desync_ = true;
			desync_vb_ = f;
			desync_mine_ = it->second;
			desync_theirs_ = h;
		}
	}
	echo_t_ = t_send;
	echo_at_ = now_s();
	if (t_echo) {
		const uint32_t rtt_us = (now_us32() - t_echo) - t_hold;
		if (rtt_us < 10000000u) {
			const double ms = double(rtt_us) * 1e-3;
			st_.rtt_ms = st_.rtt_ms < 0 ? ms : st_.rtt_ms * 0.9 + ms * 0.1;
			st_.rtt_min_ms = st_.rtt_min_ms < 0 ? ms : std::min(st_.rtt_min_ms, ms);
			st_.rtt_max_ms = std::max(st_.rtt_max_ms, ms);
			rtt_hist_.push_back(ms);  // O5g
			if (rtt_hist_.size() > kRttSamples) rtt_hist_.pop_front();
		}
	}
	cv_.notify_all();
}

}  // namespace rt::boot::net
