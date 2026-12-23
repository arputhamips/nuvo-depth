#include "depthd/opencv_rectification_backend.hpp"
#include "depthd/opencv_execution.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

namespace depthd {
namespace {

using Clock = std::chrono::steady_clock;

std::size_t channel_count(ImageEncoding encoding) {
  switch (encoding) {
    case ImageEncoding::kGray8:
      return 1;
    case ImageEncoding::kBgr8:
    case ImageEncoding::kRgb8:
      return 3;
  }
  throw std::invalid_argument("unsupported rectification image encoding");
}

int cv_type(ImageEncoding encoding) {
  return encoding == ImageEncoding::kGray8 ? CV_8UC1 : CV_8UC3;
}

double milliseconds(Clock::time_point started) {
  return std::chrono::duration<double, std::milli>(Clock::now() - started)
      .count();
}

void validate_config(const RectificationBackendConfig& config,
                     const StereoRectificationMaps& maps) {
  if (config.input_width == 0 || config.input_height == 0 ||
      config.output_width == 0 || config.output_height == 0) {
    throw std::invalid_argument("rectification dimensions must be nonzero");
  }
  if (config.interpolation != RectificationInterpolation::kLinear) {
    throw std::invalid_argument("unsupported rectification interpolation");
  }
  if (!is_valid(maps) || maps.left.width != config.output_width ||
      maps.left.height != config.output_height) {
    throw std::invalid_argument(
        "rectification maps do not match configured output geometry");
  }
}

void validate_views(const RectificationBackendConfig& config,
                    const ImageView& input,
                    const MutableImageView& output) {
  if (input.data == nullptr || output.data == nullptr) {
    throw std::invalid_argument("rectification image data cannot be null");
  }
  if (input.width != config.input_width ||
      input.height != config.input_height ||
      output.width != config.output_width ||
      output.height != config.output_height) {
    throw std::invalid_argument("rectification image geometry mismatch");
  }
  if (input.encoding != output.encoding) {
    throw std::invalid_argument("rectification cannot change image encoding");
  }
  const auto channels = channel_count(input.encoding);
  const auto address_range = [channels](const void* data, const std::size_t width,
                                       const std::size_t height, const std::size_t stride) {
    const auto maximum_size = std::numeric_limits<std::size_t>::max();
    if (width > maximum_size / channels) {
      throw std::invalid_argument("rectification row size overflows");
    }
    const auto row_bytes = width * channels;
    if (stride < row_bytes) {
      throw std::invalid_argument("rectification image stride is too small");
    }
    if (height - 1U > (maximum_size - row_bytes) / stride) {
      throw std::invalid_argument("rectification image span overflows");
    }
    const auto extent = (height - 1U) * stride + row_bytes;
    const auto begin = reinterpret_cast<std::uintptr_t>(data);
    if (extent > std::numeric_limits<std::uintptr_t>::max() - begin) {
      throw std::invalid_argument("rectification address span overflows");
    }
    return std::pair{begin, begin + extent};
  };
  const auto source = address_range(input.data, input.width, input.height, input.stride_bytes);
  const auto destination = address_range(output.data, output.width, output.height, output.stride_bytes);
  if (source.first < destination.second && destination.first < source.second) {
    throw std::invalid_argument("rectification input and output must not overlap");
  }
}

struct FixedPointMap {
  cv::Mat coordinates;
  cv::Mat interpolation;
};

FixedPointMap make_fixed_point_map(const RectificationMap& map) {
  cv::Mat source_x(static_cast<int>(map.height), static_cast<int>(map.width),
                   CV_32FC1, const_cast<float*>(map.source_x.data()));
  cv::Mat source_y(static_cast<int>(map.height), static_cast<int>(map.width),
                   CV_32FC1, const_cast<float*>(map.source_y.data()));
  FixedPointMap fixed;
  cv::convertMaps(source_x, source_y, fixed.coordinates, fixed.interpolation,
                  CV_16SC2);
  return fixed;
}

FixedPointMap make_chroma_fixed_point_map(const RectificationMap& map,
                                          const std::uint32_t input_width,
                                          const std::uint32_t input_height) {
  if (map.width < 2U || map.height < 2U || map.width % 2U != 0U ||
      map.height % 2U != 0U || input_width < 2U || input_height < 2U ||
      input_width % 2U != 0U || input_height % 2U != 0U) {
    return {};
  }
  const std::uint32_t cw_out = map.width / 2U;
  const std::uint32_t ch_out = map.height / 2U;
  const float max_sx = static_cast<float>(input_width - 1U);
  const float max_sy = static_cast<float>(input_height - 1U);
  const float max_cx = static_cast<float>(input_width / 2U - 1U);
  const float max_cy = static_cast<float>(input_height / 2U - 1U);

  cv::Mat chroma_x(static_cast<int>(ch_out), static_cast<int>(cw_out), CV_32FC1);
  cv::Mat chroma_y(static_cast<int>(ch_out), static_cast<int>(cw_out), CV_32FC1);
  for (std::uint32_t cy = 0U; cy < ch_out; ++cy) {
    auto* const row_x = chroma_x.ptr<float>(static_cast<int>(cy));
    auto* const row_y = chroma_y.ptr<float>(static_cast<int>(cy));
    const std::size_t y0 = static_cast<std::size_t>(cy * 2U) * map.width;
    const std::size_t y1 = y0 + map.width;
    for (std::uint32_t cx = 0U; cx < cw_out; ++cx) {
      const std::size_t x0 = static_cast<std::size_t>(cx) * 2U;
      const float sx00 = map.source_x[y0 + x0];
      const float sx01 = map.source_x[y0 + x0 + 1U];
      const float sx10 = map.source_x[y1 + x0];
      const float sx11 = map.source_x[y1 + x0 + 1U];
      const float sy00 = map.source_y[y0 + x0];
      const float sy01 = map.source_y[y0 + x0 + 1U];
      const float sy10 = map.source_y[y1 + x0];
      const float sy11 = map.source_y[y1 + x0 + 1U];
      const auto in_bounds = [=](const float sx, const float sy) noexcept {
        return sx >= 0.0F && sx <= max_sx && sy >= 0.0F && sy <= max_sy;
      };
      if (!in_bounds(sx00, sy00) || !in_bounds(sx01, sy01) ||
          !in_bounds(sx10, sy10) || !in_bounds(sx11, sy11)) {
        // -2.0F guarantees floor(-2.0F) = -2 with bilinear neighbor -1, so
        // cv::remap samples pure neutral border 128 without smearing pixel (0,0).
        row_x[cx] = -2.0F;
        row_y[cx] = -2.0F;
      } else {
        const float avg_x = 0.25F * (sx00 + sx01 + sx10 + sx11);
        const float avg_y = 0.25F * (sy00 + sy01 + sy10 + sy11);
        // Centered JPEG/sYCC 4:2:0 siting: chroma sample c sits at luma 2*c + 0.5.
        row_x[cx] = std::clamp(0.5F * avg_x - 0.25F, 0.0F, max_cx);
        row_y[cx] = std::clamp(0.5F * avg_y - 0.25F, 0.0F, max_cy);
      }
    }
  }
  FixedPointMap fixed;
  cv::convertMaps(chroma_x, chroma_y, fixed.coordinates, fixed.interpolation,
                  CV_16SC2);
  return fixed;
}

}  // namespace

struct PreparedOpenCvRectificationMaps {
  std::uint32_t width{};
  std::uint32_t height{};
  StereoRectificationMaps source_maps;
  FixedPointMap left;
  FixedPointMap right;
  FixedPointMap left_chroma;
  FixedPointMap right_chroma;
};

std::shared_ptr<const PreparedOpenCvRectificationMaps>
prepare_opencv_rectification_maps(const StereoRectificationMaps& maps) {
  if (!is_valid(maps)) throw std::invalid_argument("invalid CPU rectification maps");
  const auto execution = opencv_execution::compute_guard();
  auto prepared = std::make_shared<PreparedOpenCvRectificationMaps>();
  prepared->width = maps.left.width;
  prepared->height = maps.left.height;
  prepared->source_maps = maps;
  prepared->left = make_fixed_point_map(maps.left);
  prepared->right = make_fixed_point_map(maps.right);
  if (maps.left.width >= 2U && maps.left.height >= 2U &&
      maps.left.width % 2U == 0U && maps.left.height % 2U == 0U) {
    prepared->left_chroma =
        make_chroma_fixed_point_map(maps.left, maps.left.width, maps.left.height);
    prepared->right_chroma = make_chroma_fixed_point_map(
        maps.right, maps.right.width, maps.right.height);
  }
  return prepared;
}

namespace {
class OpenCvRectificationBackend final : public RectificationBackend {
 public:
  OpenCvRectificationBackend(RectificationBackendConfig config,
                             std::shared_ptr<const PreparedOpenCvRectificationMaps> maps)
      : config_(config), maps_(std::move(maps)) {
    if (!maps_ || config_.input_width == 0U || config_.input_height == 0U ||
        config_.output_width != maps_->width || config_.output_height != maps_->height ||
        config_.interpolation != RectificationInterpolation::kLinear) {
      throw std::invalid_argument("prepared CPU maps do not match rectification geometry");
    }
    even_yuv420_supported_ =
        config_.input_width >= 2U && config_.input_height >= 2U &&
        config_.output_width >= 2U && config_.output_height >= 2U &&
        config_.input_width % 2U == 0U && config_.input_height % 2U == 0U &&
        config_.output_width % 2U == 0U && config_.output_height % 2U == 0U;
    if (even_yuv420_supported_ &&
        (config_.input_width != maps_->width ||
         config_.input_height != maps_->height)) {
      const auto execution = opencv_execution::compute_guard();
      custom_left_chroma_ = make_chroma_fixed_point_map(
          maps_->source_maps.left, config_.input_width, config_.input_height);
      custom_right_chroma_ = make_chroma_fixed_point_map(
          maps_->source_maps.right, config_.input_width, config_.input_height);
    }
  }

  [[nodiscard]] std::string_view name() const noexcept override {
    return kOpenCvRectificationBackendName;
  }

  [[nodiscard]] bool supports_yuv420() const noexcept override {
    return even_yuv420_supported_;
  }

  void rectify_yuv420(RectificationCamera camera,
                      const std::span<const std::uint8_t> input_i420,
                      const std::uint32_t input_width,
                      const std::uint32_t input_height,
                      const std::span<std::uint8_t> output_i420,
                      const std::uint32_t output_width,
                      const std::uint32_t output_height,
                      RectificationStats& stats,
                      const std::uint8_t* const pre_rectified_luma,
                      const std::size_t pre_rectified_luma_stride) override {
    if (!even_yuv420_supported_) {
      throw std::invalid_argument(
          "planar YUV420 rectification requires even input and output dimensions");
    }
    if (input_width != config_.input_width ||
        input_height != config_.input_height ||
        output_width != config_.output_width ||
        output_height != config_.output_height) {
      throw std::invalid_argument("planar YUV420 rectification geometry mismatch");
    }
    const auto in_pixels = static_cast<std::size_t>(input_width) * input_height;
    const auto out_pixels =
        static_cast<std::size_t>(output_width) * output_height;
    const auto in_total = in_pixels * 3U / 2U;
    const auto out_total = out_pixels * 3U / 2U;
    if (input_i420.data() == nullptr || output_i420.data() == nullptr ||
        input_i420.size() < in_total || output_i420.size() < out_total) {
      throw std::invalid_argument("planar YUV420 buffer is incomplete");
    }
    const auto in_begin = reinterpret_cast<std::uintptr_t>(input_i420.data());
    const auto out_begin = reinterpret_cast<std::uintptr_t>(output_i420.data());
    if (in_begin < out_begin + out_total && out_begin < in_begin + in_total) {
      throw std::invalid_argument(
          "planar YUV420 input and output buffers must not overlap");
    }
    if (pre_rectified_luma != nullptr &&
        pre_rectified_luma_stride < output_width) {
      throw std::invalid_argument(
          "pre-rectified luma stride is smaller than output width");
    }

    const auto execution = opencv_execution::compute_guard();
    const auto started = Clock::now();
    stats = {};
    const auto compute_started = Clock::now();

    const auto& luma_map =
        camera == RectificationCamera::kLeft ? maps_->left : maps_->right;
    const auto& chroma_map =
        camera == RectificationCamera::kLeft
            ? (custom_left_chroma_ ? *custom_left_chroma_ : maps_->left_chroma)
            : (custom_right_chroma_ ? *custom_right_chroma_
                                    : maps_->right_chroma);

    if (pre_rectified_luma != nullptr) {
      if (pre_rectified_luma_stride == output_width) {
        std::memcpy(output_i420.data(), pre_rectified_luma, out_pixels);
      } else {
        for (std::uint32_t row = 0U; row < output_height; ++row) {
          std::memcpy(output_i420.data() +
                          static_cast<std::size_t>(row) * output_width,
                      pre_rectified_luma +
                          static_cast<std::size_t>(row) *
                              pre_rectified_luma_stride,
                      output_width);
        }
      }
    } else {
      cv::Mat src_y(static_cast<int>(input_height),
                    static_cast<int>(input_width), CV_8UC1,
                    const_cast<std::uint8_t*>(input_i420.data()), input_width);
      cv::Mat dst_y(static_cast<int>(output_height),
                    static_cast<int>(output_width), CV_8UC1,
                    output_i420.data(), output_width);
      cv::remap(src_y, dst_y, luma_map.coordinates, luma_map.interpolation,
                cv::INTER_LINEAR, cv::BORDER_CONSTANT,
                cv::Scalar(config_.border_value));
    }

    const int in_cw = static_cast<int>(input_width / 2U);
    const int in_ch = static_cast<int>(input_height / 2U);
    const int out_cw = static_cast<int>(output_width / 2U);
    const int out_ch = static_cast<int>(output_height / 2U);
    const std::size_t in_c_pixels = in_pixels / 4U;
    const std::size_t out_c_pixels = out_pixels / 4U;

    cv::Mat src_u(in_ch, in_cw, CV_8UC1,
                  const_cast<std::uint8_t*>(input_i420.data() + in_pixels),
                  static_cast<std::size_t>(in_cw));
    cv::Mat src_v(
        in_ch, in_cw, CV_8UC1,
        const_cast<std::uint8_t*>(input_i420.data() + in_pixels + in_c_pixels),
        static_cast<std::size_t>(in_cw));
    cv::Mat dst_u(out_ch, out_cw, CV_8UC1, output_i420.data() + out_pixels,
                  static_cast<std::size_t>(out_cw));
    cv::Mat dst_v(out_ch, out_cw, CV_8UC1,
                  output_i420.data() + out_pixels + out_c_pixels,
                  static_cast<std::size_t>(out_cw));
    // Neutral sYCC zero-saturation chroma border (128) prevents green (0,0) borders.
    cv::remap(src_u, dst_u, chroma_map.coordinates, chroma_map.interpolation,
              cv::INTER_LINEAR, cv::BORDER_CONSTANT, cv::Scalar(128));
    cv::remap(src_v, dst_v, chroma_map.coordinates, chroma_map.interpolation,
              cv::INTER_LINEAR, cv::BORDER_CONSTANT, cv::Scalar(128));

    stats.compute_ms = milliseconds(compute_started);
    stats.total_ms = milliseconds(started);
  }

  void rectify(RectificationCamera camera, const ImageView& input,
               const MutableImageView& output,
               RectificationStats& stats) override {
    const auto execution = opencv_execution::compute_guard();
    validate_views(config_, input, output);
    const auto started = Clock::now();
    const auto type = cv_type(input.encoding);
    cv::Mat source(static_cast<int>(input.height), static_cast<int>(input.width),
                   type, const_cast<std::uint8_t*>(input.data),
                   input.stride_bytes);
    cv::Mat destination(static_cast<int>(output.height),
                        static_cast<int>(output.width), type, output.data,
                        output.stride_bytes);
    const auto& map = camera == RectificationCamera::kLeft ? maps_->left : maps_->right;
    stats = {};
    if (input.memory == ImageMemory::kDmaMapping) {
      // Preserve the measured capture staging policy. Owned RGB/preview images
      // already reside in ordinary CPU memory and need no additional copy.
      auto& staging = camera == RectificationCamera::kLeft ? left_staging_ : right_staging_;
      const auto transfer_started = Clock::now();
      source.copyTo(staging);
      stats.input_bytes_copied = static_cast<std::uint64_t>(input.width) *
          input.height * channel_count(input.encoding);
      stats.input_transfer_ms = milliseconds(transfer_started);
      source = staging;
    }
    const auto compute_started = Clock::now();
    cv::remap(source, destination, map.coordinates, map.interpolation,
              cv::INTER_LINEAR, cv::BORDER_CONSTANT,
              cv::Scalar::all(config_.border_value));
    stats.compute_ms = milliseconds(compute_started);
    stats.total_ms = milliseconds(started);
  }

 private:
  RectificationBackendConfig config_;
  std::shared_ptr<const PreparedOpenCvRectificationMaps> maps_;
  bool even_yuv420_supported_{false};
  std::optional<FixedPointMap> custom_left_chroma_;
  std::optional<FixedPointMap> custom_right_chroma_;
  cv::Mat left_staging_;
  cv::Mat right_staging_;
};

}  // namespace

std::unique_ptr<RectificationBackend> make_opencv_rectification_backend(
    const RectificationBackendConfig& config,
    std::shared_ptr<const PreparedOpenCvRectificationMaps> maps) {
  return std::make_unique<OpenCvRectificationBackend>(config, std::move(maps));
}

void register_opencv_rectification_backend(
    RectificationBackendRegistry& registry) {
  registry.register_backend(
      std::string(kOpenCvRectificationBackendName),
      [](const RectificationBackendConfig& config,
         const StereoRectificationMaps& maps) {
        validate_config(config, maps);
        return make_opencv_rectification_backend(config, prepare_opencv_rectification_maps(maps));
      });
}

}  // namespace depthd
