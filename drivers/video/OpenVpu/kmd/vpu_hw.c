/* SPDX-License-Identifier: MIT
 * OpenVpu.sys — SM8550 Iris VPU30 Hardware Control (GCC, VideoCC, Lucid OLE PLL0,
 * GDSCs, Iris MMIO, PAS/SCM Firmware Auth, and Ring-Buffer Disk Logging)
 */
#include "open_vpu.h"
#include <stdarg.h>

/* ---------------- ARM64 Generic Timer Helpers ---------------- */
static ULONGLONG g_BootUs = 0;

ULONGLONG VpuNowUs(VOID) {
    ULONGLONG freq = 0, cnt = 0;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq == 0) freq = 19200000ULL;
    __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(cnt));
    return (cnt / freq) * 1000000ULL + ((cnt % freq) * 1000000ULL) / freq;
}

VOID VpuStallUs(ULONG Us) {
    ULONGLONG t0 = VpuNowUs();
    if (Us == 0) Us = 1;
    while ((VpuNowUs() - t0) < (ULONGLONG)Us) {
        __asm__ __volatile__("yield");
    }
}

VOID VpuSleepMs(ULONG Ms) {
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER dt;
        dt.QuadPart = -10000LL * (LONGLONG)Ms;
        KeDelayExecutionThread(KernelMode, FALSE, &dt);
    } else {
        VpuStallUs(Ms * 1000u);
    }
}

/* ---------------- Self-Contained Ring-Buffer + File Logger ---------------- */
#define VPU_LOG_BUF_SIZE 65536u
static CHAR g_LogBuf[VPU_LOG_BUF_SIZE];
static volatile LONG g_LogPos = 0;
static volatile LONG g_LogDirty = 0;
static KSPIN_LOCK g_LogLock;
static BOOLEAN g_LogLockReady = FALSE;

VOID VpuLogInit(VOID) {
    KeInitializeSpinLock(&g_LogLock);
    g_LogLockReady = TRUE;
    g_BootUs = VpuNowUs();
    g_LogPos = 0;
    g_LogDirty = 0;
    RtlZeroMemory(g_LogBuf, sizeof(g_LogBuf));
}

static VOID VpuLogAppendRaw(const char *Str, ULONG Len) {
    if (!Str || Len == 0) return;
    if (g_LogLockReady) {
        KIRQL irql;
        KeAcquireSpinLock(&g_LogLock, &irql);
        ULONG pos = (ULONG)g_LogPos;
        if (pos + Len >= VPU_LOG_BUF_SIZE - 1u) {
            /* Keep second half so recent events are always preserved */
            ULONG keep = VPU_LOG_BUF_SIZE / 2u;
            if (pos > keep) {
                RtlMoveMemory(g_LogBuf, g_LogBuf + (pos - keep), keep);
                pos = keep;
            } else {
                pos = 0;
            }
        }
        if (Len < VPU_LOG_BUF_SIZE - 1u - pos) {
            RtlCopyMemory(g_LogBuf + pos, Str, Len);
            pos += Len;
            g_LogBuf[pos] = '\0';
            g_LogPos = (LONG)pos;
            g_LogDirty = 1;
        }
        KeReleaseSpinLock(&g_LogLock, irql);
    }
}

static ULONG FmtUint(char *Out, ULONG Max, ULONGLONG Val, ULONG Base, BOOLEAN Upper, ULONG Width, CHAR Pad) {
    const char *digits = Upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[32];
    ULONG n = 0;
    if (Val == 0) {
        tmp[n++] = '0';
    } else {
        while (Val && n < sizeof(tmp)) {
            tmp[n++] = digits[Val % Base];
            Val /= Base;
        }
    }
    ULONG outPos = 0;
    while (n + outPos < Width && outPos < Max) {
        Out[outPos++] = Pad;
    }
    while (n > 0 && outPos < Max) {
        Out[outPos++] = tmp[--n];
    }
    return outPos;
}

VOID VpuLogf(const char *Fmt, ...) {
    char line[384];
    ULONG pos = 0;
    ULONGLONG relMs = (g_BootUs ? (VpuNowUs() - g_BootUs) : 0ULL) / 1000ULL;

    line[pos++] = '[';
    pos += FmtUint(line + pos, sizeof(line) - pos - 4, relMs, 10, FALSE, 6, '0');
    line[pos++] = ']';
    line[pos++] = ' ';

    va_list ap;
    va_start(ap, Fmt);
    for (const char *p = Fmt; *p && pos < sizeof(line) - 4; p++) {
        if (*p != '%') {
            line[pos++] = *p;
            continue;
        }
        p++;
        CHAR pad = ' ';
        ULONG width = 0;
        BOOLEAN isLongLong = FALSE;
        if (*p == '0') { pad = '0'; p++; }
        while (*p >= '0' && *p <= '9') {
            width = width * 10u + (ULONG)(*p - '0');
            p++;
        }
        if (*p == 'l') {
            p++;
            if (*p == 'l') { isLongLong = TRUE; p++; }
        }
        if (!*p) break;
        switch (*p) {
        case '%':
            line[pos++] = '%';
            break;
        case 'c':
            line[pos++] = (char)va_arg(ap, int);
            break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            while (*s && pos < sizeof(line) - 4) line[pos++] = *s++;
            break;
        }
        case 'd': {
            LONGLONG v = isLongLong ? va_arg(ap, LONGLONG) : (LONGLONG)va_arg(ap, int);
            if (v < 0) {
                line[pos++] = '-';
                pos += FmtUint(line + pos, sizeof(line) - pos - 4, (ULONGLONG)(-v), 10, FALSE, width, pad);
            } else {
                pos += FmtUint(line + pos, sizeof(line) - pos - 4, (ULONGLONG)v, 10, FALSE, width, pad);
            }
            break;
        }
        case 'u': {
            ULONGLONG v = isLongLong ? va_arg(ap, ULONGLONG) : (ULONGLONG)va_arg(ap, unsigned int);
            pos += FmtUint(line + pos, sizeof(line) - pos - 4, v, 10, FALSE, width, pad);
            break;
        }
        case 'x':
        case 'X': {
            ULONGLONG v = isLongLong ? va_arg(ap, ULONGLONG) : (ULONGLONG)va_arg(ap, unsigned int);
            pos += FmtUint(line + pos, sizeof(line) - pos - 4, v, 16, (*p == 'X'), width, pad);
            break;
        }
        case 'p': {
            ULONGLONG v = (ULONGLONG)(ULONG_PTR)va_arg(ap, void *);
            if (pos + 2 < sizeof(line) - 4) { line[pos++] = '0'; line[pos++] = 'x'; }
            pos += FmtUint(line + pos, sizeof(line) - pos - 4, v, 16, FALSE, 16, '0');
            break;
        }
        default:
            line[pos++] = '?';
            break;
        }
    }
    va_end(ap);

    line[pos++] = '\r';
    line[pos++] = '\n';
    line[pos] = '\0';
    VpuLogAppendRaw(line, pos);
}

VOID VpuLogFlush(VOID) {
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    if (!InterlockedExchange(&g_LogDirty, 0)) return;

    /* Copy snapshot under spinlock */
    PUCHAR snap = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, VPU_LOG_BUF_SIZE, VPU_POOL_TAG);
    if (!snap) return;

    ULONG len = 0;
    KIRQL irql;
    KeAcquireSpinLock(&g_LogLock, &irql);
    len = (ULONG)g_LogPos;
    if (len > VPU_LOG_BUF_SIZE - 1u) len = VPU_LOG_BUF_SIZE - 1u;
    if (len > 0) RtlCopyMemory(snap, g_LogBuf, len);
    KeReleaseSpinLock(&g_LogLock, irql);

    if (len > 0) {
        UNICODE_STRING dirPath, filePath;
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        HANDLE hDir = NULL, hFile = NULL;

        RtlInitUnicodeString(&dirPath, L"\\??\\C:\\OpenVpu");
        InitializeObjectAttributes(&oa, &dirPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        if (NT_SUCCESS(ZwCreateFile(&hDir, FILE_LIST_DIRECTORY | SYNCHRONIZE, &oa, &iosb, NULL,
                                    FILE_ATTRIBUTE_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    FILE_OPEN_IF, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0))) {
            ZwClose(hDir);
        }

        RtlInitUnicodeString(&filePath, L"\\??\\C:\\OpenVpu\\openvpu.log");
        InitializeObjectAttributes(&oa, &filePath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        if (NT_SUCCESS(ZwCreateFile(&hFile, FILE_GENERIC_WRITE, &oa, &iosb, NULL,
                                    FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0))) {
            ZwWriteFile(hFile, NULL, NULL, NULL, &iosb, snap, len, NULL, NULL);
            ZwClose(hFile);
        }
    }

    ExFreePoolWithTag(snap, VPU_POOL_TAG);
}

/* ---------------- SCM Call Wrapper ---------------- */
ULONG_PTR VpuScmCall(ULONG Fn, ULONG_PTR ArgInfo,
                     ULONG_PTR A0, ULONG_PTR A1, ULONG_PTR A2, ULONG_PTR A3,
                     ULONG_PTR *Res1) {
    VPU_SMC_ARGS args;
    RtlZeroMemory(&args, sizeof(args));
    args.Arg0 = (ULONG_PTR)Fn;
    args.Arg1 = ArgInfo;
    args.Arg2 = A0;
    args.Arg3 = A1;
    args.Arg4 = A2;
    args.Arg5 = A3;
    VpuArmCallSmc(&args);

    for (ULONG n = 0; args.Arg0 == QCOM_SCM_INTERRUPTED && n < 100000u; n++) {
        ULONG_PTR a6 = args.Arg6;
        RtlZeroMemory(&args, sizeof(args));
        args.Arg0 = QCOM_SCM_INTERRUPTED;
        args.Arg1 = ArgInfo;
        args.Arg2 = A0;
        args.Arg3 = A1;
        args.Arg4 = A2;
        args.Arg5 = A3;
        args.Arg6 = a6;
        VpuArmCallSmc(&args);
    }

    if (Res1) *Res1 = args.Arg1;
    return args.Arg0;
}

/* ---------------- MMIO Register Helpers ---------------- */
static __inline ULONG RegRead(volatile ULONG *Base, ULONG Off) {
    return READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Base + Off));
}

static __inline VOID RegWrite(volatile ULONG *Base, ULONG Off, ULONG Val) {
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Base + Off), Val);
}

static BOOLEAN PollRegMask(volatile ULONG *Base, ULONG Off, ULONG Mask, ULONG Expected, ULONG TimeoutUs, PULONG OutVal) {
    ULONGLONG t0 = VpuNowUs();
    ULONG v = 0;
    for (;;) {
        v = RegRead(Base, Off);
        if ((v & Mask) == Expected) {
            if (OutVal) *OutVal = v;
            return TRUE;
        }
        if ((VpuNowUs() - t0) >= (ULONGLONG)TimeoutUs) {
            if (OutVal) *OutVal = v;
            return FALSE;
        }
        VpuStallUs(20);
    }
}

/* ---------------- MMIO Mapping ---------------- */
NTSTATUS VpuHwMapMmio(VPU_CONTEXT *Ctx) {
    PHYSICAL_ADDRESS pa;

    if (!Ctx->GccBase) {
        pa.QuadPart = (LONGLONG)VPU_GCC_BASE_PA;
        Ctx->GccBase = (volatile ULONG *)MmMapIoSpaceEx(pa, VPU_GCC_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (!Ctx->GccBase) {
            VpuLogf("HW: failed to map GCC 0x%llx", VPU_GCC_BASE_PA);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    if (!Ctx->VideoCcBase) {
        pa.QuadPart = (LONGLONG)VPU_VIDEOCC_BASE_PA;
        Ctx->VideoCcBase = (volatile ULONG *)MmMapIoSpaceEx(pa, VPU_VIDEOCC_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (!Ctx->VideoCcBase) {
            VpuLogf("HW: failed to map VideoCC 0x%llx", VPU_VIDEOCC_BASE_PA);
            VpuHwUnmapMmio(Ctx);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    if (!Ctx->IrisBase) {
        pa.QuadPart = (LONGLONG)VPU_IRIS_BASE_PA;
        Ctx->IrisBase = (volatile ULONG *)MmMapIoSpaceEx(pa, VPU_IRIS_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (!Ctx->IrisBase) {
            VpuLogf("HW: failed to map Iris 0x%llx", VPU_IRIS_BASE_PA);
            VpuHwUnmapMmio(Ctx);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    return STATUS_SUCCESS;
}

VOID VpuHwUnmapMmio(VPU_CONTEXT *Ctx) {
    if (Ctx->IrisBase) {
        MmUnmapIoSpace((PVOID)Ctx->IrisBase, VPU_IRIS_SIZE);
        Ctx->IrisBase = NULL;
    }
    if (Ctx->VideoCcBase) {
        MmUnmapIoSpace((PVOID)Ctx->VideoCcBase, VPU_VIDEOCC_SIZE);
        Ctx->VideoCcBase = NULL;
    }
    if (Ctx->GccBase) {
        MmUnmapIoSpace((PVOID)Ctx->GccBase, VPU_GCC_SIZE);
        Ctx->GccBase = NULL;
    }
}

/* ---------------- Clock Branch & GDSC Helpers ---------------- */
static BOOLEAN EnableCbcr(volatile ULONG *Base, ULONG Off, BOOLEAN CheckHalt, const char *Name) {
    ULONG v = RegRead(Base, Off);
    v |= CBCR_CLK_ENABLE;
    RegWrite(Base, Off, v);
    __dsb(_ARM64_BARRIER_SY);
    if (!CheckHalt || (v & CBCR_HW_CTL)) {
        VpuStallUs(20);
        ULONG rb = RegRead(Base, Off);
        VpuLogf("CLK: %s (+0x%x) ON (%s) val=0x%08x", Name, Off,
                (v & CBCR_HW_CTL) ? "hwcg" : "skip-halt", rb);
        return TRUE;
    }
    ULONG rb = 0;
    BOOLEAN ok = PollRegMask(Base, Off, CBCR_CLK_OFF, 0u, 10000u, &rb);
    VpuLogf("CLK: %s (+0x%x) %s val=0x%08x", Name, Off, ok ? "ON" : "TIMEOUT", rb);
    return ok;
}

static VOID DisableCbcr(volatile ULONG *Base, ULONG Off, const char *Name) {
    ULONG v = RegRead(Base, Off);
    v &= ~CBCR_CLK_ENABLE;
    RegWrite(Base, Off, v);
    __dsb(_ARM64_BARRIER_SY);
    VpuStallUs(10);
    VpuLogf("CLK: %s (+0x%x) disabled val=0x%08x", Name, Off, RegRead(Base, Off));
}

static BOOLEAN EnableGdsc(volatile ULONG *Base, ULONG GdscrOff, ULONG CfgOff, const char *Name) {
    ULONG v = RegRead(Base, GdscrOff);
    /* Clear HW_CONTROL and SW_COLLAPSE; configure wait timers + RETAIN_FF_ENABLE */
    v &= ~(GDSCR_SW_COLLAPSE | GDSCR_HW_CONTROL | (0xFu << GDSCR_EN_REST_WAIT_SHIFT) |
           (0xFu << GDSCR_EN_FEW_WAIT_SHIFT) | (0xFu << GDSCR_CLK_DIS_WAIT_SHIFT));
    v |= (0x2u << GDSCR_EN_REST_WAIT_SHIFT) | (0x2u << GDSCR_EN_FEW_WAIT_SHIFT) |
         (0x6u << GDSCR_CLK_DIS_WAIT_SHIFT) | GDSCR_RETAIN_FF_ENABLE;
    RegWrite(Base, GdscrOff, v);
    __dsb(_ARM64_BARRIER_SY);
    VpuStallUs(2);

    ULONG cfg = 0;
    BOOLEAN ok = PollRegMask(Base, CfgOff, CFG_GDSCR_PWR_UP_COMPLETE, CFG_GDSCR_PWR_UP_COMPLETE, 50000u, &cfg);
    if (!ok) {
        /* Fallback check PWR_ON bit in GDSCR */
        ULONG g = RegRead(Base, GdscrOff);
        if (g & GDSCR_PWR_ON) ok = TRUE;
        VpuLogf("GDSC: %s (+0x%x) poll cfg=0x%08x gdscr=0x%08x ok=%u", Name, GdscrOff, cfg, g, (ULONG)ok);
    } else {
        VpuLogf("GDSC: %s (+0x%x) ON cfg=0x%08x gdscr=0x%08x", Name, GdscrOff, cfg, RegRead(Base, GdscrOff));
    }
    return ok;
}

static BOOLEAN ExitGdscHwMode(volatile ULONG *Base, ULONG GdscrOff, ULONG CfgOff, const char *Name) {
    ULONG v = RegRead(Base, GdscrOff);
    if (!(v & GDSCR_HW_CONTROL)) return TRUE;

    /* Exact Linux gdsc_set_hwmode(false): clear ONLY HW_CONTROL (SW_COLLAPSE stays 0, clock stays ON),
     * wait >= 1 us, then poll until GDSC completes power-up back to SW-controlled ON state! */
    v &= ~GDSCR_HW_CONTROL;
    RegWrite(Base, GdscrOff, v);
    __dsb(_ARM64_BARRIER_SY);
    VpuStallUs(2);

    ULONG cfg = 0;
    BOOLEAN ok = PollRegMask(Base, CfgOff, CFG_GDSCR_PWR_UP_COMPLETE, CFG_GDSCR_PWR_UP_COMPLETE, 20000u, &cfg);
    ULONG g = RegRead(Base, GdscrOff);
    if (!ok && (g & GDSCR_PWR_ON)) ok = TRUE;
    VpuLogf("GDSC: %s (+0x%x) exit HW_CONTROL ok=%u cfg=0x%08x gdscr=0x%08x",
            Name, GdscrOff, (ULONG)ok, cfg, g);
    return ok;
}

static VOID DisableGdsc(volatile ULONG *Base, ULONG GdscrOff, ULONG CfgOff, const char *Name) {
    ULONG v = RegRead(Base, GdscrOff);
    v &= ~GDSCR_HW_CONTROL;
    v |= GDSCR_SW_COLLAPSE;
    RegWrite(Base, GdscrOff, v);
    __dsb(_ARM64_BARRIER_SY);
    VpuStallUs(2);
    ULONG cfg = 0;
    BOOLEAN ok = PollRegMask(Base, CfgOff, CFG_GDSCR_PWR_DOWN_COMPLETE, CFG_GDSCR_PWR_DOWN_COMPLETE, 20000u, &cfg);
    VpuLogf("GDSC: %s (+0x%x) OFF ok=%u cfg=0x%08x gdscr=0x%08x",
            Name, GdscrOff, (ULONG)ok, cfg, RegRead(Base, GdscrOff));
}

/* ---------------- Lucid OLE PLL0 (videocc +0x0000) ---------------- */
typedef struct _VPU_PLL_OPP {
    ULONG RateMhz;
    ULONG LVal;
    ULONG Alpha;
} VPU_PLL_OPP;

/* SM8550 videocc ftbl_video_cc_mvs0_clk_src (BI_TCXO = 19.2 MHz, 16-bit alpha) */
static const VPU_PLL_OPP g_Pll0Opps[] = {
    {  720u, 0x25u, 0x8000u }, /* 37.5000 * 19.2 = 720.0 MHz */
    { 1014u, 0x34u, 0xD000u }, /* 52.8125 * 19.2 = 1014.0 MHz */
    { 1098u, 0x39u, 0x3000u }, /* 57.1875 * 19.2 = 1098.0 MHz */
    { 1332u, 0x45u, 0x6000u }, /* 69.3750 * 19.2 = 1332.0 MHz */
    { 1600u, 0x53u, 0x5555u }, /* 83.3333 * 19.2 = 1600.0 MHz */
};

NTSTATUS VpuHwSetPll0Rate(VPU_CONTEXT *Ctx, ULONG TargetMhz) {
    if (!Ctx->VideoCcBase) return STATUS_DEVICE_NOT_READY;

    const VPU_PLL_OPP *opp = &g_Pll0Opps[0];
    if (TargetMhz > 0) {
        for (ULONG i = 0; i < ARRAYSIZE(g_Pll0Opps); i++) {
            opp = &g_Pll0Opps[i];
            if (g_Pll0Opps[i].RateMhz >= TargetMhz) break;
        }
    }

    volatile ULONG *vcc = Ctx->VideoCcBase;
    ULONG mode = RegRead(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_MODE);
    BOOLEAN alreadyOn = ((mode & (PLL_LOCK_DET | PLL_OUTCTRL)) == (PLL_LOCK_DET | PLL_OUTCTRL));

    if (alreadyOn && Ctx->Pll0RateMhz == opp->RateMhz) {
        VpuLogf("PLL0: already locked at %u MHz (mode=0x%08x)", opp->RateMhz, mode);
        return STATUS_SUCCESS;
    }

    /* Disable outputs cleanly before reconfiguring */
    if (alreadyOn) {
        RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_MODE, mode & ~PLL_OUTCTRL);
        ULONG uctl = RegRead(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_USER_CTL);
        RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_USER_CTL, uctl & ~PLL_OUT_MASK);
        RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_OPMODE, PLL_OPMODE_STANDBY);
        __dsb(_ARM64_BARRIER_SY);
        VpuStallUs(20);
    }

    ULONG lReg = opp->LVal | (TRION_PLL_CAL_VAL << 16) | (TRION_PLL_CAL_VAL << 24);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_L_VAL, lReg);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_ALPHA_VAL, opp->Alpha);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_CONFIG_CTL,    0x20485699u);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_CONFIG_CTL_U,  0x00182261u);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_CONFIG_CTL_U1, 0x82AA299Cu);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_USER_CTL,      0x00000000u);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_USER_CTL_U,    0x00000005u);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_TEST_CTL,      0x00000000u);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_TEST_CTL_U,    0x00000003u);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_TEST_CTL_U1,   0x00009000u);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_TEST_CTL_U2,   0x00000034u);

    /* Ensure OUTCTRL=0, STANDBY, deassert RESET_N */
    mode = RegRead(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_MODE);
    mode &= ~PLL_OUTCTRL;
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_MODE, mode);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_OPMODE, PLL_OPMODE_STANDBY);
    mode |= PLL_RESET_N;
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_MODE, mode);
    __dsb(_ARM64_BARRIER_SY);

    /* Transition to RUN and wait for PLL_LOCK_DET */
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_OPMODE, PLL_OPMODE_RUN);
    __dsb(_ARM64_BARRIER_SY);

    ULONG lockedMode = 0;
    if (!PollRegMask(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_MODE, PLL_LOCK_DET, PLL_LOCK_DET, 10000u, &lockedMode)) {
        VpuLogf("PLL0: LOCK TIMEOUT at %u MHz (mode=0x%08x state=0x%08x)",
                opp->RateMhz, lockedMode, RegRead(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_STATE));
        return STATUS_IO_TIMEOUT;
    }

    /* Enable PLL outputs + global OUTCTRL */
    ULONG uctl = RegRead(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_USER_CTL);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_USER_CTL, uctl | PLL_OUT_MASK);
    RegWrite(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_MODE, lockedMode | PLL_OUTCTRL);
    __dsb(_ARM64_BARRIER_SY);

    Ctx->Pll0RateMhz = opp->RateMhz;
    Ctx->ClockState |= (1u << 6);
    VpuLogf("PLL0: locked at %u MHz (L=0x%x alpha=0x%x mode=0x%08x)",
            opp->RateMhz, opp->LVal, opp->Alpha, RegRead(vcc, VIDEO_CC_PLL0_BASE + PLL_OFF_MODE));
    return STATUS_SUCCESS;
}

/* ---------------- Full SM8550 VPU30 Power-On / Power-Off ---------------- */
NTSTATUS VpuHwPowerOn(VPU_CONTEXT *Ctx, ULONG TargetMhz) {
    NTSTATUS st = VpuHwMapMmio(Ctx);
    if (!NT_SUCCESS(st)) return st;

    Ctx->ClockState = 0;
    Ctx->GdscState = 0;

    /* 1. GCC AHB & XO clocks (required before touching VideoCC MMIO) */
    if (EnableCbcr(Ctx->GccBase, GCC_VIDEO_AHB_CBCR, TRUE, "GCC_VIDEO_AHB"))
        Ctx->ClockState |= (1u << 0);
    if (EnableCbcr(Ctx->GccBase, GCC_VIDEO_XO_CBCR, TRUE, "GCC_VIDEO_XO"))
        Ctx->ClockState |= (1u << 1);

    /* 2. VideoCC critical CBCRs */
    if (EnableCbcr(Ctx->VideoCcBase, VIDEO_CC_AHB_CBCR, TRUE, "VIDEO_CC_AHB"))
        Ctx->ClockState |= (1u << 3);
    if (EnableCbcr(Ctx->VideoCcBase, VIDEO_CC_XO_CBCR, TRUE, "VIDEO_CC_XO"))
        Ctx->ClockState |= (1u << 4);
    if (EnableCbcr(Ctx->VideoCcBase, VIDEO_CC_SLEEP_CBCR, TRUE, "VIDEO_CC_SLEEP"))
        Ctx->ClockState |= (1u << 5);

    /* 3. Lock Lucid OLE PLL0 @ 720 MHz (or requested OPP) */
    st = VpuHwSetPll0Rate(Ctx, TargetMhz ? TargetMhz : 720u);
    if (!NT_SUCCESS(st)) {
        VpuLogFlush();
        return st;
    }

    /* 4. Mux MVS0_CLK_SRC (+0x8000) -> P_VIDEO_CC_PLL0_OUT_MAIN (src=1, hid=1 -> 0x101) */
    RegWrite(Ctx->VideoCcBase, VIDEO_CC_MVS0_CFG_RCGR, (1u << 8) | 1u);
    RegWrite(Ctx->VideoCcBase, VIDEO_CC_MVS0_CMD_RCGR, RegRead(Ctx->VideoCcBase, VIDEO_CC_MVS0_CMD_RCGR) | 1u);
    __dsb(_ARM64_BARRIER_SY);
    ULONG rcgCmd = 0;
    BOOLEAN rcgOk = PollRegMask(Ctx->VideoCcBase, VIDEO_CC_MVS0_CMD_RCGR, 1u, 0u, 5000u, &rcgCmd);
    VpuLogf("RCG: MVS0_CLK_SRC update %s cmd=0x%08x cfg=0x%08x",
            rcgOk ? "OK" : "TIMEOUT", rcgCmd, RegRead(Ctx->VideoCcBase, VIDEO_CC_MVS0_CFG_RCGR));
    if (!rcgOk) return STATUS_IO_TIMEOUT;

    /* 5. Controller power domain: MVS0C_GDSC ON */
    if (!EnableGdsc(Ctx->VideoCcBase, VIDEO_CC_MVS0C_GDSCR, VIDEO_CC_MVS0C_CFG_GDSCR, "MVS0C_GDSC")) {
        VpuLogFlush();
        return STATUS_DEVICE_POWER_FAILURE;
    }
    Ctx->GdscState |= (1u << 0);

    /* 6. Pulse GCC_VIDEO_AXI0_CLK_ARES (bit 2, 1000 us) */
    ULONG axi0 = RegRead(Ctx->GccBase, GCC_VIDEO_AXI0_CBCR);
    RegWrite(Ctx->GccBase, GCC_VIDEO_AXI0_CBCR, axi0 | CBCR_ARES);
    __dsb(_ARM64_BARRIER_SY);
    VpuStallUs(1000);
    RegWrite(Ctx->GccBase, GCC_VIDEO_AXI0_CBCR, axi0 & ~CBCR_ARES);
    __dsb(_ARM64_BARRIER_SY);
    VpuStallUs(1000);
    VpuLogf("RST: GCC_VIDEO_AXI0_CLK_ARES pulsed");

    /* 7. Enable GCC_VIDEO_AXI0_CLK & VIDEO_CC_MVS0C_CLK */
    if (EnableCbcr(Ctx->GccBase, GCC_VIDEO_AXI0_CBCR, FALSE, "GCC_VIDEO_AXI0"))
        Ctx->ClockState |= (1u << 2);
    if (EnableCbcr(Ctx->VideoCcBase, VIDEO_CC_MVS0C_CBCR, TRUE, "VIDEO_CC_MVS0C"))
        Ctx->ClockState |= (1u << 7);

    /* 8. HW power domain: MVS0_GDSC ON + VIDEO_CC_MVS0_CLK ON */
    if (!EnableGdsc(Ctx->VideoCcBase, VIDEO_CC_MVS0_GDSCR, VIDEO_CC_MVS0_CFG_GDSCR, "MVS0_GDSC")) {
        VpuLogFlush();
        return STATUS_DEVICE_POWER_FAILURE;
    }
    Ctx->GdscState |= (1u << 1);

    if (EnableCbcr(Ctx->VideoCcBase, VIDEO_CC_MVS0_CBCR, FALSE, "VIDEO_CC_MVS0"))
        Ctx->ClockState |= (1u << 8);

    /* 9. Iris preset registers & interrupt unmask */
    RegWrite(Ctx->IrisBase, IRIS_WRAPPER_CORE_CLK_CFG, 0u);
    ULONG intrMask = RegRead(Ctx->IrisBase, IRIS_WRAPPER_INTR_MASK);
    intrMask &= ~((1u << 2) | (1u << 3)); /* unmask A2HCPU and A2HWD */
    RegWrite(Ctx->IrisBase, IRIS_WRAPPER_INTR_MASK, intrMask);
    __dsb(_ARM64_BARRIER_SY);

    VpuLogf("HW: Iris power-on complete (clk=0x%x gdsc=0x%x pll0=%uMHz mvs0Div=0x%x mvs0cDiv=0x%x pwrStat=0x%x)",
            Ctx->ClockState, Ctx->GdscState, Ctx->Pll0RateMhz,
            RegRead(Ctx->VideoCcBase, VIDEO_CC_MVS0_DIV_CDIVR),
            RegRead(Ctx->VideoCcBase, VIDEO_CC_MVS0C_DIV2_CDIVR),
            RegRead(Ctx->IrisBase, IRIS_WRAPPER_CORE_PWR_STAT));
    VpuLogFlush();
    return STATUS_SUCCESS;
}

NTSTATUS VpuHwSwitchToHwMode(VPU_CONTEXT *Ctx) {
    if (!Ctx->IrisBase || !Ctx->VideoCcBase) return STATUS_DEVICE_NOT_READY;

    /* Exact iris_vpu_set_hwmode sequence */
    RegWrite(Ctx->IrisBase, IRIS_CPU_CS_AHB_BRIDGE_RST, 0x3u);
    __dsb(_ARM64_BARRIER_SY);
    RegWrite(Ctx->IrisBase, IRIS_CPU_CS_AHB_BRIDGE_RST, 0x2u);
    __dsb(_ARM64_BARRIER_SY);
    RegWrite(Ctx->IrisBase, IRIS_CPU_CS_AHB_BRIDGE_RST, 0x0u);
    __dsb(_ARM64_BARRIER_SY);

    ULONG g = RegRead(Ctx->VideoCcBase, VIDEO_CC_MVS0_GDSCR);
    RegWrite(Ctx->VideoCcBase, VIDEO_CC_MVS0_GDSCR, g | GDSCR_HW_CONTROL);
    __dsb(_ARM64_BARRIER_SY);
    Ctx->GdscState |= (1u << 2);

    VpuLogf("HW: MVS0_GDSC switched to HW_CONTROL (gdscr=0x%08x)", RegRead(Ctx->VideoCcBase, VIDEO_CC_MVS0_GDSCR));
    return STATUS_SUCCESS;
}

BOOLEAN VpuHwWaitPowerCollapseReady(VPU_CONTEXT *Ctx, BOOLEAN AfterPcCmd) {
    if (!Ctx || !Ctx->IrisBase || !(Ctx->GdscState & (1u << 0)) || !(Ctx->ClockState & (1u << 7))) return FALSE;

    ULONG ctrlSt = 0, wfiSt = 0;
    if (!AfterPcCmd) {
        ctrlSt = RegRead(Ctx->IrisBase, IRIS_CTRL_STATUS);
        if (ctrlSt & IRIS_CTRL_STATUS_PC_READY) {
            VpuLogf("HW: pre-PC already PC_READY (CTRL=0x%08x)", ctrlSt);
            VpuLogFlush();
            return TRUE;
        }
        /* Pre-PC check: wait briefly for IDLE (bit 30) and Xtensa WFI (bit 0) */
        PollRegMask(Ctx->IrisBase, IRIS_CTRL_STATUS, IRIS_CTRL_STATUS_IDLE, IRIS_CTRL_STATUS_IDLE, 5000u, &ctrlSt);
        PollRegMask(Ctx->IrisBase, IRIS_WRAPPER_TZ_CPU_STATUS, 1u, 1u, 5000u, &wfiSt);
        VpuLogf("HW: pre-PC CTRL=0x%08x TZCPU=0x%08x", ctrlSt, wfiSt);
        VpuLogFlush();
        return FALSE;
    } else {
        /* Post HFI_CMD_POWER_COLLAPSE: poll CTRL_STATUS_PC_READY (0x100) + Xtensa WFI (bit 0) */
        BOOLEAN pcOk  = PollRegMask(Ctx->IrisBase, IRIS_CTRL_STATUS, IRIS_CTRL_STATUS_PC_READY, IRIS_CTRL_STATUS_PC_READY, 5000u, &ctrlSt);
        BOOLEAN wfiOk = PollRegMask(Ctx->IrisBase, IRIS_WRAPPER_TZ_CPU_STATUS, 1u, 1u, 5000u, &wfiSt);
        VpuLogf("HW: post-PC pcOk=%u(CTRL=0x%08x) wfiOk=%u(TZCPU=0x%08x)", (ULONG)pcOk, ctrlSt, (ULONG)wfiOk, wfiSt);
        VpuLogFlush();
        return pcOk && wfiOk;
    }
}

VOID VpuHwPowerOff(VPU_CONTEXT *Ctx) {
    if (!Ctx->VideoCcBase || !Ctx->GccBase) return;
    if (Ctx->ClockState == 0u && Ctx->GdscState == 0u) return;

    VpuLogf("HW: Iris power-off starting (clk=0x%x gdsc=0x%x pll0=%uMHz)",
            Ctx->ClockState, Ctx->GdscState, Ctx->Pll0RateMhz);
    VpuLogFlush();

    /* Step 1: Park MVS0_CLK_SRC on XO FIRST while MVS0C clocks are still active
     * (matches upstream iris_vpu_power_off -> iris_opp_set_rate(dev, 0)) */
    BOOLEAN rcgParked = FALSE;
    if (Ctx->ClockState & (1u << 6)) {
        RegWrite(Ctx->VideoCcBase, VIDEO_CC_MVS0_CFG_RCGR, 0u);
        RegWrite(Ctx->VideoCcBase, VIDEO_CC_MVS0_CMD_RCGR, RegRead(Ctx->VideoCcBase, VIDEO_CC_MVS0_CMD_RCGR) | 1u);
        __dsb(_ARM64_BARRIER_SY);
        ULONG rcgCmd = 0;
        rcgParked = PollRegMask(Ctx->VideoCcBase, VIDEO_CC_MVS0_CMD_RCGR, 1u, 0u, 5000u, &rcgCmd);
        VpuLogf("HW: RCG park -> XO ok=%u cmd=0x%08x cfg=0x%08x",
                (ULONG)rcgParked, rcgCmd, RegRead(Ctx->VideoCcBase, VIDEO_CC_MVS0_CFG_RCGR));
        VpuLogFlush();
    }

    /* Step 2: Power off VPU30 HW domain (MVS0) FIRST (exact upstream iris_vpu3_power_off_hardware
     * + iris_vpu_power_off_hw -> gdsc_set_hwmode(false) -> disable MVS0_CLK -> disable MVS0_GDSC!) */
    if (Ctx->IrisBase && (Ctx->GdscState & (1u << 0)) && (Ctx->ClockState & (1u << 7))) {
        ULONG pwr = RegRead(Ctx->IrisBase, IRIS_WRAPPER_CORE_PWR_STAT);
        VpuLogf("HW: CORE_PWR_STAT=0x%08x (hw_on=%u)", pwr, (ULONG)((pwr & (1u << 1)) != 0u));
        if (pwr & (1u << 1)) {
            if (RegRead(Ctx->IrisBase, IRIS_WRAPPER_CORE_CLK_CFG) != 0u) {
                RegWrite(Ctx->IrisBase, IRIS_WRAPPER_CORE_CLK_CFG, 0u);
                __dsb(_ARM64_BARRIER_SY);
            }
            BOOLEAN hwQuiesced = TRUE;
            for (ULONG i = 0; i < VPU_NUM_VPP_PIPES; i++) {
                ULONG dummy = 0;
                if (!PollRegMask(Ctx->IrisBase, IRIS_VCODEC_SS_IDLE_STATUSN + 4u * i,
                                 0x400000u, 0x400000u, 20000u, &dummy)) {
                    VpuLogf("HW: VPP pipe[%u] idle TIMEOUT (0x%08x), skipping NOC reset", i, dummy);
                    hwQuiesced = FALSE;
                    break;
                }
            }
            if (hwQuiesced) {
                RegWrite(Ctx->IrisBase, IRIS_AON_MVP_NOC_RESET_REQ, 0x3u);
                __dsb(_ARM64_BARRIER_SY);
                ULONG ack = 0;
                if (PollRegMask(Ctx->IrisBase, IRIS_AON_MVP_NOC_RESET_ACK, 0x3u, 0x3u, 2000u, &ack)) {
                    RegWrite(Ctx->IrisBase, IRIS_AON_MVP_NOC_RESET_REQ, 0x0u);
                    __dsb(_ARM64_BARRIER_SY);
                    if (PollRegMask(Ctx->IrisBase, IRIS_AON_MVP_NOC_RESET_ACK, 0x3u, 0x0u, 2000u, &ack)) {
                        RegWrite(Ctx->IrisBase, IRIS_CPU_CS_AHB_BRIDGE_RST, 0x3u);
                        __dsb(_ARM64_BARRIER_SY);
                        RegWrite(Ctx->IrisBase, IRIS_CPU_CS_AHB_BRIDGE_RST, 0x2u);
                        __dsb(_ARM64_BARRIER_SY);
                        RegWrite(Ctx->IrisBase, IRIS_CPU_CS_AHB_BRIDGE_RST, 0x0u);
                        __dsb(_ARM64_BARRIER_SY);
                    }
                } else {
                    VpuLogf("HW: AON_MVP_NOC_RESET_ACK TIMEOUT (0x%08x)", ack);
                }
            }
        }
    }

    /* Exit MVS0_GDSC HW_CONTROL -> SW ON BEFORE disabling VIDEO_CC_MVS0_CLK & collapsing MVS0_GDSC! */
    if (Ctx->GdscState & (1u << 2)) {
        ExitGdscHwMode(Ctx->VideoCcBase, VIDEO_CC_MVS0_GDSCR, VIDEO_CC_MVS0_CFG_GDSCR, "MVS0_GDSC");
        Ctx->GdscState &= ~(1u << 2);
    }
    if (Ctx->ClockState & (1u << 8)) DisableCbcr(Ctx->VideoCcBase, VIDEO_CC_MVS0_CBCR, "VIDEO_CC_MVS0");
    if (Ctx->GdscState & (1u << 1))  DisableGdsc(Ctx->VideoCcBase, VIDEO_CC_MVS0_GDSCR, VIDEO_CC_MVS0_CFG_GDSCR, "MVS0_GDSC");
    VpuLogFlush();

    /* Step 3: Power off Controller domain (MVS0C) SECOND (exact upstream iris_vpu_power_off_controller).
     * CRITICAL: bail out to disable_ctrl on ANY LPI timeout; NEVER halt TZ_CTL_AXI_CLK or pulse
     * TZ_QNS4_RESET if an LPI handshake failed! */
    if (Ctx->IrisBase && (Ctx->GdscState & (1u << 0)) && (Ctx->ClockState & (1u << 7))) {
        RegWrite(Ctx->IrisBase, IRIS_CPU_CS_X2RPMH, 0x3u);
        __dsb(_ARM64_BARRIER_SY);

        ULONG stVal = 0;
        BOOLEAN lpiOk = TRUE;

        RegWrite(Ctx->IrisBase, IRIS_AON_MVP_NOC_LPI_CTRL, 1u);
        __dsb(_ARM64_BARRIER_SY);
        if (!PollRegMask(Ctx->IrisBase, IRIS_AON_MVP_NOC_LPI_STAT, 1u, 1u, 2000u, &stVal)) {
            VpuLogf("HW: AON_MVP_NOC_LPI TIMEOUT (0x%08x) -> disable_ctrl", stVal);
            lpiOk = FALSE;
        }

        if (lpiOk) {
            RegWrite(Ctx->IrisBase, IRIS_WRAPPER_CPU_LPI_CTRL, 1u);
            __dsb(_ARM64_BARRIER_SY);
            if (!PollRegMask(Ctx->IrisBase, IRIS_WRAPPER_CPU_LPI_STAT, 1u, 1u, 2000u, &stVal)) {
                VpuLogf("HW: WRAPPER_CPU_LPI TIMEOUT (0x%08x) -> disable_ctrl", stVal);
                lpiOk = FALSE;
            }
        }

        if (lpiOk) {
            RegWrite(Ctx->IrisBase, IRIS_WRAPPER_DBG_LPI_CTRL, 0u);
            __dsb(_ARM64_BARRIER_SY);
            if (!PollRegMask(Ctx->IrisBase, IRIS_WRAPPER_DBG_LPI_STAT, 0xFFFFFFFFu, 0u, 2000u, &stVal)) {
                VpuLogf("HW: WRAPPER_DBG_LPI TIMEOUT (0x%08x) -> disable_ctrl", stVal);
                lpiOk = FALSE;
            }
        }

        if (lpiOk) {
            RegWrite(Ctx->IrisBase, IRIS_WRAPPER_TZ_CTL_AXI_CLK, 0x3u);
            __dsb(_ARM64_BARRIER_SY);
            RegWrite(Ctx->IrisBase, IRIS_WRAPPER_TZ_QNS4_RESET, 0x1u);
            __dsb(_ARM64_BARRIER_SY);
            RegWrite(Ctx->IrisBase, IRIS_WRAPPER_TZ_QNS4_RESET, 0x0u);
            __dsb(_ARM64_BARRIER_SY);
            RegWrite(Ctx->IrisBase, IRIS_WRAPPER_TZ_CTL_AXI_CLK, 0x0u);
            __dsb(_ARM64_BARRIER_SY);
            VpuLogf("HW: Controller LPI + QNS4 reset OK");
        }
        VpuLogFlush();
    }

    /* disable_ctrl: Disable MVS0C ctrl clk -> AXI0 -> MVS0C GDSC -> PLL0 standby */
    if (Ctx->ClockState & (1u << 7)) DisableCbcr(Ctx->VideoCcBase, VIDEO_CC_MVS0C_CBCR, "VIDEO_CC_MVS0C");
    if (Ctx->ClockState & (1u << 2)) DisableCbcr(Ctx->GccBase, GCC_VIDEO_AXI0_CBCR, "GCC_VIDEO_AXI0");
    if (Ctx->GdscState & (1u << 0))  DisableGdsc(Ctx->VideoCcBase, VIDEO_CC_MVS0C_GDSCR, VIDEO_CC_MVS0C_CFG_GDSCR, "MVS0C_GDSC");

    /* Only put PLL0 in STANDBY if MVS0_CLK_SRC was cleanly parked on XO in Step 1 */
    if ((Ctx->ClockState & (1u << 6)) && rcgParked) {
        ULONG mode = RegRead(Ctx->VideoCcBase, VIDEO_CC_PLL0_BASE + PLL_OFF_MODE);
        RegWrite(Ctx->VideoCcBase, VIDEO_CC_PLL0_BASE + PLL_OFF_MODE, mode & ~PLL_OUTCTRL);
        ULONG uctl = RegRead(Ctx->VideoCcBase, VIDEO_CC_PLL0_BASE + PLL_OFF_USER_CTL);
        RegWrite(Ctx->VideoCcBase, VIDEO_CC_PLL0_BASE + PLL_OFF_USER_CTL, uctl & ~PLL_OUT_MASK);
        RegWrite(Ctx->VideoCcBase, VIDEO_CC_PLL0_BASE + PLL_OFF_OPMODE, PLL_OPMODE_STANDBY);
        __dsb(_ARM64_BARRIER_SY);
        VpuLogf("PLL0: parked in STANDBY");
    }

    Ctx->ClockState = 0;
    Ctx->GdscState = 0;
    Ctx->Pll0RateMhz = 0;
    VpuLogf("HW: Iris power-off complete");
    VpuLogFlush();
}

/* ---------------- ELF32 MBN v7 Firmware Loader & PAS Auth ---------------- */
#pragma pack(push, 1)
typedef struct _ELF32_EHDR {
    UCHAR  e_ident[16];
    USHORT e_type;
    USHORT e_machine;
    ULONG  e_version;
    ULONG  e_entry;
    ULONG  e_phoff;
    ULONG  e_shoff;
    ULONG  e_flags;
    USHORT e_ehsize;
    USHORT e_phentsize;
    USHORT e_phnum;
    USHORT e_shentsize;
    USHORT e_shnum;
    USHORT e_shstrndx;
} ELF32_EHDR;

typedef struct _ELF32_PHDR {
    ULONG p_type;
    ULONG p_offset;
    ULONG p_vaddr;
    ULONG p_paddr;
    ULONG p_filesz;
    ULONG p_memsz;
    ULONG p_flags;
    ULONG p_align;
} ELF32_PHDR;
#pragma pack(pop)

#define PT_LOAD               1u
#define QCOM_MDT_TYPE_MASK    (7u << 24)
#define QCOM_MDT_TYPE_HASH    (2u << 24)

static PUCHAR ReadFirmwareFile(PCWSTR Path, PULONG OutSize) {
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    FILE_STANDARD_INFORMATION fsi;

    RtlInitUnicodeString(&us, Path);
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = ZwCreateFile(&h, FILE_GENERIC_READ, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                               FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) {
        VpuLogf("FW: ZwCreateFile failed st=0x%08x", (ULONG)st);
        return NULL;
    }
    st = ZwQueryInformationFile(h, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (!NT_SUCCESS(st) || fsi.EndOfFile.QuadPart < (LONGLONG)sizeof(ELF32_EHDR) ||
        fsi.EndOfFile.QuadPart > (16LL * 1024LL * 1024LL)) {
        VpuLogf("FW: invalid file size st=0x%08x sz=%lld", (ULONG)st, fsi.EndOfFile.QuadPart);
        ZwClose(h);
        return NULL;
    }
    ULONG sz = (ULONG)fsi.EndOfFile.QuadPart;
    PUCHAR buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, sz, VPU_POOL_TAG);
    if (!buf) {
        ZwClose(h);
        return NULL;
    }
    st = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, sz, NULL, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(st) || iosb.Information != sz) {
        VpuLogf("FW: ZwReadFile failed st=0x%08x read=%u/%u", (ULONG)st, (ULONG)iosb.Information, sz);
        ExFreePoolWithTag(buf, VPU_POOL_TAG);
        return NULL;
    }
    *OutSize = sz;
    return buf;
}

NTSTATUS VpuHwLoadAndAuthFirmware(VPU_CONTEXT *Ctx, PCWSTR FwPath) {
    PCWSTR path = (FwPath && FwPath[0]) ? FwPath : OPENVPU_DEFAULT_FW_PATH_W;
    ULONG fwSize = 0;
    PUCHAR fw = ReadFirmwareFile(path, &fwSize);
    if (!fw) return STATUS_OBJECT_NAME_NOT_FOUND;

    const ELF32_EHDR *eh = (const ELF32_EHDR *)fw;
    if (eh->e_ident[0] != 0x7Fu || eh->e_ident[1] != 'E' || eh->e_ident[2] != 'L' || eh->e_ident[3] != 'F' ||
        eh->e_ident[4] != 1u || eh->e_phnum < 2u || eh->e_phentsize != sizeof(ELF32_PHDR) ||
        (ULONGLONG)eh->e_phoff + (ULONGLONG)eh->e_phnum * sizeof(ELF32_PHDR) > fwSize) {
        VpuLogf("FW: bad ELF32 header phnum=%u phentsize=%u fwSize=%u", eh->e_phnum, eh->e_phentsize, fwSize);
        ExFreePoolWithTag(fw, VPU_POOL_TAG);
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    const ELF32_PHDR *ph = (const ELF32_PHDR *)(fw + eh->e_phoff);
    ULONG hashIdx = 0;
    ULONGLONG minPa = 0xFFFFFFFFFFFFFFFFULL, maxPa = 0ULL;
    for (ULONG i = 0; i < eh->e_phnum; i++) {
        if ((ph[i].p_flags & QCOM_MDT_TYPE_MASK) == QCOM_MDT_TYPE_HASH) {
            hashIdx = i;
            continue;
        }
        if (ph[i].p_type == PT_LOAD && ph[i].p_memsz > 0) {
            if ((ULONGLONG)ph[i].p_paddr < minPa) minPa = ph[i].p_paddr;
            if ((ULONGLONG)ph[i].p_paddr + ph[i].p_memsz > maxPa) maxPa = (ULONGLONG)ph[i].p_paddr + ph[i].p_memsz;
        }
    }

    if (hashIdx == 0 || minPa >= maxPa) {
        VpuLogf("FW: missing hash seg (%u) or PT_LOAD span", hashIdx);
        ExFreePoolWithTag(fw, VPU_POOL_TAG);
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    ULONG ehdrSize = ph[0].p_filesz;
    ULONG hashSize = ph[hashIdx].p_filesz;
    ULONG hashOff  = ph[hashIdx].p_offset;
    ULONG mdtSize  = ehdrSize + hashSize;
    ULONG spanSize = (ULONG)VPU_ALIGN(maxPa - minPa, PAGE_SIZE);

    if ((ULONGLONG)ehdrSize > fwSize || (ULONGLONG)hashOff + hashSize > fwSize || spanSize > VPU_VIDEO_MEM_SIZE) {
        VpuLogf("FW: bounds check failed ehdr=0x%x hash=0x%x@0x%x span=0x%x", ehdrSize, hashSize, hashOff, spanSize);
        ExFreePoolWithTag(fw, VPU_POOL_TAG);
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    VpuLogf("FW: parsed ELF32 phnum=%u mdt=0x%x (ph0=0x%x + hash[%u]=0x%x) span=0x%llx..0x%llx (0x%x B)",
            eh->e_phnum, mdtSize, ehdrSize, hashIdx, hashSize, minPa, maxPa, spanSize);

    /* Allocate physically contiguous WC buffer for MDT metadata */
    PHYSICAL_ADDRESS lo = {0}, hi, bnd = {0};
    hi.QuadPart = 0xEFFFFFFFLL;
    SIZE_T metaAlloc = VPU_ALIGN(mdtSize, PAGE_SIZE);
    PUCHAR meta = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(metaAlloc, lo, hi, bnd, MmWriteCombined);
    if (!meta) {
        ExFreePoolWithTag(fw, VPU_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(meta, metaAlloc);
    RtlCopyMemory(meta, fw, ehdrSize);
    RtlCopyMemory(meta + ehdrSize, fw + hashOff, hashSize);
    __dsb(_ARM64_BARRIER_SY);
    ULONGLONG metaPa = (ULONGLONG)MmGetPhysicalAddress(meta).QuadPart;

    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR st = 0, res = 0;

    /* Step A: PAS_SHUTDOWN (best-effort cleanup of any prior session) */
    st = VpuScmCall(SCM_FN_PAS_SHUTDOWN, 1u, IRIS_PAS_ID, 0, 0, 0, &res);
    VpuLogf("SCM: PAS_SHUTDOWN(9) st=0x%llx res=0x%llx", (ULONGLONG)st, (ULONGLONG)res);

    /* Step B: PAS_INIT_IMAGE (ArgInfo = 2 args: VAL, RW -> 2 | (2<<6) = 0x82) */
    st = VpuScmCall(SCM_FN_PAS_INIT_IMAGE, 2u | (2u << 6), IRIS_PAS_ID, (ULONG_PTR)metaPa, 0, 0, &res);
    VpuLogf("SCM: PAS_INIT_IMAGE(9, pa=0x%llx, sz=0x%x) st=0x%llx res=0x%llx",
            metaPa, mdtSize, (ULONGLONG)st, (ULONGLONG)res);
    if (st != 0 || res != 0) {
        status = STATUS_UNSUCCESSFUL;
        goto out;
    }

    /* Step C: PAS_MEM_SETUP (3 VAL args: pas=9, phys=0x9BB00000, size=spanSize) */
    st = VpuScmCall(SCM_FN_PAS_MEM_SETUP, 3u, IRIS_PAS_ID, (ULONG_PTR)VPU_VIDEO_MEM_PA, (ULONG_PTR)spanSize, 0, &res);
    VpuLogf("SCM: PAS_MEM_SETUP(9, 0x%llx, 0x%x) st=0x%llx res=0x%llx",
            VPU_VIDEO_MEM_PA, spanSize, (ULONGLONG)st, (ULONGLONG)res);
    if (st != 0 || res != 0) {
        status = STATUS_UNSUCCESSFUL;
        goto out;
    }

    /* Step D: Copy all PT_LOAD segments into video_mem (0x9BB00000) */
    PHYSICAL_ADDRESS vidPa;
    vidPa.QuadPart = (LONGLONG)VPU_VIDEO_MEM_PA;
    PUCHAR vidVa = (PUCHAR)MmMapIoSpaceEx(vidPa, VPU_VIDEO_MEM_SIZE, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!vidVa) {
        VpuLogf("FW: MmMapIoSpaceEx(video_mem 0x%llx) failed", VPU_VIDEO_MEM_PA);
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto out;
    }
    RtlZeroMemory(vidVa, VPU_VIDEO_MEM_SIZE);
    for (ULONG i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if ((ph[i].p_flags & QCOM_MDT_TYPE_MASK) == QCOM_MDT_TYPE_HASH) continue;
        if (ph[i].p_memsz == 0) continue;

        ULONGLONG rel = (ULONGLONG)ph[i].p_paddr - minPa;
        if (rel + ph[i].p_memsz > VPU_VIDEO_MEM_SIZE ||
            (ULONGLONG)ph[i].p_offset + ph[i].p_filesz > fwSize) {
            VpuLogf("FW: seg[%u] out of range rel=0x%llx memsz=0x%x filesz=0x%x",
                    i, rel, ph[i].p_memsz, ph[i].p_filesz);
            MmUnmapIoSpace(vidVa, VPU_VIDEO_MEM_SIZE);
            status = STATUS_INVALID_IMAGE_FORMAT;
            goto out;
        }
        if (ph[i].p_filesz > 0) {
            RtlCopyMemory(vidVa + rel, fw + ph[i].p_offset, ph[i].p_filesz);
        }
    }
    __dsb(_ARM64_BARRIER_SY);
    MmUnmapIoSpace(vidVa, VPU_VIDEO_MEM_SIZE);

    /* Step E: PAS_AUTH_AND_RESET(9) */
    st = VpuScmCall(SCM_FN_PAS_AUTH_AND_RESET, 1u, IRIS_PAS_ID, 0, 0, 0, &res);
    VpuLogf("SCM: PAS_AUTH_AND_RESET(9) st=0x%llx res=0x%llx", (ULONGLONG)st, (ULONGLONG)res);
    if (st != 0 || res != 0) {
        status = STATUS_ACCESS_DENIED;
        goto out;
    }

    /* Step F: MP_VIDEO_VAR (4 VAL args: cp_start=0, cp_size=0x25800000, nonpix_start=0x01000000, nonpix_size=0x24800000) */
    st = VpuScmCall(SCM_FN_MP_VIDEO_VAR, 4u, 0u, 0x25800000u, 0x01000000u, 0x24800000u, &res);
    VpuLogf("SCM: MP_VIDEO_VAR(0, 0x25800000, 0x01000000, 0x24800000) st=0x%llx res=0x%llx",
            (ULONGLONG)st, (ULONGLONG)res);
    if (st != 0 || res != 0) {
        VpuScmCall(SCM_FN_PAS_SHUTDOWN, 1u, IRIS_PAS_ID, 0, 0, 0, &res);
        status = STATUS_UNSUCCESSFUL;
        goto out;
    }

    Ctx->FwRunning = TRUE;
out:
    MmFreeContiguousMemorySpecifyCache(meta, metaAlloc, MmWriteCombined);
    ExFreePoolWithTag(fw, VPU_POOL_TAG);
    VpuLogFlush();
    return status;
}

VOID VpuHwUnloadFirmware(VPU_CONTEXT *Ctx) {
    if (!Ctx->FwRunning) return;
    ULONG_PTR res = 0;
    ULONG_PTR st = VpuScmCall(SCM_FN_PAS_SHUTDOWN, 1u, IRIS_PAS_ID, 0, 0, 0, &res);
    VpuLogf("SCM: PAS_SHUTDOWN(9) unload st=0x%llx res=0x%llx", (ULONGLONG)st, (ULONGLONG)res);
    Ctx->FwRunning = FALSE;
    VpuLogFlush();
}

/* ---------------- Iris Firmware Boot Handshake ---------------- */
NTSTATUS VpuHwBootFirmware(VPU_CONTEXT *Ctx) {
    if (!Ctx->IrisBase || !Ctx->QueueMem.Iova) return STATUS_DEVICE_NOT_READY;

    ULONG ucSize = VPU_ALIGN(Ctx->QueueRegionSize + IFACEQ_SFR_SIZE, 1024u * 1024u);
    RegWrite(Ctx->IrisBase, IRIS_UC_REGION_ADDR, Ctx->QueueMem.Iova);
    RegWrite(Ctx->IrisBase, IRIS_UC_REGION_SIZE, ucSize);
    RegWrite(Ctx->IrisBase, IRIS_QTBL_ADDR,      Ctx->QueueMem.Iova);
    RegWrite(Ctx->IrisBase, IRIS_QTBL_INFO,      1u); /* QTBL_ENABLE */
    RegWrite(Ctx->IrisBase, IRIS_SFR_ADDR,       Ctx->SfrIova + HFI_VIDEO_ARCH_LX);
    __dsb(_ARM64_BARRIER_SY);

    VpuLogf("BOOT: UC_REGION=0x%08x sz=0x%x QTBL=0x%08x SFR=0x%08x",
            Ctx->QueueMem.Iova, ucSize, Ctx->QueueMem.Iova, Ctx->SfrIova + HFI_VIDEO_ARCH_LX);

    RegWrite(Ctx->IrisBase, IRIS_CTRL_INIT, 1u);
    RegWrite(Ctx->IrisBase, IRIS_CPU_CS_SCIACMDARG3, 1u);
    __dsb(_ARM64_BARRIER_SY);

    ULONG ctrlStatus = 0;
    for (ULONG tries = 0; tries < 2000u; tries++) {
        ctrlStatus = RegRead(Ctx->IrisBase, IRIS_CTRL_STATUS);
        if (ctrlStatus != 0u) {
            if ((ctrlStatus & 0xFEu) == 0x4u) {
                VpuLogf("BOOT: invalid UC_REGION error! CTRL_STATUS=0x%08x", ctrlStatus);
                VpuLogFlush();
                return STATUS_INVALID_PARAMETER;
            }
            break;
        }
        VpuStallUs(100);
    }

    if (ctrlStatus == 0u) {
        ULONG tzCpu = RegRead(Ctx->IrisBase, IRIS_WRAPPER_TZ_CPU_STATUS);
        VpuLogf("BOOT: CTRL_STATUS timeout! tz_cpu=0x%08x", tzCpu);
        VpuLogFlush();
        return STATUS_IO_TIMEOUT;
    }

    RegWrite(Ctx->IrisBase, IRIS_CPU_CS_H2XSOFTINTEN, 1u);
    RegWrite(Ctx->IrisBase, IRIS_CPU_CS_X2RPMH, 0u);
    __dsb(_ARM64_BARRIER_SY);

    VpuLogf("BOOT: firmware handshake OK CTRL_STATUS=0x%08x", ctrlStatus);
    VpuLogFlush();
    return STATUS_SUCCESS;
}

VOID VpuHwRaiseInterrupt(VPU_CONTEXT *Ctx) {
    if (!Ctx->IrisBase) return;
    __dsb(_ARM64_BARRIER_SY);
    RegWrite(Ctx->IrisBase, IRIS_CPU_IC_SOFTINT, 1u);
}

ULONG VpuHwClearInterrupt(VPU_CONTEXT *Ctx) {
    if (!Ctx->IrisBase) return 0;
    ULONG st = RegRead(Ctx->IrisBase, IRIS_WRAPPER_INTR_STATUS);
    if (st) {
        RegWrite(Ctx->IrisBase, IRIS_CPU_CS_A2HSOFTINTCLR, 1u);
    }
    return st;
}

VOID VpuHwDumpDiag(VPU_CONTEXT *Ctx, const char *Tag) {
    if (!Ctx || !Ctx->IrisBase || !Ctx->VideoCcBase) return;
    ULONG ctrlSt   = RegRead(Ctx->IrisBase, IRIS_CTRL_STATUS);
    ULONG intrSt   = RegRead(Ctx->IrisBase, IRIS_WRAPPER_INTR_STATUS);
    ULONG pwrSt    = RegRead(Ctx->IrisBase, IRIS_WRAPPER_CORE_PWR_STAT);
    ULONG clkCfg   = RegRead(Ctx->IrisBase, IRIS_WRAPPER_CORE_CLK_CFG);
    ULONG tzCpu    = RegRead(Ctx->IrisBase, IRIS_WRAPPER_TZ_CPU_STATUS);
    ULONG mvs0Gdsc = RegRead(Ctx->VideoCcBase, VIDEO_CC_MVS0_GDSCR);
    ULONG mvs0Cfg  = RegRead(Ctx->VideoCcBase, VIDEO_CC_MVS0_CFG_GDSCR);
    ULONG mvs0Cbcr = RegRead(Ctx->VideoCcBase, VIDEO_CC_MVS0_CBCR);
    ULONG cbFsr = 0, gfsr = 0, cbFsynr0 = 0;
    ULONGLONG cbFar = 0;
    VpuSmmuReadFaultsEx(&Ctx->Smmu, &cbFsr, &gfsr, &cbFar, &cbFsynr0);
    VpuLogf("DIAG[%s]: CTRL=0x%08x INTR=0x%08x PWR=0x%08x CLKCFG=0x%08x TZCPU=0x%08x MVS0_GDSC=0x%08x/%08x CBCR=0x%08x SMMU(FSR=0x%08x FAR=0x%llx SYNR0=0x%08x GFSR=0x%08x)",
            Tag ? Tag : "?", ctrlSt, intrSt, pwrSt, clkCfg, tzCpu, mvs0Gdsc, mvs0Cfg, mvs0Cbcr,
            cbFsr, cbFar, cbFsynr0, gfsr);
}
