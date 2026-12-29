#pragma once

#include <chrono>
#include <string>

#include <tcli/file_descriptor.hpp>

// Waits for poll events until the deadline, and returns false once that has passed. Throws
// std::runtime_error as soon as cancel_fd becomes readable.
bool wait_until_ready(int fd, short events, std::chrono::steady_clock::time_point deadline,
                      int cancel_fd);

// Looks up the host and connects a nonblocking TCP socket to the first address that answers.
// Throws std::runtime_error on failure, at the deadline or when cancelled.
tcli::FileDescriptor connect_to(const std::string& host, const std::string& port,
                                std::chrono::steady_clock::time_point deadline, int cancel_fd);
