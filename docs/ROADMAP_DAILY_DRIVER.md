# Daily-Driver Roadmap (OnePlus Open — Windows 11 ARM64)

Actionable, hardware-pinned engineering plan for the five post-Sound/Auto-Rotate daily-driver pillars.

---

## 1. USB Peripherals (Host Mode / OTG / Type-C Role-Switch)

- **Current state:** `USBXHCI.SYS` (`10.0.26100.9444`) has been audited (`G209`) and natively supports `ACPI\PNP0D10` with line IRQs and `_CCA = 0` WDF DMA. Currently `DSDT.aml` omits `USB0` because KDNET USB-EEM owns DWC3 in Device Mode.
- **Concrete path (`drivers/usb/OpenUsbHost/`):**
  1. Compile and load `OpenUsbHost.asl` (`ACPI\PNP0D10`, `0x0A600000`, IRQ `0xA5`, `_CCA = 0`) with `bcdedit /debug off` (using Wi-Fi for remote control).
  2. Add a role-switch IOCTL in `OpenChargerKeeper` to set `DWC3_GCTL.PRTCAPDIR = 1` (Host) and enable `PM8550B` 5V VBUS OTG boost over `PMIC_GLINK`.
  3. Validate USB-C hub, HID keyboard/mouse, and USB mass storage under inbox `USBXHCI.SYS` + `UCX01000.SYS`.
  4. Long-term: expose `URS0` (`PNP0CA1`) + `UCSI` over `PMIC_GLINK` for automatic host/device role switching and USB-PD negotiation.

---

## 2. Microphone (Internal DMICs / WCD938x Capture)

- **Current state:** `OpenAudio.sys` (PortCls WaveRT + Topology) provides speaker playback (`WR_SH_MEM_EP -> GAIN -> TDM_SINK 0x0700100E`) and master volume/mute.
- **Concrete path:**
  1. **Stock DT hardware:** `WCD938x` (`wcd938x_codec`, `wcd938x_rx_slave`, `wcd938x_tx_slave` over SoundWire, analog mic + MIC BIAS + TX/VA SoundWire routes). Probe the ADSP AudioReach capture path over `adsp_apps`: `CODEC_DMA_SOURCE (0x07001023)` / `TX_MACRO` / `VA_MACRO` -> `GAIN (0x07001002)` -> `RD_SH_MEM_EP (0x07001001)`.
  2. Vote LPASS VA/TX PRM clocks and map a dedicated 16 KB capture ring in `FrpcBuf` (or a second 64 KB SMMU page-table range at IOVA `0x10010000` on `CB 11/12`).
  3. Extend `OpenAudio.sys` with a second WaveRT + Topology pair (`WaveMic` / `TopologyMic`, `KSNODETYPE_MICROPHONE`, `KSCATEGORY_CAPTURE`, 48 kHz 16-bit mono/stereo) streaming `DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2` into the WaveRT capture ring.

---

## 3. Bluetooth (WCN7850)

- **Current state:** WCN7850 Wi-Fi 7 (`802.11ax`) is already working cleanly with `OpenWcnSleepClk.sys` supplying the PMK8550 GPIO3 32.768 kHz `sleep_clk` (which is shared with the WCN7850 Bluetooth core!). `drivers/bluetooth/OpenBtUart/OpenBtUart.asl` is authored and `iasl`-verified (0 errors/warnings/remarks) exposing `UR14` (`0x00898000`, GIC SPI 461 -> GSIV `0x01ED`) + `BTH0` (`UARTSerialBusV2`).
- **Concrete path:**
  1. **Stock DT hardware:** `qupv3_se14_4uart` (`serial@898000`, QUPv3 Wrap2 SE6 4-wire UART with RTS/CTS, GIC SPI 461, `GCC_QUPV3_WRAP2_S6_CLK`) + `bluetooth: bt-qca-converged` (`bt_kiwi`, `BT_EN` = TLMM GPIO 81, `WL_EN` = GPIO 80, `SW_CTRL` = GPIO 82) + shared WCN7850 VREG rails (`L15B`/`S4E`/`S4G`/`S6G`) and PMK8550 GPIO3 32.768 kHz `sleep_clk` (already driven by `OpenWcnSleepClk.sys`).
  2. Implement a minimal HCI-UART bring-up helper (or ACPI `UART` + `BTH0` node for Windows inbox `SerialHci` / `BthMini` / Qualcomm `qcabt` driver) that pulses `BT_EN`, negotiates H4 baudrate (`115200 -> 3.2 Mbps`), downloads WCN7850 Bluetooth firmware (`hpbtfw21.tlv`) and NVM (`hpnv21.bin`), and hands off the H4 transport to the Windows Bluetooth stack.
  3. Verify Bluetooth discovery, A2DP audio sink pairing, and BLE HID mouse/keyboard input.

---

## 4. Buttery 120 Hz Smoothness Across OS, Apps, and Chrome

- **Current state (`docs/DISPLAY.md`):** Zero-copy Adreno 740 DWM scanout (`MDP VIG0+VIG1` via `CB 4`) + 120 Hz opt-in (`C:\topaz\panel.120hz`) + GPU DCVS + `OpenCpuGov` v2 already achieve **~87 fps (`11.4 ms`)** during 120 moves/s window drag (down from 39 fps).
- **Remaining bottlenecks & fixes to reach locked 120.0 fps (`8.33 ms`) across OS & Chrome:**
  1. **Hardware MDSS VSYNC/TE IRQ (`disp.c`):** Replace the 1 ms software timer flip-poll with the real MDSS hardware interrupt (`INTF1` TE/PINGPONG_DONE), cutting `present -> flip done` latency from `5.5 ms` to `< 2 ms` and eliminating 1000 Hz software timer wakeups.
  2. **Hardware GPU Fence IRQ (`a740_wddm_bridge.c`):** Wire Adreno 740 `RBBM_INT_0` CP completion interrupts directly to `DxgkCbNotifyInterrupt` so GPU fences complete in microseconds instead of waiting on a 2 ms poll tick.
  3. **Chrome / Edge Hardware Composition:** Verify Chrome uses hardware D3D11/ANGLE (`ogpu_d3d10.dll` / DXVK / Turnip) rather than software SwiftShader/WARP (`chrome://gpu`), and ensure `WaitForVBlank` / swapchain presentation aligns cleanly to the 120 Hz TE phase.
  4. **Make 120 Hz default** once hardware VSYNC + fence IRQs are verified across cold reboots.

---

## 5. Native ARM64 Battery Life & Cool Thermals (No Arbitrarily Getting Hot)

- **Current state (`docs/POWER.md`):** Display-off idle is **~2.7 W**; `OpenCpuGov` v2 scales SM8550 EPSS clocks down to `307/499/595 MHz` at idle and GPU parks at `124.8 MHz`. Offline-verified artifacts ready for staged `Start=3` live testing:
  - `drivers/power/OpenCpuPerf/open_cpu_gov.c` (v3.1, compiled & signed): gated sustained-animation UI boost (`>= 2` consecutive 20 ms flip ticks) + opt-in `TSENS0` ceiling (`ThermalCap=0` default until `0x0C263000` is safely probed live).
  - `drivers/gpu/topazgpu-opt2/kmd/a740_wddm_bridge.c` + `disp.c` (compiled): gated GPU 680 MHz flip-boost on sustained high-rate flips (`>= 45 fps`), keeping idle and 24/30 fps video on natural busy-scaled clocks.
  - `drivers/power/OpenPowerLpi/OpenPowerLpi.asl` (`iasl` 0 errors/warnings/remarks): exact SM8550 PSCI `_LPI` hierarchy from `sm8550.dtsi` (`C1 WFI`, `C2 0x40000004`, `C3 0x41000044`, `DRIPS 0x4100C344`).
- **Concrete power & thermal wins (targeting `< 1.0 W` idle and cool sustained operation):**
  1. **Stop `OpenUiActivity` over-boosting (`open_cpu_gov.c` & `a740_wddm_bridge.c`):** Currently *any* DWM flip (blinking cursor, 24/30 fps video, subtle web animation) holds CPU clusters at `1.3 / 2.2 / 2.4 GHz` and GPU at `615 MHz` for 200 ms. Gate UI boost on **actual input activity (touch/HID) or sustained high-rate flips (`>= 45 fps`)**, and let low-rate video playback stay on normal load-based DCVS (`124–315 MHz`).
  2. **Closed-loop `TSENS` thermal ceiling (`open_cpu_gov.c`):** Read SM8550 on-die `TSENS` sensors (`0x0C263000` / `0x0C265000`) every 500 ms and smoothly step down `MaxIdx` for Gold/Prime clusters above `65°C / 75°C` so background tasks (Windows Update, Chrome tabs) can never make the device arbitrarily hot.
  3. **ACPI `_LPI` Cluster/System C3 Power Collapse:** Add ARM PSCI `_LPI` C1 (WFI), C2 (Core Retention), and C3 (Cluster/System Power Collapse) tables in UEFI/ACPI so idle power drops from `2.7 W` toward native ARM64 laptop levels (`< 1.0 W`).
  4. **Electrical Cover-Panel Power-Off & Screen-Off Lifecycle:** Power down the cover panel rails/DSI link (not just black pixels) and wire the physical power button + display timeout to full DSI/panel sleep (`DCS 0x28` + `0x10`).

---

## 6. Sleep / Modern Standby (S0ix + Power-Button Sleep/Wake)

- **Current state:** Display auto-off turns off inner-panel backlight (`DCS 0x51 = 0`, saving ~0.36 W). Offline-verified artifacts ready for live testing:
  - `drivers/gpu/topazgpu-opt2/kmd/disp.c` (compiled): opt-in (`C:\topaz\panel.dcs_sleep`) true MIPI DCS `0x28/0x10 -> 0x11/0x29` OLED panel sleep/wake in `BlPanel()`.
  - `drivers/audio/OpenAudio/open_audio.cpp` (v1.0.0.14, compiled & signed): `IPowerNotify::PowerChangeNotify` powers down all 3 TFA9873 amps (`PWDN=1`, `0x00=0x4299`) on D3 sleep and restores (`0x4298`) on D0 wake.
  - `drivers/power/OpenPowerLpi/OpenPowerLpi.asl` (`iasl`-verified): SM8550 `SYSM/CLUS/CPU0..7` `_LPI` DRIPS hierarchy (`0x4100C344`).
- **Concrete path:**
  1. **Power-Button Sleep/Wake (`OpenButtons` + `topazgpu-opt2`):** Wire physical power-button press to Windows `HID_USAGE_GENERIC_SYSCTL_SLEEP` / display-off, and verify clean second-press wake without losing DWM or touch.
  2. **True OLED/DSI Sleep (`disp.c`):** On display-off (`DxgkDdiSetPowerState` -> `PowerDeviceD3`), send MIPI DCS `0x28` (Display Off) + `0x10` (Enter Sleep Mode), park the MDP autorefresh/vsync timer, and on `PowerDeviceD0` send `0x11` (Sleep Out) + `0x29` (Display On) + restore brightness.
  3. **Subsystem Quiesce on Standby:** Pause `OpenAudio` stream / put TFA9873 amps into `PWDN=1` (`0x00=0x4299`), park `OpenCpuGov` & GPU DCVS timers, and put Goodix touch + WCN7850 Wi-Fi into low-power D3 / wake-armed state.
  4. **Modern Standby (`S0ix` / DRIPS):** Enable ACPI `FADT.LOW_POWER_S0_IDLE_CAPABLE` + `_LPI` C3 cluster/system power collapse so Windows enters true DRIPS with minimal overnight battery drain.

