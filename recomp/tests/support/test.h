// SPDX-License-Identifier: GPL-3.0-or-later
//
// A minimal test harness (no third-party dependency, H3). rc_tests GROUP [NAME] [OPTION...] runs
// the tests of one group (or one test); exit 0 = passed, 1 = failed, 77 = every test skipped
// (CTest SKIP_RETURN_CODE), 2 = usage. Options:
//   --ubsan       modules are built with module_flags.txt's "ubsan" line, in work folders
//                 suffixed _ubsan (support/pipeline.cpp)
//   --stream N    fpu_e2e only: run random stream N alone (the console rows are skipped)
#pragma once

#include <cstdint>
#include <sstream>
#include <string>
#include <type_traits>

namespace t {

using Fn = void (*)();
int add(const char *group, const char *name, Fn fn);

// The group of the test case that runs now (also when the command line said "all"), whether a
// single test was named, and the options above.
const std::string &group();
bool single_test();
bool ubsan();
int stream();  // -1 when --stream was not given

struct Skip {
	std::string why;
};

void fail(const char *file, int line, const std::string &msg);
[[noreturn]] void skip(const std::string &why);
std::string hex(std::uint64_t v);

template <typename T>
std::string show(const T &v)
{
	if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
		return hex(static_cast<std::uint64_t>(v));
	} else {
		std::ostringstream o;
		o << '"' << v << '"';
		return o.str();
	}
}

}  // namespace t

#define RC_TEST(group, name)                                                          \
	static void rc_test_##group##_##name();                                           \
	[[maybe_unused]] static const int rc_reg_##group##_##name = t::add(#group, #name, rc_test_##group##_##name); \
	static void rc_test_##group##_##name()

#define CHECK(x)                                                                      \
	do {                                                                              \
		if (!(x))                                                                     \
			t::fail(__FILE__, __LINE__, "CHECK(" #x ")");                             \
	} while (0)

#define CHECK_MSG(x, msg)                                                             \
	do {                                                                              \
		if (!(x)) {                                                                   \
			std::ostringstream os_;                                                   \
			os_ << "CHECK(" #x ") " << msg;                                           \
			t::fail(__FILE__, __LINE__, os_.str());                                   \
		}                                                                             \
	} while (0)

#define CHECK_EQ(a, b)                                                                \
	do {                                                                              \
		const auto va_ = (a);                                                         \
		const auto vb_ = (b);                                                         \
		if (!(va_ == vb_))                                                            \
			t::fail(__FILE__, __LINE__, std::string(#a " == " #b ": ") + t::show(va_) + \
			                                " != " + t::show(vb_));                     \
	} while (0)

// Stops the current test when it has already failed (to avoid cascades).
#define REQUIRE(x)                                                                    \
	do {                                                                              \
		if (!(x)) {                                                                   \
			t::fail(__FILE__, __LINE__, "REQUIRE(" #x ")");                           \
			return;                                                                   \
		}                                                                             \
	} while (0)
