#include "server_loop.hpp"

#include <algorithm>
#include <new>
#include <set>
#include <type_traits>

namespace tcli {
namespace {

// What jobs return. A job that throws returns nothing, and what it owned is already gone.
struct LoggedIn {
    std::optional<Identity> identity;
};
struct Checked {
    bool allowed;
};
struct Listed {
    std::optional<std::variant<ListResult, RequestError, StoreError>> page; // Empty if denied.
};
template <class T>
struct Admitted {
    std::optional<std::variant<T, StoreError>> resource; // Empty if denied.
};
struct Swept {
    std::vector<Identity> denied;
};
struct Published {
    std::optional<StoreError> error;
};

std::string describe(const std::exception_ptr& error) {
    try {
        std::rethrow_exception(error);
    } catch (const std::exception& cause) {
        return cause.what();
    } catch (...) {
        return "unknown error";
    }
}

// The ERROR code for a request the store refused, or none when the server is at fault.
const char* refusal_code(StoreError error) {
    switch (error) {
    case StoreError::already_exists:
        return "ALREADY_EXISTS";
    case StoreError::name_busy:
        return "NAME_BUSY";
    case StoreError::not_found:
        return "NOT_FOUND";
    case StoreError::no_space:
        return "NO_SPACE";
    default:
        return nullptr;
    }
}

} // namespace

Server::Loop::Buffer::Buffer(Counters& counters, std::size_t size)
    : counters_(&counters), bytes_(std::make_unique_for_overwrite<std::byte[]>(size)), size_(size) {
    const auto now = ++counters.buffers;
    auto peak = counters.peak_buffers.load();
    while (peak < now && !counters.peak_buffers.compare_exchange_weak(peak, now)) {}
}

Server::Loop::Buffer::~Buffer() {
    if (bytes_) {
        bytes_.reset();
        --counters_->buffers;
    }
}

// Operations and their jobs.

void Server::Loop::finish_jobs() {
    for (auto& completion : workers.take_completions()) {
        Completion done(std::move(completion)); // Settled at the end of each turn.
        if (done.error) {
            report(log, "run a job", describe(done.error));
        }
        const auto place = operations.find(done.id.operation);
        // Both IDs have to match, although the server never reuses either.
        if (place != operations.end() && place->second->id == done.id) {
            auto& operation = *place->second;
            operation.job = Operation::Job::none;
            (this->*operation.handler)(operation, done);
        }
    }
    retry_deferred(); // Settling frees capacity without a wakeup.
}

void Server::Loop::retry_deferred() {
    while (!deferred.empty()) {
        auto& operation = *operations.at(deferred.front());
        if (!workers.try_submit(operation.id, *operation.deferred)) {
            return;
        }
        deferred.pop_front();
        operation.deferred.reset();
        operation.job = Operation::Job::running;
    }
}

// Never overtakes a deferred job.
void Server::Loop::submit(Operation& operation, Work work, Operation::Handler handler) {
    operation.handler = handler;
    if (deferred.empty() && workers.try_submit(operation.id, work)) {
        operation.job = Operation::Job::running;
        return;
    }
    operation.deferred.emplace(std::move(work));
    operation.job = Operation::Job::deferred;
    deferred.push_back(operation.id.operation);
}

Server::Loop::Operation& Server::Loop::create_operation(std::uint64_t connection_id) {
    const JobId id{connection_id, next_id++};
    auto operation = std::make_unique<Operation>();
    operation->id = id;
    return *operations.emplace(id.operation, std::move(operation)).first->second;
}

Server::Loop::Operation& Server::Loop::begin_operation(Connection& connection) {
    auto& operation = create_operation(connection.id);
    connection.operation = operation.id.operation;
    return operation;
}

// Frees the buffers before the slot. The reference dangles afterwards.
void Server::Loop::end_operation(Operation& operation) {
    if (auto* connection = owner_of(operation)) {
        connection->operation = 0;
    }
    const bool held_slot = operation.transfer != nullptr;
    operations.erase(operation.id.operation);
    if (held_slot) {
        --counters.transfers;
    }
}

void Server::Loop::abandon_operation(Operation& operation) {
    if (operation.job == Operation::Job::running) {
        return; // Its handler finds the connection gone.
    }
    if (operation.transfer) {
        if (!operation.transfer->complete && !operation.transfer->releasing) {
            release(operation);
        }
        return;
    }
    std::erase(deferred, operation.id.operation);
    end_operation(operation);
}

Server::Loop::Operation* Server::Loop::operation_of(const Connection& connection) const {
    const auto place = operations.find(connection.operation);
    return place == operations.end() ? nullptr : place->second.get();
}

// Null when the client has gone, or its connection no longer waits for this operation.
Server::Loop::Connection* Server::Loop::owner_of(const Operation& operation) {
    auto* const connection = find_connection(operation.id.connection);
    return connection && connection->operation == operation.id.operation ? connection : nullptr;
}

// Login, LIST and refused requests. Every request has its user checked before the reply
// says anything else.

void Server::Loop::log_in(Connection& connection, std::string token) {
    auto job = [&users = identities, token = std::move(token)] {
        return LoggedIn{users.authenticate(token)};
    };
    submit(begin_operation(connection), std::move(job), &Loop::on_login_done);
}

void Server::Loop::on_login_done(Operation& operation, Completion& done) {
    auto* const connection = owner_of(operation);
    end_operation(operation);
    if (!connection) {
        return;
    }
    auto* const result = done.result.get_if<LoggedIn>();
    if (!result) {
        connection->broken = true;
    } else if (!result->identity) {
        forbid(*connection);
    } else {
        connection->identity = std::move(*result->identity);
        connection->logged_in = true;
        reply(*connection, Success{});
    }
    drive(*connection);
}

void Server::Loop::refuse(Connection& connection, std::string_view code) {
    auto& operation = begin_operation(connection);
    operation.refusal = code;
    auto job = [&users = identities, identity = connection.identity] {
        return Checked{users.allowed(identity)};
    };
    submit(operation, std::move(job), &Loop::on_refusal_checked);
}

void Server::Loop::on_refusal_checked(Operation& operation, Completion& done) {
    auto* const connection = owner_of(operation);
    auto code = std::move(operation.refusal);
    end_operation(operation);
    if (!connection) {
        return;
    }
    const auto* const result = done.result.get_if<Checked>();
    if (!result) {
        connection->broken = true;
    } else if (!result->allowed) {
        forbid(*connection);
    } else {
        reply(*connection, ErrorReply{std::move(code)});
    }
    drive(*connection);
}

void Server::Loop::list(Connection& connection, List request) {
    auto job = [&users = identities, &files = store, identity = connection.identity,
                request = std::move(request)] {
        Listed result;
        if (users.allowed(identity)) {
            result.page = files.list(identity.user, request);
        }
        return result;
    };
    submit(begin_operation(connection), std::move(job), &Loop::on_list_done);
}

void Server::Loop::on_list_done(Operation& operation, Completion& done) {
    auto* const connection = owner_of(operation);
    end_operation(operation);
    if (!connection) {
        return;
    }
    auto* const result = done.result.get_if<Listed>();
    if (!result) {
        connection->broken = true;
    } else if (!result->page) {
        forbid(*connection);
    } else if (auto* page = std::get_if<ListResult>(&*result->page)) {
        reply(*connection, std::move(*page));
    } else if (const auto* error = std::get_if<RequestError>(&*result->page)) {
        reply(*connection, ErrorReply{std::string(wire_code(*error))});
    } else {
        connection->broken = true; // V1 has no code for a store that cannot be read.
    }
    drive(*connection);
}

// Close the idle sessions of revoked users and replaced tokens. The others are refused at
// their next request.
void Server::Loop::sweep() {
    std::set<Identity> sessions;
    for (const auto& [id, connection] : connections) {
        if (connection->logged_in && connection->conversation.phase() == Phase::idle) {
            sessions.insert(connection->identity);
        }
    }
    next_sweep = Clock::now() + limits.revocation_sweep;
    if (sessions.empty()) {
        return;
    }
    sweeping = true;
    auto job = [&authority = identities, sessions = std::move(sessions)] {
        Swept result;
        for (const auto& identity : sessions) {
            if (!authority.allowed(identity)) {
                result.denied.push_back(identity);
            }
        }
        return result;
    };
    submit(create_operation(0), std::move(job), &Loop::on_sweep_done);
}

void Server::Loop::on_sweep_done(Operation& operation, Completion& done) {
    end_operation(operation);
    sweeping = false;
    next_sweep = Clock::now() + limits.revocation_sweep;
    const auto* const result = done.result.get_if<Swept>();
    if (!result) {
        return; // Requests are still checked one by one.
    }
    std::vector<std::uint64_t> ids;
    for (const auto& [id, connection] : connections) {
        if (connection->logged_in && connection->conversation.phase() == Phase::idle &&
            connection->output.empty() &&
            std::ranges::find(result->denied, connection->identity) != result->denied.end()) {
            ids.push_back(id);
        }
    }
    for (const auto id : ids) {
        close(*find_connection(id));
    }
}

// Admission of transfers.

std::size_t Server::Loop::transfers_of(const std::string& user) const {
    return static_cast<std::size_t>(std::ranges::count_if(operations, [&](const auto& entry) {
        const auto& transfer = entry.second->transfer;
        return transfer && transfer->user == user;
    }));
}

template <class T, class Request>
void Server::Loop::admit_transfer(Connection& connection, Request request,
                                  Operation::Handler handler) {
    if (counters.transfers == limits.transfers ||
        transfers_of(connection.identity.user) >= limits.transfers_per_user) {
        refuse(connection, "SERVER_BUSY");
        return;
    }
    auto& operation = begin_operation(connection);
    operation.transfer = std::make_unique<Transfer>();
    operation.transfer->user = connection.identity.user;
    ++counters.transfers;
    auto job = [&users = identities, &files = store, identity = connection.identity,
                request = std::move(request)] {
        Admitted<T> result;
        if (users.allowed(identity)) {
            if constexpr (std::is_same_v<T, StagedUpload>) {
                result.resource = files.begin_upload(identity.user, request);
            } else {
                result.resource = files.open(identity.user, request.filename);
            }
        }
        return result;
    };
    submit(operation, std::move(job), handler);
}

void Server::Loop::admit(Connection& connection, Upload request) {
    admit_transfer<StagedUpload>(connection, std::move(request), &Loop::on_upload_admitted);
}

void Server::Loop::admit(Connection& connection, Download request) {
    admit_transfer<StoredObject>(connection, std::move(request), &Loop::on_download_admitted);
}

// Take over what the job opened. Null when there is nothing left to offer to a client.
template <class T>
Server::Loop::Connection* Server::Loop::settle_admission(Operation& operation, Completion& done,
                                                         std::optional<T>& resource) {
    auto* const result = done.result.get_if<Admitted<T>>();
    if (result && result->resource) {
        if (auto* opened = std::get_if<T>(&*result->resource)) {
            resource.emplace(std::move(*opened));
        }
    }
    auto* const connection = owner_of(operation);
    if (resource && connection) {
        return connection;
    }
    if (!connection) {
        release(operation);
        return nullptr;
    }
    end_operation(operation);
    if (!result) {
        connection->broken = true;
    } else if (!result->resource) {
        forbid(*connection);
    } else if (const auto* code = refusal_code(std::get<StoreError>(*result->resource))) {
        reply(*connection, ErrorReply{code});
    } else {
        connection->broken = true;
    }
    drive(*connection);
    return nullptr;
}

void Server::Loop::on_upload_admitted(Operation& operation, Completion& done) {
    auto& transfer = *operation.transfer;
    if (auto* connection = settle_admission(operation, done, transfer.staged)) {
        transfer.revision_id = transfer.staged->revision_id();
        offer(operation, *connection, Ready{transfer.revision_id});
    }
}

void Server::Loop::on_download_admitted(Operation& operation, Completion& done) {
    auto& transfer = *operation.transfer;
    if (auto* connection = settle_admission(operation, done, transfer.object)) {
        transfer.digest = transfer.object->digest();
        transfer.unread = transfer.object->info().file_size;
        offer(operation, *connection, transfer.object->info());
    }
}

// Allocate the buffers, then let the client begin.
void Server::Loop::offer(Operation& operation, Connection& connection, const Message& message) {
    auto& transfer = *operation.transfer;
    try {
        transfer.spare.reserve(2);
        transfer.spare.emplace_back(counters, limits.buffer_size);
        transfer.spare.emplace_back(counters, limits.buffer_size);
        reply(connection, message);
    } catch (const std::bad_alloc&) {
        transfer.farewell = ErrorReply{"SERVER_BUSY"};
        release(operation);
    }
    drive(connection);
}

// Transfer progress. The socket side calls store_next and read_ahead as it fills and
// drains buffers, and so does every finished job.

void Server::Loop::store_next(Operation& operation) {
    auto& transfer = *operation.transfer;
    if (operation.job != Operation::Job::none) {
        return;
    }
    if (!transfer.full.empty()) {
        Written owned{std::move(*transfer.staged), std::move(transfer.full.front()), std::nullopt};
        transfer.staged.reset();
        transfer.full.pop_front();
        auto job = [owned = std::move(owned)]() mutable {
            owned.error = owned.staged.write(owned.buffer.content());
            return std::move(owned);
        };
        submit(operation, std::move(job), &Loop::on_write_done);
    } else if (transfer.complete) {
        auto job = [staged = std::move(*transfer.staged), digest = transfer.digest]() mutable {
            return Published{staged.publish(digest)};
        };
        transfer.staged.reset();
        submit(operation, std::move(job), &Loop::on_publish_done);
    }
}

void Server::Loop::on_write_done(Operation& operation, Completion& done) {
    auto& transfer = *operation.transfer;
    auto* const result = done.result.get_if<Written>();
    if (result) {
        transfer.staged.emplace(std::move(result->staged));
        result->buffer.clear();
        transfer.spare.push_back(std::move(result->buffer));
    }
    auto* const connection = owner_of(operation);
    // After a complete submission even a failed write goes on to the digest check, because
    // a mismatch must close the session while a sound upload may be answered.
    if (!result || (!transfer.complete && (result->error || !connection))) {
        fail_transfer(operation);
        return;
    }
    store_next(operation);
    if (connection) {
        drive(*connection);
    }
}

void Server::Loop::on_publish_done(Operation& operation, Completion& done) {
    const auto revision_id = std::move(operation.transfer->revision_id);
    auto* const connection = owner_of(operation);
    end_operation(operation);
    if (!connection) {
        return;
    }
    const auto* const result = done.result.get_if<Published>();
    if (!result || result->error == StoreError::digest_mismatch ||
        result->error == StoreError::uncertain) {
        connection->broken = true;
    } else if (result->error) {
        reply(*connection, ErrorReply{"STORE_FAILED"});
    } else {
        reply(*connection, Success{revision_id});
    }
    drive(*connection);
}

void Server::Loop::read_ahead(Operation& operation) {
    auto& transfer = *operation.transfer;
    if (operation.job != Operation::Job::none || transfer.unread == 0 || transfer.spare.empty()) {
        return;
    }
    const auto wanted = std::min<std::uint64_t>(transfer.unread, limits.buffer_size);
    transfer.unread -= wanted;
    ReadBack owned{std::exchange(transfer.object, std::nullopt), std::move(transfer.spare.back()),
                   false};
    transfer.spare.pop_back();
    auto job = [owned = std::move(owned), wanted, last = transfer.unread == 0]() mutable {
        auto space = owned.buffer.space().first(static_cast<std::size_t>(wanted));
        while (!space.empty()) {
            const auto count = owned.object->read(space);
            if (!count || *count == 0) {
                break;
            }
            owned.buffer.fill(*count);
            space = space.subspan(*count);
        }
        owned.ok = space.empty();
        if (last) {
            owned.object.reset(); // Closed here, so that the loop has nothing left to release.
        }
        return std::move(owned);
    };
    submit(operation, std::move(job), &Loop::on_read_done);
}

void Server::Loop::on_read_done(Operation& operation, Completion& done) {
    auto& transfer = *operation.transfer;
    auto* const result = done.result.get_if<ReadBack>();
    if (result && result->object) {
        transfer.object.emplace(std::move(*result->object));
    }
    auto* const connection = owner_of(operation);
    if (!result || !result->ok || !connection) {
        fail_transfer(operation);
        return;
    }
    transfer.full.push_back(std::move(result->buffer));
    read_ahead(operation);
    drive(*connection);
}

// Close the connection, if there still is one, and give everything back.
void Server::Loop::fail_transfer(Operation& operation) {
    operation.transfer->complete = false;
    if (auto* connection = owner_of(operation)) {
        close(*connection); // Releases the operation.
    } else {
        release(operation);
    }
}

// Give back everything a transfer holds while none of its jobs is running. Destroying a
// staged upload or a stored object can block, so that is a job too. A deferred job holds
// some of them. It is destroyed there without having run.
void Server::Loop::release(Operation& operation) {
    struct Discard {
        std::optional<StagedUpload> staged;
        std::optional<StoredObject> object;
        std::optional<Work> cancelled;
        void operator()() const {}
    };
    auto& transfer = *operation.transfer;
    transfer.releasing = true;
    transfer.active.reset();
    transfer.full.clear();
    transfer.spare.clear();
    if (operation.job == Operation::Job::deferred) {
        std::erase(deferred, operation.id.operation);
        operation.job = Operation::Job::none;
    }
    Discard discard{std::exchange(transfer.staged, std::nullopt),
                    std::exchange(transfer.object, std::nullopt),
                    std::exchange(operation.deferred, std::nullopt)};
    if (discard.staged || discard.object || discard.cancelled) {
        submit(operation, std::move(discard), &Loop::on_release_done);
    } else {
        finish_release(operation);
    }
}

void Server::Loop::on_release_done(Operation& operation, Completion&) {
    auto* const connection = owner_of(operation);
    finish_release(operation);
    if (connection) {
        drive(*connection);
    }
}

// Return the slot, then queue whatever the client was promised after it.
void Server::Loop::finish_release(Operation& operation) {
    auto* const connection = owner_of(operation);
    const auto farewell = std::move(operation.transfer->farewell);
    end_operation(operation);
    if (!connection || !farewell) {
        return;
    }
    if (const auto* digest = std::get_if<Digest>(&*farewell)) {
        connection->output.assign(reinterpret_cast<const char*>(digest->data()), digest->size());
    } else {
        reply(*connection, std::get<Message>(*farewell));
    }
}

} // namespace tcli
