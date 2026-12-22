#pragma once

#include <cstdint>

#include <tcli/protocol.hpp>

namespace tcli {

enum class Role { client, server };

// Where one connection stands in the V1 exchanges. Client and server run the same
// table, each recording the frames it sends and receives and the body bytes it moves.
enum class Phase {
    unauthenticated,        // Only AUTH may start. A loopback harness can start at idle.
    authenticating,         // SUCCESS opens the session. ERROR closes it.
    rejecting_auth,         // The server rejected a malformed AUTH. It owes ERROR, then closes.
    idle,                   // Ready for one request.
    rejecting,              // The server rejected a malformed request. It owes ERROR.
    awaiting_upload_ready,  // READY with a revision ID starts the body. ERROR returns to idle.
    upload_body,            // The client sends file_size payload bytes, then the digest.
    awaiting_upload_result, // SUCCESS with the revision ID or ERROR returns to idle.
    awaiting_file_info,     // FILE_INFO offers the file. ERROR returns to idle.
    download_offered,       // The client sends an empty READY to accept or CANCEL to decline.
    awaiting_cancel_ack,    // An empty SUCCESS returns to idle.
    download_body,          // The server sends file_size payload bytes, then the digest.
    awaiting_list_result,   // LIST_RESULT or ERROR returns to idle.
    closed
};

enum class BodyPart { payload, digest };

class Conversation {
public:
    explicit Conversation(Role role) : Conversation(role, Phase::unauthenticated) {}

    // For a loopback harness that injects an identity outside the wire exchange.
    [[nodiscard]] static Conversation authenticated(Role role) { return {role, Phase::idle}; }

    [[nodiscard]] Phase phase() const { return phase_; }

    // Call after encode succeeds and before writing the frame. False means V1
    // forbids the message here, so do not write it.
    [[nodiscard]] bool send(const Message& message);

    // Call for each decoded frame. False means the peer broke V1 and the phase is closed.
    [[nodiscard]] bool receive(const Message& message);

    // Call for each rejected frame. A server owes ERROR for a rejected UPLOAD, DOWNLOAD,
    // LIST or DISCONNECT at idle, and keeps the session. It owes ERROR for a rejected AUTH
    // before authentication, then closes. Any other rejected frame closes the phase.
    [[nodiscard]] bool receive_rejected(MessageType type);

    // Closing is how V1 cancels a pending upload or a body in progress, and how a
    // receiver ends a session after a digest mismatch or timeout.
    void close() { phase_ = Phase::closed; }

    // Bytes left in the current part of the body. Zero outside upload_body and download_body.
    [[nodiscard]] std::uint64_t body_left() const;
    [[nodiscard]] BodyPart body_part() const;

    // Record bytes the socket actually wrote, or delivered, for the current part.
    // Returns false and changes nothing outside a body phase or past the end of the part.
    // After the last digest byte, an upload awaits its result and a download returns to idle.
    [[nodiscard]] bool advance_body(std::uint64_t bytes);

private:
    Conversation(Role role, Phase start) : role_(role), phase_(start) {}

    bool record(Role sender, const Message& message);

    Role role_;
    Phase phase_;
    std::uint64_t payload_left_ = 0;
    std::uint64_t digest_left_ = 0;
};

} // namespace tcli
