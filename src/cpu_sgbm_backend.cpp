#include "depthd/stereo_backend.hpp"
#include "depthd/opencv_execution.hpp"
#include "depthd/configuration_revision.hpp"
#include "census_sgm_matcher.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iomanip>
#include <locale>
#include <sstream>
#include <limits>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include <nlohmann/json.hpp>
#include <opencv2/calib3d.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

namespace depthd {
namespace {

using Clock = std::chrono::steady_clock;

struct StageTimes {
  Clock::time_point started{};
  Clock::time_point preprocessed{};
  Clock::time_point matched{};
};

[[nodiscard]] double elapsed_ms(const Clock::time_point start,
                                const Clock::time_point end) {
  return std::chrono::duration<double, std::milli>(end - start).count();
}

[[nodiscard]] int cv_type(const ImageEncoding encoding) {
  switch (encoding) {
    case ImageEncoding::kGray8:
      return CV_8UC1;
    case ImageEncoding::kBgr8:
    case ImageEncoding::kRgb8:
      return CV_8UC3;
  }
  throw std::invalid_argument("unsupported image encoding");
}

[[nodiscard]] constexpr std::uint8_t code(const ValidityCode value) noexcept {
  return static_cast<std::uint8_t>(value);
}

void validate_config(const CpuSgbmConfig& config) {
  constexpr auto maximum_dimension = 16'384U;
  if (config.input_width == 0U || config.input_height == 0U ||
      config.working_width == 0U || config.working_height == 0U ||
      config.input_width > maximum_dimension ||
      config.input_height > maximum_dimension ||
      config.working_width > maximum_dimension ||
      config.working_height > maximum_dimension) {
    throw std::invalid_argument("SGBM image dimensions must be in 1..16384");
  }
  if (config.working_width > config.input_width ||
      config.working_height > config.input_height) {
    throw std::invalid_argument("SGBM working dimensions cannot exceed input");
  }
  const auto horizontal_ratio = static_cast<std::uint64_t>(config.input_width) *
                                config.working_height;
  const auto vertical_ratio = static_cast<std::uint64_t>(config.input_height) *
                              config.working_width;
  if (horizontal_ratio != vertical_ratio) {
    throw std::invalid_argument(
        "SGBM input and working grids must have equal aspect ratio");
  }
  if (config.working_disparities <= 0 ||
      config.working_disparities % 16 != 0 ||
      config.working_disparities >=
          static_cast<std::int32_t>(config.working_width)) {
    throw std::invalid_argument(
        "SGBM working disparity count must be a positive multiple of 16 "
        "smaller than the working width");
  }
  if (!std::isfinite(config.accepted_min_disparity_px) ||
      !std::isfinite(config.accepted_max_disparity_px) ||
      config.accepted_max_disparity_px <=
          config.accepted_min_disparity_px ||
      config.block_size < 1 ||
      config.block_size > 255 || config.block_size % 2 == 0) {
    throw std::invalid_argument("invalid SGBM disparity range or block size");
  }
  if (config.opencv_threads < 1 || config.opencv_threads > 64) {
    throw std::invalid_argument("OpenCV thread count must be in 1..64");
  }
  if (config.algorithm == CpuSgbmConfig::Algorithm::kBm &&
      config.block_size < 5) {
    throw std::invalid_argument("StereoBM block size must be at least 5");
  }
  if (config.uniqueness_ratio < 0 || config.uniqueness_ratio > 100 ||
      (config.sgbm_mode != "3way" && config.sgbm_mode != "standard" &&
       config.sgbm_mode != "hh4" && config.sgbm_mode != "hh") ||
      config.speckle_window_size < 0 || config.speckle_window_size > 10000 ||
      config.speckle_range < 0 || config.speckle_range > 256 ||
      config.disparity_12_max_diff < -1 ||
      config.disparity_12_max_diff > 256 ||
      config.pre_filter_cap < 1 || config.pre_filter_cap > 63 ||
      config.bm_pre_filter_size < 5 || config.bm_pre_filter_size > 255 ||
      config.bm_pre_filter_size % 2 == 0 ||
      config.bm_texture_threshold < 0 ||
      config.bm_texture_threshold > 255 ||
      config.specular_threshold < 1 || config.specular_threshold > 256 ||
      (config.median_filter_size != 0 && config.median_filter_size != 3 &&
       config.median_filter_size != 5)) {
    throw std::invalid_argument("stereo matcher control is out of range");
  }
  if (config.algorithm == CpuSgbmConfig::Algorithm::kSgbm &&
      config.sgbm_mode == "hh") {
    const auto volume = static_cast<std::uint64_t>(config.working_width) *
                        config.working_height *
                        static_cast<std::uint64_t>(config.working_disparities);
    if (volume > 40'000'000ULL) {
      throw std::invalid_argument(
          "SGBM full hh mode volume exceeds the 40M hypothesis memory bound");
    }
  }
  if (config.algorithm == CpuSgbmConfig::Algorithm::kCensusSgm) {
    if (config.sgbm_mode != "3way") {
      throw std::invalid_argument(
          "census_sgm requires sgbm_mode 3way");
    }
    if (config.census_epsilon < 0 || config.census_epsilon > 15) {
      throw std::invalid_argument(
          "census_sgm epsilon must be in 0..15");
    }
    const int eff_p1 = config.census_p1 == 0 ? 14 : config.census_p1;
    const int eff_p2 = config.census_p2 == 0 ? 140 : config.census_p2;
    if (eff_p1 < 1 || eff_p1 > 191 || eff_p2 < eff_p1 || eff_p2 > 191) {
      throw std::invalid_argument(
          "invalid census_sgm smoothness penalties (must be in 1..191)");
    }
  }
  const auto search_end =
      static_cast<std::int64_t>(config.working_min_disparity) +
      config.working_disparities;
  if (search_end <= 0 ||
      search_end >= static_cast<std::int64_t>(config.working_width)) {
    throw std::invalid_argument(
        "SGBM search interval leaves no non-border output region");
  }
  const int effective_block_size =
      config.algorithm == CpuSgbmConfig::Algorithm::kCensusSgm
          ? 9
          : config.block_size;
  const cv::Rect matcher_roi = cv::getValidDisparityROI(
      cv::Rect(0, 0, static_cast<int>(config.working_width),
               static_cast<int>(config.working_height)),
      cv::Rect(0, 0, static_cast<int>(config.working_width),
               static_cast<int>(config.working_height)),
      config.working_min_disparity, config.working_disparities,
      effective_block_size);
  if (matcher_roi.width <= 0 || matcher_roi.height <= 0) {
    throw std::invalid_argument(
        config.algorithm == CpuSgbmConfig::Algorithm::kCensusSgm
            ? "census_sgm search leaves no valid matcher ROI"
            : "SGBM search leaves no valid matcher ROI");
  }
  const auto invalid_sentinel_fixed =
      (static_cast<std::int64_t>(config.working_min_disparity) - 1) * 16;
  const auto search_end_fixed = search_end * 16;
  if (invalid_sentinel_fixed < std::numeric_limits<std::int16_t>::min() ||
      search_end_fixed > std::numeric_limits<std::int16_t>::max()) {
    throw std::invalid_argument(
        "SGBM search interval exceeds OpenCV fixed-disparity storage");
  }
  if (config.accepted_min_disparity_px <
          static_cast<float>(config.working_min_disparity) ||
      config.accepted_max_disparity_px > static_cast<float>(search_end)) {
    throw std::invalid_argument(
        "accepted full-resolution disparity range is inconsistent with the "
        "native matcher search interval");
  }
}

[[nodiscard]] CpuSgbmConfig normalize_effective_config(CpuSgbmConfig cfg) {
  cfg.control_poll_interval_ms = 0U;
  switch (cfg.algorithm) {
    case CpuSgbmConfig::Algorithm::kSgbm:
      cfg.bm_pre_filter_size = 0;
      cfg.bm_texture_threshold = 0;
      cfg.census_epsilon = 0;
      cfg.census_p1 = 0;
      cfg.census_p2 = 0;
      break;
    case CpuSgbmConfig::Algorithm::kBm:
      cfg.sgbm_mode.clear();
      cfg.census_epsilon = 0;
      cfg.census_p1 = 0;
      cfg.census_p2 = 0;
      break;
    case CpuSgbmConfig::Algorithm::kCensusSgm:
      cfg.block_size = 9;
      cfg.pre_filter_cap = 0;
      cfg.bm_pre_filter_size = 0;
      cfg.bm_texture_threshold = 0;
      cfg.census_p1 = cfg.census_p1 == 0 ? 14 : cfg.census_p1;
      cfg.census_p2 = cfg.census_p2 == 0 ? 140 : cfg.census_p2;
      break;
  }
  return cfg;
}

[[nodiscard]] CensusSgmParameters make_census_parameters(
    const CpuSgbmConfig& config, const bool force_scalar_reference = false) {
  const int eff_p1 = config.census_p1 == 0 ? 14 : config.census_p1;
  const int eff_p2 = config.census_p2 == 0 ? 140 : config.census_p2;
  CensusSgmParameters params{};
  params.width = config.working_width;
  params.height = config.working_height;
  params.min_disparity = config.working_min_disparity;
  params.num_disparities = config.working_disparities;
  params.census_epsilon = config.census_epsilon;
  params.p1 = static_cast<std::uint8_t>(eff_p1);
  params.p2 = static_cast<std::uint8_t>(eff_p2);
  params.uniqueness_ratio = config.uniqueness_ratio;
  params.disparity_12_max_diff = config.disparity_12_max_diff;
  params.speckle_window_size = config.speckle_window_size;
  params.speckle_range = config.speckle_range;
  params.num_threads = config.opencv_threads;
  params.force_scalar_reference = force_scalar_reference;
  return params;
}

[[nodiscard]] bool same_effective_configuration(CpuSgbmConfig left,
                                                  CpuSgbmConfig right) {
  return normalize_effective_config(std::move(left)) ==
         normalize_effective_config(std::move(right));
}

[[nodiscard]] CpuSgbmConfig load_control_file(
    const std::string& document, const CpuSgbmConfig& base) {
  std::vector<std::set<std::string>> seen_stack;
  const nlohmann::json::parser_callback_t callback =
      [&](int /*depth*/, nlohmann::json::parse_event_t event,
          nlohmann::json& parsed) {
        if (event == nlohmann::json::parse_event_t::object_start) {
          seen_stack.emplace_back();
        } else if (event == nlohmann::json::parse_event_t::object_end) {
          if (!seen_stack.empty()) {
            seen_stack.pop_back();
          }
        } else if (event == nlohmann::json::parse_event_t::key) {
          if (!seen_stack.empty() &&
              !seen_stack.back().insert(parsed.get<std::string>()).second) {
            throw std::invalid_argument(
                "unknown or duplicate stereo field: " +
                parsed.get<std::string>());
          }
        }
        return true;
      };
  nlohmann::json root;
  try {
    root = nlohmann::json::parse(document.begin(), document.end(), callback,
                                 true, false);
  } catch (const nlohmann::json::exception&) {
    throw std::invalid_argument("stereo control file is not a JSON object");
  }
  if (!root.is_object()) {
    throw std::invalid_argument("stereo control file is not a JSON object");
  }
  const std::set<std::string> allowed{
      "schema_version",      "algorithm",          "sgbm_mode",
      "min_disparity",       "search_range",       "max_disparity",
      "block_size",          "uniqueness_ratio",   "speckle_window_size",
      "speckle_range",       "disparity_12_max_diff", "pre_filter_cap",
      "bm_pre_filter_size",  "bm_texture_threshold", "specular_threshold",
      "median_filter_size",  "opencv_threads"};
  for (const auto& [key, _] : root.items()) {
    if (!allowed.contains(key)) {
      throw std::invalid_argument("unknown or duplicate stereo field: " + key);
    }
  }
  const auto required_int = [&](const char* key) -> int {
    const auto it = root.find(key);
    if (it == root.end() || it->is_boolean() || !it->is_number_integer()) {
      throw std::invalid_argument(std::string("invalid stereo field: ") + key);
    }
    const auto value = it->get<std::int64_t>();
    if (value < std::numeric_limits<int>::min() ||
        value > std::numeric_limits<int>::max()) {
      throw std::invalid_argument(std::string("invalid stereo field: ") + key);
    }
    return static_cast<int>(value);
  };
  if (required_int("schema_version") != 1) {
    throw std::invalid_argument("unsupported stereo control schema");
  }
  const auto algorithm_it = root.find("algorithm");
  if (algorithm_it == root.end() || !algorithm_it->is_string()) {
    throw std::invalid_argument("invalid stereo algorithm");
  }
  const auto& algorithm = algorithm_it->get_ref<const std::string&>();
  CpuSgbmConfig updated = base;
  if (algorithm == "sgbm") {
    updated.algorithm = CpuSgbmConfig::Algorithm::kSgbm;
  } else if (algorithm == "bm") {
    updated.algorithm = CpuSgbmConfig::Algorithm::kBm;
  } else if (algorithm == "census_sgm") {
    updated.algorithm = CpuSgbmConfig::Algorithm::kCensusSgm;
  } else {
    throw std::invalid_argument("unknown stereo algorithm");
  }
  updated.working_min_disparity = required_int("min_disparity");
  updated.working_disparities = required_int("search_range");
  updated.accepted_min_disparity_px =
      static_cast<float>(updated.working_min_disparity);
  updated.accepted_max_disparity_px =
      static_cast<float>(required_int("max_disparity"));
  updated.block_size = required_int("block_size");
  const auto mode_it = root.find("sgbm_mode");
  if (mode_it == root.end()) {
    updated.sgbm_mode = "3way";
  } else if (!mode_it->is_string()) {
    throw std::invalid_argument("invalid stereo field: sgbm_mode");
  } else {
    updated.sgbm_mode = mode_it->get<std::string>();
  }
  updated.uniqueness_ratio = required_int("uniqueness_ratio");
  updated.speckle_window_size = required_int("speckle_window_size");
  updated.speckle_range = required_int("speckle_range");
  updated.disparity_12_max_diff = required_int("disparity_12_max_diff");
  updated.pre_filter_cap = required_int("pre_filter_cap");
  updated.bm_pre_filter_size = required_int("bm_pre_filter_size");
  updated.bm_texture_threshold = required_int("bm_texture_threshold");
  updated.specular_threshold = required_int("specular_threshold");
  const auto median_it = root.find("median_filter_size");
  updated.median_filter_size =
      median_it == root.end() ? 0 : required_int("median_filter_size");
  updated.opencv_threads = required_int("opencv_threads");
  validate_config(updated);
  return updated;
}

struct DisparityDepthLut {
  enum StatBin : std::uint8_t {
    kStatInvalidInput = 0,
    kStatValidDepth = 1,
    kStatReprojectionFailure = 2,
    kStatOutsideDepthRange = 3,
  };

  struct Entry {
    float disp_px{};
    float depth_m{};
    std::uint8_t disp_validity{};
    std::uint8_t depth_validity{};
    std::uint8_t confidence{};
    std::uint8_t is_disp_valid{};
    std::uint8_t stat_bin{};
  };

  struct Key {
    std::int32_t min_fixed{};
    std::int32_t max_fixed{};
    float accepted_min_px{};
    float accepted_max_px{};
    bool with_depth{};
    double q11{};
    double q14{};
    double q15{};
    float min_depth_m{};
    float max_depth_m{};
    bool operator==(const Key&) const = default;
  };

  Key key{};
  std::vector<Entry> entries;

  [[nodiscard]] std::size_t index_of(const std::int16_t k) const noexcept {
    const auto ki = static_cast<std::int32_t>(k);
    if (ki < key.min_fixed) return 0U;
    if (ki > key.max_fixed) return entries.size() - 1U;
    return static_cast<std::size_t>(ki - key.min_fixed + 1);
  }

  void ensure(const Key& desired) {
    if (!entries.empty() && key == desired) {
      return;
    }
    key = desired;
    const auto span =
        static_cast<std::size_t>(desired.max_fixed - desired.min_fixed + 1);
    entries.resize(span + 2U);
    const float nan_f = std::numeric_limits<float>::quiet_NaN();

    const auto make_entry = [&](const std::int32_t k_fixed) -> Entry {
      Entry e{};
      const float raw_px = static_cast<float>(k_fixed) / 16.0F;
      if (raw_px < desired.accepted_min_px) {
        e.disp_px = nan_f;
        e.depth_m = nan_f;
        e.disp_validity = code(ValidityCode::kInconsistent);
        e.depth_validity = code(ValidityCode::kInconsistent);
        e.confidence = 0U;
        e.is_disp_valid = 0U;
        e.stat_bin = kStatInvalidInput;
        return e;
      }
      if (raw_px >= desired.accepted_max_px) {
        e.disp_px = nan_f;
        e.depth_m = nan_f;
        e.disp_validity = code(ValidityCode::kOutsideDisparityRange);
        e.depth_validity = code(ValidityCode::kOutsideDisparityRange);
        e.confidence = 0U;
        e.is_disp_valid = 0U;
        e.stat_bin = kStatInvalidInput;
        return e;
      }
      e.disp_px = raw_px;
      e.disp_validity = code(ValidityCode::kValid);
      e.confidence = 255U;
      e.is_disp_valid = 1U;
      if (!desired.with_depth) {
        e.depth_m = nan_f;
        e.depth_validity = code(ValidityCode::kValid);
        e.stat_bin = kStatValidDepth;
        return e;
      }
      const double z_num = desired.q11;
      const double w =
          desired.q14 * static_cast<double>(raw_px) + desired.q15;
      if (!std::isfinite(z_num) || !std::isfinite(w) || w <= 0.0) {
        e.depth_m = nan_f;
        e.depth_validity = code(ValidityCode::kReprojectionFailure);
        e.stat_bin = kStatReprojectionFailure;
        return e;
      }
      const double depth = z_num / w;
      if (!std::isfinite(depth)) {
        e.depth_m = nan_f;
        e.depth_validity = code(ValidityCode::kReprojectionFailure);
        e.stat_bin = kStatReprojectionFailure;
        return e;
      }
      if (depth < static_cast<double>(desired.min_depth_m) ||
          depth > static_cast<double>(desired.max_depth_m)) {
        e.depth_m = nan_f;
        e.depth_validity = code(ValidityCode::kOutsideDepthRange);
        e.stat_bin = kStatOutsideDepthRange;
        return e;
      }
      e.depth_m = static_cast<float>(depth);
      e.depth_validity = code(ValidityCode::kValid);
      e.stat_bin = kStatValidDepth;
      return e;
    };

    entries[0] = make_entry(desired.min_fixed - 16);
    for (std::int32_t k = desired.min_fixed; k <= desired.max_fixed; ++k) {
      entries[static_cast<std::size_t>(k - desired.min_fixed + 1)] =
          make_entry(k);
    }
    entries[span + 1U] = make_entry(desired.max_fixed + 16);
  }
};

[[nodiscard]] bool canonical_horizontal_q(
    const RectifiedCalibrationView& calibration) noexcept {
  const auto& q = calibration.reprojection_q;
  return q[8] == 0.0 && q[9] == 0.0 && q[10] == 0.0 && q[12] == 0.0 &&
         q[13] == 0.0;
}

struct SwapPair {
  std::uint8_t a{};
  std::uint8_t b{};
};

template <std::size_t MaxPairs>
struct SortingNetwork {
  std::array<SwapPair, MaxPairs> pairs{};
  std::size_t count{};
};

// Knuth TAOCP Vol. 3 5.2.2 Algorithm M (Batcher's Merge-Exchange full sort).
template <std::size_t N>
constexpr auto make_batcher_network() {
  SortingNetwork<256> net{};
  int t = 0;
  while ((1 << t) < static_cast<int>(N)) {
    ++t;
  }
  for (int p = 1 << (t - 1); p > 0; p >>= 1) {
    int q = 1 << (t - 1);
    int r = 0;
    int d = p;
    while (true) {
      for (int i = 0; i < static_cast<int>(N) - d; ++i) {
        if ((i & p) == r) {
          net.pairs[net.count++] = {static_cast<std::uint8_t>(i),
                                    static_cast<std::uint8_t>(i + d)};
        }
      }
      if (q == p) break;
      d = q - p;
      q >>= 1;
      r = p;
    }
  }
  return net;
}

constexpr bool verify_zero_one_principle_9() {
  constexpr auto net = make_batcher_network<9>();
  for (unsigned mask = 0U; mask < (1U << 9U); ++mask) {
    std::array<int, 9> a{};
    for (std::size_t i = 0U; i < 9U; ++i) {
      a[i] = static_cast<int>((mask >> i) & 1U);
    }
    for (std::size_t k = 0U; k < net.count; ++k) {
      const auto p = net.pairs[k];
      if (a[p.a] > a[p.b]) {
        const int tmp = a[p.a];
        a[p.a] = a[p.b];
        a[p.b] = tmp;
      }
    }
    for (std::size_t i = 1U; i < 9U; ++i) {
      if (a[i - 1U] > a[i]) return false;
    }
  }
  return true;
}
static_assert(verify_zero_one_principle_9(),
              "9-element Batcher sorting network must sort all 0-1 inputs");

template <std::size_t N>
inline void sort_scalar_network(std::array<std::int16_t, N>& s) noexcept {
  constexpr auto kNet = make_batcher_network<N>();
  [&]<std::size_t... Is>(std::index_sequence<Is...>) noexcept {
    ((
         [&]() noexcept {
           constexpr auto pair = kNet.pairs[Is];
           const std::int16_t lo = std::min(s[pair.a], s[pair.b]);
           const std::int16_t hi = std::max(s[pair.a], s[pair.b]);
           s[pair.a] = lo;
           s[pair.b] = hi;
         }()),
     ...);
  }(std::make_index_sequence<kNet.count>{});
}

#if defined(__ARM_NEON)
template <std::size_t N>
inline void sort_neon_network(std::array<int16x8_t, N>& s) noexcept {
  constexpr auto kNet = make_batcher_network<N>();
  [&]<std::size_t... Is>(std::index_sequence<Is...>) noexcept {
    ((
         [&]() noexcept {
           constexpr auto pair = kNet.pairs[Is];
           const int16x8_t lo = vminq_s16(s[pair.a], s[pair.b]);
           const int16x8_t hi = vmaxq_s16(s[pair.a], s[pair.b]);
           s[pair.a] = lo;
           s[pair.b] = hi;
         }()),
     ...);
  }(std::make_index_sequence<kNet.count>{});
}
#else
struct alignas(16) Vec8i16 {
  std::int16_t v[8];
};

template <std::size_t N>
inline void sort_vec8_network(std::array<Vec8i16, N>& s) noexcept {
  constexpr auto kNet = make_batcher_network<N>();
  [&]<std::size_t... Is>(std::index_sequence<Is...>) noexcept {
    ((
         [&]() noexcept {
           constexpr auto pair = kNet.pairs[Is];
           auto& va = s[pair.a];
           auto& vb = s[pair.b];
           for (int l = 0; l < 8; ++l) {
             const std::int16_t lo = std::min(va.v[l], vb.v[l]);
             const std::int16_t hi = std::max(va.v[l], vb.v[l]);
             va.v[l] = lo;
             vb.v[l] = hi;
           }
         }()),
     ...);
  }(std::make_index_sequence<kNet.count>{});
}
#endif

template <int KernelSize>
void filter_disparity_median_kernel(
    const std::int16_t* const source, const std::size_t source_stride,
    std::int16_t* const destination, const std::size_t destination_stride,
    const int roi_left, const int roi_right, const int roi_top,
    const int roi_bottom, const std::int16_t min_valid,
    const std::int16_t max_valid, const int num_stripes) {
  static_assert(KernelSize == 3 || KernelSize == 5);
  constexpr int radius = KernelSize / 2;
  constexpr std::size_t N = static_cast<std::size_t>(KernelSize * KernelSize);
  constexpr std::int16_t kSentinelHi = std::numeric_limits<std::int16_t>::max();
  constexpr std::int16_t kSentinelLo = std::numeric_limits<std::int16_t>::min();

  const auto scalar_pixel = [&](const int x, const int y) noexcept -> std::int16_t {
    const std::int16_t center =
        source[static_cast<std::size_t>(y) * source_stride +
               static_cast<std::size_t>(x)];
    if (center < min_valid || center > max_valid) {
      return center;
    }
    const int ny_begin = std::max(roi_top, y - radius);
    const int ny_end = std::min(roi_bottom - 1, y + radius);
    const int nx_begin = std::max(roi_left, x - radius);
    const int nx_end = std::min(roi_right - 1, x + radius);
    std::array<std::int16_t, N> s;
    s.fill(kSentinelHi);
    std::size_t idx = 0U;
    std::size_t count = 0U;
    for (int ny = ny_begin; ny <= ny_end; ++ny) {
      const auto* const n_row =
          source + static_cast<std::size_t>(ny) * source_stride;
      for (int nx = nx_begin; nx <= nx_end; ++nx) {
        const std::int16_t cand = n_row[nx];
        const bool ok = (cand >= min_valid && cand <= max_valid);
        s[idx++] = ok ? cand : kSentinelHi;
        count += static_cast<std::size_t>(ok);
      }
    }
    sort_scalar_network<N>(s);
    return count > 0U ? s[count >> 1U] : center;
  };

  const int inner_x_begin = roi_left + radius;
  const int inner_x_end = roi_right - radius;

  cv::parallel_for_(
      cv::Range(roi_top, roi_bottom),
      [&](const cv::Range& rows) {
        for (int y = rows.start; y < rows.end; ++y) {
          auto* const dst_row =
              destination + static_cast<std::size_t>(y) * destination_stride;
          if (y < roi_top + radius || y >= roi_bottom - radius ||
              inner_x_end - inner_x_begin < 8) {
            for (int x = roi_left; x < roi_right; ++x) {
              dst_row[x] = scalar_pixel(x, y);
            }
            continue;
          }

          for (int x = roi_left; x < inner_x_begin; ++x) {
            dst_row[x] = scalar_pixel(x, y);
          }

          const auto* const src_row =
              source + static_cast<std::size_t>(y) * source_stride;
          int x = inner_x_begin;
#if defined(__ARM_NEON)
          // Alternating dual-sentinel parity (+32767 / -32768): for odd N and
          // any valid count c in [1, N], floor((N - c) / 2) taps land at -32768
          // and ceil((N - c) / 2) taps land at +32767, placing sorted_valid[c >> 1]
          // unconditionally at s[N / 2] with zero stack spills and ~45% DCE.
          const int16x8_t vmin_v = vdupq_n_s16(min_valid);
          const int16x8_t vmax_v = vdupq_n_s16(max_valid);
          const int16x8_t vsent_hi = vdupq_n_s16(kSentinelHi);
          const int16x8_t vsent_lo = vdupq_n_s16(kSentinelLo);
          for (; x + 8 <= inner_x_end; x += 8) {
            const int16x8_t center = vld1q_s16(src_row + x);
            const uint16x8_t center_ok =
                vandq_u16(vcgeq_s16(center, vmin_v), vcleq_s16(center, vmax_v));
            if (vmaxvq_u16(center_ok) == 0U) {
              vst1q_s16(dst_row + x, center);
              continue;
            }
            std::array<int16x8_t, N> s;
            uint16x8_t put_high = vdupq_n_u16(0xFFFFU);
            std::size_t idx = 0U;
            for (int dy = -radius; dy <= radius; ++dy) {
              const auto* const n_row =
                  source + static_cast<std::size_t>(y + dy) * source_stride;
              for (int dx = -radius; dx <= radius; ++dx) {
                const int16x8_t val = vld1q_s16(n_row + (x + dx));
                const uint16x8_t ok =
                    vandq_u16(vcgeq_s16(val, vmin_v), vcleq_s16(val, vmax_v));
                const int16x8_t sent = vbslq_s16(put_high, vsent_hi, vsent_lo);
                s[idx++] = vbslq_s16(ok, val, sent);
                put_high = veorq_u16(put_high, vmvnq_u16(ok));
              }
            }
            sort_neon_network<N>(s);
            vst1q_s16(dst_row + x, vbslq_s16(center_ok, s[N / 2U], center));
          }
#else
          for (; x + 8 <= inner_x_end; x += 8) {
            std::uint8_t any_ok = 0U;
            std::array<std::uint8_t, 8> center_ok{};
            std::array<std::int16_t, 8> cvals{};
            for (int l = 0; l < 8; ++l) {
              const std::int16_t cv = src_row[x + l];
              cvals[static_cast<std::size_t>(l)] = cv;
              const std::uint8_t ok =
                  static_cast<std::uint8_t>(cv >= min_valid && cv <= max_valid);
              center_ok[static_cast<std::size_t>(l)] = ok;
              any_ok |= ok;
            }
            if (any_ok == 0U) {
              std::memcpy(dst_row + x, cvals.data(), 8U * sizeof(std::int16_t));
              continue;
            }
            std::array<Vec8i16, N> s{};
            std::array<bool, 8> put_high{true, true, true, true,
                                         true, true, true, true};
            std::size_t idx = 0U;
            for (int dy = -radius; dy <= radius; ++dy) {
              const auto* const n_row =
                  source + static_cast<std::size_t>(y + dy) * source_stride;
              for (int dx = -radius; dx <= radius; ++dx) {
                auto& slot = s[idx++];
                for (int l = 0; l < 8; ++l) {
                  const auto lu = static_cast<std::size_t>(l);
                  const std::int16_t val = n_row[x + dx + l];
                  const bool ok = (val >= min_valid && val <= max_valid);
                  if (ok) {
                    slot.v[l] = val;
                  } else {
                    slot.v[l] = put_high[lu] ? kSentinelHi : kSentinelLo;
                    put_high[lu] = !put_high[lu];
                  }
                }
              }
            }
            sort_vec8_network<N>(s);
            for (int l = 0; l < 8; ++l) {
              const auto lu = static_cast<std::size_t>(l);
              dst_row[x + l] =
                  center_ok[lu] != 0U ? s[N / 2U].v[l] : cvals[lu];
            }
          }
#endif
          for (; x < roi_right; ++x) {
            dst_row[x] = scalar_pixel(x, y);
          }
        }
      },
      static_cast<double>(std::max(1, num_stripes)));
}

void filter_disparity_median_impl(
    const std::int16_t* const source, const std::size_t source_stride,
    std::int16_t* const destination, const std::size_t destination_stride,
    const std::uint32_t width, const std::uint32_t height,
    const RegionU32 valid_roi, const int kernel_size,
    const float accepted_min_px, const float accepted_max_px,
    const int num_stripes = 2) {
  if (kernel_size != 3 && kernel_size != 5) {
    throw std::invalid_argument("median filter size must be 3 or 5");
  }
  const int roi_left = static_cast<int>(valid_roi.x);
  const int roi_right = static_cast<int>(valid_roi.x + valid_roi.width);
  const int roi_top = static_cast<int>(valid_roi.y);
  const int roi_bottom = static_cast<int>(valid_roi.y + valid_roi.height);
  if (roi_left < 0 || roi_top < 0 ||
      roi_right > static_cast<int>(width) ||
      roi_bottom > static_cast<int>(height)) {
    throw std::invalid_argument("median filter valid_roi exceeds grid");
  }
  const auto is_valid_float = [=](const std::int32_t value) noexcept -> bool {
    const float px = static_cast<float>(value) * (1.0F / 16.0F);
    return px >= accepted_min_px && px < accepted_max_px;
  };

  // Derive exact integer bounds matching the float32 predicate over int16_t.
  std::int32_t min_valid_i32 = 32768;
  std::int32_t max_valid_i32 = -32769;
  const std::int32_t approx_min = std::clamp<std::int32_t>(
      std::isfinite(accepted_min_px)
          ? static_cast<std::int32_t>(std::floor(accepted_min_px * 16.0F)) - 2
          : -32768,
      -32768, 32767);
  const std::int32_t approx_max = std::clamp<std::int32_t>(
      std::isfinite(accepted_max_px)
          ? static_cast<std::int32_t>(std::ceil(accepted_max_px * 16.0F)) + 2
          : 32767,
      -32768, 32767);
  for (std::int32_t v = approx_min; v <= approx_max; ++v) {
    if (is_valid_float(v)) {
      min_valid_i32 = v;
      break;
    }
  }
  if (min_valid_i32 <= 32767) {
    for (std::int32_t v = approx_max; v >= min_valid_i32; --v) {
      if (is_valid_float(v)) {
        max_valid_i32 = v;
        break;
      }
    }
  }

  if (min_valid_i32 > max_valid_i32) {
    for (int y = roi_top; y < roi_bottom; ++y) {
      std::memcpy(
          destination + static_cast<std::size_t>(y) * destination_stride +
              static_cast<std::size_t>(roi_left),
          source + static_cast<std::size_t>(y) * source_stride +
              static_cast<std::size_t>(roi_left),
          static_cast<std::size_t>(roi_right - roi_left) *
              sizeof(std::int16_t));
    }
    return;
  }

  // Fallback only if INT16_MIN (-32768) or INT16_MAX (32767) itself is a valid
  // disparity (impossible under validate_config).
  if (min_valid_i32 <= -32768 || max_valid_i32 >= 32767) {
    const int radius = kernel_size / 2;
    cv::parallel_for_(cv::Range(roi_top, roi_bottom),
                      [&](const cv::Range& rows) {
      std::array<std::int16_t, 25> window{};
      for (int y = rows.start; y < rows.end; ++y) {
        const auto* const src_row =
            source + static_cast<std::size_t>(y) * source_stride;
        auto* const dst_row =
            destination + static_cast<std::size_t>(y) * destination_stride;
        const int ny_begin = std::max(roi_top, y - radius);
        const int ny_end = std::min(roi_bottom - 1, y + radius);
        for (int x = roi_left; x < roi_right; ++x) {
          const std::int16_t center = src_row[x];
          if (center < min_valid_i32 || center > max_valid_i32) {
            dst_row[x] = center;
            continue;
          }
          const int nx_begin = std::max(roi_left, x - radius);
          const int nx_end = std::min(roi_right - 1, x + radius);
          std::size_t count = 0U;
          for (int ny = ny_begin; ny <= ny_end; ++ny) {
            const auto* const n_row =
                source + static_cast<std::size_t>(ny) * source_stride;
            for (int nx = nx_begin; nx <= nx_end; ++nx) {
              const std::int16_t candidate = n_row[nx];
              if (candidate >= min_valid_i32 && candidate <= max_valid_i32) {
                std::size_t pos = count++;
                while (pos > 0U && window[pos - 1U] > candidate) {
                  window[pos] = window[pos - 1U];
                  --pos;
                }
                window[pos] = candidate;
              }
            }
          }
          dst_row[x] = count > 0U ? window[count / 2U] : center;
        }
      }
    });
    return;
  }

  const auto min_valid = static_cast<std::int16_t>(min_valid_i32);
  const auto max_valid = static_cast<std::int16_t>(max_valid_i32);
  if (kernel_size == 3) {
    filter_disparity_median_kernel<3>(source, source_stride, destination,
                                      destination_stride, roi_left, roi_right,
                                      roi_top, roi_bottom, min_valid, max_valid,
                                      num_stripes);
  } else {
    filter_disparity_median_kernel<5>(source, source_stride, destination,
                                      destination_stride, roi_left, roi_right,
                                      roi_top, roi_bottom, min_valid, max_valid,
                                      num_stripes);
  }
}

struct RowStats {
  std::size_t disp_valid{};
  std::array<std::uint64_t, 4> bins{};
};

[[nodiscard]] bool execute_fused_postprocess(
    std::int16_t* const disparity_fixed, const std::size_t fixed_stride,
    std::int16_t* const median_scratch, const std::size_t median_stride,
    const std::uint8_t* const left_luma, const std::size_t luma_stride,
    const CpuSgbmConfig& config, const DisparityMetadata& metadata,
    const FusedStereoDepthRequest& request, DisparityDepthLut& lut,
    std::vector<RowStats>& row_stats, std::size_t& out_valid_disp_pixels) {
  const bool with_depth = request.calibration != nullptr;
  if (with_depth) {
    validate(*request.calibration);
    if (!same_grid(metadata.grid, request.calibration->grid)) {
      throw std::invalid_argument(
          "disparity grid must match the rectified calibration grid");
    }
    if (!std::isfinite(request.depth_options.minimum_depth_m) ||
        !std::isfinite(request.depth_options.maximum_depth_m) ||
        request.depth_options.minimum_depth_m <= 0.0F ||
        request.depth_options.maximum_depth_m <=
            request.depth_options.minimum_depth_m) {
      throw std::invalid_argument(
          "depth limits must be finite, positive, and strictly ordered");
    }
    if (!metric_depth_authorized(request.calibration->authority) &&
        !request.depth_options.allow_provisional_for_engineering) {
      throw std::invalid_argument(
          "provisional calibration requires an explicit engineering-only depth "
          "override");
    }
    if (!canonical_horizontal_q(*request.calibration)) {
      return false;
    }
  }

  const std::int32_t min_fixed = config.working_min_disparity * 16;
  const std::int32_t max_fixed =
      (config.working_min_disparity + config.working_disparities) * 16;
  DisparityDepthLut::Key desired{};
  desired.min_fixed = min_fixed;
  desired.max_fixed = max_fixed;
  desired.accepted_min_px = metadata.accepted_min_disparity_px;
  desired.accepted_max_px = metadata.accepted_max_disparity_px;
  desired.with_depth = with_depth;
  if (with_depth) {
    const auto& q = request.calibration->reprojection_q;
    desired.q11 = q[11];
    desired.q14 = q[14];
    desired.q15 = q[15];
    desired.min_depth_m = request.depth_options.minimum_depth_m;
    desired.max_depth_m = request.depth_options.maximum_depth_m;
  }
  lut.ensure(desired);

  const int width = static_cast<int>(metadata.grid.width);
  const int height = static_cast<int>(metadata.grid.height);
  const int roi_left = static_cast<int>(metadata.valid_roi.x);
  const int roi_right =
      static_cast<int>(metadata.valid_roi.x + metadata.valid_roi.width);
  const int roi_top = static_cast<int>(metadata.valid_roi.y);
  const int roi_bottom =
      static_cast<int>(metadata.valid_roi.y + metadata.valid_roi.height);
  const bool check_specular =
      config.specular_threshold < 256 && left_luma != nullptr;
  const auto specular_sentinel = static_cast<std::int16_t>(min_fixed - 16);

  // Pre-mask saturated specular pixels prior to optional median filtering so
  // they emit kInconsistent and never bias neighboring valid medians, while
  // preserving kOutsideDisparityRange on pixels already >= accepted_max_px.
  const double post_stripes =
      static_cast<double>(std::max(1, config.opencv_threads));
  if (check_specular) {
    const auto threshold = static_cast<std::uint8_t>(config.specular_threshold);
    const float accepted_max_px = metadata.accepted_max_disparity_px;
    cv::parallel_for_(
        cv::Range(roi_top, roi_bottom),
        [&](const cv::Range& rows) {
          for (int y = rows.start; y < rows.end; ++y) {
            auto* const fixed_row =
                disparity_fixed + static_cast<std::size_t>(y) * fixed_stride;
            const auto* const luma_row =
                left_luma + static_cast<std::size_t>(y) * luma_stride;
            for (int x = roi_left; x < roi_right; ++x) {
              if (luma_row[x] >= threshold &&
                  static_cast<float>(fixed_row[x]) * (1.0F / 16.0F) <
                      accepted_max_px) {
                fixed_row[x] = specular_sentinel;
              }
            }
          }
        },
        post_stripes);
  }

  const std::int16_t* active_source = disparity_fixed;
  std::size_t active_stride = fixed_stride;
  if (config.median_filter_size != 0) {
    filter_disparity_median_impl(
        disparity_fixed, fixed_stride, median_scratch, median_stride,
        metadata.grid.width, metadata.grid.height, metadata.valid_roi,
        config.median_filter_size, metadata.accepted_min_disparity_px,
        metadata.accepted_max_disparity_px, config.opencv_threads);
    active_source = median_scratch;
    active_stride = median_stride;
  }

  using namespace ipc_v2;
  const bool write_disp =
      (request.products & product_bit(ProductKind::kDisparity)) != 0U &&
      request.disparity.data != nullptr;
  const bool write_conf =
      (request.products & product_bit(ProductKind::kConfidence)) != 0U &&
      request.confidence.data != nullptr;
  const bool write_depth =
      with_depth &&
      (request.products & product_bit(ProductKind::kDepth)) != 0U &&
      request.depth_m.data != nullptr;
  const bool write_val =
      (request.products & product_bit(ProductKind::kValidity)) != 0U &&
      request.validity.data != nullptr;
  const bool want_depth_stats = with_depth && request.depth_stats != nullptr;

  row_stats.assign(static_cast<std::size_t>(height), RowStats{});
  const float invalid_value = std::numeric_limits<float>::quiet_NaN();
  const std::uint8_t outside_roi = code(ValidityCode::kOutsideRoi);
  const auto* const lut_entries = lut.entries.data();

  cv::parallel_for_(cv::Range(0, height), [&](const cv::Range& rows) {
    for (int y = rows.start; y < rows.end; ++y) {
      auto* const disp_out =
          write_disp ? request.disparity.data +
                           static_cast<std::size_t>(y) *
                               request.disparity.stride_elements
                     : nullptr;
      auto* const conf_out =
          write_conf ? request.confidence.data +
                           static_cast<std::size_t>(y) *
                               request.confidence.stride_elements
                     : nullptr;
      auto* const depth_out =
          write_depth ? request.depth_m.data +
                            static_cast<std::size_t>(y) *
                                request.depth_m.stride_elements
                      : nullptr;
      auto* const val_out =
          write_val ? request.validity.data +
                          static_cast<std::size_t>(y) *
                              request.validity.stride_elements
                    : nullptr;

      if (y < roi_top || y >= roi_bottom) {
        if (write_disp) std::fill_n(disp_out, width, invalid_value);
        if (write_conf) std::fill_n(conf_out, width, std::uint8_t{0U});
        if (write_depth) std::fill_n(depth_out, width, invalid_value);
        if (write_val) std::fill_n(val_out, width, outside_roi);
        continue;
      }

      if (roi_left > 0) {
        if (write_disp) std::fill_n(disp_out, roi_left, invalid_value);
        if (write_conf) std::fill_n(conf_out, roi_left, std::uint8_t{0U});
        if (write_depth) std::fill_n(depth_out, roi_left, invalid_value);
        if (write_val) std::fill_n(val_out, roi_left, outside_roi);
      }

      const auto* const src_row =
          active_source + static_cast<std::size_t>(y) * active_stride;
      RowStats local{};
      for (int x = roi_left; x < roi_right; ++x) {
        const auto& e = lut_entries[lut.index_of(src_row[x])];
        local.disp_valid += e.is_disp_valid;
        if (want_depth_stats) {
          ++local.bins[e.stat_bin];
        }
        if (write_disp) disp_out[x] = e.disp_px;
        if (write_conf) conf_out[x] = e.confidence;
        if (write_depth) depth_out[x] = e.depth_m;
        if (write_val) {
          val_out[x] = with_depth ? e.depth_validity : e.disp_validity;
        }
      }

      const int suffix = width - roi_right;
      if (suffix > 0) {
        if (write_disp) std::fill_n(disp_out + roi_right, suffix, invalid_value);
        if (write_conf) {
          std::fill_n(conf_out + roi_right, suffix, std::uint8_t{0U});
        }
        if (write_depth) {
          std::fill_n(depth_out + roi_right, suffix, invalid_value);
        }
        if (write_val) std::fill_n(val_out + roi_right, suffix, outside_roi);
      }
      row_stats[static_cast<std::size_t>(y)] = local;
    }
  }, post_stripes);

  std::size_t total_disp_valid = 0U;
  std::array<std::uint64_t, 4> total_bins{};
  for (int y = roi_top; y < roi_bottom; ++y) {
    const auto& r = row_stats[static_cast<std::size_t>(y)];
    total_disp_valid += r.disp_valid;
    for (std::size_t b = 0U; b < 4U; ++b) {
      total_bins[b] += r.bins[b];
    }
  }
  out_valid_disp_pixels = total_disp_valid;

  if (want_depth_stats) {
    const auto total_pixels =
        static_cast<std::uint64_t>(metadata.grid.width) * metadata.grid.height;
    const auto roi_pixels =
        static_cast<std::uint64_t>(metadata.valid_roi.width) *
        metadata.valid_roi.height;
    DepthConversionStats stats{};
    stats.pixel_count = total_pixels;
    stats.valid_count = total_bins[DisparityDepthLut::kStatValidDepth];
    stats.invalid_input_count =
        (total_pixels - roi_pixels) +
        total_bins[DisparityDepthLut::kStatInvalidInput];
    stats.nonfinite_count = 0U;
    stats.reprojection_failure_count =
        total_bins[DisparityDepthLut::kStatReprojectionFailure];
    stats.outside_depth_range_count =
        total_bins[DisparityDepthLut::kStatOutsideDepthRange];
    *request.depth_stats = stats;
  }
  return true;
}

class CpuSgbmBackend final : public NativeDisparityBackend {
 public:
  explicit CpuSgbmBackend(const CpuSgbmConfig& config, const bool metadata_only = false)
      : base_config_(config), config_(config), metadata_only_(metadata_only) {
    validate_config(config_);
    input_grid_ = make_reference_grid(config_.input_width, config_.input_height);
    native_grid_ = make_resampled_grid(input_grid_, config_.working_width,
                                       config_.working_height);
    rebuild_matcher();
    update_effective_revision();

    const cv::Size working_size(static_cast<int>(config_.working_width),
                                static_cast<int>(config_.working_height));
    if (!metadata_only_) {
      disparity_fixed_.create(working_size, CV_16SC1);
      row_stats_.resize(config_.working_height);
    }
    refresh_configuration();
  }

  void refresh_configuration() override {
    if (base_config_.control_file.empty()) return;
    if (base_config_.control_poll_interval_ms > 0U && last_poll_time_) {
      const auto now = Clock::now();
      if (now - *last_poll_time_ <
          std::chrono::milliseconds(base_config_.control_poll_interval_ms)) {
        return;
      }
      last_poll_time_ = now;
    } else if (base_config_.control_poll_interval_ms > 0U) {
      last_poll_time_ = Clock::now();
    }
    std::error_code error;
    const auto modified = std::filesystem::last_write_time(
        base_config_.control_file, error);
    if (error) {
      control_time_.reset();
      if (error == std::errc::no_such_file_or_directory) {
        configuration_state_.rejection_error.clear();
      } else {
        configuration_state_.rejection_error =
            "stereo control file unavailable";
      }
      return;
    }
    if (control_time_ && modified == *control_time_) return;
    control_time_ = modified;
    try {
      // Parse and hash the same bounded bytes. Atomic file replacements cannot
      // mix a requested revision with a configuration read from another inode.
      std::ifstream input(base_config_.control_file, std::ios::binary);
      std::array<char, 4097> bytes{};
      input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      const auto count = input.gcount();
      if (!input.eof() || count <= 0 || count > 4096) {
        throw std::invalid_argument("stereo control file exceeds 4096 bytes or is unreadable");
      }
      const std::string document(bytes.data(), static_cast<std::size_t>(count));
      configuration_state_.requested_revision = revision::sha256_hex(document);
      auto updated = load_control_file(document, base_config_);
      if (!same_effective_configuration(updated, config_)) {
        if (configuration_state_.generation ==
            std::numeric_limits<std::uint64_t>::max()) {
          throw std::overflow_error("stereo configuration generation exhausted");
        }
        const auto previous = config_;
        const auto previous_metadata = metadata_;
        config_ = std::move(updated);
        try {
          rebuild_matcher();
        } catch (...) {
          config_ = previous;
          metadata_ = previous_metadata;
          try {
            rebuild_matcher();
          } catch (...) {
            const auto execution = opencv_execution::configuration_guard();
            if (!metadata_only_) cv::setNumThreads(previous.opencv_threads);
          }
          throw;
        }
        ++configuration_state_.generation;
      } else {
        config_ = std::move(updated);
      }
      configuration_state_.applied_revision = configuration_state_.requested_revision;
      update_effective_revision();
      configuration_state_.rejection_error.clear();
    } catch (const std::exception& failure) {
      configuration_state_.rejection_error = failure.what();
      std::cerr << "depthd: stereo control update ignored: "
                << failure.what() << '\n';
    }
  }

  [[nodiscard]] StereoConfigurationState configuration_state() const override {
    return configuration_state_;
  }

 private:
  void update_effective_revision() {
    const CpuSgbmConfig effective =
        config_.algorithm == CpuSgbmConfig::Algorithm::kCensusSgm
            ? normalize_effective_config(config_)
            : config_;
    std::ostringstream value;
    value.imbue(std::locale::classic());
    value << std::setprecision(std::numeric_limits<float>::max_digits10)
          << static_cast<int>(effective.algorithm) << ':' << effective.input_width << ':'
          << effective.input_height << ':' << effective.working_width << ':' << effective.working_height << ':'
          << effective.working_min_disparity << ':' << effective.accepted_min_disparity_px << ':'
          << effective.accepted_max_disparity_px << ':' << effective.working_disparities << ':'
          << effective.block_size << ':' << effective.sgbm_mode << ':' << effective.uniqueness_ratio << ':'
          << effective.speckle_window_size << ':' << effective.speckle_range << ':'
          << effective.disparity_12_max_diff << ':' << effective.pre_filter_cap << ':'
          << effective.bm_pre_filter_size << ':' << effective.bm_texture_threshold << ':'
          << effective.specular_threshold << ':' << effective.median_filter_size << ':' << effective.opencv_threads;
    if (effective.algorithm == CpuSgbmConfig::Algorithm::kCensusSgm) {
      value << ':' << effective.census_epsilon << ':' << effective.census_p1
            << ':' << effective.census_p2;
    }
    configuration_state_.effective_revision = revision::sha256_hex(value.str());
  }

 public:
  [[nodiscard]] std::string_view name() const noexcept override {
    switch (config_.algorithm) {
      case CpuSgbmConfig::Algorithm::kBm:
        return "opencv_bm_cpu";
      case CpuSgbmConfig::Algorithm::kCensusSgm:
        return "census_sgm_cpu";
      case CpuSgbmConfig::Algorithm::kSgbm:
        break;
    }
    return "opencv_sgbm_cpu";
  }

  [[nodiscard]] DisparityMetadata metadata() const noexcept override {
    return metadata_;
  }

 private:
  void rebuild_matcher() {
    const auto execution = opencv_execution::configuration_guard();
    const int effective_block_size =
        config_.algorithm == CpuSgbmConfig::Algorithm::kCensusSgm
            ? 9
            : config_.block_size;
    DisparityMetadata next_metadata{};
    next_metadata.grid = native_grid_;
    const cv::Rect matcher_roi = cv::getValidDisparityROI(
        cv::Rect(0, 0, static_cast<int>(config_.working_width),
                 static_cast<int>(config_.working_height)),
        cv::Rect(0, 0, static_cast<int>(config_.working_width),
                 static_cast<int>(config_.working_height)),
        config_.working_min_disparity, config_.working_disparities,
        effective_block_size);
    if (matcher_roi.width <= 0 || matcher_roi.height <= 0) {
      throw std::invalid_argument("SGBM search has no valid matcher ROI");
    }
    next_metadata.valid_roi = {
        static_cast<std::uint32_t>(matcher_roi.x),
        static_cast<std::uint32_t>(matcher_roi.y),
        static_cast<std::uint32_t>(matcher_roi.width),
        static_cast<std::uint32_t>(matcher_roi.height)};
    next_metadata.accepted_min_disparity_px =
        config_.accepted_min_disparity_px;
    next_metadata.accepted_max_disparity_px =
        config_.accepted_max_disparity_px;
    next_metadata.algorithmic_quantization_px = 1.0F / 16.0F;
    switch (config_.algorithm) {
      case CpuSgbmConfig::Algorithm::kBm:
        next_metadata.confidence_model = ConfidenceModel::kBinaryBmSupportV1;
        break;
      case CpuSgbmConfig::Algorithm::kCensusSgm:
        next_metadata.confidence_model =
            ConfidenceModel::kBinaryCensusSgmSupportV1;
        break;
      case CpuSgbmConfig::Algorithm::kSgbm:
        next_metadata.confidence_model = ConfidenceModel::kBinarySgbmSupportV1;
        break;
    }
    next_metadata.derivation = DisparityDerivation::kNativeMatcherGrid;
    validate(next_metadata);
    metadata_ = next_metadata;
    if (!metadata_only_) cv::setNumThreads(config_.opencv_threads);
    if (metadata_only_) {
      matcher_.release();
      census_matcher_.reset();
      return;
    }

    if (config_.algorithm == CpuSgbmConfig::Algorithm::kCensusSgm) {
      matcher_.release();
      if (!census_matcher_) {
        census_matcher_ = std::make_unique<CensusSgmMatcher>();
      }
      census_matcher_->configure(make_census_parameters(config_));
    } else if (config_.algorithm == CpuSgbmConfig::Algorithm::kBm) {
      census_matcher_.reset();
      auto bm = cv::StereoBM::create(config_.working_disparities,
                                      config_.block_size);
      bm->setMinDisparity(config_.working_min_disparity);
      bm->setPreFilterSize(config_.bm_pre_filter_size);
      bm->setPreFilterCap(config_.pre_filter_cap);
      bm->setTextureThreshold(config_.bm_texture_threshold);
      bm->setUniquenessRatio(config_.uniqueness_ratio);
      bm->setSpeckleWindowSize(config_.speckle_window_size);
      bm->setSpeckleRange(config_.speckle_range);
      bm->setDisp12MaxDiff(config_.disparity_12_max_diff);
      matcher_ = bm;
    } else {
      census_matcher_.reset();
      const int window_area = config_.block_size * config_.block_size;
      const auto mode =
          config_.sgbm_mode == "standard"
              ? cv::StereoSGBM::MODE_SGBM
              : config_.sgbm_mode == "hh4"
                    ? cv::StereoSGBM::MODE_HH4
                    : config_.sgbm_mode == "hh"
                          ? cv::StereoSGBM::MODE_HH
                          : cv::StereoSGBM::MODE_SGBM_3WAY;
      matcher_ = cv::StereoSGBM::create(
          config_.working_min_disparity, config_.working_disparities,
          config_.block_size, 8 * window_area, 32 * window_area,
          config_.disparity_12_max_diff, config_.pre_filter_cap,
          config_.uniqueness_ratio, config_.speckle_window_size,
          config_.speckle_range, mode);
    }
  }

 public:

  void process_native(const ImageView& left, const ImageView& right,
                      const MutableDisparityProductsView& output,
                      StereoBackendStats& stats) override {
    if (metadata_only_) throw std::logic_error("image-only backend cannot run stereo matching");
    const auto execution = opencv_execution::compute_guard();
    validate_input_views(left, right);
    validate(output);
    if (!same_grid(output.disparity.grid, native_grid_)) {
      throw std::invalid_argument(
          "native disparity products must use the matcher grid");
    }

    const auto stages = compute_match(left, right);
    if (config_.median_filter_size != 0) {
      disparity_filtered_.create(disparity_fixed_.size(), CV_16SC1);
    }
    FusedStereoDepthRequest request{};
    request.products =
        ipc_v2::product_bit(ipc_v2::ProductKind::kDisparity) |
        ipc_v2::product_bit(ipc_v2::ProductKind::kConfidence) |
        ipc_v2::product_bit(ipc_v2::ProductKind::kValidity);
    request.disparity = output.disparity;
    request.confidence = output.confidence;
    request.validity = output.validity;
    std::size_t valid_pixels{};
    (void)execute_fused_postprocess(
        disparity_fixed_.ptr<std::int16_t>(), disparity_fixed_.step1(),
        config_.median_filter_size != 0
            ? disparity_filtered_.ptr<std::int16_t>()
            : nullptr,
        config_.median_filter_size != 0 ? disparity_filtered_.step1() : 0U,
        left_match_input_.ptr<std::uint8_t>(), left_match_input_.step1(),
        config_, metadata_, request, lut_, row_stats_, valid_pixels);
    finish_native_stats(stages, Clock::now(), valid_pixels, stats);
  }

  [[nodiscard]] bool supports_fused_depth() const noexcept override {
    return !metadata_only_;
  }

  [[nodiscard]] bool process_fused(
      const ImageView& left, const ImageView& right,
      const FusedStereoDepthRequest& request,
      StereoBackendStats& stats) override {
    if (metadata_only_) {
      throw std::logic_error("image-only backend cannot run stereo matching");
    }
    if (request.calibration != nullptr &&
        !canonical_horizontal_q(*request.calibration)) {
      return false;
    }
    const auto execution = opencv_execution::compute_guard();
    validate_input_views(left, right);
    if (request.disparity.data != nullptr) {
      validate(request.disparity);
      if (!same_grid(request.disparity.grid, native_grid_)) {
        throw std::invalid_argument(
            "native disparity products must use the matcher grid");
      }
    }
    if (request.confidence.data != nullptr) {
      validate(request.confidence);
      if (!same_grid(request.confidence.grid, native_grid_)) {
        throw std::invalid_argument(
            "native confidence products must use the matcher grid");
      }
    }
    if (request.depth_m.data != nullptr) {
      validate(request.depth_m);
      if (!same_grid(request.depth_m.grid, native_grid_)) {
        throw std::invalid_argument(
            "native depth products must use the matcher grid");
      }
    }
    if (request.validity.data != nullptr) {
      validate(request.validity);
      if (!same_grid(request.validity.grid, native_grid_)) {
        throw std::invalid_argument(
            "native validity products must use the matcher grid");
      }
    }

    const auto stages = compute_match(left, right);
    if (config_.median_filter_size != 0) {
      disparity_filtered_.create(disparity_fixed_.size(), CV_16SC1);
    }
    std::size_t valid_pixels{};
    if (!execute_fused_postprocess(
            disparity_fixed_.ptr<std::int16_t>(), disparity_fixed_.step1(),
            config_.median_filter_size != 0
                ? disparity_filtered_.ptr<std::int16_t>()
                : nullptr,
            config_.median_filter_size != 0 ? disparity_filtered_.step1() : 0U,
            left_match_input_.ptr<std::uint8_t>(), left_match_input_.step1(),
            config_, metadata_, request, lut_, row_stats_, valid_pixels)) {
      return false;
    }
    finish_native_stats(stages, Clock::now(), valid_pixels, stats);
    return true;
  }

 private:
  [[nodiscard]] StageTimes compute_match(const ImageView& left,
                                         const ImageView& right) {
    StageTimes stages;
    stages.started = Clock::now();
    const cv::Size size(static_cast<int>(native_grid_.width), static_cast<int>(native_grid_.height));
    left_match_input_ = prepare_working(left, left_gray_, left_working_, size);
    const auto right_input = prepare_working(right, right_gray_, right_working_, size);
    stages.preprocessed = Clock::now();

    if (config_.algorithm == CpuSgbmConfig::Algorithm::kCensusSgm) {
      disparity_fixed_.create(size, CV_16SC1);
      census_matcher_->compute(left_match_input_, right_input,
                               disparity_fixed_);
    } else {
      matcher_->compute(left_match_input_, right_input, disparity_fixed_);
    }
    stages.matched = Clock::now();
    return stages;
  }

  void finish_native_stats(const StageTimes& stages,
                           const Clock::time_point finished,
                           const std::size_t valid_pixels,
                           StereoBackendStats& stats) const {
    stats.preprocess_ms = elapsed_ms(stages.started, stages.preprocessed);
    stats.match_ms = elapsed_ms(stages.preprocessed, stages.matched);
    stats.postprocess_ms = elapsed_ms(stages.matched, finished);
    stats.total_ms = elapsed_ms(stages.started, finished);
    stats.valid_fraction = static_cast<float>(valid_pixels) /
                           static_cast<float>(native_grid_.width *
                                              native_grid_.height);
    stats.searchable_valid_fraction =
        static_cast<float>(valid_pixels) /
        static_cast<float>(metadata_.valid_roi.width *
                           metadata_.valid_roi.height);
  }

  void validate_input_views(const ImageView& left,
                            const ImageView& right) const {
    const auto validate_input = [&](const ImageView& view,
                                    const std::string& side) {
      if (view.data == nullptr || view.width != config_.input_width ||
          view.height != config_.input_height) {
        throw std::invalid_argument(side + " image geometry is invalid");
      }
      const std::size_t channels =
          view.encoding == ImageEncoding::kGray8 ? 1U : 3U;
      if (view.stride_bytes < static_cast<std::size_t>(view.width) * channels) {
        throw std::invalid_argument(side + " image stride is invalid");
      }
    };
    validate_input(left, "left");
    validate_input(right, "right");
  }

  static cv::Mat prepare_working(const ImageView& view, cv::Mat& gray_scratch,
                                 cv::Mat& working, const cv::Size size) {
    const cv::Mat source(static_cast<int>(view.height),
                         static_cast<int>(view.width), cv_type(view.encoding),
                         const_cast<std::uint8_t*>(view.data), view.stride_bytes);
    cv::Mat gray;
    switch (view.encoding) {
      case ImageEncoding::kGray8:
        gray = source;
        break;
      case ImageEncoding::kBgr8:
        cv::cvtColor(source, gray_scratch, cv::COLOR_BGR2GRAY);
        gray = gray_scratch;
        break;
      case ImageEncoding::kRgb8:
        cv::cvtColor(source, gray_scratch, cv::COLOR_RGB2GRAY);
        gray = gray_scratch;
        break;
    }
    // Return a temporary view without retargeting the owned resize scratch.
    // Alternating gray/colour and native/legacy calls keeps ownership stable.
    if (gray.size() == size) return gray;
    cv::resize(gray, working, size, 0.0, 0.0, cv::INTER_AREA);
    return working;
  }

  CpuSgbmConfig base_config_;
  CpuSgbmConfig config_;
  bool metadata_only_{};
  StereoConfigurationState configuration_state_;
  std::optional<std::filesystem::file_time_type> control_time_;
  std::optional<Clock::time_point> last_poll_time_;
  PixelGrid input_grid_{};
  PixelGrid native_grid_{};
  DisparityMetadata metadata_{};
  cv::Ptr<cv::StereoMatcher> matcher_;
  std::unique_ptr<CensusSgmMatcher> census_matcher_;
  cv::Mat left_gray_;
  cv::Mat right_gray_;
  cv::Mat left_working_;
  cv::Mat right_working_;
  cv::Mat left_match_input_;
  cv::Mat disparity_fixed_;
  cv::Mat disparity_filtered_;
  DisparityDepthLut lut_;
  std::vector<RowStats> row_stats_;
};

}  // namespace

void compute_census_sgm_disparity(
    const std::uint8_t* const left, const std::size_t left_stride_bytes,
    const std::uint8_t* const right, const std::size_t right_stride_bytes,
    std::int16_t* const disparity_fixed,
    const std::size_t disparity_stride_elements, const CpuSgbmConfig& config,
    const bool force_scalar_reference) {
  CpuSgbmConfig census_cfg = config;
  census_cfg.algorithm = CpuSgbmConfig::Algorithm::kCensusSgm;
  validate_config(census_cfg);
  if (left == nullptr || right == nullptr || disparity_fixed == nullptr ||
      left_stride_bytes < census_cfg.working_width ||
      right_stride_bytes < census_cfg.working_width ||
      disparity_stride_elements < census_cfg.working_width) {
    throw std::invalid_argument("invalid census_sgm buffer pointers or strides");
  }
  const int w = static_cast<int>(census_cfg.working_width);
  const int h = static_cast<int>(census_cfg.working_height);
  const cv::Mat left_mat(h, w, CV_8UC1, const_cast<std::uint8_t*>(left),
                         left_stride_bytes);
  const cv::Mat right_mat(h, w, CV_8UC1, const_cast<std::uint8_t*>(right),
                          right_stride_bytes);
  cv::Mat out_mat;
  CensusSgmMatcher matcher;
  matcher.configure(make_census_parameters(census_cfg, force_scalar_reference));
  matcher.compute(left_mat, right_mat, out_mat);
  for (int y = 0; y < h; ++y) {
    std::memcpy(
        disparity_fixed + static_cast<std::size_t>(y) * disparity_stride_elements,
        out_mat.ptr<std::int16_t>(y),
        static_cast<std::size_t>(w) * sizeof(std::int16_t));
  }
}

void filter_disparity_median_invalid_ignoring(
    const std::int16_t* const source, const std::size_t source_stride_elements,
    std::int16_t* const destination,
    const std::size_t destination_stride_elements, const std::uint32_t width,
    const std::uint32_t height, const RegionU32 valid_roi,
    const int kernel_size, const float accepted_min_disparity_px,
    const float accepted_max_disparity_px) {
  filter_disparity_median_impl(
      source, source_stride_elements, destination, destination_stride_elements,
      width, height, valid_roi, kernel_size, accepted_min_disparity_px,
      accepted_max_disparity_px);
}

bool classify_and_convert_fixed_disparity(
    std::int16_t* const disparity_fixed,
    const std::size_t fixed_stride_elements,
    const std::uint8_t* const left_luma, const std::size_t luma_stride_bytes,
    const CpuSgbmConfig& config, const DisparityMetadata& metadata,
    const FusedStereoDepthRequest& request,
    std::size_t& out_valid_disp_pixels) {
  validate_config(config);
  validate(metadata);
  std::vector<std::int16_t> median_scratch;
  if (config.median_filter_size != 0) {
    median_scratch.resize(static_cast<std::size_t>(metadata.grid.width) *
                          metadata.grid.height);
  }
  DisparityDepthLut lut;
  std::vector<RowStats> row_stats;
  return execute_fused_postprocess(
      disparity_fixed, fixed_stride_elements,
      config.median_filter_size != 0 ? median_scratch.data() : nullptr,
      config.median_filter_size != 0 ? metadata.grid.width : 0U, left_luma,
      luma_stride_bytes, config, metadata, request, lut, row_stats,
      out_valid_disp_pixels);
}

std::unique_ptr<NativeDisparityBackend> make_cpu_sgbm_native_backend(
    const CpuSgbmConfig& config) {
  return std::make_unique<CpuSgbmBackend>(config);
}

std::unique_ptr<NativeDisparityBackend> make_cpu_sgbm_metadata_backend(
    const CpuSgbmConfig& config) {
  return std::make_unique<CpuSgbmBackend>(config, true);
}

}  // namespace depthd
