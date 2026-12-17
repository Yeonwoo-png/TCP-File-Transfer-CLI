#include <tcli/protocol.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <utility>
#include <vector>

namespace tcli {
namespace {

using Json = nlohmann::ordered_json;

constexpr std::string_view magic = "TCLI";
constexpr char protocol_version = 1;
constexpr std::size_t header_size = 12;
constexpr std::size_t version_offset = 4;
constexpr std::size_t type_offset = 5;
constexpr std::size_t flags_offset = 6;
constexpr std::size_t length_offset = 8;

constexpr std::size_t metadata_limit = 65'536;
constexpr std::size_t filename_limit = 255;
constexpr std::size_t revision_id_limit = 128;
constexpr std::size_t cursor_limit = 1'024;
constexpr std::size_t page_limit = 100;

std::string_view string_field(const Json& object, const char* key) {
    const auto field = object.find(key);
    if (field == object.end() || !field->is_string()) {
        return {};
    }
    return field->get_ref<const std::string&>();
}

bool valid_ascii_field(const Json& fields, const char* key, std::size_t limit) {
    const auto value = string_field(fields, key);
    return !value.empty() && value.size() <= limit &&
           std::ranges::all_of(value, [](unsigned char byte) { return byte < 128; });
}

bool valid_filename(std::string_view name) {
    if (name.empty() || name.size() > filename_limit || name == "." || name == "..") {
        return false;
    }

    unsigned char previous = 0;
    for (char byte : name) {
        const auto current = static_cast<unsigned char>(byte);
        // UTF-8 encodes C1 control characters as C2 followed by 80 through 9F.
        const bool c1_control = previous == 0xc2 && current >= 0x80 && current <= 0x9f;
        if (current == '/' || current == '\\' || current < 32 || current == 127 || c1_control) {
            return false;
        }
        previous = current;
    }
    return true;
}

Error validate_file_fields(const Json& file, std::uint64_t max_file_size) {
    if (!file.contains("filename") || !file.contains("file_size")) {
        return Error::invalid_request;
    }
    if (!valid_filename(string_field(file, "filename"))) {
        return Error::invalid_name;
    }

    const auto& size = file.at("file_size");
    if (!size.is_number_integer() ||
        (!size.is_number_unsigned() && size.get<std::int64_t>() < 0)) {
        return Error::invalid_request;
    }
    const auto bytes = size.get<std::uint64_t>();
    if (bytes > INT64_MAX || bytes > max_file_size) {
        return Error::too_large;
    }
    return Error::none;
}

// FILE_INFO and each LIST_RESULT entry add a revision ID to the two UPLOAD fields.
Error validate_file_info(const Json& file, std::uint64_t max_file_size) {
    if (!file.is_object() || file.size() != 3 ||
        !valid_ascii_field(file, "revision_id", revision_id_limit)) {
        return Error::invalid_request;
    }
    return validate_file_fields(file, max_file_size);
}

Error validate_list_request(const Json& fields) {
    if (fields.empty()) {
        return Error::none;
    }
    if (fields.size() != 1 || !fields.contains("cursor")) {
        return Error::invalid_request;
    }
    return valid_ascii_field(fields, "cursor", cursor_limit) ? Error::none : Error::invalid_cursor;
}

Error validate_list_result(const Json& page, std::uint64_t max_file_size) {
    const bool has_cursor = page.contains("next_cursor");
    if (!page.contains("entries") || page.size() != (has_cursor ? 2u : 1u)) {
        return Error::invalid_request;
    }
    if (has_cursor && !valid_ascii_field(page, "next_cursor", cursor_limit)) {
        return Error::invalid_cursor;
    }

    const auto& entries = page.at("entries");
    if (!entries.is_array() || entries.size() > page_limit) {
        return Error::invalid_request;
    }
    std::string_view previous_name;
    for (const auto& entry : entries) {
        const auto error = validate_file_info(entry, max_file_size);
        if (error != Error::none) {
            return error;
        }
        const auto name = string_field(entry, "filename");
        if (name <= previous_name) {
            return Error::invalid_request;
        }
        previous_name = name;
    }
    return Error::none;
}

Error validate_error_reply(const Json& fields) {
    const bool has_message = fields.contains("message");
    const auto code = string_field(fields, "code");
    if (fields.size() != (has_message ? 2u : 1u) || code.empty() ||
        (has_message && !fields.at("message").is_string())) {
        return Error::invalid_request;
    }
    if (code.size() > metadata_limit || string_field(fields, "message").size() > metadata_limit) {
        return Error::metadata_too_large;
    }
    return Error::none;
}

Error validate(const Control& control, std::uint64_t max_file_size) {
    const auto& fields = control.metadata;
    if (!fields.is_object()) {
        return Error::invalid_request;
    }

    switch (control.type) {
    case MessageType::auth: {
        const auto token = string_field(fields, "token");
        if (fields.size() != 1 || token.empty()) {
            return Error::invalid_request;
        }
        return token.size() > metadata_limit ? Error::metadata_too_large : Error::none;
    }
    case MessageType::upload:
        if (fields.size() != 2) {
            return Error::invalid_request;
        }
        return validate_file_fields(fields, max_file_size);
    case MessageType::download:
        if (fields.size() != 1 || !fields.contains("filename")) {
            return Error::invalid_request;
        }
        return valid_filename(string_field(fields, "filename")) ? Error::none : Error::invalid_name;
    case MessageType::list:
        return validate_list_request(fields);
    case MessageType::disconnect:
    case MessageType::cancel:
        return fields.empty() ? Error::none : Error::invalid_request;
    case MessageType::ready:
    case MessageType::success:
        if (fields.empty()) {
            return Error::none;
        }
        if (fields.size() != 1 || !valid_ascii_field(fields, "revision_id", revision_id_limit)) {
            return Error::invalid_request;
        }
        return Error::none;
    case MessageType::file_info:
        return validate_file_info(fields, max_file_size);
    case MessageType::list_result:
        return validate_list_result(fields, max_file_size);
    case MessageType::error:
        return validate_error_reply(fields);
    }
    return Error::unknown_type;
}

// V1's only number is file_size. Check it before JSON parsing can normalize
// -0 or convert an overflowing integer to floating point.
bool valid_integer_tokens(std::string_view input) {
    bool in_string = false;
    while (!input.empty()) {
        const char current = input.front();
        if (!in_string && current >= '0' && current <= '9') {
            std::uint64_t number;
            const auto* end = input.data() + input.size();
            const auto [next, error] = std::from_chars(input.data(), end, number);
            if (error != std::errc{}) {
                return false;
            }
            input.remove_prefix(static_cast<std::size_t>(next - input.data()));
            if (input.starts_with('.') || input.starts_with('e') || input.starts_with('E')) {
                return false;
            }
            continue;
        }

        input.remove_prefix(1);
        if (in_string && current == '\\' && !input.empty()) {
            input.remove_prefix(1);
        } else if (current == '"') {
            in_string = !in_string;
        } else if (!in_string && current == '-') {
            return false;
        }
    }
    return true;
}

Json parse_metadata(std::string_view bytes) {
    if (bytes.find('\0') != bytes.npos || !valid_integer_tokens(bytes)) {
        return nullptr;
    }

    // LIST_RESULT -> entries array -> file object is the deepest V1 layout.
    constexpr std::size_t max_depth = 3;
    constexpr std::size_t max_fields = 3;
    using Event = Json::parse_event_t;
    struct InvalidMetadata {};
    std::array<std::vector<std::string>, max_depth> keys;
    auto check_structure = [&](int depth, Event event, Json& value) {
        const auto level = static_cast<std::size_t>(depth);
        if ((event == Event::object_start || event == Event::array_start) && level >= max_depth) {
            throw InvalidMetadata{};
        }
        if (event == Event::object_start) {
            keys[level].clear();
        } else if (event == Event::key) {
            // Keys arrive one level below their object, before duplicate keys get merged.
            auto& seen = keys[level - 1];
            const auto& key = value.get_ref<const std::string&>();
            if (seen.size() == max_fields || std::ranges::find(seen, key) != seen.end()) {
                throw InvalidMetadata{};
            }
            seen.push_back(key);
        }
        return true;
    };

    try {
        return Json::parse(bytes, check_structure, false);
    } catch (const InvalidMetadata&) {
        return nullptr;
    }
}

Error read_header(std::string_view header, std::size_t& metadata_size) {
    if (!header.starts_with(magic)) {
        return Error::bad_magic;
    }
    if (header[version_offset] != protocol_version) {
        return Error::bad_version;
    }
    const auto type = static_cast<MessageType>(header[type_offset]);
    if (type < MessageType::auth || type > MessageType::cancel) {
        return Error::unknown_type;
    }
    if (header[flags_offset] != 0 || header[flags_offset + 1] != 0) {
        return Error::bad_flags;
    }

    metadata_size = 0;
    for (char byte : header.substr(length_offset)) {
        metadata_size = (metadata_size << 8) | static_cast<unsigned char>(byte);
    }
    return metadata_size > metadata_limit ? Error::metadata_too_large : Error::none;
}

std::size_t fill_buffer(std::string& buffer, std::size_t target_size, std::string_view bytes) {
    const auto count = std::min(bytes.size(), target_size - buffer.size());
    buffer.append(bytes.substr(0, count));
    return count;
}

} // namespace

std::variant<std::string, Error> encode(const Control& control, std::uint64_t max_file_size) {
    const auto error = validate(control, max_file_size);
    if (error != Error::none) {
        return error;
    }

    try {
        const auto metadata = control.metadata.dump();
        if (metadata.size() > metadata_limit) {
            return Error::metadata_too_large;
        }

        std::string frame(magic);
        frame.push_back(protocol_version);
        frame.push_back(static_cast<char>(control.type));
        frame.append(2, '\0'); // V1 flags
        for (int shift : {24, 16, 8, 0}) {
            frame.push_back(static_cast<char>((metadata.size() >> shift) & 0xff));
        }
        frame.append(metadata);
        return frame;
    } catch (const Json::exception&) {
        return Error::invalid_request; // Invalid UTF-8 in a caller-supplied string.
    }
}

DecodeResult Decoder::incomplete(std::size_t consumed, bool eof) {
    if (!eof) {
        return {consumed, Status::need_more};
    }
    if (header_.empty()) {
        return {0, Status::clean_eof};
    }
    fatal_error_ = Error::truncated;
    return {consumed, Status::fatal, fatal_error_};
}

DecodeResult Decoder::feed(std::string_view bytes, bool eof) {
    if (fatal_error_ != Error::none) {
        return {0, Status::fatal, fatal_error_};
    }

    std::size_t consumed = 0;
    if (header_.size() < header_size) {
        consumed = fill_buffer(header_, header_size, bytes);
        if (header_.size() < header_size) {
            return incomplete(consumed, eof);
        }
        fatal_error_ = read_header(header_, metadata_size_);
        if (fatal_error_ != Error::none) {
            return {consumed, Status::fatal, fatal_error_};
        }
        metadata_.reserve(metadata_size_);
    }

    consumed += fill_buffer(metadata_, metadata_size_, bytes.substr(consumed));
    if (metadata_.size() < metadata_size_) {
        return incomplete(consumed, eof);
    }

    // We know where the next frame starts even if this frame's metadata is invalid.
    Control control{static_cast<MessageType>(header_[type_offset]), parse_metadata(metadata_)};
    header_.clear();
    metadata_.clear();

    const auto error = validate(control, max_file_size_);
    if (error != Error::none) {
        return {consumed, Status::rejected, error};
    }
    return {consumed, Status::complete, Error::none, std::move(control)};
}

bool UploadGate::on_reply(const Control& reply) {
    if (state_ != State::waiting || reply.type != MessageType::ready ||
        reply.metadata.empty() || validate(reply, INT64_MAX) != Error::none) {
        state_ = State::stopped;
        return false;
    }
    state_ = State::ready;
    return true;
}

std::size_t UploadGate::take_payload(std::size_t available) {
    if (state_ != State::ready) {
        return 0;
    }
    const auto count = std::min<std::uint64_t>(available, payload_left_);
    payload_left_ -= count;
    return static_cast<std::size_t>(count);
}

std::size_t UploadGate::take_trailer(std::size_t available) {
    if (state_ != State::ready || payload_left_ != 0) {
        return 0;
    }
    const auto count = std::min(available, trailer_left_);
    trailer_left_ -= count;
    return count;
}

} // namespace tcli
