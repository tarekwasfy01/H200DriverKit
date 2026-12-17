# Legacy KEXT test notes (archived; do not use for the current DEXT)

## Historical status

This document records an earlier KEXT test workflow. Its bundle-building,
OpenCore, and write-test procedures do not apply to the current DriverKit
extension. The current DEXT has a strict read-only CDB allowlist and ignores
`H200WritableSASAddress`; it has not yet been verified against physical H200
targets. Do not follow the historical write-test procedure below for the DEXT.

- Dell H200/SAS2008 `1000:0072`, subsystem `1028:1f1c`, is visible in the PCI
  IORegistry.
- The normal project bundle leaves the SAS driver disabled.
- `tests/prepare-first-test.command 0 on` creates a separate test bundle with
  SAS enabled, debug logging on, and all targets strictly read-only. The
  second argument `off` disables detailed logging.
- `tests/prepare-first-test.command N on`, for `N` from 1 through 127, creates
  a variant that permits write or unknown CDBs only for that SAS target. Other
  targets remain filtered.
- No bundle has been copied to an EFI or loaded.
- `./tests/verify-offline.command` checks both simulators, builds the debug
  bundle, and checks its kernel symbols. The current first-test artifact is
  `work/first-test/target-0-debug-on/build/H200Probe.kext`.
- Current inventory: `disk2s3` is `OC_EFI`, but it cannot be mounted;
  `diskutil info` reports a 0-byte filesystem size. Do not change the EFI
  until it has been diagnosed read-only and can be mounted again.
- Run the read-only check with `sudo ./tests/diagnose-oc-efi-readonly.command`.
  It finds `OC_EFI` by volume name and runs `fsck_msdos -n`; it does not mount
  or repair the volume.

## Automatic logs on each boot

`H200Debug` is `false` by default in the normal personality. It is enabled in
the test bundle. The KEXT then logs startup stages, PCI/IOC values, queue
layout, CONFIG/discovery results, target ID/SAS address, SCSI opcode/size/
direction, completions, interrupts, task management, and recovery. Data
buffers and full CDBs are not logged.

The LaunchAgent is installed in the user account and has already run. At each
user login after boot, it saves `log show`, the H200 kernel log, full IORegistry,
PCI inventory, loaded KEXTs, and disk inventory into a local archive under
`~/Library/Logs/H200Probe/`. The first run is confirmed as
`boot-365005.tar.gz`. `system_profiler` and `log show` each have a 45-second
timeout so a slow system service cannot block the collector indefinitely; a
partial log is still archived. The collector is idempotent per boot and keeps
the ten most recent archives, up to 30 days. IORegistry data may contain
serial numbers and SAS addresses; the directory and archives are private
(`700`/`600`). Redact before sharing. `./tests/uninstall-boot-log-agent.command`
removes the agent but leaves existing archives in place.

## Before the first boot

1. In a regular Terminal, run `./tests/inventory-disks-readonly.command`. The
   report includes local drive details, including serial numbers, for
   identification. Redact serial numbers before sharing.
2. Identify H200 drives by cabling, model/serial number, and later by their
   IORegistry mapping. The agent execution environment cannot use DiskManagement;
   `diskutil` must work in a regular Terminal.
3. Check whether any H200 device or macOS volume is mounted or used as a startup
   volume. The driver takes over and reinitializes the H200 during startup,
   which can temporarily take every device on that controller offline.
4. Build the test bundle with `tests/prepare-first-test.command 0 on`. Then run
   `sudo ./tests/install-readonly-to-oc-efi.command` if the separate `OC_EFI`
   is mounted at `/Volumes/OC_EFI`. The script backs up `config.plist`, copies
   only the read-only bundle, adds one `Kernel -> Add` entry, and leaves
   `OC_RTX_TEST` and NVRAM untouched. Roll back with
   `sudo ./tests/rollback-oc-efi-test.command <Backup-Directory>`.
5. At reboot, explicitly select `OC_EFI`. Keep the currently running EFI as
   the known recovery option.

To turn off detailed debug logs, build a read-only bundle with
`./tests/prepare-first-test.command 0 off` and replace it with
`sudo ./tests/replace-write-target-on-oc-efi.command 0 off`. Target 0 keeps all
devices write-protected.

## Read-only first run

After boot, run `./tests/collect-first-test.command`. Logs include the H200 PCI
instance, active KEXT, SAS target IDs/SAS addresses, and block devices. The
driver publishes `H200ReadOnlyEnforced=true` and
`H200WritableTestTarget=0`. Only Inquiry, Capacity, and Read CDBs are sent; all
other commands are rejected before DMA setup and submission.

The read-only run checks initialization, discovery, target publication,
read-only SCSI commands, and interrupt completions that macOS actually
triggers. It sends no write SCSI commands. The kernel log should show
`SAS2008 IOC initialized` and the expected number of end devices. Map each SAS
target ID to its SAS address in `SCSI-targets.ioreg.txt` and to its disk/volume
in `block-storage.ioreg.txt`.

## Temporary file write test for each H200 volume

For each H200 volume, test it separately:

1. Map the target ID and mount point unambiguously. Do not use system, Recovery,
   Preboot, EFI, or OpenCore volumes.
2. Run `./tests/prepare-first-test.command <target-id> on`, then
   `sudo ./tests/replace-write-target-on-oc-efi.command <target-id> on`, and
   reboot. IORegistry must show exactly this `H200WritableTestTarget` ID. The
   replace script backs up the previous bundle and leaves the OpenCore
   configuration untouched.
3. Run
   `./tests/test-volume-file-write.command <target-id> /Volumes/<H200-Volume> [MiB]`.
   The default is 16 MiB and the maximum is 256 MiB. The script checks the
   H200 controller and target ID, displays volume information, requires exact
   interactive confirmation, writes a temporary file, syncs it, compares it
   byte-for-byte, and removes it.
4. Repeat for the next H200 volume, authorizing only that target ID.

The authorized target ID allows all SCSI CDBs for that one target so ordinary
filesystem I/O can work. macOS may also modify filesystem metadata alongside
the test file. Other H200 targets remain read-only filtered. The script rejects
known system/EFI mount points and never writes directly to `/dev/disk*`.

Before and after confirmation, the script also checks the volume's physical
disks against target mappings in IORegistry. It aborts if the mapping is
ambiguous or the volume is protected. This mapping has only been checked with
simulated data so far.

## Still untested

File I/O and a successful readback do not test targeted failure handling.
Task management/abort, IOC reset recovery, sleep/wake cycles, real hotplug
races, full queue load, and write/flush behavior after power loss require
separate controlled tests. Hotplug or reset can interrupt other H200 devices.
Plan deliberate recovery or hotplug tests only after a normal read and file
I/O run succeeds.
