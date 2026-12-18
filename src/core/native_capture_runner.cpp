#include "depthd/native_capture_runner.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace depthd {

namespace {
constexpr auto kCaptureWaitSlice = std::chrono::milliseconds(50);
}

bool preview_capture_aligned(const double preview_hz,
    const double matcher_hz, const bool matcher_due,
    const double image_hz, const bool image_due,
    const ipc_v2::ProductMask paired_products, const std::int64_t capture_time_ns,
    const std::int64_t matcher_next_ns, const std::int64_t image_next_ns) noexcept {
  if (!std::isfinite(preview_hz) || preview_hz <= 0.0) return false;
  if (paired_products != 0U) {
    const bool matcher = (paired_products & ipc_v2::kMatcherProducts) != 0U;
    const double raw_hz = matcher ? matcher_hz : image_hz;
    const bool due = matcher ? matcher_due : image_due;
    const auto next = matcher ? matcher_next_ns : image_next_ns;
    if (due) return true;
    if (preview_hz <= raw_hz) return false;
    // Leave enough time before the next requested raw capture for the
    // encoder's own cadence limiter. This reserves no extra raw capture and
    // never overrides the configured preview rate or demand ceiling.
    const auto period = static_cast<std::int64_t>(1'000'000'000.0 / preview_hz);
    const auto tolerance = std::min<std::int64_t>(period / 10, 2'000'000);
    return next > capture_time_ns && next - capture_time_ns >= period - tolerance;
  }
  if (preview_hz == matcher_hz) return matcher_due;
  if (preview_hz == image_hz) return image_due;
  return true;
}

std::int64_t NativeCaptureCadence::next_due_time_ns() const noexcept {
  if (!last_ || cadence_hz_ <= 0.0) return 0;
  const auto period = static_cast<std::int64_t>(1'000'000'000.0 / cadence_hz_);
  return last_->capture_time_ns + period - std::min<std::int64_t>(period / 10, 2'000'000);
}

bool NativeCaptureCadence::admit(const FrameSetIdentity& identity,
                                 const ipc_v2::ProductMask products,
                                 const double cadence_hz) {
  if (!std::isfinite(cadence_hz) || cadence_hz < 0.0 || cadence_hz > 60.0) {
    throw std::invalid_argument("raw capture cadence must be between 0 and 60 Hz");
  }
  // IPC's global demand generation also changes on preview-only churn. Raw
  // deadlines depend only on the raw request and capture scope.
  if (products_ != products || cadence_hz_ != cadence_hz ||
      (last_ && (last_->device_uuid != identity.device_uuid ||
                 last_->run_uuid != identity.run_uuid ||
                 last_->capture_epoch != identity.capture_epoch ||
                 last_->configuration_epoch != identity.configuration_epoch))) {
    last_.reset();
    products_ = products;
    cadence_hz_ = cadence_hz;
  }
  if (products == 0U || cadence_hz == 0.0) return false;
  if (last_ && identity.capture_time_ns > last_->capture_time_ns) {
    const auto period = static_cast<std::int64_t>(1'000'000'000.0 / cadence_hz);
    const auto tolerance = std::min<std::int64_t>(period / 10, 2'000'000);
    if (identity.capture_time_ns - last_->capture_time_ns + tolerance < period) return false;
  }
  last_ = identity;
  return true;
}

NativeCaptureRunner::NativeCaptureRunner(
    CaptureSource& capture, BoundedNativeScheduler& scheduler,
    const std::chrono::milliseconds pair_timeout,
    std::function<void()> before_capture, PrepareRequest prepare_request,
    SubmissionObserver submission_observer)
    : capture_(capture),
      scheduler_(scheduler),
      pair_timeout_(pair_timeout),
      before_capture_(std::move(before_capture)),
      prepare_request_(std::move(prepare_request)),
      submission_observer_(std::move(submission_observer)),
      started_at_(std::chrono::steady_clock::now()) {
  if (pair_timeout_.count() <= 0 || !prepare_request_) {
    throw std::invalid_argument("capture runner requires a timeout and factory");
  }
  producer_ = std::thread(&NativeCaptureRunner::producer_loop, this);
}

NativeCaptureRunner::~NativeCaptureRunner() noexcept { stop(); }

void NativeCaptureRunner::producer_loop() noexcept {
  try {
    while (!stop_requested_.load()) {
      if (before_capture_) {
        before_capture_();
      }
      const auto deadline = std::chrono::steady_clock::now() + pair_timeout_;
      std::optional<StereoPair> pair;
      while (!stop_requested_.load() && !pair) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) {
          throw std::runtime_error("timed out waiting for a stereo pair");
        }
        pair = capture_.wait_for_pair(std::min(kCaptureWaitSlice, remaining));
      }
      if (stop_requested_.load()) {
        break;
      }
      const auto pair_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count();
      last_capture_pair_at_ns_.store(std::max<std::int64_t>(1, pair_ns),
                                     std::memory_order_release);
      auto request = prepare_request_(std::move(*pair));
      if (!request) {
        continue;
      }
      if (stop_requested_.load()) {
        break;
      }
      const auto context = request->publication_context;
      const auto result = scheduler_.try_submit(std::move(*request));
      if (submission_observer_) submission_observer_(context, result);
      if (result == SubmitResult::kStopped && !stop_requested_.load()) {
        throw std::runtime_error("native scheduler rejected a capture pair");
      }
    }
  } catch (...) {
    std::lock_guard lock(failure_mutex_);
    failure_ = std::current_exception();
  }
}

void NativeCaptureRunner::rethrow_failure() {
  std::exception_ptr failure;
  {
    std::lock_guard lock(failure_mutex_);
    failure = failure_;
  }
  if (failure) {
    std::rethrow_exception(failure);
  }
  if (const auto detail = scheduler_.take_last_error(); !detail.empty()) {
    throw std::runtime_error("native processing failed: " + detail);
  }
}

std::shared_ptr<const FrameSetStorage> NativeCaptureRunner::next(
    const std::chrono::milliseconds timeout) {
  if (timeout.count() < 0) {
    throw std::invalid_argument("capture runner wait cannot be negative");
  }
  rethrow_failure();
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  do {
    const auto remaining = std::max(
        std::chrono::milliseconds(0),
        std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()));
    auto frame = scheduler_.wait_next(std::min(kCaptureWaitSlice, remaining));
    rethrow_failure();
    if (frame) {
      return frame;
    }
  } while (!stopped_ && std::chrono::steady_clock::now() < deadline);
  return {};
}

bool is_watchdog_healthy(
    const std::chrono::steady_clock::time_point started_at,
    const std::optional<std::chrono::steady_clock::time_point>
        last_capture_pair_at,
    const SchedulerLivenessSnapshot& scheduler,
    const std::chrono::steady_clock::time_point now,
    const std::chrono::milliseconds capture_timeout,
    const std::chrono::milliseconds worker_timeout) noexcept {
  const auto capture_reference = last_capture_pair_at.value_or(started_at);
  if (now - capture_reference > capture_timeout) {
    return false;
  }
  if (scheduler.oldest_pending_at &&
      now - *scheduler.oldest_pending_at > worker_timeout) {
    return false;
  }
  if (scheduler.oldest_active_at &&
      now - *scheduler.oldest_active_at > worker_timeout) {
    return false;
  }
  return true;
}

bool NativeCaptureRunner::watchdog_healthy(
    const std::chrono::steady_clock::time_point now) const noexcept {
  const auto last_ns =
      last_capture_pair_at_ns_.load(std::memory_order_acquire);
  std::optional<std::chrono::steady_clock::time_point> last_capture_pair_at;
  if (last_ns > 0) {
    last_capture_pair_at = std::chrono::steady_clock::time_point{
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds{last_ns})};
  }
  const auto capture_timeout =
      std::max<std::chrono::milliseconds>(std::chrono::seconds(3), pair_timeout_);
  return is_watchdog_healthy(started_at_, last_capture_pair_at,
                             scheduler_.liveness_snapshot(), now,
                             capture_timeout, std::chrono::seconds(3));
}

void NativeCaptureRunner::stop() noexcept {
  if (stopped_) {
    return;
  }
  stop_requested_.store(true);
  if (producer_.joinable()) {
    producer_.join();
  }
  scheduler_.stop();
  capture_.stop();
  clear_cpu_dmabuf_mapping_cache();
  stopped_ = true;
}

}  // namespace depthd
