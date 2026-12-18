# DriverKit development

The `H200Driver` DEXT class is implemented in `H200Driver/`. The manual
system-extension activation flow is in `Host/main.swift`. See the
[project README](../README.md) for build instructions, signing, and known
limitations.

The host bundle ID is `com.tarekwasfy.h200`; the DEXT bundle ID is
`com.tarekwasfy.h200.driver`. The DEXT requires DriverKit, PCI Transport, and
SCSI Controller entitlements. Development entitlements allow a wildcard PCI
match; the personality itself limits matching to the Dell H200.

Personality switches are defined in `H200Driver/Info.plist`.
`H200EnableControllerBringup` and `H200EnableIOCFacts` are off by default.
Build options affect only the generated bundle.
The DriverKit submission path is strictly read-only. The legacy
`H200WritableSASAddress` personality key is ignored and cannot authorize a
write or unknown CDB.

## Startup and queue ownership

The synchronous initialization path reads IOC Facts, performs IOC_INIT,
registers SAS events, and issues PORT_ENABLE with bounded waits. It does not
wait for SAS discovery or enumerate targets before returning. Discovery and
CONFIG-page scans run later from the timer on the controller's default serial
queue. If firmware has not completed discovery after 60 seconds, the driver
logs controller and reply-ring state once and keeps the IOC operational so a
late discovery event can still publish targets; it does not reset the HBA just
because that event was delayed or missed.

The IIG-declared `AuxiliaryQueue` and the `InterruptQueue` are created and
registered from `UserInitializeController()`, as required by the
SCSIControllerDriverKit queue setup sequence. The interrupt dispatch source
uses the registered interrupt queue. Both queues are transferred to the
controller state during initialization. `Start()` immediately delegates to
the SCSI family so it can establish the service and invoke that callback.

That default queue is the only consumer of reply descriptors and the only
queue that touches MPI controller state. The interrupt source runs on
`InterruptQueue`; its handler only schedules the default-queue timer. Target
creation and removal run through the generated asynchronous IIG action bound
to `AuxiliaryQueue`. This keeps synchronous framework target calls off the
default queue, where callbacks such as `UserInitializeTargetForID` must run.
The queue split follows Apple's SCSIControllerDriverKit queue and target
creation guidance. The removal call uses the same auxiliary queue to avoid
holding the controller queue across framework callbacks.

FreeBSD `mps` performs controller setup and event-driven SAS discovery in
separate phases: `mps_attach()` gathers IOC information and allocates queues,
while the SAS event/taskqueue path handles discovery and later CONFIG scans.
This port follows that sequencing model; its DriverKit queue and lifecycle
code is platform-specific and is not copied from the BSD taskqueue layer.

All startup-phase logs use monotonic elapsed time and avoid printing SAS
addresses. The historical Build-19 failure after about 65.5 seconds remains
unlocalized because its archive has no phase markers. The new offline build
cannot establish whether the physical H200 starts or publishes targets.

Build 27 added a failure-only snapshot when a polled MPI command times out:
the complete reply-post ring occupancy (with up to four descriptors), its
depth and host indices, interrupt registers, IOC doorbell, and the submitted
request frame's DMA address. This helps distinguish a command that the IOC
never consumed from one whose reply was posted somewhere the host missed.

Build 28 sends the read-only IOC Page 8 header request before event
registration, following FreeBSD `mps_config_get_ioc_pg8()`. Its result tells
the next hardware run whether ordinary request/reply queue traffic works
independently of EVENT_NOTIFICATION.

The direct build uses `iig`, Clang, and Swift from the selected Xcode
installation. Regenerate the Xcode project with
`tools/generate-xcode-project.py`. The direct build check does not replace
Xcode signing or hardware verification.

### Controller initialization writes and disk write policy

Bring-up necessarily writes PCI command bits (memory decoding and bus mastering),
MPI doorbell words, queue indices, and MPI request descriptors to the H200. These
writes initialize and operate the controller; they are not SCSI data writes to
attached drives. The first-test SCSI path remains fail-closed and accepts only
its explicit read-only CDB allowlist. Do not remove the `H200EnableControllerBringup`
gate to solve a queue timeout: the current hardware run already reached IOC_INIT
and failed on the first operational MPI request/reply checkpoint.
