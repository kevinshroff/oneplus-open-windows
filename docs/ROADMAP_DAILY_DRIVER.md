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

- **Current state:** **`OpenAudio.sys` v1.0.0.38 (`ROOT\MEDIA\0000`, default on boot) + `OpenChargerKeeper` v28 deliver full Android-level, zero-crackle triple-speaker playback (`docs/AUDIO.md`)**: stock `xueying` 4-slot 6.144 MHz SHORT-sync 32-bit TDM (`WR_SH_MEM_EP` 2 ms / 1536 B deinterleaved 4-ch blocks -> `GAIN` -> `TDM_SINK 0x0700100E`, PRM `0x202`), all 3 TFA9873 B0 amps locked (`0056_E040_0D49`) and acoustically in-phase (`0x34` Slot 0 `+L`, `0x35` Slot 1 `+R`, `0x36` Slot 2 `-L`), `TDMCLINV=1` (`0x20=0x40C7`), `TDMSSIZE=31` (`0x22=0x047C`), `LNMODE=1` (`0x62=0x6040`), `TDMSPKG=3` (`0x5F=0x00C0`), adaptive boost `DCIE=1`/`DCVOS=47` (4.45 V idle -> 8.06–8.17 V peak, `CLIPS=0`, `1.50%` THD, `0.48°` phase error, `+17.27 dB` chime gain over v1.0.0.36), unity `>> 13` scaling with `-64..0 dB` natural taper, C1 soft limiter, and `OpenChargerKeeper` v28 audio-gated gauge polling (`gauge_fail=0, glink_fault=0`). For the microphone, AudioReach PRM (`CORE_LPASS=1`, `CORE_DCODEC=2`, `TX_CORE_MCLK 0x30c = 19.2 MHz`) + `va_macro` (`0x06D44000` `fsgen`) + `tx_macro` (`0x06AE0000` `SWR_CLK`) + `lpass_tlmm` (`0x06E80000` `tx_swr_active` `gpio0/1/2/14`) + `swr2` (`0x06D30000`, RMW `SWRM_MCP_CFG_ADDR`) + live `TLMM GPIO 108` (`wcd938x_reset`) pulse **live-enumerated `wcd938x-tx-slave` (`0x000D01170223`) at `dev_num = 1`** (`1090=0x4`, `5000=0x6`, zero bus clash) and verified live SoundWire v2.0.0 register reads (`WCD938X_DIGITAL_CHIP_ID2=0x0D`, `CHIP_ID3=0x01`, `ANA_TX_CH1=0x20`, `ANA_MICB1=0x10`, `ANA_MICB3=0x10`).
- **Remaining path:**
  1. Enable WCD9385 `MICBIAS1..4` + `AMIC1..4` + SoundWire DP1 (bank 1) + `tx_macro` `TX_DEC0/1` and verify live room PCM capture over AudioReach `CODEC_DMA_SOURCE (0x07001024)` (`lpaif=1 RXTX, intf=4 TX3`) -> `RD_SH_MEM_EP (0x07001001)`.
  2. Extend `OpenAudio.sys` with a second WaveRT + Topology pair (`WaveMic` / `TopologyMic`, `KSNODETYPE_MICROPHONE_ARRAY`, `KSCATEGORY_CAPTURE`, 48 kHz 16-bit mono/stereo) streaming `DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2` (`0x0400100B`) into the WaveRT capture ring.

---

## 3. Bluetooth (WCN7850)

- **Current state (100% LIVE-VERIFIED & DEFAULT ON BOOT):** `drivers/bluetooth/OpenBtTransport/open_bt_transport.c` (`OpenBtTransport.sys` v1.0.0.5, BTHX lower filter beneath inbox `BthMini.sys`/`BthPort.sys` on `ACPI\QCOM0B14\E`) autonomously votes `GCC_VOTE2 |= 0x040F`, muxes SE14 UART (`GPIO 76..79`), pulses `BT_EN` (`GPIO 81` HIGH without disturbing `WL_EN GPIO 80`), downloads stock Hamilton WCN7850 v2.0 firmware (`hmtbtfw20.tlv` 217 KB + `hmtnv20.bin` 9 KB from `C:\OpenG81\bt_fw\`), and brings up **Bluetooth 5.3** (`HCI 0x0C / LMP 0x0C`, Qualcomm `0x001D`, Subversion `0x43FB`) across cold reboot. All 5 Windows 11 Bluetooth devices (`OnePlus Open WCN7850 Bluetooth 5.3 Radio`, `Microsoft Bluetooth Enumerator`, `Microsoft Bluetooth LE Enumerator`, `RFCOMM`, `Personal Area Network`) report `Status = OK` with live `BluetoothGetRadioInfo` + `HCI_INQUIRY` and simultaneous 100% Wi-Fi 6 GHz/2.4 GHz coexistence.

---

## 4. Buttery 120 Hz Smoothness Across OS, Apps, and Chrome

- **Current state (`docs/DISPLAY.md`):** **`topazgpu_opt2_v3.sys` is LIVE-VERIFIED & DEFAULT ON BOOT** (`ACPI\OPEN0515\0 OK`, `PACE 120 Hz`, `~116-117 vsync/s`, `GPU start OK (DWM exits 0)`), with zero-copy Adreno 740 DWM scanout (`MDP VIG0+VIG1` via `CB 4`), gated `>= 45 fps` 680 MHz flip-boost, and MIPI DCS OLED sleep-in (`0x28=1 0x10=1`, `70.3%` C2 idle). Chrome blank-window crash (`SwapChain11::reset HRESULT 0x887A0022`, GPU `exit_code=34`) is fixed system-wide via `HKLM\SOFTWARE\Policies\Google\Chrome\HardwareAccelerationModeEnabled = 0` (verified rendering non-blank pages while DWM still composites at 120 Hz).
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

- **Current state (100% LIVE-VERIFIED & DEFAULT ON BOOT):** `Standby (S0 Low Power Idle) Network Connected` is enabled with zero `powercfg /requests` blockers, `OpenPowerLpi.aml` DRIPS (`0x4100C344`) is loaded on boot, `OpenAudio.sys` v1.0.0.38 wires `IPowerNotify` TFA9873 `PWDN=1/0` across all 3 amps with `MANSTATE=9` wake verification, `HID\ONEPLUSOPENPOWERG293` power button is `OK`, and `topazgpu_opt2_v3.sys` live-verified screen-off/wake (`MonitorPowerOnTime=8ms`, `717.5s` `Screen Off` Modern Standby `EnergyDrain=0`, `CsExitReason=0x1 Power Button`). `OpenG98.sys` fixes lock/standby touch drops via cooperative shared `0x00152008` clock-vote ownership, `G98ReclaimStaleSupply()` for stuck-ON PMIC LDO / GPIOs, removal of permanent error latches/deadlines in persistent mode, and non-failing `G98HIDD0Entry` poll restart on S0 `D3 -> D0` wakes.

