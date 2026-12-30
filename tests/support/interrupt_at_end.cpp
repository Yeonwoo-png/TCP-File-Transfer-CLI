#include <csignal>
#include <cstddef>

#include <unistd.h>

// Linked into a copy of the client for its tests. Ctrl-C also ends the program that writes the
// commands, so the end of the input can be read just before the signal arrives.
extern "C" {
ssize_t __real_read(int descriptor, void* buffer, size_t size);
ssize_t __wrap_read(int descriptor, void* buffer, size_t size);
}

ssize_t __wrap_read(int descriptor, void* buffer, size_t size) {
    const auto count = __real_read(descriptor, buffer, size);
    if (descriptor == STDIN_FILENO && count == 0) {
        std::raise(SIGINT);
    }
    return count;
}
