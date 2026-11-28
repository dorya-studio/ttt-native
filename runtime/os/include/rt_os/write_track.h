// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_os WriteTrack: a block of memory whose
// written pages the operating system reports, for the incremental snapshot ring (rt_host's
// PageRing). Windows: the kernel's write watch (VirtualAlloc MEM_WRITE_WATCH, GetWriteWatch). POSIX
// (macOS, Linux): page protection; the first write to a clean page faults, the SIGSEGV/SIGBUS
// handler marks the page and makes it writable again (an "undo log by page protection", without
// the copy in the handler).
//
// Every writer in the process is seen (guest code, the host's devices, worker threads), with one
// exception on POSIX: a system call writing into a clean page (read() into it) fails with EFAULT
// instead of faulting, so such calls must go through a buffer while tracking is armed.
// collect(), arm() and disarm() need the memory quiet: no other thread writing it during the call.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rt::os {

class WriteTrack {
public:
	// bytes rounded up to whole pages, zeroed, writable, not tracked. ok() false when the memory
	// could not be had.
	explicit WriteTrack(size_t bytes);
	~WriteTrack();
	WriteTrack(const WriteTrack&) = delete;
	WriteTrack& operator=(const WriteTrack&) = delete;

	bool ok() const { return base_ != nullptr; }
	uint8_t* data() const { return base_; }
	size_t size() const { return size_; }
	size_t page_size() const { return page_; }  // the operating system's page: 16 KiB on Apple silicon
	size_t pages() const { return size_ / page_; }

	// Tracking from now on, every page clean (again, when armed already).
	bool arm();
	// No tracking: every page writable, nothing recorded.
	void disarm();
	bool armed() const { return armed_; }
	// The pages written since arm() or the last collect(), ascending; they are clean again. POSIX: a
	// superset: a page written in three collects in a row turns hot (left writable, no fault, reported in
	// every collect until a recheck every 240 collects tracks it again; RT_DBG_TRACK_HOT=0: none).
	void collect(std::vector<uint32_t>* pages);
	// Faults taken (POSIX; 0 on Windows): first writes to clean pages.
	uint64_t faults() const;
	// "write-watch" or "protect".
	static const char* method();

	struct Impl;

private:
	uint8_t* base_ = nullptr;
	size_t size_ = 0, page_ = 0;
	bool armed_ = false;
	Impl* impl_ = nullptr;
};

}  // namespace rt::os
