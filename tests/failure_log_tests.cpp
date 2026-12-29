#include "check.hpp"

#include "../apps/failure_log.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <optional>
#include <string>
#include <thread>

#include <fcntl.h>
#include <pty.h>
#include <unistd.h>

namespace {

struct Channel {
    Channel() = default;
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;
    ~Channel() {
        ::close(reader);
        ::close(writer);
    }

    // Leaves no room for even one more byte.
    void fill() const {
        CHECK(::fcntl(writer, F_SETFL, O_NONBLOCK) == 0);
        const std::string filler(4096, 'x');
        for (std::size_t size = filler.size(); size > 0; size /= 2) {
            while (::write(writer, filler.data(), size) > 0) {}
        }
        CHECK(::fcntl(writer, F_SETFL, 0) == 0);
    }

    // Everything written so far.
    std::string drain() const {
        CHECK(::fcntl(reader, F_SETFL, O_NONBLOCK) == 0);
        std::string all;
        std::array<char, 4096> bytes;
        ssize_t count;
        while ((count = ::read(reader, bytes.data(), bytes.size())) > 0) {
            all.append(bytes.data(), static_cast<std::size_t>(count));
        }
        return all;
    }

    int reader = -1;
    int writer = -1;
};

struct Pipe : Channel {
    Pipe() {
        std::array<int, 2> ends{};
        CHECK(::pipe2(ends.data(), O_CLOEXEC) == 0);
        reader = ends[0];
        writer = ends[1];
    }
};

struct Terminal : Channel {
    Terminal() { CHECK(::openpty(&reader, &writer, nullptr, nullptr, nullptr) == 0); }
};

void a_line_has_a_time() {
    const Pipe pipe;
    std::optional<FailureLog> log(pipe.writer);
    log->write("open object: gone");
    log.reset(); // Waits for the line.
    const auto text = pipe.drain();
    CHECK(text.size() == 20 + sizeof " tcli-server: open object: gone");
    CHECK(text[10] == 'T' && text[19] == 'Z');
    CHECK(text.ends_with(" tcli-server: open object: gone\n"));
}

void lines_are_limited_and_the_rest_is_counted() {
    const Pipe pipe;
    std::optional<FailureLog> log(pipe.writer);
    for (std::size_t i = 0; i < FailureLog::lines_per_minute + 7; ++i) {
        log->write("again");
    }
    log.reset();
    const auto text = pipe.drain();
    CHECK(std::ranges::count(text, '\n') == FailureLog::lines_per_minute + 1);
    CHECK(text.ends_with(" tcli-server: 7 earlier failures were not logged\n"));
}

void a_nonblocking_descriptor_loses_nothing() {
    const Pipe pipe;
    pipe.fill();
    CHECK(::fcntl(pipe.writer, F_SETFL, O_NONBLOCK) == 0);
    std::optional<FailureLog> log(pipe.writer);
    log->write("first");
    log->write("second");
    std::this_thread::sleep_for(std::chrono::milliseconds(100)); // The thread meets a full pipe.
    auto text = pipe.drain();                                    // May already hold a line.
    log.reset();
    text += pipe.drain();
    CHECK(std::ranges::count(text, '\n') == 2);
    CHECK(text.find(" first\n") != std::string::npos && text.ends_with(" second\n"));
}

void a_stalled_reader_is_not_waited_for(const Channel& channel) {
    channel.fill();
    const auto start = std::chrono::steady_clock::now();
    {
        FailureLog log(channel.writer);
        for (std::size_t i = 0; i < 3 * FailureLog::lines_per_minute; ++i) {
            log.write("again");
        }
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500));
    }
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
}

} // namespace

int main() {
    signal(SIGPIPE, SIG_IGN); // As in the server. A stalled thread may see its reader go.
    a_line_has_a_time();
    lines_are_limited_and_the_rest_is_counted();
    a_nonblocking_descriptor_loses_nothing();
    // Never closed, because the stalled threads use them until the process ends.
    static const auto& pipe = *new Pipe;
    static const auto& terminal = *new Terminal;
    a_stalled_reader_is_not_waited_for(pipe);
    a_stalled_reader_is_not_waited_for(terminal);
}
