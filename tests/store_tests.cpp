#include "check.hpp"

#include <tcli/store.hpp>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

// Faults in the store's own system calls. The definitions below replace the C library's.
std::atomic<mode_t> unsyncable_type = 0; // S_IFREG or S_IFDIR.
std::atomic<bool> fake_disk = false;
std::atomic<std::uint64_t> fake_available = 0;

void count_sync();

} // namespace

extern "C" int fsync(int fd) {
    count_sync();
    struct stat file{};
    if (unsyncable_type != 0 && ::fstat(fd, &file) == 0 &&
        (file.st_mode & S_IFMT) == unsyncable_type) {
        errno = EIO;
        return -1;
    }
    return static_cast<int>(::syscall(SYS_fsync, fd));
}

extern "C" int fstatvfs(int fd, struct statvfs* disk) noexcept {
    static const auto real =
        reinterpret_cast<int (*)(int, struct statvfs*)>(::dlsym(RTLD_NEXT, "fstatvfs"));
    const int result = real(fd, disk);
    if (fake_disk) {
        disk->f_bavail = fake_available;
        disk->f_frsize = 1;
    }
    return result;
}

namespace {

using namespace tcli;
using namespace std::literals;
namespace fs = std::filesystem;

// Kills the process just before its nth synchronization. Zero never does.
std::atomic<int> kill_at_sync = 0;

void count_sync() {
    if (kill_at_sync > 0 && --kill_at_sync == 0) {
        ::raise(SIGKILL);
    }
}

// Faults beneath SQLite, injected through its VFS.
enum class WalFault { none, one_failed_sync, one_failed_sync_then_rebuild, dead_after_sync };
std::atomic<WalFault> wal_fault = WalFault::none;
std::atomic<bool> wal_dead = false;
std::atomic<bool> database_sync_fails = false;
// Every write to a database file fails from the nth on. Zero never does.
std::atomic<int> database_writes_left = 0;
// Makes SQLite rebuild its WAL index at the next transaction, as it does after another
// process damages it. Complete frames of a failed commit then become visible.
std::atomic<bool> rebuild_wal_index = false;
// While set, the disk is full for as long as this file exists.
const fs::path* disk_filler = nullptr;
// Holds one thread inside a WAL synchronization.
enum class Gate { open, armed, entered };
std::atomic<Gate> wal_gate = Gate::open;
// Holds the thread that ends the nth read of a database from now. Zero holds none.
std::atomic<int> hold_at_read_end = 0;
std::atomic<Gate> read_gate = Gate::open;

sqlite3_vfs* real_vfs = nullptr;
enum FileKind { main_file, wal_file, journal_file };
template <FileKind kind>
sqlite3_io_methods real_methods;

template <FileKind kind>
int faulty_sync(sqlite3_file* file, int flags) {
    count_sync();
    if (kind == main_file && database_sync_fails) {
        return SQLITE_IOERR_FSYNC;
    }
    if (kind == wal_file) {
        if (wal_fault != WalFault::none) {
            wal_dead = wal_fault == WalFault::dead_after_sync;
            rebuild_wal_index = wal_fault == WalFault::one_failed_sync_then_rebuild;
            if (!wal_dead) {
                wal_fault = WalFault::none;
            }
            return SQLITE_IOERR_FSYNC;
        }
        auto armed = Gate::armed;
        if (wal_gate.compare_exchange_strong(armed, Gate::entered)) {
            wal_gate.notify_all();
            wal_gate.wait(Gate::entered);
        }
    }
    return real_methods<kind>.xSync(file, flags);
}

template <FileKind kind>
int faulty_write(sqlite3_file* file, const void* data, int size, sqlite3_int64 offset) {
    if (kind == wal_file && wal_dead) {
        return SQLITE_IOERR_WRITE;
    }
    if (kind == main_file && database_writes_left > 0) {
        if (database_writes_left == 1) {
            return SQLITE_IOERR_WRITE;
        }
        --database_writes_left;
    }
    if (disk_filler != nullptr && fs::exists(*disk_filler)) {
        return SQLITE_FULL;
    }
    return real_methods<kind>.xWrite(file, data, size, offset);
}

int faulty_shm_lock(sqlite3_file* file, int offset, int count, int flags) {
    const auto& real = real_methods<main_file>;
    if (flags == (SQLITE_SHM_LOCK | SQLITE_SHM_SHARED) && rebuild_wal_index.exchange(false)) {
        void volatile* index = nullptr;
        CHECK(real.xShmMap(file, 0, 32'768, 0, &index) == SQLITE_OK && index != nullptr);
        // Both copies of the 48-byte header.
        std::fill_n(static_cast<volatile unsigned char*>(index), 96, static_cast<unsigned char>(0));
    }
    const int result = real.xShmLock(file, offset, count, flags);
    if (flags == (SQLITE_SHM_UNLOCK | SQLITE_SHM_SHARED) && hold_at_read_end > 0 &&
        --hold_at_read_end == 0) {
        read_gate = Gate::entered;
        read_gate.notify_all();
        read_gate.wait(Gate::entered);
    }
    return result;
}

template <FileKind kind>
void make_faulty(sqlite3_file* file) {
    static const sqlite3_io_methods faulty = [&] {
        real_methods<kind> = *file->pMethods;
        auto methods = real_methods<kind>;
        methods.xSync = faulty_sync<kind>;
        methods.xWrite = faulty_write<kind>;
        if (kind == main_file) {
            methods.xShmLock = faulty_shm_lock;
        }
        return methods;
    }();
    file->pMethods = &faulty;
}

int faulty_open(sqlite3_vfs* vfs, const char* name, sqlite3_file* file, int flags, int* out_flags) {
    const int result = real_vfs->xOpen(vfs, name, file, flags, out_flags);
    if (result == SQLITE_OK) {
        if ((flags & SQLITE_OPEN_MAIN_DB) != 0) {
            make_faulty<main_file>(file);
        } else if ((flags & SQLITE_OPEN_WAL) != 0) {
            make_faulty<wal_file>(file);
        } else if ((flags & SQLITE_OPEN_MAIN_JOURNAL) != 0) {
            make_faulty<journal_file>(file);
        }
    }
    return result;
}

void install_faulty_vfs() {
    real_vfs = sqlite3_vfs_find(nullptr);
    static sqlite3_vfs faulty = *real_vfs;
    faulty.zName = "faulty";
    faulty.xOpen = faulty_open;
    CHECK(sqlite3_vfs_register(&faulty, 1) == SQLITE_OK);
}

void repair_wal() {
    wal_fault = WalFault::none;
    wal_dead = false;
}

// A fresh directory for each test, removed afterwards.
class TempRoot {
public:
    TempRoot() {
        auto pattern = (fs::temp_directory_path() / "tcli-store-XXXXXX").string();
        CHECK(::mkdtemp(pattern.data()) != nullptr);
        path_ = pattern;
    }
    ~TempRoot() { fs::remove_all(path_); }
    TempRoot(const TempRoot&) = delete;
    TempRoot& operator=(const TempRoot&) = delete;

    fs::path store() const { return path_ / "store"; }

private:
    fs::path path_;
};

std::span<const std::byte> bytes_of(std::string_view text) {
    return std::as_bytes(std::span(text));
}

Digest digest_of(std::string_view text) {
    Sha256 hash;
    hash.update(bytes_of(text));
    return hash.finish();
}

StagedUpload begin(Store& store, const std::string& name, std::uint64_t size,
                   std::string_view name_space = "alice") {
    auto result = store.begin_upload(name_space, Upload{name, size});
    CHECK(std::holds_alternative<StagedUpload>(result));
    return std::get<StagedUpload>(std::move(result));
}

std::optional<StoreError> begin_error(Store& store, const std::string& name, std::uint64_t size = 0,
                                      std::string_view name_space = "alice") {
    const auto result = store.begin_upload(name_space, Upload{name, size});
    const auto* error = std::get_if<StoreError>(&result);
    return error ? std::optional(*error) : std::nullopt;
}

// Uploads and commits one file and returns its revision ID.
std::string put(Store& store, const std::string& name, std::string_view content,
                std::string_view name_space = "alice") {
    auto upload = begin(store, name, content.size(), name_space);
    CHECK(!upload.write(bytes_of(content)));
    CHECK(!upload.publish(digest_of(content)));
    return upload.revision_id();
}

StoredObject open(Store& store, const std::string& name, std::string_view name_space = "alice") {
    auto result = store.open(name_space, name);
    CHECK(std::holds_alternative<StoredObject>(result));
    return std::get<StoredObject>(std::move(result));
}

std::optional<StoreError> open_error(Store& store, const std::string& name,
                                     std::string_view name_space = "alice") {
    const auto result = store.open(name_space, name);
    const auto* error = std::get_if<StoreError>(&result);
    return error ? std::optional(*error) : std::nullopt;
}

// Reads to the end through a small buffer, or nullopt if any read fails.
std::optional<std::string> read_all(StoredObject& object) {
    std::string content;
    std::array<std::byte, 1000> buffer;
    for (;;) {
        const auto count = object.read(buffer);
        if (!count) {
            return std::nullopt;
        }
        if (*count == 0) {
            return content;
        }
        content.append(reinterpret_cast<const char*>(buffer.data()), *count);
    }
}

std::optional<std::string> content_of(Store& store, const std::string& name,
                                      std::string_view name_space = "alice") {
    auto object = open(store, name, name_space);
    return read_all(object);
}

// Staging files and published objects. Tests look here only for leftovers and to do damage.
std::vector<fs::path> object_files(const fs::path& root) {
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(root / "objects")) {
        files.push_back(entry.path());
    }
    return files;
}

// An object that no record mentions, as an interrupted publication leaves behind.
fs::path add_unrecorded(const fs::path& root, char id, std::string_view content) {
    const auto path = root / "objects" / std::string(32, id);
    std::ofstream(path) << content;
    return path;
}

std::string text_of(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

bool refuses_to_open(const fs::path& root) {
    try {
        Store store(root);
        return false;
    } catch (const std::runtime_error&) {
        return true;
    }
}

void test_sha256_known_answers() {
    // FIPS 180-2 examples.
    const auto hex = [](const Digest& digest) {
        std::string text;
        for (const auto byte : digest) {
            constexpr auto digits = "0123456789abcdef"sv;
            text += digits[std::to_integer<std::size_t>(byte >> 4)];
            text += digits[std::to_integer<std::size_t>(byte & std::byte{15})];
        }
        return text;
    };
    CHECK(hex(digest_of("")) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(hex(digest_of("abc")) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    Sha256 split;
    split.update(bytes_of("a"));
    split.update({});
    split.update(bytes_of("bc"));
    CHECK(split.finish() == digest_of("abc"));
}

void test_round_trips_survive_reopening() {
    TempRoot temp;
    std::string binary;
    for (int i = 0; i < 200'000; ++i) {
        binary.push_back(static_cast<char>(i * 31 + i / 256));
    }
    std::string empty_id;
    std::string binary_id;
    {
        Store store(temp.store());
        CHECK(open_error(store, "empty") == StoreError::not_found);
        empty_id = put(store, "empty", "");

        auto upload = begin(store, "binary", binary.size());
        binary_id = upload.revision_id();
        const std::string_view all = binary;
        for (std::size_t at = 0; at < all.size(); at += 65'536) {
            CHECK(!upload.write(bytes_of(all.substr(at, 65'536))));
            CHECK(open_error(store, "binary") == StoreError::not_found);
        }
        CHECK(!upload.publish(digest_of(binary)));
        CHECK(content_of(store, "binary") == binary);
    }
    CHECK(!empty_id.empty() && empty_id.size() <= 128 && empty_id != binary_id);

    Store store(temp.store());
    CHECK(content_of(store, "empty") == "");
    auto object = open(store, "binary");
    CHECK((object.info() == FileInfo{"binary", binary.size(), binary_id}));
    CHECK(object.digest() == digest_of(binary));
    CHECK(read_all(object) == binary);
}

void test_creates_a_private_root() {
    TempRoot temp;
    const auto root = temp.store() / "nested" / "root";
    Store store(root);
    CHECK(fs::status(root).permissions() == fs::perms::owner_all);
    put(store, "a", "content");
}

void test_existing_name_is_kept() {
    TempRoot temp;
    Store store(temp.store());
    put(store, "a", "original");
    CHECK(begin_error(store, "a", 5) == StoreError::already_exists);
    CHECK(content_of(store, "a") == "original");
}

void test_names_are_exact_bytes() {
    TempRoot temp;
    Store store(temp.store());
    // Case, composed and decomposed accents, SQL and path lookalikes are all distinct names.
    const std::vector<std::string> names = {
        "A", "a", "\xc3\xa9", "e\xcc\x81", "a'; DROP TABLE objects; --", "a%", "..a", "store.db"};
    for (const auto& name : names) {
        put(store, name, "content of " + name);
    }
    for (const auto& name : names) {
        CHECK(content_of(store, name) == "content of " + name);
    }
}

void test_one_racer_reserves_a_name() {
    TempRoot temp;
    Store store(temp.store());
    for (int round = 0; round < 50; ++round) {
        const auto name = "race" + std::to_string(round);
        using Begun = std::variant<StagedUpload, StoreError>;
        std::vector<Begun> results;
        results.emplace_back(StoreError::failed);
        results.emplace_back(StoreError::failed);
        std::barrier start(2);
        const auto race = [&](std::size_t index) {
            start.arrive_and_wait();
            results[index] = store.begin_upload("alice", Upload{name, 0});
        };
        std::thread first(race, 0);
        std::thread second(race, 1);
        first.join();
        second.join();

        const std::size_t winner = std::holds_alternative<StagedUpload>(results[0]) ? 0 : 1;
        CHECK(std::holds_alternative<StagedUpload>(results[winner]));
        const auto* loser = std::get_if<StoreError>(&results[1 - winner]);
        CHECK(loser && *loser == StoreError::name_busy);
        CHECK(!std::get<StagedUpload>(results[winner]).publish(digest_of("")));
        CHECK(begin_error(store, name) == StoreError::already_exists);
    }
}

void test_namespaces_do_not_compete() {
    TempRoot temp;
    Store store(temp.store());
    auto alice = begin(store, "a", 5);
    put(store, "a", "bob's", "bob");
    CHECK(!alice.write(bytes_of("alice")));
    CHECK(!alice.publish(digest_of("alice")));
    CHECK(content_of(store, "a") == "alice");
    CHECK(content_of(store, "a", "bob") == "bob's");
    CHECK(open_error(store, "a", "carol") == StoreError::not_found);
}

void test_concurrent_publishers() {
    TempRoot temp;
    Store store(temp.store());
    std::vector<std::thread> threads;
    for (int thread = 0; thread < 4; ++thread) {
        threads.emplace_back([&store, thread] {
            for (int file = 0; file < 25; ++file) {
                const auto name = std::to_string(thread) + "-" + std::to_string(file);
                put(store, name, name);
                CHECK(content_of(store, name) == name);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(object_files(temp.store()).size() == 100);
}

void test_abandoned_upload_frees_the_name() {
    TempRoot temp;
    Store store(temp.store());
    std::string abandoned;
    {
        auto upload = begin(store, "a", 10);
        abandoned = upload.revision_id();
        CHECK(!upload.write(bytes_of("part")));
        CHECK(begin_error(store, "a") == StoreError::name_busy);
        // Moving an upload to another owner keeps one reservation.
        const auto moved = std::move(upload);
        CHECK(begin_error(store, "a") == StoreError::name_busy);
    }
    CHECK(object_files(temp.store()).empty());
    CHECK(put(store, "a", "again") != abandoned);
}

void test_bad_digest_discards() {
    TempRoot temp;
    Store store(temp.store());
    auto upload = begin(store, "a", 3);
    CHECK(!upload.write(bytes_of("abc")));
    CHECK(upload.publish(digest_of("abd")) == StoreError::digest_mismatch);
    // The name is free at once, before the spent upload is destroyed.
    CHECK(object_files(temp.store()).empty());
    CHECK(put(store, "a", "fresh") != upload.revision_id());
    CHECK(upload.publish(digest_of("abc")) == StoreError::failed);
    CHECK(content_of(store, "a") == "fresh");
}

void test_wrong_length_is_not_published() {
    TempRoot temp;
    Store store(temp.store());
    auto small = begin(store, "a", 4);
    CHECK(!small.write(bytes_of("abc")));
    CHECK(small.publish(digest_of("abc")) == StoreError::failed);
    auto large = begin(store, "a", 2);
    CHECK(large.write(bytes_of("abc")) == StoreError::failed);
    CHECK(large.publish(digest_of("")) == StoreError::failed);
    CHECK(open_error(store, "a") == StoreError::not_found);
}

void test_space_is_promised_to_active_uploads() {
    TempRoot temp;
    Store store(temp.store());
    struct statvfs disk{};
    CHECK(::statvfs(temp.store().c_str(), &disk) == 0);
    const std::uint64_t most = disk.f_bavail * disk.f_frsize / 5 * 2; // Of the half one user has.
    CHECK(begin_error(store, "huge", INT64_MAX) == StoreError::no_space);
    {
        const auto first = begin(store, "first", most);
        CHECK(begin_error(store, "second", most) == StoreError::no_space);
        CHECK(!begin_error(store, "small", 1));
    }
    // Both the space and the refused name are free again.
    const auto second = begin(store, "second", most);
}

void test_second_store_is_refused() {
    TempRoot temp;
    {
        Store store(temp.store());
        CHECK(refuses_to_open(temp.store()));
        put(store, "a", "still works");
    }
    Store store(temp.store());
    CHECK(content_of(store, "a") == "still works");
}

void test_damage_is_detectable() {
    TempRoot temp;
    std::string revision;
    {
        Store store(temp.store());
        revision = put(store, "a", "good bytes");
    }
    const auto files = object_files(temp.store());
    CHECK(files.size() == 1);
    std::ofstream(files[0], std::ios::binary | std::ios::trunc) << "evil bytes";
    {
        Store store(temp.store());
        auto object = open(store, "a");
        CHECK(object.digest() == digest_of("good bytes"));
        CHECK(read_all(object) == "evil bytes");
    }
    std::ofstream(files[0], std::ios::binary | std::ios::trunc) << "good";
    {
        Store store(temp.store());
        auto object = open(store, "a");
        CHECK(!read_all(object));
    }
    fs::remove(files[0]);
    Store store(temp.store());
    CHECK(open_error(store, "a") == StoreError::failed);
    CHECK(begin_error(store, "a") == StoreError::already_exists);
}

// Runs body in a child that must die by SIGKILL. Returns the revision ID the child reported.
template <typename Body>
std::string run_until_killed(Body body) {
    int pipe_ends[2];
    CHECK(::pipe(pipe_ends) == 0);
    const auto child = ::fork();
    CHECK(child >= 0);
    if (child == 0) {
        body([&](const std::string& revision_id) {
            CHECK(::write(pipe_ends[1], revision_id.data(), revision_id.size()) ==
                  static_cast<ssize_t>(revision_id.size()));
        });
        ::_exit(EXIT_FAILURE);
    }
    ::close(pipe_ends[1]);
    std::string revision_id;
    std::array<char, 200> buffer;
    for (ssize_t count = 0; (count = ::read(pipe_ends[0], buffer.data(), buffer.size())) > 0;) {
        revision_id.append(buffer.data(), static_cast<std::size_t>(count));
    }
    ::close(pipe_ends[0]);
    int status = 0;
    CHECK(::waitpid(child, &status, 0) == child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    return revision_id;
}

void test_killed_publisher_recovers() {
    // No value kills the process halfway through staging.
    const std::vector<std::optional<PublishStep>> steps = {
        std::nullopt, PublishStep::file_synced, PublishStep::renamed, PublishStep::directory_synced,
        PublishStep::committed};
    for (const auto& fatal_step : steps) {
        TempRoot temp;
        const auto revision = run_until_killed([&](auto report) {
            Store store(temp.store(), {[&](PublishStep step) {
                            if (step == fatal_step) {
                                ::raise(SIGKILL);
                            }
                        }});
            // The second upload does not stop at the fatal step, because it never publishes.
            const auto bystander = begin(store, "bystander", 0);
            auto upload = begin(store, "a", 7);
            report(upload.revision_id());
            CHECK(!upload.write(bytes_of("content")));
            if (!fatal_step) {
                ::raise(SIGKILL);
            }
            static_cast<void>(upload.publish(digest_of("content")));
        });

        Store store(temp.store());
        const bool committed = fatal_step == PublishStep::committed;
        CHECK(object_files(temp.store()).size() == (committed ? 1 : 0));
        CHECK(!begin_error(store, "bystander"));
        if (committed) {
            auto object = open(store, "a");
            CHECK(object.info().revision_id == revision);
            CHECK(read_all(object) == "content");
            CHECK(begin_error(store, "a") == StoreError::already_exists);
        } else {
            CHECK(open_error(store, "a") == StoreError::not_found);
            CHECK(put(store, "a", "second try") != revision);
        }
    }
}

void test_recovery_keeps_what_it_cannot_explain() {
    TempRoot temp;
    {
        Store store(temp.store());
        put(store, "a", "content");
    }
    const auto unknown = temp.store() / "objects" / "notes.txt";
    std::ofstream(unknown) << "not ours";
    Store store(temp.store());
    CHECK(fs::exists(unknown));
    CHECK(content_of(store, "a") == "content");
}

void test_database_faults_stop_recovery() {
    TempRoot temp;
    {
        Store store(temp.store());
        for (int i = 0; i < 50; ++i) {
            put(store, "file" + std::to_string(i), "content");
        }
    }
    const auto database = temp.store() / "store.db";
    const auto staging = temp.store() / "objects" / (std::string(32, 'a') + ".staging");
    std::ofstream(staging) << "partial";
    const auto saved = temp.store() / "saved.db";
    fs::copy_file(database, saved);

    // A lost, unreadable or truncated database must not turn every object into an orphan.
    fs::remove(database);
    CHECK(refuses_to_open(temp.store()));
    CHECK(object_files(temp.store()).size() == 51);
    std::ofstream(database, std::ios::binary | std::ios::trunc) << std::string(8192, 'x');
    CHECK(refuses_to_open(temp.store()));
    CHECK(object_files(temp.store()).size() == 51);
    fs::copy_file(saved, database, fs::copy_options::overwrite_existing);
    fs::resize_file(database, fs::file_size(database) / 2);
    CHECK(refuses_to_open(temp.store()));
    CHECK(object_files(temp.store()).size() == 51);

    fs::copy_file(saved, database, fs::copy_options::overwrite_existing);
    Store store(temp.store());
    CHECK(object_files(temp.store()).size() == 50);
    CHECK(content_of(store, "file49") == "content");
}

// A later version may keep files that this one would take for abandoned.
void test_newer_formats_are_refused_untouched() {
    TempRoot temp;
    {
        Store store(temp.store());
        put(store, "a", "content");
    }
    std::ofstream(temp.store() / "objects" / std::string(32, 'a')) << "of a later version";
    sqlite3* database = nullptr;
    CHECK(sqlite3_open((temp.store() / "store.db").c_str(), &database) == SQLITE_OK);
    CHECK(sqlite3_exec(database, "PRAGMA user_version = 2", nullptr, nullptr, nullptr) ==
          SQLITE_OK);
    CHECK(sqlite3_close(database) == SQLITE_OK);
    CHECK(refuses_to_open(temp.store()));
    CHECK(object_files(temp.store()).size() == 2);
}

ListResult page(Store& store, const std::optional<std::string>& cursor = std::nullopt,
                std::string_view name_space = "alice") {
    auto result = store.list(name_space, List{cursor});
    CHECK(std::holds_alternative<ListResult>(result));
    return std::get<ListResult>(std::move(result));
}

std::size_t encoded_size(const ListResult& result) {
    const auto frame = encode(result);
    CHECK(std::holds_alternative<std::string>(frame));
    return std::get<std::string>(frame).size() - 12;
}

void test_list_pages_every_entry_once() {
    TempRoot temp;
    Store store(temp.store());
    CHECK(page(store) == ListResult{});

    std::vector<FileInfo> expected;
    for (int i = 100; i >= 0; --i) {
        const auto name = "file" + std::to_string(i);
        const auto revision = put(store, name, std::string(static_cast<std::size_t>(i), 'x'));
        expected.push_back({name, static_cast<std::uint64_t>(i), revision});
    }
    put(store, "file5", "someone else's", "bob");
    const auto staged = begin(store, "file55x", 0);
    std::ranges::sort(expected, {}, &FileInfo::filename);

    const auto first = page(store);
    CHECK(first.entries.size() == 100);
    CHECK(first.next_cursor == "66696c653938"); // "file98". Only "file99" sorts after it.
    const auto second = page(store, first.next_cursor);
    CHECK(!second.next_cursor);
    auto listed = first.entries;
    listed.insert(listed.end(), second.entries.begin(), second.entries.end());
    CHECK(listed == expected);
}

void test_exactly_one_full_page_has_no_cursor() {
    TempRoot temp;
    Store store(temp.store());
    for (int i = 0; i < 100; ++i) {
        put(store, "file" + std::to_string(i), "");
    }
    const auto only = page(store);
    CHECK(only.entries.size() == 100);
    CHECK(!only.next_cursor);
}

void test_list_orders_by_bytes() {
    TempRoot temp;
    Store store(temp.store());
    for (const auto* name : {"\xc3\xa9", "b", "a", "B", "aa", "a!"}) {
        put(store, name, "");
    }
    std::vector<std::string> names;
    for (const auto& entry : page(store).entries) {
        names.push_back(entry.filename);
    }
    CHECK((names == std::vector<std::string>{"B", "a", "a!", "aa", "b", "\xc3\xa9"}));
}

void test_byte_limit_breaks_a_page() {
    TempRoot temp;
    std::vector<std::string> names;
    {
        Store store(temp.store());
        for (int i = 100; i < 200; ++i) {
            // A quote takes two bytes in JSON.
            names.push_back(std::to_string(i) + std::string(252, '"'));
            put(store, names.back(), "");
        }
    }
    // This store's own IDs are too short to fill 64 KiB with 100 entries. Use the longest
    // that V1 allows, as another version of the store might have written.
    sqlite3* database = nullptr;
    CHECK(sqlite3_open((temp.store() / "store.db").c_str(), &database) == SQLITE_OK);
    CHECK(sqlite3_exec(database,
                       "UPDATE objects SET revision_id = revision_id || printf('%.*c', 96, 'x')",
                       nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_close(database) == SQLITE_OK);

    Store store(temp.store());
    const auto first = page(store);
    CHECK(first.entries.size() < 100);
    CHECK(first.next_cursor.has_value());
    CHECK(encoded_size(first) <= 65'536);
    const auto second = page(store, first.next_cursor);
    CHECK(!second.next_cursor);

    // The page was not cut short early: one more entry would not have fit.
    auto larger = first;
    larger.entries.push_back(second.entries.front());
    CHECK(std::holds_alternative<FrameError>(encode(larger)));

    std::vector<std::string> listed;
    for (const auto& result : {first, second}) {
        for (const auto& entry : result.entries) {
            listed.push_back(entry.filename);
        }
    }
    CHECK(listed == names);
}

void test_malformed_cursors() {
    TempRoot temp;
    Store store(temp.store());
    put(store, "b", "");
    // Empty, odd, not hex, not this store's lowercase, not a filename, too long.
    for (const auto& cursor : {""s, "6"s, "zz"s, "6A"s, "2f"s, "00"s, std::string(512, '6')}) {
        const auto result = store.list("alice", List{cursor});
        const auto* error = std::get_if<RequestError>(&result);
        CHECK(error && *error == RequestError::invalid_cursor);
    }
    // A cursor is a position, so its name need not exist.
    CHECK(page(store, "61").entries.size() == 1);
    CHECK(page(store, "62") == ListResult{});
}

void test_unlistable_names_are_refused() {
    TempRoot temp;
    Store store(temp.store());
    // The codec rejects these first. One stored anyway would break LIST for good.
    for (const auto& name : {""s, ".."s, "a/b"s, "\xff"s, "a\0b"s, std::string(256, 'a')}) {
        CHECK(begin_error(store, name) == StoreError::failed);
    }
}

void test_broken_objects_are_logged() {
    TempRoot temp;
    std::vector<std::string> lines;
    Store store(temp.store(), {nullptr, [&](std::string_view line) { lines.emplace_back(line); }});
    put(store, "a", "content");
    const auto objects = temp.store() / "objects";
    const auto file = fs::directory_iterator(objects)->path();
    fs::resize_file(file, 0);
    auto object = open(store, "a");
    std::byte byte;
    CHECK(!object.read({&byte, 1}));
    CHECK(lines ==
          std::vector{"read object " + file.filename().string() + ": shorter than recorded"});

    lines.clear();
    {
        const auto upload = begin(store, "b", 1);
        for (const auto& entry : fs::directory_iterator(objects)) {
            if (entry.path().extension() == ".staging") {
                fs::remove(entry.path());
            }
        }
    }
    CHECK(lines == std::vector{"remove an abandoned object: No such file or directory"s});
}

void test_failed_commit_is_definitive() {
    TempRoot temp;
    std::vector<std::string> lines;
    Store store(temp.store(), {nullptr, [&](std::string_view line) { lines.emplace_back(line); }});
    put(store, "before", "kept");
    auto upload = begin(store, "a", 3);
    CHECK(!upload.write(bytes_of("abc")));
    wal_fault = WalFault::one_failed_sync;
    CHECK(upload.publish(digest_of("abc")) == StoreError::failed);
    CHECK(wal_fault == WalFault::none);
    CHECK(lines.size() == 1 && lines[0].starts_with("commit a publication: "));
    CHECK(open_error(store, "a") == StoreError::not_found);
    CHECK(object_files(temp.store()).size() == 1);
    put(store, "a", "second try");
    CHECK(content_of(store, "a") == "second try");
    CHECK(content_of(store, "before") == "kept");
}

void test_uncertain_commit_keeps_the_name() {
    TempRoot temp;
    Store store(temp.store());
    put(store, "before", "kept");
    {
        auto upload = begin(store, "a", 3);
        CHECK(!upload.write(bytes_of("abc")));
        wal_fault = WalFault::dead_after_sync;
        CHECK(upload.publish(digest_of("abc")) == StoreError::uncertain);
        CHECK(upload.publish(digest_of("abc")) == StoreError::failed);
    }
    CHECK(object_files(temp.store()).size() == 2);
    CHECK(begin_error(store, "a") == StoreError::name_busy);
    CHECK(content_of(store, "before") == "kept");

    // Once the database works again, the next upload settles it.
    repair_wal();
    put(store, "a", "second try");
    CHECK(content_of(store, "a") == "second try");
    CHECK(object_files(temp.store()).size() == 2);
}

void test_uncertain_commit_can_survive_a_crash() {
    TempRoot temp;
    const auto revision = run_until_killed([&](auto report) {
        Store store(temp.store());
        // The first commit starts a new WAL. The second only appends, so its frames are
        // complete by the time the synchronization fails.
        put(store, "before", "kept");
        auto upload = begin(store, "a", 3);
        report(upload.revision_id());
        CHECK(!upload.write(bytes_of("abc")));
        wal_fault = WalFault::dead_after_sync;
        CHECK(upload.publish(digest_of("abc")) == StoreError::uncertain);
        ::raise(SIGKILL);
    });
    Store store(temp.store());
    auto object = open(store, "a");
    CHECK(object.info().revision_id == revision);
    CHECK(read_all(object) == "abc");
}

void test_failed_commit_stays_failed_after_a_crash() {
    TempRoot temp;
    run_until_killed([&](auto) {
        Store store(temp.store());
        put(store, "before", "kept");
        auto upload = begin(store, "a", 3);
        CHECK(!upload.write(bytes_of("abc")));
        wal_fault = WalFault::one_failed_sync;
        CHECK(upload.publish(digest_of("abc")) == StoreError::failed);
        ::raise(SIGKILL);
    });
    // The failed commit left complete frames in the WAL. They must not be replayed.
    Store store(temp.store());
    CHECK(open_error(store, "a") == StoreError::not_found);
    CHECK(content_of(store, "before") == "kept");
}

// Every file under the root with its content.
std::map<std::string, std::string> snapshot(const fs::path& root) {
    std::map<std::string, std::string> files;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            std::ifstream file(entry.path(), std::ios::binary);
            files[entry.path().string()] = {std::istreambuf_iterator<char>(file), {}};
        }
    }
    return files;
}

void test_lost_database_is_refused_untouched() {
    for (const bool emptied : {false, true}) {
        TempRoot temp;
        run_until_killed([&](auto) {
            Store store(temp.store());
            put(store, "a", "acknowledged");
            ::raise(SIGKILL);
        });
        const auto database = temp.store() / "store.db";
        const auto aside = temp.store().parent_path() / "aside.db";
        CHECK(fs::file_size(temp.store() / "store.db-wal") > 0);
        fs::rename(database, aside);
        if (emptied) {
            std::ofstream{database};
        }
        const auto before = snapshot(temp.store());
        CHECK(refuses_to_open(temp.store()));
        CHECK(snapshot(temp.store()) == before);

        fs::rename(aside, database);
        Store store(temp.store());
        CHECK(content_of(store, "a") == "acknowledged");
    }
    // Journals alone also show that a database was lost.
    for (const auto* journal : {"store.db-wal", "store.db-journal"}) {
        TempRoot temp;
        fs::create_directory(temp.store());
        std::ofstream(temp.store() / journal) << "commits";
        const auto before = snapshot(temp.store());
        CHECK(refuses_to_open(temp.store()));
        auto after = snapshot(temp.store());
        after.erase((temp.store() / "store.lock").string());
        CHECK(after == before);
    }
}

void test_interrupted_creation_can_be_repeated() {
    bool finished = false;
    int sync = 1;
    for (; !finished; ++sync) {
        TempRoot temp;
        const auto child = ::fork();
        CHECK(child >= 0);
        if (child == 0) {
            kill_at_sync = sync;
            { Store store(temp.store()); }
            ::_exit(EXIT_SUCCESS);
        }
        int status = 0;
        CHECK(::waitpid(child, &status, 0) == child);
        finished = WIFEXITED(status);
        CHECK(finished ? WEXITSTATUS(status) == EXIT_SUCCESS : WTERMSIG(status) == SIGKILL);
        Store store(temp.store());
        put(store, "a", "content");
    }
    CHECK(sync > 5); // Creation was interrupted at several points.
}

void test_failed_creation_can_be_repeated() {
    int write = 1;
    for (bool finished = false; !finished; ++write) {
        TempRoot temp;
        database_writes_left = write;
        finished = !refuses_to_open(temp.store());
        database_writes_left = 0;
        Store store(temp.store());
        put(store, "a", "content");
    }
    CHECK(write > 3); // Creation failed at several points.
}

void test_recovery_frees_a_full_disk() {
    TempRoot temp;
    run_until_killed([&](auto) {
        Store store(temp.store());
        put(store, "a", "content");
        ::raise(SIGKILL);
    });
    const auto staging = temp.store() / "objects" / (std::string(32, 'a') + ".staging");
    std::ofstream(staging) << "filled the disk";
    disk_filler = &staging;
    Store store(temp.store());
    CHECK(!fs::exists(staging));
    CHECK(content_of(store, "a") == "content");
    put(store, "b", "fits again");
    disk_filler = nullptr;
}

void test_failed_settlement_keeps_orphans() {
    TempRoot temp;
    {
        Store store(temp.store());
        put(store, "a", "content");
    }
    const auto orphan = add_unrecorded(temp.store(), 'a', "perhaps committed");
    database_sync_fails = true;
    CHECK(refuses_to_open(temp.store()));
    database_sync_fails = false;
    CHECK(fs::exists(orphan));
    Store store(temp.store());
    CHECK(!fs::exists(orphan));
    CHECK(text_of(temp.store() / "lost" / orphan.filename()) == "perhaps committed");
}

// Without its log the database is valid but older, and does not know acknowledged files.
void test_files_of_lost_commits_are_kept() {
    TempRoot temp;
    run_until_killed([&](auto) {
        Store store(temp.store());
        put(store, "a", "acknowledged");
        put(store, "b", "as well");
        ::raise(SIGKILL);
    });
    const auto lost = temp.store() / "lost";
    const auto aside = temp.store().parent_path() / "aside";
    fs::create_directory(aside);
    for (const char* name : {"store.db", "store.db-wal"}) {
        fs::copy_file(temp.store() / name, aside / name);
    }
    fs::remove(temp.store() / "store.db-wal");

    std::vector<std::string> lines;
    const StoreHooks hooks{nullptr, [&](std::string_view line) { lines.emplace_back(line); }};
    {
        Store store(temp.store(), hooks);
        CHECK(open_error(store, "a") == StoreError::not_found);
        CHECK(object_files(temp.store()).empty());
        std::set<std::string> kept;
        for (const auto& entry : fs::directory_iterator(lost)) {
            kept.insert(text_of(entry.path()));
        }
        CHECK((kept == std::set{"acknowledged"s, "as well"s}));
        CHECK((fs::status(lost).permissions() & fs::perms::mask) == fs::perms::owner_all);
        CHECK(lines.size() == 1 && lines[0].find('2') != std::string::npos);
        put(store, "a", "a new file");
    }
    lines.clear();
    { Store store(temp.store(), hooks); }
    CHECK(lines.empty()); // Files that were moved before are no news.

    // The matching database brings its files back. The new one is now without a record.
    for (const char* name : {"store.db", "store.db-wal", "store.db-shm"}) {
        fs::remove(temp.store() / name);
    }
    for (const char* name : {"store.db", "store.db-wal"}) {
        fs::copy_file(aside / name, temp.store() / name);
    }
    Store store(temp.store(), hooks);
    CHECK(content_of(store, "a") == "acknowledged");
    CHECK(content_of(store, "b") == "as well");
    CHECK(text_of(fs::directory_iterator(lost)->path()) == "a new file");
    CHECK(std::distance(fs::directory_iterator(lost), {}) == 1);
    CHECK(lines.size() == 2);
}

void test_files_that_cannot_be_moved_stay() {
    enum class Obstacle { file, link, same_name, unsyncable };
    for (const auto obstacle :
         {Obstacle::file, Obstacle::link, Obstacle::same_name, Obstacle::unsyncable}) {
        TempRoot temp;
        {
            Store store(temp.store());
            put(store, "a", "content");
        }
        CHECK(!fs::exists(temp.store() / "lost")); // Made only when it is needed.
        const std::set orphans{add_unrecorded(temp.store(), 'a', "perhaps committed"),
                               add_unrecorded(temp.store(), 'b', "perhaps committed")};
        // Block the one that is listed first, so that the other comes after a failure.
        const auto files = object_files(temp.store());
        const auto orphan = *std::ranges::find_if(
            files, [&](const fs::path& file) { return orphans.contains(file); });
        const auto lost = temp.store() / "lost";
        const auto elsewhere = temp.store().parent_path() / "elsewhere";
        fs::create_directory(elsewhere);
        if (obstacle == Obstacle::file) {
            std::ofstream(lost) << "not a directory";
        } else if (obstacle == Obstacle::link) {
            fs::create_directory_symlink(elsewhere, lost);
        } else if (obstacle == Obstacle::same_name) {
            fs::create_directory(lost);
            std::ofstream(lost / orphan.filename()) << "an earlier one";
        } else {
            unsyncable_type = S_IFDIR;
        }

        std::vector<std::string> lines;
        Store store(temp.store(),
                    {nullptr, [&](std::string_view line) { lines.emplace_back(line); }});
        unsyncable_type = 0;
        CHECK(text_of(orphan) == "perhaps committed");
        CHECK(fs::is_empty(elsewhere));
        CHECK(lines.size() == (obstacle == Obstacle::same_name ? 2 : 1));
        if (obstacle == Obstacle::same_name) {
            CHECK(text_of(lost / orphan.filename()) == "an earlier one");
            // One file in the way does not keep the others from moving.
            for (const auto& other : orphans) {
                CHECK(fs::exists(other) == (other == orphan));
                CHECK(other == orphan || text_of(lost / other.filename()) == "perhaps committed");
            }
        }
        CHECK(content_of(store, "a") == "content");
        put(store, "b", "still works");
    }
}

// Moves the only stored object, as if its record had been lost for a while.
void move_to_lost(const fs::path& root) {
    const auto file = fs::directory_iterator(root / "objects")->path();
    fs::create_directory(root / "lost");
    fs::rename(file, root / "lost" / file.filename());
}

void test_unreadable_lost_files_do_not_stop_the_store() {
    if (::geteuid() == 0) {
        return; // Permissions do not stop root.
    }
    for (const auto permissions :
         {fs::perms::none, fs::perms::owner_read, fs::perms::owner_write | fs::perms::owner_exec}) {
        TempRoot temp;
        {
            Store store(temp.store());
            put(store, "a", "content");
        }
        const auto orphan = add_unrecorded(temp.store(), 'a', "perhaps committed");
        const auto lost = temp.store() / "lost";
        fs::create_directory(lost);
        fs::permissions(lost, permissions);
        std::vector<std::string> lines;
        {
            Store store(temp.store(),
                        {nullptr, [&](std::string_view line) { lines.emplace_back(line); }});
            CHECK(content_of(store, "a") == "content");
        }
        fs::permissions(lost, fs::perms::owner_all);
        CHECK(!lines.empty());
        CHECK(fs::exists(orphan) != fs::exists(lost / orphan.filename()));
    }
}

void test_returning_files_are_synchronized() {
    TempRoot temp;
    {
        Store store(temp.store());
        put(store, "a", "content");
    }
    move_to_lost(temp.store());
    std::vector<std::string> lines;
    unsyncable_type = S_IFDIR;
    Store store(temp.store(), {nullptr, [&](std::string_view line) { lines.emplace_back(line); }});
    unsyncable_type = 0;
    CHECK(content_of(store, "a") == "content");
    CHECK(std::ranges::any_of(lines, [](const std::string& line) {
        return line.find("Input/output error") != line.npos;
    }));
}

// For example after a backup was copied over the directory.
void test_a_second_copy_is_no_failure() {
    TempRoot temp;
    {
        Store store(temp.store());
        put(store, "a", "content");
    }
    const auto file = fs::directory_iterator(temp.store() / "objects")->path();
    fs::create_directory(temp.store() / "lost");
    fs::copy_file(file, temp.store() / "lost" / file.filename());
    std::vector<std::string> lines;
    Store store(temp.store(), {nullptr, [&](std::string_view line) { lines.emplace_back(line); }});
    CHECK(content_of(store, "a") == "content");
    CHECK(lines.empty());
}

// A new database would forget the names of the files that were set aside.
void test_lost_database_with_only_lost_files_is_refused() {
    TempRoot temp;
    {
        Store store(temp.store());
        put(store, "a", "content");
    }
    move_to_lost(temp.store());
    const auto aside = temp.store().parent_path() / "aside.db";
    fs::rename(temp.store() / "store.db", aside);
    const auto before = snapshot(temp.store());
    CHECK(refuses_to_open(temp.store()));
    CHECK(snapshot(temp.store()) == before);
    fs::rename(aside, temp.store() / "store.db");
    Store store(temp.store());
    CHECK(content_of(store, "a") == "content");
}

void test_interrupted_recovery_keeps_every_file() {
    bool finished = false;
    int sync = 1;
    for (; !finished; ++sync) {
        TempRoot temp;
        {
            Store store(temp.store());
            put(store, "a", "content");
        }
        // One file has to leave and the other has to return.
        const auto lost = temp.store() / "lost";
        const auto orphan = add_unrecorded(temp.store(), 'a', "perhaps committed");
        fs::create_directory(lost);
        for (const auto& file : object_files(temp.store())) {
            if (file != orphan) {
                fs::rename(file, lost / file.filename());
            }
        }
        const auto child = ::fork();
        CHECK(child >= 0);
        if (child == 0) {
            kill_at_sync = sync;
            { Store store(temp.store()); }
            ::_exit(EXIT_SUCCESS);
        }
        int status = 0;
        CHECK(::waitpid(child, &status, 0) == child);
        finished = WIFEXITED(status);
        CHECK(finished ? WEXITSTATUS(status) == EXIT_SUCCESS : WTERMSIG(status) == SIGKILL);
        Store store(temp.store());
        CHECK(content_of(store, "a") == "content");
        CHECK(text_of(lost / orphan.filename()) == "perhaps committed");
    }
    CHECK(sync > 3); // Recovery was interrupted at several points.
}

void test_damaged_index_stops_recovery() {
    TempRoot temp;
    {
        Store store(temp.store());
        put(store, "a", "content");
    }
    const auto database = temp.store() / "store.db";
    // Damage a page that reading the referenced objects never touches.
    int page_size = 0;
    int page_number = 0;
    sqlite3* handle = nullptr;
    const auto store_int = [](void* target, int, char** values, char**) {
        *static_cast<int*>(target) = std::stoi(values[0]);
        return 0;
    };
    CHECK(sqlite3_open(database.c_str(), &handle) == SQLITE_OK);
    CHECK(sqlite3_exec(handle, "PRAGMA page_size", store_int, &page_size, nullptr) == SQLITE_OK);
    CHECK(
        sqlite3_exec(handle,
                     "SELECT max(rootpage) FROM sqlite_schema WHERE type = 'index' AND rootpage != "
                     "(SELECT rootpage FROM sqlite_schema WHERE name = 'objects')",
                     store_int, &page_number, nullptr) == SQLITE_OK);
    CHECK(sqlite3_close(handle) == SQLITE_OK);
    CHECK(page_size > 0 && page_number > 1);
    {
        std::fstream file(database, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(std::streamoff{page_size} * (page_number - 1));
        file << std::string(static_cast<std::size_t>(page_size), '\xff');
        CHECK(file.good());
    }
    std::ofstream(temp.store() / "objects" / (std::string(32, 'a') + ".staging")) << "partial";
    std::ofstream(temp.store() / "objects" / std::string(32, 'b')) << "orphan";
    CHECK(refuses_to_open(temp.store()));
    CHECK(object_files(temp.store()).size() == 3);
}

void test_database_files_are_private() {
    TempRoot temp;
    fs::create_directory(temp.store());
    fs::permissions(temp.store(), fs::perms{0755});
    const auto all_private = [&] {
        std::size_t files = 0;
        for (const auto& entry : fs::recursive_directory_iterator(temp.store())) {
            CHECK((entry.status().permissions() & fs::perms{0077}) == fs::perms::none);
            files += entry.is_regular_file();
        }
        CHECK(files >= 5); // The lock, the object and three database files.
    };
    const auto original = ::umask(0);
    {
        Store store(temp.store());
        put(store, "a", "content");
        all_private();
    }
    // A store made by an earlier version is corrected.
    fs::permissions(temp.store() / "store.db", fs::perms{0644});
    {
        Store store(temp.store());
        put(store, "b", "content");
        all_private();
    }
    ::umask(original);
}

void test_failed_synchronization_is_not_published() {
    TempRoot temp;
    std::vector<PublishStep> steps;
    std::vector<std::string> lines;
    Store store(temp.store(), {[&](PublishStep step) { steps.push_back(step); },
                               [&](std::string_view line) { lines.emplace_back(line); }});
    using Steps = std::vector<PublishStep>;
    for (const auto type : {mode_t{S_IFREG}, mode_t{S_IFDIR}}) {
        steps.clear();
        auto upload = begin(store, "a", 3);
        CHECK(!upload.write(bytes_of("abc")));
        unsyncable_type = type;
        CHECK(upload.publish(digest_of("abc")) == StoreError::failed);
        unsyncable_type = 0;
        CHECK((steps == (type == S_IFREG ? Steps{}
                                         : Steps{PublishStep::file_synced, PublishStep::renamed})));
        CHECK(open_error(store, "a") == StoreError::not_found);
        CHECK(object_files(temp.store()).empty());
    }
    CHECK((lines ==
           std::vector<std::string>{"synchronize an upload: Input/output error",
                                    "synchronize the object directory: Input/output error"}));
    put(store, "a", "fresh");
}

// Leaves name reserved by an uncertain commit, with the database working again.
void leave_uncertain(Store& store, const std::string& name) {
    auto upload = begin(store, name, 3);
    CHECK(!upload.write(bytes_of("abc")));
    wal_fault = WalFault::dead_after_sync;
    CHECK(upload.publish(digest_of("abc")) == StoreError::uncertain);
    repair_wal();
}

constexpr std::uint64_t database_reserve = 16 * 1024 * 1024; // Never given to uploads.

void test_written_bytes_are_no_longer_promised() {
    TempRoot temp;
    Store store(temp.store());
    fake_disk = true;
    fake_available = database_reserve + 200;
    auto first = begin(store, "first", 60);
    CHECK(begin_error(store, "second", 41) == StoreError::no_space);
    CHECK(!first.write(bytes_of(std::string(60, 'x'))));
    fake_available = database_reserve + 80;
    CHECK(begin_error(store, "second", 41) == StoreError::no_space);
    CHECK(!begin_error(store, "second", 40));
    fake_available = database_reserve - 1;
    CHECK(begin_error(store, "second", 0) == StoreError::no_space);
    fake_disk = false;
}

// The sizes of decision 023, in units instead of GiB.
void test_one_user_is_promised_half() {
    TempRoot temp;
    Store store(temp.store());
    fake_disk = true;
    fake_available = database_reserve + 40;
    CHECK(begin_error(store, "all", 21, "alice") == StoreError::no_space);
    std::vector<StagedUpload> alice;
    for (int i = 0; i < 4; ++i) {
        alice.push_back(begin(store, "a" + std::to_string(i), 5, "alice"));
    }
    CHECK(begin_error(store, "more", 1, "alice") == StoreError::no_space);
    CHECK(!begin_error(store, "empty", 0, "alice")); // Promises nothing.
    CHECK(begin_error(store, "b", 11, "bob") == StoreError::no_space);
    {
        const auto bob = begin(store, "b", 10, "bob");
        CHECK(begin_error(store, "more", 1, "bob") == StoreError::no_space);
        CHECK(begin_error(store, "c", 6, "carol") == StoreError::no_space);
        CHECK(!begin_error(store, "c", 5, "carol"));
    }
    alice.pop_back();
    CHECK(!begin_error(store, "more", 5, "alice")); // Given back.
    // Others can use the space up later, but an admitted upload goes on.
    fake_available = database_reserve;
    CHECK(!alice[0].write(bytes_of("12345")));
    CHECK(!alice[0].publish(digest_of("12345")));
    fake_disk = false;
}

void test_the_space_of_one_user_is_limited() {
    constexpr auto overhead = Store::file_overhead;
    TempRoot temp;
    std::uint64_t used = 0;
    {
        Store store(temp.store(), {}, 3 * overhead + 100);
        CHECK(begin_error(store, "large", 2 * overhead + 101) == StoreError::no_space);
        put(store, "a", std::string(60, 'x'));
        {
            auto upload = begin(store, "b", 40);
            CHECK(!upload.write(bytes_of(std::string(39, 'x')))); // Still counts, though written.
            CHECK(begin_error(store, "c", 1) == StoreError::no_space);
            CHECK(!begin_error(store, "c", 0));
            CHECK(!begin_error(store, "c", 1'000, "bob")); // Has a limit of their own.
        }
        CHECK(!begin_error(store, "b", 40)); // All of it is free again.
        put(store, "empty", "");
        put(store, "another", "");
        CHECK(begin_error(store, "last", 0) == StoreError::no_space); // Empty files count too.
        used = 3 * overhead + 60;
    }
    {
        Store store(temp.store(), {}, overhead); // Less than is there.
        CHECK(content_of(store, "a") == std::string(60, 'x'));
        CHECK(begin_error(store, "last", 0) == StoreError::no_space);
        const auto page = store.list("alice", {});
        CHECK(std::get<ListResult>(page).entries.size() == 3);
    }
    Store store(temp.store(), {}, used + overhead + 1);
    CHECK(begin_error(store, "last", 2) == StoreError::no_space);
    put(store, "last", "1");
}

void test_an_uncertain_upload_counts_until_settled() {
    TempRoot temp;
    Store store(temp.store(), {}, 2 * Store::file_overhead + 6);
    put(store, "before", "abc");
    auto upload = begin(store, "a", 3);
    CHECK(!upload.write(bytes_of("abc")));
    wal_fault = WalFault::dead_after_sync;
    CHECK(upload.publish(digest_of("abc")) == StoreError::uncertain);
    CHECK(begin_error(store, "b", 3) == StoreError::no_space); // The database still fails.
    CHECK(object_files(temp.store()).size() == 2);
    repair_wal();
    CHECK(!begin_error(store, "b", 3)); // The commit did not happen.
    CHECK(object_files(temp.store()).size() == 1);
}

// The record is visible while the upload is still uncertain. It counts once.
void test_a_visible_uncertain_upload_counts_once() {
    TempRoot temp;
    Store store(temp.store(), {}, 3 * Store::file_overhead + 9);
    put(store, "before", "abc");
    auto upload = begin(store, "a", 3);
    CHECK(!upload.write(bytes_of("abc")));
    wal_fault = WalFault::one_failed_sync_then_rebuild;
    database_sync_fails = true;
    CHECK(upload.publish(digest_of("abc")) == StoreError::uncertain);
    database_sync_fails = false;
    const auto page = store.list("alice", {});
    CHECK(std::get<ListResult>(page).entries.size() == 2);
    put(store, "b", "abc");
    CHECK(begin_error(store, "c", 0) == StoreError::no_space);
    CHECK(content_of(store, "a") == "abc");
}

// One upload settles all of them, whoever they belong to.
void test_any_upload_settles_all_uncertain_ones() {
    TempRoot temp;
    std::vector<std::string> lines;
    Store store(temp.store(), {.after_step = {},
                               .log = [&](std::string_view line) { lines.emplace_back(line); }});
    put(store, "before", "kept");
    std::vector<StagedUpload> uploads;
    for (const auto* name : {"a", "b", "c"}) {
        uploads.push_back(begin(store, name, 3));
        CHECK(!uploads.back().write(bytes_of("abc")));
    }
    wal_fault = WalFault::dead_after_sync;
    for (auto& upload : uploads) {
        CHECK(upload.publish(digest_of("abc")) == StoreError::uncertain);
    }
    const auto kept = object_files(temp.store()).size();
    CHECK(kept == 4);
    lines.clear();
    CHECK(begin_error(store, "d") == std::nullopt); // Still works, but settles nothing.
    CHECK(lines.size() == 1 && lines[0].starts_with("settle uncertain publications: "));
    CHECK(object_files(temp.store()).size() == kept);
    repair_wal();
    CHECK(std::holds_alternative<StagedUpload>(store.begin_upload("bob", Upload{"d", 0})));
    CHECK(object_files(temp.store()).size() == 1);
    put(store, "a", "second try");
}

// The published files were just counted when another upload is published. It must have been
// counted before.
void test_an_upload_published_during_admission_counts() {
    TempRoot temp;
    Store store(temp.store(), {}, Store::file_overhead + 3);
    auto upload = begin(store, "a", 3);
    CHECK(!upload.write(bytes_of("abc")));
    std::optional<StoreError> refused;
    hold_at_read_end = 2; // The first read looks for the name.
    std::thread admission([&] { refused = begin_error(store, "b", 0); });
    read_gate.wait(Gate::open);
    CHECK(!upload.publish(digest_of("abc")));
    read_gate = Gate::open;
    read_gate.notify_all();
    admission.join();
    CHECK(refused == StoreError::no_space);
}

// Either limit has room for one of them.
void test_racing_uploads_get_one_place(bool total) {
    TempRoot temp;
    Store store(temp.store(), {}, total ? std::optional(Store::file_overhead + 10) : std::nullopt);
    fake_disk = true;
    fake_available = database_reserve + (total ? 1'000 : 20);
    constexpr int threads_count = 8;
    for (int round = 0; round < 200; ++round) {
        std::vector<std::variant<StagedUpload, StoreError>> results;
        for (int i = 0; i < threads_count; ++i) {
            results.emplace_back(StoreError::failed);
        }
        std::barrier together(threads_count);
        {
            std::vector<std::jthread> threads;
            for (int i = 0; i < threads_count; ++i) {
                threads.emplace_back([&, i] {
                    together.arrive_and_wait();
                    results[static_cast<std::size_t>(i)] =
                        store.begin_upload("alice", Upload{std::to_string(i), 10});
                });
            }
        }
        CHECK(std::ranges::count_if(results, [](const auto& result) {
                  return std::holds_alternative<StagedUpload>(result);
              }) == 1);
    }
    fake_disk = false;
}

// An upload that is refused never makes another one fail.
void test_a_refused_upload_takes_nothing() {
    TempRoot temp;
    Store store(temp.store(), {}, 1'000'000);
    put(store, "published", "abc");
    std::atomic<bool> done = false;
    std::jthread large([&] {
        while (!done) {
            CHECK(begin_error(store, "large", 40'000'000) == StoreError::no_space);
            CHECK(begin_error(store, "published", 40'000'000) == StoreError::already_exists);
        }
    });
    for (int i = 0; i < 1'000; ++i) {
        CHECK(!begin_error(store, "small", 10));
    }
    done = true;
}

void test_racing_uploads_stay_within_the_limits() {
    constexpr auto overhead = Store::file_overhead;
    TempRoot temp;
    Store store(temp.store(), {}, 10 * (overhead + 100));
    std::atomic<int> published = 0;
    {
        std::vector<std::jthread> threads;
        for (int i = 0; i < 8; ++i) {
            threads.emplace_back([&, i] {
                for (int turn = 0; turn < 10; ++turn) {
                    const auto name = std::to_string(i) + "-" + std::to_string(turn);
                    auto result = store.begin_upload("alice", Upload{name, 100});
                    if (auto* upload = std::get_if<StagedUpload>(&result)) {
                        const std::string bytes(100, 'x');
                        CHECK(!upload->write(bytes_of(bytes)));
                        CHECK(!upload->publish(digest_of(bytes)));
                        ++published;
                    } else {
                        CHECK(std::get<StoreError>(result) == StoreError::no_space);
                    }
                }
            });
        }
    }
    CHECK(published <= 10);
    while (!begin_error(store, "rest" + std::to_string(published), 100)) {
        put(store, "rest" + std::to_string(published++), std::string(100, 'x'));
    }
    CHECK(published == 10);
}

void test_reported_failure_that_committed_is_a_success() {
    TempRoot temp;
    {
        Store store(temp.store());
        put(store, "before", "kept");
        auto upload = begin(store, "a", 3);
        CHECK(!upload.write(bytes_of("abc")));
        wal_fault = WalFault::one_failed_sync_then_rebuild;
        CHECK(!upload.publish(digest_of("abc")));
        CHECK(!rebuild_wal_index);
        CHECK(open(store, "a").info().revision_id == upload.revision_id());
        CHECK(begin_error(store, "a") == StoreError::already_exists);
    }
    Store store(temp.store());
    CHECK(content_of(store, "a") == "abc");
}

void test_recovered_commit_must_reach_the_database_file() {
    TempRoot temp;
    Store store(temp.store());
    put(store, "before", "kept");
    auto upload = begin(store, "a", 3);
    CHECK(!upload.write(bytes_of("abc")));
    // The record is visible again, but its frames were never synchronized. Without the
    // copy into the database file it is not durable, so it must not be acknowledged.
    wal_fault = WalFault::one_failed_sync_then_rebuild;
    database_sync_fails = true;
    CHECK(upload.publish(digest_of("abc")) == StoreError::uncertain);
    database_sync_fails = false;
    CHECK(begin_error(store, "a") == StoreError::already_exists);
    CHECK(content_of(store, "a") == "abc");
}

void test_reconciling_a_committed_upload_keeps_it() {
    TempRoot temp;
    Store store(temp.store());
    put(store, "before", "kept");
    leave_uncertain(store, "a");
    rebuild_wal_index = true;
    CHECK(begin_error(store, "a") == StoreError::already_exists);
    CHECK(!rebuild_wal_index);
    CHECK(content_of(store, "a") == "abc");
}

void test_racing_reconcilers_leave_one_owner() {
    TempRoot temp;
    Store store(temp.store());
    put(store, "before", "kept");
    leave_uncertain(store, "a");

    using Begun = std::variant<StagedUpload, StoreError>;
    std::vector<Begun> results;
    results.emplace_back(StoreError::failed);
    results.emplace_back(StoreError::failed);
    // The first settles the name while the second waits to do the same.
    wal_gate = Gate::armed;
    std::thread first([&] { results[0] = store.begin_upload("alice", Upload{"a", 0}); });
    wal_gate.wait(Gate::armed);
    std::atomic<pid_t> second_id = 0;
    std::thread second([&] {
        second_id = ::gettid();
        second_id.notify_all();
        results[1] = store.begin_upload("alice", Upload{"a", 0});
    });
    second_id.wait(0);
    // Nothing reports that a thread waits for a mutex, so ask the kernel whether it sleeps.
    // Being wrong here would only make the race less likely, never fail the test.
    const auto stat = "/proc/self/task/" + std::to_string(second_id) + "/stat";
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    for (bool asleep = false; !asleep && std::chrono::steady_clock::now() < deadline;) {
        std::string line;
        std::getline(std::ifstream(stat), line);
        asleep = line.find(") S ") != line.npos;
        std::this_thread::yield();
    }
    wal_gate = Gate::open;
    wal_gate.notify_all();
    first.join();
    second.join();

    const std::size_t winner = std::holds_alternative<StagedUpload>(results[0]) ? 0 : 1;
    CHECK(std::holds_alternative<StagedUpload>(results[winner]));
    const auto* loser = std::get_if<StoreError>(&results[1 - winner]);
    CHECK(loser && *loser == StoreError::name_busy);
    CHECK(!std::get<StagedUpload>(results[winner]).publish(digest_of("")));
}

void test_file_faults_are_not_published() {
    TempRoot temp;
    Store store(temp.store());
    {
        // The rename fails when the staging file has gone.
        auto upload = begin(store, "a", 3);
        CHECK(!upload.write(bytes_of("abc")));
        CHECK(object_files(temp.store()).size() == 1);
        fs::remove(object_files(temp.store())[0]);
        CHECK(upload.publish(digest_of("abc")) == StoreError::failed);
    }
    CHECK(::signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
    rlimit original{};
    CHECK(::getrlimit(RLIMIT_FSIZE, &original) == 0);
    for (const bool intact : {true, false}) {
        auto upload = begin(store, "a", 3000);
        const std::string content(1500, 'x');
        auto small = original;
        small.rlim_cur = 2000;
        CHECK(::setrlimit(RLIMIT_FSIZE, &small) == 0);
        CHECK(!upload.write(bytes_of(content)));
        CHECK(upload.write(bytes_of(content)) == StoreError::failed);
        CHECK(::setrlimit(RLIMIT_FSIZE, &original) == 0);
        // Decision 007: a digest mismatch hides the storage failure.
        CHECK(upload.publish(digest_of(intact ? content + content : content)) ==
              (intact ? StoreError::failed : StoreError::digest_mismatch));
    }
    CHECK(object_files(temp.store()).empty());
    put(store, "a", "fresh");
}

} // namespace

int main() {
    install_faulty_vfs();
    test_sha256_known_answers();
    test_round_trips_survive_reopening();
    test_creates_a_private_root();
    test_existing_name_is_kept();
    test_names_are_exact_bytes();
    test_one_racer_reserves_a_name();
    test_namespaces_do_not_compete();
    test_concurrent_publishers();
    test_abandoned_upload_frees_the_name();
    test_bad_digest_discards();
    test_wrong_length_is_not_published();
    test_space_is_promised_to_active_uploads();
    test_second_store_is_refused();
    test_damage_is_detectable();
    test_killed_publisher_recovers();
    test_recovery_keeps_what_it_cannot_explain();
    test_database_faults_stop_recovery();
    test_newer_formats_are_refused_untouched();
    test_list_pages_every_entry_once();
    test_exactly_one_full_page_has_no_cursor();
    test_list_orders_by_bytes();
    test_byte_limit_breaks_a_page();
    test_malformed_cursors();
    test_unlistable_names_are_refused();
    test_broken_objects_are_logged();
    test_failed_commit_is_definitive();
    test_uncertain_commit_keeps_the_name();
    test_uncertain_commit_can_survive_a_crash();
    test_failed_commit_stays_failed_after_a_crash();
    test_file_faults_are_not_published();
    test_lost_database_is_refused_untouched();
    test_interrupted_creation_can_be_repeated();
    test_failed_creation_can_be_repeated();
    test_recovery_frees_a_full_disk();
    test_failed_settlement_keeps_orphans();
    test_files_of_lost_commits_are_kept();
    test_files_that_cannot_be_moved_stay();
    test_unreadable_lost_files_do_not_stop_the_store();
    test_returning_files_are_synchronized();
    test_a_second_copy_is_no_failure();
    test_lost_database_with_only_lost_files_is_refused();
    test_interrupted_recovery_keeps_every_file();
    test_damaged_index_stops_recovery();
    test_database_files_are_private();
    test_failed_synchronization_is_not_published();
    test_written_bytes_are_no_longer_promised();
    test_one_user_is_promised_half();
    test_the_space_of_one_user_is_limited();
    test_an_uncertain_upload_counts_until_settled();
    test_a_visible_uncertain_upload_counts_once();
    test_any_upload_settles_all_uncertain_ones();
    test_an_upload_published_during_admission_counts();
    test_racing_uploads_get_one_place(false);
    test_racing_uploads_get_one_place(true);
    test_a_refused_upload_takes_nothing();
    test_racing_uploads_stay_within_the_limits();
    test_reported_failure_that_committed_is_a_success();
    test_recovered_commit_must_reach_the_database_file();
    test_reconciling_a_committed_upload_keeps_it();
    test_racing_reconcilers_leave_one_owner();
}
