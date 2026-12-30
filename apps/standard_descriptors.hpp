#pragma once

#include <cerrno>

#include <fcntl.h>
#include <unistd.h>

// Occupies each standard descriptor that the program was started without. Otherwise a socket
// or a file takes the number and receives what is meant for the output. The input is opened
// for writing and the outputs for reading, so that using one still fails. False on failure.
inline bool occupy_standard_descriptors() {
    for (const int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO}) {
        if (::fcntl(fd, F_GETFD) < 0 && errno == EBADF &&
            ::open("/dev/null", fd == STDIN_FILENO ? O_WRONLY : O_RDONLY) != fd) {
            return false;
        }
    }
    return true;
}
