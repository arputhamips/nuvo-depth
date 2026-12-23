#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace depthd {

// A non-owning description of one camera buffer plane. The lease on the
// containing frame, rather than this descriptor, controls the lifetime of the
// underlying request and dma-buf file descriptor.
struct CaptureBufferPlane {
  int fd{-1};
  std::uint64_t offset{};
  std::uint64_t length{};
  std::uint32_t stride_bytes{};
  // Stable only for one capture epoch. Platform adapters assign this from the
  // capture pool allocation, never from the recyclable descriptor number.
  std::uint64_t buffer_id{};
  // Bytes populated for this completed request. This can be smaller than the
  // allocation length and is required when copying optional chroma planes.
  std::uint64_t bytes_used{};
};

// Fixed-capacity inline plane list avoiding per-frame heap allocation for
// 1..3 plane capture formats (e.g. Gray8, RGB888, planar YUV420).
class CapturePlaneList final {
 public:
  static constexpr std::size_t kMaxPlanes = 3U;

  constexpr CapturePlaneList() noexcept = default;

  CapturePlaneList(const std::initializer_list<CaptureBufferPlane> init) {
    for (const auto& plane : init) {
      push_back(plane);
    }
  }

  CapturePlaneList& operator=(
      const std::initializer_list<CaptureBufferPlane> init) {
    clear();
    for (const auto& plane : init) {
      push_back(plane);
    }
    return *this;
  }

  [[nodiscard]] constexpr bool empty() const noexcept { return count_ == 0U; }
  [[nodiscard]] constexpr std::size_t size() const noexcept { return count_; }
  [[nodiscard]] static constexpr std::size_t max_size() noexcept {
    return kMaxPlanes;
  }

  constexpr void clear() noexcept { count_ = 0U; }

  constexpr void reserve(const std::size_t requested) const {
    if (requested > kMaxPlanes) {
      throw std::length_error(
          "capture buffer plane count exceeds 3-plane inline capacity");
    }
  }

  void push_back(const CaptureBufferPlane& plane) {
    if (count_ >= kMaxPlanes) {
      throw std::length_error(
          "capture buffer plane count exceeds 3-plane inline capacity");
    }
    planes_[count_++] = plane;
  }

  [[nodiscard]] CaptureBufferPlane& front() {
    if (count_ == 0U) {
      throw std::out_of_range("capture buffer plane list is empty");
    }
    return planes_[0];
  }
  [[nodiscard]] const CaptureBufferPlane& front() const {
    if (count_ == 0U) {
      throw std::out_of_range("capture buffer plane list is empty");
    }
    return planes_[0];
  }

  [[nodiscard]] CaptureBufferPlane& operator[](
      const std::size_t index) noexcept {
    return planes_[index];
  }
  [[nodiscard]] const CaptureBufferPlane& operator[](
      const std::size_t index) const noexcept {
    return planes_[index];
  }

  [[nodiscard]] CaptureBufferPlane* data() noexcept { return planes_.data(); }
  [[nodiscard]] const CaptureBufferPlane* data() const noexcept {
    return planes_.data();
  }

  [[nodiscard]] CaptureBufferPlane* begin() noexcept { return planes_.data(); }
  [[nodiscard]] CaptureBufferPlane* end() noexcept {
    return planes_.data() + count_;
  }
  [[nodiscard]] const CaptureBufferPlane* begin() const noexcept {
    return planes_.data();
  }
  [[nodiscard]] const CaptureBufferPlane* end() const noexcept {
    return planes_.data() + count_;
  }

 private:
  std::array<CaptureBufferPlane, kMaxPlanes> planes_{};
  std::uint8_t count_{0U};
};

inline void validate(const CaptureBufferPlane& plane) {
  if (plane.fd < 0) {
    throw std::invalid_argument("capture buffer plane has an invalid file descriptor");
  }
  if (plane.length == 0U) {
    throw std::invalid_argument("capture buffer plane length must be non-zero");
  }
  if (plane.offset >
      std::numeric_limits<std::uint64_t>::max() - plane.length) {
    throw std::invalid_argument("capture buffer plane byte range overflows");
  }
}

// Move-only ownership of a completed camera request. Releasing the lease
// returns that request to its capture backend exactly once. Destruction is
// noexcept so leases remain safe during error unwinding and shutdown.
class CaptureBufferLease final {
 public:
  using Release = std::function<void()>;
  using FastRelease = void (*)(void* context, void* handle) noexcept;

  CaptureBufferLease() = default;

  CaptureBufferLease(const std::uint64_t capture_epoch,
                     const std::uint64_t token, const FastRelease fast_release,
                     void* const context, void* const handle = nullptr)
      : capture_epoch_(capture_epoch),
        token_(token),
        fast_release_(fast_release),
        fast_context_(context),
        fast_handle_(handle) {
    if (capture_epoch_ == 0U) {
      throw std::invalid_argument("capture buffer lease epoch must be non-zero");
    }
    if (token_ == 0U) {
      throw std::invalid_argument("capture buffer lease token must be non-zero");
    }
    if (fast_release_ == nullptr) {
      throw std::invalid_argument(
          "capture buffer lease requires a release callback");
    }
  }

  CaptureBufferLease(const std::uint64_t capture_epoch,
                     const std::uint64_t token, Release release)
      : capture_epoch_(capture_epoch), token_(token), release_(std::move(release)) {
    if (capture_epoch_ == 0U) {
      throw std::invalid_argument("capture buffer lease epoch must be non-zero");
    }
    if (token_ == 0U) {
      throw std::invalid_argument("capture buffer lease token must be non-zero");
    }
    if (!release_) {
      throw std::invalid_argument("capture buffer lease requires a release callback");
    }
  }

  ~CaptureBufferLease() noexcept { reset(); }

  CaptureBufferLease(const CaptureBufferLease&) = delete;
  CaptureBufferLease& operator=(const CaptureBufferLease&) = delete;

  CaptureBufferLease(CaptureBufferLease&& other) noexcept
      : capture_epoch_(std::exchange(other.capture_epoch_, 0U)),
        token_(std::exchange(other.token_, 0U)),
        fast_release_(std::exchange(other.fast_release_, nullptr)),
        fast_context_(std::exchange(other.fast_context_, nullptr)),
        fast_handle_(std::exchange(other.fast_handle_, nullptr)),
        release_(std::move(other.release_)) {}

  CaptureBufferLease& operator=(CaptureBufferLease&& other) noexcept {
    if (this != &other) {
      reset();
      capture_epoch_ = std::exchange(other.capture_epoch_, 0U);
      token_ = std::exchange(other.token_, 0U);
      fast_release_ = std::exchange(other.fast_release_, nullptr);
      fast_context_ = std::exchange(other.fast_context_, nullptr);
      fast_handle_ = std::exchange(other.fast_handle_, nullptr);
      release_ = std::move(other.release_);
    }
    return *this;
  }

  [[nodiscard]] bool active() const noexcept {
    return fast_release_ != nullptr || static_cast<bool>(release_);
  }
  explicit operator bool() const noexcept { return active(); }

  [[nodiscard]] std::uint64_t capture_epoch() const noexcept {
    return capture_epoch_;
  }
  [[nodiscard]] std::uint64_t token() const noexcept { return token_; }

  // Explicitly share a read-only capture between bounded processing lanes.
  // The backend sees one release, after the last lane has dropped its views.
  [[nodiscard]] CaptureBufferLease share() {
    if (!active()) throw std::logic_error("cannot share an inactive capture lease");
    auto owner = std::make_shared<CaptureBufferLease>();
    const auto epoch = capture_epoch_;
    const auto token = token_;
    Release first = [owner] {};
    Release second = [owner] {};
    *owner = std::move(*this);
    *this = CaptureBufferLease(epoch, token, std::move(first));
    return CaptureBufferLease(epoch, token, std::move(second));
  }

  void reset() noexcept {
    const auto fast = std::exchange(fast_release_, nullptr);
    auto* const context = std::exchange(fast_context_, nullptr);
    auto* const handle = std::exchange(fast_handle_, nullptr);
    auto release = std::move(release_);
    capture_epoch_ = 0U;
    token_ = 0U;
    if (fast != nullptr) {
      fast(context, handle);
    } else if (release) {
      try {
        release();
      } catch (...) {
        // A camera backend must surface release failures through its own
        // diagnostics. A destructor may never terminate the process.
      }
    }
  }

 private:
  std::uint64_t capture_epoch_{};
  std::uint64_t token_{};
  FastRelease fast_release_{};
  void* fast_context_{};
  void* fast_handle_{};
  Release release_{};
};

}  // namespace depthd
