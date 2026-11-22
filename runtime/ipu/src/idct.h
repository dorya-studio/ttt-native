// SPDX-License-Identifier: GPL-3.0-or-later
//
// The 8x8 inverse DCT of the IPU's decoder, written for this project from the
// definition in ISO/IEC 13818-2 Annex A (equal to IEEE Std 1180-1990's):
//
//   f(x, y) = 1/4 sum_u sum_v C(u) C(v) F(u, v) cos((2x + 1) u pi / 16) cos((2y + 1) v pi / 16),
//   C(0) = 1/sqrt(2), C(k) = 1 otherwise.
//
// It is separable: rows (over u), then columns (over v), each the 1-D transform
// g(x) = sum_u (C(u) / 2) F(u) cos((2x + 1) u pi / 16). The 1-D transform uses only the symmetry
// cos((2(7 - x) + 1) u pi / 16) = (-1)^u cos((2x + 1) u pi / 16): the even coefficients give
// e(x) = e(7 - x), the odd ones o(x) = -o(7 - x), so g(x) = e(x) + o(x) and g(7 - x) = e(x) - o(x)
// for x = 0..3 (32 products instead of 64). The weights K[u][x] = round(2^16 (C(u) / 2)
// cos((2x + 1) u pi / 16)) are computed from that formula at compile time.
//
// Fixed point: the row pass keeps 8 fraction bits (its sums fit 32 bits: 8 * 2048 * 2^15);
// the column pass sums in 64 bits and rounds to the nearest integer (halves up) once at the
// end. The result meets IEEE Std 1180-1990's accuracy limits (runtime/ipu/tests/test_ipu.cpp,
// test idct_ieee1180). The output is not clipped here; the caller saturates.
#pragma once

#include <array>
#include <cstdint>

namespace rt::ipu {

namespace idct_detail {

constexpr int kWeightBits = 16;  // K[u][x] scale
constexpr int kRowFrac = 8;      // fraction bits kept between the passes

// cos(t) by its Taylor series around 0 after reduction to [-pi, pi], for constexpr use.
constexpr double cos_cx(double t) {
	constexpr double pi = 3.14159265358979323846264338327950288;
	while (t > pi) t -= 2 * pi;
	while (t < -pi) t += 2 * pi;
	double term = 1, sum = 1;
	for (int n = 1; n < 40; ++n) {
		term *= -t * t / double((2 * n - 1) * (2 * n));
		sum += term;
	}
	return sum;
}

constexpr int32_t round_cx(double v) { return v >= 0 ? int32_t(v + 0.5) : -int32_t(-v + 0.5); }

constexpr std::array<std::array<int32_t, 4>, 8> make_weights() {
	constexpr double pi = 3.14159265358979323846264338327950288;
	constexpr double inv_sqrt2 = 0.70710678118654752440084436210484904;
	std::array<std::array<int32_t, 4>, 8> k{};
	for (int u = 0; u < 8; ++u)
		for (int x = 0; x < 4; ++x) {
			const double c = (u == 0 ? inv_sqrt2 : 1.0) / 2.0;
			k[u][x] = round_cx(double(1 << kWeightBits) * c * cos_cx((2 * x + 1) * u * pi / 16.0));
		}
	return k;
}

inline constexpr std::array<std::array<int32_t, 4>, 8> kK = make_weights();

} // namespace idct_detail

// In place on 64 coefficients in raster order (index 8 * v + u), in -2048..2047.
inline void idct8x8(int32_t blk[64]) {
	using namespace idct_detail;
	constexpr int kRowShift = kWeightBits - kRowFrac;
	constexpr int32_t kRowRound = 1 << (kRowShift - 1);
	// Rows: F(u, v) -> g(x, v), with kRowFrac fraction bits.
	for (int v = 0; v < 8; ++v) {
		int32_t *r = blk + 8 * v;
		if (!(r[1] | r[2] | r[3] | r[4] | r[5] | r[6] | r[7])) {
			// DC only: g(x) = F(0) / (2 sqrt 2) for every x.
			const int32_t g = (r[0] * kK[0][0] + kRowRound) >> kRowShift;
			for (int x = 0; x < 8; ++x) r[x] = g;
			continue;
		}
		int32_t out[8];
		for (int x = 0; x < 4; ++x) {
			const int32_t e = r[0] * kK[0][x] + r[2] * kK[2][x] + r[4] * kK[4][x] + r[6] * kK[6][x];
			const int32_t o = r[1] * kK[1][x] + r[3] * kK[3][x] + r[5] * kK[5][x] + r[7] * kK[7][x];
			out[x] = (e + o + kRowRound) >> kRowShift;
			out[7 - x] = (e - o + kRowRound) >> kRowShift;
		}
		for (int x = 0; x < 8; ++x) r[x] = out[x];
	}
	// Columns: g(x, v) -> f(x, y), rounded to integers.
	constexpr int kColShift = kWeightBits + kRowFrac;
	constexpr int64_t kColRound = int64_t(1) << (kColShift - 1);
	for (int x = 0; x < 8; ++x) {
		int32_t *c = blk + x;
		int32_t out[8];
		for (int y = 0; y < 4; ++y) {
			const int64_t e = int64_t(c[0]) * kK[0][y] + int64_t(c[16]) * kK[2][y] + int64_t(c[32]) * kK[4][y] +
			                  int64_t(c[48]) * kK[6][y];
			const int64_t o = int64_t(c[8]) * kK[1][y] + int64_t(c[24]) * kK[3][y] + int64_t(c[40]) * kK[5][y] +
			                  int64_t(c[56]) * kK[7][y];
			out[y] = int32_t((e + o + kColRound) >> kColShift);
			out[7 - y] = int32_t((e - o + kColRound) >> kColShift);
		}
		for (int y = 0; y < 8; ++y) c[8 * y] = out[y];
	}
}

} // namespace rt::ipu
