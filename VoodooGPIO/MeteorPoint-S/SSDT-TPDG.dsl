// PGPI caches PC02.SBRG while the DSDT loads. Read the original 64-bit
// NVS field on demand, after the ACPI operation region is available.
DefinitionBlock ("", "SSDT", 2, "ZPSS", "TPDG", 0x00000003)
{
    External (\_SB.PC02.SBRG, FieldUnitObj)

    Scope (_SB)
    {
        Device (TPDG)
        {
            Name (_HID, "ERST1084")
            Name (_UID, One)

            Method (_STA, 0, NotSerialized)
            {
                If (_OSI ("Darwin")) { Return (0x0F) }
                Return (Zero)
            }

            Method (RBAR, 0, Serialized)
            {
                If (CondRefOf (\_SB.PC02.SBRG)) { Return (\_SB.PC02.SBRG) }
                Return (Zero)
            }

            Name (_CRS, ResourceTemplate ()
            {
                Interrupt (ResourceConsumer, Level, ActiveLow, Shared, ,, ) { 0x0E }
            })
        }
    }
}
