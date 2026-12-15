#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
headers=(IOCFacts.hpp IOCInit.hpp IOCReset.hpp MPIHandshake.hpp MPTCommandSlots.hpp
    MPTConfigResult.hpp MPTConfigTransport.hpp MPTDmaLimits.hpp MPTEventPolicy.hpp
    MPTQueues.hpp MPTReadOnlyPolicy.hpp MPTRegisterWindow.hpp MPTReplyQueue.hpp MPTRequestPoster.hpp
    MPTRequestSlotLayout.hpp MPTScsiReply.hpp MPTScsiRequest.hpp MPTScsiSGE.hpp
    MPTSubmission.hpp MPTTaskManagement.hpp MPTTaskManagementLease.hpp
    SASDeviceDiscovery.hpp SASDeviceTargetMap.hpp)
for header in "${headers[@]}"; do
    printf '#include "%s"\n' "$header" | xcrun clang++ -std=c++17 -Dunix \
        -Wall -Wextra -Werror -I. -Isrc -Itests/simulation -x c++ -fsyntax-only -
done
echo "PASS ${#headers[@]} standalone protocol headers"
