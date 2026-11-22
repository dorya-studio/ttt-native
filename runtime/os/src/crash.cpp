// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_os crash reports (include/rt_os/os.h install_crash_report).
//
// Windows: a vectored handler notes each thread's last C++ throw (its type from the ThrowInfo, its
// what() when it is a std::exception); the SIGABRT handler (abort(), so also std::terminate: an
// uncaught exception, also one leaving a std::thread's function) and the unhandled-exception
// filter (access violations and the like) write the report: what, the thread, its stack
// (StackWalk64, names and lines from the PDB beside the program), the context line, then a
// minidump. POSIX: the fatal signals and std::terminate, with backtrace().
// Everything here runs once, in a dying process: fixed buffers, no locks taken by us.
#include "rt_os/os.h"

#include <atomic>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <exception>
#include <new>
#include <string>
#include <thread>
#include <typeinfo>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// (after windows.h)
#include <dbghelp.h>
#include <psapi.h>
#else
#include <execinfo.h>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace rt::os {

namespace {

char g_dir[512] = ".";
char g_prefix[64] = "rt";
// The context line: two buffers, the published one by index (a reader may see an old line, never
// a half-written one unless a writer laps it twice during the report).
char g_ctx[2][256] = {};
std::atomic<int> g_ctx_at{0};
std::atomic<int> g_reported{0};
char g_term[320] = {};  // std::terminate's note (the exception it found), before abort's report

// The report under construction.
char g_rep[48 * 1024];
size_t g_rep_n = 0;

void rep(const char* fmt, ...) {
	if (g_rep_n >= sizeof g_rep - 1) return;
	va_list ap;
	va_start(ap, fmt);
	const int n = std::vsnprintf(g_rep + g_rep_n, sizeof g_rep - g_rep_n, fmt, ap);
	va_end(ap);
	if (n > 0) g_rep_n = std::min(sizeof g_rep - 1, g_rep_n + size_t(n));
}

const char* context_line() { return g_ctx[g_ctx_at.load(std::memory_order_acquire) & 1]; }

// stdout first (the log's last lines are in its buffer), then the report to stderr and the file.
void emit_report(const char* file_suffix) {
	std::fflush(stdout);
	std::fputs(g_rep, stderr);
	std::fflush(stderr);
	char name[700];
#if defined(_WIN32)
	std::snprintf(name, sizeof name, "%s\\%s-crash-%lu%s", g_dir, g_prefix, (unsigned long)GetCurrentProcessId(),
	              file_suffix);
#else
	std::snprintf(name, sizeof name, "%s/%s-crash-%d%s", g_dir, g_prefix, int(getpid()), file_suffix);
#endif
	if (std::FILE* f = std::fopen(name, "w")) {
		std::fputs(g_rep, f);
		std::fclose(f);
		std::fprintf(stderr, "crash report written to %s\n", name);
	}
	std::fflush(stderr);
}

#if defined(_WIN32)

// The thread's last C++ throw (the vectored handler sees every throw, caught or not).
thread_local char t_throw[256];

LONG WINAPI on_vectored(EXCEPTION_POINTERS* ep) {
	const EXCEPTION_RECORD* r = ep->ExceptionRecord;
	if (r->ExceptionCode != 0xE06D7363u || r->NumberParameters < 4) return EXCEPTION_CONTINUE_SEARCH;
	// x64 ThrowInfo: attributes, unwind, forward compat, catchable type array (image-relative).
	const ULONG_PTR obj = r->ExceptionInformation[1];
	const auto* ti = reinterpret_cast<const int32_t*>(r->ExceptionInformation[2]);
	const auto base = static_cast<uintptr_t>(r->ExceptionInformation[3]);
	t_throw[0] = 0;
	if (!ti || !base) return EXCEPTION_CONTINUE_SEARCH;
	const auto* cta = reinterpret_cast<const int32_t*>(base + uint32_t(ti[3]));
	const int n = cta[0];
	size_t at = 0;
	bool is_std = false;
	for (int i = 0; i < n && i < 8; ++i) {
		const auto* ct = reinterpret_cast<const int32_t*>(base + uint32_t(cta[1 + i]));
		const auto* td = reinterpret_cast<const char*>(base + uint32_t(ct[1]));
		const char* nm = td + 16;  // TypeDescriptor: vftable, spare, name (".?AVbad_alloc@std@@")
		if (std::strcmp(nm, ".?AVexception@std@@") == 0) is_std = true;
		if (i == 0) at = size_t(std::snprintf(t_throw, sizeof t_throw, "%s", nm));
	}
	if (is_std && obj && at < sizeof t_throw) {
		// MSVC's std::exception: vptr, then __std_exception_data { const char* _What; bool _DoFree; }.
		const char* what = *reinterpret_cast<const char* const*>(obj + sizeof(void*));
		if (what) std::snprintf(t_throw + at, sizeof t_throw - at, " what \"%.160s\"", what);
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

void thread_name(char* out, size_t n) {
	out[0] = 0;
	using GetDesc = HRESULT(WINAPI*)(HANDLE, PWSTR*);
	static const auto fn = reinterpret_cast<GetDesc>(
	    reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription")));
	PWSTR w = nullptr;
	if (fn && SUCCEEDED(fn(GetCurrentThread(), &w)) && w) {
		WideCharToMultiByte(CP_UTF8, 0, w, -1, out, int(n), nullptr, nullptr);
		LocalFree(w);
	}
}

void stack(CONTEXT ctx) {
	HANDLE proc = GetCurrentProcess(), th = GetCurrentThread();
	SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_FAIL_CRITICAL_ERRORS);
	// The program's folder first (its PDB is beside it).
	char exe[MAX_PATH] = {};
	GetModuleFileNameA(nullptr, exe, MAX_PATH);
	if (char* s = std::strrchr(exe, '\\')) *s = 0;
	SymInitialize(proc, exe, TRUE);
	STACKFRAME64 f = {};
	f.AddrPC.Offset = ctx.Rip;
	f.AddrPC.Mode = AddrModeFlat;
	f.AddrFrame.Offset = ctx.Rbp;
	f.AddrFrame.Mode = AddrModeFlat;
	f.AddrStack.Offset = ctx.Rsp;
	f.AddrStack.Mode = AddrModeFlat;
	alignas(SYMBOL_INFO) char sbuf[sizeof(SYMBOL_INFO) + 512];
	for (int i = 0; i < 64; ++i) {
		if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, th, &f, &ctx, nullptr, SymFunctionTableAccess64,
		                 SymGetModuleBase64, nullptr))
			break;
		const DWORD64 pc = f.AddrPC.Offset;
		if (!pc) break;
		const DWORD64 mod = SymGetModuleBase64(proc, pc);
		char mname[MAX_PATH] = "?";
		if (mod) {
			GetModuleFileNameA(reinterpret_cast<HMODULE>(mod), mname, MAX_PATH);
			if (const char* s = std::strrchr(mname, '\\')) std::memmove(mname, s + 1, std::strlen(s));
		}
		auto* sym = reinterpret_cast<SYMBOL_INFO*>(sbuf);
		std::memset(sbuf, 0, sizeof sbuf);
		sym->SizeOfStruct = sizeof(SYMBOL_INFO);
		sym->MaxNameLen = 511;
		DWORD64 disp = 0;
		const bool named = SymFromAddr(proc, pc, &disp, sym) != FALSE;
		IMAGEHLP_LINE64 line = {};
		line.SizeOfStruct = sizeof line;
		DWORD ldisp = 0;
		// (a return address: its call is the byte before)
		const bool lined = SymGetLineFromAddr64(proc, i ? pc - 1 : pc, &ldisp, &line) != FALSE;
		rep("  #%-2d %s+0x%llx", i, mname, (unsigned long long)(pc - mod));
		if (named) rep(" %s+0x%llx", sym->Name, (unsigned long long)disp);
		if (lined) rep(" %s:%lu", line.FileName, (unsigned long)line.LineNumber);
		rep("\n");
	}
	SymCleanup(proc);
}

void minidump(EXCEPTION_POINTERS* ep) {
	char name[700];
	std::snprintf(name, sizeof name, "%s\\%s-crash-%lu.dmp", g_dir, g_prefix, (unsigned long)GetCurrentProcessId());
	HANDLE f = CreateFileA(name, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (f == INVALID_HANDLE_VALUE) return;
	MINIDUMP_EXCEPTION_INFORMATION mei = {GetCurrentThreadId(), ep, FALSE};
	const BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
	                                  MINIDUMP_TYPE(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules |
	                                                MiniDumpWithProcessThreadData),
	                                  ep ? &mei : nullptr, nullptr, nullptr);
	CloseHandle(f);
	std::fprintf(stderr, "crash minidump %s %s\n", ok ? "written to" : "failed:", name);
	std::fflush(stderr);
}

void report(const char* what, const CONTEXT& ctx, EXCEPTION_POINTERS* ep) {
	if (g_reported.exchange(1)) return;
	char tn[128];
	thread_name(tn, sizeof tn);
	MEMORYSTATUSEX ms = {};
	ms.dwLength = sizeof ms;
	GlobalMemoryStatusEx(&ms);
	PROCESS_MEMORY_COUNTERS_EX pm = {};
	pm.cb = sizeof pm;
	// (psapi through kernel32: K32GetProcessMemoryInfo)
	K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm);
	rep("\n=== %s CRASH: %s\n", g_prefix, what);
	rep("thread %lu \"%s\"\n", (unsigned long)GetCurrentThreadId(), tn);
	if (g_term[0]) rep("%s\n", g_term);
	if (t_throw[0]) rep("last C++ exception thrown on this thread: %s\n", t_throw);
	rep("memory: process commit %.2f GB working set %.2f GB; system commit %.2f of %.2f GB, physical free %.2f of "
	    "%.2f GB\n",
	    double(pm.PrivateUsage) / 1073741824.0, double(pm.WorkingSetSize) / 1073741824.0,
	    double(ms.ullTotalPageFile - ms.ullAvailPageFile) / 1073741824.0, double(ms.ullTotalPageFile) / 1073741824.0,
	    double(ms.ullAvailPhys) / 1073741824.0, double(ms.ullTotalPhys) / 1073741824.0);
	rep("context: %s\n", context_line());
	rep("stack:\n");
	stack(ctx);
	rep("=== end of crash report\n");
	emit_report(".txt");
	minidump(ep);
}

void on_abort(int) {
	CONTEXT ctx = {};
	RtlCaptureContext(&ctx);
	report("abort() (std::terminate: an uncaught C++ exception, or an assertion)", ctx, nullptr);
}

LONG WINAPI on_unhandled(EXCEPTION_POINTERS* ep) {
	char what[160];
	const EXCEPTION_RECORD* r = ep->ExceptionRecord;
	if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2)
		std::snprintf(what, sizeof what, "access violation (%s 0x%llx) at 0x%llx",
		              r->ExceptionInformation[0] == 0 ? "read" : r->ExceptionInformation[0] == 1 ? "write" : "execute",
		              (unsigned long long)r->ExceptionInformation[1], (unsigned long long)(uintptr_t)r->ExceptionAddress);
	else
		std::snprintf(what, sizeof what, "unhandled exception 0x%08lx at 0x%llx", (unsigned long)r->ExceptionCode,
		              (unsigned long long)(uintptr_t)r->ExceptionAddress);
	report(what, *ep->ContextRecord, ep);
	return EXCEPTION_CONTINUE_SEARCH;  // then Windows Error Reporting as before
}

#else  // POSIX

void report_signal(const char* what) {
	if (g_reported.exchange(1)) return;
	rep("\n=== %s CRASH: %s\n", g_prefix, what);
	if (g_term[0]) rep("%s\n", g_term);
	rep("context: %s\n", context_line());
	rep("stack:\n");
	void* pcs[64];
	const int n = backtrace(pcs, 64);
	char** names = backtrace_symbols(pcs, n);  // (allocates: acceptable in a dying process)
	for (int i = 0; i < n; ++i) rep("  %s\n", names ? names[i] : "?");
	rep("=== end of crash report\n");
	emit_report(".txt");
}

void on_signal(int sig) {
	const char* what = sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : sig == SIGILL ? "SIGILL"
	                   : sig == SIGFPE ? "SIGFPE" : "SIGABRT (abort: std::terminate or an assertion)";
	report_signal(what);
	std::signal(sig, SIG_DFL);
	std::raise(sig);
}

#endif

// std::terminate on the calling thread: the exception's type and what() noted, then abort (whose
// handler writes the report). (MSVC: during an exception's search phase, as when it leaves a
// noexcept function or a std::thread's function, there is no current exception: the vectored
// handler's note has it.)
[[noreturn]] void on_terminate() {
	std::snprintf(g_term, sizeof g_term, "std::terminate");
	if (std::exception_ptr e = std::current_exception()) {
		try {
			std::rethrow_exception(e);
		} catch (const std::exception& x) {
			std::snprintf(g_term, sizeof g_term, "std::terminate: uncaught %s: %.200s", typeid(x).name(), x.what());
		} catch (...) {
			std::snprintf(g_term, sizeof g_term, "std::terminate: uncaught exception of an unknown type");
		}
	}
	std::abort();
}

}  // namespace

void crash_context(const char* line) {
	const int next = (g_ctx_at.load(std::memory_order_relaxed) + 1) & 1;
	std::snprintf(g_ctx[next], sizeof g_ctx[next], "%s", line);
	g_ctx_at.store(next, std::memory_order_release);
}

void install_crash_report(const std::string& dir, const char* prefix) {
	std::snprintf(g_dir, sizeof g_dir, "%s", dir.empty() ? "." : dir.c_str());
	std::snprintf(g_prefix, sizeof g_prefix, "%s", prefix ? prefix : "rt");
	std::snprintf(g_ctx[0], sizeof g_ctx[0], "(none yet)");
	std::set_terminate(on_terminate);
#if defined(_WIN32)
	AddVectoredExceptionHandler(1, on_vectored);
	SetUnhandledExceptionFilter(on_unhandled);
	std::signal(SIGABRT, on_abort);
#else
	for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) std::signal(s, on_signal);
#endif
}

bool crash_test(const std::string& kind) {
	if (kind == "throw-thread") {
		// An exception leaving a std::thread's function (the shape of a crash seen on Windows).
		std::thread([] { throw std::bad_alloc(); }).join();
	} else if (kind == "abort") {
		std::abort();
	} else if (kind == "segv") {
		volatile int* p = nullptr;
		*p = 1;
	} else {
		return false;
	}
	return true;
}

}  // namespace rt::os
