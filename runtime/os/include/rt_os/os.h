// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_os: the few operating-system services the host and rt-boot need that differ between
// POSIX (macOS, Linux) and Windows: loading a module (dlopen /
// LoadLibrary), the process id, the calling thread's CPU time, and a "dump now" request from
// outside the process (SIGUSR1 and SIGINFO on POSIX, Ctrl+Break in the console on Windows).
// <windows.h> stays inside src/os.cpp.
#pragma once

#include <string>

namespace rt::os {

// A shared library (a .dylib, .so or .dll), loaded with every symbol resolved now and none made
// global (RTLD_NOW | RTLD_LOCAL). nullptr on failure; dl_error() says why.
void* dl_open(const std::string& path);
void* dl_sym(void* lib, const char* name);
void dl_close(void* lib);
std::string dl_error();

int process_id();

// This computer's name (the host name; Windows: the computer name) and its logical processor count,
// as "name/N" ("?/N" when the name is unknown): what a per-machine measurement (rt-boot's rollback
// window file) is tied to.
std::string machine_id();

// CPU seconds the calling thread has used (0 where the system cannot tell).
double thread_cpu_seconds();

// Calls fn (which must only set a flag) when the user asks for a state dump from outside:
// SIGUSR1, and SIGINFO (Ctrl+T) where it exists; Ctrl+Break in a Windows console.
void on_dump_request(void (*fn)());

// A command line for std::system: shell_quote makes one argument of s (single quotes for a POSIX
// shell, double quotes for cmd.exe); run_shell runs the line (on Windows wrapped in one more pair
// of quotes, as cmd /c strips the outer pair) and returns std::system's status.
std::string shell_quote(const std::string& s);
int run_shell(const std::string& line);

// A new, empty folder under the system's temporary folder (prefix + a unique suffix); "" on
// failure.
std::string make_temp_dir(const std::string& prefix);

// The extension the tests give a module they build: ".dll" on Windows, else ".so" (which dlopen
// takes on macOS as well).
const char* shared_lib_suffix();

// The name of the dump request for messages ("SIGUSR1 or SIGINFO (Ctrl+T)", "Ctrl+Break").
const char* dump_request_name();

// Crash reports (src/crash.cpp): when the process dies
// of abort() (std::terminate too: an uncaught C++ exception, also one leaving a std::thread's
// function), an unhandled exception (Windows) or a fatal signal (POSIX), writes what happened,
// the thread, its last C++ throw (Windows), the memory figures (Windows), the last crash_context
// line and the stack (Windows: names and lines from the PDB beside the program) to stderr (after
// flushing stdout) and to dir/<prefix>-crash-<pid>.txt; on Windows also a minidump
// dir/<prefix>-crash-<pid>.dmp. Then the process ends as it would have.
void install_crash_report(const std::string& dir, const char* prefix);
// The line a crash report shows as "context" (where the program was: a VBLANK, a scene); any
// thread, cheap enough to call every frame (copied into a fixed buffer).
void crash_context(const char* line);
// A deliberate crash of the kind given ("throw-thread", "abort", "segv") to check the report;
// false for an unknown kind.
bool crash_test(const std::string& kind);

}  // namespace rt::os
