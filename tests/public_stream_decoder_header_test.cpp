#include "nuvo/stream_decoder.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <span>
#include <stdexcept>
#include <utility>

int main() {
  try {
    // Raw 32-byte big-endian NUV1 header: major=1, minor=0, kind=5 (FrameSet),
    // flags=0, metadata_bytes=2 ("{}"), payload_bytes=4, stream_sequence=42.
    constexpr std::array<std::uint8_t, 38> frame{
        'N', 'U', 'V', '1', 0,   1,   0,   0,   0,   5,   0,   0,   0,
        0,   0,   2,   0,   0,   0,   0,   0,   0,   0,   4,   0,   0,
        0,   0,   0,   0,   0,   42,  '{', '}', 0xA, 0xB, 0xC, 0xD};

    nuvo::StreamDecoder decoder({1024U, 1024U});
    const auto span = std::as_bytes(std::span<const std::uint8_t>(frame));
    const auto consumed = decoder.feed(span);
    if (consumed != frame.size() || !decoder.ready()) {
      std::cerr << "public_stream_decoder_header_test: incomplete feed\n";
      return EXIT_FAILURE;
    }

    nuvo::StreamDecoder moved = std::move(decoder);
    if (!moved.ready()) {
      std::cerr << "public_stream_decoder_header_test: move lost ready state\n";
      return EXIT_FAILURE;
    }

    const auto msg = moved.take();
    if (msg.header.major != 1U || msg.header.minor != 0U ||
        msg.header.kind != nuvo::StreamMessageKind::kFrameSet ||
        msg.header.flags != 0U || msg.header.metadata_bytes != 2U ||
        msg.header.payload_bytes != 4U || msg.header.stream_sequence != 42U ||
        msg.metadata.size() != 2U || msg.payload.size() != 4U ||
        msg.wire_bytes() != 38U) {
      std::cerr << "public_stream_decoder_header_test: header/payload mismatch\n";
      return EXIT_FAILURE;
    }

    constexpr std::array<std::uint8_t, 32> bad_magic{'B', 'A', 'D', '1'};
    bool rejected = false;
    try {
      (void)moved.feed(std::as_bytes(std::span<const std::uint8_t>(bad_magic)));
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    if (!rejected) {
      std::cerr << "public_stream_decoder_header_test: bad magic accepted\n";
      return EXIT_FAILURE;
    }

    std::cout << "public_stream_decoder_header_test: pass\n";
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    std::cerr << "public_stream_decoder_header_test: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
