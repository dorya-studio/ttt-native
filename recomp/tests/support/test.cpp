// SPDX-License-Identifier: GPL-3.0-or-later
#include "support/test.h"

#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace t {

namespace {

struct Case {
	const char *group;
	const char *name;
	Fn fn;
};

std::vector<Case> &cases()
{
	static std::vector<Case> v;
	return v;
}

int g_failures = 0;
std::string g_group;
bool g_single = false;
bool g_ubsan = false;
int g_stream = -1;

}  // namespace

int add(const char *group, const char *name, Fn fn)
{
	cases().push_back(Case{group, name, fn});
	return 0;
}

const std::string &group() { return g_group; }
bool single_test() { return g_single; }
bool ubsan() { return g_ubsan; }
int stream() { return g_stream; }

void fail(const char *file, int line, const std::string &msg)
{
	++g_failures;
	std::fprintf(stderr, "  FAIL %s:%d: %s\n", file, line, msg.c_str());
}

void skip(const std::string &why) { throw Skip{why}; }

std::string hex(std::uint64_t v)
{
	char buf[32];
	std::snprintf(buf, sizeof buf, "0x%llx", static_cast<unsigned long long>(v));
	return buf;
}

}  // namespace t

int main(int argc, char **argv)
{
	std::setlocale(LC_ALL, "C");
	const char *group = nullptr;
	const char *only = nullptr;
	for (int i = 1; i < argc; ++i) {
		const std::string a = argv[i];
		if (a == "--ubsan") {
			t::g_ubsan = true;
		} else if (a == "--stream" && i + 1 < argc && std::strspn(argv[i + 1], "0123456789") == std::strlen(argv[i + 1]) &&
		           argv[i + 1][0] != '\0' && std::strlen(argv[i + 1]) < 6) {
			t::g_stream = std::atoi(argv[++i]);
		} else if (a.compare(0, 1, "-") == 0 || (group != nullptr && only != nullptr)) {
			std::fprintf(stderr, "usage: %s [GROUP|all [NAME]] [--ubsan] [--stream N]\n", argv[0]);
			return 2;
		} else if (group == nullptr) {
			group = argv[i];
		} else {
			only = argv[i];
		}
	}
	t::g_single = only != nullptr;
	int run = 0, skipped = 0, failed = 0;
	for (const auto &c : t::cases()) {
		if (group != nullptr && std::strcmp(group, "all") != 0 && std::strcmp(group, c.group) != 0)
			continue;
		if (only != nullptr && std::strcmp(only, c.name) != 0)
			continue;
		const int before = t::g_failures;
		t::g_group = c.group;  // also under "all", so its e2e cases write e2e.modules (pipeline.cpp)
		std::printf("[ RUN  ] %s.%s\n", c.group, c.name);
		std::fflush(stdout);
		try {
			c.fn();
		} catch (const t::Skip &s) {
			std::printf("[ SKIP ] %s.%s: %s\n", c.group, c.name, s.why.c_str());
			++skipped;
			continue;
		}
		++run;
		if (t::g_failures != before) {
			++failed;
			std::printf("[ FAIL ] %s.%s\n", c.group, c.name);
		} else {
			std::printf("[  OK  ] %s.%s\n", c.group, c.name);
		}
	}
	std::printf("%d run, %d failed, %d skipped\n", run, failed, skipped);
	if (failed)
		return 1;
	if (run == 0 && skipped > 0)
		return 77;
	return 0;
}
