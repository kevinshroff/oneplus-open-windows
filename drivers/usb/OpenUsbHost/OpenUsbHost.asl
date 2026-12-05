/*
 * OpenUsbHost.asl — ACPI SSDT exposing the SM8550 DWC3 controller (0x0A600000)
 * as a standard xHCI Host Controller (PNP0D10) for Windows 11 inbox USBXHCI.SYS.
 *
 * Prerequisites on OnePlus Open:
 *  1. Disable KDNET USB-EEM (bcdedit /debug off) so Windows KD does not claim DWC3.
 *  2. Switch DWC3 GCTL.PRTCAPDIR (0x0A60C110 bits [13:12]) from Device (2) -> Host (1)
 *     and initialize HSUSB2/QMP PHY in Host Mode.
 *  3. Enable 5V VBUS OTG boost on PM8550B via PMIC_GLINK when a peripheral is attached.
 */
DefinitionBlock ("OpenUsbHost.aml", "SSDT", 2, "OPEN  ", "USBHOST ", 0x00000001)
{
    External (_SB, DeviceObj)

    Scope (_SB)
    {
        Device (USB0)
        {
            Name (_HID, "PNP0D10")  // Generic xHCI Host Controller -> inbox USBXHCI.SYS
            Name (_UID, Zero)
            Name (_CCA, Zero)       // Non-coherent DMA (matches SM8550 IORT / G209 audit)

            Method (_STA, 0, NotSerialized)
            {
                Return (0x0F)
            }

            Method (_CRS, 0, NotSerialized)
            {
                Name (RBUF, ResourceTemplate ()
                {
                    Memory32Fixed (ReadWrite,
                        0x0A600000,         // SM8550 DWC3 xHCI MMIO base
                        0x000FFFFF,         // 1 MiB DWC3 window
                        )
                    Interrupt (ResourceConsumer, Level, ActiveHigh, Shared, ,, )
                    {
                        0x000000A5,         // GIC SPI 133 + 32 = 165 (SM8550 DWC3 xHCI IRQ)
                    }
                })
                Return (RBUF)
            }
        }
    }
}
