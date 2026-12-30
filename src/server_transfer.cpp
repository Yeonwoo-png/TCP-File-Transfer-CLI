#include "server_loop.hpp"

#include <algorithm>
#include <new>
#include <set>
#include <type_traits>

namespace tcli {
namespace {

// What jobs return. A job that throws returns nothing, and what it owned is already gone.
struct LoggedIn {
    std::variant<Identity, LoginError> outcome;
};
struct Checked {
    Access access;
};
struct Listed {
    Access access;
    std::optional<std::variant<ListResult, RequestError, StoreError>> page; // Only if allowed.
};
template <class T>
struct Admitted {
    Access access;
    std::optional<std::variant<T, StoreError>> resource; // Only if allowed.
};
struct Swept {
    std::vector<Identity> revoked;
    bool complete = true;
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

void Server::Loop::finish_jobs(Pool& pool) {
    for (auto& completion : pool.workers.take_completions()) {
        Completion done(std::move(completion)); // Settled at the end of each turn.
        if (done.error) {
            report(log, "run a job", describe(done.error));
        }
        const auto place = operations.find(done.id.operation);
        // Both IDs have to match, although the server never reuses either.
        if (place != operations.end() && place->second->id == done.id) {
            auto& operation = *place->second;
            operation.job = Operation::Job::none;
            const auto share = pool.submitted.find(operation.user);
            if (--share->second == 0) {
                pool.submitted.erase(share);
            }
            (this->*operation.handler)(operation, done);
        }
    }
    submit_deferred(pool); // Settling frees capacity without a wakeup.
}

// Oldest first, but a job whose user is at the limit lets others pass.
void Server::Loop::submit_deferred(Pool& pool) {
    for (auto place = pool.deferred.begin(); place != pool.deferred.end();) {
        auto& operation = *operations.at(*place);
        const auto share = pool.submitted.find(operation.user);
        if (share != pool.submitted.end() && share->second >= pool.share) {
            ++place;
            continue;
        }
        if (!pool.workers.try_submit(operation.id, *operation.deferred)) {
            return;
        }
        ++pool.submitted[operation.user];
        operation.deferred.reset();
        operation.job = Operation::Job::running;
        place = pool.deferred.erase(place);
    }
}

void Server::Loop::submit(Operation& operation, Work work, Operation::Handler handler) {
    operation.handler = handler;
    operation.deferred.emplace(std::move(work));
    operation.job = Operation::Job::deferred;
    operation.pool->deferred.push_back(operation.id.operation);
    submit_deferred(*operation.pool);
}

// A call that never returns cannot be stopped, and it still owns what it works on. So this
// only tells the administrator.
void Server::Loop::report_slow_jobs() {
    const auto report_pool = [&](Pool& pool, const char* what) {
        for (auto count = pool.workers.count_overdue(limits.slow_job); count > 0; --count) {
            report(log, what,
                   "still running after " +
                       std::to_string(
                           std::chrono::ceil<std::chrono::seconds>(limits.slow_job).count()) +
                       " s");
        }
    };
    report_pool(storage_jobs, "storage job");
    report_pool(identity_jobs, "user database job");
    next_job_check = Clock::now() + Clock::duration(limits.slow_job) / 10;
}

Server::Loop::Operation& Server::Loop::create_operation(std::uint64_t connection_id, Pool& pool) {
    const JobId id{connection_id, next_id++};
    auto operation = std::make_unique<Operation>();
    operation->id = id;
    operation->pool = &pool;
    return *operations.emplace(id.operation, std::move(operation)).first->second;
}

Server::Loop::Operation& Server::Loop::begin_operation(Connection& connection, Pool& pool) {
    auto& operation = create_operation(connection.id, pool);
    operation.user = connection.identity.user;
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
    std::erase(operation.pool->deferred, operation.id.operation);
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
// says anything else. While that is unknown, no work starts, and the connection closes without
// a reply, because FORBIDDEN would claim that the user was revoked.

void Server::Loop::log_in(Connection& connection, std::string token) {
    auto job = [&users = identities, token = std::move(token)] {
        return LoggedIn{users.authenticate(token)};
    };
    submit(begin_operation(connection, identity_jobs), std::move(job), &Loop::on_login_done);
}

void Server::Loop::on_login_done(Operation& operation, Completion& done) {
    auto* const connection = owner_of(operation);
    end_operation(operation);
    if (!connection) {
        return;
    }
    auto* const result = done.result.get_if<LoggedIn>();
    if (!result || result->outcome == std::variant<Identity, LoginError>(LoginError::unknown)) {
        connection->broken = true;
    } else if (auto* identity = std::get_if<Identity>(&result->outcome); !identity) {
        forbid(*connection);
    } else {
        connection->identity = std::move(*identity);
        connection->logged_in = true;
        reply(*connection, Success{});
    }
    drive(*connection);
}

void Server::Loop::refuse(Connection& connection, std::string_view code) {
    auto& operation = begin_operation(connection, identity_jobs);
    operation.refusal = code;
    auto job = [&users = identities, identity = connection.identity] {
        return Checked{users.access(identity)};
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
    if (!result || result->access == Access::unknown) {
        connection->broken = true;
    } else if (result->access == Access::revoked) {
        forbid(*connection);
    } else {
        reply(*connection, ErrorReply{std::move(code)});
    }
    drive(*connection);
}

void Server::Loop::list(Connection& connection, List request) {
    auto job = [&users = identities, &files = store, identity = connection.identity,
                request = std::move(request)] {
        Listed result{users.access(identity), std::nullopt};
        if (result.access == Access::allowed) {
            result.page = files.list(identity.user, request);
        }
        return result;
    };
    submit(begin_operation(connection, storage_jobs), std::move(job), &Loop::on_list_done);
}

void Server::Loop::on_list_done(Operation& operation, Completion& done) {
    auto* const connection = owner_of(operation);
    end_operation(operation);
    if (!connection) {
        return;
    }
    auto* const result = done.result.get_if<Listed>();
    if (!result || result->access == Access::unknown) {
        connection->broken = true;
    } else if (result->access == Access::revoked) {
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

// Look for sessions and transfers of revoked users and replaced tokens.
void Server::Loop::sweep() {
    std::set<Identity> sessions;
    for (const auto& [id, connection] : connections) {
        if (connection->logged_in) {
            sessions.insert(connection->identity);
        }
    }
    const auto now = Clock::now();
    next_sweep = now + limits.revocation_sweep;
    if (sessions.empty()) {
        unanswered_since.reset();
        return;
    }
    sweeping = true;
    unanswered_since = unanswered_since.value_or(now);
    auto job = [&authority = identities, sessions = std::move(sessions)] {
        Swept result;
        for (const auto& identity : sessions) {
            const auto access = authority.access(identity);
            if (access == Access::revoked) {
                result.revoked.push_back(identity);
            } else if (access == Access::unknown) {
                // The others would wait for the same broken or locked database.
                result.complete = false;
                break;
            }
        }
        return result;
    };
    submit(create_operation(0, identity_jobs), std::move(job), &Loop::on_sweep_done);
}

void Server::Loop::on_sweep_done(Operation& operation, Completion& done) {
    end_operation(operation);
    sweeping = false;
    next_sweep = Clock::now() + limits.revocation_sweep;
    const auto* const result = done.result.get_if<Swept>();
    if (!result) {
        return;
    }
    if (result->complete) {
        unanswered_since.reset();
    }
    if (const auto ended = end_sessions(&result->revoked); ended.transfers > 0) {
        report(log, "revocation", "stopped transfers: " + std::to_string(ended.transfers));
    }
}

// Whether the session is idle or in a transfer that has not arrived completely. Any other gets
// its answer first: a request has its own check, and an upload that arrived is published.
bool Server::Loop::can_be_ended(const Connection& connection) {
    switch (connection.conversation.phase()) {
    case Phase::idle:
        return connection.logged_in && connection.output.empty();
    case Phase::upload_body:
    case Phase::download_offered:
    case Phase::download_body:
        return true;
    default:
        return false;
    }
}

// Closes the sessions of these identities, or all.
Server::Loop::Ended Server::Loop::end_sessions(const std::vector<Identity>* revoked) {
    std::vector<std::uint64_t> ids;
    for (const auto& [id, connection] : connections) {
        if (can_be_ended(*connection) &&
            (!revoked || std::ranges::find(*revoked, connection->identity) != revoked->end())) {
            ids.push_back(id);
        }
    }
    Ended ended;
    for (const auto id : ids) {
        // The rest of an upload may have arrived unnoticed.
        drive(*find_connection(id));
        if (auto* connection = find_connection(id); connection && can_be_ended(*connection)) {
            ++ended.sessions;
            ended.transfers += connection->conversation.phase() == Phase::idle ? 0u : 1u;
            close(*connection);
        }
    }
    return ended;
}

// A revocation may have gone unseen for too long.
void Server::Loop::end_unanswered_sessions() {
    // The next check starts a new period, for sessions that begin after it.
    unanswered_since.reset();
    const auto ended = end_sessions(nullptr);
    for (const auto& [id, connection] : connections) {
        if (connection->logged_in) {
            connection->last_reply = true; // It still gets the answer that is on its way.
        }
    }
    if (ended.sessions > 0) {
        report(log, "revocation",
               "users could not be checked, closed sessions: " + std::to_string(ended.sessions) +
                   ", stopped transfers: " + std::to_string(ended.transfers));
    }
}

// Admission of transfers.

std::size_t Server::Loop::transfers_of(const std::string& user) const {
    return static_cast<std::size_t>(std::ranges::count_if(operations, [&](const auto& entry) {
        return entry.second->transfer && entry.second->user == user;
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
    auto& operation = begin_operation(connection, storage_jobs);
    operation.transfer = std::make_unique<Transfer>();
    ++counters.transfers;
    auto job = [&users = identities, &files = store, identity = connection.identity,
                request = std::move(request)] {
        Admitted<T> result{users.access(identity), std::nullopt};
        if (result.access == Access::allowed) {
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
    if (!result || result->access == Access::unknown) {
        connection->broken = true;
    } else if (result->access == Access::revoked) {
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
    connection.transferred = 0;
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
        std::erase(operation.pool->deferred, operation.id.operation);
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
