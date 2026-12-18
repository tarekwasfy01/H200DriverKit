# Build 45 hardware investigation

## Observed state

On 2026-12-19, Build 45 (`0.4.40`, build 45) was approved and activated on the
SAS2008 (`1000:0072`). Its startup log reached `IOC_FACTS`, `IOC_INIT`, the
CONFIG queue probe, asynchronous `PORT_ENABLE`, SAS discovery, and topology
enumeration. The controller stayed active and SCSI tasks completed.

The H200 registry tree showed two Seagate direct-access targets (IDs 9 and 10)
with `IOSCSIPeripheralDeviceType00` and `IOBlockStorageDriver`. Neither had an
`IOMedia` child or a BSD disk name, and `diskutil list` showed no H200 disk.
This means controller discovery works, while block-media publication remains
unresolved. No serial numbers or disk contents are recorded here.

## Evidence from the SCSI command trace

- Targets 9 and 10 completed `INQUIRY`, `REPORT LUNS`, `TEST UNIT READY`, and
  `MODE SENSE` requests.
- macOS also sent `MODE SELECT(6)` (`0x15`, 32-byte parameter list). The
  read-only policy rejected it as a generic service-delivery failure.
- No `READ CAPACITY(10/16)` command appeared in the first discovery window.
- `UserCreateTargetForID` calls were slow in one startup pass, including one
  that took about 12 seconds. A later target-creation callback remained
  pending during the observed session.
- The old trace logged task byte counts and reply kinds but omitted SCSI status,
  IOC status, sense length, and response information, so it could not explain
  why the SCSI class stopped before capacity discovery.

## Changes prepared for Build 46

1. Keep all media-changing commands blocked. Complete recognized write and
   mode-select CDBs as SCSI `CHECK CONDITION` with `DATA PROTECT / WRITE
   PROTECTED`, instead of returning a generic transport failure. The command
   is never posted to the HBA.
2. Deliver that synthetic completion asynchronously on the default controller
   queue. Do not use `AuxiliaryQueue`: it can be occupied by
   `UserCreateTargetForID` while the SCSI family waits for a task completion.
3. Advertise only LUN 0 in this initial physical-disk profile. The previous
   `0x3fff` limit exceeded what has been tested and caused extra LUN discovery.
4. Include opcode, CDB length, direction, outstanding task count, SCSI status,
   IOC status, transfer count, sense count, and response information in
   diagnostic logs. The logs do not include disk payloads.

These are diagnostic and safety changes, not proof that `READ CAPACITY` or
`IOMedia` publication is fixed. Confirm the next run produces a `READ CAPACITY`
completion and an H200-backed BSD disk before testing filesystem access.

## Verification

- `tests/verify-offline.command`: passed, including ASan/UBSan checks, 100,000
  deterministic protocol mutations, simulated topology, I/O, reset, and
  read-only volume-guard cases.
- `H200_BUILD_NUMBER=46 H200_MARKETING_VERSION=0.4.41
  ./tools/build-driverkit.sh --bringup --debug`: compiled successfully as an
  unsigned development bundle.
- Build 46 has not been installed or activated. Build 45 remains the last
  hardware-tested version.
