# MPT driver porting map

The latest review also considered the CONFIG header/read sequence from FreeBSD
`mps_config.c`, chain offsets from OpenBSD `mpii.c` and Linux
`mpt3sas_base.c`, and reply-index reset after a confirmed reset.
`config-check.cpp` simulates CONFIG transport using the real request and reply
encoders. DMA limits are derived from `MaxChainDepth`. Testing on the H200 is
still pending.

The source trees share the MPI protocol, but their operating-system
integrations are not interchangeable. This port adapts selected hardware
operations into small macOS modules.

| Reference | Use in this port | Do not copy directly |
|---|---|---|
| FreeBSD `mps` | Primary SAS2008 reference for IOC Facts, queue setup, IOC initialization, SGL chains, request descriptors, completion, and SAS configuration. BSD-2-Clause code has been ported; full notice is in `NOTICE`. | `bus_dma`, `bus_space`, CAM, `mtx`, callouts, and FreeBSD device management. |
| Linux `mpt3sas` | Secondary reference for generations, firmware errors, reply descriptors, queue lifetime, and recovery. The Linux driver is GPL-2.0-only. The BSD-licensed macOS code uses independently verified protocol information only; no implementation blocks are copied. | Do not copy GPL code into this BSD-2-Clause KEXT. Also exclude Linux SCSI midlayer, `pci_*`, `dma_*`, workqueues, and firmware recovery infrastructure. |
| OpenBSD `mpii` | Independent comparison for MPI-II doorbell, PCI IDs, inline SGE chains, and device initialization. ISC licensed; reference only so far, no code blocks copied. | OpenBSD bus-space, bus-dma, autoconf, and scsibus. |
| illumos `mpt_sas` | Comparison for SAS topology, hotplug, and device handles. CDDL licensed. | Solaris DDI/DKI, SCSA, task queues, and HBA framework. No CDDL code is copied into the BSD-licensed port. |
| Apple `IOSCSIParallelFamily` | Target API for KEXT class, target creation, parallel tasks, and task completion. Observe the Apple Public Source License. | Do not copy the family implementation as a driver. The HBA remains its own subclass. |
| OpenCorePkg and MacKernelSDK | EFI injection, KEXT metadata, and Intel kernel ABI comparisons. OpenCorePkg is BSD-3-Clause; the MacKernelSDK checkout is APSL-2.0. | No driver protocol or PCI HBA implementation; no source blocks copied. |

## Port boundaries

1. `Registers` encapsulates MMIO register access and timeout handling.
2. `KextDmaBuffer` requests a cache-inhibited `IOBufferMemoryDescriptor` and
   maps it through Apple's `IODMACommand`/`IOMapper` to one 32-bit IOVA. If
   that fails, initialization stops. SCSI payloads use Apple's task
   `IODMACommand` and 64-bit SGEs.
3. `MPIHandshake` ports FreeBSD's synchronous doorbell flow, including reply
   length checks and draining oversized replies. `IOCInitializer` builds IOC
   initialization on top and retains DMA after ambiguous errors until a safe
   reset is confirmed.
4. After IOC initialization, `MPTConfigTransport` sends polled CONFIG commands
   through request/reply rings and DMA page buffers. `SASDeviceDiscovery`
   reads Extended SAS Device Page 0, decodes handles/SAS addresses/DeviceInfo,
   and identifies present end devices.
5. The `IOSCSIParallelInterfaceController` subclass reads CDB, LUN, task
   attribute, direction, length, and Apple's task `IODMACommand` through
   protected accessors. `IODMACommand::prepare` runs outside the workloop
   gate. DMA constraints report 64-bit addresses, 341 segments, 16-MiB segment
   limits, and four-byte alignment; SMID allocation, request construction,
   queue changes, and MMIO submission run gated. `KextDataDma` prepares the
   command and maps it to 64-bit segments; `MPTScsiRequestBuilder` encodes MPI2
   requests. The pure `MPTScsiSGE` encoder can be tested in user space with
   segment, chain, direction, and boundary cases. For multiple segments, it
   uses one 4-KiB DMA chain buffer per SMID; 341 12-byte SGEs occupy 4092
   bytes. Target mapping and task completion are integrated but not yet
   hardware-tested.
6. Timeout recovery first tries `ABORT_TASK` for the specific SMID, like
   FreeBSD `mps`, and waits for its I/O completion. If abort or completion
   fails, it sends the MPI2 IOC Message Unit Reset and waits for READY. Only
   then are old queue addresses released and active task DMA mappings
   completed. A reset timeout intentionally retains tasks and DMA; hardware
   testing must still verify this failure path.

## Integration status

The repository includes FreeBSD MPI headers, IOC Facts/Init doorbell
transport, DMA retention path, polled CONFIG-page transport, SAS Device Page 0
decoder (target ID `0` is reserved for the initiator; devices start at ID `1`;
GET_NEXT_HANDLE starts at `0xFFFF`; `CONFIG_INVALID_PAGE` ends enumeration
normally), queue/DMA pool, SCSI request builder, SMID table, MMIO poster,
reply-ring consumer, SCSI reply decoder with upstream-compatible handling of
`SCSI_DATA_UNDERRUN` and `SCSI_RECOVERED_ERROR`, target mapping, interrupt
runtime, workloop target management for SAS hotplug, and IOC reset recovery on
timeouts. SAS discovery events are registered and acknowledged. Timeout
recovery re-registers events and repeats `PORT_ENABLE` and discovery.
SAS topology/device-status events schedule a rescan after I/O becomes idle.
Targets are mapped stably by SAS address, published with
`kIOPropertySASAddressKey`, and created/removed through Apple's API. This
workloop/hotplug path has not been validated on the H200.

Apple task-management callbacks send Abort Task, Abort Task Set, Clear ACA,
Clear Task Set, Logical Unit Reset, and Target Reset through a reserved
high-priority SMID. The request pool separates high-priority credits from
normal credits, following FreeBSD; normal I/O SMIDs begin after the
high-priority SMIDs. These requests wait for the IOC reply and for affected
SCSI SMIDs to drain. A timeout triggers IOC reset recovery. Unsupported or
failed requests report `FUNCTION_REJECTED`. These paths have only been built
against the SDK and simulator encoders/reply decoders; they have not been
validated against hardware or firmware. There is no active SAS personality or
hardware validation yet.
