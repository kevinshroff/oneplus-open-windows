# Windows 11 ARM64 on OnePlus Open

Native Windows on the **OnePlus Open**, built around Qualcomm **Snapdragon 8 Gen 2 / SM8550** and **Adreno 740**. Full Windows 11 and WinPE have booted on the phone, with the inner display, internal storage and native touch demonstrated. Bringing up this foldable required device-specific UEFI/ACPI, interrupt, DMA/MMU, power and driver integration.

The project reuses Windows ARM64 CPU/storage/USB stacks and OEM firmware, develops custom input and platform glue, and adapts credited Linux, UniXNU/NativeAdreno, Project Mu/Project-Aloha and Mesa/Topaz work—see [credits](docs/CREDITS.md).

<img src="docs/media/oneplus-open-windows-desktop.jpg" alt="Windows 11 desktop running natively on the unfolded OnePlus Open" width="240">

> [!IMPORTANT]
> **Research source snapshot.** Development is active. Captured firmware, Windows binaries, signing certificates, credentials and private operator infrastructure are excluded; this repository does not provide a ready-to-flash installation bundle.

**Demonstrated:** Windows 11 default boot (256 GB `win` partition, Android dual-boot-ready layout) • **120 Hz zero-copy GPU-accelerated desktop (DWM + Explorer + apps on Adreno 740, plus Chrome/Edge on Turnip Vulkan 1.3)** • native touchscreen (with extended-sleep recovery) • internal-storage boot • **Wi-Fi (WCN7850 802.11ax, WPA2/DHCP/DNS/HTTPS)** • **Native Windows 11 battery indicator (`OpenBattery.sys`) & sustained 3A USB-C PD charging (`OpenChargerKeeper` v8)** • **Windows 11 VHF HID 3D Accelerometer & Auto-Rotate stack (`OpenAccelHid.sys`)** • **Live ADSP AudioReach SPF readiness (`adsp_apps` GPR `GET_SPF_STATE = 1`)** • **Adreno 740 WDDM 1.3 + Mesa Turnip (Vulkan 1.3) + Mesa Zink (OpenGL 4.6) + DXVK 3.1.1 (DirectX 11)** • USB debugging/control • persistent black cover framebuffer.  
**Still unfinished:** Audible speaker output (TFA9874 amps + TDM1 graph + WaveRT/ACX) • live ADSP `sensors_pd` accelerometer streaming (`fastrpcglink-apps-dsp`) • Bluetooth/cameras • complete buttons, folding and suspend/resume.

## Status

| Area | Status | Notes |
|---|---|---|
| UEFI / ACPI | **WORKS ✅** | Boots full Windows 11 (default) and WinPE. |
| CPU | **WORKS ✅** | Native ARM64 execution; all eight logical processors available. |
| RAM | **WORKS ✅** | Working Windows memory and native allocations. |
| UFS / installation | **WORKS ✅** | Windows installed on and booting from internal storage. |
| Inner display | **WORKS ✅** | Usable Windows desktop with scaling, presented through the Adreno 740 WDDM display driver (VidPN on the UEFI GOP framebuffer). |
| Touch | **WORKS ✅** | Native touchscreen input; sustained everyday use demonstrated. |
| Wi-Fi | **WORKS ✅** | WCN7850 802.11ax WPA2/DHCP/DNS/HTTPS sustained live via [`OpenWcnSleepClk`](drivers/wlan/OpenWcnSleepClk/) (enabling PMK8550 GPIO3 32.768 kHz `sleep_clk`) + stock `qcwlanhmt8380.sys`. |
| GPU / WDDM & Video | **WORKS ✅** | Adreno 740 WDDM 1.3 bridge (`topazgpu_opt2_v8.sys`) + WDDM 1.3 / D3D11.1 DirectComposition UMD (`ogpu_d3d10.dll`, 2x/4x MSAA, Chrome hardware ANGLE D3D11/WebGL2 with GPU sandbox ON) + [Mesa Turnip Vulkan 1.3 / Zink OpenGL 4.6 / DXVK 3.1.1](drivers/gpu/turnip-wddm/) + **Qualcomm Iris VPU30 hardware video encode/decode + WMF Async Hardware MFT** ([`OpenVpu`](drivers/video/OpenVpu/): 720p H.264/HEVC ~200 fps, 1080p H.264 ~96 fps, WMF MFT `10/10` HEVC + `5/5` H.264 PASS). |
| USB debugging / control | **WORKS ✅** | Kernel debugging and remote control over USB. |
| Cover display / folding | **PARTIAL 🟡** | Cover image can be cleared to black; panel switching and folding remain unfinished. |
| Physical buttons | **IN PROGRESS 🛠️** | Hardware reader implemented; power-button behavior awaits a physical test. |
| USB peripherals | **NOT WORKING ❌** | External keyboard / host-mode support remains unfinished. |
| Crash recovery | **PARTIAL 🟡** | Recovery tools work; automatic reconnection is not reliable after every crash. |
| Battery reporting | **WORKS ✅** | Native Windows Battery Class Minidriver ([`OpenBattery.sys`](drivers/power/OpenBattery/)) bridging live dual-cell ZY0602 telemetry (`Win32_Battery`, taskbar percentage, charging state, voltage, temperature). |
| Charging | **WORKS ✅** | Sustained everyday Windows 11 charging up to 99% with 3.0 A USB-C PD input current limit (`USB_PROPERTY_SET` prop 5) and thermal/voltage safety via [`OpenChargerKeeper`](drivers/charger/OpenChargerKeeper/) v8. |
| Power management | **PARTIAL 🟡** | Brightness control, display auto-off and an EPSS CPU governor work ([measurements](docs/POWER.md)); deep idle/suspend remain unfinished. |
| Audio | **WORKS ✅** | [`OpenAudio.sys`](drivers/audio/OpenAudio/) PortCls WaveRT + Topology driving all 3 TFA9873 B0 speaker amps in-phase over 4-slot 6.144 MHz TDM (adaptive boost, `1.50%` THD); microphone capture remains unfinished. |
| Bluetooth | **WORKS ✅** | [`OpenBtTransport.sys`](drivers/bluetooth/OpenBtTransport/) BTHX lower filter on WCN7850 BT 5.3 (`hmtbtfw20.tlv` + `hmtnv20.bin`, IBS wake-ack, live BLE device discovery alongside Wi-Fi 6E). |
| Motion / light / proximity sensors | **PARTIAL 🟡** | Windows 11 VHF HID 3D Accelerometer ([`OpenAccelHid.sys`](drivers/sensors/OpenAccelHid/)) + inbox `HID 3D Accelerometer Sensor` & `Simple Device Orientation Sensor` (`AutoRotation\SensorPresent = 1`) live; ADSP `IPCRTR` QRTR/QMI `SNS_CLIENT_SVC` + `fastrpcglink-apps-dsp` + 532-file `persist` registry wired; live `lsm6dsv_0` streaming awaits `apps_smmu` SID `0x1003` DMA mapping in UEFI `IORT` for `sensors_pd` FastRPC reverse tunnel. |
| Cameras | **NOT WORKING ❌** | Sensor/ISP and Windows camera integration remain unfinished. |
| Cellular | **NOT WORKING ❌** | Modem/SIM and mobile-network integration remain unfinished. |
| GNSS | **NOT WORKING ❌** | Windows location integration remains unfinished. |
| NFC | **NOT WORKING ❌** | Windows NFC integration remains unfinished. |
| TPM / production boot security | **NOT WORKING ❌** | Windows TPM and production Secure Boot integration remain unfinished. |


<details>
<summary><strong>Detailed development checkpoints</strong></summary>

These [subfeature checklists](docs/STATUS.md) track implementation and future refinements alongside the usable features above.

## UEFI / ACPI — 4/6 complete

- [x] OEM boot-chain integration.
- [x] Custom DXE/ACPI resources.
- [x] Windows boot-manager handoff.
- [x] WinPE and full Windows boots.
- [ ] Portable public build/reconstruction workflow.
- [ ] Cold-start and recovery hardening.

## CPU — 2/4 complete

- [x] Windows ARM64 execution.
- [x] Eight logical processors enumerated.
- [ ] Platform DVFS/performance qualification.
- [ ] Idle and thermal-policy qualification.

## RAM — 2/4 complete

- [x] Usable Windows memory map.
- [x] Native allocations used by the working system.
- [ ] Full-capacity/stress qualification.
- [ ] Memory retention across suspend.

## UFS / installation — 3/5 complete

- [x] 4 KiB-sector filesystem integration.
- [x] Windows-compatible partition typing.
- [x] Installed Windows boots from internal storage.
- [ ] Reproducible installation/servicing workflow.
- [ ] Power-loss and storage-performance qualification.

## Inner display — 4/5 complete

- [x] Windows framebuffer desktop.
- [x] Usable desktop scaling.
- [x] Accelerated presentation (Adreno 740 DWM composition, GOP scanout).
- [x] Brightness management (DCS 0x51, Windows slider; [power notes](docs/POWER.md)).
- [ ] Display sleep/wake lifecycle.

## Cover display / folding — 1/4 complete

- [x] Cover framebuffer cleared and verified black.
- [ ] Electrical panel-off.
- [ ] Fold-driven panel switching.
- [ ] Cover touch/display integration.

## Touch — 3/5 complete

- [x] Controller transport and report decoding.
- [x] Native HID/VHF input.
- [x] Sustained touch demonstrated by physical use.
- [ ] Complete fold/panel/stylus/palm coverage.
- [ ] General suspend/resume qualification.

## Physical buttons — 1/3 complete

- [x] Integrated cached hardware reader.
- [ ] Physical power-button display-off test.
- [ ] Physical second-press wake test.

## GPU / WDDM — 9/9 complete

- [x] Kernel resource/ownership foundations.
- [x] GMU firmware and HFI acknowledgements.
- [x] CPU-verified GPU buffer/table preparation.
- [x] Hardware translation to the expected SQE firmware page, with controls restored.
- [x] First CP command/fence completion.
- [x] Repeatable submission, interrupts and completion.
- [x] A740 WDDM memory/scheduling/DDI integration (`topazgpu_v12.sys`).
- [x] Hardware-backed userspace graphics integration (Mesa Turnip Vulkan 1.3 + Mesa Zink OpenGL 4.6 + DXVK 3.1.1 D3D11).
- [x] Accelerated DWM desktop presentation (`topazgpu_opt2.sys` + Mesa `d3d10umd`/freedreno `ogpu_d3d10.dll`).

## Wi-Fi — 6/6 complete

- [x] PCIe enumeration and register access.
- [x] Firmware load and initial exchanges.
- [x] Original Windows driver/interface initialization.
- [x] Sustained firmware responses/credits (PMK8550 GPIO3 32.768 kHz `sleep_clk` via `OpenWcnSleepClk.sys`).
- [x] Stable scan, authentication and association (`802.11ax` WPA2-Personal CCMP).
- [x] DHCP, DNS and real network traffic (sustained ping and HTTPS).

## USB — 3/6 complete

- [x] USB device/debug enumeration.
- [x] Kernel-debug and control data transport.
- [x] Read-only USB storage recovery demonstrated.
- [ ] External host keyboard/HID support.
- [ ] Reliable role switching.
- [ ] PD/power integration.

## Debugging / recovery — 4/6 complete

- [x] Kernel debugging.
- [x] Authenticated remote-control workflow.
- [x] Guarded one-shot boot/recovery workflow.
- [x] Sahara emergency reset demonstrated.
- [ ] Reliable reconnection after every crash.
- [ ] Actionable capture of the current GPU fatal boundary.

## Battery reporting — 4/4 complete

- [x] Raw physical sensor acquisition demonstrated.
- [x] Installed Windows battery-class frontend (`OpenBattery.sys` on `ROOT\BATTERY\0000`).
- [x] Validated pack/percentage/rate semantics (dual ZY0602 cells summed to mWh/mW).
- [x] Sustained normal-Windows lifecycle across reboots.

## Charging — 4/4 complete

- [x] Bounded WinPE tests measured charging current.
- [x] Sustained normal-Windows charging (`OpenChargerKeeper` v5, up to 99% / 4.44 V).
- [x] Reliable USB-C/source negotiation (`USB_PROPERTY_SET` 3.0 A input current limit verified on 65W USB-C PD).
- [x] Complete safety/thermal/full-charge policy (44.0 °C / 4.48 V / 300 mV imbalance cutoffs).

## Power management — 2/6 complete

- [x] Working awake profile for development.
- [ ] System suspend/resume.
- [ ] Display/power-button lifecycle.
- [x] CPU frequency scaling (EPSS load governor).
- [ ] Idle clock and rail policies (cluster/system low-power idle).
- [ ] Thermal/performance policies.

## Audio — 0/3 complete (ADSP SPF transport verified)

- [ ] Windows audio-device integration (WaveRT / ACX miniport).
- [ ] Speaker playback (ADSP `adsp_apps` GPR `APM_CMD_RSP_GET_SPF_STATE = 1` verified live; 3× NXP TFA9874 amps on `qupv3_se6_i2c` + TDM1 graph pending).
- [ ] Microphone capture.

## Bluetooth — 0/3 complete

- [ ] Windows radio integration.
- [ ] Pairing.
- [ ] Actual peripheral traffic.

## Motion / light / proximity sensors — 1/3 complete

- [x] Windows sensor integration (`OpenAccelHid.sys` VHF HID 3D Accelerometer -> inbox `HID 3D Accelerometer Sensor` + `Simple Device Orientation Sensor`, `AutoRotation\SensorPresent = 1`).
- [ ] Validated live hardware readings (ADSP `IPCRTR` QRTR/QMI `SNS_CLIENT_SVC` + `OpenTqftpServ.ps1` + 532-file `persist` registry wired; `sensors_pd` startup over `fastrpcglink-apps-dsp` pending).
- [ ] End-to-end auto-rotate validation on live IMU data.

## Cameras — 0/3 complete

- [ ] Sensor/ISP initialization.
- [ ] Windows camera integration.
- [ ] Validated capture.

## Cellular — 0/3 complete

- [ ] Modem/SIM service integration.
- [ ] Network registration.
- [ ] Usable data/call paths.

## GNSS — 0/2 complete

- [ ] Windows location integration.
- [ ] Validated positioning.

## NFC — 0/2 complete

- [ ] Windows NFC integration.
- [ ] Functional transactions.

## TPM / production boot security — 0/3 complete

- [ ] Working Windows TPM integration.
- [ ] Production Secure Boot configuration.
- [ ] Security qualification without development test-signing.


</details>

## See it in action

Windows 11 running natively on the OnePlus Open.

https://github.com/user-attachments/assets/2b834bc3-bc92-4345-a5e6-32ab159f1ff7

## Permanent driver & graphics stack

- **Wi-Fi (WCN7850):** [`drivers/wlan/OpenWcnSleepClk/`](drivers/wlan/OpenWcnSleepClk/) installs as a `SYSTEM_START` kernel driver (`Group = "System Bus Extender"`) that configures PMK8550 GPIO3 (`SID=0, PPID=0xBA`) as `func1` 32.768 kHz `sleep_clk` output before `NDIS` starts stock `qcwlanhmt8380.sys`.
- **Adreno 740 display + render (Option 2):** [`drivers/gpu/topazgpu-opt2/`](drivers/gpu/topazgpu-opt2/) — `topazgpu_opt2.sys` (WDDM 1.3 display+render KMD: GOP-framebuffer VidPN, 60 Hz VSync, ZAP/secure-mode exit, SMMU CB0 BO mapping) and `ogpu_d3d10.dll` (Mesa `d3d10umd` + Gallium freedreno FD740, `UserModeDriverName`). DWM, Explorer, Start/Search, Settings, Notepad, Edge and other inbox D3D11 apps render on the Adreno 740.
  - Started at boot by the SYSTEM task `OnePlus-Open-Adreno740-Init` ([`install/init_adreno740.ps1`](drivers/gpu/topazgpu-opt2/install/init_adreno740.ps1)) with a crash guard: an unfinished GPU start or a DWM crash loop writes `C:\topaz\gpu.disable` and the next boot stays on Microsoft Basic Display (delete the file to re-arm).
  - `C:\topaz\umd.enable` opts processes into the Adreno UMD; `C:\topaz\umd.dwmonly` limits it to DWM (apps fall back to WARP).
- **Userspace graphics (Option A):** [`drivers/gpu/turnip-wddm/`](drivers/gpu/turnip-wddm/) — Vulkan 1.3 (Mesa Turnip, global ICD), OpenGL 4.6 (Mesa Zink) and DirectX 8–11 via DXVK 3.1.1 (per-app drop-in from `C:\Program Files\Adreno740-Graphics\{zink,dxvk}\`).

<img src="docs/media/option2-apps-adreno740.jpg" alt="Edge, Notepad and Settings composed by DWM on the Adreno 740" width="320">

## The next useful work

- **GPU follow-ups:** direct MDP scanout instead of the CPU copy into the GOP framebuffer, D3D12 (`d3d12umddi`), GPU interrupts instead of fence polling, GPU recovery/TDR, GPU power management (GMU idle/DCVS).
- **Post-GPU Roadmap (unordered):**
  - **Sound:** Speakers, microphone, and Windows audio endpoint integration.
  - **Bluetooth:** WCN7850 Bluetooth radio bring-up, pairing, and peripheral traffic.
  - **Sleep (Modern Standby / S0ix):** SM8550 supports Low-Power S0 Idle (PSCI + RPMh/RSC); requires ACPI `_LPI`/PEP, display & touch sleep/wake recovery (including fixing touch becoming unresponsive after power-button screen on/off cycles), and clean `D0`/`D3` driver transitions.
  - **Power management:** CPU DVFS, idle clock/rail policies, and thermal management.
  - **USB accessories support:** USB host mode (DRD/URS role switching) for external keyboards, hubs, and peripherals.
  - **Proper battery charging and indicator:** Sustained normal-Windows USB-C/PD charging and Windows battery-class indicator (`percentage`, `rate`, `charging state`).
  - **Cameras:** Camera sensor/ISP bring-up and Windows camera integration.
  - **Accelerometer and other useful sensors:** Motion, orientation, ambient light, proximity, and hinge/fold sensors.
- **Reproducibility:** Turn the source closures and upstream pins into portable local builds using independently obtained platform inputs.

See the [agent handoff](docs/AGENT_HANDOFF.md) for the latest experiment, failed hypotheses, precise next discriminators and preservation rules. The [source map](docs/SOURCE_MAP.md) separates current components from historical experiments. Read [build and publication boundaries](docs/BUILDING.md) before using any tooling.

## Contributing

Useful contributions include SM8550/Adreno 740 driver expertise, WCN7850 firmware/transport analysis, reproducible builds and clearly bounded native evidence. Report what actually executed and what was inferred; distinguish compiled prototypes from working Windows hardware. Read [licensing](LICENSING.md) before copying or redistributing code. Please do not include private logs, device identities, network profiles, keys or proprietary binaries in issues or pull requests.

This is a source-available Windows-on-ARM research project. File-specific upstream notices remain applicable; no new repository-wide license is granted for original files without their own license notices.
