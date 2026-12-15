# Upstream-Checkouts

Die mitgelieferte Dukzcry-Quelle wurde separat geprüft und liegt als reine Referenz unter `work/reference/dukzcry-osx-goodies-1.2/raid/`. Sie unterstützt MegaRAID und schließt Fusion-MPT aus. Details zu Lizenz, geprüften Archiven und übernommenen Erkenntnissen stehen in [DUKZCRY-REVIEW.md](DUKZCRY-REVIEW.md).

Flache Git-Checkouts liegen in `../../work/upstream/`, relativ zu diesem Projekt. Die MPI2-Header sind aus FreeBSD in `vendor/mpi2/` eingebunden.

| Repository | Revision | Lizenz / Rolle |
|---|---|---|
| [FreeBSD](https://github.com/freebsd/freebsd-src) | `e92294e77717b440442d8737cb0b85c41f867eac` | BSD-2-Clause; primärer portierter MPI2/SAS2008-Treiber `sys/dev/mps`; `sys/dev/mpr` als SAS-3 Vergleich |
| [Apple IOSCSIParallelFamily](https://github.com/apple-oss-distributions/IOSCSIParallelFamily) | `560f74ab0c6f5d9aa6c99675d8e95986b202144d` | APSL; API- und Lebenszyklusreferenz für SCSI-Tasks/Targets; keine Familienimplementierung kopiert |
| [OpenBSD](https://github.com/openbsd/src) | `c58e25ae3d145cd4dca8f496133ef6e0459b11bc` | ISC; unabhängige Referenz für MPI-II, PCI-IDs und SGE-Chaining |
| [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) | `3f750085caa17ec3a7880f11c11bf4f48cd6a164` | APSL-2.0 im Checkout; SDK/ABI-Vergleich |
| [OpenCorePkg](https://github.com/acidanthera/OpenCorePkg) | `81e12068234515f2baf2fb2bc338358dc2de1fcc` | BSD-3-Clause; nur Boot-/Kext-Metadatenreferenz, keine HBA-Logik |
| [Linux](https://github.com/torvalds/linux) | `741be8d29b7ed4f9410ff8e70589e93b816f150a` | GPL-2.0-only; `drivers/scsi/mpt3sas` wird als unabhängige Design-/Recovery-Referenz gelesen; keine Implementierungsblöcke übernommen |
| [illumos](https://github.com/illumos/illumos-gate) | `a3fd9bdeb106e92b9dc9a94e09f6f72fa86bb7d9` | CDDL; `mpt_sas` wird als Topologie-/Hotplug-Referenz gelesen; keine Implementierungsblöcke übernommen |

Der Treiber bleibt BSD-2-Clause. Portierte FreeBSD-Algorithmen und die BSD-2-Clause-Urheberrechts-/Lizenzbedingungen sind in `NOTICE` vermerkt. Linux (GPL-2.0-only) und illumos (CDDL) dienen nur als Referenzen, damit inkompatible Quellcode-Lizenzen nicht unbemerkt in den Kext gelangen. Apple-Quellcode wird nicht kopiert; die API wird anhand der SDK-Header und des IOSCSIParallelFamily-Repositories nachvollzogen. OpenBSD-Code wurde bisher ebenfalls nur zum unabhängigen Vergleich verwendet.
