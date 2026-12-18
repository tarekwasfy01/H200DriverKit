# H200 DriverKit

<p align="center"><img src="assets/h200-popart.png" width="256" alt="Neon pixel-art Dell H200 SAS PCIe controller"></p>

Experimental macOS DriverKit driver for LSI/Broadcom Fusion-MPT MPI2 SAS
controllers. The current PCI profiles cover SAS2004, SAS2008, SAS2108, SAS2116,
SAS2208, and SAS2308 IDs documented by FreeBSD `mps`; the same SCSI/MPI2 core is
shared across these profiles. Build 40 remains the installed test bundle for
the Dell H200. Source changes after Build 40 are a broader candidate and need a
new signed build before they reach the machine.

**Hardware status (2026-12-18):** Build 39 reached `Start()` and returned
success immediately, then observed IOC doorbell `0x40000501` (FAULT). It did
not hang in Start or wait for MSI and did not enable DMA or publish targets.
Build 40 adds a guarded Message Unit Reset for an explicitly faulted IOC before
bus mastering, then requires READY. The Build 40 host status query reports it
enabled and Build 39 disabled; runtime logs for this new attempt still need to
be collected. No disk-write CDBs are enabled.

The current source broadens PCI matching from Dell H200 subsystem `1028:1f1c`
to explicit Fusion-MPT MPI2 vendor/device IDs. The provisioning profile grants
a masked PCI match. Only the SAS2008 H200 is connected and hardware-tested so
far; other listed families are candidate profiles, not confirmed hardware
support. SAS3008/MPR is not matched yet.

The host app's **Deactivate** action requests deactivation from macOS. For
v0.4.9, macOS accepted the request but deferred completion until reboot.
`kernelmanagerd` refused to stop the extension with code 38, and the driver
received no `Stop` call. If authorization is required, the app opens System
Settings.

The bring-up build enables debug logging. The current DEXT code permits only
its read-only CDB allowlist and rejects every host-to-target data transfer;
`H200WritableSASAddress` does not enable writes. A hardware test can still
briefly take the controller and attached drives offline. Do not use system,
EFI, or OpenCore drives on the H200 for an initial test.

The latest crash report confirmed a cleanup crash caused by `Cancel(nullptr)`;
both dispatch-source cancellation calls now use valid no-op callbacks. Offline
tests pass. After reboot, inspect `systemextensionsctl list`, the H200 kernel
log, and its IORegistry subtree again.

## Build and verification

```sh
./tests/verify-offline.command
./tools/verify-driverkit.command
./tools/build-driverkit.sh --bringup --debug
```

The last command creates an **unsigned** development bundle at
`build/driverkit/H200Host.app`. It does not install or activate anything.
Without options, controller initialization remains disabled. `--probe` only
reads IOC Facts; `--bringup` enables initialization and SCSI; `--debug` adds
diagnostic metadata. These options affect only the generated bundle.

## Implementation and limitations

- The DriverKit adapter implements PCI matching, BAR access, DMA, MSI, IOC
  initialization, discovery, and SCSI completion.
- SCSI controller initialization reports the required DMA constraints to
  DriverKit. The adapter requests one four-byte-aligned data segment per task.
- Task management, watchdog, event ACK, and topology reconciliation are
  implemented. On failure, I/O stops and DMA is released only after a
  confirmed IOC reset. If reset cannot be confirmed, memory is retained.
- Removed target IDs are not reused during the same session. Processing stops
  if target IDs are exhausted.
- Sleep/wake attempts to resume with stable target IDs after a confirmed reset
  and PCI revalidation. I/O remains stopped on failure. This path has only
  been checked offline.
- The DriverKit adapter is strictly read-only: it rejects host-to-target data
  transfers and every CDB outside its explicit read-only allowlist. The
  `H200WritableSASAddress` personality key is not honored by this build.
- Runtime behavior, signing, activation, DMA coherency, and real hotplug and
  recovery paths still need hardware verification.

## Development signing

Signing requires a valid local code-signing certificate and matching DriverKit
and host development profiles. Keep profiles and private keys out of this
repository.

```sh
./tools/sign-development.py --identity "SIGNING IDENTITY NAME" \
  --driver-profile /path/to/driver.provisionprofile \
  --host-profile /path/to/host.provisionprofile
```

The output is written to `build/signed/H200Host.app`. The script writes XML
plist entitlements, generates XML and DER slots, and verifies the CMS
signature, profile certificate, and embedded values. This local check
separates cryptographic integrity from macOS system trust. `codesign --verify`
also checks current system trust, which currently fails on the test machine.
Apple checks the actual authorization during activation. The host app provides
manual activation and deactivation. A development signature does not permit
general distribution.

```sh
./tools/verify-signed.py build/signed/H200Host.app
```

If the local signing identity is available as a certificate and key,
`tools/sign-with-temporary-keychain.py` can import it into a temporary
keychain. Run `--help` for options. The script removes the temporary keychain
and restores the search list afterward. Keep keys and profiles outside the
repository.

Signed local bundles and profiles belong under `build/` and are not versioned.
`--probe` does not initialize the IOC, but still requires system-extension
activation. `--bringup` may initialize the controller and reset it after
errors. Identify every attached drive before a hardware test.

## Diagnostics

```sh
./tools/collect-boot-logs.py
```

The collector exports H200 messages from the first ten minutes after startup
to `~/Library/Logs/H200DriverKit`. It retains at most ten files for up to 30
days. The `H200Debug` driver switch adds metadata without SCSI data buffers.
System log retention and permissions may limit entries. `--full-boot` queries
the entire session; large log archives may exceed the query timeout.

To collect logs at every user login, optionally install and remove the
LaunchAgent:

```sh
./tools/install-boot-logger.py install
./tools/install-boot-logger.py remove
```

The agent was not installed by the build. If the checkout moves, remove the
agent and install it again from the new location.

## Layout and licenses

- `src/` — shared protocol core and older KEXT adapter
- `driverkit/` — DEXT, host app, entitlements, and compatibility headers
- `H200DriverKit.xcodeproj/` — Xcode project
- `tests/` — offline simulations and checks
- `vendor/mpi2/` — MPI2 headers
- `licenses/`, `NOTICE`, `LICENSE` — upstream notices and BSD-2-Clause license

The older KEXT documents under `docs/` describe a separate KEXT prototype and
its test procedure.

## KEXT test build

```sh
./tools/build-kext-readonly.sh
./tools/check-kext.sh
```

The build enables only the H200 SCSI path, blocks write CDBs, and enables debug
logging. It does not install anything. `check-kext.sh` runs
`kmutil print-diagnostics` without staging. For the local unsigned build,
macOS reports invalid file ownership and a missing signature. Symbol
resolution also points to two references in `com.apple.kpi.private`. This
KEXT is not ready for ordinary distribution. No KEXT load was attempted. A
regular KEXT test on current macOS versions requires system authorization and
usually a reboot. The EFI remains unchanged.

## PCI authorization on the test system

Version 0.4.0 limits the PCI entitlement to `1000:0072`. At startup, macOS
still reported `provider entitlements check failed`. IORegistry showed a
`built-in` property with value `00` on the H200. The published
[IOPCIDevice implementation in IOPCIFamily](https://github.com/apple-oss-distributions/IOPCIFamily/blob/main/IOPCIDevice.cpp)
checks whether the property exists and also requires
`com.apple.developer.driverkit.builtin`. The local profile does not include
that authorization. Apple must confirm whether it can be granted for this
project. The published source may not exactly match the installed kernel. The
EFI was not changed. The activated extension did not run after PCI
authorization was denied, and deactivation required an additional macOS
authorization that was not completed.

For a read-only summary without serial numbers or raw system logs, run
`./tools/diagnose-h200.py`. For an Apple support request, include the PCI ID,
subsystem ID, `built-in` property, and error message. Ask whether the required
DriverKit built-in authorization is available for this hardware.

If Apple grants `com.apple.developer.driverkit.builtin` in the development
profile's PCI entitlement, signing can be performed with `--builtin` using
`tools/sign-development.py` or `tools/sign-with-temporary-keychain.py`.
Signing aborts without that authorization. Use
`tools/verify-signed.py --builtin <App>` to verify the result. Editing an
entitlements file does not grant authorization.

Suggested [Apple Developer Support](https://developer.apple.com/contact/)
request:

> Our development-signed PCI/SCSI DriverKit extension matches a Dell H200
> (PCI 1000:0072, subsystem 1028:1f1c). macOS reports “provider entitlements
> check failed”. The provider has a `built-in` property with data `00`.
> The published IOPCIDevice implementation checks for the
> `com.apple.developer.driverkit.builtin` string in the PCI entitlement array.
> Can Apple authorize this capability for our development profile, and what
> is the supported request and signing procedure for this hardware?
