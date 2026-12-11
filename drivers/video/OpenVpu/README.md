# OpenVpu — Qualcomm SM8550 Iris VPU30 Hardware Video Driver & WMF MFT

Native Windows 11 ARM64 kernel driver (`OpenVpu.sys`), CLI verifier (`vpu_test.exe`), and Windows Media Foundation Asynchronous Hardware MFT (`OpenVpuMft.dll`) for the Qualcomm **Snapdragon 8 Gen 2 (SM8550) Iris VPU30** (`0x0AA00000`).

## Architecture

- **`kmd/` (`OpenVpu.sys`)**:
  - **`vpu_hw.c` & `vpu_smc.S`**: `gcc_video_*` / `video_cc_*` clocks, `VIDEO_CC_PLL0` (720 MHz), `MVS0C_GDSC` / `MVS0_GDSC` (with `HW_CONTROL` handoff), TZ SCM `PAS_ID = 9` (`PAS_INIT_IMAGE`, `PAS_MEM_SETUP`, `PAS_AUTH_AND_RESET`, `PAS_SHUTDOWN`) and `MP_VIDEO_VAR` carveout protection, plus upstream-matched `iris_vpu_power_off` (`RCG park -> MVS0 exit HW_CONTROL -> MVS0 OFF -> Controller LPI + QNS4 reset -> MVS0C OFF -> PLL0 STANDBY`).
  - **`vpu_smmu.c`**: `apps_smmu` (`0x15000000`) Stage-1 39-bit 4 KB context bank allocator (`CB12`) binding `video-nonpixel` (`SID 0x1940`) and `video-pixel` (`SID 0x1947`), preserving QHEE/EL2 `GR1_CBAR` invariants for clean hot-reloads.
  - **`vpu_hfi.c` & `vpu_buf.c`**: Qualcomm HFI Gen 2 command/message/debug rings, `HFI_PROP_INTRA_FRAME_POWER_COLLAPSE = 1`, H.264 / HEVC / VP9 / AV1 decode and H.264 / HEVC encode pipelines, `FIRST_IPSC` + drain synchronization, and standby-friendly event-driven response polling.
  - **`vpu_driver.c`**: `\Device\OpenVpu` (`\\.\OpenVpu`) with AppContainer-accessible DACL, `IRP_MJ_SHUTDOWN` (`IoRegisterShutdownNotification`) clean power-off before system reset, and `GUID_CONSOLE_DISPLAY_STATE` Modern Standby auto-power-off (`0 mW` during S0ix sleep with ~60 ms auto-reboot on next open).
- **`mft/` (`OpenVpuMft.dll`, `vpu_mft_test.exe`)**:
  - COM-registered WMF Asynchronous Hardware Encoder (`CLSID_OpenVpuEncoderMft`) and Decoder (`CLSID_OpenVpuDecoderMft`) supporting H.264 and HEVC (`NV12`), discoverable via `MFTEnumEx(MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE)` using overlapped I/O to `\\.\OpenVpu`.
- **`tools/` (`vpu_test.c`)**:
  - Standalone CLI tool for firmware boot, status/SMMU inspection, hardware H.264/HEVC encode, and decode roundtrip PSNR/SSIM verification.

## Firmware Input (Not Redistributed)

Requires the device's OEM-signed `vpu30_4v.mbn` firmware placed at `C:\OpenVpu\fw\vpu30_4v.mbn` (extracted independently from the OnePlus Open firmware / `vendor` image; proprietary firmware is excluded from this repository).

## Silicon-Verified Results (OnePlus Open, SM8550)

- **Boot**: `59.3 ms` (`CB12`, `PLL0 = 720 MHz`, `vfw-3.1:rel0082`, zero SMMU faults).
- **720p H.264 (`1280×720`, 30 frames)**: `30/30` encode @ `195.7 fps`, `30/30 PASS` decode @ `101.6 fps` (`Avg PSNR-Y = 63.02 dB`, `Avg SSIM-Y = 0.9996`).
- **720p HEVC (`1280×720`, 30 frames)**: `30/30` encode @ `205.9 fps`, `30/30 PASS` decode @ `110.7 fps` (`Avg PSNR-Y = 61.91 dB`, `Avg SSIM-Y = 0.9997`).
- **1080p H.264 (`1920×1080`, 30 frames)**: `30/30` encode @ `95.9 fps`, `30/30 PASS` decode @ `50.8 fps` (`Avg PSNR-Y = 63.46 dB`, `Avg SSIM-Y = 0.9994`).
- **WMF Async Hardware MFT (`vpu_mft_test.exe`)**: `10/10` HEVC (`82.07 dB / 0.9999 SSIM`) and `5/5` H.264 (`92.04 dB / 0.9999 SSIM`) back-to-back stress PASS, `0` error/timeout log lines.
- **Hot-unload / reload (`sc stop` -> `sc start`)**: Clean 10 ms teardown and `73.6 ms` reboot reusing `CB12`.
