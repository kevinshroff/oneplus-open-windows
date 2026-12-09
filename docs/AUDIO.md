# Audio (speakers) - OnePlus Open, SM8550

**Status (2026-12-10): full-volume triple-speaker Windows 11 audio is live-verified and default on boot (`OpenAudio.sys` v1.0.0.38).** Windows 11 enumerates **`Speakers (OnePlus Open AudioReach Speakers)`** (`ROOT\MEDIA\0000`) via a native PortCls WaveRT + Topology driver driving all three NXP TFA9873 B0 amplifiers over AudioReach SPF Secondary TDM at full Android-equivalent loudness with zero crackle, zero clipping, and clean Modern Standby D3/D0 sleep/wake.

## Signal path

```
Windows Audiosrv / WASAPI (48 kHz 16/32-bit stereo)
  -> OpenAudio.sys v1.0.0.38 (PortCls WaveRT + Topology, 2 ms 4-ch deinterleaved ADSP buffers)
  -> OpenChargerKeeper v28 shared PCM ring (hyp-assigned to ADSP, apps-SMMU CB11/CB12 IOVA 0x1_10000000)
  -> GLINK adsp_apps -> AudioReach APM graph:
       WR_SHARED_MEM_EP (0x07001000) -> GAIN (0x07001002) -> TDM_SINK (0x0700100E)
  -> LPASS Secondary TDM (GPIO 121 BCLK 6.144 MHz, 123 FSYNC 48 kHz SHORT sync, 124 DATA0)
  -> 3 x NXP TFA9873 B0 (QUPv3 SE6 I2C 0x34 / 0x35 / 0x36, resets GPIO 50 / 173 / 56):
       0x34 (Top-Left,  mmi-speaker-left-l, Slot 0): +Left
       0x35 (Bottom,    mmi-speaker-right,  Slot 1): +Right
       0x36 (Top-Right, mmi-speaker-left-r, Slot 2): -Left (phase-inverted to match physical PCB polarity)
```

## Production configuration (`drivers/audio/OpenAudio/open_audio.cpp`)

| Item | Value |
|---|---|
| Stock backend | Secondary **TDM** RX0 (`TDM-LPAIF-RX-SECONDARY`, 4 slots × 32-bit) |
| Sink module | `MODULE_ID_TDM_SINK 0x0700100E` |
| Interface config | `PARAM_ID_TDM_INTF_CFG 0x0800101A`: `lpaif_type=0`, `intf_idx=1`, `sync_src=1` (internal), `ctrl_data_out_enable=1`, `ctrl_slot_mask=0xF`, `nslots=4`, `slot_width=32`, `sync_mode=0` (SHORT 1-BCLK sync), `invert_sync=0`, `delay=1` |
| HW endpoint media format | 48 kHz, 32-bit, 4 channels (`0x08001017`), frame-size factor 1 (`0x08001018`) |
| Bit clock | PRM `CLOCK_ID 0x202` (Secondary TDM/PCM IBIT) at **6.144 MHz** (128 BCLK/FS) |
| PCM endpoint media format | 48 kHz, 32-bit (Q31), 4 channels `{FL, FR, LS, RS}`, 2 ms buffers (1536 B = 2 × 1 ms deinterleaved blocks), target 4 in flight (8 ms FIFO) |
| TFA9873 B0 init (`0x34/0x35/0x36`) | PWDN latch (`MANSTATE=0`) -> Key 1 + Key 2 unlock, `FSSYNCEN=0`, `0x20=0x40C7` (`TDMNBCK=4`, `TDMCLINV=1` falling-edge BCLK center-eye sampling, `TDMSLOTS=3`, `TDMFSPOL=0`), `0x21=0xC1F0`, `0x22=0x047C` (`TDMSSIZE=31`), `0x23=0x0001` (`TDMSPKE`-only), `0x26=0x0030/31/32`, `0x52` `BYHWCLIP=0`, `0x5F=0x00C0` (`TDMSPKG=3`), `0x61=0x1183` (`disable_idle_power_mode=1`), `0x62=0x6040` (`LNMODE=1`), `0x64=0x4040` (`LPM1MODE=1`), `0x70=0xA3E9` (`DCMCC=9, DCIE=1` adaptive boost), `0x76=0x5EF4` (`DCVOS=47`, ~9.7 V boost ceiling) |
| WaveRT DSP & volume | Dual submit/ADSP-phase-locked `PlayBytes` cursor, 1 ms `EX_TIMER_HIGH_RESOLUTION` DPC notification timer (up to 8 events), `-64..0 dB` slider range (`-16 dB` startup default), 5 ms per-sample linear volume/mute ramp, unity `>> 13` digital scaling, 2 ms fade-in/fade-out + drain, 82 Hz sub-bass blocker, C1-smooth fixed-point soft limiter (knee `-2.87 dBFS`, ceiling `-1.32 dBFS`), `IPowerNotify` D3/D0 `MANSTATE=9` lock across all 3 amps |

## Root causes resolved during bring-up

1. **Wrong backend / LPAIF / SMMU permissions (silent speakers):** Switching to `TDM_SINK (0x0700100E)`, `lpaif_type=0 / intf_idx=1`, and Stage-1 AP=01 (`0x743`) resolved ADSP DMA stalls and frame-sync lock.
2. **Rising-edge BCLK metastability & crackle (v1.0.0.36):** Setting `TDMCLINV=1` (falling-edge BCLK center-eye sampling) on Qualcomm LPAIF `TDM_SINK` together with `disable_idle_power_mode=1`, `LPM1MODE=1`, `TDMSPKE`-only (`0x23=0x0001`), and a sysvad-aligned 2 ms WaveRT dual-cursor engine eliminated MSB sign-bit pops and broadband crackle.
3. **180° PCB phase cancellation & low max volume (v1.0.0.38):** Acoustic polarity sweeps proved `0x36` (Top-Right) is wired 180° out of phase relative to `0x34` and `0x35`. Moving to stock `xueying` 4-slot 6.144 MHz TDM with all three speakers active (`0x36` inverted `-L`), `TDMSSIZE=31`, `LNMODE=1`, `TDMSPKG=3`, adaptive boost `DCIE=1`/`DCVOS=47`, and unity `>> 13` scaling increased chime loudness by **+17.27 dB** (~3.3× perceived loudness) while holding **1.50% THD** across all 3 speakers, **0.48°** mean phase error, **`CLIPS=0` (`0x13=0x850F`)**, **`TDMERR=0` (`0x10=0x0056`)**, and automatic `VDDP` boost from **4.45 V** idle to **8.06–8.17 V** on `-2..0 dBFS` peaks.

## Next

* Internal microphone capture (`WCD9385` over SoundWire + `CODEC_DMA_SOURCE 0x07001024` -> WaveRT capture pin).
