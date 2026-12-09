# Defined checkpoints

These counts describe the checklists below, not elapsed effort or a compatibility percentage. A checkpoint is complete only where native evidence exists. Hardware listed as unfinished may have research or prototype code. Historical success does not prove current device liveness.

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

## Inner display — 5/5 complete

- [x] Windows framebuffer desktop.
- [x] Usable desktop scaling.
- [x] Accelerated presentation (Adreno 740 DWM composition, zero-copy MDP scanout at 120 Hz via `topazgpu_opt2_v3.sys` + `ogpu_d3d10.dll`).
- [x] Brightness management (MIPI DCS `0x51` via Windows brightness slider / WMI `WmiMonitorBrightness`).
- [x] Display sleep/wake lifecycle (screen-off backlight 0 + Modern Standby wake verified at 8 ms).

## Cover display / folding — 1/4 complete

- [x] Cover framebuffer cleared and verified black.
- [ ] Electrical panel-off.
- [ ] Fold-driven panel switching.
- [ ] Cover touch/display integration.

## Touch — 4/5 complete

- [x] Controller transport and report decoding.
- [x] Native HID/VHF input.
- [x] Sustained touch demonstrated by physical use.
- [ ] Complete fold/panel/stylus/palm coverage.
- [x] General suspend/resume qualification (persistent S0 `D3 -> D0` wake recovery & shared clock-vote ownership in `OpenG98`).

## Physical buttons — 3/3 complete

- [x] Integrated cached hardware reader (`HID\ONEPLUSOPENPOWERG293`).
- [x] Physical power-button display-off test.
- [x] Physical second-press wake test (`CsExitReason=0x1 Power Button` verified in `powercfg /sleepstudy`).

## GPU / WDDM — 9/9 complete

- [x] Kernel resource/ownership foundations.
- [x] GMU firmware and HFI acknowledgements.
- [x] CPU-verified GPU buffer/table preparation.
- [x] Hardware translation to the expected SQE firmware page, with controls restored.
- [x] First CP command/fence completion.
- [x] Repeatable submission, interrupts and completion.
- [x] A740 WDDM memory/scheduling/DDI integration (`topazgpu_v12.sys`).
- [x] Hardware-backed userspace graphics integration (Mesa Turnip Vulkan 1.3 + Mesa Zink OpenGL 4.6 + DXVK 3.1.1 D3D11).
- [x] Accelerated DWM desktop presentation (`topazgpu_opt2.sys` + `ogpu_d3d10.dll`, 2026-11-25).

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
- [x] Installed Windows battery-class frontend (`OpenBattery` + `OpenChargerKeeper` v28).
- [x] Validated pack/percentage/rate semantics (dual ZY0602 gauges, SOC/voltage/current/temps).
- [x] Sustained normal-Windows lifecycle (default on boot, `gauge_fail=0`).

## Charging — 3/4 complete

- [x] Bounded WinPE tests measured charging current.
- [x] Sustained normal-Windows charging (`OpenChargerKeeper` v28 `CHARGING`, `safety_trips=0`).
- [ ] Reliable USB-C/source negotiation.
- [x] Complete safety/thermal/full-charge policy.

## Power management — 4/5 complete

- [x] Working awake profile for development.
- [x] System suspend/resume (Modern Standby S0ix `Standby (S0 Low Power Idle) Network Connected` + `OpenPowerLpi.aml`).
- [x] Display/power-button lifecycle.
- [x] Idle clock and rail policies (`OpenCpuGov` v3.2 EPSS scaling + Adreno 740 HFI DCVS).
- [ ] Thermal/performance policies.

## Audio — 2/3 complete

- [x] Windows audio-device integration (`OpenAudio.sys` v1.0.0.38 PortCls WaveRT + Topology, default on boot).
- [x] Speaker playback (all 3 TFA9873 B0 amps in-phase over 4-slot 6.144 MHz TDM, adaptive boost, `1.50%` THD).
- [ ] Microphone capture.

## Bluetooth — 1/3 complete

- [x] Windows radio integration (`OpenBtTransport.sys` v1.0.0.5 BTHX lower filter, WCN7850 BT 5.3 + all 5 Windows BT enumerators `OK` default on boot).
- [ ] Pairing.
- [ ] Actual peripheral traffic.

## Motion / light / proximity sensors — 2/3 complete

- [x] Windows sensor integration (`OpenAccelHid` VHF 3D Accelerometer Sensor, default on boot).
- [x] Validated readings (`AutoRotation` screen orientation enabled and working).
- [ ] Orientation/automatic-policy integration (ambient light and proximity sensors pending).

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

## Important limits

- The desktop is composed by DWM on the Adreno 740 and scanned out **zero-copy**: the display engine (MDP VIG0+VIG1, CTL0) fetches DWM's buffers directly through apps-SMMU context bank 4, which the driver now translates with its own page tables (see docs/DISPLAY.md). The CPU copy into the GOP framebuffer (now fence-ordered and 4-way parallel, ~15 ms/frame) remains as the automatic fallback. 120 Hz is available (opt-in, see docs/DISPLAY.md); D3D12, GPU interrupts and GPU recovery remain unfinished.
- Black cover pixels do not establish electrical panel-off.
- Firmware readiness, scan notifications and a visible Wi-Fi adapter do not establish connectivity. Earlier experiments observed AP beacons, but reliable networking remains unfinished.
- Raw battery sensing and a bounded charging experiment do not establish safe everyday Windows charging. The latest GPU dependency parent is clock-only; older continuously sampling sensor results are historical.
- Buttons have a healthy reader; physical display-off/wake validation was deferred.
- CPU frequency control, full RAM capacity/performance, general USB host operation and production suspend/resume are not claimed.
