# H200 DriverKit Failure Analysis

## Build 34 confirmed different CPU and DMA views

The verified Build 34 run (PID 42601, `work/diagnostics/build34-runtime-20261218-185753.tar.gz`) read the request pool and hardware rings through the prepared DMA mappings. Both calls returned success and both comparisons failed. The driver stopped before publishing either address to the IOC. In the previous process during upgrade, one CONFIG reply descriptor also briefly appeared with a resolved reply frame whose CPU-visible header was all zeros. The fresh run confirms the visibility defect independently of that observation.

Build 35 explicitly publishes queue initialization, request frames and recycled ring entries to their DMA mappings. It reads completed descriptors, reply frames, CONFIG data and autosense from the same mappings before the CPU consumes them. The PCI device and 32-bit queue address checks remain in place. The regression test models separate CPU and DMA views for CONFIG requests and reply frames. The first physical milestone is a valid CONFIG reply, followed by SAS discovery and a read. Per-descriptor copies add DriverKit calls and should be profiled after read I/O works.


## Confirmed Build 33 run after removing Build 32

Source: `work/diagnostics/build33-runtime-20261218-185207.tar.gz`. macOS spawned verified Build 33 PID 41694 at 18:52:06.927 after the verified Build 32 process exited. Start returned in under 1 ms, IOC Facts succeeded in 36 ms and IOC_INIT in 53 ms. The CONFIG header request timed out after 5,611 ms with the controller still Operational, HIS changing from `0x40000000` to `0x40000008`, and 0 of 256 post entries occupied. There was no controller service or disk under the H200. This rules out the stale Build 32 process as a necessary condition of this timeout. The earlier SetLength change did not resolve it.

Build 34 compares 4 KiB of request storage and the initialized free/post rings through CPU memory and DriverKit's `PerformOperation(Read)` before IOC_INIT. The request comparison includes a temporary marker in reserved SMID zero. If either check fails, the driver releases the queues before the IOC receives their addresses. After a CONFIG timeout it compares the ring again and samples the first reply frame. [XNU's DriverKit implementation](https://raw.githubusercontent.com/apple-oss-distributions/xnu/main/iokit/Kernel/IOUserServer.cpp) implements this API via the prepared DMA command. [XNU DMA backing and copy logic](https://raw.githubusercontent.com/apple-oss-distributions/xnu/main/iokit/Kernel/IODMACommand.cpp) provides a concrete explanation for why the two views might differ. Agreement does not show that the PCI controller can access the mapping.

| Outcome | Next experiment |
|---|---|
| CPU bytes differ from DMA view before IOC_INIT | Verify the result code and region first. A successful read with unequal bytes supports the split-backing hypothesis. Test explicit DMA copies or a verified address layout that avoids intermediate backing. |
| Views agree initially but differ after the request | Inspect device-side entries and CPU visibility. Preserve mappings until the IOC is reset. |
| Views agree and first reply header changed, ring empty | Focus on post base, index and descriptor publication rather than SAS discovery. |
| Views agree, first reply header unchanged, ring empty | Check for controller DMA or PCI errors and compare the same controller/firmware under FreeBSD. A zero first frame alone does not prove that no other frame was written. |
| CONFIG passes | Move directly to EVENT_NOTIFICATION, PORT_ENABLE, SAS discovery and the first verified read. |

Each run produces the vector (process/build, IOC Facts, IOC_INIT, CONFIG, SAS targets, verified read). Advance the first failing element. Within that stage, prefer an experiment that splits multiple candidate causes in one run and compare only one code change at a time when attributing a hardware fix. Keep the software tests and hardware milestones separate.


## Latest run: Build 32 → Build 33

The local evidence is in `work/build33-upgrade-timeline.log`. At 18:36:13.759 macOS deferred termination of Build 32. It loaded Build 33's matching personality at 18:36:13.800. H200 startup then logged a successful Start, IOC Facts (41 ms), and IOC_INIT (27 ms). CONFIG Page 8 (SMID 2) timed out after 5,601 ms. Host Interrupt Status changed from `0x40000000` to `0x40000008` while all 256 reply-post entries still read as unused. The second bit pattern includes the reply-descriptor interrupt bit. It does not establish that the descriptor landed at the expected DMA address. The kernel-attributed H200 lines lack a build ID. The process snapshot still showed the verified Build 32 process and no Build 33 process or bound H200 service, so these lines alone cannot validate Build 33's SetLength change.

| Priority | Check | Result and action |
|---|---|---|
| 1 | Remove stale Build 32 using the guarded local helper, then observe Build 33 | The present run is ambiguous. Repeat with just one registered version and confirm the startup and process records before changing DMA behavior. |
| 2 | First changed stage: CONFIG reply | If the ring advances, continue through event notification and PORT_ENABLE. If the interrupt bit sets but the ring is empty, compare reply-frame bytes and ring mapping. A changed reply header points toward the post-ring path; a zero header is inconclusive because the IOC can choose another frame. If the interrupt bit stays clear, inspect request consumption, device mappings and MMIO in that order. |
| 3 | SAS discovery and disk access | Require target publication beneath the H200 PCI provider, then validate INQUIRY, READ CAPACITY and one small read on an identified H200 disk. |
| 4 | Clean shutdown | Record Stop, reset-to-Ready and process exit after the reads finish. The observed macOS upgrade deferral does not by itself locate a defect in Stop. |

Use the first failed checkpoint to select the next experiment. With six ordered checkpoints, one trace that records all six identifies the first failing stage without six separate activation cycles. When comparing candidate fixes, hold firmware, disks and PCI identity constant and change one variable per run. A CONFIG request that times out can still own its DMA slot. Any retry that changes queue parameters must wait for a confirmed reset and new queue initialization.

Build 34 adds the build number to the command-line build's Start marker and logs the first reply frame's header on a queue timeout. The reply consumer now leaves a partially published address descriptor in place if its address is still the unused sentinel. FreeBSD checks the same sentinel in mps_intr_locked. This covers a separate failure case from the entirely untouched ring in the captured run. The local Build 33 collector also includes kernel-attributed H200 phase messages. FreeBSD's [Page 8 implementation](https://raw.githubusercontent.com/freebsd/freebsd-src/main/sys/dev/mps/mps_config.c) constructs the same initial read-only PAGE_HEADER request. The current evidence gives no reason to substitute a CONFIG write or skip the first valid operational queue response.

Date: 2026-12-18  
Scope: available Build 19, 28, and 32 runtime archives and current `driverkit/` / `src/` startup code.  
This is an evidence review, not a claim that the H200 is operational.

## Executive summary

There have been **two separate failure classes**:

1. **Build 32 first activation attempt: system-extension registration conflict.** The log says `activateDecision found two entries` for the same team and bundle: Build 28 was still `terminating_for_upgrade_via_delegate` while Build 29 was enabled. The stale Build 28 process was later stopped; the user then retried activation and the host reported Build 32 enabled and Build 29 disabled. The retry got past registration. This issue is resolved for that activation attempt.
2. **Build 28 controller startup: MPI operational queue did not return a reply.** `UserInitializeController` ran, PCI memory decoding was enabled, IOC Facts succeeded in 39–41 ms, and IOC_INIT reached Operational in 48–49 ms. The next ordinary request/reply checkpoint (CONFIG function 4, IOC Page 8 header) timed out after about 5.5 seconds. The reply-post ring stayed empty and its descriptors stayed `0xffffffffffffffff`. Thus the failure is after IOC_INIT and before event notification, PORT_ENABLE, SAS discovery, SCSI target publication, or disk access.

Build 19 is **not localized**. Its archive shows DriverKit eventually reporting `start(...) fail` about 66 seconds after launch, but the sample only captured a libdispatch signal-waiting thread and has no H200 phase markers or useful blocked call stack. It does not prove a DriverKit queue deadlock, MSI wait, doorbell timeout, or `RegisterService()` hang.

Build 32’s saved archive was collected during the earlier activation conflict. A fresh, filtered kernel-log read after the successful activation later showed two further Build 32 start attempts, at 17:45:08 and 17:45:44: both entered `UserInitializeController`, passed IOC Facts (39–40 ms) and IOC_INIT (46–48 ms), then failed the CONFIG queue probe after 5.6 seconds with no reply-post descriptor. The PCI provider was idle (`busy 0`) and no `H200Driver` service was registered after the failed starts. This confirms the same queue failure is reproducible on activated Build 32, but the latest trace still predates the new DMA length fix.

## Evidence matrix

| Attempt | Direct observation | What it establishes | What it does not establish |
| --- | --- | --- | --- |
| Build 19 / 0.4.15 | DEXT process existed; kernel eventually logged `H200Driver::start(... ) fail` roughly 66 seconds after process launch. Sample shows main thread in dispatch signal wait; archive has no phase-level H200 records. | The framework attempted matching/start and start did not complete successfully. | Exact blocked function, hardware cause, DMA correctness, or which callback timed out. |
| Build 28 / first attempt | `Start` returned success immediately; `UserInitializeController` entered. IOC Facts succeeded; IOC_INIT reported operational. EVENT_NOTIFICATION then failed very quickly; controller start returned error and service was closed. | DEXT was loaded, matched the PCI device, and PIO handshake plus IOC_INIT worked. | Normal MPI queue is functional, interrupts are correct, or SAS discovery works. |
| Build 28 / retry | IOC Facts and IOC_INIT again succeeded. CONFIG Page 8 header request was posted as function 4 / SMID 2; after ~5.5 s no reply descriptor appeared. Post index remained 0, free index 255, pending mask remained all ones. `UserInitializeController` returned failure and DriverKit logged `start(...) fail`. | The first failing checkpoint is normal request/reply completion after IOC_INIT. The firmware/host did not produce a reply visible in the reply-post ring before timeout. | Whether the IOC never consumed the request, DMA address/data were invalid, a reply was lost, or the host read/advanced rings incorrectly. The trace alone cannot distinguish these. |
| Build 32 / first activation | `sysextd` logged two entries: Build 28 terminating for upgrade and Build 29 active. No Build 32 process or H200 service existed. | A stale system-extension database/process state blocked activation before driver startup. | Anything about Build 32 controller code. |
| Build 32 / after cleanup and retry | Stop helper terminated Build 28; host reported Build 32 enabled and Build 29 disabled. Two later live starts both reached IOC_INIT and timed out at CONFIG queue probe after ~5.6 s. | Activation succeeded and runtime now reproducibly reaches the same post-IOC_INIT queue failure. | Targets, disks, or SCSI I/O. The fix in Build 33 has not yet been hardware-tested. |

### Private data handling

Runtime archives contain PCI topology, disk inventory, process paths, and possibly hardware identifiers. Do not paste the raw archives or full IORegistry output into public issues. Share a sanitized excerpt or inspect the archive locally first.

## Where startup currently stops

Current code flow in `driverkit/H200Driver/H200Driver.cpp` and `src/MPTControllerSession.hpp`:

```text
DriverKit Start()
  -> UserInitializeController()
     -> open PCI and map BAR
     -> enable PCI memory decoding / bus mastering
     -> configure MSI interrupt source (before IOC_INIT)
     -> IOC Facts                       [Build 28: succeeds]
     -> allocate queue DMA + IOC_INIT   [Build 28: succeeds]
     -> CONFIG Page 8 queue probe       [Build 28: timeout]
     -> EVENT_NOTIFICATION             [not reliably reached]
     -> PORT_ENABLE                    [not reached]
  -> UserStartController()              [not reached on failed init]
  -> deferred discovery and target publication [not reached]
  -> SCSI tasks / disks                 [not reached]
```

`MPTConfigTransport::executeBytes()` posts a request descriptor and polls the reply-post ring. In the Build 28 timeout, the command did not obtain a visible reply descriptor. That is a queue/DMA/protocol checkpoint failure, not evidence that waiting for SAS topology or disk enumeration blocked `Start()`.

The host sets up `InterruptQueue` and `AuxiliaryQueue` before controller bring-up. The design routes interrupt handling to `InterruptQueue`, reply consumption/timer work to the default queue, and target operations to `AuxiliaryQueue`. Apple explicitly recommends distinct serial queues for default work, interrupts, and auxiliary work in `UserInitializeController`; the current structure follows that separation. A queue deadlock remains possible only if a future callback crosses queues synchronously or the actual code violates the intended ownership; the available Build 28 trace points earlier to a missing MPI reply, not to that deadlock.

## Failure causes to consider, ranked by current evidence

### A. Missing normal MPI reply after IOC_INIT — confirmed symptom, cause unknown

The ring evidence supports “no reply descriptor became visible to the host.” Possible underlying causes:

- **Request descriptor was not consumed**: wrong request-post doorbell/descriptor format, wrong queue index/phase, or IOC not actually accepting operational queue traffic.
- **Reply-post ring DMA/address setup is wrong**: wrong address width, endian conversion, alignment, queue depth, descriptor format, or IOC_INIT facts fields. IOC Facts and IOC_INIT working reduce the chance of gross BAR failure but do not validate every ring field.
- **DMA mapping / IOMMU issue**: allocated DMA IOVA may not be usable by this PCI requester or controller firmware; addressability or cache/coherency assumptions may be wrong. Check actual `IOBufferMemoryDescriptor`/DMA allocation contract and PCI requester mapping, not just that addresses fit 32 bits.
- **Host ring interpretation/acknowledgment is wrong**: descriptor type/phase, address masking, read barrier, reply-post index update, or interrupt-status handling. An empty ring can mean no write, or a stale/incorrect host view.
- **Interrupt configuration or masking**: MSI vector and host interrupt mask may be wrong. However this CONFIG probe polls the reply ring, so “MSI delivery is broken” alone does **not** explain the empty descriptor unless firmware/queue progress depends on interrupt ack or the ring read is itself wrong.
- **Stale/incorrect IOC state or firmware**: H200 firmware/BIOS/IT firmware may differ from assumed MPI2 revision or be in a state not handled by this startup path.
- **Request contents differ from MPI2 spec/reference**: IOC Page 8 request has to match the controller's actual request-frame requirements. Validate exact layout and all field values against FreeBSD's SAS-2 path and the MPI2 header definitions.

The Build 28 trace’s key values (indices and all-ones descriptors) are symptoms, not root-cause proof. One extra clue is `HIS=0x40000008`: the reply-descriptor interrupt status bit is set while the host reads every post-ring slot as empty. Since IOC_INIT clears interrupt status before queue traffic, this points to a mismatch between the controller's completion indication and the CPU-visible ring contents. It raises the priority of checking DMA mapping/cache visibility, ring address/ownership, and whether the interrupt status is stale or generated by a different cause; it still does not prove which one is wrong. Capture one attempt with all request bytes, descriptor words, relevant queue bases/depths, request-post register before/after, descriptor ring bytes before/after, reply-free/post indices, IOC state, and bounded time series. Avoid logging serial numbers or SAS addresses.

### Build 35 hardware result

`work/diagnostics/build35-runtime-20261218-190153.tar.gz` resolves the earlier queue-mapping failure and moves the failure to reply-frame consumption:

- Build 35 matched the H200, read IOCFacts, and completed IOC_INIT in about 47 ms.
- Explicit DMA synchronization and mapping validation now pass for both the 4096-byte request pool and 3072-byte free/post queue region (`matches=1`).
- The CONFIG Page Header request is consumed. The IOC posts an address-reply descriptor with SMID 2 and a mapped reply frame at `0x69961000`.
- The CPU then sees a zeroed reply header (`Function=0`, `MsgLength=0`) and rejects it. No CONFIG page, SAS discovery, target registration, or SCSI command has been proven.
- Builds 33/34/35 all provide independent evidence that the earlier failure changed from a timeout / ring visibility issue to a reply-frame CPU-view issue. The successful descriptor and correct SMID substantially narrow the fault to reply-frame DMA synchronization, address mapping, or IOC response contents.

The next candidate uses a distinct scratch `IOBufferMemoryDescriptor` as the destination of `IODMACommand::PerformOperation(Read)`, then copies the completed bytes into the DEXT's reply-frame buffer. This avoids reading DMA data back into the descriptor that also owns the DMA mapping. The API contract explicitly defines the `data` argument as the destination for a read from the DMA mapping. The result must be checked on the H200 with the first 32 reply bytes logged before parsing. Do not infer success from a successful `PerformOperation` status alone.

### Build 36 collection correction

The archive `build36-runtime-20261218-193047.tar.gz` is **not** a Build 36 runtime result. Its sample says no Build 36 process was found, and its process list contains Build 35 PID 43283. Collection happened before the stale Build 35 process was stopped. The captured CONFIG success descriptor and empty reply are another Build 35 attempt, so the new scratch-buffer code remains untested on hardware.

There was also a host-app selection error. The Build 36 install script used `open <versioned-app-path>`, but Launch Services resolved the duplicate bundle identifier to legacy `/Applications/H200Host.app` version 0.4.16 build 20. Activating from that old host caused systemextensionsctl to show Build 20 active while Build 36 was terminating for upgrade. The installer now launches the executable inside the versioned app directly. The old Build 20 DEXT must be stopped only if the existing guarded helper verifies Build 36 is queued for replacement and the H200 has no attached service or busy PCI provider. Then launch the versioned Build 36 host and collect a fresh log that explicitly contains `Start enter build=36` before evaluating the scratch-buffer fix.

The next activation attempt returned OSSystemExtensionErrorDomain code 4. Apple's error enum defines this as `extensionNotFound`. The sysextd trace narrows this case further: it resolved the Build 36 DEXT at the versioned app path, then logged `activateDecision found two entries` for the same team and bundle identifier. The registry showed Build 20 active and Build 36 terminating for upgrade. This duplicate live/pending registration is the immediate blocker. Use `work/stop-stale-h200-build20.command`, which checks both exact versions and refuses to signal if an H200 service is attached or the PCI provider is busy. After Build 20 exits, retry from the Build 36 host and confirm the registry has one active Build 36 entry before collecting runtime data.

Follow-up check: the guarded stop helper found no process whose on-disk bundle identifies as Build 20. The only H200 DEXT process found was PID 64072 under a system-extension directory whose current bundle Info.plist identifies as Build 36. No `H200Driver` service was registered and the PCI provider reported `busy 0`. System Settings shows one H200 Driver Extension toggle enabled. This means process signaling cannot clear the conflicting Build 20 registry entry. The next supported recovery step is to disable the H200 extension from System Settings, verify the registry state, then reactivate only the versioned Build 36 host. The UI action must be approved at action time because it changes a security-sensitive DriverKit extension state.

### Earlier DMA allocation fix


Build 35 is the evidence that the separate-view synchronization work is materially useful: mapping validation changed from false in Build 34 to true in Build 35, and CONFIG now receives a descriptor instead of timing out. The remaining zero reply frame is a separate stage and is not explained by the descriptor-length fix alone.

### B. DriverKit / lifecycle startup failure — Build 19 unresolved; Build 28 localized later

- Build 19’s delayed `start fail` could be an earlier synchronous wait, timeout, or a different build path. Its sample lacks symbolized work-thread frames and phase logging.
- Build 28 adds phase logs and demonstrates that `Start()` returns immediately; the lengthy failing operation is inside `UserInitializeController`’s bounded MPI request wait, not in the superclass `Start()` itself.
- No evidence shows Build 28 stuck in `RegisterService()`; it returns from `UserInitializeController` after the queue timeout and DriverKit closes the service.
- No evidence says DriverKit callbacks are waiting on MSI on the same queue. Validate with a new Build 32 trace rather than extrapolating from Build 19.

### C. PCI resource / entitlement / matching — mostly passed in Build 28, still verify on Build 32

- Build 28 proves matching sufficiently to instantiate `H200Driver`, opening its provider, reading config space, mapping BAR, enabling memory decode, and reaching IOC Facts.
- Build 32 activation succeeded after cleanup, but its runtime match is unverified.
- A match does not prove that the correct PCI function/BAR/interrupt vector or DMA requester mapping is being used.
- Keep `IOPCIMatch` constrained to the intended H200 identity. Do not weaken matching just to force probe; verify the exact subsystem and function before touching controller registers.

### D. Event, discovery, SCSI, and disk publication — not yet reached/proven

- Because CONFIG queue probe fails, EVENT_NOTIFICATION, PORT_ENABLE, SAS_DISCOVERY / topology event handling, CONFIG SAS pages, target creation, and SCSI commands remain untested on physical hardware.
- Synthetic tests validate software logic only. They cannot establish hardware ring DMA, firmware behavior, MSI, or macOS target publication.
- The current DEXT is read-only and has no authorized write path; do not treat disk write tests as necessary for first proof.

## Step-by-step next diagnosis

### 1. Capture the current Build 32 runtime

Run the existing local collector after activation settles:

```sh
/Users/tarek/Documents/Codex/2026-12-15/ha/H200DriverKit/work/collect-build32-runtime.command
```

Expected questions for its archive:

- Is Build 32 present as a process and is the `H200Driver` service attached to the expected PCI function?
- Do `Start`, `UserInitializeController`, IOC Facts, IOC_INIT, and CONFIG probe each have entry/exit records?
- Does the current build still fail at CONFIG function 4, or did the failure move?
- If it fails, do `sysextd` / kernel logs report an actual DriverKit termination, timeout, PCI detach, DART/IOMMU error, or merely a returned error?

### 2. Make the queue probe decisive, one variable at a time

- Add/retain a short ring trace around one CONFIG request: request descriptor words, post register/index before and after, request frame bytes, queue DMA addresses and sizes, post/free ring entries, IOC doorbell and interrupt status at fixed bounded intervals.
- Verify the exact request descriptor and queue initialization against `sys/dev/mps` for SAS2008/MPI2, especially IOC facts processing, IOC_INIT, reply descriptor post ring, reply free ring, and request post format.
- Compare the hardware-observed indices and descriptor contents with FreeBSD's expected ownership transitions. Check little-endian conversions, barriers, ring depth/empty-slot semantics, and reply-frame address decoding.
- Independently verify the DMA API contract for each queue buffer: mapping is prepared, IOVA belongs to this PCI device, alignment and segment count meet MPI2 requirements, and descriptor pages remain retained until a confirmed IOC reset. “Address under 4 GiB” is necessary only if the negotiated firmware/queue format requires it; it does not prove that mapping is valid.
- Confirm whether request-post is MMIO or memory queue for this IOC mode and that the host writes the exact register/index required by the MPI2 descriptor format.
- Use one reversible experiment per build. Do not combine ring layout, interrupt, and reset changes into one attempt.

### 3. Separate polling from interrupt correctness

- Since CONFIG timeout polls the post ring, first establish whether the IOC consumes the request and writes a reply with interrupts masked/enabled consistently with the H200 hardware specification.
- Record MSI capability, vector count, actual configured vector, interrupt enable/mask/status before and after IOC_INIT, and interrupt callback counts.
- If reply descriptor appears only after interrupt enable/ack, isolate that behavior and correct the interrupt path; if descriptor never appears, keep investigation on request consumption/DMA/protocol.
- Do not synchronously wait for a callback on a serial queue that is executing the initiating method. Use timer/polling with bounded waits during `UserInitializeController`, or move asynchronous work to a distinct registered queue.

### 4. Only after CONFIG queue probe passes

Proceed in order: EVENT_NOTIFICATION reply → PORT_ENABLE reply → SAS discovery event → CONFIG SAS device/expander pages → target publication → INQUIRY / READ CAPACITY → a small read-only block read → sustained read/error recovery. Keep writes disabled for these milestones.

### 5. Close the lifecycle and failure cleanup checks

- Force a timeout at each startup step in simulation and verify all queue DMA remains retained whenever the IOC could own it.
- Check `Stop()` / destruction / `IOPCIDevice::Close()` paths for all early-return points, including a failure after IOC_INIT. Do not free IOC-owned DMA unless an IOC reset is confirmed.
- Verify interrupt/timer sources are disabled and their actions/queues released exactly once, including partial setup failures.
- Test activate → start-fail → retry and disable → enable sequences without leaving duplicate extension states. Build 32’s activation conflict was resolved by terminating only the stale Build 28 instance, not by resetting system-extension state.

## Upstream references and what they can teach us

| Reference | Useful for | Not a drop-in solution |
| --- | --- | --- |
| [FreeBSD `sys/dev/mps`](https://github.com/freebsd/freebsd-src/tree/main/sys/dev/mps) | Primary BSD-2-Clause reference for MPI2 IOC facts, IOC attach/queue setup, request/reply rings, CONFIG pages, events, and SAS discovery on SAS2008. Compare equivalent protocol steps and ownership transitions. | It uses FreeBSD bus-DMA, bus-space, locking, taskqueue, CAM, and interrupt abstractions. Those calls cannot be mechanically renamed to DriverKit APIs. Keep OS adaptation separate and preserve its license notices for any copied code. |
| [Apple SCSIControllerDriverKit: `UserInitializeController`](https://developer.apple.com/documentation/scsicontrollerdriverkit/iouserscsiparallelinterfacecontroller/userinitializecontroller) | Confirms it is the first controller method; says allocate resources there and describes default, interrupt, and auxiliary serial queue separation. | Does not define MPI2 or SAS2008 protocol behavior. |
| [Apple PCIDriverKit](https://developer.apple.com/documentation/pcidriverkit) | Provider/matching, PCI configuration and memory access, and PCI transport entitlement model. | Does not supply a storage protocol or guarantee a particular H200 DMA mapping. |
| [Apple IOPCIFamily PEX8733 PCI DEXT, noted by Apple DTS](https://developer.apple.com/forums/thread/779842) | Apple DTS identifies a small functional PCI DriverKit implementation in Apple’s IOPCIFamily source; useful API/interrupt pattern reference. | Different PCI device; no MPI2, SAS, or SCSI target logic. Respect Apple source license terms. |
| [mrmidi/ASFireWire](https://github.com/mrmidi/ASFireWire) | Public, substantial DriverKit + PCIDriverKit + SCSIControllerDriverKit project; real PCI bring-up, DMA, interrupt, SCSI host controller, logging, and hardware evidence workflow. Its license is Apache-2.0. | OHCI FireWire/SBP-2 is a different bus/controller protocol. Use as architecture/API reference; do not import protocol logic into the SAS core. |
| [joaquinbejar/iSCSIKit](https://github.com/joaquinbejar/iSCSIKit) | SCSI DEXT, host activation, framework tasks, diagnostics, and storage integration patterns. | Software/iSCSI buffer flow is not physical H200 DMA; avoid substituting CPU buffer copies for the PCI device IOVA. Review its current license before reuse. |
| [DanBurkhardt/DriverKitUserClientSample](https://github.com/DanBurkhardt/DriverKitUserClientSample) | Host app and system extension request patterns. | Not a PCI or SCSI controller implementation. |
| [OpenJoystickDriver install helper](https://github.com/xsyetopz/OpenJoystickDriver/blob/main/Scripts/Build/install.sh) | Example of waiting for a prior activation request before issuing another. This was a plausible hypothesis for earlier error 4. | Build 32 logs proved a concrete duplicate registration conflict in this case; the helper is not the root fix for MPI queue timeouts. |

### License boundary

The project’s stated BSD-2-Clause requirement fits FreeBSD `mps` as the primary source. Linux `mpt3sas` is GPL-2.0 and should remain a behavioral/reference-only source if the repository must stay BSD-2-Clause. ASFireWire is Apache-2.0 and can be studied separately; any reuse must retain its notices and comply with Apache-2.0. Apple open-source code is under Apple’s own license terms. Record provenance at file/function level before copying any upstream implementation.

## Build and test evidence

- Previous host-side simulation suite passed its recorded cases, including queue wrap/timeouts and simulated IOC/SAS/SCSI behavior. This is not a physical-H200 test.
- The Build 28 runtime archives provide the first strong hardware bring-up evidence: IOC Facts and IOC_INIT work; ordinary MPI CONFIG queue reply does not.
- Build 32 is enabled after stale-entry cleanup. The available live log read confirms two failed runtime starts, both at the CONFIG queue checkpoint; a post-success archive still has not been written to `work/diagnostics/`.
- The new uninstalled candidate Build 33 (`0.4.28`) compiles with `--bringup --debug`; the full DriverKit personality/lifecycle verification and host simulation suite pass after adding the DMA descriptor length fix. It has not been signed, installed, activated, or tested on the physical H200.
- No evidence currently supports “disks detected”, successful target publication, or any disk read/write operation.

### Build 36 live activation and CONFIG trace

After disabling the stale registry entry and stopping its remaining DEXT process, System Settings showed the H200 extension disabled. Re-enabling it and activating from the directly launched versioned Build 36 host resulted in the host reporting Build 20 disabled and Build 36 enabled. This resolves the duplicate activation state for this attempt.

The live Console kernel messages identify the current hardware failure more precisely:

- The `H200Driver` service object exists under `pci1000,72`, but IORegistry marks it `!registered, !matched`; no SCSI targets are published.
- The PCI function is matched to the H200 DEXT (`driver-child-bundle=com.tarekwasfy.h200.driver`), reports MSI mode, and is busy while controller initialization runs.
- Build 36 gets through IOC Facts and IOC_INIT, then the first polled MPI CONFIG request (function 7, SMID 2) times out. The request bytes begin `07 00 00 00`; the default request descriptor is logged as `0x00000000:0x00020008`.
- At timeout, the software post-ring index is still 0 and the next descriptor is `0xffffffffffffffff`; the free-ring index is 255. `HIS=0x40000008`, so the IOC's host interrupt status changed to include the reply-descriptor interrupt bit even though the expected descriptor slot remains unused from the driver's view.
- The following EVENT_NOTIFICATION request also fails, and controller startup returns result 6. Discovery, CONFIG page enumeration, SCSI target registration, and disk I/O have not been reached.

This is not evidence that the interrupt callback blocked `Start()`: Build 36's start path uses bounded polling for the first CONFIG operation, and the log shows that it times out. The strongest current clue is a disagreement between the IOC's completion/interrupt state and the host-visible reply-post queue. A broken MSI delivery alone is insufficient to explain the empty queue because CONFIG is polled. Candidate causes remain descriptor/ring address or format, DMA visibility/cache synchronization, IOC queue initialization fields, and incorrect interpretation of the reply interrupt status.

Next experiment should be a no-write CONFIG-only hardware candidate that records a bounded time series of (a) raw 64-bit post descriptor before CPU consumption, (b) reply-post index register, (c) reply-free index register, (d) HIS/HIM, and (e) first and actual reply-frame bytes after `syncForCPU`. Capture the entire successful IOC_INIT queue fields and exact CONFIG request/descriptor words. Compare that trace with FreeBSD `mps` queue setup and request-post ordering. Change only one queue variable per build. Do not retry a timed-out SMID or release its DMA until a confirmed IOC reset, since firmware may still own the memory.

## Start-path audit after Build 36

The controller-write path is present and was reached by Build 36: PCI memory decoding and bus mastering are enabled and read back before IOC_INIT; the MPI handshake writes the doorbell; IOC_INIT publishes the request/reply queue addresses; the request poster writes both descriptor words to BAR1. This is distinct from SCSI write commands. `DriverKitScsiTasks::submit()` currently rejects write-direction requests and uses the fail-closed read-only CDB allowlist.

The Build 36 trace prints `fn=7` and request word `0x07000000`. The source review found a concrete diagnostic bug: `executeBytes()` labeled every polled command timeout as `H200 CONFIG`, including EVENT_NOTIFICATION (function 7). The label therefore did not prove the CONFIG probe timed out. Build 37 now uses a generic `H200 MPI` timeout label, checks the actual function byte against the expected function before posting, and logs the session result by name as well as number. A same-attempt mismatch between the stage result and request function remains worth checking, but prior logs do not establish one because there was no per-attempt correlation.

### Remaining candidates, ordered by evidence

1. **Request/reply DMA and queue mapping (highest priority).** IOC_INIT reaches Operational, but normal request completion is not reliably visible. Check the exact IOC_INIT bytes and all three DMA addresses/depths against IOC Facts and FreeBSD `mps_init_queues()` / `mps_send_iocinit()`. Capture the entire post ring and indices through the same DMA mapping after timeout. Build 34/35 moved the symptom between a timeout, descriptor visibility and reply-frame visibility, so CPU-vs-device view and address mapping remain live candidates.
2. **Trace attribution / function mismatch.** Correlate each `Start enter build=37` with one PID, monotonic timestamp, and the same startup-attempt identifier on every phase. Current kernel log entries are attributed to the DEXT bundle but lack a per-attempt ID, so interleaved or stale phase lines can mislead. Build 37 fixes the generic timeout label and adds the request-vs-expected function check; retain both values in the next capture.
3. **Request post register ordering.** The poster writes low and high descriptor words as two MMIO writes. Compare the exact values, endianness, ordering and any required barrier/readback with the SAS2008 MPI2 protocol and FreeBSD `mps_enqueue_request()`. Do not change to a different ordering without device evidence.
4. **Reply-post ownership and index semantics.** Validate the IOC's initial post index, host index, sentinel format, descriptor type, SMID and reply-frame address. Ensure the actual hardware ring allocation—not a copied diagnostic buffer—is read after the required DMA synchronization. Verify the host index is advanced only after a fully published descriptor.
5. **DriverKit DMA API semantics.** Current code uses `PrepareForDMA` per region and `PerformOperation(Write/Read)` for sync. Confirm the device-specific IOVA belongs to the PCI requester and is contiguous below 4 GiB; log each region's purpose, address, size and PrepareForDMA segment count. The successful preflight comparison proves a DriverKit API copy path, not that the H200 can DMA to every address.
6. **Interrupt setup is not yet a leading explanation.** The failing CONFIG path polls the reply ring synchronously; MSI delivery alone cannot explain a missing descriptor. The interrupt is configured before IOC_INIT, masked during bring-up, then enabled by `UserStartController`. Only revise MSI mask/ack logic if the next trace shows the device completed a request but the host consumer did not run.
7. **Timeout policy.** CONFIG currently waits 5 seconds. FreeBSD's Page 8 command waits up to 60 seconds, but copying that timeout would keep DriverKit's synchronous initialization blocked much longer and would not fix a ring that never receives a descriptor. Keep the bounded timeout until the trace demonstrates a late valid completion; do not retry an uncertain SMID without a confirmed reset.
8. **Failure cleanup / DMA ownership.** `destroyState()` previously cancelled/released dispatch resources before attempting IOC reset, then returned on reset failure with partially torn-down pointers. It also discarded the state pointer on `Stop()`. The teardown now confirms reset before releasing queues, DMA, or dispatch resources, stores an unquiesced state back in `ivars` for a later Stop retry, and deliberately pins the final allocation if `free()` occurs while reset remains unconfirmed. This prioritizes DMA safety over reclaiming memory; that exceptional path still needs hardware validation.
9. **SAS discovery and disk access are downstream, not current blockers.** EVENT_NOTIFICATION, PORT_ENABLE, SAS discovery completion, CONFIG SAS Device pages, target publication and SCSI reads are not proven until the first normal CONFIG request returns a validated reply.

### Relevant upstream sequence

FreeBSD's BSD-2-Clause `mps_config_get_ioc_pg8()` constructs a CONFIG function PAGE_HEADER request for IOC Page 8 with no data buffer, then waits for a command completion and validates IOCStatus. This matches the driver's intended first operational queue probe. FreeBSD's wait is longer (60 seconds), but that is not a reason by itself to stretch DriverKit's synchronous callback. The next comparison should focus on the command descriptor, DMA addresses, IOC_INIT fields, reply descriptor and sync semantics, not on drive data writes.

## Build 42 to 43: IOC fault at startup

Build 42 observed doorbell `0x40000501` on the SAS2008 before enabling DMA. The previous message-unit reset did not reach READY. This is a different failure from the earlier operational CONFIG timeout. The available trace does not establish the underlying firmware fault cause.

Build 43 adds a guarded diagnostic reset based on FreeBSD's [mps reset path](https://github.com/freebsd/freebsd-src/blob/main/sys/dev/mps/mps.c). It checks for a faulted, non-busy IOC without a PCI peer owner, requires PCI bus mastering to be off, unlocks diagnostic writes, and waits for READY with bounded timeouts. It does not publish queue addresses until recovery succeeds.

The full offline suite passes, including simulated unlock failure, reset timeout and peer ownership. The signed app is installed separately. Hardware recovery, SAS discovery and disk access remain unverified for Build 43. A diagnostic reset can temporarily take attached drives offline.
