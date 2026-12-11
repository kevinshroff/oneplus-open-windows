/* SPDX-License-Identifier: MIT
 * OpenBtTransport.sys v1.0.0.11 — Windows 11 ARM64 Bluetooth Extensible Transport (BTHX) Lower Filter
 * for OnePlus Open (Qualcomm SM8550 QUPv3 Wrap2 SE6 / SE14 0x00898000 + WCN7850 v2.0).
 *
 * Sits directly below inbox BthMini.sys / BthPort.sys on ACPI\QCOM0B14:
 *   - Votes GCC_VOTE2 (0x00152010 |= 0x040F), muxes GPIO 76..79 (SE14 UART), pulses GPIO 81
 *     (BT_EN) HIGH (leaving GPIO 80 WL_EN untouched), configures GENI UART 115200 8N1 with
 *     HW RTS/CTS flow control (SE_GENI_RX_RFR_WATERMARK = 10).
 *   - Follows mainline Linux btqca.c / WCN7850 protocol:
 *       1) EDL_PATCH_VER_REQ (0x19)
 *       2) Rampatch hmtbtfw20.tlv via EDL_PATCH_TLV_REQ (0x1E), <=243 B chunks from offset 0,
 *          verifying final segment Command Complete ACK
 *       3) Post-rampatch EDL_GET_BID_REQ (0x23) -> board-specific hmtnv20.bXXX or hmtnv20.bin
 *       4) In-memory NVM TLV tag patching: Tag 17 (IBS off, baud=115200), Tag 27 (deep sleep off),
 *          Tag 2 (valid locally-administered unicast BD_ADDR if ROM placeholder)
 *       5) NVM download via EDL_PATCH_TLV_REQ (0x1E) with per-segment Command Complete ACKs
 *       6) QCA_DISABLE_LOGGING (0xFC17, subop 0x14, 0x00)
 *       7) HCI_Reset + EDL_GET_BUILD_INFO (0x20) + HCI_Read_Local_Version + HCI_Read_BD_ADDR
 *   - High-speed zero-sleep intra-packet H4 RX worker (64-slot event/ACL rings) serving
 *     IOCTL_BTHX_GET_VERSION, SET_VERSION, QUERY_CAPABILITIES, WRITE_HCI, READ_HCI.
 */
#include <ntddk.h>
#include <bthxddi.h>

#define BTPKT_CMD  1u
#define BTPKT_ACL  2u
#define BTPKT_SCO  3u
#define BTPKT_EVT  4u
#define HCI_IBS_WAKE_ACK  0xFCu
#define HCI_IBS_WAKE_IND  0xFDu
#define HCI_IBS_SLEEP_IND 0xFEu

#define RXQ_SLOTS  64u
#define RXQ_MAXLEN 1040u

#define QCA_MAX_TLV_SEG       243u
#define EDL_PATCH_VER_REQ     0x19u
#define EDL_PATCH_TLV_REQ     0x1Eu
#define EDL_GET_BUILD_INFO    0x20u
#define EDL_GET_BID_REQ       0x23u
#define EDL_TAG_BD_ADDR       2u
#define EDL_TAG_HCI           17u
#define EDL_TAG_DEEP_SLEEP    27u
#define QCA_BAUD_115200       0x00u

typedef struct _RX_PKT {
    UCHAR  Type;
    ULONG  Len;
    UCHAR  Data[RXQ_MAXLEN];
} RX_PKT;

typedef struct _BT_DEV_EXT {
    PDEVICE_OBJECT LowerDev;
    PDEVICE_OBJECT SelfDev;
    volatile ULONG *SeBase;
    BOOLEAN        HwReady;
    volatile LONG  StopWorker;
    volatile LONG  PowerPaused;
    HANDLE         ThreadHandle;
    PETHREAD       ThreadObj;
    HANDLE         TxThreadHandle;
    PETHREAD       TxThreadObj;
    KMUTEX         TxLock;

    KSPIN_LOCK     TxQueueLock;
    LIST_ENTRY     PendingTxIrps;
    KEVENT         TxEvent;

    PIO_WORKITEM   PowerWorkItem;
    volatile LONG  PowerWorkQueued;

    KSPIN_LOCK     RxLock;
    LIST_ENTRY     PendingEvtIrps;
    LIST_ENTRY     PendingAclIrps;
    RX_PKT         EvtRing[RXQ_SLOTS];
    ULONG          EvtHead, EvtTail;
    RX_PKT         AclRing[RXQ_SLOTS];
    ULONG          AclHead, AclTail;
} BT_DEV_EXT, *PBT_DEV_EXT;

static void SleepMs(ULONG ms) {
    LARGE_INTEGER d;
    d.QuadPart = -10000LL * (LONGLONG)ms;
    KeDelayExecutionThread(KernelMode, FALSE, &d);
}

static ULONGLONG g_BootUs = 0;

static ULONGLONG NowUs(void) {
    ULONGLONG freq = 0, cnt = 0;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq == 0) freq = 19200000ULL;
    __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(cnt));
    return (cnt / freq) * 1000000ULL + ((cnt % freq) * 1000000ULL) / freq;
}

static ULONG RelMs(void) {
    ULONGLONG now = NowUs();
    if (g_BootUs == 0) g_BootUs = now;
    return (ULONG)((now - g_BootUs) / 1000ULL);
}

static void StallUs(ULONG us) {
    ULONGLONG t0 = NowUs();
    if (us == 0) us = 1;
    while ((NowUs() - t0) < (ULONGLONG)us) {
        __asm__ __volatile__("yield");
    }
}

static char g_Trace[65536];
static volatile LONG g_TracePos = 0;
static volatile LONG g_TraceDirty = 0;

static void FlushTraceFile(void) {
    LONG len = InterlockedCompareExchange(&g_TracePos, 0, 0);
    if (len <= 0 || !InterlockedExchange(&g_TraceDirty, 0)) return;
    if (len > (LONG)sizeof(g_Trace) - 1) len = (LONG)sizeof(g_Trace) - 1;
    UNICODE_STRING path; OBJECT_ATTRIBUTES oa; IO_STATUS_BLOCK iosb; HANDLE h = NULL;
    RtlInitUnicodeString(&path, L"\\??\\C:\\OpenG81\\logs\\openbt.log");
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateFile(&h, FILE_GENERIC_WRITE, &oa, &iosb, NULL,
                                FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0))) {
        ZwWriteFile(h, NULL, NULL, NULL, &iosb, (PVOID)g_Trace, (ULONG)len, NULL, NULL);
        ZwClose(h);
    }
}

static void LogLine(const char *msg) {
    ULONG len = 0; while (msg[len]) len++;
    if (len == 0) return;
    LONG off = InterlockedExchangeAdd(&g_TracePos, (LONG)len);
    if (off >= 0 && off + (LONG)len < (LONG)sizeof(g_Trace) - 1) {
        RtlCopyMemory(g_Trace + off, msg, len);
        InterlockedExchange(&g_TraceDirty, 1);
    } else if (off >= (LONG)sizeof(g_Trace) - 1) {
        InterlockedExchange(&g_TracePos, (LONG)sizeof(g_Trace) - 1);
    }
}

static void LogHex(const char *lbl, ULONG v1, ULONG v2) {
    static const char hx[] = "0123456789ABCDEF";
    char b[112]; ULONG p = 0;
    ULONG ms = RelMs();
    b[p++] = '[';
    for (int i = 20; i >= 0; i -= 4) b[p++] = hx[(ms >> i) & 0xFu];
    b[p++] = ']'; b[p++] = ' ';
    while (*lbl && p < 70) b[p++] = *lbl++;
    b[p++] = ' ';
    for (int i = 28; i >= 0; i -= 4) b[p++] = hx[(v1 >> i) & 0xFu];
    b[p++] = ' ';
    for (int i = 28; i >= 0; i -= 4) b[p++] = hx[(v2 >> i) & 0xFu];
    b[p++] = '\r'; b[p++] = '\n'; b[p] = 0;
    LogLine(b);
}

static void LogBytes(const char *lbl, const UCHAR *data, ULONG len) {
    static const char hx[] = "0123456789ABCDEF";
    char b[208]; ULONG p = 0;
    ULONG ms = RelMs();
    b[p++] = '[';
    for (int i = 20; i >= 0; i -= 4) b[p++] = hx[(ms >> i) & 0xFu];
    b[p++] = ']'; b[p++] = ' ';
    while (*lbl && p < 52) b[p++] = *lbl++;
    b[p++] = ':';
    ULONG n = (len > 40u) ? 40u : len;
    for (ULONG i = 0; i < n && p + 3 < sizeof(b) - 3; i++) {
        b[p++] = ' ';
        b[p++] = hx[(data[i] >> 4) & 0xFu];
        b[p++] = hx[data[i] & 0xFu];
    }
    b[p++] = '\r'; b[p++] = '\n'; b[p] = 0;
    LogLine(b);
}

static ULONG ReadPhys32(ULONGLONG physAddr) {
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)(physAddr & ~0xFFFULL);
    ULONG off = (ULONG)(physAddr & 0xFFFu);
    PVOID p = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    if (!p) return 0xDEAD0000u;
    ULONG v = READ_REGISTER_ULONG((volatile ULONG *)((UCHAR *)p + off));
    MmUnmapIoSpace(p, 0x1000);
    return v;
}

static void LogHwSnap(const char *tag, volatile ULONG *s) {
    ULONG v2 = ReadPhys32(0x00152010ULL);
    ULONG g76 = ReadPhys32(0x0F14C000ULL);
    ULONG g78 = ReadPhys32(0x0F14E000ULL);
    ULONG g80 = ReadPhys32(0x0F150004ULL);
    ULONG g81 = ReadPhys32(0x0F151004ULL);
    ULONG g81c = ReadPhys32(0x0F151000ULL);
    LogHex(tag, v2, (g81c << 16) | ((g81 & 0xFu) << 8) | (g80 & 0xFu));
    LogHex("SNAP_GPIO", g76, g78);
    if (s && (v2 & 0x040Fu) == 0x040Fu) {
        LogHex("SNAP_SE_STAT", READ_REGISTER_ULONG(s + (0x040 / 4)), READ_REGISTER_ULONG(s + (0x064 / 4)));
        LogHex("SNAP_SE_CLK",  READ_REGISTER_ULONG(s + (0x048 / 4)), READ_REGISTER_ULONG(s + (0x814 / 4)));
        LogHex("SNAP_SE_IRQ",  READ_REGISTER_ULONG(s + (0x610 / 4)), READ_REGISTER_ULONG(s + (0x640 / 4)));
        LogHex("SNAP_SE_FIFO", READ_REGISTER_ULONG(s + (0x800 / 4)), READ_REGISTER_ULONG(s + (0x804 / 4)));
    }
}

static UCHAR *ReadWholeFile(PCWSTR pathStr, ULONG *outLen) {
    UNICODE_STRING path; OBJECT_ATTRIBUTES oa; IO_STATUS_BLOCK iosb; HANDLE h = NULL;
    RtlInitUnicodeString(&path, pathStr);
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateFile(&h, FILE_GENERIC_READ, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                                 FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0))) {
        return NULL;
    }
    FILE_STANDARD_INFORMATION fsi;
    if (!NT_SUCCESS(ZwQueryInformationFile(h, &iosb, &fsi, sizeof(fsi), FileStandardInformation)) ||
        fsi.EndOfFile.QuadPart <= 0 || fsi.EndOfFile.QuadPart > 512 * 1024) {
        ZwClose(h);
        return NULL;
    }
    ULONG sz = (ULONG)fsi.EndOfFile.QuadPart;
    UCHAR *buf = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sz, 'wFtB');
    if (buf) {
        if (!NT_SUCCESS(ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, sz, NULL, NULL))) {
            ExFreePoolWithTag(buf, 'wFtB');
            buf = NULL;
        } else {
            *outLen = (ULONG)iosb.Information;
        }
    }
    ZwClose(h);
    return buf;
}

static void UartDrainRx(volatile ULONG *s) {
    if (!s) return;
    for (ULONG i = 0; i < 4096u; i++) {
        if (!(READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu)) break;
        (void)READ_REGISTER_ULONG(s + (0x780 / 4));
    }
}

static BOOLEAN UartTxRaw(volatile ULONG *s, const UCHAR *data, ULONG len) {
    if (!s || len == 0) return FALSE;
    ULONG st0 = READ_REGISTER_ULONG(s + (0x040 / 4));
    if (st0 & 1u) {
        LogHex("TX_PRE_BUSY", st0, READ_REGISTER_ULONG(s + (0x064 / 4)));
        WRITE_REGISTER_ULONG(s + (0x604 / 4), 4u); /* M_CMD_CANCEL */
        StallUs(200);
        if (READ_REGISTER_ULONG(s + (0x040 / 4)) & 1u) {
            WRITE_REGISTER_ULONG(s + (0x604 / 4), 2u); /* M_CMD_ABORT */
            StallUs(200);
        }
    }
    WRITE_REGISTER_ULONG(s + (0x618 / 4), 0xFFFFFFFFu); /* M_IRQ_CLEAR */
    WRITE_REGISTER_ULONG(s + (0x270 / 4), len);         /* TX_TRANS_LEN */
    WRITE_REGISTER_ULONG(s + (0x600 / 4), 0x08000000u); /* M_CMD0 = UART_START_TX */
    ULONG sent = 0;
    ULONGLONG t0 = NowUs();
    while (sent < len && (NowUs() - t0) < 300000ULL) {
        ULONG txCnt = READ_REGISTER_ULONG(s + (0x800 / 4)) & 0x0FFFFFFFu;
        if (txCnt < 12u) {
            WRITE_REGISTER_ULONG(s + (0x700 / 4), data[sent++]);
        } else {
            StallUs(5);
        }
    }
    BOOLEAN done = FALSE;
    ULONGLONG t1 = NowUs();
    while ((NowUs() - t1) < 300000ULL) {
        if (READ_REGISTER_ULONG(s + (0x610 / 4)) & 1u) { done = TRUE; break; }
        StallUs(5);
    }
    if (!done || sent != len) {
        LogHex("TX_FAIL", (sent << 16) | (len & 0xFFFFu), READ_REGISTER_ULONG(s + (0x064 / 4)));
        LogHex("TX_FAIL_SE", READ_REGISTER_ULONG(s + (0x040 / 4)), READ_REGISTER_ULONG(s + (0x610 / 4)));
    }
    WRITE_REGISTER_ULONG(s + (0x618 / 4), 0xFFFFFFFFu);
    return (sent == len && done);
}

/* Fast intra-packet read: spins with 20 us stalls up to 2 ms, then sleeps 1 ms,
 * using real CNTVCT_EL0 wall-clock microseconds so timeoutMs is exact at any timer res. */
static BOOLEAN UartReadByteFast(volatile ULONG *s, UCHAR *out, ULONG timeoutMs, volatile LONG *stopFlag) {
    if (READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu) {
        *out = (UCHAR)(READ_REGISTER_ULONG(s + (0x780 / 4)) & 0xFFu);
        return TRUE;
    }
    ULONGLONG t0 = NowUs();
    ULONGLONG limitUs = (ULONGLONG)timeoutMs * 1000ULL;
    for (;;) {
        if (stopFlag && *stopFlag) return FALSE;
        if (READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu) {
            *out = (UCHAR)(READ_REGISTER_ULONG(s + (0x780 / 4)) & 0xFFu);
            return TRUE;
        }
        ULONGLONG elapsed = NowUs() - t0;
        if (elapsed >= limitUs) return FALSE;
        if (elapsed < 2000ULL) {
            StallUs(20);
        } else {
            SleepMs(1);
        }
    }
}

/* Low-CPU idle wait for the first byte of the next incoming H4 packet. */
static BOOLEAN UartReadByteIdle(volatile ULONG *s, UCHAR *out, ULONG polls, volatile LONG *stopFlag) {
    for (ULONG t = 0; t < polls; t++) {
        if (stopFlag && *stopFlag) return FALSE;
        if (READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu) {
            *out = (UCHAR)(READ_REGISTER_ULONG(s + (0x780 / 4)) & 0xFFu);
            return TRUE;
        }
        SleepMs(1);
    }
    return FALSE;
}

/* Synchronously read one framed H4 Event packet: 04 <evt> <plen> <payload[plen]>.
 * Properly frames and skips any interleaved H4 ACL (0x02, e.g. QCA 0x2EDC diag logs)
 * or SCO (0x03) packets so H4 framing is never lost. Returns bytes incl. 0x04, or 0 on timeout. */
static ULONG WaitHciEvent(volatile ULONG *s, UCHAR *buf, ULONG maxLen, ULONG timeoutMs) {
    if (!s || !buf || maxLen < 4u) return 0;
    UCHAR skipped[16]; ULONG sk = 0;
    ULONG aclSkipped = 0;
    ULONGLONG deadline = NowUs() + (ULONGLONG)timeoutMs * 1000ULL;
    for (ULONG tries = 0; tries < 256u; tries++) {
        ULONGLONG now = NowUs();
        if (now >= deadline) {
            if (sk > 0) LogBytes("RX_SKIPPED_TMO", skipped, sk);
            if (aclSkipped > 0) LogHex("BOOT_ACL_SKIPPED_TMO", aclSkipped, 0);
            return 0;
        }
        ULONG remMs = (ULONG)((deadline - now + 999ULL) / 1000ULL);
        UCHAR b = 0;
        if (!UartReadByteFast(s, &b, remMs, NULL)) {
            if (sk > 0) LogBytes("RX_SKIPPED_TMO", skipped, sk);
            if (aclSkipped > 0) LogHex("BOOT_ACL_SKIPPED_TMO", aclSkipped, 0);
            return 0;
        }
        if (b == BTPKT_ACL) {
            UCHAR ah[4] = {0};
            if (!UartReadByteFast(s, &ah[0], 300, NULL) ||
                !UartReadByteFast(s, &ah[1], 300, NULL) ||
                !UartReadByteFast(s, &ah[2], 300, NULL) ||
                !UartReadByteFast(s, &ah[3], 300, NULL)) return 0;
            ULONG alen = (ULONG)ah[2] | ((ULONG)ah[3] << 8);
            if (alen > 1028u) {
                LogHex("BOOT_BAD_ACL_LEN", ((ULONG)ah[1] << 8) | ah[0], alen);
                return 0;
            }
            UCHAR dummy = 0;
            for (ULONG i = 0; i < alen; i++) {
                if (NowUs() >= deadline || !UartReadByteFast(s, &dummy, 200, NULL)) return 0;
            }
            aclSkipped++;
            if (aclSkipped <= 4u) {
                LogHex("BOOT_SKIP_ACL", ((ULONG)ah[1] << 8) | ah[0], alen);
            }
            continue;
        }
        if (b == BTPKT_SCO) {
            UCHAR sh[3] = {0};
            if (!UartReadByteFast(s, &sh[0], 300, NULL) ||
                !UartReadByteFast(s, &sh[1], 300, NULL) ||
                !UartReadByteFast(s, &sh[2], 300, NULL)) return 0;
            UCHAR dummy = 0;
            for (ULONG i = 0; i < sh[2]; i++) {
                if (NowUs() >= deadline || !UartReadByteFast(s, &dummy, 200, NULL)) return 0;
            }
            continue;
        }
        if (b == HCI_IBS_WAKE_IND) {
            UCHAR ack = HCI_IBS_WAKE_ACK;
            (void)UartTxRaw(s, &ack, 1u);
            continue;
        }
        if (b == HCI_IBS_SLEEP_IND || b == HCI_IBS_WAKE_ACK) {
            continue;
        }
        if (b != BTPKT_EVT) {
            if (sk < sizeof(skipped)) skipped[sk++] = b;
            continue;
        }
        if (sk > 0) { LogBytes("RX_SKIPPED", skipped, sk); sk = 0; }
        if (aclSkipped > 0) { LogHex("BOOT_ACL_SKIPPED", aclSkipped, 0); aclSkipped = 0; }
        UCHAR evt = 0, plen = 0;
        if (!UartReadByteFast(s, &evt, 300, NULL)) return 0;
        if (!UartReadByteFast(s, &plen, 300, NULL)) return 0;
        if (3u + (ULONG)plen > maxLen) return 0;
        buf[0] = BTPKT_EVT;
        buf[1] = evt;
        buf[2] = plen;
        for (ULONG i = 0; i < plen; i++) {
            if (!UartReadByteFast(s, &buf[3u + i], 300, NULL)) return 0;
        }
        return 3u + (ULONG)plen;
    }
    return 0;
}

/* Wait for a Command Complete (0x0E) matching opcode (opLo, opHi), logging & skipping
 * any intermediate Vendor Specific (0xFF) or unsolicited events during FW/NVM boot. */
static ULONG WaitCmdComplete(volatile ULONG *s, UCHAR opLo, UCHAR opHi, UCHAR *buf, ULONG maxLen, ULONG timeoutMs) {
    for (ULONG tries = 0; tries < 64u; tries++) {
        ULONG elen = WaitHciEvent(s, buf, maxLen, timeoutMs);
        if (elen == 0) return 0;
        if (elen >= 7u && buf[1] == 0x0Eu && buf[4] == opLo && buf[5] == opHi) {
            return elen;
        }
        LogBytes("BOOT_EVT_SKIP", buf, elen);
    }
    return 0;
}

/* In-place patch of QCA NVM TLV tags (mirrors Linux drivers/bluetooth/btqca.c qca_tlv_check_data). */
static void PatchNvmTags(UCHAR *nv, ULONG nvLen, UCHAR baudCode) {
    if (!nv || nvLen < 4u) return;
    ULONG hdr0 = (ULONG)nv[0] | ((ULONG)nv[1] << 8) | ((ULONG)nv[2] << 16) | ((ULONG)nv[3] << 24);
    UCHAR type = (UCHAR)(hdr0 & 0xFFu);
    ULONG bodyLen = hdr0 >> 8;
    ULONG off = 4u;
    if (type == 4u) {
        if (nvLen < 8u) return;
        ULONG hdr1 = (ULONG)nv[4] | ((ULONG)nv[5] << 8) | ((ULONG)nv[6] << 16) | ((ULONG)nv[7] << 24);
        type = (UCHAR)(hdr1 & 0xFFu);
        bodyLen = hdr1 >> 8;
        off = 8u;
    }
    if (type != 2u || off + bodyLen > nvLen) {
        LogHex("NVM_HDR_UNEXP", type, bodyLen);
        return;
    }
    ULONG idx = off, end = off + bodyLen;
    ULONG patched = 0;
    while (idx + 12u <= end) {
        USHORT tid  = (USHORT)nv[idx] | ((USHORT)nv[idx + 1] << 8);
        USHORT tlen = (USHORT)nv[idx + 2] | ((USHORT)nv[idx + 3] << 8);
        if (idx + 12u + tlen > end) break;
        UCHAR *d = nv + idx + 12u;
        if (tid == EDL_TAG_HCI && tlen >= 3u) {
            UCHAR old0 = d[0], old1 = d[1];
            d[0] &= (UCHAR)~0x80u; /* disable software IBS (no 0xFD/0xFE/0xFC framing) */
            d[1] = baudCode;       /* WCN7850 baud code in data[1] */
            LogHex("NVM_PATCH_HCI", ((ULONG)old0 << 8) | old1, ((ULONG)d[0] << 8) | d[1]);
            patched++;
        } else if (tid == EDL_TAG_DEEP_SLEEP && tlen >= 1u) {
            UCHAR old0 = d[0];
            d[0] &= (UCHAR)~0x01u; /* disable deep sleep while IBS is disabled */
            LogHex("NVM_PATCH_SLEEP", old0, d[0]);
            patched++;
        } else if (tid == EDL_TAG_BD_ADDR && tlen == 6u) {
            /* Replace QCA ROM placeholder AD-5A-00-00-00-00 with valid locally-administered unicast MAC */
            if (d[0] == 0xADu && d[1] == 0x5Au && d[2] == 0x00u && d[3] == 0x00u && d[4] == 0x00u && d[5] == 0x00u) {
                static const UCHAR mac[6] = { 0x01u, 0x11u, 0x50u, 0x78u, 0x4Fu, 0x22u }; /* 22:4F:78:50:11:01 */
                RtlCopyMemory(d, mac, 6u);
                LogLine("NVM_PATCH_BDADDR: 22:4F:78:50:11:01\r\n");
                patched++;
            }
        }
        idx += 12u + (ULONG)tlen;
    }
    LogHex("NVM_PATCH_DONE", patched, bodyLen);
}

/* Download a QCA TLV file (rampatch or NVM) starting at offset 0 in <=243-byte chunks using
 * EDL_PATCH_TLV_REQ (0x1E). When skipNonFinalAck is TRUE (rampatch download_mode == 3),
 * only the final segment expects a Command Complete ACK; for NVM every segment is ACKed. */
static BOOLEAN SendTlvBuffer(volatile ULONG *s, const UCHAR *fw, ULONG len, BOOLEAN skipNonFinalAck, const char *tag, ULONGLONG bootDeadlineUs) {
    if (!s || !fw || len < 4u) return FALSE;
    UCHAR pkt[260];
    UCHAR ev[64];
    ULONG off = 0, segs = 0, acks = 0, errs = 0;
    while (off < len) {
        if (NowUs() >= bootDeadlineUs) {
            LogHex("TLV_DEADLINE_EXCEEDED", segs, off);
            return FALSE;
        }
        ULONG chunk = len - off;
        if (chunk > QCA_MAX_TLV_SEG) chunk = QCA_MAX_TLV_SEG;
        BOOLEAN isLast = (off + chunk >= len);

        pkt[0] = BTPKT_CMD;
        pkt[1] = 0x00u; /* EDL_PATCH_CMD_OPCODE = 0xFC00 */
        pkt[2] = 0xFCu;
        pkt[3] = (UCHAR)(chunk + 2u);
        pkt[4] = EDL_PATCH_TLV_REQ; /* 0x1E */
        pkt[5] = (UCHAR)chunk;
        RtlCopyMemory(pkt + 6, fw + off, chunk);

        if (!UartTxRaw(s, pkt, chunk + 6u)) {
            LogHex("TLV_TX_FAIL", segs, off);
            return FALSE;
        }
        segs++;
        if (!skipNonFinalAck || isLast) {
            ULONG elen = WaitCmdComplete(s, 0x00u, 0xFCu, ev, sizeof(ev), isLast ? 3000u : 1200u);
            if (elen < 7u) {
                UCHAR raw[32]; ULONG rn = 0;
                while (rn < 32u && (READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu)) {
                    raw[rn++] = (UCHAR)(READ_REGISTER_ULONG(s + (0x780 / 4)) & 0xFFu);
                }
                LogHex("TLV_ACK_TMO", segs, READ_REGISTER_ULONG(s + (0x640 / 4)));
                LogHex("TLV_TMO_STAT", READ_REGISTER_ULONG(s + (0x040 / 4)), READ_REGISTER_ULONG(s + (0x804 / 4)));
                if (rn > 0) LogBytes("TLV_TMO_RAW", raw, rn);
                if (isLast) {
                    /* Probe whether controller accepted final NVM and moved past EDL */
                    LogLine("TLV_LAST_TMO: probing HCI_RESET...\r\n");
                    FlushTraceFile();
                    break;
                }
                errs++;
                return FALSE;
            }
            if (ev[6] != 0x00u) {
                LogBytes("TLV_ACK_ERR", ev, elen);
                errs++;
                return FALSE;
            }
            if (segs <= 2u || segs >= 37u || isLast) LogBytes("TLV_SEG_ACK", ev, elen);
            acks++;
        }
        off += chunk;
    }
    LogHex(tag, segs, acks);
    return (errs == 0);
}

static void EnsureGccAndGpio(void) {
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = 0x00152000ULL;
    PVOID pGcc = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    if (pGcc) {
        volatile ULONG *v2 = (volatile ULONG *)((UCHAR *)pGcc + 0x10);
        WRITE_REGISTER_ULONG(v2, READ_REGISTER_ULONG(v2) | 0x040Fu);
        SleepMs(2);
        MmUnmapIoSpace(pGcc, 0x1000);
    }
    for (ULONG g = 76; g <= 79; g++) {
        pa.QuadPart = 0x0F100000ULL + (ULONGLONG)g * 0x1000ULL;
        PVOID pg = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
        if (pg) {
            WRITE_REGISTER_ULONG((volatile ULONG *)pg, (g == 76 || g == 79) ? 0x07u : 0x04u);
            MmUnmapIoSpace(pg, 0x1000);
        }
    }
}

static void ConfigureGeniUart115200(volatile ULONG *s) {
    WRITE_REGISTER_ULONG(s + (0x020 / 4), 1u);          /* SE_GENI_FORCE_DEFAULT */
    SleepMs(1);
    WRITE_REGISTER_ULONG(s + (0x258 / 4), 0u);          /* UART_TX_TRANS_CFG (HW CTS enabled) */
    WRITE_REGISTER_ULONG(s + (0x260 / 4), 0x0000000Fu); /* TX_PACKING_CFG0 (1 byte/word) */
    WRITE_REGISTER_ULONG(s + (0x264 / 4), 0u);
    WRITE_REGISTER_ULONG(s + (0x284 / 4), 0x0000000Fu); /* RX_PACKING_CFG0 (1 byte/word) */
    WRITE_REGISTER_ULONG(s + (0x288 / 4), 0u);
    WRITE_REGISTER_ULONG(s + (0x25C / 4), 0u);
    WRITE_REGISTER_ULONG(s + (0x268 / 4), 8u);          /* UART_TX_WORD_LEN = 8 */
    WRITE_REGISTER_ULONG(s + (0x26C / 4), 0u);          /* UART_TX_STOP_BIT_LEN = 1 stop */
    WRITE_REGISTER_ULONG(s + (0x280 / 4), 0u);          /* UART_RX_TRANS_CFG */
    WRITE_REGISTER_ULONG(s + (0x28C / 4), 8u);          /* UART_RX_WORD_LEN = 8 */
    WRITE_REGISTER_ULONG(s + (0x294 / 4), 0x160u);      /* UART_RX_STALE_CNT */
    WRITE_REGISTER_ULONG(s + (0x274 / 4), 0u);          /* UART_TX_PARITY_CFG */
    WRITE_REGISTER_ULONG(s + (0x048 / 4), (10u << 4) | 1u); /* M_SER_CLK_CFG: 115200 */
    WRITE_REGISTER_ULONG(s + (0x04C / 4), (10u << 4) | 1u); /* S_SER_CLK_CFG: 115200 */
    WRITE_REGISTER_ULONG(s + (0x814 / 4), 10u);         /* SE_GENI_RX_RFR_WATERMARK: deassert RTS at 10/16 B */
    WRITE_REGISTER_ULONG(s + (0x648 / 4), 0xFFFFFFFFu); /* S_IRQ_CLEAR */
    WRITE_REGISTER_ULONG(s + (0x630 / 4), 0x08000000u); /* S_CMD0 = UART_START_READ */
    SleepMs(5);
}

static BOOLEAN BootWcn7850(PBT_DEV_EXT ext) {
    PHYSICAL_ADDRESS pa;
    UCHAR ev[128];
    ULONG elen;

    pa.QuadPart = 0x00898000ULL;
    ext->SeBase = (volatile ULONG *)MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    if (!ext->SeBase) return FALSE;
    volatile ULONG *s = ext->SeBase;

    /* Snapshot hardware state BEFORE touching clocks/GPIOs so we see any prior wedge/reset! */
    LogHwSnap("BOOT_ENTRY", s);
    FlushTraceFile();

    EnsureGccAndGpio();

    /* Fast-path check: ONLY skip cold boot if WCN7850 is ALREADY running patched firmware
     * (HCI_Subversion != 0x43FB bare ROM) and responds cleanly to HCI_Read_Local_Version + HCI_Reset. */
    if ((READ_REGISTER_ULONG(s + (0x048 / 4)) & 0xFFu) == ((10u << 4) | 1u)) {
        WRITE_REGISTER_ULONG(s + (0x814 / 4), 10u);
        UartDrainRx(s);
        UCHAR cmdVerLoc[4] = { 0x01, 0x01, 0x10, 0x00 };
        UartTxRaw(s, cmdVerLoc, 4);
        elen = WaitHciEvent(s, ev, sizeof(ev), 200);
        if (elen >= 15u && ev[1] == 0x0Eu && ev[4] == 0x01u && ev[5] == 0x10u && ev[6] == 0x00u) {
            USHORT subver = (USHORT)ev[13] | ((USHORT)ev[14] << 8);
            LogHex("FASTPATH_SUBVER", subver, elen);
            if (subver != 0x43FBu && subver != 0x0000u) {
                UCHAR cmdRstFast[4] = { 0x01, 0x03, 0x0C, 0x00 };
                UartTxRaw(s, cmdRstFast, 4);
                elen = WaitHciEvent(s, ev, sizeof(ev), 500);
                if (elen >= 7u && ev[1] == 0x0Eu && ev[6] == 0x00u) {
                    LogLine("OpenBtTransport: WCN7850 FAST-PATH PATCHED READY\r\n");
                    FlushTraceFile();
                    return TRUE;
                }
            }
        }
    }

    /* Cold boot: pulse GPIO 81 (BT_EN) LOW -> HIGH (leave GPIO 80 WL_EN untouched!) */
    LogLine("OpenBtTransport: Cold-booting WCN7850 v2.0...\r\n");
    FlushTraceFile();
    pa.QuadPart = 0x0F100000ULL + 81ULL * 0x1000ULL;
    PVOID pg81 = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    if (pg81) {
        WRITE_REGISTER_ULONG((volatile ULONG *)pg81 + 1, 0u);
        WRITE_REGISTER_ULONG((volatile ULONG *)pg81, 0x200u);
        SleepMs(30);
        WRITE_REGISTER_ULONG((volatile ULONG *)pg81 + 1, 2u);
        MmUnmapIoSpace(pg81, 0x1000);
    }
    SleepMs(150);

    ConfigureGeniUart115200(s);
    UartDrainRx(s);

    /* 1. EDL_PATCH_VER_REQ (0x19) */
    UCHAR cmdVer[5] = { 0x01, 0x00, 0xFC, 0x01, EDL_PATCH_VER_REQ };
    UartTxRaw(s, cmdVer, 5);
    elen = WaitCmdComplete(s, 0x00u, 0xFCu, ev, sizeof(ev), 1500);
    if (elen == 0) {
        LogLine("OpenBtTransport: EDL_VER timeout\r\n");
        FlushTraceFile();
        return FALSE;
    }
    LogBytes("EDL_VER", ev, elen);
    FlushTraceFile();

    /* 2. Download rampatch hmtbtfw20.tlv (hard 35 s wall-clock budget prevents bootlogo hangs) */
    ULONGLONG bootDeadlineUs = NowUs() + 35000000ULL;
    ULONG fwLen = 0;
    UCHAR *fw = ReadWholeFile(L"\\??\\C:\\OpenG81\\bt_fw\\hmtbtfw20.tlv", &fwLen);
    if (!fw || fwLen < 32u) {
        if (fw) ExFreePoolWithTag(fw, 'wFtB');
        LogLine("OpenBtTransport: hmtbtfw20.tlv missing\r\n");
        FlushTraceFile();
        return FALSE;
    }
    UCHAR dlMode = fw[14]; /* tlv_type_patch.download_mode: 3 = QCA_SKIP_EVT_VSE_CC */
    LogHex("FW_HDR", fwLen, dlMode);
    FlushTraceFile();
    BOOLEAN fwOk = SendTlvBuffer(s, fw, fwLen, (dlMode == 1u || dlMode == 3u), "FW_DL_OK", bootDeadlineUs);
    ExFreePoolWithTag(fw, 'wFtB');
    if (!fwOk) {
        LogLine("OpenBtTransport: hmtbtfw20.tlv download FAILED\r\n");
        FlushTraceFile();
        return FALSE;
    }

    /* 3. Wait 20 ms per btqca.c, then query post-rampatch BOARD_ID (0x23) */
    SleepMs(20);
    UartDrainRx(s);
    UCHAR cmdBid[5] = { 0x01, 0x00, 0xFC, 0x01, EDL_GET_BID_REQ };
    UartTxRaw(s, cmdBid, 5);
    USHORT bid = 0;
    elen = WaitCmdComplete(s, 0x00u, 0xFCu, ev, sizeof(ev), 1500);
    if (elen > 0) {
        LogBytes("BOARD_ID", ev, elen);
        if (elen >= 11u && ev[6] == 0x00u && ev[7] == EDL_GET_BID_REQ) {
            bid = ((USHORT)ev[9] << 8) | (USHORT)ev[10];
        }
    }
    LogHex("BOARD_ID_VAL", bid, elen);

    /* 4. Load board-specific hmtnv20.bXXX (if bid != 0/FFFF and present), else hmtnv20.bin */
    ULONG nvLen = 0;
    UCHAR *nv = NULL;
    if (bid != 0x0000u && bid != 0xFFFFu) {
        static const WCHAR hxW[] = L"0123456789abcdef";
        WCHAR nvPath[64] = L"\\??\\C:\\OpenG81\\bt_fw\\hmtnv20.b";
        ULONG p = 0; while (nvPath[p]) p++;
        if (bid >= 0x100u) {
            if (bid >= 0x1000u) nvPath[p++] = hxW[(bid >> 12) & 0xFu];
            nvPath[p++] = hxW[(bid >> 8) & 0xFu];
        }
        nvPath[p++] = hxW[(bid >> 4) & 0xFu];
        nvPath[p++] = hxW[bid & 0xFu];
        nvPath[p] = 0;
        nv = ReadWholeFile(nvPath, &nvLen);
        if (nv) LogHex("NVM_BOARD_LOADED", bid, nvLen);
    }
    if (!nv) {
        nv = ReadWholeFile(L"\\??\\C:\\OpenG81\\bt_fw\\hmtnv20.bin", &nvLen);
        if (nv) LogHex("NVM_DEFAULT_LOADED", bid, nvLen);
    }
    if (!nv || nvLen < 16u) {
        if (nv) ExFreePoolWithTag(nv, 'wFtB');
        LogLine("OpenBtTransport: hmtnv20 missing\r\n");
        FlushTraceFile();
        return FALSE;
    }

    /* Patch Tag 17 (IBS off, 115200 baud), Tag 27 (deep sleep off), Tag 2 (valid BD_ADDR) */
    PatchNvmTags(nv, nvLen, QCA_BAUD_115200);
    BOOLEAN nvOk = SendTlvBuffer(s, nv, nvLen, FALSE, "NV_DL_OK", bootDeadlineUs);
    ExFreePoolWithTag(nv, 'wFtB');
    if (!nvOk) {
        LogLine("OpenBtTransport: hmtnv20 download FAILED\r\n");
        FlushTraceFile();
        return FALSE;
    }

    /* 5. Disable SoC logging immediately (QCA_DISABLE_LOGGING 0xFC17, subop 0x14, 0x00) */
    UCHAR cmdNoLog[6] = { 0x01, 0x17, 0xFC, 0x02, 0x14, 0x00 };
    UartTxRaw(s, cmdNoLog, 6);
    elen = WaitCmdComplete(s, 0x17u, 0xFCu, ev, sizeof(ev), 1500);
    LogBytes("DISABLE_LOG", ev, elen);

    /* 6. HCI_Reset (activates downloaded rampatch + NVM!) */
    UCHAR cmdRst[4] = { 0x01, 0x03, 0x0C, 0x00 };
    UartTxRaw(s, cmdRst, 4);
    elen = WaitCmdComplete(s, 0x03u, 0x0Cu, ev, sizeof(ev), 2500);
    LogBytes("HCI_RESET", ev, elen);
    if (elen < 7u || ev[6] != 0x00u) {
        LogLine("OpenBtTransport: HCI_RESET failed after FW+NVM\r\n");
        FlushTraceFile();
        return FALSE;
    }

    /* 7. Verify FW build info, Local Version (must show patch_ver 0x560B!), and BD_ADDR */
    UCHAR cmdBld[5] = { 0x01, 0x00, 0xFC, 0x01, EDL_GET_BUILD_INFO };
    UartTxRaw(s, cmdBld, 5);
    elen = WaitCmdComplete(s, 0x00u, 0xFCu, ev, sizeof(ev), 1500);
    LogBytes("FW_BUILD_INFO", ev, elen);

    UCHAR cmdLocVer[4] = { 0x01, 0x01, 0x10, 0x00 };
    UartTxRaw(s, cmdLocVer, 4);
    elen = WaitCmdComplete(s, 0x01u, 0x10u, ev, sizeof(ev), 1500);
    LogBytes("HCI_LOCAL_VER", ev, elen);

    UCHAR cmdBd[4] = { 0x01, 0x09, 0x10, 0x00 };
    UartTxRaw(s, cmdBd, 4);
    elen = WaitCmdComplete(s, 0x09u, 0x10u, ev, sizeof(ev), 1500);
    LogBytes("HCI_BD_ADDR", ev, elen);

    LogHwSnap("BOOT_DONE", s);
    LogLine("OpenBtTransport: WCN7850 BT 5.3 FW+NVM READY\r\n");
    FlushTraceFile();
    return TRUE;
}

static NTSTATUS CompleteReadIrp(PIRP irp, const RX_PKT *pkt) {
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PBTHX_HCI_READ_WRITE_CONTEXT outCtx = (PBTHX_HCI_READ_WRITE_CONTEXT)(irp->UserBuffer ? irp->UserBuffer : irp->AssociatedIrp.SystemBuffer);
    ULONG need = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + pkt->Len;
    NTSTATUS st;
    if (!outCtx || outLen < need) {
        st = STATUS_BUFFER_TOO_SMALL;
        irp->IoStatus.Status = st;
        irp->IoStatus.Information = 0;
    } else {
        outCtx->DataLen = pkt->Len;
        outCtx->Type    = pkt->Type;
        RtlCopyMemory(outCtx->Data, pkt->Data, pkt->Len);
        st = STATUS_SUCCESS;
        irp->IoStatus.Status = st;
        irp->IoStatus.Information = need;
        ULONG hdr = (pkt->Len >= 2) ? ((ULONG)pkt->Data[0] | ((ULONG)pkt->Data[1] << 8)) : 0;
        if (pkt->Type == BTPKT_EVT && pkt->Len >= 5 && pkt->Data[0] == 0x0Eu) {
            hdr |= ((ULONG)pkt->Data[3] << 16) | ((ULONG)pkt->Data[4] << 24);
        } else if (pkt->Type == BTPKT_EVT && pkt->Len >= 3 && pkt->Data[0] == 0x3Eu) {
            hdr |= ((ULONG)pkt->Data[2] << 16); /* LE Meta subevent (0x02=Adv, 0x0D=ExtAdv) */
        }
        static volatile LONG rdLogCount = 0;
        if (InterlockedIncrement(&rdLogCount) <= 120) {
            LogHex("BTHX_RD_DONE", ((ULONG)pkt->Type << 16) | (pkt->Len & 0xFFFFu), hdr);
        }
    }
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static void CancelPendingTxIrp(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PBT_DEV_EXT ext = (PBT_DEV_EXT)DevObj->DeviceExtension;
    KIRQL oldIrql;
    IoReleaseCancelSpinLock(Irp->CancelIrql);
    KeAcquireSpinLock(&ext->TxQueueLock, &oldIrql);
    RemoveEntryList(&Irp->Tail.Overlay.ListEntry);
    KeReleaseSpinLock(&ext->TxQueueLock, oldIrql);
    Irp->IoStatus.Status = STATUS_CANCELLED;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
}

static void CancelListIrps(PKSPIN_LOCK Lock, PLIST_ENTRY ListHead) {
    KIRQL oldIrql;
    for (;;) {
        PIRP irp = NULL;
        KeAcquireSpinLock(Lock, &oldIrql);
        while (!IsListEmpty(ListHead)) {
            PLIST_ENTRY e = RemoveHeadList(ListHead);
            PIRP cand = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
            if (IoSetCancelRoutine(cand, NULL) != NULL) {
                irp = cand;
                break;
            }
            InitializeListHead(&cand->Tail.Overlay.ListEntry);
        }
        KeReleaseSpinLock(Lock, oldIrql);
        if (!irp) break;
        irp->IoStatus.Status = STATUS_CANCELLED;
        irp->IoStatus.Information = 0;
        IoCompleteRequest(irp, IO_NO_INCREMENT);
    }
}

static volatile ULONG g_LastRxMs = 0;
static volatile ULONG g_OtherLogged = 0;

static void BtTxWorker(PVOID Context) {
    PBT_DEV_EXT ext = (PBT_DEV_EXT)Context;
    LARGE_INTEGER dt;
    dt.QuadPart = -500000LL; /* 50 ms */
    while (!ext->StopWorker) {
        KeWaitForSingleObject(&ext->TxEvent, Executive, KernelMode, FALSE, &dt);
        for (;;) {
            if (ext->StopWorker) break;
            KIRQL oldIrql;
            PIRP irp = NULL;
            KeAcquireSpinLock(&ext->TxQueueLock, &oldIrql);
            while (!IsListEmpty(&ext->PendingTxIrps)) {
                PLIST_ENTRY e = RemoveHeadList(&ext->PendingTxIrps);
                PIRP cand = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
                if (IoSetCancelRoutine(cand, NULL) != NULL) {
                    irp = cand;
                    break;
                }
                InitializeListHead(&cand->Tail.Overlay.ListEntry);
            }
            KeReleaseSpinLock(&ext->TxQueueLock, oldIrql);
            if (!irp) break;

            PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
            ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
            PVOID inBuf = sp->Parameters.DeviceIoControl.Type3InputBuffer ? sp->Parameters.DeviceIoControl.Type3InputBuffer : irp->AssociatedIrp.SystemBuffer;
            PVOID outBuf = irp->UserBuffer ? irp->UserBuffer : irp->AssociatedIrp.SystemBuffer;
            PBTHX_HCI_READ_WRITE_CONTEXT ctx = (PBTHX_HCI_READ_WRITE_CONTEXT)inBuf;
            ULONG dlen = ctx ? ctx->DataLen : 0;

            if (!ctx || dlen > 1030u || !ext->HwReady || !ext->SeBase || InterlockedCompareExchange(&ext->PowerPaused, 0, 0)) {
                irp->IoStatus.Status = STATUS_INVALID_DEVICE_STATE;
                irp->IoStatus.Information = 0;
                IoCompleteRequest(irp, IO_NO_INCREMENT);
                continue;
            }
            UCHAR *txBuf = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, dlen + 1u, 'xTtB');
            if (!txBuf) {
                irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
                irp->IoStatus.Information = 0;
                IoCompleteRequest(irp, IO_NO_INCREMENT);
                continue;
            }
            txBuf[0] = ctx->Type;
            if (dlen > 0) RtlCopyMemory(txBuf + 1, ctx->Data, dlen);

            KeWaitForSingleObject(&ext->TxLock, Executive, KernelMode, FALSE, NULL);
            {
                ULONG nowMs = RelMs();
                if (g_LastRxMs != 0 && (nowMs - g_LastRxMs) > 3000u) {
                    LogHwSnap("TX_AFTER_IDLE", ext->SeBase);
                }
            }
            BOOLEAN txOk = UartTxRaw(ext->SeBase, txBuf, dlen + 1u);
            if (!txOk) {
                LogHwSnap("TX_ERR_SNAP", ext->SeBase);
                FlushTraceFile();
            }
            KeReleaseMutex(&ext->TxLock, FALSE);
            ExFreePoolWithTag(txBuf, 'xTtB');

            if (txOk) {
                if (outBuf && outLen >= sizeof(ULONG)) {
                    *(PULONG)outBuf = dlen;
                    irp->IoStatus.Information = sizeof(ULONG);
                } else {
                    irp->IoStatus.Information = dlen;
                }
                irp->IoStatus.Status = STATUS_SUCCESS;
            } else {
                irp->IoStatus.Information = 0;
                irp->IoStatus.Status = STATUS_IO_TIMEOUT;
            }
            IoCompleteRequest(irp, IO_NO_INCREMENT);
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static void CancelPendingReadIrp(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PBT_DEV_EXT ext = (PBT_DEV_EXT)DevObj->DeviceExtension;
    KIRQL oldIrql;
    IoReleaseCancelSpinLock(Irp->CancelIrql);
    KeAcquireSpinLock(&ext->RxLock, &oldIrql);
    RemoveEntryList(&Irp->Tail.Overlay.ListEntry);
    KeReleaseSpinLock(&ext->RxLock, oldIrql);
    Irp->IoStatus.Status = STATUS_CANCELLED;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
}

static void DeliverRxPacket(PBT_DEV_EXT ext, UCHAR type, const UCHAR *data, ULONG len) {
    KIRQL oldIrql;
    PIRP irpToComplete = NULL;
    RX_PKT pkt;
    if (len > RXQ_MAXLEN) len = RXQ_MAXLEN;
    pkt.Type = type;
    pkt.Len  = len;
    RtlCopyMemory(pkt.Data, data, len);

    KeAcquireSpinLock(&ext->RxLock, &oldIrql);
    PLIST_ENTRY q = (type == BTPKT_EVT) ? &ext->PendingEvtIrps : &ext->PendingAclIrps;
    while (!IsListEmpty(q)) {
        PLIST_ENTRY e = RemoveHeadList(q);
        PIRP irp = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
        if (IoSetCancelRoutine(irp, NULL) != NULL) {
            irpToComplete = irp;
            break;
        }
        InitializeListHead(&irp->Tail.Overlay.ListEntry);
    }
    if (!irpToComplete) {
        if (type == BTPKT_EVT) {
            if (((ext->EvtHead + 1u) % RXQ_SLOTS) != ext->EvtTail) {
                ext->EvtRing[ext->EvtHead] = pkt;
                ext->EvtHead = (ext->EvtHead + 1u) % RXQ_SLOTS;
            }
        } else if (type == BTPKT_ACL) {
            if (((ext->AclHead + 1u) % RXQ_SLOTS) != ext->AclTail) {
                ext->AclRing[ext->AclHead] = pkt;
                ext->AclHead = (ext->AclHead + 1u) % RXQ_SLOTS;
            }
        }
    }
    KeReleaseSpinLock(&ext->RxLock, oldIrql);

    if (irpToComplete) {
        CompleteReadIrp(irpToComplete, &pkt);
    }
}

static void BtRxWorker(PVOID Context) {
    PBT_DEV_EXT ext = (PBT_DEV_EXT)Context;
    UCHAR buf[RXQ_MAXLEN];
    ULONG flushDiv = 0;
    while (!ext->StopWorker) {
        if (InterlockedCompareExchange(&ext->PowerPaused, 0, 0) != 0) {
            SleepMs(25);
            continue;
        }
        if (++flushDiv >= 100u) { FlushTraceFile(); flushDiv = 0; }
        if (!ext->HwReady || !ext->SeBase) { SleepMs(10); continue; }
        UCHAR ptype = 0;
        if (!UartReadByteIdle(ext->SeBase, &ptype, 20, &ext->StopWorker)) continue;
        if (ptype == BTPKT_EVT) {
            if (!UartReadByteFast(ext->SeBase, &buf[0], 500, &ext->StopWorker)) { LogHex("RX_PARTIAL", ptype, 0); continue; }
            if (!UartReadByteFast(ext->SeBase, &buf[1], 500, &ext->StopWorker)) { LogHex("RX_PARTIAL", ptype, 1); continue; }
            ULONG plen = buf[1];
            BOOLEAN ok = TRUE;
            for (ULONG i = 0; i < plen; i++) {
                if (!UartReadByteFast(ext->SeBase, &buf[2 + i], 500, &ext->StopWorker)) {
                    LogHex("RX_PARTIAL", (ptype << 16) | plen, 2u + i);
                    ok = FALSE; break;
                }
            }
            if (ok) { g_LastRxMs = RelMs(); DeliverRxPacket(ext, BTPKT_EVT, buf, 2u + plen); }
        } else if (ptype == BTPKT_ACL) {
            BOOLEAN ok = TRUE;
            for (ULONG i = 0; i < 4; i++) {
                if (!UartReadByteFast(ext->SeBase, &buf[i], 500, &ext->StopWorker)) { LogHex("RX_PARTIAL", ptype, i); ok = FALSE; break; }
            }
            if (!ok) continue;
            ULONG plen = (ULONG)buf[2] | ((ULONG)buf[3] << 8);
            if (plen + 4u > RXQ_MAXLEN) { LogHex("RX_ACL_BIG", plen, 0); continue; }
            for (ULONG i = 0; i < plen; i++) {
                if (!UartReadByteFast(ext->SeBase, &buf[4 + i], 500, &ext->StopWorker)) {
                    LogHex("RX_PARTIAL", (ptype << 16) | plen, 4u + i);
                    ok = FALSE; break;
                }
            }
            if (ok) {
                g_LastRxMs = RelMs();
                /* Drop QCA SoC diagnostic ACL log packets (handle 0x2EDC) so they never confuse BthPort */
                if (buf[0] == 0xDCu && buf[1] == 0x2Eu) {
                    static ULONG diagAclDropped = 0;
                    if (++diagAclDropped <= 8u) LogHex("DROP_DIAG_ACL", diagAclDropped, plen);
                } else {
                    DeliverRxPacket(ext, BTPKT_ACL, buf, 4u + plen);
                }
            }
        } else if (ptype == HCI_IBS_WAKE_IND) {
            /* QCA IBS: controller wants to wake host RX -> ALWAYS reply 0xFC (WAKE_ACK) */
            UCHAR ack = HCI_IBS_WAKE_ACK;
            KeWaitForSingleObject(&ext->TxLock, Executive, KernelMode, FALSE, NULL);
            (void)UartTxRaw(ext->SeBase, &ack, 1u);
            KeReleaseMutex(&ext->TxLock, FALSE);
            static ULONG ibsWakes = 0;
            if (++ibsWakes <= 12u) LogHex("IBS_WAKE_ACKED", ibsWakes, 0);
        } else if (ptype == HCI_IBS_SLEEP_IND) {
            static ULONG ibsSleeps = 0;
            if (++ibsSleeps <= 12u) LogHex("IBS_RX_SLEEP", ibsSleeps, 0);
        } else if (ptype == HCI_IBS_WAKE_ACK) {
            /* Controller acknowledged a host wake */
        } else {
            if (g_OtherLogged < 32u) {
                g_OtherLogged++;
                LogHex("RX_OTHER", ptype, READ_REGISTER_ULONG(ext->SeBase + (0x064 / 4)));
            }
        }
    }
    FlushTraceFile();
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS ForwardSyncComplete(PDEVICE_OBJECT DevObj, PIRP Irp, PVOID Ctx) {
    UNREFERENCED_PARAMETER(DevObj);
    if (Irp->PendingReturned) KeSetEvent((PKEVENT)Ctx, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS DispatchPnp(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PBT_DEV_EXT ext = (PBT_DEV_EXT)DevObj->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    UCHAR mn = sp->MinorFunction;

    if (mn == IRP_MN_START_DEVICE) {
        KEVENT ev; KeInitializeEvent(&ev, NotificationEvent, FALSE);
        IoCopyCurrentIrpStackLocationToNext(Irp);
        IoSetCompletionRoutine(Irp, ForwardSyncComplete, &ev, TRUE, TRUE, TRUE);
        NTSTATUS st = IoCallDriver(ext->LowerDev, Irp);
        if (st == STATUS_PENDING) {
            KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
            st = Irp->IoStatus.Status;
        }
        if (NT_SUCCESS(st)) {
            if (!ext->HwReady) {
                ext->HwReady = BootWcn7850(ext);
                if (ext->HwReady && !ext->ThreadHandle) {
                    ext->StopWorker = 0;
                    InterlockedExchange(&ext->PowerPaused, 0);
                    if (NT_SUCCESS(PsCreateSystemThread(&ext->ThreadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL, BtRxWorker, ext))) {
                        ObReferenceObjectByHandle(ext->ThreadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&ext->ThreadObj, NULL);
                    }
                }
                if (ext->HwReady && !ext->TxThreadHandle) {
                    if (NT_SUCCESS(PsCreateSystemThread(&ext->TxThreadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL, BtTxWorker, ext))) {
                        ObReferenceObjectByHandle(ext->TxThreadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&ext->TxThreadObj, NULL);
                    }
                }
            }
            if (!ext->HwReady) st = STATUS_DEVICE_NOT_READY;
        }
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }

    if (mn == IRP_MN_REMOVE_DEVICE) {
        ext->StopWorker = 1;
        InterlockedExchange(&ext->PowerPaused, 1);
        KeSetEvent(&ext->TxEvent, IO_NO_INCREMENT, FALSE);
        CancelListIrps(&ext->RxLock, &ext->PendingEvtIrps);
        CancelListIrps(&ext->RxLock, &ext->PendingAclIrps);
        CancelListIrps(&ext->TxQueueLock, &ext->PendingTxIrps);
        if (ext->TxThreadObj) {
            KeWaitForSingleObject(ext->TxThreadObj, Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(ext->TxThreadObj);
            ext->TxThreadObj = NULL;
        }
        if (ext->TxThreadHandle) { ZwClose(ext->TxThreadHandle); ext->TxThreadHandle = NULL; }
        if (ext->ThreadObj) {
            KeWaitForSingleObject(ext->ThreadObj, Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(ext->ThreadObj);
            ext->ThreadObj = NULL;
        }
        if (ext->ThreadHandle) { ZwClose(ext->ThreadHandle); ext->ThreadHandle = NULL; }
        if (ext->PowerWorkItem) { IoFreeWorkItem(ext->PowerWorkItem); ext->PowerWorkItem = NULL; }
        if (ext->SeBase) { MmUnmapIoSpace((PVOID)ext->SeBase, 0x1000); ext->SeBase = NULL; }
        LogLine("OpenBtTransport: REMOVE_DEVICE\r\n");
        FlushTraceFile();
        IoSkipCurrentIrpStackLocation(Irp);
        NTSTATUS st = IoCallDriver(ext->LowerDev, Irp);
        IoDetachDevice(ext->LowerDev);
        IoDeleteDevice(DevObj);
        return st;
    }

    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->LowerDev, Irp);
}

static void PowerD0ResumeWork(PDEVICE_OBJECT DevObj, PVOID Context) {
    UNREFERENCED_PARAMETER(DevObj);
    PBT_DEV_EXT ext = (PBT_DEV_EXT)Context;
    InterlockedExchange(&ext->PowerWorkQueued, 0);
    if (!ext->StopWorker && ext->HwReady && ext->SeBase) {
        EnsureGccAndGpio();
        InterlockedExchange(&ext->PowerPaused, 0);
    }
}

static NTSTATUS PowerD0Complete(PDEVICE_OBJECT DevObj, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DevObj);
    PBT_DEV_EXT ext = (PBT_DEV_EXT)Context;
    if (Irp->PendingReturned) IoMarkIrpPending(Irp);
    if (NT_SUCCESS(Irp->IoStatus.Status) && ext->PowerWorkItem &&
        InterlockedCompareExchange(&ext->PowerWorkQueued, 1, 0) == 0) {
        IoQueueWorkItem(ext->PowerWorkItem, PowerD0ResumeWork, DelayedWorkQueue, ext);
    }
    PoStartNextPowerIrp(Irp);
    return STATUS_SUCCESS;
}

static NTSTATUS DispatchPower(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PBT_DEV_EXT ext = (PBT_DEV_EXT)DevObj->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    if (sp->MinorFunction == IRP_MN_SET_POWER && sp->Parameters.Power.Type == DevicePowerState) {
        if (sp->Parameters.Power.State.DeviceState == PowerDeviceD0) {
            IoCopyCurrentIrpStackLocationToNext(Irp);
            IoSetCompletionRoutine(Irp, PowerD0Complete, ext, TRUE, TRUE, TRUE);
            return PoCallDriver(ext->LowerDev, Irp);
        } else {
            /* Entering D1/D2/D3: immediately pause MMIO polling and log flushes */
            InterlockedExchange(&ext->PowerPaused, 1);
        }
    }
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(ext->LowerDev, Irp);
}

static NTSTATUS DispatchIoctl(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PBT_DEV_EXT ext = (PBT_DEV_EXT)DevObj->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID inBuf = sp->Parameters.DeviceIoControl.Type3InputBuffer ? sp->Parameters.DeviceIoControl.Type3InputBuffer : Irp->AssociatedIrp.SystemBuffer;
    PVOID outBuf = Irp->UserBuffer ? Irp->UserBuffer : Irp->AssociatedIrp.SystemBuffer;

    if (code == IOCTL_BTHX_GET_VERSION) {
        NTSTATUS st;
        LogHex("BTHX_GET_VER", inLen, outLen);
        if (!outBuf || outLen < sizeof(BTHX_VERSION)) {
            st = STATUS_BUFFER_TOO_SMALL;
            Irp->IoStatus.Information = 0;
        } else {
            ((PBTHX_VERSION)outBuf)->Version = BTHX_DDI_VERSION_1;
            st = STATUS_SUCCESS;
            Irp->IoStatus.Information = sizeof(BTHX_VERSION);
        }
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }

    if (code == IOCTL_BTHX_SET_VERSION) {
        LogHex("BTHX_SET_VER", inLen, outLen);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }

    if (code == IOCTL_BTHX_QUERY_CAPABILITIES) {
        NTSTATUS st;
        LogHex("BTHX_CAP", inLen, outLen);
        if (!outBuf || outLen < sizeof(BTHX_CAPABILITIES)) {
            st = STATUS_BUFFER_TOO_SMALL;
            Irp->IoStatus.Information = 0;
        } else {
            PBTHX_CAPABILITIES cap = (PBTHX_CAPABILITIES)outBuf;
            RtlZeroMemory(cap, sizeof(*cap));
            cap->MaxAclTransferInSize = 1028;
            cap->ScoSupport           = ScoSupportHCIBypass;
            cap->MaxScoChannels       = 1;
            cap->IsDeviceIdleCapable  = FALSE;
            cap->IsDeviceWakeCapable  = FALSE;
            st = STATUS_SUCCESS;
            Irp->IoStatus.Information = sizeof(BTHX_CAPABILITIES);
        }
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }

    if (code == IOCTL_BTHX_WRITE_HCI) {
        if (!inBuf || inLen < FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) ||
            !ext->HwReady || !ext->SeBase || InterlockedCompareExchange(&ext->PowerPaused, 0, 0)) {
            LogHex("BTHX_WR_BAD", inLen, outLen);
            Irp->IoStatus.Status = STATUS_INVALID_DEVICE_STATE;
            Irp->IoStatus.Information = 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_INVALID_DEVICE_STATE;
        }
        PBTHX_HCI_READ_WRITE_CONTEXT ctx = (PBTHX_HCI_READ_WRITE_CONTEXT)inBuf;
        ULONG dlen = ctx->DataLen;
        ULONG op = (dlen >= 2) ? ((ULONG)ctx->Data[0] | ((ULONG)ctx->Data[1] << 8)) : 0;
        static volatile LONG wrLogCount = 0;
        if (InterlockedIncrement(&wrLogCount) <= 120) {
            LogHex("BTHX_WR", ((ULONG)ctx->Type << 16) | (dlen & 0xFFFFu), op);
        }
        if (dlen > 1030u) {
            Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
            Irp->IoStatus.Information = 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_INVALID_PARAMETER;
        }
        /* Queue to PASSIVE_LEVEL BtTxWorker (BTHX allows WRITE_HCI at <= DISPATCH_LEVEL) */
        KIRQL oldIrql;
        KeAcquireSpinLock(&ext->TxQueueLock, &oldIrql);
        IoMarkIrpPending(Irp);
        IoSetCancelRoutine(Irp, CancelPendingTxIrp);
        if (Irp->Cancel && IoSetCancelRoutine(Irp, NULL) != NULL) {
            KeReleaseSpinLock(&ext->TxQueueLock, oldIrql);
            Irp->IoStatus.Status = STATUS_CANCELLED;
            Irp->IoStatus.Information = 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_CANCELLED;
        }
        InsertTailList(&ext->PendingTxIrps, &Irp->Tail.Overlay.ListEntry);
        KeReleaseSpinLock(&ext->TxQueueLock, oldIrql);
        KeSetEvent(&ext->TxEvent, IO_NO_INCREMENT, FALSE);
        return STATUS_PENDING;
    }

    if (code == IOCTL_BTHX_READ_HCI) {
        UCHAR reqType = BTPKT_EVT;
        if (inBuf && inLen >= FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data)) {
            reqType = ((PBTHX_HCI_READ_WRITE_CONTEXT)inBuf)->Type;
        } else if (inBuf && inLen >= sizeof(ULONG)) {
            reqType = (UCHAR)(*(PULONG)inBuf & 0xFFu);
        } else if (outBuf && outLen >= FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data)) {
            UCHAR ot = ((PBTHX_HCI_READ_WRITE_CONTEXT)outBuf)->Type;
            if (ot == BTPKT_EVT || ot == BTPKT_ACL) reqType = ot;
        }
        KIRQL oldIrql;
        BOOLEAN haveBuffered = FALSE;
        RX_PKT pkt;
        KeAcquireSpinLock(&ext->RxLock, &oldIrql);
        if (reqType == BTPKT_EVT && ext->EvtTail != ext->EvtHead) {
            pkt = ext->EvtRing[ext->EvtTail];
            ext->EvtTail = (ext->EvtTail + 1u) % RXQ_SLOTS;
            haveBuffered = TRUE;
        } else if (reqType == BTPKT_ACL && ext->AclTail != ext->AclHead) {
            pkt = ext->AclRing[ext->AclTail];
            ext->AclTail = (ext->AclTail + 1u) % RXQ_SLOTS;
            haveBuffered = TRUE;
        } else {
            IoMarkIrpPending(Irp);
            IoSetCancelRoutine(Irp, CancelPendingReadIrp);
            if (Irp->Cancel && IoSetCancelRoutine(Irp, NULL) != NULL) {
                KeReleaseSpinLock(&ext->RxLock, oldIrql);
                Irp->IoStatus.Status = STATUS_CANCELLED;
                Irp->IoStatus.Information = 0;
                IoCompleteRequest(Irp, IO_NO_INCREMENT);
                return STATUS_CANCELLED;
            }
            PLIST_ENTRY q = (reqType == BTPKT_EVT) ? &ext->PendingEvtIrps : &ext->PendingAclIrps;
            InsertTailList(q, &Irp->Tail.Overlay.ListEntry);
            KeReleaseSpinLock(&ext->RxLock, oldIrql);
            return STATUS_PENDING;
        }
        KeReleaseSpinLock(&ext->RxLock, oldIrql);
        if (haveBuffered) {
            return CompleteReadIrp(Irp, &pkt);
        }
    }

    LogHex("OTHER_IOCTL", code, outLen);
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->LowerDev, Irp);
}

static NTSTATUS DispatchPassThrough(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PBT_DEV_EXT ext = (PBT_DEV_EXT)DevObj->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->LowerDev, Irp);
}

static NTSTATUS AddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT Pdo) {
    PDEVICE_OBJECT fdo = NULL;
    NTSTATUS st = IoCreateDevice(DriverObject, sizeof(BT_DEV_EXT), NULL, FILE_DEVICE_BLUETOOTH, 0, FALSE, &fdo);
    if (!NT_SUCCESS(st)) return st;
    PBT_DEV_EXT ext = (PBT_DEV_EXT)fdo->DeviceExtension;
    RtlZeroMemory(ext, sizeof(*ext));
    ext->SelfDev = fdo;
    KeInitializeMutex(&ext->TxLock, 0);
    KeInitializeSpinLock(&ext->TxQueueLock);
    InitializeListHead(&ext->PendingTxIrps);
    KeInitializeEvent(&ext->TxEvent, SynchronizationEvent, FALSE);
    KeInitializeSpinLock(&ext->RxLock);
    InitializeListHead(&ext->PendingEvtIrps);
    InitializeListHead(&ext->PendingAclIrps);
    ext->PowerWorkItem = IoAllocateWorkItem(fdo);
    ext->LowerDev = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (!ext->LowerDev) {
        if (ext->PowerWorkItem) { IoFreeWorkItem(ext->PowerWorkItem); ext->PowerWorkItem = NULL; }
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }
    fdo->Flags |= (ext->LowerDev->Flags & (DO_BUFFERED_IO | DO_DIRECT_IO | DO_POWER_PAGABLE));
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID DriverUnload(PDRIVER_OBJECT DriverObject) { UNREFERENCED_PARAMETER(DriverObject); }

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    UNREFERENCED_PARAMETER(RegistryPath);
    for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) {
        DriverObject->MajorFunction[i] = DispatchPassThrough;
    }
    DriverObject->MajorFunction[IRP_MJ_PNP]                     = DispatchPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER]                   = DispatchPower;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL]          = DispatchIoctl;
    DriverObject->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = DispatchIoctl;
    DriverObject->DriverExtension->AddDevice                    = AddDevice;
    DriverObject->DriverUnload                                  = DriverUnload;
    return STATUS_SUCCESS;
}
