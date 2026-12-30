#include "certificates.hpp"
#include "check.hpp"

#include <tcli/file_descriptor.hpp>
#include <tcli/protocol.hpp>
#include <tcli/tls_transport.hpp>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

// The real client program against a server that does what the real one never would.

namespace {

using namespace tcli;
using namespace std::literals;
namespace fs = std::filesystem;

struct Directory {
    fs::path path;
    Directory() {
        auto name = (fs::temp_directory_path() / "tcli-program-XXXXXX").string();
        CHECK(mkdtemp(name.data()) != nullptr);
        path = name;
    }
    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;
    ~Directory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

std::string frame(const Message& message) {
    return std::get<std::string>(encode(message));
}

class Peer {
public:
    explicit Peer(std::unique_ptr<Transport> transport) : transport_(std::move(transport)) {}

    void write(std::string_view bytes) {
        while (!bytes.empty()) {
            const auto result = transport_->write(std::as_bytes(std::span(bytes)));
            bytes.remove_prefix(result.bytes);
            wait_after(result.status);
        }
    }
    void reply(const Message& message) { write(frame(message)); }

    std::string take(std::size_t size) {
        std::string bytes(size, '\0');
        for (std::size_t taken = 0; taken < size;) {
            const auto rest = std::as_writable_bytes(std::span(bytes)).subspan(taken);
            const auto result = transport_->read(rest);
            taken += result.bytes;
            wait_after(result.status);
        }
        return bytes;
    }

    Message expect() {
        while (true) {
            const auto result = decoder_.feed(take(1));
            if (const auto* message = std::get_if<Message>(&result.outcome)) {
                return *message;
            }
            CHECK(std::holds_alternative<NeedMore>(result.outcome));
        }
    }

    void log_in() {
        CHECK(std::holds_alternative<Auth>(expect()));
        reply(Success{});
    }

private:
    void wait_after(IoStatus status) const {
        CHECK(status != IoStatus::closed && status != IoStatus::failed);
        if (status != IoStatus::ok) {
            const short events = status == IoStatus::want_read ? POLLIN : POLLOUT;
            pollfd wait{transport_->fd(), events, 0};
            CHECK(poll(&wait, 1, 10'000) == 1);
        }
    }

    std::unique_ptr<Transport> transport_;
    Decoder decoder_;
};

class ScriptedServer {
public:
    ScriptedServer() {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof address;
        CHECK(bind(listener_.get(), reinterpret_cast<sockaddr*>(&address), length) == 0);
        CHECK(listen(listener_.get(), 8) == 0);
        CHECK(getsockname(listener_.get(), reinterpret_cast<sockaddr*>(&address), &length) == 0);
        port_ = ntohs(address.sin_port);
    }

    [[nodiscard]] Peer accept() const {
        pollfd wait{listener_.get(), POLLIN, 0};
        CHECK(poll(&wait, 1, 10'000) == 1);
        const int socket = accept4(listener_.get(), nullptr, nullptr, SOCK_CLOEXEC);
        CHECK(socket >= 0);
        return Peer(tls_.accept(socket));
    }
    [[nodiscard]] std::string port() const { return std::to_string(port_); }
    [[nodiscard]] const Directory& directory() const { return directory_; }
    [[nodiscard]] const fs::path& authority() const { return authority_.file(); }

private:
    Directory directory_;
    test::Authority authority_{directory_.path};
    test::CertificateFiles files_ = authority_.issue({.names = "IP:127.0.0.1"});
    TlsServer tls_{files_.chain, files_.key};
    FileDescriptor listener_{socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    int port_ = 0;
};

std::string client_program;
std::string interrupted_program; // The client with tests/support/interrupt_at_end.cpp.

struct Setup {
    int closed = -1;     // A standard descriptor that the client starts without.
    fs::path input = {}; // Read instead of the commands.
    std::string program = client_program;
};

// A running client that reads the given commands. Its two outputs share one file.
class Program {
public:
    Program(const ScriptedServer& server, std::string_view commands, const Setup& setup = {})
        : output_(server.directory().path / "output") {
        auto input = setup.input;
        if (input.empty()) {
            input = server.directory().path / "input";
            std::ofstream(input) << commands;
        }
        posix_spawn_file_actions_t files;
        CHECK(posix_spawn_file_actions_init(&files) == 0);
        CHECK(posix_spawn_file_actions_addopen(&files, 0, input.c_str(), O_RDONLY, 0) == 0);
        CHECK(posix_spawn_file_actions_addopen(&files, 1, output_.c_str(),
                                               O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0600) == 0);
        CHECK(posix_spawn_file_actions_adddup2(&files, 1, 2) == 0);
        if (setup.closed >= 0) {
            CHECK(posix_spawn_file_actions_addclose(&files, setup.closed) == 0);
        }
        std::vector<std::string> arguments = {setup.program, "--ca", server.authority(),
                                              "127.0.0.1", server.port()};
        std::vector<char*> raw;
        for (auto& argument : arguments) {
            raw.push_back(argument.data());
        }
        raw.push_back(nullptr);
        CHECK(posix_spawn(&id_, raw[0], &files, nullptr, raw.data(), environ) == 0);
        posix_spawn_file_actions_destroy(&files);
    }
    Program(const Program&) = delete;
    Program& operator=(const Program&) = delete;
    ~Program() { CHECK(id_ == 0); }

    // Everything it printed, once it has ended.
    std::string finish() {
        int status = 0;
        pid_t ended = 0;
        for (int i = 0; i < 1'000 && ended == 0; ++i) {
            ended = waitpid(id_, &status, WNOHANG);
            std::this_thread::sleep_for(10ms);
        }
        if (ended == 0) {
            kill(id_, SIGKILL);
        }
        CHECK(ended == id_);
        id_ = 0;
        CHECK(WIFEXITED(status));
        exit_status_ = WEXITSTATUS(status);
        std::ifstream file(output_, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), {}};
    }

    // How it ended, after finish.
    [[nodiscard]] int exit_status() const { return exit_status_; }
    void send(int signal) const { CHECK(kill(id_, signal) == 0); }

private:
    fs::path output_;
    pid_t id_ = 0;
    int exit_status_ = -1;
};

// Without these a terminal shows the text and does nothing else.
bool controls_a_terminal(std::string_view text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto byte = static_cast<unsigned char>(text[i]);
        const auto next = i + 1 < text.size() ? static_cast<unsigned char>(text[i + 1]) : 0;
        const bool c1 = byte == 0xc2 && next >= 0x80 && next <= 0x9f; // As UTF-8 encodes it.
        if ((byte < 32 && byte != '\n' && byte != '\t') || byte == 127 || c1) {
            return true;
        }
    }
    return false;
}

void a_server_cannot_control_the_terminal() {
    // Set the title, clear the screen with a one-character CSI, and delete.
    const auto hostile = "\x1b]0;owned\x07 \xc2\x9b"
                         "2J \x7f caf\xc3\xa9"s;
    CHECK(controls_a_terminal(hostile));
    const ScriptedServer server;
    Program client(server, "list\ndownload a\nlist\n");
    {
        auto peer = server.accept();
        peer.log_in();
        CHECK(std::holds_alternative<List>(peer.expect()));
        peer.reply(ErrorReply{hostile, hostile});
        CHECK(std::holds_alternative<Download>(peer.expect()));
        peer.reply(ErrorReply{hostile, hostile});
        CHECK(std::holds_alternative<List>(peer.expect()));
    }
    const auto output = client.finish();
    CHECK(output.find("caf\xc3\xa9") != output.npos); // Harmless text stays readable.
    CHECK(!controls_a_terminal(output));

    Program refused(server, "list\n");
    {
        auto peer = server.accept();
        CHECK(std::holds_alternative<Auth>(peer.expect()));
        peer.reply(ErrorReply{hostile, hostile});
    }
    const auto reason = refused.finish();
    CHECK(reason.find("caf\xc3\xa9") != reason.npos);
    CHECK(!controls_a_terminal(reason));
}

// The protocol allows these in a revision ID. Every place that shows one has to escape it.
void a_revision_cannot_control_the_terminal() {
    const auto hostile = "\x1b]0;owned\x07 \x7f shown"s;
    const ScriptedServer server;
    const auto source = server.directory().path / "report";
    std::ofstream(source) << "abc";
    const auto upload = "upload " + source.string();
    Program client(server, upload + " a\nlist\n" + upload + " b\n");
    {
        auto peer = server.accept();
        peer.log_in();
        CHECK(std::holds_alternative<Upload>(peer.expect()));
        peer.reply(Ready{hostile});
        (void)peer.take(3 + 32);
        peer.reply(Success{hostile});
        CHECK(std::holds_alternative<List>(peer.expect()));
        peer.reply(ListResult{{{"a", 3, hostile}}});
        CHECK(std::holds_alternative<Upload>(peer.expect()));
        peer.reply(Ready{hostile});
        (void)peer.take(3 + 32);
    } // The second upload stays unknown, which the client also says when it ends.
    const auto output = client.finish();
    std::size_t shown = 0;
    for (auto at = output.find("shown"); at != output.npos; at = output.find("shown", at + 1)) {
        ++shown;
    }
    CHECK(shown == 4);
    CHECK(!controls_a_terminal(output));
}

// Decision 004. Somebody else's file with the same name and size confirms nothing.
void only_its_revision_confirms_an_unknown_upload() {
    const ScriptedServer server;
    const auto source = server.directory().path / "report";
    std::ofstream(source) << "abc";
    const auto output_when_listed = [&](const std::string& revision) {
        Program client(server, "upload " + source.string() + "\nlist\n");
        {
            auto peer = server.accept();
            peer.log_in();
            CHECK((peer.expect() == Message{Upload{"report", 3}}));
            peer.reply(Ready{"mine"});
            (void)peer.take(3 + 32);
        } // The result never arrives.
        auto peer = server.accept();
        peer.log_in();
        CHECK(std::holds_alternative<List>(peer.expect()));
        peer.reply(ListResult{{{"report", 3, revision}}});
        return client.finish();
    };
    const auto confirms = [](const std::string& output) {
        return output.find("Confirmed: report") != output.npos;
    };
    const auto stays_unknown = [](const std::string& output) {
        return output.find("Still unknown: report") != output.npos;
    };
    const auto other = output_when_listed("another");
    CHECK(!confirms(other) && stays_unknown(other));
    const auto own = output_when_listed("mine");
    CHECK(confirms(own) && !stays_unknown(own));
}

// A socket or an eventfd would otherwise take the number and receive the messages.
void missing_standard_descriptors_are_harmless() {
    const ScriptedServer server;
    const auto run = [&](int closed) {
        Program client(server, "list\nlist\n", {.closed = closed});
        auto peer = server.accept();
        peer.log_in();
        if (closed == STDOUT_FILENO) {
            CHECK(std::holds_alternative<List>(peer.expect()));
            // Cannot be shown. The line has 8 bytes, which an eventfd in this place would accept.
            peer.reply(ListResult{{{"ab", 3, "r1"}}});
        } else if (closed == STDERR_FILENO) {
            CHECK(std::holds_alternative<List>(peer.expect()));
            peer.reply(ErrorReply{"NOT_FOUND"});
            CHECK(std::holds_alternative<List>(peer.expect())); // The message cancelled nothing.
            peer.reply(ListResult{});
        }
        (void)client.finish();
        return client.exit_status();
    };
    CHECK(run(STDIN_FILENO) == 1);
    CHECK(run(STDOUT_FILENO) == 1);
    CHECK(run(STDERR_FILENO) == 1);
}

void unreadable_input_is_a_failure() {
    const ScriptedServer server;
    const auto status_with = [&](const Setup& setup) {
        Program client(server, "", setup);
        server.accept().log_in();
        const auto output = client.finish();
        CHECK((output.find("standard input") != output.npos) == !setup.input.empty());
        return client.exit_status();
    };
    CHECK(status_with({.input = server.directory().path}) == 1); // Reading a directory fails.
    CHECK(status_with({}) == 0);
}

// Otherwise a script would take the interrupted commands for a success.
void an_interrupt_at_the_end_of_the_input_counts() {
    const ScriptedServer server;
    Program client(server, "list\n", {.program = interrupted_program});
    auto peer = server.accept();
    peer.log_in();
    CHECK(std::holds_alternative<List>(peer.expect()));
    peer.reply(ListResult{});
    (void)client.finish();
    CHECK(client.exit_status() == 128 + SIGINT);
}

// nohup ignores SIGHUP before it starts a program.
void an_ignored_hangup_stays_ignored() {
    const ScriptedServer server;
    const auto status_after = [&](int signal, bool goes_on) {
        Program client(server, "list\nlist\n");
        auto peer = server.accept();
        peer.log_in();
        CHECK(std::holds_alternative<List>(peer.expect()));
        client.send(signal);
        if (goes_on) {
            std::this_thread::sleep_for(100ms); // Time for a wrong reaction.
            peer.reply(ListResult{});
            CHECK(std::holds_alternative<List>(peer.expect()));
            peer.reply(ListResult{});
        }
        (void)client.finish();
        return client.exit_status();
    };
    CHECK(std::signal(SIGHUP, SIG_DFL) != SIG_ERR); // The tests may run under nohup themselves.
    CHECK(status_after(SIGHUP, false) == 128 + SIGHUP);
    CHECK(std::signal(SIGHUP, SIG_IGN) != SIG_ERR);
    CHECK(status_after(SIGHUP, true) == 0);
    CHECK(status_after(SIGTERM, false) == 128 + SIGTERM);
    CHECK(std::signal(SIGHUP, SIG_DFL) != SIG_ERR);
}

} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 3);
    client_program = argv[1];
    interrupted_program = argv[2];
    CHECK(setenv("TCLI_TOKEN", "synthetic", 1) == 0);
    a_server_cannot_control_the_terminal();
    a_revision_cannot_control_the_terminal();
    only_its_revision_confirms_an_unknown_upload();
    missing_standard_descriptors_are_harmless();
    unreadable_input_is_a_failure();
    an_interrupt_at_the_end_of_the_input_counts();
    an_ignored_hangup_stays_ignored();
}
