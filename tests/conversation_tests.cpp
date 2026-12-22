#include "check.hpp"

#include <tcli/conversation.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

namespace {

using namespace tcli;
using namespace std::literals;

constexpr std::uint64_t digest_size = 32;
constexpr auto list_frame = "TCLI\x01\x04\x00\x00\x00\x00\x00\x02{}"sv;

struct Peers {
    Conversation client = Conversation::authenticated(Role::client);
    Conversation server = Conversation::authenticated(Role::server);
};

bool client_sends(Peers& peers, const Message& message) {
    return peers.client.send(message) && peers.server.receive(message);
}

bool server_sends(Peers& peers, const Message& message) {
    return peers.server.send(message) && peers.client.receive(message);
}

void expect_phase(const Peers& peers, Phase phase) {
    CHECK(peers.client.phase() == phase);
    CHECK(peers.server.phase() == phase);
}

void expect_no_body(Conversation& side) {
    const auto phase = side.phase();
    CHECK(side.body_left() == 0);
    CHECK(!side.advance_body(0));
    CHECK(!side.advance_body(1));
    CHECK(side.phase() == phase);
}

void accept_fragmented_ready(Peers& peers) {
    const auto frame = std::get<std::string>(encode(Ready{"r"}));
    const auto prefix = std::string_view(frame).substr(0, frame.size() - 1);
    Decoder decoder;
    CHECK(std::holds_alternative<NeedMore>(decoder.feed(prefix).outcome));
    expect_no_body(peers.client);

    CHECK(peers.server.send(Ready{"r"}));
    const auto reply = decoder.feed(std::string_view(frame).substr(prefix.size()));
    CHECK(reply.consumed == 1);
    CHECK(peers.client.receive(std::get<Message>(reply.outcome)));
    expect_phase(peers, Phase::upload_body);
}

void upload_handshake(std::string_view payload) {
    Peers peers;
    Decoder server_decoder;
    const auto request = std::get<std::string>(encode(Upload{"a", payload.size()}));
    const auto decoded = server_decoder.feed(request);
    CHECK(peers.client.send(Upload{"a", payload.size()}));
    CHECK(peers.server.receive(std::get<Message>(decoded.outcome)));
    expect_phase(peers, Phase::awaiting_upload_ready);
    expect_no_body(peers.client);
    expect_no_body(peers.server);
    accept_fragmented_ready(peers);

    for (std::size_t sent = 0; sent < payload.size(); ++sent) {
        CHECK(peers.client.body_part() == BodyPart::payload);
        CHECK(peers.client.body_left() == payload.size() - sent);
        CHECK(!peers.client.advance_body(peers.client.body_left() + 1));
        CHECK(peers.client.advance_body(1));
    }
    CHECK(peers.client.body_part() == BodyPart::digest);
    CHECK(peers.client.body_left() == digest_size);
    CHECK(peers.client.advance_body(digest_size - 1));
    CHECK(peers.client.phase() == Phase::upload_body);
    CHECK(peers.client.advance_body(1));
    CHECK(peers.client.phase() == Phase::awaiting_upload_result);
    expect_no_body(peers.client);

    std::string stream(payload);
    stream.append(digest_size, '\0').append(list_frame);
    std::string_view arrived(stream);
    while (peers.server.phase() == Phase::upload_body) {
        const auto take = std::min<std::uint64_t>(arrived.size(), peers.server.body_left());
        CHECK(peers.server.advance_body(take));
        arrived.remove_prefix(take);
    }
    CHECK(peers.server.phase() == Phase::awaiting_upload_result);
    CHECK(arrived == list_frame);

    CHECK(server_sends(peers, Success{"r"}));
    expect_phase(peers, Phase::idle);
    const auto next = server_decoder.feed(arrived);
    CHECK(next.consumed == list_frame.size());
    CHECK(client_sends(peers, std::get<Message>(next.outcome)));
}

void partial_writes() {
    Peers peers;
    CHECK(client_sends(peers, Upload{"a", 5}));
    CHECK(server_sends(peers, Ready{"r"}));

    auto& client = peers.client;
    CHECK(client.advance_body(2));
    CHECK(client.body_left() == 3);
    CHECK(client.advance_body(0));
    CHECK(client.body_left() == 3);
    CHECK(!client.advance_body(4));
    CHECK(client.body_left() == 3);
    CHECK(client.body_part() == BodyPart::payload);
    CHECK(client.advance_body(3));
    CHECK(client.body_part() == BodyPart::digest);
    CHECK(client.body_left() == digest_size);
    CHECK(client.advance_body(10));
    CHECK(client.advance_body(0));
    CHECK(client.advance_body(digest_size - 10));
    CHECK(client.phase() == Phase::awaiting_upload_result);
}

void upload_error_keeps_session() {
    Peers busy;
    CHECK(client_sends(busy, Upload{"a", 3}));
    CHECK(server_sends(busy, ErrorReply{"NAME_BUSY"}));
    expect_phase(busy, Phase::idle);
    expect_no_body(busy.client);
    CHECK(client_sends(busy, List{}));
}

void ready_after_upload_error_closes() {
    Peers busy;
    CHECK(client_sends(busy, Upload{"a", 3}));
    CHECK(server_sends(busy, ErrorReply{"NAME_BUSY"}));
    CHECK(!busy.client.receive(Ready{"r"}));
    CHECK(busy.client.phase() == Phase::closed);
    expect_no_body(busy.client);
}

void wrong_upload_reply_closes() {
    const Message violations[] = {Success{}, Success{"r"}, Ready{}, Upload{"a", 0}};
    for (const auto& reply : violations) {
        auto client = Conversation::authenticated(Role::client);
        CHECK(client.send(Upload{"a", 3}));
        CHECK(!client.receive(reply));
        CHECK(client.phase() == Phase::closed);
        CHECK(!client.receive(Ready{"r"}));
        expect_no_body(client);
    }
}

void malformed_ready_closes() {
    auto client = Conversation::authenticated(Role::client);
    CHECK(client.send(Upload{"a", 3}));
    CHECK(!client.receive_rejected(MessageType::ready));
    CHECK(client.phase() == Phase::closed);
}

void upload_success_needs_revision() {
    Peers unnamed;
    CHECK(client_sends(unnamed, Upload{"a", 0}));
    CHECK(server_sends(unnamed, Ready{"r"}));
    CHECK(unnamed.client.advance_body(digest_size));
    CHECK(!unnamed.client.receive(Success{}));
    CHECK(unnamed.client.phase() == Phase::closed);
}

void second_ready_closes() {
    Peers twice;
    CHECK(client_sends(twice, Upload{"a", 0}));
    CHECK(server_sends(twice, Ready{"r"}));
    CHECK(!twice.client.receive(Ready{"r"}));
    expect_no_body(twice.client);
}

void upload_cancel_closes() {
    auto client = Conversation::authenticated(Role::client);
    CHECK(client.send(Upload{"a", 3}));
    CHECK(!client.send(Cancel{}));
    CHECK(client.phase() == Phase::awaiting_upload_ready);
    client.close();
    CHECK(client.phase() == Phase::closed);
    CHECK(!client.send(List{}));
}

void download_accepted() {
    Peers peers;
    CHECK(client_sends(peers, Download{"a"}));
    expect_phase(peers, Phase::awaiting_file_info);
    CHECK(server_sends(peers, FileInfo{"a", 0, "r"}));
    expect_phase(peers, Phase::download_offered);

    expect_no_body(peers.server);
    CHECK(!peers.client.send(Ready{"r"}));
    CHECK(client_sends(peers, Ready{}));
    expect_phase(peers, Phase::download_body);
    CHECK(peers.server.body_part() == BodyPart::digest);
    CHECK(peers.server.advance_body(digest_size));
    CHECK(peers.client.advance_body(digest_size));
    expect_phase(peers, Phase::idle);
}

void download_declined() {
    Peers peers;
    CHECK(client_sends(peers, Download{"a"}));
    CHECK(server_sends(peers, FileInfo{"a", 3, "r"}));
    CHECK(client_sends(peers, Cancel{}));
    expect_phase(peers, Phase::awaiting_cancel_ack);
    expect_no_body(peers.server);
    CHECK(!peers.server.send(Success{"r"}));
    CHECK(server_sends(peers, Success{}));
    expect_phase(peers, Phase::idle);

    Peers missing;
    CHECK(client_sends(missing, Download{"a"}));
    CHECK(server_sends(missing, ErrorReply{"NOT_FOUND"}));
    expect_phase(missing, Phase::idle);
}

void list_exchange() {
    Peers peers;
    CHECK(client_sends(peers, List{}));
    CHECK(!peers.client.send(List{}));
    CHECK(server_sends(peers, ListResult{{{"a", 1, "r"}}, "c"}));
    CHECK(client_sends(peers, List{"c"}));
    CHECK(server_sends(peers, ErrorReply{"INVALID_CURSOR"}));
    expect_phase(peers, Phase::idle);
}

void authentication() {
    Conversation client(Role::client);
    CHECK(!client.send(List{}));
    CHECK(client.send(Auth{"synthetic"}));
    CHECK(client.phase() == Phase::authenticating);
    CHECK(client.receive(Success{}));
    CHECK(client.phase() == Phase::idle);

    Conversation refused(Role::client);
    CHECK(refused.send(Auth{"synthetic"}));
    CHECK(refused.receive(ErrorReply{"FORBIDDEN"}));
    CHECK(refused.phase() == Phase::closed);

    Conversation server(Role::server);
    CHECK(server.receive_rejected(MessageType::auth));
    CHECK(!server.send(Success{}));
    CHECK(server.send(ErrorReply{"INVALID_REQUEST"}));
    CHECK(server.phase() == Phase::closed);
}

void rejected_requests() {
    auto server = Conversation::authenticated(Role::server);
    CHECK(server.receive_rejected(MessageType::upload));
    CHECK(server.phase() == Phase::rejecting);
    CHECK(!server.send(Ready{"r"}));
    CHECK(server.send(ErrorReply{std::string(wire_code(RequestError::invalid_name))}));
    CHECK(server.phase() == Phase::idle);

    auto offered = Conversation::authenticated(Role::server);
    CHECK(offered.receive(Download{"a"}));
    CHECK(offered.send(FileInfo{"a", 3, "r"}));
    CHECK(!offered.receive_rejected(MessageType::ready));
    CHECK(offered.phase() == Phase::closed);

    auto client = Conversation::authenticated(Role::client);
    CHECK(client.send(List{}));
    CHECK(!client.receive_rejected(MessageType::list_result));
    CHECK(client.phase() == Phase::closed);
}

void each_frame_has_one_sender() {
    Peers upload;
    CHECK(client_sends(upload, Upload{"a", 0}));
    CHECK(!upload.client.send(Ready{"r"}));
    CHECK(!upload.server.receive(Ready{"r"}));

    Peers download;
    CHECK(client_sends(download, Download{"a"}));
    CHECK(!download.client.send(FileInfo{"a", 0, "r"}));
    CHECK(server_sends(download, FileInfo{"a", 0, "r"}));
    CHECK(!download.server.send(Ready{}));
    CHECK(!download.server.send(Cancel{}));

    Peers listing;
    CHECK(client_sends(listing, List{}));
    CHECK(!listing.client.send(ListResult{}));

    Conversation server(Role::server);
    CHECK(!server.send(Auth{"synthetic"}));
}

void replies_come_from_the_server() {
    const ErrorReply error{"INVALID_REQUEST"};

    Conversation authenticating(Role::client);
    CHECK(authenticating.send(Auth{"synthetic"}));
    CHECK(!authenticating.send(Success{}));
    CHECK(!authenticating.send(error));

    Peers upload;
    CHECK(client_sends(upload, Upload{"a", 0}));
    CHECK(!upload.client.send(error));
    CHECK(server_sends(upload, Ready{"r"}));
    CHECK(upload.client.advance_body(digest_size));
    CHECK(!upload.client.send(Success{"r"}));
    CHECK(!upload.client.send(error));

    Peers download;
    CHECK(client_sends(download, Download{"a"}));
    CHECK(!download.client.send(error));
    CHECK(server_sends(download, FileInfo{"a", 0, "r"}));
    CHECK(client_sends(download, Cancel{}));
    CHECK(!download.client.send(Success{}));

    auto rejecting = Conversation::authenticated(Role::server);
    CHECK(rejecting.receive_rejected(MessageType::list));
    CHECK(!rejecting.receive(error));

    Conversation rejecting_auth(Role::server);
    CHECK(rejecting_auth.receive_rejected(MessageType::auth));
    CHECK(!rejecting_auth.receive(error));

    auto server = Conversation::authenticated(Role::server);
    CHECK(!server.send(List{}));
    CHECK(!server.send(Disconnect{}));
}

void auth_success_is_empty() {
    Conversation client(Role::client);
    CHECK(client.send(Auth{"synthetic"}));
    CHECK(!client.receive(Success{"r"}));
    CHECK(client.phase() == Phase::closed);
}

void store_failure_keeps_session() {
    Peers peers;
    CHECK(client_sends(peers, Upload{"a", 0}));
    CHECK(server_sends(peers, Ready{"r"}));
    CHECK(peers.client.advance_body(digest_size));
    CHECK(peers.server.advance_body(digest_size));
    CHECK(server_sends(peers, ErrorReply{"STORE_FAILED"}));
    expect_phase(peers, Phase::idle);
}

void rejected_frames_recover_only_at_idle() {
    auto disconnect = Conversation::authenticated(Role::server);
    CHECK(disconnect.receive_rejected(MessageType::disconnect));
    CHECK(disconnect.phase() == Phase::rejecting);

    auto listing = Conversation::authenticated(Role::server);
    CHECK(listing.receive(List{}));
    CHECK(!listing.receive_rejected(MessageType::list));
    CHECK(listing.phase() == Phase::closed);

    auto second_auth = Conversation::authenticated(Role::server);
    CHECK(!second_auth.receive_rejected(MessageType::auth));
    CHECK(second_auth.phase() == Phase::closed);

    auto client = Conversation::authenticated(Role::client);
    CHECK(!client.receive_rejected(MessageType::upload));
    CHECK(client.phase() == Phase::closed);

    Conversation unauthenticated(Role::client);
    CHECK(!unauthenticated.receive_rejected(MessageType::auth));
    CHECK(unauthenticated.phase() == Phase::closed);
}

void download_payload_precedes_digest() {
    Peers peers;
    CHECK(client_sends(peers, Download{"a"}));
    CHECK(server_sends(peers, FileInfo{"a", 3, "r"}));
    CHECK(client_sends(peers, Ready{}));
    CHECK(peers.server.body_part() == BodyPart::payload);
    CHECK(peers.server.body_left() == 3);
    CHECK(!peers.server.advance_body(4));
    CHECK(peers.server.advance_body(3));
    CHECK(peers.server.body_part() == BodyPart::digest);
    CHECK(peers.server.advance_body(digest_size));
    CHECK(peers.server.phase() == Phase::idle);
}

void senders_follow_roles() {
    auto client = Conversation::authenticated(Role::client);
    CHECK(!client.receive(Upload{"a", 0}));
    CHECK(client.phase() == Phase::closed);

    auto server = Conversation::authenticated(Role::server);
    CHECK(!server.send(Download{"a"}));
    CHECK(server.phase() == Phase::idle);
    CHECK(server.receive(Disconnect{}));
    CHECK(server.phase() == Phase::closed);
}

} // namespace

int main() {
    upload_handshake(""sv);
    upload_handshake("\0"sv);
    upload_handshake("\0\xff"sv);
    upload_handshake("\0\xffTCLI"sv);
    partial_writes();
    upload_error_keeps_session();
    ready_after_upload_error_closes();
    wrong_upload_reply_closes();
    malformed_ready_closes();
    upload_success_needs_revision();
    second_ready_closes();
    upload_cancel_closes();
    download_accepted();
    download_declined();
    list_exchange();
    authentication();
    rejected_requests();
    senders_follow_roles();
    each_frame_has_one_sender();
    replies_come_from_the_server();
    auth_success_is_empty();
    store_failure_keeps_session();
    rejected_frames_recover_only_at_idle();
    download_payload_precedes_digest();
    std::cout << "V1 conversation passed\n";
}
