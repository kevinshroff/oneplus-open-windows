<div align="center">

# Windows 11 ARM64 on OnePlus Open

**Native Windows 11 running on the OnePlus Open (Qualcomm Snapdragon 8 Gen 2 / SM8550 · Adreno 740 · Iris VPU30)**

![Platform](https://img.shields.io/badge/SoC-Snapdragon%208%20Gen%202%20(SM8550)-E31B23?style=flat-square)
![OS](https://img.shields.io/badge/OS-Windows%2011%20ARM64-0078D6?style=flat-square)
![Display](https://img.shields.io/badge/Display-2440%C3%972268%20%40%20120%20Hz%20Zero--Copy-2EA44F?style=flat-square)
![GPU](https://img.shields.io/badge/GPU-Adreno%20740%20WDDM%201.3%20%2B%20Vulkan%201.3-2EA44F?style=flat-square)
![Video](https://img.shields.io/badge/Video-Iris%20VPU30%20HW%20Enc%2FDec%20%2B%20WMF%20MFT-2EA44F?style=flat-square)
![Audio](https://img.shields.io/badge/Audio-3%C3%97%20TFA9873%20Speakers-2EA44F?style=flat-square)
![Wireless](https://img.shields.io/badge/Wireless-Wi--Fi%206E%20%2B%20Bluetooth%205.3-2EA44F?style=flat-square)

<br>

<table>
  <tr>
    <td align="center">
      <img src="docs/media/oneplus-open-windows-desktop.jpg" alt="Windows 11 desktop running natively on the unfolded OnePlus Open" width="260"><br>
      <sub><b>Native Windows 11 on Unfolded Inner Display</b></sub>
    </td>
    <td align="center">
      <img src="docs/media/option2-apps-adreno740.jpg" alt="Apps composed by DWM on Adreno 740" width="320"><br>
      <sub><b>120 Hz Zero-Copy Adreno 740 Desktop & Apps</b></sub>
    </td>
  </tr>
</table>

</div>

> [!IMPORTANT]
> **Research source snapshot.** Development is active. Captured OEM firmware, Windows binaries, signing certificates, credentials, and private operator infrastructure are excluded; this repository does not provide a ready-to-flash installation bundle.

The project reuses Windows ARM64 CPU, storage, Wi-Fi, Bluetooth, and Media Foundation stacks alongside OEM firmware, develops custom kernel/user-mode drivers and platform glue, and adapts credited Linux, UniXNU/NativeAdreno, Project Mu/Project-Aloha, and Mesa/Topaz work — see [docs/CREDITS.md](docs/CREDITS.md).

---

## Highlights

### Working & Silicon-Verified Today
- **Default Boot & Storage:** Native Windows 11 ARM64 default boot on internal UFS storage (256 GB `win` partition, Android dual-boot-ready layout) with all 8 Kryo cores (`Snapdragon 8 Gen 2 @ 3.19 GHz`) and custom UEFI/ACPI.
- **120 Hz Zero-Copy Adreno 740 Desktop & Rotation:** Full WDDM 1.3 display + render stack (`topazgpu_opt2_v8.sys` + `ogpu_d3d10.dll`) with zero-copy MDP scanout via `apps_smmu` CB4, GPU-rotated `0° / 90° / 180° / 270°` orientation @ 120 Hz, MIPI DCS `0x51` brightness slider, and Adreno HFI DCVS clock scaling (`125–680 MHz`).
- **Hardware-Accelerated Chrome (DirectComposition + WebGL2):** Upgraded Mesa `d3d10umd` / Freedreno FD740 (`ogpu_d3d10.dll`) to WDDM 1.3 (`D3D11_1_DDI` + `DXGI 1.2/1.3` DirectComposition + 2×/4× MSAA + GPU sandbox **ON**). Stock Chrome renders `chrome://gpu` all-green Hardware accelerated (`ANGLE_D3D11`, `Open A740`, `OpenGL ES 3.0`, WebGL2 + 2D Canvas). Also includes **Mesa Turnip Vulkan 1.3**, **Mesa Zink OpenGL 4.6**, and **DXVK 3.1.1 D3D11**.
- **Qualcomm Iris VPU30 Hardware Video Decode & Encode:** Native kernel driver (`OpenVpu.sys`) + COM-registered **WMF Asynchronous Hardware MFT** (`OpenVpuMft.dll`) driving the SM8550 Iris VPU30 (`0x0AA00000`, `CB12`, `PLL0 720 MHz`, TZ SCM `PAS_ID=9`, HFI Gen 2). Verified **~200 fps** 720p H.264/HEVC & **~96 fps** 1080p H.264 encode/decode roundtrips and **15/15 WMF MFT** H.264 & HEVC passes, plus `IRP_MJ_SHUTDOWN` and `0 mW` Modern Standby auto-power-off.
- **Full-Volume Triple-Speaker Audio:** Native PortCls WaveRT + Topology driver (`OpenAudio.sys`) driving all three NXP TFA9873 B0 amplifiers in-phase over AudioReach SPF 4-slot 6.144 MHz TDM with adaptive boost (`4.45 V -> 8.17 V`, `1.50%` THD, `CLIPS=0`) and Modern Standby `D3/D0` power transitions.
- **Wi-Fi 6E & Bluetooth 5.3:** WCN7850 802.11ax Wi-Fi (`OpenWcnSleepClk.sys` + stock `qcwlanhmt8380.sys`) and WCN7850 Bluetooth 5.3 (`OpenBtTransport.sys` BTHX lower filter + IBS wake-ack + live BLE discovery alongside Wi-Fi 6E).
- **Touchscreen & Power Button:** Native HID/VHF inner touchscreen (`OpenG98`) with persistent S0 `D3 -> D0` wake recovery and physical power-button sleep/wake (`ONEPLUSOPENPOWERG293`).
- **Battery, Charging & Modern Standby (S0ix):** Native Windows battery indicator (`OpenBattery.sys`, dual ZY0602 gauges), 3.0 A USB-C PD charging (`OpenChargerKeeper`), ACPI `_LPI` DRIPS (`OpenPowerLpi.aml`), EPSS CPU governor (`OpenCpuGov` v3.3), and verified multi-cycle Modern Standby (`Kernel-Power 506/507`) across 28+ minutes with zero BSODs.

### Still Unfinished / Up Next
- **Microphone capture** (`WCD9385` TX slave already live-enumerated on SoundWire; WaveRT capture pin pending).
- **USB Host Mode / OTG** (`ACPI\PNP0D10` + DWC3 host role switch + 5V VBUS OTG boost).
- **Live ADSP IMU auto-rotate** (`OpenAccelHid` VHF 3D Accelerometer & manual `0°/90°/180°/270°` rotation work; ADSP `SNS_CLIENT_SVC` remains gated inside `sensors_pd`).
- **Cover display electrical power-off & fold switching**, **Bluetooth audio/HID traffic qualification**, **cameras**, **cellular**, **GNSS**, **NFC**, and **TPM / production Secure Boot**.

---

## Hardware Status Matrix

| Subsystem | Status | Implementation & Verified State |
|---|---|---|
| **UEFI / ACPI** | **WORKS ✅** | Boots full Windows 11 (default) and WinPE with custom DXE/ACPI (`OpenPowerLpi.aml`). |
| **CPU** | **WORKS ✅** | All 8 ARM64 Kryo cores; EPSS frequency governor ([`OpenCpuGov`](drivers/power/OpenCpuPerf/)) scaling `307 MHz – 3.19 GHz` + PSCI C2/C3 idle. |
| **RAM** | **WORKS ✅** | Full native Windows memory map and allocations. |
| **UFS Storage** | **WORKS ✅** | Internal 4 KiB-sector UFS storage; native Windows 11 boot partition. |
| **Inner Display** | **WORKS ✅** | `2440×2268` @ **120 Hz zero-copy** MDP scanout (`topazgpu_opt2_v8.sys`), WDDM 1.3 `0°/90°/180°/270°` GPU rotation, MIPI DCS `0x51` brightness, display sleep/wake. |
| **GPU / WDDM & Chrome** | **WORKS ✅** | Adreno 740 WDDM 1.3 KMD + D3D11.1 DirectComposition UMD ([`ogpu_d3d10.dll`](drivers/gpu/topazgpu-opt2/), 2×/4× MSAA, Chrome hardware ANGLE D3D11/WebGL2 with GPU sandbox ON) + [Turnip Vulkan 1.3 / Zink OpenGL 4.6 / DXVK 3.1.1](drivers/gpu/turnip-wddm/). |
| **HW Video Enc/Dec** | **WORKS ✅** | Qualcomm Iris VPU30 (`0x0AA00000`) via [`OpenVpu`](drivers/video/OpenVpu/): `OpenVpu.sys` + `OpenVpuMft.dll` WMF Async Hardware MFT (`720p` ~200 fps, `1080p` ~96 fps, H.264 & HEVC). |
| **Audio (Speakers)** | **WORKS ✅** | [`OpenAudio.sys`](drivers/audio/OpenAudio/) PortCls WaveRT + Topology driving 3× TFA9873 B0 amps in-phase over 6.144 MHz TDM (`1.50%` THD, adaptive boost, `D3/D0` standby). |
| **Wi-Fi 6E** | **WORKS ✅** | WCN7850 802.11ax WPA2/DHCP/DNS/HTTPS via [`OpenWcnSleepClk`](drivers/wlan/OpenWcnSleepClk/) (`PMK8550 GPIO3` 32.768 kHz `sleep_clk`) + stock `qcwlanhmt8380.sys`. |
| **Bluetooth 5.3** | **WORKS ✅** | [`OpenBtTransport.sys`](drivers/bluetooth/OpenBtTransport/) BTHX lower filter on WCN7850 BT 5.3 (patched NVM, IBS wake-ack, live BLE device discovery alongside Wi-Fi 6E). |
| **Touchscreen** | **WORKS ✅** | Native HID/VHF inner touch ([`OpenG98`](drivers/touch/G379/)) with persistent S0 `D3 -> D0` clock/pinmux/GENI-FIFO wake recovery. |
| **Physical Buttons** | **WORKS ✅** | Integrated cached hardware reader (`ONEPLUSOPENPOWERG293`); physical power-button screen-off & wake verified. |
| **Battery & Charging** | **WORKS ✅** | [`OpenBattery.sys`](drivers/power/OpenBattery/) (dual ZY0602 gauges, taskbar %) + [`OpenChargerKeeper`](drivers/charger/OpenChargerKeeper/) sustained 3.0 A USB-C PD charging with thermal/voltage safety. |
| **Power & Standby** | **WORKS ✅** | Modern Standby S0ix (`OpenPowerLpi.aml` DRIPS + `OpenCpuGov` v3.3 + Adreno HFI DCVS + `OpenVpu` `0 mW` standby power-off); 28+ min `506/507` survival with `0` BSODs. |
| **Microphone** | **IN PROGRESS 🛠️** | `WCD9385` TX slave live-enumerated on SoundWire; `CODEC_DMA_SOURCE` + WaveRT capture pin pending. |
| **Sensors / Rotation** | **PARTIAL 🟡** | Manual `0°/90°/180°/270°` @ 120 Hz + [`OpenAccelHid.sys`](drivers/sensors/OpenAccelHid/) VHF 3D Accelerometer live; ADSP `SNS_CLIENT_SVC` streaming gated inside `sensors_pd`. |
| **Cover Display / Fold** | **PARTIAL 🟡** | Cover framebuffer cleared black; electrical panel-off and fold switching unfinished. |
| **USB** | **PARTIAL 🟡** | Device/debug/recovery transport works; USB Host Mode (OTG / external HID / PD role-switch) unfinished. |
| **Cameras / Cellular / GNSS / NFC / TPM** | **NOT WORKING ❌** | Not yet implemented. |

---

## Silicon-Verified Benchmarks & Metrics

| Subsystem | Measurement | Result |
|---|---|---|
| **120 Hz Desktop Composition** | 120 moves/s window drag (zero-copy MDP + 680 MHz GPU floor) | **~113 fps** (`8.83–9.17 ms` frame interval, `4.04 ms` present→done) |
| **Chrome GPU (`chrome://gpu`)** | Stock Chrome 158, GPU sandbox ON, DirectComposition ON | **All green Hardware accelerated** (`ANGLE_D3D11`, `Open A740`, `WebGL2 GL_ERROR=0`, `Max MSAA 4`) |
| **Iris VPU30 — 720p H.264** | 30-frame HW encode + HW decode roundtrip (`vpu_test.exe`) | **195.7 fps** enc / **101.6 fps** dec (`PSNR-Y 63.02 dB`, `SSIM 0.9996`, `30/30 PASS`) |
| **Iris VPU30 — 720p HEVC** | 30-frame HW encode + HW decode roundtrip (`vpu_test.exe`) | **205.9 fps** enc / **110.7 fps** dec (`PSNR-Y 61.91 dB`, `SSIM 0.9997`, `30/30 PASS`) |
| **Iris VPU30 — 1080p H.264** | 30-frame HW encode + HW decode roundtrip (`vpu_test.exe`) | **95.9 fps** enc / **50.8 fps** dec (`PSNR-Y 63.46 dB`, `SSIM 0.9994`, `30/30 PASS`) |
| **Iris VPU30 — WMF Async MFT** | `MFTEnumEx` + `IMFTransform` stress (`vpu_mft_test.exe`) | **10/10 HEVC PASS** (`82.07 dB`) · **5/5 H.264 PASS** (`92.04 dB`), `0.9999` SSIM, `0` errors |
| **Triple-Speaker Audio** | 3× TFA9873 B0 over 6.144 MHz TDM (`OpenAudio.sys`) | **+17.27 dB** gain, **1.50% THD**, `0.48°` phase error, `CLIPS=0`, `4.45 V -> 8.17 V` adaptive boost |
| **Modern Standby (S0ix)** | `bcdedit /debug off` multi-cycle sleep (`Kernel-Power 506/507`) | **28+ min** continuous standby across multiple `506/507` transitions, **0 BSODs**, `OpenVpu` `0 mW` |

---

## See It in Action

Windows 11 running natively on the OnePlus Open:

https://github.com/user-attachments/assets/2b834bc3-bc92-4345-a5e6-32ab159f1ff7

---

## Architecture & Permanent Driver Stack

```mermaid
flowchart TB
    subgraph User["Windows 11 ARM64 User Mode"]
        DWM["DWM / Explorer / Apps"]
        Chrome["Chrome 158 (ANGLE D3D11 + DirectComposition)"]
        WMF["Windows Media Foundation / OpenVpuMft.dll"]
        WASAPI["Audiosrv / WASAPI"]
        WinBT["Windows Bluetooth / WinRT BLE"]
    end

    subgraph Kernel["Custom Kernel Drivers & Inbox Stacks"]
        UMD["ogpu_d3d10.dll (Mesa WDDM 1.3 / D3D11.1 + MSAA)"]
        GPU["topazgpu_opt2_v8.sys (Adreno 740 KMD + MDP CB4)"]
        VPU["OpenVpu.sys (Iris VPU30 HFI Gen 2 + CB12)"]
        AUD["OpenAudio.sys (PortCls WaveRT + Topology)"]
        BT["OpenBtTransport.sys (BTHX Filter + IBS)"]
        WIFI["OpenWcnSleepClk.sys + qcwlanhmt8380.sys"]
        INPUT["OpenG98 + ONEPLUSOPENPOWERG293 (VHF HID)"]
        PWR["OpenBattery + OpenChargerKeeper + OpenCpuGov + OpenPowerLpi"]
    end

    subgraph HW["Snapdragon 8 Gen 2 (SM8550) Silicon"]
        A740["Adreno 740 GPU + GMU + MDSS 120 Hz"]
        IRIS["Iris VPU30 (0x0AA00000) + TZ PAS 9"]
        ADSP["ADSP AudioReach SPF + 3× TFA9873 TDM"]
        WCN["WCN7850 Wi-Fi 6E & BT 5.3"]
        TOUCH["Goodix Touch + PMIC Power Key + Dual ZY0602"]
    end

    DWM --> UMD
    Chrome --> UMD
    UMD --> GPU --> A740
    WMF --> VPU --> IRIS
    WASAPI --> AUD --> ADSP
    WinBT --> BT --> WCN
    WIFI --> WCN
    INPUT --> TOUCH
    PWR --> TOUCH
```

### Permanent Drivers in This Repository

| Component | Path | Role |
|---|---|---|
| **Adreno 740 Display & Render** | [`drivers/gpu/topazgpu-opt2/`](drivers/gpu/topazgpu-opt2/) | WDDM 1.3 KMD (`topazgpu_opt2_v8.sys`: 120 Hz zero-copy MDP scanout via `apps_smmu` CB4, `0°/90°/180°/270°` rotation, GMU HFI DCVS, crash guard `C:\topaz\gpu.disable`) + WDDM 1.3 / D3D11.1 DirectComposition UMD (`ogpu_d3d10.dll`). |
| **Vulkan / OpenGL / DXVK** | [`drivers/gpu/turnip-wddm/`](drivers/gpu/turnip-wddm/) | Mesa Turnip Vulkan 1.3 ICD, Mesa Zink OpenGL 4.6, and DXVK 3.1.1 DirectX 8–11 drop-ins. |
| **Iris VPU30 Hardware Video** | [`drivers/video/OpenVpu/`](drivers/video/OpenVpu/) | SM8550 Iris VPU30 kernel driver (`OpenVpu.sys`), WMF Async Hardware MFT (`OpenVpuMft.dll`), and CLI/MFT verifiers (`vpu_test.exe`, `vpu_mft_test.exe`). |
| **Triple-Speaker Audio** | [`drivers/audio/OpenAudio/`](drivers/audio/OpenAudio/) | PortCls WaveRT + Topology driver (`OpenAudio.sys`) streaming 48 kHz 4-ch TDM to ADSP AudioReach SPF and 3× NXP TFA9873 B0 amplifiers. |
| **Bluetooth 5.3** | [`drivers/bluetooth/OpenBtTransport/`](drivers/bluetooth/OpenBtTransport/) | BTHX lower filter (`OpenBtTransport.sys`) over SE14 UART with WCN7850 firmware/NVM download, H4 ACL framing, and Qualcomm IBS sleep/wake. |
| **Wi-Fi 6E Sleep Clock** | [`drivers/wlan/OpenWcnSleepClk/`](drivers/wlan/OpenWcnSleepClk/) | `SYSTEM_START` driver configuring `PMK8550 GPIO3` 32.768 kHz `sleep_clk` before stock `qcwlanhmt8380.sys` initializes. |
| **Touch & Power Button** | [`drivers/touch/G379/`](drivers/touch/G379/) | Goodix inner touchscreen + cached power-button VHF HID drivers with S0 `D3 -> D0` wake recovery. |
| **Battery, Charging & Power** | [`drivers/power/`](drivers/power/) · [`drivers/charger/OpenChargerKeeper/`](drivers/charger/OpenChargerKeeper/) | `OpenBattery.sys`, `OpenCpuGov` EPSS governor, `OpenPowerLpi.aml` ACPI `_LPI` DRIPS table, and `OpenChargerKeeper` PMIC/GLINK/ADSP coordinator. |
| **3D Accelerometer Sensor** | [`drivers/sensors/OpenAccelHid/`](drivers/sensors/OpenAccelHid/) | Windows 11 VHF HID 3D Accelerometer & Simple Device Orientation sensor driver. |

---

<details>
<summary><strong>Detailed Development Checklists (synchronized with docs/STATUS.md)</strong></summary>

See [docs/STATUS.md](docs/STATUS.md) for the full checkpoint notes and boundaries.

- **UEFI / ACPI — 4/6:** OEM boot-chain, custom DXE/ACPI, Windows boot-manager handoff, WinPE & full Windows boots done; portable public build & cold-start hardening remaining.
- **CPU — 2/4:** ARM64 execution & 8 logical processors done; full DVFS & thermal qualification remaining.
- **RAM — 2/4:** Usable memory map & native allocations done; full-capacity stress & suspend retention qualification remaining.
- **UFS / Installation — 3/5:** 4 KiB sectors, Windows partitioning, internal storage boot done; reproducible installer & power-loss qualification remaining.
- **Inner Display — 5/5:** Framebuffer, scaling, 120 Hz zero-copy accelerated presentation + WDDM 1.3 rotation, MIPI DCS `0x51` brightness, and sleep/wake lifecycle all complete.
- **Cover Display / Folding — 1/4:** Black cover framebuffer done; electrical panel-off, fold switching, and cover touch remaining.
- **Touch — 4/5:** Controller transport, HID/VHF input, sustained physical use, and S0 `D3 -> D0` suspend/resume recovery done; fold/stylus/palm coverage remaining.
- **Physical Buttons — 3/3:** Cached hardware reader, power-button display-off, and physical second-press wake all complete.
- **GPU / WDDM & Video — 10/10:** Full Adreno 740 WDDM 1.3 KMD/UMD, Chrome DirectComposition + WebGL2, Turnip/Zink/DXVK, and Iris VPU30 HW encode/decode + WMF Async Hardware MFT all complete.
- **Wi-Fi — 6/6:** PCIe, firmware, stock driver, `sleep_clk`, 802.11ax association, and sustained HTTPS traffic all complete.
- **USB — 3/6:** Device/debug enumeration, KDNET/control transport, and read-only storage recovery done; USB Host/OTG, role-switching, and PD integration remaining.
- **Debugging / Recovery — 4/6:** Kernel debugging, authenticated remote control, guarded recovery, and Sahara reset done; universal post-crash reconnect remaining.
- **Battery Reporting — 4/4:** Dual ZY0602 telemetry, `OpenBattery.sys`, validated pack semantics, and sustained default-on-boot lifecycle all complete.
- **Charging — 3/4:** WinPE & sustained Windows charging + safety cutoffs done; full USB-C source/PD negotiation remaining.
- **Power Management — 4/5:** Awake profile, Modern Standby S0ix (`OpenPowerLpi.aml`), display/power-button lifecycle, and idle clock/rail policies (`OpenCpuGov` v3.3 + Adreno DCVS) done; full thermal policy qualification remaining.
- **Audio — 2/3:** Native WaveRT/Topology driver & full-volume 3× TFA9873 speaker playback done; internal microphone capture remaining.
- **Bluetooth — 2/3:** WCN7850 BT 5.3 radio integration & live BLE discovery done; audio/HID peripheral traffic qualification remaining.
- **Motion / Light / Proximity Sensors — 1/3:** Windows rotation stack & `OpenAccelHid` done; live ADSP IMU telemetry & ALS/proximity remaining.
- **Cameras (0/3) · Cellular (0/3) · GNSS (0/2) · NFC (0/2) · TPM / Secure Boot (0/3):** Not started.

</details>

---

## Documentation Index

| Document | Contents |
|---|---|
| [docs/STATUS.md](docs/STATUS.md) | Authoritative subsystem checklists and limits |
| [docs/ROADMAP_DAILY_DRIVER.md](docs/ROADMAP_DAILY_DRIVER.md) | Hardware-pinned daily-driver engineering roadmap |
| [docs/DISPLAY.md](docs/DISPLAY.md) | 120 Hz zero-copy MDP scanout, WDDM 1.3 rotation, pacing & GPU DCVS |
| [docs/AUDIO.md](docs/AUDIO.md) | Triple-speaker TFA9873 TDM signal path, DSP & acoustic measurements |
| [docs/POWER.md](docs/POWER.md) | Power measurements, brightness savings, EPSS governor & idle states |
| [docs/TOUCH.md](docs/TOUCH.md) | Goodix inner touchscreen transport & wake recovery |
| [drivers/video/OpenVpu/README.md](drivers/video/OpenVpu/README.md) | Qualcomm Iris VPU30 kernel driver & WMF Async Hardware MFT |
| [docs/BUILDING.md](docs/BUILDING.md) · [docs/SOURCE_MAP.md](docs/SOURCE_MAP.md) | Build boundaries & repository layout |
| [docs/AGENT_HANDOFF.md](docs/AGENT_HANDOFF.md) · [docs/CREDITS.md](docs/CREDITS.md) | Engineering handoff notes & upstream credits |

---

## Contributing & Licensing

Useful contributions include SM8550/Adreno 740/Iris VPU30 driver work, WCD9385 microphone capture, USB host/OTG role switching, ADSP `sensors_pd` diagnostics, and reproducible builds. Report what actually executed on hardware vs. what was inferred, and never include private logs, device identities, network profiles, keys, or proprietary firmware/binaries in issues or pull requests.

Read [LICENSING.md](LICENSING.md) before copying or redistributing code. This is a source-available Windows-on-ARM research project; file-specific upstream notices remain applicable.
