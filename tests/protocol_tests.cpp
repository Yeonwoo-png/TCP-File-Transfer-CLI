#include <tcli/protocol.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <variant>

namespace {

using namespace tcli;
using namespace std::literals;
using Type = MessageType;
using Json = nlohmann::ordered_json;

// Keep checks active in Release builds without printing metadata.
void check(bool passed, const char* expression, const char* test, int line) {
    if (!passed) {
        std::cerr << test << " line " << line << " failed: " << expression << '\n';
        std::exit(EXIT_FAILURE);
    }
}

#define CHECK(condition) check((condition), #condition, __func__, __LINE__)

// Pin the V1 wire numbers independently of the encoder and decoder.
static_assert(static_cast<int>(Type::auth) == 1);
static_assert(static_cast<int>(Type::upload) == 2);
static_assert(static_cast<int>(Type::download) == 3);
static_assert(static_cast<int>(Type::list) == 4);
static_assert(static_cast<int>(Type::disconnect) == 5);
static_assert(static_cast<int>(Type::ready) == 6);
static_assert(static_cast<int>(Type::file_info) == 7);
static_assert(static_cast<int>(Type::list_result) == 8);
static_assert(static_cast<int>(Type::success) == 9);
static_assert(static_cast<int>(Type::error) == 10);
static_assert(static_cast<int>(Type::cancel) == 11);

constexpr std::size_t header_size = 12;
constexpr std::size_t metadata_limit = 65'536;
constexpr std::size_t digest_size = 32;

constexpr auto upload_frame = "\x54\x43\x4c\x49\x01\x02\x00\x00\x00\x00\x00\x1e"
                              R"({"filename":"a","file_size":0})"sv;
static_assert(upload_frame.size() == 42);
constexpr auto list_frame = "TCLI\x01\x04\x00\x00\x00\x00\x00\x02{}"sv;

const Control empty_upload{Type::upload, {{"filename", "a"}, {"file_size", 0}}};
const Control upload_ready{Type::ready, {{"revision_id", "r"}}};

// Build test frames without calling the encoder, including for malformed JSON.
std::string make_frame(Type type, std::string_view json) {
    std::string bytes("TCLI\x01");
    bytes.push_back(static_cast<char>(type));
    bytes.append(2, '\0');
    for (int shift : {24, 16, 8, 0}) {
        bytes.push_back(static_cast<char>((json.size() >> shift) & 0xff));
    }
    bytes.append(json);
    return bytes;
}

void expect_complete(const DecodeResult& result, std::size_t consumed, const Control& control) {
    CHECK(result.consumed == consumed);
    CHECK(result.status == Status::complete);
    CHECK(result.error == Error::none);
    CHECK(result.event.has_value());
    CHECK(result.event->type == control.type);
    CHECK(result.event->metadata == control.metadata);
}

void expect_partial(const DecodeResult& result, std::size_t consumed) {
    CHECK(result.consumed == consumed);
    CHECK(result.status == Status::need_more);
    CHECK(result.error == Error::none);
    CHECK(!result.event);
}

void expect_fatal(Decoder& decoder, std::string_view input, Error error,
                  std::size_t consumed, bool eof = false) {
    const auto result = decoder.feed(input, eof);
    CHECK(result.status == Status::fatal);
    CHECK(result.error == error);
    CHECK(!result.event);
    CHECK(result.consumed == consumed);

    const auto next = decoder.feed(list_frame);
    CHECK(next.status == Status::fatal);
    CHECK(next.error == error);
    CHECK(next.consumed == 0);
    CHECK(!next.event);
}

void expect_rejected(Type type, std::string_view json, Error error = Error::invalid_request,
                     std::uint64_t max_file_size = INT64_MAX) {
    Decoder decoder(max_file_size);
    auto bytes = make_frame(type, json);
    bytes.append(list_frame);

    const auto result = decoder.feed(bytes);
    CHECK(result.status == Status::rejected);
    CHECK(result.error == error);
    CHECK(!result.event);
    CHECK(result.consumed == header_size + json.size());

    // A rejected request has a known boundary. The next LIST must still decode.
    const auto remaining = std::string_view(bytes).substr(result.consumed);
    expect_complete(decoder.feed(remaining), list_frame.size(), {Type::list});
}

void expect_valid(const Control& control) {
    const auto frame = make_frame(control.type, control.metadata.dump());
    const auto encoded = encode(control);
    CHECK(std::holds_alternative<std::string>(encoded));
    CHECK(std::get<std::string>(encoded) == frame);
    expect_complete(Decoder().feed(frame), frame.size(), control);
}

void expect_invalid(const Control& control, Error error = Error::invalid_request) {
    expect_rejected(control.type, control.metadata.dump(), error);
    const auto encoded = encode(control);
    CHECK(std::holds_alternative<Error>(encoded));
    CHECK(std::get<Error>(encoded) == error);
}

void upload_at_every_split() {
    CHECK(std::get<std::string>(encode(empty_upload)) == upload_frame);
    for (std::size_t split = 0; split <= upload_frame.size(); ++split) {
        Decoder decoder;
        const auto first = decoder.feed(upload_frame.substr(0, split));
        if (split == upload_frame.size()) {
            expect_complete(first, split, empty_upload);
        } else {
            expect_partial(first, split);
            const auto rest = upload_frame.substr(split);
            expect_complete(decoder.feed(rest), rest.size(), empty_upload);
        }
        CHECK(decoder.feed({}, true).status == Status::clean_eof);
    }
}

void upload_one_byte_at_a_time() {
    Decoder decoder;
    auto remaining = upload_frame;
    while (remaining.size() > 1) {
        expect_partial(decoder.feed(remaining.substr(0, 1)), 1);
        remaining.remove_prefix(1);
    }
    expect_complete(decoder.feed(remaining), 1, empty_upload);
}

void adjacent_frames() {
    Decoder decoder;
    std::string bytes(upload_frame);
    bytes.append(list_frame);
    const auto first = decoder.feed(bytes);
    expect_complete(first, upload_frame.size(), empty_upload);
    const auto remaining = std::string_view(bytes).substr(first.consumed);
    expect_complete(decoder.feed(remaining), list_frame.size(), {Type::list});
}

void truncated_frames() {
    for (std::size_t size = 1; size < upload_frame.size(); ++size) {
        const auto prefix = upload_frame.substr(0, size);
        Decoder separate_eof;
        expect_partial(separate_eof.feed(prefix), size);
        expect_fatal(separate_eof, {}, Error::truncated, 0, true);

        Decoder same_call;
        expect_fatal(same_call, prefix, Error::truncated, size, true);
    }
}

void invalid_headers() {
    auto corrupt = [](std::size_t offset, char value, Error error) {
        std::string bytes(upload_frame);
        bytes[offset] = value;
        bytes.append(list_frame);
        Decoder decoder;
        expect_fatal(decoder, bytes, error, header_size);
    };
    corrupt(0, 'X', Error::bad_magic);
    corrupt(4, 2, Error::bad_version);
    corrupt(5, 0, Error::unknown_type);
    corrupt(5, 12, Error::unknown_type);
    corrupt(6, 1, Error::bad_flags);
    corrupt(7, 1, Error::bad_flags);
}

void oversized_headers() {
    // A header declaring 65,537 bytes must fail before the body arrives.
    constexpr auto oversized = "TCLI\x01\x02\x00\x00\x00\x01\x00\x01"sv;
    Decoder header_only;
    expect_fatal(header_only, oversized, Error::metadata_too_large, header_size);

    std::string bytes(oversized);
    bytes.append(list_frame);
    Decoder together;
    expect_fatal(together, bytes, Error::metadata_too_large, header_size);

    Decoder fragmented;
    constexpr auto prefix = oversized.substr(0, header_size - 1);
    expect_partial(fragmented.feed(prefix), prefix.size());
    const auto remaining = std::string_view(bytes).substr(prefix.size());
    expect_fatal(fragmented, remaining, Error::metadata_too_large, 1);

    Decoder largest;
    constexpr auto max_length = "TCLI\x01\x02\x00\x00\xff\xff\xff\xff"sv;
    expect_fatal(largest, max_length, Error::metadata_too_large, header_size);
}

void metadata_size_limit() {
    std::string json = "{}";
    json.resize(metadata_limit, ' ');
    const auto frame = make_frame(Type::list, json);
    expect_complete(Decoder().feed(frame), header_size + metadata_limit, {Type::list});

    Control reply{Type::error, {{"code", "INVALID_REQUEST"}, {"message", ""}}};
    auto& message = reply.metadata["message"].get_ref<std::string&>();
    message.resize(metadata_limit - reply.metadata.dump().size(), 'a');
    CHECK(std::get<std::string>(encode(reply)).size() == header_size + metadata_limit);
    message.push_back('a');
    CHECK(std::get<Error>(encode(reply)) == Error::metadata_too_large);
}

void malformed_metadata() {
    expect_rejected(Type::upload, "{TCLI");
    expect_rejected(Type::upload, R"({"filename":"a"})");
    expect_rejected(Type::upload, R"({"filename":"a","file_size":1,"file_size":0})");
    expect_rejected(Type::upload, R"({"filename":"a","file_size":1,"\u0066ile_size":0})");
    expect_rejected(Type::upload, R"({"filename":"a","file_size":1,"more":0})");
    expect_rejected(Type::list, "{}\0{}"sv);
    expect_rejected(Type::list, "[]");
    expect_rejected(Type::list, std::string(30'000, '[') + std::string(30'000, ']'));
    expect_rejected(Type::download, "{\"filename\":\"\xc0\xaf\"}");
}

void filename_rules() {
    for (auto name : {"", ".", "..", "a/b", R"(a\\b)", R"(a\u0000)", R"(a\n)", R"(\u007f)",
                      R"(\u0080)", R"(\u009f)"}) {
        const auto json = std::string(R"({"filename":")") + name + R"("})";
        expect_rejected(Type::download, json, Error::invalid_name);
    }

    const auto name = std::string(253, 'a') + "\xc3\xa9";
    expect_valid({Type::download, {{"filename", name}}});
    expect_invalid({Type::download, {{"filename", name + "x"}}}, Error::invalid_name);
}

void file_size_rules() {
    auto upload_json = [](std::string value) {
        return R"({"filename":"a","file_size":)" + value + "}";
    };
    for (auto value : {"-1", "-0", "1.5", "1.0", "1e0", "01", "true", "null", "\"0\"",
                       "18446744073709551616", "1e99999"}) {
        expect_rejected(Type::upload, upload_json(value));
    }

    expect_rejected(Type::upload, upload_json("8"), Error::too_large, 7);
    const Control seven_bytes{Type::upload, {{"filename", "a"}, {"file_size", 7}}};
    const auto frame = make_frame(Type::upload, upload_json("7"));
    expect_complete(Decoder(7).feed(frame), frame.size(), seven_bytes);
    CHECK(std::get<Error>(encode(seven_bytes, 6)) == Error::too_large);

    expect_rejected(Type::upload, upload_json("9223372036854775808"), Error::too_large, UINT64_MAX);
    const auto largest = make_frame(Type::upload, upload_json("9223372036854775807"));
    expect_complete(Decoder().feed(largest), largest.size(),
                    {Type::upload, {{"filename", "a"}, {"file_size", INT64_MAX}}});
}

void control_schemas() {
    expect_valid({Type::auth, {{"token", "synthetic"}}});
    expect_invalid({Type::auth, {{"token", 1}}});

    expect_valid({Type::disconnect});
    expect_invalid({Type::disconnect, {{"extra", 0}}});
    expect_valid({Type::cancel});
    expect_invalid({Type::cancel, {{"extra", 1}}});

    expect_valid({Type::ready});
    expect_valid({Type::ready, {{"revision_id", std::string(128, 'r')}}});
    expect_invalid({Type::ready, {{"revision_id", std::string(129, 'r')}}});
    expect_invalid({Type::ready, {{"revision_id", "\xc3\xa9"}}});

    expect_valid({Type::file_info, {{"filename", "a"}, {"file_size", 0}, {"revision_id", "r"}}});
    expect_invalid({Type::file_info, empty_upload.metadata});

    expect_valid({Type::success});
    expect_valid({Type::success, upload_ready.metadata});
    expect_invalid({Type::success, {{"revision_id", ""}}});

    expect_valid({Type::error, {{"code", "SERVER_BUSY"}}});
    expect_invalid({Type::error, {{"message", "missing code"}}});
}

void list_schemas() {
    expect_valid({Type::list, {{"cursor", std::string(1024, 'c')}}});
    expect_invalid({Type::list, {{"cursor", std::string(1025, 'c')}}}, Error::invalid_cursor);
    expect_invalid({Type::list, {{"cursor", "\xc3\xa9"}}}, Error::invalid_cursor);

    Json entries = Json::array();
    for (int i = 100; i < 200; ++i) {
        const auto name = std::to_string(i);
        entries.push_back({{"filename", name}, {"file_size", 0}, {"revision_id", "r"}});
    }
    expect_valid({Type::list_result, {{"entries", entries}, {"next_cursor", "c"}}});
    entries.push_back({{"filename", "200"}, {"file_size", 0}, {"revision_id", "r"}});
    expect_invalid({Type::list_result, {{"entries", entries}}});
    expect_invalid({Type::list_result, {{"entries", Json::array()}, {"next_cursor", ""}}},
                   Error::invalid_cursor);
    constexpr auto duplicate_size =
        R"({"entries":[{"filename":"a","file_size":0,"file_size":1,"revision_id":"r"}]})";
    expect_rejected(Type::list_result, duplicate_size);
}

void list_requires_strict_order() {
    const Json a{{"filename", "a"}, {"file_size", 1}, {"revision_id", "r1"}};
    const Json b{{"filename", "b"}, {"file_size", 2}, {"revision_id", "r2"}};
    expect_valid({Type::list_result, {{"entries", Json::array({a, b})}}});
    expect_invalid({Type::list_result, {{"entries", Json::array({b, a})}}});
    expect_invalid({Type::list_result, {{"entries", Json::array({a, a})}}});
}

void accept_fragmented_ready(UploadGate& gate) {
    const auto frame = make_frame(Type::ready, R"({"revision_id":"r"})");
    const auto prefix = std::string_view(frame).substr(0, frame.size() - 1);
    Decoder client;
    expect_partial(client.feed(prefix), prefix.size());
    CHECK(gate.take_payload(99) == 0);
    CHECK(gate.take_trailer(99) == 0);
    CHECK(!gate.complete());

    const auto reply = client.feed(std::string_view(frame).substr(prefix.size()));
    expect_complete(reply, 1, upload_ready);
    CHECK(gate.on_reply(*reply.event));
}

void upload_handshake(std::string_view payload) {
    auto request = empty_upload;
    request.metadata["file_size"] = payload.size();
    const auto frame = make_frame(Type::upload, request.metadata.dump());
    Decoder server;
    expect_complete(server.feed(frame), frame.size(), request);

    UploadGate gate(payload.size());
    accept_fragmented_ready(gate);

    std::string stream(payload);
    stream.append(digest_size, '\0').append(list_frame);
    std::string_view remaining(stream);

    // After the first byte, a one-byte upload can immediately send the digest.
    if (payload.empty()) {
        CHECK(gate.take_payload(remaining.size()) == 0);
    } else {
        CHECK(gate.take_trailer(digest_size) == 0);
        CHECK(gate.take_payload(1) == 1);
        remaining.remove_prefix(1);
    }
    if (payload.size() > 1) {
        CHECK(gate.take_trailer(digest_size) == 0);
        const auto sent = gate.take_payload(remaining.size());
        CHECK(sent == payload.size() - 1);
        remaining.remove_prefix(sent);
    }

    CHECK(gate.take_trailer(digest_size - 1) == digest_size - 1);
    CHECK(!gate.complete());
    remaining.remove_prefix(digest_size - 1);
    CHECK(gate.take_trailer(remaining.size()) == 1);
    CHECK(gate.complete());
    remaining.remove_prefix(1);
    CHECK(gate.take_trailer(1) == 0);
    CHECK(gate.take_payload(1) == 0);
    expect_complete(server.feed(remaining), list_frame.size(), {Type::list});
}

void failed_handshake() {
    const Control invalid_replies[] = {
        {Type::error, {{"code", "NAME_BUSY"}}},
        {Type::success},
        {Type::ready},
        {Type::ready, {{"revision_id", ""}}},
        {Type::ready, {{"revision_id", "r"}, {"extra", true}}},
    };
    for (const auto& reply : invalid_replies) {
        UploadGate gate(3);
        CHECK(!gate.on_reply(reply));
        CHECK(!gate.on_reply(upload_ready));
        CHECK(gate.take_payload(3) == 0);
        CHECK(gate.take_trailer(digest_size) == 0);
        CHECK(!gate.complete());
    }

    UploadGate gate(0);
    CHECK(gate.on_reply(upload_ready));
    CHECK(!gate.on_reply(upload_ready));
    CHECK(gate.take_trailer(digest_size) == 0);
}

} // namespace

int main() {
    upload_at_every_split();
    upload_one_byte_at_a_time();
    adjacent_frames();
    truncated_frames();
    invalid_headers();
    oversized_headers();
    metadata_size_limit();
    malformed_metadata();
    filename_rules();
    file_size_rules();
    control_schemas();
    list_schemas();
    list_requires_strict_order();
    upload_handshake(""sv);
    upload_handshake("\0"sv);
    upload_handshake("\0\xff"sv);
    upload_handshake("\0\xffTCLI"sv);
    failed_handshake();
    std::cout << "V1 codec and upload handshake passed\n";
}
