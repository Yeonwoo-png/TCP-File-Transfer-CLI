#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace tcli {

// V1 wire IDs.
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

struct Auth {
    std::string token;
    bool operator==(const Auth&) const = default;
};

struct Upload {
    std::string filename;
    std::uint64_t file_size = 0;
    bool operator==(const Upload&) const = default;
};

struct Download {
    std::string filename;
    bool operator==(const Download&) const = default;
};

struct List {
    std::optional<std::string> cursor = std::nullopt;
    bool operator==(const List&) const = default;
};

struct Disconnect {
    bool operator==(const Disconnect&) const = default;
};

// The server's upload READY carries a revision ID. The client's download READY is empty.
struct Ready {
    std::optional<std::string> revision_id = std::nullopt;
    bool operator==(const Ready&) const = default;
};

struct FileInfo {
    std::string filename;
    std::uint64_t file_size = 0;
    std::string revision_id;
    bool operator==(const FileInfo&) const = default;
};

struct ListResult {
    std::vector<FileInfo> entries;
    std::optional<std::string> next_cursor = std::nullopt;
    bool operator==(const ListResult&) const = default;
};

// Upload SUCCESS carries the revision ID from READY. Other SUCCESS replies are empty.
struct Success {
    std::optional<std::string> revision_id = std::nullopt;
    bool operator==(const Success&) const = default;
};

struct ErrorReply {
    std::string code;
    std::optional<std::string> message = std::nullopt;
    bool operator==(const ErrorReply&) const = default;
};

struct Cancel {
    bool operator==(const Cancel&) const = default;
};

using Message = std::variant<Auth, Upload, Download, List, Disconnect, Ready, FileInfo, ListResult,
                             Success, ErrorReply, Cancel>;

[[nodiscard]] MessageType type_of(const Message& message);

// Fatal. The byte stream has no trustworthy next boundary, so the connection must close.
enum class FrameError { bad_magic, bad_version, unknown_type, bad_flags, metadata_too_large, truncated };

// Recoverable. The frame was fully consumed and the next frame starts at a known boundary.
enum class RequestError { invalid_request, invalid_name, invalid_cursor, too_large };

// The ERROR code a server sends for a rejected request, such as "INVALID_NAME".
[[nodiscard]] std::string_view wire_code(RequestError error);

// The frame bytes, the reason the message is invalid, or metadata_too_large
// when its encoded JSON exceeds the 65,536-byte limit.
[[nodiscard]] std::variant<std::string, RequestError, FrameError> encode(const Message& message);

struct NeedMore {};
struct CleanEof {};
struct Rejected {
    MessageType type;
    RequestError error;
};
struct Fatal {
    FrameError error;
};

struct DecodeResult {
    std::size_t consumed;
    std::variant<NeedMore, Message, Rejected, Fatal, CleanEof> outcome;
};

class Decoder {
public:
    // max_file_size is the server's configured limit.
    explicit Decoder(std::uint64_t max_file_size = INT64_MAX) : max_file_size_(max_file_size) {}

    // Consume at most one frame. Pass any bytes after result.consumed to the next step.
    // A rejected frame leaves the decoder reusable. A fatal error stops it permanently.
    [[nodiscard]] DecodeResult feed(std::string_view bytes, bool eof = false);

private:
    struct Header {
        MessageType type;
        std::size_t metadata_size;
    };

    static std::variant<Header, FrameError> read_header(std::string_view bytes);
    DecodeResult incomplete(std::size_t consumed, bool eof);

    std::uint64_t max_file_size_;
    std::string header_bytes_;
    std::optional<Header> header_;
    std::string metadata_;
    std::optional<FrameError> fatal_;
};

} // namespace tcli
