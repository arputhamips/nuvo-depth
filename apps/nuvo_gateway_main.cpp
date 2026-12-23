#include <algorithm>
#include <deque>
#include <array>
#include <atomic>
#include <chrono>
#include <charconv>
#include <condition_variable>
#include <cmath>
#include <cstring>
#include <csignal>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <time.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <net/if.h>

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "depthd/local_frame_server.hpp"
#include "depthd/gateway.hpp"
#include "depthd/configuration_revision.hpp"
#if defined(DEPTHD_WITH_IMAGE_ENCODER)
#include "depthd/image_encoder.hpp"
#endif

namespace {

namespace net = boost::asio;
namespace ssl = net::ssl;
namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
using tcp = net::ip::tcp;

struct Arguments {
  std::string address{"0.0.0.0"};
  std::uint16_t port{7443U};
  std::filesystem::path certificate;
  std::filesystem::path private_key;
  std::filesystem::path token_file;
  std::filesystem::path web_root{"/usr/share/nuvo-depth/web"};
  std::filesystem::path status_file{"/run/nuvo-depth/status.json"};
  std::filesystem::path snapshot_file{
      "/run/nuvo-depth/snapshots/latest.nuv"};
  bool diagnostic_snapshot_fallback{};
  std::filesystem::path data_socket{depthd::ipc_v2::kDataSocketPath};
  std::filesystem::path encoded_file{
      "/run/nuvo-depth/snapshots/latest.nve"};
  std::filesystem::path encoding_config_file{
      "/etc/nuvo-depth/encoding.json"};
  std::filesystem::path stereo_control_file{
      "/etc/nuvo-depth/stereo.json"};
  std::filesystem::path exposure_control_file{
      "/etc/nuvo-depth/exposure.json"};
  std::filesystem::path transport_file{"/etc/nuvo-depth/transport.json"};
  std::filesystem::path calibration_state_root{"/var/lib/nuvo-depth"};
  std::filesystem::path calibration_tool{"/usr/lib/nuvo-depth/nuvo-calibration"};
  std::filesystem::path system_agent_socket{
      "/run/nuvo-system-agent.sock"};
  std::size_t maximum_sessions{16U};
  std::filesystem::path qualification_file{"/etc/nuvo-depth/gateway-qualification.json"};
  std::string engineering_interface;
  std::uint64_t engineering_byte_budget{64U * 1024U * 1024U};
  std::uint64_t wifi_byte_budget{8U * 1024U * 1024U};
};

std::atomic_bool stopping{};

[[nodiscard]] std::uint32_t number(const std::string_view value,
                                   const std::string_view option) {
  std::size_t used{};
  const auto parsed = std::stoul(std::string(value), &used, 10);
  if (used != value.size() || parsed == 0U || parsed > 65'535U) {
    throw std::invalid_argument(std::string(option) + " is out of range");
  }
  return static_cast<std::uint32_t>(parsed);
}

[[nodiscard]] Arguments arguments(const int argc, char** argv) {
  Arguments result;
  for (int index = 1; index < argc; index += 2) {
    if (index + 1 >= argc) {
      throw std::invalid_argument(std::string(argv[index]) +
                                  " requires a value");
    }
    const std::string_view option(argv[index]);
    const std::string_view value(argv[index + 1]);
    if (option == "--address") result.address = value;
    else if (option == "--port") result.port = static_cast<std::uint16_t>(number(value, option));
    else if (option == "--certificate") result.certificate = value;
    else if (option == "--private-key") result.private_key = value;
    else if (option == "--token-file") result.token_file = value;
    else if (option == "--web-root") result.web_root = value;
    else if (option == "--status-file") result.status_file = value;
    else if (option == "--snapshot-file") {
      result.snapshot_file = value;
      result.diagnostic_snapshot_fallback = true;
    }
    else if (option == "--data-socket") result.data_socket = value;
    else if (option == "--encoded-file") result.encoded_file = value;
    else if (option == "--encoding-config-file") result.encoding_config_file = value;
    else if (option == "--stereo-control-file") result.stereo_control_file = value;
    else if (option == "--exposure-control-file") result.exposure_control_file = value;
    else if (option == "--transport-file") result.transport_file = value;
    else if (option == "--calibration-state-root") result.calibration_state_root = value;
    else if (option == "--calibration-tool") result.calibration_tool = value;
    else if (option == "--system-agent-socket") result.system_agent_socket = value;
    else if (option == "--maximum-sessions") result.maximum_sessions = number(value, option);
    else if (option == "--qualification-file") result.qualification_file = value;
    else if (option == "--engineering-interface") result.engineering_interface = value;
    else if (option == "--engineering-byte-budget" || option == "--wifi-byte-budget") {
      std::size_t used{};
      const auto budget = std::stoull(std::string(value), &used);
      if (used != value.size() || budget == 0U ||
          budget > 1024ULL * 1024ULL * 1024ULL) {
        throw std::invalid_argument("engineering byte budget is out of range");
      }
      if (option == "--wifi-byte-budget") result.wifi_byte_budget = budget;
      else result.engineering_byte_budget = budget;
    }
    else throw std::invalid_argument("unknown option: " + std::string(option));
  }
  if (result.certificate.empty() || result.private_key.empty() ||
      result.token_file.empty() || result.maximum_sessions > 128U) {
    throw std::invalid_argument(
        "--certificate, --private-key, and --token-file are required");
  }
  if (result.engineering_interface.size() > 15U ||
      result.engineering_interface.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != std::string::npos) {
    throw std::invalid_argument("invalid engineering interface name");
  }
  return result;
}

[[nodiscard]] std::vector<unsigned char> read_file(
    const std::filesystem::path& path, const std::size_t maximum) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) throw std::runtime_error("cannot open " + path.string());
  const auto end = input.tellg();
  if (end < 0 || static_cast<std::uint64_t>(end) > maximum) {
    throw std::length_error("file exceeds configured response bound");
  }
  std::vector<unsigned char> result(static_cast<std::size_t>(end));
  input.seekg(0);
  input.read(reinterpret_cast<char*>(result.data()), end);
  if (!input) throw std::runtime_error("cannot read " + path.string());
  return result;
}

[[nodiscard]] std::string token(const std::filesystem::path& path) {
  const auto bytes = read_file(path, 4096U);
  std::string result(bytes.begin(), bytes.end());
  while (!result.empty() && (result.back() == '\r' || result.back() == '\n' ||
                             result.back() == ' ' || result.back() == '\t')) {
    result.pop_back();
  }
  if (result.size() < 32U || result.size() > 256U) {
    throw std::invalid_argument("claim token must contain 32 through 256 bytes");
  }
  return result;
}

[[nodiscard]] bool equal_secret(const std::string_view left,
                                const std::string_view right) {
  return left.size() == right.size() &&
         CRYPTO_memcmp(left.data(), right.data(), left.size()) == 0;
}

[[nodiscard]] std::string random_session() {
  unsigned char bytes[32]{};
  if (RAND_bytes(bytes, sizeof(bytes)) != 1) {
    throw std::runtime_error("secure random session generation failed");
  }
  constexpr char digits[] = "0123456789abcdef";
  std::string result;
  result.reserve(64U);
  for (const auto value : bytes) {
    result.push_back(digits[value >> 4U]);
    result.push_back(digits[value & 0x0fU]);
  }
  return result;
}

class Sessions {
 public:
  struct Created { std::string session; std::string csrf; };
  explicit Sessions(const std::size_t maximum) : maximum_(maximum) {}
  [[nodiscard]] std::optional<Created> create() {
    std::lock_guard lock(mutex_);
    prune_locked();
    if (values_.size() >= maximum_) return std::nullopt;
    Created value{random_session(), random_session()};
    values_.emplace(value.session,
                    Entry{value.csrf, std::chrono::steady_clock::now() +
                                          std::chrono::hours(12)});
    return value;
  }
  [[nodiscard]] bool contains(const std::string_view value) const {
    std::lock_guard lock(mutex_);
    prune_locked();
    return values_.contains(std::string(value));
  }
  void remove(const std::string& session) {
    std::lock_guard lock(mutex_);
    values_.erase(session);
  }
  [[nodiscard]] std::optional<std::string> csrf_for(
      const std::string_view session) const {
    std::lock_guard lock(mutex_);
    prune_locked();
    const auto found = values_.find(std::string(session));
    if (found == values_.end()) return std::nullopt;
    return found->second.csrf;
  }
  [[nodiscard]] bool valid_csrf(const std::string_view session,
                                const std::string_view csrf) const {
    std::lock_guard lock(mutex_);
    prune_locked();
    const auto found = values_.find(std::string(session));
    return found != values_.end() && equal_secret(found->second.csrf, csrf);
  }
 private:
  struct Entry {
    std::string csrf;
    std::chrono::steady_clock::time_point expires;
  };
  void prune_locked() const {
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(values_, [now](const auto& item) {
      return item.second.expires <= now;
    });
  }
  std::size_t maximum_;
  mutable std::mutex mutex_;
  mutable std::unordered_map<std::string, Entry> values_;
};

[[nodiscard]] std::string_view cookie_value(const std::string_view cookies,
                                            const std::string_view name) {
  auto remaining = cookies;
  while (!remaining.empty()) {
    const auto separator = remaining.find(';');
    auto item = remaining.substr(0, separator);
    while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) {
      item.remove_prefix(1U);
    }
    while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) {
      item.remove_suffix(1U);
    }
    const auto equals = item.find('=');
    if (equals != std::string_view::npos && item.substr(0, equals) == name) {
      return item.substr(equals + 1U);
    }
    if (separator == std::string_view::npos) break;
    remaining.remove_prefix(separator + 1U);
  }
  return {};
}

template <class Body>
void security_headers(http::response<Body>& response) {
  response.set(http::field::server, "nuvo-gateway/0.1");
  response.set("Content-Security-Policy",
               "default-src 'self'; script-src 'self'; style-src 'self'; "
               "img-src 'self' data:; connect-src 'self'; object-src 'none'; "
               "base-uri 'none'; frame-ancestors 'none'");
  response.set("Referrer-Policy", "no-referrer");
  response.set("X-Content-Type-Options", "nosniff");
  response.set("X-Frame-Options", "DENY");
  response.set("Cache-Control", "no-store");
}

using Response = http::response<http::vector_body<unsigned char>>;

[[nodiscard]] Response response(http::status status,
                                const std::string_view content_type,
                                std::vector<unsigned char> body,
                                const unsigned version) {
  Response result{status, version};
  security_headers(result);
  result.set(http::field::content_type, content_type);
  result.body() = std::move(body);
  result.content_length(result.body().size());
  result.keep_alive(false);
  return result;
}

[[nodiscard]] Response text_response(const http::status status,
                                     const std::string_view type,
                                     const std::string_view body,
                                     const unsigned version) {
  return response(status, type,
                  std::vector<unsigned char>(body.begin(), body.end()), version);
}

[[nodiscard]] bool authenticated(
    const http::request<http::string_body>& request, const std::string& claim,
    const Sessions& sessions) {
  const auto authorization = request[http::field::authorization];
  constexpr std::string_view bearer = "Bearer ";
  if (authorization.size() > bearer.size() &&
      std::string_view(authorization).starts_with(bearer) &&
      equal_secret(std::string_view(authorization).substr(bearer.size()), claim)) {
    return true;
  }
  return sessions.contains(cookie_value(request[http::field::cookie],
                                        "nuvo_session"));
}

[[nodiscard]] bool valid_origin(
    const http::request<http::string_body>& request) {
  const auto origin = request[http::field::origin];
  if (origin.empty()) return true;
  const auto host = request[http::field::host];
  return std::string_view(origin) == "https://" + std::string(host);
}

struct TransportPatch {
  std::optional<std::string> preference;
  std::optional<bool> wifi_enabled;
};

[[nodiscard]] depthd::gateway::TransportPreference preference_kind(const std::string& value) {
  using Preference = depthd::gateway::TransportPreference;
  if (value == "auto") return Preference::kAuto;
  if (value == "ethernet") return Preference::kEthernetPreferred;
  if (value == "usb") return Preference::kUsbPreferred;
  if (value == "both") return Preference::kBoth;
  if (value == "wifi") return Preference::kWifiOnly;
  if (value == "off") return Preference::kOff;
  throw std::invalid_argument("unknown transport preference");
}

using Json = nlohmann::json;

[[nodiscard]] Json parse_json(const std::string_view document) {
  std::vector<std::unordered_set<std::string>> key_stack;
  auto callback = [&](int, Json::parse_event_t event, Json& parsed) {
    if (event == Json::parse_event_t::object_start) {
      key_stack.emplace_back();
    } else if (event == Json::parse_event_t::object_end) {
      if (!key_stack.empty()) key_stack.pop_back();
    } else if (event == Json::parse_event_t::key) {
      if (!key_stack.empty() &&
          !key_stack.back().insert(parsed.get<std::string>()).second) {
        throw std::invalid_argument("duplicate JSON field");
      }
    }
    return true;
  };
  return Json::parse(document.begin(), document.end(), callback, true, false);
}

[[nodiscard]] std::string json_string_or(const Json& object, const char* key,
                                         std::string fallback = {}) {
  const auto it = object.find(key);
  if (it == object.end() || !it->is_string()) return fallback;
  return it->get<std::string>();
}

[[nodiscard]] std::uint64_t json_u64_or(const Json& object, const char* key,
                                        const std::uint64_t fallback = 0U) {
  const auto it = object.find(key);
  if (it == object.end()) return fallback;
  if (it->is_number_unsigned()) return it->get<std::uint64_t>();
  if (it->is_number_integer()) {
    const auto v = it->get<std::int64_t>();
    return v >= 0 ? static_cast<std::uint64_t>(v) : fallback;
  }
  return fallback;
}

[[nodiscard]] std::string json_scalar_text(const Json& object,
                                           const char* key) {
  const auto it = object.find(key);
  if (it == object.end()) return {};
  if (it->is_string()) return it->get<std::string>();
  if (it->is_number_unsigned()) return std::to_string(it->get<std::uint64_t>());
  if (it->is_number_integer()) return std::to_string(it->get<std::int64_t>());
  return {};
}

[[nodiscard]] TransportPatch parse_transport(const std::string_view body, const bool patch) {
  const auto document = parse_json(body);
  if (!document.is_object()) throw std::invalid_argument("invalid transport object");
  TransportPatch result;
  for (const auto& [key, value] : document.items()) {
    if (value.is_object() || value.is_array()) throw std::invalid_argument("invalid transport fields");
    if (key == "preference") {
      if (!value.is_string()) throw std::invalid_argument("preference must be string");
      result.preference = value.get<std::string>();
      (void)preference_kind(*result.preference);
    } else if (key == "wifi_enabled") {
      if (!value.is_boolean()) throw std::invalid_argument("wifi_enabled must be boolean");
      result.wifi_enabled = value.get<bool>();
    } else if (key == "schema_version" && !patch) {
      if (!value.is_number_integer() || value.get<std::int64_t>() != 1)
        throw std::invalid_argument("unsupported transport schema");
    } else {
      throw std::invalid_argument("unknown transport field");
    }
  }
  if ((!patch && !result.preference) || (patch && !result.preference && !result.wifi_enabled))
    throw std::invalid_argument("transport requires a preference or Wi-Fi setting");
  return result;
}

struct TransportPolicy {
  std::string preference{"auto"};
  std::optional<bool> wifi_enabled;
  bool valid{true};
  [[nodiscard]] bool wifi_permission() const {
    return wifi_enabled.value_or(preference == "auto" || preference == "wifi");
  }
  [[nodiscard]] bool permits(const depthd::gateway::TransportKind kind, const bool encoded = false) const {
    return valid && depthd::gateway::transport_permitted(preference_kind(preference), kind, wifi_enabled, encoded);
  }
  [[nodiscard]] std::string_view reason(const depthd::gateway::TransportKind kind, const bool encoded = false) const {
    if (!valid) return "invalid_transport_policy";
    if (preference == "off") return "all_products_off";
    if (permits(kind, encoded)) return "allowed";
    return kind == depthd::gateway::TransportKind::kWifi ? "wifi_disabled" : "wired_disabled";
  }
};

class TransportPolicyCache final {
 public:
  explicit TransportPolicyCache(std::filesystem::path path) : path_(std::move(path)) {}
  [[nodiscard]] TransportPolicy get(const bool force = false) {
    std::lock_guard lock(mutex_);
    const auto now = std::chrono::steady_clock::now();
    if (!force && now < next_check_) return policy_;
    next_check_ = now + std::chrono::milliseconds(250);
    try {
      const auto exists = std::filesystem::exists(path_);
      const auto modified = exists ? std::optional(std::filesystem::last_write_time(path_)) : std::nullopt;
      if (initialized_ && exists == existed_ && modified == modified_) return policy_;
      TransportPolicy updated;
      if (exists) {
        const auto bytes = read_file(path_, 4096U);
        const auto fields = parse_transport(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), false);
        updated.preference = *fields.preference;
        updated.wifi_enabled = fields.wifi_enabled;
      }
      policy_ = std::move(updated); existed_ = exists; modified_ = modified;
    } catch (...) {
      policy_ = {"off", false, false};
      // Retry failed reads/parses at the bounded refresh cadence.
      initialized_ = false;
      return policy_;
    }
    initialized_ = true;
    return policy_;
  }
 private:
  std::filesystem::path path_;
  std::mutex mutex_;
  TransportPolicy policy_;
  std::optional<std::filesystem::file_time_type> modified_;
  std::chrono::steady_clock::time_point next_check_{};
  bool initialized_{}, existed_{};
};

[[nodiscard]] bool valid_csrf(
    const http::request<http::string_body>& request,
    const Sessions& sessions) {
  const auto session = cookie_value(request[http::field::cookie],
                                    "nuvo_session");
  return sessions.valid_csrf(session, request["X-Nuvo-CSRF"]);
}

[[nodiscard]] std::vector<unsigned char> system_agent(
    const Arguments& options, const std::string_view request,
    const int timeout_seconds = 310) {
  auto connection = depthd::ipc_v2::connect_seqpacket(
      options.system_agent_socket);
  const auto bytes = std::span(
      reinterpret_cast<const std::byte*>(request.data()), request.size());
  connection.send_packet(bytes);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
  while (true) {
    if (stopping.load()) throw std::runtime_error("gateway is stopping");
    if (std::chrono::steady_clock::now() >= deadline) {
      throw std::runtime_error("system agent response timed out");
    }
    pollfd descriptor{connection.native_handle(), POLLIN, 0};
    const auto ready = ::poll(&descriptor, 1, 100);
    if (ready < 0 && errno == EINTR) continue;
    if (ready < 0) throw std::runtime_error("system agent response poll failed");
    if (ready > 0) break;
  }
  const auto response = connection.receive_packet(64U * 1024U, 0U,
                                                  std::chrono::milliseconds(0));
  return {reinterpret_cast<const unsigned char*>(response.payload.data()),
          reinterpret_cast<const unsigned char*>(response.payload.data() +
                                                  response.payload.size())};
}

[[nodiscard]] bool agent_succeeded(
    const std::vector<unsigned char>& result) {
  const std::string_view document(
      reinterpret_cast<const char*>(result.data()), result.size());
  return document.find("\"status\":\"ok\"") != std::string_view::npos;
}

[[nodiscard]] std::string calibration_agent_request(
    const std::string_view operation, const std::string_view body) {
  if (body.size() > 8U * 1024U ||
      body.find("\"operation\"") != std::string_view::npos) {
    throw std::invalid_argument("invalid calibration request");
  }
  const auto first = body.find_first_not_of(" \t\r\n");
  const auto last = body.find_last_not_of(" \t\r\n");
  if (first == std::string_view::npos || body[first] != '{' ||
      body[last] != '}') {
    throw std::invalid_argument("calibration request must be a JSON object");
  }
  const auto interior = body.substr(first + 1U, last - first - 1U);
  return "{\"operation\":\"" + std::string(operation) + "\"" +
         (interior.find_first_not_of(" \t\r\n") == std::string_view::npos
              ? "}"
              : "," + std::string(interior) + "}");
}

[[nodiscard]] std::optional<std::string> calibration_session_query(
    const std::string_view target, const std::string_view path) {
  const auto prefix = std::string(path) + "?session=";
  if (!target.starts_with(prefix)) return std::nullopt;
  auto value = target.substr(prefix.size());
  if (const auto separator = value.find('&'); separator != std::string_view::npos) {
    const auto suffix = value.substr(separator);
    if (!suffix.starts_with("&v=") || suffix.size() > 32U ||
        !std::all_of(suffix.begin() + 3, suffix.end(), [](const char byte) {
          return byte >= '0' && byte <= '9';
        })) {
      return std::nullopt;
    }
    value = value.substr(0U, separator);
  }
  if (value.size() != 32U || !std::all_of(value.begin(), value.end(), [](char byte) {
        return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
      })) {
    return std::nullopt;
  }
  return std::string(value);
}

#if defined(DEPTHD_WITH_IMAGE_ENCODER)
[[nodiscard]] depthd::encoding::Configuration encoding_configuration(
    const Arguments& options) {
  depthd::encoding::Configuration fallback;
  fallback.mode = depthd::encoding::StreamMode::kRawOnly;
  return depthd::encoding::load_configuration(options.encoding_config_file,
                                               fallback);
}
#endif

[[nodiscard]] Json setup_agent(const Arguments& options, const std::string& operation,
                               const std::string& field = {}, const std::string& secret = {}) {
  Json request = {{"operation", operation}};
  if (!field.empty()) request[field] = secret;
  const auto reply = system_agent(options, request.dump(), 10);
  const auto result = parse_json(std::string_view(reinterpret_cast<const char*>(reply.data()), reply.size()));
  if (!result.is_object() || json_string_or(result, "status") != "ok" ||
      !result.contains("result") || !result.at("result").is_object()) {
    throw std::runtime_error("setup operation unavailable");
  }
  return result.at("result");
}

[[nodiscard]] bool needs_owner_password(const Arguments& options) {
  try {
    const auto res = setup_agent(options, "setup.status");
    const auto it = res.find("needs_owner_password");
    return it != res.end() && it->is_boolean() && it->get<bool>();
  } catch (const std::exception&) {
    return false;  // Legacy installations have no setup state.
  }
}

[[nodiscard]] depthd::ipc_v2::ProductMask product_mask(const std::string_view name) {
  using Kind = depthd::ipc_v2::ProductKind;
  for (const auto& [text, kind] : std::initializer_list<std::pair<std::string_view, Kind>>{
      {"left_rectified", Kind::kLeftRectified}, {"right_rectified", Kind::kRightRectified},
      {"disparity", Kind::kDisparity}, {"depth", Kind::kDepth},
      {"confidence", Kind::kConfidence}, {"validity", Kind::kValidity},
      {"left_mono", Kind::kLeftMono}, {"right_mono", Kind::kRightMono},
      {"left_rgb", Kind::kLeftRgb}, {"right_rgb", Kind::kRightRgb},
      {"left_rectified_rgb", Kind::kLeftRectifiedRgb}, {"right_rectified_rgb", Kind::kRightRectifiedRgb},
      {"rectified_stereo", Kind::kRectifiedStereo}, {"rectified_stereo_rgb", Kind::kRectifiedStereoRgb}}) {
    if (name == text) return depthd::ipc_v2::product_bit(kind);
  }
  throw std::invalid_argument("unknown stream product");
}

struct Subscription {
  depthd::ipc_v2::ProductMask products{depthd::ipc_v2::kAllProducts};
  double cadence_hz{10.0};
  bool exact{};
  bool automatic{};
  std::string delivery{"auto"};
};

[[nodiscard]] Subscription subscription(const std::string_view target, const bool encoded = false) {
  Subscription result;
  const auto separator = target.find('?');
  if (separator == std::string_view::npos) return result;
  auto query = target.substr(separator + 1U);
  bool cadence{}, products{}, delivery{};
  while (!query.empty()) {
    const auto next = query.find('&');
    const auto item = query.substr(0U, next);
    const auto equals = item.find('=');
    if (equals == std::string_view::npos) throw std::invalid_argument("malformed subscription");
    const auto key = item.substr(0U, equals);
    auto value = item.substr(equals + 1U);
    if (key == "cadence_hz" && !cadence) {
      std::size_t used{};
      result.cadence_hz = std::stod(std::string(value), &used);
      if (used != value.size() || !std::isfinite(result.cadence_hz) ||
          result.cadence_hz <= 0.0 || result.cadence_hz > 60.0) {
        throw std::invalid_argument("cadence_hz must be greater than zero and at most 60");
      }
      cadence = true;
    } else if (key == "products" && !products && !value.empty()) {
      result.products = 0U;
      while (!value.empty()) {
        const auto comma = value.find(',');
        const auto bit = product_mask(value.substr(0U, comma));
        if ((result.products & bit) != 0U) throw std::invalid_argument("duplicate product");
        result.products |= bit;
        if (comma == std::string_view::npos) break;
        value.remove_prefix(comma + 1U);
        if (value.empty()) throw std::invalid_argument("empty product");
      }
      products = true;
    } else if (key == "delivery" && !delivery &&
               (value == "auto" || value == "best_effort" || value == "exact")) {
      result.delivery = value;
      result.automatic = value == "auto";
      delivery = true;
    } else {
      throw std::invalid_argument("unknown or duplicate subscription parameter");
    }
    if (next == std::string_view::npos) break;
    query.remove_prefix(next + 1U);
    if (query.empty()) throw std::invalid_argument("empty subscription parameter");
  }
  if (encoded) {
    if (products || result.delivery == "exact") throw std::invalid_argument("encoded preview is best effort and has no raw product mask");
  } else if ((cadence || products) && (!cadence || !products)) {
    throw std::invalid_argument("raw subscription requires products and cadence_hz");
  }
  result.exact = !encoded && result.delivery != "best_effort" && (cadence || result.delivery == "exact");
  return result;
}

[[nodiscard]] std::string receiving_interface(const tcp::socket& socket) {
  const auto local = socket.local_endpoint().address();
  ifaddrs* addresses{};
  if (::getifaddrs(&addresses) != 0) throw std::runtime_error("cannot inspect receiving interface");
  std::unique_ptr<ifaddrs, decltype(&::freeifaddrs)> owner(addresses, &::freeifaddrs);
  for (auto* item = addresses; item; item = item->ifa_next) {
    if (!item->ifa_addr) continue;
    char address[INET6_ADDRSTRLEN]{};
    const void* bytes{};
    if (item->ifa_addr->sa_family == AF_INET) {
      bytes = &reinterpret_cast<sockaddr_in*>(item->ifa_addr)->sin_addr;
    } else if (item->ifa_addr->sa_family == AF_INET6) {
      bytes = &reinterpret_cast<sockaddr_in6*>(item->ifa_addr)->sin6_addr;
    } else continue;
    if (::inet_ntop(item->ifa_addr->sa_family, bytes, address, sizeof(address)) &&
        net::ip::make_address(address) == local) return item->ifa_name;
  }
  throw std::runtime_error("accepted socket has no receiving interface");
}

using FrameBytes = depthd::gateway::SerializedBytes;

[[nodiscard]] Json frame_metadata(const FrameBytes& bytes) {
  if (bytes.size() < depthd::wire::kHeaderBytes) throw std::invalid_argument("short frame");
  const auto header = depthd::wire::decode_header(bytes.prefix().first(depthd::wire::kHeaderBytes));
  if (header.kind != depthd::wire::MessageKind::kFrameSet ||
      bytes.size() != depthd::wire::kHeaderBytes + header.metadata_bytes + header.payload_bytes) {
    throw std::invalid_argument("invalid frame-set length");
  }
  auto parsed = parse_json(std::string_view(reinterpret_cast<const char*>(bytes.data() +
      depthd::wire::kHeaderBytes), header.metadata_bytes));
  if (!parsed.is_object()) throw std::invalid_argument("frame metadata is not an object");
  return parsed;
}

// Validate the NVE1 envelope before reading bounded metadata. Arrival over a
// new IPC connection does not make a cached encoded capture fresh.
[[nodiscard]] Json encoded_capture_metadata(const FrameBytes& bytes) {
  constexpr std::size_t header_bytes = 32U;
  const auto prefix = bytes.prefix();
  if (prefix.size() < header_bytes || bytes.size() > 4U * 1024U * 1024U ||
      std::memcmp(prefix.data(), "NVE1", 4U) != 0)
    throw std::invalid_argument("invalid encoded frame envelope");
  const auto read = [&](std::size_t offset, std::size_t count) {
    std::uint64_t value{};
    for (std::size_t index = offset; index < offset + count; ++index)
      value = (value << 8U) | std::to_integer<std::uint8_t>(prefix[index]);
    return value;
  };
  const auto flags = read(6U, 2U), metadata_bytes = read(8U, 4U), payload_bytes = read(12U, 8U);
  if (read(4U, 2U) != 1U || (flags & ~1U) != 0U || read(28U, 4U) != 0U ||
      read(20U, 8U) == 0U || metadata_bytes == 0U || metadata_bytes > 65536U ||
      payload_bytes == 0U || payload_bytes > 32U * 1024U * 1024U ||
      header_bytes + metadata_bytes + payload_bytes != bytes.size() ||
      header_bytes + metadata_bytes > prefix.size())
    throw std::invalid_argument("invalid encoded frame bounds or header");
  const std::string_view document(reinterpret_cast<const char*>(prefix.data() + header_bytes), metadata_bytes);
  const auto metadata = parse_json(document);
  if (!metadata.is_object()) {
    throw std::invalid_argument("encoded metadata is not an object");
  }
  for (const auto& [key, value] : metadata.items()) {
    if (key.empty() || value.is_object() || value.is_array()) {
      throw std::invalid_argument("encoded metadata must contain unique scalar fields");
    }
  }
  const auto positive = [&](const char* field) -> std::uint64_t {
    const auto it = metadata.find(field);
    if (it == metadata.end() || !it->is_number_integer()) {
      throw std::invalid_argument("invalid encoded metadata integer");
    }
    if (it->is_number_unsigned()) {
      const auto parsed = it->get<std::uint64_t>();
      if (parsed == 0U) throw std::invalid_argument("invalid encoded metadata integer");
      return parsed;
    }
    const auto signed_val = it->get<std::int64_t>();
    if (signed_val <= 0) throw std::invalid_argument("invalid encoded metadata integer");
    return static_cast<std::uint64_t>(signed_val);
  };
  const auto valid_uuid = [&](const char* field) {
    const auto it = metadata.find(field);
    if (it == metadata.end() || !it->is_string()) return false;
    const auto value = it->get<std::string>();
    if (value.size() != 32U && value.size() != 36U) return false;
    bool nonzero{};
    for (std::size_t index = 0; index < value.size(); ++index) {
      if (value.size() == 36U && (index == 8U || index == 13U || index == 18U || index == 23U)) {
        if (value[index] != '-') return false;
      } else {
        if (std::string_view("0123456789abcdefABCDEF").find(value[index]) == std::string_view::npos) return false;
        nonzero |= value[index] != '0';
      }
    }
    return nonzero;
  };
  const auto required_str = [&](const char* field) -> std::string {
    const auto it = metadata.find(field);
    if (it == metadata.end() || !it->is_string()) {
      throw std::invalid_argument("invalid encoded frame metadata");
    }
    return it->get<std::string>();
  };
  const auto kf_it = metadata.find("keyframe");
  if (kf_it == metadata.end() || !kf_it->is_boolean()) {
    throw std::invalid_argument("invalid encoded frame metadata");
  }
  const bool keyframe = kf_it->get<bool>();
  const auto source = required_str("source");
  constexpr std::array sources{"left_rectified", "right_rectified", "left_color", "right_color",
      "left_mono", "right_mono", "left_rgb", "right_rgb", "left_rectified_rgb", "right_rectified_rgb",
      "rectified_stereo", "rectified_stereo_rgb", "raw_stereo", "disparity", "depth"};
  const auto codec = required_str("codec"), mime = required_str("mime_type");
  for (const auto* field : {"capture_epoch", "capture_sequence", "configuration_epoch"}) (void)positive(field);
  if (positive("schema_version") != 1U || positive("capture_clock") != 1U ||
      !valid_uuid("device_uuid") || !valid_uuid("run_uuid") ||
      positive("width") > 32768U || positive("height") > 32768U ||
      std::find(sources.begin(), sources.end(), source) == sources.end() ||
      !((codec == "jpeg" && mime == "image/jpeg") || (codec == "h264" && mime == "video/h264")) ||
      keyframe != ((flags & 1U) != 0U))
    throw std::invalid_argument("invalid encoded frame metadata");
  (void)positive("capture_time_ns");
  return metadata;
}

[[nodiscard]] std::string capture_identity(const Json& metadata) {
  std::string result;
  for (const auto* key : {"device_uuid", "run_uuid"}) {
    for (const auto character : metadata.at(key).get<std::string>())
      if (character != '-') result += static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    result += ':';
  }
  return result + json_scalar_text(metadata, "capture_epoch") + ':' +
      json_scalar_text(metadata, "capture_sequence");
}

[[nodiscard]] bool fresh_capture(const std::uint64_t captured) {
  timespec current{};
  if (::clock_gettime(CLOCK_BOOTTIME, &current) != 0)
    throw std::runtime_error("capture freshness clock unavailable");
  const auto now = static_cast<std::uint64_t>(current.tv_sec) * 1'000'000'000U +
      static_cast<std::uint64_t>(current.tv_nsec);
  return captured != 0U && captured <= now && now - captured <= 1'000'000'000U;
}

// A subset is serialized once per source publication and mask. Identity and
// non-product provenance remains byte-for-byte identical to the source. The
// selected mask changes with its descriptors; the available union is retained.
[[nodiscard]] std::shared_ptr<const FrameBytes> select_products(
    const std::shared_ptr<const FrameBytes>& bytes,
    const depthd::ipc_v2::ProductMask mask,
    const Json* const pre_parsed = nullptr) {
  auto header = depthd::wire::decode_header(bytes->prefix().first(depthd::wire::kHeaderBytes));
  const Json fallback_metadata = pre_parsed ? Json{} : frame_metadata(*bytes);
  const Json& metadata = pre_parsed ? *pre_parsed : fallback_metadata;
  const auto payload = bytes->prefix().subspan(depthd::wire::kHeaderBytes + header.metadata_bytes);
  std::string document(reinterpret_cast<const char*>(bytes->data() + depthd::wire::kHeaderBytes),
                       header.metadata_bytes);
  const auto field = document.find("\"products\"");
  const auto first = document.find('[', field);
  if (field == std::string::npos || first == std::string::npos) throw std::invalid_argument("missing product metadata");
  auto last = first;
  unsigned depth{};
  bool quoted{}, escaped{};
  for (; last < document.size(); ++last) {
    const auto character = document[last];
    if (quoted) {
      if (escaped) escaped = false;
      else if (character == '\\') escaped = true;
      else if (character == '"') quoted = false;
    } else if (character == '"') quoted = true;
    else if (character == '[') ++depth;
    else if (character == ']' && --depth == 0U) break;
  }
  if (last == document.size()) throw std::invalid_argument("unterminated product metadata");
  std::ostringstream selected;
  selected << '[';
  std::vector<std::span<const std::byte>> slices;
  std::size_t total{};
  depthd::ipc_v2::ProductMask found{};
  const auto products_it = metadata.find("products");
  if (products_it == metadata.end() || !products_it->is_array()) {
    throw std::invalid_argument("missing product metadata");
  }
  for (const auto& product : *products_it) {
    if (!product.is_object()) throw std::invalid_argument("invalid product descriptor");
    const auto name = product.at("kind").get<std::string>();
    const auto bit = product_mask(name);
    const auto offset = product.at("offset").get<std::size_t>();
    const auto length = product.at("length").get<std::size_t>();
    if (offset > payload.size() || length > payload.size() - offset) throw std::invalid_argument("product outside payload");
    if ((bit & mask) == 0U) continue;
    if ((found & bit) != 0U) throw std::invalid_argument("duplicate frame product");
    const auto format = product.at("format").get<std::string>();
    if (format != "gray8" && format != "bgr8" && format != "rgb8" &&
        format != "float32_le" && format != "uint8") throw std::invalid_argument("unsupported product format");
    if (found != 0U) selected << ',';
    selected << "{\"kind\":\"" << name << "\",\"format\":\"" << format
             << "\",\"offset\":" << total << ",\"length\":" << length
             << ",\"width\":" << product.at("width").get<std::uint32_t>()
             << ",\"height\":" << product.at("height").get<std::uint32_t>() << '}';
    found |= bit;
    slices.push_back(payload.subspan(offset, length));
    total += length;
  }
  if (found != mask) throw std::invalid_argument("requested product unavailable");
  selected << ']';
  document.replace(first, last - first + 1U, selected.str());
  if (const auto sel_it = metadata.find("selected_products");
      sel_it != metadata.end() && sel_it->is_number_integer()) {
    const auto key = document.find("\"selected_products\"");
    auto start = document.find(':', key) + 1U;
    start = document.find_first_not_of(" \t\r\n", start);
    const auto end = document.find_first_not_of("0123456789", start);
    if (key == std::string::npos || start == std::string::npos || end == start) throw std::invalid_argument("invalid selected product mask metadata");
    document.replace(start, end - start, std::to_string(mask));
  }
  header.metadata_bytes = static_cast<std::uint32_t>(document.size());
  header.payload_bytes = total;
  const auto encoded = depthd::wire::encode_header(header);
  std::vector<std::byte> prefix;
  prefix.reserve(depthd::wire::kHeaderBytes + document.size());
  prefix.insert(prefix.end(), encoded.begin(), encoded.end());
  const auto* start = reinterpret_cast<const std::byte*>(document.data());
  prefix.insert(prefix.end(), start, start + document.size());
  return std::make_shared<const FrameBytes>(std::move(prefix), bytes, std::move(slices));
}

// One local reader and one encoded-file watcher feed immutable latest values.
// Clients wait for publications rather than each polling and reading files.
class FrameSource final {
 public:
  using Bytes = FrameBytes;
  struct Snapshot {
    std::uint64_t generation{};
    std::shared_ptr<const Bytes> bytes;
    depthd::ipc_v2::ProductMask products{};
    std::chrono::steady_clock::time_point published_at{};
    std::uint64_t capture_time_ns{};
    std::string capture_identity;
    std::shared_ptr<const Bytes> raw_bytes;
    std::shared_ptr<const Json> parsed_metadata;
  };
  class DemandLease final {
   public:
    DemandLease() = default;
    DemandLease(const DemandLease&) = delete;
    DemandLease& operator=(const DemandLease&) = delete;
    DemandLease(DemandLease&& other) noexcept
        : owner_(std::exchange(other.owner_, nullptr)), id_(other.id_) {}
    DemandLease& operator=(DemandLease&& other) noexcept {
      if (this != &other) { reset(); owner_ = std::exchange(other.owner_, nullptr); id_ = other.id_; }
      return *this;
    }
    ~DemandLease() { reset(); }
    void reset() noexcept { if (owner_) { owner_->release(id_); owner_ = nullptr; } }
   private:
    DemandLease(FrameSource& owner, std::uint64_t id) : owner_(&owner), id_(id) {}
    FrameSource* owner_{};
    std::uint64_t id_{};
    friend class FrameSource;
  };
  explicit FrameSource(const Arguments& options, TransportPolicyCache& transport_policy)
      : options_(options), transport_policy_(transport_policy) {
    refresh_policy();
    raw_worker_ = std::thread([this] { read_raw(false); });
    try {
      matcher_worker_ = std::thread([this] { read_raw(true); });
      encoded_worker_ = std::thread([this] { read_encoded(); }); }
    catch (...) { stop(); throw; }
  }
  ~FrameSource() { stop(); }
  void stop() noexcept {
    stopped_.store(true); changed_.notify_all();
    if (raw_worker_.joinable()) raw_worker_.join();
    if (matcher_worker_.joinable()) matcher_worker_.join();
    if (encoded_worker_.joinable()) encoded_worker_.join();
  }
  [[nodiscard]] DemandLease acquire(bool encoded, depthd::ipc_v2::ProductMask products,
                                     double cadence, bool paired = false) {
    if (!std::isfinite(cadence) || cadence <= 0 || cadence > 60 ||
        (!encoded && (products == 0 || (products & ~depthd::ipc_v2::kSupportedProducts) != 0))) {
      throw std::invalid_argument("invalid output demand");
    }
    // Configuration writes complete before their HTTP receipt, but the idle
    // worker may not have observed them yet. Refresh before deciding whether
    // this first consumer can start the requested source.
    refresh_policy();
    std::lock_guard lock(mutex_);
    if (stopped_.load()) throw std::runtime_error("local source is stopping");
    if (paired) for (const auto& entry : demands_) {
      if (entry.second.paired &&
          ((entry.second.products & depthd::ipc_v2::kMatcherProducts) != 0U) !=
          ((products & depthd::ipc_v2::kMatcherProducts) != 0U))
        throw std::runtime_error("paired processing lane is occupied; close image-only pairs before numeric pairs or vice versa");
    }
    const auto id = ++demand_id_;
    demands_.emplace(id, Demand{encoded, products, cadence, paired});
    changed_.notify_all();
    return DemandLease(*this, id);
  }
  [[nodiscard]] Snapshot wait_ready(bool encoded, depthd::ipc_v2::ProductMask products,
                                    std::chrono::milliseconds timeout = std::chrono::seconds(3), bool paired = false) {
    std::unique_lock lock(mutex_);
    const auto ready = [&] {
      const auto value = latest_locked(encoded, products, paired);
      return value.bytes && (encoded || (value.products & products) == products) &&
          std::chrono::steady_clock::now() - value.published_at <= std::chrono::milliseconds(500);
    };
    changed_.wait_for(lock, timeout, [&] { return stopped_.load() || stopping.load() || ready(); });
    return ready() ? latest_locked(encoded, products, paired) : Snapshot{};
  }
  [[nodiscard]] bool enabled(bool encoded) const {
    std::lock_guard lock(mutex_);
    return transport_ != "off" && (encoded ? encoded_enabled_ : raw_enabled_);
  }
  [[nodiscard]] TransportPolicy transport_policy(const bool force = false) const {
    return transport_policy_.get(force);
  }
  [[nodiscard]] Snapshot latest(bool encoded, depthd::ipc_v2::ProductMask products = 0U, bool paired = false) const {
    std::lock_guard lock(mutex_); return latest_locked(encoded, products, paired);
  }
  [[nodiscard]] std::uint64_t subscribe(std::function<void()> callback) {
    std::lock_guard lock(mutex_); const auto id = ++subscriber_id_;
    subscribers_.emplace(id, std::move(callback)); return id;
  }
  void unsubscribe(std::uint64_t id) noexcept {
    std::lock_guard lock(mutex_); subscribers_.erase(id);
  }
  [[nodiscard]] Snapshot selected(const Snapshot& frame, depthd::ipc_v2::ProductMask mask) {
    if (!frame.bytes || mask == frame.products) return frame;
    if ((frame.products & mask) != mask) throw std::runtime_error("requested products are not published yet");
    std::lock_guard lock(subsets_mutex_);
    if (subset_generation_ > frame.generation) {
      return {frame.generation, select_products(frame.bytes, mask, frame.parsed_metadata.get()), mask, frame.published_at,
              frame.capture_time_ns, frame.capture_identity, {}, frame.parsed_metadata};
    }
    if (subset_generation_ != frame.generation) {
      subsets_.clear(); subset_bytes_ = frame.bytes->retained_size(); subset_generation_ = frame.generation;
    }
    if (const auto found = subsets_.find(mask); found != subsets_.end()) {
      return {frame.generation, found->second, mask, frame.published_at,
              frame.capture_time_ns, frame.capture_identity, {}, frame.parsed_metadata};
    }
    auto bytes = select_products(frame.bytes, mask, frame.parsed_metadata.get());
    constexpr std::size_t maximum = 16U * 1024U * 1024U +
        4U * (depthd::wire::kHardMaximumMetadataBytes + depthd::wire::kHeaderBytes);
    for (auto item = subsets_.begin(); item != subsets_.end() &&
         (subsets_.size() >= 4 || subset_bytes_ + bytes->prefix().size() > maximum);) {
      if (item->second.use_count() == 1) { subset_bytes_ -= item->second->prefix().size(); item = subsets_.erase(item); }
      else ++item;
    }
    if (bytes->retained_size() > maximum || subsets_.size() >= 4 || subset_bytes_ + bytes->prefix().size() > maximum) {
      throw std::length_error("active product selection cache is full");
    }
    subset_bytes_ += bytes->prefix().size(); subsets_.emplace(mask, bytes);
    return {frame.generation, std::move(bytes), mask, frame.published_at,
            frame.capture_time_ns, frame.capture_identity, {}, frame.parsed_metadata};
  }
  [[nodiscard]] std::pair<std::size_t, std::size_t> consumers() const {
    std::lock_guard lock(mutex_); std::size_t raw{}, encoded{};
    for (const auto& entry : demands_) (entry.second.encoded ? encoded : raw)++;
    return {raw, encoded};
  }
 private:
  struct Demand { bool encoded; depthd::ipc_v2::ProductMask products; double cadence; bool paired; };
  struct Aggregate { depthd::ipc_v2::ProductMask products{}; double cadence{}; bool paired{}; };
  struct History { Snapshot frame; bool encoded; };
  [[nodiscard]] Snapshot latest_locked(bool encoded, depthd::ipc_v2::ProductMask products, bool paired = false) const {
    if (paired) {
      for (auto raw = history_.rbegin(); raw != history_.rend(); ++raw) {
        if (raw->encoded || (raw->frame.products & products) != products ||
            ((raw->frame.products & depthd::ipc_v2::kMatcherProducts) != 0U) !=
            ((products & depthd::ipc_v2::kMatcherProducts) != 0U) || !fresh_capture(raw->frame.capture_time_ns)) continue;
        for (auto preview = history_.rbegin(); preview != history_.rend(); ++preview) {
          if (!preview->encoded || preview->frame.capture_identity != raw->frame.capture_identity) continue;
          auto selected = raw->frame.products == products ? raw->frame.bytes : select_products(raw->frame.bytes, products, raw->frame.parsed_metadata.get());
          if (selected->size() > 16U * 1024U * 1024U) continue;
          std::vector<std::byte> header(32U);
          std::memcpy(header.data(), "NVP1", 4U); header[5] = std::byte{1};
          const auto put = [&](std::size_t offset, std::uint64_t value) {
            for (unsigned count = 0; count < 8U; ++count) { header[offset + 7U - count] = std::byte(value & 255U); value >>= 8U; }
          };
          put(8U, selected->size()); put(16U, preview->frame.bytes->size());
          auto result = raw->frame;
          result.raw_bytes = selected;
          result.bytes = std::make_shared<const Bytes>(std::move(header),
              std::vector<std::shared_ptr<const Bytes>>{std::move(selected), preview->frame.bytes});
          result.products = products;
          return result;
        }
      }
      return {};
    }
    if (encoded) return encoded_;
    Snapshot result;
    for (const auto* candidate : {&raw_, &raw_matcher_})
      if (candidate->bytes && (candidate->products & products) == products &&
          (!result.bytes || candidate->capture_time_ns > result.capture_time_ns ||
           (candidate->capture_time_ns == result.capture_time_ns && candidate->generation > result.generation))) result = *candidate;
    return result;
  }
  [[nodiscard]] Aggregate aggregate(bool encoded, bool matcher = false) const {
    std::lock_guard lock(mutex_); Aggregate result;
    for (const auto& entry : demands_) {
      if (entry.second.encoded != encoded) continue;
      if (!encoded && ((entry.second.products & depthd::ipc_v2::kMatcherProducts) != 0U) != matcher) continue;
      result.products |= entry.second.products;
      result.cadence = std::max(result.cadence, entry.second.cadence);
      result.paired |= entry.second.paired;
    }
    return result;
  }
  void release(std::uint64_t id) noexcept {
    std::lock_guard lock(mutex_); demands_.erase(id);
    bool raw{}, encoded{};
    for (const auto& entry : demands_) (entry.second.encoded ? encoded : raw) = true;
    if (!raw) clear_locked(false);
    if (!encoded) clear_locked(true);
    if (!std::any_of(demands_.begin(), demands_.end(), [](const auto& entry) { return entry.second.paired; })) {
      history_.clear(); history_bytes_ = 0U;
    }
    changed_.notify_all();
  }
  static std::optional<std::filesystem::file_time_type> modified(const std::filesystem::path& path) noexcept {
    std::error_code error; const auto value = std::filesystem::last_write_time(path, error);
    return error ? std::nullopt : std::optional(value);
  }
  static Bytes byte_buffer(const std::vector<unsigned char>& bytes) {
    return std::vector<std::byte>(reinterpret_cast<const std::byte*>(bytes.data()), reinterpret_cast<const std::byte*>(bytes.data() + bytes.size()));
  }
  void notify_locked() {
    changed_.notify_all();
    for (const auto& subscriber : subscribers_) subscriber.second();
  }
  void clear_locked(bool encoded) {
    history_.clear(); history_bytes_ = 0U;
    if (!encoded) {
      std::lock_guard variants(subsets_mutex_);
      subsets_.clear(); subset_bytes_ = 0;
      raw_matcher_ = {};
      ++raw_clear_epoch_[0];
      ++raw_clear_epoch_[1];
    }
    auto& destination = encoded ? encoded_ : raw_;
    if (encoded) ++encoded_clear_epoch_;
    if (!destination.bytes) return;
    destination.bytes.reset(); destination.parsed_metadata.reset(); destination.products = 0; ++destination.generation;
    notify_locked();
  }
  void clear(bool encoded) { std::lock_guard lock(mutex_); clear_locked(encoded); }
  void clear_raw_group(bool matcher) {
    std::lock_guard lock(mutex_);
    ++raw_clear_epoch_[matcher ? 1U : 0U];
    auto& value = matcher ? raw_matcher_ : raw_;
    if (value.bytes) {
      std::lock_guard variants(subsets_mutex_);
      if (subset_generation_ == value.generation) { subsets_.clear(); subset_bytes_ = 0U; }
      value = {}; notify_locked();
    }
  }
  void refresh_policy() noexcept {
    std::lock_guard policy(policy_mutex_);
    try {
      const auto preference = transport_policy_.get().preference;
      const auto encoding_modified = modified(options_.encoding_config_file);
      if (policy_initialized_ && preference == transport_ && encoding_modified == encoding_modified_) return;
      bool raw = true, encoded = false;
#if defined(DEPTHD_WITH_IMAGE_ENCODER)
      const auto configuration = encoding_configuration(options_);
      raw = depthd::encoding::raw_enabled(configuration); encoded = depthd::encoding::encoded_enabled(configuration);
#endif
      std::lock_guard lock(mutex_);
      if (policy_initialized_ && encoding_modified != encoding_modified_) clear_locked(true);
      transport_ = preference; raw_enabled_ = raw; encoded_enabled_ = encoded;
      policy_initialized_ = true; encoding_modified_ = encoding_modified;
      if (preference == "off" || !raw) clear_locked(false);
      if (preference == "off" || !encoded) clear_locked(true);
      // Disabled sources normally have no cached bytes, so clearing a cache
      // alone does not wake the worker when a source becomes enabled.
      notify_locked();
    } catch (...) {
      std::lock_guard lock(mutex_); raw_enabled_ = false; encoded_enabled_ = false;
      clear_locked(false); clear_locked(true); notify_locked();
    }
  }
  void publish(bool encoded, Bytes bytes, bool matcher = false) {
    depthd::ipc_v2::ProductMask products{};
    std::uint64_t capture_time{}; std::string scope, capture_key;
    std::shared_ptr<const Json> parsed_metadata;
    if (encoded) {
      try { const auto metadata = encoded_capture_metadata(bytes);
        capture_time = metadata.at("capture_time_ns").get<std::uint64_t>(); capture_key = capture_identity(metadata); }
      catch (const std::exception&) { return; }
      // read_encoded has already advanced its cursor. Skipping a stale or
      // malformed cached packet must preserve demand until a fresh one arrives.
      if (!fresh_capture(capture_time)) return;
    } else {
      parsed_metadata = std::make_shared<const Json>(frame_metadata(bytes));
      const auto& metadata = *parsed_metadata;
      capture_key = capture_identity(metadata);
      capture_time = json_u64_or(metadata, "capture_time_ns", 0U);
      scope = json_string_or(metadata, "run_uuid") + ":" +
          json_scalar_text(metadata, "capture_epoch") + ":" +
          json_scalar_text(metadata, "configuration_epoch");
      // A freshly retrieved cached memfd may still describe an old capture.
      // Native timestamps use CLOCK_BOOTTIME, so reject stale publications
      // before they can satisfy a new consumer's first-frame wait.
      if (json_string_or(metadata, "capture_clock") == "boottime") {
        // Keep the subscription and its advanced cursor while dropping old
        // captures. Reconnecting would fetch the same cached frame again and
        // withdraw demand before an idle producer can capture a fresh pair.
        if (!fresh_capture(capture_time)) return;
      }
      if (const auto prod_it = metadata.find("products");
          prod_it != metadata.end() && prod_it->is_array()) {
        for (const auto& item : *prod_it) {
          products |= product_mask(item.at("kind").get<std::string>());
        }
      }
    }
    auto value = std::make_shared<const Bytes>(std::move(bytes));
    std::lock_guard lock(mutex_);
    // The final consumer can disconnect while the IPC read is in flight. Do
    // not refill an idle source's cleared cache with that late completion.
    const bool demanded = std::any_of(demands_.begin(), demands_.end(), [&](const auto& entry) {
      return entry.second.encoded == encoded && (encoded ||
          ((entry.second.products & depthd::ipc_v2::kMatcherProducts) != 0U) == matcher);
    });
    if (!demanded || transport_ == "off" || !(encoded ? encoded_enabled_ : raw_enabled_)) return;
    if (!encoded) {
      if (raw_scope_ != scope) {
        // Both readers share CLOCK_BOOTTIME, including across daemon runs.
        // An in-flight response from the old scope cannot roll the cache back.
        if (capture_time < raw_scope_time_) return;
        raw_ = {}; raw_matcher_ = {}; raw_scope_ = scope;
        // New-scope encoding may finish before its first matcher completion.
        // Retire old raw pairs but retain already-arrived previews from this
        // capture scope, never a previous run/configuration's older captures.
        const auto prefix = capture_key.substr(0U, capture_key.rfind(':') + 1U);
        for (auto item = history_.begin(); item != history_.end();) {
          if (!item->encoded || !item->frame.capture_identity.starts_with(prefix) ||
              (item->frame.capture_time_ns < capture_time && item->frame.capture_identity != capture_key)) {
            history_bytes_ -= item->frame.bytes->retained_size(); item = history_.erase(item);
          } else ++item;
        }
      }
      raw_scope_time_ = std::max(raw_scope_time_, capture_time);
    }
    auto& destination = encoded ? encoded_ : matcher ? raw_matcher_ : raw_;
    if (!encoded && destination.bytes && capture_time < destination.capture_time_ns) return;
    destination.generation = ++publication_generation_; destination.bytes = std::move(value); destination.products = products;
    destination.published_at = std::chrono::steady_clock::now();
    destination.capture_time_ns = capture_time;
    destination.capture_identity = std::move(capture_key);
    destination.parsed_metadata = std::move(parsed_metadata);
    if (std::any_of(demands_.begin(), demands_.end(), [&](const auto& entry) {
          return entry.second.paired && (encoded ||
              ((entry.second.products & depthd::ipc_v2::kMatcherProducts) != 0U) == matcher);
        })) {
      history_bytes_ += destination.bytes->retained_size();
      history_.push_back({destination, encoded});
      while (!history_.empty() && (history_.size() > 16U || history_bytes_ > 32U * 1024U * 1024U ||
          !fresh_capture(history_.front().frame.capture_time_ns))) {
        history_bytes_ -= history_.front().frame.bytes->retained_size(); history_.pop_front();
      }
    }
    notify_locked();
  }
  void pause(std::chrono::milliseconds duration) {
    std::unique_lock lock(mutex_); changed_.wait_for(lock, duration);
  }
  [[nodiscard]] std::uint64_t raw_clear_epoch(const bool matcher) const noexcept {
    std::lock_guard lock(mutex_);
    return raw_clear_epoch_[matcher ? 1U : 0U];
  }
  void read_raw(bool matcher) noexcept {
    std::unique_ptr<depthd::ipc_v2::LocalFrameClient> client;
    depthd::ipc_v2::LocalFrameCursor cursor{}; Aggregate active;
    std::optional<std::filesystem::file_time_type> previous;
    std::uint64_t observed_clear = raw_clear_epoch(matcher);
    while (!stopped_.load() && !stopping.load()) {
      refresh_policy(); const auto requested = aggregate(false, matcher);
      const auto current_clear = raw_clear_epoch(matcher);
      if (current_clear != observed_clear) {
        cursor = {};
        observed_clear = current_clear;
      }
      if (!enabled(false) || requested.products == 0) {
        client.reset(); cursor = {}; active = {}; previous.reset();
        clear_raw_group(matcher);
        pause(std::chrono::milliseconds(200)); continue;
      }
      try {
        if (!client) {
          client = std::make_unique<depthd::ipc_v2::LocalFrameClient>(options_.data_socket, requested.products, requested.cadence, 0.0, requested.paired);
          active = requested; cursor = {};
        } else if (active.products != requested.products || active.cadence != requested.cadence || active.paired != requested.paired) {
          client->set_demand(requested.products, requested.cadence, 0.0, requested.paired); active = requested; cursor = {};
        }
        auto next = client->next_mapped(cursor, std::chrono::milliseconds(200), 16U * 1024U * 1024U);
        if (next) { cursor = next->cursor; publish(false, Bytes(std::move(next->owner), next->bytes), matcher); }
      } catch (...) {
        client.reset(); cursor = {};
        clear_raw_group(matcher);
        if (options_.diagnostic_snapshot_fallback) {
          try {
            const auto timestamp = modified(options_.snapshot_file);
            if (timestamp && timestamp != previous) {
              publish(false, byte_buffer(read_file(options_.snapshot_file, 16U * 1024U * 1024U)), matcher); previous = timestamp;
            }
          } catch (...) { }
        }
        pause(std::chrono::milliseconds(200));
      }
    }
  }
  [[nodiscard]] std::uint64_t encoded_clear_epoch() const noexcept {
    std::lock_guard lock(mutex_);
    return encoded_clear_epoch_;
  }
  void read_encoded() noexcept {
    std::unique_ptr<depthd::ipc_v2::LocalFrameClient> client;
    depthd::ipc_v2::LocalFrameCursor cursor{};
    double active{}; std::optional<std::filesystem::file_time_type> previous;
    std::chrono::steady_clock::time_point refreshed{};
    std::uint64_t observed_clear = encoded_clear_epoch();
    while (!stopped_.load() && !stopping.load()) {
      const auto requested = aggregate(true);
      const auto current_clear = encoded_clear_epoch();
      if (current_clear != observed_clear) {
        cursor = {};
        observed_clear = current_clear;
      }
      if (!enabled(true) || requested.cadence == 0) {
        client.reset(); cursor = {}; active = 0; clear(true); previous.reset();
        pause(std::chrono::milliseconds(200)); continue;
      }
      try {
        if (!client) {
          client = std::make_unique<depthd::ipc_v2::LocalFrameClient>(options_.data_socket, 0, 0, requested.cadence);
          active = requested.cadence; cursor = {}; refreshed = std::chrono::steady_clock::now();
        } else if (active != requested.cadence || std::chrono::steady_clock::now() - refreshed >= std::chrono::seconds(2)) {
          client->set_demand(0, 0, requested.cadence); active = requested.cadence; refreshed = std::chrono::steady_clock::now();
        }
        auto next = client->next_encoded_mapped(cursor, std::chrono::milliseconds(200));
        if (next) {
          cursor = next->cursor;
          if (next->bytes.empty()) clear(true);
          else publish(true, Bytes(std::move(next->owner), next->bytes));
        }
      } catch (...) {
        client.reset(); cursor = {}; active = 0; clear(true);
        if (options_.diagnostic_snapshot_fallback) {
          try {
            const auto timestamp = modified(options_.encoded_file);
            if (timestamp && timestamp != previous) {
              publish(true, byte_buffer(read_file(options_.encoded_file, 4U * 1024U * 1024U))); previous = timestamp;
            }
          } catch (...) { }
        }
        pause(std::chrono::milliseconds(200));
      }
    }
  }
  const Arguments& options_;
  std::mutex policy_mutex_;
  mutable std::mutex mutex_; std::condition_variable changed_;
  Snapshot raw_, raw_matcher_, encoded_; std::string transport_, raw_scope_;
  TransportPolicyCache& transport_policy_;
  std::uint64_t publication_generation_{};
  std::uint64_t raw_scope_time_{};
  std::array<std::uint64_t, 2> raw_clear_epoch_{};
  std::uint64_t encoded_clear_epoch_{};
  bool raw_enabled_{true}, encoded_enabled_{}, policy_initialized_{};
  std::optional<std::filesystem::file_time_type> encoding_modified_;
  std::atomic_bool stopped_{}; std::thread raw_worker_, matcher_worker_, encoded_worker_;
  std::uint64_t subscriber_id_{}, demand_id_{};
  std::unordered_map<std::uint64_t, std::function<void()>> subscribers_;
  std::unordered_map<std::uint64_t, Demand> demands_;
  std::deque<History> history_;
  std::size_t history_bytes_{};
  std::mutex subsets_mutex_; std::uint64_t subset_generation_{}; std::size_t subset_bytes_{};
  std::unordered_map<depthd::ipc_v2::ProductMask, std::shared_ptr<const Bytes>> subsets_;
};

class NetworkInventory final {
 public:
  struct Address { std::string family, address; bool listening{}, scope_required{}; };
  struct Interface {
    std::string name, path{"other"}; bool up{}; std::optional<bool> carrier;
    std::vector<Address> addresses;
    [[nodiscard]] std::string state() const {
      if (!up || carrier == false) return "disconnected";
      if (!carrier) return "unknown";
      return std::any_of(addresses.begin(), addresses.end(), [](const auto& a) { return a.listening; })
          ? "available" : "no_address";
    }
  };
  explicit NetworkInventory(const Arguments& options) : options_(options) {}
  [[nodiscard]] std::vector<Interface> get() const {
    std::lock_guard lock(mutex_);
    const auto now = std::chrono::steady_clock::now();
    if (now < next_scan_) return interfaces_;
    next_scan_ = now + std::chrono::seconds(2);
    interfaces_.clear(); scan_ok_ = false;
    ifaddrs* addresses{};
    if (::getifaddrs(&addresses) != 0) return interfaces_;
    std::unique_ptr<ifaddrs, decltype(&::freeifaddrs)> owner(addresses, &::freeifaddrs);
    const auto listener = net::ip::make_address(options_.address);
    for (auto* item = addresses; item; item = item->ifa_next) {
      const std::string name(item->ifa_name);
      if (name.empty() || name.size() > 15U || name.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != std::string::npos) continue;
      auto found = std::find_if(interfaces_.begin(), interfaces_.end(), [&](const auto& value) { return value.name == name; });
      if (found == interfaces_.end()) {
        if (interfaces_.size() >= 64U) continue;
        Interface value; value.name = name; value.up = (item->ifa_flags & IFF_UP) != 0;
        const auto sys = std::filesystem::path("/sys/class/net") / name;
        std::error_code error;
        const auto device = std::filesystem::canonical(sys / "device", error).string();
        const auto net_path = std::filesystem::canonical(sys, error).string();
        value.path = depthd::gateway::network_path((item->ifa_flags & IFF_LOOPBACK) != 0,
            std::filesystem::exists(sys / "wireless", error), device, net_path, usb_interfaces_.contains(name));
        // Virtual interfaces are not evidence of a physical Ethernet port.
        const auto carrier = scalar(sys / "carrier");
        if (carrier == "1") value.carrier = true;
        else if (carrier == "0") value.carrier = false;
        interfaces_.push_back(std::move(value)); found = std::prev(interfaces_.end());
      }
      if (!item->ifa_addr || found->addresses.size() >= 16U) continue;
      const auto family = item->ifa_addr->sa_family;
      if (family != AF_INET && family != AF_INET6) continue;
      char literal[INET6_ADDRSTRLEN]{};
      const void* bytes = family == AF_INET ? static_cast<const void*>(&reinterpret_cast<sockaddr_in*>(item->ifa_addr)->sin_addr)
          : static_cast<const void*>(&reinterpret_cast<sockaddr_in6*>(item->ifa_addr)->sin6_addr);
      if (!::inet_ntop(family, bytes, literal, sizeof(literal))) continue;
      const auto address = net::ip::make_address(literal);
      const bool same_family = address.is_v4() == listener.is_v4();
      found->addresses.push_back({family == AF_INET ? "ipv4" : "ipv6", literal,
          same_family && (listener.is_unspecified() || listener == address),
          address.is_v6() && address.to_v6().is_link_local()});
    }
    scan_ok_ = true;
    return interfaces_;
  }
  [[nodiscard]] std::string path(const std::string& name) const {
    for (const auto& value : get()) if (value.name == name) return value.path;
    return "other";
  }
  [[nodiscard]] std::optional<std::string> interface_for_address(
      const net::ip::address& local) const {
    for (const auto& iface : get()) {
      for (const auto& addr : iface.addresses) {
        beast::error_code ec;
        const auto parsed = net::ip::make_address(addr.address, ec);
        if (!ec && parsed == local) return iface.name;
      }
    }
    return std::nullopt;
  }
  [[nodiscard]] depthd::gateway::TransportMask available() const {
    depthd::gateway::TransportMask result{};
    for (const auto& value : get()) {
      if (value.state() != "available") continue;
      using Kind = depthd::gateway::TransportKind;
      if (value.path == "ethernet") result |= depthd::gateway::transport_bit(Kind::kEthernet);
      else if (value.path == "usb_device" || value.path == "usb_host_adapter") result |= depthd::gateway::transport_bit(Kind::kUsbEthernet);
      else if (value.path == "wifi") result |= depthd::gateway::transport_bit(Kind::kWifi);
    }
    return result;
  }
  [[nodiscard]] std::string json(const TransportPolicy& policy) {
    refresh_usb();
    const auto interfaces = get();
    std::lock_guard lock(mutex_);
    const auto listener = net::ip::make_address(options_.address);
    std::string result = ",\"listener\":{\"address\":\"" + options_.address + "\",\"port\":" +
        std::to_string(options_.port) + ",\"family\":\"" + (listener.is_v4() ? "ipv4" : "ipv6") + "\"},\"paths\":{";
    bool first_path = true;
    for (const std::string key : {"ethernet", "usb_device", "wifi"}) {
      using Kind = depthd::gateway::TransportKind;
      const auto kind = key == "wifi" ? Kind::kWifi : key == "usb_device" ? Kind::kUsbEthernet : Kind::kEthernet;
      std::string rows, state = !scan_ok_ || (key == "usb_device" && !usb_controller_) ? "unknown" : "unavailable";
      int priority{};
      for (const auto& value : interfaces) {
        if (value.path != key) continue;
        const auto candidate = value.state();
        const int rank = candidate == "available" ? 4 : candidate == "no_address" ? 3 : candidate == "unknown" ? 2 : 1;
        if (rank > priority) { state = candidate; priority = rank; }
        if (!rows.empty()) rows += ',';
        rows += "{\"name\":\"" + value.name + "\",\"admin_up\":" + boolean(value.up) +
            ",\"carrier\":" + boolean(value.carrier) + ",\"addresses\":[";
        bool first_address = true;
        for (const auto& address : value.addresses) {
          if (!first_address) rows += ',';
          first_address = false;
          rows += "{\"family\":\"" + address.family + "\",\"address\":\"" + address.address +
              "\",\"gateway_listening\":" + boolean(address.listening) +
              ",\"scope_required\":" + boolean(address.scope_required) + "}";
        }
        rows += "]}";
      }
      if (!first_path) result += ',';
      first_path = false;
      result += "\"" + key + "\":{\"state\":\"" + state + "\",\"policy_kind\":\"" +
          (key == "usb_device" ? "usb_ethernet" : key) + "\",\"products_permitted\":" +
          boolean(policy.permits(kind)) + ",\"raw_products_permitted\":" + boolean(policy.permits(kind)) +
          ",\"encoded_products_permitted\":" + boolean(policy.permits(kind, true)) +
          ",\"product_policy_reason\":\"" + std::string(policy.reason(kind)) +
          "\",\"raw_product_policy_reason\":\"" + std::string(policy.reason(kind)) +
          "\",\"encoded_product_policy_reason\":\"" + std::string(policy.reason(kind, true)) +
          "\",\"interfaces\":[" + rows + "]";
      if (key == "usb_device") result += ",\"provisioned\":" + boolean(usb_provisioned_) +
          ",\"controller_present\":" + boolean(usb_controller_) + ",\"bound\":" + boolean(usb_bound_) +
          ",\"host_connected\":" + boolean(usb_connected_);
      result += "}";
    }
    return result + "}";
  }
 private:
  [[nodiscard]] static std::string scalar(const std::filesystem::path& path) {
    std::ifstream input(path); std::string value;
    if (input) std::getline(input, value);
    return value;
  }
  [[nodiscard]] static std::string boolean(const std::optional<bool> value) {
    return value ? (*value ? "true" : "false") : "null";
  }
  void refresh_usb() {
    // Privileged observation is confined to the inventory endpoint. Stream
    // admission and per-request connection labels only consult cached evidence.
    std::unique_lock rpc_lock(usb_rpc_mutex_, std::try_to_lock);
    if (!rpc_lock || std::chrono::steady_clock::now() < next_usb_) return;
    next_usb_ = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::optional<bool> provisioned, controller, bound, connected;
    std::unordered_set<std::string> names;
    try {
      const auto reply = system_agent(options_, "{\"operation\":\"usb.status\"}", 2);
      if (agent_succeeded(reply)) {
        const auto document = parse_json(std::string_view(reinterpret_cast<const char*>(reply.data()), reply.size()));
        const auto res_it = document.find("result");
        if (res_it != document.end() && res_it->is_object()) {
          const auto field = [&](const char* name) -> std::optional<bool> {
            const auto it = res_it->find(name);
            if (it != res_it->end() && it->is_boolean()) return it->get<bool>();
            return {};
          };
          provisioned = field("provisioned"); controller = field("controller_present");
          bound = field("bound"); connected = field("host_connected");
          if (bound == true) {
            const auto if_it = res_it->find("interfaces");
            if (if_it != res_it->end() && if_it->is_array()) {
              for (const auto& entry : *if_it) {
                if (entry.is_string()) names.insert(entry.get<std::string>());
              }
            }
          }
        }
      }
    } catch (const std::exception&) {}
    std::lock_guard lock(mutex_);
    usb_provisioned_ = provisioned; usb_controller_ = controller; usb_bound_ = bound; usb_connected_ = connected;
    usb_interfaces_ = std::move(names); next_scan_ = {};
  }
  const Arguments& options_;
  mutable std::mutex mutex_;
  mutable std::vector<Interface> interfaces_;
  mutable std::chrono::steady_clock::time_point next_scan_{};
  mutable bool scan_ok_{};
  std::optional<bool> usb_provisioned_, usb_controller_, usb_bound_, usb_connected_;
  std::unordered_set<std::string> usb_interfaces_;
  std::mutex usb_rpc_mutex_;
  std::chrono::steady_clock::time_point next_usb_{};
};

class StreamAdmission final {
 public:
  struct Contract {
    std::optional<depthd::gateway::AdmissionLease> lease;
    std::shared_ptr<std::size_t> memory;
    std::string identity;
    std::size_t maximum_wire_bytes{};
    bool qualified{};
    std::string preference;
    depthd::ipc_v2::ProductMask products{};
    depthd::gateway::TransportKind transport{};
    bool encoded{};
    bool paired{};
    std::string label;
  };
  explicit StreamAdmission(const Arguments& options, TransportPolicyCache& policy) : options_(options), policy_(policy), inventory_(options),
      qualification_configuration_(qualification(options)),
      traffic_configuration_(effective_configuration(options)), traffic_(traffic_configuration_) {}

  void preflight(const Subscription& requested, const std::string& interface,
                 const bool encoded) const {
    const bool override = !options_.engineering_interface.empty() && interface == options_.engineering_interface;
    const bool wifi = is_wifi(interface);
    const auto policy = policy_.get();
    if (!policy.valid) throw std::runtime_error("transport policy is invalid; product delivery disabled");
    if (policy.preference == "off") throw std::runtime_error("all data transports disabled");
    if (wifi && !policy.permits(depthd::gateway::TransportKind::kWifi, encoded))
      throw std::runtime_error("raw Wi-Fi product delivery is disabled");
    if (interface == "lo" && !override) throw std::runtime_error("unsupported data interface");
    if (requested.delivery == "exact" && (wifi || override)) throw std::runtime_error("this connection supports best effort only");
    if (encoded && requested.exact) throw std::invalid_argument("encoded streams do not expose raw product subscriptions");
  }

  [[nodiscard]] Contract admit(const Subscription& requested,
                              const std::string& interface,
                              const std::shared_ptr<const FrameSource::Bytes>& bytes,
                              const bool encoded, const std::size_t paired_wire_bytes = 0U,
                              const std::size_t paired_retained_bytes = 0U,
                              const Json* const pre_parsed = nullptr) {
    preflight(requested, interface, encoded);
    const bool override = !options_.engineering_interface.empty() &&
                          interface == options_.engineering_interface;
    const bool wifi = is_wifi(interface);
    const bool wired = interface != "lo" && !wifi;
    const auto kind = wifi ? depthd::gateway::TransportKind::kWifi : is_usb(interface)
        ? depthd::gateway::TransportKind::kUsbEthernet
        : depthd::gateway::TransportKind::kEthernet;
    const bool known = wired && (interface == ethernet_interface_ || interface == usb_interface_);
    Contract result;
    const auto policy = policy_.get();
    if (!policy.valid || policy.preference == "off" || (wifi && !policy.permits(kind, encoded))) {
      throw std::runtime_error("product delivery is disabled by transport policy");
    }
    result.preference = policy.preference;
    result.products = requested.products;
    result.transport = kind;
    result.encoded = encoded;
    result.paired = paired_wire_bytes != 0U;
    Json fallback_metadata;
    const Json* metadata_ptr = nullptr;
    depthd::wire::Header header;
    if (!encoded) {
      if (pre_parsed) {
        metadata_ptr = pre_parsed;
      } else {
        fallback_metadata = frame_metadata(*bytes);
        metadata_ptr = &fallback_metadata;
      }
      header = depthd::wire::decode_header(bytes->prefix().first(depthd::wire::kHeaderBytes));
      result.identity = identity(*metadata_ptr, requested.products);
      result.maximum_wire_bytes = depthd::wire::kHeaderBytes +
          depthd::wire::kHardMaximumMetadataBytes + static_cast<std::size_t>(header.payload_bytes);
      if (result.paired) result.maximum_wire_bytes += 32U + 4U * 1024U * 1024U;
    } else {
      result.maximum_wire_bytes = 4U * 1024U * 1024U;
    }
    const auto& qualified_link = kind == depthd::gateway::TransportKind::kUsbEthernet
        ? qualification_configuration_.usb_ethernet : qualification_configuration_.ethernet;
    const bool evidence_covers_request = !encoded && known && qualified_link.enabled && matches(*metadata_ptr) &&
        requested.cadence_hz <= source_cadence_ && result.maximum_wire_bytes <= source_maximum_frame_ && qualification_current();
    result.qualified = requested.exact && !override && !wifi && (!requested.automatic || evidence_covers_request);
    result.label = override ? "engineering-best-effort" : result.qualified ? "qualified-exact" : "best-effort";
    if (result.qualified && (!known || !qualified_link.enabled || !matches(*metadata_ptr) ||
        requested.cadence_hz > source_cadence_ ||
        result.maximum_wire_bytes > source_maximum_frame_ || !qualification_current())) {
      throw std::runtime_error("requested source/profile/cadence lacks current measured qualification");
    }
    const depthd::gateway::SubscriptionRequest request{
        requested.products, result.paired ? paired_wire_bytes : encoded ? std::max<std::size_t>(1U, bytes->size() - depthd::wire::kHeaderBytes) : header.payload_bytes,
        depthd::wire::kHardMaximumMetadataBytes, requested.cadence_hz, false, false, encoded};
    const auto preference = preference_kind(result.preference);
    auto admission = traffic_.admit(request, kind, override ? depthd::gateway::TransportPreference::kAuto : preference,
                                    policy.wifi_enabled, inventory_.available());
    if (!admission.lease) throw std::runtime_error(admission.reason);
    result.lease = std::move(admission.lease);
    // Allocate the token before taking the memory lock. If its control-block
    // allocation fails, an unarmed deleter must not recursively lock or release
    // a reservation which has not been made.
    auto memory = std::shared_ptr<std::size_t>(new std::size_t(0U),
        [this](std::size_t* value) {
          if (*value != 0U) {
            std::lock_guard release(memory_mutex_);
            memory_bytes_ -= *value;
          }
          delete value;
        });
    {
      std::lock_guard lock(memory_mutex_);
      const auto reservation = std::max({result.maximum_wire_bytes, bytes->retained_size(), paired_retained_bytes}) * 2U;
      constexpr std::size_t maximum = 64U * 1024U * 1024U;
      if (reservation > maximum - memory_bytes_) throw std::runtime_error("bounded session frame memory exhausted");
      memory_bytes_ += reservation;
      *memory = reservation;
    }
    result.memory = std::move(memory);
    return result;
  }
  [[nodiscard]] bool charge(const Contract& contract, std::size_t bytes) {
    const auto index = static_cast<std::size_t>(contract.transport) - 1U;
    const auto& link = contract.transport == depthd::gateway::TransportKind::kEthernet ? traffic_configuration_.ethernet :
        contract.transport == depthd::gateway::TransportKind::kUsbEthernet ? traffic_configuration_.usb_ethernet : traffic_configuration_.wifi;
    std::lock_guard lock(bandwidth_mutex_);
    auto& bucket = bandwidth_[index];
    const auto now = std::chrono::steady_clock::now();
    const auto bound = static_cast<double>(link.qualified_payload_bytes_per_second);
    bucket.tokens = bucket.at == std::chrono::steady_clock::time_point{} ? bound :
        std::min(bound, bucket.tokens + std::chrono::duration<double>(now - bucket.at).count() * bound);
    bucket.at = now;
    if (static_cast<double>(bytes) > bucket.tokens) return false;
    bucket.tokens -= static_cast<double>(bytes); return true;
  }
  [[nodiscard]] static bool is_wifi(const std::string& interface) {
    return std::filesystem::exists(std::filesystem::path("/sys/class/net") / interface / "wireless");
  }
  [[nodiscard]] bool is_usb(const std::string& interface) const {
    const auto detected = inventory_.path(interface);
    if (detected == "usb_device" || detected == "usb_host_adapter") return true;
    if (interface == usb_interface_) return true;
    std::error_code error;
    const auto path = std::filesystem::canonical(std::filesystem::path("/sys/class/net") / interface / "device", error);
    return !error && path.string().find("/usb") != std::string::npos;
  }
  [[nodiscard]] std::string receiving_interface_for(const tcp::socket& socket) const {
    if (const auto cached =
            inventory_.interface_for_address(socket.local_endpoint().address())) {
      return *cached;
    }
    return receiving_interface(socket);
  }
  [[nodiscard]] std::string inventory_json() { return inventory_.json(policy_.get()); }
  [[nodiscard]] std::string connection_json(const std::string& interface, const std::string& local_address) const {
    const bool wifi = is_wifi(interface);
    const bool usb = is_usb(interface);
    const auto& link = wifi ? traffic_configuration_.wifi : usb ? traffic_configuration_.usb_ethernet : traffic_configuration_.ethernet;
    const auto qualified = !wifi && (usb ? qualification_configuration_.usb_ethernet.enabled : qualification_configuration_.ethernet.enabled) &&
        (usb ? interface == usb_interface_ : interface == ethernet_interface_) && qualification_current();
    const auto policy = policy_.get();
    const bool override = !options_.engineering_interface.empty() && interface == options_.engineering_interface;
    const auto kind = wifi ? depthd::gateway::TransportKind::kWifi : usb ?
        depthd::gateway::TransportKind::kUsbEthernet : depthd::gateway::TransportKind::kEthernet;
    const auto reason = [&](const bool encoded) -> std::string {
      if (!policy.valid || policy.preference == "off") return std::string(policy.reason(kind, encoded));
      if (interface == "lo" && !override) return "unsupported_interface";
      if (override && !wifi) return "allowed";
      return std::string(policy.reason(kind, encoded));
    };
    const auto raw_reason = reason(false), encoded_reason = reason(true);
    const bool permitted = raw_reason == "allowed", encoded_permitted = encoded_reason == "allowed";
    return "{\"interface\":\"" + interface + "\",\"kind\":\"" +
        (wifi ? "wifi" : usb ? "usb_ethernet" : interface == "lo" ? "loopback" : "ethernet") +
        "\",\"path\":\"" + inventory_.path(interface) + "\",\"local_address\":\"" + local_address +
        "\",\"interface_scope\":\"camera\",\"products_permitted\":" + (permitted ? "true" : "false") +
        ",\"raw_products_permitted\":" + (permitted ? "true" : "false") +
        ",\"encoded_products_permitted\":" + (encoded_permitted ? "true" : "false") +
        ",\"permission_scope\":\"transport_policy\",\"product_policy_reason\":\"" + raw_reason +
        "\",\"raw_product_policy_reason\":\"" + raw_reason +
        "\",\"encoded_product_policy_reason\":\"" + encoded_reason +
        "\",\"qualified_link\":" + (qualified ? "true" : "false") +
        ",\"resource_budget_bytes_per_second\":" + std::to_string(link.qualified_payload_bytes_per_second) +
        ",\"budget_is_measured_capacity\":" + (qualified ? "true" : "false") +
        ",\"recommended_preview\":\"" + (wifi ? "jpeg" : "h264") + "\",\"recommended_cadence_hz\":" + (wifi ? "5" : "10") + "}";
  }
  [[nodiscard]] bool current(const Contract& contract,
                             const FrameSource::Snapshot& frame,
                             const bool encoded) {
    if (!current_policy(contract) || !frame.bytes) return false;
    if (encoded) return true;
    // A new subscriber can enlarge the group's backing message without
    // changing this client's selected products. Reserve the full retained
    // owner, including possible rewritten metadata, before queueing views.
    const auto required = std::max(contract.maximum_wire_bytes, frame.bytes->retained_size() +
        depthd::wire::kHardMaximumMetadataBytes + depthd::wire::kHeaderBytes) * 2U;
    {
      std::lock_guard lock(memory_mutex_);
      if (required > *contract.memory) {
        const auto extra = required - *contract.memory;
        if (extra > 64U * 1024U * 1024U - memory_bytes_) return false;
        memory_bytes_ += extra; *contract.memory = required;
      }
    }
    const Json fallback_metadata =
        frame.parsed_metadata
            ? Json{}
            : frame_metadata(*(contract.paired ? frame.raw_bytes : frame.bytes));
    const Json& metadata =
        frame.parsed_metadata ? *frame.parsed_metadata : fallback_metadata;
    return identity(metadata, contract.products) == contract.identity &&
        (!contract.qualified || (matches(metadata) && qualification_current()));
  }
  [[nodiscard]] bool current_policy(const Contract& contract) const {
    const auto policy = policy_.get();
    if (!policy.valid || policy.preference == "off") return false;
    if (contract.transport == depthd::gateway::TransportKind::kWifi)
      return policy.permits(contract.transport, contract.encoded);
    // Wi-Fi-only edits neither change wired preference nor terminate wired leases.
    return policy.preference == contract.preference;
  }
 private:
  [[nodiscard]] static std::string identity(const Json& metadata,
                                           const depthd::ipc_v2::ProductMask mask) {
    auto result = json_string_or(metadata, "calibration_sha256") + ":" +
        json_string_or(metadata, "stereo_applied_revision") + ":" +
        json_string_or(metadata, "stereo_requested_revision") + ":" +
        json_string_or(metadata, "stereo_configuration_error") + ":" +
        json_scalar_text(metadata, "configuration_epoch");
    if (const auto prod_it = metadata.find("products");
        prod_it != metadata.end() && prod_it->is_array()) {
      for (const auto& product : *prod_it) {
        const auto name = product.at("kind").get<std::string>();
        if ((product_mask(name) & mask) == 0U) continue;
        result += ":" + name + ":" + product.at("format").get<std::string>() + ":" +
            json_scalar_text(product, "width") + ":" + json_scalar_text(product, "height") +
            ":" + json_scalar_text(product, "length");
      }
    }
    return result;
  }
  [[nodiscard]] bool matches(const Json& metadata) const {
    const auto authority = json_u64_or(metadata, "calibration_authority", 0U);
    return !source_revision_.empty() && authority >= 1U && authority <= 2U &&
        json_string_or(metadata, "stereo_applied_revision") == source_revision_ &&
        json_string_or(metadata, "stereo_requested_revision") == source_revision_ &&
        json_string_or(metadata, "stereo_configuration_error").empty() &&
        json_string_or(metadata, "calibration_sha256") == source_calibration_ &&
        json_u64_or(metadata, "configuration_epoch", 0U) == source_epoch_;
  }
  [[nodiscard]] bool qualification_current() const {
    std::lock_guard lock(qualification_mutex_);
    struct stat st {};
    if (::stat(options_.qualification_file.c_str(), &st) != 0) {
      qualification_cached_ = false;
      return false;
    }
    const QualificationStatKey key{
        st.st_dev,           st.st_ino,           st.st_size,
        st.st_mtim.tv_sec,   st.st_mtim.tv_nsec,  st.st_ctim.tv_sec,
        st.st_ctim.tv_nsec};
    if (qualification_cached_ && qualification_stat_key_ == key) {
      return qualification_current_value_;
    }
    try {
      const auto bytes = read_file(options_.qualification_file, 8192U);
      qualification_current_value_ =
          std::string_view(reinterpret_cast<const char*>(bytes.data()),
                           bytes.size()) == qualification_document_;
      qualification_stat_key_ = key;
      qualification_cached_ = true;
      return qualification_current_value_;
    } catch (...) {
      qualification_cached_ = false;
      return false;
    }
  }
  [[nodiscard]] depthd::gateway::AdmissionConfiguration qualification(const Arguments& options) {
    depthd::gateway::AdmissionConfiguration result;
    result.preference = depthd::gateway::TransportPreference::kBoth;
    std::error_code error;
    if (!std::filesystem::exists(options.qualification_file, error)) return result;
    const auto bytes = read_file(options.qualification_file, 8192U);
    qualification_document_.assign(bytes.begin(), bytes.end());
    const auto document = parse_json(qualification_document_);
    if (!document.is_object()) throw std::invalid_argument("invalid gateway qualification evidence");
    if (const auto en = document.find("enabled"); en != document.end()) {
      if (!en->is_boolean()) throw std::invalid_argument("invalid gateway qualification evidence");
      if (!en->get<bool>()) return result;
    }
    if (!document.contains("schema_version") || !document.at("schema_version").is_number_integer() ||
        document.at("schema_version").get<std::int64_t>() != 1 ||
        json_string_or(document, "measurement_id").empty() ||
        !document.contains("source") || !document.at("source").is_object()) {
      throw std::invalid_argument("invalid gateway qualification evidence");
    }
    const auto& src = document.at("source");
    source_revision_ = src.at("stereo_applied_revision").get<std::string>();
    source_calibration_ = src.at("calibration_sha256").get<std::string>();
    source_epoch_ = src.at("configuration_epoch").get<std::uint64_t>();
    source_cadence_ = src.at("minimum_cadence_hz").get<double>();
    source_maximum_frame_ = src.at("maximum_frame_bytes").get<std::size_t>();
    const auto hash = [](const std::string& value) {
      return value.size() == 64U && std::all_of(value.begin(), value.end(), [](char byte) {
        return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
      });
    };
    if (!hash(source_revision_) || !hash(source_calibration_) || source_epoch_ == 0U ||
        !std::isfinite(source_cadence_) || source_cadence_ <= 0.0 || source_cadence_ > 60.0 ||
        source_maximum_frame_ < depthd::wire::kHeaderBytes ||
        source_maximum_frame_ > depthd::wire::kHeaderBytes + depthd::wire::kHardMaximumMetadataBytes +
            depthd::wire::kHardMaximumPayloadBytes) throw std::invalid_argument("invalid qualified source bounds");
    const auto transport = [&](const char* name, std::string& interface) {
      depthd::gateway::QualifiedTransport value;
      const auto tr_it = document.find(name);
      if (tr_it == document.end() || !tr_it->is_object()) return value;
      const auto& tr = *tr_it;
      const auto en_it = tr.find("enabled");
      if (en_it == tr.end() || !en_it->is_boolean() || !en_it->get<bool>()) return value;
      interface = tr.at("interface").get<std::string>();
      if (interface.empty() || interface.size() > 15U || interface.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != std::string::npos) {
        throw std::invalid_argument("invalid qualified interface");
      }
      value.enabled = true;
      value.qualified_payload_bytes_per_second = tr.at("payload_bytes_per_second").get<std::uint64_t>();
      value.maximum_frame_bytes = tr.at("maximum_frame_bytes").get<std::uint64_t>();
      value.maximum_sessions = tr.at("maximum_sessions").get<std::size_t>();
      return value;
    };
    result.ethernet = transport("ethernet", ethernet_interface_);
    result.usb_ethernet = transport("usb_ethernet", usb_interface_);
    if (ethernet_interface_ == usb_interface_) throw std::invalid_argument("qualified interfaces must differ");
    return result;
  }
  [[nodiscard]] depthd::gateway::AdmissionConfiguration engineering(const Arguments& options) {
    depthd::gateway::AdmissionConfiguration result;
    result.preference = depthd::gateway::TransportPreference::kAuto;
    result.ethernet = result.usb_ethernet = {true, true, options.engineering_byte_budget,
        depthd::wire::kHeaderBytes + depthd::wire::kHardMaximumMetadataBytes +
            depthd::wire::kHardMaximumPayloadBytes, options.maximum_sessions};
    result.wifi = {true, true, options.wifi_byte_budget, result.ethernet.maximum_frame_bytes, options.maximum_sessions};
    return result;
  }
  [[nodiscard]] depthd::gateway::AdmissionConfiguration effective_configuration(const Arguments& options) {
    auto result = engineering(options);
    if (qualification_configuration_.ethernet.enabled) result.ethernet = qualification_configuration_.ethernet;
    if (qualification_configuration_.usb_ethernet.enabled) result.usb_ethernet = qualification_configuration_.usb_ethernet;
    return result;
  }
  const Arguments& options_;
  std::string qualification_document_;
  TransportPolicyCache& policy_;
  NetworkInventory inventory_;
  std::string ethernet_interface_{"eth0"}, usb_interface_{"usb0"};
  std::string source_revision_, source_calibration_;
  std::uint64_t source_epoch_{};
  double source_cadence_{};
  std::size_t source_maximum_frame_{};
  depthd::gateway::AdmissionConfiguration qualification_configuration_, traffic_configuration_;
  depthd::gateway::AdmissionController traffic_;
  struct Bucket { double tokens{}; std::chrono::steady_clock::time_point at{}; };
  std::array<Bucket, 3> bandwidth_{};
  struct QualificationStatKey {
    dev_t dev{};
    ino_t ino{};
    off_t size{};
    time_t mtime_sec{};
    long mtime_nsec{};
    time_t ctime_sec{};
    long ctime_nsec{};
    bool operator==(const QualificationStatKey&) const noexcept = default;
  };
  mutable std::mutex qualification_mutex_;
  mutable QualificationStatKey qualification_stat_key_{};
  mutable bool qualification_cached_{false};
  mutable bool qualification_current_value_{false};
  std::mutex bandwidth_mutex_;
  std::mutex memory_mutex_;
  std::size_t memory_bytes_{};
};

// Duplicates remain owned until deregistration. Shutdown and deregistration
// share a lock, so descriptor recycling cannot target an unrelated connection.
class ConnectionRegistry final {
 public:
  class Registration final {
   public:
    Registration(ConnectionRegistry& registry, const int descriptor)
        : registry_(registry), descriptor_(::dup(descriptor)) {
      if (descriptor_ < 0) throw std::runtime_error("cannot track client socket");
      std::lock_guard lock(registry_.mutex_);
      registry_.descriptors_.insert(descriptor_);
      if (registry_.stopped_) ::shutdown(descriptor_, SHUT_RDWR);
    }
    ~Registration() {
      std::lock_guard lock(registry_.mutex_);
      registry_.descriptors_.erase(descriptor_);
      ::close(descriptor_);
    }
   private:
    ConnectionRegistry& registry_;
    int descriptor_;
  };
  void shutdown() noexcept {
    std::lock_guard lock(mutex_);
    stopped_ = true;
    for (const auto descriptor : descriptors_) ::shutdown(descriptor, SHUT_RDWR);
  }
 private:
  std::mutex mutex_;
  std::unordered_set<int> descriptors_;
  bool stopped_{};
};

class StreamSession final {
 public:
  StreamSession(beast::ssl_stream<beast::tcp_stream> stream,
                FrameSource& source, StreamAdmission& admission,
                StreamAdmission::Contract contract, Subscription requested,
                const bool encoded, FrameSource::DemandLease demand,
                FrameSource::DemandLease preview_demand = {})
      : socket_(std::move(stream)), source_(source), admission_(admission),
        contract_(std::move(contract)), requested_(requested), encoded_(encoded), demand_(std::move(demand)),
        preview_demand_(std::move(preview_demand)),
        queue_(contract_.maximum_wire_bytes), tick_(socket_.get_executor()),
        write_deadline_(socket_.get_executor()) {}
  ~StreamSession() { finish(); }
  void run(const http::request<http::string_body>& request, net::io_context& io) {
    io_ = &io;
    beast::get_lowest_layer(socket_).expires_never();
    auto timeout = websocket::stream_base::timeout::suggested(beast::role_type::server);
    timeout.handshake_timeout = std::chrono::seconds(5);
    timeout.idle_timeout = std::chrono::seconds(15);
    timeout.keep_alive_pings = true;
    socket_.set_option(timeout);
    socket_.set_option(websocket::stream_base::decorator([this](websocket::response_type& response) {
      response.set("X-Nuvo-Stream-Qualification", contract_.label);
      response.set("X-Nuvo-Stream-Cadence-Hz", std::to_string(requested_.cadence_hz));
      response.set("X-Nuvo-Stream-Cadence-Semantics", contract_.qualified ? "exact" : "maximum-best-effort");
    }));
    socket_.read_message_max(4096U);
    socket_.binary(true);
    socket_.accept(request);
    subscriber_ = source_.subscribe([this, &io] {
      if (notification_pending_.exchange(true)) return;
      net::post(io, [this] {
        notification_pending_.store(false);
        update();
      });
    });
    read();
    update();
    io.run();
    queue_.close_incomplete();
  }
 private:
  static bool cancel_timer(net::steady_timer& timer) noexcept {
    try {
      timer.cancel();
      return true;
    } catch (const boost::system::system_error&) {
      return false;
    }
  }
  void finish() noexcept {
    if (finished_) return;
    finished_ = true;
    source_.unsubscribe(subscriber_);
    demand_.reset();
    preview_demand_.reset();
    queue_.close_incomplete();
    beast::error_code ignored;
    cancel_timer(tick_);
    cancel_timer(write_deadline_);
    auto& socket = beast::get_lowest_layer(socket_).socket();
    socket.cancel(ignored);
    socket.shutdown(tcp::socket::shutdown_both, ignored);
    socket.close(ignored);
    if (io_) io_->stop();
  }
  void read() {
    socket_.async_read(input_, [this](const beast::error_code& error, std::size_t) {
      // Ping/pong and close are processed by Beast while this read is active.
      // The stream is server-to-client; unsolicited data closes the session.
      if (error || input_.size() != 0U) { finish(); return; }
      if (!finished_) read();
    });
  }
  void send() {
    if (finished_) return;
    if (!admission_.current_policy(contract_)) { finish(); return; }
    auto bytes = queue_.begin_buffered_transmission();
    if (!bytes) return;
    write_deadline_.expires_after(std::chrono::seconds(5));
    write_deadline_.async_wait([this](const beast::error_code& error) {
      if (!error) finish();
    });
    auto buffers = std::make_shared<std::vector<net::const_buffer>>();
    for (const auto part : bytes->parts()) buffers->emplace_back(part.data(), part.size());
    socket_.async_write(*buffers,
        [this, bytes, buffers](const beast::error_code& error, const std::size_t count) {
          if (!cancel_timer(write_deadline_)) { finish(); return; }
          if (finished_) return;
          if (error || count != bytes->size()) { finish(); return; }
          queue_.note_bytes_sent(count);
          queue_.complete_transmission();
          send();
        });
  }
  void update() {
    if (finished_) return;
    try {
      if (stopping.load() || !source_.enabled(encoded_) ||
          (contract_.paired && !source_.enabled(true)) || !admission_.current_policy(contract_)) { finish(); return; }
      const auto now = std::chrono::steady_clock::now();
      auto frame = source_.latest(encoded_, requested_.products, contract_.paired);
      if (!frame.bytes) {
        if (unavailable_since_ == std::chrono::steady_clock::time_point{}) unavailable_since_ = now;
        if (now - unavailable_since_ >= std::chrono::seconds(3)) { finish(); return; }
        tick_.expires_after(std::chrono::milliseconds(100));
        tick_.async_wait([this](const beast::error_code& error) { if (!error) update(); });
        return;
      }
      unavailable_since_ = {};
      if (!admission_.current(contract_, frame, encoded_)) { finish(); return; }
      if (contract_.paired && frame.capture_identity == previous_identity_) previous_ = frame.generation;
      if (frame.generation != previous_ && now >= next_send_) {
        previous_ = frame.generation;
        previous_identity_ = frame.capture_identity;
        if (!encoded_ && !contract_.paired) frame = source_.selected(frame, requested_.products);
        if (!admission_.charge(contract_, frame.bytes->size())) {
          if (contract_.qualified) { finish(); return; }
        } else {
        if (queue_.offer_buffered(frame.bytes) == depthd::gateway::OfferResult::kOversize) {
          finish(); return;
        }
        send();
        }
        next_send_ = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(1.0 / requested_.cadence_hz));
      }
      auto delay = std::chrono::milliseconds(250);
      if (frame.generation != previous_ && next_send_ > now) {
        delay = std::min(delay, std::max(std::chrono::milliseconds(1),
            std::chrono::duration_cast<std::chrono::milliseconds>(next_send_ - now)));
      }
      tick_.expires_after(delay);
      tick_.async_wait([this](const beast::error_code& error) { if (!error) update(); });
    } catch (...) { finish(); }
  }
  websocket::stream<beast::ssl_stream<beast::tcp_stream>> socket_;
  FrameSource& source_;
  StreamAdmission& admission_;
  StreamAdmission::Contract contract_;
  Subscription requested_;
  bool encoded_{};
  FrameSource::DemandLease demand_;
  FrameSource::DemandLease preview_demand_;
  std::chrono::steady_clock::time_point unavailable_since_{};
  depthd::gateway::SessionQueue queue_;
  net::steady_timer tick_, write_deadline_;
  beast::flat_buffer input_;
  std::uint64_t previous_{};
  std::string previous_identity_;
  std::uint64_t subscriber_{};
  std::chrono::steady_clock::time_point next_send_{};
  bool finished_{};
  net::io_context* io_{};
  std::atomic_bool notification_pending_{};
};

void await_clients(const std::atomic_size_t& active) noexcept {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (active.load() != 0U) {
    if (std::chrono::steady_clock::now() >= deadline) {
      std::cerr << "nuvo-gateway: clients did not stop within shutdown deadline\n";
      std::_Exit(2);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

class CalibrationDetectWorker {
 public:
  struct Reply {
    http::status status{http::status::service_unavailable};
    std::string body;
  };

  explicit CalibrationDetectWorker(const Arguments& options) : options_(options) {}
  ~CalibrationDetectWorker() noexcept { stop(); }
  CalibrationDetectWorker(const CalibrationDetectWorker&) = delete;
  CalibrationDetectWorker& operator=(const CalibrationDetectWorker&) = delete;

  void stop() noexcept {
    std::lock_guard lock(mutex_);
    stopped_ = true;
    cleanup_locked();
  }

  [[nodiscard]] Reply detect(const std::string& session_id) {
    std::lock_guard lock(mutex_);
    if (stopped_) {
      return {http::status::service_unavailable,
              "{\"status\":\"error\",\"error\":\"gateway stopping\"}\n"};
    }
    const bool direct_exec =
        !options_.calibration_tool.empty() &&
        ::access(options_.calibration_tool.c_str(), X_OK) == 0;
    const bool python_script =
        !direct_exec && !options_.calibration_tool.empty() &&
        options_.calibration_tool.extension() == ".py" &&
        ::access(options_.calibration_tool.c_str(), R_OK) == 0 &&
        ::access("/usr/bin/python3", X_OK) == 0;
    if (!direct_exec && !python_script) {
      return {http::status::not_implemented,
              "{\"status\":\"error\",\"error\":\"calibration detection tool unavailable\"}\n"};
    }
    const std::string request = "{\"session_id\":\"" + session_id + "\"}\n";
    for (int attempt = 0; attempt < 2; ++attempt) {
      if (!ensure_started_locked()) {
        return {http::status::service_unavailable,
                "{\"status\":\"error\",\"error\":\"failed to start calibration detection worker\"}\n"};
      }
      if (!write_all_locked(request, 2000)) {
        cleanup_locked();
        continue;
      }
      std::string line;
      const auto read_state = read_line_locked(line, 3500, 256U * 1024U);
      if (read_state == ReadState::kEof && attempt == 0) {
        cleanup_locked();
        continue;
      }
      if (read_state != ReadState::kOk || line.empty()) {
        cleanup_locked();
        return {http::status::service_unavailable,
                "{\"status\":\"error\",\"error\":\"calibration detection timed out\"}\n"};
      }
      if (line.back() != '\n') line.push_back('\n');
      http::status code = http::status::service_unavailable;
      if (line.find("\"status\":\"ok\"") != std::string::npos) {
        code = http::status::ok;
      } else if (line.find("\"code\":\"session_not_found\"") != std::string::npos ||
                 line.find("\"code\":\"invalid_session\"") != std::string::npos ||
                 line.find("\"code\":\"invalid_request\"") != std::string::npos) {
        code = http::status::bad_request;
      }
      return {code, std::move(line)};
    }
    return {http::status::service_unavailable,
            "{\"status\":\"error\",\"error\":\"calibration detection worker unavailable\"}\n"};
  }

 private:
  enum class ReadState { kOk, kEof, kError };

  void cleanup_locked() noexcept {
    if (to_child_ >= 0) {
      ::close(to_child_);
      to_child_ = -1;
    }
    if (from_child_ >= 0) {
      ::close(from_child_);
      from_child_ = -1;
    }
    if (pid_ > 0) {
      int status = 0;
      bool reaped = false;
      for (int step = 0; step < 20; ++step) {
        const pid_t result = ::waitpid(pid_, &status, WNOHANG);
        if (result == pid_ || (result < 0 && errno == ECHILD)) {
          reaped = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
      }
      if (!reaped) {
        (void)::kill(pid_, SIGTERM);
        for (int step = 0; step < 20; ++step) {
          const pid_t result = ::waitpid(pid_, &status, WNOHANG);
          if (result == pid_ || (result < 0 && errno == ECHILD)) {
            reaped = true;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
      }
      if (!reaped) {
        (void)::kill(pid_, SIGKILL);
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
      }
      pid_ = -1;
    }
  }

  bool ensure_started_locked() noexcept {
    if (pid_ > 0) {
      int status = 0;
      const pid_t state = ::waitpid(pid_, &status, WNOHANG);
      if (state == 0) return true;
      pid_ = -1;
      cleanup_locked();
    }
    int in_pipe[2]{-1, -1};
    int out_pipe[2]{-1, -1};
    if (::pipe2(in_pipe, O_CLOEXEC) != 0) return false;
    if (::pipe2(out_pipe, O_CLOEXEC) != 0) {
      ::close(in_pipe[0]);
      ::close(in_pipe[1]);
      return false;
    }
    std::string python_bin = "/usr/bin/python3";
    std::string tool = options_.calibration_tool.string();
    std::string subcmd = "web-detect-worker";
    std::string state_flag = "--state-root";
    std::string state_val = options_.calibration_state_root.string();
    std::string sock_flag = "--data-socket";
    std::string sock_val = options_.data_socket.string();
    std::string idle_flag = "--idle-timeout";
    std::string idle_val = "15";
    const bool use_python = ::access(tool.c_str(), X_OK) != 0 &&
                            options_.calibration_tool.extension() == ".py";
    std::array<char*, 10> argv{};
    std::size_t argc_index = 0U;
    if (use_python) argv[argc_index++] = python_bin.data();
    argv[argc_index++] = tool.data();
    argv[argc_index++] = subcmd.data();
    argv[argc_index++] = state_flag.data();
    argv[argc_index++] = state_val.data();
    argv[argc_index++] = sock_flag.data();
    argv[argc_index++] = sock_val.data();
    argv[argc_index++] = idle_flag.data();
    argv[argc_index++] = idle_val.data();
    argv[argc_index] = nullptr;
    const pid_t child = ::fork();
    if (child < 0) {
      ::close(in_pipe[0]);
      ::close(in_pipe[1]);
      ::close(out_pipe[0]);
      ::close(out_pipe[1]);
      return false;
    }
    if (child == 0) {
      (void)::dup2(in_pipe[0], STDIN_FILENO);
      (void)::dup2(out_pipe[1], STDOUT_FILENO);
      const int devnull = ::open("/dev/null", O_WRONLY);
      if (devnull >= 0) {
        (void)::dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO) ::close(devnull);
      }
      ::close(in_pipe[0]);
      ::close(in_pipe[1]);
      ::close(out_pipe[0]);
      ::close(out_pipe[1]);
      const long max_fd = std::min<long>(::sysconf(_SC_OPEN_MAX), 1024L);
      for (int fd = 3; fd < max_fd; ++fd) ::close(fd);
      ::execv(argv[0], argv.data());
      ::_exit(127);
    }
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    to_child_ = in_pipe[1];
    from_child_ = out_pipe[0];
    pid_ = child;
    return true;
  }

  bool write_all_locked(const std::string& data, int timeout_ms) noexcept {
    std::size_t sent = 0;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (sent < data.size()) {
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now()).count();
      if (remaining <= 0) return false;
      pollfd fd{to_child_, POLLOUT, 0};
      const int ready = ::poll(&fd, 1, static_cast<int>(remaining));
      if (ready < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      if (ready == 0 || (fd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
      const ssize_t written = ::write(to_child_, data.data() + sent, data.size() - sent);
      if (written <= 0) {
        if (written < 0 && errno == EINTR) continue;
        return false;
      }
      sent += static_cast<std::size_t>(written);
    }
    return true;
  }

  ReadState read_line_locked(std::string& output, int timeout_ms,
                             std::size_t limit) noexcept {
    output.clear();
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::array<char, 4096> chunk{};
    while (output.size() < limit) {
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now()).count();
      if (remaining <= 0) return ReadState::kError;
      pollfd fd{from_child_, POLLIN, 0};
      const int ready = ::poll(&fd, 1, static_cast<int>(remaining));
      if (ready < 0) {
        if (errno == EINTR) continue;
        return ReadState::kError;
      }
      if (ready == 0) return ReadState::kError;
      const ssize_t count = ::read(
          from_child_, chunk.data(),
          std::min(chunk.size(), limit - output.size()));
      if (count < 0) {
        if (errno == EINTR) continue;
        return ReadState::kError;
      }
      if (count == 0) {
        return output.empty() ? ReadState::kEof : ReadState::kError;
      }
      for (ssize_t i = 0; i < count; ++i) {
        if (chunk[static_cast<std::size_t>(i)] == '\n') {
          return ReadState::kOk;
        }
        output.push_back(chunk[static_cast<std::size_t>(i)]);
      }
    }
    return ReadState::kError;
  }

  const Arguments& options_;
  std::mutex mutex_;
  pid_t pid_{-1};
  int to_child_{-1};
  int from_child_{-1};
  bool stopped_{false};
};

[[nodiscard]] Response route(const http::request<http::string_body>& request,
                             const Arguments& options, const std::string& claim,
                             Sessions& sessions, FrameSource& source,
                             CalibrationDetectWorker& detect_worker,
                             const FrameSource::Snapshot* admitted_snapshot = nullptr,
                             const std::string& connection = "{}",
                             const std::string& inventory = "") {
  const auto full_target = std::string_view(request.target());
  const auto path = full_target.substr(0, full_target.find('?'));
  const auto target = path == "/api/v1/frame/latest" || path == "/api/v1/encoded/latest" ? path : full_target;
  if (target.size() > 2048U || !valid_origin(request)) {
    return text_response(http::status::forbidden, "application/json",
                         "{\"error\":\"origin rejected\"}\n", request.version());
  }
  if (request.method() == http::verb::get && target == "/api/v1/session") {
    // Browser access is automatic. Keep a bounded cookie/CSRF session rather
    // than making every administrative endpoint unauthenticated. Browsers
    // omit Origin on ordinary GETs, so also reject foreign Fetch Metadata.
    const auto site = request["Sec-Fetch-Site"];
    if (!site.empty() && site != "same-origin" && site != "none") {
      return text_response(http::status::forbidden, "application/json",
                           "{\"error\":\"origin rejected\"}\n", request.version());
    }
    const auto existing = sessions.csrf_for(cookie_value(
        request[http::field::cookie], "nuvo_session"));
    std::optional<Sessions::Created> created;
    if (!existing) {
      created = sessions.create();
      if (!created) {
        return text_response(http::status::service_unavailable, "application/json",
                             "{\"error\":\"session capacity reached\"}\n", request.version());
      }
    }
    const auto& csrf = existing ? *existing : created->csrf;
    auto result = text_response(http::status::ok, "application/json",
        "{\"role\":\"admin\",\"csrf\":\"" + csrf +
        "\",\"needs_owner_password\":false}\n", request.version());
    if (created) {
      result.set(http::field::set_cookie, "nuvo_session=" + created->session +
                  "; Path=/; Secure; HttpOnly; SameSite=Strict");
    }
    return result;
  }
  if (request.method() == http::verb::post && target == "/api/v1/session") {
    // Re-authentication by an already authenticated cookie must not abandon
    // a twelve-hour session and consume another slot in the bounded pool.
    if (const auto existing = sessions.csrf_for(cookie_value(
            request[http::field::cookie], "nuvo_session"))) {
      return text_response(http::status::ok, "application/json",
          "{\"role\":\"admin\",\"csrf\":\"" + *existing +
          "\",\"needs_owner_password\":" +
          (needs_owner_password(options) ? "true" : "false") + "}\n", request.version());
    }
    // Reserve capacity before consuming a single-use setup code.
    auto session = sessions.create();
    if (!session) {
      return text_response(http::status::service_unavailable, "application/json",
                           "{\"error\":\"session capacity reached\"}\n", request.version());
    }
    bool accepted = authenticated(request, claim, sessions);
    bool needs_password = false;
    if (!accepted) {
      try {
        std::string secret;
        if (!request.body().empty() && request.body().size() <= 2048U) {
          const auto body = parse_json(request.body());
          if (body.is_object() && body.size() == 1U && body.contains("secret") &&
              body.at("secret").is_string()) {
            secret = body.at("secret").get<std::string>();
          }
        } else {
          const std::string authorization(request[http::field::authorization]);
          if (authorization.starts_with("Bearer ")) secret = authorization.substr(7);
        }
        if (!secret.empty() && secret.size() <= 1024U) {
          if (equal_secret(secret, claim)) {
            accepted = true;
            needs_password = needs_owner_password(options);
          } else {
            const auto result = setup_agent(options, "setup.authenticate", "secret", secret);
            accepted = result.value("authenticated", false);
            needs_password = result.value("needs_owner_password", false);
          }
        }
      } catch (const std::exception&) { accepted = false; }
    } else {
      needs_password = needs_owner_password(options);
    }
    if (!accepted) {
      sessions.remove(session->session);
      return text_response(http::status::unauthorized, "application/json",
                           "{\"error\":\"invalid device password or setup code\"}\n",
                           request.version());
    }
    const auto body = "{\"role\":\"admin\",\"csrf\":\"" +
                      session->csrf + "\",\"needs_owner_password\":" + (needs_password ? "true" : "false") + "}\n";
    auto result = text_response(http::status::ok, "application/json", body,
                                request.version());
    result.set(http::field::set_cookie,
               "nuvo_session=" + session->session +
                   "; Path=/; Secure; HttpOnly; SameSite=Strict");
    return result;
  }
  if (target.starts_with("/api/") &&
      !authenticated(request, claim, sessions)) {
    return text_response(http::status::unauthorized, "application/json",
                         "{\"error\":\"authentication required\"}\n",
                         request.version());
  }
  if (request.method() == http::verb::get && target == "/api/v1/setup/status") {
    try {
      return response(http::status::ok, "application/json",
                      system_agent(options, "{\"operation\":\"setup.status\"}", 10), request.version());
    } catch (const std::exception&) {
      return text_response(http::status::service_unavailable, "application/json",
                           "{\"error\":\"setup status unavailable\"}\n", request.version());
    }
  }
  if (request.method() == http::verb::get && target == "/api/v1/diagnostics") {
    try {
      return response(http::status::ok, "application/json",
                      system_agent(options, "{\"operation\":\"diagnostics.status\"}", 30), request.version());
    } catch (const std::exception&) {
      return text_response(http::status::service_unavailable, "application/json",
                           "{\"error\":\"Diagnostics unavailable; inspect nuvoctl diagnostics --json\"}\n", request.version());
    }
  }
  if (request.method() != http::verb::get &&
      request.method() != http::verb::head && !valid_csrf(request, sessions)) {
    return text_response(http::status::forbidden, "application/json",
                         "{\"error\":\"CSRF token rejected\"}\n",
                         request.version());
  }
  if (request.method() == http::verb::delete_ && target == "/api/v1/session") {
    // The ordinary authentication, origin and CSRF checks above protect this
    // operation. Only the caller's cookie is removed; other sessions survive.
    sessions.remove(std::string(cookie_value(request[http::field::cookie], "nuvo_session")));
    auto result = text_response(http::status::ok, "application/json",
                                "{\"closed\":true}\n", request.version());
    result.set(http::field::set_cookie,
               "nuvo_session=; Path=/; Max-Age=0; Secure; HttpOnly; SameSite=Strict");
    return result;
  }
  if (request.method() == http::verb::post && target == "/api/v1/setup/owner") {
    try {
      const auto body = parse_json(request.body());
      if (!body.is_object() || body.size() != 1U || !body.contains("password") ||
          !body.at("password").is_string()) {
        throw std::invalid_argument("invalid owner password request");
      }
      const auto password = body.at("password").get<std::string>();
      if (password.size() < 12U || password.size() > 1024U) throw std::invalid_argument("invalid password length");
      (void)setup_agent(options, "setup.owner", "password", password);
      return text_response(http::status::ok, "application/json", "{\"owner_configured\":true}\n", request.version());
    } catch (const std::exception&) {
      return text_response(http::status::bad_request, "application/json", "{\"error\":\"could not set password; use 12 through 256 characters\"}\n", request.version());
    }
  }
  if (request.method() == http::verb::get && target == "/api/v1/transport") {
    const auto policy = source.transport_policy();
    std::string transaction = "null";
    try {
      const auto reply = system_agent(options, "{\"operation\":\"transport.status\"}", 2);
      if (agent_succeeded(reply)) {
        const auto document = parse_json(std::string_view(reinterpret_cast<const char*>(reply.data()), reply.size()));
        if (document.is_object() && document.contains("result") && document.at("result").is_object()) {
          const auto& res = document.at("result");
          const auto status = json_string_or(res, "status");
          if (status == "no_pending_change" || status == "pending" || status == "expired" ||
              status == "confirmed" || status == "rolled_back") {
            transaction = "{\"status\":\"" + status + "\"";
            if (const auto exp_it = res.find("expires_unix_ns");
                exp_it != res.end() && exp_it->is_number_unsigned()) {
              transaction += ",\"expires_unix_ns\":" + std::to_string(exp_it->get<std::uint64_t>());
            }
            transaction += "}";
          }
        }
      }
    } catch (const std::exception&) {
      // Policy remains observable when its privileged transaction service is unavailable.
    }
    return text_response(http::status::ok, "application/json",
                         "{\"schema_version\":1,\"preference\":\"" + policy.preference +
                             "\",\"wifi_enabled\":" + (policy.wifi_permission() ? "true" : "false") +
                             ",\"wifi_enabled_explicit\":" + (policy.wifi_enabled ? "true" : "false") +
                             ",\"valid\":" + (policy.valid ? "true" : "false") +
                             ",\"transaction\":" + transaction +
                             ",\"connection\":" + connection + inventory + "}\n",
                         request.version());
  }
  if (target == "/api/v1/stereo" || target == "/api/v1/exposure" ||
      target == "/api/v1/encoding") {
    const auto path = target == "/api/v1/stereo" ? options.stereo_control_file
                      : target == "/api/v1/exposure" ? options.exposure_control_file
                                                     : options.encoding_config_file;
    const auto kind = target == "/api/v1/stereo" ? "stereo" :
                      target == "/api/v1/exposure" ? "exposure" : "encoding";
    try {
      if (request.method() == http::verb::get) {
        auto bytes = read_file(path, 4096U);
        const auto revision = depthd::revision::sha256_hex(std::string_view(
            reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        auto result = response(http::status::ok, "application/json",
                               std::move(bytes), request.version());
        result.set(http::field::etag, "\"" + revision + "\"");
        result.set("X-Nuvo-Configuration-State", "requested");
        return result;
      }
      if (request.method() == http::verb::post) {
        const auto match = request[http::field::if_match];
        if (match.empty()) {
          return text_response(static_cast<http::status>(428), "application/json",
              "{\"error\":\"If-Match required; load configuration before saving\"}\n",
              request.version());
        }
        const std::string expected(match);
        if (expected.size() != 66U || expected.front() != '"' ||
            expected.back() != '"' ||
            !std::all_of(expected.begin() + 1, expected.end() - 1,
                [](const char value) { return (value >= '0' && value <= '9') ||
                                             (value >= 'a' && value <= 'f'); }) ||
            request.body().size() > 4096U) {
          return text_response(http::status::bad_request, "application/json",
              "{\"error\":\"invalid configuration or strong If-Match ETag\"}\n",
              request.version());
        }
        const auto current = read_file(path, 4096U);
        if (expected != "\"" + depthd::revision::sha256_hex(std::string_view(
            reinterpret_cast<const char*>(current.data()), current.size())) + "\"") {
          return text_response(http::status::precondition_failed, "application/json",
              "{\"error\":\"configuration changed; reload before saving\"}\n",
              request.version());
        }
        // This check is repeated while holding the privileged writer's lock.
        // The receipt contains the exact saved JSON; a later writer cannot
        // cause this response to acknowledge another request's configuration.
        const auto reply = system_agent(options,
            "{\"operation\":\"" + std::string(kind) + ".update\",\"expected_revision\":\"\\\"" +
            expected.substr(1U, 64U) + "\\\"\",\"configuration\":" + request.body() + "}");
        const auto document = parse_json(std::string_view(reinterpret_cast<const char*>(reply.data()), reply.size()));
        if (!document.is_object() || json_string_or(document, "status") != "ok") {
          return response(json_string_or(document, "error_code") == "precondition_failed"
                              ? http::status::precondition_failed : http::status::bad_request,
                          "application/json", reply, request.version());
        }
        const auto& res = document.at("result");
        const auto saved = res.at("configuration_json").get<std::string>();
        const auto saved_revision = res.at("requested_revision").get<std::string>();
        if (depthd::revision::sha256_hex(saved) != saved_revision) {
          throw std::runtime_error("invalid configuration receipt");
        }
        auto result = text_response(http::status::accepted, "application/json", saved,
                                    request.version());
        result.set(http::field::etag, "\"" + saved_revision + "\"");
        result.set("X-Nuvo-Configuration-State", "pending");
        return result;
      }
    } catch (const std::exception&) {
      return text_response(http::status::service_unavailable, "application/json",
                           "{\"error\":\"configuration control unavailable\"}\n",
                           request.version());
    }
  }
  if (request.method() == http::verb::get) {
    if (const auto session = calibration_session_query(
            target, "/api/v1/calibration/detect")) {
      auto reply = detect_worker.detect(*session);
      return text_response(reply.status, "application/json",
                           std::move(reply.body), request.version());
    }
    if (const auto session = calibration_session_query(
            target, "/api/v1/calibration")) {
      try {
        auto result = system_agent(
            options, "{\"operation\":\"calibration.status\",\"session_id\":\"" +
                         *session + "\"}");
        return response(agent_succeeded(result) ? http::status::ok
                                                : http::status::bad_request,
                        "application/json", std::move(result), request.version());
      } catch (const std::exception&) {
        return text_response(http::status::service_unavailable,
                             "application/json",
                             "{\"error\":\"calibration status unavailable\"}\n",
                             request.version());
      }
    }
    for (const std::string_view side : {"left", "right"}) {
      const auto path = "/api/v1/calibration/preview/" + std::string(side);
      if (const auto session = calibration_session_query(target, path)) {
        try {
          const auto image = options.calibration_state_root /
              "calibration-sessions" / *session /
              ("preview-" + std::string(side) + ".jpg");
          return response(http::status::ok, "image/jpeg",
                          read_file(image, 8U * 1024U * 1024U),
                          request.version());
        } catch (const std::exception&) {
          return text_response(http::status::not_found, "application/json",
                               "{\"error\":\"calibration preview unavailable\"}\n",
                               request.version());
        }
      }
    }
  }
  if (request.method() == http::verb::post &&
      target == "/api/v1/calibration/session") {
    if (request.body().size() > 6144U) {
      return text_response(http::status::bad_request, "application/json",
                           "{\"error\":\"calibration configuration too large\"}\n",
                           request.version());
    }
    try {
      auto result = system_agent(
          options, "{\"operation\":\"calibration.create\",\"configuration\":" +
                       request.body() + "}");
      return response(agent_succeeded(result) ? http::status::ok
                                              : http::status::bad_request,
                      "application/json", std::move(result), request.version());
    } catch (const std::exception&) {
      return text_response(http::status::bad_request, "application/json",
                           "{\"error\":\"calibration session request failed\"}\n",
                           request.version());
    }
  }
  if (request.method() == http::verb::post &&
      (target == "/api/v1/calibration/capture" ||
       target == "/api/v1/calibration/solve" ||
       target == "/api/v1/calibration/activate" ||
       target == "/api/v1/calibration/rollback")) {
    std::string_view operation = "calibration.rollback";
    if (target.ends_with("capture")) operation = "calibration.capture";
    else if (target.ends_with("solve")) operation = "calibration.solve";
    else if (target.ends_with("activate")) operation = "calibration.activate";
    try {
      auto result = system_agent(
          options, calibration_agent_request(operation, request.body()));
      return response(agent_succeeded(result) ? http::status::ok
                                              : http::status::bad_request,
                      "application/json", std::move(result), request.version());
    } catch (const std::exception&) {
      return text_response(http::status::bad_request, "application/json",
                           "{\"error\":\"calibration operation failed\"}\n",
                           request.version());
    }
  }
  if (request.method() == http::verb::post &&
      target == "/api/v1/transport/stage") {
    try {
      const auto patch = parse_transport(request.body(), true);
      if (patch.preference == "off") {
        throw std::invalid_argument(
            "turning all data transports off requires physical nuvoctl confirmation");
      }
      auto command = std::string("{\"operation\":\"transport.stage\"");
      if (patch.preference) command += ",\"preference\":\"" + *patch.preference + "\"";
      if (patch.wifi_enabled) command += std::string(",\"wifi_enabled\":") + (*patch.wifi_enabled ? "true" : "false");
      auto result = system_agent(options, command + "}");
      if (agent_succeeded(result)) (void)source.transport_policy(true);
      const auto status = agent_succeeded(result) ? http::status::ok
                                                  : http::status::bad_request;
      return response(status, "application/json", std::move(result),
                      request.version());
    } catch (const std::exception&) {
      return text_response(http::status::bad_request, "application/json",
                           "{\"error\":\"control request failed\"}\n",
                           request.version());
    }
  }
  if (request.method() == http::verb::post &&
      (target == "/api/v1/transport/confirm" ||
       target == "/api/v1/transport/rollback")) {
    const auto operation = target.ends_with("confirm")
                               ? "transport.confirm"
                               : "transport.rollback";
    try {
      auto result = system_agent(options, "{\"operation\":\"" +
                                              std::string(operation) + "\"}");
      if (agent_succeeded(result)) (void)source.transport_policy(true);
      const auto status = agent_succeeded(result) ? http::status::ok
                                                  : http::status::bad_request;
      return response(status, "application/json", std::move(result),
                      request.version());
    } catch (const std::exception&) {
      return text_response(http::status::bad_request, "application/json",
                           "{\"error\":\"control request failed\"}\n",
                           request.version());
    }
  }
  if (request.method() == http::verb::get && target == "/api/v1/health") {
    try {
      return response(http::status::ok, "application/json",
                      read_file(options.status_file, 64U * 1024U),
                      request.version());
    } catch (const std::exception&) {
      return text_response(http::status::service_unavailable, "application/json",
                           "{\"schema_version\":1,\"status\":\"camera_unavailable\"}\n",
                           request.version());
    }
  }
  if (request.method() == http::verb::get && target == "/api/v1/capabilities") {
    const auto consumers = source.consumers();
    auto capabilities = std::string(
        "{\"schema_version\":1,\"products\":[\"left_rectified\","
        "\"right_rectified\",\"disparity\",\"depth\",\"confidence\","
        "\"validity\",\"left_mono\",\"right_mono\",\"left_rgb\",\"right_rgb\","
        "\"left_rectified_rgb\",\"right_rectified_rgb\",\"rectified_stereo\",\"rectified_stereo_rgb\"],\"depth_unit\":\"metres\","
        "\"capture_controls\":[\"manual_exposure\",\"stereo_auto_exposure\"],"
        "\"calibration\":{\"target\":\"charuco\",\"raw_solver_frames\":true,"
        "\"encoded_positioning_preview\":true,\"holdout_validation\":true},"
        "\"transports\":[\"ethernet\",\"usb_ethernet\",\"wifi\"],"
        "\"stream_admission\":{\"exact_requires_measured_qualification\":true,"
        "\"default_stream\":\"best_effort\",\"engineering_interface\":\"") +
        options.engineering_interface +
        "\",\"raw_maximum_wire_bytes\":16777216,\"encoded_maximum_wire_bytes\":4194304,"
        "\"session_memory_budget_bytes\":67108864,\"demand_driven\":true},"
#if defined(DEPTHD_WITH_IMAGE_ENCODER)
        "\"paired_stream\":{\"supported\":true,\"path\":\"/api/v1/paired/stream\",\"protocol\":\"NVP1\","
        "\"maximum_wire_bytes\":20971552,\"association_history_maximum_bytes\":33554432,"
        "\"association_history_maximum_frames\":16,\"concurrent_lanes\":1,\"lane_selection\":\"image_only_or_matcher\"},"
        "\"encoded_streams\":[\"h264\",\"jpeg\"],"
        "\"encoded_sources\":[\"left_color\",\"right_color\","
        "\"left_rectified\",\"right_rectified\",\"disparity\",\"depth\","
        "\"left_mono\",\"right_mono\",\"left_rgb\",\"right_rgb\",\"left_rectified_rgb\","
        "\"right_rectified_rgb\",\"rectified_stereo\",\"rectified_stereo_rgb\",\"raw_stereo\"],"
#else
        "\"paired_stream\":{\"supported\":false},"
#endif
        "\"connection\":" + connection + ",\"active_consumers\":{\"raw\":" +
        std::to_string(consumers.first) + ",\"encoded\":" + std::to_string(consumers.second) + "}," +
        "\"wifi_enabled\":" + (source.transport_policy().wifi_permission() ? "true" : "false") + "," +
        "\"transport_preference\":\"" + source.transport_policy().preference +
        "\",\"protocol\":\"NuvoStream/1.0\"}\n";
    return text_response(
        http::status::ok, "application/json",
        capabilities,
        request.version());
  }
  if (request.method() == http::verb::get && target == "/api/v1/frame/latest") {
    if (!source.enabled(false)) {
      return text_response(http::status::service_unavailable, "application/json",
                           "{\"error\":\"data transport is disabled\"}\n",
                           request.version());
    }
    try {
      // Snapshot bodies may only copy the exact immutable bytes covered by a
      // live admission reservation. Looking up latest again could select a
      // larger publication after reserving capacity for the previous one.
      if (!admitted_snapshot || !admitted_snapshot->bytes) {
        throw std::runtime_error("no admitted local frame available");
      }
      const auto& frame = *admitted_snapshot;
      return response(http::status::ok, "application/vnd.nuvo.frame-set",
                      frame.bytes->copy(),
                      request.version());
    } catch (const std::exception&) {
      return text_response(http::status::service_unavailable, "application/json",
                           "{\"error\":\"no frame available\"}\n",
                           request.version());
    }
  }
#if defined(DEPTHD_WITH_IMAGE_ENCODER)
  if (request.method() == http::verb::get &&
      target == "/api/v1/encoded/latest") {
    if (!source.enabled(true)) {
      return text_response(http::status::service_unavailable,
                           "application/json",
                           "{\"error\":\"encoded stream is disabled\"}\n",
                           request.version());
    }
    try {
      if (!admitted_snapshot || !admitted_snapshot->bytes) {
        throw std::runtime_error("no admitted encoded frame available");
      }
      const auto& frame = *admitted_snapshot;
      return response(http::status::ok,
                      "application/vnd.nuvo.encoded-image",
                      frame.bytes->copy(),
                      request.version());
    } catch (const std::exception&) {
      return text_response(http::status::service_unavailable,
                           "application/json",
                           "{\"error\":\"no encoded frame available\"}\n",
                           request.version());
    }
  }
#endif
  if (request.method() != http::verb::get) {
    return text_response(http::status::method_not_allowed, "application/json",
                         "{\"error\":\"method not allowed\"}\n",
                         request.version());
  }
  std::filesystem::path file;
  std::string_view type;
  if (target == "/" || target == "/index.html") {
    file = options.web_root / "index.html";
    type = "text/html; charset=utf-8";
  } else if (target == "/app.js" || target == "/device-settings.js" ||
             target == "/frame-codec.js") {
    file = options.web_root / std::string(target.substr(1));
    type = "text/javascript; charset=utf-8";
  } else if (target == "/styles.css") {
    file = options.web_root / std::string(target.substr(1));
    type = "text/css; charset=utf-8";
  } else if (target == "/assets/fonts/hanken-grotesk-400.ttf" ||
             target == "/assets/fonts/hanken-grotesk-500.ttf" ||
             target == "/assets/fonts/hanken-grotesk-600.ttf") {
    file = options.web_root / std::string(target.substr(1));
    type = "font/ttf";
  } else if (target == "/depth-profiles.json") {
    file = options.web_root / "depth-profiles.json";
    type = "application/json";
  } else {
    return text_response(http::status::not_found, "application/json",
                         "{\"error\":\"not found\"}\n", request.version());
  }
  try {
    auto asset = response(http::status::ok, type,
                          read_file(file, 2U * 1024U * 1024U),
                          request.version());
    if (target.starts_with("/assets/fonts/")) {
      asset.set("Cache-Control", "public, max-age=31536000, immutable");
    }
    return asset;
  } catch (const std::exception&) {
    return text_response(http::status::not_found, "application/json",
                         "{\"error\":\"UI asset missing\"}\n", request.version());
  }
}

void serve(tcp::socket socket, ssl::context& context, const Arguments& options,
           const std::string& claim, Sessions& sessions,
           std::atomic_size_t& active, FrameSource& source,
           CalibrationDetectWorker& detect_worker,
           ConnectionRegistry& connections, StreamAdmission& admission,
           std::atomic_size_t& idle_http) noexcept {
  struct Done { std::atomic_size_t& value; ~Done() { --value; } } done{active};
  struct IdleLease {
    std::atomic_size_t& count; bool held{};
    void release() { if (held) { --count; held = false; } }
    ~IdleLease() { release(); }
    bool acquire(std::size_t limit) {
      auto current = count.load();
      while (current < limit) {
        if (count.compare_exchange_weak(current, current + 1U)) { held = true; return true; }
      }
      return false;
    }
  } idle{idle_http};
  try {
    ConnectionRegistry::Registration registration(connections, socket.native_handle());
    const auto interface = admission.receiving_interface_for(socket);
    const auto local_address = socket.local_endpoint().address().to_string();
    const timeval timeout{5, 0};
    if (::setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO,
                     &timeout, sizeof(timeout)) != 0 ||
        ::setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDTIMEO,
                     &timeout, sizeof(timeout)) != 0) {
      throw std::runtime_error("cannot set client socket deadline");
    }
    net::io_context client_io;
    const auto protocol = socket.local_endpoint().protocol();
    tcp::socket client_socket(client_io, protocol, socket.release());
    beast::ssl_stream<beast::tcp_stream> stream(std::move(client_socket), context);
    beast::get_lowest_layer(stream).expires_after(std::chrono::seconds(10));
    stream.handshake(ssl::stream_base::server);
    beast::flat_buffer buffer;
    const auto connected_at = std::chrono::steady_clock::now();
    for (std::size_t request_count = 0; request_count < 32U && !stopping.load(); ++request_count) {
    http::request_parser<http::string_body> parser;
    parser.body_limit(64U * 1024U);
    http::read(stream, buffer, parser);
    idle.release();
    const auto websocket_target = std::string_view(parser.get().target());
    const auto websocket_path = websocket_target.substr(0U, websocket_target.find('?'));
    if (websocket::is_upgrade(parser.get()) &&
        (websocket_path == "/api/v1/stream" ||
         websocket_path == "/api/v1/paired/stream" ||
         websocket_path == "/api/v1/encoded/stream")) {
      if (!valid_origin(parser.get()) ||
          !authenticated(parser.get(), claim, sessions)) {
        auto denied = text_response(
            http::status::unauthorized, "application/json",
            "{\"error\":\"authenticated same-origin session required\"}\n",
            parser.get().version());
        http::write(stream, denied);
        beast::error_code ignored;
        stream.shutdown(ignored);
        return;
      }
      bool upgraded{};
      try {
        const bool encoded = websocket_path == "/api/v1/encoded/stream";
        const bool paired = websocket_path == "/api/v1/paired/stream";
        auto requested = subscription(websocket_target, encoded);
        if (paired && requested.delivery == "auto") {
          requested.delivery = "best_effort"; requested.exact = false; requested.automatic = false;
        }
        if (paired && requested.delivery != "best_effort")
          throw std::invalid_argument("paired stream requires best_effort delivery");
#if defined(DEPTHD_WITH_IMAGE_ENCODER)
        if (encoded && websocket_target.find("cadence_hz=") == std::string_view::npos) {
          requested.cadence_hz = encoding_configuration(options).cadence_hz;
        }
#endif
        admission.preflight(requested, interface, encoded);
        auto demand = source.acquire(encoded, requested.products, requested.cadence_hz, paired);
        auto preview_demand = paired ? source.acquire(true, 0U, requested.cadence_hz) : FrameSource::DemandLease{};
        auto frame = source.enabled(encoded) && (!paired || source.enabled(true))
            ? source.wait_ready(encoded, requested.products, std::chrono::seconds(3), paired) : FrameSource::Snapshot{};
        if (!frame.bytes) {
          auto denied = text_response(http::status::service_unavailable, "application/json",
              "{\"error\":\"no complete source frame available\"}\n", parser.get().version());
          http::write(stream, denied);
          return;
        }
        if (!encoded && !paired) frame = source.selected(frame, requested.products);
        auto contract = admission.admit(requested, interface, paired ? frame.raw_bytes : frame.bytes,
                                       encoded, paired ? frame.bytes->size() : 0U,
                                       paired ? frame.bytes->retained_size() : 0U,
                                       frame.parsed_metadata.get());
        upgraded = true;
        StreamSession session(std::move(stream), source, admission, std::move(contract),
                              requested, encoded, std::move(demand), std::move(preview_demand));
        session.run(parser.get(), client_io);
      } catch (const std::invalid_argument&) {
        if (upgraded) return;
        auto denied = text_response(http::status::bad_request, "application/json",
            "{\"error\":\"invalid stream product/cadence subscription\"}\n", parser.get().version());
        http::write(stream, denied);
      } catch (const std::exception& error) {
        // Admission exceptions occur before the TLS stream is moved. A failed
        // upgraded connection is handled by its session's bounded close path.
        if (!upgraded && beast::get_lowest_layer(stream).socket().is_open()) {
          auto denied = text_response(http::status::conflict, "application/json",
              std::string("{\"error\":\"") + error.what() + "\"}\n", parser.get().version());
          http::write(stream, denied);
        }
      }
      return;
    }
    if (parser.get().method() == http::verb::get && valid_origin(parser.get()) && authenticated(parser.get(), claim, sessions) &&
        (websocket_path == "/api/v1/frame/latest" || websocket_path == "/api/v1/encoded/latest")) {
      const bool encoded = websocket_path == "/api/v1/encoded/latest";
        bool response_started{};
        try {
          auto requested = subscription(websocket_target, encoded);
          // A one-shot response does not reserve the plain stream's 10 Hz
          // contract. Its complete bytes still consume the shared token budget,
          // which limits repeated callers independently of this demand hint.
          if (websocket_target.find("cadence_hz=") == std::string_view::npos) requested.cadence_hz = 1.0;
          admission.preflight(requested, interface, encoded);
          auto demand = source.acquire(encoded, requested.products, requested.cadence_hz);
          auto frame = source.enabled(encoded) ? source.wait_ready(encoded, requested.products) : FrameSource::Snapshot{};
          if (!frame.bytes) {
            auto unavailable = text_response(http::status::service_unavailable, "application/json",
                "{\"error\":\"no fresh matching source frame available\"}\n", parser.get().version());
            http::write(stream, unavailable); return;
          }
          if (!encoded) frame = source.selected(frame, requested.products);
          auto contract = admission.admit(requested, interface, frame.bytes, encoded,
                                         0U, 0U, frame.parsed_metadata.get());
          if (!admission.charge(contract, frame.bytes->size())) throw std::runtime_error("output byte budget exhausted");
          auto result = route(parser.get(), options, claim, sessions, source,
                              detect_worker, &frame);
          result.set("X-Nuvo-Stream-Qualification", contract.label);
          response_started = true;
          http::write(stream, result);
          return;
        } catch (const std::exception& error) {
          // A partially sent response must close; a second HTTP response would
          // append unrelated bytes to the declared snapshot body.
          if (response_started) return;
          auto denied = text_response(dynamic_cast<const std::invalid_argument*>(&error) ? http::status::bad_request : http::status::conflict, "application/json",
              "{\"error\":\"receiving interface or bounded data capacity unavailable\"}\n", parser.get().version());
          http::write(stream, denied);
          return;
        }
    }
    const auto inventory = parser.get().method() == http::verb::get && websocket_path == "/api/v1/transport" &&
        valid_origin(parser.get()) && authenticated(parser.get(), claim, sessions) ? admission.inventory_json() : "";
    auto result = route(parser.get(), options, claim, sessions, source,
                        detect_worker, nullptr,
                        admission.connection_json(interface, local_address), inventory);
    const bool reuse = parser.get().keep_alive() && request_count + 1U < 32U &&
        std::chrono::steady_clock::now() - connected_at < std::chrono::seconds(30) &&
        idle.acquire(std::min<std::size_t>(4U, options.maximum_sessions / 4U));
    result.keep_alive(reuse);
    if (reuse) result.set(http::field::keep_alive, "timeout=5, max=" + std::to_string(31U - request_count));
    http::write(stream, result);
    if (!reuse) break;
    const timeval idle_timeout{5, 0};
    if (::setsockopt(beast::get_lowest_layer(stream).socket().native_handle(), SOL_SOCKET,
                     SO_RCVTIMEO, &idle_timeout, sizeof(idle_timeout)) != 0)
      throw std::runtime_error("cannot set keepalive idle deadline");
    }
    idle.release();
    beast::error_code ignored;
    stream.shutdown(ignored);
  } catch (const std::exception&) {
    // Per-client protocol and disconnect failures do not terminate the service.
  }
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const auto options = arguments(argc, argv);
    const auto claim = token(options.token_file);
    net::io_context io;
    ssl::context context(ssl::context::tls_server);
    context.set_options(ssl::context::default_workarounds |
                        ssl::context::no_sslv2 | ssl::context::no_sslv3 |
                        ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1 |
                        ssl::context::single_dh_use);
    if (SSL_CTX_set_min_proto_version(context.native_handle(),
                                      TLS1_2_VERSION) != 1) {
      throw std::runtime_error("cannot set TLS minimum version");
    }
    context.use_certificate_chain_file(options.certificate.string());
    context.use_private_key_file(options.private_key.string(), ssl::context::pem);
    tcp::acceptor acceptor(io, {net::ip::make_address(options.address), options.port});
    Sessions sessions(options.maximum_sessions);
    std::atomic_size_t active{};
    std::atomic_size_t idle_http{};
    stopping.store(false);
    std::signal(SIGPIPE, SIG_IGN);
    net::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&](const beast::error_code& ec, int) {
      if (!ec) {
        stopping.store(true);
        beast::error_code ignored;
        acceptor.close(ignored);
        io.stop();
      }
    });
    TransportPolicyCache transport_policy(options.transport_file);
    FrameSource source(options, transport_policy);
    CalibrationDetectWorker detect_worker(options);
    StreamAdmission admission(options, transport_policy);
    ConnectionRegistry connections;
    net::steady_timer accept_backoff(io);
    struct ClientsGuard {
      FrameSource& source;
      CalibrationDetectWorker& detect_worker;
      ConnectionRegistry& connections;
      net::steady_timer& accept_backoff;
      std::atomic_size_t& active;
      ~ClientsGuard() {
        stopping.store(true);
        accept_backoff.cancel();
        connections.shutdown();
        source.stop();
        detect_worker.stop();
        await_clients(active);
      }
    } clients_guard{source, detect_worker, connections, accept_backoff, active};
    std::function<void()> accept_next;
    accept_next = [&]() {
      acceptor.async_accept([&](const beast::error_code& error, tcp::socket socket) {
        if (stopping.load() || !acceptor.is_open()) return;
        if (error) {
          if (error == net::error::operation_aborted) return;
          if (error == net::error::no_descriptors ||
              error == net::error::no_buffer_space ||
              error == net::error::no_memory ||
              error == boost::system::errc::too_many_files_open ||
              error == boost::system::errc::too_many_files_open_in_system) {
            std::cerr << "nuvo-gateway: accept resource pressure ("
                      << error.message() << "), backing off 100ms\n";
            accept_backoff.expires_after(std::chrono::milliseconds(100));
            accept_backoff.async_wait([&](const beast::error_code& wait_ec) {
              if (!wait_ec && !stopping.load() && acceptor.is_open()) {
                accept_next();
              }
            });
            return;
          }
          if (error == boost::system::errc::bad_file_descriptor ||
              error == boost::system::errc::invalid_argument) {
            if (!stopping.load()) {
              std::cerr << "nuvo-gateway: fatal acceptor error: "
                        << error.message() << '\n';
            }
            io.stop();
            return;
          }
          accept_next();
          return;
        }
        if (active.load() >= options.maximum_sessions) {
          beast::error_code ignored;
          socket.close(ignored);
        } else {
          ++active;
          try {
            std::thread(serve, std::move(socket), std::ref(context),
                        std::cref(options), std::cref(claim), std::ref(sessions),
                        std::ref(active), std::ref(source), std::ref(detect_worker),
                        std::ref(connections), std::ref(admission),
                        std::ref(idle_http)).detach();
          } catch (const std::exception& thread_error) {
            --active;
            beast::error_code ignored;
            socket.close(ignored);
            std::cerr << "nuvo-gateway: session thread spawn failed: "
                      << thread_error.what() << '\n';
          } catch (...) {
            --active;
            beast::error_code ignored;
            socket.close(ignored);
          }
        }
        accept_next();
      });
    };
    std::cout << "nuvo-gateway listening on https://" << options.address << ':'
              << options.port << std::endl;
    accept_next();
    io.run();
    beast::error_code close_ignored;
    acceptor.close(close_ignored);
    connections.shutdown();
    source.stop();
    detect_worker.stop();
    await_clients(active);
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "nuvo-gateway: " << error.what() << '\n';
    return 2;
  }
}
