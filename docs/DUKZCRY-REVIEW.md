# Dukzcry SASMegaRAID and the H200

## Conclusion

The supplied SASMegaRAID source supports MegaRAID controllers. Its README
explicitly excludes controllers without MegaRAID firmware and Fusion-MPT. The
KEXT uses `1000:0073` for SAS2008 in MegaRAID mode. The H200 in IT mode reports
`1000:0072` and requires MPI2/Fusion-MPT. Changing the PCI match alone is
therefore insufficient. The existing implementation based on FreeBSD `mps`
remains the appropriate foundation.

## What we use

- `SASMegaRAID.cpp` is a reference for the `IOSCSIParallelInterfaceController`
  lifecycle, SCSI task completion, DMA constraints, and interrupt handling.
- Reviewing `ReportHBAConstraints` prompted an additional debug log for
  published DMA limits.
- `SYNCHRONIZE CACHE` handling was compared with our MPI2 pass-through. New
  simulator tests check that cache commands remain blocked for the read-only
  target and are encoded unchanged as SCSI requests for an authorized target.
  Actual cache durability needs hardware testing.
- MegaRAID-specific initialization, MFI frames, logical drives, and management
  commands are not being ported to the IT-mode driver. The old source also has
  no identifiable license file. Clarify licensing before copying any code.

## Files examined

The source from `osx-goodies-1.2.tar.gz` is kept as a local reference at
`work/reference/dukzcry-osx-goodies-1.2/raid/`. It is not part of the build.
The archive SHA-256 is
`ff6f073220d7e0bef1fd27299364fca18f9a86aad458a5c49a94495ce89a759f`.

| Archive | Finding |
|---|---|
| `SASMegaRAID.zip` | x86_64 KEXT; match includes `0073`, not `0072` |
| `Full Debug.zip`, `IO Debug.zip` | x86_64 KEXTs with the same PCI selection |
| `Uncontiguous enumeration.zip` | x86_64 KEXT with the same PCI selection |
| `i386.zip` | Contains x86_64 and i386 variants |
| `Unsafe settings unlocked.zip` | Contains only an `Info.plist`, no executable KEXT |
| `Release.zip` | Installer package with an install script; not run |

None of the old binary packages was loaded or installed. Some examined plists
use `com.apple.driver.SASMegaRAID` as the bundle ID, which is not an
appropriate identifier for a separate project. The old architecture and
x86_64 binary alone do not establish compatibility with current macOS.

## Related links

The [HP OpenCore project](https://github.com/BillDH2k/Hackintosh-HP-Z440-Z640-Z840-OpenCore)
mentions Astek Fusion KEXTs for the Z840. Its README does not establish H200
IT-mode support. [ELANSMBus](https://github.com/gokula/ELANSMBus) supports
SMBus touchpads and contains no SAS driver. In the
[forum thread](https://www.insanelymac.com/forum/topic/285197-driver-for-lsi-megaraid-sas-family/),
Dukzcry describes the KEXT as a MegaRAID driver. The PCI-ID distinction is
also reflected in the [Red Hat documentation](https://docs.redhat.com/pt-br/documentation/red_hat_enterprise_linux/7/html/7.8_release_notes/deprecated_functionality).

## Verification

The x86_64 KEXT was rebuilt and checked with `kmutil libraries`. Simulator
tests, including cache commands, passed with AddressSanitizer and
UndefinedBehaviorSanitizer. This KEXT has not yet been tested on the H200.
