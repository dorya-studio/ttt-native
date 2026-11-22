// SPDX-License-Identifier: GPL-3.0-or-later
//
// The machine snapshot as bytes (the VS-select snapshot file). One function per object walks its
// state both ways: an Archive either
// takes the bytes (writing) or fills them in (reading), so the two directions cannot disagree.
// Host pointers, callbacks and host-side handles are never written: a read fills a copy of the
// live object (rt::host::Host::save_state), which keeps them.
//
// The format is the build's own: values are written as they lie in memory (little-endian, the
// struct layouts of this compiler); a file carries the build's id and is refused by any other
// build (rt-boot's vs_snap.h). Large byte blocks are written sparsely (4 KiB pages: a bitmap of the
// pages that are not zero, then those pages).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

namespace rt::snap {

class Archive {
public:
	Archive() = default;                                                   // writes into out()
	Archive(const uint8_t* p, size_t n) : in_(p), in_n_(n), reading_(true) {}  // reads p[0, n)

	bool reading() const { return reading_; }
	bool ok() const { return ok_; }
	const std::string& error() const { return err_; }
	void fail(const std::string& why) {
		if (ok_) err_ = why;
		ok_ = false;
	}
	std::vector<uint8_t>& out() { return out_; }
	size_t pos() const { return reading_ ? pos_ : out_.size(); }
	bool at_end() const { return !reading_ || pos_ == in_n_; }

	void raw(void* p, size_t n) {
		if (n >= kSparseMin) return sparse(static_cast<uint8_t*>(p), n);
		flat(p, n);
	}
	template <class T>
	void pod(T& v) {
		static_assert(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>, "pod: plain values only");
		raw(&v, sizeof v);
	}
	// A count: written, or read and checked against max.
	size_t count(size_t n, size_t max = size_t(1) << 28) {
		uint64_t v = n;
		pod(v);
		if (reading_ && v > max) {
			fail("a count out of range");
			return 0;
		}
		return size_t(v);
	}
	// A section mark (four letters): a read checks it.
	void tag(const char (&t)[5]) {
		uint32_t want = 0;
		std::memcpy(&want, t, 4);
		uint32_t v = want;
		pod(v);
		if (reading_ && v != want) fail(std::string("section ") + t + " not found");
	}
	// The same value on both sides (a read fails on another): sizes, ids and key sets.
	template <class T>
	void same(T v, const char* what) {
		T r = v;
		pod(r);
		if (reading_ && std::memcmp(&r, &v, sizeof v) != 0) fail(std::string(what) + " differs");
	}

private:
	static constexpr size_t kSparseMin = 64 * 1024, kPage = 4096;
	void flat(void* p, size_t n) {
		if (!n) return;
		if (!reading_) {
			const auto* b = static_cast<const uint8_t*>(p);
			out_.insert(out_.end(), b, b + n);
			return;
		}
		if (!ok_ || n > in_n_ - pos_) {
			fail("the file ends early");
			std::memset(p, 0, n);
			return;
		}
		std::memcpy(p, in_ + pos_, n);
		pos_ += n;
	}
	void sparse(uint8_t* p, size_t n) {
		const size_t pages = (n + kPage - 1) / kPage;
		std::vector<uint8_t> map((pages + 7) / 8, 0);
		if (!reading_)
			for (size_t i = 0; i < pages; ++i) {
				const size_t a = i * kPage, m = std::min(kPage, n - a);
				bool zero = true;
				for (size_t k = 0; k < m && zero; ++k) zero = p[a + k] == 0;
				if (!zero) map[i / 8] |= uint8_t(1u << (i % 8));
			}
		flat(map.data(), map.size());
		for (size_t i = 0; i < pages; ++i) {
			const size_t a = i * kPage, m = std::min(kPage, n - a);
			if (map[i / 8] & (1u << (i % 8))) flat(p + a, m);
			else if (reading_) std::memset(p + a, 0, m);
		}
	}

	std::vector<uint8_t> out_;
	const uint8_t* in_ = nullptr;
	size_t in_n_ = 0, pos_ = 0;
	bool reading_ = false, ok_ = true;
	std::string err_;
};

// Containers of plain values, strings, and containers of those. A type of its own gets an io()
// beside it (or a walk in its owner's function).
template <class T>
std::enable_if_t<std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>> io(Archive& a, T& v) {
	a.pod(v);
}
inline void io(Archive& a, std::string& s);
template <class T>
void io(Archive& a, std::vector<T>& v);
template <class T>
void io(Archive& a, std::deque<T>& v);
template <class K, class V>
void io(Archive& a, std::map<K, V>& m);
template <class T>
void io(Archive& a, std::set<T>& s);
template <class T, size_t N>
std::enable_if_t<!std::is_trivially_copyable_v<T>> io(Archive& a, std::array<T, N>& v);

inline void io(Archive& a, std::string& s) {
	const size_t n = a.count(s.size(), 1u << 20);
	if (a.reading()) s.assign(n, '\0');
	if (n) a.raw(s.data(), n);
}
template <class T>
void io(Archive& a, std::vector<T>& v) {
	const size_t n = a.count(v.size());
	if (a.reading()) v.resize(n);
	if constexpr (std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>) {
		if (n) a.raw(v.data(), n * sizeof(T));
	} else {
		for (T& e : v) io(a, e);
	}
}
template <class T>
void io(Archive& a, std::deque<T>& v) {
	const size_t n = a.count(v.size());
	if (a.reading()) v.resize(n);
	for (T& e : v) io(a, e);
}
template <class K, class V>
void io(Archive& a, std::map<K, V>& m) {
	const size_t n = a.count(m.size(), 1u << 20);
	if (!a.reading()) {
		for (auto& [k, v] : m) {
			K key = k;
			io(a, key);
			io(a, v);
		}
		return;
	}
	m.clear();
	for (size_t i = 0; i < n && a.ok(); ++i) {
		K key{};
		io(a, key);
		io(a, m[key]);
	}
}
template <class T>
void io(Archive& a, std::set<T>& s) {
	const size_t n = a.count(s.size(), 1u << 20);
	if (!a.reading()) {
		for (const T& e : s) {
			T c = e;
			io(a, c);
		}
		return;
	}
	s.clear();
	for (size_t i = 0; i < n && a.ok(); ++i) {
		T e{};
		io(a, e);
		s.insert(std::move(e));
	}
}
template <class T, size_t N>
std::enable_if_t<!std::is_trivially_copyable_v<T>> io(Archive& a, std::array<T, N>& v) {
	for (T& e : v) io(a, e);
}

// Several values in order.
template <class... T>
void fields(Archive& a, T&... v) {
	(io(a, v), ...);
}

}  // namespace rt::snap
