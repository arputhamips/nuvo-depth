#include "depthd/opencv_rectification_backend.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <future>
#include <stdexcept>
#include <vector>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

namespace {

depthd::RectificationMap identity_map(std::uint32_t width,
                                     std::uint32_t height) {
  depthd::RectificationMap map;
  map.width = width;
  map.height = height;
  for (std::uint32_t y = 0; y < height; ++y) {
    for (std::uint32_t x = 0; x < width; ++x) {
      map.source_x.push_back(static_cast<float>(x));
      map.source_y.push_back(static_cast<float>(y));
    }
  }
  return map;
}

}  // namespace

int main() {
  constexpr std::uint32_t width = 4;
  constexpr std::uint32_t height = 3;
  depthd::StereoRectificationMaps maps;
  maps.left = identity_map(width, height);
  maps.right = identity_map(width, height);

  depthd::RectificationBackendConfig config;
  config.input_width = width;
  config.input_height = height;
  config.output_width = width;
  config.output_height = height;

  depthd::RectificationBackendRegistry registry;
  depthd::register_opencv_rectification_backend(registry);
  auto backend = registry.create("cpu_opencv", "", false, config, maps);

  std::array<std::uint8_t, width * height> left_input{};
  std::array<std::uint8_t, width * height> right_input{};
  std::array<std::uint8_t, width * height> left_output{};
  std::array<std::uint8_t, width * height> right_output{};
  for (std::size_t index = 0; index < left_input.size(); ++index) {
    left_input[index] = static_cast<std::uint8_t>(index + 1);
    right_input[index] = static_cast<std::uint8_t>(100 + index);
  }

  const depthd::ImageView left_view{left_input.data(), width, height, width,
                                    depthd::ImageEncoding::kGray8};
  const depthd::ImageView right_view{right_input.data(), width, height, width,
                                     depthd::ImageEncoding::kGray8};
  const depthd::MutableImageView left_destination{
      left_output.data(), width, height, width, depthd::ImageEncoding::kGray8};
  const depthd::MutableImageView right_destination{
      right_output.data(), width, height, width, depthd::ImageEncoding::kGray8};

  depthd::RectificationStats stats;
  backend->rectify_pair(left_view, right_view, left_destination,
                        right_destination, stats);
  if (!std::equal(left_input.begin(), left_input.end(), left_output.begin()) ||
      !std::equal(right_input.begin(), right_input.end(),
                  right_output.begin())) {
    return 1;
  }
  if (stats.total_ms < 0.0 || stats.compute_ms < 0.0 ||
      stats.input_transfer_ms != 0.0 || stats.output_transfer_ms != 0.0) {
    return 2;
  }

  constexpr std::size_t bgr_stride = width * 3 + 5;
  std::array<std::uint8_t, bgr_stride * height> bgr_input{};
  std::array<std::uint8_t, bgr_stride * height> bgr_output{};
  for (std::uint32_t y = 0; y < height; ++y) {
    for (std::uint32_t x = 0; x < width * 3; ++x) {
      bgr_input[static_cast<std::size_t>(y) * bgr_stride + x] =
          static_cast<std::uint8_t>(10 * y + x);
    }
  }
  const depthd::ImageView bgr_view{bgr_input.data(), width, height, bgr_stride,
                                   depthd::ImageEncoding::kBgr8};
  const depthd::MutableImageView bgr_destination{
      bgr_output.data(), width, height, bgr_stride,
      depthd::ImageEncoding::kBgr8};
  backend->rectify(depthd::RectificationCamera::kLeft, bgr_view,
                   bgr_destination, stats);
  for (std::uint32_t y = 0; y < height; ++y) {
    const auto row_offset = static_cast<std::size_t>(y) * bgr_stride;
    if (!std::equal(bgr_input.begin() + row_offset,
                    bgr_input.begin() + row_offset + width * 3,
                    bgr_output.begin() + row_offset)) {
      return 3;
    }
  }

  try {
    auto invalid_output = left_destination;
    invalid_output.encoding = depthd::ImageEncoding::kBgr8;
    backend->rectify(depthd::RectificationCamera::kLeft, left_view,
                     invalid_output, stats);
    return 4;
  } catch (const std::invalid_argument&) {
  }

  // Different starting pointers can still alias, including with padded rows.
  // Direct remap must reject both overlap directions before touching output.
  std::array<std::uint8_t, 64> overlapping;
  overlapping.fill(73U);
  for (const auto input_offset : {0U, 1U}) {
    for (const auto memory : {depthd::ImageMemory::kCpu, depthd::ImageMemory::kDmaMapping}) {
      bool rejected = false;
      try {
        backend->rectify(depthd::RectificationCamera::kLeft,
            {overlapping.data() + input_offset, width, height, width + 2U,
             depthd::ImageEncoding::kGray8, memory},
            {overlapping.data() + (1U - input_offset), width, height, width + 2U,
             depthd::ImageEncoding::kGray8}, stats);
      } catch (const std::invalid_argument&) { rejected = true; }
      if (!rejected || !std::all_of(overlapping.begin(), overlapping.end(),
                                  [](auto value) { return value == 73U; })) return 7;
    }
  }
  // Adjacent (nonoverlapping) pixel spans remain valid.
  backend->rectify(depthd::RectificationCamera::kLeft,
      {overlapping.data(), width, height, width, depthd::ImageEncoding::kGray8},
      {overlapping.data() + width * height, width, height, width, depthd::ImageEncoding::kGray8}, stats);

  // Exercise nonidentity maps, out-of-bounds interpolation, padded input/output,
  // both cameras, and repeated mono/RGB format switches in the reused cache.
  for (std::size_t i = 0; i < maps.left.source_x.size(); ++i) {
    maps.left.source_x[i] += (i % 3 == 0 ? -1.75F : 0.375F);
    maps.left.source_y[i] += 0.625F;
    maps.right.source_x[i] += 0.875F;
    maps.right.source_y[i] -= 1.125F;
  }
  config.border_value = 47;
  backend = registry.create("cpu_opencv", "", false, config, maps);
  for (int run = 0; run < 12; ++run) {
    const auto encoding = run % 3 == 0 ? depthd::ImageEncoding::kGray8 :
        (run % 3 == 1 ? depthd::ImageEncoding::kRgb8 : depthd::ImageEncoding::kBgr8);
    const auto channels = encoding == depthd::ImageEncoding::kGray8 ? 1U : 3U;
    const auto stride = width * channels + 5U;
    std::vector<std::uint8_t> input(stride * height, 231);
    std::vector<std::uint8_t> output(stride * height, 199);
    std::vector<std::uint8_t> expected(stride * height, 199);
    for (std::size_t i = 0; i < input.size(); ++i)
      input[i] = static_cast<std::uint8_t>(i * 37 + run * 13);
    for (const auto camera : {depthd::RectificationCamera::kLeft,
                              depthd::RectificationCamera::kRight}) {
      const auto& map = camera == depthd::RectificationCamera::kLeft ? maps.left : maps.right;
      cv::Mat x(height, width, CV_32FC1, const_cast<float*>(map.source_x.data()));
      cv::Mat y(height, width, CV_32FC1, const_cast<float*>(map.source_y.data()));
      cv::Mat fixed, interpolation;
      cv::convertMaps(x, y, fixed, interpolation, CV_16SC2);
      const auto type = channels == 1U ? CV_8UC1 : CV_8UC3;
      cv::Mat source(height, width, type, input.data(), stride);
      cv::Mat reference(height, width, type, expected.data(), stride);
      cv::remap(source, reference, fixed, interpolation, cv::INTER_LINEAR,
                cv::BORDER_CONSTANT, cv::Scalar::all(config.border_value));
      backend->rectify(camera, {input.data(), width, height, stride, encoding},
                        {output.data(), width, height, stride, encoding}, stats);
      if (output != expected) return 5;
    }
  }

  // Share immutable maps across workers, but never share their mutable DMA
  // staging buffers. Destroying the float source maps cannot invalidate them.
  auto prepared = depthd::prepare_opencv_rectification_maps(maps);
  auto second_backend = depthd::make_opencv_rectification_backend(config, prepared);
  backend = depthd::make_opencv_rectification_backend(config, prepared);
  maps = {};
  const auto run_worker = [&](depthd::RectificationBackend& worker, const std::uint8_t value) {
    std::array<std::uint8_t, width * height> input{}, direct{}, staged{};
    input.fill(value);
    for (int repeat = 0; repeat < 50; ++repeat) {
      depthd::RectificationStats direct_stats, dma_stats;
      worker.rectify(depthd::RectificationCamera::kLeft,
          {input.data(), width, height, width, depthd::ImageEncoding::kGray8},
          {direct.data(), width, height, width, depthd::ImageEncoding::kGray8}, direct_stats);
      worker.rectify(depthd::RectificationCamera::kLeft,
          {input.data(), width, height, width, depthd::ImageEncoding::kGray8, depthd::ImageMemory::kDmaMapping},
          {staged.data(), width, height, width, depthd::ImageEncoding::kGray8}, dma_stats);
      if (direct != staged || direct_stats.input_bytes_copied != 0U ||
          direct_stats.input_transfer_ms != 0.0 || dma_stats.input_bytes_copied != input.size()) return false;
    }
    return true;
  };
  auto other = std::async(std::launch::async, [&] { return run_worker(*second_backend, 203U); });
  if (!run_worker(*backend, 17U) || !other.get()) return 6;

  // Verify planar sYCC YUV420 rectification:
  // 1) Odd dimensions report supports_yuv420() == false.
  if (backend->supports_yuv420()) return 8;

  // 2) Identity even-dimension maps preserve Y, U, V bit-exact and accept
  //    pre-rectified luma reuse.
  {
    constexpr std::uint32_t yw = 32U, yh = 24U;
    constexpr std::size_t y_px = yw * yh;
    constexpr std::size_t c_px = y_px / 4U;
    depthd::StereoRectificationMaps yuv_maps;
    yuv_maps.left = identity_map(yw, yh);
    yuv_maps.right = identity_map(yw, yh);
    depthd::RectificationBackendConfig yuv_cfg;
    yuv_cfg.input_width = yuv_cfg.output_width = yw;
    yuv_cfg.input_height = yuv_cfg.output_height = yh;
    yuv_cfg.border_value = 0U;
    auto yuv_backend = registry.create("cpu_opencv", "", false, yuv_cfg, yuv_maps);
    if (!yuv_backend->supports_yuv420()) return 9;

    std::vector<std::uint8_t> in_i420(y_px + 2U * c_px);
    for (std::size_t i = 0U; i < y_px; ++i) {
      in_i420[i] = static_cast<std::uint8_t>((i * 19U + 7U) & 255U);
    }
    for (std::size_t i = 0U; i < c_px; ++i) {
      in_i420[y_px + i] = static_cast<std::uint8_t>(40U + (i % 160U));
      in_i420[y_px + c_px + i] = static_cast<std::uint8_t>(210U - (i % 150U));
    }
    std::vector<std::uint8_t> out_i420(in_i420.size(), 0U);
    depthd::RectificationStats yuv_stats{};
    yuv_backend->rectify_yuv420(depthd::RectificationCamera::kLeft, in_i420, yw,
                                yh, out_i420, yw, yh, yuv_stats);
    if (out_i420 != in_i420) return 10;

    std::vector<std::uint8_t> custom_luma(y_px, 177U);
    yuv_backend->rectify_yuv420(depthd::RectificationCamera::kLeft, in_i420, yw,
                                yh, out_i420, yw, yh, yuv_stats,
                                custom_luma.data(), yw);
    if (!std::equal(custom_luma.begin(), custom_luma.end(), out_i420.begin()) ||
        !std::equal(in_i420.begin() + y_px, in_i420.end(),
                    out_i420.begin() + y_px)) {
      return 11;
    }

    // 3) Out-of-bounds borders and -1.0F sentinels must produce neutral black
    //    (Y=0, U=128, V=128) with zero green tint and zero corner smearing
    //    even when corner pixel (0,0) carries extreme saturated chroma.
    in_i420[0] = 250U;
    in_i420[y_px] = 10U;            // Extreme corner U(0,0)
    in_i420[y_px + c_px] = 245U;    // Extreme corner V(0,0)
    for (std::uint32_t y = 0U; y < yh; ++y) {
      for (std::uint32_t x = 0U; x < yw; ++x) {
        const std::size_t idx = static_cast<std::size_t>(y) * yw + x;
        if (x < 4U || y < 4U) {
          yuv_maps.left.source_x[idx] = -1.0F;
          yuv_maps.left.source_y[idx] = -1.0F;
        } else if (x >= yw - 4U || y >= yh - 4U) {
          yuv_maps.left.source_x[idx] = static_cast<float>(yw + 5U);
          yuv_maps.left.source_y[idx] = static_cast<float>(yh + 5U);
        }
      }
    }
    yuv_backend = registry.create("cpu_opencv", "", false, yuv_cfg, yuv_maps);
    std::fill(out_i420.begin(), out_i420.end(), 99U);
    yuv_backend->rectify_yuv420(depthd::RectificationCamera::kLeft, in_i420, yw,
                                yh, out_i420, yw, yh, yuv_stats);
    for (std::uint32_t y = 0U; y < yh; ++y) {
      for (std::uint32_t x = 0U; x < yw; ++x) {
        if (x < 4U || y < 4U || x >= yw - 4U || y >= yh - 4U) {
          if (out_i420[static_cast<std::size_t>(y) * yw + x] != 0U) return 12;
          const std::size_t cidx =
              static_cast<std::size_t>(y / 2U) * (yw / 2U) + (x / 2U);
          if (out_i420[y_px + cidx] != 128U ||
              out_i420[y_px + c_px + cidx] != 128U) {
            return 13;
          }
        }
      }
    }

    // 4) Smooth interior undistortion warp achieves > 48 dB PSNR vs RGB24
    //    reference rectification.
    constexpr std::uint32_t pw = 128U, ph = 96U;
    constexpr std::size_t p_y = pw * ph;
    constexpr std::size_t p_c = p_y / 4U;
    depthd::StereoRectificationMaps warp_maps;
    warp_maps.left.width = warp_maps.right.width = pw;
    warp_maps.left.height = warp_maps.right.height = ph;
    for (std::uint32_t y = 0U; y < ph; ++y) {
      for (std::uint32_t x = 0U; x < pw; ++x) {
        const float nx = (static_cast<float>(x) - 64.0F) / 64.0F;
        const float ny = (static_cast<float>(y) - 48.0F) / 48.0F;
        const float r2 = nx * nx + ny * ny;
        const float scale = 1.0F - 0.06F * r2;
        const float sx = 64.0F + nx * scale * 64.0F;
        const float sy = 48.0F + ny * scale * 48.0F;
        warp_maps.left.source_x.push_back(sx);
        warp_maps.left.source_y.push_back(sy);
        warp_maps.right.source_x.push_back(sx);
        warp_maps.right.source_y.push_back(sy);
      }
    }
    depthd::RectificationBackendConfig warp_cfg;
    warp_cfg.input_width = warp_cfg.output_width = pw;
    warp_cfg.input_height = warp_cfg.output_height = ph;
    auto warp_backend =
        registry.create("cpu_opencv", "", false, warp_cfg, warp_maps);

    std::vector<std::uint8_t> src_i420(p_y + 2U * p_c);
    for (std::uint32_t y = 0U; y < ph; ++y) {
      for (std::uint32_t x = 0U; x < pw; ++x) {
        src_i420[static_cast<std::size_t>(y) * pw + x] = static_cast<std::uint8_t>(
            40.0 + 160.0 * (0.5 + 0.5 * std::sin(x * 0.07) * std::cos(y * 0.06)));
      }
    }
    for (std::uint32_t cy = 0U; cy < ph / 2U; ++cy) {
      for (std::uint32_t cx = 0U; cx < pw / 2U; ++cx) {
        const std::size_t cidx = static_cast<std::size_t>(cy) * (pw / 2U) + cx;
        src_i420[p_y + cidx] = static_cast<std::uint8_t>(
            128.0 + 50.0 * std::sin(cx * 0.09 + cy * 0.05));
        src_i420[p_y + p_c + cidx] = static_cast<std::uint8_t>(
            128.0 + 50.0 * std::cos(cx * 0.06 - cy * 0.08));
      }
    }

    auto sycc_to_rgb = [](const std::uint8_t* i420, const std::uint32_t w,
                          const std::uint32_t h) {
      const std::size_t yp = static_cast<std::size_t>(w) * h;
      const std::size_t cp = yp / 4U;
      std::vector<std::uint8_t> rgb(yp * 3U);
      for (std::uint32_t y = 0U; y < h; ++y) {
        for (std::uint32_t x = 0U; x < w; ++x) {
          const int yv = i420[static_cast<std::size_t>(y) * w + x];
          const std::size_t ci =
              static_cast<std::size_t>(y / 2U) * (w / 2U) + (x / 2U);
          const double cb = static_cast<double>(i420[yp + ci]) - 128.0;
          const double cr = static_cast<double>(i420[yp + cp + ci]) - 128.0;
          const auto clamp8 = [](const double v) {
            return static_cast<std::uint8_t>(
                std::clamp(std::lround(v), 0L, 255L));
          };
          const std::size_t o = (static_cast<std::size_t>(y) * w + x) * 3U;
          rgb[o] = clamp8(yv + 1.402 * cr);
          rgb[o + 1U] = clamp8(yv - 0.344136 * cb - 0.714136 * cr);
          rgb[o + 2U] = clamp8(yv + 1.772 * cb);
        }
      }
      return rgb;
    };

    const auto src_rgb = sycc_to_rgb(src_i420.data(), pw, ph);
    std::vector<std::uint8_t> ref_rgb(src_rgb.size());
    warp_backend->rectify(
        depthd::RectificationCamera::kLeft,
        {src_rgb.data(), pw, ph, pw * 3U, depthd::ImageEncoding::kRgb8},
        {ref_rgb.data(), pw, ph, pw * 3U, depthd::ImageEncoding::kRgb8},
        yuv_stats);

    // Reference RGB24 -> sYCC I420 (the actual 4:2:0 planar encoder domain).
    std::vector<std::uint8_t> ref_i420(src_i420.size());
    for (std::uint32_t y = 0U; y < ph; ++y) {
      for (std::uint32_t x = 0U; x < pw; ++x) {
        const std::size_t o = (static_cast<std::size_t>(y) * pw + x) * 3U;
        const double r = ref_rgb[o], g = ref_rgb[o + 1U], b = ref_rgb[o + 2U];
        ref_i420[static_cast<std::size_t>(y) * pw + x] =
            static_cast<std::uint8_t>(std::clamp(
                std::lround(0.299 * r + 0.587 * g + 0.114 * b), 0L, 255L));
      }
    }
    for (std::uint32_t cy = 0U; cy < ph / 2U; ++cy) {
      for (std::uint32_t cx = 0U; cx < pw / 2U; ++cx) {
        double cb_sum = 0.0, cr_sum = 0.0;
        for (std::uint32_t dy = 0U; dy < 2U; ++dy) {
          for (std::uint32_t dx = 0U; dx < 2U; ++dx) {
            const std::size_t o =
                (static_cast<std::size_t>(cy * 2U + dy) * pw + (cx * 2U + dx)) *
                3U;
            const double r = ref_rgb[o], g = ref_rgb[o + 1U],
                         b = ref_rgb[o + 2U];
            cb_sum += 128.0 - 0.168736 * r - 0.331264 * g + 0.5 * b;
            cr_sum += 128.0 + 0.5 * r - 0.418688 * g - 0.081312 * b;
          }
        }
        const std::size_t cidx = static_cast<std::size_t>(cy) * (pw / 2U) + cx;
        ref_i420[p_y + cidx] = static_cast<std::uint8_t>(
            std::clamp(std::lround(cb_sum * 0.25), 0L, 255L));
        ref_i420[p_y + p_c + cidx] = static_cast<std::uint8_t>(
            std::clamp(std::lround(cr_sum * 0.25), 0L, 255L));
      }
    }

    std::vector<std::uint8_t> dst_i420(src_i420.size());
    warp_backend->rectify_yuv420(depthd::RectificationCamera::kLeft, src_i420,
                                 pw, ph, dst_i420, pw, ph, yuv_stats);

    double sse = 0.0;
    std::size_t count = 0U;
    for (std::uint32_t y = 8U; y < ph - 8U; ++y) {
      for (std::uint32_t x = 8U; x < pw - 8U; ++x) {
        const std::size_t idx = static_cast<std::size_t>(y) * pw + x;
        const double dy = static_cast<double>(dst_i420[idx]) - ref_i420[idx];
        sse += dy * dy;
        ++count;
      }
    }
    for (std::uint32_t cy = 4U; cy < ph / 2U - 4U; ++cy) {
      for (std::uint32_t cx = 4U; cx < pw / 2U - 4U; ++cx) {
        const std::size_t cidx = static_cast<std::size_t>(cy) * (pw / 2U) + cx;
        const double du =
            static_cast<double>(dst_i420[p_y + cidx]) - ref_i420[p_y + cidx];
        const double dv = static_cast<double>(dst_i420[p_y + p_c + cidx]) -
                          ref_i420[p_y + p_c + cidx];
        sse += du * du + dv * dv;
        count += 2U;
      }
    }
    const double mse = sse / static_cast<double>(count);
    const double psnr = mse <= 1e-12 ? 99.0 : 10.0 * std::log10(65025.0 / mse);
    if (psnr <= 48.0) return 14;
  }

  return 0;
}
