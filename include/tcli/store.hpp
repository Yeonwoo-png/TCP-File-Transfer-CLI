#pragma once

#include <tcli/log.hpp>
#include <tcli/protocol.hpp>
#include <tcli/sha256.hpp>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

namespace tcli {

// uncertain: the commit may or may not have happened. The name stays reserved until the next
// begin_upload for any name, or a reopened store, settles the outcome.
enum class StoreError {
    already_exists,
    name_busy,
    not_found,
    no_space,
    digest_mismatch,
    failed,
    uncertain
};

// In publication order.
enum class PublishStep { file_synced, renamed, directory_synced, committed };

struct StoreHooks {
    // Runs on the publishing thread after each step, with no store lock held.
    std::function<void(PublishStep)> after_step;
    Log log = {}; // Told why an operation failed. Refusals such as not_found are no failures.
};

// One reserved name and its private staging file. One owner at a time, which may be
// a different thread for each call. Destroying it unpublished removes the staging
// file and then frees the name.
class StagedUpload {
public:
    StagedUpload(StagedUpload&&) noexcept;
    StagedUpload& operator=(StagedUpload&&) noexcept;
    ~StagedUpload();

    [[nodiscard]] const std::string& revision_id() const;

    // Append the next bytes. After an error the upload can no longer be published.
    [[nodiscard]] std::optional<StoreError> write(std::span<const std::byte> bytes);

    // Terminal. No value means the file is durably committed. A digest mismatch takes
    // precedence over an earlier write error.
    [[nodiscard]] std::optional<StoreError> publish(const Digest& declared);

private:
    friend class Store;
    struct State;
    explicit StagedUpload(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

// One pinned immutable object, read from start to end.
class StoredObject {
public:
    StoredObject(StoredObject&&) noexcept;
    StoredObject& operator=(StoredObject&&) noexcept;
    ~StoredObject();

    [[nodiscard]] const FileInfo& info() const;
    // The digest verified at upload, never recomputed from the stored bytes.
    [[nodiscard]] const Digest& digest() const;

    // The number of bytes read, 0 at the end, or nullopt on an error or a short file.
    [[nodiscard]] std::optional<std::size_t> read(std::span<std::byte> buffer);

private:
    friend class Store;
    struct State;
    explicit StoredObject(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

// Thread-safe. Uploads keep the store locked and usable even if they outlive it.
class Store {
public:
    // Creates the root if needed, locks it and recovers interrupted publications.
    // Throws std::runtime_error, having deleted nothing if the database is at fault.
    // One namespace holds at most space_per_user bytes in published files and unfinished
    // uploads, where each file counts file_overhead more than its size.
    explicit Store(std::filesystem::path root, StoreHooks hooks = {},
                   std::optional<std::uint64_t> space_per_user = std::nullopt);
    static constexpr std::uint64_t file_overhead = 4096;
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    [[nodiscard]] std::variant<StagedUpload, StoreError> begin_upload(std::string_view name_space,
                                                                      const Upload& request);
    // A committed file whose object is missing is failed, not not_found.
    [[nodiscard]] std::variant<StoredObject, StoreError> open(std::string_view name_space,
                                                              std::string_view filename);
    // One page in filename byte order that encodes within both LIST limits.
    [[nodiscard]] std::variant<ListResult, RequestError, StoreError>
    list(std::string_view name_space, const List& request);

private:
    friend class StagedUpload;
    struct Core;
    std::shared_ptr<Core> core_;
};

} // namespace tcli
