// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 BenjaminCs - https://github.com/BenjaminCs/bambuddy-esp32s3-es3c28p-display

// Minimal Arduino.h stand-in so model.h / ui.cpp compile on the host.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <algorithm>
using std::min;
// glibc 2.38+ has its own strlcpy
#if !defined(HAVE_STRLCPY_STUB) && !(defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 38)))
#define HAVE_STRLCPY_STUB
static inline size_t strlcpy(char *d, const char *s, size_t n) {
    size_t l = strlen(s);
    if (n) { size_t c = l >= n ? n - 1 : l; memcpy(d, s, c); d[c] = 0; }
    return l;
}
#endif
