// The interactive client.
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
#include <thread>
#include <utility>
#include <vector>

#include <netdb.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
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

// getaddrinfo would accept 65537 and use port 1.
bool valid_port(std::string_view text) {
    return !text.empty() && text.size() <= 5 && text.find_first_not_of("0123456789") == text.npos &&
           std::stoi(std::string(text)) >= 1 && std::stoi(std::string(text)) <= 65'535;
}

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
        if (!valid_port(options.port)) {
            throw UsageError("PORT is a number from 1 to 65535");
        }
    }
    return options;
}

// Reads lines without blocking an interrupt and without a second buffer to lose input in.
class LineReader {
public:
    enum class Status { line, end, interrupted };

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
                return Status::end;
            }
            if (watched[1].revents != 0) {
                (void)take_interrupt();
                return Status::interrupted;
            }
            std::array<char, 4096> bytes;
            const auto count = ::read(STDIN_FILENO, bytes.data(), bytes.size());
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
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
        active_ = tcgetattr(STDIN_FILENO, &saved_) == 0;
        if (active_) {
            termios quiet = saved_;
            quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
            active_ = tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet) == 0;
        }
        if (!active_) {
            throw std::runtime_error("cannot hide the token while it is typed");
        }
    }
    HiddenInput(const HiddenInput&) = delete;
    HiddenInput& operator=(const HiddenInput&) = delete;
    ~HiddenInput() { tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_); }

private:
    termios saved_{};
    bool active_ = false;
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
    char quote = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '\\' && quote != '\'') {
            if (++i == line.size()) {
                return std::nullopt;
            }
            word = word.value_or("") + line[i];
        } else if (quote != 0) {
            if (c == quote) {
                quote = 0;
            } else {
                *word += c;
            }
        } else if (c == '"' || c == '\'') {
            quote = c;
            word = word.value_or("");
        } else if (c == ' ' || c == '\t' || c == '\r') {
            if (word) {
                words.push_back(*std::exchange(word, std::nullopt));
            }
        } else {
            word = word.value_or("") + c;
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

// False once the deadline has passed. Throws if interrupted.
bool wait_for(int fd, short events, Clock::time_point deadline) {
    while (true) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (left.count() <= 0) {
            return false;
        }
        pollfd watched[] = {{fd, events, 0}, {interrupt_fd, POLLIN, 0}};
        const int count = poll(watched, 2, static_cast<int>(left.count()));
        if (count < 0 && errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "poll");
        }
        if (count > 0) {
            if (watched[1].revents != 0) {
                throw std::runtime_error("cancelled");
            }
            return true;
        }
    }
}

struct Lookup {
    Lookup() : done(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
        if (done < 0) {
            throw std::system_error(errno, std::generic_category(), "eventfd");
        }
    }
    Lookup(const Lookup&) = delete;
    Lookup& operator=(const Lookup&) = delete;
    ~Lookup() {
        if (found) {
            freeaddrinfo(found);
        }
        ::close(done);
    }

    int done;
    int error = 0;
    addrinfo* found = nullptr;
};

// getaddrinfo can neither time out nor be interrupted, so a thread runs it. If nobody waits
// any longer, the thread keeps the lookup alive until it ends.
std::shared_ptr<Lookup> look_up(const Options& options, Clock::time_point deadline) {
    auto lookup = std::make_shared<Lookup>();
    std::thread([lookup, host = options.host, port = options.port] {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        lookup->error = getaddrinfo(host.c_str(), port.c_str(), &hints, &lookup->found);
        (void)eventfd_write(lookup->done, 1);
    }).detach();
    eventfd_t count = 0;
    // Reading the event also makes the thread's results visible here.
    if (!wait_for(lookup->done, POLLIN, deadline) || eventfd_read(lookup->done, &count) != 0) {
        throw std::runtime_error("timed out looking up " + options.host);
    }
    if (lookup->error != 0) {
        throw std::runtime_error(gai_strerror(lookup->error));
    }
    return lookup;
}

int connect_socket(const Options& options, Clock::time_point deadline) {
    const auto lookup = look_up(options, deadline);
    int untried = 0;
    for (const auto* address = lookup->found; address != nullptr; address = address->ai_next) {
        ++untried;
    }
    int error = 0;
    for (const auto* address = lookup->found; address != nullptr; address = address->ai_next) {
        // Share the time that is left, so that one dead address cannot use all of it.
        const auto now = Clock::now();
        const auto limit = now + (deadline - now) / untried--;
        const int fd = ::socket(address->ai_family,
                                address->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK,
                                address->ai_protocol);
        if (fd < 0) {
            error = errno;
            continue;
        }
        error = ::connect(fd, address->ai_addr, address->ai_addrlen) == 0 ? 0 : errno;
        if (error == EINPROGRESS) {
            try {
                socklen_t size = sizeof(error);
                if (!wait_for(fd, POLLOUT, limit)) {
                    error = ETIMEDOUT;
                } else if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0) {
                    error = errno;
                }
            } catch (...) {
                ::close(fd);
                throw;
            }
        }
        if (error == 0) {
            return fd;
        }
        ::close(fd);
    }
    throw std::system_error(error, std::generic_category(), "connect");
}

class Session {
public:
    Session(Options options, std::string token)
        : options_(std::move(options)), token_(std::move(token)), tls_(options_.ca_file) {}

    // Throws std::runtime_error with a printable reason.
    void connect() {
        const auto deadline = Clock::now() + options_.timeout;
        auto transport = tls_.connect(connect_socket(options_, deadline), options_.host);
        // Handshake here instead of in Client, to be able to say why it failed.
        for (auto status = transport->handshake(); status != IoStatus::ok;
             status = transport->handshake()) {
            if (status == IoStatus::closed || status == IoStatus::failed) {
                throw std::runtime_error("TLS: " + std::string(transport->failure()));
            }
            if (!wait_for(transport->fd(), status == IoStatus::want_read ? POLLIN : POLLOUT, deadline)) {
                throw std::runtime_error("TLS: timed out");
            }
        }
        auto client = std::make_unique<Client>(
            std::move(transport), ClientOptions{.timeout = options_.timeout, .cancel_fd = interrupt_fd});
        if (const auto error = client->login(token_)) {
            throw std::runtime_error("login: " + printable(error->code));
        }
        client_ = std::move(client);
    }

    // Whether the command succeeded.
    bool run(const std::vector<std::string>& words) {
        const auto& command = words.front();
        const auto arguments = words.size() - 1;
        const bool known = (command == "list" && arguments == 0) ||
                           ((command == "upload" || command == "download") &&
                            (arguments == 1 || arguments == 2));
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

int run(const std::vector<std::string>& arguments) {
    const auto options = parse_options(arguments);
    interrupt_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (interrupt_fd < 0) {
        throw std::system_error(errno, std::generic_category(), "eventfd");
    }
    struct sigaction action {};
    action.sa_handler = on_signal;
    for (const int number : {SIGINT, SIGTERM, SIGHUP, SIGQUIT}) {
        sigaction(number, &action, nullptr);
    }
    signal(SIGPIPE, SIG_IGN); // Report a closed output like any other failed one.

    const bool interactive = isatty(STDIN_FILENO) == 1;
    LineReader input;
    Session session(options, read_token(options, input, interactive));
    session.connect();
    if (interactive) {
        std::cout << "Connected to " << options.host << ". Type help for the commands.\n";
    }

    bool succeeded = true;
    std::string line;
    while (true) {
        if (interactive) {
            std::cout << "tcli> ";
        }
        if (!std::cout.flush()) {
            session.leave();
            throw std::runtime_error("cannot write to standard output");
        }
        const auto status = input.next(line);
        if (quit_signal != 0) {
            session.leave();
            return 128 + quit_signal;
        }
        if (status == LineReader::Status::interrupted) {
            std::cout << '\n';
            if (!interactive) {
                session.leave();
                return 130;
            }
            continue;
        }
        if (status == LineReader::Status::end) {
            break;
        }
        const auto words = split(line);
        if (!words) {
            std::cerr << "A quote or backslash is unfinished.\n";
            succeeded = false;
            continue;
        }
        if (words->empty()) {
            continue;
        }
        if (words->front() == "quit" || words->front() == "exit") {
            break;
        }
        if (words->front() == "help") {
            std::cout << commands;
            continue;
        }
        try {
            succeeded = session.run(*words) && succeeded;
        } catch (const std::exception& error) {
            std::cerr << "Failed: " << error.what() << '\n';
            succeeded = false;
        }
        // The interrupt was for that command, not for the next one.
        if (take_interrupt() && (!interactive || quit_signal != 0)) {
            session.leave();
            return 128 + (quit_signal != 0 ? quit_signal : SIGINT);
        }
    }
    session.leave();
    return succeeded ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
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
