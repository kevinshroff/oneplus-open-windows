/* SPDX-License-Identifier: MIT
 * OpenBtPrep.sys — Demand-start SM8550 QUPv3 Wrap2 SE6 (SE14, 0x00898000) clock + BT GPIO bring-up helper.
 * Clocks GCC_APCS_CLOCK_BRANCH_ENA_VOTE_2 (0x00152010 |= 0x040F), inspects TLMM GPIOs 76..82
 * (SE14 UART CTS/RTS/TX/RX + WL_EN/BT_EN/SW_CTRL), and reads SE14 GENI_FW_REVISION_RO / GENI_IOS.
 */
#include <ntddk.h>

static void WriteLog(const char *msg) {
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    RtlInitUnicodeString(&path, L"\\??\\C:\\OpenG81\\logs\\bt_prep.log");
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateFile(&h, FILE_GENERIC_WRITE, &oa, &iosb, NULL,
                                FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0))) {
        ULONG len = 0;
        while (msg[len]) len++;
        ZwWriteFile(h, NULL, NULL, NULL, &iosb, (PVOID)msg, len, NULL, NULL);
        ZwClose(h);
    }
}

static char *AppendHex(char *p, const char *lbl, ULONG v) {
    static const char hex[] = "0123456789ABCDEF";
    while (*lbl) *p++ = *lbl++;
    *p++ = '0'; *p++ = 'x';
    for (int i = 7; i >= 0; i--) *p++ = hex[(v >> (i * 4)) & 0xF];
    *p++ = '\n';
    *p = 0;
    return p;
}

static void DriverUnload(PDRIVER_OBJECT DriverObject) {
    UNREFERENCED_PARAMETER(DriverObject);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    UNREFERENCED_PARAMETER(RegistryPath);
    DriverObject->DriverUnload = DriverUnload;

    char buf[1024];
    char *p = buf;
    *p = 0;

    PHYSICAL_ADDRESS pa;
    /* 1. Vote QUPv3 Wrap2 core(0), core_2x(1), m_ahb(2), s_ahb(3), s6(10) ON via GCC + 0x52010 */
    pa.QuadPart = 0x00152000ULL;
    PVOID pGcc = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    ULONG voteBefore = 0, voteAfter = 0;
    if (pGcc) {
        volatile ULONG *v2 = (volatile ULONG *)((UCHAR *)pGcc + 0x10);
        voteBefore = READ_REGISTER_ULONG(v2);
        WRITE_REGISTER_ULONG(v2, voteBefore | 0x040Fu);
        KeStallExecutionProcessor(2000);
        voteAfter = READ_REGISTER_ULONG(v2);
        MmUnmapIoSpace(pGcc, 0x1000);
    }
    p = AppendHex(p, "GCC_VOTE2_BEFORE=", voteBefore);
    p = AppendHex(p, "GCC_VOTE2_AFTER=",  voteAfter);

    /* 2. Inspect TLMM GPIOs 76..82 (SE14 UART CTS/RTS/TX/RX + WL_EN=80, BT_EN=81, SW_CTRL=82) */
    for (ULONG g = 76; g <= 82; g++) {
        pa.QuadPart = 0x0F100000ULL + (ULONGLONG)g * 0x1000ULL;
        PVOID pg = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
        ULONG cfg = 0, io = 0;
        if (pg) {
            cfg = READ_REGISTER_ULONG((volatile ULONG *)pg);
            io  = READ_REGISTER_ULONG((volatile ULONG *)pg + 1);
            MmUnmapIoSpace(pg, 0x1000);
        }
        char lbl[32];
        lbl[0]='G'; lbl[1]='P'; lbl[2]='I'; lbl[3]='O';
        lbl[4]=(char)('0' + (g / 10)); lbl[5]=(char)('0' + (g % 10));
        lbl[6]='_'; lbl[7]='C'; lbl[8]='='; lbl[9]=0;
        p = AppendHex(p, lbl, cfg);
        lbl[7]='I';
        p = AppendHex(p, lbl, io);
    }

    /* 3. Read SE14 (0x00898000) GENI_FW_REVISION_RO (+0x20) & GENI_IOS (+0x908) if clocked */
    if ((voteAfter & 0x040Fu) == 0x040Fu) {
        pa.QuadPart = 0x00898000ULL;
        PVOID pSe = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
        if (pSe) {
            ULONG rev = READ_REGISTER_ULONG((volatile ULONG *)((UCHAR *)pSe + 0x20));
            ULONG ios = READ_REGISTER_ULONG((volatile ULONG *)((UCHAR *)pSe + 0x908));
            MmUnmapIoSpace(pSe, 0x1000);
            p = AppendHex(p, "SE14_GENI_REV=", rev);
            p = AppendHex(p, "SE14_GENI_IOS=", ios);
        }
    }

    WriteLog(buf);
    return STATUS_SUCCESS;
}
