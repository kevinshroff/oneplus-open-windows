/* SPDX-License-Identifier: MIT
 * OpenVpu.sys — SM8550 apps_smmu (0x15000000) Stage-1 39-bit 4KB Context Bank & IOVA Manager
 * Follows proven OpenChargerKeeper HLOS CB allocator (CB 0..13) + binds SMRs 0x1940 & 0x1947.
 */
#include "open_vpu.h"

/* ARM SMMUv2 Register Offsets */
#define SMMU_GR0_CR0              0x0000u
#define SMMU_GR0_ID0              0x0020u
#define SMMU_GR0_ID1              0x0024u
#define SMMU_GR0_GFSR             0x0048u
#define SMMU_GR0_SMR(n)           (0x0800u + 4u * (n))
#define SMMU_GR0_S2CR(n)          (0x0C00u + 4u * (n))
#define SMMU_GR1_CBAR(cb)         (0x1000u + 4u * (cb))
#define SMMU_GR1_CBA2R(cb)        (0x1800u + 4u * (cb))
#define SMMU_CB_BASE(cb)          (0x80000u + 0x1000u * (cb))

#define CB_SCTLR                  0x000u
#define CB_ACTLR                  0x004u
#define CB_TCR2                   0x010u
#define CB_TTBR0_LO               0x020u
#define CB_TTBR0_HI               0x024u
#define CB_TTBR1_LO               0x028u
#define CB_TTBR1_HI               0x02Cu
#define CB_TCR                    0x030u
#define CB_CONTEXTIDR             0x034u
#define CB_MAIR0                  0x038u
#define CB_MAIR1                  0x03Cu
#define CB_FSR                    0x058u
#define CB_FAR_LO                 0x060u
#define CB_FAR_HI                 0x064u
#define CB_FSYNR0                 0x068u
#define CB_TLBIALL                0x618u
#define CB_TLBSYNC                0x7F0u
#define CB_TLBSTATUS              0x7F4u

/* Stage-1 4KB Page Descriptor flags (proven on SM8550 apps_smmu):
 *   Bits [1:0]  = 0x3 (valid page / table)
 *   Bits [4:2]  = AttrIndx (0 = Normal NC 0x44, 1 = Normal WB 0xFF)
 *   Bits [7:6]  = AP = 01 (RW at any EL — SMMU DMA is unprivileged!) -> 0x40
 *   Bits [9:8]  = SH = 11 (Inner Shareable) -> 0x300
 *   Bit  [10]   = AF = 1 -> 0x400
 */
#define PTE_TABLE_DESC            0x0000000000000003ULL
#define PTE_PAGE_NC               0x0000000000000743ULL
#define PTE_PAGE_WB               0x0000000000000747ULL
#define PTE_ADDR_MASK             0x0000FFFFFFFFF000ULL

static __inline ULONG SmmuRead(VPU_SMMU_STATE *Smmu, ULONG Off) {
    return READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Smmu->Base + Off));
}

static __inline VOID SmmuWrite(VPU_SMMU_STATE *Smmu, ULONG Off, ULONG Val) {
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Smmu->Base + Off), Val);
}

static ULONGLONG *AllocPtPage(ULONGLONG *OutPa) {
    PHYSICAL_ADDRESS lo = {0}, hi, bnd = {0};
    hi.QuadPart = 0xEFFFFFFFLL;
    PVOID va = MmAllocateContiguousMemorySpecifyCache(PAGE_SIZE, lo, hi, bnd, MmNonCached);
    if (!va) return NULL;
    RtlZeroMemory(va, PAGE_SIZE);
    *OutPa = (ULONGLONG)MmGetPhysicalAddress(va).QuadPart;
    return (ULONGLONG *)va;
}

static VOID FreePtPage(ULONGLONG *Va) {
    if (Va) MmFreeContiguousMemorySpecifyCache(Va, PAGE_SIZE, MmNonCached);
}

static VOID SmmuTlbInvalidateAll(VPU_SMMU_STATE *Smmu) {
    if (!Smmu->Base || !Smmu->Initialized) return;
    ULONG cbBase = SMMU_CB_BASE(Smmu->CbIndex);
    __dsb(_ARM64_BARRIER_SY);
    SmmuWrite(Smmu, cbBase + CB_TLBIALL, 0u);
    __dsb(_ARM64_BARRIER_SY);
    SmmuWrite(Smmu, cbBase + CB_TLBSYNC, 0u);
    for (ULONG i = 0; i < 1000u; i++) {
        if ((SmmuRead(Smmu, cbBase + CB_TLBSTATUS) & 1u) == 0u) break;
        VpuStallUs(2);
    }
}

static ULONG FindOrClaimSmrSlot(VPU_SMMU_STATE *Smmu, ULONG NumSmr, ULONG TargetSid,
                                PULONG SavedSmr, PULONG SavedS2cr, ULONG ExcludeSlot) {
    ULONG freeSlot = 0xFFFFFFFFu;
    for (ULONG i = 0; i < NumSmr; i++) {
        if (i == ExcludeSlot) continue;
        ULONG smr = SmmuRead(Smmu, SMMU_GR0_SMR(i));
        if (smr & 0x80000000u) {
            ULONG sid = smr & 0x7FFFu;
            ULONG mask = (smr >> 16) & 0x7FFFu;
            if (((sid ^ TargetSid) & ~mask) == 0u) {
                *SavedSmr  = smr;
                *SavedS2cr = SmmuRead(Smmu, SMMU_GR0_S2CR(i));
                VpuLogf("SMMU: reusing existing SMR[%u]=0x%08x S2CR=0x%08x for SID 0x%x",
                        i, *SavedSmr, *SavedS2cr, TargetSid);
                return i;
            }
        } else if (freeSlot == 0xFFFFFFFFu) {
            freeSlot = i;
        }
    }
    if (freeSlot != 0xFFFFFFFFu) {
        *SavedSmr  = SmmuRead(Smmu, SMMU_GR0_SMR(freeSlot));
        *SavedS2cr = SmmuRead(Smmu, SMMU_GR0_S2CR(freeSlot));
    }
    return freeSlot;
}

NTSTATUS VpuSmmuInit(VPU_CONTEXT *Ctx) {
    VPU_SMMU_STATE *Smmu = &Ctx->Smmu;
    if (Smmu->Initialized) return STATUS_SUCCESS;

    KeInitializeSpinLock(&Smmu->Lock);
    Smmu->NextIovaCursor = VPU_IOVA_POOL_BASE;
    Smmu->AllocatedBytes = 0;
    RtlZeroMemory(Smmu->Regions, sizeof(Smmu->Regions));

    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)VPU_SMMU_BASE_PA;
    Smmu->Base = (volatile ULONG *)MmMapIoSpaceEx(pa, VPU_SMMU_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (!Smmu->Base) {
        VpuLogf("SMMU: failed to map apps_smmu 0x%llx", VPU_SMMU_BASE_PA);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ULONG id0 = SmmuRead(Smmu, SMMU_GR0_ID0);
    ULONG id1 = SmmuRead(Smmu, SMMU_GR0_ID1);
    ULONG numSmr = id0 & 0xFFu;
    ULONG numCb  = id1 & 0xFFu;
    if (numSmr > 128u) numSmr = 128u;
    if (numCb > 128u)  numCb  = 128u;

    VpuLogf("SMMU: apps_smmu ID0=0x%08x ID1=0x%08x numSmr=%u numCb=%u", id0, id1, numSmr, numCb);

    /* Scan active SMRs to mark context banks currently in use */
    UCHAR usedCb[128];
    RtlZeroMemory(usedCb, sizeof(usedCb));
    for (ULONG i = 0; i < numSmr; i++) {
        ULONG smr  = SmmuRead(Smmu, SMMU_GR0_SMR(i));
        ULONG s2cr = SmmuRead(Smmu, SMMU_GR0_S2CR(i));
        if (smr & 0x80000000u) {
            if (((s2cr >> 16) & 3u) == 0u && (s2cr & 0xFFu) < 128u) {
                usedCb[s2cr & 0xFFu] = 1u;
            }
        }
    }

    /* Find a free HLOS context bank in 0..13 (exact OpenChargerKeeper policy).
     * Prefer reusing our own previously-unloaded OpenVpu CB (CBAR=0x0001F300, CBA2R=1, SCTLR=0, TTBR0=0)
     * so repeated sc stop/start cycles never leak CBs and never need to zero GR1_CBAR! */
    ULONG maxSafeCb = (numCb < 14u) ? numCb : 14u;
    ULONG freeCb = 0xFFFFFFFFu;
    ULONG reuseCb = 0xFFFFFFFFu;
    for (ULONG cb = 0; cb < maxSafeCb; cb++) {
        if (usedCb[cb]) continue;
        ULONG cbar  = SmmuRead(Smmu, SMMU_GR1_CBAR(cb));
        ULONG cba2r = SmmuRead(Smmu, SMMU_GR1_CBA2R(cb));
        ULONG cbOff = SMMU_CB_BASE(cb);
        ULONG sctlr = SmmuRead(Smmu, cbOff + CB_SCTLR);
        ULONG actlr = SmmuRead(Smmu, cbOff + CB_ACTLR);
        ULONG fsr   = SmmuRead(Smmu, cbOff + CB_FSR);
        if ((sctlr & 0x61u) || actlr != 3u || (fsr & ~0x600u) != 0u) continue;
        if (cbar == 0x0001F300u && cba2r == 0x00000001u) {
            ULONG t0lo = SmmuRead(Smmu, cbOff + CB_TTBR0_LO);
            ULONG t0hi = SmmuRead(Smmu, cbOff + CB_TTBR0_HI);
            if (t0lo == 0u && t0hi == 0u && reuseCb == 0xFFFFFFFFu) {
                reuseCb = cb;
            }
        } else if (cbar == 0u && cba2r == 0u && freeCb == 0xFFFFFFFFu) {
            freeCb = cb;
        }
    }
    if (reuseCb != 0xFFFFFFFFu) freeCb = reuseCb;
    if (freeCb == 0xFFFFFFFFu) {
        VpuLogf("SMMU: no free HLOS context bank in 0..%u!", maxSafeCb);
        MmUnmapIoSpace((PVOID)Smmu->Base, VPU_SMMU_SIZE);
        Smmu->Base = NULL;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Claim two SMR slots for video-nonpixel (0x1940) and video-pixel (0x1947) */
    Smmu->SmrSlotNonPixel = FindOrClaimSmrSlot(Smmu, numSmr, VPU_SID_NONPIXEL,
                                               &Smmu->SavedSmrNonPixel, &Smmu->SavedS2crNonPixel, 0xFFFFFFFFu);
    Smmu->SmrSlotPixel    = FindOrClaimSmrSlot(Smmu, numSmr, VPU_SID_PIXEL,
                                               &Smmu->SavedSmrPixel, &Smmu->SavedS2crPixel, Smmu->SmrSlotNonPixel);
    if (Smmu->SmrSlotNonPixel == 0xFFFFFFFFu || Smmu->SmrSlotPixel == 0xFFFFFFFFu) {
        VpuLogf("SMMU: insufficient free SMR slots (np=%u px=%u)", Smmu->SmrSlotNonPixel, Smmu->SmrSlotPixel);
        MmUnmapIoSpace((PVOID)Smmu->Base, VPU_SMMU_SIZE);
        Smmu->Base = NULL;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Allocate Stage-1 39-bit L1 (1 page) + L2[0..3] (4 pages covering 0..4 GiB) */
    Smmu->L1Va = AllocPtPage(&Smmu->L1Pa);
    if (!Smmu->L1Va) goto fail_pt;
    for (ULONG g = 0; g < 4u; g++) {
        Smmu->L2Va[g] = AllocPtPage(&Smmu->L2Pa[g]);
        if (!Smmu->L2Va[g]) goto fail_pt;
        Smmu->L1Va[g] = (Smmu->L2Pa[g] & PTE_ADDR_MASK) | PTE_TABLE_DESC;
    }
    __dsb(_ARM64_BARRIER_SY);

    /* Program Context Bank (exact OpenChargerKeeper Stage-1 39-bit 4KB programming).
     * Skip redundant GR1_CBAR/GR1_CBA2R writes if reusing our already-configured Stage-1 CB. */
    Smmu->CbIndex = freeCb;
    ULONG cbBase = SMMU_CB_BASE(freeCb);
    if (SmmuRead(Smmu, SMMU_GR1_CBAR(freeCb)) != 0x0001F300u) {
        SmmuWrite(Smmu, SMMU_GR1_CBAR(freeCb), 0x0001F300u); /* Stage-1, S1_BPSHCFG=NSH, MemAttr=0xF */
    }
    if (SmmuRead(Smmu, SMMU_GR1_CBA2R(freeCb)) != 0x00000001u) {
        SmmuWrite(Smmu, SMMU_GR1_CBA2R(freeCb), 0x00000001u); /* VA64=1 */
    }
    SmmuWrite(Smmu, cbBase + CB_TCR2,       0x00000002u); /* PASize=2 (40-bit), SEP=0 */
    SmmuWrite(Smmu, cbBase + CB_TTBR0_LO,   (ULONG)(Smmu->L1Pa & 0xFFFFFFFFULL));
    SmmuWrite(Smmu, cbBase + CB_TTBR0_HI,   (ULONG)(Smmu->L1Pa >> 32));
    SmmuWrite(Smmu, cbBase + CB_TTBR1_LO,   0u);
    SmmuWrite(Smmu, cbBase + CB_TTBR1_HI,   0u);
    SmmuWrite(Smmu, cbBase + CB_TCR,        0x00803019u); /* T0SZ=25(39b), TG0=4K, SH0=IS, NC, EPD1=1 */
    SmmuWrite(Smmu, cbBase + CB_CONTEXTIDR, 0u);
    SmmuWrite(Smmu, cbBase + CB_MAIR0,      0x0000FF44u); /* Attr0=0x44 (Normal NC), Attr1=0xFF (Normal WB) */
    SmmuWrite(Smmu, cbBase + CB_MAIR1,      0u);
    SmmuWrite(Smmu, cbBase + CB_FSR,        0xFFFFFFFFu); /* Clear any stale faults */
    SmmuWrite(Smmu, cbBase + CB_TLBIALL,    0u);
    __dsb(_ARM64_BARRIER_SY);
    SmmuWrite(Smmu, cbBase + CB_SCTLR,      0x000000E1u); /* M=1 Stage-1 enabled, CFIE/CFRE/HUPCF=0, CFCFG=0 */
    __dsb(_ARM64_BARRIER_SY);

    /* Bind BOTH SMRs: 0x80001940 (video-nonpixel) & 0x80001947 (video-pixel) -> S2CR = freeCb */
    SmmuWrite(Smmu, SMMU_GR0_S2CR(Smmu->SmrSlotNonPixel), freeCb);
    SmmuWrite(Smmu, SMMU_GR0_S2CR(Smmu->SmrSlotPixel),    freeCb);
    __dsb(_ARM64_BARRIER_SY);
    SmmuWrite(Smmu, SMMU_GR0_SMR(Smmu->SmrSlotNonPixel),  0x80000000u | VPU_SID_NONPIXEL);
    SmmuWrite(Smmu, SMMU_GR0_SMR(Smmu->SmrSlotPixel),     0x80000000u | VPU_SID_PIXEL);
    __dsb(_ARM64_BARRIER_SY);

    Smmu->Initialized = TRUE;
    VpuLogf("SMMU: CB%u bound! SMR[%u]=0x%08x SMR[%u]=0x%08x SCTLR=0x%08x L1=0x%llx",
            freeCb,
            Smmu->SmrSlotNonPixel, SmmuRead(Smmu, SMMU_GR0_SMR(Smmu->SmrSlotNonPixel)),
            Smmu->SmrSlotPixel,    SmmuRead(Smmu, SMMU_GR0_SMR(Smmu->SmrSlotPixel)),
            SmmuRead(Smmu, cbBase + CB_SCTLR), Smmu->L1Pa);
    VpuLogFlush();
    return STATUS_SUCCESS;

fail_pt:
    for (ULONG g = 0; g < 4u; g++) { FreePtPage(Smmu->L2Va[g]); Smmu->L2Va[g] = NULL; }
    FreePtPage(Smmu->L1Va); Smmu->L1Va = NULL;
    MmUnmapIoSpace((PVOID)Smmu->Base, VPU_SMMU_SIZE);
    Smmu->Base = NULL;
    return STATUS_INSUFFICIENT_RESOURCES;
}

VOID VpuSmmuDeinit(VPU_CONTEXT *Ctx) {
    VPU_SMMU_STATE *Smmu = &Ctx->Smmu;
    if (!Smmu->Base) return;

    if (Smmu->Initialized) {
        /* Restore original SMRs & S2CRs */
        SmmuWrite(Smmu, SMMU_GR0_SMR(Smmu->SmrSlotNonPixel),  Smmu->SavedSmrNonPixel);
        SmmuWrite(Smmu, SMMU_GR0_S2CR(Smmu->SmrSlotNonPixel), Smmu->SavedS2crNonPixel);
        SmmuWrite(Smmu, SMMU_GR0_SMR(Smmu->SmrSlotPixel),     Smmu->SavedSmrPixel);
        SmmuWrite(Smmu, SMMU_GR0_S2CR(Smmu->SmrSlotPixel),    Smmu->SavedS2crPixel);
        __dsb(_ARM64_BARRIER_SY);

        SmmuTlbInvalidateAll(Smmu);

        /* Disable & clean CB registers.
         * CRITICAL (SM8550 QHEE/EL2): NEVER write 0 to GR1_CBAR or GR1_CBA2R on teardown!
         * CBAR=0 selects TYPE=0b00 (Stage-2, EL2-owned), which QHEE traps and rejects with
         * Synchronous External Abort (BugCheck 0x124, ESR=0x96000010 at PA 0x15001000+4*cb).
         * Upstream Linux arm-smmu.c only disables CB_SCTLR and restores SMR/S2CR; VpuSmmuInit
         * cleanly reuses this Stage-1 CB on hot-reload. */
        ULONG cbBase = SMMU_CB_BASE(Smmu->CbIndex);
        SmmuWrite(Smmu, cbBase + CB_SCTLR,    0u);
        SmmuWrite(Smmu, cbBase + CB_TTBR0_LO, 0u);
        SmmuWrite(Smmu, cbBase + CB_TTBR0_HI, 0u);
        SmmuWrite(Smmu, cbBase + CB_TCR,      0u);
        SmmuWrite(Smmu, cbBase + CB_TCR2,     0u);
        SmmuWrite(Smmu, cbBase + CB_MAIR0,    0u);
        SmmuWrite(Smmu, cbBase + CB_FSR,      0xFFFFFFFFu);
        __dsb(_ARM64_BARRIER_SY);

        VpuLogf("SMMU: CB%u unbound and SMRs restored", Smmu->CbIndex);
        Smmu->Initialized = FALSE;
    }

    for (ULONG g = 0; g < 4u; g++) {
        for (ULONG l2 = 0; l2 < 512u; l2++) {
            if (Smmu->L3Va[g][l2]) {
                FreePtPage(Smmu->L3Va[g][l2]);
                Smmu->L3Va[g][l2] = NULL;
                Smmu->L3Pa[g][l2] = 0;
            }
        }
        FreePtPage(Smmu->L2Va[g]);
        Smmu->L2Va[g] = NULL;
        Smmu->L2Pa[g] = 0;
    }
    FreePtPage(Smmu->L1Va);
    Smmu->L1Va = NULL;
    Smmu->L1Pa = 0;

    MmUnmapIoSpace((PVOID)Smmu->Base, VPU_SMMU_SIZE);
    Smmu->Base = NULL;
}

NTSTATUS VpuSmmuMapPages(VPU_SMMU_STATE *Smmu, ULONG Iova, ULONGLONG *PhysPages, ULONG PageCount, BOOLEAN Coherent) {
    if (!Smmu->Initialized || !PhysPages || PageCount == 0) return STATUS_INVALID_PARAMETER;
    if ((Iova & (PAGE_SIZE - 1u)) != 0u) return STATUS_INVALID_PARAMETER;
    if ((ULONGLONG)Iova + (ULONGLONG)PageCount * PAGE_SIZE > (ULONGLONG)VPU_IOVA_POOL_LIMIT) {
        return STATUS_INVALID_PARAMETER;
    }

    ULONGLONG pteFlags = Coherent ? PTE_PAGE_WB : PTE_PAGE_NC;

    /* Pre-allocate any missing L3 tables at PASSIVE_LEVEL before taking spinlock */
    for (ULONG p = 0; p < PageCount; p++) {
        ULONG va = Iova + p * PAGE_SIZE;
        ULONG l1i = (va >> 30) & 0x3u;
        ULONG l2i = (va >> 21) & 0x1FFu;
        if (!Smmu->L3Va[l1i][l2i]) {
            ULONGLONG l3Pa = 0;
            ULONGLONG *l3Va = AllocPtPage(&l3Pa);
            if (!l3Va) return STATUS_INSUFFICIENT_RESOURCES;

            KIRQL irql;
            KeAcquireSpinLock(&Smmu->Lock, &irql);
            if (!Smmu->L3Va[l1i][l2i]) {
                Smmu->L3Va[l1i][l2i] = l3Va;
                Smmu->L3Pa[l1i][l2i] = l3Pa;
                Smmu->L2Va[l1i][l2i] = (l3Pa & PTE_ADDR_MASK) | PTE_TABLE_DESC;
                l3Va = NULL;
            }
            KeReleaseSpinLock(&Smmu->Lock, irql);
            if (l3Va) FreePtPage(l3Va);
        }
    }

    KIRQL irql;
    KeAcquireSpinLock(&Smmu->Lock, &irql);
    for (ULONG p = 0; p < PageCount; p++) {
        ULONG va = Iova + p * PAGE_SIZE;
        ULONG l1i = (va >> 30) & 0x3u;
        ULONG l2i = (va >> 21) & 0x1FFu;
        ULONG l3i = (va >> 12) & 0x1FFu;
        Smmu->L3Va[l1i][l2i][l3i] = (PhysPages[p] & PTE_ADDR_MASK) | pteFlags;
    }
    SmmuTlbInvalidateAll(Smmu);
    KeReleaseSpinLock(&Smmu->Lock, irql);

    return STATUS_SUCCESS;
}

VOID VpuSmmuUnmapPages(VPU_SMMU_STATE *Smmu, ULONG Iova, ULONG PageCount) {
    if (!Smmu->Initialized || PageCount == 0) return;

    KIRQL irql;
    KeAcquireSpinLock(&Smmu->Lock, &irql);
    for (ULONG p = 0; p < PageCount; p++) {
        ULONG va = Iova + p * PAGE_SIZE;
        ULONG l1i = (va >> 30) & 0x3u;
        ULONG l2i = (va >> 21) & 0x1FFu;
        ULONG l3i = (va >> 12) & 0x1FFu;
        if (Smmu->L3Va[l1i][l2i]) {
            Smmu->L3Va[l1i][l2i][l3i] = 0ULL;
        }
    }
    SmmuTlbInvalidateAll(Smmu);
    KeReleaseSpinLock(&Smmu->Lock, irql);
}

ULONG VpuSmmuAllocIova(VPU_SMMU_STATE *Smmu, ULONG Size) {
    ULONG aligned = VPU_ALIGN(Size, PAGE_SIZE);
    if (aligned == 0) return 0;

    KIRQL irql;
    KeAcquireSpinLock(&Smmu->Lock, &irql);

    /* First-fit scan across [VPU_IOVA_POOL_BASE .. VPU_IOVA_POOL_LIMIT) avoiding all InUse regions */
    ULONG cand = VPU_IOVA_POOL_BASE;
    for (ULONG pass = 0; pass < VPU_MAX_IOVA_REGIONS + 1u; pass++) {
        if (cand + aligned < cand || cand + aligned > VPU_IOVA_POOL_LIMIT) {
            cand = 0;
            break;
        }
        BOOLEAN overlap = FALSE;
        for (ULONG i = 0; i < VPU_MAX_IOVA_REGIONS; i++) {
            if (!Smmu->Regions[i].InUse) continue;
            ULONG rBase = Smmu->Regions[i].Base;
            ULONG rEnd  = rBase + Smmu->Regions[i].Size;
            if (cand < rEnd && (cand + aligned) > rBase) {
                cand = VPU_ALIGN(rEnd + PAGE_SIZE, PAGE_SIZE); /* 1 guard page between allocations */
                overlap = TRUE;
                break;
            }
        }
        if (!overlap) break;
    }

    ULONG result = 0;
    if (cand != 0) {
        for (ULONG i = 0; i < VPU_MAX_IOVA_REGIONS; i++) {
            if (!Smmu->Regions[i].InUse) {
                Smmu->Regions[i].Base  = cand;
                Smmu->Regions[i].Size  = aligned;
                Smmu->Regions[i].InUse = TRUE;
                Smmu->AllocatedBytes  += aligned;
                result = cand;
                break;
            }
        }
    }

    KeReleaseSpinLock(&Smmu->Lock, irql);
    return result;
}

VOID VpuSmmuFreeIova(VPU_SMMU_STATE *Smmu, ULONG Iova) {
    if (Iova == 0) return;

    KIRQL irql;
    KeAcquireSpinLock(&Smmu->Lock, &irql);
    for (ULONG i = 0; i < VPU_MAX_IOVA_REGIONS; i++) {
        if (Smmu->Regions[i].InUse && Smmu->Regions[i].Base == Iova) {
            Smmu->Regions[i].InUse = FALSE;
            if (Smmu->AllocatedBytes >= Smmu->Regions[i].Size)
                Smmu->AllocatedBytes -= Smmu->Regions[i].Size;
            Smmu->Regions[i].Base = 0;
            Smmu->Regions[i].Size = 0;
            break;
        }
    }
    KeReleaseSpinLock(&Smmu->Lock, irql);
}

VOID VpuSmmuReadFaults(VPU_SMMU_STATE *Smmu, PULONG OutCbFsr, PULONG OutGfsr) {
    VpuSmmuReadFaultsEx(Smmu, OutCbFsr, OutGfsr, NULL, NULL);
}

VOID VpuSmmuReadFaultsEx(VPU_SMMU_STATE *Smmu, PULONG OutCbFsr, PULONG OutGfsr,
                         PULONGLONG OutCbFar, PULONG OutCbFsynr0) {
    if (!Smmu->Base || !Smmu->Initialized) {
        if (OutCbFsr)    *OutCbFsr    = 0;
        if (OutGfsr)     *OutGfsr     = 0;
        if (OutCbFar)    *OutCbFar    = 0;
        if (OutCbFsynr0) *OutCbFsynr0 = 0;
        return;
    }
    ULONG cbBase = SMMU_CB_BASE(Smmu->CbIndex);
    if (OutCbFsr)    *OutCbFsr    = SmmuRead(Smmu, cbBase + CB_FSR);
    if (OutGfsr)     *OutGfsr     = SmmuRead(Smmu, SMMU_GR0_GFSR);
    if (OutCbFar) {
        ULONGLONG lo = (ULONGLONG)SmmuRead(Smmu, cbBase + CB_FAR_LO);
        ULONGLONG hi = (ULONGLONG)SmmuRead(Smmu, cbBase + CB_FAR_HI);
        *OutCbFar = lo | (hi << 32);
    }
    if (OutCbFsynr0) *OutCbFsynr0 = SmmuRead(Smmu, cbBase + CB_FSYNR0);
}
