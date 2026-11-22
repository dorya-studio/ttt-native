// SPDX-License-Identifier: GPL-3.0-or-later
//
// Local translation: the few operating-system calls rc-build-module needs, on macOS,
// Linux and Windows. Paths are UTF-8 everywhere (a Korean user name in the path must work on
// Windows, where the C library's narrow calls use the ANSI code page).
#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace rc::build {

// A UTF-8 path as a filesystem path, and back.
std::filesystem::path fs_path(const std::string &utf8);
std::string utf8_path(const std::filesystem::path &p);
// fopen with a UTF-8 path.
std::FILE *open_file(const std::string &utf8, const char *mode);
bool read_whole(const std::string &path, std::vector<uint8_t> &out);
bool write_whole(const std::string &path, const void *data, size_t n);

// The running program's own path (UTF-8), or "" when unknown.
std::string self_path();

// One command: argv[0] is the program (a full path), stdout and stderr go to log (a file,
// truncated). The result is the exit code, or -1 when it could not be started.
struct Job {
	std::vector<std::string> argv;
	std::string log;
};
// Runs the jobs, at most `parallel` at once, in order. done(i, code) is called on this thread as
// each one ends; it returns false to stop starting new ones (the running ones are waited for).
// Returns false when a job could not be started (err says which).
bool run_jobs(const std::vector<Job> &jobs, int parallel, const std::function<bool(size_t, int)> &done, std::string &err);

}  // namespace rc::build
