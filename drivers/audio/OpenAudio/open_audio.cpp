/*
 * OpenAudio.sys — Windows 11 ARM64 PortCls WaveRT + Topology Speaker Audio Driver
 * for OnePlus Open (Qualcomm SM8550 AudioReach SPF + 3x NXP TFA9873 Amplifiers).
 *
 * Bridges Windows Audiosrv / WASAPI ("Speakers (OnePlus Open)", 48 kHz 32-bit stereo)
 * to OpenChargerKeeper (\Device\OpenChargerKeeper) over AudioReach GLINK + SMMU S1/S2.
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

#define AUD_PERIOD_BYTES       1920u  /* 5 ms @ 48000 Hz, 32-bit stereo (240 frames * 8 bytes = 5x 1ms deinterleaved blocks) */
#define AUD_RING_SLOTS         8u     /* 8 * 4096 = 32 KB in lower half of FrpcBuf */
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

/* ---- Global hardware / streaming state (single-threaded worker owns CK handle) ---- */
typedef struct {
    volatile LONG  Running;
    volatile LONG  StopThread;
    volatile LONG  GainQ13;       /* 0x0000 .. 0x2000 (Q13 linear gain) */
    volatile LONG  GainDirty;
    volatile LONG  VolDb16;       /* 1/65536 dB (-96*65536 .. 0) */
    volatile LONG  Muted;
    volatile LONG  PowerD3;       /* 0=D0 active, 1=D3 sleep (TFA9873 PWDN=1) */
    volatile LONG  PowerDirty;

    KSPIN_LOCK     StreamLock;
    PUCHAR         RingVA;
    ULONG          RingSize;
    ULONG          BitsPerSample;
    volatile ULONG PlayPos;
    ULONG          NotifCount;
    PKEVENT        NotifEvent;

    HANDLE         ThreadHandle;
    PETHREAD       ThreadObject;
    KEVENT         WakeEvent;
    BOOLEAN        HwReady;
    ULONG          MapHandle;
    ULONG          TokenSeq;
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
    if (muted || volDb16 <= (-96 * 65536)) return 0;
    if (volDb16 >= 0) return 0x2000u;
    ULONG atten = (ULONG)(-volDb16);           /* 0 .. 96*65536 */
    ULONG idx = atten / (3u * 65536u);         /* 0 .. 31 */
    if (idx >= 32u) return 0;
    ULONG rem = atten - idx * (3u * 65536u);   /* 0 .. 3*65536 */
    ULONG hi = g_Db3ToQ13[idx];
    ULONG lo = g_Db3ToQ13[idx + 1u];
    ULONG interp = hi - (ULONG)(((ULONGLONG)(hi - lo) * rem) / (3u * 65536u));
    return (interp > 0x2000u) ? 0x2000u : interp;
}

static void SleepMs(ULONG ms) {
    LARGE_INTEGER li;
    li.QuadPart = -10000LL * (LONGLONG)ms;
    KeDelayExecutionThread(KernelMode, FALSE, &li);
}

/* ---- Helpers to talk to \Device\OpenChargerKeeper at PASSIVE_LEVEL ---- */
static NTSTATUS CkIoctl(HANDLE h, ULONG code, PVOID inBuf, ULONG inLen, PVOID outBuf, ULONG outLen, ULONG *retLen) {
    IO_STATUS_BLOCK iosb;
    RtlZeroMemory(&iosb, sizeof(iosb));
    NTSTATUS st = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &iosb, code, inBuf, inLen, outBuf, outLen);
    if (st == STATUS_PENDING) {
        /* Synchronous file handle won't return pending, but guard anyway */
        SleepMs(5);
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
    /* In StreamMode, DATA_BUFFER_DONE_V2 is intercepted, so BASIC_RSP arrives cleanly in AudRxRing */
    SendGpr(h, 1u, 0x01001006u, pay, p);
}

static void LogInitLine(const char *msg, ULONG len) {
    UNICODE_STRING fn = RTL_CONSTANT_STRING(L"\\??\\C:\\OpenG81\\openaudio_init.log");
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
    ULONG smmuSt0 = 99, smmuSt1 = 99, smmuCb0 = 0, smmuSc0 = 0, smmuCb1 = 0, smmuSc1 = 0, hypR0 = 99, hypR1 = 99;
    {
        ULONG sids[2][2] = { { 0x1001u, 0x80u }, { 0x1061u, 0u } };
        UCHAR rsp[256];
        for (int i = 0; i < 2; i++) {
            ULONG req[3] = { 2u, sids[i][0], sids[i][1] };
            RtlZeroMemory(rsp, sizeof(rsp));
            if (!NT_SUCCESS(CkIoctl(h, IOCTL_CK_SMMU_ADSP, req, sizeof(req), rsp, sizeof(rsp), &ret))) return FALSE;
            if (i == 0) {
                RtlCopyMemory(&smmuSt0, rsp + 0, 4);
                RtlCopyMemory(&smmuCb0, rsp + 36, 4);
                RtlCopyMemory(&smmuSc0, rsp + 52, 4);
            } else {
                RtlCopyMemory(&smmuSt1, rsp + 0, 4);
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

    /* 3. Mux GPIO 121..124 (i2s1/tdm1) + PRM LPASS core + 3.072 MHz SEC_PCM/TDM2 (0x202) */
    TfaCmd(h, 1, 0x34, 0, 0);
    {
        UCHAR pay[32]; ULONG p = 0;
        PHdr(pay, &p, 2u, 0x08001032u, 4u); W32(pay, &p, 1u);
        if (SendGpr(h, 2u, 0x0100100Fu, pay, p) != 0) return FALSE;
    }
    {
        UCHAR pay[48]; ULONG p = 0;
        PHdr(pay, &p, 2u, 0x0800102Cu, 20u);
        W32(pay, &p, 1u); W32(pay, &p, 0x202u); W32(pay, &p, 3072000u); W32(pay, &p, 1u); W32(pay, &p, 0u);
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

    /* Configure matched 48 kHz 32-bit stereo on M_EP and Secondary TDM_SINK (LPAIF=0, INTF=1, 2x32-bit slots, LONG sync) */
    {
        UCHAR pay[64]; ULONG p = 0;
        PHdr(pay, &p, AUD_M_EP, 0x0800100Cu, 32u);
        W32(pay, &p, 1u); W32(pay, &p, 0x09001000u); W32(pay, &p, 20u);
        W32(pay, &p, 48000u); W16(pay, &p, 32); W16(pay, &p, 1); W16(pay, &p, 32); W16(pay, &p, 31); W16(pay, &p, 1); W16(pay, &p, 2);
        pay[p++] = 1; pay[p++] = 2; Pad8(pay, &p);
        stEp = SendGpr(h, AUD_M_EP, 0x01001006u, pay, p);
    }
    {
        UCHAR pay[64]; ULONG p = 0;
        PHdr(pay, &p, AUD_M_I2S, 0x0800101Au, 28u);
        W32(pay, &p, 0u); W32(pay, &p, 1u);            /* lpaif_type=0 (LPAIF), intf_idx=1 (Secondary) */
        W16(pay, &p, 1);  W16(pay, &p, 1);             /* sync_src=INTERNAL, ctrl_data_out_enable=1 */
        W32(pay, &p, 0x3u);                            /* slot_mask: slots 0,1 */
        W16(pay, &p, 2);  W16(pay, &p, 32);            /* nslots_per_frame=2, slot_width=32 */
        W16(pay, &p, 1);  W16(pay, &p, 0); W16(pay, &p, 1); W16(pay, &p, 0); /* LONG sync, no invert, 1-cycle delay */
        Pad8(pay, &p);
        stI2s = SendGpr(h, 1u, 0x01001006u, pay, p);
    }
    {
        UCHAR pay[32]; ULONG p = 0;
        PHdr(pay, &p, AUD_M_I2S, 0x08001017u, 12u); W32(pay, &p, 48000u); W16(pay, &p, 32); W16(pay, &p, 2); W32(pay, &p, 1u); Pad8(pay, &p);
        stHw = SendGpr(h, 1u, 0x01001006u, pay, p);
    }
    {
        UCHAR pay[32]; ULONG p = 0;
        PHdr(pay, &p, AUD_M_I2S, 0x08001018u, 4u); W32(pay, &p, 1u); Pad8(pay, &p);
        stFs = SendGpr(h, 1u, 0x01001006u, pay, p);
    }
    SendGain(h, 0x2000u); /* Keep ADSP MODULE_ID_GAIN in 0 dB unity passthrough; volume/mute is applied cleanly in OpenAudioWorker */
    {
        UCHAR sg[32]; ULONG p = 0;
        PHdr(sg, &p, 1u, 0x08001005u, 12u); W32(sg, &p, 2u); W32(sg, &p, AUD_SG1); W32(sg, &p, AUD_SG2); Pad8(sg, &p);
        stPrep = SendGpr(h, 1u, 0x01001001u, sg, p);
        if (stPrep != 0) return FALSE;
        stStart = SendGpr(h, 1u, 0x01001002u, sg, p);
        if (stStart != 0) return FALSE;
        /* Re-vote PRM clock 0x202 with TDM_SINK active (verified audible lock sequence) */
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
            W32(pay, &q, 1u); W32(pay, &q, 0x202u); W32(pay, &q, 3072000u); W32(pay, &q, 1u); W32(pay, &q, 0u);
            SendGpr(h, 2u, 0x0100100Fu, pay, q);
        }
        stPrep = SendGpr(h, 1u, 0x01001001u, sg, p);
        if (stPrep != 0) return FALSE;
        stStart = SendGpr(h, 1u, 0x01001002u, sg, p);
        if (stStart != 0) return FALSE;
    }

    /* 5. Power on all 3 NXP TFA9873 amplifiers (0x34, 0x35, 0x36) keeping reset TDM defaults */
    {
        ULONG addrs[3] = { 0x34u, 0x35u, 0x36u };
        for (int idx = 0; idx < 3; idx++) {
            ULONG a = addrs[idx];
            TfaCmd(h, 3, a, 0x0F, 0x5A6B);
            ULONG fb = TfaCmd(h, 2, a, 0xFB, 0);
            TfaCmd(h, 3, a, 0xA0, fb ^ 0x5Au);
            TfaCmd(h, 3, a, 0x02, 0x0628);
            TfaCmd(h, 3, a, 0x61, 0x0183);
            TfaCmd(h, 3, a, 0x63, 0x005A);
            TfaCmd(h, 3, a, 0x6F, 0x0082);
            TfaCmd(h, 3, a, 0x70, 0xA3EB);
            TfaCmd(h, 3, a, 0x71, 0x107E);
            TfaCmd(h, 3, a, 0x73, 0x0187);
            TfaCmd(h, 3, a, 0x83, 0x071C);
            TfaCmd(h, 3, a, 0x85, 0x0380);
            TfaCmd(h, 3, a, 0xD5, 0x004D);
            TfaCmd(h, 3, a, 0x01, 0x8004);
            /* 0x34 + 0x36 deliver 1.4% THD stereo; keep 0x35 in PWDN (0x4289) as it exhibits 109% 2x-harmonic distortion without NXP DSP calibration */
            TfaCmd(h, 3, a, 0x00, (a == 0x35u) ? 0x4289u : 0x4288u);
        }
        SleepMs(150);
    }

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
        if (g_Eng.MapHandle == 0) g_Eng.MapHandle = 0xB0C4A2C8u; /* already mapped from prior hot-reload */
    }

    /* 7. Prime AudioReach LPAIF DMA with 1x 100ms (38400 B) silent buffer BEFORE StreamMode, then enable StreamMode */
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
        /* Now enable StreamMode in OpenChargerKeeper */
        ULONG req[5] = { 1u, 0u, 0u, g_Eng.MapHandle, AUD_M_EP };
        CK_AUDIO_SUBMIT_RSP rsp;
        RtlZeroMemory(&rsp, sizeof(rsp));
        CkIoctl(h, IOCTL_CK_AUDIO_SUBMIT, req, sizeof(req), &rsp, sizeof(rsp), &ret);
    }
    {
        char line[128];
        RtlCopyMemory(line, "V24 C=00000000 Y=00000000 G=00000000 R=00000000 X=00000000 M=00000000\r\n", 71);
        Hex32(line + 6,  ((smmuCb0 & 0xFFu) << 24) | ((smmuSc0 & 0xFFu) << 16) | ((smmuCb1 & 0xFFu) << 8) | (smmuSc1 & 0xFFu));
        Hex32(line + 17, ((hypR0 & 0xFFFFu) << 16) | (hypR1 & 0xFFFFu));
        Hex32(line + 28, ((stEp & 0xFFu) << 24) | ((stI2s & 0xFFu) << 16) | ((stHw & 0xFFu) << 8) | (stFs & 0xFFu));
        Hex32(line + 39, rxOp);
        Hex32(line + 50, rxSt);
        Hex32(line + 61, g_Eng.MapHandle);
        LogInitLine(line, 71);
    }

    g_Eng.HwReady = TRUE;
    return TRUE;
}

static void OpenAudioWorker(PVOID Context) {
    UNREFERENCED_PARAMETER(Context);
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 4);
    SleepMs(8000); /* Let OpenChargerKeeper finish boot GLINK/gauge admission before touching ADSP */

    HANDLE hCk = NULL;
    CK_AUDIO_SUBMIT_REQ *subReq = (CK_AUDIO_SUBMIT_REQ*)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(CK_AUDIO_SUBMIT_REQ), 'duAO');
    ULONG slot = 0;
    BOOLEAN hiResTimer = FALSE;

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

        if (InterlockedExchange(&g_Eng.PowerDirty, 0) != 0) {
            ULONG addrs[3] = { 0x34u, 0x35u, 0x36u };
            for (int idx = 0; idx < 3; idx++) {
                ULONG reg0 = (g_Eng.PowerD3 || addrs[idx] == 0x35u) ? 0x4289u : 0x4288u; /* bit 0 = PWDN, DCA=0 */
                TfaCmd(hCk, 3, addrs[idx], 0x00, reg0);
            }
        }

        if (InterlockedExchange(&g_Eng.GainDirty, 0) != 0) {
            /* Volume/mute is applied in real time per-sample in OpenAudioWorker (ADSP GAIN stays in 0x2000 passthrough) */
        }

        if (g_Eng.Running && subReq) {
            if (!hiResTimer) {
                ExSetTimerResolution(10000u, TRUE); /* 1.0 ms wakeups during playback to prevent 15.6 ms tick underruns */
                hiResTimer = TRUE;
            }
            ULONG ret = 0;
            CK_AUDIO_SUBMIT_RSP rsp;
            ULONG qreq[5] = { 0u, 0u, 0u, g_Eng.MapHandle, AUD_M_EP };
            RtlZeroMemory(&rsp, sizeof(rsp));
            if (NT_SUCCESS(CkIoctl(hCk, IOCTL_CK_AUDIO_SUBMIT, qreq, sizeof(qreq), &rsp, sizeof(rsp), &ret))) {
                ULONG inFlight = rsp.InFlight;
                /* 5 ms ADSP buffers with 3 in flight (15 ms < 20 ms RingVA): zero lapping + 10 ms underrun cushion */
                for (int burst = 0; burst < 3 && inFlight < 3u && g_Eng.Running; burst++) {
                    KIRQL oldIrql;
                    BOOLEAN haveBuf = FALSE;
                    PKEVENT evToSignal = NULL;
                    KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
                    ULONG bps = (g_Eng.BitsPerSample == 16u) ? 16u : 32u;
                    ULONG srcBytes = (bps == 16u) ? (AUD_PERIOD_BYTES / 2u) : AUD_PERIOD_BYTES;
                    if (g_Eng.RingVA && g_Eng.RingSize >= 8u) {
                        ULONG pos = g_Eng.PlayPos % g_Eng.RingSize;
                        /* Apply Q13 Windows volume + 12 dB headroom (>> 15) so 3x TFA9873 speakers stay clean and comfortable */
                        LONG gain = g_Eng.GainQ13;
                        LONG *dst32 = (LONG*)subReq->Pcm;
                        /*
                         * AudioReach WR_SH_MEM_EP consumes 1 ms (48-sample) deinterleaved blocks:
                         *   5 blocks per 5 ms buffer, each block = [L0..L47, R0..R47] (96 int32s = 384 bytes).
                         * Convert Windows interleaved stereo RingVA into 5x 48-sample deinterleaved blocks.
                         */
                        if (bps == 32u) {
                            for (ULONG blk = 0; blk < 5u; blk++) {
                                LONG *dstL = dst32 + blk * 96u;
                                LONG *dstR = dstL + 48u;
                                for (ULONG i = 0; i < 48u; i++) {
                                    ULONG fIdx = blk * 48u + i;
                                    ULONG offL = (pos + fIdx * 8u) % g_Eng.RingSize;
                                    ULONG offR = (offL + 4u) % g_Eng.RingSize;
                                    LONG sL = *(LONG*)(g_Eng.RingVA + offL);
                                    LONG sR = *(LONG*)(g_Eng.RingVA + offR);
                                    dstL[i] = (LONG)(((LONGLONG)sL * (LONGLONG)gain) >> 15);
                                    dstR[i] = (LONG)(((LONGLONG)sR * (LONGLONG)gain) >> 15);
                                }
                            }
                        } else {
                            for (ULONG blk = 0; blk < 5u; blk++) {
                                LONG *dstL = dst32 + blk * 96u;
                                LONG *dstR = dstL + 48u;
                                for (ULONG i = 0; i < 48u; i++) {
                                    ULONG fIdx = blk * 48u + i;
                                    ULONG offL = (pos + fIdx * 4u) % g_Eng.RingSize;
                                    ULONG offR = (offL + 2u) % g_Eng.RingSize;
                                    SHORT vL = *(SHORT*)(g_Eng.RingVA + offL);
                                    SHORT vR = *(SHORT*)(g_Eng.RingVA + offR);
                                    dstL[i] = (LONG)(((LONGLONG)((LONG)vL << 16) * (LONGLONG)gain) >> 15);
                                    dstR[i] = (LONG)(((LONGLONG)((LONG)vR << 16) * (LONGLONG)gain) >> 15);
                                }
                            }
                        }
                        ULONG oldPos = pos;
                        ULONG newPos = (pos + srcBytes) % g_Eng.RingSize;
                        g_Eng.PlayPos = newPos;
                        if (g_Eng.NotifEvent && g_Eng.NotifCount > 0) {
                            ULONG seg = g_Eng.RingSize / g_Eng.NotifCount;
                            if (seg == 0 || srcBytes >= seg || (oldPos / seg) != (newPos / seg) || newPos < oldPos) {
                                evToSignal = g_Eng.NotifEvent;
                            }
                        }
                        haveBuf = TRUE;
                    }
                    KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);

                    if (!haveBuf) {
                        break;
                    } else {
                        subReq->Flags      = 0u;
                        subReq->SlotOffset = (slot & (AUD_RING_SLOTS - 1u)) * 4096u;
                        subReq->ByteLen    = AUD_PERIOD_BYTES;
                        subReq->MapHandle  = g_Eng.MapHandle;
                        subReq->EpPort     = AUD_M_EP;
                        RtlZeroMemory(&rsp, sizeof(rsp));
                        if (NT_SUCCESS(CkIoctl(hCk, IOCTL_CK_AUDIO_SUBMIT, subReq, sizeof(CK_AUDIO_SUBMIT_REQ), &rsp, sizeof(rsp), &ret)) && rsp.Status == 0) {
                            slot++;
                            inFlight = rsp.InFlight;
                            if (evToSignal) KeSetEvent(evToSignal, 0, FALSE);
                        } else {
                            break;
                        }
                    }
                }
            }
            SleepMs(1);
        } else {
            if (hiResTimer) {
                ExSetTimerResolution(10000u, FALSE);
                hiResTimer = FALSE;
            }
            LARGE_INTEGER to;
            to.QuadPart = -500000LL; /* 50 ms */
            KeWaitForSingleObject(&g_Eng.WakeEvent, Executive, KernelMode, FALSE, &to);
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
        step->Bounds.SignedMinimum = -96 * 65536;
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
        if (v < -96 * 65536) v = -96 * 65536;
        if (v > 0) v = 0;
        g_Eng.VolDb16 = v;
        g_Eng.GainQ13 = (LONG)CalcGainQ13(v, g_Eng.Muted);
        g_Eng.GainDirty = 1;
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
        g_Eng.GainQ13 = (LONG)CalcGainQ13(g_Eng.VolDb16, g_Eng.Muted);
        g_Eng.GainDirty = 1;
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
 * WAVERT STREAM + MINIPORT (48 kHz 32-bit Stereo PCM)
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
            KIRQL oldIrql;
            KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
            g_Eng.Running = 0;
            if (g_Eng.RingVA == m_BufVA) { g_Eng.RingVA = NULL; g_Eng.RingSize = 0; g_Eng.NotifEvent = NULL; }
            KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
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
            g_Eng.Running = 1;
            KeSetEvent(&g_Eng.WakeEvent, 0, FALSE);
        } else {
            g_Eng.Running = 0;
            if (State == KSSTATE_STOP) {
                KIRQL oldIrql;
                KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
                g_Eng.PlayPos = 0;
                KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
            }
        }
        return STATUS_SUCCESS;
    }
    STDMETHODIMP GetPosition(PKSAUDIO_POSITION Pos) override {
        if (!Pos) return STATUS_INVALID_PARAMETER;
        KIRQL oldIrql;
        KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
        ULONG p = g_Eng.PlayPos;
        ULONG sz = g_Eng.RingSize;
        KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
        ULONG step = (g_Eng.BitsPerSample == 16u) ? (AUD_PERIOD_BYTES / 2u) : AUD_PERIOD_BYTES;
        Pos->PlayOffset = p;
        Pos->WriteOffset = (sz > 0) ? ((p + step) % sz) : 0;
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
        if (sz > AUD_PERIOD_BYTES * 40u) sz = (AUD_PERIOD_BYTES * 40u / align) * align;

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
        g_Eng.RingVA = va; g_Eng.RingSize = sz; g_Eng.PlayPos = 0; g_Eng.NotifCount = NotifCount;
        KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);

        *Mdl = mdl; *ActualSize = sz; *Offset = 0; *CacheType = MmCached;
        return STATUS_SUCCESS;
    }
    STDMETHODIMP_(VOID) FreeAudioBuffer(PMDL Mdl, ULONG Size) override {
        UNREFERENCED_PARAMETER(Size);
        KIRQL oldIrql;
        KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
        g_Eng.Running = 0;
        if (g_Eng.RingVA == m_BufVA) { g_Eng.RingVA = NULL; g_Eng.RingSize = 0; g_Eng.NotifEvent = NULL; }
        KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
        if (m_PortStream) {
            if (m_BufVA && Mdl) m_PortStream->UnmapAllocatedPages(m_BufVA, Mdl);
            if (Mdl) m_PortStream->FreePagesFromMdl(Mdl);
        }
        m_BufVA = NULL; m_Mdl = NULL; m_BufSize = 0;
    }
    STDMETHODIMP_(VOID) FreeBufferWithNotification(PMDL Mdl, ULONG Size) override { FreeAudioBuffer(Mdl, Size); }
    STDMETHODIMP_(VOID) GetHWLatency(PKSRTAUDIO_HWLATENCY Lat) override {
        if (Lat) { Lat->FifoSize = AUD_PERIOD_BYTES; Lat->ChipsetDelay = 0; Lat->CodecDelay = 10; }
    }
    STDMETHODIMP GetPositionRegister(PKSRTAUDIO_HWREGISTER) override { return STATUS_NOT_SUPPORTED; }
    STDMETHODIMP GetClockRegister(PKSRTAUDIO_HWREGISTER) override { return STATUS_NOT_SUPPORTED; }
    STDMETHODIMP RegisterNotificationEvent(PKEVENT Ev) override {
        KIRQL oldIrql;
        KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
        g_Eng.NotifEvent = Ev;
        KeReleaseSpinLock(&g_Eng.StreamLock, oldIrql);
        return STATUS_SUCCESS;
    }
    STDMETHODIMP UnregisterNotificationEvent(PKEVENT Ev) override {
        KIRQL oldIrql;
        KeAcquireSpinLock(&g_Eng.StreamLock, &oldIrql);
        if (g_Eng.NotifEvent == Ev) g_Eng.NotifEvent = NULL;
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
        if (d3) g_Eng.Running = 0;
        InterlockedExchange(&g_Eng.PowerD3, d3);
        InterlockedExchange(&g_Eng.PowerDirty, 1);
        KeSetEvent(&g_Eng.WakeEvent, 0, FALSE);
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_Ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = (ULONG)InterlockedDecrement(&m_Ref);
        if (r == 0) ExFreePoolWithTag(this, 'mwAO');
        return r;
    }
    STDMETHODIMP GetDescription(PPCFILTER_DESCRIPTOR *Desc) override { *Desc = &g_WaveFilter; return STATUS_SUCCESS; }
    STDMETHODIMP DataRangeIntersection(ULONG, PKSDATARANGE, PKSDATARANGE, ULONG, PVOID, PULONG) override {
        return STATUS_NOT_IMPLEMENTED; /* Let PortCls perform standard KSDATARANGE_AUDIO intersection */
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
        Desc->MaximumLength = AUD_PERIOD_BYTES * 40u;
        return STATUS_SUCCESS;
    }
};

/* ============================================================================
 * PORTCLS ADAPTER ENTRYPOINTS
 * ============================================================================ */
static NTSTATUS StartDevice(PDEVICE_OBJECT DevObj, PIRP Irp, PRESOURCELIST ResList) {
    NTSTATUS st;
    PPORT portWave = NULL, portTopo = NULL;

    /* Start background audio streaming worker thread once */
    if (!g_Eng.ThreadHandle) {
        RtlZeroMemory(&g_Eng, sizeof(g_Eng));
        KeInitializeSpinLock(&g_Eng.StreamLock);
        KeInitializeEvent(&g_Eng.WakeEvent, NotificationEvent, FALSE);
        g_Eng.VolDb16 = -12 * 65536; /* -12 dB sane default */
        g_Eng.GainQ13 = (LONG)CalcGainQ13(g_Eng.VolDb16, 0);
        g_Eng.BitsPerSample = 16;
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
