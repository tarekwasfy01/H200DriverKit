// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"
#include "vendor/mpi2/mpi2_cnfg.h"

enum class MPTConfigPageResult : uint8_t {
    success,
    endOfEnumeration,
    failure
};

constexpr bool MPTConfigPageFits(size_t pageWords, size_t dmaCapacity,
                                 size_t outputBytes) {
    return pageWords && outputBytes && pageWords <= dmaCapacity / 4 &&
           pageWords >= outputBytes / 4 + (outputBytes % 4 != 0);
}

inline bool MPTIsSASDeviceEnumerationEnd(uint16_t status, uint8_t pageType,
                                         uint32_t address) {
    return (status & MPI2_IOCSTATUS_MASK) == MPI2_IOCSTATUS_CONFIG_INVALID_PAGE &&
        pageType == MPI2_CONFIG_EXTPAGETYPE_SAS_DEVICE &&
        (address & MPI2_SAS_DEVICE_PGAD_FORM_MASK) ==
            MPI2_SAS_DEVICE_PGAD_FORM_GET_NEXT_HANDLE;
}

// MPI2 replies may include the page attribute in the high nibble of PageType
// (for example 0x21 is persistent IOC page type 1). Compare the type nibble,
// not the complete byte.
inline bool MPTConfigPageTypeMatches(uint8_t replyPageType, uint8_t expectedType) {
    return (replyPageType & MPI2_CONFIG_PAGETYPE_MASK) ==
           (expectedType & MPI2_CONFIG_PAGETYPE_MASK);
}
