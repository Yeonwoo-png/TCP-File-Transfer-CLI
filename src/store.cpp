#include <tcli/store.hpp>

#include "hex.hpp"

#include <tcli/file_descriptor.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sqlite3.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace tcli {
namespace {

constexpr std::size_t id_bytes = 16;
constexpr std::size_t page_limit = 100;
// Disk space that uploads may not take, so that a publication can still be recorded and a
// user on the same disk can still be revoked.
constexpr std::uint64_t database_reserve = 16 * 1024 * 1024;
constexpr std::string_view staging_suffix = ".staging";
constexpr std::string_view schema_version = "1";

[[noreturn]] void throw_errno(const char* action) {
    throw std::system_error(errno, std::generic_category(), action);
}

// The codec owns the filename rules.
bool valid_filename(const std::string& name) {
    return std::holds_alternative<std::string>(encode(Download{name}));
}

std::string random_id() {
    std::array<std::byte, id_bytes> bytes;
    if (::getentropy(bytes.data(), bytes.size()) != 0) {
        throw_errno("generate an ID");
    }
    return to_hex(bytes);
}

bool is_storage_id(std::string_view name) {
    return name.size() == id_bytes * 2 && name.find_first_not_of(hex_digits) == name.npos;
}

std::string staging_name(const std::string& storage_id) {
    return storage_id + std::string(staging_suffix);
}

bool is_staging_name(std::string_view name) {
    return name.ends_with(staging_suffix) &&
           is_storage_id(name.substr(0, name.size() - staging_suffix.size()));
}

FileDescriptor open_directory(const std::filesystem::path& path) {
    FileDescriptor directory(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!directory) {
        throw_errno("open a store directory");
    }
    return directory;
}

void sync_or_throw(const FileDescriptor& file) {
    if (::fsync(file.get()) != 0) {
        throw_errno("synchronize a store directory");
    }
}

std::vector<std::string> object_names(const FileDescriptor& directory) {
    // fdopendir takes over its descriptor and moves its offset, so give it a new one.
    const int fd = ::openat(directory.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    const std::unique_ptr<DIR, int (*)(DIR*)> stream(fd < 0 ? nullptr : ::fdopendir(fd),
                                                     ::closedir);
    if (!stream) {
        if (fd >= 0) {
            ::close(fd);
        }
        throw_errno("list a store directory");
    }
    std::vector<std::string> names;
    for (;;) {
        errno = 0;
        const auto* entry = ::readdir(stream.get());
        if (entry == nullptr) {
            break;
        }
        names.emplace_back(entry->d_name);
    }
    if (errno != 0) {
        throw_errno("list a store directory");
    }
    return names;
}

// Holds the objects that recovery set aside. Empty with errno set if it cannot be opened.
FileDescriptor open_lost(const FileDescriptor& root) {
    return FileDescriptor(
        ::openat(root.get(), "lost", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
}

// Creates the root as a private directory, durably along with any missing parents.
void create_root(const std::filesystem::path& root) {
    std::vector<std::filesystem::path> missing;
    for (auto path = std::filesystem::absolute(root); !std::filesystem::exists(path);
         path = path.parent_path()) {
        missing.push_back(path);
    }
    if (missing.empty()) {
        return;
    }
    std::filesystem::create_directories(root);
    std::filesystem::permissions(root, std::filesystem::perms::owner_all);
    for (const auto& path : missing) {
        sync_or_throw(open_directory(path.parent_path()));
    }
}

class DatabaseError : public std::runtime_error {
public:
    explicit DatabaseError(const char* reason)
        : std::runtime_error(std::string("store database: ") + reason) {}
};

// One connection. Hold its mutex for a whole statement or transaction.
class Database {
public:
    explicit Database(const std::filesystem::path& path) {
        // Never create the file here: SQLite would discard the WAL of a missing database.
        const int result = sqlite3_open_v2(path.c_str(), &handle_,
                                           SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, nullptr);
        try {
            require(result);
            require(sqlite3_busy_timeout(handle_, 5'000));
            // An unsupported mode is reported by the value returned, not by an error.
            if (text_of("PRAGMA journal_mode=WAL") != "wal") {
                throw DatabaseError("WAL is not available");
            }
            execute("PRAGMA synchronous=FULL");
        } catch (...) {
            sqlite3_close(handle_);
            throw;
        }
    }
    ~Database() { sqlite3_close(handle_); }
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    sqlite3* handle() const { return handle_; }
    std::mutex& mutex() { return mutex_; }

    void require(int result) const {
        if (result != SQLITE_OK) {
            throw DatabaseError(handle_ ? sqlite3_errmsg(handle_) : sqlite3_errstr(result));
        }
    }
    void execute(const char* sql) {
        require(sqlite3_exec(handle_, sql, nullptr, nullptr, nullptr));
    }
    void roll_back() { sqlite3_exec(handle_, "ROLLBACK", nullptr, nullptr, nullptr); }
    std::string text_of(const char* sql);

    // Settle every earlier commit, including one whose synchronization failed. That one may
    // have left complete frames in the WAL, invisible now but replayed after a crash. A new
    // durable commit overwrites them, and the checkpoint makes what is visible durable.
    void settle() {
        execute("UPDATE settlements SET count = count + 1");
        require(
            sqlite3_wal_checkpoint_v2(handle_, nullptr, SQLITE_CHECKPOINT_FULL, nullptr, nullptr));
    }

private:
    sqlite3* handle_ = nullptr;
    std::mutex mutex_;
};

class Statement {
public:
    Statement(Database& database, const char* sql) : database_(database) {
        database_.require(sqlite3_prepare_v2(database_.handle(), sql, -1, &handle_, nullptr));
    }
    ~Statement() { sqlite3_finalize(handle_); }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;

    // Bound values must outlive the statement.
    Statement& blob(int index, std::string_view bytes) {
        // SQLite would store a null pointer as NULL instead of an empty value.
        const char* data = bytes.empty() ? "" : bytes.data();
        database_.require(sqlite3_bind_blob64(handle_, index, data, bytes.size(), SQLITE_STATIC));
        return *this;
    }
    Statement& text(int index, std::string_view value) {
        database_.require(sqlite3_bind_text64(handle_, index, value.data(), value.size(),
                                              SQLITE_STATIC, SQLITE_UTF8));
        return *this;
    }
    Statement& integer(int index, std::int64_t value) {
        database_.require(sqlite3_bind_int64(handle_, index, value));
        return *this;
    }

    // True for a row, false at the end.
    bool step() {
        const int result = sqlite3_step(handle_);
        if (result != SQLITE_ROW && result != SQLITE_DONE) {
            throw DatabaseError(sqlite3_errmsg(database_.handle()));
        }
        return result == SQLITE_ROW;
    }

    std::string bytes_at(int column) {
        const void* data = sqlite3_column_blob(handle_, column);
        const auto size = static_cast<std::size_t>(sqlite3_column_bytes(handle_, column));
        return size == 0 ? std::string() : std::string(static_cast<const char*>(data), size);
    }
    std::int64_t integer_at(int column) { return sqlite3_column_int64(handle_, column); }

private:
    Database& database_;
    sqlite3_stmt* handle_ = nullptr;
};

std::string Database::text_of(const char* sql) {
    Statement statement(*this, sql);
    return statement.step() ? statement.bytes_at(0) : std::string();
}

// No value if the file does not exist.
std::optional<off_t> file_size(const FileDescriptor& directory, const char* name) {
    struct stat file{};
    if (::fstatat(directory.get(), name, &file, AT_SYMLINK_NOFOLLOW) == 0) {
        return file.st_size;
    }
    if (errno != ENOENT) {
        throw_errno("inspect the store");
    }
    return std::nullopt;
}

// SQLite treats an empty file as a new database, so it counts as a missing one.
bool has_database(const FileDescriptor& root_directory) {
    return file_size(root_directory, "store.db").value_or(0) > 0;
}

// Builds the database under another name, so that store.db is never incomplete. Whatever
// has the other name was abandoned by an interrupted attempt and never held a record.
void create_database(const std::filesystem::path& root, const FileDescriptor& root_directory) {
    for (const char* name : {"new.db", "new.db-wal", "new.db-shm", "new.db-journal"}) {
        if (::unlinkat(root_directory.get(), name, 0) != 0 && errno != ENOENT) {
            throw_errno("remove an unfinished store database");
        }
    }
    // Create it here, because SQLite would let others read it.
    if (!FileDescriptor(::openat(root_directory.get(), "new.db",
                                 O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600))) {
        throw_errno("create the store database");
    }
    {
        Database database(root / "new.db");
        database.execute("BEGIN IMMEDIATE;"
                         "CREATE TABLE objects("
                         "namespace BLOB NOT NULL, filename BLOB NOT NULL,"
                         "revision_id TEXT NOT NULL UNIQUE, storage_id TEXT NOT NULL UNIQUE,"
                         "file_size INTEGER NOT NULL, digest BLOB NOT NULL,"
                         "PRIMARY KEY(namespace, filename)) STRICT, WITHOUT ROWID;"
                         "CREATE TABLE settlements(count INTEGER NOT NULL) STRICT;"
                         "INSERT INTO settlements VALUES(0);"
                         "PRAGMA user_version=1;"
                         "COMMIT");
        database.settle(); // Leaves everything in the file itself, not in its WAL.
    }
    if (::renameat(root_directory.get(), "new.db", root_directory.get(), "store.db") != 0) {
        throw_errno("publish the store database");
    }
    sync_or_throw(root_directory);
}

struct Record {
    FileInfo info;
    std::string storage_id;
    Digest digest;
};

} // namespace

struct Store::Core {
    using Key = std::pair<std::string, std::string>; // Namespace, filename.
    // A function below that takes one needs its caller to hold the mutex of the database named by
    // the parameter. The compiler checks that there is a lock, but not of which mutex.
    using Held = std::scoped_lock<std::mutex>;
    struct Reservation {
        std::string revision_id;
        std::string storage_id;
        std::uint64_t unwritten = 0;         // Disk space promised to this upload.
        std::optional<std::uint64_t> size{}; // The whole declared file, once it was promised.
        bool uncertain = false; // No upload owns it any more, only settle_uncertain frees it.
    };

    Core(const std::filesystem::path& root, StoreHooks store_hooks,
         std::optional<std::uint64_t> user_limit);

    void recover(const FileDescriptor& root);
    void set_aside(const FileDescriptor& root, const std::vector<std::string>& names,
                   const std::set<std::string>& referenced) const;
    std::size_t move_objects(const std::vector<std::string>& names, const FileDescriptor& from,
                             const FileDescriptor& to) const;
    std::optional<Record> find(std::string_view name_space, std::string_view filename);
    std::optional<StoreError> reserve(const Key& key, const std::string& revision_id,
                                      const std::string& storage_id);
    std::optional<StoreError> promise_space(const Key& key, std::uint64_t size);
    std::uint64_t space_unfinished(const std::string& name_space);
    std::uint64_t space_published(const Held& reader_lock, std::string_view name_space);
    void wrote(const Key& key, std::uint64_t count);
    void release(const Key& key);
    void keep_uncertain(const Key& key);
    bool is_recorded(const Held& writer_lock, std::string_view revision_id);
    void settle_uncertain();
    std::optional<StoreError> commit(const Key& key, const Record& record);
    // Reports errno. Call it before anything else can change that.
    StoreError failed(std::string_view action, StoreError error = StoreError::failed) const {
        report(hooks.log, action, std::generic_category().message(errno));
        return error;
    }
    StoreError failed(std::string_view action, const std::exception& cause) const {
        report(hooks.log, action, cause.what());
        return StoreError::failed;
    }
    // What stays behind only wastes space. Opening the store again deals with it.
    void remove_object(const std::string& name) const {
        if (::unlinkat(objects.get(), name.c_str(), 0) != 0) {
            failed("remove an abandoned object");
        }
    }
    void after(PublishStep step) const {
        if (hooks.after_step) {
            hooks.after_step(step);
        }
    }

    StoreHooks hooks;
    const std::optional<std::uint64_t> space_per_user;
    FileDescriptor lock; // Declared before the databases so that it outlives them.
    FileDescriptor objects;
    // Separate connections let lookups proceed while a commit waits for the disk.
    std::optional<Database> writer;
    std::optional<Database> reader;
    // Taken after a database mutex when both are needed.
    std::mutex reservations_mutex;
    std::map<Key, Reservation> reservations;
};

Store::Core::Core(const std::filesystem::path& root, StoreHooks store_hooks,
                  std::optional<std::uint64_t> user_limit)
    : hooks(std::move(store_hooks)), space_per_user(user_limit) {
    create_root(root);
    const auto root_directory = open_directory(root);
    lock = FileDescriptor(::openat(root_directory.get(), "store.lock",
                                   O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (!lock) {
        throw_errno("open the store lock");
    }
    if (::flock(lock.get(), LOCK_EX | LOCK_NB) != 0) {
        throw_errno("lock the store, which another process may be using");
    }
    const bool new_store = !has_database(root_directory);
    if (new_store && (file_size(root_directory, "store.db-wal") ||
                      file_size(root_directory, "store.db-journal"))) {
        throw DatabaseError("missing, but its journal exists");
    }
    if (::mkdirat(root_directory.get(), "objects", 0700) != 0 && errno != EEXIST) {
        throw_errno("create the object directory");
    }
    objects = open_directory(root / "objects");
    if (new_store) {
        // The database is durable before the first object, so it was lost. A new one would
        // not know the objects.
        auto names = object_names(objects);
        if (const auto lost = open_lost(root_directory)) {
            std::ranges::move(object_names(lost), std::back_inserter(names));
        } else if (errno != ENOENT) {
            throw_errno("open the directory of lost files");
        }
        if (std::ranges::any_of(names, [](const std::string& name) {
                return is_storage_id(name) || is_staging_name(name);
            })) {
            throw DatabaseError("missing, but objects exist");
        }
        create_database(root, root_directory);
    }

    // SQLite gives its journals the permissions of the database.
    for (const char* name : {"store.db", "store.db-wal", "store.db-shm"}) {
        if (::fchmodat(root_directory.get(), name, 0600, 0) != 0 && errno != ENOENT) {
            throw_errno("make the store database private");
        }
    }
    writer.emplace(root / "store.db");
    if (writer->text_of("PRAGMA user_version") != schema_version) {
        throw DatabaseError("unknown schema version");
    }
    recover(root_directory);
    reader.emplace(root / "store.db");
}

// Runs before any upload exists. A database fault throws before anything else is touched.
void Store::Core::recover(const FileDescriptor& root) {
    if (writer->text_of("PRAGMA quick_check(1)") != "ok") {
        throw DatabaseError("damaged");
    }
    std::set<std::string> referenced;
    {
        Statement query(*writer, "SELECT storage_id FROM objects NOT INDEXED");
        while (query.step()) {
            referenced.insert(query.bytes_at(0));
        }
    }

    const auto names = object_names(objects);
    // No record can refer to a staging file, and one may fill the disk that settling needs.
    for (const auto& name : names) {
        if (is_staging_name(name) && ::unlinkat(objects.get(), name.c_str(), 0) != 0) {
            throw_errno("remove an abandoned object");
        }
    }
    writer->settle();
    // A referenced object that is missing keeps its record, and open reports the fault.
    set_aside(root, names, referenced);
}

// An object without a record belongs to an unconfirmed upload, or the database lost a commit.
// Nothing tells them apart, so none is deleted. An object returns when its record does. One
// that cannot be moved stays where it is, which harms nobody.
void Store::Core::set_aside(const FileDescriptor& root, const std::vector<std::string>& names,
                            const std::set<std::string>& referenced) const {
    std::vector<std::string> unrecorded;
    std::ranges::copy_if(names, std::back_inserter(unrecorded), [&](const std::string& name) {
        return is_storage_id(name) && !referenced.contains(name);
    });
    if (!unrecorded.empty()) {
        // Synchronize an existing directory too. A crash may have come before that.
        if ((::mkdirat(root.get(), "lost", 0700) != 0 && errno != EEXIST) ||
            ::fsync(root.get()) != 0) {
            failed("create the directory of lost files");
            return;
        }
    }
    const auto lost = open_lost(root);
    if (!lost) {
        if (errno != ENOENT) {
            failed("open the directory of lost files");
        }
        return;
    }
    std::vector<std::string> returning;
    try {
        const std::set<std::string> present(names.begin(), names.end());
        std::ranges::copy_if(
            object_names(lost), std::back_inserter(returning), [&](const std::string& name) {
                return is_storage_id(name) && referenced.contains(name) && !present.contains(name);
            });
    } catch (const std::system_error& cause) {
        failed("look for returning files in lost", cause);
    }

    if (const auto count = move_objects(returning, lost, objects); count > 0) {
        report(hooks.log, "recover", std::to_string(count) + " files returned from lost");
    }
    if (const auto count = move_objects(unrecorded, objects, lost); count > 0) {
        report(hooks.log, "recover",
               std::to_string(count) + " files without a record moved to lost");
    }
}

// Returns how many it moved. Never replaces a file.
std::size_t Store::Core::move_objects(const std::vector<std::string>& names,
                                      const FileDescriptor& from, const FileDescriptor& to) const {
    std::size_t moved = 0;
    int error = 0;
    for (const auto& name : names) {
        if (::renameat2(from.get(), name.c_str(), to.get(), name.c_str(), RENAME_NOREPLACE) == 0) {
            ++moved;
        } else {
            error = errno;
        }
    }
    if (error != 0) {
        errno = error;
        failed("move " + std::to_string(names.size() - moved) + " files to or from lost");
    }
    // After a crash each file is in one of the two places, and the next recovery repeats this.
    if (moved > 0 && (::fsync(to.get()) != 0 || ::fsync(from.get()) != 0)) {
        failed("synchronize the directory of lost files");
    }
    return moved;
}

std::optional<Record> Store::Core::find(std::string_view name_space, std::string_view filename) {
    const std::scoped_lock guard(reader->mutex());
    Statement query(*reader, "SELECT revision_id, storage_id, file_size, digest FROM objects "
                             "WHERE namespace = ?1 AND filename = ?2");
    query.blob(1, name_space).blob(2, filename);
    if (!query.step()) {
        return std::nullopt;
    }
    Record record;
    const auto size = query.integer_at(2);
    const auto digest = query.bytes_at(3);
    record.info = {std::string(filename), static_cast<std::uint64_t>(size), query.bytes_at(0)};
    record.storage_id = query.bytes_at(1);
    if (size < 0 || digest.size() != record.digest.size() || !is_storage_id(record.storage_id)) {
        throw DatabaseError("invalid object record");
    }
    std::ranges::copy(std::as_bytes(std::span(digest)), record.digest.begin());
    return record;
}

std::optional<StoreError> Store::Core::reserve(const Key& key, const std::string& revision_id,
                                               const std::string& storage_id) {
    {
        const std::scoped_lock guard(reservations_mutex);
        if (reservations.try_emplace(key, Reservation{revision_id, storage_id}).second) {
            return std::nullopt;
        }
    }
    // A publisher may have committed without having released the name yet.
    return find(key.first, key.second) ? StoreError::already_exists : StoreError::name_busy;
}

std::optional<StoreError> Store::Core::promise_space(const Key& key, std::uint64_t size) {
    // With a limit for each user, one admission at a time, so that none counts another that is
    // about to be refused.
    std::optional<Held> admission;
    if (space_per_user) {
        admission.emplace(reader->mutex());
        // First the unfinished uploads. One that is published in between then counts twice,
        // which is safe, instead of not at all.
        const auto unfinished = space_unfinished(key.first);
        const auto used = unfinished + space_published(*admission, key.first) + file_overhead;
        if (used > *space_per_user || size > *space_per_user - used) {
            return StoreError::no_space;
        }
    }
    const std::scoped_lock guard(reservations_mutex);
    // Sum the promises before asking the filesystem. A write that lands in between is then
    // counted twice, which is safe, instead of not at all.
    std::uint64_t own = 0;
    std::uint64_t others = 0;
    for (const auto& [other, reservation] : reservations) {
        (other.first == key.first ? own : others) += reservation.unwritten;
    }
    struct statvfs disk{};
    if (::fstatvfs(objects.get(), &disk) != 0) {
        return failed("measure free disk space");
    }
    const std::uint64_t available = std::uint64_t{disk.f_bavail} * disk.f_frsize;
    const std::uint64_t taken = database_reserve + others;
    if (taken + own > available || size > available - taken - own) {
        return StoreError::no_space;
    }
    // Half for one user, so that empty promises cannot keep the disk from everyone else.
    if (size > 0 && own + size > (available - taken) / 2) {
        return StoreError::no_space;
    }
    auto& reservation = reservations.at(key);
    reservation.unwritten = size;
    reservation.size = size;
    return std::nullopt;
}

std::uint64_t Store::Core::space_unfinished(const std::string& name_space) {
    const std::scoped_lock guard(reservations_mutex);
    std::uint64_t space = 0;
    for (const auto& [other, reservation] : reservations) {
        if (other.first == name_space && reservation.size) {
            space += *reservation.size + file_overhead;
        }
    }
    return space;
}

std::uint64_t Store::Core::space_published(const Held& /*reader_lock*/,
                                           std::string_view name_space) {
    Statement query(*reader, "SELECT count(*), coalesce(sum(file_size), 0) FROM objects "
                             "WHERE namespace = ?1");
    query.blob(1, name_space).step();
    return static_cast<std::uint64_t>(query.integer_at(0)) * file_overhead +
           static_cast<std::uint64_t>(query.integer_at(1));
}

void Store::Core::wrote(const Key& key, std::uint64_t count) {
    const std::scoped_lock guard(reservations_mutex);
    reservations.at(key).unwritten -= count;
}

void Store::Core::release(const Key& key) {
    const std::scoped_lock guard(reservations_mutex);
    reservations.erase(key);
}

void Store::Core::keep_uncertain(const Key& key) {
    const std::scoped_lock guard(reservations_mutex);
    reservations.at(key).uncertain = true;
}

// The caller has settled the database if a commit failed.
bool Store::Core::is_recorded(const Held& /*writer_lock*/, std::string_view revision_id) {
    Statement query(*writer, "SELECT 1 FROM objects WHERE revision_id = ?1");
    return query.text(1, revision_id).step();
}

// Finds out what became of every uncertain upload and frees its name. Whatever the database
// still cannot tell stays uncertain.
void Store::Core::settle_uncertain() {
    const auto uncertain = [this] {
        std::vector<std::pair<Key, Reservation>> found;
        const std::scoped_lock guard(reservations_mutex);
        std::ranges::copy_if(reservations, std::back_inserter(found),
                             [](const auto& entry) { return entry.second.uncertain; });
        return found;
    };
    if (uncertain().empty()) {
        return; // Without waiting for a publication.
    }
    // Only the holder of this mutex frees uncertain names, so look again.
    const std::scoped_lock guard(writer->mutex());
    const auto uploads = uncertain();
    if (uploads.empty()) {
        return;
    }
    try {
        writer->settle(); // Decides every earlier commit at once.
        for (const auto& [key, reservation] : uploads) {
            if (!is_recorded(guard, reservation.revision_id)) {
                remove_object(reservation.storage_id);
            }
            release(key);
        }
    } catch (const std::exception& cause) {
        failed("settle uncertain publications", cause);
    }
}

std::optional<StoreError> Store::Core::commit(const Key& key, const Record& record) {
    const std::scoped_lock guard(writer->mutex());
    try {
        writer->execute("BEGIN IMMEDIATE");
        const std::string_view digest(reinterpret_cast<const char*>(record.digest.data()),
                                      record.digest.size());
        Statement insert(*writer,
                         "INSERT INTO objects(namespace, filename, revision_id, storage_id,"
                         " file_size, digest) VALUES(?1, ?2, ?3, ?4, ?5, ?6)");
        insert.blob(1, key.first).blob(2, key.second).text(3, record.info.revision_id);
        insert.text(4, record.storage_id);
        insert.integer(5, static_cast<std::int64_t>(record.info.file_size)).blob(6, digest);
        insert.step();
    } catch (const std::exception& cause) {
        const auto error = failed("record a publication", cause);
        writer->roll_back();
        return error; // Nothing was submitted for commit.
    }
    if (sqlite3_exec(writer->handle(), "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK) {
        return std::nullopt;
    }
    report(hooks.log, "commit a publication", sqlite3_errmsg(writer->handle()));
    writer->roll_back(); // Some errors leave the transaction open.
    try {
        writer->settle();
        return is_recorded(guard, record.info.revision_id) ? std::nullopt
                                                           : std::optional(StoreError::failed);
    } catch (const std::exception& cause) {
        failed("settle an uncertain publication", cause);
        return StoreError::uncertain;
    }
}

struct StagedUpload::State {
    enum class File { none, staging, object };

    State(std::shared_ptr<Store::Core> store_core, Store::Core::Key name)
        : core(std::move(store_core)), key(std::move(name)), revision_id(random_id()),
          storage_id(random_id()) {}
    ~State() { discard(); }
    State(const State&) = delete;
    State& operator=(const State&) = delete;

    std::optional<StoreError> write(std::span<const std::byte> bytes);
    std::optional<StoreError> publish(const Digest& declared);
    std::optional<StoreError> publish_verified(const Digest& digest);

    // Remove whatever was not committed, then free the name.
    void discard() {
        file.close();
        if (present == File::staging) {
            core->remove_object(staging_name(storage_id));
        } else if (present == File::object) {
            core->remove_object(storage_id);
        }
        present = File::none;
        if (std::exchange(reserved, false)) {
            core->release(key);
        }
    }

    std::shared_ptr<Store::Core> core;
    Store::Core::Key key;
    std::string revision_id;
    std::string storage_id;
    std::uint64_t file_size = 0;
    std::uint64_t written = 0;
    std::optional<StoreError> write_error;
    Sha256 hash;
    FileDescriptor file;
    File present = File::none;
    bool reserved = false;
};

std::optional<StoreError> StagedUpload::State::write(std::span<const std::byte> bytes) {
    if (!reserved || bytes.size() > file_size - written) {
        write_error = write_error.value_or(StoreError::failed);
        return write_error;
    }
    // Hash even after a failed write, so that publish can still report a digest mismatch.
    hash.update(bytes);
    written += bytes.size();
    while (!write_error && !bytes.empty()) {
        const auto count = ::write(file.get(), bytes.data(), bytes.size());
        if (count >= 0) {
            core->wrote(key, static_cast<std::uint64_t>(count));
            bytes = bytes.subspan(static_cast<std::size_t>(count));
        } else if (errno == ENOSPC || errno == EDQUOT) {
            write_error = core->failed("write an upload", StoreError::no_space);
        } else if (errno != EINTR) {
            write_error = core->failed("write an upload");
        }
    }
    return write_error;
}

std::optional<StoreError> StagedUpload::State::publish(const Digest& declared) {
    if (!reserved) {
        return StoreError::failed;
    }
    std::optional<StoreError> error;
    if (hash.finish() != declared) {
        error = StoreError::digest_mismatch;
    } else if (write_error) {
        error = write_error;
    } else if (written != file_size) {
        error = StoreError::failed;
    } else {
        error = publish_verified(declared);
    }
    discard();
    return error;
}

std::optional<StoreError> StagedUpload::State::publish_verified(const Digest& digest) {
    if (::fsync(file.get()) != 0 || !file.close()) {
        return core->failed("synchronize an upload");
    }
    core->after(PublishStep::file_synced);

    const int directory = core->objects.get();
    if (::renameat2(directory, staging_name(storage_id).c_str(), directory, storage_id.c_str(),
                    RENAME_NOREPLACE) != 0) {
        return core->failed("rename an upload");
    }
    present = File::object;
    core->after(PublishStep::renamed);

    if (::fsync(directory) != 0) {
        return core->failed("synchronize the object directory");
    }
    core->after(PublishStep::directory_synced);

    if (const auto error =
            core->commit(key, {{key.second, file_size, revision_id}, storage_id, digest})) {
        if (error == StoreError::uncertain) {
            // Keep the object and the name. A committed record may need them.
            core->keep_uncertain(key);
            present = File::none;
            reserved = false;
        }
        return error;
    }
    present = File::none; // Committed, so no longer this upload's to remove.
    discard();
    core->after(PublishStep::committed);
    return std::nullopt;
}

StagedUpload::StagedUpload(std::unique_ptr<State> state) : state_(std::move(state)) {}
StagedUpload::StagedUpload(StagedUpload&&) noexcept = default;
StagedUpload& StagedUpload::operator=(StagedUpload&&) noexcept = default;
StagedUpload::~StagedUpload() = default;

const std::string& StagedUpload::revision_id() const {
    return state_->revision_id;
}

std::optional<StoreError> StagedUpload::write(std::span<const std::byte> bytes) {
    return state_->write(bytes);
}

std::optional<StoreError> StagedUpload::publish(const Digest& declared) {
    return state_->publish(declared);
}

struct StoredObject::State {
    Log log;
    Record record;
    FileDescriptor file;
    std::uint64_t remaining = 0;
};

StoredObject::StoredObject(std::unique_ptr<State> state) : state_(std::move(state)) {}
StoredObject::StoredObject(StoredObject&&) noexcept = default;
StoredObject& StoredObject::operator=(StoredObject&&) noexcept = default;
StoredObject::~StoredObject() = default;

const FileInfo& StoredObject::info() const {
    return state_->record.info;
}
const Digest& StoredObject::digest() const {
    return state_->record.digest;
}

std::optional<std::size_t> StoredObject::read(std::span<std::byte> buffer) {
    const auto wanted = std::min<std::uint64_t>(buffer.size(), state_->remaining);
    if (wanted == 0) {
        return 0;
    }
    ssize_t count = 0;
    do {
        count = ::read(state_->file.get(), buffer.data(), wanted);
    } while (count < 0 && errno == EINTR);
    if (count <= 0) {
        const auto reason =
            count < 0 ? std::generic_category().message(errno) : "shorter than recorded";
        report(state_->log, "read object " + state_->record.storage_id, reason);
        return std::nullopt;
    }
    state_->remaining -= static_cast<std::uint64_t>(count);
    return static_cast<std::size_t>(count);
}

Store::Store(std::filesystem::path root, StoreHooks hooks,
             std::optional<std::uint64_t> space_per_user)
    : core_(std::make_shared<Core>(root, std::move(hooks), space_per_user)) {}
Store::~Store() = default;

std::variant<StagedUpload, StoreError> Store::begin_upload(std::string_view name_space,
                                                           const Upload& request) {
    // The codec rejects such a name first. If one were stored, LIST could never encode it.
    if (!valid_filename(request.filename)) {
        return StoreError::failed;
    }
    try {
        auto upload = std::make_unique<StagedUpload::State>(
            core_, Core::Key{std::string(name_space), request.filename});
        core_->settle_uncertain();
        if (const auto error =
                core_->reserve(upload->key, upload->revision_id, upload->storage_id)) {
            return *error;
        }
        upload->reserved = true;
        upload->file_size = request.file_size;
        // Names are released only after a commit settles, so nobody can commit this one now.
        if (core_->find(name_space, request.filename)) {
            return StoreError::already_exists;
        }
        if (const auto error = core_->promise_space(upload->key, request.file_size)) {
            return *error;
        }
        upload->file =
            FileDescriptor(::openat(core_->objects.get(), staging_name(upload->storage_id).c_str(),
                                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
        if (!upload->file) {
            const bool full = errno == ENOSPC || errno == EDQUOT;
            return core_->failed("create a staging file",
                                 full ? StoreError::no_space : StoreError::failed);
        }
        upload->present = StagedUpload::State::File::staging;
        return StagedUpload(std::move(upload));
    } catch (const DatabaseError& cause) {
        return core_->failed("begin an upload", cause);
    }
}

std::variant<StoredObject, StoreError> Store::open(std::string_view name_space,
                                                   std::string_view filename) {
    try {
        auto record = core_->find(name_space, filename);
        if (!record) {
            return StoreError::not_found;
        }
        FileDescriptor file(::openat(core_->objects.get(), record->storage_id.c_str(),
                                     O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (!file) {
            return core_->failed("open object " + record->storage_id);
        }
        const auto size = record->info.file_size;
        return StoredObject(std::make_unique<StoredObject::State>(
            StoredObject::State{core_->hooks.log, std::move(*record), std::move(file), size}));
    } catch (const DatabaseError& cause) {
        return core_->failed("look up a file", cause);
    }
}

std::variant<ListResult, RequestError, StoreError> Store::list(std::string_view name_space,
                                                               const List& request) {
    std::string previous; // Filenames are never empty, so this precedes them all.
    if (request.cursor) {
        auto name = from_hex(*request.cursor);
        if (!name || !valid_filename(*name)) {
            return RequestError::invalid_cursor;
        }
        previous = std::move(*name);
    }

    ListResult result;
    try {
        const std::scoped_lock guard(core_->reader->mutex());
        // One entry beyond the page shows whether another page follows.
        Statement query(*core_->reader, "SELECT filename, file_size, revision_id FROM objects "
                                        "WHERE namespace = ?1 AND filename > ?2 "
                                        "ORDER BY filename LIMIT ?3");
        query.blob(1, name_space).blob(2, previous).integer(3, page_limit + 1);
        while (query.step()) {
            result.entries.push_back({query.bytes_at(0),
                                      static_cast<std::uint64_t>(query.integer_at(1)),
                                      query.bytes_at(2)});
        }
    } catch (const DatabaseError& cause) {
        return core_->failed("list files", cause);
    }

    const auto drop_last = [&] {
        result.entries.pop_back();
        result.next_cursor = to_hex(std::as_bytes(std::span(result.entries.back().filename)));
    };
    if (result.entries.size() > page_limit) {
        drop_last();
    }
    // Let the codec measure the page, cursor included, instead of predicting its JSON.
    for (;;) {
        const auto frame = encode(result);
        if (std::holds_alternative<std::string>(frame)) {
            return result;
        }
        if (!std::holds_alternative<FrameError>(frame) || result.entries.size() < 2) {
            // A damaged record, not a page that is too long.
            report(core_->hooks.log, "list files", "invalid object record");
            return StoreError::failed;
        }
        drop_last();
    }
}

} // namespace tcli
