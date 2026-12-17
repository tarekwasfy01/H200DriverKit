# H200 ACPI investigation

## Evidence

The DSDT and SSDT-1 through SSDT-7 from the available EFI backup were examined
with SysReport. The dump is historical: it records the tables at that time,
and still needs comparison with the currently loaded tables. AML files were
disassembled with a locally built ACPICA iASL. Full table dumps remain outside
this repository.

## Findings

- The running H200 `1000:0072` is under `\_SB.PCI0.PEG1.PEGP` (PCI 02:00.0).
  Both the bridge and endpoint have `built-in = <00>` in IORegistry.
- In the DSDT, `PEG1` has a `_PRT` method and child `PEGP` with `_ADR = 0`. No
  `_RMV` is defined in this scope.
- SSDT-3 adds, among other items, a `_DSM` for the Device Labeling Interface
  under `PEG1`, and PCI configuration fields and `_PRW` under `PEG1.PEGP`.
  The examined endpoint scope has no `_DSM` or `_RMV` method.
- No literal `built-in` string was found in the disassembled tables. This does
  not rule out dynamically generated properties or additional tables.
- No `built-in` string was found in the active EFI device-property database.
- Direct comparison in the running IORegistry: NVIDIA function 0
  (`10de:1e81`) has ACPI object `PEG0.PEGP` and `built-in`. NVIDIA functions
  1–3 (`10de:10f8`, `10de:1ad8`, `10de:1ad9`) have neither an ACPI device
  object nor `built-in`. Like NVIDIA function 0, the H200 `1000:0072` has
  both. This pattern supports the hypothesis that mapping ACPI device nodes to
  PCI functions matters. It does not prove that the ACPI node alone causes the
  property.

## Conclusion

The origin of the property remains unknown. Based on this evidence, an `_RMV`
SSDT has no demonstrated effect on the DriverKit check. Compare current ACPI
tables with the historical dump before making changes. A kernel patch would
change the check and could prevent startup.

## Isolated `_STA` experiment

`experiments/ACPI/SSDT-H200-Hide-ACPI-Node.dsl` adds only a `_STA` method that
returns `Zero` to `\_SB.PCI0.PEG1.PEGP`. The goal was to check whether macOS
would omit this ACPI node while `IOPCIFamily` continued to discover the
physical H200 through PCI bus scanning and created it as a generic PCI entry
without ACPI properties. The source and compiled AML are included.

This experiment is intentionally not ACPI-compliant. The ACPI specification
says `_STA` must not return `Zero` for a device on an enumerable bus such as
PCI. The SSDT was compiled locally with ACPICA iASL; that checks ASL syntax,
not macOS behavior. Do not install it on `OC_EFI`. If testing, use only the
test EFI, keep a recovery path, and confirm the H200 remains visible.

On 2026-12-15, the compiled AML was copied to
`OC_RTX_TEST/EFI/OC/ACPI` and enabled as the only new entry in `ACPI -> Add`.
Beforehand, `config.plist` and the existing ACPI folder were backed up to
`work/efi-backups/OC_RTX_TEST-before-H200-STA-20261215`. `plutil -lint`
reported a valid EFI configuration. After reboot, the H200 appeared in the
PCI tree as `pci1000,72` at `2:0:0`. Both `built-in` and `acpi-path` were absent
in IOService and IODeviceTree, and no H200 node appeared in IOACPIPlane. On
this hardware, the test confirms that PCI discovery recreates the H200
without the `built-in` property. `OC_EFI` was not changed.

Expected result: `pci1000,72` remains visible under `PEG1` in IODeviceTree and
IOService, while the H200 function has no `built-in` property. This part was
confirmed after reboot. Activate the DEXT separately to check whether the
provider-entitlements error is resolved. If the device disappears or other
devices are affected, remove the SSDT from the test configuration.

## Reproduction

Disassemble the DSDT and SSDTs from the same dump with iASL. Disassembling all
tables together can prevent external resolution because of duplicate ACPI
names. In this case, the tables were also disassembled individually. Search
the `\_SB.PCI0.PEG1` and `\_SB.PCI0.PEG1.PEGP` scopes for `_DSM`, `_RMV`, and
the properties they return.

## Hotplug and external storage

In published IOPCIFamily revision `4822b27`, `IOPCIIsHotplugPort` evaluates
the ACPI `_RMV` object and may classify a port as hotplug-capable. This
classification and the DriverKit `built-in` check are separate steps.
`IOPCIBridge.cpp` explicitly refers to classification by the Platform Expert
during registration. This does not establish that `_RMV` removes
`built-in`.

Apple documents `Physical Interconnect Location = External` for storage
drivers that have already started over Thunderbolt. This property controls
storage treatment and does not resolve the preceding PCI entitlement check.
`IOPCITunnelCompatible` indicates support for actual Thunderbolt connections.

## Sources

- [IOPCIConfigurator.cpp](https://github.com/apple-oss-distributions/IOPCIFamily/blob/4822b27/IOPCIConfigurator.cpp)
- [IOPCIBridge.cpp](https://github.com/apple-oss-distributions/IOPCIFamily/blob/4822b27/IOPCIBridge.cpp)
- [Apple Thunderbolt DriverKit](https://developer.apple.com/documentation/pcidriverkit/creating-custom-pcie-drivers-for-thunderbolt-devices)
