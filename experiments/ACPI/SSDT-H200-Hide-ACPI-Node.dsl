/*
 * Experimental only. Do not install on the active EFI without a recovery path.
 *
 * Hypothesis: suppressing the ACPI namespace node for the PCI-enumerated H200
 * makes IOPCIConfigurator create its IOPCIDevice from PCI discovery without
 * merging properties from the ACPI node. If so, that IOPCIDevice may lack the
 * built-in property and pass DriverKit's PCI provider entitlement check.
 *
 * ACPI 6.6 says _STA must not return zero for a device present on an
 * enumerable bus such as PCI. This is a deliberate non-compliant experiment,
 * limited to PEG1.PEGP, and may hide the controller or affect resource setup.
 */

DefinitionBlock ("", "SSDT", 2, "H200", "H2NOACPI", 0x00000001)
{
    External (\_SB.PCI0.PEG1.PEGP, DeviceObj)

    Scope (\_SB.PCI0.PEG1.PEGP)
    {
        Method (_STA, 0, NotSerialized)
        {
            Return (Zero)
        }
    }
}
