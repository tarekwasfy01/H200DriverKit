// SPDX-License-Identifier: BSD-2-Clause
// Compile-time integration check for the shared MPI2 components.
#include "DriverKitDmaBuffer.hpp"
#include "DriverKitPciRegisters.hpp"
#include "DriverKitScsiTasks.hpp"
#include "IOCFacts.hpp"
#include "IOCInit.hpp"
#include "MPTConfigTransport.hpp"
#include "MPTSubmission.hpp"
#include "MPTScsiRequest.hpp"
#include "MPTScsiReply.hpp"
#include "SASDeviceDiscovery.hpp"
#include "MPTControllerSession.hpp"

template class MPTQueues<DriverKitDmaBuffer>;
template class MPTReplyQueue<MPTQueues<DriverKitDmaBuffer>>;
template class MPTRequestPoster<DriverKitPciRegisters>;
template class MPTSubmission<MPTQueues<DriverKitDmaBuffer>, DriverKitPciRegisters>;
template class MPIHandshake<DriverKitPciRegisters>;
template class IOCInitializer<DriverKitPciRegisters, MPTQueues<DriverKitDmaBuffer>>;
template class IOCFactsReader<DriverKitPciRegisters>;
template class MPTConfigTransport<DriverKitPciRegisters, MPTQueues<DriverKitDmaBuffer>>;

template class MPTControllerSession<DriverKitPciRegisters, DriverKitDmaBuffer>;
