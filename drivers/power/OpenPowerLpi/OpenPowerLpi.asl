/*
 * OpenPowerLpi.asl — SM8550 (Qualcomm Kalama / OnePlus Open) ACPI _LPI
 * Processor Container & Low Power Idle (C1 WFI, C2 Core PC) definition for
 * Windows 11 ARM64.
 *
 * Verified PSCI CPU_SUSPEND power_state IDs from stock sm8550.dtsi:
 *   - C1 (WFI):                 0xFFFFFFFF (architectural WFI)
 *   - C2 (Core power collapse): 0x40000004 (silver/gold/prime rail PC)
 *
 * NOTE: CLUS (C3, 0x41000044) and SYSM (DRIPS/CX collapse, 0x4100C344) are
 * intentionally disabled (Flags = Zero, EnabledParentState = Zero) because:
 *   1) Integer container EntryMethod caused Windows HalpPsciSuspend to invoke
 *      PSCI_CPU_SUSPEND(0x00010003) -> PSCI_RET_INVALID_PARAMETERS (-2) ->
 *      BugCheck 0xA0 (0xBEEF, 0x8003, 0xC4000001, 0xFFFFFFFE) on Modern Standby.
 *   2) Collapsing CX without a Qualcomm PDC/RPMh PEP driver + SMMU save/restore
 *      drops wake interrupts and SMMU context banks.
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
                    Zero,       /* Flags: Disabled (no PDC/RPMh PEP + SMMU save/restore) */
                    0x20,       /* ArchContextLostFlags */
                    Zero,       /* ResidencyCounterFrequency */
                    Zero,       /* EnabledParentState */
                    0x0000C300, /* Disabled */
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
                        Zero,       /* Flags: Disabled (avoid PSCI 0xA0 invalid state) */
                        Zero,       /* ArchContextLostFlags */
                        Zero,       /* ResidencyCounterFrequency */
                        Zero,       /* EnabledParentState: None */
                        0x01000040, /* Disabled */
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
                        6700, 1300, One, 0x01, Zero, Zero,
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
                        8136, 1900, One, 0x01, Zero, Zero,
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
                        7480, 1850, One, 0x01, Zero, Zero,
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
