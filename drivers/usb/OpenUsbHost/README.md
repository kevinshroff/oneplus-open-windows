# OpenUsbHost (SM8550 DWC3 xHCI Host Mode)

ACPI SSDT and bring-up contract for enabling external USB-C peripherals (keyboards, mice, USB hubs, flash drives, Ethernet dongles) on the OnePlus Open under Windows 11 ARM64.

## Hardware Contract (Source-Pinned)

- **Controller:** Qualcomm SM8550 Synopsys DWC3 at `0x0A600000` (1 MiB window), non-coherent DMA (`_CCA = 0`).
- **Primary xHCI Interrupt:** `0xA5` (`GIC SPI 133 + 32 = 165`, Level, ActiveHigh, Shared).
- **Windows Inbox Driver (`G209` Audit):** `USBXHCI.SYS` (`10.0.26100.9444`) binds `ACPI\PNP0D10`, maps the first `CmResourceTypeMemory` descriptor (`0x0A600000`), accepts line interrupts (`WdfInterruptCreate`), and uses standard WDF DMA (`WdfCommonBufferCreateWithConfig`, `ScatterGather64Duplex`) with no custom cache-flush workaround required.

## Bring-Up Steps

1. **Release DWC3 from KDNET:** Disable USB-EEM kernel debugging (`bcdedit /debug off`) when switching to USB Host Mode (Wi-Fi control remains active).
2. **Switch DWC3 Role to Host:** Program `DWC3_GCTL` (`0x0A60C110`) bits `[13:12]` (`PRTCAPDIR`) = `1` (Host) and configure HSUSB2/QMP PHY for Host operation.
3. **5V VBUS OTG Boost:** Enable `PM8550B` 5V OTG source via `PMIC_GLINK` (`OpenChargerKeeper`) so bus-powered peripherals receive 5V.
4. **Load `OpenUsbHost.aml`:** Compile `OpenUsbHost.asl` with `iasl` and load via UEFI ACPI or `ACPITABL.DAT`; Windows inbox `USBXHCI.SYS` binds `ACPI\PNP0D10` natively.
5. **Future Role-Switching:** Upgrade `USB0` (`PNP0D10`) to a full `URS0` (`QCOM0597` / `PNP0CA1`) + UCSI (`PMIC_GLINK`) node so plugging a PC vs. a USB-C hub automatically switches between Device and Host roles.
