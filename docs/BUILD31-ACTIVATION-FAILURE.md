# Build 31 Activation Failure Review

Date: 2026-12-18

## Observed evidence

- Build 31 (`0.4.26`, build 31) was signed, verified against the local development profiles, and copied to `/Applications/H200Host-0.4.26-build31.app`.
- The embedded driver is at `Contents/Library/SystemExtensions/com.tarekwasfy.h200.driver.dext`. Its identifier is `com.tarekwasfy.h200.driver`, package type is `DEXT`, and its build number is 31.
- The host app reports `OSSystemExtensionErrorDomain` code 4 when requesting activation. Apple defines code 4 as `extensionNotFound`.
- Console shows `sysextd` resolving the Build 31 DEXT path, followed by two `package type not SYSX` messages. Build 28 remains disabled and Build 29 remains enabled.
- A deactivation request for the old extension reached `sysextd` but failed with code 13 (`authorizationRequired`). The existing Build 29 was therefore left enabled.
- No `H200Driver` service or SAS targets have been observed. No hardware controller initialization or disk I/O has been demonstrated.
- The type-309 `H200Host` report contains metadata only and no exception stack; it does not identify a host-code crash cause.
- A GitHub DriverKit installer example waits for an activation request already submitted by the app before sending another one. This makes request overlap a plausible contributor to code 4, but does not prove that it caused this particular failure.

## Package-type conclusion

Do not change the DEXT package type to `SYSX`. Apple documents DriverKit bundles as flat `.dext` packages with `CFBundlePackageType = DEXT`; `SYSX` is for other system extensions. The `package type not SYSX` log line alone does not prove that the DEXT metadata is wrong. The activation error remains unresolved and needs system-extension diagnostics after the user approval step.

## Fixes applied in source

- The host now serializes status queries, activation, and deactivation so only one `OSSystemExtensionRequest` is in flight. A refresh requested during another operation is deferred until that operation returns.
- The host logs the embedded DEXT path, identifier, package type, and version, plus request errors and installed-extension paths/states. This should distinguish a bad candidate bundle from a stale or rejected registration on the next approved attempt.
- `verify-signed.py` now checks the host and DEXT package types, bundle identifiers, DEXT executable, flat bundle name, H200 personality identifiers, matching build numbers, and usage description.

## Current status

See [the full failure analysis](FAILURE-ANALYSIS.md) for combined Build 19/28/32 evidence, the hardware failure localization, upstream references, and next diagnostic steps. Build 32 activation succeeded after the stale Build 28 entry was removed; its runtime behavior is still unverified.

## GitHub comparison

- [OpenJoystickDriver install script](https://github.com/xsyetopz/OpenJoystickDriver/blob/main/Scripts/Build/install.sh) explicitly waits for an activation request initiated by its app before submitting another request. Its maintainer comments that overlapping requests for the same extension can return code 4. In this case the Build 32 archive subsequently showed a concrete duplicate registration state, and removing stale Build 28 allowed Build 32 activation. This does not explain the separate hardware queue timeout.
- [DriverKitUserClientSample](https://github.com/DanBurkhardt/DriverKitUserClientSample) confirms the standard host-app activation request/delegate pattern. It is an activation example, not a PCI/SAS controller implementation.

## Build and simulation status

- Build 32 (`0.4.27`, build 32) was signed, verified, installed, and activated after stale-entry cleanup.
- `tests/smoke-controller.command` passes, including simulated IOC_INIT, SAS discovery, SCSI read/write simulation, DMA limits, timeouts, resets, and queue-wrap cases. These are simulation results, not hardware results.
- `git diff --check` passes.

## Build 32 activation evidence (2026-12-18)

- Build 32 was signed, verified against the development profiles, and installed at `/Applications/H200Host-0.4.27-build32.app`.
- The host requested activation and received `OSSystemExtensionErrorDomain` code 4. No Build 32 DEXT process or `H200Driver` service was present afterward; no controller-start or DMA code ran.
- `sysextd` successfully read the candidate's code-signing metadata and expected DriverKit entitlements. It also logged two `package type not SYSX` diagnostics; the DEXT remains correctly packaged as `DEXT`.
- The decisive state line is `activateDecision found two entries` for the same team and bundle identifier: Build 28 was `terminating_for_upgrade_via_delegate` while Build 29 was `activated_enabled`. This is direct evidence of a stale system-extension registration conflict at activation time, before the hardware driver starts.
- The system-extension list also showed Build 28's DEXT process still running. The PCI provider was present and idle, and no H200 driver service or SCSI target children were found.
- `work/stop-stale-h200-build28.command` now verifies the exact Build 28 terminating state, confirms Build 29 remains active, checks that the PCI provider is idle with no H200/target children, verifies the live process bundle version and identifier, and only then sends SIGTERM to that Build 28 process. It does not reset the system-extension database or stop Build 29.
- The first run of the stop helper signalled no process. Review found its `ps` match compared the full command line (which includes DriverKit arguments) to the bare executable path. The helper now parses the executable prefix before checking the bundle and version; the earlier run was a safe no-op.
- After correcting that filter, the helper sent SIGTERM to Build 28 PID 26365, confirmed the process exited, and `systemextensionsctl list` showed only Build 29 active.
- A single Build 32 retry then completed. The host app reports Build 32 enabled and Build 29 disabled. This proves activation/registration succeeded; it does not yet prove the DEXT matched the H200, completed `Start()`, or enumerated disks. Run `work/collect-build32-runtime.command` next to capture the DEXT process and startup logs.
- The available Build 32 archive predates the successful retry; collect a fresh runtime archive to establish whether the DEXT matched the H200 and how far startup progressed.

## References

- [Apple: Installing System Extensions and Drivers](https://developer.apple.com/documentation/systemextensions/installing-system-extensions-and-drivers)
- [Apple: System Extensions and DriverKit, WWDC19](https://developer.apple.com/videos/play/wwdc2019/702/)
- [Apple: OSSystemExtensionError.extensionNotFound](https://developer.apple.com/documentation/systemextensions/ossystemextensionerror/extensionnotfound)
- [Apple: OSSystemExtensionError.authorizationRequired](https://developer.apple.com/documentation/systemextensions/ossystemextensionerror/authorizationrequired)
- [Apple: DriverKit sample app activation flow](https://developer.apple.com/documentation/driverkit/communicating-between-a-driverkit-extension-and-a-client-app)
- [FreeBSD `mps` controller reference](https://github.com/freebsd/freebsd-src/tree/main/sys/dev/mps)
