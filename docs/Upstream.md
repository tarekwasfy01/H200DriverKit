# Upstream checkouts

The supplied Dukzcry source was reviewed separately and is kept only as a
reference under `work/reference/dukzcry-osx-goodies-1.2/raid/`. It supports
MegaRAID and explicitly excludes Fusion-MPT. See
[DUKZCRY-REVIEW.md](DUKZCRY-REVIEW.md) for licensing, examined archives, and
findings used in this project.

Shallow Git checkouts are located in `../../work/upstream/`, relative to this
project. The FreeBSD MPI2 headers are included under `vendor/mpi2/`.

| Repository | Revision | License / role |
|---|---|---|
| [FreeBSD](https://github.com/freebsd/freebsd-src) | `e92294e77717b440442d8737cb0b85c41f867eac` | BSD-2-Clause; primary ported MPI2/SAS2008 driver in `sys/dev/mps`; `sys/dev/mpr` is the SAS-3 comparison |
| [Apple IOSCSIParallelFamily](https://github.com/apple-oss-distributions/IOSCSIParallelFamily) | `560f74ab0c6f5d9aa6c99675d8e95986b202144d` | APSL; API and lifecycle reference for SCSI tasks/targets; no family implementation copied |
| [OpenBSD](https://github.com/openbsd/src) | `c58e25ae3d145cd4dca8f496133ef6e0459b11bc` | ISC; independent reference for MPI-II, PCI IDs, and SGE chaining |
| [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) | `3f750085caa17ec3a7880f11c11bf4f48cd6a164` | APSL-2.0 in the checkout; SDK/ABI comparison |
| [OpenCorePkg](https://github.com/acidanthera/OpenCorePkg) | `81e12068234515f2baf2fb2bc338358dc2de1fcc` | BSD-3-Clause; boot and KEXT metadata reference only, no HBA logic |
| [Linux](https://github.com/torvalds/linux) | `741be8d29b7ed4f9410ff8e70589e93b816f150a` | GPL-2.0-only; `drivers/scsi/mpt3sas` is read as an independent design/recovery reference; no implementation blocks copied |
| [illumos](https://github.com/illumos/illumos-gate) | `a3fd9bdeb106e92b9dc9a94e09f6f72fa86bb7d9` | CDDL; `mpt_sas` is read as a topology/hotplug reference; no implementation blocks copied |

The driver remains BSD-2-Clause. Ported FreeBSD algorithms and BSD-2-Clause
copyright and license terms are recorded in `NOTICE`. Linux (GPL-2.0-only)
and illumos (CDDL) are references only; this keeps incompatible source-code
licenses from entering the KEXT unnoticed. No Apple source code is copied;
the API is checked against SDK headers and the IOSCSIParallelFamily
repository. OpenBSD code has also been used only for independent comparison.
