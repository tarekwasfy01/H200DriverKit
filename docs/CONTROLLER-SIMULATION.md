# H200 controller simulation

The test runs entirely in user space. It uses production driver headers for
IOC Facts, initialization, DMA queue layout, CONFIG, SAS discovery, SCSI
request construction, submission, and reply processing. A synthetic MPI2 IOC
responds to register accesses and writes into simulated DMA memory. Two
simulated drives each provide 4 KiB of volatile storage.

## Run

From the project directory, run `./tests/smoke-controller.command`. macOS and
the Xcode Command Line Tools are required. The test uses AddressSanitizer and
UndefinedBehaviorSanitizer and exits on failure.

The test covers IOC Facts and initialization, event subscription, port enable,
discovery and ACK, discovery of two targets, simulated SCSI reads and writes,
chained scatter/gather lists, target isolation, and CHECK CONDITION. Failure
cases include lost CONFIG replies, rejected ACKs, malformed events, and late
task-management replies. Reset and rediscovery are also checked. In addition,
252 credit/frame-size combinations are checked for DMA alignment.

The simulator also holds a SCSI task and responds to a high-priority abort. It
checks rejected and misassigned task-management replies and 1,152 completions
over multiple ring wraps.

Additional failure cases include DMA allocation failure, addresses beyond the
32-bit DMA limit, rejected or ambiguous IOC initialization, and six malformed
CONFIG replies. If initialization or a reply is ambiguous, affected memory
remains reserved until a confirmed reset.

## Mutation tests

`./tests/fuzz-protocol.command` checks 100,000 deterministically mutated
replies and requests under ASan/UBSan. `./tests/check-headers.command` checks
that 23 protocol headers compile independently. Both are part of
`./tests/verify-offline.command`.

SCSI address replies are checked against the device handle and requested data
and sense lengths before DMA is released. Invalid replies trigger recovery.

## Limitations

Capture the current PCI configuration again with
`/usr/bin/python3 tests/inventory-pci-readonly.py`. The script reads IORegistry
and reports IDs, BAR sizes, and available interrupt controllers. It does not
access MMIO registers.

The test does not load a KEXT or emulate a PCIe bus. It checks shared C++
components, not an IOKit driver instance. Interrupt delivery, real DMA/IOMMU
coherency, macOS storage integration, firmware variations, sleep/wake, and
hotplug still require testing on the actual device. Simulated data and
firmware values are test fixtures.
