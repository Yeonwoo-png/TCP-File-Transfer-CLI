// Measures a running server through the real client code. Prints one Markdown table row:
// clients, MiB per file, upload MiB/s, download MiB/s, LIST p50, p99 and maximum in ms.
#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "../apps/connect.hpp"

#include <tcli/client.hpp>
#include <tcli/tls_transport.hpp>

namespace {

using namespace tcli;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

struct Target {
    TlsClient tls;
    std::string host;
    std::string port;
    std::string token;
    std::string list_token; // Another user, because a user's own LIST waits for their uploads.
};

Client log_in(const Target& target, const std::string& token) {
    auto socket = connect_to(target.host, target.port, Clock::now() + std::chrono::seconds(10), -1);
    Client client(target.tls.connect(socket.release(), target.host), {});
    if (const auto error = client.login(token)) {
        throw std::runtime_error("login: " + error->code);
    }
    return client;
}

double seconds_since(Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}

int measure(const Target& target, std::size_t clients, std::size_t mebibytes,
            const fs::path& work) {
    std::random_device device;
    const auto run = std::to_string(device()) + "-";
    const auto source = work / "source";
    {
        std::vector<unsigned> block((std::size_t{1} << 20) / sizeof(unsigned));
        std::mt19937 random(1);
        std::ranges::generate(block, random);
        std::ofstream file(source, std::ios::binary);
        for (std::size_t i = 0; i < mebibytes; ++i) {
            file.write(reinterpret_cast<const char*>(block.data()), 1 << 20);
        }
        if (!file.flush()) {
            throw std::runtime_error("cannot write the source file");
        }
    }

    std::atomic<bool> failed = false;
    std::atomic<bool> done = false;
    // Everyone passes the barrier together at the start and the end of each phase.
    std::barrier phase(static_cast<std::ptrdiff_t>(clients) + 1);
    std::vector<std::jthread> threads;
    for (std::size_t i = 0; i < clients; ++i) {
        threads.emplace_back([&, i] {
            const auto name = run + std::to_string(i);
            const auto copy = work / name;
            try {
                auto client = log_in(target, target.token);
                phase.arrive_and_wait();
                if (client.upload(source, name).kind != UploadOutcome::published) {
                    failed = true;
                }
                phase.arrive_and_wait();
                phase.arrive_and_wait();
                if (client.download(name, copy).kind != DownloadOutcome::saved) {
                    failed = true;
                }
            } catch (const std::exception& error) {
                std::fprintf(stderr, "client: %s\n", error.what());
                std::_Exit(1); // The others would wait at the barrier forever.
            }
            phase.arrive_and_wait();
            std::error_code ignored;
            fs::remove(copy, ignored);
        });
    }

    std::vector<double> latencies;
    std::jthread lister([&] {
        try {
            auto client = log_in(target, target.list_token);
            while (!done) {
                const auto start = Clock::now();
                const auto page = client.list_page();
                if (!std::holds_alternative<ListResult>(page)) {
                    failed = true;
                    return;
                }
                latencies.push_back(seconds_since(start) * 1'000);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        } catch (const std::exception&) {
            failed = true;
        }
    });

    double rates[2] = {};
    for (double& rate : rates) {
        phase.arrive_and_wait();
        const auto start = Clock::now();
        phase.arrive_and_wait();
        rate = static_cast<double>(clients * mebibytes) / seconds_since(start);
    }
    done = true;
    lister.join();
    threads.clear();
    if (failed || latencies.empty()) {
        std::fprintf(stderr, "a request failed\n");
        return 1;
    }
    std::ranges::sort(latencies);
    const auto at = [&](std::size_t percent) {
        return latencies[(latencies.size() - 1) * percent / 100];
    };
    std::printf("| %zu | %zu | %.0f | %.0f | %.2f | %.2f | %.2f |\n", clients, mebibytes, rates[0],
                rates[1], at(50), at(99), latencies.back());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const char* token = std::getenv("TCLI_TOKEN");
    const char* list_token = std::getenv("TCLI_LIST_TOKEN");
    if (argc != 7 || token == nullptr || list_token == nullptr) {
        std::fprintf(stderr,
                     "Usage: TCLI_TOKEN=... TCLI_LIST_TOKEN=... tcli-bench CA_FILE HOST PORT "
                     "CLIENTS MIB WORK_DIR\nThe tokens belong to two users.\n");
        return 2;
    }
    try {
        const Target target{TlsClient(fs::path(argv[1])), argv[2], argv[3], token, list_token};
        const auto clients = std::stoul(argv[4]);
        const auto mebibytes = std::stoul(argv[5]);
        if (clients == 0 || mebibytes == 0) {
            throw std::runtime_error("CLIENTS and MIB must be positive");
        }
        return measure(target, clients, mebibytes, argv[6]);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "tcli-bench: %s\n", error.what());
        return 1;
    }
}
