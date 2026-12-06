/*
 * OpenBtUart.asl — SM8550 (OnePlus Open) QUPv3 SE14 4-wire UART (0x00898000)
 * + Qualcomm WCN7850 ("Kiwi") Bluetooth child device ACPI SSDT.
 *
 * Verified against stock sm8550.dtsi + kalama-bt.dtsi:
 *   - UART14 MMIO: 0x00898000, size 0x4000 (QUPv3 Wrap2 SE6 / SE14)
 *   - Interrupt:   GIC SPI 461 -> ACPI GSIV 493 (0x01ED), ActiveHigh, Level
 *   - Clock:       GCC_QUPV3_WRAP2_S6_CLK
 *   - BT_EN GPIO:  TLMM GPIO 81 (active high; WL_EN = GPIO 80, SW_CTRL = GPIO 82)
 *   - Sleep clock: Shared 32.768 kHz via OpenWcnSleepClk (already running for Wi-Fi)
 *   - Firmware:    hpbtfw21.tlv + hpnv21.bin
 *
 * Compile check: iasl -ve OpenBtUart.asl (0 Errors, 0 Warnings, 0 Remarks)
 */
DefinitionBlock ("OpenBtUart.aml", "SSDT", 2, "OPN855", "OPNBT001", 0x00000001)
{
    Scope (\_SB)
    {
        /* QUPv3 SE14 4-wire GENI UART controller (0x00898000) */
        Device (UR14)
        {
            Name (_HID, "QCOM0B14")
            Name (_CID, "QCOM0C16")
            Name (_UID, 14)
            Name (_CCA, 0)

            Method (_STA, 0, NotSerialized)
            {
                Return (0x0F)
            }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x00898000, 0x00004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, , , )
                {
                    0x000001ED /* GIC SPI 461 + 32 = 493 */
                }
            })

            /* WCN7850 ("Kiwi") Bluetooth HCI UART child device */
            Device (BTH0)
            {
                Name (_HID, "QCOM0B78")
                Name (_UID, 0)

                Method (_STA, 0, NotSerialized)
                {
                    Return (0x0F)
                }

                Name (_CRS, ResourceTemplate ()
                {
                    UARTSerialBusV2 (
                        0x0001C200,         /* InitialBaudRate: 115200 (switches to 3.2 Mbps after fw load) */
                        DataBitsEight,
                        StopBitsOne,
                        0xC0,               /* LinesInUse: CTS + RTS */
                        LittleEndian,
                        ParityTypeNone,
                        FlowControlHardware,
                        0x0010,             /* ReceiveBufferSize */
                        0x0010,             /* TransmitBufferSize */
                        "\\_SB.UR14",
                        0x00,
                        ResourceConsumer,
                        ,
                        Exclusive,
                    )
                })
            }
        }
    }
}
