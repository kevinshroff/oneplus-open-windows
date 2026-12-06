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

- **Current state:** `OpenAudio.sys` v1.0.0.25 (`ROOT\MEDIA\0000`, default on boot) provides **100% live-verified** speaker playback (`WR_SH_MEM_EP -> GAIN(0x2000) -> TDM_SINK 0x0700100E`, Q13 software volume/mute, 3x TFA9873 locked). The ADSP AudioReach capture graph (`CODEC_DMA_SOURCE 0x07001023` `lpaif_type=2 VA_MACRO, intf_idx=1` -> `GAIN 0x2000` -> `RD_SH_MEM_EP 0x07001001`) has been **live-verified** (`st=0x0` for OPEN/DMA/HW_MF/HW_FS/GAIN/RD_CFG/PREP/START + `0x05001005 DATA_BUFFER_DONE_V2` while speakers run).
- **Remaining path:**
  1. Vote LPASS VA_MACRO DMIC clock via PRM so `RD_SH_MEM_EP` returns live non-zero room audio PCM samples.
  2. Extend `OpenAudio.sys` with a second WaveRT + Topology pair (`WaveMic` / `TopologyMic`, `KSNODETYPE_MICROPHONE_ARRAY`, `KSCATEGORY_CAPTURE`, 48 kHz 16-bit mono/stereo) streaming `DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2` into the WaveRT capture ring.

---

## 3. Bluetooth (WCN7850)

- **Current state:** WCN7850 Wi-Fi 7 (`802.11ax`) is working cleanly with `OpenWcnSleepClk.sys` supplying PMK8550 GPIO3 32.768 kHz `sleep_clk`. `drivers/bluetooth/OpenBtUart/OpenBtUart.asl` (`_HID QCOM0B14`, `_CID QCOM0C16` matching `qcuart8380.inf`, QUPv3 SE14 `0x00898000`, GSIV `0x01ED`) is **live-enumerated (`ACPI\QCOM0B14\E`) via `C:\Windows\System32\ACPITABL.DAT` by default on boot**.
- **Remaining path:**
  1. Enable `GCC_QUPV3_WRAP2_S6_CLK` and assert `BT_EN` (TLMM GPIO 81), then bind `qcuart8380.sys` + `qcbtfmuart_hsp8280.sys` + `hpbtfw21.tlv`/`hpnv21.bin` to the Windows Bluetooth stack.
  2. Verify Bluetooth discovery, A2DP audio sink pairing, and BLE HID mouse/keyboard input.

---

## 4. Buttery 120 Hz Smoothness Across OS, Apps, and Chrome

- **Current state (`docs/DISPLAY.md`):** **`topazgpu_opt2_v2.sys` is LIVE-VERIFIED & DEFAULT ON BOOT** (`ACPI\OPEN0515\0 OK`, `PACE 120 Hz`, `~116-117 vsync/s`, `GPU start OK (DWM exits 0)`), with zero-copy Adreno 740 DWM scanout (`MDP VIG0+VIG1` via `CB 4`) and gated `>= 45 fps` 680 MHz flip-boost.
- **Remaining bottlenecks & fixes to reach locked 120.0 fps (`8.33 ms`) across OS & Chrome:**
  1. **Hardware MDSS VSYNC/TE IRQ (`disp.c`):** Replace the 1 ms software timer flip-poll with the real MDSS hardware interrupt (`INTF1` TE/PINGPONG_DONE), cutting `present -> flip done` latency from `5.5 ms` to `< 2 ms` and eliminating 1000 Hz software timer wakeups.
  2. **Hardware GPU Fence IRQ (`a740_wddm_bridge.c`):** Wire Adreno 740 `RBBM_INT_0` CP completion interrupts directly to `DxgkCbNotifyInterrupt` so GPU fences complete in microseconds instead of waiting on a 2 ms poll tick.
  3. **Chrome / Edge Hardware Composition:** Verify Chrome uses hardware D3D11/ANGLE (`ogpu_d3d10.dll` / DXVK / Turnip) rather than software SwiftShader/WARP (`chrome://gpu`), and ensure `WaitForVBlank` / swapchain presentation aligns cleanly to the 120 Hz TE phase.

---

## 5. Native ARM64 Battery Life & Cool Thermals (No Arbitrarily Getting Hot)

- **Current state (`docs/POWER.md`):** **ALL THREE core thermal/power upgrades are LIVE-VERIFIED & DEFAULT ON BOOT:**
  - `OpenCpuGov` v3.2 (`Start=auto`, `RUNNING`): TSENS0 SEA removed, gated `>= 2` tick UI boost, scales SM8550 EPSS clocks down to `307/499/595 MHz` at idle.
  - `topazgpu_opt2_v2.sys` (default on boot): gated `>= 45 fps` 680 MHz flip-boost — verified live sitting cool at **`dcvs on idx 1 (125 MHz) busy 0%`** at idle (down from pinned `idx 9 / 680 MHz` in v1).
  - `OpenPowerLpi.aml` (in `C:\Windows\System32\ACPITABL.DAT`, default on boot): 8/8 `Snapdragon (TM) 8 Gen 2 @ 3.19 GHz` CPUs + `CLUS` C3 + `SYSM` DRIPS (`0x4100C344`) enumerated `OK`; live PSCI C2 Core Power Collapse (`0x40000004`) verified at **21.3–24.5% `% C2 Time`** even with screen on, temps **33.4 / 36.9 °C** while charging.
- **Remaining power wins:**
  1. **Electrical Cover-Panel Power-Off & Screen-Off Lifecycle:** Verify opt-in MIPI DCS OLED sleep (`C:\topaz\panel.dcs_sleep`) and power down cover panel rails/DSI link.

---

## 6. Sleep / Modern Standby (S0ix + Power-Button Sleep/Wake)

- **Current state:** `Standby (S0 Low Power Idle) Network Connected` is enabled with zero `powercfg /requests` blockers, `OpenPowerLpi.aml` DRIPS (`0x4100C344`) is loaded on boot, `OpenAudio.sys` v1.0.0.25 wires `IPowerNotify` TFA9873 `PWDN=1/0`, `HID\ONEPLUSOPENPOWERG293` power button is `OK`, and `topazgpu_opt2_v2.sys` ships opt-in (`C:\topaz\panel.dcs_sleep`) MIPI DCS `0x28/0x10 -> 0x11/0x29` OLED sleep/wake.
- **Remaining path:**
  1. Live-verify MIPI DCS `0x28/0x10 -> 0x11/0x29` display-off/on transition (`C:\topaz\panel.dcs_sleep`) + `OpenAudio` TFA9873 `PWDN=1/0` + power-button sleep/wake + S0ix/DRIPS residency.

