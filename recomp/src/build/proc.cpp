// SPDX-License-Identifier: GPL-3.0-or-later
#include "proc.h"

#include <chrono>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
extern char **environ;
#endif

namespace rc::build {

#ifdef _WIN32
static std::wstring wide(const std::string &s) {
	if (s.empty()) return std::wstring();
	const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
	std::wstring w(size_t(n), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
	return w;
}
static std::string narrow(const std::wstring &w) {
	if (w.empty()) return std::string();
	const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
	std::string s(size_t(n), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
	return s;
}
std::filesystem::path fs_path(const std::string &utf8) { return std::filesystem::path(wide(utf8)); }
std::string utf8_path(const std::filesystem::path &p) { return narrow(p.wstring()); }
std::FILE *open_file(const std::string &utf8, const char *mode) {
	return _wfopen(wide(utf8).c_str(), wide(mode).c_str());
}
std::string self_path() {
	std::wstring b(32768, L'\0');
	const DWORD n = GetModuleFileNameW(nullptr, b.data(), DWORD(b.size()));
	if (n == 0 || n >= b.size()) return std::string();
	b.resize(n);
	return narrow(b);
}
#else
std::filesystem::path fs_path(const std::string &utf8) { return std::filesystem::path(utf8); }
std::string utf8_path(const std::filesystem::path &p) { return p.string(); }
std::FILE *open_file(const std::string &utf8, const char *mode) { return std::fopen(utf8.c_str(), mode); }
std::string self_path() {
#if defined(__APPLE__)
	uint32_t n = 0;
	_NSGetExecutablePath(nullptr, &n);
	std::string b(n, '\0');
	if (_NSGetExecutablePath(b.data(), &n) != 0) return std::string();
	b.resize(std::char_traits<char>::length(b.c_str()));
	std::error_code ec;
	const std::filesystem::path c = std::filesystem::canonical(b, ec);
	return ec ? b : c.string();
#else
	std::error_code ec;
	const std::filesystem::path c = std::filesystem::read_symlink("/proc/self/exe", ec);
	return ec ? std::string() : c.string();
#endif
}
#endif

bool read_whole(const std::string &path, std::vector<uint8_t> &out) {
	std::FILE *f = open_file(path, "rb");
	if (!f) return false;
	out.clear();
	uint8_t buf[65536];
	size_t n;
	while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
	const bool ok = !std::ferror(f);
	std::fclose(f);
	return ok;
}

bool write_whole(const std::string &path, const void *data, size_t n) {
	std::FILE *f = open_file(path, "wb");
	if (!f) return false;
	const bool ok = std::fwrite(data, 1, n, f) == n;
	return std::fclose(f) == 0 && ok;
}

#ifdef _WIN32
// CommandLineToArgvW's quoting rules.
static std::wstring quote(const std::wstring &a) {
	if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
	std::wstring q = L"\"";
	size_t bs = 0;
	for (wchar_t c : a) {
		if (c == L'\\') {
			++bs;
		} else if (c == L'"') {
			q.append(bs * 2 + 1, L'\\');
			q += c;
			bs = 0;
		} else {
			q.append(bs, L'\\');
			q += c;
			bs = 0;
		}
	}
	q.append(bs * 2, L'\\');
	return q + L"\"";
}

bool run_jobs(const std::vector<Job> &jobs, int parallel, const std::function<bool(size_t, int)> &done, std::string &err) {
	if (parallel < 1) parallel = 1;
	if (parallel > MAXIMUM_WAIT_OBJECTS) parallel = MAXIMUM_WAIT_OBJECTS;
	std::vector<HANDLE> procs;
	std::vector<size_t> which;
	size_t next = 0;
	bool go = true, ok = true;
	while ((go && next < jobs.size()) || !procs.empty()) {
		while (go && next < jobs.size() && int(procs.size()) < parallel) {
			const Job &j = jobs[next];
			std::wstring cmd;
			for (const std::string &a : j.argv) cmd += (cmd.empty() ? L"" : L" ") + quote(wide(a));
			SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
			HANDLE log = CreateFileW(wide(j.log).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
			                         FILE_ATTRIBUTE_NORMAL, nullptr);
			STARTUPINFOW si{};
			si.cb = sizeof si;
			si.dwFlags = STARTF_USESTDHANDLES;
			si.hStdInput = INVALID_HANDLE_VALUE;
			si.hStdOutput = si.hStdError = log;
			PROCESS_INFORMATION pi{};
			const BOOL started = CreateProcessW(wide(j.argv[0]).c_str(), cmd.data(), nullptr, nullptr, TRUE,
			                                    CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
			if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
			if (!started) {
				err = "cannot start " + j.argv[0] + " (error " + std::to_string(GetLastError()) + ")";
				ok = go = false;
				break;
			}
			CloseHandle(pi.hThread);
			procs.push_back(pi.hProcess);
			which.push_back(next++);
		}
		if (procs.empty()) break;
		const DWORD w = WaitForMultipleObjects(DWORD(procs.size()), procs.data(), FALSE, INFINITE);
		if (w >= WAIT_OBJECT_0 + procs.size()) {
			err = "waiting for the compiler failed";
			return false;
		}
		const size_t k = size_t(w - WAIT_OBJECT_0);
		DWORD code = 1;
		GetExitCodeProcess(procs[k], &code);
		CloseHandle(procs[k]);
		const size_t idx = which[k];
		procs.erase(procs.begin() + long(k));
		which.erase(which.begin() + long(k));
		if (!done(idx, int(code))) go = false;
	}
	return ok;
}
#else
bool run_jobs(const std::vector<Job> &jobs, int parallel, const std::function<bool(size_t, int)> &done, std::string &err) {
	if (parallel < 1) parallel = 1;
	std::vector<std::pair<pid_t, size_t>> running;
	size_t next = 0;
	bool go = true, ok = true;
	while ((go && next < jobs.size()) || !running.empty()) {
		while (go && next < jobs.size() && int(running.size()) < parallel) {
			const Job &j = jobs[next];
			posix_spawn_file_actions_t fa;
			posix_spawn_file_actions_init(&fa);
			posix_spawn_file_actions_addopen(&fa, 1, j.log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
			posix_spawn_file_actions_adddup2(&fa, 1, 2);
			posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
			std::vector<char *> av;
			for (const std::string &a : j.argv) av.push_back(const_cast<char *>(a.c_str()));
			av.push_back(nullptr);
			pid_t pid = 0;
			const int rc = posix_spawn(&pid, j.argv[0].c_str(), &fa, nullptr, av.data(), environ);
			posix_spawn_file_actions_destroy(&fa);
			if (rc != 0) {
				err = "cannot start " + j.argv[0];
				ok = go = false;
				break;
			}
			running.push_back({pid, next++});
		}
		if (running.empty()) break;
		// Our own children only (rt-boot may have others): poll each.
		bool reaped = false;
		for (size_t k = 0; k < running.size(); ++k) {
			int st = 0;
			const pid_t r = waitpid(running[k].first, &st, WNOHANG);
			if (r == 0) continue;
			const int code = r < 0 ? -1 : WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
			const size_t idx = running[k].second;
			running.erase(running.begin() + long(k));
			reaped = true;
			if (!done(idx, code)) go = false;
			break;
		}
		if (!reaped) std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return ok;
}
#endif

}  // namespace rc::build
