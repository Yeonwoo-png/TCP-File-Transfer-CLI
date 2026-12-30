#include "check.hpp"

#include <tcli/protocol.hpp>

#include <cstddef>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>
#include <variant>

// Decision 018 replaced the codec. Both must agree, except where the decision says otherwise.

namespace {

using namespace tcli;
using namespace std::literals;

struct Record {
    std::string input;
    std::size_t consumed;
    std::string_view outcome;
    std::string encoded; // Only for a message.
};

#include "previous_codec_results.inc"

std::string_view name_of(RequestError error) {
    switch (error) {
    case RequestError::invalid_request:
        return "invalid_request";
    case RequestError::invalid_name:
        return "invalid_name";
    case RequestError::invalid_cursor:
        return "invalid_cursor";
    case RequestError::too_large:
        return "too_large";
    }
    return "";
}

std::string_view name_of(FrameError error) {
    switch (error) {
    case FrameError::bad_magic:
        return "bad_magic";
    case FrameError::bad_version:
        return "bad_version";
    case FrameError::unknown_type:
        return "unknown_type";
    case FrameError::bad_flags:
        return "bad_flags";
    case FrameError::metadata_too_large:
        return "metadata_too_large";
    case FrameError::truncated:
        return "truncated";
    }
    return "";
}

Record decode(const std::string& input) {
    const auto [consumed, outcome] = Decoder().feed(input);
    Record result{input, consumed, "need_more", ""};
    if (const auto* message = std::get_if<Message>(&outcome)) {
        const auto encoded = encode(*message);
        CHECK(std::holds_alternative<std::string>(encoded));
        result.outcome = "message";
        result.encoded = std::get<std::string>(encoded);
    } else if (const auto* rejected = std::get_if<Rejected>(&outcome)) {
        result.outcome = name_of(rejected->error);
    } else if (const auto* fatal = std::get_if<Fatal>(&outcome)) {
        result.outcome = name_of(fatal->error);
    } else {
        CHECK(std::holds_alternative<NeedMore>(outcome));
    }
    return result;
}

void expect(const Record& previous, std::string_view outcome, const std::string& encoded) {
    const auto now = decode(previous.input);
    const bool as_expected =
        now.consumed == previous.consumed && now.outcome == outcome && now.encoded == encoded;
    if (!as_expected) {
        std::cerr << "input " << previous.input << "\nis now " << now.outcome << '\n';
    }
    CHECK(as_expected);
}

void most_results_are_the_same() {
    for (const auto& previous : same_results) {
        expect(previous, previous.outcome, previous.encoded);
    }
}

// JSON gives the order of fields no meaning. The typed messages do not keep it.
void encoding_puts_fields_in_order() {
    const std::string_view in_order[] = {
        R"({"filename":"a","file_size":0})",
        R"({"filename":"a","file_size":3,"revision_id":"r1"})",
        R"({"entries":[{"filename":"a","file_size":1,"revision_id":"r1"}],"next_cursor":"b"})",
        R"({"code":"X","message":"text"})",
    };
    static_assert(std::size(in_order) == std::size(reordered_results));
    for (std::size_t i = 0; i < std::size(in_order); ++i) {
        const auto& previous = reordered_results[i];
        const auto header = previous.encoded.substr(0, 12); // The length stays the same.
        expect(previous, previous.outcome, header + std::string(in_order[i]));
    }
}

void a_field_of_the_wrong_type_is_an_invalid_request() {
    for (const auto& previous : stricter_results) {
        CHECK(previous.outcome == "invalid_name" || previous.outcome == "invalid_cursor");
        expect(previous, "invalid_request", "");
    }
}

} // namespace

int main() {
    most_results_are_the_same();
    encoding_puts_fields_in_order();
    a_field_of_the_wrong_type_is_an_invalid_request();
    std::cout << std::size(same_results) + std::size(reordered_results) +
                     std::size(stricter_results)
              << " results of the previous codec compared\n";
}
