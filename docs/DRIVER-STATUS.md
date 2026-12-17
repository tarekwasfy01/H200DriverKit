# H200 driver: status matrix and work log

**Historical KEXT matrix:** This document describes the older KEXT prototype,
not the current DriverKit/system-extension status. See the [README](../README.md)
for the current status. EFI mount and activation notes below are from the
historical KEXT work.

Status date: 2026-12-15. Target hardware is the identified Dell card
`1000:0072`, subsystem `1028:1f1c` (SAS2008, MPI-2, IT mode) under Intel macOS.
The source is an experimental x86_64 KEXT. “Build-verified” means SDK, link,
or simulator checks passed; it does not mean the driver worked on hardware.

## Latest upstream review

- The latest read-only PCI query confirms `1000:0072`, subsystem `1028:1f1c`,
  class `010700`, and 65,536 bytes at BAR register `0x14`. No driver children
  appeared under the PCI device. IORegistry advertises interrupt controllers,
  but delivery has not been tested. Result: `work/h200-pci-summary.json`.
- Both KEXT entry paths now validate the full required register span through
  the request-post register at `0xc4`.
- Malformed CONFIG replies keep their command slot until a confirmed reset.
  Six failure modes, DMA allocation failures, and ambiguous IOC initialization
  are simulated.
- 100,000 deterministic protocol mutations and 22 standalone header checks
  pass. SCSI address replies are checked for device handle and data/sense
  lengths before a task is released. Invalid replies trigger IOC recovery.
- Task-management replies are also checked against the device handle and task
  type. Invalid mappings trigger recovery. The simulator checks abort,
  rejection, wrong mappings, and multiple ring wraps.
- After a reply timeout, task-management slots remain reserved until a
  confirmed IOC reset. Late replies therefore cannot be assigned to a new
  task. State transitions have been checked offline.
- The IOC simulation also checks event ACKs, malformed events, and chained SGL
  transfers. Unknown discovery reason codes are not treated as completion.
- An integrated IOC simulator checks shared driver components, including
  CONFIG, SCSI, error replies, and reset. It exposed a missing 16-byte
  alignment between DMA sub-pools. All 252 layout combinations pass strict
  sanitizers. See [Controller Simulation](CONTROLLER-SIMULATION.md).
- After a confirmed IOC reset, the software reply-ring index is reset to zero.
  A simulator case checks ring restart.
- SCSI requests with an external SGL chain set `ChainOffset` to the first chain
  entry. Without a chain credit, the driver reports and uses at most one DMA
  segment.
- CONFIG headers are read without a device address. End of SAS enumeration is
  recognized on the actual page read. Larger compatible pages are copied only
  up to known fields.
- Invalid reply descriptors and unexpected SMIDs trigger IOC recovery.
- `tests/verify-offline.command` passed with both simulators under ASan/UBSan,
  x86_64 build, `kmutil`, and plist checks. The new package is under
  `work/first-test/target-0-debug-on/`.
- Testing on the physical H200 is still pending. The latest attempt to mount
  `OC_EFI` failed. No EFI was changed and no KEXT was loaded in that run.
- The CONFIG simulator checks headers, larger extended pages, enumeration end,
  and errors. An additional test checks volume mapping and protection using
  simulated IORegistry and `diskutil` data. Mapping on real hardware remains
  unverified.

## Feature matrix

| Area | Implemented | Verified | Open / next action | Status |
|---|---|---|---|---|
| Upstream foundation | FreeBSD `mps` for MPI-2/SAS2008; Apple IOSCSIParallelFamily and MacKernelSDK for API/ABI reference; OpenBSD, Linux, and illumos for comparison | Local checkout hashes match [Upstream.md](Upstream.md); BSD-2-Clause notices in `NOTICE` | Review license and protocol semantics for each new change; do not copy GPL/CDDL code | Complete for current scope |
| PCI match and BAR | Exact Dell H200 match `1000:0072`/`1028:1f1c`; BAR1 mapping; memory-decode check; bus mastering when needed | Current IORegistry confirms PCI ID, subsystem, SAS class `010700`, and 64-KiB BAR | KEXT BAR mapping, ownership, and bus mastering remain unverified; additional PCI IDs are not enabled | PCI device confirmed; driver path open |
| IOC Facts / doorbell | PIO IOC Facts handshake; READY/FAULT/busy/timeout checks; IOC initialization | Fake IOC simulation and build | Compare with real firmware version and IOC state | Implemented; hardware pending |
| DMA | Control DMA via `IOBufferMemoryDescriptor` and `IODMACommand`, limited to a 32-bit IOVA; SCSI DMA via Apple's task `IODMACommand` with 64-bit SGEs | Encoder/bounds tests and build | Check IOMMU mapping, coherency, alignment, and host HBA DMA behavior | Implemented; hardware pending |
| Request/reply queues | MPI2 IOC-init rings, high-priority and normal SMIDs, event-ACK SMID, reply-free recycling; validate minimum reply-frame size for every used reply type | Queue-layout and simulator checks; build | Check real ring indices, descriptors, and cache visibility; no ring hardware test | Implemented; hardware pending |
| Scatter/gather | Inline SGE for one segment; 4-KiB chain per SMID for up to 341 12-byte SGEs | ASan/UBSan boundary test with exactly 341 SGEs | Test chain semantics/MaxChainDepth against firmware and real large transfers | Implemented; hardware pending |
| CONFIG / event ACK | Polled CONFIG-page transport, event registration, port enable, discovery wait, ACK validation and drain | ACK status/drain tests; 1024-entry FIFO capacity, empty/full, and wraparound under sanitizers; build | Model full CONFIG/event ring with fake IOC; check real ordering and firmware replies | Implemented; protocol simulation incomplete |
| SAS discovery / targets | SAS Device Page 0, GET_NEXT_HANDLE, up to 4096 pages, monotonic handle validation, up to 127 SCSI targets, stable SAS-address-to-target mapping | SAS sequence, expander/page count, duplicate, and target-map tests | Test drives, expanders, SATA devices, unplug/replug, and device replacement | Implemented; hardware pending |
| SCSI commands | CDB up to 32 bytes, direction, LUN, task attribute, mapping, submission, status/transfer count, autosense; fail-closed read-only filter with one explicit SAS-target exception | Builder/reply/short-transfer simulators; allowlist permits only defined Inquiry/Capacity/Read commands; explicit authorization permits unknown/write CDBs only for configured target; target policy under sanitizers | Read-only drive I/O and temporary file I/O per H200 volume; power-loss/flush durability remains open | Implemented; hardware pending |
| Interrupts / completion | Shared IRQ filter, reply-post queue, address replies, and SCSI success replies | Build; no workloop/IRQ model | Test MSI/MSI-X or shared INTx, interrupt load, lost/invalid descriptors, and races | Implemented; hardware pending |
| Task management | Abort Task, Abort Task Set, Clear ACA/Task Set, LUN Reset, Target Reset; high-priority credit and bounded wait | Request/reply encoder/decoder and LUN bounds simulated | Test SAM behavior, task drain, and completion/timeout races on firmware | Implemented; firmware pending |
| Timeout / CONFIG recovery | Try ABORT_TASK, then IOC Message Unit Reset; after READY, reset CONFIG discovery/ACK state and any stuck CONFIG SMID; release DMA only after IOC is confirmed stopped, otherwise pin it. CONFIG and event-ACK failures trigger reset recovery | Reset-handshake simulation and build | Inject failures for real IOC states; test recovery and later Stop/unload safety | Implemented; hardware pending |
| SAS hotplug | Mask HBA interrupts; run CONFIG rediscovery in a low-priority thread call; reconcile targets in the command gate | Build; no thread/workloop simulation | Validate thread call against Stop/Start/Terminate and real hotplug events | Implemented; lifecycle check open |
| Stop / power / suspend | Stop masks interrupts; termination waits for the hotplug thread call and releases DMA safely | Build | Test sleep/wake, PCI power states, repeated Stop/Start, and kernel exit; explicit PM policy remains open | Partial |
| Packaging / activation | KEXT bundle and `Info.plist`; SAS personality disabled by default; test bundle enables SAS, sets `H200ReadOnly=true`, and uses target 0 (no write authorization) | Fresh debug-on target-0 bundle; x86_64, `kmutil`, plist, and simulator checks passed; OpenCore installer/backup/rollback prepared | `disk2s3` is `OC_EFI` per `diskutil`, but cannot be mounted and reports 0 B total size; diagnose filesystem read-only before installation, then explicitly boot `OC_EFI` | Package ready; EFI mount blocked |
| Debug / boot logs | `H200Debug` defaults off and is selectable in test bundle; PCI, doorbell/IOC Facts, queues, discovery, targets, SCSI metadata/completions, IRQ, task management, hotplug, and recovery traces | x86_64 build; logs contain no CDB payload or data buffers; private LaunchAgent ran and created `~/Library/Logs/H200Probe/boot-365005.tar.gz`; archive contents checked; System Profiler/Unified Log have limits | Validate live log quality on H200 | Implemented; hardware pending |
| Hardware / data integrity | No hardware run yet | None; KEXT is not loaded, first boot archive contains baseline data only | Make EFI mountable; run read-only discovery with H200 drives attached; map each volume; then file I/O on one target per run; test reset/hotplug failure cases separately | Blocked by unmountable `OC_EFI` |

## Work completed in that pass

1. **SGL capacity:** FreeBSD defines the 64-bit SGE layout as 12 bytes; 341
   entries occupy 4092 bytes and fit in the 4-KiB pool. Compile-time and
   341-SGE boundary checks pass. The earlier 256-SGE limit came from an
   incorrect 16-byte assumption.
2. **CONFIG discovery ACK:** Corrected success-status validation. Discovery
   returns only after discovery completes and all ACKs are confirmed. Success,
   error, frame-length, and drain helpers are simulated.
3. **Topology scan:** Raised page limit from 128 to 4096, requires strictly
   increasing handles, and limits published targets to IDs 1–127. Tests with
   130 non-target pages and repeated handles pass.
4. **Reply frames and ACKs:** Queue setup rejects firmware reply frames that
   are too small. CONFIG and runtime ACKs validate function, status, and
   message length. Both ACK buffers now hold 1024 events, matching the maximum
   reply-post-queue burst; real firmware bursts remain untested.
5. **Reset recovery:** After confirmed READY, stale CONFIG discovery/ACK state
   and a stuck CONFIG SMID are discarded. CONFIG/event-ACK errors start
   recovery. A recovery exception prevents a CONFIG context from being treated
   as a SCSI task.
6. **Event validation:** CONFIG and runtime event paths share validation for
   function, message length, and EventData length. Invalid runtime events
   trigger IOC recovery. Malformed-event simulation passes.
7. **ACK capacity:** Source review found the CONFIG ACK buffer still held 256
   entries although the matrix and runtime queue specified 1024. It was
   increased to 1024 and extracted as a FIFO component. Capacity, full/empty,
   overflow, and wraparound are simulated. The real firmware load is untested.
8. **Checks:** x86_64 KEXT built; simulator passed AddressSanitizer,
   UndefinedBehaviorSanitizer, `kmutil libraries`, and `plutil -lint`. Current
   artifact: `work/build-matrix-pass/H200Probe.kext`.
9. **Test protection:** The first-test bundle is strictly read-only; tests
   confirm write/UNMAP/vendor CDBs are blocked. A nonzero
   `H200WriteTestTarget` permits later file I/O on one H200 target only; all
   others remain filtered.
10. **Diagnostics:** `H200Debug` defaults off and can be changed per test
    bundle. Logs contain startup and I/O metadata, not SCSI data buffers. The
    installed LaunchAgent archives kernel logs and full IORegistry, PCI, and
    disk data after each user login, keeps ten boots/up to 30 days, and writes
    privately to `~/Library/Logs/H200Probe/`. First run confirmed as
    `boot-365005.tar.gz`; `system_profiler` and `log show` have 45-second
    limits.
11. **First-test tools:** Debug target-0 on/off and target-1-on bundles;
    OpenCore Add merge with backed-up `config.plist`, dedicated installer and
    rollback; read-only device inventory; boot-log agent; manual log
    collector; and temporary file write/readback/delete test. Shell syntax,
    plists, x86_64 build, `kmutil`, and simulator checks passed. The first
    private boot archive was created. Current partition `disk2s3` is identified
    as `OC_EFI` but cannot be mounted and reports a 0-byte filesystem in
    `diskutil info`. No KEXT was written to that EFI or loaded.

## Prerequisites for hardware testing

The project personality still sets `H200EnableSASDriver=false`; the separate
test bundle enables SAS and sets `H200ReadOnly=true`. Target 0 keeps all devices
read-only. A later test copy can authorize one target ID for file I/O while
filtering every other target. The KEXT was not loaded, and no EFI was changed.
Before boot, inventory the H200 drive mapping in a regular Terminal: the agent
execution context cannot use Apple's DiskManagement framework. Read-only and
file-I/O test tools are in `tests/`; see [First Hardware Test](FIRST-HARDWARE-TEST.md).
Reset/IRQ/recovery/hotplug may affect availability. A complete validation also
needs targeted failure and lifecycle tests.
