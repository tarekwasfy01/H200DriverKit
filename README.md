# H200 DriverKit

Experimental macOS storage driver project for the Dell H200 / LSI SAS2008 in IT mode (PCI 1000:0072).

**Status:** The existing implementation is an experimental kernel-extension prototype with offline protocol simulations. The `driverkit/` directory contains DriverKit entitlement and personality templates. A functional DEXT has not yet been implemented or hardware-validated. Do not install on systems with important data.

## Layout

- Root C++ sources and headers — MPI2, SCSI and controller logic
- `driverkit/` — DriverKit development configuration templates
- `vendor/mpi2/` — BSD-licensed MPI2 headers
- `test-assets/` — offline checks and simulations
- `NOTICE` — upstream attribution and license notices

## Offline checks

On macOS with Xcode command-line tools installed, run `./test-assets/verify-offline.command`. This compiles and runs offline tests without loading a driver or accessing hardware.

The experimental KEXT build is available through `./build.sh`. Building does not install or activate it. See `DRIVER-STATUS.md` and `FIRST-HARDWARE-TEST.md` for limitations and precautions.

## License

BSD 2-Clause. See `LICENSE` and `NOTICE` for copyright and third-party notices.
