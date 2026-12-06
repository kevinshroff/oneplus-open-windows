/* SPDX-License-Identifier: MIT
 * OpenBtTransport.sys — Windows 11 ARM64 Bluetooth Extensible Transport (BTHX) Lower Filter
 * for OnePlus Open (Qualcomm SM8550 QUPv3 Wrap2 SE6 / SE14 0x00898000 + WCN7850 v2.0).
 *
 * Sits directly below inbox BthMini.sys / BthPort.sys on ACPI\QCOM0B14:
 *   - On START_DEVICE: votes GCC_VOTE2 (0x00152010 |= 0x040F), muxes GPIO 76..79 (SE14 UART),
 *     pulses GPIO 81 (BT_EN) HIGH (leaving GPIO 80 WL_EN untouched), downloads stock WCN7850
 *     hmtbtfw20.tlv + hmtnv20.bin from C:\OpenG81\bt_fw\, verifies HCI_RESET, and starts a
 *     background H4 RX/TX worker thread.
 *   - Serves IOCTL_BTHX_GET_VERSION, SET_VERSION, QUERY_CAPABILITIES, WRITE_HCI, READ_HCI.
 */
#include <ntddk.h>
#include <bthxddi.h>

#define BTPKT_CMD  1u
#define BTPKT_ACL  2u
#define BTPKT_SCO  3u
#define BTPKT_EVT  4u

#define RXQ_SLOTS  16u
#define RXQ_MAXLEN 1040u

typedef struct _RX_PKT {
    UCHAR  Type;
    ULONG  Len;
    UCHAR  Data[RXQ_MAXLEN];
} RX_PKT;

typedef struct _BT_DEV_EXT {
    PDEVICE_OBJECT LowerDev;
    volatile ULONG *SeBase;
    BOOLEAN        HwReady;
    volatile LONG  StopWorker;
    HANDLE         ThreadHandle;
    PETHREAD       ThreadObj;
    KMUTEX         TxLock;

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

static char g_Trace[4096];
static volatile LONG g_TracePos = 0;
static volatile LONG g_TraceDirty = 0;

static void FlushTraceFile(void) {
    LONG len = g_TracePos;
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
    LONG off = InterlockedExchangeAdd(&g_TracePos, (LONG)len);
    if (off >= 0 && off + (LONG)len < (LONG)sizeof(g_Trace) - 1) {
        RtlCopyMemory(g_Trace + off, msg, len);
        InterlockedExchange(&g_TraceDirty, 1);
    }
}

static void LogHex(const char *lbl, ULONG v1, ULONG v2) {
    static const char hx[] = "0123456789ABCDEF";
    char b[96]; ULONG p = 0;
    while (*lbl && p < 60) b[p++] = *lbl++;
    b[p++] = ' ';
    for (int i = 28; i >= 0; i -= 4) b[p++] = hx[(v1 >> i) & 0xFu];
    b[p++] = ' ';
    for (int i = 28; i >= 0; i -= 4) b[p++] = hx[(v2 >> i) & 0xFu];
    b[p++] = '\r'; b[p++] = '\n'; b[p] = 0;
    LogLine(b);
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

static void UartTxRaw(volatile ULONG *s, const UCHAR *data, ULONG len) {
    if (!s || len == 0) return;
    WRITE_REGISTER_ULONG(s + (0x618 / 4), 0xFFFFFFFFu); /* M_IRQ_CLEAR */
    WRITE_REGISTER_ULONG(s + (0x270 / 4), len);         /* TX_TRANS_LEN */
    WRITE_REGISTER_ULONG(s + (0x600 / 4), 0x08000000u); /* M_CMD0 = UART_START_TX */
    ULONG sent = 0;
    for (ULONG tries = 0; sent < len && tries < 3000000u; tries++) {
        ULONG txCnt = READ_REGISTER_ULONG(s + (0x800 / 4)) & 0x0FFFFFFFu;
        if (txCnt < 12u) {
            WRITE_REGISTER_ULONG(s + (0x700 / 4), data[sent++]);
        }
    }
    for (ULONG tries = 0; tries < 3000000u; tries++) {
        if (READ_REGISTER_ULONG(s + (0x610 / 4)) & 1u) break;
    }
    WRITE_REGISTER_ULONG(s + (0x618 / 4), 0xFFFFFFFFu);
}

static BOOLEAN UartReadByte(volatile ULONG *s, UCHAR *out, ULONG timeoutMs, volatile LONG *stopFlag) {
    for (ULONG t = 0; t < timeoutMs; t++) {
        if (stopFlag && *stopFlag) return FALSE;
        if (READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu) {
            *out = (UCHAR)(READ_REGISTER_ULONG(s + (0x780 / 4)) & 0xFFu);
            return TRUE;
        }
        SleepMs(1);
    }
    return FALSE;
}

static ULONG SendTlvFile(volatile ULONG *s, PCWSTR path) {
    ULONG len = 0;
    UCHAR *fw = ReadWholeFile(path, &len);
    if (!fw || len <= 4) { if (fw) ExFreePoolWithTag(fw, 'wFtB'); return 0; }
    ULONG off = 4;
    UCHAR pkt[260];
    while (off < len) {
        ULONG chunk = len - off;
        if (chunk > 245u) chunk = 245u;
        pkt[0] = 0x01; pkt[1] = 0x00; pkt[2] = 0xFC;
        pkt[3] = (UCHAR)(chunk + 2u);
        pkt[4] = 0x01;
        pkt[5] = (UCHAR)chunk;
        RtlCopyMemory(pkt + 6, fw + off, chunk);
        UartTxRaw(s, pkt, chunk + 6u);
        while (READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu) {
            (void)READ_REGISTER_ULONG(s + (0x780 / 4));
        }
        off += chunk;
    }
    ExFreePoolWithTag(fw, 'wFtB');
    return len;
}

static BOOLEAN BootWcn7850(PBT_DEV_EXT ext) {
    PHYSICAL_ADDRESS pa;

    /* 1. Vote QUPv3 Wrap2 + SE14 clocks */
    pa.QuadPart = 0x00152000ULL;
    PVOID pGcc = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    if (!pGcc) return FALSE;
    volatile ULONG *v2 = (volatile ULONG *)((UCHAR *)pGcc + 0x10);
    WRITE_REGISTER_ULONG(v2, READ_REGISTER_ULONG(v2) | 0x040Fu);
    SleepMs(2);
    MmUnmapIoSpace(pGcc, 0x1000);

    /* 2. Mux GPIO 76..79 (SE14 UART); only pulse GPIO 81 (BT_EN) on cold boot */
    for (ULONG g = 76; g <= 79; g++) {
        pa.QuadPart = 0x0F100000ULL + (ULONGLONG)g * 0x1000ULL;
        PVOID pg = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
        if (pg) {
            WRITE_REGISTER_ULONG((volatile ULONG *)pg, (g == 76 || g == 79) ? 0x07u : 0x04u);
            MmUnmapIoSpace(pg, 0x1000);
        }
    }

    /* 3. Map SE14 (0x00898000) and configure GENI UART 115200 8N1 HW flow control */
    pa.QuadPart = 0x00898000ULL;
    ext->SeBase = (volatile ULONG *)MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    if (!ext->SeBase) return FALSE;

    volatile ULONG *s = ext->SeBase;
    /* Fast-path check: if WCN7850 is already running BT 5.3 firmware, HCI_RESET replies immediately! */
    if ((READ_REGISTER_ULONG(s + (0x048 / 4)) & 0xFFu) == ((10u << 4) | 1u)) {
        while (READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu) (void)READ_REGISTER_ULONG(s + (0x780 / 4));
        UCHAR cmdRstFast[4] = { 0x01, 0x03, 0x0C, 0x00 };
        UartTxRaw(s, cmdRstFast, 4);
        SleepMs(80);
        ULONG gotFast = 0;
        while (READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu) { (void)READ_REGISTER_ULONG(s + (0x780 / 4)); gotFast++; }
        if (gotFast >= 7) {
            LogLine("OpenBtTransport: WCN7850 FAST-PATH READY\r\n");
            FlushTraceFile();
            return TRUE;
        }
    }
    /* Cold boot: pulse GPIO 81 (BT_EN) LOW->HIGH and download hmtbtfw20.tlv + hmtnv20.bin */
    pa.QuadPart = 0x0F100000ULL + 81ULL * 0x1000ULL;
    PVOID pg81 = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    if (pg81) {
        WRITE_REGISTER_ULONG((volatile ULONG *)pg81 + 1, 0u);
        WRITE_REGISTER_ULONG((volatile ULONG *)pg81, 0x200u);
        SleepMs(25);
        WRITE_REGISTER_ULONG((volatile ULONG *)pg81 + 1, 2u);
        MmUnmapIoSpace(pg81, 0x1000);
    }
    SleepMs(120);

    WRITE_REGISTER_ULONG(s + (0x020 / 4), 1u);
    SleepMs(1);
    WRITE_REGISTER_ULONG(s + (0x258 / 4), 0u);
    WRITE_REGISTER_ULONG(s + (0x260 / 4), 0x0000000Fu);
    WRITE_REGISTER_ULONG(s + (0x264 / 4), 0u);
    WRITE_REGISTER_ULONG(s + (0x284 / 4), 0x0000000Fu);
    WRITE_REGISTER_ULONG(s + (0x288 / 4), 0u);
    WRITE_REGISTER_ULONG(s + (0x25C / 4), 0u);
    WRITE_REGISTER_ULONG(s + (0x268 / 4), 8u);
    WRITE_REGISTER_ULONG(s + (0x26C / 4), 0u);
    WRITE_REGISTER_ULONG(s + (0x280 / 4), 0u);
    WRITE_REGISTER_ULONG(s + (0x28C / 4), 8u);
    WRITE_REGISTER_ULONG(s + (0x294 / 4), 0x160u);
    WRITE_REGISTER_ULONG(s + (0x274 / 4), 0u);
    WRITE_REGISTER_ULONG(s + (0x040 / 4), 0u);
    WRITE_REGISTER_ULONG(s + (0x048 / 4), (10u << 4) | 1u); /* 115200 */
    WRITE_REGISTER_ULONG(s + (0x04C / 4), (10u << 4) | 1u);
    WRITE_REGISTER_ULONG(s + (0x648 / 4), 0xFFFFFFFFu);
    WRITE_REGISTER_ULONG(s + (0x630 / 4), 0x08000000u); /* START_READ */
    SleepMs(5);

    /* 4. EDL_GET_VERSION + download hmtbtfw20.tlv + hmtnv20.bin */
    UCHAR cmdVer[5] = { 0x01, 0x00, 0xFC, 0x01, 0x19 };
    UartTxRaw(s, cmdVer, 5);
    SleepMs(40);
    while (READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu) (void)READ_REGISTER_ULONG(s + (0x780 / 4));

    ULONG bFw = SendTlvFile(s, L"\\??\\C:\\OpenG81\\bt_fw\\hmtbtfw20.tlv");
    SleepMs(150);
    while (READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu) (void)READ_REGISTER_ULONG(s + (0x780 / 4));
    ULONG bNv = SendTlvFile(s, L"\\??\\C:\\OpenG81\\bt_fw\\hmtnv20.bin");
    SleepMs(150);
    while (READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu) (void)READ_REGISTER_ULONG(s + (0x780 / 4));

    if (bFw == 0 || bNv == 0) {
        LogLine("OpenBtTransport: FW/NV file missing\r\n");
        return FALSE;
    }

    /* Verify HCI_RESET before handing stream to BthMini */
    UCHAR cmdRst[4] = { 0x01, 0x03, 0x0C, 0x00 };
    UartTxRaw(s, cmdRst, 4);
    SleepMs(100);
    ULONG got = 0;
    while (READ_REGISTER_ULONG(s + (0x804 / 4)) & 0x0FFFFFFFu) { (void)READ_REGISTER_ULONG(s + (0x780 / 4)); got++; }
    LogLine(got >= 7 ? "OpenBtTransport: WCN7850 BT 5.3 READY\r\n" : "OpenBtTransport: HCI_RESET no reply\r\n");
    FlushTraceFile();
    return (got >= 7);
}

static void CompleteReadIrp(PIRP irp, const RX_PKT *pkt) {
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PBTHX_HCI_READ_WRITE_CONTEXT outCtx = (PBTHX_HCI_READ_WRITE_CONTEXT)(irp->UserBuffer ? irp->UserBuffer : irp->AssociatedIrp.SystemBuffer);
    ULONG need = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + pkt->Len;
    if (!outCtx || outLen < need) {
        irp->IoStatus.Status = STATUS_BUFFER_TOO_SMALL;
        irp->IoStatus.Information = 0;
    } else {
        outCtx->DataLen = pkt->Len;
        outCtx->Type    = pkt->Type;
        RtlCopyMemory(outCtx->Data, pkt->Data, pkt->Len);
        irp->IoStatus.Status = STATUS_SUCCESS;
        irp->IoStatus.Information = need;
        LogHex("BTHX_RD_DONE", ((ULONG)pkt->Type << 16) | (pkt->Len & 0xFFFFu), (pkt->Len >= 2) ? ((ULONG)pkt->Data[0] | ((ULONG)pkt->Data[1] << 8)) : 0);
    }
    IoCompleteRequest(irp, IO_NO_INCREMENT);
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
        /* Was being cancelled; re-init link so cancel routine's RemoveEntryList is safe */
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
    while (!ext->StopWorker) {
        FlushTraceFile();
        if (!ext->HwReady || !ext->SeBase) { SleepMs(10); continue; }
        UCHAR ptype = 0;
        if (!UartReadByte(ext->SeBase, &ptype, 50, &ext->StopWorker)) continue;
        if (ptype == BTPKT_EVT) {
            if (!UartReadByte(ext->SeBase, &buf[0], 200, &ext->StopWorker)) continue;
            if (!UartReadByte(ext->SeBase, &buf[1], 200, &ext->StopWorker)) continue;
            ULONG plen = buf[1];
            BOOLEAN ok = TRUE;
            for (ULONG i = 0; i < plen; i++) {
                if (!UartReadByte(ext->SeBase, &buf[2 + i], 200, &ext->StopWorker)) { ok = FALSE; break; }
            }
            if (ok) DeliverRxPacket(ext, BTPKT_EVT, buf, 2u + plen);
        } else if (ptype == BTPKT_ACL) {
            BOOLEAN ok = TRUE;
            for (ULONG i = 0; i < 4; i++) {
                if (!UartReadByte(ext->SeBase, &buf[i], 200, &ext->StopWorker)) { ok = FALSE; break; }
            }
            if (!ok) continue;
            ULONG plen = (ULONG)buf[2] | ((ULONG)buf[3] << 8);
            if (plen + 4u > RXQ_MAXLEN) continue;
            for (ULONG i = 0; i < plen; i++) {
                if (!UartReadByte(ext->SeBase, &buf[4 + i], 200, &ext->StopWorker)) { ok = FALSE; break; }
            }
            if (ok) DeliverRxPacket(ext, BTPKT_ACL, buf, 4u + plen);
        }
    }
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
                    if (NT_SUCCESS(PsCreateSystemThread(&ext->ThreadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL, BtRxWorker, ext))) {
                        ObReferenceObjectByHandle(ext->ThreadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&ext->ThreadObj, NULL);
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
        if (ext->ThreadObj) {
            KeWaitForSingleObject(ext->ThreadObj, Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(ext->ThreadObj);
            ext->ThreadObj = NULL;
        }
        if (ext->ThreadHandle) { ZwClose(ext->ThreadHandle); ext->ThreadHandle = NULL; }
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

static NTSTATUS DispatchPower(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PBT_DEV_EXT ext = (PBT_DEV_EXT)DevObj->DeviceExtension;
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
        LogHex("BTHX_GET_VER", inLen, outLen);
        if (!outBuf || outLen < sizeof(BTHX_VERSION)) {
            Irp->IoStatus.Status = STATUS_BUFFER_TOO_SMALL;
            Irp->IoStatus.Information = 0;
        } else {
            ((PBTHX_VERSION)outBuf)->Version = BTHX_DDI_VERSION_1;
            Irp->IoStatus.Status = STATUS_SUCCESS;
            Irp->IoStatus.Information = sizeof(BTHX_VERSION);
        }
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return Irp->IoStatus.Status;
    }

    if (code == IOCTL_BTHX_SET_VERSION) {
        LogHex("BTHX_SET_VER", inLen, outLen);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }

    if (code == IOCTL_BTHX_QUERY_CAPABILITIES) {
        LogHex("BTHX_CAP", inLen, outLen);
        if (!outBuf || outLen < sizeof(BTHX_CAPABILITIES)) {
            Irp->IoStatus.Status = STATUS_BUFFER_TOO_SMALL;
            Irp->IoStatus.Information = 0;
        } else {
            PBTHX_CAPABILITIES cap = (PBTHX_CAPABILITIES)outBuf;
            RtlZeroMemory(cap, sizeof(*cap));
            cap->MaxAclTransferInSize = 1028;
            cap->ScoSupport           = ScoSupportHCIBypass;
            cap->MaxScoChannels       = 1;
            cap->IsDeviceIdleCapable  = FALSE;
            cap->IsDeviceWakeCapable  = FALSE;
            Irp->IoStatus.Status = STATUS_SUCCESS;
            Irp->IoStatus.Information = sizeof(BTHX_CAPABILITIES);
        }
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return Irp->IoStatus.Status;
    }

    if (code == IOCTL_BTHX_WRITE_HCI) {
        if (!inBuf || inLen < FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) || !ext->HwReady || !ext->SeBase) {
            LogHex("BTHX_WR_BAD", inLen, outLen);
            Irp->IoStatus.Status = STATUS_INVALID_DEVICE_STATE;
            Irp->IoStatus.Information = 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return Irp->IoStatus.Status;
        }
        PBTHX_HCI_READ_WRITE_CONTEXT ctx = (PBTHX_HCI_READ_WRITE_CONTEXT)inBuf;
        ULONG dlen = ctx->DataLen;
        ULONG op = (dlen >= 2) ? ((ULONG)ctx->Data[0] | ((ULONG)ctx->Data[1] << 8)) : 0;
        LogHex("BTHX_WR", ((ULONG)ctx->Type << 16) | (dlen & 0xFFFFu), op);
        if (dlen > 1030u) {
            Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
            Irp->IoStatus.Information = 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_INVALID_PARAMETER;
        }
        UCHAR *txBuf = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, dlen + 1u, 'xTtB');
        if (!txBuf) {
            Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
            Irp->IoStatus.Information = 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        txBuf[0] = ctx->Type;
        if (dlen > 0) RtlCopyMemory(txBuf + 1, ctx->Data, dlen);
        KeWaitForSingleObject(&ext->TxLock, Executive, KernelMode, FALSE, NULL);
        UartTxRaw(ext->SeBase, txBuf, dlen + 1u);
        KeReleaseMutex(&ext->TxLock, FALSE);
        ExFreePoolWithTag(txBuf, 'xTtB');

        if (outBuf && outLen >= sizeof(ULONG)) {
            *(PULONG)outBuf = dlen;
            Irp->IoStatus.Information = sizeof(ULONG);
        } else {
            Irp->IoStatus.Information = dlen;
        }
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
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
        LogHex("BTHX_RD", ((ULONG)reqType << 16) | (inLen & 0xFFFFu), outLen);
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
            CompleteReadIrp(Irp, &pkt);
            return Irp->IoStatus.Status;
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
    KeInitializeMutex(&ext->TxLock, 0);
    KeInitializeSpinLock(&ext->RxLock);
    InitializeListHead(&ext->PendingEvtIrps);
    InitializeListHead(&ext->PendingAclIrps);
    ext->LowerDev = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (!ext->LowerDev) {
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
