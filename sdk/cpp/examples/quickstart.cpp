#include <nuvo/client.hpp>

#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::atomic_bool g_stop{false};
std::atomic<nuvo::client::Source*> g_source{nullptr};

void handle_signal(int) noexcept {
  g_stop.store(true, std::memory_order_release);
  if (auto* source = g_source.load(std::memory_order_acquire)) {
    source->cancel();
  }
}

bool parse_int_in_range(std::string_view text, int& out) {
  char* end = nullptr;
  const std::string copy(text);
  const long value = std::strtol(copy.c_str(), &end, 10);
  if (end == copy.c_str() || *end != '\0' || value < 0 || value > 1000000) {
    return false;
  }
  out = static_cast<int>(value);
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  std::string socket_path = "/run/nuvo-depth/data.sock";
  int max_frames = 10;
  bool with_left_rectified = false;
  double hz = 10.0;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--socket" && i + 1 < argc) {
      socket_path = argv[++i];
    } else if (arg == "--frames" && i + 1 < argc) {
      if (!parse_int_in_range(argv[++i], max_frames)) {
        std::cerr << "Invalid --frames value (expected 0..1000000)\n";
        return 2;
      }
    } else if (arg == "--hz" && i + 1 < argc) {
      hz = std::strtod(argv[++i], nullptr);
      if (!std::isfinite(hz) || hz < 0.001 || hz > 60.0) {
        std::cerr << "Invalid --hz value (expected 0.001..60)\n";
        return 2;
      }
    } else if (arg == "--with-left-rectified") {
      with_left_rectified = true;
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: nuvo_depth_quickstart [--socket PATH] [--frames N] "
                   "[--hz RATE] [--with-left-rectified]\n"
                   "Requires read/write access to data.sock (nuvo-video group).\n";
      return 0;
    } else {
      std::cerr << "Unknown argument: " << arg << '\n';
      return 2;
    }
  }

  nuvo::client::Subscription subscription;
  subscription.products = {"depth", "validity"};
  if (with_left_rectified) subscription.products.emplace_back("left_rectified");
  subscription.cadence_hz = hz;
  subscription.delivery = "best_effort";

  try {
    auto source = nuvo::client::local_source(socket_path, subscription);
    g_source.store(source.get(), std::memory_order_release);
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    int received = 0;
    while (!g_stop.load(std::memory_order_acquire) &&
           (max_frames == 0 || received < max_frames)) {
      const auto frame = source->next();
      if (!frame) {
        if (source->finished() || g_stop.load(std::memory_order_acquire)) break;
        continue;
      }
      const auto clock = nuvo::client::local_clock_sample();
      const auto* depth = frame->find("depth");
      const auto* validity = frame->find("validity");
      if (!depth || !validity) continue;

      const auto width = static_cast<std::size_t>(depth->grid.width);
      const auto height = static_cast<std::size_t>(depth->grid.height);
      const auto center_index = (height / 2U) * width + (width / 2U);
      const bool center_valid =
          center_index < validity->bytes.size() &&
          std::to_integer<unsigned>(validity->bytes[center_index]) == 1U;
      const float center_z =
          (center_index + 1U) * 4U <= depth->bytes.size()
              ? nuvo::client::float32_le(depth->bytes.data() + center_index * 4U)
              : std::numeric_limits<float>::quiet_NaN();

      std::size_t valid_pixels = 0;
      for (const auto code : validity->bytes) {
        if (std::to_integer<unsigned>(code) == 1U) ++valid_pixels;
      }
      const double valid_pct =
          validity->bytes.empty()
              ? 0.0
              : 100.0 * static_cast<double>(valid_pixels) /
                    static_cast<double>(validity->bytes.size());

      std::cout << "seq=" << frame->identity.capture_sequence
                << " grid=" << width << 'x' << height
                << " auth=" << frame->calibration_authority
                << " sha256=" << frame->calibration_sha256.substr(0, 12)
                << " valid=" << valid_pct << '%';
      if (center_valid && std::isfinite(center_z)) {
        std::cout << " center_m=" << center_z;
      } else {
        std::cout << " center_m=nan";
      }
      if (frame->matching_geometry) {
        std::cout << " fx=" << frame->matching_geometry->left_projection[0]
                  << " baseline_m=" << frame->matching_geometry->baseline_m;
      }
      if (const auto* left = frame->find("left_rectified")) {
        std::cout << " left_rect=" << left->grid.width << 'x'
                  << left->grid.height;
      }
      std::cout << " boot_ns=" << clock.boottime_ns
                << " mono_ns=" << clock.monotonic_ns << '\n';
      ++received;
    }
    g_source.store(nullptr, std::memory_order_release);
    return g_stop.load(std::memory_order_acquire) ? 130 : 0;
  } catch (const std::exception& error) {
    g_source.store(nullptr, std::memory_order_release);
    std::cerr << "nuvo_depth_quickstart: " << error.what() << '\n';
    return 1;
  }
}
