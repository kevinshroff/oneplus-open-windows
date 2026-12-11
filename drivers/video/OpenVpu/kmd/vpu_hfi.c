/* SPDX-License-Identifier: MIT
 * OpenVpu.sys — Qualcomm Iris VPU30 HFI Gen 2 Protocol, Shared Queues,
 * Background Polled Response Engine, and Stateful Decode/Encode Session Manager
 */
#include "open_vpu.h"

/* Compile-time ABI wire-layout verification against Linux iris_hfi_queue.h & gen2_packet.h */
C_ASSERT(sizeof(HFI_QUEUE_HEADER) == 56);
C_ASSERT(sizeof(HFI_QUEUE_TABLE_HEADER) == 456);
C_ASSERT(sizeof(HFI_HEADER) == 32);
C_ASSERT(sizeof(HFI_BUFFER) == 64);
C_ASSERT(sizeof(VPU_FRAME_META) == 64);

/* ---------------- HFI Gen 2 Config Tables (SM8550, verbatim from iris_hfi_gen2.c) ---------------- */
static const ULONG g_DecInParamsH264[] = {
    HFI_PROP_BITSTREAM_RESOLUTION,
    HFI_PROP_CROP_OFFSETS,
    HFI_PROP_LUMA_CHROMA_BIT_DEPTH,
    HFI_PROP_CODED_FRAMES,
    HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT,
    HFI_PROP_PIC_ORDER_CNT_TYPE,
    HFI_PROP_PROFILE,
    HFI_PROP_LEVEL,
    HFI_PROP_SIGNAL_COLOR_INFO,
};

static const ULONG g_DecInParamsHevc[] = {
    HFI_PROP_BITSTREAM_RESOLUTION,
    HFI_PROP_CROP_OFFSETS,
    HFI_PROP_LUMA_CHROMA_BIT_DEPTH,
    HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT,
    HFI_PROP_PROFILE,
    HFI_PROP_LEVEL,
    HFI_PROP_TIER,
    HFI_PROP_SIGNAL_COLOR_INFO,
};

static const ULONG g_DecInParamsVp9[] = {
    HFI_PROP_BITSTREAM_RESOLUTION,
    HFI_PROP_CROP_OFFSETS,
    HFI_PROP_LUMA_CHROMA_BIT_DEPTH,
    HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT,
    HFI_PROP_PROFILE,
    HFI_PROP_LEVEL,
};

static const ULONG g_DecInParamsAv1[] = {
    HFI_PROP_BITSTREAM_RESOLUTION,
    HFI_PROP_CROP_OFFSETS,
    HFI_PROP_LUMA_CHROMA_BIT_DEPTH,
    HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT,
    HFI_PROP_PROFILE,
    HFI_PROP_LEVEL,
    HFI_PROP_TIER,
    HFI_PROP_AV1_FILM_GRAIN_PRESENT,
    HFI_PROP_AV1_SUPER_BLOCK_ENABLED,
    HFI_PROP_SIGNAL_COLOR_INFO,
};

static const ULONG g_DecSubInProps[]     = { HFI_PROP_NO_OUTPUT };
static const ULONG g_DecSubOutPropsAvc[] = { HFI_PROP_PICTURE_TYPE, HFI_PROP_CABAC_SESSION };
static const ULONG g_DecSubOutPropsHev[] = { HFI_PROP_PICTURE_TYPE };
static const ULONG g_DecSubOutPropsVp9[] = { HFI_PROP_PICTURE_TYPE };
static const ULONG g_DecSubOutPropsAv1[] = {
    HFI_PROP_PICTURE_TYPE,
    HFI_PROP_WORST_COMPRESSION_RATIO,
    HFI_PROP_WORST_COMPLEXITY_FACTOR,
};

/* ---------------- Shared Queue Ring Operations ---------------- */
static VOID HfiInitQueueHeader(VPU_CONTEXT *Ctx, ULONG QId, VPU_IFACE_Q *Q) {
    HFI_QUEUE_TABLE_HEADER *tbl = (HFI_QUEUE_TABLE_HEADER *)Ctx->QueueMem.CpuVa;
    ULONG off = sizeof(HFI_QUEUE_TABLE_HEADER) + QId * IFACEQ_QUEUE_SIZE;

    Q->DeviceAddr = Ctx->QueueMem.Iova + off;
    Q->KernelVa   = (PUCHAR)Ctx->QueueMem.CpuVa + off;
    Q->QHdr       = &tbl->QHdr[QId];

    HFI_QUEUE_HEADER *h = Q->QHdr;
    RtlZeroMemory(h, sizeof(*h));
    h->Status      = 1u;
    h->StartAddr   = Q->DeviceAddr;
    h->QueueType   = (USHORT)QId;
    h->HeaderType  = IFACEQ_DFLT_QHDR;
    h->QSize       = IFACEQ_QUEUE_SIZE / sizeof(ULONG);
    h->PktSize     = 0u; /* variable packet size */
    h->RxWm        = 1u;
    h->TxWm        = 1u;
    h->RxReq       = (QId == IFACEQ_DBGQ_ID) ? 0u : 1u;
    h->TxReq       = 0u;
    h->ReadIdx     = 0u;
    h->WriteIdx    = 0u;
}

static NTSTATUS HfiQueuesInit(VPU_CONTEXT *Ctx) {
    if (Ctx->QueueMem.CpuVa) return STATUS_SUCCESS;

    ULONG qRegion = VPU_ALIGN(sizeof(HFI_QUEUE_TABLE_HEADER) + IFACEQ_QUEUE_SIZE * IFACEQ_NUMQ, PAGE_SIZE);
    ULONG totalSz = qRegion + IFACEQ_SFR_SIZE; /* contiguous in IOVA inside UC_REGION */

    NTSTATUS st = VpuDmaAlloc(Ctx, totalSz, VPU_IOVA_BASE, FALSE, &Ctx->QueueMem);
    if (!NT_SUCCESS(st)) {
        VpuLogf("HFI: queue DMA alloc failed (%u B) st=0x%08x", totalSz, (ULONG)st);
        return st;
    }

    Ctx->QueueRegionSize = qRegion;
    Ctx->SfrIova         = Ctx->QueueMem.Iova + qRegion;
    Ctx->SfrVa           = (PUCHAR)Ctx->QueueMem.CpuVa + qRegion;

    HFI_QUEUE_TABLE_HEADER *tbl = (HFI_QUEUE_TABLE_HEADER *)Ctx->QueueMem.CpuVa;
    RtlZeroMemory(tbl, sizeof(*tbl));
    tbl->Version      = 0u;
    tbl->Size         = sizeof(*tbl);
    tbl->Qhdr0Offset  = sizeof(*tbl) - IFACEQ_NUMQ * sizeof(HFI_QUEUE_HEADER);
    tbl->QhdrSize     = sizeof(HFI_QUEUE_HEADER);
    tbl->NumQ         = IFACEQ_NUMQ;
    tbl->NumActiveQ   = IFACEQ_NUMQ;
    tbl->DeviceAddr   = (PVOID)Ctx;
    RtlCopyMemory(tbl->Name, "openvpu-hfi-queues", 19);

    HfiInitQueueHeader(Ctx, IFACEQ_CMDQ_ID, &Ctx->CmdQ);
    HfiInitQueueHeader(Ctx, IFACEQ_MSGQ_ID, &Ctx->MsgQ);
    HfiInitQueueHeader(Ctx, IFACEQ_DBGQ_ID, &Ctx->DbgQ);

    /* Firmware expects SFR buffer size in its first 32-bit word */
    *(volatile ULONG *)Ctx->SfrVa = IFACEQ_SFR_SIZE;
    __dsb(_ARM64_BARRIER_SY);

    VpuLogf("HFI: queues init iova=0x%08x qRegion=0x%x sfr=0x%08x cmdq=0x%08x msgq=0x%08x dbgq=0x%08x",
            Ctx->QueueMem.Iova, qRegion, Ctx->SfrIova,
            Ctx->CmdQ.DeviceAddr, Ctx->MsgQ.DeviceAddr, Ctx->DbgQ.DeviceAddr);
    return STATUS_SUCCESS;
}

static VOID HfiQueuesDeinit(VPU_CONTEXT *Ctx) {
    Ctx->CmdQ.QHdr = NULL; Ctx->CmdQ.KernelVa = NULL; Ctx->CmdQ.DeviceAddr = 0;
    Ctx->MsgQ.QHdr = NULL; Ctx->MsgQ.KernelVa = NULL; Ctx->MsgQ.DeviceAddr = 0;
    Ctx->DbgQ.QHdr = NULL; Ctx->DbgQ.KernelVa = NULL; Ctx->DbgQ.DeviceAddr = 0;
    Ctx->SfrVa = NULL; Ctx->SfrIova = 0; Ctx->QueueRegionSize = 0;
    VpuDmaFree(Ctx, &Ctx->QueueMem);
}

static NTSTATUS HfiQueueWriteCmd(VPU_CONTEXT *Ctx, const VOID *Packet, ULONG PacketSize) {
    if (!Ctx->CmdQ.QHdr || !Packet || PacketSize == 0 || (PacketSize & 3u) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    KIRQL irql;
    KeAcquireSpinLock(&Ctx->CmdQLock, &irql);

    volatile HFI_QUEUE_HEADER *q = Ctx->CmdQ.QHdr;
    ULONG wBytes = q->WriteIdx * sizeof(ULONG);
    ULONG rBytes = q->ReadIdx * sizeof(ULONG);
    ULONG freeBytes = (wBytes < rBytes) ? (rBytes - wBytes) : (IFACEQ_QUEUE_SIZE - (wBytes - rBytes));
    if (freeBytes <= PacketSize) {
        KeReleaseSpinLock(&Ctx->CmdQLock, irql);
        VpuLogf("HFI: CMDQ full (free=%u need=%u)", freeBytes, PacketSize);
        return STATUS_DEVICE_BUSY;
    }

    q->TxReq = 0u;
    ULONG newW = wBytes + PacketSize;
    if (newW < IFACEQ_QUEUE_SIZE) {
        RtlCopyMemory(Ctx->CmdQ.KernelVa + wBytes, Packet, PacketSize);
    } else {
        ULONG first = IFACEQ_QUEUE_SIZE - wBytes;
        ULONG rem   = PacketSize - first;
        if (first) RtlCopyMemory(Ctx->CmdQ.KernelVa + wBytes, Packet, first);
        if (rem)   RtlCopyMemory(Ctx->CmdQ.KernelVa, (const UCHAR *)Packet + first, rem);
        newW = rem;
    }

    __dsb(_ARM64_BARRIER_SY);
    q->WriteIdx = newW / sizeof(ULONG);
    __dsb(_ARM64_BARRIER_SY);
    VpuHwRaiseInterrupt(Ctx);

    KeReleaseSpinLock(&Ctx->CmdQLock, irql);
    KeSetEvent(&Ctx->WakeThreadEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static BOOLEAN HfiQueueRead(VPU_IFACE_Q *Q, PUCHAR OutBuf, ULONG MaxSize, PULONG OutSize) {
    if (!Q || !Q->QHdr || !OutBuf) return FALSE;
    volatile HFI_QUEUE_HEADER *q = Q->QHdr;
    ULONG wBytes = q->WriteIdx * sizeof(ULONG);
    ULONG rBytes = q->ReadIdx * sizeof(ULONG);
    ULONG rxReq  = (q->QueueType == IFACEQ_MSGQ_ID) ? 1u : 0u;

    if (rBytes == wBytes) {
        q->RxReq = rxReq;
        __dsb(_ARM64_BARRIER_SY);
        return FALSE;
    }
    if (rBytes >= IFACEQ_QUEUE_SIZE) {
        q->ReadIdx = q->WriteIdx;
        __dsb(_ARM64_BARRIER_SY);
        return FALSE;
    }

    __dsb(_ARM64_BARRIER_SY);
    ULONG pktSize = *(volatile ULONG *)(Q->KernelVa + rBytes);
    if (pktSize == 0 || (pktSize & 3u) != 0u || pktSize > MaxSize) {
        VpuLogf("HFI: bad pktSize=%u on q=%u (r=%u w=%u)", pktSize, (ULONG)q->QueueType, rBytes, wBytes);
        q->ReadIdx = q->WriteIdx;
        q->RxReq = rxReq;
        __dsb(_ARM64_BARRIER_SY);
        return FALSE;
    }

    ULONG newR = rBytes + pktSize;
    if (newR < IFACEQ_QUEUE_SIZE) {
        RtlCopyMemory(OutBuf, Q->KernelVa + rBytes, pktSize);
    } else {
        ULONG first = IFACEQ_QUEUE_SIZE - rBytes;
        ULONG rem   = pktSize - first;
        if (first) RtlCopyMemory(OutBuf, Q->KernelVa + rBytes, first);
        if (rem)   RtlCopyMemory(OutBuf + first, Q->KernelVa, rem);
        newR = rem;
    }

    q->RxReq = rxReq;
    q->ReadIdx = newR / sizeof(ULONG);
    __dsb(_ARM64_BARRIER_SY);

    if (OutSize) *OutSize = pktSize;
    return TRUE;
}

/* ---------------- HFI Gen 2 Packet Builders ---------------- */
static VOID HfiBeginHdr(VPU_CONTEXT *Ctx, HFI_HEADER *Hdr, ULONG SessionId) {
    RtlZeroMemory(Hdr, sizeof(*Hdr));
    Hdr->Size       = sizeof(HFI_HEADER);
    Hdr->SessionId  = SessionId;
    Hdr->HeaderId   = (ULONG)InterlockedIncrement((volatile LONG *)&Ctx->HeaderId);
    Hdr->NumPackets = 0u;
}

static VOID HfiAppendPkt(VPU_CONTEXT *Ctx, HFI_HEADER *Hdr, ULONG Type, ULONG Flags,
                         ULONG PayloadInfo, ULONG Port, const VOID *Payload, ULONG PayloadSize) {
    HFI_PACKET *pkt = (HFI_PACKET *)((PUCHAR)Hdr + Hdr->Size);
    ULONG hdrBytes = FIELD_OFFSET(HFI_PACKET, Payload);
    ULONG totalSz  = hdrBytes + PayloadSize;
    RtlZeroMemory(pkt, totalSz);
    pkt->Size        = totalSz;
    pkt->Type        = Type;
    pkt->Flags       = Flags;
    pkt->PayloadInfo = PayloadInfo;
    pkt->Port        = Port;
    pkt->PacketId    = (ULONG)InterlockedIncrement((volatile LONG *)&Ctx->PacketId);
    if (Payload && PayloadSize > 0) {
        RtlCopyMemory(pkt->Payload, Payload, PayloadSize);
    }
    Hdr->NumPackets++;
    Hdr->Size += totalSz;
}

static NTSTATUS HfiSendSinglePkt(VPU_CONTEXT *Ctx, ULONG SessionId, ULONG Type, ULONG Flags,
                                 ULONG PayloadInfo, ULONG Port, const VOID *Payload, ULONG PayloadSize) {
    UCHAR stackBuf[512];
    ULONG need = sizeof(HFI_HEADER) + FIELD_OFFSET(HFI_PACKET, Payload) + PayloadSize;
    if (need > sizeof(stackBuf)) return STATUS_BUFFER_OVERFLOW;

    HFI_HEADER *hdr = (HFI_HEADER *)stackBuf;
    HfiBeginHdr(Ctx, hdr, SessionId);
    HfiAppendPkt(Ctx, hdr, Type, Flags, PayloadInfo, Port, Payload, PayloadSize);
    return HfiQueueWriteCmd(Ctx, hdr, hdr->Size);
}

static NTSTATUS HfiSendSysInit(VPU_CONTEXT *Ctx) {
    UCHAR buf[512];
    HFI_HEADER *hdr = (HFI_HEADER *)buf;
    HfiBeginHdr(Ctx, hdr, 0u);

    ULONG v = HFI_VIDEO_ARCH_LX;
    HfiAppendPkt(Ctx, hdr, HFI_CMD_INIT,
                 HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_NON_DISCARDABLE,
                 HFI_PAYLOAD_U32, HFI_PORT_NONE, &v, sizeof(v));

    /* Exact SM8550 ubwc_4_0_hbb16 properties */
    v = 8u;  HfiAppendPkt(Ctx, hdr, HFI_PROP_UBWC_MAX_CHANNELS,      HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, &v, sizeof(v));
    v = 32u; HfiAppendPkt(Ctx, hdr, HFI_PROP_UBWC_MAL_LENGTH,        HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, &v, sizeof(v));
    v = 16u; HfiAppendPkt(Ctx, hdr, HFI_PROP_UBWC_HBB,               HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, &v, sizeof(v));
    v = 0u;  HfiAppendPkt(Ctx, hdr, HFI_PROP_UBWC_BANK_SWZL_LEVEL1,  HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, &v, sizeof(v));
    v = 1u;  HfiAppendPkt(Ctx, hdr, HFI_PROP_UBWC_BANK_SWZL_LEVEL2,  HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, &v, sizeof(v));
    v = 1u;  HfiAppendPkt(Ctx, hdr, HFI_PROP_UBWC_BANK_SWZL_LEVEL3,  HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, &v, sizeof(v));
    v = 1u;  HfiAppendPkt(Ctx, hdr, HFI_PROP_UBWC_BANK_SPREADING,    HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, &v, sizeof(v));

    return HfiQueueWriteCmd(Ctx, hdr, hdr->Size);
}

static NTSTATUS HfiSendImageVersion(VPU_CONTEXT *Ctx) {
    return HfiSendSinglePkt(Ctx, 0u, HFI_PROP_IMAGE_VERSION,
                            HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_GET_PROPERTY,
                            HFI_PAYLOAD_NONE, HFI_PORT_NONE, NULL, 0u);
}

static NTSTATUS HfiSendInterframePowerCollapse(VPU_CONTEXT *Ctx) {
    ULONG val = 1u; /* HFI_TRUE (exact match to iris_hfi_gen2_packet_sys_interframe_powercollapse) */
    return HfiSendSinglePkt(Ctx, 0u, HFI_PROP_INTRA_FRAME_POWER_COLLAPSE,
                            HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, &val, sizeof(val));
}

static NTSTATUS HfiSendSysPcPrep(VPU_CONTEXT *Ctx) {
    /* Exact match to upstream iris_hfi_gen2_packet_sys_pc_prep */
    return HfiSendSinglePkt(Ctx, 0u, HFI_CMD_POWER_COLLAPSE,
                            HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_NONE, HFI_PORT_NONE, NULL, 0u);
}

/* Wait helper for session commands while holding Sess->Lock (releases lock during wait!) */
static NTSTATUS HfiSendCmdAndWaitLocked(VPU_CONTEXT *Ctx, VPU_SESSION *Sess, ULONG HdrSessionId,
                                        ULONG Type, ULONG Flags, ULONG PayloadInfo, ULONG Port,
                                        const VOID *Payload, ULONG PayloadSize, ULONG TimeoutMs,
                                        const char *CmdName) {
    KeClearEvent(&Sess->CmdDoneEvent);
    Sess->CmdOk = FALSE;
    NTSTATUS st = HfiSendSinglePkt(Ctx, HdrSessionId, Type, Flags, PayloadInfo, Port, Payload, PayloadSize);
    if (!NT_SUCCESS(st)) return st;

    KeReleaseMutex(&Sess->Lock, FALSE);
    LARGE_INTEGER to;
    to.QuadPart = -10000LL * (LONGLONG)TimeoutMs;
    NTSTATUS wst = KeWaitForSingleObject(&Sess->CmdDoneEvent, Executive, KernelMode, FALSE, &to);
    KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);

    if (!Sess->InUse) return STATUS_CANCELLED;
    if (wst == STATUS_TIMEOUT) {
        VpuLogf("HFI: %s sid=%u port=%u TIMEOUT (%ums) cmdQ(r=%u w=%u) msgQ(r=%u w=%u) sfr='%s'",
                CmdName, Sess->SessionId, Port, TimeoutMs,
                Ctx->CmdQ.QHdr ? Ctx->CmdQ.QHdr->ReadIdx : 0u,
                Ctx->CmdQ.QHdr ? Ctx->CmdQ.QHdr->WriteIdx : 0u,
                Ctx->MsgQ.QHdr ? Ctx->MsgQ.QHdr->ReadIdx : 0u,
                Ctx->MsgQ.QHdr ? Ctx->MsgQ.QHdr->WriteIdx : 0u,
                (Ctx->SfrVa && Ctx->SfrVa[4]) ? (const char *)(Ctx->SfrVa + 4) : "");
        VpuHwDumpDiag(Ctx, CmdName);
        VpuLogFlush();
        return STATUS_IO_TIMEOUT;
    }
    if (!Sess->CmdOk || Sess->ErrorState) {
        VpuLogf("HFI: %s sid=%u port=%u FAILED cmdOk=%u err=%u lastErr=0x%08x",
                CmdName, Sess->SessionId, Port, (ULONG)Sess->CmdOk, (ULONG)Sess->ErrorState, Sess->LastErrorCode);
        VpuLogFlush();
        return STATUS_DEVICE_DATA_ERROR;
    }
    return STATUS_SUCCESS;
}

/* ---------------- Buffer Queueing Helpers ---------------- */
static NTSTATUS HfiQueueInternalBuf(VPU_CONTEXT *Ctx, VPU_SESSION *Sess, ULONG HfiBufType,
                                    ULONG Port, ULONG Index, const VPU_DMA_BUF *Dma, BOOLEAN Release) {
    if (!Dma || !Dma->Iova || !Dma->Size) return STATUS_SUCCESS;

    if (HfiBufType == HFI_BUFFER_COMV && !Release) {
        /* Linux iris_hfi_gen2_set_num_comv: MIN_BUFFERS (4) for enc, fw_min_count (or 4) for dec */
        ULONG numComv = Sess->IsEncode ? 4u : (Sess->FwMinCount ? Sess->FwMinCount : 4u);
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_COMV_BUFFER_COUNT,
                         HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &numComv, sizeof(numComv));
    }

    HFI_BUFFER hb;
    RtlZeroMemory(&hb, sizeof(hb));
    hb.Type        = HfiBufType;
    hb.Index       = Index;
    hb.BaseAddress = (ULONGLONG)Dma->Iova;
    hb.AddrOffset  = 0u;
    hb.BufferSize  = Dma->Size;
    hb.DataOffset  = 0u;
    hb.DataSize    = 0u;
    hb.Flags       = HFI_BUF_HOST_FLAGS_CB_NON_SECURE | (Release ? HFI_BUF_HOST_FLAG_RELEASE : 0u);

    ULONG pktFlags = HFI_HOST_FLAGS_INTR_REQUIRED | (Release ? HFI_HOST_FLAGS_RESPONSE_REQUIRED : 0u);
    return HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_BUFFER, pktFlags,
                            HFI_PAYLOAD_STRUCTURE, Port, &hb, sizeof(hb));
}

static NTSTATUS HfiQueueIoSlot(VPU_CONTEXT *Ctx, VPU_SESSION *Sess, VPU_IO_SLOT *Slot, BOOLEAN IsInput) {
    HFI_BUFFER hb;
    RtlZeroMemory(&hb, sizeof(hb));
    if (!Sess->IsEncode) {
        hb.Type = IsInput ? HFI_BUFFER_BITSTREAM : HFI_BUFFER_RAW;
    } else {
        hb.Type = IsInput ? HFI_BUFFER_RAW : HFI_BUFFER_BITSTREAM;
    }
    ULONG port = (hb.Type == HFI_BUFFER_BITSTREAM) ? HFI_PORT_BITSTREAM : HFI_PORT_RAW;

    hb.Index       = Slot->Index;
    hb.BaseAddress = (ULONGLONG)Slot->Dma.Iova;
    hb.AddrOffset  = 0u;
    hb.BufferSize  = (!Sess->IsEncode && IsInput) ? VPU_ALIGN(Slot->Dma.Size, 256u) : Slot->Dma.Size;
    hb.DataOffset  = IsInput ? Slot->DataOffset : 0u;
    hb.DataSize    = IsInput ? Slot->DataSize : 0u;
    hb.Timestamp   = IsInput ? Slot->TimestampNs : 0ULL;
    hb.Flags       = HFI_BUF_HOST_FLAGS_CB_NON_SECURE;
    if (IsInput && (Slot->Flags & VPU_BUF_FLAG_CODEC_CONFIG)) {
        hb.Flags |= HFI_BUF_HOST_FLAG_CODEC_CONFIG;
    }

    Slot->InFirmware = TRUE;
    Slot->Ready      = FALSE;
    __dsb(_ARM64_BARRIER_SY);

    return HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_BUFFER,
                            HFI_HOST_FLAGS_INTR_REQUIRED,
                            HFI_PAYLOAD_STRUCTURE, port, &hb, sizeof(hb));
}

/* ---------------- Decoder Output Setup & Automatic DRC Application ---------------- */
static VOID GetDecConfigParamTable(ULONG Codec, const ULONG **OutTbl, PULONG OutCount) {
    switch (Codec) {
    case VPU_CODEC_DECODE_HEVC: *OutTbl = g_DecInParamsHevc; *OutCount = ARRAYSIZE(g_DecInParamsHevc); break;
    case VPU_CODEC_DECODE_VP9:  *OutTbl = g_DecInParamsVp9;  *OutCount = ARRAYSIZE(g_DecInParamsVp9);  break;
    case VPU_CODEC_DECODE_AV1:  *OutTbl = g_DecInParamsAv1;  *OutCount = ARRAYSIZE(g_DecInParamsAv1);  break;
    default:                    *OutTbl = g_DecInParamsH264; *OutCount = ARRAYSIZE(g_DecInParamsH264); break;
    }
}

static VOID FreeSessionOutputAndDpb(VPU_CONTEXT *Ctx, VPU_SESSION *Sess) {
    for (ULONG i = 0; i < Sess->OutCount; i++) {
        VpuDmaFree(Ctx, &Sess->OutSlots[i].Dma);
        RtlZeroMemory(&Sess->OutSlots[i], sizeof(Sess->OutSlots[i]));
    }
    Sess->OutCount = 0;
    for (ULONG i = 0; i < Sess->DpbCount; i++) {
        VpuDmaFree(Ctx, &Sess->DpbBufs[i]);
    }
    Sess->DpbCount = 0;
}

static VOID RetireOrFreeBuf(VPU_CONTEXT *Ctx, VPU_SESSION *Sess, ULONG HfiBufType, ULONG Port, VPU_DMA_BUF *Buf) {
    if (!Buf || !Buf->Size) return;
    HfiQueueInternalBuf(Ctx, Sess, HfiBufType, Port, 0u, Buf, TRUE);
    if (Sess->RetiredCount < VPU_MAX_INT_BUFS) {
        /* Keep mapped in SMMU until session close so FW never faults on in-flight release */
        Sess->RetiredBufs[Sess->RetiredCount++] = *Buf;
        RtlZeroMemory(Buf, sizeof(*Buf));
    } else {
        VpuDmaFree(Ctx, Buf);
    }
}

static NTSTATUS EnsureDecIntBuf(VPU_CONTEXT *Ctx, VPU_SESSION *Sess, VPU_BUF_KIND Kind,
                                ULONG HfiBufType, VPU_DMA_BUF *Buf) {
    if (VpuCalcInternalBufCount(Sess, Kind) == 0) return STATUS_SUCCESS;
    ULONG sz = VpuCalcInternalBufSize(Sess, Kind);
    if (sz == 0) return STATUS_SUCCESS;
    if (Buf->Iova && Buf->Size >= sz) return STATUS_SUCCESS;

    if (Buf->Iova) {
        RetireOrFreeBuf(Ctx, Sess, HfiBufType, HFI_PORT_BITSTREAM, Buf);
    }
    NTSTATUS st = VpuDmaAlloc(Ctx, sz, 0u, FALSE, Buf);
    if (!NT_SUCCESS(st)) return st;
    return HfiQueueInternalBuf(Ctx, Sess, HfiBufType, HFI_PORT_BITSTREAM, 0u, Buf, FALSE);
}

static NTSTATUS AllocAndQueueDecInputIntBufs(VPU_CONTEXT *Ctx, VPU_SESSION *Sess) {
    NTSTATUS st;
    st = EnsureDecIntBuf(Ctx, Sess, VPU_BUF_BIN,      HFI_BUFFER_BIN,          &Sess->BinBuf);
    if (!NT_SUCCESS(st)) return st;
    st = EnsureDecIntBuf(Ctx, Sess, VPU_BUF_COMV,     HFI_BUFFER_COMV,         &Sess->ComvBuf);
    if (!NT_SUCCESS(st)) return st;
    st = EnsureDecIntBuf(Ctx, Sess, VPU_BUF_NON_COMV, HFI_BUFFER_NON_COMV,     &Sess->NonComvBuf);
    if (!NT_SUCCESS(st)) return st;
    st = EnsureDecIntBuf(Ctx, Sess, VPU_BUF_LINE,     HFI_BUFFER_LINE,         &Sess->LineBuf);
    if (!NT_SUCCESS(st)) return st;
    st = EnsureDecIntBuf(Ctx, Sess, VPU_BUF_PARTIAL,  HFI_BUFFER_PARTIAL_DATA, &Sess->PartialBuf);
    return st;
}

static NTSTATUS StartDecoderOutputPortLocked(VPU_CONTEXT *Ctx, VPU_SESSION *Sess) {
    /* Called with Sess->Lock held; does NOT block waiting for HFI responses! */
    ULONG w = (Sess->SrcSubcr.BitstreamResolution >> 16) & 0xFFFFu;
    ULONG h = Sess->SrcSubcr.BitstreamResolution & 0xFFFFu;
    if (w < 64u) w = Sess->Width ? Sess->Width : 320u;
    if (h < 64u) h = Sess->Height ? Sess->Height : 240u;

    Sess->Width  = w;
    Sess->Height = h;

    ULONG is10Bit = (Sess->SrcSubcr.BitDepth == ((10u << 16) | 10u));
    Sess->PixelFormat = is10Bit ? VPU_PIXFMT_P010 : VPU_PIXFMT_NV12;

    if (is10Bit) {
        Sess->AlignedWidth  = VPU_ALIGN(w, 128u);
        Sess->AlignedHeight = VPU_ALIGN(h, 32u);
        Sess->StrideY       = VPU_ALIGN(w * 2u, 256u);
        Sess->ScanlinesY    = Sess->AlignedHeight;
        Sess->StrideUV      = Sess->StrideY;
        Sess->ScanlinesUV   = VPU_ALIGN((h + 1u) >> 1, 16u);
        Sess->OutBufSize    = VpuCalcYuvSizeP010(w, h);
    } else {
        Sess->AlignedWidth  = VPU_ALIGN(w, 128u);
        Sess->AlignedHeight = VPU_ALIGN(h, 32u);
        Sess->StrideY       = Sess->AlignedWidth;
        Sess->ScanlinesY    = Sess->AlignedHeight;
        Sess->StrideUV      = Sess->StrideY;
        Sess->ScanlinesUV   = Sess->ScanlinesY / 2u;
        Sess->OutBufSize    = VpuCalcYuvSizeNv12(w, h);
    }

    /* Decode crop offsets */
    ULONG cLeft  = (Sess->SrcSubcr.CropOffsets[0] >> 16) & 0xFFFFu;
    ULONG cTop   = Sess->SrcSubcr.CropOffsets[0] & 0xFFFFu;
    ULONG cRight = (Sess->SrcSubcr.CropOffsets[1] >> 16) & 0xFFFFu;
    ULONG cBot   = Sess->SrcSubcr.CropOffsets[1] & 0xFFFFu;
    Sess->CropLeft   = (USHORT)cLeft;
    Sess->CropTop    = (USHORT)cTop;
    Sess->CropWidth  = (USHORT)((w > cLeft + cRight) ? (w - cLeft - cRight) : w);
    Sess->CropHeight = (USHORT)((h > cTop + cBot)    ? (h - cTop - cBot)    : h);

    if (Sess->SrcSubcr.FwMinCount > 0) {
        Sess->FwMinCount = Sess->SrcSubcr.FwMinCount;
    }
    if (Sess->FwMinCount < 4u) Sess->FwMinCount = 4u;
    if (Sess->FwMinCount > VPU_MAX_INT_BUFS) Sess->FwMinCount = VPU_MAX_INT_BUFS;

    VpuLogf("HFI: DRC session %u -> %ux%u (aligned %ux%u stride=%u fmt=%u fwMin=%u crop=%ux%u)",
            Sess->SessionId, w, h, Sess->AlignedWidth, Sess->AlignedHeight,
            Sess->StrideY, Sess->PixelFormat, Sess->FwMinCount, Sess->CropWidth, Sess->CropHeight);

    /* 1. Re-allocate input internal buffers for actual stream resolution & set stage/pipe */
    NTSTATUS st = AllocAndQueueDecInputIntBufs(Ctx, Sess);
    if (!NT_SUCCESS(st)) return st;

    Sess->Stage = ((w * h) < (1280u * 720u)) ? 1u : 2u;
    Sess->Pipe  = VPU_NUM_VPP_PIPES;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_STAGE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_NONE, &Sess->Stage, sizeof(ULONG));
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_PIPE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_NONE, &Sess->Pipe, sizeof(ULONG));

    /* 2. Configure output port (OPB_ENABLE=1 for linear NV12/P010 + UBWC DPB) */
    ULONG opb = 1u;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_OPB_ENABLE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_RAW, &opb, sizeof(opb));

    ULONG colFmt = Sess->PixelFormat;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_COLOR_FORMAT, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32_ENUM, HFI_PORT_RAW, &colFmt, sizeof(colFmt));

    ULONG linStride[2];
    linStride[0] = (Sess->AlignedWidth << 16) | Sess->AlignedHeight;
    linStride[1] = (Sess->AlignedWidth << 16) | (Sess->AlignedHeight / 2u);
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_64_PACKED, HFI_PORT_RAW, linStride, sizeof(linStride));

    ULONG maxHostOutBufs = HFI_DEFAULT_MAX_HOST_BUF_COUNT;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_BUFFER_HOST_MAX_COUNT, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_RAW, &maxHostOutBufs, sizeof(maxHostOutBufs));

    /* 3. Subscribe output port settings change & mirror src_subcr -> dst_subcr properties */
    const ULONG *cfgTbl = NULL;
    ULONG cfgCnt = 0;
    GetDecConfigParamTable(Sess->Codec, &cfgTbl, &cfgCnt);

    if (!Sess->OpscPropsSet) {
        ULONG subPay[32];
        subPay[0] = HFI_MODE_PORT_SETTINGS_CHANGE;
        for (ULONG i = 0; i < cfgCnt; i++) subPay[i + 1] = cfgTbl[i];
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_SUBSCRIBE_MODE,
                         HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                         HFI_PAYLOAD_U32_ARRAY, HFI_PORT_RAW, subPay, (cfgCnt + 1u) * sizeof(ULONG));

        Sess->DstSubcr = Sess->SrcSubcr;
        for (ULONG i = 0; i < cfgCnt; i++) {
            ULONG prop = cfgTbl[i];
            ULONG val[2] = {0, 0};
            ULONG pSz = sizeof(ULONG), pType = HFI_PAYLOAD_U32;
            switch (prop) {
            case HFI_PROP_BITSTREAM_RESOLUTION:       val[0] = Sess->DstSubcr.BitstreamResolution; break;
            case HFI_PROP_CROP_OFFSETS:               val[0] = Sess->DstSubcr.CropOffsets[0]; val[1] = Sess->DstSubcr.CropOffsets[1]; pSz = 8u; pType = HFI_PAYLOAD_64_PACKED; break;
            case HFI_PROP_CODED_FRAMES:               val[0] = Sess->DstSubcr.CodedFrames; break;
            case HFI_PROP_LUMA_CHROMA_BIT_DEPTH:      val[0] = Sess->DstSubcr.BitDepth; break;
            case HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT: val[0] = Sess->DstSubcr.FwMinCount; break;
            case HFI_PROP_PIC_ORDER_CNT_TYPE:         val[0] = Sess->DstSubcr.PicOrderCnt; break;
            case HFI_PROP_SIGNAL_COLOR_INFO:          val[0] = Sess->DstSubcr.ColorInfo; break;
            case HFI_PROP_PROFILE:                    val[0] = Sess->DstSubcr.Profile; break;
            case HFI_PROP_LEVEL:                      val[0] = Sess->DstSubcr.Level; break;
            case HFI_PROP_TIER:                       val[0] = Sess->DstSubcr.Tier; break;
            case HFI_PROP_AV1_FILM_GRAIN_PRESENT:     val[0] = Sess->DstSubcr.FilmGrain; break;
            case HFI_PROP_AV1_SUPER_BLOCK_ENABLED:    val[0] = Sess->DstSubcr.SuperBlock; break;
            default: continue;
            }
            HfiSendSinglePkt(Ctx, Sess->SessionId, prop, HFI_HOST_FLAGS_NONE, pType, HFI_PORT_RAW, val, pSz);
        }
        Sess->OpscPropsSet = TRUE;
    }

    /* Subscribe output properties (picture type etc.) */
    const ULONG *outProps = g_DecSubOutPropsAvc;
    ULONG outPropCnt = ARRAYSIZE(g_DecSubOutPropsAvc);
    if (Sess->Codec == VPU_CODEC_DECODE_HEVC)      { outProps = g_DecSubOutPropsHev; outPropCnt = ARRAYSIZE(g_DecSubOutPropsHev); }
    else if (Sess->Codec == VPU_CODEC_DECODE_VP9)  { outProps = g_DecSubOutPropsVp9; outPropCnt = ARRAYSIZE(g_DecSubOutPropsVp9); }
    else if (Sess->Codec == VPU_CODEC_DECODE_AV1)  { outProps = g_DecSubOutPropsAv1; outPropCnt = ARRAYSIZE(g_DecSubOutPropsAv1); }

    ULONG subPropPay[16];
    subPropPay[0] = HFI_MODE_PROPERTY;
    for (ULONG i = 0; i < outPropCnt; i++) subPropPay[i + 1] = outProps[i];
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_SUBSCRIBE_MODE,
                     HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                     HFI_PAYLOAD_U32_ARRAY, HFI_PORT_RAW, subPropPay, (outPropCnt + 1u) * sizeof(ULONG));

    /* 4. Allocate DPB (UBWC) & Output (linear NV12/P010) pools */
    FreeSessionOutputAndDpb(Ctx, Sess);

    ULONG dpbCnt = VpuCalcInternalBufCount(Sess, VPU_BUF_DPB);
    ULONG dpbSz  = VpuCalcInternalBufSize(Sess, VPU_BUF_DPB);
    for (ULONG i = 0; i < dpbCnt; i++) {
        st = VpuDmaAlloc(Ctx, dpbSz, 0u, FALSE, &Sess->DpbBufs[i]);
        if (!NT_SUCCESS(st)) return st;
        Sess->DpbCount++;
    }

    ULONG outCnt = VPU_MIN(VPU_MAX(Sess->FwMinCount + 4u, 8u), VPU_MAX_IO_BUFS);
    for (ULONG i = 0; i < outCnt; i++) {
        st = VpuDmaAlloc(Ctx, Sess->OutBufSize, 0u, FALSE, &Sess->OutSlots[i].Dma);
        if (!NT_SUCCESS(st)) return st;
        Sess->OutSlots[i].Index = i;
        Sess->OutCount++;
    }

    /* 5. Resume paused input port (SETTINGS_CHANGE) & start output port */
    if (Sess->InputPaused) {
        ULONG resumeReason = HFI_CMD_SETTINGS_CHANGE;
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_RESUME,
                         HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                         HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &resumeReason, sizeof(resumeReason));
        Sess->InputPaused = FALSE;
    }

    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_START,
                     HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                     HFI_PAYLOAD_NONE, HFI_PORT_RAW, NULL, 0u);

    /* 6. Queue all DPB buffers and all linear output buffers to firmware */
    for (ULONG i = 0; i < Sess->DpbCount; i++) {
        HfiQueueInternalBuf(Ctx, Sess, HFI_BUFFER_DPB, HFI_PORT_RAW, i, &Sess->DpbBufs[i], FALSE);
    }
    for (ULONG i = 0; i < Sess->OutCount; i++) {
        HfiQueueIoSlot(Ctx, Sess, &Sess->OutSlots[i], FALSE);
    }

    Sess->OutputStarted = TRUE;
    Sess->OutputPaused  = FALSE;
    Sess->IpscPending   = FALSE;
    Sess->FmtChanged    = TRUE;
    KeSetEvent(&Sess->DrcEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

/* ---------------- HFI Response Dispatcher (runs inside VpuResponseThread) ---------------- */
static VPU_SESSION *FindSessionById(VPU_CONTEXT *Ctx, ULONG SessionId) {
    if (SessionId == 0) return NULL;
    for (ULONG i = 0; i < VPU_MAX_SESSIONS; i++) {
        if (Ctx->Sessions[i].InUse && Ctx->Sessions[i].SessionId == SessionId) {
            return &Ctx->Sessions[i];
        }
    }
    return NULL;
}

/* ---------------- Diagnostic HFI RX Packet Logger (first 60 packets per boot/session) ---------------- */
static VOID LogHfiRxHeaderDiag(VPU_CONTEXT *Ctx, const HFI_HEADER *Hdr) {
    const UCHAR *cur = (const UCHAR *)Hdr + sizeof(HFI_HEADER);
    const UCHAR *end = (const UCHAR *)Hdr + Hdr->Size;
    VPU_SESSION *drainSess = (Hdr->SessionId != 0u) ? FindSessionById(Ctx, Hdr->SessionId) : NULL;
    BOOLEAN isDrainPhase = (drainSess && (drainSess->DrainPending || drainSess->DrainDone));

    for (ULONG i = 0; i < Hdr->NumPackets && cur + FIELD_OFFSET(HFI_PACKET, Payload) <= end; i++) {
        const HFI_PACKET *pkt = (const HFI_PACKET *)cur;
        if (pkt->Size < FIELD_OFFSET(HFI_PACKET, Payload) || cur + pkt->Size > end) break;

        LONG seq = InterlockedIncrement(&Ctx->DiagMsgLogCount);
        BOOLEAN logDrain = (isDrainPhase && drainSess->DrainDiagCount < 25u);
        if (seq <= 60 || logDrain) {
            const char *tag = (seq <= 60) ? "HFI_RX" : "HFI_RX_DRAIN";
            LONG num = (seq <= 60) ? seq : (LONG)(++drainSess->DrainDiagCount);
            if (pkt->Type == HFI_CMD_BUFFER && pkt->PayloadInfo == HFI_PAYLOAD_STRUCTURE &&
                pkt->Size >= FIELD_OFFSET(HFI_PACKET, Payload) + sizeof(HFI_BUFFER)) {
                const HFI_BUFFER *hb = (const HFI_BUFFER *)pkt->Payload;
                VpuLogf("%s[%d]: sid=%u pkt=0x%08x(BUF) flg=0x%x port=%u pinfo=%u bType=%u idx=%u sz=%u bFlg=0x%x",
                        tag, (int)num, Hdr->SessionId, pkt->Type, pkt->Flags, pkt->Port, pkt->PayloadInfo,
                        hb->Type, hb->Index, hb->DataSize, hb->Flags);
            } else {
                ULONG payBytes = pkt->Size - FIELD_OFFSET(HFI_PACKET, Payload);
                ULONG pay0 = (payBytes >= 4u) ? pkt->Payload[0] : 0u;
                VpuLogf("%s[%d]: sid=%u pkt=0x%08x flg=0x%x port=%u pinfo=%u payLen=%u pay0=0x%08x",
                        tag, (int)num, Hdr->SessionId, pkt->Type, pkt->Flags, pkt->Port, pkt->PayloadInfo,
                        payBytes, pay0);
            }
        }
        cur += pkt->Size;
    }
}

static VOID HandleSystemResponse(VPU_CONTEXT *Ctx, const HFI_HEADER *Hdr) {
    const UCHAR *cur = (const UCHAR *)Hdr + sizeof(HFI_HEADER);
    const UCHAR *end = (const UCHAR *)Hdr + Hdr->Size;

    for (ULONG i = 0; i < Hdr->NumPackets && cur + FIELD_OFFSET(HFI_PACKET, Payload) <= end; i++) {
        const HFI_PACKET *pkt = (const HFI_PACKET *)cur;
        if (pkt->Size < FIELD_OFFSET(HFI_PACKET, Payload) || cur + pkt->Size > end) break;

        if ((pkt->Flags & HFI_FW_FLAGS_SYSTEM_ERROR) ||
            (pkt->Type > HFI_SYSTEM_ERROR_BEGIN && pkt->Type < HFI_SYSTEM_ERROR_END)) {
            VpuLogf("HFI: SYSTEM ERROR pkt=0x%08x flags=0x%08x", pkt->Type, pkt->Flags);
            Ctx->SysInitOk = FALSE;
            KeSetEvent(&Ctx->SysInitEvent, IO_NO_INCREMENT, FALSE);
            VpuHwDumpDiag(Ctx, "SYS_ERR");
            VpuLogFlush();
        } else if (pkt->Type == HFI_CMD_INIT) {
            Ctx->SysInitOk = ((pkt->Flags & HFI_FW_FLAGS_SUCCESS) != 0u);
            VpuLogf("HFI: SYS_INIT response flags=0x%08x ok=%u", pkt->Flags, (ULONG)Ctx->SysInitOk);
            KeSetEvent(&Ctx->SysInitEvent, IO_NO_INCREMENT, FALSE);
        } else if (pkt->Type == HFI_PROP_IMAGE_VERSION) {
            ULONG payBytes = pkt->Size - FIELD_OFFSET(HFI_PACKET, Payload);
            const UCHAR *src = (const UCHAR *)pkt->Payload;
            ULONG copyLen = VPU_MIN(payBytes, (ULONG)sizeof(Ctx->FwVersion) - 1u);
            for (ULONG k = 0; k < copyLen; k++) {
                CHAR ch = (CHAR)src[k];
                Ctx->FwVersion[k] = (ch >= 32 && ch < 127) ? ch : ' ';
            }
            /* Trim trailing spaces */
            while (copyLen > 0 && Ctx->FwVersion[copyLen - 1] == ' ') copyLen--;
            Ctx->FwVersion[copyLen] = '\0';
            VpuLogf("HFI: FW_VERSION = '%s'", Ctx->FwVersion);
            KeSetEvent(&Ctx->ImgVerEvent, IO_NO_INCREMENT, FALSE);
            VpuLogFlush();
        } else if (pkt->Type == HFI_CMD_OPEN) {
            /* Firmware may reply to HFI_CMD_OPEN with hdr->SessionId == 0 (session_id in payload or pending) */
            ULONG payBytes = pkt->Size - FIELD_OFFSET(HFI_PACKET, Payload);
            ULONG sid = (payBytes >= 4u) ? pkt->Payload[0] : (ULONG)InterlockedCompareExchange(&Ctx->PendingOpenSessionId, 0, 0);
            BOOLEAN ok = ((pkt->Flags & HFI_FW_FLAGS_SUCCESS) != 0u) && !(pkt->Flags & HFI_FW_FLAGS_SESSION_ERROR);
            VpuLogf("HFI: SYS HFI_CMD_OPEN response sid=%u flags=0x%08x ok=%u", sid, pkt->Flags, (ULONG)ok);
            VPU_SESSION *sess = FindSessionById(Ctx, sid);
            if (sess) {
                sess->CmdOk = ok;
                if (!ok) { sess->ErrorState = TRUE; sess->LastErrorCode = pkt->Type; }
                KeSetEvent(&sess->CmdDoneEvent, IO_NO_INCREMENT, FALSE);
            }
            if (!ok) VpuLogFlush();
        } else if ((pkt->Flags & HFI_FW_FLAGS_SESSION_ERROR) ||
                   (pkt->Type > HFI_SESSION_ERROR_BEGIN && pkt->Type < HFI_SESSION_ERROR_END)) {
            VpuLogf("HFI: SYS-level SESSION ERROR pkt=0x%08x flags=0x%08x port=%u", pkt->Type, pkt->Flags, pkt->Port);
            VpuLogFlush();
        }
        cur += pkt->Size;
    }
}

static VOID HandleSessionResponse(VPU_CONTEXT *Ctx, const HFI_HEADER *Hdr) {
    VPU_SESSION *Sess = FindSessionById(Ctx, Hdr->SessionId);
    if (!Sess) {
        VpuLogf("HFI: response for unknown sid=%u numPkts=%u", Hdr->SessionId, Hdr->NumPackets);
        return;
    }

    KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
    if (!Sess->InUse) {
        KeReleaseMutex(&Sess->Lock, FALSE);
        return;
    }

    const UCHAR *start = (const UCHAR *)Hdr + sizeof(HFI_HEADER);
    const UCHAR *end   = (const UCHAR *)Hdr + Hdr->Size;

    /* Pass 1: Process errors, info, and properties FIRST (exact Linux ordering!) */
    const UCHAR *cur = start;
    for (ULONG i = 0; i < Hdr->NumPackets && cur + FIELD_OFFSET(HFI_PACKET, Payload) <= end; i++) {
        const HFI_PACKET *pkt = (const HFI_PACKET *)cur;
        if (pkt->Size < FIELD_OFFSET(HFI_PACKET, Payload) || cur + pkt->Size > end) break;

        if ((pkt->Flags & HFI_FW_FLAGS_SESSION_ERROR) ||
            (pkt->Type > HFI_SESSION_ERROR_BEGIN && pkt->Type < HFI_SESSION_ERROR_END)) {
            VpuLogf("HFI: session %u ERROR type=0x%08x flags=0x%08x port=%u (drain=%u/%u)",
                    Sess->SessionId, pkt->Type, pkt->Flags, pkt->Port,
                    (ULONG)Sess->DrainPending, (ULONG)Sess->DrainDone);
            if (!Sess->DrainDone) {
                Sess->ErrorState = TRUE;
                Sess->LastErrorCode = pkt->Type;
                Sess->CmdOk = FALSE;
                KeSetEvent(&Sess->CmdDoneEvent, IO_NO_INCREMENT, FALSE);
                KeSetEvent(&Sess->InFreeEvent, IO_NO_INCREMENT, FALSE);
                KeSetEvent(&Sess->OutReadyEvent, IO_NO_INCREMENT, FALSE);
                VpuHwDumpDiag(Ctx, "SESS_ERR");
            }
            VpuLogFlush();
        } else if (pkt->Type == HFI_INFO_HFI_FLAG_DRAIN_LAST) {
            VpuLogf("HFI: session %u INFO DRAIN_LAST", Sess->SessionId);
            Sess->DrainDone = TRUE;
            Sess->OutputPaused = TRUE;
            Sess->DrainPending = FALSE;
            KeSetEvent(&Sess->OutReadyEvent, IO_NO_INCREMENT, FALSE);
            VpuLogFlush();
        } else if (pkt->Type > HFI_INFORMATION_BEGIN && pkt->Type < HFI_INFORMATION_END) {
            VpuLogf("HFI: session %u INFO type=0x%08x flags=0x%08x port=%u",
                    Sess->SessionId, pkt->Type, pkt->Flags, pkt->Port);
        } else if (pkt->Type > HFI_PROP_BEGIN && pkt->Type < HFI_PROP_END &&
                   !(pkt->Flags & HFI_FW_FLAGS_INFORMATION)) {
            ULONG payBytes = pkt->Size - FIELD_OFFSET(HFI_PACKET, Payload);
            if (payBytes >= 4u) {
                switch (pkt->Type) {
                case HFI_PROP_BITSTREAM_RESOLUTION:       Sess->SrcSubcr.BitstreamResolution = pkt->Payload[0]; break;
                case HFI_PROP_CROP_OFFSETS:
                    Sess->SrcSubcr.CropOffsets[0] = pkt->Payload[0];
                    if (payBytes >= 8u) Sess->SrcSubcr.CropOffsets[1] = pkt->Payload[1];
                    break;
                case HFI_PROP_LUMA_CHROMA_BIT_DEPTH:      Sess->SrcSubcr.BitDepth    = pkt->Payload[0]; break;
                case HFI_PROP_CODED_FRAMES:               Sess->SrcSubcr.CodedFrames = pkt->Payload[0]; break;
                case HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT: Sess->SrcSubcr.FwMinCount  = pkt->Payload[0]; break;
                case HFI_PROP_PIC_ORDER_CNT_TYPE:         Sess->SrcSubcr.PicOrderCnt = pkt->Payload[0]; break;
                case HFI_PROP_SIGNAL_COLOR_INFO:          Sess->SrcSubcr.ColorInfo   = pkt->Payload[0]; break;
                case HFI_PROP_PROFILE:                    Sess->SrcSubcr.Profile     = pkt->Payload[0]; break;
                case HFI_PROP_LEVEL:                      Sess->SrcSubcr.Level       = pkt->Payload[0]; break;
                case HFI_PROP_TIER:                       Sess->SrcSubcr.Tier        = pkt->Payload[0]; break;
                case HFI_PROP_AV1_FILM_GRAIN_PRESENT:     Sess->SrcSubcr.FilmGrain   = pkt->Payload[0]; break;
                case HFI_PROP_AV1_SUPER_BLOCK_ENABLED:    Sess->SrcSubcr.SuperBlock  = pkt->Payload[0]; break;
                case HFI_PROP_PICTURE_TYPE:               Sess->LastPicType          = pkt->Payload[0]; break;
                default: break;
                }
            }
        }
        cur += pkt->Size;
    }

    /* Pass 2: Process commands (BUFFER, SETTINGS_CHANGE, DRAIN, START, STOP, CLOSE, OPEN) */
    BOOLEAN triggerFirstIpsc = FALSE;
    cur = start;
    for (ULONG i = 0; i < Hdr->NumPackets && cur + FIELD_OFFSET(HFI_PACKET, Payload) <= end; i++) {
        const HFI_PACKET *pkt = (const HFI_PACKET *)cur;
        if (pkt->Size < FIELD_OFFSET(HFI_PACKET, Payload) || cur + pkt->Size > end) break;

        if (pkt->Type == HFI_CMD_BUFFER && pkt->PayloadInfo == HFI_PAYLOAD_STRUCTURE &&
            pkt->Size >= FIELD_OFFSET(HFI_PACKET, Payload) + sizeof(HFI_BUFFER)) {
            const HFI_BUFFER *hb = (const HFI_BUFFER *)pkt->Payload;
            BOOLEAN isInputBuf = (!Sess->IsEncode) ? (hb->Type == HFI_BUFFER_BITSTREAM) : (hb->Type == HFI_BUFFER_RAW);
            BOOLEAN isOutputBuf = (!Sess->IsEncode) ? (hb->Type == HFI_BUFFER_RAW) : (hb->Type == HFI_BUFFER_BITSTREAM);

            if (isInputBuf && hb->Index < Sess->InCount) {
                Sess->InSlots[hb->Index].InFirmware = FALSE;
                KeSetEvent(&Sess->InFreeEvent, IO_NO_INCREMENT, FALSE);
            } else if (isOutputBuf && hb->Index < Sess->OutCount) {
                VPU_IO_SLOT *slot = &Sess->OutSlots[hb->Index];
                slot->InFirmware  = FALSE;
                if (pkt->Flags & HFI_FW_FLAGS_SESSION_ERROR) {
                    /* Rejected output buffer (e.g. post-drain pause): do not clobber ready frame or recycle */
                    KeSetEvent(&Sess->OutReadyEvent, IO_NO_INCREMENT, FALSE);
                } else {
                    slot->DataOffset  = hb->DataOffset;
                    slot->DataSize    = hb->DataSize;
                    slot->TimestampNs = hb->Timestamp;
                    slot->PictureType = Sess->LastPicType;
                    Sess->LastPicType = 0u;
                    slot->Flags       = 0u;
                    if (hb->Flags & HFI_BUF_FW_FLAG_LAST) {
                        slot->Flags |= VPU_BUF_FLAG_EOS;
                        Sess->DrainDone = TRUE;
                        Sess->OutputPaused = TRUE;
                        Sess->DrainPending = FALSE;
                        VpuLogf("HFI: session %u BUF DRAIN_LAST idx=%u sz=%u",
                                Sess->SessionId, hb->Index, hb->DataSize);
                        VpuLogFlush();
                    }
                    if (slot->PictureType == VPU_PIC_TYPE_IDR || slot->PictureType == VPU_PIC_TYPE_I) {
                        slot->Flags |= VPU_BUF_FLAG_KEYFRAME;
                    }
                    if (hb->DataSize > 0 || (hb->Flags & HFI_BUF_FW_FLAG_LAST)) {
                        slot->OrderSeq = ++Sess->NextOutSeq;
                        slot->Ready    = TRUE;
                        if (hb->DataSize > 0) {
                            Sess->OutputFramesReceived++;
                            if (Sess->IsEncode) InterlockedIncrement64(&Ctx->TotalFramesEncoded);
                            else                InterlockedIncrement64(&Ctx->TotalFramesDecoded);
                        }
                        KeSetEvent(&Sess->OutReadyEvent, IO_NO_INCREMENT, FALSE);
                    } else if (Sess->OutputStarted && !Sess->ErrorState && !Sess->IpscPending &&
                               !Sess->DrainPending && !Sess->DrainDone && !Sess->OutputPaused) {
                        /* Empty buffer returned without EOS during normal streaming — recycle to FW */
                        HfiQueueIoSlot(Ctx, Sess, slot, FALSE);
                    }
                }
            }
        } else if (pkt->Type == HFI_CMD_SETTINGS_CHANGE && pkt->Port == HFI_PORT_BITSTREAM) {
            Sess->InputPaused = TRUE;
            Sess->IpscPending = TRUE;
            if (!Sess->OutputStarted) {
                triggerFirstIpsc = TRUE;
            } else {
                KeSetEvent(&Sess->OutReadyEvent, IO_NO_INCREMENT, FALSE);
            }
        } else if (pkt->Type == HFI_CMD_DRAIN) {
            /* SM8550 VPU30 vfw-3.1 returns flags=0x1 on decoder DRAIN and flags=0x0 (no error bits)
             * on encoder DRAIN before cleanly emitting frame N + BUF DRAIN_LAST! Only treat as fatal
             * when SESSION_ERROR or SYSTEM_ERROR flag is set. */
            if (!(pkt->Flags & (HFI_FW_FLAGS_SESSION_ERROR | HFI_FW_FLAGS_SYSTEM_ERROR))) {
                Sess->InputPaused = TRUE;
                VpuLogf("HFI: session %u DRAIN ACK flags=0x%08x port=%u", Sess->SessionId, pkt->Flags, pkt->Port);
            } else {
                VpuLogf("HFI: session %u DRAIN failed flags=0x%08x port=%u", Sess->SessionId, pkt->Flags, pkt->Port);
                Sess->ErrorState = TRUE;
                KeSetEvent(&Sess->OutReadyEvent, IO_NO_INCREMENT, FALSE);
                VpuLogFlush();
            }
        } else if (pkt->Type == HFI_CMD_START) {
            BOOLEAN ok = ((pkt->Flags & HFI_FW_FLAGS_SUCCESS) != 0u) && !(pkt->Flags & HFI_FW_FLAGS_SESSION_ERROR);
            Sess->CmdOk = ok;
            if (!ok) {
                VpuLogf("HFI: session %u START port=%u FAILED flags=0x%08x", Sess->SessionId, pkt->Port, pkt->Flags);
                Sess->ErrorState = TRUE;
                VpuLogFlush();
            }
            KeSetEvent(&Sess->CmdDoneEvent, IO_NO_INCREMENT, FALSE);
        } else if (pkt->Type == HFI_CMD_STOP || pkt->Type == HFI_CMD_CLOSE || pkt->Type == HFI_CMD_OPEN) {
            BOOLEAN ok = ((pkt->Flags & HFI_FW_FLAGS_SUCCESS) != 0u) && !(pkt->Flags & HFI_FW_FLAGS_SESSION_ERROR);
            Sess->CmdOk = ok;
            if (!ok) {
                VpuLogf("HFI: session %u cmd=0x%08x port=%u FAILED flags=0x%08x",
                        Sess->SessionId, pkt->Type, pkt->Port, pkt->Flags);
                VpuLogFlush();
            }
            KeSetEvent(&Sess->CmdDoneEvent, IO_NO_INCREMENT, FALSE);
        }
        cur += pkt->Size;
    }

    if (triggerFirstIpsc && !Sess->ErrorState) {
        NTSTATUS drcSt = StartDecoderOutputPortLocked(Ctx, Sess);
        if (!NT_SUCCESS(drcSt)) {
            VpuLogf("HFI: auto-DRC StartDecoderOutputPort failed st=0x%08x", (ULONG)drcSt);
            Sess->ErrorState = TRUE;
            KeSetEvent(&Sess->OutReadyEvent, IO_NO_INCREMENT, FALSE);
            VpuLogFlush();
        }
    }

    KeReleaseMutex(&Sess->Lock, FALSE);
}

static VOID FlushDebugQueue(VPU_CONTEXT *Ctx) {
    ULONG pktSize = 0;
    while (HfiQueueRead(&Ctx->DbgQ, Ctx->RespScratch, IFACEQ_MAX_PKT_SIZE - 1u, &pktSize)) {
        if (pktSize > sizeof(HFI_DEBUG_HEADER) + 1u) {
            Ctx->RespScratch[pktSize] = '\0';
            const char *msg = (const char *)(Ctx->RespScratch + sizeof(HFI_DEBUG_HEADER) + 1u);
            VpuLogf("FW_DBG: %s", msg);
        }
    }
}

static VOID VpuResponseThread(PVOID Param) {
    VPU_CONTEXT *Ctx = (VPU_CONTEXT *)Param;
    VpuLogf("HFI: response poll thread started");

    ULONG idleCount = 0;
    while (InterlockedCompareExchange(&Ctx->StopThread, 0, 0) == 0) {
        ULONG intr = VpuHwClearInterrupt(Ctx);
        if (intr & (1u << 3)) { /* A2HWD watchdog */
            VpuLogf("HFI: WATCHDOG INTERRUPT detected (intr=0x%08x)!", intr);
            VpuLogFlush();
        }

        BOOLEAN gotAny = FALSE;
        ULONG pktSize = 0;
        while (HfiQueueRead(&Ctx->MsgQ, Ctx->RespScratch, IFACEQ_MAX_PKT_SIZE, &pktSize)) {
            gotAny = TRUE;
            if (pktSize >= sizeof(HFI_HEADER)) {
                HFI_HEADER *hdr = (HFI_HEADER *)Ctx->RespScratch;
                if (hdr->Size <= pktSize) {
                    LogHfiRxHeaderDiag(Ctx, hdr);
                    if (hdr->SessionId == 0u) {
                        HandleSystemResponse(Ctx, hdr);
                    } else {
                        HandleSessionResponse(Ctx, hdr);
                    }
                }
            }
        }
        FlushDebugQueue(Ctx);

        if (gotAny) {
            idleCount = 0;
        } else {
            idleCount++;
            if (idleCount < 20u) {
                VpuStallUs(100);
            } else {
                PVOID waitObjs[2] = { &Ctx->StopThreadEvent, &Ctx->WakeThreadEvent };
                LARGE_INTEGER dt;
                /* Standby-friendly idle: 500 ms when booted with 0 active sessions, 1 ms when active */
                if (Ctx->Booted && Ctx->ActiveSessions == 0u && idleCount >= 40u) {
                    dt.QuadPart = -10000LL * 500LL; /* 500 ms */
                } else {
                    dt.QuadPart = -10000LL; /* 1 ms */
                }
                NTSTATUS wst = KeWaitForMultipleObjects(2, waitObjs, WaitAny, Executive, KernelMode, FALSE, &dt, NULL);
                if (wst == STATUS_WAIT_1) {
                    idleCount = 0; /* Command queued: immediately resume fast polling */
                }
            }
        }
    }

    VpuLogf("HFI: response poll thread exiting");
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---------------- Core Boot / Shutdown (caller holds LifecycleLock) ---------------- */
static VOID VpuHfiShutdownLocked(VPU_CONTEXT *Ctx) {
    /* Fully idempotent: safe if already powered off by Modern Standby, IRP_MJ_SHUTDOWN, or DriverUnload */
    if (!Ctx->Booted && !Ctx->FwRunning && !Ctx->Smmu.Initialized &&
        !Ctx->IrisBase && !Ctx->GccBase && !Ctx->VideoCcBase &&
        !Ctx->RespThreadObj && !Ctx->QueueMem.CpuVa) {
        return;
    }

    /* Close all active sessions first (VpuHfiCloseSession takes Sess->Lock -> CoreLock, never LifecycleLock) */
    for (ULONG i = 0; i < VPU_MAX_SESSIONS; i++) {
        if (Ctx->Sessions[i].InUse) {
            VpuHfiCloseSession(Ctx, Ctx->Sessions[i].SessionId, NULL);
        }
    }

    KeWaitForSingleObject(&Ctx->CoreLock, Executive, KernelMode, FALSE, NULL);

    /* Gracefully park Xtensa CPU in power-collapse WFI before halting via PAS_SHUTDOWN(9)
     * (matches upstream iris_vpu_prepare_pc -> sys_pc_prep -> poll PC_READY + WFI) */
    if (Ctx->Booted && Ctx->FwRunning && Ctx->CmdQ.QHdr) {
        if (!VpuHwWaitPowerCollapseReady(Ctx, FALSE)) {
            HfiSendSysPcPrep(Ctx);
            VpuHwWaitPowerCollapseReady(Ctx, TRUE);
        }
    }

    if (Ctx->RespThreadObj) {
        InterlockedExchange(&Ctx->StopThread, 1);
        KeSetEvent(&Ctx->StopThreadEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(Ctx->RespThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Ctx->RespThreadObj);
        Ctx->RespThreadObj = NULL;
    }
    if (Ctx->RespScratch) {
        ExFreePoolWithTag(Ctx->RespScratch, VPU_POOL_TAG);
        Ctx->RespScratch = NULL;
    }

    VpuHwUnloadFirmware(Ctx);
    VpuHwPowerOff(Ctx);
    HfiQueuesDeinit(Ctx);
    VpuSmmuDeinit(Ctx);
    VpuHwUnmapMmio(Ctx);

    /* Reset runtime state cleanly so a subsequent VpuHfiBoot after Modern Standby wake succeeds */
    Ctx->Booted       = FALSE;
    Ctx->FwRunning    = FALSE;
    Ctx->SysInitOk    = FALSE;
    Ctx->LastBootStep = 0u;
    Ctx->HeaderId     = 0u;
    Ctx->PacketId     = 0u;
    Ctx->FwVersion[0] = '\0';
    InterlockedExchange(&Ctx->StopThread, 0);
    InterlockedExchange(&Ctx->PendingOpenSessionId, 0);
    KeClearEvent(&Ctx->StopThreadEvent);
    KeClearEvent(&Ctx->WakeThreadEvent);
    KeClearEvent(&Ctx->SysInitEvent);
    KeClearEvent(&Ctx->ImgVerEvent);

    VpuLogFlush();
    KeReleaseMutex(&Ctx->CoreLock, FALSE);
}

static NTSTATUS VpuHfiBootLocked(VPU_CONTEXT *Ctx, PCWSTR FwPath, ULONG TargetMhz, BOOLEAN ForceReboot) {
    if (InterlockedCompareExchange(&Ctx->SystemShuttingDown, 0, 0) != 0) {
        return STATUS_SHUTDOWN_IN_PROGRESS;
    }

    /* Remember last firmware path & target clock for seamless auto-reboot after Modern Standby wake */
    if (FwPath && FwPath[0]) {
        ULONG i = 0;
        while (i < ARRAYSIZE(Ctx->LastFwPath) - 1u && FwPath[i]) {
            Ctx->LastFwPath[i] = FwPath[i];
            i++;
        }
        Ctx->LastFwPath[i] = L'\0';
    }
    if (TargetMhz) {
        Ctx->LastTargetMhz = TargetMhz;
    } else if (Ctx->LastTargetMhz == 0u) {
        Ctx->LastTargetMhz = 720u;
    }

    if (Ctx->Booted && !ForceReboot) {
        return STATUS_SUCCESS;
    }
    if (Ctx->Booted && ForceReboot) {
        VpuHfiShutdownLocked(Ctx);
    }

    KeWaitForSingleObject(&Ctx->CoreLock, Executive, KernelMode, FALSE, NULL);

    NTSTATUS st;
    Ctx->LastBootStep  = 1u;
    Ctx->LastBootError = STATUS_SUCCESS;
    Ctx->FwVersion[0]  = '\0';

    /* Step 1: SMMU CB + SMRs 0x1940 / 0x1947 */
    st = VpuSmmuInit(Ctx);
    if (!NT_SUCCESS(st)) goto fail;

    /* Step 2: HFI shared queues + SFR @ IOVA 0x26000000 */
    Ctx->LastBootStep = 2u;
    st = HfiQueuesInit(Ctx);
    if (!NT_SUCCESS(st)) goto fail;

    /* Step 3: Power on GCC, VideoCC, PLL0, MVS0C/MVS0 GDSCs & Iris MMIO */
    Ctx->LastBootStep = 3u;
    st = VpuHwPowerOn(Ctx, TargetMhz ? TargetMhz : Ctx->LastTargetMhz);
    if (!NT_SUCCESS(st)) goto fail;

    /* Step 4: Load vpu30_4v.mbn + PAS auth + MP_VIDEO_VAR */
    Ctx->LastBootStep = 4u;
    st = VpuHwLoadAndAuthFirmware(Ctx, (FwPath && FwPath[0]) ? FwPath : (Ctx->LastFwPath[0] ? Ctx->LastFwPath : NULL));
    if (!NT_SUCCESS(st)) goto fail;

    /* Step 5: Program UC_REGION / QTBL / SFR + CTRL_INIT handshake */
    Ctx->LastBootStep = 5u;
    st = VpuHwBootFirmware(Ctx);
    if (!NT_SUCCESS(st)) goto fail;

    /* Step 6: Switch MVS0_GDSC to HW_CONTROL (exact iris_vpu_switch_to_hwmode) */
    Ctx->LastBootStep = 6u;
    st = VpuHwSwitchToHwMode(Ctx);
    if (!NT_SUCCESS(st)) goto fail;

    /* Step 7: Start polled response thread */
    Ctx->LastBootStep = 7u;
    if (!Ctx->RespScratch) {
        Ctx->RespScratch = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, IFACEQ_MAX_PKT_SIZE, VPU_POOL_TAG);
        if (!Ctx->RespScratch) { st = STATUS_INSUFFICIENT_RESOURCES; goto fail; }
    }
    InterlockedExchange(&Ctx->StopThread, 0);
    KeClearEvent(&Ctx->StopThreadEvent);
    KeClearEvent(&Ctx->WakeThreadEvent);
    KeClearEvent(&Ctx->SysInitEvent);
    KeClearEvent(&Ctx->ImgVerEvent);
    Ctx->SysInitOk = FALSE;

    st = PsCreateSystemThread(&Ctx->RespThreadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                              VpuResponseThread, Ctx);
    if (!NT_SUCCESS(st)) goto fail;
    ObReferenceObjectByHandle(Ctx->RespThreadHandle, THREAD_ALL_ACCESS, *PsThreadType,
                              KernelMode, (PVOID *)&Ctx->RespThreadObj, NULL);
    ZwClose(Ctx->RespThreadHandle);
    Ctx->RespThreadHandle = NULL;

    /* Step 8: Send HFI_CMD_INIT (with SM8550 UBWC 4.0 HBB16) + HFI_PROP_IMAGE_VERSION + IFPC */
    Ctx->LastBootStep = 8u;
    InterlockedExchange(&Ctx->DiagMsgLogCount, 0);
    st = HfiSendSysInit(Ctx);
    if (!NT_SUCCESS(st)) goto fail;

    LARGE_INTEGER to;
    to.QuadPart = -10000LL * 3000LL; /* 3 s timeout */
    st = KeWaitForSingleObject(&Ctx->SysInitEvent, Executive, KernelMode, FALSE, &to);
    if (st == STATUS_TIMEOUT || !Ctx->SysInitOk) {
        ULONG cbFsr = 0, gfsr = 0;
        VpuSmmuReadFaults(&Ctx->Smmu, &cbFsr, &gfsr);
        VpuLogf("HFI: SYS_INIT failed st=0x%08x ok=%u cbFsr=0x%08x gfsr=0x%08x sfr='%s'",
                (ULONG)st, (ULONG)Ctx->SysInitOk, cbFsr, gfsr,
                (Ctx->SfrVa && Ctx->SfrVa[4]) ? (const char *)(Ctx->SfrVa + 4) : "");
        st = STATUS_IO_TIMEOUT;
        goto fail;
    }

    Ctx->LastBootStep = 9u;
    HfiSendImageVersion(Ctx);
    to.QuadPart = -10000LL * 1500LL;
    KeWaitForSingleObject(&Ctx->ImgVerEvent, Executive, KernelMode, FALSE, &to);

    /* Match upstream iris_hfi_core_init(): enable interframe power collapse after boot */
    HfiSendInterframePowerCollapse(Ctx);

    Ctx->Booted            = TRUE;
    Ctx->StandbyPoweredOff = FALSE;
    Ctx->LastBootStep      = 10u;
    Ctx->LastBootError     = STATUS_SUCCESS;
    VpuLogf("HFI: VPU30 BOOT COMPLETE! fw='%s' cb=%u pll0=%uMHz",
            Ctx->FwVersion, Ctx->Smmu.CbIndex, Ctx->Pll0RateMhz);
    VpuLogFlush();
    KeReleaseMutex(&Ctx->CoreLock, FALSE);
    return STATUS_SUCCESS;

fail:
    Ctx->LastBootError = st;
    VpuLogf("HFI: BOOT FAILED at step %u st=0x%08x", Ctx->LastBootStep, (ULONG)st);
    VpuLogFlush();
    KeReleaseMutex(&Ctx->CoreLock, FALSE);
    VpuHfiShutdownLocked(Ctx);
    return st;
}

NTSTATUS VpuHfiBoot(VPU_CONTEXT *Ctx, PCWSTR FwPath, ULONG TargetMhz, BOOLEAN ForceReboot) {
    KeWaitForSingleObject(&Ctx->LifecycleLock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS st = VpuHfiBootLocked(Ctx, FwPath, TargetMhz, ForceReboot);
    KeReleaseMutex(&Ctx->LifecycleLock, FALSE);
    return st;
}

VOID VpuHfiShutdown(VPU_CONTEXT *Ctx) {
    KeWaitForSingleObject(&Ctx->LifecycleLock, Executive, KernelMode, FALSE, NULL);
    VpuHfiShutdownLocked(Ctx);
    KeReleaseMutex(&Ctx->LifecycleLock, FALSE);
}

VOID VpuHfiIdlePowerOff(VPU_CONTEXT *Ctx) {
    KeWaitForSingleObject(&Ctx->LifecycleLock, Executive, KernelMode, FALSE, NULL);
    if (InterlockedCompareExchange(&Ctx->DisplayState, 0, 0) == 0 &&
        InterlockedCompareExchange(&Ctx->SystemShuttingDown, 0, 0) == 0 &&
        Ctx->Booted && Ctx->ActiveSessions == 0u) {
        VpuLogf("PWR: Display OFF (Modern Standby) with 0 active sessions -> powering off Iris VPU30");
        VpuLogFlush();
        VpuHfiShutdownLocked(Ctx);
        Ctx->StandbyPoweredOff = TRUE;
        VpuLogf("PWR: Iris VPU30 powered off for Modern Standby (0 mW; ready for auto-reboot on wake)");
        VpuLogFlush();
    }
    KeReleaseMutex(&Ctx->LifecycleLock, FALSE);
}

/* ---------------- Open Session (Decode or Encode) ---------------- */
static NTSTATUS SetupDecodeSession(VPU_CONTEXT *Ctx, VPU_SESSION *Sess) {
    /* Send HFI_PROP_DEC_DEFAULT_HEADER = 0 */
    ULONG defHdr = 0u;
    NTSTATUS st = HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_DEC_DEFAULT_HEADER,
                                   HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &defHdr, sizeof(defHdr));
    if (!NT_SUCCESS(st)) return st;

    /* Initial bitstream input config params: use valid minimum 96x96 + min_output=4 so every real stream
     * (>=128x128) cleanly triggers FIRST_IPSC with exact firmware DPB/resolution/crop metadata! */
    ULONG reqW = Sess->Width ? Sess->Width : 320u;
    ULONG reqH = Sess->Height ? Sess->Height : 240u;
    ULONG initW = 96u;
    ULONG initH = 96u;
    ULONG codecAlign = (Sess->Codec == VPU_CODEC_DECODE_HEVC) ? 32u : 16u;

    Sess->SrcSubcr.BitstreamResolution = (VPU_ALIGN(initW, codecAlign) << 16) | VPU_ALIGN(initH, codecAlign);
    Sess->SrcSubcr.CropOffsets[0] = 0u;
    Sess->SrcSubcr.CropOffsets[1] = 0u;
    Sess->SrcSubcr.BitDepth       = (8u << 16) | 8u;
    Sess->SrcSubcr.CodedFrames    = 1u; /* progressive (HFI_BITMASK_FRAME_MBS_ONLY_FLAG) */
    Sess->SrcSubcr.FwMinCount     = 4u; /* Linux MIN_BUFFERS = 4 */
    Sess->SrcSubcr.PicOrderCnt    = 0u;
    Sess->SrcSubcr.ColorInfo      = HFI_DEFAULT_SIGNAL_COLOR_INFO;
    Sess->SrcSubcr.Profile        = (Sess->Codec == VPU_CODEC_DECODE_H264) ? 4u : 0u; /* HIGH / MAIN / P0 */
    Sess->SrcSubcr.Level          = (Sess->Codec == VPU_CODEC_DECODE_H264) ? 18u :
                                    (Sess->Codec == VPU_CODEC_DECODE_HEVC) ? 12u :
                                    (Sess->Codec == VPU_CODEC_DECODE_VP9)  ? 12u : 17u;
    Sess->SrcSubcr.Tier           = 0u;
    Sess->SrcSubcr.FilmGrain      = 0u;
    Sess->SrcSubcr.SuperBlock     = 0u;

    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_BITSTREAM_RESOLUTION, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &Sess->SrcSubcr.BitstreamResolution, sizeof(ULONG));
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_CROP_OFFSETS, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_64_PACKED, HFI_PORT_BITSTREAM, Sess->SrcSubcr.CropOffsets, sizeof(Sess->SrcSubcr.CropOffsets));
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_LUMA_CHROMA_BIT_DEPTH, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &Sess->SrcSubcr.BitDepth, sizeof(ULONG));
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &Sess->SrcSubcr.FwMinCount, sizeof(ULONG));
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_PROFILE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, &Sess->SrcSubcr.Profile, sizeof(ULONG));
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_LEVEL, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, &Sess->SrcSubcr.Level, sizeof(ULONG));
    if (Sess->Codec == VPU_CODEC_DECODE_H264) {
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_CODED_FRAMES, HFI_HOST_FLAGS_NONE,
                         HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &Sess->SrcSubcr.CodedFrames, sizeof(ULONG));
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_PIC_ORDER_CNT_TYPE, HFI_HOST_FLAGS_NONE,
                         HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &Sess->SrcSubcr.PicOrderCnt, sizeof(ULONG));
    }
    if (Sess->Codec == VPU_CODEC_DECODE_HEVC || Sess->Codec == VPU_CODEC_DECODE_AV1) {
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_TIER, HFI_HOST_FLAGS_NONE,
                         HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, &Sess->SrcSubcr.Tier, sizeof(ULONG));
    }
    if (Sess->Codec != VPU_CODEC_DECODE_VP9) {
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_SIGNAL_COLOR_INFO, HFI_HOST_FLAGS_NONE,
                         HFI_PAYLOAD_32_PACKED, HFI_PORT_BITSTREAM, &Sess->SrcSubcr.ColorInfo, sizeof(ULONG));
    }

    /* Linux inst_fw_cap_sm8550_dec: INPUT_BUF_HOST_MAX_COUNT = 64 on HFI_PORT_BITSTREAM */
    ULONG maxHostBufs = HFI_DEFAULT_MAX_HOST_BUF_COUNT;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_BUFFER_HOST_MAX_COUNT, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &maxHostBufs, sizeof(maxHostBufs));

    Sess->Stage = ((reqW * reqH) < (1280u * 720u) || Sess->LowLatency) ? 1u : 2u;
    Sess->Pipe  = VPU_NUM_VPP_PIPES;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_STAGE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_NONE, &Sess->Stage, sizeof(ULONG));
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_PIPE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_NONE, &Sess->Pipe, sizeof(ULONG));

    /* Allocate & queue PERSIST buffer + initial input internal buffers */
    ULONG persistSz = VpuCalcInternalBufSize(Sess, VPU_BUF_PERSIST);
    if (persistSz) {
        st = VpuDmaAlloc(Ctx, persistSz, 0u, FALSE, &Sess->PersistBuf);
        if (!NT_SUCCESS(st)) return st;
        st = HfiQueueInternalBuf(Ctx, Sess, HFI_BUFFER_PERSIST, HFI_PORT_NONE, 0u, &Sess->PersistBuf, FALSE);
        if (!NT_SUCCESS(st)) return st;
    }

    st = AllocAndQueueDecInputIntBufs(Ctx, Sess);
    if (!NT_SUCCESS(st)) return st;

    /* Allocate input bitstream pool (4 slots) */
    Sess->InBufSize = VpuCalcBitstreamSize(FALSE, Sess->Codec, reqW, reqH, 0u);
    Sess->InCount   = 4u;
    for (ULONG i = 0; i < Sess->InCount; i++) {
        st = VpuDmaAlloc(Ctx, Sess->InBufSize, 0u, FALSE, &Sess->InSlots[i].Dma);
        if (!NT_SUCCESS(st)) return st;
        Sess->InSlots[i].Index = i;
    }

    /* Subscribe input change params & input properties, then START input port */
    const ULONG *cfgTbl = NULL;
    ULONG cfgCnt = 0;
    GetDecConfigParamTable(Sess->Codec, &cfgTbl, &cfgCnt);
    ULONG subPay[32];
    subPay[0] = HFI_MODE_PORT_SETTINGS_CHANGE;
    for (ULONG i = 0; i < cfgCnt; i++) subPay[i + 1] = cfgTbl[i];
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_SUBSCRIBE_MODE,
                     HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                     HFI_PAYLOAD_U32_ARRAY, HFI_PORT_BITSTREAM, subPay, (cfgCnt + 1u) * sizeof(ULONG));
    Sess->IpscPropsSet = TRUE;

    ULONG subProp[4];
    subProp[0] = HFI_MODE_PROPERTY;
    subProp[1] = g_DecSubInProps[0];
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_SUBSCRIBE_MODE,
                     HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                     HFI_PAYLOAD_U32_ARRAY, HFI_PORT_BITSTREAM, subProp, 2u * sizeof(ULONG));

    st = HfiSendCmdAndWaitLocked(Ctx, Sess, Sess->SessionId, HFI_CMD_START,
                                 HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                                 HFI_PAYLOAD_NONE, HFI_PORT_BITSTREAM, NULL, 0u, 1000u, "DEC_START_IN");
    if (!NT_SUCCESS(st)) return st;

    Sess->InputStarted  = TRUE;
    Sess->AlignedWidth  = VPU_ALIGN(reqW, 128u);
    Sess->AlignedHeight = VPU_ALIGN(reqH, 32u);
    Sess->StrideY       = Sess->AlignedWidth;
    Sess->ScanlinesY    = Sess->AlignedHeight;
    Sess->StrideUV      = Sess->StrideY;
    Sess->ScanlinesUV   = Sess->ScanlinesY / 2u;
    Sess->OutBufSize    = VpuCalcYuvSizeNv12(reqW, reqH);
    return STATUS_SUCCESS;
}

static NTSTATUS SetupEncodeSession(VPU_CONTEXT *Ctx, VPU_SESSION *Sess) {
    ULONG w = Sess->Width;
    ULONG h = Sess->Height;
    ULONG codecAlign = (Sess->Codec == VPU_CODEC_ENCODE_HEVC) ? 32u : 16u;
    ULONG aw = VPU_ALIGN(w, 128u);
    ULONG ah = VPU_ALIGN(h, 32u);

    Sess->AlignedWidth  = aw;
    Sess->AlignedHeight = ah;
    Sess->StrideY       = aw;
    Sess->ScanlinesY    = ah;
    Sess->StrideUV      = aw;
    Sess->ScanlinesUV   = ah / 2u;
    Sess->PixelFormat   = VPU_PIXFMT_NV12;
    Sess->Stage         = (Sess->LowLatency || Sess->RcMode == VPU_RC_CBR_CFR || Sess->RcMode == VPU_RC_CBR_VFR) ? 1u : 2u;
    Sess->Pipe          = VPU_NUM_VPP_PIPES;

    /* ---- 1. Input port fw_caps (exact match to iris_venc_streamon_input + inst_fw_cap_sm8550_enc) ---- */
    /* NOTE: HFI_PROP_PIPE is decoder-only on SM8550 (NOT in inst_fw_cap_sm8550_enc!) */
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_STAGE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_NONE, &Sess->Stage, sizeof(ULONG));

    ULONG bitrate = Sess->Bitrate ? Sess->Bitrate : 4000000u;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_TOTAL_BITRATE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_RAW, &bitrate, sizeof(bitrate));

    /* Linux iris_set_peak_bitrate(): ONLY set TOTAL_PEAK_BITRATE in CBR mode */
    if (Sess->RcMode == VPU_RC_CBR_CFR || Sess->RcMode == VPU_RC_CBR_VFR) {
        ULONG peakBr = bitrate;
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_TOTAL_PEAK_BITRATE, HFI_HOST_FLAGS_NONE,
                         HFI_PAYLOAD_U32, HFI_PORT_RAW, &peakBr, sizeof(peakBr));
    }

    ULONG fps = (Sess->FpsDen ? (Sess->FpsNum / Sess->FpsDen) : 30u);
    if (fps == 0u) fps = 30u;
    ULONG gop = Sess->GopLength ? Sess->GopLength : (fps * 2u - 1u);
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_MAX_GOP_FRAMES, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_RAW, &gop, sizeof(gop));

    /* CRITICAL (inst_fw_cap_sm8550_enc): INPUT_BUF_HOST_MAX_COUNT = 64 on HFI_PORT_RAW */
    ULONG maxHostBufs = HFI_DEFAULT_MAX_HOST_BUF_COUNT;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_BUFFER_HOST_MAX_COUNT, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_RAW, &maxHostBufs, sizeof(maxHostBufs));

    ULONG flip = 0u; /* HFI_DISABLE_FLIP */
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_FLIP, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32_ENUM, HFI_PORT_RAW, &flip, sizeof(flip));

    /* ---- 2. ARP persist buffer + Input port (HFI_PORT_RAW) config params + START(RAW) ---- */
    NTSTATUS st;
    ULONG sz;

    sz = VpuCalcInternalBufSize(Sess, VPU_BUF_ARP);
    st = VpuDmaAlloc(Ctx, sz, 0u, FALSE, &Sess->ArpBuf);
    if (!NT_SUCCESS(st)) return st;
    HfiQueueInternalBuf(Ctx, Sess, HFI_BUFFER_ARP, HFI_PORT_NONE, 0u, &Sess->ArpBuf, FALSE);

    ULONG colFmt = VPU_PIXFMT_NV12;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_COLOR_FORMAT, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32_ENUM, HFI_PORT_RAW, &colFmt, sizeof(colFmt));

    ULONG rawRes = (w << 16) | h;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_RAW_RESOLUTION, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_32_PACKED, HFI_PORT_RAW, &rawRes, sizeof(rawRes));

    ULONG rawCrop[2] = { 0u, 0u };
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_CROP_OFFSETS, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_64_PACKED, HFI_PORT_RAW, rawCrop, sizeof(rawCrop));

    ULONG linStride[2] = { (aw << 16) | ah, (aw << 16) | (ah / 2u) };
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_64_PACKED, HFI_PORT_RAW, linStride, sizeof(linStride));

    ULONG colorInfo = HFI_DEFAULT_SIGNAL_COLOR_INFO;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_SIGNAL_COLOR_INFO, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_32_PACKED, HFI_PORT_RAW, &colorInfo, sizeof(colorInfo));

    st = HfiSendCmdAndWaitLocked(Ctx, Sess, Sess->SessionId, HFI_CMD_START,
                                 HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                                 HFI_PAYLOAD_NONE, HFI_PORT_RAW, NULL, 0u, 1000u, "ENC_START_RAW");
    if (!NT_SUCCESS(st)) return st;
    Sess->InputStarted = TRUE;

    /* ---- 3. Output port fw_caps (exact match to iris_venc_streamon_output + inst_fw_cap_sm8550_enc) ---- */
    ULONG profile = Sess->Profile;
    ULONG level   = Sess->Level;
    if (profile == 0xFFFFFFFFu) profile = (Sess->Codec == VPU_CODEC_ENCODE_HEVC) ? 0u : 4u; /* HEVC Main / H264 High */
    if (level   == 0xFFFFFFFFu) level   = (Sess->Codec == VPU_CODEC_ENCODE_HEVC) ? 7u : 14u; /* Level 5.0 */

    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_PROFILE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, &profile, sizeof(profile));
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_LEVEL, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, &level, sizeof(level));

    ULONG hdrMode = Sess->PrependSpsPps ? HFI_SEQ_HEADER_PREFIX_WITH_SYNC_FRAME : HFI_SEQ_HEADER_JOINED_WITH_1ST_FRAME;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_SEQ_HEADER_MODE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, &hdrMode, sizeof(hdrMode));

    ULONG rcMode = Sess->RcMode;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_RATE_CONTROL, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, &rcMode, sizeof(rcMode));

    ULONG tdRc = 0u;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_TIME_DELTA_BASED_RC, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &tdRc, sizeof(tdRc));

    if (Sess->Codec == VPU_CODEC_ENCODE_H264) {
        ULONG cabac = (profile >= 2u) ? 1u : 0u; /* CABAC for Main/High, CAVLC for Baseline */
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_CABAC_SESSION, HFI_HOST_FLAGS_NONE,
                         HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &cabac, sizeof(cabac));
    }

    if (Sess->QpMin > 0u || Sess->QpMax > 0u) {
        ULONG qpMin = Sess->QpMin ? Sess->QpMin : 1u;
        ULONG qpMax = Sess->QpMax ? Sess->QpMax : 51u;
        ULONG minQpPack = (qpMin & 0xFFu) | ((qpMin & 0xFFu) << 8) | ((qpMin & 0xFFu) << 16) | (0x7u << 24);
        ULONG maxQpPack = (qpMax & 0xFFu) | ((qpMax & 0xFFu) << 8) | ((qpMax & 0xFFu) << 16) | (0x7u << 24);
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_MIN_QP_PACKED, HFI_HOST_FLAGS_NONE,
                         HFI_PAYLOAD_32_PACKED, HFI_PORT_BITSTREAM, &minQpPack, sizeof(minQpPack));
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_MAX_QP_PACKED, HFI_HOST_FLAGS_NONE,
                         HFI_PAYLOAD_32_PACKED, HFI_PORT_BITSTREAM, &maxQpPack, sizeof(maxQpPack));
    }

    ULONG irPeriod = 0u;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_IR_RANDOM_PERIOD, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &irPeriod, sizeof(irPeriod));

    ULONG bframes = 0u;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_MAX_B_FRAMES, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &bframes, sizeof(bframes));

    /* CRITICAL (inst_fw_cap_sm8550_enc): OUTPUT_BUF_HOST_MAX_COUNT = 64 on HFI_PORT_BITSTREAM */
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_BUFFER_HOST_MAX_COUNT, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, &maxHostBufs, sizeof(maxHostBufs));

    ULONG rotation = 0u; /* HFI_ROTATION_NONE */
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_ROTATION, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, &rotation, sizeof(rotation));

    /* ---- 4. Output port (HFI_PORT_BITSTREAM) config params (matches sm8550_venc_output_config_params) ---- */
    ULONG bsRes = (VPU_ALIGN(w, codecAlign) << 16) | VPU_ALIGN(h, codecAlign);
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_BITSTREAM_RESOLUTION, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_32_PACKED, HFI_PORT_BITSTREAM, &bsRes, sizeof(bsRes));

    ULONG bsCrop[2];
    bsCrop[0] = 0u;
    bsCrop[1] = ((VPU_ALIGN(w, codecAlign) - w) << 16) | (VPU_ALIGN(h, codecAlign) - h);
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_CROP_OFFSETS, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_64_PACKED, HFI_PORT_BITSTREAM, bsCrop, sizeof(bsCrop));

    ULONG fpsQ16 = fps << 16;
    HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_FRAME_RATE, HFI_HOST_FLAGS_NONE,
                     HFI_PAYLOAD_Q16, HFI_PORT_BITSTREAM, &fpsQ16, sizeof(fpsQ16));

    /* ---- 5. Output internal buffers (BIN, COMV, NON_COMV, LINE, SCRATCH_2/DPB) + START output port ---- */
    sz = VpuCalcInternalBufSize(Sess, VPU_BUF_BIN);
    st = VpuDmaAlloc(Ctx, sz, 0u, FALSE, &Sess->BinBuf);
    if (!NT_SUCCESS(st)) return st;
    HfiQueueInternalBuf(Ctx, Sess, HFI_BUFFER_BIN, HFI_PORT_BITSTREAM, 0u, &Sess->BinBuf, FALSE);

    sz = VpuCalcInternalBufSize(Sess, VPU_BUF_COMV);
    st = VpuDmaAlloc(Ctx, sz, 0u, FALSE, &Sess->ComvBuf);
    if (!NT_SUCCESS(st)) return st;
    HfiQueueInternalBuf(Ctx, Sess, HFI_BUFFER_COMV, HFI_PORT_BITSTREAM, 0u, &Sess->ComvBuf, FALSE);

    sz = VpuCalcInternalBufSize(Sess, VPU_BUF_NON_COMV);
    st = VpuDmaAlloc(Ctx, sz, 0u, FALSE, &Sess->NonComvBuf);
    if (!NT_SUCCESS(st)) return st;
    HfiQueueInternalBuf(Ctx, Sess, HFI_BUFFER_NON_COMV, HFI_PORT_BITSTREAM, 0u, &Sess->NonComvBuf, FALSE);

    sz = VpuCalcInternalBufSize(Sess, VPU_BUF_LINE);
    st = VpuDmaAlloc(Ctx, sz, 0u, FALSE, &Sess->LineBuf);
    if (!NT_SUCCESS(st)) return st;
    HfiQueueInternalBuf(Ctx, Sess, HFI_BUFFER_LINE, HFI_PORT_BITSTREAM, 0u, &Sess->LineBuf, FALSE);

    sz = VpuCalcInternalBufSize(Sess, VPU_BUF_SCRATCH_2);
    st = VpuDmaAlloc(Ctx, sz, 0u, FALSE, &Sess->Scratch2Buf);
    if (!NT_SUCCESS(st)) return st;
    HfiQueueInternalBuf(Ctx, Sess, HFI_BUFFER_DPB, HFI_PORT_BITSTREAM, 0u, &Sess->Scratch2Buf, FALSE);

    /* Allocate input NV12 & output bitstream pools */
    Sess->InBufSize  = VpuCalcYuvSizeNv12(w, h);
    Sess->InCount    = 4u;
    for (ULONG i = 0; i < Sess->InCount; i++) {
        st = VpuDmaAlloc(Ctx, Sess->InBufSize, 0u, FALSE, &Sess->InSlots[i].Dma);
        if (!NT_SUCCESS(st)) return st;
        Sess->InSlots[i].Index = i;
    }

    Sess->OutBufSize = VpuCalcBitstreamSize(TRUE, Sess->Codec, w, h, Sess->RcMode);
    Sess->OutCount   = 8u;
    for (ULONG i = 0; i < Sess->OutCount; i++) {
        st = VpuDmaAlloc(Ctx, Sess->OutBufSize, 0u, FALSE, &Sess->OutSlots[i].Dma);
        if (!NT_SUCCESS(st)) return st;
        Sess->OutSlots[i].Index = i;
    }

    st = HfiSendCmdAndWaitLocked(Ctx, Sess, Sess->SessionId, HFI_CMD_START,
                                 HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                                 HFI_PAYLOAD_NONE, HFI_PORT_BITSTREAM, NULL, 0u, 1000u, "ENC_START_BS");
    if (!NT_SUCCESS(st)) return st;
    Sess->OutputStarted = TRUE;

    /* Pre-queue all output bitstream buffers after START(BITSTREAM) succeeds */
    for (ULONG i = 0; i < Sess->OutCount; i++) {
        HfiQueueIoSlot(Ctx, Sess, &Sess->OutSlots[i], FALSE);
    }

    return STATUS_SUCCESS;
}

NTSTATUS VpuHfiOpenSession(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner,
                           const VPU_OPEN_SESSION_REQ *Req, VPU_OPEN_SESSION_RSP *Rsp) {
    if (!Req || !Rsp) return STATUS_INVALID_PARAMETER;

    /* Validate codec & direction */
    BOOLEAN isEnc = (Req->IsEncode != 0u);
    ULONG codec = Req->Codec;
    if (isEnc) {
        if (codec == VPU_CODEC_DECODE_H264) codec = VPU_CODEC_ENCODE_H264;
        if (codec == VPU_CODEC_DECODE_HEVC) codec = VPU_CODEC_ENCODE_HEVC;
        if (codec != VPU_CODEC_ENCODE_H264 && codec != VPU_CODEC_ENCODE_HEVC) {
            return STATUS_NOT_SUPPORTED;
        }
        if (Req->Width < 96u || Req->Height < 96u || Req->Width > 8192u || Req->Height > 4352u) {
            return STATUS_INVALID_PARAMETER;
        }
    } else {
        if (codec != VPU_CODEC_DECODE_H264 && codec != VPU_CODEC_DECODE_HEVC &&
            codec != VPU_CODEC_DECODE_VP9  && codec != VPU_CODEC_DECODE_AV1) {
            return STATUS_NOT_SUPPORTED;
        }
    }

    /* Hold LifecycleLock across Booted check (auto-rebooting cleanly if powered off for
     * Modern Standby) AND ActiveSessions++ so VpuHfiIdlePowerOff can NEVER race OpenSession! */
    KeWaitForSingleObject(&Ctx->LifecycleLock, Executive, KernelMode, FALSE, NULL);
    if (InterlockedCompareExchange(&Ctx->SystemShuttingDown, 0, 0) != 0) {
        KeReleaseMutex(&Ctx->LifecycleLock, FALSE);
        return STATUS_SHUTDOWN_IN_PROGRESS;
    }
    if (!Ctx->Booted) {
        if (Ctx->StandbyPoweredOff) {
            VpuLogf("PWR: Auto-rebooting Iris VPU30 on OpenSession after Modern Standby wake...");
            VpuLogFlush();
            NTSTATUS bootSt = VpuHfiBootLocked(Ctx,
                                               Ctx->LastFwPath[0] ? Ctx->LastFwPath : NULL,
                                               Ctx->LastTargetMhz ? Ctx->LastTargetMhz : 720u,
                                               FALSE);
            if (!NT_SUCCESS(bootSt)) {
                KeReleaseMutex(&Ctx->LifecycleLock, FALSE);
                return bootSt;
            }
        } else {
            KeReleaseMutex(&Ctx->LifecycleLock, FALSE);
            return STATUS_DEVICE_NOT_READY;
        }
    }

    KeWaitForSingleObject(&Ctx->CoreLock, Executive, KernelMode, FALSE, NULL);

    VPU_SESSION *Sess = NULL;
    for (ULONG i = 0; i < VPU_MAX_SESSIONS; i++) {
        if (!Ctx->Sessions[i].InUse) {
            Sess = &Ctx->Sessions[i];
            break;
        }
    }
    if (!Sess) {
        KeReleaseMutex(&Ctx->CoreLock, FALSE);
        KeReleaseMutex(&Ctx->LifecycleLock, FALSE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(Sess, sizeof(*Sess));
    KeInitializeMutex(&Sess->Lock, 0);
    KeInitializeEvent(&Sess->InFreeEvent, SynchronizationEvent, TRUE);
    KeInitializeEvent(&Sess->OutReadyEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Sess->CmdDoneEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Sess->DrcEvent, NotificationEvent, FALSE);

    Sess->InUse         = TRUE;
    Sess->SessionId     = ++Ctx->NextSessionId;
    if (Sess->SessionId == 0u) Sess->SessionId = ++Ctx->NextSessionId;
    Sess->OwnerFile     = Owner;
    Sess->Codec         = codec;
    Sess->IsEncode      = isEnc;
    Sess->Width         = Req->Width ? Req->Width : 320u;
    Sess->Height        = Req->Height ? Req->Height : 240u;
    Sess->Bitrate       = Req->Bitrate;
    Sess->FpsNum        = Req->FpsNum ? Req->FpsNum : 30u;
    Sess->FpsDen        = Req->FpsDen ? Req->FpsDen : 1u;
    Sess->GopLength     = Req->GopLength;
    Sess->RcMode        = Req->RateControlMode;
    Sess->PixelFormat   = Req->PixelFormat ? Req->PixelFormat : VPU_PIXFMT_NV12;
    Sess->Profile       = Req->Profile;
    Sess->Level         = Req->Level;
    Sess->LowLatency    = (Req->LowLatency != 0u);
    Sess->PrependSpsPps = (Req->PrependSpsPps != 0u);
    Sess->QpMin         = Req->QpMin;
    Sess->QpMax         = Req->QpMax;
    Ctx->ActiveSessions++;

    /* Scale PLL0 up for 4K / high-fps workloads */
    if ((Sess->Width * Sess->Height) >= (3840u * 2160u)) {
        VpuHwSetPll0Rate(Ctx, 1332u);
    } else if ((Sess->Width * Sess->Height) >= (1920u * 1080u) && Ctx->Pll0RateMhz < 1014u) {
        VpuHwSetPll0Rate(Ctx, 1014u);
    }

    KeReleaseMutex(&Ctx->CoreLock, FALSE);
    KeReleaseMutex(&Ctx->LifecycleLock, FALSE);

    /* Reset per-session RX diagnostic budget so first 60 MSGQ packets are captured cleanly */
    InterlockedExchange(&Ctx->DiagMsgLogCount, 0);

    KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);

    /* HFI_CMD_OPEN (session_id in header=0, session_id in payload!) -> wait for ACK + HFI_PROP_CODEC */
    InterlockedExchange(&Ctx->PendingOpenSessionId, (LONG)Sess->SessionId);
    NTSTATUS st = HfiSendCmdAndWaitLocked(Ctx, Sess, 0u, HFI_CMD_OPEN,
                                          HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                                          HFI_PAYLOAD_U32, HFI_PORT_NONE,
                                          &Sess->SessionId, sizeof(ULONG), 1000u, "CMD_OPEN");
    InterlockedExchange(&Ctx->PendingOpenSessionId, 0);
    if (NT_SUCCESS(st)) {
        st = HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_CODEC,
                              HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM, HFI_PORT_NONE, &Sess->Codec, sizeof(ULONG));
    }
    if (NT_SUCCESS(st)) {
        st = isEnc ? SetupEncodeSession(Ctx, Sess) : SetupDecodeSession(Ctx, Sess);
    }

    if (!NT_SUCCESS(st)) {
        ULONG failedSid = Sess->SessionId;
        ULONG failedCodec = Sess->Codec;
        KeReleaseMutex(&Sess->Lock, FALSE);
        VpuLogf("HFI: OpenSession id=%u codec=%u enc=%u FAILED st=0x%08x",
                failedSid, failedCodec, (ULONG)isEnc, (ULONG)st);
        VpuLogFlush();
        VpuHfiCloseSession(Ctx, failedSid, Owner);
        return st;
    }

    RtlZeroMemory(Rsp, sizeof(*Rsp));
    Rsp->SessionId         = Sess->SessionId;
    Rsp->AlignedWidth      = Sess->AlignedWidth;
    Rsp->AlignedHeight     = Sess->AlignedHeight;
    Rsp->StrideY           = Sess->StrideY;
    Rsp->ScanlinesY        = Sess->ScanlinesY;
    Rsp->StrideUV          = Sess->StrideUV;
    Rsp->ScanlinesUV       = Sess->ScanlinesUV;
    Rsp->MinInputBufSize   = Sess->InBufSize;
    Rsp->MinOutputBufSize  = Sess->OutBufSize;
    Rsp->MinInputBufCount  = Sess->InCount;
    Rsp->MinOutputBufCount = Sess->OutCount ? Sess->OutCount : 6u;

    VpuLogf("HFI: OpenSession id=%u codec=%u enc=%u %ux%u (aligned %ux%u inSz=%u outSz=%u)",
            Sess->SessionId, Sess->Codec, (ULONG)isEnc, Sess->Width, Sess->Height,
            Sess->AlignedWidth, Sess->AlignedHeight, Sess->InBufSize, Sess->OutBufSize);
    VpuLogFlush();

    KeReleaseMutex(&Sess->Lock, FALSE);
    return STATUS_SUCCESS;
}

/* ---------------- Close Session & File Cleanup ---------------- */
NTSTATUS VpuHfiCloseSession(VPU_CONTEXT *Ctx, ULONG SessionId, PFILE_OBJECT Owner) {
    VPU_SESSION *Sess = FindSessionById(Ctx, SessionId);
    if (!Sess) return STATUS_NOT_FOUND;

    KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
    if (!Sess->InUse || (Owner && Sess->OwnerFile != Owner)) {
        KeReleaseMutex(&Sess->Lock, FALSE);
        return STATUS_ACCESS_DENIED;
    }

    /* Stop ports & close HFI session cleanly */
    if (Ctx->Booted && Ctx->FwRunning) {
        LARGE_INTEGER to;
        to.QuadPart = -10000LL * 500LL; /* 500 ms */

        if (Sess->InputStarted) {
            ULONG inPort = Sess->IsEncode ? HFI_PORT_RAW : HFI_PORT_BITSTREAM;
            KeClearEvent(&Sess->CmdDoneEvent);
            HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_STOP,
                             HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_NON_DISCARDABLE,
                             HFI_PAYLOAD_NONE, inPort, NULL, 0u);
            KeReleaseMutex(&Sess->Lock, FALSE);
            KeWaitForSingleObject(&Sess->CmdDoneEvent, Executive, KernelMode, FALSE, &to);
            KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
        }
        if (Sess->OutputStarted) {
            ULONG outPort = Sess->IsEncode ? HFI_PORT_BITSTREAM : HFI_PORT_RAW;
            KeClearEvent(&Sess->CmdDoneEvent);
            HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_STOP,
                             HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_NON_DISCARDABLE,
                             HFI_PAYLOAD_NONE, outPort, NULL, 0u);
            KeReleaseMutex(&Sess->Lock, FALSE);
            KeWaitForSingleObject(&Sess->CmdDoneEvent, Executive, KernelMode, FALSE, &to);
            KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
        }

        KeClearEvent(&Sess->CmdDoneEvent);
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_CLOSE,
                         HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_NON_DISCARDABLE,
                         HFI_PAYLOAD_NONE, HFI_PORT_NONE, NULL, 0u);
        KeReleaseMutex(&Sess->Lock, FALSE);
        KeWaitForSingleObject(&Sess->CmdDoneEvent, Executive, KernelMode, FALSE, &to);
        KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
    }

    /* Free all session DMA buffers */
    for (ULONG i = 0; i < Sess->InCount; i++) {
        VpuDmaFree(Ctx, &Sess->InSlots[i].Dma);
    }
    FreeSessionOutputAndDpb(Ctx, Sess);
    VpuDmaFree(Ctx, &Sess->PersistBuf);
    VpuDmaFree(Ctx, &Sess->ArpBuf);
    VpuDmaFree(Ctx, &Sess->BinBuf);
    VpuDmaFree(Ctx, &Sess->ComvBuf);
    VpuDmaFree(Ctx, &Sess->NonComvBuf);
    VpuDmaFree(Ctx, &Sess->LineBuf);
    VpuDmaFree(Ctx, &Sess->PartialBuf);
    VpuDmaFree(Ctx, &Sess->VpssBuf);
    VpuDmaFree(Ctx, &Sess->Scratch2Buf);
    for (ULONG i = 0; i < Sess->RetiredCount; i++) {
        VpuDmaFree(Ctx, &Sess->RetiredBufs[i]);
    }
    Sess->RetiredCount = 0;

    ULONG closedId = Sess->SessionId;
    Sess->InUse = FALSE;
    Sess->SessionId = 0;
    Sess->OwnerFile = NULL;
    KeReleaseMutex(&Sess->Lock, FALSE);

    KeWaitForSingleObject(&Ctx->CoreLock, Executive, KernelMode, FALSE, NULL);
    if (Ctx->ActiveSessions > 0) Ctx->ActiveSessions--;
    ULONG remActive = Ctx->ActiveSessions;
    KeReleaseMutex(&Ctx->CoreLock, FALSE);

    VpuLogf("HFI: CloseSession id=%u complete (active=%u)", closedId, remActive);
    VpuLogFlush();

    /* If display is already OFF (Modern Standby entered while a session was still open),
     * schedule idle VPU power-off as soon as the last session closes. */
    if (remActive == 0u && InterlockedCompareExchange(&Ctx->DisplayState, 0, 0) == 0) {
        VpuScheduleStandbyPowerOff(Ctx);
    }
    return STATUS_SUCCESS;
}

VOID VpuHfiCloseSessionsForFile(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner) {
    if (!Owner) return;
    for (ULONG i = 0; i < VPU_MAX_SESSIONS; i++) {
        if (Ctx->Sessions[i].InUse && Ctx->Sessions[i].OwnerFile == Owner) {
            VpuHfiCloseSession(Ctx, Ctx->Sessions[i].SessionId, Owner);
        }
    }
}

/* ---------------- Data Path: QUEUE_INPUT ---------------- */
static VOID CopyNv12ToAligned(PUCHAR Dst, ULONG DstStride, ULONG DstScanlines,
                              const UCHAR *Src, ULONG SrcLen,
                              ULONG Width, ULONG Height, ULONG SrcStride, ULONG SrcScanlines) {
    if (SrcStride == 0) SrcStride = Width;
    if (SrcScanlines == 0) SrcScanlines = Height;

    if (SrcStride == DstStride && SrcScanlines == DstScanlines) {
        ULONG copyBytes = VPU_MIN(SrcLen, DstStride * (DstScanlines + DstScanlines / 2u));
        RtlCopyMemory(Dst, Src, copyBytes);
        return;
    }

    /* Copy Y plane line-by-line */
    ULONG yRows = VPU_MIN(Height, DstScanlines);
    for (ULONG y = 0; y < yRows; y++) {
        ULONG sOff = y * SrcStride;
        if (sOff + Width > SrcLen) break;
        RtlCopyMemory(Dst + y * DstStride, Src + sOff, Width);
    }

    /* Copy interleaved UV plane line-by-line */
    ULONG srcUvBase = SrcStride * SrcScanlines;
    PUCHAR dstUvBase = Dst + DstStride * DstScanlines;
    ULONG uvRows = VPU_MIN((Height + 1u) >> 1, DstScanlines / 2u);
    for (ULONG y = 0; y < uvRows; y++) {
        ULONG sOff = srcUvBase + y * SrcStride;
        if (sOff + Width > SrcLen) break;
        RtlCopyMemory(dstUvBase + y * DstStride, Src + sOff, Width);
    }
}

NTSTATUS VpuHfiQueueInput(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner,
                          const VPU_QUEUE_INPUT_REQ *Req, const UCHAR *Data, ULONG MaxDataLen) {
    VPU_SESSION *Sess = FindSessionById(Ctx, Req->SessionId);
    if (!Sess) return STATUS_NOT_FOUND;

    ULONG timeoutMs = Req->TimeoutMs ? Req->TimeoutMs : 5000u;
    ULONGLONG deadlineUs = VpuNowUs() + (ULONGLONG)timeoutMs * 1000ULL;

    for (;;) {
        KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
        if (!Sess->InUse || Sess->OwnerFile != Owner) {
            KeReleaseMutex(&Sess->Lock, FALSE);
            return STATUS_ACCESS_DENIED;
        }
        if (Sess->ErrorState) {
            KeReleaseMutex(&Sess->Lock, FALSE);
            return STATUS_DEVICE_DATA_ERROR;
        }

        /* Handle EOS-only queue (0 data bytes + EOS flag -> trigger drain) */
        if (Req->DataSize == 0u && (Req->Flags & VPU_BUF_FLAG_EOS)) {
            KeReleaseMutex(&Sess->Lock, FALSE);
            return VpuHfiDrainSession(Ctx, Owner, Req->SessionId, timeoutMs);
        }

        if (Req->DataSize > MaxDataLen) {
            KeReleaseMutex(&Sess->Lock, FALSE);
            return STATUS_INVALID_PARAMETER;
        }

        /* Find a free input DMA slot */
        VPU_IO_SLOT *freeSlot = NULL;
        for (ULONG i = 0; i < Sess->InCount; i++) {
            if (!Sess->InSlots[i].InFirmware) {
                freeSlot = &Sess->InSlots[i];
                break;
            }
        }

        if (freeSlot) {
            if (Sess->IsEncode) {
                CopyNv12ToAligned((PUCHAR)freeSlot->Dma.CpuVa, Sess->StrideY, Sess->ScanlinesY,
                                  Data, Req->DataSize, Sess->Width, Sess->Height,
                                  Req->InputStrideY, Req->InputScanlinesY);
                freeSlot->DataSize   = Sess->InBufSize;
                freeSlot->DataOffset = 0u;
            } else {
                if (Req->DataSize > freeSlot->Dma.Size) {
                    KeReleaseMutex(&Sess->Lock, FALSE);
                    return STATUS_BUFFER_OVERFLOW;
                }
                RtlCopyMemory(freeSlot->Dma.CpuVa, Data, Req->DataSize);
                freeSlot->DataSize   = Req->DataSize;
                freeSlot->DataOffset = 0u;
            }
            freeSlot->TimestampNs = Req->TimestampNs;
            freeSlot->Flags       = Req->Flags;

            NTSTATUS st = HfiQueueIoSlot(Ctx, Sess, freeSlot, TRUE);
            if (NT_SUCCESS(st)) {
                Sess->InputFramesQueued++;
            }
            BOOLEAN triggerEos = (NT_SUCCESS(st) && (Req->Flags & VPU_BUF_FLAG_EOS));
            KeReleaseMutex(&Sess->Lock, FALSE);
            if (triggerEos) {
                VpuHfiDrainSession(Ctx, Owner, Req->SessionId, timeoutMs);
            }
            return st;
        }

        KeClearEvent(&Sess->InFreeEvent);
        KeReleaseMutex(&Sess->Lock, FALSE);

        ULONGLONG now = VpuNowUs();
        if (now >= deadlineUs) {
            VpuLogf("HFI: QueueInput TIMEOUT sid=%u (%ums) cmdQ(r=%u w=%u) msgQ(r=%u w=%u) sfr='%s'",
                    Req->SessionId, timeoutMs,
                    Ctx->CmdQ.QHdr ? Ctx->CmdQ.QHdr->ReadIdx : 0u,
                    Ctx->CmdQ.QHdr ? Ctx->CmdQ.QHdr->WriteIdx : 0u,
                    Ctx->MsgQ.QHdr ? Ctx->MsgQ.QHdr->ReadIdx : 0u,
                    Ctx->MsgQ.QHdr ? Ctx->MsgQ.QHdr->WriteIdx : 0u,
                    (Ctx->SfrVa && Ctx->SfrVa[4]) ? (const char *)(Ctx->SfrVa + 4) : "");
            VpuHwDumpDiag(Ctx, "QUEUE_IN_TO");
            VpuLogFlush();
            return STATUS_IO_TIMEOUT; /* NT error -> DeviceIoControl returns FALSE (ERROR_SEM_TIMEOUT) */
        }
        LARGE_INTEGER rem;
        rem.QuadPart = -10LL * (LONGLONG)(deadlineUs - now);
        KeWaitForSingleObject(&Sess->InFreeEvent, Executive, KernelMode, FALSE, &rem);
    }
}

/* ---------------- Data Path: DEQUEUE_OUTPUT ---------------- */
NTSTATUS VpuHfiDequeueOutput(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner,
                             const VPU_DEQUEUE_OUTPUT_REQ *Req,
                             PUCHAR OutBuf, ULONG OutBufLen, PULONG OutWritten) {
    if (!OutBuf || OutBufLen < sizeof(VPU_FRAME_META)) return STATUS_BUFFER_TOO_SMALL;
    VPU_SESSION *Sess = FindSessionById(Ctx, Req->SessionId);
    if (!Sess) return STATUS_NOT_FOUND;

    ULONGLONG deadlineUs = VpuNowUs() + (ULONGLONG)Req->TimeoutMs * 1000ULL;

    for (;;) {
        KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
        if (!Sess->InUse || Sess->OwnerFile != Owner) {
            KeReleaseMutex(&Sess->Lock, FALSE);
            return STATUS_ACCESS_DENIED;
        }

        /* Handle mid-stream DRC if an already-started decoder saw a resolution change */
        if (Sess->IpscPending && Sess->OutputStarted && !Sess->IsEncode) {
            LARGE_INTEGER to;
            to.QuadPart = -10000LL * 500LL;
            KeClearEvent(&Sess->CmdDoneEvent);
            HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_STOP,
                             HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                             HFI_PAYLOAD_NONE, HFI_PORT_RAW, NULL, 0u);
            KeReleaseMutex(&Sess->Lock, FALSE);
            KeWaitForSingleObject(&Sess->CmdDoneEvent, Executive, KernelMode, FALSE, &to);
            KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
            if (Sess->InUse) {
                Sess->OutputStarted = FALSE;
                StartDecoderOutputPortLocked(Ctx, Sess);
            }
        }

        /* Pick the oldest Ready output slot (lowest OrderSeq) */
        VPU_IO_SLOT *readySlot = NULL;
        for (ULONG i = 0; i < Sess->OutCount; i++) {
            if (Sess->OutSlots[i].Ready) {
                if (!readySlot || Sess->OutSlots[i].OrderSeq < readySlot->OrderSeq) {
                    readySlot = &Sess->OutSlots[i];
                }
            }
        }

        if (readySlot) {
            ULONG payloadLen = readySlot->DataSize;
            ULONG availLen   = OutBufLen - sizeof(VPU_FRAME_META);
            if (payloadLen > availLen) {
                /* Report required size in meta header & return BUFFER_OVERFLOW without consuming frame */
                VPU_FRAME_META *m = (VPU_FRAME_META *)OutBuf;
                RtlZeroMemory(m, sizeof(*m));
                m->SessionId   = Sess->SessionId;
                m->Width       = Sess->Width;
                m->Height      = Sess->Height;
                m->StrideY     = Sess->StrideY;
                m->ScanlinesY  = Sess->ScanlinesY;
                m->StrideUV    = Sess->StrideUV;
                m->ScanlinesUV = Sess->ScanlinesUV;
                m->PixelFormat = Sess->PixelFormat;
                m->DataSize    = payloadLen;
                m->Flags       = readySlot->Flags;
                *OutWritten    = sizeof(VPU_FRAME_META);
                KeReleaseMutex(&Sess->Lock, FALSE);
                return STATUS_BUFFER_OVERFLOW;
            }

            VPU_FRAME_META *m = (VPU_FRAME_META *)OutBuf;
            RtlZeroMemory(m, sizeof(*m));
            m->SessionId   = Sess->SessionId;
            m->Width       = Sess->Width;
            m->Height      = Sess->Height;
            m->StrideY     = Sess->StrideY;
            m->ScanlinesY  = Sess->ScanlinesY;
            m->StrideUV    = Sess->StrideUV;
            m->ScanlinesUV = Sess->ScanlinesUV;
            m->PixelFormat = Sess->PixelFormat;
            m->DataSize    = payloadLen;
            m->Flags       = readySlot->Flags;
            if (Sess->FmtChanged) {
                m->Flags |= VPU_BUF_FLAG_FMT_CHANGED;
                Sess->FmtChanged = FALSE;
            }
            m->PictureType = readySlot->PictureType;
            m->TimestampNs = readySlot->TimestampNs;
            m->CropLeft    = Sess->CropLeft;
            m->CropTop     = Sess->CropTop;
            m->CropWidth   = Sess->CropWidth ? Sess->CropWidth : (USHORT)Sess->Width;
            m->CropHeight  = Sess->CropHeight ? Sess->CropHeight : (USHORT)Sess->Height;

            if (payloadLen > 0) {
                __dsb(_ARM64_BARRIER_SY);
                RtlCopyMemory(OutBuf + sizeof(VPU_FRAME_META),
                              (PUCHAR)readySlot->Dma.CpuVa + readySlot->DataOffset,
                              payloadLen);
            }
            *OutWritten = sizeof(VPU_FRAME_META) + payloadLen;

            readySlot->Ready = FALSE;
            InterlockedExchange(&Sess->DeqTimeoutCount, 0);
            /* Recycle output buffer back to firmware during normal streaming.
             * Once DRAIN is pending, only recycle if FW holds fewer buffers than remaining
             * frames + 1 (for HFI_BUF_FW_FLAG_LAST), or 0 buffers — preventing BOTH buffer
             * starvation on bursts (>OutCount frames) AND HFI_ERROR_INVALID_STATE (0x04000004)
             * from queuing extra buffers after FW enters OUTPUT_PAUSE at DRAIN_LAST! */
            if (Sess->OutputStarted && !Sess->ErrorState && !Sess->DrainDone && !Sess->OutputPaused) {
                if (!Sess->DrainPending) {
                    HfiQueueIoSlot(Ctx, Sess, readySlot, FALSE);
                } else {
                    ULONG inFwOut = 0u;
                    for (ULONG i = 0; i < Sess->OutCount; i++) {
                        if (Sess->OutSlots[i].InFirmware) inFwOut++;
                    }
                    ULONG rem = (Sess->InputFramesQueued > Sess->OutputFramesReceived)
                              ? (Sess->InputFramesQueued - Sess->OutputFramesReceived) : 0u;
                    ULONG needOut = rem + 1u;
                    if (inFwOut == 0u || inFwOut < needOut) {
                        HfiQueueIoSlot(Ctx, Sess, readySlot, FALSE);
                    }
                }
            }
            KeReleaseMutex(&Sess->Lock, FALSE);
            return STATUS_SUCCESS;
        }

        if (Sess->DrainDone) {
            InterlockedExchange(&Sess->DeqTimeoutCount, 0);
            VPU_FRAME_META *m = (VPU_FRAME_META *)OutBuf;
            RtlZeroMemory(m, sizeof(*m));
            m->SessionId   = Sess->SessionId;
            m->Width       = Sess->Width;
            m->Height      = Sess->Height;
            m->StrideY     = Sess->StrideY;
            m->ScanlinesY  = Sess->ScanlinesY;
            m->StrideUV    = Sess->StrideUV;
            m->ScanlinesUV = Sess->ScanlinesUV;
            m->PixelFormat = Sess->PixelFormat;
            m->Flags       = VPU_BUF_FLAG_EOS;
            *OutWritten    = sizeof(VPU_FRAME_META);
            KeReleaseMutex(&Sess->Lock, FALSE);
            return STATUS_SUCCESS;
        }

        if (Sess->ErrorState) {
            KeReleaseMutex(&Sess->Lock, FALSE);
            return STATUS_DEVICE_DATA_ERROR;
        }

        if (Req->TimeoutMs == 0u) {
            KeReleaseMutex(&Sess->Lock, FALSE);
            return STATUS_NO_MORE_ENTRIES;
        }

        KeClearEvent(&Sess->OutReadyEvent);
        KeReleaseMutex(&Sess->Lock, FALSE);

        ULONGLONG now = VpuNowUs();
        if (now >= deadlineUs) {
            /* Suppress noisy 50 ms MFT poll timeout spam so 64 KB log ring isn't overwritten;
             * only log short-poll timeouts every 40th consecutive miss (~2 s if genuinely stuck). */
            ULONG toCnt = (ULONG)InterlockedIncrement(&Sess->DeqTimeoutCount);
            if (Req->TimeoutMs > 100u || (toCnt % 40u) == 0u) {
                VpuLogf("HFI: DequeueOutput TIMEOUT sid=%u (%ums, n=%u) cmdQ(r=%u w=%u) msgQ(r=%u w=%u) enc=%u outStart=%u in/out=%u/%u drain=%u/%u err=%u sfr='%s'",
                        Req->SessionId, Req->TimeoutMs, toCnt,
                        Ctx->CmdQ.QHdr ? Ctx->CmdQ.QHdr->ReadIdx : 0u,
                        Ctx->CmdQ.QHdr ? Ctx->CmdQ.QHdr->WriteIdx : 0u,
                        Ctx->MsgQ.QHdr ? Ctx->MsgQ.QHdr->ReadIdx : 0u,
                        Ctx->MsgQ.QHdr ? Ctx->MsgQ.QHdr->WriteIdx : 0u,
                        (ULONG)Sess->IsEncode, (ULONG)Sess->OutputStarted,
                        Sess->InputFramesQueued, Sess->OutputFramesReceived,
                        (ULONG)Sess->DrainPending, (ULONG)Sess->DrainDone, (ULONG)Sess->ErrorState,
                        (Ctx->SfrVa && Ctx->SfrVa[4]) ? (const char *)(Ctx->SfrVa + 4) : "");
                VpuHwDumpDiag(Ctx, "DEQ_OUT_TO");
                VpuLogFlush();
            }
            return STATUS_IO_TIMEOUT; /* NT error -> DeviceIoControl returns FALSE (ERROR_SEM_TIMEOUT) */
        }
        LARGE_INTEGER rem;
        rem.QuadPart = -10LL * (LONGLONG)(deadlineUs - now);
        KeWaitForSingleObject(&Sess->OutReadyEvent, Executive, KernelMode, FALSE, &rem);
    }
}

/* ---------------- Drain, Flush, and Dynamic SetParam ---------------- */
NTSTATUS VpuHfiDrainSession(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner, ULONG SessionId, ULONG TimeoutMs) {
    UNREFERENCED_PARAMETER(TimeoutMs);
    VPU_SESSION *Sess = FindSessionById(Ctx, SessionId);
    if (!Sess) return STATUS_NOT_FOUND;

    KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
    if (!Sess->InUse || Sess->OwnerFile != Owner) {
        KeReleaseMutex(&Sess->Lock, FALSE);
        return STATUS_ACCESS_DENIED;
    }

    if (Sess->DrainPending || Sess->DrainDone) {
        KeReleaseMutex(&Sess->Lock, FALSE);
        return STATUS_SUCCESS;
    }

    /* Empty-stream drain: nothing was ever queued to firmware, so complete EOS immediately
     * instead of sending HFI_CMD_DRAIN to an unstarted output port. */
    if (Sess->InputFramesQueued == 0u) {
        VpuLogf("HFI: DrainSession id=%u empty stream -> immediate EOS", Sess->SessionId);
        Sess->DrainDone    = TRUE;
        Sess->DrainPending = FALSE;
        KeSetEvent(&Sess->OutReadyEvent, IO_NO_INCREMENT, FALSE);
        KeReleaseMutex(&Sess->Lock, FALSE);
        return STATUS_SUCCESS;
    }

    /* CRITICAL (Decoder FIRST_IPSC + DRAIN race):
     * On short streams (e.g. 15 tiny 640x360 HEVC AUs queued in <1 ms), callers can call
     * IOCTL_VPU_DRAIN before firmware finishes FIRST_IPSC (HFI_CMD_SETTINGS_CHANGE ->
     * StartDecoderOutputPortLocked). Sending HFI_CMD_DRAIN while HFI_PORT_RAW is not yet
     * started causes VPU30 FW to park drain indefinitely! Wait up to 1500 ms on DrcEvent
     * for FIRST_IPSC to start HFI_PORT_RAW and pre-queue DPB + output buffers first. */
    if (!Sess->IsEncode && !Sess->OutputStarted && Sess->InputFramesQueued > 0u && !Sess->ErrorState) {
        VpuLogf("HFI: DrainSession id=%u waiting for FIRST_IPSC (inQueued=%u)...",
                Sess->SessionId, Sess->InputFramesQueued);
        VpuLogFlush();
        KeReleaseMutex(&Sess->Lock, FALSE);
        LARGE_INTEGER drcTo;
        drcTo.QuadPart = -10000LL * 1500LL; /* 1500 ms */
        KeWaitForSingleObject(&Sess->DrcEvent, Executive, KernelMode, FALSE, &drcTo);
        KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
        if (!Sess->InUse || Sess->OwnerFile != Owner) {
            KeReleaseMutex(&Sess->Lock, FALSE);
            return STATUS_CANCELLED;
        }
        VpuLogf("HFI: DrainSession id=%u FIRST_IPSC wait done (outputStarted=%u err=%u)",
                Sess->SessionId, (ULONG)Sess->OutputStarted, (ULONG)Sess->ErrorState);
        if (Sess->DrainPending || Sess->DrainDone) {
            KeReleaseMutex(&Sess->Lock, FALSE);
            return STATUS_SUCCESS;
        }
    }

    /* Queue any idle output slots BEFORE HFI_CMD_DRAIN so FW has full output headroom during drain */
    ULONG inFwOut = 0u;
    if (Sess->OutputStarted && !Sess->ErrorState && !Sess->OutputPaused) {
        for (ULONG i = 0; i < Sess->OutCount; i++) {
            if (!Sess->OutSlots[i].InFirmware && !Sess->OutSlots[i].Ready) {
                HfiQueueIoSlot(Ctx, Sess, &Sess->OutSlots[i], FALSE);
            }
            if (Sess->OutSlots[i].InFirmware) inFwOut++;
        }
    }

    ULONG inPort = Sess->IsEncode ? HFI_PORT_RAW : HFI_PORT_BITSTREAM;
    Sess->DrainPending = TRUE;
    Sess->DrainDone    = FALSE;
    Sess->DrainDiagCount = 0u;
    VpuLogf("HFI: DrainSession id=%u port=%u (outStart=%u inFwOut=%u in/out=%u/%u)",
            Sess->SessionId, inPort, (ULONG)Sess->OutputStarted, inFwOut,
            Sess->InputFramesQueued, Sess->OutputFramesReceived);
    VpuLogFlush();
    NTSTATUS st = HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_DRAIN,
                                   HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_NON_DISCARDABLE,
                                   HFI_PAYLOAD_NONE, inPort, NULL, 0u);
    KeReleaseMutex(&Sess->Lock, FALSE);
    return st;
}

NTSTATUS VpuHfiFlushSession(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner, ULONG SessionId, ULONG TimeoutMs) {
    VPU_SESSION *Sess = FindSessionById(Ctx, SessionId);
    if (!Sess) return STATUS_NOT_FOUND;

    ULONG waitMs = TimeoutMs ? TimeoutMs : 1000u;
    LARGE_INTEGER to;
    to.QuadPart = -10000LL * (LONGLONG)waitMs;

    KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
    if (!Sess->InUse || Sess->OwnerFile != Owner) {
        KeReleaseMutex(&Sess->Lock, FALSE);
        return STATUS_ACCESS_DENIED;
    }

    ULONG inPort  = Sess->IsEncode ? HFI_PORT_RAW : HFI_PORT_BITSTREAM;
    ULONG outPort = Sess->IsEncode ? HFI_PORT_BITSTREAM : HFI_PORT_RAW;

    /* Stop input & output ports to flush all in-flight frames */
    if (Sess->InputStarted) {
        KeClearEvent(&Sess->CmdDoneEvent);
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_STOP,
                         HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_NON_DISCARDABLE,
                         HFI_PAYLOAD_NONE, inPort, NULL, 0u);
        KeReleaseMutex(&Sess->Lock, FALSE);
        KeWaitForSingleObject(&Sess->CmdDoneEvent, Executive, KernelMode, FALSE, &to);
        KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
    }
    if (Sess->OutputStarted) {
        KeClearEvent(&Sess->CmdDoneEvent);
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_STOP,
                         HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_NON_DISCARDABLE,
                         HFI_PAYLOAD_NONE, outPort, NULL, 0u);
        KeReleaseMutex(&Sess->Lock, FALSE);
        KeWaitForSingleObject(&Sess->CmdDoneEvent, Executive, KernelMode, FALSE, &to);
        KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
    }

    if (!Sess->InUse) {
        KeReleaseMutex(&Sess->Lock, FALSE);
        return STATUS_CANCELLED;
    }

    for (ULONG i = 0; i < Sess->InCount; i++) {
        Sess->InSlots[i].InFirmware = FALSE;
        Sess->InSlots[i].Ready      = FALSE;
    }
    for (ULONG i = 0; i < Sess->OutCount; i++) {
        Sess->OutSlots[i].InFirmware = FALSE;
        Sess->OutSlots[i].Ready      = FALSE;
    }

    Sess->DrainPending = FALSE;
    Sess->DrainDone    = FALSE;
    Sess->InputPaused  = FALSE;
    Sess->OutputPaused = FALSE;
    Sess->ErrorState   = FALSE;
    Sess->DrainDiagCount = 0u;
    Sess->InputFramesQueued = 0u;
    Sess->OutputFramesReceived = 0u;
    InterlockedExchange(&Sess->DeqTimeoutCount, 0);

    /* Restart active ports & re-queue output buffers */
    if (Sess->InputStarted) {
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_START,
                         HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                         HFI_PAYLOAD_NONE, inPort, NULL, 0u);
    }
    if (Sess->OutputStarted) {
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_CMD_START,
                         HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                         HFI_PAYLOAD_NONE, outPort, NULL, 0u);
        for (ULONG i = 0; i < Sess->OutCount; i++) {
            HfiQueueIoSlot(Ctx, Sess, &Sess->OutSlots[i], FALSE);
        }
    }

    KeSetEvent(&Sess->InFreeEvent, IO_NO_INCREMENT, FALSE);
    KeReleaseMutex(&Sess->Lock, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS VpuHfiSetParam(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner, const VPU_SET_PARAM_REQ *Req) {
    VPU_SESSION *Sess = FindSessionById(Ctx, Req->SessionId);
    if (!Sess) return STATUS_NOT_FOUND;

    KeWaitForSingleObject(&Sess->Lock, Executive, KernelMode, FALSE, NULL);
    if (!Sess->InUse || Sess->OwnerFile != Owner) {
        KeReleaseMutex(&Sess->Lock, FALSE);
        return STATUS_ACCESS_DENIED;
    }

    NTSTATUS st = STATUS_SUCCESS;
    ULONG val = Req->Value0;
    switch (Req->ParamId) {
    case VPU_PARAM_BITRATE:
        Sess->Bitrate = val;
        st = HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_TOTAL_BITRATE, HFI_HOST_FLAGS_NONE,
                              HFI_PAYLOAD_U32, HFI_PORT_RAW, &val, sizeof(val));
        break;
    case VPU_PARAM_PEAK_BITRATE:
        st = HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_TOTAL_PEAK_BITRATE, HFI_HOST_FLAGS_NONE,
                              HFI_PAYLOAD_U32, HFI_PORT_RAW, &val, sizeof(val));
        break;
    case VPU_PARAM_FORCE_KEYFRAME:
        val = HFI_SYNC_FRAME_WITH_SEQ_HDR;
        st = HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_REQUEST_SYNC_FRAME, HFI_HOST_FLAGS_NONE,
                              HFI_PAYLOAD_U32_ENUM, HFI_PORT_RAW, &val, sizeof(val));
        break;
    case VPU_PARAM_FRAMERATE: {
        ULONG q16 = val << 16;
        Sess->FpsNum = val; Sess->FpsDen = 1u;
        st = HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_FRAME_RATE, HFI_HOST_FLAGS_NONE,
                              HFI_PAYLOAD_Q16, HFI_PORT_BITSTREAM, &q16, sizeof(q16));
        break;
    }
    case VPU_PARAM_GOP_LENGTH:
        Sess->GopLength = val;
        st = HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_MAX_GOP_FRAMES, HFI_HOST_FLAGS_NONE,
                              HFI_PAYLOAD_U32, HFI_PORT_RAW, &val, sizeof(val));
        break;
    case VPU_PARAM_QP_MIN_MAX: {
        ULONG qMin = Req->Value0 & 0xFFu;
        ULONG qMax = Req->Value1 & 0xFFu;
        ULONG pMin = qMin | (qMin << 8) | (qMin << 16) | (0x7u << 24);
        ULONG pMax = qMax | (qMax << 8) | (qMax << 16) | (0x7u << 24);
        HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_MIN_QP_PACKED, HFI_HOST_FLAGS_NONE,
                         HFI_PAYLOAD_32_PACKED, HFI_PORT_BITSTREAM, &pMin, sizeof(pMin));
        st = HfiSendSinglePkt(Ctx, Sess->SessionId, HFI_PROP_MAX_QP_PACKED, HFI_HOST_FLAGS_NONE,
                              HFI_PAYLOAD_32_PACKED, HFI_PORT_BITSTREAM, &pMax, sizeof(pMax));
        break;
    }
    default:
        st = STATUS_INVALID_PARAMETER;
        break;
    }

    KeReleaseMutex(&Sess->Lock, FALSE);
    return st;
}
