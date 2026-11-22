// SPDX-License-Identifier: GPL-3.0-or-later
//
// rt_test.h -- a tiny test harness for the runtime's ctest executables (no dependency).
// RT_TEST(name) { ... } registers a test; RT_CHECK and RT_CHECK_EQ report and continue;
// RT_TEST_MAIN() runs every test (or those whose name contains argv[1]) and returns nonzero
// when any check failed.
#ifndef RT_TEST_H
#define RT_TEST_H

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <vector>

namespace rt_test {

struct Case {
	const char *name;
	void (*fn)();
};

inline std::vector<Case> &registry() {
	static std::vector<Case> cases;
	return cases;
}

inline int &failures() {
	static int n = 0;
	return n;
}

inline const char *&current() {
	static const char *name = "";
	return name;
}

struct Register {
	Register(const char *name, void (*fn)()) { registry().push_back({name, fn}); }
};

inline void fail(const char *file, int line, const char *what) {
	++failures();
	std::fprintf(stderr, "FAIL %s (%s:%d): %s\n", current(), file, line, what);
}

inline void fail_eq(const char *file, int line, const char *what, uint64_t got, uint64_t want) {
	++failures();
	std::fprintf(stderr, "FAIL %s (%s:%d): %s: got 0x%" PRIx64 ", want 0x%" PRIx64 "\n", current(), file, line,
	             what, got, want);
}

inline int run_all(int argc, char **argv) {
	int ran = 0;
	for (const Case &c : registry()) {
		if (argc > 1 && !std::strstr(c.name, argv[1])) continue;
		current() = c.name;
		const int before = failures();
		c.fn();
		++ran;
		std::printf("%s %s\n", failures() == before ? "ok  " : "FAIL", c.name);
	}
	std::printf("%d tests, %d failed checks\n", ran, failures());
	return (failures() != 0 || ran == 0) ? 1 : 0;
}

} // namespace rt_test

#define RT_TEST(name)                                                  \
	static void rt_test_##name();                                      \
	static const rt_test::Register rt_test_reg_##name(#name, &rt_test_##name); \
	static void rt_test_##name()

#define RT_CHECK(cond) \
	do { if (!(cond)) rt_test::fail(__FILE__, __LINE__, #cond); } while (0)

#define RT_CHECK_EQ(got, want)                                                                 \
	do {                                                                                       \
		const uint64_t rt_g_ = static_cast<uint64_t>(got), rt_w_ = static_cast<uint64_t>(want); \
		if (rt_g_ != rt_w_) rt_test::fail_eq(__FILE__, __LINE__, #got " == " #want, rt_g_, rt_w_); \
	} while (0)

#define RT_TEST_MAIN() \
	int main(int argc, char **argv) { return rt_test::run_all(argc, argv); }

#endif // RT_TEST_H
