/*
 * OpenAudio.sys (v1.0.0.39) — Windows 11 ARM64 PortCls WaveRT + Topology Speaker Audio Driver
 * for OnePlus Open (Qualcomm SM8550 AudioReach SPF + 3x NXP TFA9873 B0 Amplifiers).
 *
 * Bridges Windows Audiosrv / WASAPI ("Speakers (OnePlus Open)", 48 kHz 16/32-bit stereo)
 * to OpenChargerKeeper (\Device\OpenChargerKeeper) over AudioReach GLINK + SMMU S1/S2.
 *
 * Architecture:
 *  - True dual-cursor WaveRT engine (SubBytes vs QPC-interpolated, ADSP-phase-locked PlayBytes)
 *  - Stock OnePlus Open (xueying) 4-slot 6.144 MHz TDM (48 kHz, 4x 32-bit slots, SHORT sync,
 *    TDMNBCK=4, TDMSLOTS=3, TDMSSIZE=31, TDMCLINV=1 falling-edge BCLK center-eye sampling)
 *  - All 3 physical TFA9873 B0 speakers active and 100% acoustically IN-PHASE:
 *      0x34 (Top-Left,  Slot 0): +Left
 *      0x35 (Bottom,    Slot 1): +Right
 *      0x36 (Top-Right, Slot 2): -Left (phase-inverted to match physical PCB speaker polarity)
 *  - Stock xueying TFA9873 B0 calibration: LNMODE=1 (forced high-gain speaker mode),
 *    DCMCC=9, DCVOS=47 (~9.7V adaptive boost rail, DCIE=1), TDMSPKG=3 (+2.4 dB trim),
 *    BYHWCLIP=0, disable_idle_power_mode=1 (0x61=0x1183), LPM1MODE=1 (0x64=0x4040),
 *    TDMSPKE-only (0x23=0x0001), and D3->D0 MANSTATE=9 lock across all 3 amplifiers.
 *  - 2 ms ADSP buffers (1536 B = 2x 1 ms deinterleaved 4-ch 32-bit blocks), target 4 in flight,
 *    dedicated 1 ms EX_TIMER_HIGH_RESOLUTION DPC notification timer (up to 8 events),
 *    0 dBFS unity digital headroom (>> 13), -64..0 dB natural volume taper with 5 ms ramp,
 *    2 ms fade-in/fade-out + silence tail + drain, 80 Hz sub-bass blocker, and C1 soft limiter.
 */

#define INITGUID
#include <ntddk.h>
#include <portcls.h>
#include <ks.h>
#include <ksmedia.h>

/* ---- OpenChargerKeeper IOCTL definitions ---- */
#define IOCTL_CK_GPR_SEND      0x0022A028u
#define IOCTL_CK_GPR_RECV      0x0022602Cu
#define IOCTL_CK_TFA_I2C       0x0022E030u
#define IOCTL_CK_SHM_WRITE     0x0022A034u
#define IOCTL_CK_SMMU_ADSP     0x0022E038u
#define IOCTL_CK_HYP_ASSIGN    0x0022E03Cu
#define IOCTL_CK_AUDIO_SUBMIT  0x0022E040u

#define AUD_PERIOD_MS          2u
#define AUD_PERIOD_FRAMES      (48u * AUD_PERIOD_MS)   /* 96 frames = 2 ms @ 48 kHz */
#define AUD_TDM_CHANNELS       4u                      /* 4-slot 6.144 MHz TDM (matches xueying) */
#define AUD_PERIOD_BYTES       (AUD_PERIOD_FRAMES * AUD_TDM_CHANNELS * 4u) /* 1536 B = 2x 1 ms deinterleaved 4-ch 32-bit blocks */
#define AUD_RING_SLOTS         16u
#define AUD_SLOT_STRIDE        2048u                   /* 16 * 2048 = 32 KB in lower half of FrpcBuf */
#define AUD_MAX_NOTIF_EVENTS   8u
#define AUD_FADE_FRAMES        96u                     /* 2.0 ms fade-in / fade-out */
#define AUD_RAMP_STEP_Q13      34                      /* 8192 / 240 ~= 5.0 ms full-scale linear volume ramp */
#define AUD_VOL_MIN_DB         (-64)                   /* Natural -64..0 dB speaker slider taper (matches Android -60..0 dB) */

#define AUD_SG1                0x4001u
#define AUD_SG2                0x4002u
#define AUD_CT1                0x4101u
#define AUD_CT2                0x4102u
#define AUD_M_EP               0x4201u
#define AUD_M_GN               0x4202u
#define AUD_M_I2S              0x4203u

#pragma pack(push, 1)
typedef struct {
    ULONG Flags;
    ULONG SlotOffset;
    ULONG ByteLen;
    ULONG MapHandle;
    ULONG EpPort;
    UCHAR Pcm[AUD_PERIOD_BYTES];
} CK_AUDIO_SUBMIT_REQ;

typedef struct {
    ULONG BufSubCount;
    ULONG BufDoneCount;
    ULONG InFlight;
    ULONG Status;
} CK_AUDIO_SUBMIT_RSP;
#pragma pack(pop)

/* ---- Global hardware / streaming state (worker owns CK handle; StreamLock guards WaveRT state) ---- */
typedef struct {
    volatile LONG  Running;
    volatile LONG  StopThread;
    volatile LONG  TargetGainQ13; /* 0x0000 .. 0x2000 (Q13 linear target gain) */
    LONG           CurGainQ13;    /* Worker-owned smoothed per-sample gain */
    volatile LONG  VolDb16;       /* 1/65536 dB (-96*65536 .. 0) */
    volatile LONG  Muted;
    volatile LONG  PowerD3;       /* 0=D0 active, 1=D3 sleep (TFA9873 PWDN=1) */
    volatile LONG  PowerDirty;
    volatile LONG  RunSeq;        /* Incremented on every KSSTATE_RUN transition */
    volatile LONG  DrainRequested;
    volatile LONG  StopResetPos;

    KSPIN_LOCK     StreamLock;
    PUCHAR         RingVA;
    ULONG          RingSize;
    ULONG          BitsPerSample;
    ULONG          NotifCount;
    PKEVENT        NotifEvents[AUD_MAX_NOTIF_EVENTS];
    ULONG          NotifEventCount;

    ULONGLONG      QpcFreq;
    ULONGLONG      BaseQpc;
    ULONGLONG      BasePlayBytes;
    ULONGLONG      PlayBytes;     /* Monotonic smooth QPC-interpolated + ADSP-locked playback cursor */
    ULONGLONG      SubBytes;      /* Monotonic exact bytes read from RingVA & submitted to ADSP */
    ULONG          FadeInRem;     /* Remaining frames of 2 ms startup fade-in */

    PEX_TIMER      NotifTimer;
    HANDLE         ThreadHandle;
    PETHREAD       ThreadObject;
    KEVENT         WakeEvent;
    KEVENT         PowerDoneEvent;
    BOOLEAN        HwReady;
    ULONG          MapHandle;
    ULONG          TokenSeq;

    /* Worker-owned DSP state (DC/sub-bass blocker + fade-out continuity) */
    LONGLONG       HpPrevX[2];
    LONGLONG       HpPrevY[2];
    LONG           LastOut[2];
} OPEN_AUDIO_ENGINE;

static OPEN_AUDIO_ENGINE g_Eng;

/* ---- dB (1/65536 dB, -96..0) to Q13 linear gain (0..0x2000) without floating point ---- */
static const USHORT g_Db3ToQ13[33] = {
    8192, 5800, 4106, 2907, 2058, 1457, 1031,  730,
     517,  366,  259,  183,  130,   92,   65,   46,
      33,   23,   16,   12,    8,    6,    4,    3,
       2,    1,    1,    1,    0,    0,    0,    0, 0
};

static ULONG CalcGainQ13(LONG volDb16, LONG muted) {
    if (muted || volDb16 <= (AUD_VOL_MIN_DB * 65536)) return 0;
    if (volDb16 >= 0) return 0x2000u;
    ULONG atten = (ULONG)(-volDb16);           /* 0 .. 64*65536 */
    ULONG idx = atten / (3u * 65536u);         /* 0 .. 21 */
    if (idx >= 32u) return 0;
    ULONG rem = atten - idx * (3u * 65536u);   /* 0 .. 3*65536 */
    ULONG hi = g_Db3ToQ13[idx];
    ULONG lo = g_Db3ToQ13[idx + 1u];
    ULONG interp = hi - (ULONG)(((ULONGLONG)(hi - lo) * rem) / (3u * 65536u));
    return (interp > 0x2000u) ? 0x2000u : interp;
}

static ULONG ComputeTargetInFlight(ULONG ringSize, ULONG bps) {
    ULONG frameBytes = (bps == 16u) ? 4u : 8u;
    ULONG bytesPerMs = 48u * frameBytes;
    if (ringSize == 0 || bytesPerMs == 0) return 4u; /* Default 4 * 2 ms = 8 ms FIFO */
    ULONG ringMs = ringSize / bytesPerMs;
    ULONG maxFifoMs = ringMs / 2u;                   /* Never exceed half the WaveRT ring */
    ULONG target = maxFifoMs / AUD_PERIOD_MS;
    if (target < 2u) target = 2u;
    if (target > 4u) target = 4u;                    /* Cap at 8 ms (< 10 ms AudioDG period) */
    return target;
}

static void UpdatePlayCursorLocked(ULONGLONG nowQpc) {
    if (!g_Eng.Running || g_Eng.QpcFreq == 0 || g_Eng.RingSize == 0) return;
    ULONG frameBytes = (g_Eng.BitsPerSample == 16u) ? 4u : 8u;
    ULONGLONG bytesPerSec = 48000ULL * (ULONGLONG)frameBytes;
    if (nowQpc < g_Eng.BaseQpc) return;
    ULONGLONG dt = nowQpc - g_Eng.BaseQpc;
    ULONGLONG wholeSec = dt / g_Eng.QpcFreq;
    ULONGLONG remTicks = dt % g_Eng.QpcFreq;
    ULONGLONG adv = wholeSec * bytesPerSec + (remTicks * bytesPerSec) / g_Eng.QpcFreq;
    adv = (adv / frameBytes) * frameBytes;
    ULONGLONG candidate = g_Eng.BasePlayBytes + adv;
    if (candidate > g_Eng.SubBytes) candidate = g_Eng.SubBytes;
    if (candidate > g_Eng.PlayBytes) g_Eng.PlayBytes = candidate;
}

static VOID NotifTimerCallback(PEX_TIMER Timer, PVOID Context) {
    UNREFERENCED_PARAMETER(Timer);
    UNREFERENCED_PARAMETER(Context);
    KeAcquireSpinLockAtDpcLevel(&g_Eng.StreamLock);
    if (g_Eng.Running && g_Eng.RingSize > 0 && g_Eng.NotifCount > 0 && g_Eng.NotifEventCount > 0) {
        ULONGLONG oldPlay = g_Eng.PlayBytes;
        UpdatePlayCursorLocked((ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart);
        ULONGLONG newPlay = g_Eng.PlayBytes;
        ULONG seg = g_Eng.RingSize / g_Eng.NotifCount;
        if (seg > 0 && (oldPlay / seg) != (newPlay / seg)) {
            for (ULONG i = 0; i < g_Eng.NotifEventCount; i++) {
                if (g_Eng.NotifEvents[i]) {
                    KeSetEvent(g_Eng.NotifEvents[i], IO_SOUND_INCREMENT, FALSE);
                }
            }
        }
    }
    KeReleaseSpinLockFromDpcLevel(&g_Eng.StreamLock);
}

/* C1-smooth fixed-point soft-knee limiter (bit-exact below -2.9 dBFS, ceiling -1.3 dBFS) */
static __forceinline LONG SoftLimitSample(LONGLONG x) {
    const LONGLONG kKnee = 0x5C000000LL; /* ~0.71875 FS (-2.87 dBFS) */
    const LONGLONG kHead = 0x12000000LL; /* ceiling = 0x6E000000 (~0.859 FS, -1.32 dBFS) */
    LONGLONG ax = (x < 0) ? -x : x;
    if (ax <= kKnee) return (LONG)x;
    LONGLONG d = ax - kKnee;
    LONGLONG y = kKnee + (kHead * d) / (kHead + d);
    if (y > 0x6E000000LL) y = 0x6E000000LL;
    return (x < 0) ? (LONG)(-y) : (LONG)y;
}

/* 1st-order ~82 Hz DC / sub-bass blocker (R = 1013/1024; protects micro-speaker excursion, transparent above 300 Hz) */
static __forceinline LONGLONG DcBlockSample(int ch, LONGLONG x) {
    LONGLONG y = ((1013LL * (g_Eng.HpPrevY[ch] + x - g_Eng.HpPrevX[ch])) >> 10);
    g_Eng.HpPrevX[ch] = x;
    g_Eng.HpPrevY[ch] = y;
    return y;
}

static void SleepMs(ULONG ms) {
    LARGE_INTEGER li;
    li.QuadPart = -10000LL * (LONGLONG)ms;
    KeDelayExecutionThread(KernelMode, FALSE, &li);
}

/* ---- Helpers to talk to \Device\OpenChargerKeeper at PASSIVE_LEVEL ---- */
extern "C" NTSYSAPI NTSTATUS NTAPI ZwWaitForSingleObject(
    HANDLE Handle,
    BOOLEAN Alertable,
    PLARGE_INTEGER Timeout);

static NTSTATUS CkIoctl(HANDLE h, ULONG code, PVOID inBuf, ULONG inLen, PVOID outBuf, ULONG outLen, ULONG *retLen) {
    IO_STATUS_BLOCK iosb;
    RtlZeroMemory(&iosb, sizeof(iosb));
    NTSTATUS st = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &iosb, code, inBuf, inLen, outBuf, outLen);
    if (st == STATUS_PENDING) {
        /* Wait for synchronous completion so stack iosb is never touched after return */
        ZwWaitForSingleObject(h, FALSE, NULL);
        st = iosb.Status;
    }
    if (retLen) *retLen = (ULONG)iosb.Information;
    return st;
}

static ULONG TfaCmd(HANDLE h, ULONG op, ULONG addr, ULONG reg, ULONG val) {
    ULONG req[4] = { op, addr, reg, val };
    ULONG rsp[16];
    ULONG ret = 0;
    RtlZeroMemory(rsp, sizeof(rsp));
    if (NT_SUCCESS(CkIoctl(h, IOCTL_CK_TFA_I2C, req, sizeof(req), rsp, sizeof(rsp), &ret)) && ret >= 8) {
        return rsp[1];
    }
    return 0;
}

static void TfaRmw(HANDLE h, ULONG addr, ULONG reg, ULONG mask, ULONG val) {
    ULONG cur = TfaCmd(h, 2, addr, reg, 0);
    ULONG nxt = (cur & ~mask) | (val & mask);
    if (nxt != cur) {
        TfaCmd(h, 3, addr, reg, nxt);
    }
}

/* Calibrated OnePlus Open (xueying) + Goodix tfa9873_specific() B0 (0x0B73) 4-slot 6.144 MHz TDM init */
static void ConfigureTfa9873(HANDLE h, ULONG a, ULONG tdmSlot, BOOLEAN useBoost, BOOLEAN powerOn) {
    /* 0. Enter PWDN and wait for MANSTATE=0 (power_down_state) so TDM/PWM/IPM latch cleanly on power-up */
    TfaCmd(h, 3, a, 0x00, 0x4289);
    for (ULONG w = 0; w < 25u; w++) {
        if ((TfaCmd(h, 2, a, 0x14u, 0) & 0x0078u) == 0u) break;
        SleepMs(2);
    }

    /* 1. Unlock Key 1 (0xA0) and Key 2 (0xA1) via 0x0F=0x5A6B */
    TfaCmd(h, 3, a, 0x0F, 0x5A6B);
    ULONG fb = TfaCmd(h, 2, a, 0xFB, 0);
    TfaCmd(h, 3, a, 0xA0, fb ^ 0x5Au);
    TfaCmd(h, 3, a, 0xA1, 0x005Au);

    /* 2. Goodix tfa9873_specific() rev 0x0B73 optimal table + xueying DCMCC=9 + disable_idle_power_mode=1 */
    TfaCmd(h, 3, a, 0x02, 0x0628); /* AUDFS=8 (48kHz), FRACTDEL=49, INPLEV=0 */
    TfaCmd(h, 3, a, 0x61, 0x1183); /* optimal 0x0183 | bit12 disable_idle_power_mode=1 (AMPS=1/SWS=1 always) */
    TfaCmd(h, 3, a, 0x63, 0x005A);
    TfaCmd(h, 3, a, 0x6F, 0x0082); /* enbl_cursense_comp=0 */
    TfaCmd(h, 3, a, 0x70, 0xA3E9); /* optimal 0xA3EB with xueying boost_cur(DCMCC)=9, DCIE=1 adaptive boost */
    TfaCmd(h, 3, a, 0x71, 0x107E); /* bst_slope=1 */
    TfaCmd(h, 3, a, 0x73, 0x0187); /* ref_bst_irefdist_set_ctrl=3 */
    TfaCmd(h, 3, a, 0x83, 0x071C);
    TfaCmd(h, 3, a, 0x85, 0x0380); /* cs_classd_tran_skip=0 */
    TfaCmd(h, 3, a, 0xD5, 0x004D);

    /* 3. Disable FS synchronization for clock divider (Goodix tfa9873_specific L825) */
    TfaRmw(h, a, 0x04, 0x0100u, 0x0000u); /* FSSYNCEN=0 */

    /* 4. Exact xueying 4-slot 6.144 MHz SHORT-sync TDM + falling-edge BCLK center-eye sampling (TDMCLINV=1) */
    TfaCmd(h, 3, a, 0x20u, 0x40C7u);       /* TDMNBCK=4 (128 BCLK/FS), TDMFSPOL=0, TDMFSLN=1 (POR), TDMCLINV=1, TDMSLOTS=3 (4 slots), TDME=1 */
    TfaRmw(h, a, 0x21, 0x01F0u, 0x01F0u); /* TDMSLLN=31 (32-bit), keep TDMDEL=1 TDMADJ=1 (0xC1F0) */
    TfaRmw(h, a, 0x22, 0x007Cu, 0x007Cu); /* TDMSSIZE=31 (32-bit -> 0x047C, exact xueying, +1.95 dB & lower THD) */
    TfaCmd(h, 3, a, 0x23, 0x0001u);       /* TDMSPKE=1 ONLY (TDMDCE=0, TDMCSE=0 prevents DATAO clash) */
    TfaRmw(h, a, 0x26, 0x00FFu, 0x0030u | (tdmSlot & 0x0Fu)); /* TDMSPKS=tdmSlot (0/1/2), TDMDCS=3 (exact xueying) */

    /* 5. Analog, hardware clipper ON, clean PWM, xueying LNMODE=1 speaker gain & DCVOS=47 boost calibration */
    TfaRmw(h, a, 0x52, 0x0010u, 0x0000u); /* BYHWCLIP=0 (hardware clipper enabled!) */
    TfaRmw(h, a, 0x54, 0x0C00u, 0x0C00u); /* ref_amp_irefdist_set_ctrl=3 */
    TfaRmw(h, a, 0x59, 0x0001u, 0x0000u); /* sel_pwm_freq=0 (verified clean) */
    TfaRmw(h, a, 0x5F, 0x03C0u, 0x00C0u); /* ctrl_attr (TDMSPKG)=3 (+2.4 dB above 6; utilizes full ~9.7V boost rail cleanly) */
    TfaRmw(h, a, 0x60, 0xC000u, 0x0000u); /* IPM=0 (disabled via 0x61[12]=1) */
    TfaRmw(h, a, 0x62, 0xC000u, 0x4000u); /* LNMODE=1 (0x6040: exact xueying speaker high-gain mode, 0.64% THD) */
    TfaRmw(h, a, 0x64, 0xC000u, 0x4000u); /* LPM1MODE=1 (0x4040: disable LPM1 low-power mode switching) */
    TfaRmw(h, a, 0x65, 0x003Fu, 0x0001u); /* lpm1_threshold_lvl=1 */
    TfaRmw(h, a, 0x74, 0x01F0u, 0x00A0u); /* boost_trip_lvl_1st=10 */
    TfaRmw(h, a, 0x75, 0x1F00u, 0x1000u); /* boost_trip_lvl_track=16 */
    TfaRmw(h, a, 0x76, 0x7E00u, 0x5E00u); /* scnd_boost_voltage=47 (exact xueying, ~9.7V boost rail) */
    TfaRmw(h, a, 0x87, 0x0200u, 0x0000u); /* enbl_dc_filter=0 */
    TfaRmw(h, a, 0xB1, 0x0200u, 0x0000u); /* ext_temp_sel=0 */
    TfaRmw(h, a, 0xF9, 0x0002u, 0x0002u); /* mtp_pll_lut_sel=1 (Key 2 protected) */

    /* 6. Lock Key 2 & Key 1 */
    TfaCmd(h, 3, a, 0xA1, 0x0000);
    TfaCmd(h, 3, a, 0xA0, 0x0000);
    TfaCmd(h, 3, a, 0x0F, 0x0000);

    /* 7. System ready + Power On / Off */
    TfaCmd(h, 3, a, 0x01, 0x8004);
    ULONG reg0 = powerOn ? (useBoost ? 0x4298u : 0x4288u) : 0x4289u;
    TfaCmd(h, 3, a, 0x00, reg0);
}

static void WaitTfaLocked(HANDLE h, ULONG maxMs) {
    ULONG waited = 0;
    while (waited < maxMs) {
        BOOLEAN allOk = TRUE;
        ULONG addrs[3] = { 0x34u, 0x35u, 0x36u };
        for (int i = 0; i < 3; i++) {
            ULONG r10 = TfaCmd(h, 2, addrs[i], 0x10u, 0);
            ULONG r11 = TfaCmd(h, 2, addrs[i], 0x11u, 0);
            ULONG r14 = TfaCmd(h, 2, addrs[i], 0x14u, 0);
            /* CLKS=0x10[6], PLLS=0x11[6], SWS=0x11[13], AMPS=0x11[14], MANSTATE=0x14[6:3]==9 (operating_state) */
            if (((r10 & 0x0040u) != 0x0040u) || ((r11 & 0x6040u) != 0x6040u) || ((r14 & 0x0078u) != 0x0048u)) {
                allOk = FALSE;
                break;
            }
        }
        if (allOk) break;
        SleepMs(2);
        waited += 2;
    }
}

static void W32(UCHAR *b, ULONG *p, ULONG v)  { RtlCopyMemory(b + *p, &v, 4); *p += 4; }
static void W16(UCHAR *b, ULONG *p, USHORT v) { RtlCopyMemory(b + *p, &v, 2); *p += 2; }
static void Pad8(UCHAR *b, ULONG *p)          { while ((*p & 7u) != 0) b[(*p)++] = 0; }
static void PHdr(UCHAR *b, ULONG *p, ULONG iid, ULONG pid, ULONG sz) {
    W32(b, p, iid); W32(b, p, pid); W32(b, p, sz); W32(b, p, 0);
}

static ULONG SendGpr(HANDLE h, ULONG dstPort, ULONG opcode, const UCHAR *apmPay, ULONG apmLen) {
    UCHAR pkt[1024];
    ULONG tot = 24u + 16u + apmLen;
    if (tot > sizeof(pkt)) return 0xFFFFFFFFu;
    RtlZeroMemory(pkt, tot);
    ULONG hdr0 = (6u << 4) | (tot << 8);
    ULONG hdr1 = 2u | (3u << 8);
    ULONG src  = 0x2001u;
    ULONG tok  = ++g_Eng.TokenSeq;
    RtlCopyMemory(pkt + 0,  &hdr0, 4);
    RtlCopyMemory(pkt + 4,  &hdr1, 4);
    RtlCopyMemory(pkt + 8,  &src, 4);
    RtlCopyMemory(pkt + 12, &dstPort, 4);
    RtlCopyMemory(pkt + 16, &tok, 4);
    RtlCopyMemory(pkt + 20, &opcode, 4);
    RtlCopyMemory(pkt + 36, &apmLen, 4);
    if (apmLen > 0) RtlCopyMemory(pkt + 40, apmPay, apmLen);

    if (!NT_SUCCESS(CkIoctl(h, IOCTL_CK_GPR_SEND, pkt, tot, NULL, 0, NULL))) return 0xFFFFFFFFu;

    UCHAR rx[256];
    for (int t = 0; t < 30; t++) {
        SleepMs(20);
        ULONG ret = 0;
        if (NT_SUCCESS(CkIoctl(h, IOCTL_CK_GPR_RECV, NULL, 0, rx, sizeof(rx), &ret)) && ret >= 32) {
            ULONG st = 0;
            RtlCopyMemory(&st, rx + 28, 4);
            return st;
        }
    }
    return 0xFFFFFFFFu;
}

static void SendGain(HANDLE h, ULONG gainQ13) {
    UCHAR pay[32];
    ULONG p = 0;
    PHdr(pay, &p, AUD_M_GN, 0x08001006u, 4u);
    W16(pay, &p, (USHORT)(gainQ13 & 0xFFFFu));
    W16(pay, &p, 0);
    Pad8(pay, &p);
    SendGpr(h, 1u, 0x01001006u, pay, p);
}

static void LogInitLine(const char *msg, ULONG len) {
    UNICODE_STRING fn;
    RtlInitUnicodeString(&fn, L"\\??\\C:\\OpenG81\\openaudio_init.log");
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE fh = NULL;
    InitializeObjectAttributes(&oa, &fn, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateFile(&fh, FILE_APPEND_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
                                FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                FILE_OPEN_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0))) {
        ZwWriteFile(fh, NULL, NULL, NULL, &iosb, (PVOID)msg, len, NULL, NULL);
        ZwClose(fh);
    }
}

static void Hex16(char *dst, ULONG v) {
    static const char hx[] = "0123456789ABCDEF";
    for (int i = 3; i >= 0; i--) { dst[i] = hx[v & 0xFu]; v >>= 4; }
}

static void Hex32(char *dst, ULONG v) {
    static const char hx[] = "0123456789ABCDEF";
    for (int i = 7; i >= 0; i--) { dst[i] = hx[v & 0xFu]; v >>= 4; }
}

static BOOLEAN InitAudioHardware(HANDLE h) {
    UCHAR drain[256];
    ULONG ret = 0;
    ULONG stOpen = 99, stEp = 99, stI2s = 99, stHw = 99, stFs = 99, stPrep = 99, stStart = 99;
    for (int i = 0; i < 8; i++) {
        ret = 0;
        if (!NT_SUCCESS(CkIoctl(h, IOCTL_CK_GPR_RECV, NULL, 0, drain, sizeof(drain), &ret)) || ret == 0) break;
    }

    /* 1. Stage-1 apps_smmu (Op=2: IOVA 0x10000000 -> FrpcPhys) for stock SIDs 0x1001/0x80 & 0x1061/0 */
    ULONG smmuCb0 = 0, smmuSc0 = 0, smmuCb1 = 0, smmuSc1 = 0, hypR0 = 99, hypR1 = 99;
    {
        ULONG sids[2][2] = { { 0x1001u, 0x80u }, { 0x1061u, 0u } };
        UCHAR rsp[256];
        for (int i = 0; i < 2; i++) {
            ULONG req[3] = { 2u, sids[i][0], sids[i][1] };
            RtlZeroMemory(rsp, sizeof(rsp));
            if (!NT_SUCCESS(CkIoctl(h, IOCTL_CK_SMMU_ADSP, req, sizeof(req), rsp, sizeof(rsp), &ret))) return FALSE;
            if (i == 0) {
                RtlCopyMemory(&smmuCb0, rsp + 36, 4);
                RtlCopyMemory(&smmuSc0, rsp + 52, 4);
            } else {
                RtlCopyMemory(&smmuCb1, rsp + 36, 4);
                RtlCopyMemory(&smmuSc1, rsp + 52, 4);
            }
        }
    }

    /* 2. Stage-2 Gunyah HYP_ASSIGN FrpcBuf -> {HLOS=3, SSC_Q6=5} */
    ULONG bufSize = 65536u;
    {
        ULONG hreq[2] = { 5u, 0u };
        UCHAR hrsp[64];
        RtlZeroMemory(hrsp, sizeof(hrsp));
        if (!NT_SUCCESS(CkIoctl(h, IOCTL_CK_HYP_ASSIGN, hreq, sizeof(hreq), hrsp, sizeof(hrsp), &ret))) return FALSE;
        RtlCopyMemory(&hypR0, hrsp, 4);
        RtlCopyMemory(&hypR1, hrsp + 8, 4);
        if (ret >= 44) RtlCopyMemory(&bufSize, hrsp + 40, 4);
    }

    /* 3. Mux GPIO 121..124 (i2s1/tdm1) + PRM LPASS core + 6.144 MHz SEC_PCM/TDM2 (0x202, 4x32-bit slots) */
    TfaCmd(h, 1, 0x34, 0, 0);
    {
        UCHAR pay[32]; ULONG p = 0;
        PHdr(pay, &p, 2u, 0x08001032u, 4u); W32(pay, &p, 1u);
        if (SendGpr(h, 2u, 0x0100100Fu, pay, p) != 0) return FALSE;
    }
    {
        UCHAR pay[48]; ULONG p = 0;
        PHdr(pay, &p, 2u, 0x0800102Cu, 20u);
        W32(pay, &p, 1u); W32(pay, &p, 0x202u); W32(pay, &p, 6144000u); W32(pay, &p, 1u); W32(pay, &p, 0u);
        if (SendGpr(h, 2u, 0x0100100Fu, pay, p) != 0) return FALSE;
    }

    /* 4. Open AudioReach Graph (WR_SH_MEM_EP -> GAIN -> Secondary TDM_SINK 0x0700100E) */
    {
        UCHAR pay[1024]; ULONG p = 0;
        PHdr(pay, &p, 1u, 0x08001001u, 96u); W32(pay, &p, 2u);
        W32(pay, &p, AUD_SG1); W32(pay, &p, 3u); W32(pay, &p, 0x0800100Eu); W32(pay, &p, 4u); W32(pay, &p, 2u); W32(pay, &p, 0x0800100Fu); W32(pay, &p, 4u); W32(pay, &p, 2u); W32(pay, &p, 0x08001010u); W32(pay, &p, 4u); W32(pay, &p, 1u);
        W32(pay, &p, AUD_SG2); W32(pay, &p, 3u); W32(pay, &p, 0x0800100Eu); W32(pay, &p, 4u); W32(pay, &p, 2u); W32(pay, &p, 0x0800100Fu); W32(pay, &p, 4u); W32(pay, &p, 2u); W32(pay, &p, 0x08001010u); W32(pay, &p, 4u); W32(pay, &p, 1u);
        Pad8(pay, &p);
        PHdr(pay, &p, 1u, 0x08001000u, 128u); W32(pay, &p, 2u);
        W32(pay, &p, AUD_CT1); W32(pay, &p, 4u); W32(pay, &p, 0x08001011u); W32(pay, &p, 8u); W32(pay, &p, 1u); W32(pay, &p, 0x0B001001u); W32(pay, &p, 0x08001012u); W32(pay, &p, 4u); W32(pay, &p, 1u); W32(pay, &p, 0x08001013u); W32(pay, &p, 4u); W32(pay, &p, 4096u); W32(pay, &p, 0x08001014u); W32(pay, &p, 4u); W32(pay, &p, 2u);
        W32(pay, &p, AUD_CT2); W32(pay, &p, 4u); W32(pay, &p, 0x08001011u); W32(pay, &p, 8u); W32(pay, &p, 1u); W32(pay, &p, 0x0B001001u); W32(pay, &p, 0x08001012u); W32(pay, &p, 4u); W32(pay, &p, 4u); W32(pay, &p, 0x08001013u); W32(pay, &p, 4u); W32(pay, &p, 4096u); W32(pay, &p, 0x08001014u); W32(pay, &p, 4u); W32(pay, &p, 2u);
        Pad8(pay, &p);
        PHdr(pay, &p, 1u, 0x08001002u, 56u); W32(pay, &p, 2u);
        W32(pay, &p, AUD_SG1); W32(pay, &p, AUD_CT1); W32(pay, &p, 2u); W32(pay, &p, 0x07001000u); W32(pay, &p, AUD_M_EP); W32(pay, &p, 0x07001002u); W32(pay, &p, AUD_M_GN);
        W32(pay, &p, AUD_SG2); W32(pay, &p, AUD_CT2); W32(pay, &p, 1u); W32(pay, &p, 0x0700100Eu); W32(pay, &p, AUD_M_I2S);
        Pad8(pay, &p);
        PHdr(pay, &p, 1u, 0x08001003u, 80u); W32(pay, &p, 3u);
        W32(pay, &p, AUD_M_EP);  W32(pay, &p, 1u); W32(pay, &p, 0x08001015u); W32(pay, &p, 8u); W32(pay, &p, 0u); W32(pay, &p, 1u);
        W32(pay, &p, AUD_M_GN);  W32(pay, &p, 1u); W32(pay, &p, 0x08001015u); W32(pay, &p, 8u); W32(pay, &p, 1u); W32(pay, &p, 1u);
        W32(pay, &p, AUD_M_I2S); W32(pay, &p, 1u); W32(pay, &p, 0x08001015u); W32(pay, &p, 8u); W32(pay, &p, 1u); W32(pay, &p, 0u);
        Pad8(pay, &p);
        PHdr(pay, &p, 1u, 0x08001004u, 40u); W32(pay, &p, 2u);
        W32(pay, &p, AUD_M_EP); W32(pay, &p, 1u); W32(pay, &p, AUD_M_GN);  W32(pay, &p, 2u);
        W32(pay, &p, AUD_M_GN); W32(pay, &p, 1u); W32(pay, &p, AUD_M_I2S); W32(pay, &p, 2u);
        Pad8(pay, &p);
        stOpen = SendGpr(h, 1u, 0x01001000u, pay, p);
        if (stOpen != 0) return FALSE;
    }

    /* Configure matched 48 kHz 32-bit 4-ch on M_EP and Secondary TDM_SINK (LPAIF=0, INTF=1, 4x32-bit slots, SHORT sync = exact xueying) */
    {
        UCHAR pay[64]; ULONG p = 0;
        PHdr(pay, &p, AUD_M_EP, 0x0800100Cu, 32u);
        W32(pay, &p, 1u); W32(pay, &p, 0x09001000u); W32(pay, &p, 20u);
        W32(pay, &p, 48000u); W16(pay, &p, 32); W16(pay, &p, 1); W16(pay, &p, 32); W16(pay, &p, 31); W16(pay, &p, 1); W16(pay, &p, 4);
        pay[p++] = 1; pay[p++] = 2; pay[p++] = 4; pay[p++] = 5; Pad8(pay, &p);
        stEp = SendGpr(h, AUD_M_EP, 0x01001006u, pay, p);
    }
    {
        UCHAR pay[64]; ULONG p = 0;
        PHdr(pay, &p, AUD_M_I2S, 0x0800101Au, 28u);
        W32(pay, &p, 0u); W32(pay, &p, 1u);   /* lpaif_type=0, intf_idx=1 (Secondary) */
        W16(pay, &p, 1);  W16(pay, &p, 1);    /* sync_src=1 (INTERNAL), ctrl_data_out_enable=1 */
        W32(pay, &p, 0xFu);                   /* ctrl_slot_mask=0xF (4 active slots: 0,1,2,3) */
        W16(pay, &p, 4);  W16(pay, &p, 32);   /* nslots_per_frame=4, slot_width=32 */
        W16(pay, &p, 0);  W16(pay, &p, 0); W16(pay, &p, 1); W16(pay, &p, 0); /* sync_mode=0 (SHORT), inv=0, delay=1, rsv=0 */
        Pad8(pay, &p);
        stI2s = SendGpr(h, 1u, 0x01001006u, pay, p);
    }
    {
        UCHAR pay[32]; ULONG p = 0;
        PHdr(pay, &p, AUD_M_I2S, 0x08001017u, 12u); W32(pay, &p, 48000u); W16(pay, &p, 32); W16(pay, &p, 4); W32(pay, &p, 1u); Pad8(pay, &p);
        stHw = SendGpr(h, 1u, 0x01001006u, pay, p);
    }
    {
        UCHAR pay[32]; ULONG p = 0;
        PHdr(pay, &p, AUD_M_I2S, 0x08001018u, 4u); W32(pay, &p, 1u); Pad8(pay, &p);
        stFs = SendGpr(h, 1u, 0x01001006u, pay, p);
    }
    SendGain(h, 0x2000u);
    {
        UCHAR sg[32]; ULONG p = 0;
        PHdr(sg, &p, 1u, 0x08001005u, 12u); W32(sg, &p, 2u); W32(sg, &p, AUD_SG1); W32(sg, &p, AUD_SG2); Pad8(sg, &p);
        stPrep = SendGpr(h, 1u, 0x01001001u, sg, p);
        if (stPrep != 0) return FALSE;
        stStart = SendGpr(h, 1u, 0x01001002u, sg, p);
        if (stStart != 0) return FALSE;
        /* Re-vote PRM clock 0x202 (6.144 MHz) with TDM_SINK active */
        SendGpr(h, 1u, 0x01001003u, sg, p);
        {
            UCHAR pay[32]; ULONG q = 0;
            PHdr(pay, &q, 2u, 0x0800102Cu, 8u); W32(pay, &q, 1u); W32(pay, &q, 0x102u);
            SendGpr(h, 2u, 0x01001010u, pay, q);
        }
        {
            UCHAR pay[32]; ULONG q = 0;
            PHdr(pay, &q, 2u, 0x0800102Cu, 8u); W32(pay, &q, 1u); W32(pay, &q, 0x202u);
            SendGpr(h, 2u, 0x01001010u, pay, q);
        }
        {
            UCHAR pay[48]; ULONG q = 0;
            PHdr(pay, &q, 2u, 0x0800102Cu, 20u);
            W32(pay, &q, 1u); W32(pay, &q, 0x202u); W32(pay, &q, 6144000u); W32(pay, &q, 1u); W32(pay, &q, 0u);
            SendGpr(h, 2u, 0x0100100Fu, pay, q);
        }
        stPrep = SendGpr(h, 1u, 0x01001001u, sg, p);
        if (stPrep != 0) return FALSE;
        stStart = SendGpr(h, 1u, 0x01001002u, sg, p);
        if (stStart != 0) return FALSE;
    }

    /* 5. Configure all 3 NXP TFA9873 B0 amplifiers with exact xueying 4-slot mapping + boosted adaptive rail */
    ConfigureTfa9873(h, 0x34u, 0u, TRUE, TRUE);  /* Top-Left  (mmi-speaker-left-l): Slot 0 (+L) */
    ConfigureTfa9873(h, 0x35u, 1u, TRUE, TRUE);  /* Bottom    (mmi-speaker-right):  Slot 1 (+R) */
    ConfigureTfa9873(h, 0x36u, 2u, TRUE, TRUE);  /* Top-Right (mmi-speaker-left-r): Slot 2 (-L, phase-matched!) */
    WaitTfaLocked(h, 150u);

    /* 6. Zero first 38400 bytes of FrpcBuf (100 ms silent priming buffer), then Map IOVA 0x00000001_10000000 */
    {
        UCHAR *zbuf = (UCHAR*)ExAllocatePool2(POOL_FLAG_NON_PAGED, 4 + 4096, 'zduA');
        if (zbuf) {
            RtlZeroMemory(zbuf, 4 + 4096);
            for (ULONG off = 0; off < 38400u; off += 4096u) {
                ULONG chunk = (38400u - off < 4096u) ? (38400u - off) : 4096u;
                RtlCopyMemory(zbuf, &off, 4);
                CkIoctl(h, IOCTL_CK_SHM_WRITE, zbuf, 4u + chunk, NULL, 0, NULL);
            }
            ExFreePoolWithTag(zbuf, 'zduA');
        }
    }
    {
        UCHAR map[44];
        RtlZeroMemory(map, sizeof(map));
        ULONG w0 = (6u << 4) | (44u << 8);
        ULONG w1 = 2u | (3u << 8);
        ULONG src = 0x2001u, dst = 1u, tok = ++g_Eng.TokenSeq, op = 0x0100100Cu;
        USHORT pool = 3, nreg = 1;
        ULONG iova = 0x10000000u, msw = 1u;
        RtlCopyMemory(map + 0,  &w0, 4);   RtlCopyMemory(map + 4,  &w1, 4);
        RtlCopyMemory(map + 8,  &src, 4);  RtlCopyMemory(map + 12, &dst, 4);
        RtlCopyMemory(map + 16, &tok, 4);  RtlCopyMemory(map + 20, &op, 4);
        RtlCopyMemory(map + 24, &pool, 2); RtlCopyMemory(map + 26, &nreg, 2);
        RtlCopyMemory(map + 32, &iova, 4); RtlCopyMemory(map + 36, &msw, 4); RtlCopyMemory(map + 40, &bufSize, 4);
        if (!NT_SUCCESS(CkIoctl(h, IOCTL_CK_GPR_SEND, map, sizeof(map), NULL, 0, NULL))) return FALSE;

        g_Eng.MapHandle = 0;
        UCHAR rx[256];
        for (int t = 0; t < 30; t++) {
            SleepMs(20);
            if (NT_SUCCESS(CkIoctl(h, IOCTL_CK_GPR_RECV, NULL, 0, rx, sizeof(rx), &ret)) && ret >= 28) {
                ULONG rop = 0;
                RtlCopyMemory(&rop, rx + 20, 4);
                if (rop == 0x02001001u) {
                    RtlCopyMemory(&g_Eng.MapHandle, rx + 24, 4);
                    break;
                }
            }
        }
        if (g_Eng.MapHandle == 0) g_Eng.MapHandle = 0xB0C4A2C8u;
    }

    /* 7. Prime AudioReach LPAIF DMA with 1x 100ms silent buffer BEFORE StreamMode, then enable StreamMode */
    ULONG rxOp = 0, rxSt = 0xFFFFFFFFu;
    {
        UCHAR wr[68];
        RtlZeroMemory(wr, sizeof(wr));
        ULONG w0 = (6u << 4) | (68u << 8), w1 = 2u | (3u << 8);
        ULONG src = 0x2001u, dst = AUD_M_EP, tok = 0x7777u, op = 0x0400100Au;
        ULONG iova = 0x10000000u, msw = 1u, blen = 38400u;
        RtlCopyMemory(wr + 0,  &w0, 4); RtlCopyMemory(wr + 4,  &w1, 4);
        RtlCopyMemory(wr + 8,  &src, 4); RtlCopyMemory(wr + 12, &dst, 4);
        RtlCopyMemory(wr + 16, &tok, 4); RtlCopyMemory(wr + 20, &op, 4);
        RtlCopyMemory(wr + 24, &iova, 4); RtlCopyMemory(wr + 28, &msw, 4);
        RtlCopyMemory(wr + 32, &g_Eng.MapHandle, 4); RtlCopyMemory(wr + 36, &blen, 4);
        CkIoctl(h, IOCTL_CK_GPR_SEND, wr, sizeof(wr), NULL, 0, NULL);
        UCHAR rx[256];
        for (int t = 0; t < 25; t++) {
            SleepMs(20);
            ret = 0;
            if (NT_SUCCESS(CkIoctl(h, IOCTL_CK_GPR_RECV, NULL, 0, rx, sizeof(rx), &ret)) && ret >= 24) {
                RtlCopyMemory(&rxOp, rx + 20, 4);
                if (ret >= 40) RtlCopyMemory(&rxSt, rx + 36, 4);
                else if (ret >= 32) RtlCopyMemory(&rxSt, rx + 28, 4);
                break;
            }
        }
        ULONG req[5] = { 1u, 0u, 0u, g_Eng.MapHandle, AUD_M_EP };
        CK_AUDIO_SUBMIT_RSP rsp;
        RtlZeroMemory(&rsp, sizeof(rsp));
        CkIoctl(h, IOCTL_CK_AUDIO_SUBMIT, req, sizeof(req), &rsp, sizeof(rsp), &ret);
    }

    /* 8. Log full silicon status readback for all 3 amps to prove CLKS/PLLS/AMPS/SWS=1, MANSTATE=9, TDMERR=0 */
    {
        ULONG r10_34 = TfaCmd(h, 2, 0x34u, 0x10u, 0);
        ULONG r11_34 = TfaCmd(h, 2, 0x34u, 0x11u, 0);
        ULONG r14_34 = TfaCmd(h, 2, 0x34u, 0x14u, 0);
        ULONG r10_35 = TfaCmd(h, 2, 0x35u, 0x10u, 0);
        ULONG r11_35 = TfaCmd(h, 2, 0x35u, 0x11u, 0);
        ULONG r14_35 = TfaCmd(h, 2, 0x35u, 0x14u, 0);
        ULONG r10_36 = TfaCmd(h, 2, 0x36u, 0x10u, 0);
        ULONG r11_36 = TfaCmd(h, 2, 0x36u, 0x11u, 0);
        ULONG r14_36 = TfaCmd(h, 2, 0x36u, 0x14u, 0);
        ULONG r20 = TfaCmd(h, 2, 0x34u, 0x20u, 0);
        ULONG r22 = TfaCmd(h, 2, 0x34u, 0x22u, 0);
        ULONG r5f = TfaCmd(h, 2, 0x34u, 0x5Fu, 0);
        ULONG r62 = TfaCmd(h, 2, 0x34u, 0x62u, 0);

        char line[160];
        const char tmpl[] = "V38 34=0000_0000_0000 35=0000_0000_0000 36=0000_0000_0000 20=0000 22=0000 5F=0000 62=0000 ST=0000_0000_0000 M=00000000\r\n";
        ULONG n = sizeof(tmpl) - 1u;
        RtlCopyMemory(line, tmpl, n);
        Hex16(line + 7,   r10_34); Hex16(line + 12,  r11_34); Hex16(line + 17,  r14_34);
        Hex16(line + 25,  r10_35); Hex16(line + 30,  r11_35); Hex16(line + 35,  r14_35);
        Hex16(line + 43,  r10_36); Hex16(line + 48,  r11_36); Hex16(line + 53,  r14_36);
        Hex16(line + 61,  r20);    Hex16(line + 69,  r22);    Hex16(line + 77,  r5f);
        Hex16(line + 85,  r62);    Hex16(line + 93,  stEp);   Hex16(line + 98,  stI2s);
        Hex16(line + 103, stHw);   Hex32(line + 110, g_Eng.MapHandle);
        LogInitLine(line, n);
    }

    UNREFERENCED_PARAMETER(smmuCb0); UNREFERENCED_PARAMETER(smmuSc0);
    UNREFERENCED_PARAMETER(smmuCb1); UNREFERENCED_PARAMETER(smmuSc1);
    UNREFERENCED_PARAMETER(hypR0);   UNREFERENCED_PARAMETER(hypR1);
    UNREFERENCED_PARAMETER(stEp);    UNREFERENCED_PARAMETER(stI2s);
    UNREFERENCED_PARAMETER(stHw);    UNREFERENCED_PARAMETER(stFs);
    UNREFERENCED_PARAMETER(rxOp);    UNREFERENCED_PARAMETER(rxSt);

    g_Eng.HwReady = TRUE;
    return TRUE;
}

static BOOLEAN SubmitPeriod(HANDLE hCk, CK_AUDIO_SUBMIT_REQ *subReq, ULONG *slot, CK_AUDIO_SUBMIT_RSP *rsp) {
    ULONG ret = 0;
    subReq->Flags      = 0u;
    subReq->SlotOffset = (*slot & (AUD_RING_SLOTS - 1u)) * AUD_SLOT_STRIDE;
    subReq->ByteLen    = AUD_PERIOD_BYTES;
    subReq->MapHandle  = g_Eng.MapHandle;
    subReq->EpPort     = AUD_M_EP;
    RtlZeroMemory(rsp, sizeof(*rsp));
    if (NT_SUCCESS(CkIoctl(hCk, IOCTL_CK_AUDIO_SUBMIT, subReq, sizeof(CK_AUDIO_SUBMIT_REQ), rsp, sizeof(*rsp), &ret)) && rsp->Status == 0) {
        (*slot)++;
        return TRUE;
    }
    return FALSE;
}

static void OpenAudioWorker(PVOID Context) {
    UNREFERENCED_PARAMETER(Context);
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 4);
    SleepMs(8000); /* Let OpenChargerKeeper finish boot GLINK/gauge admission before touching ADSP */

    HANDLE hCk = NULL;
    CK_AUDIO_SUBMIT_REQ *subReq = (CK_AUDIO_SUBMIT_REQ*)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(CK_AUDIO_SUBMIT_REQ), 'duAO');
    ULONG slot = 0;
    BOOLEAN hiResTimer = FALSE;
    LONG localRunSeq = 0;
    ULONG startBufDone = 0;
    ULONGLONG runStartPlayBytes = 0;
    BOOLEAN runAnchored = FALSE;
    ULONG lastPhaseDone = 0;

    while (!g_Eng.StopThread) {
        if (!hCk) {
            UNICODE_STRING devName;
            OBJECT_ATTRIBUTES oa;
            IO_STATUS_BLOCK iosb;
            RtlInitUnicodeString(&devName, L"\\??\\OpenChargerKeeper");
            InitializeObjectAttributes(&oa, &devName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
            NTSTATUS st = ZwCreateFile(&hCk, GENERIC_READ | GENERIC_WRITE, &oa, &iosb, NULL,
                                       FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
            if (!NT_SUCCESS(st)) {
                hCk = NULL;
                SleepMs(250);
                continue;
            }
        }

        if (!g_Eng.HwReady) {
            if (!InitAudioHardware(hCk)) {
                SleepMs(500);
                continue;
            }
        }

        /* Handle D0 <-> D3 amplifier power state across all 3 amps with POR recovery + MANSTATE=9 lock */
        if (InterlockedExchange(&g_Eng.PowerDirty, 0) != 0) {
            if (g_Eng.PowerD3) {
                TfaCmd(hCk, 3, 0x34u, 0x00u, 0x4289u);
                TfaCmd(hCk, 3, 0x35u, 0x00u, 0x4289u);
                TfaCmd(hCk, 3, 0x36u, 0x00u, 0x4289u);
            } else {
                BOOLEAN needReinit = FALSE;
                ULONG addrs[3] = { 0x34u, 0x35u, 0x36u };
                for (int i = 0; i < 3; i++) {
                    ULONG r10 = TfaCmd(hCk, 2, addrs[i], 0x10u, 0);
                    ULONG r20 = TfaCmd(hCk, 2, addrs[i], 0x20u, 0);
                    ULONG r22 = TfaCmd(hCk, 2, addrs[i], 0x22u, 0);
                    ULONG r61 = TfaCmd(hCk, 2, addrs[i], 0x61u, 0);
                    if ((r10 & 1u) || (r20 != 0x40C7u) || (r22 != 0x047Cu) || (r61 != 0x1183u)) {
                        needReinit = TRUE;
                        break;
                    }
                }
                if (needReinit) {
                    ConfigureTfa9873(hCk, 0x34u, 0u, TRUE, TRUE);
                    ConfigureTfa9873(hCk, 0x35u, 1u, TRUE, TRUE);
                    ConfigureTfa9873(hCk, 0x36u, 2u, TRUE, TRUE);
                } else {
                    TfaCmd(hCk, 3, 0x34u, 0x00u, 0x4298u);
                    TfaCmd(hCk, 3, 0x35u, 0x00u, 0x4298u);
                    TfaCmd(hCk, 3, 0x36u, 0x00u, 0x4298u);
                }
                WaitTfaLocked(hCk, 120u);
            }
            KeSetEvent(&g_Eng.PowerDoneEvent, 0, FALSE);
        }

        /* Clean click-free STOP/PAUSE drain: 2 ms 4-ch fade-out-to-zero + 2 ms silence tail + wait drain */
        if (!g_Eng.Running && InterlockedExchange(&g_Eng.DrainRequested, 0) != 0 && subReq) {
            CK_AUDIO_SUBMIT_RSP rsp;
            LONG *dst32 = (LONG*)subReq->Pcm;
            LONG startL = g_Eng.LastOut[0];
            LONG startR = g_Eng.LastOut[1];
            if (startL != 0 || startR != 0) {
                for (ULONG blk = 0; blk < AUD_PERIOD_MS; blk++) {
                    LONG *dst0 = dst32 + blk * (48u * AUD_TDM_CHANNELS);
                    LONG *dst1 = dst0 + 48u;
                    LONG *dst2 = dst1 + 48u;
                    LONG *dst3 = dst2 + 48u;
                    for (ULONG i = 0; i < 48u; i++) {
                        ULONG idx = blk * 48u + i;
                        ULONG rem = (AUD_PERIOD_FRAMES > idx) ? (AUD_PERIOD_FRAMES - 1u - idx) : 0u;
                        LONG fL = (LONG)(((LONGLONG)startL * (LONGLONG)rem) / (LONGLONG)AUD_PERIOD_FRAMES);
                        LONG fR = (LONG)(((LONGLONG)startR * (LONGLONG)rem) / (LONGLONG)AUD_PERIOD_FRAMES);
                        dst0[i] = fL;
                        dst1[i] = fR;
                        dst2[i] = -fL;
                        dst3[i] = 0;
                    }
                }
                SubmitPeriod(hCk, subReq, &slot, &rsp);
            }
            RtlZeroMemory(subReq->Pcm, AUD_PERIOD_BYTES);
            SubmitPeriod(hCk, subReq, &slot, &rsp);
            g_Eng.LastOut[0] = 0; g_Eng.LastOut[1] = 0;
            g_Eng.HpPrevX[0] = 0; g_Eng.HpPrevX[1] = 0;
            g_Eng.HpPrevY[0] = 0; g_Eng.HpPrevY[1] = 0;
            /* Drain up to 16 ms so ADSP ends cleanly on zero before next stream */
            for (int w = 0; w < 16 && !g_Eng.Running && !g_Eng.StopThread; w++) {
                ULONG ret = 0;
                ULONG qreq[5] = { 0u, 0u, 0u, g_Eng.MapHandle, AUD_M_EP };
                RtlZeroMemory(&rsp, sizeof(rsp));
                if (!NT_SUCCESS(CkIoctl(hCk, IOCTL_CK_AUDIO_SUBMIT, qreq, sizeof(qreq), &rsp, sizeof(rsp), &ret)) || rsp.InFlight == 0) {
                    break;
                }
                SleepMs(1);
            }
            runAnchored = FALSE;
        }

        if (g_Eng.Running && !g_Eng.PowerD3 && subReq) {
            if (!hiResTimer) {
                ExSetTimerResolution(10000u, TRUE); /* 1.0 ms wakeups during playback */
                hiResTimer = TRUE;
            }

            LONG curRunSeq = InterlockedCompareExchange(&g_Eng.RunSeq, 0, 0);
            BOOLEAN isNewRun = (curRunSeq != localRunSeq);

            ULONG ret = 0;
            CK_AUDIO_SUBMIT_RSP rsp;
            ULONG qreq[5] = { 0u, 0u, 0u, g_Eng.MapHandle, AUD_M_EP };
            RtlZeroMemory(&rsp, sizeof(rsp));
            if (NT_SUCCESS(CkIoctl(hCk, IOCTL_CK_AUDIO_SUBMIT, qreq, sizeof(qreq), &rsp, sizeof(rsp), &ret))) {
                if (isNewRun) {
                    /* If rapid click restarted while prior buffers were in flight, drain cleanly (<= 10 ms) */
                    for (int w = 0; w < 10 && rsp.InFlight > 0 && g_Eng.Running; w++) {
                        SleepMs(1);
                        RtlZeroMemory(&rsp, sizeof(rsp));
                        if (!NT_SUCCESS(CkIoctl(hCk, IOCTL_CK_AUDIO_SUBMIT, qreq, sizeof(qreq), &rsp, sizeof(rsp), &ret))) break;
                    }
                    localRunSeq = curRunSeq;
                    startBufDone = rsp.BufDoneCount;
                    lastPhaseDone = rsp.BufDoneCount;
                    runAnchored = TRUE;
                    g_Eng.CurGainQ13 = InterlockedCompareExchange(&g_Eng.TargetGainQ13, 0, 0);
                    KIRQL oldIrql;
                    KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
                    g_Eng.BaseQpc = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
                    g_Eng.BasePlayBytes = g_Eng.PlayBytes;
                    runStartPlayBytes = g_Eng.PlayBytes;
                    KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
                }

                ULONG inFlight = rsp.InFlight;
                ULONG bpsSnap = (g_Eng.BitsPerSample == 16u) ? 16u : 32u;
                ULONG ringSnap = g_Eng.RingSize;
                ULONG targetInFlight = ComputeTargetInFlight(ringSnap, bpsSnap);
                ULONG frameBytes = (bpsSnap == 16u) ? 4u : 8u;
                ULONG srcPeriodBytes = AUD_PERIOD_FRAMES * frameBytes;

                /* Gentle ADSP clock phase-lock: keep QPC PlayBytes locked to actual ADSP completions */
                if (runAnchored && rsp.BufDoneCount != lastPhaseDone) {
                    lastPhaseDone = rsp.BufDoneCount;
                    ULONG doneSinceRun = rsp.BufDoneCount - startBufDone;
                    ULONGLONG adspConsumed = runStartPlayBytes + (ULONGLONG)doneSinceRun * (ULONGLONG)srcPeriodBytes;
                    ULONGLONG nowQpc = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
                    KIRQL oldIrql;
                    KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
                    if (g_Eng.Running) {
                        UpdatePlayCursorLocked(nowQpc);
                        if (g_Eng.PlayBytes > adspConsumed + srcPeriodBytes + (srcPeriodBytes / 2u)) {
                            /* QPC slightly fast: slow base by 1 frame without ever moving PlayBytes backward */
                            g_Eng.BasePlayBytes = (g_Eng.PlayBytes >= frameBytes) ? (g_Eng.PlayBytes - frameBytes) : 0;
                            g_Eng.BaseQpc = nowQpc;
                        } else if (g_Eng.PlayBytes + (srcPeriodBytes / 2u) < adspConsumed) {
                            /* QPC slightly slow: nudge base forward by 1 frame */
                            g_Eng.BasePlayBytes = g_Eng.PlayBytes + frameBytes;
                            g_Eng.BaseQpc = nowQpc;
                        }
                    }
                    KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
                }

                /* Pace startup prefill strictly to 2x 2 ms = 4 ms; steady-state top up to targetInFlight (8 ms) */
                ULONG maxBurst = isNewRun ? 2u : 2u;
                ULONG burstLimit = isNewRun ? ((targetInFlight < 2u) ? targetInFlight : 2u) : targetInFlight;
                for (ULONG burst = 0; burst < maxBurst && inFlight < burstLimit && g_Eng.Running; burst++) {
                    KIRQL oldIrql;
                    BOOLEAN haveBuf = FALSE;
                    LONG targetGain = InterlockedCompareExchange(&g_Eng.TargetGainQ13, 0, 0);
                    KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
                    ULONG bps = (g_Eng.BitsPerSample == 16u) ? 16u : 32u;
                    ULONG srcBytes = AUD_PERIOD_FRAMES * ((bps == 16u) ? 4u : 8u);
                    if (g_Eng.RingVA && g_Eng.RingSize >= 8u && g_Eng.Running) {
                        ULONG pos = (ULONG)(g_Eng.SubBytes % g_Eng.RingSize);
                        LONG *dst32 = (LONG*)subReq->Pcm;
                        /*
                         * AudioReach WR_SH_MEM_EP consumes 1 ms (48-sample) 4-channel deinterleaved blocks:
                         *   2 blocks per 2 ms buffer, each block = [ch0(0x34 +L), ch1(0x35 +R), ch2(0x36 -L), ch3(0)] (192 int32s = 768 B).
                         */
                        for (ULONG blk = 0; blk < AUD_PERIOD_MS; blk++) {
                            LONG *dst0 = dst32 + blk * (48u * AUD_TDM_CHANNELS);
                            LONG *dst1 = dst0 + 48u;
                            LONG *dst2 = dst1 + 48u;
                            LONG *dst3 = dst2 + 48u;
                            for (ULONG i = 0; i < 48u; i++) {
                                ULONG fIdx = blk * 48u + i;
                                LONG sL, sR;
                                if (bps == 32u) {
                                    ULONG offL = (pos + fIdx * 8u) % g_Eng.RingSize;
                                    ULONG offR = (offL + 4u) % g_Eng.RingSize;
                                    sL = *(LONG*)(g_Eng.RingVA + offL);
                                    sR = *(LONG*)(g_Eng.RingVA + offR);
                                } else {
                                    ULONG offL = (pos + fIdx * 4u) % g_Eng.RingSize;
                                    ULONG offR = (offL + 2u) % g_Eng.RingSize;
                                    SHORT vL = *(SHORT*)(g_Eng.RingVA + offL);
                                    SHORT vR = *(SHORT*)(g_Eng.RingVA + offR);
                                    sL = ((LONG)vL) << 16;
                                    sR = ((LONG)vR) << 16;
                                }

                                /* Smooth 5 ms per-sample linear volume/mute ramp */
                                LONG cg = g_Eng.CurGainQ13;
                                if (cg < targetGain) {
                                    cg += AUD_RAMP_STEP_Q13;
                                    if (cg > targetGain) cg = targetGain;
                                } else if (cg > targetGain) {
                                    cg -= AUD_RAMP_STEP_Q13;
                                    if (cg < targetGain) cg = targetGain;
                                }
                                g_Eng.CurGainQ13 = cg;

                                /* 2 ms startup linear fade-in */
                                LONGLONG effGain = (LONGLONG)cg;
                                if (g_Eng.FadeInRem > 0u) {
                                    ULONG stepIdx = AUD_FADE_FRAMES - g_Eng.FadeInRem;
                                    effGain = (effGain * (LONGLONG)stepIdx) / (LONGLONG)AUD_FADE_FRAMES;
                                    g_Eng.FadeInRem--;
                                }

                                /* Apply Q13 unity volume (>> 13 = 0 dBFS max!), 82 Hz sub-bass blocker, & C1 soft limiter */
                                LONGLONG oL = DcBlockSample(0, ((LONGLONG)sL * effGain) >> 13);
                                LONGLONG oR = DcBlockSample(1, ((LONGLONG)sR * effGain) >> 13);
                                LONG limL = SoftLimitSample(oL);
                                LONG limR = SoftLimitSample(oR);
                                dst0[i] = limL;    /* Slot 0 -> 0x34 Top-Left  (+L) */
                                dst1[i] = limR;    /* Slot 1 -> 0x35 Bottom    (+R) */
                                dst2[i] = -limL;   /* Slot 2 -> 0x36 Top-Right (-L, 180-deg PCB polarity corrected!) */
                                dst3[i] = 0;       /* Slot 3 -> unused */
                                g_Eng.LastOut[0] = limL;
                                g_Eng.LastOut[1] = limR;
                            }
                        }
                        g_Eng.SubBytes += (ULONGLONG)srcBytes;
                        haveBuf = TRUE;
                    }
                    KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);

                    if (!haveBuf) break;
                    if (SubmitPeriod(hCk, subReq, &slot, &rsp)) {
                        inFlight = rsp.InFlight;
                    } else {
                        break;
                    }
                }
            }
            SleepMs(1);
        } else {
            if (hiResTimer) {
                ExSetTimerResolution(10000u, FALSE);
                hiResTimer = FALSE;
            }
            if (InterlockedCompareExchange(&g_Eng.PowerD3, 0, 0) != 0 &&
                InterlockedCompareExchange(&g_Eng.PowerDirty, 0, 0) == 0) {
                /* Parked in D3 / Modern Standby: zero periodic timer wakeups until D0 resume or unload */
                KeWaitForSingleObject(&g_Eng.WakeEvent, Executive, KernelMode, FALSE, NULL);
            } else {
                LARGE_INTEGER to;
                to.QuadPart = -500000LL; /* 50 ms idle poll while D0 */
                KeWaitForSingleObject(&g_Eng.WakeEvent, Executive, KernelMode, FALSE, &to);
            }
            KeClearEvent(&g_Eng.WakeEvent);
        }
    }

    if (hiResTimer) ExSetTimerResolution(10000u, FALSE);
    if (subReq) ExFreePoolWithTag(subReq, 'duAO');
    if (hCk) ZwClose(hCk);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* Placement new for kernel C++ without CRT */
void* __cdecl operator new(size_t, void* p) noexcept { return p; }

/* ============================================================================
 * TOPOLOGY MINIPORT (Speakers + Volume + Mute)
 * ============================================================================ */
static NTSTATUS TopoPropVolume(PPCPROPERTY_REQUEST Req) {
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (Req->ValueSize < sizeof(KSPROPERTY_DESCRIPTION) + sizeof(KSPROPERTY_MEMBERSHEADER) + sizeof(KSPROPERTY_STEPPING_LONG)) {
            if (Req->ValueSize >= sizeof(ULONG)) {
                *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
                Req->ValueSize = sizeof(ULONG);
                return STATUS_SUCCESS;
            }
            Req->ValueSize = sizeof(KSPROPERTY_DESCRIPTION) + sizeof(KSPROPERTY_MEMBERSHEADER) + sizeof(KSPROPERTY_STEPPING_LONG);
            return STATUS_BUFFER_TOO_SMALL;
        }
        PKSPROPERTY_DESCRIPTION desc = (PKSPROPERTY_DESCRIPTION)Req->Value;
        RtlZeroMemory(desc, sizeof(KSPROPERTY_DESCRIPTION) + sizeof(KSPROPERTY_MEMBERSHEADER) + sizeof(KSPROPERTY_STEPPING_LONG));
        desc->AccessFlags = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
        desc->DescriptionSize = sizeof(KSPROPERTY_DESCRIPTION) + sizeof(KSPROPERTY_MEMBERSHEADER) + sizeof(KSPROPERTY_STEPPING_LONG);
        desc->PropTypeSet.Set = KSPROPTYPESETID_General;
        desc->PropTypeSet.Id = VT_I4;
        desc->MembersListCount = 1;
        PKSPROPERTY_MEMBERSHEADER hdr = (PKSPROPERTY_MEMBERSHEADER)(desc + 1);
        hdr->MembersFlags = KSPROPERTY_MEMBER_STEPPEDRANGES;
        hdr->MembersSize = sizeof(KSPROPERTY_STEPPING_LONG);
        hdr->MembersCount = 1;
        PKSPROPERTY_STEPPING_LONG step = (PKSPROPERTY_STEPPING_LONG)(hdr + 1);
        step->SteppingDelta = 0x00008000;        /* 0.5 dB */
        step->Bounds.SignedMinimum = AUD_VOL_MIN_DB * 65536;
        step->Bounds.SignedMaximum = 0;
        Req->ValueSize = desc->DescriptionSize;
        return STATUS_SUCCESS;
    }
    if (Req->ValueSize < sizeof(LONG)) return STATUS_BUFFER_TOO_SMALL;
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        *(PLONG)Req->Value = g_Eng.VolDb16;
        Req->ValueSize = sizeof(LONG);
        return STATUS_SUCCESS;
    }
    if (Req->Verb & KSPROPERTY_TYPE_SET) {
        LONG v = *(PLONG)Req->Value;
        if (v < AUD_VOL_MIN_DB * 65536) v = AUD_VOL_MIN_DB * 65536;
        if (v > 0) v = 0;
        g_Eng.VolDb16 = v;
        InterlockedExchange(&g_Eng.TargetGainQ13, (LONG)CalcGainQ13(v, g_Eng.Muted));
        KeSetEvent(&g_Eng.WakeEvent, 0, FALSE);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS TopoPropMute(PPCPROPERTY_REQUEST Req) {
    if (Req->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (Req->ValueSize >= sizeof(ULONG)) {
            *(PULONG)Req->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
            Req->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (Req->ValueSize < sizeof(BOOL)) return STATUS_BUFFER_TOO_SMALL;
    if (Req->Verb & KSPROPERTY_TYPE_GET) {
        *(PBOOL)Req->Value = (g_Eng.Muted != 0);
        Req->ValueSize = sizeof(BOOL);
        return STATUS_SUCCESS;
    }
    if (Req->Verb & KSPROPERTY_TYPE_SET) {
        g_Eng.Muted = (*(PBOOL)Req->Value) ? 1 : 0;
        InterlockedExchange(&g_Eng.TargetGainQ13, (LONG)CalcGainQ13(g_Eng.VolDb16, g_Eng.Muted));
        KeSetEvent(&g_Eng.WakeEvent, 0, FALSE);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static KSDATARANGE g_TopoBridgeRange = {
    sizeof(KSDATARANGE), 0, 0, 0,
    STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
    STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
    STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)
};
static PKSDATARANGE g_TopoBridgeRanges[] = { &g_TopoBridgeRange };

static PCPIN_DESCRIPTOR g_TopoPins[] = {
    { 0, 0, 0, NULL, { 0, NULL, 0, NULL, 1, g_TopoBridgeRanges, KSPIN_DATAFLOW_IN,  KSPIN_COMMUNICATION_NONE, &KSCATEGORY_AUDIO,  NULL, 0 } },
    { 0, 0, 0, NULL, { 0, NULL, 0, NULL, 1, g_TopoBridgeRanges, KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_NONE, &KSNODETYPE_SPEAKER, NULL, 0 } }
};

static PCPROPERTY_ITEM g_VolProps[] = {
    { &KSPROPSETID_Audio, KSPROPERTY_AUDIO_VOLUMELEVEL, KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT, TopoPropVolume }
};
static PCAUTOMATION_TABLE g_VolAuto = {
    sizeof(PCPROPERTY_ITEM), 1, g_VolProps, 0, 0, NULL, 0, 0, NULL, 0
};
static PCPROPERTY_ITEM g_MuteProps[] = {
    { &KSPROPSETID_Audio, KSPROPERTY_AUDIO_MUTE, KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT, TopoPropMute }
};
static PCAUTOMATION_TABLE g_MuteAuto = {
    sizeof(PCPROPERTY_ITEM), 1, g_MuteProps, 0, 0, NULL, 0, 0, NULL, 0
};

static PCNODE_DESCRIPTOR g_TopoNodes[] = {
    { 0, &g_VolAuto,  &KSNODETYPE_VOLUME, NULL },
    { 0, &g_MuteAuto, &KSNODETYPE_MUTE,   NULL }
};

static PCCONNECTION_DESCRIPTOR g_TopoConns[] = {
    { PCFILTER_NODE, 0, 0, 1 },
    { 0, 0, 1, 1 },
    { 1, 0, PCFILTER_NODE, 1 }
};

static GUID g_TopoCats[] = { STATICGUIDOF(KSCATEGORY_AUDIO), STATICGUIDOF(KSCATEGORY_TOPOLOGY) };

static PCFILTER_DESCRIPTOR g_TopoFilter = {
    0, NULL,
    sizeof(PCPIN_DESCRIPTOR), 2, g_TopoPins,
    sizeof(PCNODE_DESCRIPTOR), 2, g_TopoNodes,
    3, g_TopoConns,
    2, g_TopoCats
};

class COpenTopoMiniport : public IMiniportTopology {
    LONG m_Ref;
public:
    COpenTopoMiniport() : m_Ref(1) {}
    STDMETHODIMP QueryInterface(REFIID iid, PVOID *ppv) override {
        if (!ppv) return STATUS_INVALID_PARAMETER;
        if (IsEqualGUIDAligned(iid, IID_IUnknown) || IsEqualGUIDAligned(iid, IID_IMiniport) || IsEqualGUIDAligned(iid, IID_IMiniportTopology)) {
            *ppv = (IMiniportTopology*)this;
            AddRef();
            return STATUS_SUCCESS;
        }
        *ppv = NULL;
        return STATUS_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_Ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = (ULONG)InterlockedDecrement(&m_Ref);
        if (r == 0) ExFreePoolWithTag(this, 'poTO');
        return r;
    }
    STDMETHODIMP GetDescription(PPCFILTER_DESCRIPTOR *Desc) override { *Desc = &g_TopoFilter; return STATUS_SUCCESS; }
    STDMETHODIMP DataRangeIntersection(ULONG, PKSDATARANGE, PKSDATARANGE, ULONG, PVOID, PULONG) override { return STATUS_NOT_IMPLEMENTED; }
    STDMETHODIMP Init(PUNKNOWN, PRESOURCELIST, PPORTTOPOLOGY) override { return STATUS_SUCCESS; }
};

/* ============================================================================
 * WAVERT STREAM + MINIPORT (48 kHz 16/32-bit Stereo PCM)
 * ============================================================================ */
static KSDATARANGE_AUDIO g_WavePcmRange16 = {
    {
        sizeof(KSDATARANGE_AUDIO), 0, 0, 0,
        STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
        STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)
    },
    2, 16, 16, 48000, 48000
};
static KSDATARANGE_AUDIO g_WavePcmRange32 = {
    {
        sizeof(KSDATARANGE_AUDIO), 0, 0, 0,
        STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
        STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)
    },
    2, 32, 32, 48000, 48000
};
static PKSDATARANGE g_WaveHostRanges[] = { (PKSDATARANGE)&g_WavePcmRange16, (PKSDATARANGE)&g_WavePcmRange32 };

static PCPIN_DESCRIPTOR g_WavePins[] = {
    { 1, 1, 0, NULL, { 0, NULL, 0, NULL, 2, g_WaveHostRanges,   KSPIN_DATAFLOW_IN,  KSPIN_COMMUNICATION_SINK, &KSCATEGORY_AUDIO, NULL, 0 } },
    { 0, 0, 0, NULL, { 0, NULL, 0, NULL, 1, g_TopoBridgeRanges, KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_NONE, &KSCATEGORY_AUDIO, NULL, 0 } }
};
static PCNODE_DESCRIPTOR g_WaveNodes[] = {
    { 0, NULL, &KSNODETYPE_DAC, NULL }
};
static PCCONNECTION_DESCRIPTOR g_WaveConns[] = {
    { PCFILTER_NODE, 0, 0, 1 },
    { 0, 0, PCFILTER_NODE, 1 }
};
static GUID g_WaveCats[] = { STATICGUIDOF(KSCATEGORY_AUDIO), STATICGUIDOF(KSCATEGORY_RENDER), STATICGUIDOF(KSCATEGORY_REALTIME) };

static PCFILTER_DESCRIPTOR g_WaveFilter = {
    0, NULL,
    sizeof(PCPIN_DESCRIPTOR), 2, g_WavePins,
    sizeof(PCNODE_DESCRIPTOR), 1, g_WaveNodes,
    2, g_WaveConns,
    3, g_WaveCats
};

class COpenWaveStream : public IMiniportWaveRTStreamNotification {
    LONG               m_Ref;
    PPORTWAVERTSTREAM  m_PortStream;
    PUCHAR             m_BufVA;
    ULONG              m_BufSize;
    PMDL               m_Mdl;
public:
    COpenWaveStream(PPORTWAVERTSTREAM PortStream)
        : m_Ref(1), m_PortStream(PortStream), m_BufVA(NULL), m_BufSize(0), m_Mdl(NULL) {
        if (m_PortStream) m_PortStream->AddRef();
    }
    STDMETHODIMP QueryInterface(REFIID iid, PVOID *ppv) override {
        if (!ppv) return STATUS_INVALID_PARAMETER;
        if (IsEqualGUIDAligned(iid, IID_IUnknown) ||
            IsEqualGUIDAligned(iid, IID_IMiniportWaveRTStream) ||
            IsEqualGUIDAligned(iid, IID_IMiniportWaveRTStreamNotification)) {
            *ppv = (IMiniportWaveRTStreamNotification*)this;
            AddRef();
            return STATUS_SUCCESS;
        }
        *ppv = NULL;
        return STATUS_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_Ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = (ULONG)InterlockedDecrement(&m_Ref);
        if (r == 0) {
            if (g_Eng.NotifTimer) ExCancelTimer(g_Eng.NotifTimer, NULL);
            KIRQL oldIrql;
            KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
            if (g_Eng.Running) { g_Eng.Running = 0; g_Eng.DrainRequested = 1; }
            if (g_Eng.RingVA == m_BufVA) {
                g_Eng.RingVA = NULL;
                g_Eng.RingSize = 0;
                g_Eng.NotifEventCount = 0;
                RtlZeroMemory(g_Eng.NotifEvents, sizeof(g_Eng.NotifEvents));
            }
            KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
            KeSetEvent(&g_Eng.WakeEvent, 0, FALSE);
            if (m_PortStream) { m_PortStream->Release(); m_PortStream = NULL; }
            ExFreePoolWithTag(this, 'tsWO');
        }
        return r;
    }
    STDMETHODIMP SetFormat(PKSDATAFORMAT Format) override {
        if (Format && Format->FormatSize >= sizeof(KSDATAFORMAT_WAVEFORMATEX)) {
            PKSDATAFORMAT_WAVEFORMATEX wf = (PKSDATAFORMAT_WAVEFORMATEX)Format;
            ULONG bps = wf->WaveFormatEx.wBitsPerSample;
            if (bps == 16u || bps == 32u) {
                KIRQL oldIrql;
                KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
                g_Eng.BitsPerSample = bps;
                KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
            }
        }
        return STATUS_SUCCESS;
    }
    STDMETHODIMP SetState(KSSTATE State) override {
        if (State == KSSTATE_RUN) {
            KIRQL oldIrql;
            BOOLEAN startTimer = FALSE;
            KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
            if (!g_Eng.Running) {
                if (g_Eng.StopResetPos) {
                    g_Eng.PlayBytes = 0;
                    g_Eng.SubBytes = 0;
                    g_Eng.BasePlayBytes = 0;
                    g_Eng.StopResetPos = 0;
                }
                g_Eng.BaseQpc = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
                g_Eng.BasePlayBytes = g_Eng.PlayBytes;
                g_Eng.FadeInRem = AUD_FADE_FRAMES;
                g_Eng.DrainRequested = 0;
                g_Eng.Running = 1;
                InterlockedIncrement(&g_Eng.RunSeq);
                startTimer = TRUE;
            }
            KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
            if (startTimer && g_Eng.NotifTimer) {
                EXT_SET_PARAMETERS params;
                ExInitializeSetTimerParameters(&params);
                params.NoWakeTolerance = 0;
                ExSetTimer(g_Eng.NotifTimer, -10000LL, 10000LL, &params); /* 1.0 ms high-res periodic */
            }
            KeSetEvent(&g_Eng.WakeEvent, 0, FALSE);
        } else {
            if (g_Eng.NotifTimer) ExCancelTimer(g_Eng.NotifTimer, NULL);
            KIRQL oldIrql;
            KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
            BOOLEAN wasRunning = (g_Eng.Running != 0);
            g_Eng.Running = 0;
            if (wasRunning) {
                g_Eng.DrainRequested = 1;
            }
            if (State == KSSTATE_STOP) {
                g_Eng.StopResetPos = 1;
                g_Eng.PlayBytes = 0;
                g_Eng.SubBytes = 0;
                g_Eng.BasePlayBytes = 0;
            }
            KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
            KeSetEvent(&g_Eng.WakeEvent, 0, FALSE);
        }
        return STATUS_SUCCESS;
    }
    STDMETHODIMP GetPosition(PKSAUDIO_POSITION Pos) override {
        if (!Pos) return STATUS_INVALID_PARAMETER;
        KIRQL oldIrql;
        KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
        if (g_Eng.Running && g_Eng.RingSize > 0) {
            UpdatePlayCursorLocked((ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart);
        }
        ULONG sz = g_Eng.RingSize;
        ULONG playOff  = (sz > 0) ? (ULONG)(g_Eng.PlayBytes % sz) : 0;
        ULONG writeOff = (sz > 0) ? (ULONG)(g_Eng.SubBytes  % sz) : 0;
        KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
        Pos->PlayOffset  = playOff;
        Pos->WriteOffset = writeOff;
        return STATUS_SUCCESS;
    }
    STDMETHODIMP AllocateAudioBuffer(ULONG ReqSize, PMDL *Mdl, ULONG *ActualSize, ULONG *Offset, MEMORY_CACHING_TYPE *CacheType) override {
        return AllocateBufferWithNotification(0, ReqSize, Mdl, ActualSize, Offset, CacheType);
    }
    STDMETHODIMP AllocateBufferWithNotification(ULONG NotifCount, ULONG ReqSize, PMDL *Mdl, ULONG *ActualSize, ULONG *Offset, MEMORY_CACHING_TYPE *CacheType) override {
        if (!Mdl || !ActualSize || !Offset || !CacheType || !m_PortStream) return STATUS_INVALID_PARAMETER;
        ULONG frameBytes = (g_Eng.BitsPerSample == 16u) ? 4u : 8u;
        ULONG align = (NotifCount > 1u) ? (frameBytes * NotifCount) : frameBytes;
        ULONG sz = (ReqSize / align) * align;
        if (sz < align) sz = align;
        ULONG maxSz = 48u * frameBytes * 200u; /* Up to 200 ms */
        if (sz > maxSz) sz = (maxSz / align) * align;

        PHYSICAL_ADDRESS highAddr;
        highAddr.QuadPart = 0xFFFFFFFFFFFFFFFFULL;
        PMDL mdl = m_PortStream->AllocatePagesForMdl(highAddr, sz);
        if (!mdl) return STATUS_INSUFFICIENT_RESOURCES;
        PUCHAR va = (PUCHAR)m_PortStream->MapAllocatedPages(mdl, MmCached);
        if (!va) {
            m_PortStream->FreePagesFromMdl(mdl);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(va, sz);

        m_BufVA = va; m_BufSize = sz; m_Mdl = mdl;
        KIRQL oldIrql;
        KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
        g_Eng.RingVA = va;
        g_Eng.RingSize = sz;
        g_Eng.PlayBytes = 0;
        g_Eng.SubBytes = 0;
        g_Eng.BasePlayBytes = 0;
        g_Eng.NotifCount = NotifCount;
        KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);

        *Mdl = mdl; *ActualSize = sz; *Offset = 0; *CacheType = MmCached;
        return STATUS_SUCCESS;
    }
    STDMETHODIMP_(VOID) FreeAudioBuffer(PMDL Mdl, ULONG Size) override {
        UNREFERENCED_PARAMETER(Size);
        if (g_Eng.NotifTimer) ExCancelTimer(g_Eng.NotifTimer, NULL);
        KIRQL oldIrql;
        KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
        if (g_Eng.Running) { g_Eng.Running = 0; g_Eng.DrainRequested = 1; }
        if (g_Eng.RingVA == m_BufVA) {
            g_Eng.RingVA = NULL;
            g_Eng.RingSize = 0;
            g_Eng.NotifEventCount = 0;
            RtlZeroMemory(g_Eng.NotifEvents, sizeof(g_Eng.NotifEvents));
        }
        KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
        KeSetEvent(&g_Eng.WakeEvent, 0, FALSE);
        if (m_PortStream) {
            if (m_BufVA && Mdl) m_PortStream->UnmapAllocatedPages(m_BufVA, Mdl);
            if (Mdl) m_PortStream->FreePagesFromMdl(Mdl);
        }
        m_BufVA = NULL; m_Mdl = NULL; m_BufSize = 0;
    }
    STDMETHODIMP_(VOID) FreeBufferWithNotification(PMDL Mdl, ULONG Size) override { FreeAudioBuffer(Mdl, Size); }
    STDMETHODIMP_(VOID) GetHWLatency(PKSRTAUDIO_HWLATENCY Lat) override {
        if (Lat) {
            ULONG bps = (g_Eng.BitsPerSample == 16u) ? 16u : 32u;
            ULONG srcPeriodBytes = AUD_PERIOD_FRAMES * ((bps == 16u) ? 4u : 8u);
            ULONG targetInFlight = ComputeTargetInFlight(g_Eng.RingSize, bps);
            Lat->FifoSize = targetInFlight * srcPeriodBytes;
            Lat->ChipsetDelay = 10;
            Lat->CodecDelay = 10;
        }
    }
    STDMETHODIMP GetPositionRegister(PKSRTAUDIO_HWREGISTER) override { return STATUS_NOT_SUPPORTED; }
    STDMETHODIMP GetClockRegister(PKSRTAUDIO_HWREGISTER) override { return STATUS_NOT_SUPPORTED; }
    STDMETHODIMP RegisterNotificationEvent(PKEVENT Ev) override {
        if (!Ev) return STATUS_INVALID_PARAMETER;
        KIRQL oldIrql;
        NTSTATUS st = STATUS_INSUFFICIENT_RESOURCES;
        KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
        for (ULONG i = 0; i < g_Eng.NotifEventCount; i++) {
            if (g_Eng.NotifEvents[i] == Ev) { st = STATUS_SUCCESS; break; }
        }
        if (st != STATUS_SUCCESS && g_Eng.NotifEventCount < AUD_MAX_NOTIF_EVENTS) {
            g_Eng.NotifEvents[g_Eng.NotifEventCount++] = Ev;
            st = STATUS_SUCCESS;
        }
        KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
        return st;
    }
    STDMETHODIMP UnregisterNotificationEvent(PKEVENT Ev) override {
        if (!Ev) return STATUS_INVALID_PARAMETER;
        KIRQL oldIrql;
        KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
        for (ULONG i = 0; i < g_Eng.NotifEventCount; i++) {
            if (g_Eng.NotifEvents[i] == Ev) {
                for (ULONG j = i; j + 1u < g_Eng.NotifEventCount; j++) {
                    g_Eng.NotifEvents[j] = g_Eng.NotifEvents[j + 1u];
                }
                g_Eng.NotifEvents[--g_Eng.NotifEventCount] = NULL;
                break;
            }
        }
        KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
        return STATUS_SUCCESS;
    }
};

class COpenWaveMiniport : public IMiniportWaveRT, public IPowerNotify {
    LONG m_Ref;
public:
    COpenWaveMiniport() : m_Ref(1) {}
    STDMETHODIMP QueryInterface(REFIID iid, PVOID *ppv) override {
        if (!ppv) return STATUS_INVALID_PARAMETER;
        if (IsEqualGUIDAligned(iid, IID_IUnknown) || IsEqualGUIDAligned(iid, IID_IMiniport) || IsEqualGUIDAligned(iid, IID_IMiniportWaveRT)) {
            *ppv = (IMiniportWaveRT*)this;
            AddRef();
            return STATUS_SUCCESS;
        }
        if (IsEqualGUIDAligned(iid, IID_IPowerNotify)) {
            *ppv = (IPowerNotify*)this;
            AddRef();
            return STATUS_SUCCESS;
        }
        *ppv = NULL;
        return STATUS_NOINTERFACE;
    }
    STDMETHODIMP_(VOID) PowerChangeNotify(POWER_STATE NewState) override {
        LONG d3 = (NewState.DeviceState != PowerDeviceD0) ? 1 : 0;
        if (d3) {
            if (g_Eng.NotifTimer) ExCancelTimer(g_Eng.NotifTimer, NULL);
            g_Eng.Running = 0;
        }
        KeClearEvent(&g_Eng.PowerDoneEvent);
        InterlockedExchange(&g_Eng.PowerD3, d3);
        InterlockedExchange(&g_Eng.PowerDirty, 1);
        KeSetEvent(&g_Eng.WakeEvent, 0, FALSE);
        if (d3 && g_Eng.HwReady && KeGetCurrentIrql() == PASSIVE_LEVEL) {
            /* Wait bounded 500 ms so TFA9873 PWDN finishes cleanly before system enters Modern Standby */
            LARGE_INTEGER wt;
            wt.QuadPart = -5000000LL;
            KeWaitForSingleObject(&g_Eng.PowerDoneEvent, Executive, KernelMode, FALSE, &wt);
        }
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_Ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = (ULONG)InterlockedDecrement(&m_Ref);
        if (r == 0) ExFreePoolWithTag(this, 'mwAO');
        return r;
    }
    STDMETHODIMP GetDescription(PPCFILTER_DESCRIPTOR *Desc) override { *Desc = &g_WaveFilter; return STATUS_SUCCESS; }
    STDMETHODIMP DataRangeIntersection(ULONG, PKSDATARANGE, PKSDATARANGE, ULONG, PVOID, PULONG) override {
        return STATUS_NOT_IMPLEMENTED;
    }
    STDMETHODIMP Init(PUNKNOWN, PRESOURCELIST, PPORTWAVERT) override { return STATUS_SUCCESS; }
    STDMETHODIMP NewStream(PMINIPORTWAVERTSTREAM *Stream, PPORTWAVERTSTREAM PortStream, ULONG, BOOLEAN Capture, PKSDATAFORMAT Format) override {
        if (Capture) return STATUS_NOT_SUPPORTED;
        PVOID mem = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(COpenWaveStream), 'tsWO');
        if (!mem) return STATUS_INSUFFICIENT_RESOURCES;
        COpenWaveStream *st = new(mem) COpenWaveStream(PortStream);
        st->SetFormat(Format);
        *Stream = (PMINIPORTWAVERTSTREAM)st;
        return STATUS_SUCCESS;
    }
    STDMETHODIMP GetDeviceDescription(PDEVICE_DESCRIPTION Desc) override {
        if (!Desc) return STATUS_INVALID_PARAMETER;
        RtlZeroMemory(Desc, sizeof(*Desc));
        Desc->Version = DEVICE_DESCRIPTION_VERSION;
        Desc->Master = TRUE;
        Desc->ScatterGather = TRUE;
        Desc->Dma32BitAddresses = TRUE;
        Desc->InterfaceType = Internal;
        Desc->MaximumLength = 48u * 8u * 200u;
        return STATUS_SUCCESS;
    }
};

/* ============================================================================
 * PORTCLS ADAPTER ENTRYPOINTS
 * ============================================================================ */
static NTSTATUS StartDevice(PDEVICE_OBJECT DevObj, PIRP Irp, PRESOURCELIST ResList) {
    NTSTATUS st;
    PPORT portWave = NULL, portTopo = NULL;

    if (!g_Eng.ThreadHandle) {
        LARGE_INTEGER freq;
        RtlZeroMemory(&g_Eng, sizeof(g_Eng));
        KeInitializeSpinLock(&g_Eng.StreamLock);
        KeInitializeEvent(&g_Eng.WakeEvent, NotificationEvent, FALSE);
        KeInitializeEvent(&g_Eng.PowerDoneEvent, NotificationEvent, TRUE);
        KeQueryPerformanceCounter(&freq);
        g_Eng.QpcFreq = (ULONGLONG)freq.QuadPart;
        g_Eng.VolDb16 = -16 * 65536; /* -16 dB comfortable startup volume (~45%) */
        g_Eng.TargetGainQ13 = (LONG)CalcGainQ13(g_Eng.VolDb16, 0);
        g_Eng.CurGainQ13 = g_Eng.TargetGainQ13;
        g_Eng.BitsPerSample = 16;
        g_Eng.NotifTimer = ExAllocateTimer(NotifTimerCallback, NULL, EX_TIMER_HIGH_RESOLUTION);
        if (NT_SUCCESS(PsCreateSystemThread(&g_Eng.ThreadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL, OpenAudioWorker, NULL))) {
            ObReferenceObjectByHandle(g_Eng.ThreadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID*)&g_Eng.ThreadObject, NULL);
        }
    }

    /* 1. WaveRT subdevice */
    st = PcNewPort(&portWave, CLSID_PortWaveRT);
    if (!NT_SUCCESS(st)) return st;
    PVOID mwMem = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(COpenWaveMiniport), 'mwAO');
    if (!mwMem) { portWave->Release(); return STATUS_INSUFFICIENT_RESOURCES; }
    COpenWaveMiniport *miniWave = new(mwMem) COpenWaveMiniport();
    st = portWave->Init(DevObj, Irp, (PUNKNOWN)(IMiniportWaveRT*)miniWave, NULL, ResList);
    miniWave->Release();
    if (!NT_SUCCESS(st)) { portWave->Release(); return st; }
    st = PcRegisterSubdevice(DevObj, (PWSTR)L"WaveSpeaker", portWave);
    if (!NT_SUCCESS(st)) { portWave->Release(); return st; }

    /* 2. Topology subdevice */
    st = PcNewPort(&portTopo, CLSID_PortTopology);
    if (!NT_SUCCESS(st)) { portWave->Release(); return st; }
    PVOID mtMem = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(COpenTopoMiniport), 'poTO');
    if (!mtMem) { portTopo->Release(); portWave->Release(); return STATUS_INSUFFICIENT_RESOURCES; }
    COpenTopoMiniport *miniTopo = new(mtMem) COpenTopoMiniport();
    st = portTopo->Init(DevObj, Irp, (PUNKNOWN)(IMiniportTopology*)miniTopo, NULL, ResList);
    miniTopo->Release();
    if (!NT_SUCCESS(st)) { portTopo->Release(); portWave->Release(); return st; }
    st = PcRegisterSubdevice(DevObj, (PWSTR)L"TopologySpeaker", portTopo);
    if (!NT_SUCCESS(st)) { portTopo->Release(); portWave->Release(); return st; }

    /* 3. Connect WaveSpeaker Bridge Out (pin 1) -> TopologySpeaker Bridge In (pin 0) */
    st = PcRegisterPhysicalConnection(DevObj, portWave, 1, portTopo, 0);
    portTopo->Release();
    portWave->Release();
    return st;
}

static NTSTATUS AddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject) {
    return PcAddAdapterDevice(DriverObject, PhysicalDeviceObject, StartDevice, 2, 0);
}

static PDRIVER_UNLOAD g_PcUnload = NULL;

static VOID OpenAudioUnload(PDRIVER_OBJECT DriverObject) {
    if (g_Eng.NotifTimer) {
        ExDeleteTimer(g_Eng.NotifTimer, TRUE, TRUE, NULL);
        g_Eng.NotifTimer = NULL;
    }
    if (g_Eng.ThreadHandle) {
        g_Eng.StopThread = 1;
        g_Eng.Running = 0;
        KeSetEvent(&g_Eng.WakeEvent, 0, FALSE);
        if (g_Eng.ThreadObject) {
            KeWaitForSingleObject(g_Eng.ThreadObject, Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(g_Eng.ThreadObject);
            g_Eng.ThreadObject = NULL;
        }
        ZwClose(g_Eng.ThreadHandle);
        g_Eng.ThreadHandle = NULL;
    }
    if (g_PcUnload) g_PcUnload(DriverObject);
}

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPathName) {
    NTSTATUS st = PcInitializeAdapterDriver(DriverObject, RegistryPathName, AddDevice);
    if (NT_SUCCESS(st)) {
        g_PcUnload = DriverObject->DriverUnload;
        DriverObject->DriverUnload = OpenAudioUnload;
    }
    return st;
}
