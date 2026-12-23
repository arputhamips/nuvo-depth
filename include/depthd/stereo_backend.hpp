#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "depthd/products.hpp"

namespace depthd {

enum class ImageEncoding : std::uint8_t {
  kGray8,
  kBgr8,
  kRgb8,
};

enum class ImageMemory : std::uint8_t {
  kCpu,
  kDmaMapping,
};

struct ImageView {
  const std::uint8_t* data{};
  std::uint32_t width{};
  std::uint32_t height{};
  std::size_t stride_bytes{};
  ImageEncoding encoding{ImageEncoding::kGray8};
  ImageMemory memory{ImageMemory::kCpu};
};

struct StereoBackendStats {
  double preprocess_ms{};
  double match_ms{};
  double postprocess_ms{};
  double total_ms{};
  float valid_fraction{};
  float searchable_valid_fraction{};
};

struct StereoConfigurationState {
  // Generation counts effective matcher changes, independently of formatting.
  std::uint64_t generation{1U};
  std::string requested_revision;
  std::string applied_revision;
  std::string rejection_error;
  // Canonical effective settings, shared across backends with different reload
  // histories. Formatting-only control writes keep this value unchanged.
  std::string effective_revision;
};

struct FusedStereoDepthRequest {
  ipc_v2::ProductMask products{ipc_v2::kMatcherProducts};
  const RectifiedCalibrationView* calibration{};
  DepthConversionOptions depth_options{};
  MutableFloatPlaneView disparity{};
  MutableBytePlaneView confidence{};
  MutableFloatPlaneView depth_m{};
  MutableBytePlaneView validity{};
  DepthConversionStats* depth_stats{};
};

class NativeDisparityBackend {
 public:
  virtual ~NativeDisparityBackend() = default;

  // Called once at the start of each processing cycle, before metadata() is
  // used to allocate outputs. Backends may atomically apply runtime controls.
  virtual void refresh_configuration() {}
  [[nodiscard]] virtual StereoConfigurationState configuration_state() const {
    return {};
  }
  [[nodiscard]] virtual std::string_view name() const noexcept = 0;
  [[nodiscard]] virtual DisparityMetadata metadata() const noexcept = 0;
  virtual void process_native(const ImageView& left, const ImageView& right,
                              const MutableDisparityProductsView& output,
                              StereoBackendStats& stats) = 0;
  [[nodiscard]] virtual bool supports_fused_depth() const noexcept {
    return false;
  }
  [[nodiscard]] virtual bool process_fused(
      const ImageView& left, const ImageView& right,
      const FusedStereoDepthRequest& request, StereoBackendStats& stats) {
    static_cast<void>(left);
    static_cast<void>(right);
    static_cast<void>(request);
    static_cast<void>(stats);
    return false;
  }
};

struct CpuSgbmConfig {
  enum class Algorithm { kSgbm, kBm, kCensusSgm };
  Algorithm algorithm{Algorithm::kSgbm};
  std::string control_file{};
  std::uint32_t input_width{728};
  std::uint32_t input_height{544};
  std::uint32_t working_width{364};
  std::uint32_t working_height{272};
  // Matcher-search units are pixels on the working grid. Accepted disparity
  // limits use the same grid explicitly; callers converting a full-resolution
  // configuration must scale all three values together.
  std::int32_t working_min_disparity{0};
  float accepted_min_disparity_px{0.0F};
  float accepted_max_disparity_px{64.0F};
  std::int32_t working_disparities{64};
  std::int32_t block_size{5};
  // OpenCV path aggregation: 3way (fastest), standard (5 directions),
  // hh4 (4 full paths), or hh (8 directions, highest memory/cost).
  std::string sgbm_mode{"3way"};
  std::int32_t uniqueness_ratio{1};
  std::int32_t speckle_window_size{30};
  std::int32_t speckle_range{2};
  // OpenCV 3-way normalizes values <= 0 to 1; they do not disable its check.
  std::int32_t disparity_12_max_diff{1};
  std::int32_t pre_filter_cap{31};
  std::int32_t bm_pre_filter_size{9};
  std::int32_t bm_texture_threshold{10};
  // 256 disables bright-pixel rejection; 1..255 rejects pixels at/above it.
  std::int32_t specular_threshold{256};
  // Additional Nuvo smoothing. 0 leaves OpenCV's internal median unchanged.
  // 3 and 5 preserve the matcher's invalid mask and ignore invalid neighbors.
  std::int32_t median_filter_size{0};
  std::int32_t opencv_threads{1};
  // Optional C++ tuning controls for Algorithm::kCensusSgm. census_p1/p2 == 0
  // select the Stage A tuned default smoothness penalties (14/140).
  std::int32_t census_epsilon{1};
  std::int32_t census_p1{0};
  std::int32_t census_p2{0};
  // Minimum steady_clock interval between control_file filesystem stat() polls.
  // 0 polls on every refresh_configuration() call (used by synchronous tests).
  std::uint32_t control_poll_interval_ms{0U};
  bool operator==(const CpuSgbmConfig&) const = default;
};

// Computes Q12.4 fixed-point disparities using the 8-bit CS-Census SGM matcher.
// Setting force_scalar_reference=true bypasses AArch64 NEON intrinsics for
// bit-exact parity testing against the vectorized path.
void compute_census_sgm_disparity(
    const std::uint8_t* left, std::size_t left_stride_bytes,
    const std::uint8_t* right, std::size_t right_stride_bytes,
    std::int16_t* disparity_fixed, std::size_t disparity_stride_elements,
    const CpuSgbmConfig& config, bool force_scalar_reference = false);

// ROI-cropped invalid-ignoring 3x3 or 5x5 median filter on 1/16-px fixed-point
// disparities. Invalid center pixels pass through unchanged; valid center
// pixels compute the median strictly over valid neighbors inside valid_roi.
void filter_disparity_median_invalid_ignoring(
    const std::int16_t* source, std::size_t source_stride_elements,
    std::int16_t* destination, std::size_t destination_stride_elements,
    std::uint32_t width, std::uint32_t height, RegionU32 valid_roi,
    int kernel_size, float accepted_min_disparity_px,
    float accepted_max_disparity_px);

// Reference-identical fused post-SGBM classifier and L1-cache disparity/depth
// lookup table converter over 1/16-px int16_t matcher outputs. Returns false if
// request.calibration has a non-canonical Q matrix requiring per-(x,y) math.
[[nodiscard]] bool classify_and_convert_fixed_disparity(
    std::int16_t* disparity_fixed, std::size_t fixed_stride_elements,
    const std::uint8_t* left_luma, std::size_t luma_stride_bytes,
    const CpuSgbmConfig& config, const DisparityMetadata& metadata,
    const FusedStereoDepthRequest& request, std::size_t& out_valid_disp_pixels);

[[nodiscard]] std::unique_ptr<NativeDisparityBackend>
make_cpu_sgbm_native_backend(const CpuSgbmConfig& config);
// Configuration/metadata reader for an image worker. Allocates no matcher and
// rejects matching calls; metadata and revisions match the full backend.
[[nodiscard]] std::unique_ptr<NativeDisparityBackend>
make_cpu_sgbm_metadata_backend(const CpuSgbmConfig& config);

}  // namespace depthd
