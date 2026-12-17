#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <nlohmann/json.hpp>

namespace tcli {

enum class MessageType : std::uint8_t {
    auth = 1,
    upload = 2,
    download = 3,
    list = 4,
    disconnect = 5,
    ready = 6,
    file_info = 7,
    list_result = 8,
    success = 9,
    error = 10,
    cancel = 11
};

struct Control {
    MessageType type;
    nlohmann::ordered_json metadata = nlohmann::ordered_json::object();
};

enum class Error {
    none,
    bad_magic,
    bad_version,
    unknown_type,
    bad_flags,
    metadata_too_large,
    truncated,
    invalid_request,
    invalid_name,
    invalid_cursor,
    too_large
};

[[nodiscard]] std::variant<std::string, Error> encode(
    const Control& control, std::uint64_t max_file_size = INT64_MAX);

enum class Status { need_more, complete, rejected, fatal, clean_eof };

struct DecodeResult {
    std::size_t consumed;
    Status status;
    Error error = Error::none;
    std::optional<Control> event = std::nullopt;
};

class Decoder {
public:
    explicit Decoder(std::uint64_t max_file_size = INT64_MAX) : max_file_size_(max_file_size) {}

    // Consume at most one frame. Pass any bytes after result.consumed to the next step.
    // A rejected frame leaves the decoder reusable. A fatal error stops it permanently.
    [[nodiscard]] DecodeResult feed(std::string_view bytes, bool eof = false);

private:
    DecodeResult incomplete(std::size_t consumed, bool eof);

    std::uint64_t max_file_size_;
    std::string header_;
    std::string metadata_;
    std::size_t metadata_size_ = 0;
    Error fatal_error_ = Error::none;
};

// Client-side accounting for a validated upload. Raw bytes stay with the caller.
class UploadGate {
public:
    explicit UploadGate(std::uint64_t file_size) : payload_left_(file_size) {}

    // A failed handshake or unexpected control permanently stops transmission.
    [[nodiscard]] bool on_reply(const Control& reply);

    // Both calls immediately count the returned bytes. After a short write or
    // would-block, retry the unsent suffix in order without counting it again.
    // Alternatively, advance the counters only for confirmed write progress.
    [[nodiscard]] std::size_t take_payload(std::size_t available);
    [[nodiscard]] std::size_t take_trailer(std::size_t available);

    // True once all bytes are counted. Delivery and publication still need confirmation.
    [[nodiscard]] bool complete() const { return trailer_left_ == 0; }

private:
    enum class State { waiting, ready, stopped };
    static constexpr std::size_t sha256_size = 32;

    State state_ = State::waiting;
    std::uint64_t payload_left_;
    std::size_t trailer_left_ = sha256_size;
};

} // namespace tcli
