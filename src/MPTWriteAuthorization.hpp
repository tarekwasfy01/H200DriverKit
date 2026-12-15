// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include <stddef.h>
#include <stdint.h>

// Accept exactly one 64-bit SAS address. An absent, zero or malformed value
// never authorizes modifying commands.
inline uint64_t MPTParseWritableSASAddress(const char *text, size_t length) {
    if (!text || length != 16) return 0;
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i) {
        const char c = text[i];
        unsigned digit;
        if (c >= '0' && c <= '9') digit = static_cast<unsigned>(c - '0');
        else if (c >= 'a' && c <= 'f') digit = static_cast<unsigned>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') digit = static_cast<unsigned>(c - 'A' + 10);
        else return 0;
        value = (value << 4) | digit;
    }
    return value;
}
