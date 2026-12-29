#include <tcli/protocol.hpp>

#include <algorithm>
#include <array>
#include <initializer_list>
#include <utility>

#include <nlohmann/json.hpp>

namespace tcli {
namespace {

using Json = nlohmann::ordered_json;
using Parsed = std::variant<Message, RequestError>;

constexpr std::string_view magic = "TCLI";
constexpr char protocol_version = 1;
constexpr std::size_t header_size = 12;
constexpr std::size_t version_offset = 4;
constexpr std::size_t type_offset = 5;
constexpr std::size_t flags_offset = 6;
constexpr std::size_t flags_size = 2;
constexpr std::size_t length_offset = 8;

constexpr std::size_t metadata_limit = 65'536;
constexpr std::size_t filename_limit = 255;
constexpr std::size_t revision_id_limit = 128;
constexpr std::size_t cursor_limit = 1'024;
constexpr std::size_t page_limit = 100;

bool keys_are(const Json& fields, std::initializer_list<const char*> required,
              std::initializer_list<const char*> optional = {}) {
    for (const char* key : required) {
        if (!fields.contains(key)) {
            return false;
        }
    }
    for (const auto& item : fields.items()) {
        const auto listed = [&](const char* key) { return item.key() == key; };
        if (std::ranges::none_of(required, listed) && std::ranges::none_of(optional, listed)) {
            return false;
        }
    }
    return true;
}

std::optional<std::string> string_field(const Json& fields, const char* key) {
    const auto field = fields.find(key);
    if (field == fields.end() || !field->is_string()) {
        return std::nullopt;
    }
    return field->get<std::string>();
}

bool valid_ascii(std::string_view value, std::size_t limit) {
    return !value.empty() && value.size() <= limit &&
           std::ranges::all_of(value, [](unsigned char byte) { return byte < 128; });
}

bool valid_optional_id(const Json& fields, const char* key) {
    if (!fields.contains(key)) {
        return true;
    }
    const auto id = string_field(fields, key);
    return id && valid_ascii(*id, revision_id_limit);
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

std::optional<RequestError> check_file_fields(const Json& file, std::uint64_t max_file_size) {
    const auto name = string_field(file, "filename");
    if (!name) {
        return RequestError::invalid_request;
    }
    if (!valid_filename(*name)) {
        return RequestError::invalid_name;
    }

    // The parser stores -0, a fraction, an exponent or an out-of-range integer as a
    // signed or floating-point number, so only an exact nonnegative integer is unsigned.
    const auto& size = file.at("file_size");
    if (!size.is_number_unsigned()) {
        return RequestError::invalid_request;
    }
    const auto bytes = size.get<std::uint64_t>();
    if (bytes > INT64_MAX || bytes > max_file_size) {
        return RequestError::too_large;
    }
    return std::nullopt;
}

std::variant<FileInfo, RequestError> parse_file_info(const Json& file, std::uint64_t max_file_size) {
    if (!file.is_object() || !keys_are(file, {"filename", "file_size", "revision_id"})) {
        return RequestError::invalid_request;
    }
    const auto revision_id = string_field(file, "revision_id");
    if (!revision_id || !valid_ascii(*revision_id, revision_id_limit)) {
        return RequestError::invalid_request;
    }
    if (const auto error = check_file_fields(file, max_file_size)) {
        return *error;
    }
    return FileInfo{*string_field(file, "filename"), file.at("file_size").get<std::uint64_t>(),
                    *revision_id};
}

Parsed parse_list_request(const Json& fields) {
    if (!keys_are(fields, {}, {"cursor"})) {
        return RequestError::invalid_request;
    }
    if (!fields.contains("cursor")) {
        return List{};
    }
    const auto cursor = string_field(fields, "cursor");
    if (!cursor) {
        return RequestError::invalid_request;
    }
    if (!valid_ascii(*cursor, cursor_limit)) {
        return RequestError::invalid_cursor;
    }
    return List{*cursor};
}

Parsed parse_list_result(const Json& page, std::uint64_t max_file_size) {
    if (!keys_are(page, {"entries"}, {"next_cursor"})) {
        return RequestError::invalid_request;
    }
    ListResult result;
    if (page.contains("next_cursor")) {
        result.next_cursor = string_field(page, "next_cursor");
        if (!result.next_cursor) {
            return RequestError::invalid_request;
        }
        if (!valid_ascii(*result.next_cursor, cursor_limit)) {
            return RequestError::invalid_cursor;
        }
    }

    const auto& entries = page.at("entries");
    if (!entries.is_array() || entries.size() > page_limit) {
        return RequestError::invalid_request;
    }
    for (const auto& entry : entries) {
        auto file = parse_file_info(entry, max_file_size);
        if (const auto* error = std::get_if<RequestError>(&file)) {
            return *error;
        }
        auto& info = std::get<FileInfo>(file);
        if (!result.entries.empty() && info.filename <= result.entries.back().filename) {
            return RequestError::invalid_request;
        }
        result.entries.push_back(std::move(info));
    }
    return result;
}

Parsed parse_error_reply(const Json& fields) {
    const auto code = string_field(fields, "code");
    const auto message = string_field(fields, "message");
    if (!keys_are(fields, {"code"}, {"message"}) || !code || code->empty() ||
        (fields.contains("message") && !message)) {
        return RequestError::invalid_request;
    }
    return ErrorReply{*code, message};
}

Parsed parse_message(MessageType type, const Json& fields, std::uint64_t max_file_size) {
    if (!fields.is_object()) {
        return RequestError::invalid_request;
    }

    switch (type) {
    case MessageType::auth: {
        const auto token = string_field(fields, "token");
        if (!keys_are(fields, {"token"}) || !token || token->empty()) {
            return RequestError::invalid_request;
        }
        return Auth{*token};
    }
    case MessageType::upload:
        if (!keys_are(fields, {"filename", "file_size"})) {
            return RequestError::invalid_request;
        }
        if (const auto error = check_file_fields(fields, max_file_size)) {
            return *error;
        }
        return Upload{*string_field(fields, "filename"), fields.at("file_size").get<std::uint64_t>()};
    case MessageType::download: {
        const auto name = string_field(fields, "filename");
        if (!keys_are(fields, {"filename"}) || !name) {
            return RequestError::invalid_request;
        }
        if (!valid_filename(*name)) {
            return RequestError::invalid_name;
        }
        return Download{*name};
    }
    case MessageType::list:
        return parse_list_request(fields);
    case MessageType::disconnect:
        if (!fields.empty()) {
            return RequestError::invalid_request;
        }
        return Disconnect{};
    case MessageType::cancel:
        if (!fields.empty()) {
            return RequestError::invalid_request;
        }
        return Cancel{};
    case MessageType::ready:
        if (!keys_are(fields, {}, {"revision_id"}) || !valid_optional_id(fields, "revision_id")) {
            return RequestError::invalid_request;
        }
        return Ready{string_field(fields, "revision_id")};
    case MessageType::success:
        if (!keys_are(fields, {}, {"revision_id"}) || !valid_optional_id(fields, "revision_id")) {
            return RequestError::invalid_request;
        }
        return Success{string_field(fields, "revision_id")};
    case MessageType::file_info: {
        auto file = parse_file_info(fields, max_file_size);
        if (const auto* error = std::get_if<RequestError>(&file)) {
            return *error;
        }
        return std::get<FileInfo>(std::move(file));
    }
    case MessageType::list_result:
        return parse_list_result(fields, max_file_size);
    case MessageType::error:
        return parse_error_reply(fields);
    }
    return RequestError::invalid_request;
}

std::optional<Json> parse_metadata(std::string_view bytes) {
    if (bytes.find('\0') != bytes.npos) {
        return std::nullopt;
    }

    constexpr std::size_t max_depth = 3;
    constexpr std::size_t max_fields = 3;
    // The largest message is a full LIST page: itself, its two fields and its entries. The
    // parser scans an array again after each object in it, so a long one would take quadratic
    // time.
    constexpr std::size_t max_values = 3 + page_limit * (1 + max_fields);
    using Event = Json::parse_event_t;
    struct InvalidMetadata {};
    std::array<std::vector<std::string>, max_depth> keys;
    std::size_t values = 0;
    auto check_structure = [&](int depth, Event event, Json& value) {
        const auto level = static_cast<std::size_t>(depth);
        const bool nested = event == Event::object_start || event == Event::array_start;
        if (nested && level >= max_depth) {
            throw InvalidMetadata{};
        }
        if ((nested || event == Event::value) && ++values > max_values) {
            throw InvalidMetadata{};
        }
        if (event == Event::value && value.is_number() && !value.is_number_unsigned()) {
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
        auto json = Json::parse(bytes, check_structure, false);
        if (json.is_discarded()) {
            return std::nullopt;
        }
        return json;
    } catch (const InvalidMetadata&) {
        return std::nullopt;
    }
}

void put_optional(Json& fields, const char* key, const std::optional<std::string>& value) {
    if (value) {
        fields[key] = *value;
    }
}

Json fields_of(const Auth& m) { return {{"token", m.token}}; }
Json fields_of(const Upload& m) { return {{"filename", m.filename}, {"file_size", m.file_size}}; }
Json fields_of(const Download& m) { return {{"filename", m.filename}}; }
Json fields_of(const Disconnect&) { return Json::object(); }
Json fields_of(const Cancel&) { return Json::object(); }

Json fields_of(const FileInfo& m) {
    return {{"filename", m.filename}, {"file_size", m.file_size}, {"revision_id", m.revision_id}};
}

Json fields_of(const List& m) {
    auto fields = Json::object();
    put_optional(fields, "cursor", m.cursor);
    return fields;
}

Json fields_of(const Ready& m) {
    auto fields = Json::object();
    put_optional(fields, "revision_id", m.revision_id);
    return fields;
}

Json fields_of(const Success& m) {
    auto fields = Json::object();
    put_optional(fields, "revision_id", m.revision_id);
    return fields;
}

Json fields_of(const ListResult& m) {
    auto entries = Json::array();
    for (const auto& entry : m.entries) {
        entries.push_back(fields_of(entry));
    }
    Json fields = {{"entries", std::move(entries)}};
    put_optional(fields, "next_cursor", m.next_cursor);
    return fields;
}

Json fields_of(const ErrorReply& m) {
    Json fields = {{"code", m.code}};
    put_optional(fields, "message", m.message);
    return fields;
}

std::size_t fill_buffer(std::string& buffer, std::size_t target_size, std::string_view bytes) {
    const auto count = std::min(bytes.size(), target_size - buffer.size());
    buffer.append(bytes.substr(0, count));
    return count;
}

} // namespace

MessageType type_of(const Message& message) {
    return static_cast<MessageType>(message.index() + 1);
}

std::string_view wire_code(RequestError error) {
    switch (error) {
    case RequestError::invalid_request:
        return "INVALID_REQUEST";
    case RequestError::invalid_name:
        return "INVALID_NAME";
    case RequestError::invalid_cursor:
        return "INVALID_CURSOR";
    case RequestError::too_large:
        return "TOO_LARGE";
    }
    return "INVALID_REQUEST";
}

std::variant<std::string, RequestError, FrameError> encode(const Message& message) {
    const auto type = type_of(message);
    const auto fields = std::visit([](const auto& m) { return fields_of(m); }, message);

    const auto parsed = parse_message(type, fields, INT64_MAX);
    if (const auto* error = std::get_if<RequestError>(&parsed)) {
        return *error;
    }

    try {
        const auto metadata = fields.dump();
        if (metadata.size() > metadata_limit) {
            return FrameError::metadata_too_large;
        }

        std::string frame(magic);
        frame.push_back(protocol_version);
        frame.push_back(static_cast<char>(type));
        frame.append(flags_size, '\0');
        for (int shift : {24, 16, 8, 0}) {
            frame.push_back(static_cast<char>((metadata.size() >> shift) & 0xff));
        }
        frame.append(metadata);
        return frame;
    } catch (const Json::exception&) {
        return RequestError::invalid_request; // Invalid UTF-8 in a caller-supplied string.
    }
}

std::variant<Decoder::Header, FrameError> Decoder::read_header(std::string_view bytes) {
    if (!bytes.starts_with(magic)) {
        return FrameError::bad_magic;
    }
    if (bytes[version_offset] != protocol_version) {
        return FrameError::bad_version;
    }
    const auto type = static_cast<MessageType>(bytes[type_offset]);
    if (type < MessageType::auth || type > MessageType::cancel) {
        return FrameError::unknown_type;
    }
    if (bytes[flags_offset] != 0 || bytes[flags_offset + 1] != 0) {
        return FrameError::bad_flags;
    }

    std::size_t metadata_size = 0;
    for (char byte : bytes.substr(length_offset)) {
        metadata_size = (metadata_size << 8) | static_cast<unsigned char>(byte);
    }
    if (metadata_size > metadata_limit) {
        return FrameError::metadata_too_large;
    }
    return Header{type, metadata_size};
}

DecodeResult Decoder::incomplete(std::size_t consumed, bool eof) {
    if (!eof) {
        return {consumed, NeedMore{}};
    }
    if (header_bytes_.empty()) {
        return {0, CleanEof{}};
    }
    fatal_ = FrameError::truncated;
    return {consumed, Fatal{*fatal_}};
}

DecodeResult Decoder::feed(std::string_view bytes, bool eof) {
    if (fatal_) {
        return {0, Fatal{*fatal_}};
    }

    std::size_t consumed = 0;
    if (!header_) {
        consumed = fill_buffer(header_bytes_, header_size, bytes);
        if (header_bytes_.size() < header_size) {
            return incomplete(consumed, eof);
        }
        auto header = read_header(header_bytes_);
        if (const auto* error = std::get_if<FrameError>(&header)) {
            fatal_ = *error;
            return {consumed, Fatal{*error}};
        }
        header_ = std::get<Header>(header);
        metadata_.reserve(header_->metadata_size);
    }

    consumed += fill_buffer(metadata_, header_->metadata_size, bytes.substr(consumed));
    if (metadata_.size() < header_->metadata_size) {
        return incomplete(consumed, eof);
    }

    const auto type = header_->type;
    Parsed parsed = RequestError::invalid_request;
    if (const auto json = parse_metadata(metadata_)) {
        parsed = parse_message(type, *json, max_file_size_);
    }
    header_bytes_.clear();
    header_.reset();
    metadata_.clear();

    if (const auto* error = std::get_if<RequestError>(&parsed)) {
        return {consumed, Rejected{type, *error}};
    }
    return {consumed, std::get<Message>(std::move(parsed))};
}

} // namespace tcli
