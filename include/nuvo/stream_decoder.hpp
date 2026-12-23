#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "nuvo/depth.h"

namespace nuvo {

inline constexpr std::uint16_t kStreamProtocolMajor = 1U;
inline constexpr std::uint16_t kStreamProtocolMinor = 0U;
inline constexpr std::uint32_t kDefaultMaximumMetadataBytes = 64U * 1024U;
inline constexpr std::uint64_t kDefaultMaximumPayloadBytes =
    64ULL * 1024ULL * 1024ULL;

enum class StreamMessageKind : std::uint16_t {
  kHello = 1,
  kCapabilities = 2,
  kSubscribe = 3,
  kSubscriptionAdmitted = 4,
  kFrameSet = 5,
  kGap = 6,
  kError = 7,
  kPing = 8,
  kPong = 9,
};

struct StreamLimits {
  std::uint32_t maximum_metadata_bytes{kDefaultMaximumMetadataBytes};
  std::uint64_t maximum_payload_bytes{kDefaultMaximumPayloadBytes};
};

struct StreamHeader {
  std::uint16_t major{kStreamProtocolMajor};
  std::uint16_t minor{kStreamProtocolMinor};
  StreamMessageKind kind{StreamMessageKind::kHello};
  std::uint16_t flags{0U};
  std::uint32_t metadata_bytes{0U};
  std::uint64_t payload_bytes{0U};
  std::uint64_t stream_sequence{0U};

  friend bool operator==(const StreamHeader&, const StreamHeader&) = default;
};

struct StreamMessage {
  StreamHeader header{};
  std::vector<std::byte> metadata;
  std::vector<std::byte> payload;

  [[nodiscard]] std::size_t wire_bytes() const noexcept {
    return 32U + metadata.size() + payload.size();
  }
};

// SDK-facing, allocation-bounded decoder for bytes already authenticated and
// decrypted by a host TLS implementation. Backed strictly by the exported C ABI
// so installed host consumers require no internal daemon headers.
class StreamDecoder final {
 public:
  explicit StreamDecoder(StreamLimits limits = {})
      : handle_(nuvo_stream_decoder_create(limits.maximum_metadata_bytes,
                                           limits.maximum_payload_bytes)) {
    if (handle_ == nullptr) {
      throw std::invalid_argument(
          "failed to create NuvoStream decoder; check configured byte limits");
    }
  }

  ~StreamDecoder() noexcept { nuvo_stream_decoder_destroy(handle_); }

  StreamDecoder(const StreamDecoder&) = delete;
  StreamDecoder& operator=(const StreamDecoder&) = delete;

  StreamDecoder(StreamDecoder&& other) noexcept
      : handle_(std::exchange(other.handle_, nullptr)) {}

  StreamDecoder& operator=(StreamDecoder&& other) noexcept {
    if (this != &other) {
      nuvo_stream_decoder_destroy(handle_);
      handle_ = std::exchange(other.handle_, nullptr);
    }
    return *this;
  }

  [[nodiscard]] std::size_t feed(std::span<const std::byte> bytes) {
    if (handle_ == nullptr) {
      throw std::logic_error("NuvoStream decoder has been moved from");
    }
    const auto consumed = nuvo_stream_decoder_feed(
        handle_, reinterpret_cast<const std::uint8_t*>(bytes.data()),
        bytes.size());
    const char* err = nuvo_stream_decoder_last_error(handle_);
    if (err != nullptr && err[0] != '\0') {
      throw std::invalid_argument(err);
    }
    return consumed;
  }

  [[nodiscard]] bool ready() const noexcept {
    return handle_ != nullptr && nuvo_stream_decoder_ready(handle_) != 0;
  }

  [[nodiscard]] StreamMessage take() {
    if (!ready()) {
      throw std::logic_error("NuvoStream message is not complete");
    }
    std::size_t meta_size{};
    const auto* meta_ptr = nuvo_stream_decoder_metadata(handle_, &meta_size);
    std::size_t payload_size{};
    const auto* payload_ptr =
        nuvo_stream_decoder_payload(handle_, &payload_size);

    StreamMessage result;
    result.header.major = nuvo_stream_decoder_version_major(handle_);
    result.header.minor = nuvo_stream_decoder_version_minor(handle_);
    result.header.kind =
        static_cast<StreamMessageKind>(nuvo_stream_decoder_kind(handle_));
    result.header.flags = nuvo_stream_decoder_flags(handle_);
    result.header.metadata_bytes = static_cast<std::uint32_t>(meta_size);
    result.header.payload_bytes = static_cast<std::uint64_t>(payload_size);
    result.header.stream_sequence = nuvo_stream_decoder_sequence(handle_);

    if (meta_ptr != nullptr && meta_size > 0U) {
      const auto* begin = reinterpret_cast<const std::byte*>(meta_ptr);
      result.metadata.assign(begin, begin + meta_size);
    }
    if (payload_ptr != nullptr && payload_size > 0U) {
      const auto* begin = reinterpret_cast<const std::byte*>(payload_ptr);
      result.payload.assign(begin, begin + payload_size);
    }
    nuvo_stream_decoder_reset(handle_);
    return result;
  }

  void reset() noexcept {
    if (handle_ != nullptr) {
      nuvo_stream_decoder_reset(handle_);
    }
  }

 private:
  nuvo_stream_decoder* handle_{nullptr};
};

}  // namespace nuvo
