// The text logic of relaunch.cpp, also built on the PC for tests. No library calls.
#pragma once
#include <cstdint>

// Writes a game's new arguments as cos.xml would have them: a space between them, and '?' for a space inside one.
// Returns the size with the 0 at the end, or 0 if they don't fit.
static uint32_t relaunchArgs(char *out, uint32_t size, uint32_t argc, char *const *argv) {
    uint32_t n = 0;
    for (uint32_t i = 0; argv && i < argc; i++) {
        if (i) {
            if (n >= size) return 0;
            out[n++] = ' ';
        }
        for (const char *p = argv[i]; p && *p; p++) {
            if (n >= size) return 0;
            out[n++] = *p == ' ' ? '?' : *p;
        }
    }
    if (n >= size) return 0;
    out[n++] = 0;
    return n;
}
