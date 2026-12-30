#include "connect.hpp"
#include "port.hpp"
#include "standard_descriptors.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <poll.h>
#include <sys/eventfd.h>
#include <termios.h>
#include <unistd.h>

#include <tcli/client.hpp>
#include <tcli/tls_transport.hpp>

namespace {

using namespace tcli;
using Clock = std::chrono::steady_clock;

constexpr std::string_view usage =
    "Usage: tcli [--ca FILE] [--token-file FILE] [--timeout SECONDS] HOST [PORT]\n"
    "\n"
    "Connects over TLS and reads commands from standard input. PORT defaults to 7443.\n"
    "The token comes from --token-file, or TCLI_TOKEN, or a prompt.\n"
    "--ca trusts only the certificate authorities in FILE instead of the system's.\n";

constexpr std::string_view commands =
    "  list                      show your files\n"
    "  upload FILE [NAME]        send a file, named after FILE unless NAME is given\n"
    "  download NAME [FILE]      fetch a file, into the current directory unless FILE is given\n"
    "  help                      show this text\n"
    "  quit                      leave\n"
    "Quote names that contain spaces. Ctrl-C cancels a running command.\n";

int interrupt_fd = -1;
volatile std::sig_atomic_t quit_signal = 0; // Set by a signal that ends the program.

// Every signal cancels what is running, so that a temporary file is removed and the
// terminal shows typed text again before the program ends.
void on_signal(int number) {
    const int saved = errno;
    if (number != SIGINT) {
        quit_signal = number;
    }
    (void)eventfd_write(interrupt_fd, 1);
    errno = saved;
}

bool take_interrupt() {
    eventfd_t count = 0;
    return eventfd_read(interrupt_fd, &count) == 0;
}

// Text from the server must not reach the terminal as control sequences.
std::string printable(std::string_view text) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string shown;
    const auto escape = [&](unsigned char byte) {
        shown += "\\x";
        shown += digits[byte >> 4];
        shown += digits[byte & 0xf];
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto byte = static_cast<unsigned char>(text[i]);
        const auto next = i + 1 < text.size() ? static_cast<unsigned char>(text[i + 1]) : 0;
        if (byte == 0xc2 && next >= 0x80 && next <= 0x9f) { // A C1 control in UTF-8.
            escape(byte);
            escape(static_cast<unsigned char>(next));
            ++i;
        } else if (byte < 32 || byte == 127) {
            escape(byte);
        } else {
            shown += text[i];
        }
    }
    return shown;
}

struct Options {
    std::optional<std::filesystem::path> ca_file;
    std::optional<std::filesystem::path> token_file;
    std::chrono::seconds timeout{60};
    std::string host;
    std::string port = "7443";
};

struct UsageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

Options parse_options(const std::vector<std::string>& arguments) {
    Options options;
    std::vector<std::string> places;
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const auto& argument = arguments[i];
        const auto value = [&]() -> const std::string& {
            if (++i == arguments.size()) {
                throw UsageError(argument + " needs a value");
            }
            return arguments[i];
        };
        if (argument == "--ca") {
            options.ca_file = value();
        } else if (argument == "--token-file") {
            options.token_file = value();
        } else if (argument == "--timeout") {
            const auto& text = value();
            if (text.empty() || text.size() > 6 ||
                text.find_first_not_of("0123456789") != text.npos || std::stoi(text) == 0) {
                throw UsageError("--timeout needs a positive number of seconds");
            }
            options.timeout = std::chrono::seconds(std::stoi(text));
        } else if (argument.starts_with("-")) {
            throw UsageError("unknown option " + argument);
        } else {
            places.push_back(argument);
        }
    }
    if (places.empty() || places.size() > 2) {
        throw UsageError("give a HOST and optionally a PORT");
    }
    options.host = places[0];
    if (places.size() == 2) {
        options.port = places[1];
        if (parse_port(options.port).value_or(0) == 0) {
            throw UsageError("PORT is a number from 1 to 65535");
        }
    }
    return options;
}

// Reads lines without blocking an interrupt and without a second buffer to lose input in.
class LineReader {
public:
    enum class Status { line, end, interrupted, failed };

    Status next(std::string& line) {
        while (true) {
            if (const auto end = buffer_.find('\n'); end != buffer_.npos) {
                line = buffer_.substr(0, end);
                buffer_.erase(0, end + 1);
                return Status::line;
            }
            pollfd watched[] = {{STDIN_FILENO, POLLIN, 0}, {interrupt_fd, POLLIN, 0}};
            if (poll(watched, 2, -1) < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return Status::failed;
            }
            if (watched[1].revents != 0) {
                (void)take_interrupt();
                return Status::interrupted;
            }
            std::array<char, 4096> bytes;
            const auto count = ::read(STDIN_FILENO, bytes.data(), bytes.size());
            if (count < 0) {
                if (errno == EINTR || errno == EAGAIN) {
                    continue;
                }
                return Status::failed; // An incomplete last line is not run.
            }
            if (count == 0) {
                if (buffer_.empty()) {
                    return Status::end;
                }
                line = std::exchange(buffer_, {});
                return Status::line;
            }
            buffer_.append(bytes.data(), static_cast<std::size_t>(count));
        }
    }

private:
    std::string buffer_;
};

class HiddenInput {
public:
    HiddenInput() {
        bool hidden = tcgetattr(STDIN_FILENO, &saved_) == 0;
        if (hidden) {
            termios quiet = saved_;
            quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
            hidden = tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet) == 0;
        }
        if (!hidden) {
            throw std::runtime_error("cannot hide the token while it is typed");
        }
    }
    HiddenInput(const HiddenInput&) = delete;
    HiddenInput& operator=(const HiddenInput&) = delete;
    ~HiddenInput() { tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_); }

private:
    termios saved_{};
};

std::string read_token(const Options& options, LineReader& input, bool interactive) {
    std::string token;
    if (options.token_file) {
        std::ifstream file(*options.token_file);
        if (!std::getline(file, token)) {
            throw std::runtime_error("cannot read a token from " + options.token_file->string());
        }
    } else if (const char* variable = std::getenv("TCLI_TOKEN")) {
        token = variable;
    } else if (interactive) {
        std::cout << "Token: " << std::flush;
        const HiddenInput hidden;
        const auto status = input.next(token);
        std::cout << '\n';
        if (status != LineReader::Status::line) {
            throw std::runtime_error("no token given");
        }
    } else {
        throw std::runtime_error("no token: use --token-file or TCLI_TOKEN");
    }
    while (!token.empty() && (token.back() == '\r' || token.back() == ' ')) {
        token.pop_back();
    }
    if (token.empty()) {
        throw std::runtime_error("the token is empty");
    }
    return token;
}

// Split into words. Single or double quotes group a word, a backslash takes the next
// character literally except inside single quotes. Nothing if a quote is left open.
std::optional<std::vector<std::string>> split(std::string_view line) {
    std::vector<std::string> words;
    std::optional<std::string> word;
    const auto append = [&word](char c) {
        if (!word) {
            word.emplace();
        }
        *word += c;
    };
    char quote = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '\\' && quote != '\'') {
            if (++i == line.size()) {
                return std::nullopt;
            }
            append(line[i]);
        } else if (quote != 0) {
            if (c == quote) {
                quote = 0;
            } else {
                append(c);
            }
        } else if (c == '"' || c == '\'') {
            quote = c;
            if (!word) {
                word.emplace(); // Even if nothing follows, as in "".
            }
        } else if (c == ' ' || c == '\t' || c == '\r') {
            if (word) {
                words.push_back(*std::exchange(word, std::nullopt));
            }
        } else {
            append(c);
        }
    }
    if (quote != 0) {
        return std::nullopt;
    }
    if (word) {
        words.push_back(std::move(*word));
    }
    return words;
}

class Session {
public:
    Session(Options options, std::string token)
        : options_(std::move(options)), token_(std::move(token)), tls_(options_.ca_file) {}

    // Throws std::runtime_error with a printable reason.
    void connect() {
        const auto deadline = Clock::now() + options_.timeout;
        auto transport =
            tls_.connect(connect_to(options_.host, options_.port, deadline, interrupt_fd).release(),
                         options_.host);
        // Handshake here instead of in Client, to be able to say why it failed.
        for (auto status = transport->handshake(); status != IoStatus::ok;
             status = transport->handshake()) {
            if (status == IoStatus::closed || status == IoStatus::failed) {
                throw std::runtime_error("TLS: " + std::string(transport->failure()));
            }
            const auto events =
                static_cast<short>(status == IoStatus::want_read ? POLLIN : POLLOUT);
            if (!wait_until_ready(transport->fd(), events, deadline, interrupt_fd)) {
                throw std::runtime_error("TLS: timed out");
            }
        }
        auto client = std::make_unique<Client>(
            std::move(transport),
            ClientOptions{.timeout = options_.timeout, .cancel_fd = interrupt_fd});
        if (const auto error = client->login(token_)) {
            throw std::runtime_error("login: " + printable(error->code));
        }
        client_ = std::move(client);
    }

    // Whether the command succeeded.
    bool run(const std::vector<std::string>& words) {
        const auto& command = words.front();
        const auto arguments = words.size() - 1;
        const bool known =
            (command == "list" && arguments == 0) ||
            ((command == "upload" || command == "download") && (arguments == 1 || arguments == 2));
        if (!known) {
            std::cerr << "Not a command, or the wrong number of arguments. Try help.\n";
            return false;
        }
        if (!client_ || !client_->ready()) {
            client_.reset();
            connect();
        }
        if (command == "list") {
            return list();
        }
        if (command == "upload") {
            const std::filesystem::path source = words[1];
            return upload(source, arguments == 2 ? words[2] : source.filename().string());
        }
        return download(words[1], arguments == 2 ? words[2] : words[1]);
    }

    void leave() {
        if (client_) {
            client_->disconnect();
        }
        for (const auto& [name, revision] : unknown_) {
            std::cerr << "Still unknown: " << printable(name) << ", revision "
                      << printable(revision) << '\n';
        }
    }

private:
    bool list() {
        auto reply = client_->list_all();
        if (const auto* error = std::get_if<ClientError>(&reply)) {
            return failed(error->code);
        }
        const auto& files = std::get<std::vector<FileInfo>>(reply);
        for (const auto& file : files) {
            std::cout << file.file_size << '\t' << printable(file.revision_id) << '\t'
                      << printable(file.filename) << '\n';
        }
        // Only a matching revision settles an unknown upload. Absence proves nothing.
        std::erase_if(unknown_, [&](const auto& upload) {
            const bool published = std::ranges::any_of(files, [&](const FileInfo& file) {
                return file.filename == upload.first && file.revision_id == upload.second;
            });
            if (published) {
                std::cout << "Confirmed: " << printable(upload.first) << " was published.\n";
            }
            return published;
        });
        return true;
    }

    bool upload(const std::filesystem::path& source, const std::string& name) {
        const auto outcome = client_->upload(source, name);
        switch (outcome.kind) {
        case UploadOutcome::published:
            std::cout << "Uploaded " << printable(name) << ", revision "
                      << printable(outcome.revision_id) << '\n';
            return true;
        case UploadOutcome::rejected:
        case UploadOutcome::failed_before_submission:
            return failed(outcome.code);
        case UploadOutcome::unknown:
            break;
        }
        unknown_.emplace_back(name, outcome.revision_id);
        std::cerr << "Unknown outcome (" << printable(outcome.code) << "): " << printable(name)
                  << " may have been published as revision " << printable(outcome.revision_id)
                  << ".\nRun list to check. It is not sent again automatically.\n";
        return false;
    }

    bool download(const std::string& name, const std::filesystem::path& destination) {
        const auto outcome = client_->download(name, destination);
        if (!outcome.leftover.empty()) {
            std::cerr << "Cannot remove the temporary file " << printable(outcome.leftover.string())
                      << ". It is safe to delete.\n";
        }
        if (outcome.kind != DownloadOutcome::saved) {
            return failed(outcome.code);
        }
        std::cout << "Saved " << printable(destination.string()) << ", " << outcome.info->file_size
                  << " bytes\n";
        return true;
    }

    bool failed(std::string_view code) {
        std::cerr << "Failed: " << printable(code) << '\n';
        if (code == "FORBIDDEN") {
            client_->disconnect(); // The user was revoked, and the server closes the session.
        }
        if (!client_->ready()) {
            std::cerr << "The connection is closed. The next command opens a new one.\n";
        }
        return false;
    }

    Options options_;
    std::string token_;
    TlsClient tls_;
    std::unique_ptr<Client> client_;
    std::vector<std::pair<std::string, std::string>> unknown_; // Name and revision ID.
};

void install_signal_handlers() {
    interrupt_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (interrupt_fd < 0) {
        throw std::system_error(errno, std::generic_category(), "eventfd");
    }
    struct sigaction action{};
    action.sa_handler = on_signal;
    for (const int number : {SIGINT, SIGTERM, SIGHUP, SIGQUIT}) {
        // nohup ignores a hangup, which has to stay ignored. Shells ignore SIGINT in every
        // background job of a script, so that says nothing.
        struct sigaction inherited{};
        sigaction(number, nullptr, &inherited);
        if (number != SIGHUP || inherited.sa_handler != SIG_IGN) {
            sigaction(number, &action, nullptr);
        }
    }
    signal(SIGPIPE, SIG_IGN); // Report a closed output like any other failed one.
}

enum class Next { succeeded, failed, quit };

Next execute(Session& session, std::string_view line) {
    const auto words = split(line);
    if (!words) {
        std::cerr << "A quote or backslash is unfinished.\n";
        return Next::failed;
    }
    if (words->empty()) {
        return Next::succeeded;
    }
    if (words->front() == "quit" || words->front() == "exit") {
        return Next::quit;
    }
    if (words->front() == "help") {
        std::cout << commands;
        return Next::succeeded;
    }
    try {
        return session.run(*words) ? Next::succeeded : Next::failed;
    } catch (const std::exception& error) {
        std::cerr << "Failed: " << error.what() << '\n';
        return Next::failed;
    }
}

// Runs commands until the input ends, and returns the exit status. Ctrl-C ends the program
// only if nobody is there to type the next command. Any other signal always does.
int run_commands(Session& session, LineReader& input, bool interactive) {
    int status = 0;
    std::string line;
    while (true) {
        if (interactive) {
            std::cout << "tcli> ";
        }
        if (!std::cout.flush()) {
            return 1; // main reports it.
        }
        const auto read = input.next(line);
        if (quit_signal != 0) {
            return 128 + quit_signal;
        }
        if (read == LineReader::Status::interrupted) {
            std::cout << '\n';
            if (!interactive) {
                return 128 + SIGINT;
            }
            continue;
        }
        if (read == LineReader::Status::failed) {
            std::cerr << "Cannot read commands from standard input.\n";
            return 1;
        }
        if (read == LineReader::Status::end) {
            // Ctrl-C also ends the program that writes the commands, whose end can be seen first.
            if (!interactive && take_interrupt()) {
                return 128 + (quit_signal != 0 ? quit_signal : SIGINT);
            }
            return status;
        }
        const auto next = execute(session, line);
        if (next == Next::quit) {
            return status;
        }
        if (next == Next::failed) {
            status = 1;
        }
        // The interrupt was for that command, not for the next one.
        if (take_interrupt() && (!interactive || quit_signal != 0)) {
            return 128 + (quit_signal != 0 ? quit_signal : SIGINT);
        }
    }
}

int run(const std::vector<std::string>& arguments) {
    const auto options = parse_options(arguments);
    install_signal_handlers();
    const bool interactive = isatty(STDIN_FILENO) == 1;
    LineReader input;
    Session session(options, read_token(options, input, interactive));
    session.connect();
    if (interactive) {
        std::cout << "Connected to " << options.host << ". Type help for the commands.\n";
    }
    const int status = run_commands(session, input, interactive);
    session.leave();
    return status;
}

} // namespace

int main(int argc, char** argv) {
    if (!occupy_standard_descriptors()) {
        return 1;
    }
    const std::vector<std::string> arguments(argv + 1, argv + argc);
    if (std::ranges::find(arguments, "--help") != arguments.end()) {
        std::cout << usage << "\nCommands:\n" << commands;
        return 0;
    }
    try {
        const int status = run(arguments);
        if (!std::cout.flush()) {
            throw std::runtime_error("cannot write to standard output");
        }
        return status;
    } catch (const UsageError& error) {
        std::cerr << "tcli: " << error.what() << "\n\n" << usage;
        return 2;
    } catch (const std::exception& error) {
        if (quit_signal != 0) {
            return 128 + quit_signal;
        }
        std::cerr << "tcli: " << error.what() << '\n';
        return 1;
    }
}
