#include "depthd/stereo_backend.hpp"
#include "depthd/configuration_revision.hpp"
#include "depthd/opencv_execution.hpp"
#include "depthd/opencv_rectification_backend.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <string_view>
#include <thread>
#include <vector>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

int main() {
  constexpr int width = 728;
  constexpr int height = 544;
  constexpr int expected_disparity = 24;
  cv::Mat left_storage(height, width + 17, CV_8UC1);
  cv::Mat left = left_storage(cv::Rect(0, 0, width, height));
  cv::RNG random(20260712);
  random.fill(left, cv::RNG::UNIFORM, 0, 256);
  cv::Mat right_storage = cv::Mat::zeros(height, width + 23, CV_8UC1);
  cv::Mat right = right_storage(cv::Rect(0, 0, width, height));
  left(cv::Rect(expected_disparity, 0, width - expected_disparity, height))
      .copyTo(right(cv::Rect(0, 0, width - expected_disparity, height)));

  depthd::CpuSgbmConfig config;
  config.working_min_disparity = 8;
  config.accepted_min_disparity_px = 8.0F;
  config.opencv_threads = 1;

  auto native_backend = depthd::make_cpu_sgbm_native_backend(config);
  const auto native_metadata = native_backend->metadata();
  if (native_backend->name() != std::string_view("opencv_sgbm_cpu") ||
      native_metadata.grid.width != 364U ||
      native_metadata.grid.height != 272U ||
      native_metadata.grid.reference_width != 728U ||
      native_metadata.grid.x_scale_to_reference != 2.0 ||
      native_metadata.accepted_min_disparity_px != 8.0F ||
      native_metadata.accepted_max_disparity_px != 64.0F ||
      native_metadata.algorithmic_quantization_px != 1.0F / 16.0F ||
      native_metadata.confidence_model !=
          depthd::ConfidenceModel::kBinarySgbmSupportV1 ||
      native_metadata.derivation !=
          depthd::DisparityDerivation::kNativeMatcherGrid) {
    return 1;
  }

  const auto native_pixels =
      static_cast<std::size_t>(native_metadata.grid.width) *
      native_metadata.grid.height;
  std::vector<float> native_disparity(
      native_pixels, std::numeric_limits<float>::quiet_NaN());
  std::vector<std::uint8_t> native_confidence(native_pixels);
  std::vector<std::uint8_t> native_validity(native_pixels);
  const depthd::ImageView left_view{
      left.ptr<std::uint8_t>(), width, height, left.step,
      depthd::ImageEncoding::kGray8};
  const depthd::ImageView right_view{
      right.ptr<std::uint8_t>(), width, height, right.step,
      depthd::ImageEncoding::kGray8};
  const depthd::MutableDisparityProductsView native_output{
      {native_disparity.data(), native_metadata.grid,
       native_metadata.grid.width},
      {native_confidence.data(), native_metadata.grid,
       native_metadata.grid.width},
      {native_validity.data(), native_metadata.grid,
       native_metadata.grid.width}};
  depthd::StereoBackendStats native_stats;
  native_backend->process_native(left_view, right_view, native_output,
                                 native_stats);

  std::vector<float> native_central;
  for (std::uint32_t y = 40U; y < native_metadata.grid.height - 40U; ++y) {
    for (std::uint32_t x = 110U; x < native_metadata.grid.width - 40U; ++x) {
      const auto index = static_cast<std::size_t>(y) *
                             native_metadata.grid.width +
                         x;
      const auto valid = native_validity[index] ==
                         static_cast<std::uint8_t>(
                             depthd::ValidityCode::kValid);
      if (valid) {
        if (!std::isfinite(native_disparity[index]) ||
            native_confidence[index] != 255U) {
          return 2;
        }
        native_central.push_back(native_disparity[index]);
      } else if (!std::isnan(native_disparity[index]) ||
                 native_confidence[index] != 0U) {
        return 3;
      }
    }
  }
  if (native_central.empty()) {
    return 4;
  }
  const auto native_middle =
      native_central.begin() +
      static_cast<std::ptrdiff_t>(native_central.size() / 2U);
  std::nth_element(native_central.begin(), native_middle,
                   native_central.end());
  if (std::abs(*native_middle - expected_disparity / 2.0F) > 0.75F ||
      native_stats.valid_fraction < 0.45F ||
      native_stats.searchable_valid_fraction < 0.65F) {
    return 5;
  }
  for (std::uint32_t y = 0; y < native_metadata.grid.height; ++y) {
    for (std::uint32_t x = 0; x < native_metadata.valid_roi.x; ++x) {
      const auto index = static_cast<std::size_t>(y) *
                             native_metadata.grid.width +
                         x;
      if (native_validity[index] != static_cast<std::uint8_t>(
                                        depthd::ValidityCode::kOutsideRoi) ||
          !std::isnan(native_disparity[index])) {
        return 6;
      }
    }
  }

  auto full_native_config = config;
  full_native_config.working_width = width;
  full_native_config.working_height = height;
  full_native_config.working_min_disparity = 16;
  full_native_config.working_disparities = 128;
  full_native_config.accepted_min_disparity_px = 16.0F;
  full_native_config.accepted_max_disparity_px = 128.0F;
  auto backend = depthd::make_cpu_sgbm_native_backend(full_native_config);
  if (backend->name() != std::string_view("opencv_sgbm_cpu")) {
    return 7;
  }

  std::vector<float> disparity(static_cast<std::size_t>(width * height),
                               std::numeric_limits<float>::quiet_NaN());
  std::vector<std::uint8_t> disp_confidence(disparity.size());
  std::vector<std::uint8_t> disp_validity(disparity.size());
  const auto full_grid = backend->metadata().grid;
  const depthd::MutableDisparityProductsView output{
      {disparity.data(), full_grid, width},
      {disp_confidence.data(), full_grid, width},
      {disp_validity.data(), full_grid, width}};
  depthd::StereoBackendStats stats;
  backend->process_native(left_view, right_view, output, stats);

  std::vector<float> central;
  for (int y = 80; y < height - 80; ++y) {
    for (int x = 220; x < width - 80; ++x) {
      const float value = disparity[static_cast<std::size_t>(y * width + x)];
      if (std::isfinite(value)) {
        central.push_back(value);
      }
    }
  }
  if (central.empty()) {
    return 8;
  }
  const auto middle = central.begin() + static_cast<std::ptrdiff_t>(central.size() / 2U);
  std::nth_element(central.begin(), middle, central.end());
  if (std::abs(*middle - expected_disparity) > 1.0F) {
    return 9;
  }
  if (stats.valid_fraction < 0.50F ||
      stats.searchable_valid_fraction < 0.70F || stats.total_ms <= 0.0 ||
      stats.match_ms <= 0.0) {
    return 10;
  }
  // The runtime control file switches algorithms without changing the native
  // geometry or reconstructing the camera/rectification pipeline.
  const auto control = std::filesystem::temp_directory_path() /
                       "nuvo-stereo-control-test.json";
  const auto write_control = [&](const char* algorithm, const int maximum,
                                 const int threads = 1) {
    std::ofstream stream(control, std::ios::trunc);
    stream << "{\"schema_version\":1,\"algorithm\":\"" << algorithm
           << "\",\"sgbm_mode\":\"3way\",\"min_disparity\":0,\"search_range\":128,"
              "\"max_disparity\":" << maximum << ",\"block_size\":9,"
              "\"uniqueness_ratio\":1,\"speckle_window_size\":30,"
              "\"speckle_range\":2,\"disparity_12_max_diff\":1,"
              "\"pre_filter_cap\":31,\"bm_pre_filter_size\":9,"
              "\"bm_texture_threshold\":10,\"specular_threshold\":256,"
              "\"median_filter_size\":0,"
              "\"opencv_threads\":" << threads << '}';
    stream.close();
  };
  write_control("bm", 96);
  depthd::CpuSgbmConfig full;
  full.working_width = width;
  full.working_height = height;
  full.working_disparities = 128;
  full.accepted_max_disparity_px = 128.0F;
  full.control_file = control.string();
  auto selectable = depthd::make_cpu_sgbm_native_backend(full);
  if (selectable->name() != "opencv_bm_cpu" ||
      selectable->metadata().grid.width != width ||
      selectable->metadata().grid.height != height ||
      selectable->metadata().confidence_model !=
          depthd::ConfidenceModel::kBinaryBmSupportV1 ||
      selectable->metadata().accepted_max_disparity_px != 96.0F) return 11;
  const auto initial_state = selectable->configuration_state();
  if (initial_state.generation != 2U || initial_state.applied_revision.size() != 64U ||
      initial_state.requested_revision != initial_state.applied_revision ||
      !initial_state.rejection_error.empty()) return 15;
  const auto full_metadata = selectable->metadata();
  std::vector<float> full_disparity(static_cast<std::size_t>(width * height));
  std::vector<std::uint8_t> full_confidence(full_disparity.size());
  std::vector<std::uint8_t> full_validity(full_disparity.size());
  const depthd::MutableDisparityProductsView full_output{
      {full_disparity.data(), full_metadata.grid, width},
      {full_confidence.data(), full_metadata.grid, width},
      {full_validity.data(), full_metadata.grid, width}};
  depthd::StereoBackendStats bm_stats;
  selectable->process_native(left_view, right_view, full_output, bm_stats);
  if (bm_stats.valid_fraction < 0.20F ||
      !std::isfinite(full_disparity[200U * width + 300U]) ||
      std::abs(full_disparity[200U * width + 300U] -
               expected_disparity) > 1.0F) return 12;
  write_control("sgbm", 128);
  const auto observed_time = std::filesystem::last_write_time(control);
  std::filesystem::last_write_time(control, observed_time +
      std::chrono::seconds(1));
  selectable->refresh_configuration();
  if (selectable->name() != "opencv_sgbm_cpu" ||
      selectable->metadata().accepted_max_disparity_px != 128.0F) return 13;
  const auto changed_state = selectable->configuration_state();
  if (changed_state.generation != initial_state.generation + 1U ||
      changed_state.applied_revision == initial_state.applied_revision ||
      changed_state.applied_revision != changed_state.requested_revision) return 16;
  // Changing serialization alone acknowledges the revision but does not rebuild
  // effective controls or advance the processing configuration epoch.
  { std::ofstream stream(control, std::ios::app); stream << "\n "; }
  std::filesystem::last_write_time(control, observed_time + std::chrono::seconds(2));
  selectable->refresh_configuration();
  const auto equal_state = selectable->configuration_state();
  if (changed_state.effective_revision == initial_state.effective_revision ||
      equal_state.effective_revision != changed_state.effective_revision ||
      equal_state.effective_revision.size() != 64U) return 20;
  if (equal_state.generation != changed_state.generation ||
      equal_state.applied_revision == changed_state.applied_revision ||
      equal_state.applied_revision != equal_state.requested_revision ||
      !equal_state.rejection_error.empty()) return 17;
  write_control("bm", 200);
  std::filesystem::last_write_time(control, observed_time +
      std::chrono::seconds(3));
  selectable->refresh_configuration();
  if (selectable->name() != "opencv_sgbm_cpu" ||
      selectable->metadata().accepted_max_disparity_px != 128.0F) return 14;
  const auto rejected_state = selectable->configuration_state();
  if (rejected_state.generation != equal_state.generation ||
      rejected_state.applied_revision != equal_state.applied_revision ||
      rejected_state.requested_revision == rejected_state.applied_revision ||
      rejected_state.rejection_error.empty()) return 18;
  // A malformed request is also rejected without disturbing a usable matcher.
  { std::ofstream stream(control, std::ios::trunc); stream << "invalid JSON"; }
  std::filesystem::last_write_time(control, observed_time + std::chrono::seconds(4));
  selectable->refresh_configuration();
  if (selectable->configuration_state().generation != equal_state.generation ||
      selectable->configuration_state().applied_revision != equal_state.applied_revision ||
      selectable->configuration_state().rejection_error.empty()) return 19;
  std::filesystem::remove(control);
  selectable->refresh_configuration();
  if (!selectable->configuration_state().rejection_error.empty()) return 34;
  selectable->process_native(left_view,right_view,full_output,bm_stats);
  write_control("sgbm", 128);
  std::filesystem::last_write_time(control, observed_time + std::chrono::seconds(5));
  selectable->refresh_configuration();
  if (selectable->configuration_state().generation != equal_state.generation ||
      !selectable->configuration_state().rejection_error.empty()) return 20;
  // A dormant BM-only control does not change an active SGBM matcher.
  { std::ifstream stream(control); std::string bytes((std::istreambuf_iterator<char>(stream)), {});
    const auto key = bytes.find("\"bm_texture_threshold\":10");
    if (key == std::string::npos) return 21;
    bytes.replace(key, std::string("\"bm_texture_threshold\":10").size(),
                  "\"bm_texture_threshold\":11");
    std::ofstream output(control, std::ios::trunc); output << bytes;
  }
  std::filesystem::last_write_time(control, observed_time + std::chrono::seconds(6));
  selectable->refresh_configuration();
  if (selectable->configuration_state().generation != equal_state.generation ||
      !selectable->configuration_state().rejection_error.empty()) return 22;

  // A private color preview rectifier shares OpenCV's process-global thread
  // count with SGBM. Compute guards permit simultaneous readers; live thread
  // changes must wait for an in-flight operation before changing that count.
  depthd::RectificationMap preview_map;
  preview_map.width = width;
  preview_map.height = height;
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      preview_map.source_x.push_back(static_cast<float>(x));
      preview_map.source_y.push_back(static_cast<float>(y));
    }
  }
  depthd::RectificationBackendConfig preview_config;
  preview_config.input_width = preview_config.output_width = width;
  preview_config.input_height = preview_config.output_height = height;
  depthd::RectificationBackendRegistry registry;
  depthd::register_opencv_rectification_backend(registry);
  auto preview = registry.create("cpu_opencv", "", false, preview_config,
                                 {preview_map, preview_map});
  std::vector<std::uint8_t> preview_input(static_cast<std::size_t>(width) * height * 3U, 53U);
  auto preview_output = preview_input;
  std::atomic<std::uint64_t> previews_completed{};
  std::atomic<bool> preview_correct{true};
  std::jthread preview_worker([&](const std::stop_token stop) {
    while (!stop.stop_requested()) {
      depthd::RectificationStats preview_stats;
      preview->rectify(depthd::RectificationCamera::kLeft,
          {preview_input.data(), width, height, width * 3U, depthd::ImageEncoding::kRgb8},
          {preview_output.data(), width, height, width * 3U, depthd::ImageEncoding::kRgb8},
          preview_stats);
      if (preview_output != preview_input) preview_correct = false;
      ++previews_completed;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  auto simultaneous_compute = depthd::opencv_execution::compute_guard();
  const auto preview_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (previews_completed == 0U && std::chrono::steady_clock::now() < preview_deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  if (previews_completed == 0U) return 23;

  write_control("sgbm", 128, 2);
  std::filesystem::last_write_time(control, observed_time + std::chrono::seconds(7));
  std::promise<void> writer_started;
  auto started = writer_started.get_future();
  auto update = std::async(std::launch::async, [&] {
    writer_started.set_value();
    selectable->refresh_configuration();
  });
  started.wait();
  const auto writer_blocked = update.wait_for(std::chrono::milliseconds(30)) ==
                              std::future_status::timeout;
  simultaneous_compute.unlock();
  update.get();
  if (!writer_blocked) return 24;
  for (const int threads : {2, 1, 2}) {
    write_control("sgbm", 128, threads);
    const auto tick = threads == 1 ? 8 : 9;
    std::filesystem::last_write_time(control, observed_time + std::chrono::seconds(tick));
    selectable->refresh_configuration();
    {
      const auto execution = depthd::opencv_execution::compute_guard();
      if (cv::getNumThreads() != threads) return 25;
    }
    const auto before = previews_completed.load();
    selectable->process_native(left_view, right_view, full_output, bm_stats);
    if (previews_completed <= before || !preview_correct ||
        !selectable->configuration_state().rejection_error.empty()) return 26;
  }
  preview_worker.request_stop();
  preview_worker.join();
  // Full-grid gray views alias immutable padded input only for this call.
  // Colour conversion, resize scratch, and lazy compatibility storage must
  // remain independent when one backend alternates these paths.
  cv::Mat color_left, color_right;
  cv::cvtColor(left, color_left, cv::COLOR_GRAY2BGR);
  cv::cvtColor(right, color_right, cv::COLOR_GRAY2BGR);
  const auto saved_left = left.clone(), saved_right = right.clone();
  for (bool half : {false, true}) {
    auto mixed_config = full;
    mixed_config.control_file.clear();
    mixed_config.opencv_threads = 2;
    if (half) { mixed_config.working_width = width / 2; mixed_config.working_height = height / 2; }
    auto mixed = depthd::make_cpu_sgbm_native_backend(mixed_config);
    const auto grid = mixed->metadata().grid;
    std::vector<float> disparity(grid.width * grid.height);
    std::vector<std::uint8_t> confidence(disparity.size()), validity(disparity.size());
    const depthd::MutableDisparityProductsView output{
        {disparity.data(), grid, grid.width}, {confidence.data(), grid, grid.width}, {validity.data(), grid, grid.width}};
    mixed->process_native(left_view,right_view,output,bm_stats);
    const auto baseline = disparity; const auto baseline_validity = validity;
    const depthd::ImageView color_l{color_left.data,width,height,color_left.step,depthd::ImageEncoding::kBgr8};
    const depthd::ImageView color_r{color_right.data,width,height,color_right.step,depthd::ImageEncoding::kBgr8};
    mixed->process_native(color_l,color_r,output,bm_stats);
    mixed->process_native(left_view,right_view,output,bm_stats);
    if (validity != baseline_validity) return 28;
    for (std::size_t index = 0; index < disparity.size(); ++index)
      if (!(disparity[index] == baseline[index] || (std::isnan(disparity[index]) && std::isnan(baseline[index])))) return 29;
    if (cv::norm(left,saved_left,cv::NORM_INF) != 0 || cv::norm(right,saved_right,cv::NORM_INF) != 0) return 30;
  }
  // Image-only workers keep matching provenance without allocating a matcher
  // or changing the process-wide OpenCV thread count.
  auto metadata_config = full;
  metadata_config.control_file.clear();
  metadata_config.opencv_threads = 1;
  const auto prior_threads = cv::getNumThreads();
  const auto image_backend = depthd::make_cpu_sgbm_metadata_backend(metadata_config);
  if (cv::getNumThreads() != prior_threads) return 31;
  const auto matching_backend = depthd::make_cpu_sgbm_native_backend(metadata_config);
  const auto revision = matching_backend->configuration_state().effective_revision;
  for (int read = 0; read < 100; ++read) {
    if (image_backend->configuration_state().effective_revision != revision ||
        image_backend->metadata().valid_roi.width != matching_backend->metadata().valid_roi.width) return 32;
  }
  bool image_matching_rejected = false;
  try { image_backend->process_native(left_view, right_view, full_output, bm_stats); }
  catch (const std::logic_error&) { image_matching_rejected = true; }
  if (!image_matching_rejected) return 33;
  {
    auto hh_overflow = full;
    hh_overflow.control_file.clear();
    hh_overflow.algorithm = depthd::CpuSgbmConfig::Algorithm::kSgbm;
    hh_overflow.sgbm_mode = "hh";
    hh_overflow.working_width = 728;
    hh_overflow.working_height = 544;
    hh_overflow.input_width = 728;
    hh_overflow.input_height = 544;
    hh_overflow.working_disparities = 128;
    hh_overflow.accepted_max_disparity_px = 128.0F;
    bool rejected_hh = false;
    try { (void)depthd::make_cpu_sgbm_native_backend(hh_overflow); }
    catch (const std::invalid_argument&) { rejected_hh = true; }
    if (!rejected_hh) return 35;
    hh_overflow.algorithm = depthd::CpuSgbmConfig::Algorithm::kBm;
    const auto bm_with_dormant_hh = depthd::make_cpu_sgbm_native_backend(hh_overflow);
    if (!bm_with_dormant_hh) return 36;
  }

  // Verify ROI-cropped invalid-ignoring median filter: a foreground step edge
  // (80 px) adjacent to 12 invalid (-16) pixels and 3 background (10 px)
  // pixels in a 5x5 window must retain 80 px (never pulled down by -16
  // sentinels), and invalid center pixels must remain -16.
  {
    constexpr std::uint32_t mw = 16U, mh = 16U;
    std::vector<std::int16_t> src(mw * mh, -16);
    std::vector<std::int16_t> dst(mw * mh, 0);
    // In a 5x5 window centered at (8, 8): 12 pixels are -16 (invalid),
    // 3 pixels are 10*16 (background), and 10 pixels (including center) are 80*16.
    int count_fg = 0, count_bg = 0;
    for (int dy = -2; dy <= 2; ++dy) {
      for (int dx = -2; dx <= 2; ++dx) {
        const std::size_t idx =
            static_cast<std::size_t>(8 + dy) * mw + static_cast<std::size_t>(8 + dx);
        if (dx == 0 && dy == 0) {
          src[idx] = 80 * 16;
          ++count_fg;
        } else if (count_fg < 10) {
          src[idx] = 80 * 16;
          ++count_fg;
        } else if (count_bg < 3) {
          src[idx] = 10 * 16;
          ++count_bg;
        } else {
          src[idx] = -16;
        }
      }
    }
    depthd::filter_disparity_median_invalid_ignoring(
        src.data(), mw, dst.data(), mw, mw, mh, {2U, 2U, 12U, 12U}, 5, 0.0F,
        128.0F);
    if (dst[8U * mw + 8U] != 80 * 16) return 37;
    // Invalid center pixel inside ROI must remain -16 untouched.
    if (dst[3U * mw + 3U] != -16) return 38;

    // Bit-exact parity test of 8-wide SIMD Batcher sorting-network median
    // against reference scalar insertion-sort across 3x3 and 5x5, non-8-aligned
    // ROIs, borders, all-invalid blocks, all-valid blocks, and mixed blocks.
    std::uint32_t rng = 0xC0FFEE12U;
    const auto next_u32 = [&]() noexcept -> std::uint32_t {
      rng ^= rng << 13U;
      rng ^= rng >> 17U;
      rng ^= rng << 5U;
      return rng;
    };
    constexpr std::uint32_t rw = 73U, rh = 31U;
    const depthd::RegionU32 roi{5U, 3U, 61U, 23U};
    for (const int ksize : {3, 5}) {
      for (const int invalid_pct : {0, 15, 50, 85, 100}) {
        std::vector<std::int16_t> rsrc(rw * rh, -999);
        for (std::size_t i = 0; i < rsrc.size(); ++i) {
          const int roll = static_cast<int>(next_u32() % 100U);
          if (roll < invalid_pct) {
            constexpr std::array<std::int16_t, 5> invs{-32768, -16, -1, 2048,
                                                       32767};
            rsrc[i] = invs[next_u32() % invs.size()];
          } else {
            rsrc[i] = static_cast<std::int16_t>(next_u32() % 2048U);
          }
        }
        std::vector<std::int16_t> fast_dst(rw * rh, 12345);
        std::vector<std::int16_t> ref_dst = fast_dst;
        depthd::filter_disparity_median_invalid_ignoring(
            rsrc.data(), rw, fast_dst.data(), rw, rw, rh, roi, ksize, 0.0F,
            128.0F);
        const int rad = ksize / 2;
        const int x0 = static_cast<int>(roi.x);
        const int x1 = static_cast<int>(roi.x + roi.width);
        const int y0 = static_cast<int>(roi.y);
        const int y1 = static_cast<int>(roi.y + roi.height);
        const auto valid_f = [](const std::int16_t v) {
          const float px = static_cast<float>(v) / 16.0F;
          return px >= 0.0F && px < 128.0F;
        };
        for (int y = y0; y < y1; ++y) {
          for (int x = x0; x < x1; ++x) {
            const std::int16_t c =
                rsrc[static_cast<std::size_t>(y) * rw +
                     static_cast<std::size_t>(x)];
            if (!valid_f(c)) {
              ref_dst[static_cast<std::size_t>(y) * rw +
                      static_cast<std::size_t>(x)] = c;
              continue;
            }
            std::vector<std::int16_t> vals;
            for (int ny = std::max(y0, y - rad); ny <= std::min(y1 - 1, y + rad);
                 ++ny) {
              for (int nx = std::max(x0, x - rad);
                   nx <= std::min(x1 - 1, x + rad); ++nx) {
                const std::int16_t cand =
                    rsrc[static_cast<std::size_t>(ny) * rw +
                         static_cast<std::size_t>(nx)];
                if (valid_f(cand)) vals.push_back(cand);
              }
            }
            std::sort(vals.begin(), vals.end());
            ref_dst[static_cast<std::size_t>(y) * rw +
                    static_cast<std::size_t>(x)] = vals[vals.size() / 2U];
          }
        }
        if (fast_dst != ref_dst) return 39;
      }
    }
  }

  // Exhaustive all-int16_t (-32768..32767) 0-ULP parity test of fused L1 LUT
  // against reference disparity classification + convert_disparity_to_depth
  // across working_min_disparity in {-16, 0, 12} and cx_L == cx_R / cx_L != cx_R.
  {
    constexpr std::uint32_t gw = 256U, gh = 256U;  // 65,536 pixels = all int16_t!
    const auto grid = depthd::make_reference_grid(gw, gh);
    const auto cal_id = depthd::calibration_identity_from_sha256(
        "8adf4c8103f1fb7f2811a7d483669cc99c8c7132902700ebb3fd464d19158cf2");
    for (const std::int32_t min_disp : {-16, 0, 12}) {
      for (const double cx_diff : {0.0, 7.5}) {
        const std::array<double, 12> left_proj{
            441.79166212, 0.0, 128.0, 0.0,
            0.0,          441.79166212, 128.0, 0.0,
            0.0,          0.0, 1.0,   0.0};
        const std::array<double, 12> right_proj{
            441.79166212, 0.0, 128.0 + cx_diff, -441.79166212 * 0.09969375,
            0.0,          441.79166212, 128.0, 0.0,
            0.0,          0.0, 1.0,   0.0};
        const auto cal_view = depthd::make_rectified_calibration(
            cal_id, depthd::CalibrationAuthority::kUserValidated, grid,
            left_proj, right_proj);

        depthd::CpuSgbmConfig cfg;
        cfg.input_width = cfg.working_width = gw;
        cfg.input_height = cfg.working_height = gh;
        cfg.working_min_disparity = min_disp;
        cfg.working_disparities = 128;
        cfg.accepted_min_disparity_px = static_cast<float>(min_disp) + 1.5F;
        cfg.accepted_max_disparity_px =
            static_cast<float>(min_disp + 128) - 2.25F;
        cfg.specular_threshold = 250;
        cfg.median_filter_size = 0;

        depthd::DisparityMetadata meta{};
        meta.grid = grid;
        meta.valid_roi = {4U, 2U, gw - 8U, gh - 4U};
        meta.accepted_min_disparity_px = cfg.accepted_min_disparity_px;
        meta.accepted_max_disparity_px = cfg.accepted_max_disparity_px;
        meta.algorithmic_quantization_px = 1.0F / 16.0F;
        meta.confidence_model = depthd::ConfidenceModel::kBinarySgbmSupportV1;

        std::vector<std::int16_t> fixed_in(gw * gh);
        std::vector<std::uint8_t> luma(gw * gh, 100U);
        for (std::uint32_t i = 0; i < gw * gh; ++i) {
          fixed_in[i] = static_cast<std::int16_t>(
              static_cast<std::int32_t>(i) - 32768);
          if (i % 97U == 0U) luma[i] = 252U;  // Exercise specular pre-masking!
        }

        // Compute reference outputs before fixed_in is pre-masked in-place.
        std::vector<float> ref_disp(
            gw * gh, std::numeric_limits<float>::quiet_NaN());
        std::vector<std::uint8_t> ref_conf(gw * gh, 0U);
        std::vector<std::uint8_t> ref_disp_val(
            gw * gh, static_cast<std::uint8_t>(depthd::ValidityCode::kOutsideRoi));
        for (std::uint32_t y = meta.valid_roi.y;
             y < meta.valid_roi.y + meta.valid_roi.height; ++y) {
          for (std::uint32_t x = meta.valid_roi.x;
               x < meta.valid_roi.x + meta.valid_roi.width; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * gw + x;
            const float px = static_cast<float>(fixed_in[idx]) / 16.0F;
            const auto cls =
                px < meta.accepted_min_disparity_px
                    ? depthd::ValidityCode::kInconsistent
                    : px >= meta.accepted_max_disparity_px
                          ? depthd::ValidityCode::kOutsideDisparityRange
                          : luma[idx] >= cfg.specular_threshold
                                ? depthd::ValidityCode::kInconsistent
                                : depthd::ValidityCode::kValid;
            if (cls == depthd::ValidityCode::kValid) {
              ref_disp[idx] = px;
              ref_conf[idx] = 255U;
            }
            ref_disp_val[idx] = static_cast<std::uint8_t>(cls);
          }
        }
        depthd::DepthConversionOptions depth_opts{};
        depth_opts.minimum_depth_m = 0.45F;
        depth_opts.maximum_depth_m = 12.0F;
        std::vector<float> ref_depth(gw * gh);
        std::vector<std::uint8_t> ref_depth_val(gw * gh);
        const auto ref_stats = depthd::convert_disparity_to_depth(
            {ref_disp.data(), grid, gw}, {ref_disp_val.data(), grid, gw},
            cal_view, depth_opts, {ref_depth.data(), grid, gw},
            {ref_depth_val.data(), grid, gw});

        std::vector<float> got_disp(gw * gh);
        std::vector<std::uint8_t> got_conf(gw * gh);
        std::vector<float> got_depth(gw * gh);
        std::vector<std::uint8_t> got_val(gw * gh);
        depthd::DepthConversionStats got_stats{};
        depthd::FusedStereoDepthRequest req{};
        req.products = depthd::ipc_v2::kMatcherProducts;
        req.calibration = &cal_view;
        req.depth_options = depth_opts;
        req.disparity = {got_disp.data(), grid, gw};
        req.confidence = {got_conf.data(), grid, gw};
        req.depth_m = {got_depth.data(), grid, gw};
        req.validity = {got_val.data(), grid, gw};
        req.depth_stats = &got_stats;
        std::size_t valid_disp_count{};
        if (!depthd::classify_and_convert_fixed_disparity(
                fixed_in.data(), gw, luma.data(), gw, cfg, meta, req,
                valid_disp_count)) {
          return 39;
        }

        if (got_conf != ref_conf || got_val != ref_depth_val) return 40;
        if (got_stats.pixel_count != ref_stats.pixel_count ||
            got_stats.valid_count != ref_stats.valid_count ||
            got_stats.invalid_input_count != ref_stats.invalid_input_count ||
            got_stats.nonfinite_count != ref_stats.nonfinite_count ||
            got_stats.reprojection_failure_count !=
                ref_stats.reprojection_failure_count ||
            got_stats.outside_depth_range_count !=
                ref_stats.outside_depth_range_count) {
          return 41;
        }
        for (std::size_t i = 0; i < gw * gh; ++i) {
          const bool disp_match =
              (std::isnan(got_disp[i]) && std::isnan(ref_disp[i])) ||
              std::memcmp(&got_disp[i], &ref_disp[i], sizeof(float)) == 0;
          const bool depth_match =
              (std::isnan(got_depth[i]) && std::isnan(ref_depth[i])) ||
              std::memcmp(&got_depth[i], &ref_depth[i], sizeof(float)) == 0;
          if (!disp_match || !depth_match) return 42;
        }
      }
    }
  }

  // Verify 8-bit CS-Census SGM matcher: bit-exact SIMD vs. C++20 reference
  // parity across eps={0,1,2}, 3way/hh, threads={1,2}, positive/negative/D=16
  // disparities, non-multiple-of-16 grids, and padded input strides, plus
  // runtime hot-reload, dormant-field normalization, and 64M hh memory bounds.
  {
    constexpr int pw = 100;  // 100 % 16 != 0 and 100 % 8 != 0 (tests scalar tails!)
    constexpr int ph = 52;
    cv::Mat p_left_pad(ph, pw + 17, CV_8UC1);
    cv::Mat p_right_pad(ph, pw + 23, CV_8UC1);
    cv::RNG prng(20261223);
    prng.fill(p_left_pad, cv::RNG::UNIFORM, 0, 256);
    prng.fill(p_right_pad, cv::RNG::UNIFORM, 0, 256);
    const cv::Mat p_left = p_left_pad(cv::Rect(3, 0, pw, ph));
    const cv::Mat p_right = p_right_pad(cv::Rect(5, 0, pw, ph));
    p_left(cv::Rect(12, 0, pw - 12, ph))
        .copyTo(p_right(cv::Rect(0, 0, pw - 12, ph)));

    struct ParityCase {
      int min_d;
      int num_d;
      const char* mode;
      int eps;
      int threads;
      int uniq;
      int lr_diff;
    };
    const ParityCase cases[] = {
        {0, 16, "3way", 0, 1, 0, 1},
        {0, 32, "3way", 1, 2, 0, 1},
        {0, 32, "3way", 2, 2, 3, 0},
        {0, 32, "3way", 1, 3, 7, 1},
        {0, 32, "3way", 1, 2, 100, 1},
        {8, 32, "3way", 1, 2, 5, 1},
        {8, 32, "3way", 0, 1, 0, -1},
        {-16, 32, "3way", 1, 2, 0, 1},
        {-16, 32, "3way", 1, 2, 5, 1},
    };
    for (const auto& tc : cases) {
      depthd::CpuSgbmConfig ccfg{};
      ccfg.algorithm = depthd::CpuSgbmConfig::Algorithm::kCensusSgm;
      ccfg.input_width = ccfg.working_width = static_cast<std::uint32_t>(pw);
      ccfg.input_height = ccfg.working_height = static_cast<std::uint32_t>(ph);
      ccfg.working_min_disparity = tc.min_d;
      ccfg.working_disparities = tc.num_d;
      ccfg.accepted_min_disparity_px = static_cast<float>(tc.min_d);
      ccfg.accepted_max_disparity_px = static_cast<float>(tc.min_d + tc.num_d);
      ccfg.sgbm_mode = tc.mode;
      ccfg.census_epsilon = tc.eps;
      ccfg.opencv_threads = tc.threads;
      ccfg.uniqueness_ratio = tc.uniq;
      ccfg.disparity_12_max_diff = tc.lr_diff;
      ccfg.speckle_window_size = 20;
      ccfg.speckle_range = 2;

      std::vector<std::int16_t> disp_simd(static_cast<std::size_t>(pw * ph), -999);
      std::vector<std::int16_t> disp_ref(static_cast<std::size_t>(pw * ph), -777);
      depthd::compute_census_sgm_disparity(
          p_left.ptr<std::uint8_t>(), p_left.step, p_right.ptr<std::uint8_t>(),
          p_right.step, disp_simd.data(), static_cast<std::size_t>(pw), ccfg,
          false);
      depthd::compute_census_sgm_disparity(
          p_left.ptr<std::uint8_t>(), p_left.step, p_right.ptr<std::uint8_t>(),
          p_right.step, disp_ref.data(), static_cast<std::size_t>(pw), ccfg,
          true);
      if (disp_simd != disp_ref) {
        return 43;
      }
    }

    // Accuracy, backend identity, metadata_only parity, and immutability on 728x544.
    for (const int uniq : {0, 3}) {
      auto cfull = full;
      cfull.control_file.clear();
      cfull.algorithm = depthd::CpuSgbmConfig::Algorithm::kCensusSgm;
      cfull.sgbm_mode = "3way";
      cfull.opencv_threads = 2;
      cfull.uniqueness_ratio = uniq;
      auto c_backend = depthd::make_cpu_sgbm_native_backend(cfull);
      auto c_meta_only = depthd::make_cpu_sgbm_metadata_backend(cfull);
      if (c_backend->name() != "census_sgm_cpu" ||
          c_backend->metadata().confidence_model !=
              depthd::ConfidenceModel::kBinaryCensusSgmSupportV1 ||
          c_backend->metadata().valid_roi.x != 131U ||
          c_backend->metadata().valid_roi.y != 4U ||
          c_backend->configuration_state().effective_revision !=
              c_meta_only->configuration_state().effective_revision ||
          c_backend->metadata().valid_roi.width !=
              c_meta_only->metadata().valid_roi.width) {
        return 44;
      }
      depthd::StereoBackendStats c_stats{};
      c_backend->process_native(left_view, right_view, full_output, c_stats);
      if (c_stats.searchable_valid_fraction < 0.70F ||
          !std::isfinite(full_disparity[200U * width + 300U]) ||
          std::abs(full_disparity[200U * width + 300U] - expected_disparity) >
              0.5F ||
          cv::norm(left, saved_left, cv::NORM_INF) != 0 ||
          cv::norm(right, saved_right, cv::NORM_INF) != 0) {
        return 45;
      }
    }

    // Dormant census_* fields must never change SGBM or BM effective_revision.
    {
      auto sgbm_base = full;
      sgbm_base.control_file.clear();
      sgbm_base.algorithm = depthd::CpuSgbmConfig::Algorithm::kSgbm;
      auto sgbm_alt = sgbm_base;
      sgbm_alt.census_epsilon = 5;
      sgbm_alt.census_p1 = 15;
      sgbm_alt.census_p2 = 150;
      const auto b1 = depthd::make_cpu_sgbm_metadata_backend(sgbm_base);
      const auto b2 = depthd::make_cpu_sgbm_metadata_backend(sgbm_alt);
      if (b1->configuration_state().effective_revision !=
          b2->configuration_state().effective_revision) {
        return 46;
      }
    }

    // Bounds & hot-reload transitions: sgbm -> census_sgm (3way) -> sgbm.
    {
      for (const char* bad : {"standard", "hh4", "hh"}) {
        auto bad_mode = full;
        bad_mode.control_file.clear();
        bad_mode.algorithm = depthd::CpuSgbmConfig::Algorithm::kCensusSgm;
        bad_mode.sgbm_mode = bad;
        bool rejected = false;
        try { (void)depthd::make_cpu_sgbm_metadata_backend(bad_mode); }
        catch (const std::invalid_argument&) { rejected = true; }
        if (!rejected) return 47;
      }

      auto bad_p2 = full;
      bad_p2.control_file.clear();
      bad_p2.algorithm = depthd::CpuSgbmConfig::Algorithm::kCensusSgm;
      bad_p2.sgbm_mode = "3way";
      bad_p2.census_p2 = 200;
      bool rejected = false;
      try { (void)depthd::make_cpu_sgbm_metadata_backend(bad_p2); }
      catch (const std::invalid_argument&) { rejected = true; }
      if (!rejected) return 48;

      auto bad_sgbm_roi = full;
      bad_sgbm_roi.control_file.clear();
      bad_sgbm_roi.algorithm = depthd::CpuSgbmConfig::Algorithm::kSgbm;
      bad_sgbm_roi.block_size = 31;
      bad_sgbm_roi.working_min_disparity = 200;
      bad_sgbm_roi.working_disparities = 512;
      bad_sgbm_roi.accepted_min_disparity_px = 200.0F;
      bad_sgbm_roi.accepted_max_disparity_px = 712.0F;
      rejected = false;
      try { (void)depthd::make_cpu_sgbm_metadata_backend(bad_sgbm_roi); }
      catch (const std::invalid_argument&) { rejected = true; }
      if (!rejected) return 48;

      auto bad_roi = full;
      bad_roi.control_file.clear();
      bad_roi.algorithm = depthd::CpuSgbmConfig::Algorithm::kCensusSgm;
      bad_roi.sgbm_mode = "3way";
      bad_roi.working_min_disparity = 596;
      bad_roi.working_disparities = 128;
      bad_roi.accepted_min_disparity_px = 596.0F;
      bad_roi.accepted_max_disparity_px = 724.0F;
      rejected = false;
      try { (void)depthd::make_cpu_sgbm_metadata_backend(bad_roi); }
      catch (const std::invalid_argument&) { rejected = true; }
      if (!rejected) return 49;

      write_control("census_sgm", 128, 2);
      std::filesystem::last_write_time(
          control, std::filesystem::file_time_type::clock::now() +
                       std::chrono::seconds(20));
      selectable->refresh_configuration();
      if (selectable->name() != "census_sgm_cpu" ||
          !selectable->configuration_state().rejection_error.empty()) {
        return 50;
      }
      const auto gen_before_dormant =
          selectable->configuration_state().generation;
      const auto rev_before_dormant =
          selectable->configuration_state().effective_revision;
      {
        std::ifstream in(control);
        std::string txt((std::istreambuf_iterator<char>(in)), {});
        const auto pos = txt.find("\"block_size\":9");
        if (pos == std::string::npos) return 51;
        txt.replace(pos, std::string("\"block_size\":9").size(),
                    "\"block_size\":15");
        std::ofstream out(control, std::ios::trunc);
        out << txt;
      }
      std::filesystem::last_write_time(
          control, std::filesystem::file_time_type::clock::now() +
                       std::chrono::seconds(25));
      selectable->refresh_configuration();
      if (selectable->configuration_state().generation != gen_before_dormant ||
          selectable->configuration_state().effective_revision !=
              rev_before_dormant ||
          !selectable->configuration_state().rejection_error.empty()) {
        return 52;
      }
    }
  }

  std::filesystem::remove(control);
  return 0;
}
