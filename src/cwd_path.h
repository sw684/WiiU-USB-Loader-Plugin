// The path logic of cwd_fix.cpp, also built on the PC for tests. No library calls that allocate or lock.
#pragma once
#include <cstddef>
#include <cstring>

// Moves cwd ("/" or "/a/b", no slash at the end) as a change to path would: absolute or relative, with "." and "..",
// "/" or "\". False if the result is too long; cwd is then no longer valid.
static bool cwdMove(char *cwd, size_t size, const char *path) {
    auto slash = [](char c) { return c == '/' || c == '\\'; };
    size_t n = slash(*path) ? 0 : strlen(cwd);
    if (n == 1) n = 0; // "/": every part brings its own slash
    while (true) {
        while (slash(*path)) path++;
        if (!*path) break;
        size_t len = 0;
        while (path[len] && !slash(path[len])) len++;
        if (len == 2 && path[0] == '.' && path[1] == '.') {
            while (n > 0 && cwd[--n] != '/') {}
        } else if (!(len == 1 && path[0] == '.')) {
            if (n + 1 + len + 1 > size) return false;
            cwd[n++] = '/';
            memcpy(cwd + n, path, len);
            n += len;
        }
        path += len;
    }
    if (n == 0) cwd[n++] = '/';
    cwd[n] = 0;
    return true;
}

// Does a path have a ".." part? ("..x" and "a.." are ordinary names.)
static bool hasParentPart(const char *p) {
    auto end = [](char c) { return c == '/' || c == '\\' || !c; };
    for (bool start = true; *p; start = end(*p), p++)
        if (start && p[0] == '.' && p[1] == '.' && end(p[2])) return true;
    return false;
}

// Does a full path have a doubled slash around its first two parts ("//vol/content/", "/vol//content")? Those are what
// ContentRedirectionModule compares; further on it handles doubled slashes itself.
static bool hasDoubledStart(const char *p) {
    auto slash = [](char c) { return c == '/' || c == '\\'; };
    if (!slash(*p)) return false;
    for (int part = 0; part < 2 && *p; part++) {
        if (slash(p[1])) return true;
        p++;
        while (*p && !slash(*p)) p++;
    }
    return false;
}
static bool isOddPath(const char *p) { return hasParentPart(p) || hasDoubledStart(p); }

// The full path without "." and "..", for a client whose current folder is cwd. False if it's too long for out.
static bool cleanPath(char *out, size_t size, const char *cwd, const char *path) {
    const size_t n = strlen(cwd);
    if (n >= size) return false;
    memcpy(out, cwd, n + 1);
    return cwdMove(out, size, path);
}
