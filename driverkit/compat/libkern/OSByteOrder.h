#pragma once
#include <stdint.h>
#include <string.h>

static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "H200 requires little endian");
#include <DriverKit/IOLib.h>
// These helpers access aligned MPI DMA frames and ring entries.
static inline uint32_t OSReadLittleInt32(const volatile void *p, uintptr_t offset) {
    auto bytes = static_cast<const volatile uint8_t *>(p);
    return *reinterpret_cast<const volatile uint32_t *>(bytes + offset);
}
static inline uint64_t OSReadLittleInt64(const volatile void *p, uintptr_t offset) {
    auto bytes = static_cast<const volatile uint8_t *>(p);
    return *reinterpret_cast<const volatile uint64_t *>(bytes + offset);
}
static inline void OSWriteLittleInt64(volatile void *p, uintptr_t offset, uint64_t value) {
    auto bytes = static_cast<volatile uint8_t *>(p);
    *reinterpret_cast<volatile uint64_t *>(bytes + offset) = value;
}
