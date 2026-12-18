# Generic Fusion-MPT SAS Driver Direction

## First support tier

The DriverKit service uses `IOUserSCSIParallelInterfaceController` and the shared SCSI task path. The current backend targets the **LSI/Broadcom Fusion-MPT 2 SAS** PCI families identified by FreeBSD `mps`: SAS2004, SAS2008, SAS2108, SAS2116, SAS2208, and SAS2308. PCI subsystem IDs are OEM board identifiers, so matching is based on vendor/device IDs rather than Dell's board-specific subsystem ID.

This covers the explicit LSI PCI IDs in `src/MPTDeviceProfiles.hpp`, including Dell H200/H310 and compatible SAS2008 OEM/retail cards, plus the other PCI families listed above. Device matching and profile selection are implemented; successful operation on attached hardware is currently verified only on the Dell SAS2008. RAID/IR firmware behavior and other MPS family chips still need real-device checks. SSS6200 is excluded because it is not a SAS HBA.

## Separate generic plumbing from controller backends

Keep one macOS SCSI/DriverKit layer for PCI lifetime, DMA, interrupts, task callbacks, target publication, logging, and unload. Select a hardware backend by the PCI vendor/device pair. A backend owns its MPI revision, IOC facts, reset policy, queue formats, DMA constraints, SAS events, and known firmware quirks.

The backend uses the MPI2 register, IOC, queue, and SAS paths shared by FreeBSD `mps`. Profiles select exact PCI identities and controller family names. This is a broader candidate set than hardware testing can currently certify; IDs in the source are not a guarantee of firmware compatibility. See the [FreeBSD `mps(4)` hardware list](https://man.freebsd.org/cgi/man.cgi?query=mps) and [FreeBSD's BSD-2-Clause PCI table](https://raw.githubusercontent.com/freebsd/freebsd-src/main/sys/dev/mps/mps_pci.c).

## Checks that remain mandatory

Relaxing the Dell subsystem match is safe because it distinguishes board OEMs, not the controller protocol. It does not justify removing checks that prevent DMA corruption or device takeover:

- Reject an unknown vendor/device backend before enabling bus mastering.
- Do not use DMA until IOC state, queue memory, address width, and initialization are validated.
- Attempt Message Unit Reset only for an explicitly faulted IOC, with a free doorbell and no PCI peer owner; require READY afterward.
- Leave operational, reset-transition, or unknown states alone.
- Keep write CDBs blocked until explicit per-target write authorization exists.
- Stop and unload only after queue/DMA ownership is known to be quiesced.

An optional broad-class diagnostic personality could inventory unknown SAS controllers without enabling bus mastering or issuing protocol commands. It must remain separate from storage attachment.

## Reference images

The inspected Areca DEXT confirms the `IOSCSIParallelFamily` / `IOUserSCSIParallelInterfaceController` pattern, while its matching is restricted to Areca's `17D3` devices and its implementation is proprietary. The OWC Mercury Pro LTO image contains an ATTO SAS HBA KEXT for different hardware. These are platform examples, not reusable H200 protocol sources; see [Areca and ATTO package findings](ARECA-REFERENCE.md).

Apple's SCSIControllerDriverKit and WWDC20 guidance, plus the other user-supplied references, are assessed in [Reference Review](REFERENCE-REVIEW.md).
