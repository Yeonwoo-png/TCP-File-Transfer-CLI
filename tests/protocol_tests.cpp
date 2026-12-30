#include "check.hpp"

#include <tcli/protocol.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <variant>

#include <time.h>

namespace {

using namespace tcli;
using namespace std::literals;
using Type = MessageType;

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

constexpr auto upload_frame = "\x54\x43\x4c\x49\x01\x02\x00\x00\x00\x00\x00\x1e"
                              R"({"filename":"a","file_size":0})"sv;
static_assert(upload_frame.size() == 42);
constexpr auto list_frame = "TCLI\x01\x04\x00\x00\x00\x00\x00\x02{}"sv;

const Message empty_upload = Upload{"a", 0};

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

std::string json_string(std::string_view text) {
    return '"' + std::string(text) + '"';
}

std::string entry_json(std::string_view name) {
    return R"({"filename":)" + json_string(name) + R"(,"file_size":0,"revision_id":"r"})";
}

void expect_complete(const DecodeResult& result, std::size_t consumed, const Message& message) {
    CHECK(result.consumed == consumed);
    const auto* decoded = std::get_if<Message>(&result.outcome);
    CHECK(decoded != nullptr);
    CHECK(*decoded == message);
}

void expect_partial(const DecodeResult& result, std::size_t consumed) {
    CHECK(result.consumed == consumed);
    CHECK(std::holds_alternative<NeedMore>(result.outcome));
}

void expect_fatal(Decoder& decoder, std::string_view input, FrameError error,
                  std::size_t consumed, bool eof = false) {
    const auto result = decoder.feed(input, eof);
    const auto* fatal = std::get_if<Fatal>(&result.outcome);
    CHECK(fatal != nullptr);
    CHECK(fatal->error == error);
    CHECK(result.consumed == consumed);

    const auto next = decoder.feed(list_frame);
    const auto* still_fatal = std::get_if<Fatal>(&next.outcome);
    CHECK(still_fatal != nullptr);
    CHECK(still_fatal->error == error);
    CHECK(next.consumed == 0);
}

void expect_rejected(Type type, std::string_view json,
                     RequestError error = RequestError::invalid_request,
                     std::uint64_t max_file_size = INT64_MAX) {
    Decoder decoder(max_file_size);
    auto bytes = make_frame(type, json);
    bytes.append(list_frame);

    const auto result = decoder.feed(bytes);
    const auto* rejected = std::get_if<Rejected>(&result.outcome);
    CHECK(rejected != nullptr);
    CHECK(rejected->type == type);
    CHECK(rejected->error == error);
    CHECK(result.consumed == header_size + json.size());

    const auto remaining = std::string_view(bytes).substr(result.consumed);
    expect_complete(decoder.feed(remaining), list_frame.size(), List{});
}

void expect_valid(const Message& message, std::string_view json) {
    const auto frame = make_frame(type_of(message), json);
    const auto encoded = encode(message);
    CHECK(std::holds_alternative<std::string>(encoded));
    CHECK(std::get<std::string>(encoded) == frame);
    expect_complete(Decoder().feed(frame), frame.size(), message);
}

void expect_invalid(const Message& message, std::string_view json,
                    RequestError error = RequestError::invalid_request) {
    expect_rejected(type_of(message), json, error);
    const auto encoded = encode(message);
    CHECK(std::holds_alternative<RequestError>(encoded));
    CHECK(std::get<RequestError>(encoded) == error);
}

void message_types_follow_wire_ids() {
    CHECK(type_of(Auth{}) == Type::auth);
    CHECK(type_of(Upload{}) == Type::upload);
    CHECK(type_of(Download{}) == Type::download);
    CHECK(type_of(List{}) == Type::list);
    CHECK(type_of(Disconnect{}) == Type::disconnect);
    CHECK(type_of(Ready{}) == Type::ready);
    CHECK(type_of(FileInfo{}) == Type::file_info);
    CHECK(type_of(ListResult{}) == Type::list_result);
    CHECK(type_of(Success{}) == Type::success);
    CHECK(type_of(ErrorReply{}) == Type::error);
    CHECK(type_of(Cancel{}) == Type::cancel);
}

void request_errors_use_wire_codes() {
    CHECK(wire_code(RequestError::invalid_request) == "INVALID_REQUEST");
    CHECK(wire_code(RequestError::invalid_name) == "INVALID_NAME");
    CHECK(wire_code(RequestError::invalid_cursor) == "INVALID_CURSOR");
    CHECK(wire_code(RequestError::too_large) == "TOO_LARGE");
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
        CHECK(std::holds_alternative<CleanEof>(decoder.feed({}, true).outcome));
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
    expect_complete(decoder.feed(remaining), list_frame.size(), List{});
}

void truncated_frames() {
    for (std::size_t size = 1; size < upload_frame.size(); ++size) {
        const auto prefix = upload_frame.substr(0, size);
        Decoder separate_eof;
        expect_partial(separate_eof.feed(prefix), size);
        expect_fatal(separate_eof, {}, FrameError::truncated, 0, true);

        Decoder same_call;
        expect_fatal(same_call, prefix, FrameError::truncated, size, true);
    }
}

void invalid_headers() {
    auto corrupt = [](std::size_t offset, char value, FrameError error) {
        std::string bytes(upload_frame);
        bytes[offset] = value;
        bytes.append(list_frame);
        Decoder decoder;
        expect_fatal(decoder, bytes, error, header_size);
    };
    corrupt(0, 'X', FrameError::bad_magic);
    corrupt(4, 2, FrameError::bad_version);
    corrupt(5, 0, FrameError::unknown_type);
    corrupt(5, 12, FrameError::unknown_type);
    corrupt(6, 1, FrameError::bad_flags);
    corrupt(7, 1, FrameError::bad_flags);
}

void oversized_headers() {
    constexpr auto oversized = "TCLI\x01\x02\x00\x00\x00\x01\x00\x01"sv;
    Decoder header_only;
    expect_fatal(header_only, oversized, FrameError::metadata_too_large, header_size);

    std::string bytes(oversized);
    bytes.append(list_frame);
    Decoder together;
    expect_fatal(together, bytes, FrameError::metadata_too_large, header_size);

    Decoder fragmented;
    constexpr auto prefix = oversized.substr(0, header_size - 1);
    expect_partial(fragmented.feed(prefix), prefix.size());
    const auto remaining = std::string_view(bytes).substr(prefix.size());
    expect_fatal(fragmented, remaining, FrameError::metadata_too_large, 1);

    Decoder largest;
    constexpr auto max_length = "TCLI\x01\x02\x00\x00\xff\xff\xff\xff"sv;
    expect_fatal(largest, max_length, FrameError::metadata_too_large, header_size);
}

void metadata_size_limit() {
    std::string json = "{}";
    json.resize(metadata_limit, ' ');
    const auto frame = make_frame(Type::list, json);
    expect_complete(Decoder().feed(frame), header_size + metadata_limit, List{});

    constexpr auto empty_message = R"({"code":"INVALID_REQUEST","message":""})"sv;
    ErrorReply reply{"INVALID_REQUEST", std::string(metadata_limit - empty_message.size(), 'a')};
    CHECK(std::get<std::string>(encode(reply)).size() == header_size + metadata_limit);
    reply.message->push_back('a');
    CHECK(std::get<FrameError>(encode(reply)) == FrameError::metadata_too_large);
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

    expect_rejected(Type::download, R"({"filename":1})");
    expect_rejected(Type::upload, R"({"filename":1,"file_size":0})");
    expect_rejected(Type::list, R"({"cursor":1})");
    expect_rejected(Type::list_result, R"({"entries":[],"next_cursor":1})");
}

void filename_rules() {
    for (auto name : {"", ".", "..", "a/b", R"(a\\b)", R"(a\u0000)", R"(a\n)", R"(\u007f)",
                      R"(\u0080)", R"(\u009f)"}) {
        expect_rejected(Type::download, R"({"filename":)" + json_string(name) + "}",
                        RequestError::invalid_name);
    }

    const auto name = std::string(253, 'a') + "\xc3\xa9";
    expect_valid(Download{name}, R"({"filename":)" + json_string(name) + "}");
    expect_invalid(Download{name + "x"}, R"({"filename":)" + json_string(name + "x") + "}",
                   RequestError::invalid_name);
}

void file_size_rules() {
    auto upload_json = [](std::string value) {
        return R"({"filename":"a","file_size":)" + value + "}";
    };
    for (auto value : {"-1", "-0", "1.5", "1.0", "1e0", "01", "true", "null", "\"0\"",
                       "18446744073709551616", "1e99999"}) {
        expect_rejected(Type::upload, upload_json(value));
    }
    expect_rejected(Type::upload, R"({"filename":".","file_size":1e0})");

    expect_rejected(Type::upload, upload_json("8"), RequestError::too_large, 7);
    const auto frame = make_frame(Type::upload, upload_json("7"));
    expect_complete(Decoder(7).feed(frame), frame.size(), Upload{"a", 7});

    expect_rejected(Type::upload, upload_json("9223372036854775808"), RequestError::too_large,
                    UINT64_MAX);
    expect_valid(Upload{"a", INT64_MAX}, upload_json("9223372036854775807"));
    const Upload too_large{"a", std::uint64_t{INT64_MAX} + 1};
    CHECK(std::get<RequestError>(encode(too_large)) == RequestError::too_large);
}

void control_schemas() {
    expect_valid(Auth{"synthetic"}, R"({"token":"synthetic"})");
    expect_invalid(Auth{""}, R"({"token":""})");
    expect_rejected(Type::auth, R"({"token":1})");

    expect_valid(Disconnect{}, "{}");
    expect_rejected(Type::disconnect, R"({"extra":0})");
    expect_valid(Cancel{}, "{}");
    expect_rejected(Type::cancel, R"({"extra":1})");

    expect_valid(Ready{}, "{}");
    const auto id = std::string(128, 'r');
    expect_valid(Ready{id}, R"({"revision_id":)" + json_string(id) + "}");
    expect_invalid(Ready{id + "r"}, R"({"revision_id":)" + json_string(id + "r") + "}");
    expect_invalid(Ready{"\xc3\xa9"}, "{\"revision_id\":\"\xc3\xa9\"}");
    expect_invalid(Ready{""}, R"({"revision_id":""})");
    expect_rejected(Type::ready, R"({"revision_id":"r","extra":true})");

    expect_valid(FileInfo{"a", 0, "r"}, R"({"filename":"a","file_size":0,"revision_id":"r"})");
    expect_rejected(Type::file_info, R"({"filename":"a","file_size":0})");

    expect_valid(Success{}, "{}");
    expect_valid(Success{"r"}, R"({"revision_id":"r"})");
    expect_invalid(Success{""}, R"({"revision_id":""})");

    expect_valid(ErrorReply{"SERVER_BUSY"}, R"({"code":"SERVER_BUSY"})");
    expect_valid(ErrorReply{"NAME_BUSY", "x"}, R"({"code":"NAME_BUSY","message":"x"})");
    expect_rejected(Type::error, R"({"message":"missing code"})");
}

void list_schemas() {
    const auto cursor = std::string(1024, 'c');
    expect_valid(List{cursor}, R"({"cursor":)" + json_string(cursor) + "}");
    expect_invalid(List{cursor + "c"}, R"({"cursor":)" + json_string(cursor + "c") + "}",
                   RequestError::invalid_cursor);
    expect_invalid(List{"\xc3\xa9"}, "{\"cursor\":\"\xc3\xa9\"}", RequestError::invalid_cursor);

    ListResult page;
    std::string entries;
    for (int i = 100; i < 200; ++i) {
        const auto name = std::to_string(i);
        page.entries.push_back({name, 0, "r"});
        entries += (entries.empty() ? "" : ",") + entry_json(name);
    }
    page.next_cursor = "c";
    expect_valid(page, R"({"entries":[)" + entries + R"(],"next_cursor":"c"})");

    page.entries.push_back({"200", 0, "r"});
    page.next_cursor.reset();
    expect_invalid(page, R"({"entries":[)" + entries + "," + entry_json("200") + "]}");
    expect_invalid(ListResult{{}, ""}, R"({"entries":[],"next_cursor":""})",
                   RequestError::invalid_cursor);
    expect_rejected(Type::list_result,
                    R"({"entries":[{"filename":"a","file_size":0,"file_size":1,"revision_id":"r"}]})");
}

// The least time this thread needed to decode the frame in a few attempts.
std::chrono::nanoseconds decoding_time(std::string_view frame) {
    const auto used = [] {
        timespec time{};
        CHECK(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) == 0);
        return std::chrono::seconds(time.tv_sec) + std::chrono::nanoseconds(time.tv_nsec);
    };
    auto least = std::chrono::nanoseconds::max();
    for (int i = 0; i < 5; ++i) {
        Decoder decoder;
        const auto start = used();
        CHECK(decoder.feed(frame).consumed == frame.size());
        least = std::min(least, used() - start);
    }
    return least;
}

// The server decodes on the thread that serves everyone, also before a login.
void no_metadata_is_slow_to_reject() {
    const auto repeated = [](std::string_view item, std::size_t size) {
        std::string items;
        while (items.size() + item.size() < size) {
            items += item;
        }
        return items;
    };
    const auto harmless =
        make_frame(Type::auth, R"({"token":)" + json_string(std::string(60'000, 'a')) + "}");
    const auto limit = 20 * decoding_time(harmless);
    const auto numbers_then_objects = repeated("0,", 32'000) + repeated("{},", 32'000);
    for (const auto& json : {
             "[" + repeated("{},", 64'000) + "{}]",
             R"({"entries":[)" + repeated("{},", 64'000) + "{}]}",
             "[" + numbers_then_objects + "{}]",
             "[" + repeated("[],", 64'000) + "[]]",
             "[" + repeated("0,", 64'000) + "0]",
         }) {
        expect_rejected(Type::auth, json);
        CHECK(decoding_time(make_frame(Type::auth, json)) < limit);
    }
}

void list_requires_strict_order() {
    const FileInfo a{"a", 1, "r1"};
    const FileInfo b{"b", 2, "r2"};
    const auto a_json = R"({"filename":"a","file_size":1,"revision_id":"r1"})"s;
    const auto b_json = R"({"filename":"b","file_size":2,"revision_id":"r2"})"s;
    expect_valid(ListResult{{a, b}}, R"({"entries":[)" + a_json + "," + b_json + "]}");
    expect_invalid(ListResult{{b, a}}, R"({"entries":[)" + b_json + "," + a_json + "]}");
    expect_invalid(ListResult{{a, a}}, R"({"entries":[)" + a_json + "," + a_json + "]}");
}

} // namespace

int main() {
    message_types_follow_wire_ids();
    request_errors_use_wire_codes();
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
    no_metadata_is_slow_to_reject();
    std::cout << "V1 codec passed\n";
}
