// Nuvo Depth native 8-bit SIMD Center-Symmetric Census SGM stereo matcher.
// Copyright (C) 2026 NuvoHardware (SPDX-License-Identifier: GPL-3.0-or-later)
//
// Adapted in part from gishi523/semi-global-matching
// (https://github.com/gishi523/semi-global-matching):
//
// MIT License
// Copyright (c) 2019 gishi523
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include "census_sgm_matcher.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <utility>

#if defined(__ARM_NEON) && (defined(__aarch64__) || defined(_M_ARM64))
#include <arm_neon.h>
#define DEPTHD_HAS_AARCH64_NEON 1
#else
#define DEPTHD_HAS_AARCH64_NEON 0
#endif

#include <opencv2/calib3d.hpp>
#include <opencv2/imgproc.hpp>

namespace depthd {
namespace {

constexpr int kCensusRx = 4;
constexpr int kCensusRy = 3;
constexpr std::uint8_t kInvalidMatchCost = 64U;

struct OffsetPair {
  std::int8_t dx{};
  std::int8_t dy{};
};

constexpr std::array<OffsetPair, 31> make_cs_pairs() noexcept {
  std::array<OffsetPair, 31> pairs{};
  std::size_t idx = 0U;
  for (int dy = -kCensusRy; dy <= -1; ++dy) {
    for (int dx = -kCensusRx; dx <= kCensusRx; ++dx) {
      pairs[idx++] = {static_cast<std::int8_t>(dx),
                      static_cast<std::int8_t>(dy)};
    }
  }
  for (int dx = -kCensusRx; dx <= -1; ++dx) {
    pairs[idx++] = {static_cast<std::int8_t>(dx), 0};
  }
  return pairs;
}

constexpr auto kCsPairs = make_cs_pairs();

inline void fill_padded_row(const std::uint8_t* src_row, const int width,
                            std::uint8_t* dst_padded) noexcept {
  const std::uint8_t left_edge = src_row[0];
  const std::uint8_t right_edge = src_row[width - 1];
  for (int i = 0; i < kCensusRx; ++i) {
    dst_padded[i] = left_edge;
  }
  std::memcpy(dst_padded + kCensusRx, src_row,
              static_cast<std::size_t>(width));
  for (int i = 0; i < kCensusRx; ++i) {
    dst_padded[kCensusRx + width + i] = right_edge;
  }
}

void compute_cs_census_row_scalar(
    const std::array<const std::uint8_t*, 7>& padded, const int width,
    const int eps, std::uint64_t* out_row) noexcept {
  for (int x = 0; x < width; ++x) {
    std::uint64_t desc = 0U;
    for (std::uint32_t p = 0U; p < 31U; ++p) {
      const auto pair = kCsPairs[p];
      const int a = padded[static_cast<std::size_t>(pair.dy + kCensusRy)]
                          [x + kCensusRx + pair.dx];
      const int b = padded[static_cast<std::size_t>(-pair.dy + kCensusRy)]
                          [x + kCensusRx - pair.dx];
      const auto gt_ba = static_cast<std::uint64_t>(b > a + eps);
      const auto gt_ab = static_cast<std::uint64_t>(a > b + eps);
      desc |= (gt_ba << (2U * p)) | (gt_ab << (2U * p + 1U));
    }
    out_row[x] = desc;
  }
}

#if DEPTHD_HAS_AARCH64_NEON
void compute_cs_census_row_neon(
    const std::array<const std::uint8_t*, 7>& padded, const int width,
    const int eps, std::uint64_t* out_row) noexcept {
  const uint8x16_t v_eps = vdupq_n_u8(static_cast<std::uint8_t>(eps));
  int x = 0;
  for (; x + 8 <= width; x += 8) {
    uint64x2_t acc0 = vdupq_n_u64(0U);
    uint64x2_t acc1 = vdupq_n_u64(0U);
    uint64x2_t acc2 = vdupq_n_u64(0U);
    uint64x2_t acc3 = vdupq_n_u64(0U);
    const auto push_pair = [&](const int dx, const int dy) noexcept {
      const uint8x8_t a8 = vld1_u8(
          padded[static_cast<std::size_t>(dy + kCensusRy)] + x + kCensusRx + dx);
      const uint8x8_t b8 = vld1_u8(
          padded[static_cast<std::size_t>(-dy + kCensusRy)] + x + kCensusRx - dx);
      const uint8x16_t a16 = vcombine_u8(a8, a8);
      const uint8x16_t b16 = vcombine_u8(b8, b8);
      const uint8x8_t gt_ba =
          vshr_n_u8(vget_low_u8(vcgtq_u8(b16, vqaddq_u8(a16, v_eps))), 7);
      const uint8x8_t gt_ab =
          vshr_n_u8(vget_low_u8(vcgtq_u8(a16, vqaddq_u8(b16, v_eps))), 7);
      const uint8x8_t two_bits = vorr_u8(gt_ba, vshl_n_u8(gt_ab, 1));
      const uint16x8_t w16 = vmovl_u8(two_bits);
      const uint32x4_t w32_lo = vmovl_u16(vget_low_u16(w16));
      const uint32x4_t w32_hi = vmovl_u16(vget_high_u16(w16));
      acc0 = vorrq_u64(vshlq_n_u64(acc0, 2), vmovl_u32(vget_low_u32(w32_lo)));
      acc1 = vorrq_u64(vshlq_n_u64(acc1, 2), vmovl_u32(vget_high_u32(w32_lo)));
      acc2 = vorrq_u64(vshlq_n_u64(acc2, 2), vmovl_u32(vget_low_u32(w32_hi)));
      acc3 = vorrq_u64(vshlq_n_u64(acc3, 2), vmovl_u32(vget_high_u32(w32_hi)));
    };
    // Reverse order p = 30 .. 0 so left-shifting by 2 places pair p at bits (2p+1, 2p).
    for (int dx = -1; dx >= -kCensusRx; --dx) {
      push_pair(dx, 0);
    }
    for (int dy = -1; dy >= -kCensusRy; --dy) {
      for (int dx = kCensusRx; dx >= -kCensusRx; --dx) {
        push_pair(dx, dy);
      }
    }
    vst1q_u64(out_row + x + 0, acc0);
    vst1q_u64(out_row + x + 2, acc1);
    vst1q_u64(out_row + x + 4, acc2);
    vst1q_u64(out_row + x + 6, acc3);
  }
  if (x < width) {
    std::array<const std::uint8_t*, 7> tail_padded{};
    for (std::size_t r = 0U; r < 7U; ++r) {
      tail_padded[r] = padded[r] + x;
    }
    compute_cs_census_row_scalar(tail_padded, width - x, eps, out_row + x);
  }
}

inline uint8x16_t hamming16_u64(const uint64x2_t lc,
                                const std::uint64_t* rr) noexcept {
  const auto pop2 = [&](const int off) noexcept -> uint8x16_t {
    const uint8x16_t x0 = veorq_u8(vreinterpretq_u8_u64(lc),
                                   vreinterpretq_u8_u64(vld1q_u64(rr + off)));
    const uint8x16_t x1 =
        veorq_u8(vreinterpretq_u8_u64(lc),
                 vreinterpretq_u8_u64(vld1q_u64(rr + off + 2)));
    return vpaddq_u8(vcntq_u8(x0), vcntq_u8(x1));
  };
  const uint8x16_t p01 = vpaddq_u8(pop2(0), pop2(4));
  const uint8x16_t p23 = vpaddq_u8(pop2(8), pop2(12));
  return vpaddq_u8(p01, p23);
}
#endif

void compute_row_matching_cost(const std::uint64_t* lrow,
                               const std::uint64_t* rrow,
                               std::uint64_t* r_rev_storage,
                               const std::size_t pad_front, const int width,
                               const int d_min, const int num_disp,
                               const bool use_neon,
                               std::uint8_t* row_mc) noexcept {
  auto* const r_rev_ptr = r_rev_storage + pad_front;
  for (int rx = 0; rx < width; ++rx) {
    r_rev_ptr[width - 1 - rx] = rrow[rx];
  }

  for (int x = 0; x < width; ++x) {
    auto* const mc =
        row_mc + static_cast<std::size_t>(x) * static_cast<std::size_t>(num_disp);
    const int min_valid_k = std::max(0, x - d_min - (width - 1));
    const int max_valid_k = std::min(num_disp - 1, x - d_min);
    if (min_valid_k > max_valid_k) {
      std::memset(mc, kInvalidMatchCost, static_cast<std::size_t>(num_disp));
      continue;
    }

    const auto offset = static_cast<std::ptrdiff_t>(pad_front) +
                        static_cast<std::ptrdiff_t>(width - 1 - x + d_min);
    const auto* const rr = r_rev_storage + offset;
    const std::uint64_t left_desc = lrow[x];

#if DEPTHD_HAS_AARCH64_NEON
    if (use_neon) {
      const uint64x2_t v_lc = vdupq_n_u64(left_desc);
      for (int k = 0; k < num_disp; k += 16) {
        vst1q_u8(mc + k, hamming16_u64(v_lc, rr + k));
      }
    } else
#endif
    {
      (void)use_neon;
      for (int k = 0; k < num_disp; ++k) {
        mc[k] = static_cast<std::uint8_t>(std::popcount(left_desc ^ rr[k]));
      }
    }

    if (min_valid_k > 0) {
      std::memset(mc, kInvalidMatchCost, static_cast<std::size_t>(min_valid_k));
    }
    if (max_valid_k + 1 < num_disp) {
      std::memset(mc + max_valid_k + 1, kInvalidMatchCost,
                  static_cast<std::size_t>(num_disp - 1 - max_valid_k));
    }
  }
}

inline void sgm_step_pixel_scalar(const std::uint8_t* mc,
                                  const std::uint8_t* lp, std::uint8_t* lc,
                                  const int num_disp, const int p1,
                                  const int p2) noexcept {
  int min_lp = 255;
  for (int k = 0; k < num_disp; ++k) {
    min_lp = std::min(min_lp, static_cast<int>(lp[k]));
  }
  const int thresh = std::min(255, min_lp + p2);
  int prev_val = 255;
  for (int k = 0; k < num_disp; ++k) {
    const int cur_val = static_cast<int>(lp[k]);
    const int next_val = (k + 1 < num_disp) ? static_cast<int>(lp[k + 1]) : 255;
    int best = std::min(cur_val, thresh);
    best = std::min(best, std::min(255, prev_val + p1));
    best = std::min(best, std::min(255, next_val + p1));
    best = std::max(0, best - min_lp);
    prev_val = cur_val;
    lc[k] = static_cast<std::uint8_t>(
        std::min(255, static_cast<int>(mc[k]) + best));
  }
}

#if DEPTHD_HAS_AARCH64_NEON
inline void sgm_step_128_unrolled_neon(
    const std::uint8_t* __restrict mc, const std::uint8_t* __restrict lp,
    std::uint8_t* __restrict lc, const uint8x16_t v_p1, const uint8x16_t v_p2,
    const uint8x16_t v_inf) noexcept {
  const uint8x16_t p0 = vld1q_u8(lp + 0), p1 = vld1q_u8(lp + 16);
  const uint8x16_t p2 = vld1q_u8(lp + 32), p3 = vld1q_u8(lp + 48);
  const uint8x16_t p4 = vld1q_u8(lp + 64), p5 = vld1q_u8(lp + 80);
  const uint8x16_t p6 = vld1q_u8(lp + 96), p7 = vld1q_u8(lp + 112);

  const uint8x16_t m01 = vminq_u8(p0, p1), m23 = vminq_u8(p2, p3);
  const uint8x16_t m45 = vminq_u8(p4, p5), m67 = vminq_u8(p6, p7);
  const std::uint8_t min_lp =
      vminvq_u8(vminq_u8(vminq_u8(m01, m23), vminq_u8(m45, m67)));
  const uint8x16_t v_min_lp = vdupq_n_u8(min_lp);
  const uint8x16_t v_thresh = vqaddq_u8(v_min_lp, v_p2);

  const auto step16 = [&](const uint8x16_t prev_v, const uint8x16_t cur_v,
                          const uint8x16_t next_v, const int off) noexcept {
    const uint8x16_t m1 = vextq_u8(prev_v, cur_v, 15);
    const uint8x16_t p1v = vextq_u8(cur_v, next_v, 1);
    uint8x16_t best = vminq_u8(cur_v, v_thresh);
    best = vminq_u8(best, vminq_u8(vqaddq_u8(m1, v_p1), vqaddq_u8(p1v, v_p1)));
    best = vqsubq_u8(best, v_min_lp);
    vst1q_u8(lc + off, vqaddq_u8(vld1q_u8(mc + off), best));
  };
  step16(v_inf, p0, p1, 0);
  step16(p0, p1, p2, 16);
  step16(p1, p2, p3, 32);
  step16(p2, p3, p4, 48);
  step16(p3, p4, p5, 64);
  step16(p4, p5, p6, 80);
  step16(p5, p6, p7, 96);
  step16(p6, p7, v_inf, 112);
}

inline void sgm_step_96_unrolled_neon(
    const std::uint8_t* __restrict mc, const std::uint8_t* __restrict lp,
    std::uint8_t* __restrict lc, const uint8x16_t v_p1, const uint8x16_t v_p2,
    const uint8x16_t v_inf) noexcept {
  const uint8x16_t p0 = vld1q_u8(lp + 0), p1 = vld1q_u8(lp + 16);
  const uint8x16_t p2 = vld1q_u8(lp + 32), p3 = vld1q_u8(lp + 48);
  const uint8x16_t p4 = vld1q_u8(lp + 64), p5 = vld1q_u8(lp + 80);
  const std::uint8_t min_lp = vminvq_u8(
      vminq_u8(vminq_u8(vminq_u8(p0, p1), vminq_u8(p2, p3)), vminq_u8(p4, p5)));
  const uint8x16_t v_min_lp = vdupq_n_u8(min_lp);
  const uint8x16_t v_thresh = vqaddq_u8(v_min_lp, v_p2);

  const auto step16 = [&](const uint8x16_t prev_v, const uint8x16_t cur_v,
                          const uint8x16_t next_v, const int off) noexcept {
    const uint8x16_t m1 = vextq_u8(prev_v, cur_v, 15);
    const uint8x16_t p1v = vextq_u8(cur_v, next_v, 1);
    uint8x16_t best = vminq_u8(cur_v, v_thresh);
    best = vminq_u8(best, vminq_u8(vqaddq_u8(m1, v_p1), vqaddq_u8(p1v, v_p1)));
    best = vqsubq_u8(best, v_min_lp);
    vst1q_u8(lc + off, vqaddq_u8(vld1q_u8(mc + off), best));
  };
  step16(v_inf, p0, p1, 0);
  step16(p0, p1, p2, 16);
  step16(p1, p2, p3, 32);
  step16(p2, p3, p4, 48);
  step16(p3, p4, p5, 64);
  step16(p4, p5, v_inf, 80);
}

inline void sgm_step_64_unrolled_neon(
    const std::uint8_t* __restrict mc, const std::uint8_t* __restrict lp,
    std::uint8_t* __restrict lc, const uint8x16_t v_p1, const uint8x16_t v_p2,
    const uint8x16_t v_inf) noexcept {
  const uint8x16_t p0 = vld1q_u8(lp + 0), p1 = vld1q_u8(lp + 16);
  const uint8x16_t p2 = vld1q_u8(lp + 32), p3 = vld1q_u8(lp + 48);
  const std::uint8_t min_lp =
      vminvq_u8(vminq_u8(vminq_u8(p0, p1), vminq_u8(p2, p3)));
  const uint8x16_t v_min_lp = vdupq_n_u8(min_lp);
  const uint8x16_t v_thresh = vqaddq_u8(v_min_lp, v_p2);

  const auto step16 = [&](const uint8x16_t prev_v, const uint8x16_t cur_v,
                          const uint8x16_t next_v, const int off) noexcept {
    const uint8x16_t m1 = vextq_u8(prev_v, cur_v, 15);
    const uint8x16_t p1v = vextq_u8(cur_v, next_v, 1);
    uint8x16_t best = vminq_u8(cur_v, v_thresh);
    best = vminq_u8(best, vminq_u8(vqaddq_u8(m1, v_p1), vqaddq_u8(p1v, v_p1)));
    best = vqsubq_u8(best, v_min_lp);
    vst1q_u8(lc + off, vqaddq_u8(vld1q_u8(mc + off), best));
  };
  step16(v_inf, p0, p1, 0);
  step16(p0, p1, p2, 16);
  step16(p1, p2, p3, 32);
  step16(p2, p3, v_inf, 48);
}

inline void sgm_step_pixel_neon(const std::uint8_t* mc, const std::uint8_t* lp,
                                std::uint8_t* lc, const int num_disp,
                                const uint8x16_t v_p1, const uint8x16_t v_p2,
                                const uint8x16_t v_inf) noexcept {
  if (num_disp == 128) {
    sgm_step_128_unrolled_neon(mc, lp, lc, v_p1, v_p2, v_inf);
    return;
  }
  if (num_disp == 96) {
    sgm_step_96_unrolled_neon(mc, lp, lc, v_p1, v_p2, v_inf);
    return;
  }
  if (num_disp == 64) {
    sgm_step_64_unrolled_neon(mc, lp, lc, v_p1, v_p2, v_inf);
    return;
  }
  uint8x16_t v_min_vec = vld1q_u8(lp);
  for (int k = 16; k < num_disp; k += 16) {
    v_min_vec = vminq_u8(v_min_vec, vld1q_u8(lp + k));
  }
  const std::uint8_t min_lp = vminvq_u8(v_min_vec);
  const uint8x16_t v_min_lp = vdupq_n_u8(min_lp);
  const uint8x16_t v_thresh = vqaddq_u8(v_min_lp, v_p2);

  uint8x16_t prev_vec = v_inf;
  uint8x16_t cur_vec = vld1q_u8(lp);
  for (int k = 0; k < num_disp; k += 16) {
    const uint8x16_t next_vec =
        (k + 16 < num_disp) ? vld1q_u8(lp + k + 16) : v_inf;
    const uint8x16_t m1 = vextq_u8(prev_vec, cur_vec, 15);
    const uint8x16_t p1 = vextq_u8(cur_vec, next_vec, 1);
    uint8x16_t best = vminq_u8(cur_vec, v_thresh);
    best = vminq_u8(best, vminq_u8(vqaddq_u8(m1, v_p1), vqaddq_u8(p1, v_p1)));
    best = vqsubq_u8(best, v_min_lp);
    const uint8x16_t out = vqaddq_u8(vld1q_u8(mc + k), best);
    prev_vec = cur_vec;
    cur_vec = next_vec;
    vst1q_u8(lc + k, out);
  }
}
#endif

inline void sgm_step_pixel(const std::uint8_t* mc, const std::uint8_t* lp,
                           std::uint8_t* lc, const int num_disp,
                           const std::uint8_t p1, const std::uint8_t p2,
                           const bool use_neon) noexcept {
#if DEPTHD_HAS_AARCH64_NEON
  if (use_neon) {
    sgm_step_pixel_neon(mc, lp, lc, num_disp, vdupq_n_u8(p1), vdupq_n_u8(p2),
                        vdupq_n_u8(255U));
    return;
  }
#endif
  (void)use_neon;
  sgm_step_pixel_scalar(mc, lp, lc, num_disp, static_cast<int>(p1),
                        static_cast<int>(p2));
}

void wta_subpixel_lr_row(const std::uint16_t* row_s, const int width,
                         const int d_min, const int num_disp,
                         const int uniqueness_ratio,
                         const int disparity_12_max_diff,
                         const std::int16_t invalid_sentinel,
                         const bool use_neon, std::uint16_t* disp2cost,
                         std::int16_t* disp2buf,
                         std::int16_t* raw_row) noexcept {
  std::fill_n(disp2cost, static_cast<std::size_t>(width),
              static_cast<std::uint16_t>(0xFFFFU));
  std::fill_n(disp2buf, static_cast<std::size_t>(width),
              static_cast<std::int16_t>(0));

#if DEPTHD_HAS_AARCH64_NEON
  const uint16x8_t v_idx_base = {0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U};
  const int16x8_t v_rev_offset = {7, 6, 5, 4, 3, 2, 1, 0};
  const uint16x8_t v_step8 = vdupq_n_u16(8U);
  const uint32x4_t v_invalid32 = vdupq_n_u32(0xFFFFFFFFU);
#endif

  for (int x = 0; x < width; ++x) {
    const int min_valid_k = std::max(0, x - d_min - (width - 1));
    const int max_valid_k = std::min(num_disp - 1, x - d_min);
    if (min_valid_k > max_valid_k) {
      raw_row[x] = invalid_sentinel;
      continue;
    }

    const auto* const s =
        row_s + static_cast<std::size_t>(x) * static_cast<std::size_t>(num_disp);
    std::uint16_t min_s = 0xFFFFU;
    int best_k = min_valid_k;

#if DEPTHD_HAS_AARCH64_NEON
    if (use_neon) {
      uint32x4_t v_best = v_invalid32;
      uint16x8_t v_k = v_idx_base;

      if (min_valid_k == 0 && max_valid_k == num_disp - 1) {
        const int16x8_t v_dmin16 =
            vdupq_n_s16(static_cast<std::int16_t>(d_min));
        int16x8_t v_cand_base = vaddq_s16(v_dmin16, v_rev_offset);
        const int16x8_t v_step8_s16 = vdupq_n_s16(8);
        for (int k = 0; k < num_disp; k += 8) {
          const uint16x8_t v_s = vld1q_u16(s + k);
          const uint32x4_t p_lo =
              vorrq_u32(vshll_n_u16(vget_low_u16(v_s), 16),
                        vmovl_u16(vget_low_u16(v_k)));
          const uint32x4_t p_hi =
              vorrq_u32(vshll_n_u16(vget_high_u16(v_s), 16),
                        vmovl_u16(vget_high_u16(v_k)));
          v_best = vminq_u32(v_best, vminq_u32(p_lo, p_hi));

          const int xr_base = x - d_min - k - 7;
          const uint16x8_t r4 = vrev64q_u16(v_s);
          const uint16x8_t s_rev =
              vcombine_u16(vget_high_u16(r4), vget_low_u16(r4));
          const uint16x8_t cur_cost = vld1q_u16(disp2cost + xr_base);
          const uint16x8_t lt = vcltq_u16(s_rev, cur_cost);
          vst1q_u16(disp2cost + xr_base, vminq_u16(s_rev, cur_cost));
          vst1q_s16(disp2buf + xr_base,
                    vbslq_s16(lt, v_cand_base, vld1q_s16(disp2buf + xr_base)));

          v_k = vaddq_u16(v_k, v_step8);
          v_cand_base = vaddq_s16(v_cand_base, v_step8_s16);
        }
      } else {
        const uint16x8_t v_min_k =
            vdupq_n_u16(static_cast<std::uint16_t>(min_valid_k));
        const uint16x8_t v_max_k =
            vdupq_n_u16(static_cast<std::uint16_t>(max_valid_k));

        for (int k = 0; k < num_disp; k += 8) {
          if (k <= max_valid_k && k + 7 >= min_valid_k) {
            const uint16x8_t v_s = vld1q_u16(s + k);
            const uint16x8_t valid16 =
                vandq_u16(vcgeq_u16(v_k, v_min_k), vcleq_u16(v_k, v_max_k));

            const uint32x4_t p_lo =
                vorrq_u32(vshll_n_u16(vget_low_u16(v_s), 16),
                          vmovl_u16(vget_low_u16(v_k)));
            const uint32x4_t p_hi =
                vorrq_u32(vshll_n_u16(vget_high_u16(v_s), 16),
                          vmovl_u16(vget_high_u16(v_k)));
            const uint32x4_t m_lo = vreinterpretq_u32_s32(
                vmovl_s16(vreinterpret_s16_u16(vget_low_u16(valid16))));
            const uint32x4_t m_hi = vreinterpretq_u32_s32(
                vmovl_s16(vreinterpret_s16_u16(vget_high_u16(valid16))));
            v_best = vminq_u32(v_best, vbslq_u32(m_lo, p_lo, v_invalid32));
            v_best = vminq_u32(v_best, vbslq_u32(m_hi, p_hi, v_invalid32));

            if (k >= min_valid_k && k + 7 <= max_valid_k) {
              const int xr_base = x - d_min - k - 7;
              const uint16x8_t r4 = vrev64q_u16(v_s);
              const uint16x8_t s_rev =
                  vcombine_u16(vget_high_u16(r4), vget_low_u16(r4));
              const uint16x8_t cur_cost = vld1q_u16(disp2cost + xr_base);
              const uint16x8_t lt = vcltq_u16(s_rev, cur_cost);
              vst1q_u16(disp2cost + xr_base, vminq_u16(s_rev, cur_cost));
              const int16x8_t cand_disp = vaddq_s16(
                  vdupq_n_s16(static_cast<std::int16_t>(d_min + k)),
                  v_rev_offset);
              const int16x8_t cur_disp = vld1q_s16(disp2buf + xr_base);
              vst1q_s16(disp2buf + xr_base, vbslq_s16(lt, cand_disp, cur_disp));
            } else {
              const int k_start = std::max(k, min_valid_k);
              const int k_end = std::min(k + 7, max_valid_k);
              for (int kk = k_start; kk <= k_end; ++kk) {
                const std::uint16_t c = s[kk];
                const int xr = x - (d_min + kk);
                if (c < disp2cost[xr]) {
                  disp2cost[xr] = c;
                  disp2buf[xr] = static_cast<std::int16_t>(d_min + kk);
                }
              }
            }
          }
          v_k = vaddq_u16(v_k, v_step8);
        }
      }

      const std::uint32_t best_packed = vminvq_u32(v_best);
      min_s = static_cast<std::uint16_t>(best_packed >> 16U);
      best_k = static_cast<int>(best_packed & 0xFFFFU);
    } else
#endif
    {
      (void)use_neon;
      for (int k = min_valid_k; k <= max_valid_k; ++k) {
        const std::uint16_t c = s[k];
        if (c < min_s) {
          min_s = c;
          best_k = k;
        }
        const int xr = x - (d_min + k);
        if (c < disp2cost[xr]) {
          disp2cost[xr] = c;
          disp2buf[xr] = static_cast<std::int16_t>(d_min + k);
        }
      }
    }

    if (uniqueness_ratio > 0) {
      bool rejected = false;
      const int rhs = static_cast<int>(min_s) * 100;
      const int factor = 100 - uniqueness_ratio;
      for (int k = min_valid_k; k <= max_valid_k; ++k) {
        if (std::abs(k - best_k) > 1 &&
            static_cast<int>(s[k]) * factor < rhs) {
          rejected = true;
          break;
        }
      }
      if (rejected) {
        raw_row[x] = invalid_sentinel;
        continue;
      }
    }

    int sub = (d_min + best_k) * 16;
    if (best_k > min_valid_k && best_k < max_valid_k) {
      const int c0 = static_cast<int>(s[best_k - 1]);
      const int c1 = static_cast<int>(s[best_k]);
      const int c2 = static_cast<int>(s[best_k + 1]);
      const int denom = std::max(1, c0 + c2 - 2 * c1);
      sub += ((c0 - c2) * 16 + (c0 >= c2 ? denom : -denom)) / (2 * denom);
    }
    raw_row[x] = static_cast<std::int16_t>(sub);
  }

  if (disparity_12_max_diff >= 0) {
    for (int x = 0; x < width; ++x) {
      const int d_fixed = static_cast<int>(raw_row[x]);
      if (d_fixed == static_cast<int>(invalid_sentinel)) {
        continue;
      }
      const int d_int = d_fixed >> 4;
      const int df = d_fixed & 15;
      const int xr = x - d_int;
      bool ok = (xr >= 0 && xr < width && disp2cost[xr] != 0xFFFFU &&
                 std::abs(d_int - static_cast<int>(disp2buf[xr])) <=
                     disparity_12_max_diff);
      if (!ok && df > 0 && (xr - 1) >= 0 && (xr - 1) < width &&
          disp2cost[xr - 1] != 0xFFFFU &&
          std::abs((d_int + 1) - static_cast<int>(disp2buf[xr - 1])) <=
              disparity_12_max_diff) {
        ok = true;
      }
      if (!ok) {
        raw_row[x] = invalid_sentinel;
      }
    }
  }
}

void accumulate_3way_row(const std::uint8_t* row_lr, const std::uint8_t* row_rl,
                         const std::uint8_t* cur_tb, const std::size_t count,
                         const bool use_neon, std::uint16_t* row_s) noexcept {
#if DEPTHD_HAS_AARCH64_NEON
  if (use_neon) {
    for (std::size_t i = 0U; i < count; i += 16U) {
      const uint8x16_t a0 = vld1q_u8(row_lr + i);
      const uint8x16_t a1 = vld1q_u8(row_rl + i);
      const uint8x16_t a2 = vld1q_u8(cur_tb + i);
      vst1q_u16(row_s + i, vaddw_u8(vaddl_u8(vget_low_u8(a0), vget_low_u8(a1)),
                                    vget_low_u8(a2)));
      vst1q_u16(row_s + i + 8U,
                vaddw_u8(vaddl_u8(vget_high_u8(a0), vget_high_u8(a1)),
                         vget_high_u8(a2)));
    }
    return;
  }
#endif
  (void)use_neon;
  for (std::size_t i = 0U; i < count; ++i) {
    row_s[i] = static_cast<std::uint16_t>(
        static_cast<unsigned>(row_lr[i]) + static_cast<unsigned>(row_rl[i]) +
        static_cast<unsigned>(cur_tb[i]));
  }
}

void accumulate_8way_pass1_row(
    const std::uint8_t* l0, const std::uint8_t* l1, const std::uint8_t* l2,
    const std::uint8_t* l3, const std::uint8_t* l4, const std::size_t count,
    const bool use_neon, std::uint16_t* dst_s) noexcept {
#if DEPTHD_HAS_AARCH64_NEON
  if (use_neon) {
    for (std::size_t i = 0U; i < count; i += 16U) {
      const uint8x16_t a0 = vld1q_u8(l0 + i);
      const uint8x16_t a1 = vld1q_u8(l1 + i);
      const uint8x16_t a2 = vld1q_u8(l2 + i);
      const uint8x16_t a3 = vld1q_u8(l3 + i);
      const uint8x16_t a4 = vld1q_u8(l4 + i);
      const uint16x8_t s_lo =
          vaddq_u16(vaddl_u8(vget_low_u8(a0), vget_low_u8(a1)),
                    vaddl_u8(vget_low_u8(a2), vget_low_u8(a3)));
      const uint16x8_t s_hi =
          vaddq_u16(vaddl_u8(vget_high_u8(a0), vget_high_u8(a1)),
                    vaddl_u8(vget_high_u8(a2), vget_high_u8(a3)));
      vst1q_u16(dst_s + i, vaddw_u8(s_lo, vget_low_u8(a4)));
      vst1q_u16(dst_s + i + 8U, vaddw_u8(s_hi, vget_high_u8(a4)));
    }
    return;
  }
#endif
  (void)use_neon;
  for (std::size_t i = 0U; i < count; ++i) {
    dst_s[i] = static_cast<std::uint16_t>(
        static_cast<unsigned>(l0[i]) + static_cast<unsigned>(l1[i]) +
        static_cast<unsigned>(l2[i]) + static_cast<unsigned>(l3[i]) +
        static_cast<unsigned>(l4[i]));
  }
}

void accumulate_8way_pass2_row(const std::uint8_t* l5, const std::uint8_t* l6,
                               const std::uint8_t* l7, const std::size_t count,
                               const bool use_neon,
                               std::uint16_t* dst_s) noexcept {
#if DEPTHD_HAS_AARCH64_NEON
  if (use_neon) {
    for (std::size_t i = 0U; i < count; i += 16U) {
      const uint8x16_t a5 = vld1q_u8(l5 + i);
      const uint8x16_t a6 = vld1q_u8(l6 + i);
      const uint8x16_t a7 = vld1q_u8(l7 + i);
      vst1q_u16(dst_s + i,
                vaddq_u16(vld1q_u16(dst_s + i),
                          vaddw_u8(vaddl_u8(vget_low_u8(a5), vget_low_u8(a6)),
                                   vget_low_u8(a7))));
      vst1q_u16(dst_s + i + 8U,
                vaddq_u16(vld1q_u16(dst_s + i + 8U),
                          vaddw_u8(vaddl_u8(vget_high_u8(a5), vget_high_u8(a6)),
                                   vget_high_u8(a7))));
    }
    return;
  }
#endif
  (void)use_neon;
  for (std::size_t i = 0U; i < count; ++i) {
    dst_s[i] = static_cast<std::uint16_t>(
        static_cast<unsigned>(dst_s[i]) + static_cast<unsigned>(l5[i]) +
        static_cast<unsigned>(l6[i]) + static_cast<unsigned>(l7[i]));
  }
}

}  // namespace

void CensusSgmMatcher::configure(const CensusSgmParameters& params) {
  if (params.width == 0U || params.height == 0U || params.num_disparities <= 0 ||
      params.num_disparities % 16 != 0) {
    throw std::invalid_argument("invalid CensusSgmMatcher geometry");
  }
  if (configured_ && params == params_) {
    return;
  }

  const auto w = static_cast<std::size_t>(params.width);
  const auto h = static_cast<std::size_t>(params.height);
  const auto d = static_cast<std::size_t>(params.num_disparities);
  const auto pixels = w * h;
  const auto row_hyps = w * d;
  const auto volume_hyps = pixels * d;
  const std::int32_t stripes = std::clamp(
      params.num_threads, 1, static_cast<std::int32_t>(params.height));
  const auto pad_front = static_cast<std::size_t>(
      (std::max(0, -params.min_disparity) + 15) & ~15);

  // Release 8-way volume first if switching down to 3-way or changing size so
  // peak heap never double-allocates two 96-122 MiB volumes.
  if (!params.eight_way) {
    s_volume_.clear();
    s_volume_.shrink_to_fit();
    hh_prev_v_.clear();
    hh_prev_v_.shrink_to_fit();
    hh_cur_v_.clear();
    hh_cur_v_.shrink_to_fit();
    hh_prev_dl_.clear();
    hh_prev_dl_.shrink_to_fit();
    hh_cur_dl_.clear();
    hh_cur_dl_.shrink_to_fit();
    hh_prev_dr_.clear();
    hh_prev_dr_.shrink_to_fit();
    hh_cur_dr_.clear();
    hh_cur_dr_.shrink_to_fit();
  } else if (s_volume_.size() != volume_hyps) {
    s_volume_.clear();
    s_volume_.shrink_to_fit();
    s_volume_.resize(volume_hyps);
    hh_prev_v_.resize(row_hyps);
    hh_cur_v_.resize(row_hyps);
    hh_prev_dl_.resize(row_hyps);
    hh_cur_dl_.resize(row_hyps);
    hh_prev_dr_.resize(row_hyps);
    hh_cur_dr_.resize(row_hyps);
  }

  const cv::Size mat_size(static_cast<int>(params.width),
                          static_cast<int>(params.height));
  left_smoothed_.create(mat_size, CV_8UC1);
  right_smoothed_.create(mat_size, CV_8UC1);
  raw_disparity_fixed_.create(mat_size, CV_16SC1);

  census_left_.resize(pixels);
  census_right_.resize(pixels);

  stripes_.resize(static_cast<std::size_t>(stripes));
  for (auto& scratch : stripes_) {
    for (auto& prow : scratch.padded_rows) {
      prow.resize(w + static_cast<std::size_t>(2 * kCensusRx));
    }
    scratch.r_rev.assign(pad_front + w + d, 0U);
    scratch.row_mc.resize(row_hyps);
    scratch.row_lr.resize(row_hyps);
    scratch.row_rl.resize(row_hyps);
    if (!params.eight_way) {
      scratch.prev_tb.resize(row_hyps);
      scratch.cur_tb.resize(row_hyps);
      scratch.row_s.resize(row_hyps);
    } else {
      scratch.prev_tb.clear();
      scratch.prev_tb.shrink_to_fit();
      scratch.cur_tb.clear();
      scratch.cur_tb.shrink_to_fit();
      scratch.row_s.clear();
      scratch.row_s.shrink_to_fit();
    }
    scratch.disp2cost.resize(w);
    scratch.disp2buf.resize(w);
  }

  params_ = params;
  num_stripes_ = stripes;
  r_rev_pad_front_ = pad_front;
  configured_ = true;
}

void CensusSgmMatcher::compute(const cv::Mat& left_gray,
                               const cv::Mat& right_gray,
                               cv::Mat& disparity_fixed) {
  if (!configured_) {
    throw std::logic_error("CensusSgmMatcher::compute called before configure");
  }
  const int width = static_cast<int>(params_.width);
  const int height = static_cast<int>(params_.height);
  const int d_min = params_.min_disparity;
  const int num_disp = params_.num_disparities;
  if (left_gray.type() != CV_8UC1 || right_gray.type() != CV_8UC1 ||
      left_gray.cols != width || left_gray.rows != height ||
      right_gray.cols != width || right_gray.rows != height) {
    throw std::invalid_argument("CensusSgmMatcher input matrix mismatch");
  }
  disparity_fixed.create(cv::Size(width, height), CV_16SC1);

  const bool use_neon = !params_.force_scalar_reference;
  const auto invalid_sentinel =
      static_cast<std::int16_t>((d_min - 1) * 16);

  // Stage 1: Separable 3x3 [1, 2, 1]^T x [1, 2, 1] / 16 binomial pre-filter.
  cv::GaussianBlur(left_gray, left_smoothed_, cv::Size(3, 3), 0.0, 0.0,
                   cv::BORDER_REPLICATE);
  cv::GaussianBlur(right_gray, right_smoothed_, cv::Size(3, 3), 0.0, 0.0,
                   cv::BORDER_REPLICATE);

  // Stage 2: 9x7 Symmetric 62-bit CS-Census descriptor transform (7-row rolling ring).
  const auto compute_image_census = [&](const cv::Mat& smoothed,
                                        std::uint64_t* dst_census) {
    cv::parallel_for_(
        cv::Range(0, num_stripes_),
        [&](const cv::Range& stripe_range) {
          for (int s = stripe_range.start; s < stripe_range.end; ++s) {
            auto& scratch = stripes_[static_cast<std::size_t>(s)];
            const int y0 = (height * s) / num_stripes_;
            const int y1 = (height * (s + 1)) / num_stripes_;
            if (y0 >= y1) continue;
            for (int dy = -kCensusRy; dy < kCensusRy; ++dy) {
              const int sy = std::clamp(y0 + dy, 0, height - 1);
              const auto slot = static_cast<std::size_t>((y0 + dy + 700) % 7);
              fill_padded_row(smoothed.ptr<std::uint8_t>(sy), width,
                              scratch.padded_rows[slot].data());
            }
            std::array<const std::uint8_t*, 7> ptrs{};
            for (int y = y0; y < y1; ++y) {
              const int sy_new = std::clamp(y + kCensusRy, 0, height - 1);
              const auto slot_new =
                  static_cast<std::size_t>((y + kCensusRy + 700) % 7);
              fill_padded_row(smoothed.ptr<std::uint8_t>(sy_new), width,
                              scratch.padded_rows[slot_new].data());
              for (int dy = -kCensusRy; dy <= kCensusRy; ++dy) {
                const auto slot = static_cast<std::size_t>((y + dy + 700) % 7);
                ptrs[static_cast<std::size_t>(dy + kCensusRy)] =
                    scratch.padded_rows[slot].data();
              }
              auto* const out_row =
                  dst_census +
                  static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
#if DEPTHD_HAS_AARCH64_NEON
              if (use_neon) {
                compute_cs_census_row_neon(ptrs, width, params_.census_epsilon,
                                           out_row);
              } else
#endif
              {
                compute_cs_census_row_scalar(
                    ptrs, width, params_.census_epsilon, out_row);
              }
            }
          }
        },
        static_cast<double>(num_stripes_));
  };
  compute_image_census(left_smoothed_, census_left_.data());
  compute_image_census(right_smoothed_, census_right_.data());

  const auto w_sz = static_cast<std::size_t>(width);
  const auto d_sz = static_cast<std::size_t>(num_disp);
  const auto row_hyps = w_sz * d_sz;

  // Stages 3-5: SGM Path Cost Aggregation + WTA + Subpixel + L-R Check.
  if (!params_.eight_way) {
    cv::parallel_for_(
        cv::Range(0, num_stripes_), [&](const cv::Range& stripe_range) {
          for (int s = stripe_range.start; s < stripe_range.end; ++s) {
            auto& sc = stripes_[static_cast<std::size_t>(s)];
            const int y0 = (height * s) / num_stripes_;
            const int y1 = (height * (s + 1)) / num_stripes_;
            for (int y = y0; y < y1; ++y) {
              const auto* const lrow =
                  census_left_.data() + static_cast<std::size_t>(y) * w_sz;
              const auto* const rrow =
                  census_right_.data() + static_cast<std::size_t>(y) * w_sz;
              compute_row_matching_cost(lrow, rrow, sc.r_rev.data(),
                                        r_rev_pad_front_, width, d_min,
                                        num_disp, use_neon, sc.row_mc.data());

              for (int x = 0; x < width; ++x) {
                const auto off = static_cast<std::size_t>(x) * d_sz;
                const auto* const mc = sc.row_mc.data() + off;
                if (x == 0) {
                  std::memcpy(sc.row_lr.data(), mc, d_sz);
                } else {
                  sgm_step_pixel(mc, sc.row_lr.data() + off - d_sz,
                                 sc.row_lr.data() + off, num_disp, params_.p1,
                                 params_.p2, use_neon);
                }
                if (y == y0) {
                  std::memcpy(sc.cur_tb.data() + off, mc, d_sz);
                } else {
                  sgm_step_pixel(mc, sc.prev_tb.data() + off,
                                 sc.cur_tb.data() + off, num_disp, params_.p1,
                                 params_.p2, use_neon);
                }
              }

              std::memcpy(sc.row_rl.data() + (w_sz - 1U) * d_sz,
                          sc.row_mc.data() + (w_sz - 1U) * d_sz, d_sz);
              for (int x = width - 2; x >= 0; --x) {
                const auto off = static_cast<std::size_t>(x) * d_sz;
                sgm_step_pixel(sc.row_mc.data() + off,
                               sc.row_rl.data() + off + d_sz,
                               sc.row_rl.data() + off, num_disp, params_.p1,
                               params_.p2, use_neon);
              }

              accumulate_3way_row(sc.row_lr.data(), sc.row_rl.data(),
                                  sc.cur_tb.data(), row_hyps, use_neon,
                                  sc.row_s.data());
              wta_subpixel_lr_row(
                  sc.row_s.data(), width, d_min, num_disp,
                  params_.uniqueness_ratio, params_.disparity_12_max_diff,
                  invalid_sentinel, use_neon, sc.disp2cost.data(),
                  sc.disp2buf.data(), raw_disparity_fixed_.ptr<std::int16_t>(y));
              std::swap(sc.prev_tb, sc.cur_tb);
            }
          }
        },
        static_cast<double>(num_stripes_));
  } else {
    auto& sc0 = stripes_[0];
    // Pass 1 (Top -> Bottom): L->R, R->L, T->B, TL->BR, TR->BL (5 paths fused).
    for (int y = 0; y < height; ++y) {
      const auto* const lrow =
          census_left_.data() + static_cast<std::size_t>(y) * w_sz;
      const auto* const rrow =
          census_right_.data() + static_cast<std::size_t>(y) * w_sz;
      compute_row_matching_cost(lrow, rrow, sc0.r_rev.data(), r_rev_pad_front_,
                                width, d_min, num_disp, use_neon,
                                sc0.row_mc.data());

      std::memcpy(sc0.row_lr.data(), sc0.row_mc.data(), d_sz);
      for (int x = 1; x < width; ++x) {
        const auto off = static_cast<std::size_t>(x) * d_sz;
        sgm_step_pixel(sc0.row_mc.data() + off, sc0.row_lr.data() + off - d_sz,
                       sc0.row_lr.data() + off, num_disp, params_.p1,
                       params_.p2, use_neon);
      }

      std::memcpy(sc0.row_rl.data() + (w_sz - 1U) * d_sz,
                  sc0.row_mc.data() + (w_sz - 1U) * d_sz, d_sz);
      for (int x = width - 2; x >= 0; --x) {
        const auto off = static_cast<std::size_t>(x) * d_sz;
        sgm_step_pixel(sc0.row_mc.data() + off, sc0.row_rl.data() + off + d_sz,
                       sc0.row_rl.data() + off, num_disp, params_.p1,
                       params_.p2, use_neon);
      }

      if (y == 0) {
        std::memcpy(hh_cur_v_.data(), sc0.row_mc.data(), row_hyps);
        std::memcpy(hh_cur_dl_.data(), sc0.row_mc.data(), row_hyps);
        std::memcpy(hh_cur_dr_.data(), sc0.row_mc.data(), row_hyps);
      } else {
        for (int x = 0; x < width; ++x) {
          const auto off = static_cast<std::size_t>(x) * d_sz;
          const auto* const mc = sc0.row_mc.data() + off;
          sgm_step_pixel(mc, hh_prev_v_.data() + off, hh_cur_v_.data() + off,
                         num_disp, params_.p1, params_.p2, use_neon);
          if (x > 0) {
            sgm_step_pixel(mc, hh_prev_dl_.data() + off - d_sz,
                           hh_cur_dl_.data() + off, num_disp, params_.p1,
                           params_.p2, use_neon);
          } else {
            std::memcpy(hh_cur_dl_.data(), mc, d_sz);
          }
          if (x + 1 < width) {
            sgm_step_pixel(mc, hh_prev_dr_.data() + off + d_sz,
                           hh_cur_dr_.data() + off, num_disp, params_.p1,
                           params_.p2, use_neon);
          } else {
            std::memcpy(hh_cur_dr_.data() + off, mc, d_sz);
          }
        }
      }

      auto* const dst_s =
          s_volume_.data() + static_cast<std::size_t>(y) * row_hyps;
      accumulate_8way_pass1_row(sc0.row_lr.data(), sc0.row_rl.data(),
                                hh_cur_v_.data(), hh_cur_dl_.data(),
                                hh_cur_dr_.data(), row_hyps, use_neon, dst_s);
      std::swap(hh_prev_v_, hh_cur_v_);
      std::swap(hh_prev_dl_, hh_cur_dl_);
      std::swap(hh_prev_dr_, hh_cur_dr_);
    }

    // Pass 2 (Bottom -> Top): B->T, BR->TL, BL->TR (remaining 3 paths).
    for (int y = height - 1; y >= 0; --y) {
      const auto* const lrow =
          census_left_.data() + static_cast<std::size_t>(y) * w_sz;
      const auto* const rrow =
          census_right_.data() + static_cast<std::size_t>(y) * w_sz;
      compute_row_matching_cost(lrow, rrow, sc0.r_rev.data(), r_rev_pad_front_,
                                width, d_min, num_disp, use_neon,
                                sc0.row_mc.data());

      if (y == height - 1) {
        std::memcpy(hh_cur_v_.data(), sc0.row_mc.data(), row_hyps);
        std::memcpy(hh_cur_dl_.data(), sc0.row_mc.data(), row_hyps);
        std::memcpy(hh_cur_dr_.data(), sc0.row_mc.data(), row_hyps);
      } else {
        for (int x = 0; x < width; ++x) {
          const auto off = static_cast<std::size_t>(x) * d_sz;
          const auto* const mc = sc0.row_mc.data() + off;
          sgm_step_pixel(mc, hh_prev_v_.data() + off, hh_cur_v_.data() + off,
                         num_disp, params_.p1, params_.p2, use_neon);
          if (x > 0) {
            sgm_step_pixel(mc, hh_prev_dl_.data() + off - d_sz,
                           hh_cur_dl_.data() + off, num_disp, params_.p1,
                           params_.p2, use_neon);
          } else {
            std::memcpy(hh_cur_dl_.data(), mc, d_sz);
          }
          if (x + 1 < width) {
            sgm_step_pixel(mc, hh_prev_dr_.data() + off + d_sz,
                           hh_cur_dr_.data() + off, num_disp, params_.p1,
                           params_.p2, use_neon);
          } else {
            std::memcpy(hh_cur_dr_.data() + off, mc, d_sz);
          }
        }
      }

      auto* const dst_s =
          s_volume_.data() + static_cast<std::size_t>(y) * row_hyps;
      accumulate_8way_pass2_row(hh_cur_v_.data(), hh_cur_dl_.data(),
                                hh_cur_dr_.data(), row_hyps, use_neon, dst_s);
      std::swap(hh_prev_v_, hh_cur_v_);
      std::swap(hh_prev_dl_, hh_cur_dl_);
      std::swap(hh_prev_dr_, hh_cur_dr_);
    }

    // Parallel WTA + Subpixel + L-R Check across all stripes.
    cv::parallel_for_(
        cv::Range(0, num_stripes_), [&](const cv::Range& stripe_range) {
          for (int s = stripe_range.start; s < stripe_range.end; ++s) {
            auto& sc = stripes_[static_cast<std::size_t>(s)];
            const int y0 = (height * s) / num_stripes_;
            const int y1 = (height * (s + 1)) / num_stripes_;
            for (int y = y0; y < y1; ++y) {
              const auto* const row_s =
                  s_volume_.data() + static_cast<std::size_t>(y) * row_hyps;
              wta_subpixel_lr_row(
                  row_s, width, d_min, num_disp, params_.uniqueness_ratio,
                  params_.disparity_12_max_diff, invalid_sentinel, use_neon,
                  sc.disp2cost.data(), sc.disp2buf.data(),
                  raw_disparity_fixed_.ptr<std::int16_t>(y));
            }
          }
        },
        static_cast<double>(num_stripes_));
  }

  // Stage 6: Out-of-place 3x3 median filter (zero per-frame clone) + speckles.
  cv::medianBlur(raw_disparity_fixed_, disparity_fixed, 3);
  if (params_.speckle_window_size > 0 && params_.speckle_range >= 0) {
    cv::filterSpeckles(disparity_fixed, static_cast<double>(invalid_sentinel),
                       params_.speckle_window_size,
                       static_cast<double>(params_.speckle_range * 16),
                       speckle_buffer_);
  }
}

}  // namespace depthd
