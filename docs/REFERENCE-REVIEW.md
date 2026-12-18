# Reference Review: Generic SAS DriverKit

This document records what the supplied references contribute to this driver.
It distinguishes protocol sources, platform/API guidance, diagnostics, and
unrelated legacy examples. No code from the newly supplied repositories was
copied into this project.

## Directly useful: Apple's SCSIControllerDriverKit and WWDC20

Apple's [SCSIControllerDriverKit documentation](https://developer.apple.com/documentation/scsicontrollerdriverkit)
defines the exact controller superclass and personality keys used here:
`IOUserSCSIParallelInterfaceController`, `IOSCSIParallelFamily`, and
`IOPCIDevice`. It also lists the DriverKit, PCI transport, and SCSI controller
family entitlements. The current DEXT metadata follows that model.

The [WWDC20 PCI and SCSI DriverKit session](https://developer.apple.com/videos/play/wwdc2020/10210/)
provides implementation guidance that maps to the current source:

| Apple guidance | Current implementation |
|---|---|
| Open the PCI session before accessing resources; Close it during teardown. | `UserInitializeController` opens the provider; teardown quiesces/reset-checks before releasing DMA state and closing the provider. |
| Use the memory index returned for a BAR; BAR number and memory index can differ for 64-bit BARs. | `DriverKitPciRegisters` calls `GetBARInfo(kPCIMemoryRangeBAR1, &index, ...)` and uses the returned `index` for MMIO. |
| Keep kernel-originated calls, interrupts, and target creation on separate serial queues. | The DEXT registers `AuxiliaryQueue` and `InterruptQueue`; target create/destroy runs on the auxiliary queue, and the interrupt callback hops to the default queue. |
| Enable interrupt processing in `UserStartController`; do not block target publication on the callback queue. | Interrupt and timer sources are enabled in `UserStartController`; discovery and target reconciliation proceed asynchronously. |
| Use the SCSI task's DMA mapping rather than adding an extra user-space DMA mapping in the hot I/O path. | `DriverKitScsiTasks` uses `fBufferIOVMAddr` as its DMA segment and retains the completion action until hardware completion. |
| Cancel sources and close the PCI session during Stop. | Stop masks interrupts, quiesces/reset-checks the IOC, then cancels dispatch sources and releases resources. |

This supports the current architecture; it does not prove that the controller
firmware reaches READY or that attached disks enumerate. Apple documents the
framework contract, while the actual MPI2 behavior still needs H200 runtime
logs and hardware validation.

## Transfer-size and scatter/gather guidance

Apple's [HBA constraint documentation](https://developer.apple.com/documentation/scsicontrollerdriverkit/iouserscsiparallelinterfacecontroller/userreporthbaconstraints)
requires all seven constraint keys and specifically warns that accurate limits
help prevent intermittent controller firmware buffer overflows. It says global
read/write byte-count limits belong on the DEXT via `SetProperties`, because
`UserReportHBAConstraints` does not accept those keys.

An [Apple Developer Forums report for an LSI 3108 DEXT](https://developer.apple.com/forums/thread/807791)
describes data corruption on large transfers. The author reported that limiting
each SCSI command to 1 MiB and splitting the DMA range into 64 KiB SGL entries
fixed the reproduced CLI integrity tests; their legacy KEXT used 512 KiB
commands. This is a different LSI generation and does not establish a SAS2008
limit. It is, however, direct evidence that a DriverKit HBA must advertise and
enforce conservative per-command limits consistently.

The current first-hardware candidate therefore caps each task at 512 KiB,
reports 512 KiB global and segment byte limits, and splits the framework's
contiguous I/O virtual address into 64 KiB MPI SGE entries. It rejects larger
requests instead of silently truncating them. This is a conservative safety
limit for initial validation, not a measured H200 maximum; raise it only after
read/write data-integrity validation on the SAS2008.

## Diagnostics reference: `lsdsk`

[`lsdsk` 1.2.11 on PyPI](https://pypi.org/project/lsdsk/1.2.11/) is an MIT-licensed
host inventory/reporting tool. Its project description targets Linux and
Windows and aggregates PCI topology, link width/speed, disk identity, and SMART
findings. It is not a macOS DriverKit implementation and contains no H200
controller bring-up path. Its report layout is a useful diagnostic checklist,
but it should not be installed as part of the driver or treated as a macOS
hardware oracle.

## Unrelated or legacy driver examples

[`OS-X-SAT-SMART-Driver`](https://github.com/kasbert/OS-X-SAT-SMART-Driver)
implements ATA SMART passthrough for SAT-capable USB/FireWire enclosures. Its
README describes old OS X kernel-extension support and APSL-based code. It does
not implement SAS controller discovery, MPI2, PCI BAR access, or a modern
SCSIControllerDriverKit DEXT, so it is not protocol code for this project.

[`Legacy-Kexts`](https://github.com/khronokernel/Legacy-Kexts) is a preservation
collection for old macOS kexts, including injectors and drivers for unrelated
hardware. It is useful Hackintosh history but offers no SAS2008/MPI2 backend or
modern DriverKit reference to port.

## Apple open-source source portal

[Apple Open Source](https://opensource.apple.com/) is a portal for Apple source
releases. The SCSI framework reference already recorded in
[`Upstream.md`](Upstream.md) is used for API/lifecycle comparison only; Apple's
framework implementation is not copied into this driver.

## Broadcom document link

The supplied [Broadcom document URL](https://docs.broadcom.com/doc/12353393)
did not return readable document content during review, and searches did not
reliably identify the document. No protocol claims or source changes are based
on that link. A title, working PDF, or corrected document number would allow a
specific MPI2/DMA cross-check.

## Code-use and licensing decision

The generic PCI ID and MPI2 controller work remains based on the BSD-2-Clause
FreeBSD `mps` sources already documented in [`Upstream.md`](Upstream.md). The
new links add platform guidance and diagnostic context, not a compatible SAS
controller implementation. They therefore do not justify widening PCI match
to arbitrary devices or weakening the pre-DMA, reset ownership, or write-policy
checks.
