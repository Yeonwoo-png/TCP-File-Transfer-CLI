#include <tcli/conversation.hpp>

#include <optional>

namespace tcli {
namespace {

constexpr std::uint64_t digest_size = 32;

template <class T>
bool carries_revision(const Message& message) {
    const auto* reply = std::get_if<T>(&message);
    return reply && reply->revision_id;
}

std::optional<Phase> next_phase(Phase phase, Role sender, const Message& message) {
    const bool client = sender == Role::client;
    const bool server = sender == Role::server;
    const bool error = std::holds_alternative<ErrorReply>(message);

    switch (phase) {
    case Phase::unauthenticated:
        if (client && std::holds_alternative<Auth>(message)) return Phase::authenticating;
        break;
    case Phase::authenticating:
        if (server && message == Message{Success{}}) return Phase::idle;
        if (server && error) return Phase::closed;
        break;
    case Phase::rejecting_auth:
        if (server && error) return Phase::closed;
        break;
    case Phase::idle:
        if (client && std::holds_alternative<Upload>(message)) return Phase::awaiting_upload_ready;
        if (client && std::holds_alternative<Download>(message)) return Phase::awaiting_file_info;
        if (client && std::holds_alternative<List>(message)) return Phase::awaiting_list_result;
        if (client && std::holds_alternative<Disconnect>(message)) return Phase::closed;
        break;
    case Phase::rejecting:
        if (server && error) return Phase::idle;
        break;
    case Phase::awaiting_upload_ready:
        if (server && carries_revision<Ready>(message)) return Phase::upload_body;
        if (server && error) return Phase::idle;
        break;
    case Phase::awaiting_upload_result:
        if (server && (carries_revision<Success>(message) || error)) return Phase::idle;
        break;
    case Phase::awaiting_file_info:
        if (server && std::holds_alternative<FileInfo>(message)) return Phase::download_offered;
        if (server && error) return Phase::idle;
        break;
    case Phase::download_offered:
        if (client && message == Message{Ready{}}) return Phase::download_body;
        if (client && std::holds_alternative<Cancel>(message)) return Phase::awaiting_cancel_ack;
        break;
    case Phase::awaiting_cancel_ack:
        if (server && message == Message{Success{}}) return Phase::idle;
        break;
    case Phase::awaiting_list_result:
        if (server && (std::holds_alternative<ListResult>(message) || error)) return Phase::idle;
        break;
    case Phase::upload_body:
    case Phase::download_body:
    case Phase::closed:
        break;
    }
    return std::nullopt;
}

} // namespace

bool Conversation::record(Role sender, const Message& message) {
    const auto next = next_phase(phase_, sender, message);
    if (!next) {
        return false;
    }
    if (const auto* upload = std::get_if<Upload>(&message)) {
        payload_left_ = upload->file_size;
        digest_left_ = digest_size;
    } else if (const auto* info = std::get_if<FileInfo>(&message)) {
        payload_left_ = info->file_size;
        digest_left_ = digest_size;
    }
    phase_ = *next;
    return true;
}

bool Conversation::send(const Message& message) {
    return record(role_, message);
}

bool Conversation::receive(const Message& message) {
    const auto peer = role_ == Role::client ? Role::server : Role::client;
    if (!record(peer, message)) {
        close();
        return false;
    }
    return true;
}

bool Conversation::receive_rejected(MessageType type) {
    const bool client_request = type == MessageType::upload || type == MessageType::download ||
                                type == MessageType::list || type == MessageType::disconnect;
    if (role_ == Role::server && phase_ == Phase::idle && client_request) {
        phase_ = Phase::rejecting;
        return true;
    }
    if (role_ == Role::server && phase_ == Phase::unauthenticated && type == MessageType::auth) {
        phase_ = Phase::rejecting_auth;
        return true;
    }
    close();
    return false;
}

std::uint64_t Conversation::body_left() const {
    if (phase_ != Phase::upload_body && phase_ != Phase::download_body) {
        return 0;
    }
    return payload_left_ > 0 ? payload_left_ : digest_left_;
}

BodyPart Conversation::body_part() const {
    return payload_left_ > 0 ? BodyPart::payload : BodyPart::digest;
}

bool Conversation::advance_body(std::uint64_t bytes) {
    if (phase_ != Phase::upload_body && phase_ != Phase::download_body) {
        return false;
    }
    if (bytes > body_left()) {
        return false;
    }
    if (payload_left_ > 0) {
        payload_left_ -= bytes;
    } else {
        digest_left_ -= bytes;
    }
    if (digest_left_ == 0) {
        phase_ = phase_ == Phase::upload_body ? Phase::awaiting_upload_result : Phase::idle;
    }
    return true;
}

} // namespace tcli
