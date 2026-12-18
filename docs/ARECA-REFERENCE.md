# Areca Driver References

Reviewed on 2026-12-18 while debugging the H200 DriverKit extension.

## What the linked Areca pages provide

- [Areca RAID card driver page](https://areca.com.tw/products/_driver_raidcard_1110.html) lists `ArcMSRUserSpaceDriver-dext` for macOS 15 and later. This is a useful reference for packaging and operating a modern DriverKit system extension on Intel and Apple Silicon Macs.
- Areca's [Thunderbolt T2 driver page](https://areca.com.tw/products/_driver_t2.html) lists the same ArcMSR DEXT for Areca RAID products, and separately lists `ArcSAS` for Areca non-RAID SAS HBAs as a macOS 10.15-era universal driver. This reinforces the distinction between the DEXT packaging reference and the older SAS HBA driver; neither is an H200/MPI2 implementation.
- [Areca ARC-12x6 adapter page](https://www.areca.com.tw/products/sasadapters-12x6.html) describes Areca RAID adapters. `ArcMSR` speaks to Areca controller firmware and is not an LSI/Broadcom Fusion-MPT protocol implementation.
- Areca separately lists [ArcSAS for SAS adapters](https://www.areca.com.tw/news/press.html). That is closer in product role to a SAS HBA driver, but still targets Areca hardware. Its old macOS package is not evidence that the source is available or reusable.
- Areca publishes Linux `arcmsr` source on its [driver page](https://areca.com.tw/products/_driver_raidcard_1110.html). That implementation targets Areca RAID hardware; it does not implement the H200's SAS2008 MPI2 protocol. Check each source archive's license before considering reuse. Linux GPL source must not be copied into this BSD-2-Clause project.

## Relevance to H200

The Areca DEXT can inform macOS-specific extension packaging, activation, logging, and host-app workflows. Its hardware command path cannot be substituted for the H200's PCI configuration, MPI2 message unit, IOC initialization, request/reply queues, and SAS event handling. The H200 protocol reference remains the BSD-licensed FreeBSD `mps` implementation and MPI2 specifications.

## Local package inspection

The supplied `ArcMSRUserSpaceDriver-dext-20260430.dmg.zip` was verified and mounted read-only. It contains a package that installs a loader app and embeds a universal x86_64/arm64 DEXT. The DEXT personality uses `IOUserSCSIParallelInterfaceController`, is published through `IOSCSIParallelFamily`, and matches Areca PCI vendor `17D3` devices. It requires DriverKit 22.4 or newer. This is strong confirmation that the planned macOS SCSI-family DEXT shape is viable.

The payload is proprietary binary code, with no MPI2 implementation source. It was not copied into the project. `pkgutil --check-signature` did not validate the supplied installer package; neither the loader nor its installer was run. Treat this local package as an architecture reference only unless its vendor signature/notarization is independently verified on the original download.

No Areca package or driver was installed or loaded.

## Mercury Pro LTO / ATTO inspection

The supplied `Mercury Pro LTO 3.1.dmg` was verified and mounted read-only. It contains an `ExpressSAS5_kext_1.09.0f1.pkg`; its payload installs the proprietary `ATTOExpressSASHBA5.kext` for ATTO SAS HBA hardware, plus management utilities. OWC's [Mac setup guide](https://eshop.macsales.com/tech_center/manuals/Mercury-Pro-LTO-Software-Guide-Mac.pdf) says this ATTO HBA driver is required for the LTO target to appear. The LTO and LTFS utilities sit above that HBA layer and do not provide H200 controller code.

This is useful evidence that a production SCSI HBA driver can expose tape targets through macOS, but the inspected package is a Kernel Extension for a different controller, not an open-source DriverKit port. No ATTO or LTO software was installed or loaded. The local package-signature check did not validate the supplied installer package.

## Broadcom references

The supplied [Broadcom document URL](https://docs.broadcom.com/doc/12353393) did not resolve to readable document content during review. The directly relevant official references found instead are the [LSISAS2008 product brief](https://docs.broadcom.com/doc/12352283), the [Fusion-MPT SAS HBA guide](https://docs.broadcom.com/doc/12353246), and the [SAS2Flash quick reference](https://docs.broadcom.com/doc/12353205). Broadcom identifies the SAS2008 as a Fusion-MPT controller and SAS2Flash as supporting Fusion-MPT devices using MPI 2.0. These support the existing choice of the FreeBSD `mps`/MPI2 path.
