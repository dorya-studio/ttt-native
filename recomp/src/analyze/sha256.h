// SPDX-License-Identifier: GPL-3.0-or-later
//
// SHA-256 (FIPS 180-4) for module identity: the ELF hash and the configuration hash that the
// module descriptor carries.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace rc {

class Sha256 {
public:
	Sha256();
	void update(const void *data, std::size_t len);
	std::array<std::uint8_t, 32> finish();

private:
	void block(const std::uint8_t *p);
	std::uint32_t h_[8];
	std::uint8_t buf_[64];
	std::size_t used_ = 0;
	std::uint64_t total_ = 0;
};

std::array<std::uint8_t, 32> sha256(const void *data, std::size_t len);
std::string hex(const std::uint8_t *p, std::size_t n);

}  // namespace rc
