#include "server_loop.hpp"

#include <algorithm>

#include <sys/epoll.h>

namespace tcli {
namespace {

// Transport calls per turn, so that one busy connection cannot keep the loop.
constexpr int calls_per_turn = 64;

std::size_t at_most(std::size_t space, std::uint64_t left) {
    return static_cast<std::size_t>(std::min<std::uint64_t>(space, left));
}

} // namespace

// Move bytes until the connection has to wait for something, then watch for that.
void Server::Loop::drive(Connection& connection) {
    for (int steps = 0; !connection.broken; ++steps) {
        if (steps == calls_per_turn) {
            runnable.insert(connection.id);
            break;
        }
        // This runs until the transport itself reports no more input, because epoll cannot see
        // what the transport has already decrypted.
        if (const auto events = step(connection)) {
            watch(connection, *events);
            break;
        }
    }
    if (connection.broken || (connection.retiring && !is_owed_an_answer(connection))) {
        close(connection);
        return;
    }
    set_deadline(connection);
}

// Ends the connection for a reason of the server's own. What already arrived still counts.
void Server::Loop::retire(Connection& connection) {
    connection.retiring = true;
    drive(connection);
}

// Whether an upload that was read completely awaits its result, or the last reply of an
// exchange is on its way. Only these keep a retiring connection open.
bool Server::Loop::is_owed_an_answer(const Connection& connection) {
    const auto phase = connection.conversation.phase();
    const bool answered = phase == Phase::idle || phase == Phase::closed;
    return phase == Phase::awaiting_upload_result || (answered && !connection.output.empty());
}

// Try one transport call. Empty after progress. Otherwise the events to wait for, which
// are none while the next step is up to a worker and input must stay in the socket.
Server::Loop::WaitEvents Server::Loop::step(Connection& connection) {
    if (!connection.handshaken) {
        const auto status = connection.transport->handshake();
        if (status != IoStatus::ok) {
            return blocked(connection, status);
        }
        connection.handshaken = true;
        return std::nullopt;
    }
    if (!connection.output.empty()) {
        return write_output(connection);
    }
    switch (connection.conversation.phase()) {
    case Phase::unauthenticated:
    case Phase::idle:
    case Phase::download_offered:
        return read_frame(connection);
    case Phase::upload_body:
        return read_body(connection);
    case Phase::download_body:
        return write_body(connection);
    default:
        return expect_silence(connection); // The server owes the next frame.
    }
}

std::uint32_t Server::Loop::blocked(Connection& connection, IoStatus status) {
    switch (status) {
    case IoStatus::want_read:
        return EPOLLIN;
    case IoStatus::want_write:
        return EPOLLOUT;
    default:
        connection.broken = true;
        return 0;
    }
}

// While the server owes a frame or a body, any input breaks V1. It is never the start of
// a body or the next request. A client that went away is noticed here too.
std::uint32_t Server::Loop::expect_silence(Connection& connection) {
    const auto result = connection.transport->read(scratch);
    if (result.status == IoStatus::ok) {
        connection.broken = true;
        return 0;
    }
    return blocked(connection, result.status);
}

Server::Loop::WaitEvents Server::Loop::write_output(Connection& connection) {
    // Until the last byte is written the client cannot have the whole reply.
    const auto quiet = expect_silence(connection);
    if (connection.broken) {
        return 0;
    }
    const auto unsent = std::as_bytes(std::span(connection.output)).subspan(connection.sent);
    const auto result = connection.transport->write(unsent);
    if (result.status != IoStatus::ok) {
        return quiet | blocked(connection, result.status);
    }
    connection.sent += result.bytes;
    if (connection.conversation.phase() == Phase::download_body &&
        !connection.conversation.advance_body(result.bytes)) {
        connection.broken = true;
    }
    if (connection.sent == connection.output.size()) {
        connection.output.clear();
        connection.sent = 0;
        connection.broken = connection.broken || connection.retiring;
    }
    return std::nullopt;
}

Server::Loop::WaitEvents Server::Loop::read_frame(Connection& connection) {
    const auto result = connection.transport->read(scratch);
    if (result.status != IoStatus::ok) {
        return blocked(connection, result.status);
    }
    auto decoded =
        connection.decoder.feed({reinterpret_cast<const char*>(scratch.data()), result.bytes});
    if (std::holds_alternative<NeedMore>(decoded.outcome)) {
        return std::nullopt;
    }
    auto& conversation = connection.conversation;
    auto* const message = std::get_if<Message>(&decoded.outcome);
    const auto* const rejected = std::get_if<Rejected>(&decoded.outcome);
    // No frame may be followed by anything before the server answers it.
    if (decoded.consumed != result.bytes || (message && !conversation.receive(*message)) ||
        (rejected && !conversation.receive_rejected(rejected->type)) || (!message && !rejected)) {
        connection.broken = true;
    } else if (message) {
        handle(connection, *message);
    } else if (conversation.phase() == Phase::rejecting_auth) {
        connection.retiring = true;
        reply(connection, ErrorReply{std::string(wire_code(rejected->error))});
    } else {
        check(connection, Refusal{std::string(wire_code(rejected->error))});
    }
    return std::nullopt;
}

Server::Loop::WaitEvents Server::Loop::read_body(Connection& connection) {
    auto& conversation = connection.conversation;
    auto& operation = *operation_of(connection);
    auto& transfer = *operation.transfer;
    const bool payload = conversation.body_part() == BodyPart::payload;
    const auto left = conversation.body_left();
    std::span<std::byte> space;
    if (payload) {
        if (!transfer.active) {
            if (transfer.spare.empty()) {
                return 0; // Both buffers are full. The rest may stay in the socket for now.
            }
            transfer.active.emplace(std::move(transfer.spare.back()));
            transfer.spare.pop_back();
        }
        space = transfer.active->space();
    } else {
        space = std::span(transfer.digest).last(static_cast<std::size_t>(left));
    }
    const auto result = connection.transport->read(space.first(at_most(space.size(), left)));
    if (result.status != IoStatus::ok) {
        return blocked(connection, result.status);
    }
    if (!conversation.advance_body(result.bytes)) {
        connection.broken = true;
        return 0;
    }
    if (payload) {
        count_payload(connection, result.bytes);
        transfer.active->fill(result.bytes);
        if (transfer.active->space().empty() || conversation.body_part() == BodyPart::digest) {
            transfer.full.push_back(std::move(*transfer.active));
            transfer.active.reset();
        }
    }
    transfer.complete = conversation.phase() == Phase::awaiting_upload_result;
    store_next(operation);
    return std::nullopt;
}

Server::Loop::WaitEvents Server::Loop::write_body(Connection& connection) {
    auto& conversation = connection.conversation;
    auto* const operation = operation_of(connection);
    if (conversation.body_part() == BodyPart::digest) {
        // The client may ask for more as soon as it has the digest, so free the slot first.
        if (operation && !operation->transfer->releasing) {
            operation->transfer->farewell = operation->transfer->digest;
            release(*operation);
            return std::nullopt;
        }
        return expect_silence(connection);
    }
    const auto quiet = expect_silence(connection);
    if (connection.broken) {
        return 0;
    }
    auto& transfer = *operation->transfer;
    if (!transfer.active) {
        if (transfer.full.empty()) {
            return quiet;
        }
        transfer.active.emplace(std::move(transfer.full.front()));
        transfer.full.pop_front();
    }
    const auto result = connection.transport->write(transfer.active->content());
    if (result.status != IoStatus::ok) {
        return quiet | blocked(connection, result.status);
    }
    if (!conversation.advance_body(result.bytes)) {
        connection.broken = true;
        return 0;
    }
    count_payload(connection, result.bytes);
    transfer.active->drain(result.bytes);
    if (transfer.active->content().empty()) {
        transfer.active->clear();
        transfer.spare.push_back(std::move(*transfer.active));
        transfer.active.reset();
        read_ahead(*operation);
    }
    return std::nullopt;
}

void Server::Loop::handle(Connection& connection, Message& message) {
    if (auto* auth = std::get_if<Auth>(&message)) {
        log_in(connection, std::move(auth->token));
    } else if (auto* request = std::get_if<List>(&message)) {
        check(connection, std::move(*request));
    } else if (auto* upload = std::get_if<Upload>(&message)) {
        check(connection, std::move(*upload));
    } else if (auto* download = std::get_if<Download>(&message)) {
        check(connection, std::move(*download));
    } else if (std::holds_alternative<Ready>(message)) {
        read_ahead(*operation_of(connection));
    } else if (std::holds_alternative<Cancel>(message)) {
        auto& operation = *operation_of(connection);
        operation.transfer->farewell = Success{};
        release(operation);
    } else {
        connection.broken = true; // DISCONNECT.
    }
}

void Server::Loop::reply(Connection& connection, const Message& message) {
    auto encoded = encode(message);
    auto* const bytes = std::get_if<std::string>(&encoded);
    if (!bytes || !connection.conversation.send(message)) {
        connection.broken = true;
        return;
    }
    connection.output = std::move(*bytes);
}

void Server::Loop::forbid(Connection& connection) {
    connection.retiring = true;
    reply(connection, ErrorReply{"FORBIDDEN"});
}

Server::Loop::Wait Server::Loop::waits_for(const Connection& connection) const {
    if (!connection.handshaken || !connection.logged_in) {
        return Wait::login;
    }
    if (!connection.output.empty()) {
        return Wait::client;
    }
    const auto* const operation = operation_of(connection);
    switch (connection.conversation.phase()) {
    case Phase::idle:
        return Wait::idle;
    case Phase::download_offered:
        return Wait::client;
    case Phase::upload_body: {
        const auto& transfer = *operation->transfer;
        const bool payload = connection.conversation.body_part() == BodyPart::payload;
        return payload && !transfer.active && transfer.spare.empty() ? Wait::server : Wait::client;
    }
    case Phase::download_body:
        return operation && (operation->transfer->active || !operation->transfer->full.empty())
                   ? Wait::client
                   : Wait::server;
    default:
        return Wait::server;
    }
}

Server::Loop::Stage Server::Loop::stage_of(const Connection& connection) {
    const auto phase = connection.conversation.phase();
    if (phase == Phase::download_body) {
        return Stage::body; // Its digest is output too.
    }
    if (!connection.output.empty()) {
        return Stage::reply;
    }
    return phase == Phase::upload_body        ? Stage::body
           : phase == Phase::download_offered ? Stage::offer
                                              : Stage::none;
}

void Server::Loop::count_payload(Connection& connection, std::size_t bytes) {
    connection.moved += bytes;
    connection.transferred += bytes;
}

// A partial request does not extend the idle deadline, and nothing extends the login one.
// Only file data renews a window, and only once enough of it has moved. What exceeds that is
// not credited to the next one.
void Server::Loop::set_deadline(Connection& connection) {
    const auto wait = waits_for(connection);
    if (wait == Wait::login) {
        return;
    }
    const auto now = Clock::now();
    const auto stage = stage_of(connection);
    const auto before = std::exchange(connection.wait, wait);
    if (stage != connection.stage || connection.moved >= min_progress) {
        connection.stage = stage;
        connection.moved = 0;
        connection.window_left = limits.transfer_timeout;
    } else if (wait == before) {
        return;
    } else if (before == Wait::client) {
        connection.window_left = std::max(connection.deadline - now, Clock::duration::zero());
    }
    connection.deadline = wait == Wait::server ? Clock::time_point::max()
                          : wait == Wait::idle ? now + limits.idle_timeout
                                               : now + connection.window_left;
    next_expiry = std::min(next_expiry, connection.deadline);
}

} // namespace tcli
