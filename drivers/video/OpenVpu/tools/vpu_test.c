/* SPDX-License-Identifier: MIT
 * vpu_test.exe — Standalone SM8550 Iris VPU30 CLI Verifier for OpenVpu.sys
 * Subcommands:
 *   vpu_test.exe status
 *   vpu_test.exe boot [fw_path] [mhz] [--force]
 *   vpu_test.exe decode <in.h264|in.hevc|in.ivf> <h264|hevc|vp9|av1> <out.nv12>
 *   vpu_test.exe encode <width> <height> <frames> <h264|hevc> <out.bin> [--bitrate N] [--no-verify]
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "../include/open_vpu_ioctl.h"

static HANDLE OpenVpuDevice(void) {
    HANDLE h = CreateFileA(OPENVPU_USER_PATH_A, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "ERROR: CreateFile(%s) failed (err=%lu). Is OpenVpu service started?\n",
                OPENVPU_USER_PATH_A, GetLastError());
    }
    return h;
}

static double NowMs(void) {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static void PrintStatus(const VPU_STATUS_INFO *s) {
    printf("=== OpenVpu Status (ABI 0x%08X) ===\n", s->AbiVersion);
    printf("  Booted:            %u  (FwRunning=%u)\n", s->Booted, s->FwRunning);
    printf("  FwVersion:         '%s'\n", s->FwVersion[0] ? s->FwVersion : "(none)");
    printf("  ActiveSessions:    %u\n", s->ActiveSessions);
    printf("  SMMU CB:           %d  (SMR non-pix=0x%08X, pix=0x%08X)\n",
           (int)s->SmmuCbIndex, s->SmmuSmrNonPixel, s->SmmuSmrPixel);
    printf("  SMMU Faults:       CB_FSR=0x%08X  GFSR=0x%08X\n", s->SmmuCbFsr, s->SmmuGfsr);
    printf("  Clocks / GDSCs:    ClockMask=0x%03X  GdscMask=0x%X  PLL0=%u MHz\n",
           s->ClockState, s->GdscState, s->Pll0RateMhz);
    printf("  Iris Regs:         CTRL_STATUS=0x%08X  WRAPPER_INTR=0x%08X\n",
           s->CtrlStatus, s->WrapperIntrStatus);
    printf("  LastBoot:          Step=%u  NTSTATUS=0x%08X\n", s->LastBootStep, (unsigned)s->LastBootError);
    printf("  Stats:             Decoded=%llu  Encoded=%llu  IOVA=%llu B\n",
           (unsigned long long)s->TotalFramesDecoded,
           (unsigned long long)s->TotalFramesEncoded,
           (unsigned long long)s->IovaAllocatedBytes);
}

static uint32_t ParseCodecArg(const char *s, int isEncode) {
    if (_stricmp(s, "h264") == 0 || _stricmp(s, "avc") == 0)
        return isEncode ? VPU_CODEC_ENCODE_H264 : VPU_CODEC_DECODE_H264;
    if (_stricmp(s, "hevc") == 0 || _stricmp(s, "h265") == 0)
        return isEncode ? VPU_CODEC_ENCODE_HEVC : VPU_CODEC_DECODE_HEVC;
    if (!isEncode && _stricmp(s, "vp9") == 0)
        return VPU_CODEC_DECODE_VP9;
    if (!isEncode && _stricmp(s, "av1") == 0)
        return VPU_CODEC_DECODE_AV1;
    return 0;
}

/* ---------------- Synthetic Moving Color-Bar NV12 Generator ---------------- */
static void GenerateSyntheticNv12(uint8_t *nv12, uint32_t w, uint32_t h, uint32_t frameIdx) {
    /* 8 SMPTE-style YUV color bars scrolling horizontally + moving high-contrast box */
    static const uint8_t barY[8] = { 235, 210, 170, 145, 106,  81,  41,  16 };
    static const uint8_t barU[8] = { 128,  16, 166,  54, 202,  90, 240, 128 };
    static const uint8_t barV[8] = { 128, 146,  16,  34, 222, 240, 110, 128 };

    uint8_t *yPlane  = nv12;
    uint8_t *uvPlane = nv12 + (size_t)w * h;
    uint32_t shiftX  = (frameIdx * 8u) % w;
    uint32_t boxX    = (frameIdx * 12u) % (w > 64u ? (w - 64u) : 1u);
    uint32_t boxY    = (frameIdx * 6u)  % (h > 64u ? (h - 64u) : 1u);

    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t sx = (x + shiftX) % w;
            uint32_t b  = (sx * 8u) / w;
            uint8_t  lv = barY[b & 7u];
            /* Subtle vertical gradient in lower quarter */
            if (y >= (h * 3u) / 4u) {
                lv = (uint8_t)(16u + ((x * 219u) / w));
            }
            /* Moving marker square */
            if (x >= boxX && x < boxX + 48u && y >= boxY && y < boxY + 48u) {
                lv = ((x ^ y) & 8u) ? 235u : 24u;
            }
            yPlane[(size_t)y * w + x] = lv;
        }
    }

    for (uint32_t y = 0; y < h / 2u; y++) {
        for (uint32_t x = 0; x < w / 2u; x++) {
            uint32_t px = x * 2u;
            uint32_t py = y * 2u;
            uint32_t sx = (px + shiftX) % w;
            uint32_t b  = (sx * 8u) / w;
            uint8_t u = barU[b & 7u];
            uint8_t v = barV[b & 7u];
            if (py >= (h * 3u) / 4u) {
                u = (uint8_t)(64u + ((frameIdx * 7u + x) & 0x7Fu));
                v = (uint8_t)(64u + ((frameIdx * 5u + y) & 0x7Fu));
            }
            if (px >= boxX && px < boxX + 48u && py >= boxY && py < boxY + 48u) {
                u = 128u; v = 128u;
            }
            uvPlane[(size_t)y * w + x * 2u + 0u] = u;
            uvPlane[(size_t)y * w + x * 2u + 1u] = v;
        }
    }
}

/* ---------------- Unpad Hardware-Aligned NV12 -> Tight WxH NV12 ---------------- */
static void UnpadNv12(const uint8_t *src, const VPU_FRAME_META *m, uint8_t *dst, uint32_t w, uint32_t h) {
    uint32_t sY  = m->StrideY ? m->StrideY : w;
    uint32_t scY = m->ScanlinesY ? m->ScanlinesY : h;
    uint32_t sUV = m->StrideUV ? m->StrideUV : sY;

    for (uint32_t y = 0; y < h; y++) {
        memcpy(dst + (size_t)y * w, src + (size_t)y * sY, w);
    }
    const uint8_t *srcUV = src + (size_t)sY * scY;
    uint8_t *dstUV = dst + (size_t)w * h;
    for (uint32_t y = 0; y < h / 2u; y++) {
        memcpy(dstUV + (size_t)y * w, srcUV + (size_t)y * sUV, w);
    }
}

/* ---------------- PSNR & 8x8 Windowed SSIM Computation ---------------- */
typedef struct {
    double psnrY;
    double psnrU;
    double psnrV;
    double psnrAll;
    double ssimY;
} QualityMetrics;

static double MseToPsnr(double mse) {
    if (mse <= 1e-9) return 99.0;
    return 10.0 * log10((255.0 * 255.0) / mse);
}

static QualityMetrics ComputeQuality(const uint8_t *ref, const uint8_t *dec, uint32_t w, uint32_t h) {
    QualityMetrics q = {0};
    double sseY = 0.0, sseU = 0.0, sseV = 0.0;
    size_t yPixels = (size_t)w * h;
    for (size_t i = 0; i < yPixels; i++) {
        double d = (double)ref[i] - (double)dec[i];
        sseY += d * d;
    }
    const uint8_t *refUV = ref + yPixels;
    const uint8_t *decUV = dec + yPixels;
    size_t uvPairs = ((size_t)w / 2u) * ((size_t)h / 2u);
    for (size_t i = 0; i < uvPairs; i++) {
        double du = (double)refUV[i * 2u]     - (double)decUV[i * 2u];
        double dv = (double)refUV[i * 2u + 1] - (double)decUV[i * 2u + 1];
        sseU += du * du;
        sseV += dv * dv;
    }
    q.psnrY   = MseToPsnr(sseY / (double)yPixels);
    q.psnrU   = MseToPsnr(sseU / (double)uvPairs);
    q.psnrV   = MseToPsnr(sseV / (double)uvPairs);
    q.psnrAll = MseToPsnr((sseY + sseU + sseV) / (double)(yPixels + 2u * uvPairs));

    /* 8x8 non-overlapping windowed SSIM on luma (Wang et al. 2004: C1=(0.01*255)^2, C2=(0.03*255)^2) */
    const double C1 = 6.5025;
    const double C2 = 58.5225;
    double ssimSum = 0.0;
    uint32_t blocks = 0;
    for (uint32_t by = 0; by + 8u <= h; by += 8u) {
        for (uint32_t bx = 0; bx + 8u <= w; bx += 8u) {
            double sx = 0.0, sy = 0.0, sxx = 0.0, syy = 0.0, sxy = 0.0;
            for (uint32_t y = 0; y < 8u; y++) {
                const uint8_t *rp = ref + (size_t)(by + y) * w + bx;
                const uint8_t *dp = dec + (size_t)(by + y) * w + bx;
                for (uint32_t x = 0; x < 8u; x++) {
                    double xv = (double)rp[x];
                    double yv = (double)dp[x];
                    sx += xv; sy += yv;
                    sxx += xv * xv; syy += yv * yv; sxy += xv * yv;
                }
            }
            double mx = sx / 64.0, my = sy / 64.0;
            double vx = (sxx / 64.0) - mx * mx;
            double vy = (syy / 64.0) - my * my;
            double cov = (sxy / 64.0) - mx * my;
            if (vx < 0.0) vx = 0.0;
            if (vy < 0.0) vy = 0.0;
            double num = (2.0 * mx * my + C1) * (2.0 * cov + C2);
            double den = (mx * mx + my * my + C1) * (vx + vy + C2);
            ssimSum += num / den;
            blocks++;
        }
    }
    q.ssimY = blocks ? (ssimSum / (double)blocks) : 0.0;
    return q;
}

/* ---------------- Annex-B & IVF Bitstream Packetizers ---------------- */
typedef struct {
    size_t offset;
    size_t size;
} BitstreamUnit;

static size_t FindStartCode(const uint8_t *buf, size_t len, size_t pos, size_t *scLen) {
    for (size_t i = pos; i + 3u < len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0) {
            if (buf[i + 2] == 1) { *scLen = 3; return i; }
            if (buf[i + 2] == 0 && buf[i + 3] == 1) { *scLen = 4; return i; }
        }
    }
    return len;
}

static int IsVclNal(uint32_t codec, uint8_t hdrByte) {
    if (codec == VPU_CODEC_DECODE_H264) {
        uint8_t t = hdrByte & 0x1Fu;
        return (t >= 1 && t <= 5);
    } else {
        uint8_t t = (hdrByte >> 1) & 0x3Fu;
        return (t <= 31);
    }
}

static int IsFirstSliceOfPic(uint32_t codec, const uint8_t *nal, size_t nalLen) {
    if (codec == VPU_CODEC_DECODE_H264) {
        if (nalLen < 2) return 1;
        /* first_mb_in_slice == 0 => Exp-Golomb code starts with bit '1' (0x80) */
        return (nal[1] & 0x80u) != 0;
    } else {
        if (nalLen < 3) return 1;
        /* HEVC slice_segment_header: first_slice_segment_in_pic_flag is MSB of byte 2 */
        return (nal[2] & 0x80u) != 0;
    }
}

static size_t SplitAnnexBAUs(const uint8_t *buf, size_t len, uint32_t codec, BitstreamUnit **outUnits) {
    size_t cap = 64, count = 0;
    BitstreamUnit *units = (BitstreamUnit *)malloc(cap * sizeof(BitstreamUnit));
    if (!units) return 0;

    size_t scLen = 0;
    size_t pos = FindStartCode(buf, len, 0, &scLen);
    if (pos >= len) { free(units); return 0; }

    size_t auStart = pos;
    int seenVcl = 0;

    while (pos < len) {
        size_t nalStart = pos + scLen;
        size_t nextScLen = 0;
        size_t nextPos = FindStartCode(buf, len, nalStart, &nextScLen);
        size_t nalLen = (nextPos > nalStart) ? (nextPos - nalStart) : 0;

        if (nalLen > 0) {
            int vcl = IsVclNal(codec, buf[nalStart]);
            int newAu = 0;
            if (seenVcl) {
                if (!vcl) {
                    uint8_t t = (codec == VPU_CODEC_DECODE_H264) ? (buf[nalStart] & 0x1Fu) : ((buf[nalStart] >> 1) & 0x3Fu);
                    if ((codec == VPU_CODEC_DECODE_H264 && (t == 6 || t == 7 || t == 8 || t == 9)) ||
                        (codec == VPU_CODEC_DECODE_HEVC && (t == 32 || t == 33 || t == 34 || t == 35 || t == 39))) {
                        newAu = 1;
                    }
                } else if (IsFirstSliceOfPic(codec, buf + nalStart, nalLen)) {
                    newAu = 1;
                }
            }
            if (newAu && pos > auStart) {
                if (count == cap) { cap *= 2; units = (BitstreamUnit *)realloc(units, cap * sizeof(BitstreamUnit)); }
                units[count].offset = auStart;
                units[count].size   = pos - auStart;
                count++;
                auStart = pos;
                seenVcl = 0;
            }
            if (vcl) seenVcl = 1;
        }

        pos = nextPos;
        scLen = nextScLen;
    }

    if (len > auStart) {
        if (count == cap) { cap *= 2; units = (BitstreamUnit *)realloc(units, cap * sizeof(BitstreamUnit)); }
        units[count].offset = auStart;
        units[count].size   = len - auStart;
        count++;
    }

    *outUnits = units;
    return count;
}

static size_t SplitIvfFrames(const uint8_t *buf, size_t len, BitstreamUnit **outUnits, uint32_t *outW, uint32_t *outH) {
    if (len < 32 || memcmp(buf, "DKIF", 4) != 0) return 0;
    if (outW) *outW = *(const uint16_t *)(buf + 12);
    if (outH) *outH = *(const uint16_t *)(buf + 14);

    size_t cap = 64, count = 0;
    BitstreamUnit *units = (BitstreamUnit *)malloc(cap * sizeof(BitstreamUnit));
    size_t pos = 32;
    while (pos + 12 <= len) {
        uint32_t fsz = *(const uint32_t *)(buf + pos);
        pos += 12;
        if (pos + fsz > len) break;
        if (count == cap) { cap *= 2; units = (BitstreamUnit *)realloc(units, cap * sizeof(BitstreamUnit)); }
        units[count].offset = pos;
        units[count].size   = fsz;
        count++;
        pos += fsz;
    }
    *outUnits = units;
    return count;
}

/* ---------------- Subcommand: status ---------------- */
static int CmdStatus(void) {
    HANDLE h = OpenVpuDevice();
    if (h == INVALID_HANDLE_VALUE) return 1;
    VPU_STATUS_INFO st = {0};
    DWORD br = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_VPU_GET_STATUS, NULL, 0, &st, sizeof(st), &br, NULL);
    CloseHandle(h);
    if (!ok) {
        fprintf(stderr, "ERROR: IOCTL_VPU_GET_STATUS failed (err=%lu)\n", GetLastError());
        return 1;
    }
    PrintStatus(&st);
    return 0;
}

/* ---------------- Subcommand: boot ---------------- */
static int CmdBoot(int argc, char **argv) {
    HANDLE h = OpenVpuDevice();
    if (h == INVALID_HANDLE_VALUE) return 1;

    VPU_BOOT_REQ req = {0};
    req.TargetClockMhz = 720;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--force") == 0) {
            req.ForceReboot = 1;
        } else if (argv[i][0] >= '0' && argv[i][0] <= '9') {
            req.TargetClockMhz = (uint32_t)atoi(argv[i]);
        } else {
            MultiByteToWideChar(CP_UTF8, 0, argv[i], -1, req.FirmwarePath, (int)(sizeof(req.FirmwarePath) / sizeof(wchar_t)));
        }
    }

    VPU_STATUS_INFO st = {0};
    DWORD br = 0;
    double t0 = NowMs();
    BOOL ok = DeviceIoControl(h, IOCTL_VPU_BOOT, &req, sizeof(req), &st, sizeof(st), &br, NULL);
    double dt = NowMs() - t0;
    DWORD err = GetLastError();
    if (br < sizeof(st)) {
        DeviceIoControl(h, IOCTL_VPU_GET_STATUS, NULL, 0, &st, sizeof(st), &br, NULL);
    }
    CloseHandle(h);

    PrintStatus(&st);
    if (!ok) {
        fprintf(stderr, "ERROR: IOCTL_VPU_BOOT failed after %.1f ms (err=%lu)\n", dt, err);
        return 1;
    }
    printf("BOOT_OK in %.1f ms!\n", dt);
    return 0;
}

/* ---------------- Subcommand: decode ---------------- */
static int CmdDecode(const char *inPath, const char *codecStr, const char *outPath) {
    uint32_t codec = ParseCodecArg(codecStr, 0);
    if (!codec) {
        fprintf(stderr, "ERROR: unsupported decode codec '%s' (use h264|hevc|vp9|av1)\n", codecStr);
        return 1;
    }

    FILE *fi = fopen(inPath, "rb");
    if (!fi) { fprintf(stderr, "ERROR: cannot open '%s'\n", inPath); return 1; }
    fseek(fi, 0, SEEK_END);
    long flen = ftell(fi);
    fseek(fi, 0, SEEK_SET);
    uint8_t *inBuf = (uint8_t *)malloc((size_t)flen);
    if (!inBuf || fread(inBuf, 1, (size_t)flen, fi) != (size_t)flen) {
        fclose(fi); free(inBuf);
        fprintf(stderr, "ERROR: failed to read '%s'\n", inPath);
        return 1;
    }
    fclose(fi);

    BitstreamUnit *units = NULL;
    uint32_t ivfW = 0, ivfH = 0;
    size_t unitCount = 0;
    if (codec == VPU_CODEC_DECODE_VP9 || codec == VPU_CODEC_DECODE_AV1) {
        unitCount = SplitIvfFrames(inBuf, (size_t)flen, &units, &ivfW, &ivfH);
    } else {
        unitCount = SplitAnnexBAUs(inBuf, (size_t)flen, codec, &units);
    }
    if (unitCount == 0) {
        fprintf(stderr, "ERROR: no bitstream frames/AUs found in '%s'\n", inPath);
        free(inBuf);
        return 1;
    }
    printf("Parsed %zu bitstream access units from '%s' (%ld bytes)\n", unitCount, inPath, flen);

    HANDLE h = OpenVpuDevice();
    if (h == INVALID_HANDLE_VALUE) { free(units); free(inBuf); return 1; }

    VPU_OPEN_SESSION_REQ oreq = {0};
    oreq.Codec       = codec;
    oreq.IsEncode    = 0;
    oreq.Width       = ivfW ? ivfW : 1280;
    oreq.Height      = ivfH ? ivfH : 720;
    oreq.PixelFormat = VPU_PIXFMT_NV12;
    VPU_OPEN_SESSION_RSP orsp = {0};
    DWORD br = 0;
    if (!DeviceIoControl(h, IOCTL_VPU_OPEN_SESSION, &oreq, sizeof(oreq), &orsp, sizeof(orsp), &br, NULL)) {
        fprintf(stderr, "ERROR: IOCTL_VPU_OPEN_SESSION failed (err=%lu)\n", GetLastError());
        CloseHandle(h); free(units); free(inBuf);
        return 1;
    }
    printf("DEC OPEN OK (sid=%u, aligned=%ux%u, inSz=%u, outSz=%u)\n",
           orsp.SessionId, orsp.AlignedWidth, orsp.AlignedHeight, orsp.MinInputBufSize, orsp.MinOutputBufSize);

    FILE *fo = fopen(outPath, "wb");
    if (!fo) {
        fprintf(stderr, "ERROR: cannot open output '%s'\n", outPath);
        CloseHandle(h); free(units); free(inBuf);
        return 1;
    }

    size_t outCap = sizeof(VPU_FRAME_META) + 32u * 1024u * 1024u;
    uint8_t *outBuf = (uint8_t *)malloc(outCap);
    uint8_t *packed = NULL;
    size_t packedSz = 0;

    uint32_t decoded = 0;
    double t0 = NowMs();

    for (size_t i = 0; i < unitCount; i++) {
        VPU_QUEUE_INPUT_REQ qreq = {0};
        qreq.SessionId   = orsp.SessionId;
        qreq.DataSize    = (uint32_t)units[i].size;
        qreq.TimestampNs = (uint64_t)i * 33333333ULL;
        qreq.TimeoutMs   = 5000;
        if (!DeviceIoControl(h, IOCTL_VPU_QUEUE_INPUT, &qreq, sizeof(qreq),
                             inBuf + units[i].offset, (DWORD)units[i].size, &br, NULL)) {
            fprintf(stderr, "ERROR: DEC QUEUE_INPUT[%zu] failed (err=%lu)\n", i, GetLastError());
            break;
        }
        if (i < 5 || (i % 30) == 0) {
            printf("DEC QUEUE[%zu/%zu] OK (%zu B)\n", i, unitCount, units[i].size);
        }

        /* Non-blocking drain of any ready decoded frames */
        for (;;) {
            VPU_DEQUEUE_OUTPUT_REQ dreq = { orsp.SessionId, 0, 0, 0 };
            memset(outBuf, 0, sizeof(VPU_FRAME_META));
            br = 0;
            if (!DeviceIoControl(h, IOCTL_VPU_DEQUEUE_OUTPUT, &dreq, sizeof(dreq), outBuf, (DWORD)outCap, &br, NULL) ||
                br < sizeof(VPU_FRAME_META))
                break;
            VPU_FRAME_META *m = (VPU_FRAME_META *)outBuf;
            if (m->DataSize > 0) {
                uint32_t cw = m->CropWidth ? m->CropWidth : m->Width;
                uint32_t ch = m->CropHeight ? m->CropHeight : m->Height;
                size_t need = (size_t)cw * ch * 3u / 2u;
                if (need > packedSz) { packed = (uint8_t *)realloc(packed, need); packedSz = need; }
                UnpadNv12(outBuf + sizeof(VPU_FRAME_META), m, packed, cw, ch);
                fwrite(packed, 1, need, fo);
                decoded++;
                if (decoded <= 5 || (decoded % 30) == 0) {
                    printf("DEC DEQUEUE[%u] (%ux%u, %u B, flags=0x%x)\n", decoded, cw, ch, m->DataSize, m->Flags);
                }
            }
            if (m->Flags & VPU_BUF_FLAG_EOS) break;
        }
    }

    /* Send DRAIN and collect remaining frames */
    VPU_SESSION_CMD_REQ dcmd = { orsp.SessionId, 5000 };
    BOOL drainOk = DeviceIoControl(h, IOCTL_VPU_DRAIN, &dcmd, sizeof(dcmd), NULL, 0, &br, NULL);
    printf("DEC DRAIN sent (ok=%d, err=%lu)\n", (int)drainOk, drainOk ? 0UL : GetLastError());

    for (;;) {
        VPU_DEQUEUE_OUTPUT_REQ dreq = { orsp.SessionId, 3000, 0, 0 };
        memset(outBuf, 0, sizeof(VPU_FRAME_META));
        br = 0;
        if (!DeviceIoControl(h, IOCTL_VPU_DEQUEUE_OUTPUT, &dreq, sizeof(dreq), outBuf, (DWORD)outCap, &br, NULL)) {
            printf("DEC DRAIN_DEQUEUE stopped (err=%lu)\n", GetLastError());
            break;
        }
        if (br < sizeof(VPU_FRAME_META)) {
            printf("DEC DRAIN_DEQUEUE short read (%lu B)\n", br);
            break;
        }
        VPU_FRAME_META *m = (VPU_FRAME_META *)outBuf;
        if (m->DataSize > 0) {
            uint32_t cw = m->CropWidth ? m->CropWidth : m->Width;
            uint32_t ch = m->CropHeight ? m->CropHeight : m->Height;
            size_t need = (size_t)cw * ch * 3u / 2u;
            if (need > packedSz) { packed = (uint8_t *)realloc(packed, need); packedSz = need; }
            UnpadNv12(outBuf + sizeof(VPU_FRAME_META), m, packed, cw, ch);
            fwrite(packed, 1, need, fo);
            decoded++;
            if (decoded <= 5 || (decoded % 30) == 0) {
                printf("DEC DEQUEUE[%u] (%ux%u, %u B, flags=0x%x)\n", decoded, cw, ch, m->DataSize, m->Flags);
            }
        }
        if (m->Flags & VPU_BUF_FLAG_EOS) {
            printf("DEC EOS received\n");
            break;
        }
    }

    double dt = NowMs() - t0;
    DeviceIoControl(h, IOCTL_VPU_CLOSE_SESSION, &dcmd, sizeof(dcmd), NULL, 0, &br, NULL);
    CloseHandle(h);
    fclose(fo);
    free(packed); free(outBuf); free(units); free(inBuf);

    printf("DECODE_DONE: %u frames in %.1f ms (%.1f fps) -> '%s'\n",
           decoded, dt, dt > 0 ? (decoded * 1000.0 / dt) : 0.0, outPath);
    return (decoded > 0) ? 0 : 1;
}

/* ---------------- Subcommand: encode (+ self-verify roundtrip decode + PSNR/SSIM!) ---------------- */
static int CmdEncode(int argc, char **argv) {
    uint32_t w       = (uint32_t)atoi(argv[2]);
    uint32_t h       = (uint32_t)atoi(argv[3]);
    uint32_t nFrames = (uint32_t)atoi(argv[4]);
    const char *cStr = argv[5];
    const char *outP = argv[6];
    uint32_t bitrate = 4000000;
    int doVerify     = 1;

    for (int i = 7; i < argc; i++) {
        if (strcmp(argv[i], "--no-verify") == 0) doVerify = 0;
        else if (strcmp(argv[i], "--bitrate") == 0 && i + 1 < argc) bitrate = (uint32_t)atoi(argv[++i]);
    }

    uint32_t encCodec = ParseCodecArg(cStr, 1);
    uint32_t decCodec = ParseCodecArg(cStr, 0);
    if (!encCodec || w < 128 || h < 128 || (w & 1) || (h & 1) || nFrames == 0) {
        fprintf(stderr, "ERROR: invalid encode args (%ux%u, %u frames, codec='%s')\n", w, h, nFrames, cStr);
        return 1;
    }

    HANDLE dev = OpenVpuDevice();
    if (dev == INVALID_HANDLE_VALUE) return 1;

    /* 1. Hardware Encode synthetic moving color-bar NV12 frames */
    VPU_OPEN_SESSION_REQ oreq = {0};
    oreq.Codec           = encCodec;
    oreq.IsEncode        = 1;
    oreq.Width           = w;
    oreq.Height          = h;
    oreq.Bitrate         = bitrate;
    oreq.FpsNum          = 30;
    oreq.FpsDen          = 1;
    oreq.GopLength       = 30;
    oreq.RateControlMode = VPU_RC_VBR_CFR;
    oreq.PixelFormat     = VPU_PIXFMT_NV12;
    oreq.Profile         = 0xFFFFFFFFu;
    oreq.Level           = 0xFFFFFFFFu;
    oreq.PrependSpsPps   = 1;

    VPU_OPEN_SESSION_RSP orsp = {0};
    DWORD br = 0;
    if (!DeviceIoControl(dev, IOCTL_VPU_OPEN_SESSION, &oreq, sizeof(oreq), &orsp, sizeof(orsp), &br, NULL)) {
        fprintf(stderr, "ERROR: Encode OPEN_SESSION failed (err=%lu)\n", GetLastError());
        CloseHandle(dev);
        return 1;
    }
    printf("OPEN OK (enc sid=%u, %ux%u aligned=%ux%u, inSz=%u, outSz=%u)\n",
           orsp.SessionId, w, h, orsp.AlignedWidth, orsp.AlignedHeight,
           orsp.MinInputBufSize, orsp.MinOutputBufSize);

    size_t nv12Size = (size_t)w * h * 3u / 2u;
    uint8_t *srcFrame = (uint8_t *)malloc(nv12Size);
    size_t outCap = sizeof(VPU_FRAME_META) + 4u * 1024u * 1024u;
    uint8_t *outBuf = (uint8_t *)malloc(outCap);

    /* Store encoded AUs in memory for roundtrip decode + write to output file */
    uint8_t **encAUs = (uint8_t **)calloc(nFrames + 8u, sizeof(uint8_t *));
    uint32_t *encLens = (uint32_t *)calloc(nFrames + 8u, sizeof(uint32_t));
    uint32_t encCount = 0;
    size_t totalEncBytes = 0;

    FILE *fo = fopen(outP, "wb");
    if (!fo) {
        fprintf(stderr, "ERROR: cannot create '%s'\n", outP);
        CloseHandle(dev);
        return 1;
    }

    double tEnc0 = NowMs();
    for (uint32_t f = 0; f < nFrames; f++) {
        GenerateSyntheticNv12(srcFrame, w, h, f);

        VPU_QUEUE_INPUT_REQ qreq = {0};
        qreq.SessionId       = orsp.SessionId;
        qreq.DataSize        = (uint32_t)nv12Size;
        qreq.TimestampNs     = (uint64_t)f * 33333333ULL;
        qreq.TimeoutMs       = 5000;
        qreq.InputStrideY    = w;
        qreq.InputScanlinesY = h;
        if (!DeviceIoControl(dev, IOCTL_VPU_QUEUE_INPUT, &qreq, sizeof(qreq), srcFrame, (DWORD)nv12Size, &br, NULL)) {
            fprintf(stderr, "ERROR: Encode QUEUE_INPUT[%u] failed (err=%lu)\n", f, GetLastError());
            break;
        }
        if (f < 5 || (f % 10) == 0 || f + 1 == nFrames) {
            printf("QUEUE[%u/%u] OK (%zu B)\n", f, nFrames, nv12Size);
        }

        for (;;) {
            VPU_DEQUEUE_OUTPUT_REQ dreq = { orsp.SessionId, 0, 0, 0 };
            memset(outBuf, 0, sizeof(VPU_FRAME_META));
            br = 0;
            if (!DeviceIoControl(dev, IOCTL_VPU_DEQUEUE_OUTPUT, &dreq, sizeof(dreq), outBuf, (DWORD)outCap, &br, NULL) ||
                br < sizeof(VPU_FRAME_META))
                break;
            VPU_FRAME_META *m = (VPU_FRAME_META *)outBuf;
            if (m->DataSize > 0 && encCount < nFrames + 8u) {
                encAUs[encCount]  = (uint8_t *)malloc(m->DataSize);
                encLens[encCount] = m->DataSize;
                memcpy(encAUs[encCount], outBuf + sizeof(VPU_FRAME_META), m->DataSize);
                fwrite(encAUs[encCount], 1, m->DataSize, fo);
                totalEncBytes += m->DataSize;
                encCount++;
                if (encCount <= 5 || (encCount % 10) == 0 || encCount == nFrames) {
                    printf("DEQUEUE[%u] (%u B, flags=0x%x, pic=%u)\n", encCount, m->DataSize, m->Flags, m->PictureType);
                }
            }
            if (m->Flags & VPU_BUF_FLAG_EOS) break;
        }
    }

    VPU_SESSION_CMD_REQ scmd = { orsp.SessionId, 5000 };
    BOOL drainOk = DeviceIoControl(dev, IOCTL_VPU_DRAIN, &scmd, sizeof(scmd), NULL, 0, &br, NULL);
    printf("DRAIN sent (ok=%d, err=%lu)\n", (int)drainOk, drainOk ? 0UL : GetLastError());

    for (;;) {
        VPU_DEQUEUE_OUTPUT_REQ dreq = { orsp.SessionId, 3000, 0, 0 };
        memset(outBuf, 0, sizeof(VPU_FRAME_META));
        br = 0;
        if (!DeviceIoControl(dev, IOCTL_VPU_DEQUEUE_OUTPUT, &dreq, sizeof(dreq), outBuf, (DWORD)outCap, &br, NULL)) {
            printf("DRAIN_DEQUEUE stopped (err=%lu)\n", GetLastError());
            break;
        }
        if (br < sizeof(VPU_FRAME_META)) {
            printf("DRAIN_DEQUEUE short read (%lu B)\n", br);
            break;
        }
        VPU_FRAME_META *m = (VPU_FRAME_META *)outBuf;
        if (m->DataSize > 0 && encCount < nFrames + 8u) {
            encAUs[encCount]  = (uint8_t *)malloc(m->DataSize);
            encLens[encCount] = m->DataSize;
            memcpy(encAUs[encCount], outBuf + sizeof(VPU_FRAME_META), m->DataSize);
            fwrite(encAUs[encCount], 1, m->DataSize, fo);
            totalEncBytes += m->DataSize;
            encCount++;
            printf("DEQUEUE[%u] (%u B, flags=0x%x, pic=%u)\n", encCount, m->DataSize, m->Flags, m->PictureType);
        }
        if (m->Flags & VPU_BUF_FLAG_EOS) {
            printf("EOS received\n");
            break;
        }
    }

    double tEncMs = NowMs() - tEnc0;
    DeviceIoControl(dev, IOCTL_VPU_CLOSE_SESSION, &scmd, sizeof(scmd), NULL, 0, &br, NULL);
    printf("CLOSE OK (enc sid=%u)\n", orsp.SessionId);
    fclose(fo);

    printf("ENCODE_DONE: %u/%u frames (%zu bytes, %.1f kbps) in %.1f ms (%.1f fps) -> '%s'\n",
           encCount, nFrames, totalEncBytes,
           nFrames ? ((double)totalEncBytes * 8.0 * 30.0 / (double)nFrames / 1000.0) : 0.0,
           tEncMs, tEncMs > 0 ? (encCount * 1000.0 / tEncMs) : 0.0, outP);

    int rc = (encCount >= nFrames) ? 0 : 1;

    /* 2. Hardware Decode roundtrip & PSNR / SSIM verification against ground truth */
    if (doVerify && encCount > 0) {
        VPU_OPEN_SESSION_REQ dreqOpen = {0};
        dreqOpen.Codec       = decCodec;
        dreqOpen.IsEncode    = 0;
        dreqOpen.Width       = w;
        dreqOpen.Height      = h;
        dreqOpen.PixelFormat = VPU_PIXFMT_NV12;
        VPU_OPEN_SESSION_RSP drsp = {0};
        if (!DeviceIoControl(dev, IOCTL_VPU_OPEN_SESSION, &dreqOpen, sizeof(dreqOpen), &drsp, sizeof(drsp), &br, NULL)) {
            fprintf(stderr, "ERROR: Roundtrip Decode OPEN_SESSION failed (err=%lu)\n", GetLastError());
            rc = 1;
        } else {
            size_t decCap = sizeof(VPU_FRAME_META) + 16u * 1024u * 1024u;
            uint8_t *decBuf = (uint8_t *)malloc(decCap);
            uint8_t *unpadded = (uint8_t *)malloc(nv12Size);

            uint32_t decIdx = 0;
            double sumPsnrY = 0.0, sumPsnrAll = 0.0, sumSsimY = 0.0;
            double minPsnrY = 999.0, minSsimY = 1.0;
            double tDec0 = NowMs();

            printf("VERIFY DEC OPEN OK (sid=%u)\n", drsp.SessionId);
            for (uint32_t i = 0; i < encCount; i++) {
                VPU_QUEUE_INPUT_REQ qin = {0};
                qin.SessionId   = drsp.SessionId;
                qin.DataSize    = encLens[i];
                qin.TimestampNs = (uint64_t)i * 33333333ULL;
                qin.TimeoutMs   = 5000;
                if (!DeviceIoControl(dev, IOCTL_VPU_QUEUE_INPUT, &qin, sizeof(qin), encAUs[i], encLens[i], &br, NULL)) {
                    fprintf(stderr, "ERROR: Roundtrip Decode QUEUE_INPUT[%u] failed (err=%lu)\n", i, GetLastError());
                    break;
                }

                for (;;) {
                    VPU_DEQUEUE_OUTPUT_REQ dq = { drsp.SessionId, 0, 0, 0 };
                    memset(decBuf, 0, sizeof(VPU_FRAME_META));
                    br = 0;
                    if (!DeviceIoControl(dev, IOCTL_VPU_DEQUEUE_OUTPUT, &dq, sizeof(dq), decBuf, (DWORD)decCap, &br, NULL) ||
                        br < sizeof(VPU_FRAME_META))
                        break;
                    VPU_FRAME_META *m = (VPU_FRAME_META *)decBuf;
                    if (m->DataSize > 0 && decIdx < nFrames) {
                        GenerateSyntheticNv12(srcFrame, w, h, decIdx);
                        UnpadNv12(decBuf + sizeof(VPU_FRAME_META), m, unpadded, w, h);
                        QualityMetrics qm = ComputeQuality(srcFrame, unpadded, w, h);
                        sumPsnrY += qm.psnrY; sumPsnrAll += qm.psnrAll; sumSsimY += qm.ssimY;
                        if (qm.psnrY < minPsnrY) minPsnrY = qm.psnrY;
                        if (qm.ssimY < minSsimY) minSsimY = qm.ssimY;
                        decIdx++;
                    }
                    if (m->Flags & VPU_BUF_FLAG_EOS) break;
                }
            }

            VPU_SESSION_CMD_REQ dcmd = { drsp.SessionId, 5000 };
            DeviceIoControl(dev, IOCTL_VPU_DRAIN, &dcmd, sizeof(dcmd), NULL, 0, &br, NULL);

            for (;;) {
                VPU_DEQUEUE_OUTPUT_REQ dq = { drsp.SessionId, 3000, 0, 0 };
                memset(decBuf, 0, sizeof(VPU_FRAME_META));
                br = 0;
                if (!DeviceIoControl(dev, IOCTL_VPU_DEQUEUE_OUTPUT, &dq, sizeof(dq), decBuf, (DWORD)decCap, &br, NULL)) {
                    printf("VERIFY DEC DRAIN_DEQUEUE stopped (err=%lu)\n", GetLastError());
                    break;
                }
                if (br < sizeof(VPU_FRAME_META)) break;
                VPU_FRAME_META *m = (VPU_FRAME_META *)decBuf;
                if (m->DataSize > 0 && decIdx < nFrames) {
                    GenerateSyntheticNv12(srcFrame, w, h, decIdx);
                    UnpadNv12(decBuf + sizeof(VPU_FRAME_META), m, unpadded, w, h);
                    QualityMetrics qm = ComputeQuality(srcFrame, unpadded, w, h);
                    sumPsnrY += qm.psnrY; sumPsnrAll += qm.psnrAll; sumSsimY += qm.ssimY;
                    if (qm.psnrY < minPsnrY) minPsnrY = qm.psnrY;
                    if (qm.ssimY < minSsimY) minSsimY = qm.ssimY;
                    decIdx++;
                }
                if (m->Flags & VPU_BUF_FLAG_EOS) break;
            }

            double tDecMs = NowMs() - tDec0;
            DeviceIoControl(dev, IOCTL_VPU_CLOSE_SESSION, &dcmd, sizeof(dcmd), NULL, 0, &br, NULL);

            double avgPsnrY   = decIdx ? (sumPsnrY / decIdx) : 0.0;
            double avgPsnrAll = decIdx ? (sumPsnrAll / decIdx) : 0.0;
            double avgSsimY   = decIdx ? (sumSsimY / decIdx) : 0.0;
            int pass = (decIdx == nFrames && avgPsnrY >= 28.0 && avgSsimY >= 0.90);

            printf("ROUNDTRIP_VERIFY: %s | decoded=%u/%u in %.1f ms (%.1f fps)\n",
                   pass ? "PASS" : "FAIL", decIdx, nFrames, tDecMs,
                   tDecMs > 0 ? (decIdx * 1000.0 / tDecMs) : 0.0);
            printf("  Avg PSNR-Y=%.2f dB (min=%.2f dB)  Avg PSNR-YUV=%.2f dB  Avg SSIM-Y=%.4f (min=%.4f)\n",
                   avgPsnrY, minPsnrY, avgPsnrAll, avgSsimY, minSsimY);

            if (!pass) rc = 1;
            free(unpadded);
            free(decBuf);
        }
    }

    for (uint32_t i = 0; i < encCount; i++) free(encAUs[i]);
    free(encAUs); free(encLens); free(outBuf); free(srcFrame);
    CloseHandle(dev);
    return rc;
}

static void Usage(void) {
    printf("OpenVpu CLI Verifier (SM8550 Iris VPU30)\n");
    printf("Usage:\n");
    printf("  vpu_test.exe status\n");
    printf("  vpu_test.exe boot [fw_path] [mhz] [--force]\n");
    printf("  vpu_test.exe decode <in.h264|in.hevc|in.ivf> <h264|hevc|vp9|av1> <out.nv12>\n");
    printf("  vpu_test.exe encode <width> <height> <frames> <h264|hevc> <out.h264|out.hevc> [--bitrate bps] [--no-verify]\n");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (argc < 2) { Usage(); return 2; }
    if (strcmp(argv[1], "status") == 0) return CmdStatus();
    if (strcmp(argv[1], "boot") == 0)   return CmdBoot(argc, argv);
    if (strcmp(argv[1], "decode") == 0 && argc >= 5) return CmdDecode(argv[2], argv[3], argv[4]);
    if (strcmp(argv[1], "encode") == 0 && argc >= 7) return CmdEncode(argc, argv);
    Usage();
    return 2;
}
