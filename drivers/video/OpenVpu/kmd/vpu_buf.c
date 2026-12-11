/* SPDX-License-Identifier: MIT
 * OpenVpu.sys — DMA Buffer Allocator & SM8550 Iris VPU30 Buffer Size Formulas
 * Ported directly from upstream Linux drivers/media/platform/qcom/iris/iris_vpu_buffer.c & iris_buffer.c
 */
#include "open_vpu.h"

/* ---------------- DMA Allocator (Contiguous or Scatter-Gather MDL -> SMMU IOVA) ---------------- */
NTSTATUS VpuDmaAlloc(VPU_CONTEXT *Ctx, ULONG Size, ULONG FixedIova, BOOLEAN Contiguous, VPU_DMA_BUF *OutBuf) {
    if (!Ctx || !OutBuf || Size == 0) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(OutBuf, sizeof(*OutBuf));

    ULONG alignedSize = VPU_ALIGN(Size, PAGE_SIZE);
    ULONG pageCount = alignedSize / PAGE_SIZE;
    if (pageCount == 0 || pageCount > (128u * 1024u / 4u)) { /* 128 MiB sanity cap */
        return STATUS_INVALID_PARAMETER;
    }

    ULONG iova = FixedIova ? FixedIova : VpuSmmuAllocIova(&Ctx->Smmu, alignedSize);
    if (iova == 0) {
        VpuLogf("DMA: IOVA alloc failed for %u bytes", alignedSize);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ULONGLONG *physPages = (ULONGLONG *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                        (SIZE_T)pageCount * sizeof(ULONGLONG),
                                                        VPU_POOL_TAG);
    if (!physPages) {
        if (!FixedIova) VpuSmmuFreeIova(&Ctx->Smmu, iova);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PHYSICAL_ADDRESS lo = {0}, hi, skip = {0};
    hi.QuadPart = 0xFFFFFFFFFFFFLL; /* 48-bit host PA; SMMU translates 32-bit IOVA -> 40-bit PA */

    if (Contiguous) {
        hi.QuadPart = 0xEFFFFFFFLL;
        PVOID va = MmAllocateContiguousMemorySpecifyCache(alignedSize, lo, hi, skip, MmWriteCombined);
        if (!va) {
            ExFreePoolWithTag(physPages, VPU_POOL_TAG);
            if (!FixedIova) VpuSmmuFreeIova(&Ctx->Smmu, iova);
            VpuLogf("DMA: contiguous alloc failed (%u bytes)", alignedSize);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(va, alignedSize);
        ULONGLONG basePa = (ULONGLONG)MmGetPhysicalAddress(va).QuadPart;
        for (ULONG p = 0; p < pageCount; p++) {
            physPages[p] = basePa + (ULONGLONG)p * PAGE_SIZE;
        }
        OutBuf->CpuVa      = va;
        OutBuf->PhysAddr   = basePa;
        OutBuf->Contiguous = TRUE;
    } else {
        /* Use 40-bit PA ceiling matching SMMU TCR2 PASize=2 (40-bit) */
        hi.QuadPart = 0xFFFFFFFFFFLL;
        PMDL mdl = MmAllocatePagesForMdlEx(lo, hi, skip, alignedSize, MmWriteCombined,
                                           MM_ALLOCATE_FULLY_REQUIRED);
        if (!mdl || MmGetMdlByteCount(mdl) < alignedSize) {
            if (mdl) {
                MmFreePagesFromMdl(mdl);
                IoFreeMdl(mdl);
            }
            ExFreePoolWithTag(physPages, VPU_POOL_TAG);
            if (!FixedIova) VpuSmmuFreeIova(&Ctx->Smmu, iova);
            VpuLogf("DMA: MmAllocatePagesForMdlEx failed (%u bytes)", alignedSize);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        PVOID va = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmWriteCombined, NULL, FALSE, NormalPagePriority);
        if (!va) {
            MmFreePagesFromMdl(mdl);
            IoFreeMdl(mdl);
            ExFreePoolWithTag(physPages, VPU_POOL_TAG);
            if (!FixedIova) VpuSmmuFreeIova(&Ctx->Smmu, iova);
            VpuLogf("DMA: MmMapLockedPagesSpecifyCache failed (%u bytes)", alignedSize);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(va, alignedSize);

        PPFN_NUMBER pfns = MmGetMdlPfnArray(mdl);
        for (ULONG p = 0; p < pageCount; p++) {
            physPages[p] = ((ULONGLONG)pfns[p]) << PAGE_SHIFT;
        }
        OutBuf->CpuVa      = va;
        OutBuf->Mdl        = mdl;
        OutBuf->PhysAddr   = physPages[0];
        OutBuf->Contiguous = FALSE;
    }

    __dsb(_ARM64_BARRIER_SY);
    NTSTATUS st = VpuSmmuMapPages(&Ctx->Smmu, iova, physPages, pageCount, FALSE);
    ExFreePoolWithTag(physPages, VPU_POOL_TAG);

    if (!NT_SUCCESS(st)) {
        VpuLogf("DMA: VpuSmmuMapPages failed iova=0x%08x pages=%u st=0x%08x", iova, pageCount, (ULONG)st);
        if (OutBuf->Contiguous) {
            MmFreeContiguousMemorySpecifyCache(OutBuf->CpuVa, alignedSize, MmWriteCombined);
        } else {
            MmUnmapLockedPages(OutBuf->CpuVa, OutBuf->Mdl);
            MmFreePagesFromMdl(OutBuf->Mdl);
            IoFreeMdl(OutBuf->Mdl);
        }
        RtlZeroMemory(OutBuf, sizeof(*OutBuf));
        if (!FixedIova) VpuSmmuFreeIova(&Ctx->Smmu, iova);
        return st;
    }

    OutBuf->Iova = iova;
    OutBuf->Size = alignedSize;
    return STATUS_SUCCESS;
}

VOID VpuDmaFree(VPU_CONTEXT *Ctx, VPU_DMA_BUF *Buf) {
    if (!Ctx || !Buf || Buf->Size == 0) return;

    ULONG pageCount = Buf->Size / PAGE_SIZE;
    if (Buf->Iova) {
        VpuSmmuUnmapPages(&Ctx->Smmu, Buf->Iova, pageCount);
        if (Buf->Iova >= VPU_IOVA_POOL_BASE) {
            VpuSmmuFreeIova(&Ctx->Smmu, Buf->Iova);
        }
    }

    if (Buf->Contiguous) {
        if (Buf->CpuVa) {
            MmFreeContiguousMemorySpecifyCache(Buf->CpuVa, Buf->Size, MmWriteCombined);
        }
    } else {
        if (Buf->CpuVa && Buf->Mdl) {
            MmUnmapLockedPages(Buf->CpuVa, Buf->Mdl);
        }
        if (Buf->Mdl) {
            MmFreePagesFromMdl(Buf->Mdl);
            IoFreeMdl(Buf->Mdl);
        }
    }
    RtlZeroMemory(Buf, sizeof(*Buf));
}

/* ---------------- YUV & Bitstream Buffer Sizing (from iris_buffer.c) ---------------- */
#define Y_STRIDE_ALIGN            128u
#define UV_STRIDE_ALIGN           128u
#define Y_SCANLINE_ALIGN          32u
#define UV_SCANLINE_ALIGN         16u
#define UV_SCANLINE_ALIGN_QC08C   32u
#define Y_STRIDE_ALIGN_P010       256u
#define UV_STRIDE_ALIGN_P010      256u
#define Y_SCANLINE_ALIGN_QC10C    16u
#define META_STRIDE_ALIGNED       64u
#define META_SCANLINE_ALIGNED     16u
#define PIXELS_4K                 4096u

ULONG VpuCalcYuvSizeNv12(ULONG Width, ULONG Height) {
    ULONG yStride     = VPU_ALIGN(Width, Y_STRIDE_ALIGN);
    ULONG uvStride    = VPU_ALIGN(Width, UV_STRIDE_ALIGN);
    ULONG yScanlines  = VPU_ALIGN(Height, Y_SCANLINE_ALIGN);
    ULONG uvScanlines = VPU_ALIGN((Height + 1u) >> 1, UV_SCANLINE_ALIGN);
    ULONG yPlane      = yStride * yScanlines;
    ULONG uvPlane     = uvStride * uvScanlines;
    return VPU_ALIGN(yPlane + uvPlane, PIXELS_4K);
}

ULONG VpuCalcYuvSizeP010(ULONG Width, ULONG Height) {
    ULONG yStride     = VPU_ALIGN(Width * 2u, Y_STRIDE_ALIGN_P010);
    ULONG uvStride    = VPU_ALIGN(Width * 2u, UV_STRIDE_ALIGN_P010);
    ULONG yScanlines  = VPU_ALIGN(Height, Y_SCANLINE_ALIGN);
    ULONG uvScanlines = VPU_ALIGN((Height + 1u) >> 1, UV_SCANLINE_ALIGN);
    return VPU_ALIGN(yStride * yScanlines + uvStride * uvScanlines, PIXELS_4K);
}

ULONG VpuCalcYuvSizeQc08c(ULONG Width, ULONG Height) {
    ULONG yMetaStride = VPU_ALIGN(VPU_DIV_UP(Width, META_STRIDE_ALIGNED >> 1), META_STRIDE_ALIGNED);
    ULONG yMetaPlane  = VPU_ALIGN(yMetaStride * VPU_ALIGN(VPU_DIV_UP(Height, META_SCANLINE_ALIGNED >> 1), META_SCANLINE_ALIGNED), PIXELS_4K);
    ULONG yStride     = VPU_ALIGN(Width, Y_STRIDE_ALIGN);
    ULONG yPlane      = VPU_ALIGN(yStride * VPU_ALIGN(Height, Y_SCANLINE_ALIGN), PIXELS_4K);
    ULONG uvMetaStride = VPU_ALIGN(VPU_DIV_UP((Width + 1u) >> 1, META_STRIDE_ALIGNED >> 2), META_STRIDE_ALIGNED);
    ULONG uvMetaPlane  = VPU_ALIGN(uvMetaStride * VPU_ALIGN(VPU_DIV_UP((Height + 1u) >> 1, META_SCANLINE_ALIGNED >> 1), META_SCANLINE_ALIGNED), PIXELS_4K);
    ULONG uvStride    = VPU_ALIGN(Width, UV_STRIDE_ALIGN);
    ULONG uvPlane     = VPU_ALIGN(uvStride * VPU_ALIGN((Height + 1u) >> 1, UV_SCANLINE_ALIGN_QC08C), PIXELS_4K);
    return VPU_ALIGN(yMetaPlane + yPlane + uvMetaPlane + uvPlane, PIXELS_4K);
}

ULONG VpuCalcYuvSizeQc10c(ULONG Width, ULONG Height) {
    ULONG yMetaStride  = VPU_ALIGN(VPU_DIV_UP(Width, 48u), META_STRIDE_ALIGNED);
    ULONG yMetaPlane   = VPU_ALIGN(yMetaStride * VPU_ALIGN(VPU_DIV_UP(Height, 4u), META_SCANLINE_ALIGNED), PIXELS_4K);
    ULONG yStride      = VPU_ALIGN((Width * 4u) / 3u, Y_STRIDE_ALIGN_P010);
    ULONG yPlane       = VPU_ALIGN(yStride * VPU_ALIGN(Height, Y_SCANLINE_ALIGN_QC10C), PIXELS_4K);
    ULONG uvMetaStride = VPU_ALIGN(VPU_DIV_UP((Width + 1u) >> 1, 24u), META_STRIDE_ALIGNED);
    ULONG uvMetaPlane  = VPU_ALIGN(uvMetaStride * VPU_ALIGN(VPU_DIV_UP((Height + 1u) >> 1, 4u), META_SCANLINE_ALIGNED), PIXELS_4K);
    ULONG uvStride     = VPU_ALIGN((Width * 4u) / 3u, UV_STRIDE_ALIGN_P010);
    ULONG uvPlane      = VPU_ALIGN(uvStride * VPU_ALIGN((Height + 1u) >> 1, UV_SCANLINE_ALIGN), PIXELS_4K);
    return VPU_ALIGN(yMetaPlane + yPlane + uvMetaPlane + uvPlane, PIXELS_4K);
}

#define NUM_MBS_720P   ((1280u * 736u) / 256u)
#define NUM_MBS_4K     ((4096u * 2176u) / 256u)
#define NUM_MBS_8K     ((8192u * 4352u) / 256u)

ULONG VpuCalcBitstreamSize(BOOLEAN IsEncode, ULONG Codec, ULONG Width, ULONG Height, ULONG RcMode) {
    if (!IsEncode) {
        ULONG numMbs = VPU_DIV_UP(Width, 16u) * VPU_DIV_UP(Height, 16u);
        ULONG baseMbs = (numMbs > NUM_MBS_4K) ? NUM_MBS_8K : NUM_MBS_4K;
        ULONG divFactor = (numMbs > NUM_MBS_4K) ? 4u : ((Codec == VPU_CODEC_DECODE_VP9) ? 1u : 2u);
        ULONG sz = (baseMbs * 256u * 3u) / (2u * divFactor);
        /* Cap reasonably for typical streams while staying >= 2 MiB */
        if (numMbs <= ((1920u * 1088u) / 256u) && sz > (4u * 1024u * 1024u)) {
            sz = 4u * 1024u * 1024u;
        }
        return VPU_ALIGN(sz, PIXELS_4K);
    } else {
        ULONG aw = VPU_ALIGN(Width, 32u);
        ULONG ah = VPU_ALIGN(Height, 32u);
        ULONG bs = aw * ah * 3u;
        ULONG yuv = (aw * ah * 3u) >> 1;
        if (aw * ah > (4096u * 2176u)) bs >>= 3;
        else if (aw * ah > (1280u * 720u)) bs >>= 2;
        if ((RcMode == VPU_RC_OFF || RcMode == VPU_RC_CQ) && bs < yuv) bs <<= 1;
        if (bs < 256u * 1024u) bs = 256u * 1024u;
        return VPU_ALIGN(bs, PIXELS_4K);
    }
}

/* ---------------- Internal VPU30 Buffer Formulas (ported from iris_vpu_buffer.c) ---------------- */
#define DMA_ALIGNMENT                   256u
#define NUM_HW_PIC_BUF                  32u
#define LCU_MAX_SIZE_PELS               64u
#define LCU_MIN_SIZE_PELS               16u
#define HDR10_HIST_EXTRADATA_SIZE       (4u * 1024u)
#define MAX_TILE_COLUMNS                32u
#define BIN_BUFFER_THRESHOLD            (1280u * 736u)
#define VPP_CMD_MAX_SIZE                (1u << 20)
#define H264D_MAX_SLICE                 1800u
#define H265D_MAX_SLICE                 3600u
#define SIZE_H264D_BUFTAB_T             256u
#define SIZE_H264D_BSE_CMD_PER_BUF      128u
#define SIZE_H264D_VPP_CMD_PER_BUF      512u
#define SIZE_H264D_HW_PIC_T             2048u
#define SIZE_H265D_BSE_CMD_PER_BUF      64u
#define SIZE_H265D_VPP_CMD_PER_BUF      256u
#define SIZE_SEI_USERDATA               4096u
#define NUM_SLIST_BUF_H264              (256u + 32u)
#define SIZE_SLIST_BUF_H264             512u
#define H264_DISPLAY_BUF_SIZE           3328u
#define H264_NUM_FRM_INFO               66u
#define H265_NUM_TILE                   (128u * 32u + 1u)
#define NUM_SLIST_BUF_H265              (80u + 20u)
#define SIZE_SLIST_BUF_H265             1024u
#define H265_DISPLAY_BUF_SIZE           3072u
#define H265_NUM_FRM_INFO               48u
#define VP9_NUM_FRAME_INFO_BUF          32u
#define VP9_NUM_PROB_TABLE_BUF          36u
#define VP9_PROB_TABLE_SIZE             3840u
#define VP9_FRAME_INFO_BUF_SIZE         6144u
#define CCE_TILE_OFFSET_SIZE            512u
#define MAX_SUPERFRAME_HEADER_LEN       34u
#define VP9_UDC_HEADER_BUF_SIZE         384u
#define MAX_FE_NBR_CTRL_LCU_SZ          64u
#define MAX_SE_NBR_CTRL_LCU_SZ          16u
#define MAX_PE_NBR_DATA_LCU16_SZ        96u
#define MAX_PE_NBR_DATA_LCU32_SZ        192u
#define MAX_PE_NBR_DATA_LCU64_SZ        384u
#define MAX_FE_NBR_DATA_LUMA_SZ         640u
#define AV1D_LCU_MAX_SIZE_PELS          128u
#define AV1D_LCU_MIN_SIZE_PELS          64u
#define AV1D_MAX_TILE_COLS              64u
#define AV1D_NUM_HW_PIC_BUF             16u
#define AV1D_NUM_FRAME_HEADERS          16u
#define SIZE_AV1D_SEQUENCE_HEADER       768u
#define SIZE_AV1D_METADATA              512u
#define SIZE_AV1D_FRAME_HEADER          1280u
#define SIZE_AV1D_TILE_OFFSET           65536u
#define SIZE_AV1D_QM                    3328u
#define SIZE_AV1D_PROB_TABLE            22784u
#define AV1D_SIZE_BSE_COL_MV_64x64      512u
#define AV1D_SIZE_BSE_COL_MV_128x128    2816u
#define UBWC_TILE_SIZE                  256u
#define HFI_MAX_COL_FRAME               6u
#define SIZE_SLICE_CMD_BUFFER           VPU_ALIGN(20480u, 256u)
#define SIZE_SPS_PPS_SLICE_HDR          (2048u + 4096u)
#define SIZE_BSE_SLICE_CMD_BUF          ((((8192u << 2) + 7u) & ~7u) * 3u)
#define SIZE_LAMBDA_LUT                 (256u * 11u)
#define SIZE_ONE_SLICE_BUF              256u
#define HFI_BUFFER_ARP_ENC              204800u

static ULONG SizeVpssLb(ULONG w, ULONG h) {
    ULONG topY = VPU_ALIGN((VPU_ALIGN(w, 32u) / 32u) * 256u, DMA_ALIGNMENT) + (MAX_TILE_COLUMNS - 1u) * 256u;
    topY = VPU_MAX(topY, 32u * VPU_ALIGN(h, 8u));
    ULONG topC = topY;
    ULONG llb  = VPU_ALIGN((VPU_ALIGN(h, 8u) / 2u) * 64u, 32u);
    return topY + topC + llb * 2u;
}

static ULONG DecBinSize(ULONG Codec, ULONG w, ULONG h, ULONG pipes) {
    ULONG aw = VPU_ALIGN(w, 16u), ah = VPU_ALIGN(h, 16u);
    ULONG prod = aw * ah;
    ULONG yuv = (prod <= BIN_BUFFER_THRESHOLD) ? ((BIN_BUFFER_THRESHOLD * 3u) >> 1) : ((prod * 3u) >> 1);
    if (Codec == VPU_CODEC_DECODE_H264) {
        ULONG hdr = VPU_ALIGN((yuv * 1u) / pipes, DMA_ALIGNMENT) * pipes;
        ULONG res = VPU_ALIGN((yuv * 3u) / pipes, DMA_ALIGNMENT) * pipes;
        return hdr + res;
    } else if (Codec == VPU_CODEC_DECODE_HEVC || Codec == VPU_CODEC_DECODE_AV1) {
        ULONG hdr = VPU_ALIGN((yuv * 2u) / pipes, DMA_ALIGNMENT) * pipes;
        ULONG res = VPU_ALIGN((yuv * 2u) / pipes, DMA_ALIGNMENT) * pipes;
        return hdr + res;
    } else if (Codec == VPU_CODEC_DECODE_VP9) {
        ULONG sz = VPU_ALIGN(((yuv * 1u / 2u) * 2u) / pipes, DMA_ALIGNMENT) +
                   VPU_ALIGN(((yuv * 3u / 2u) * 2u) / pipes, DMA_ALIGNMENT);
        return sz * pipes;
    }
    return 0;
}

static ULONG DecComvSize(ULONG Codec, ULONG w, ULONG h, ULONG numComv) {
    if (numComv < 4u) numComv = 4u;
    if (Codec == VPU_CODEC_DECODE_H264) {
        ULONG mbW = VPU_DIV_UP(w, 16u), mbH = VPU_DIV_UP(h, 16u);
        ULONG czW = VPU_ALIGN(mbW << 2, 16u);
        ULONG mvW = VPU_ALIGN(mbW << 7, 16u);
        ULONG czSz = VPU_ALIGN(VPU_ALIGN(czW * ((mbH + 1u) >> 1), 64u) << 1, 512u);
        ULONG mvSz = VPU_ALIGN(VPU_ALIGN(mvW * ((mbH + 1u) >> 1), 64u) << 1, 512u);
        return (mvSz + czSz + SIZE_H264D_BUFTAB_T * 2u) * numComv + 512u;
    } else if (Codec == VPU_CODEC_DECODE_HEVC) {
        ULONG mbW = (w + 15u) >> 4, mbH = (h + 15u) >> 4;
        ULONG sz = VPU_ALIGN((mbW * mbH) << 8, 512u);
        return sz * numComv + 512u;
    } else if (Codec == VPU_CODEC_DECODE_AV1) {
        ULONG lcu64  = VPU_DIV_UP(w, 64u) * VPU_DIV_UP(h, 64u) * AV1D_SIZE_BSE_COL_MV_64x64;
        ULONG lcu128 = VPU_DIV_UP(w, 128u) * VPU_DIV_UP(h, 128u) * AV1D_SIZE_BSE_COL_MV_128x128;
        return 2u * VPU_ALIGN(VPU_MAX(lcu64, lcu128), DMA_ALIGNMENT) * numComv;
    }
    return 0;
}

static ULONG DecNonComvSize(ULONG Codec, ULONG w, ULONG h) {
    if (Codec == VPU_CODEC_DECODE_H264) {
        ULONG ah = VPU_ALIGN(h, 32u);
        ULONG slices = VPU_MIN(VPU_DIV_UP(ah, 16u) * 48u, H264D_MAX_SLICE);
        ULONG bse = slices * SIZE_H264D_BSE_CMD_PER_BUF;
        ULONG vpp = VPU_MIN(slices * SIZE_H264D_VPP_CMD_PER_BUF, VPP_CMD_MAX_SIZE);
        return VPU_ALIGN(VPU_ALIGN(bse, DMA_ALIGNMENT) + VPU_ALIGN(vpp, DMA_ALIGNMENT) +
                         VPU_ALIGN(NUM_HW_PIC_BUF * SIZE_H264D_HW_PIC_T, DMA_ALIGNMENT), DMA_ALIGNMENT);
    } else if (Codec == VPU_CODEC_DECODE_HEVC) {
        ULONG nLcu = (VPU_ALIGN(w, LCU_MAX_SIZE_PELS) / LCU_MIN_SIZE_PELS) *
                     (VPU_ALIGN(h, LCU_MAX_SIZE_PELS) / LCU_MIN_SIZE_PELS);
        ULONG s = VPU_MIN(VPU_ALIGN(nLcu * NUM_HW_PIC_BUF, DMA_ALIGNMENT), H265D_MAX_SLICE + 1u);
        ULONG bse = 2u * s * SIZE_H265D_BSE_CMD_PER_BUF;
        ULONG vpp = VPU_MIN(2u * VPU_ALIGN(s, 4u) * SIZE_H265D_VPP_CMD_PER_BUF, VPP_CMD_MAX_SIZE);
        return VPU_ALIGN(VPU_ALIGN(bse, DMA_ALIGNMENT) + VPU_ALIGN(vpp, DMA_ALIGNMENT) +
                         VPU_ALIGN(NUM_HW_PIC_BUF * 20u * 22u * 4u, DMA_ALIGNMENT) +
                         VPU_ALIGN(2u * sizeof(USHORT) * nLcu, DMA_ALIGNMENT) +
                         VPU_ALIGN(NUM_HW_PIC_BUF * SIZE_H264D_HW_PIC_T, DMA_ALIGNMENT) +
                         HDR10_HIST_EXTRADATA_SIZE, DMA_ALIGNMENT);
    }
    return 0;
}

static ULONG DecPersistSize(ULONG Codec) {
    if (Codec == VPU_CODEC_DECODE_H264) {
        return VPU_ALIGN(SIZE_SLIST_BUF_H264 * NUM_SLIST_BUF_H264 +
                         H264_DISPLAY_BUF_SIZE * H264_NUM_FRM_INFO +
                         NUM_HW_PIC_BUF * SIZE_SEI_USERDATA, DMA_ALIGNMENT);
    } else if (Codec == VPU_CODEC_DECODE_HEVC) {
        return VPU_ALIGN(SIZE_SLIST_BUF_H265 * NUM_SLIST_BUF_H265 +
                         H265_NUM_FRM_INFO * H265_DISPLAY_BUF_SIZE +
                         H265_NUM_TILE * sizeof(ULONG) +
                         NUM_HW_PIC_BUF * SIZE_SEI_USERDATA, DMA_ALIGNMENT);
    } else if (Codec == VPU_CODEC_DECODE_VP9) {
        ULONG vp9Comv = (((8192u + 63u) >> 6) * ((4320u + 63u) >> 6) * 8u * 8u * 2u * 8u);
        return VPU_ALIGN(VP9_NUM_PROB_TABLE_BUF * VP9_PROB_TABLE_SIZE, DMA_ALIGNMENT) +
               VPU_ALIGN(vp9Comv, DMA_ALIGNMENT) +
               VPU_ALIGN(MAX_SUPERFRAME_HEADER_LEN, DMA_ALIGNMENT) +
               VPU_ALIGN(VP9_UDC_HEADER_BUF_SIZE, DMA_ALIGNMENT) +
               VPU_ALIGN(VP9_NUM_FRAME_INFO_BUF * CCE_TILE_OFFSET_SIZE, DMA_ALIGNMENT) +
               VPU_ALIGN(VP9_NUM_FRAME_INFO_BUF * VP9_FRAME_INFO_BUF_SIZE, DMA_ALIGNMENT) +
               HDR10_HIST_EXTRADATA_SIZE;
    } else if (Codec == VPU_CODEC_DECODE_AV1) {
        return VPU_ALIGN(SIZE_AV1D_SEQUENCE_HEADER * 2u + SIZE_AV1D_METADATA +
                         AV1D_NUM_HW_PIC_BUF * (SIZE_AV1D_TILE_OFFSET + SIZE_AV1D_QM) +
                         AV1D_NUM_FRAME_HEADERS * (SIZE_AV1D_FRAME_HEADER + 2u * SIZE_AV1D_PROB_TABLE) +
                         HDR10_HIST_EXTRADATA_SIZE + SIZE_AV1D_METADATA * AV1D_NUM_HW_PIC_BUF, DMA_ALIGNMENT);
    }
    return 0;
}

static ULONG DecLineSize(ULONG Codec, ULONG w, ULONG h, BOOLEAN IsOpb, ULONG pipes) {
    ULONG qp = VPU_DIV_UP(w, 64u) * VPU_DIV_UP(h, 64u) * 128u;
    if (Codec == VPU_CODEC_DECODE_H264) {
        ULONG sz = VPU_ALIGN(MAX_FE_NBR_DATA_LUMA_SZ * VPU_ALIGN(w, 16u) * 3u, DMA_ALIGNMENT) +
                   VPU_ALIGN(MAX_FE_NBR_CTRL_LCU_SZ * VPU_DIV_UP(w, 16u), DMA_ALIGNMENT) +
                   VPU_ALIGN(MAX_FE_NBR_CTRL_LCU_SZ * VPU_DIV_UP(h, 16u), DMA_ALIGNMENT) * pipes +
                   VPU_ALIGN(MAX_SE_NBR_CTRL_LCU_SZ * VPU_DIV_UP(w, 16u), DMA_ALIGNMENT) +
                   VPU_ALIGN(MAX_SE_NBR_CTRL_LCU_SZ * VPU_DIV_UP(h, 16u), DMA_ALIGNMENT) * pipes +
                   VPU_ALIGN(MAX_PE_NBR_DATA_LCU64_SZ * VPU_DIV_UP(w, 16u), DMA_ALIGNMENT) +
                   VPU_ALIGN(VPU_DIV_UP(w, 16u) << 7, DMA_ALIGNMENT) +
                   VPU_ALIGN(VPU_ALIGN(h, 16u) * 32u, DMA_ALIGNMENT) * 2u +
                   VPU_ALIGN(qp, DMA_ALIGNMENT);
        if (IsOpb) sz += SizeVpssLb(w, h);
        return VPU_ALIGN(sz, DMA_ALIGNMENT);
    } else if (Codec == VPU_CODEC_DECODE_HEVC) {
        ULONG seL = VPU_MAX(((h + 15u) / 8u) * 16u, VPU_MAX(((h + 31u) / 8u) * 16u, ((h + 63u) / 8u) * 16u));
        ULONG sz = VPU_ALIGN(MAX_FE_NBR_DATA_LUMA_SZ * (VPU_ALIGN(w, 64u) + 8u) * 2u, DMA_ALIGNMENT) +
                   VPU_ALIGN(MAX_FE_NBR_CTRL_LCU_SZ * (VPU_ALIGN(w, 64u) / 16u), DMA_ALIGNMENT) +
                   VPU_ALIGN(MAX_FE_NBR_CTRL_LCU_SZ * (VPU_ALIGN(h, 64u) / 16u), DMA_ALIGNMENT) * pipes +
                   VPU_ALIGN(seL, DMA_ALIGNMENT) * pipes +
                   VPU_ALIGN((64u / 8u * 16u) * ((w + 15u) >> 4), DMA_ALIGNMENT) +
                   VPU_ALIGN(MAX_PE_NBR_DATA_LCU64_SZ * (VPU_ALIGN(w, 16u) / 16u), DMA_ALIGNMENT) +
                   VPU_ALIGN(((w + 63u) >> 6) * 128u, DMA_ALIGNMENT) +
                   VPU_ALIGN(((h + 63u) >> 6) * 128u, DMA_ALIGNMENT) * pipes +
                   VPU_ALIGN(VPU_ALIGN(h, 16u) * 32u, DMA_ALIGNMENT) * 4u +
                   VPU_ALIGN(qp, DMA_ALIGNMENT);
        if (IsOpb) sz += SizeVpssLb(w, h);
        return VPU_ALIGN(sz, DMA_ALIGNMENT);
    } else if (Codec == VPU_CODEC_DECODE_VP9) {
        ULONG feL = ((h + 15u) >> 4) * 64u;
        ULONG seL = ((h + 15u) >> 4) * 16u;
        ULONG aw64 = VPU_ALIGN(VPU_ALIGN(w, 8u), 64u);
        ULONG recon = VPU_ALIGN((VPU_ALIGN(h, 8u) / 2u) * 64u, 32u);
        ULONG sz = VPU_ALIGN(feL, DMA_ALIGNMENT) * pipes +
                   VPU_ALIGN(seL, DMA_ALIGNMENT) * pipes +
                   VPU_ALIGN(((aw64 >> 6) * 512u) + 256u, DMA_ALIGNMENT) +
                   VPU_ALIGN((VPU_ALIGN(w, 64u) + 8u) * 20u, DMA_ALIGNMENT) +
                   2u * VPU_ALIGN(recon, DMA_ALIGNMENT) +
                   VPU_ALIGN(((w + 15u) >> 4) * 64u, DMA_ALIGNMENT) +
                   VPU_ALIGN((aw64 >> 6) * 176u, DMA_ALIGNMENT) +
                   VPU_ALIGN((aw64 + 8u) * 20u, DMA_ALIGNMENT) +
                   VPU_ALIGN(qp, DMA_ALIGNMENT);
        if (IsOpb) sz += SizeVpssLb(w, h);
        return VPU_ALIGN(sz + 4096u, DMA_ALIGNMENT);
    } else if (Codec == VPU_CODEC_DECODE_AV1) {
        ULONG aw128 = VPU_ALIGN(w, 128u), ah128 = VPU_ALIGN(h, 128u);
        ULONG feTopData = aw128 * ((10u * 12u) >> 3) + (aw128 / 2u) * ((10u * 12u) >> 3) * 2u;
        ULONG feTopCtrl = (12u * VPU_DIV_UP(w, 64u) * 256u) / 8u;
        ULONG feLeftData = (32u + 24u + 24u + 16u) * (ah128 + (ah128 / 64u) * 16u) +
                           (16u * (ah128 / 2u + (ah128 / 64u) * 8u) +
                            40u * (ah128 / 2u + (ah128 / 64u) * 12u)) * 2u;
        ULONG feLeftCtrl = 16u * (ah128 / 16u + ah128 / 64u) + 48u * (ah128 / 64u);
        ULONG seTopCtrl  = VPU_DIV_UP(w, 8u) * 16u;
        ULONG seLeftCtrl = VPU_DIV_UP(h, 16u) * 16u;
        ULONG peTopData  = VPU_DIV_UP(w, 16u) * MAX_PE_NBR_DATA_LCU16_SZ;
        ULONG vspTop     = VPU_MAX(VPU_DIV_UP(w, 64u) * 1280u, VPU_DIV_UP(w, 128u) * 4352u);
        ULONG recon      = (VPU_ALIGN(h, 8u) / 2u) * 64u;
        ULONG opbWr8     = (VPU_DIV_UP(VPU_ALIGN(w, 128u), 32u) + (AV1D_MAX_TILE_COLS - 1u)) * UBWC_TILE_SIZE;
        ULONG opbWr10    = (VPU_DIV_UP(VPU_ALIGN(w, 256u), 48u) + (AV1D_MAX_TILE_COLS - 1u)) * UBWC_TILE_SIZE;
        ULONG sz = VPU_ALIGN(feTopData, DMA_ALIGNMENT) + VPU_ALIGN(feTopCtrl, DMA_ALIGNMENT) +
                   VPU_ALIGN(feLeftData, DMA_ALIGNMENT) * pipes + VPU_ALIGN(feLeftCtrl, DMA_ALIGNMENT) * pipes +
                   VPU_ALIGN(seLeftCtrl, DMA_ALIGNMENT) * pipes + VPU_ALIGN(seTopCtrl, DMA_ALIGNMENT) +
                   VPU_ALIGN(peTopData, DMA_ALIGNMENT) + VPU_ALIGN(vspTop, DMA_ALIGNMENT) +
                   VPU_ALIGN(recon, DMA_ALIGNMENT) * 2u + VPU_ALIGN(qp, DMA_ALIGNMENT) +
                   VPU_MAX(opbWr8, opbWr10);
        sz = VPU_ALIGN(sz, DMA_ALIGNMENT);
        if (IsOpb) sz = VPU_ALIGN((sz + SizeVpssLb(w, h)) * 2u, DMA_ALIGNMENT);
        return sz;
    }
    return 0;
}

static ULONG DecPartialAv1Size(ULONG w, ULONG h) {
    ULONG s8  = VpuCalcYuvSizeQc08c(w, h);
    ULONG s10 = VpuCalcYuvSizeQc10c(w, h);
    return VPU_ALIGN(VPU_MAX(s8, s10), DMA_ALIGNMENT);
}

/* ---------------- Encoder Internal Buffer Sizing (ported from iris_vpu_buffer.c) ---------------- */
static ULONG EncBinSize(ULONG Codec, ULONG w, ULONG h, ULONG stage, ULONG pipes, ULONG rcMode) {
    ULONG lcu = (Codec == VPU_CODEC_ENCODE_HEVC) ? 32u : 16u;
    ULONG aw = VPU_ALIGN(w, lcu), ah = VPU_ALIGN(h, lcu);
    ULONG mbs = (VPU_ALIGN(VPU_ALIGN(h, 32u), 16u) * VPU_ALIGN(VPU_ALIGN(w, 32u), 16u)) / 256u;
    ULONG bs = w * h * 3u;
    if (mbs < NUM_MBS_720P) bs <<= 1;
    else if (mbs <= NUM_MBS_4K) bs >>= 2;
    else bs >>= 3;
    if (rcMode == VPU_RC_OFF || rcMode == VPU_RC_CQ) bs <<= 1;
    bs = VPU_ALIGN((bs * 5u) / 4u, 4096u);
    bs = VPU_ALIGN(bs, 256u);

    ULONG totalBufs = (stage == 2u) ? 3u : 1u;
    ULONG bitbin = (stage == 2u) ? VPU_ALIGN((bs * 17u) / 10u, 256u) : VPU_ALIGN(aw * ah * 3u, 256u);
    ULONG single = (pipes > 2u) ? (bitbin / 2u) : bitbin;
    single = VPU_ALIGN(single, 256u);
    ULONG sao = (64u * (((w + 32u) * (h + 32u)) >> 10)) + 384u;
    single = VPU_ALIGN(sao + single, 256u);
    return VPU_ALIGN(single * pipes, 256u) * totalBufs + 512u;
}

static ULONG EncComvSize(ULONG Codec, ULONG w, ULONG h, ULONG numRecon) {
    ULONG lcu = (Codec == VPU_CODEC_ENCODE_HEVC) ? 32u : 16u;
    ULONG wLcu = VPU_DIV_UP(w, lcu), hLcu = VPU_DIV_UP(h, lcu);
    ULONG nLcu = wLcu * hLcu;
    ULONG mbW = (w + 15u) >> 4, mbH = (h + 15u) >> 4;
    ULONG mv = (Codec == VPU_CODEC_ENCODE_HEVC) ? (16u * ((nLcu << 2) + 32u)) : (48u * (nLcu + 32u));
    mv = VPU_ALIGN(mv, 256u) * (numRecon + 1u);
    ULONG rc = VPU_ALIGN((((mbW + 7u) >> 3) * 32u * mbH), 256u) * HFI_MAX_COL_FRAME;
    return mv + rc;
}

static ULONG EncNonComvSize(ULONG Codec, ULONG w, ULONG h, ULONG pipes) {
    ULONG lcu = (Codec == VPU_CODEC_ENCODE_HEVC) ? 32u : 16u;
    ULONG wLcu = VPU_DIV_UP(w, lcu), hLcu = VPU_DIV_UP(h, lcu);
    ULONG nLcu = wLcu * hLcu;
    ULONG wc = wLcu * lcu, hc = hLcu * lcu;
    ULONG numLcuMb = (hc / lcu) * ((wc + lcu * 8u) / lcu);

    ULONG rc = (Codec == VPU_CODEC_ENCODE_HEVC) ?
               (256u + 16u * (14u + (((hc >> 5) + 7u) >> 3))) :
               (256u + 16u * (14u + (((hc >> 4) + 7u) >> 3)));
    rc *= 11u;
    if (pipes > 1u) rc = VPU_ALIGN(rc, 256u) * pipes;
    rc = VPU_ALIGN(rc, 512u) * HFI_MAX_COL_FRAME;

    ULONG sz = VPU_ALIGN(256u + (nLcu << 4), 256u) +
               SIZE_SLICE_CMD_BUFFER +
               SIZE_SPS_PPS_SLICE_HDR +
               rc +
               VPU_ALIGN(256u + 4u * nLcu, 256u) +
               VPU_ALIGN(256u + (nLcu >> 3), 256u) +
               SIZE_BSE_SLICE_CMD_BUF +
               SIZE_LAMBDA_LUT +
               VPU_ALIGN(16u * ((numLcuMb + 7u) >> 3), 256u) * 2u +
               VPU_ALIGN((((nLcu << 1) + 7u) & ~7u) * 3u, 256u);
    if (Codec == VPU_CODEC_ENCODE_HEVC) sz += SIZE_ONE_SLICE_BUF;
    return sz;
}

static ULONG EncLineSize(ULONG Codec, ULONG w, ULONG h, ULONG pipes) {
    ULONG lcu = (Codec == VPU_CODEC_ENCODE_HEVC) ? 32u : 16u;
    ULONG wc = VPU_DIV_UP(w, lcu) * lcu;
    ULONG hc = VPU_DIV_UP(h, lcu) * lcu;

    ULONG lbData = VPU_ALIGN(8u * wc + 1024u, 256u) + VPU_ALIGN((8u * wc + 1024u) >> 1, 256u) * 2u;
    ULONG leftCtrl = (Codec == VPU_CODEC_ENCODE_HEVC) ? (((hc + 32u) / 32u) * 64u) : (((hc + 15u) / 16u) * 80u);
    if (pipes > 1u) leftCtrl = VPU_ALIGN(leftCtrl + 512u, 512u) * pipes;
    leftCtrl = VPU_ALIGN(leftCtrl, 256u);

    ULONG pAlign = 256u << (pipes - 1u);
    ULONG leftRecon = VPU_ALIGN(2u * hc + 256u, pAlign);
    ULONG topCtrlFe = (Codec == VPU_CODEC_ENCODE_HEVC) ? VPU_ALIGN(64u * (wc >> 5), 256u) : VPU_ALIGN(256u + 16u * (wc >> 4), 256u);
    ULONG leftCtrlFe = VPU_ALIGN(256u + 64u * (hc >> 4), pAlign) * pipes;
    ULONG metaY  = VPU_ALIGN(256u + 64u * (hc / 64u), 256u) * pipes;
    ULONG metaUV = VPU_ALIGN(256u + 64u * (hc / 32u), 256u) * pipes;
    ULONG reconPix = VPU_ALIGN(2u * wc, 256u);
    ULONG sde = VPU_ALIGN(256u + 16u * (wc >> 4), 256u);
    ULONG sao = VPU_ALIGN(16u * (wc >> 5), 256u);
    ULONG vpssLb = VPU_ALIGN((((8192u >> 2) << 5) * pipes + 64u) +
                             (((((VPU_MAX(wc, hc) + 3u) >> 2) << 5) + 256u) * 16u), 256u);

    return VPU_ALIGN(wc, 256u) * 2u + lbData + leftCtrl + leftRecon + topCtrlFe +
           metaY + metaUV + reconPix + leftCtrlFe + sde + sao + vpssLb;
}

static ULONG EncScratch2Size(ULONG w, ULONG h, ULONG numRef) {
    ULONG ah = VPU_ALIGN(h, 32u);
    ULONG ch = VPU_ALIGN(h >> 1, 32u);
    ULONG aw = VPU_ALIGN(w, 128u);
    ULONG mStride = VPU_ALIGN(VPU_DIV_UP(w, 32u), 64u);
    ULONG mHeight = VPU_ALIGN(VPU_DIV_UP(h, 8u), 16u);
    ULONG metaY = VPU_ALIGN(mStride * mHeight, 4096u);
    ULONG metaC = metaY;
    ULONG one = (ah + ch) * aw + metaY + metaC;
    return (one * (numRef + 3u)) + 4096u;
}

ULONG VpuCalcInternalBufSize(const VPU_SESSION *Sess, VPU_BUF_KIND Kind) {
    ULONG w = Sess->Width ? Sess->Width : 320u;
    ULONG h = Sess->Height ? Sess->Height : 240u;
    ULONG pipes = VPU_NUM_VPP_PIPES;
    ULONG numComv = Sess->FwMinCount ? Sess->FwMinCount : 4u;

    if (!Sess->IsEncode) {
        switch (Kind) {
        case VPU_BUF_BIN:      return DecBinSize(Sess->Codec, w, h, pipes);
        case VPU_BUF_COMV:     return DecComvSize(Sess->Codec, w, h, numComv);
        case VPU_BUF_NON_COMV: return DecNonComvSize(Sess->Codec, w, h);
        case VPU_BUF_LINE:     return DecLineSize(Sess->Codec, w, h, TRUE, pipes);
        case VPU_BUF_PERSIST:  return DecPersistSize(Sess->Codec);
        case VPU_BUF_PARTIAL:  return (Sess->Codec == VPU_CODEC_DECODE_AV1) ? DecPartialAv1Size(w, h) : 0u;
        case VPU_BUF_DPB:      return (Sess->PixelFormat == VPU_PIXFMT_P010) ?
                                      VpuCalcYuvSizeQc10c(w, h) : VpuCalcYuvSizeQc08c(w, h);
        default:               return 0u;
        }
    } else {
        switch (Kind) {
        case VPU_BUF_BIN:       return EncBinSize(Sess->Codec, w, h, Sess->Stage ? Sess->Stage : 2u, pipes, Sess->RcMode);
        case VPU_BUF_COMV:      return EncComvSize(Sess->Codec, w, h, 1u);
        case VPU_BUF_NON_COMV:  return EncNonComvSize(Sess->Codec, w, h, pipes);
        case VPU_BUF_LINE:      return EncLineSize(Sess->Codec, w, h, pipes);
        case VPU_BUF_ARP:       return HFI_BUFFER_ARP_ENC;
        case VPU_BUF_SCRATCH_2: return EncScratch2Size(w, h, 1u);
        case VPU_BUF_VPSS:      return 0u; /* no scaling enabled */
        default:                return 0u;
        }
    }
}

ULONG VpuCalcInternalBufCount(const VPU_SESSION *Sess, VPU_BUF_KIND Kind) {
    if (!Sess->IsEncode) {
        switch (Kind) {
        case VPU_BUF_BIN:
        case VPU_BUF_LINE:
        case VPU_BUF_PERSIST:  return 1u;
        case VPU_BUF_COMV:     return (Sess->Codec == VPU_CODEC_DECODE_VP9) ? 0u : 1u;
        case VPU_BUF_NON_COMV: return (Sess->Codec == VPU_CODEC_DECODE_H264 || Sess->Codec == VPU_CODEC_DECODE_HEVC) ? 1u : 0u;
        case VPU_BUF_PARTIAL:  return (Sess->Codec == VPU_CODEC_DECODE_AV1) ? 1u : 0u;
        case VPU_BUF_DPB:
            if (Sess->Codec == VPU_CODEC_DECODE_AV1) return 11u;
            return VPU_MIN(VPU_MAX(Sess->FwMinCount ? Sess->FwMinCount : 6u, 4u), VPU_MAX_INT_BUFS);
        default: return 0u;
        }
    } else {
        switch (Kind) {
        case VPU_BUF_BIN:
        case VPU_BUF_COMV:
        case VPU_BUF_NON_COMV:
        case VPU_BUF_LINE:
        case VPU_BUF_ARP:
        case VPU_BUF_SCRATCH_2: return 1u;
        default: return 0u;
        }
    }
}
