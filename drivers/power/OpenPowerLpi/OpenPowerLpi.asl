/*
 * OpenPowerLpi.asl — SM8550 (Qualcomm Kalama / OnePlus Open) ACPI _LPI
 * Processor Container & Low Power Idle (C1 WFI, C2 Core PC, C3 Cluster PC,
 * Platform DRIPS / S0ix) definition for Windows 11 ARM64.
 *
 * Exact PSCI CPU_SUSPEND composite power_state IDs from stock sm8550.dtsi:
 *   - C1 (WFI):                 0xFFFFFFFF (architectural WFI)
 *   - C2 (Core power collapse): 0x40000004 (silver/gold/prime rail PC)
 *   - C3 (Cluster PC, L3):      0x40000004 | 0x01000040 = 0x41000044 (cluster_sleep_0)
 *   - DRIPS (Cluster + CX):     0x41000044 | 0x0000C300 = 0x4100C344 (cluster_sleep_1)
 *
 * Compile check: iasl -ve OpenPowerLpi.asl (0 Errors, 0 Warnings, 0 Remarks)
 */
DefinitionBlock ("OpenPowerLpi.aml", "SSDT", 2, "OPN855", "OPNLPI01", 0x00000001)
{
    Scope (\_SB)
    {
        /* Level 2: System / SoC container (Platform DRIPS / CX collapse) */
        Device (SYSM)
        {
            Name (_HID, "ACPI0010")
            Name (_UID, 0x00100000)

            Name (_LPI, Package ()
            {
                Zero,       /* Revision */
                0x01000000, /* Level ID (OS-coordinated) */
                One,        /* State count */
                Package ()
                {
                    10150,      /* MinResidency (us) — sm8550.dtsi cluster_sleep_1 */
                    7200,       /* WorstCaseWakeupLatency (2800 + 4400 us) */
                    One,        /* Flags: Enabled */
                    0x20,       /* ArchContextLostFlags: Timer/GIC */
                    Zero,       /* ResidencyCounterFrequency */
                    Zero,       /* EnabledParentState */
                    0x0000C300, /* EntryMethod OR'd with CLUS+CPU -> 0x4100C344 */
                    ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                    ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                    "platform.DRIPS"
                }
            })

            /* Level 1: APSS DSU L3 Cluster container (C3 Cluster Power Collapse) */
            Device (CLUS)
            {
                Name (_HID, "ACPI0010")
                Name (_UID, 0x10)

                Name (_LPI, Package ()
                {
                    Zero,       /* Revision */
                    0x01000000, /* Level ID */
                    One,        /* State count */
                    Package ()
                    {
                        9144,       /* MinResidency (us) — sm8550.dtsi cluster_sleep_0 */
                        3100,       /* WorstCaseWakeupLatency (750 + 2350 us) */
                        One,        /* Flags: Enabled */
                        Zero,       /* ArchContextLostFlags */
                        Zero,       /* ResidencyCounterFrequency */
                        One,        /* EnabledParentState: bit 0 -> SYSM state 0 (DRIPS) */
                        0x01000040, /* EntryMethod OR'd with CPU 0x40000004 -> 0x41000044 */
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        "L3Cluster.C3"
                    }
                })

                /* Shared LPI packages for Silver (CPU0-3), Gold (CPU4-6), Prime (CPU7) */
                Name (LPIS, Package ()
                {
                    Zero, Zero, 0x02,
                    Package ()
                    {
                        One, One, One, Zero, Zero, Zero,
                        ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x00000000FFFFFFFF, 0x03,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        "WFI"
                    },
                    Package ()
                    {
                        6700, 1300, One, 0x01, Zero, One,
                        ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000040000004, 0x03,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        "Silver.PC"
                    }
                })

                Name (LPIG, Package ()
                {
                    Zero, Zero, 0x02,
                    Package ()
                    {
                        One, One, One, Zero, Zero, Zero,
                        ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x00000000FFFFFFFF, 0x03,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        "WFI"
                    },
                    Package ()
                    {
                        8136, 1900, One, 0x01, Zero, One,
                        ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000040000004, 0x03,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        "Gold.PC"
                    }
                })

                Name (LPIP, Package ()
                {
                    Zero, Zero, 0x02,
                    Package ()
                    {
                        One, One, One, Zero, Zero, Zero,
                        ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x00000000FFFFFFFF, 0x03,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        "WFI"
                    },
                    Package ()
                    {
                        7480, 1850, One, 0x01, Zero, One,
                        ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000040000004, 0x03,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ,) },
                        "Prime.PC"
                    }
                })

                Device (CPU0) { Name (_HID, "ACPI0007") Name (_UID, 0) Method (_STA) { Return (0x0F) } Method (_LPI) { Return (LPIS) } }
                Device (CPU1) { Name (_HID, "ACPI0007") Name (_UID, 1) Method (_STA) { Return (0x0F) } Method (_LPI) { Return (LPIS) } }
                Device (CPU2) { Name (_HID, "ACPI0007") Name (_UID, 2) Method (_STA) { Return (0x0F) } Method (_LPI) { Return (LPIS) } }
                Device (CPU3) { Name (_HID, "ACPI0007") Name (_UID, 3) Method (_STA) { Return (0x0F) } Method (_LPI) { Return (LPIS) } }
                Device (CPU4) { Name (_HID, "ACPI0007") Name (_UID, 4) Method (_STA) { Return (0x0F) } Method (_LPI) { Return (LPIG) } }
                Device (CPU5) { Name (_HID, "ACPI0007") Name (_UID, 5) Method (_STA) { Return (0x0F) } Method (_LPI) { Return (LPIG) } }
                Device (CPU6) { Name (_HID, "ACPI0007") Name (_UID, 6) Method (_STA) { Return (0x0F) } Method (_LPI) { Return (LPIG) } }
                Device (CPU7) { Name (_HID, "ACPI0007") Name (_UID, 7) Method (_STA) { Return (0x0F) } Method (_LPI) { Return (LPIP) } }
            }
        }
    }
}
