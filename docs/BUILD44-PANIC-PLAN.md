# Build 44 panic investigation

The December 19 panic reports "element modified after free" in the kernel
SCSI allocation path. The stack contains IOStorageFamily, IOSCSIBlockCommandsDevice
and IOSCSIArchitectureModelFamily. It does not identify the writer. Build 44
published two physical disks and received read requests. The driver has been
disabled through the host app.

## Next diagnostic build

- Limit the advertised task count to one and enforce it at submission.
- Limit transfers to 4096 bytes and reject inconsistent CDB directions.
- Keep writes blocked. These limits reduce the number of simultaneous
  operations and DMA ranges under investigation.
- Capture the command, SMID, DMA range, reply and completion for each task
  when investigating any further failure. Avoid recording disk contents.

## Remaining investigation

1. Review every DMA address and length against the IOC request and the
   device-specific mapping. Check the sense and chain buffers separately.
2. Verify each accepted task receives exactly one completion and that no DMA
   remains after completion or a confirmed reset.
3. Investigate the kernel panic with a full stackshot and any DriverKit crash
   reports. The available panic stack alone cannot establish the writer.
4. Only increase transfer size and concurrency after a stable controlled
   hardware run. Do not treat disk enumeration as proof of data integrity.

Apple documents the physical segment in
[fBufferIOVMAddr](https://developer.apple.com/documentation/scsicontrollerdriverkit/scsiuserparalleltask/fbufferiovmaddr)
and the completion method in
[ParallelTaskCompletion](https://developer.apple.com/documentation/scsicontrollerdriverkit/iouserscsiparallelinterfacecontroller/paralleltaskcompletion).
