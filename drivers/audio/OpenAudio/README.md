# OpenAudio (`OpenAudio.sys`)

Windows 11 ARM64 PortCls WaveRT + Topology speaker audio driver for the OnePlus Open (Qualcomm SM8550).

## Overview

- Registers `WaveSpeaker` (`IMiniportWaveRT` + `IMiniportWaveRTStreamNotification` + `KSNODETYPE_DAC`) and `TopologySpeaker` (`IMiniportTopology` + `KSNODETYPE_SPEAKER` + `KSNODETYPE_VOLUME` + `KSNODETYPE_MUTE`).
- Enumerates native Windows 11 **`Speakers (OnePlus Open AudioReach Speakers)`** (`ROOT\MEDIA\0000` -> `SWD\MMDEVAPI\...`) with working `IAudioEndpointVolume` master volume and mute wired directly to AudioReach `PARAM_ID_GAIN (0x08001006)` (`0x0000..0x2000` Q13 linear gain, integer dB lookup table).
- Brings up the SM8550 AudioReach speaker path autonomously on load (`apps_smmu` Stage-1 `CB 11/12` + Gunyah Stage-2 `HYP_ASSIGN` + GPIO 121..124 + PRM clocks + AudioReach graph + all 3 NXP TFA9873 amps `0x34/0x35/0x36` locked `PLLS=1, MANOPER=1, MANSTATE=9`).
- Streams 10 ms periods (`3840` bytes 48 kHz 32-bit stereo, expanded from 16-bit PCM) via `OpenChargerKeeper` `IOCTL_CK_AUDIO_SUBMIT (0x0022E040)`, paced by ADSP `DATA_BUFFER_DONE_V2 (0x05001004)` completions with `<= 3` buffers in flight.
