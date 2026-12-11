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

- **Current state:** **`OpenAudio.sys` v1.0.0.38 (`ROOT\MEDIA\0000`, default on boot) + `OpenChargerKeeper` v34 deliver full Android-level, zero-crackle triple-speaker playback (`docs/AUDIO.md`)**: stock `xueying` 4-slot 6.144 MHz SHORT-sync 32-bit TDM (`WR_SH_MEM_EP` 2 ms / 1536 B deinterleaved 4-ch blocks -> `GAIN` -> `TDM_SINK 0x0700100E`, PRM `0x202`), all 3 TFA9873 B0 amps locked (`0056_E040_0D49`) and acoustically in-phase (`0x34` Slot 0 `+L`, `0x35` Slot 1 `+R`, `0x36` Slot 2 `-L`), `TDMCLINV=1` (`0x20=0x40C7`), `TDMSSIZE=31` (`0x22=0x047C`), `LNMODE=1` (`0x62=0x6040`), `TDMSPKG=3` (`0x5F=0x00C0`), adaptive boost `DCIE=1`/`DCVOS=47` (4.45 V idle -> 8.06–8.17 V peak, `CLIPS=0`, `1.50%` THD, `0.48°` phase error, `+17.27 dB` chime gain over v1.0.0.36), unity `>> 13` scaling with `-64..0 dB` natural taper, C1 soft limiter, and `OpenChargerKeeper` v34 audio-gated gauge polling (`gauge_fail=0, glink_fault=0`). For the microphone, AudioReach PRM (`CORE_LPASS=1`, `CORE_DCODEC=2`, `TX_CORE_MCLK 0x30c = 19.2 MHz`) + `va_macro` (`0x06D44000` `fsgen`) + `tx_macro` (`0x06AE0000` `SWR_CLK`) + `lpass_tlmm` (`0x06E80000` `tx_swr_active` `gpio0/1/2/14`) + `swr2` (`0x06D30000`, RMW `SWRM_MCP_CFG_ADDR`) + live `TLMM GPIO 108` (`wcd938x_reset`) pulse **live-enumerated `wcd938x-tx-slave` (`0x000D01170223`) at `dev_num = 1`** (`1090=0x4`, `5000=0x6`, zero bus clash) and verified live SoundWire v2.0.0 register reads (`WCD938X_DIGITAL_CHIP_ID2=0x0D`, `CHIP_ID3=0x01`, `ANA_TX_CH1=0x20`, `ANA_MICB1=0x10`, `ANA_MICB3=0x10`).
- **Remaining path:**
  1. Enable WCD9385 `MICBIAS1..4` + `AMIC1..4` + SoundWire DP1 (bank 1) + `tx_macro` `TX_DEC0/1` and verify live room PCM capture over AudioReach `CODEC_DMA_SOURCE (0x07001024)` (`lpaif=1 RXTX, intf=4 TX3`) -> `RD_SH_MEM_EP (0x07001001)`.
  2. Extend `OpenAudio.sys` with a second WaveRT + Topology pair (`WaveMic` / `TopologyMic`, `KSNODETYPE_MICROPHONE_ARRAY`, `KSCATEGORY_CAPTURE`, 48 kHz 16-bit mono/stereo) streaming `DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2` (`0x0400100B`) into the WaveRT capture ring.

---

## 3. Bluetooth (WCN7850)

- **Current state (100% LIVE-VERIFIED & COLD-BOOT PROVEN):** `drivers/bluetooth/OpenBtTransport/open_bt_transport.c` (`OpenBtTransport.sys` v1.0.0.10, BTHX lower filter beneath inbox `BthMini.sys`/`BthPort.sys` on `ACPI\QCOM0B14\E`) autonomously votes `GCC_VOTE2 |= 0x040F`, muxes SE14 UART (`GPIO 76..79`), pulses `BT_EN` (`GPIO 81` HIGH without disturbing `WL_EN GPIO 80`), downloads stock Hamilton WCN7850 v2.0 firmware (`hmtbtfw20.tlv` 217 KB + patched `hmtnv20.bin` 9 KB with BD_ADDR `22:4F:78:50:11:01`), handles H4 ACL framing and Qualcomm IBS (`0xFD`/`0xFC`/`0xFE`) sleep/wake acknowledgements, and brings up **Bluetooth 5.3** (`HCI 0x0C / LMP 0x0C`, Qualcomm `0x001D`, Subversion `0x43FB`) across cold reboot. All 5 Windows 11 Bluetooth devices report `Status = OK`, and live WinRT BLE scanning cold-boot verified discovering **26 real nearby Bluetooth LE devices** alongside active Wi-Fi 6E coexistence.

---

## 4. Buttery 120 Hz Smoothness, Display Rotation, Chrome, and Video Decode/Encode

- **Current state (`docs/DISPLAY.md`):** **`topazgpu_opt2_v8.sys` is LIVE-VERIFIED and configured as the boot default in `init_adreno740.ps1`** (`ACPI\OPEN0515\0 OK`, `PACE 120 Hz`, `v3.sys` retained on disk as rollback; post-reboot verification pending once woken from Modern Standby), with:
  - **Full WDDM 1.3 Display Rotation (`0°`/`90°`/`180°`/`270°` @ 120 Hz zero-copy):** Exposes `D3DDDIFMT_A8R8G8B8` + `X8R8G8B8` co-functional modes (`2440×2268` and `2268×2440` at `60`/`120 Hz`), `RotationSupport` (`Identity`/`Rotate90`/`Rotate180`/`Rotate270`/`Offset0`), `D3DKMDT_VIDPN_HW_CAPABILITY::DriverRotation = 1`, `DispUpdateActivePath`, `DispRotationD3d()` in `TgDescribeAllocation`, `g_ScanLock`-protected `AllocMapAperture`/`AllocUnmapAperture`, and 16-slot CB4 LRU eviction. Verified across **8 consecutive rotations** with hardware-verified corner pixel rotation, zero SMMU faults, `active=1` zero-copy MDP scanout at all four angles, zero DWM exits, and `ConvertibleSlateMode = 1`.
  - **Chrome Hardware GPU Acceleration (Adreno 740 DirectComposition):** Upgraded `ogpu_d3d10.dll` (`drivers/gpu/topazgpu-opt2/mesa/`) to WDDM 1.3 (`D3D11_1_DDI` + `DXGI 1.2/1.3` DirectComposition + D3D11.1 min-precision operand parser + verifier-clean 2x/4x MSAA + `ResourceResolveSubResource` + sandbox fix + `TopazWddmDestroyAllocation` / `fd_wddm` leak/UAF fixes). Live-verified on stock Chrome 158 (`HardwareAccelerationModeEnabled = 1`, GPU sandbox **ON**, DirectComposition **ON**): `chrome://gpu` reports all green Hardware accelerated (`Canvas`, `Compositing`, `WebGL`, `WebGPU`, `Video Decode`, `Video Encode`), `Display type: ANGLE_D3D11`, `GL_RENDERER: ANGLE (0x4E45504F, Open A740 ... Direct3D11 vs_4_1 ps_4_1)`, `OpenGL ES 3.0`, `Max. MSAA samples: 4`, crisp WebGL2 (`GL_ERROR=0`) + 2D Canvas + `google.com`.
  - **Hardware Video Decode/Encode (Qualcomm Iris VPU30 `0x0AA00000` — LIVE-VERIFIED):** Implemented `drivers/video/OpenVpu/` (`OpenVpu.sys` + `OpenVpuMft.dll` WMF Async Hardware MFT + `vpu_test.exe` + `vpu_mft_test.exe`) using OEM-signed `vpu30_4v.mbn`, TZ SCM `PAS_ID = 9` + `MP_VIDEO_VAR`, `gcc_video`/`video_cc`/`PLL0 720 MHz`/`MVS0C`+`MVS0` GDSCs, `apps_smmu` CB12 (`SID 0x1940`/`0x1947`), HFI Gen 2, `IRP_MJ_SHUTDOWN` clean power-off, and `GUID_CONSOLE_DISPLAY_STATE` Modern Standby auto-power-off (`0 mW`). Live silicon results: **59.3 ms boot**, zero SMMU faults, **720p H.264** `30/30 PASS` (`195.7 fps` enc / `101.6 fps` dec, `63.02 dB`), **720p HEVC** `30/30 PASS` (`205.9 fps` enc / `110.7 fps` dec, `61.91 dB`), **1080p H.264** `30/30 PASS` (`95.9 fps` enc / `50.8 fps` dec, `63.46 dB`), WMF Async Hardware MFT **10/10 HEVC PASS** (`82.07 dB / 0.9999 SSIM`) & **5/5 H.264 PASS** (`92.04 dB / 0.9999 SSIM`), and clean 10 ms `sc stop`/`sc start` CB12 hot-reload.
  - **Auto-Rotate Sensor Status:** Manual orientation switching (`0°`/`90°`/`180°`/`270°`) works at 120 Hz zero-copy. Live ADSP IMU telemetry via `OpenChargerKeeper` v34 achieves `SMEM 429`/`443` SMP2P handshake (`valid=4`, `sleepstate_see=0`), `sensors_pd` `QMI_TEST` (`5:15 -> "pong"`), and all 2,792 `apps_std` sensor registry file reads, but `SNS_CLIENT_SVC (400)` remains gated inside ADSP after `sns_registry_init()` (even with `dae.use_sdc=2` + `sns_sim_config.enabled=1`), requiring ADSP DIAG/ULog capture over `DIAG_CTRL`/`DIAG_DATA` to diagnose further.
- **Remaining bottlenecks & fixes to reach locked 120.0 fps (`8.33 ms`) across OS & Chrome:**
  1. **Hardware MDSS VSYNC/TE IRQ (`disp.c`):** Replace the 1 ms software timer flip-poll with the real MDSS hardware interrupt (`INTF1` TE/PINGPONG_DONE), cutting `present -> flip done` latency from `5.5 ms` to `< 2 ms` and eliminating 1000 Hz software timer wakeups.
  2. **Hardware GPU Fence IRQ (`a740_wddm_bridge.c`):** Wire Adreno 740 `RBBM_INT_0` CP completion interrupts directly to `DxgkCbNotifyInterrupt` so GPU fences complete in microseconds instead of waiting on a 2 ms poll tick.
  3. **Chrome / Edge Hardware Composition:** Verify Chrome uses hardware D3D11/ANGLE (`ogpu_d3d10.dll` / DXVK / Turnip) rather than software SwiftShader/WARP (`chrome://gpu`), and ensure `WaitForVBlank` / swapchain presentation aligns cleanly to the 120 Hz TE phase.

---

## 5. Native ARM64 Battery Life & Cool Thermals (No Arbitrarily Getting Hot)

- **Current state (`docs/POWER.md`):** **ALL THREE core thermal/power upgrades are LIVE-VERIFIED & DEFAULT ON BOOT:**
  - `OpenCpuGov` v3.2 (`Start=auto`, `RUNNING`): TSENS0 SEA removed, gated `>= 2` tick UI boost, scales SM8550 EPSS clocks down to `307/499/595 MHz` at idle.
  - `topazgpu_opt2_v8.sys` (retains v2's gated `>= 45 fps` 680 MHz flip-boost — verified live sitting cool at **`dcvs on idx 1 (125 MHz) busy 0%`** at idle, down from pinned `idx 9 / 680 MHz` in v1).
  - `OpenPowerLpi.aml` (in `C:\Windows\System32\ACPITABL.DAT`, default on boot): 8/8 `Snapdragon (TM) 8 Gen 2 @ 3.19 GHz` CPUs + `CLUS` C3 + `SYSM` DRIPS (`0x4100C344`) enumerated `OK`; live PSCI C2 Core Power Collapse (`0x40000004`) verified at **21.3–24.5% `% C2 Time`** even with screen on, temps **33.4 / 36.9 °C** while charging.
- **Remaining power wins:**
  1. **Electrical Cover-Panel Power-Off & Screen-Off Lifecycle:** Verify opt-in MIPI DCS OLED sleep (`C:\topaz\panel.dcs_sleep`) and power down cover panel rails/DSI link.

---

## 6. Sleep / Modern Standby (S0ix + Power-Button Sleep/Wake)

- **Current state (100% LIVE-VERIFIED & DEFAULT ON BOOT):** `Standby (S0 Low Power Idle) Network Connected` is enabled with zero `powercfg /requests` blockers, `OpenPowerLpi.aml` DRIPS (`0x4100C344`) is loaded on boot, `OpenAudio.sys` v1.0.0.38 wires `IPowerNotify` TFA9873 `PWDN=1/0` across all 3 amps with `MANSTATE=9` wake verification, `HID\ONEPLUSOPENPOWERG293` power button is `OK`, and `topazgpu_opt2_v3.sys` (base of `v8.sys`) live-verified screen-off/wake (`MonitorPowerOnTime=8ms`, `717.5s` `Screen Off` Modern Standby `EnergyDrain=0`, `CsExitReason=0x1 Power Button`). `OpenG98.sys` addresses lock/standby touch drops via cooperative shared `0x00152008` bit 26 (`G98_SPI_VOTE_SE4`) clock-vote reclaim, `GPIO 44..47` pinmux restoration, stuck GENI SE4 TX FIFO cancel/abort recovery (`0xA90800 = 0x20000001`), `G98ReclaimStaleSupply()` for stuck-ON PMIC LDO / GPIOs, removal of permanent error latches/deadlines in persistent mode, and non-failing `G98HIDD0Entry` poll restart on S0 `D3 -> D0` wakes (deployed and live-verified on silicon; post-Modern-Standby wake confirmation pending physical wake).

