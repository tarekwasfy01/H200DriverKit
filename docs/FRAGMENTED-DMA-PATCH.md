# Fragmented DMA implementation patch plan

## Confirmed hardware evidence

The H200 DMA mapper returned 32 segments for a 593024-byte queue allocation.
The segments are not contiguous. Segment 5 begins at `0x377ac000` after
segments 0–4 ended at `0x25351000`. Build 0.4.11 logged the complete segment
list. The driver correctly rejects this mapping before sending IOC_INIT.

## Required implementation

Replace the single arena in `MPTQueues` with independent DMA regions for:

1. System request frames. MPI2 IOC_INIT provides one base address and a frame
   stride, so this region must be contiguous for its full advertised length.
2. Reply-free ring. MPI2 IOC_INIT provides one base address and fixed depth,
   so this ring must be contiguous.
3. Reply-post ring. MPI2 IOC_INIT provides one base address and fixed depth,
   so this ring must be contiguous.
4. Reply frames. Store the device address of each frame in the reply-free ring.
   The frames may be separate regions if the controller accepts individual
   addresses and completion lookup maps each address back to its CPU buffer.
5. Chain, sense, and CONFIG buffers. Store a per-SMID CPU pointer and device
   address for each buffer. Do not derive their bus addresses from a single
   arena base.

The DriverKit allocator must retain each `IOBufferMemoryDescriptor` and
`IODMACommand` until a confirmed IOC reset. Each contiguous ring allocation
must reject fragmented mappings. Other buffers can use separate descriptor
allocations with individually retained mappings. All addresses must satisfy
the MPI2 width, alignment, and frame-size constraints.

## Required verification

- Extend `SimDma` to model physically scattered backing pages and separately
  contiguous allocations.
- Verify IOC_INIT gets the correct device base for each ring.
- Verify every reply-free entry resolves to its exact reply-frame buffer.
- Verify reply recycling maps a device address back to the right frame.
- Verify every SMID maps to separate chain, sense, and CONFIG buffers.
- Run the existing controller simulation and sanitizer suite.
- On H200, require IOC_INIT success, operational state, SAS discovery, and
  target creation before attempting any disk I/O.

## Implementation status

v0.4.12 uses separate regions in the DriverKit path. The Request array fits
in one page by limiting the number of normal credits to the reported frame
size. The array includes the reserved frame at SMID zero. The simulator
passed IOC_INIT, discovery of two targets, reset, and restart using the
firmware parameters observed on the H200. Both driver builds passed.

macOS registered v0.4.12, but the v0.4.11 process was still running after
the upgrade request. Physical drive discovery remains to be verified
after v0.4.12 starts.
