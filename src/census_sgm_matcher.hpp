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

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <opencv2/core.hpp>

namespace depthd {

struct CensusSgmParameters {
  std::uint32_t width{728U};
  std::uint32_t height{544U};
  std::int32_t min_disparity{0};
  std::int32_t num_disparities{128};
  bool eight_way{false};
  std::int32_t census_epsilon{1};
  std::uint8_t p1{14U};
  std::uint8_t p2{140U};
  std::int32_t uniqueness_ratio{0};
  std::int32_t disparity_12_max_diff{1};
  std::int32_t speckle_window_size{30};
  std::int32_t speckle_range{2};
  std::int32_t num_threads{2};
  bool force_scalar_reference{false};
  bool operator==(const CensusSgmParameters&) const = default;
};

class CensusSgmMatcher {
 public:
  void configure(const CensusSgmParameters& params);
  void compute(const cv::Mat& left_gray, const cv::Mat& right_gray,
               cv::Mat& disparity_fixed);

 private:
  struct StripeScratch {
    std::array<std::vector<std::uint8_t>, 7> padded_rows{};
    std::vector<std::uint64_t> r_rev{};
    std::vector<std::uint8_t> row_mc{};
    std::vector<std::uint8_t> row_lr{};
    std::vector<std::uint8_t> row_rl{};
    std::vector<std::uint8_t> prev_tb{};
    std::vector<std::uint8_t> cur_tb{};
    std::vector<std::uint16_t> row_s{};
    std::vector<std::uint16_t> disp2cost{};
    std::vector<std::int16_t> disp2buf{};
  };

  CensusSgmParameters params_{};
  bool configured_{false};
  std::int32_t num_stripes_{1};
  std::size_t r_rev_pad_front_{0U};

  cv::Mat left_smoothed_{};
  cv::Mat right_smoothed_{};
  cv::Mat raw_disparity_fixed_{};
  cv::Mat speckle_buffer_{};

  std::vector<std::uint64_t> census_left_{};
  std::vector<std::uint64_t> census_right_{};
  std::vector<StripeScratch> stripes_{};

  // Used only in 8-way ("hh") 2-pass streaming mode; cleared & shrunk in 3-way.
  std::vector<std::uint16_t> s_volume_{};
  std::vector<std::uint8_t> hh_prev_v_{};
  std::vector<std::uint8_t> hh_cur_v_{};
  std::vector<std::uint8_t> hh_prev_dl_{};
  std::vector<std::uint8_t> hh_cur_dl_{};
  std::vector<std::uint8_t> hh_prev_dr_{};
  std::vector<std::uint8_t> hh_cur_dr_{};
};

}  // namespace depthd
