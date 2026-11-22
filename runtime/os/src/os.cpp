// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_os (include/rt_os/os.h) on POSIX and on Windows.
#include "rt_os/os.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace rt::os {

#if defined(_WIN32)

namespace {
thread_local std::string t_dl_error;

std::wstring widen(const std::string& s) {
	// Paths are UTF-8 (rt-boot's manifest sets the process code page to UTF-8, so argv is too).
	if (s.empty()) return {};
	const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
	std::wstring w(size_t(n > 0 ? n : 0), L'\0');
	if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
	return w;
}

std::string last_error_text(DWORD code) {
	char buf[512];
	const DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code,
	                               MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), buf, DWORD(sizeof buf), nullptr);
	std::string s = n ? std::string(buf, n) : std::string();
	while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
	return "error " + std::to_string(unsigned(code)) + (s.empty() ? "" : " (" + s + ")");
}

void (*g_dump_fn)() = nullptr;

BOOL WINAPI console_handler(DWORD type) {
	if (type == CTRL_BREAK_EVENT && g_dump_fn) {
		g_dump_fn();
		return TRUE;
	}
	return FALSE;  // Ctrl+C, closing the console: the default (end the process)
}
}  // namespace

void* dl_open(const std::string& path) {
	// LOAD_WITH_ALTERED_SEARCH_PATH: a module's own dependencies are looked up next to it.
	HMODULE h = LoadLibraryExW(widen(path).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!h) t_dl_error = path + ": " + last_error_text(GetLastError());
	return reinterpret_cast<void*>(h);
}

void* dl_sym(void* lib, const char* name) {
	FARPROC p = GetProcAddress(reinterpret_cast<HMODULE>(lib), name);
	if (!p) t_dl_error = std::string(name) + ": " + last_error_text(GetLastError());
	void* r = nullptr;
	static_assert(sizeof r == sizeof p);
	__builtin_memcpy(&r, &p, sizeof r);
	return r;
}

void dl_close(void* lib) {
	if (lib) FreeLibrary(reinterpret_cast<HMODULE>(lib));
}

std::string dl_error() { return t_dl_error; }

int process_id() { return int(GetCurrentProcessId()); }

std::string machine_id() {
	char b[MAX_COMPUTERNAME_LENGTH + 1] = {0};
	DWORD n = sizeof b;
	std::string name = GetComputerNameA(b, &n) ? std::string(b, n) : std::string("?");
	return name + "/" + std::to_string(std::thread::hardware_concurrency());
}

double thread_cpu_seconds() {
	FILETIME c, e, k, u;
	if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return 0;
	const unsigned long long t = (static_cast<unsigned long long>(u.dwHighDateTime) << 32 | u.dwLowDateTime) +
	                             (static_cast<unsigned long long>(k.dwHighDateTime) << 32 | k.dwLowDateTime);
	return double(t) * 1e-7;  // 100 ns units
}

void on_dump_request(void (*fn)()) {
	g_dump_fn = fn;
	SetConsoleCtrlHandler(console_handler, TRUE);
}

const char* dump_request_name() { return "Ctrl+Break"; }

std::string shell_quote(const std::string& s) { return "\"" + s + "\""; }

int run_shell(const std::string& line) { return std::system(("\"" + line + "\"").c_str()); }

const char* shared_lib_suffix() { return ".dll"; }

#else

namespace {
void (*g_dump_fn)() = nullptr;
void rt_os_dump_signal(int) {
	if (g_dump_fn) g_dump_fn();
}
}  // namespace

void* dl_open(const std::string& path) { return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL); }

void* dl_sym(void* lib, const char* name) { return lib ? dlsym(lib, name) : nullptr; }

void dl_close(void* lib) {
	if (lib) dlclose(lib);
}

std::string dl_error() {
	const char* e = dlerror();
	return e ? e : "";
}

int process_id() { return int(getpid()); }

std::string machine_id() {
	char b[256] = {0};
	std::string name = gethostname(b, sizeof b - 1) == 0 && b[0] ? std::string(b) : std::string("?");
	name = name.substr(0, name.find('.'));  // "iMac.local" and "iMac" alike
	return name + "/" + std::to_string(std::thread::hardware_concurrency());
}

double thread_cpu_seconds() {
#if defined(CLOCK_THREAD_CPUTIME_ID)
	timespec ts{};
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return double(ts.tv_sec) + double(ts.tv_nsec) * 1e-9;
#else
	return 0;
#endif
}

void on_dump_request(void (*fn)()) {
	g_dump_fn = fn;
	struct sigaction sa;
	std::memset(&sa, 0, sizeof sa);
	sa.sa_handler = rt_os_dump_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;
	sigaction(SIGUSR1, &sa, nullptr);
#ifdef SIGINFO
	sigaction(SIGINFO, &sa, nullptr);  // BSD and macOS: Ctrl+T in the terminal
#endif
}

std::string shell_quote(const std::string& s) {
	std::string r = "'";
	for (char c : s) r += c == '\'' ? std::string("'\\''") : std::string(1, c);
	return r + "'";
}

int run_shell(const std::string& line) { return std::system(line.c_str()); }

const char* shared_lib_suffix() { return ".so"; }

const char* dump_request_name() {
#ifdef SIGINFO
	return "SIGUSR1 or SIGINFO (Ctrl+T)";
#else
	return "SIGUSR1";
#endif
}

#endif

std::string make_temp_dir(const std::string& prefix) {
	namespace fs = std::filesystem;
	static std::atomic<unsigned> seq{0};
	std::error_code ec;
	const fs::path base = fs::temp_directory_path(ec);
	if (ec) return "";
	const auto t = static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count());
	for (int i = 0; i < 100; ++i) {
		const fs::path p = base / (prefix + std::to_string(process_id()) + "-" + std::to_string(t % 1000000007ull) + "-" +
		                           std::to_string(seq.fetch_add(1)));
		if (fs::create_directory(p, ec) && !ec) return p.string();
	}
	return "";
}

}  // namespace rt::os
