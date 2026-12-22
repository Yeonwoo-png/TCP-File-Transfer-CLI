#pragma once

#include <cstdlib>
#include <iostream>

// Keep checks active in Release builds without printing metadata.
inline void check(bool passed, const char* expression, const char* test, int line) {
    if (!passed) {
        std::cerr << test << " line " << line << " failed: " << expression << '\n';
        std::exit(EXIT_FAILURE);
    }
}

#define CHECK(condition) check((condition), #condition, __func__, __LINE__)
