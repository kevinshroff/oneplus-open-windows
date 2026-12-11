/* SPDX-License-Identifier: MIT
 * vpu_mft_test.exe — Windows Media Foundation Self-Test Harness for OpenVpuMft.dll
 *
 * Verifies:
 *   1. MFTEnumEx discovery of CLSID_OpenVpuDecoderMft & CLSID_OpenVpuEncoderMft
 *      (with MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_LOCALMFT)
 *   2. IMFTransform activation, MF_TRANSFORM_ASYNC_UNLOCK, ICodecAPI configuration
 *   3. End-to-end Async MFT encode (NV12 -> H264/HEVC) + decode (H264/HEVC -> NV12)
 *      roundtrip through IMFTransform + IMFMediaEventGenerator
 *   4. Ground-truth PSNR-Y & SSIM-Y mathematical verification!
 */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <objbase.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <strmif.h>
#include <codecapi.h>
#include <d3d11.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <vector>

#include "open_vpu_mft.h"

static void GenerateColorBarsNv12(uint8_t *nv12, uint32_t w, uint32_t h, uint32_t frameIdx) {
    static const uint8_t barY[8] = { 235, 210, 170, 145, 106,  81,  41,  16 };
    static const uint8_t barU[8] = { 128,  16, 166,  54, 202,  90, 240, 128 };
    static const uint8_t barV[8] = { 128, 146,  16,  34, 222, 240, 110, 128 };

    uint8_t *yP  = nv12;
    uint8_t *uvP = nv12 + (size_t)w * h;
    uint32_t shift = (frameIdx * 8u) % w;

    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t b = (((x + shift) % w) * 8u) / w;
            yP[(size_t)y * w + x] = barY[b & 7u];
        }
    }
    for (uint32_t y = 0; y < h / 2u; y++) {
        for (uint32_t x = 0; x < w / 2u; x++) {
            uint32_t b = (((x * 2u + shift) % w) * 8u) / w;
            uvP[(size_t)y * w + x * 2u + 0] = barU[b & 7u];
            uvP[(size_t)y * w + x * 2u + 1] = barV[b & 7u];
        }
    }
}

static void ComputePsnrSsimY(const uint8_t *ref, const uint8_t *dec, uint32_t w, uint32_t h,
                             double *outPsnrY, double *outSsimY) {
    double sse = 0.0;
    size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; i++) {
        double d = (double)ref[i] - (double)dec[i];
        sse += d * d;
    }
    double mse = sse / (double)n;
    *outPsnrY = (mse <= 1e-9) ? 99.0 : (10.0 * log10((255.0 * 255.0) / mse));

    const double C1 = 6.5025, C2 = 58.5225;
    double sum = 0.0;
    uint32_t blocks = 0;
    for (uint32_t by = 0; by + 8u <= h; by += 8u) {
        for (uint32_t bx = 0; bx + 8u <= w; bx += 8u) {
            double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
            for (uint32_t y = 0; y < 8u; y++) {
                for (uint32_t x = 0; x < 8u; x++) {
                    double xv = ref[(size_t)(by + y) * w + bx + x];
                    double yv = dec[(size_t)(by + y) * w + bx + x];
                    sx += xv; sy += yv; sxx += xv * xv; syy += yv * yv; sxy += xv * yv;
                }
            }
            double mx = sx / 64.0, my = sy / 64.0;
            double vx = sxx / 64.0 - mx * mx, vy = syy / 64.0 - my * my;
            double cov = sxy / 64.0 - mx * my;
            if (vx < 0) vx = 0;
            if (vy < 0) vy = 0;
            sum += ((2.0 * mx * my + C1) * (2.0 * cov + C2)) / ((mx * mx + my * my + C1) * (vx + vy + C2));
            blocks++;
        }
    }
    *outSsimY = blocks ? (sum / (double)blocks) : 0.0;
}

static HRESULT FindAndActivateMft(const GUID &category, const GUID &targetClsid,
                                  const GUID &inSub, const GUID &outSub,
                                  IMFTransform **ppMft) {
    *ppMft = nullptr;
    MFT_REGISTER_TYPE_INFO inInfo  = { MFMediaType_Video, inSub };
    MFT_REGISTER_TYPE_INFO outInfo = { MFMediaType_Video, outSub };
    IMFActivate **ppAct = nullptr;
    UINT32 count = 0;

    HRESULT hr = MFTEnumEx(category,
                           MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_LOCALMFT,
                           &inInfo, &outInfo, &ppAct, &count);
    if (FAILED(hr)) {
        printf("  MFTEnumEx failed hr=0x%08lX\n", (unsigned long)hr);
        return hr;
    }

    printf("  MFTEnumEx returned %u matching HW/Async MFT(s)\n", count);
    for (UINT32 i = 0; i < count; i++) {
        GUID clsid = GUID_NULL;
        ppAct[i]->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &clsid);
        wchar_t *name = nullptr;
        UINT32 nLen = 0;
        ppAct[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &nLen);
        printf("    [%u] %ls%s\n", i, name ? name : L"(unnamed)",
               (clsid == targetClsid) ? "  <-- OpenVpu MATCH!" : "");
        if (name) CoTaskMemFree(name);

        if (clsid == targetClsid && !*ppMft) {
            hr = ppAct[i]->ActivateObject(IID_IMFTransform, reinterpret_cast<void **>(ppMft));
        }
        ppAct[i]->Release();
    }
    CoTaskMemFree(ppAct);

    return *ppMft ? S_OK : HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

static HRESULT UnlockAsyncMft(IMFTransform *pMft) {
    IMFAttributes *pAttrs = nullptr;
    HRESULT hr = pMft->GetAttributes(&pAttrs);
    if (FAILED(hr) || !pAttrs) return hr;
    UINT32 isAsync = 0;
    pAttrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync);
    if (isAsync) {
        hr = pAttrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
    }
    pAttrs->Release();
    return hr;
}

static HRESULT RunAsyncMftPipeline(IMFTransform *pMft,
                                   const std::vector<std::vector<uint8_t>> &inputs,
                                   std::vector<std::vector<uint8_t>> &outputs) {
    IMFMediaEventGenerator *pGen = nullptr;
    HRESULT hr = pMft->QueryInterface(IID_IMFMediaEventGenerator, reinterpret_cast<void **>(&pGen));
    if (FAILED(hr)) return hr;

    hr = pMft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (SUCCEEDED(hr)) hr = pMft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) { pGen->Release(); return hr; }

    size_t inIdx = 0;
    bool drainSent = false;
    bool done = false;

    while (!done) {
        IMFMediaEvent *pEvt = nullptr;
        hr = pGen->GetEvent(0, &pEvt);
        if (FAILED(hr) || !pEvt) break;

        MediaEventType met = MEUnknown;
        pEvt->GetType(&met);
        pEvt->Release();

        if (met == METransformNeedInput) {
            if (inIdx < inputs.size()) {
                const auto &vec = inputs[inIdx];
                IMFMediaBuffer *pBuf = nullptr;
                IMFSample *pSample = nullptr;
                hr = MFCreateMemoryBuffer((DWORD)vec.size(), &pBuf);
                if (SUCCEEDED(hr)) {
                    BYTE *dst = nullptr;
                    pBuf->Lock(&dst, nullptr, nullptr);
                    memcpy(dst, vec.data(), vec.size());
                    pBuf->Unlock();
                    pBuf->SetCurrentLength((DWORD)vec.size());
                    hr = MFCreateSample(&pSample);
                    if (SUCCEEDED(hr)) {
                        pSample->AddBuffer(pBuf);
                        pSample->SetSampleTime((LONGLONG)inIdx * 333333LL);
                        pSample->SetSampleDuration(333333LL);
                        hr = pMft->ProcessInput(0, pSample, 0);
                        pSample->Release();
                    }
                    pBuf->Release();
                }
                if (FAILED(hr)) {
                    printf("  ProcessInput[%zu] failed hr=0x%08lX\n", inIdx, (unsigned long)hr);
                    break;
                }
                inIdx++;
            } else if (!drainSent) {
                drainSent = true;
                pMft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                pMft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
            }
        } else if (met == METransformHaveOutput) {
            MFT_OUTPUT_DATA_BUFFER odb = {};
            DWORD status = 0;
            hr = pMft->ProcessOutput(0, 1, &odb, &status);
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                IMFMediaType *pNewOut = nullptr;
                if (SUCCEEDED(pMft->GetOutputAvailableType(0, 0, &pNewOut)) && pNewOut) {
                    pMft->SetOutputType(0, pNewOut, 0);
                    pNewOut->Release();
                }
                continue;
            }
            if (SUCCEEDED(hr) && odb.pSample) {
                IMFMediaBuffer *pBuf = nullptr;
                if (SUCCEEDED(odb.pSample->ConvertToContiguousBuffer(&pBuf)) && pBuf) {
                    BYTE *ptr = nullptr;
                    DWORD maxL = 0, curL = 0;
                    if (SUCCEEDED(pBuf->Lock(&ptr, &maxL, &curL)) && curL > 0) {
                        outputs.emplace_back(ptr, ptr + curL);
                        pBuf->Unlock();
                    }
                    pBuf->Release();
                }
                odb.pSample->Release();
            }
            if (odb.pEvents) odb.pEvents->Release();
        } else if (met == METransformDrainComplete) {
            done = true;
        }
    }

    pMft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    pGen->Release();
    return done ? S_OK : (FAILED(hr) ? hr : E_FAIL);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    uint32_t w = 640, h = 360, nFrames = 15;
    bool useHevc = false;
    bool useDirectDll = false;

    for (int i = 1; i < argc; i++) {
        if (_stricmp(argv[i], "--hevc") == 0) useHevc = true;
        else if (_stricmp(argv[i], "--direct") == 0) useDirectDll = true;
        else if (_stricmp(argv[i], "--frames") == 0 && i + 1 < argc) nFrames = (uint32_t)atoi(argv[++i]);
        else if (_stricmp(argv[i], "--width") == 0 && i + 1 < argc)  w = (uint32_t)atoi(argv[++i]);
        else if (_stricmp(argv[i], "--height") == 0 && i + 1 < argc) h = (uint32_t)atoi(argv[++i]);
    }

    printf("=== OpenVpu WMF Async Hardware MFT Self-Test (%ux%u, %u frames, %s) ===\n",
           w, h, nFrames, useHevc ? "HEVC" : "H264");

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) { fprintf(stderr, "CoInitializeEx failed 0x%08lX\n", (unsigned long)hr); return 1; }
    hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) { fprintf(stderr, "MFStartup failed 0x%08lX\n", (unsigned long)hr); CoUninitialize(); return 1; }

    const GUID codecSub = useHevc ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    IMFTransform *pEnc = nullptr, *pDec = nullptr;
    HMODULE hDll = nullptr;

    if (!useDirectDll) {
        printf("[1/4] Enumerating OpenVpuEncoderMft via MFTEnumEx...\n");
        hr = FindAndActivateMft(MFT_CATEGORY_VIDEO_ENCODER, CLSID_OpenVpuEncoderMft, MFVideoFormat_NV12, codecSub, &pEnc);
        printf("[2/4] Enumerating OpenVpuDecoderMft via MFTEnumEx...\n");
        HRESULT hr2 = FindAndActivateMft(MFT_CATEGORY_VIDEO_DECODER, CLSID_OpenVpuDecoderMft, codecSub, MFVideoFormat_NV12, &pDec);
        if (FAILED(hr) || FAILED(hr2)) {
            printf("  Note: MFTEnumEx did not find registered MFTs (run 'regsvr32 OpenVpuMft.dll' first, or pass --direct)\n");
            if (pEnc) { pEnc->Release(); pEnc = nullptr; }
            if (pDec) { pDec->Release(); pDec = nullptr; }
            useDirectDll = true;
        }
    }

    if (useDirectDll) {
        printf("[1/4] Loading OpenVpuMft.dll directly via DllGetClassObject...\n");
        hDll = LoadLibraryA("OpenVpuMft.dll");
        if (!hDll) {
            fprintf(stderr, "ERROR: LoadLibrary(OpenVpuMft.dll) failed (err=%lu)\n", GetLastError());
            MFShutdown(); CoUninitialize();
            return 1;
        }
        typedef HRESULT(STDAPICALLTYPE *PFN_DGC)(REFCLSID, REFIID, LPVOID *);
        auto pDgc = reinterpret_cast<PFN_DGC>(GetProcAddress(hDll, "DllGetClassObject"));
        IClassFactory *cfEnc = nullptr, *cfDec = nullptr;
        if (pDgc && SUCCEEDED(pDgc(CLSID_OpenVpuEncoderMft, IID_IClassFactory, reinterpret_cast<void **>(&cfEnc)))) {
            cfEnc->CreateInstance(nullptr, IID_IMFTransform, reinterpret_cast<void **>(&pEnc));
            cfEnc->Release();
        }
        if (pDgc && SUCCEEDED(pDgc(CLSID_OpenVpuDecoderMft, IID_IClassFactory, reinterpret_cast<void **>(&cfDec)))) {
            cfDec->CreateInstance(nullptr, IID_IMFTransform, reinterpret_cast<void **>(&pDec));
            cfDec->Release();
        }
    }

    if (!pEnc || !pDec) {
        fprintf(stderr, "ERROR: failed to instantiate Encoder (%p) or Decoder (%p)\n", pEnc, pDec);
        if (pEnc) pEnc->Release();
        if (pDec) pDec->Release();
        if (hDll) FreeLibrary(hDll);
        MFShutdown(); CoUninitialize();
        return 1;
    }

    /* Configure Encoder MFT + ICodecAPI */
    UnlockAsyncMft(pEnc);
    ICodecAPI *pApi = nullptr;
    if (SUCCEEDED(pEnc->QueryInterface(__uuidof(ICodecAPI), reinterpret_cast<void **>(&pApi))) && pApi) {
        VARIANT v;
        v.vt = VT_UI4; v.ulVal = 4000000; pApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
        v.vt = VT_UI4; v.ulVal = 30;      pApi->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
        v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE; pApi->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        pApi->Release();
    }

    IMFMediaType *pEncIn = nullptr, *pEncOut = nullptr;
    MFCreateMediaType(&pEncOut);
    pEncOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pEncOut->SetGUID(MF_MT_SUBTYPE, codecSub);
    MFSetAttributeSize(pEncOut, MF_MT_FRAME_SIZE, w, h);
    MFSetAttributeRatio(pEncOut, MF_MT_FRAME_RATE, 30, 1);
    pEncOut->SetUINT32(MF_MT_AVG_BITRATE, 4000000);
    pEncOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

    MFCreateMediaType(&pEncIn);
    pEncIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pEncIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(pEncIn, MF_MT_FRAME_SIZE, w, h);
    MFSetAttributeRatio(pEncIn, MF_MT_FRAME_RATE, 30, 1);
    pEncIn->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

    pEnc->SetOutputType(0, pEncOut, 0);
    pEnc->SetInputType(0, pEncIn, 0);
    pEncOut->Release();
    pEncIn->Release();

    /* Generate synthetic NV12 frames & run Encoder MFT */
    printf("[3/4] Running WMF Async Hardware Encoder (%u frames)...\n", nFrames);
    std::vector<std::vector<uint8_t>> rawFrames(nFrames);
    for (uint32_t i = 0; i < nFrames; i++) {
        rawFrames[i].resize((size_t)w * h * 3u / 2u);
        GenerateColorBarsNv12(rawFrames[i].data(), w, h, i);
    }

    std::vector<std::vector<uint8_t>> encodedAUs;
    hr = RunAsyncMftPipeline(pEnc, rawFrames, encodedAUs);
    size_t totalBytes = 0;
    for (const auto &au : encodedAUs) totalBytes += au.size();
    printf("  Encoded %zu AUs (%zu bytes, hr=0x%08lX)\n", encodedAUs.size(), totalBytes, (unsigned long)hr);
    if (FAILED(hr) || encodedAUs.empty()) {
        fprintf(stderr, "ERROR: Encoder MFT failed or produced 0 AUs (hr=0x%08lX)\n", (unsigned long)hr);
        pEnc->Release();
        pDec->Release();
        if (hDll) FreeLibrary(hDll);
        MFShutdown();
        CoUninitialize();
        return 1;
    }

    /* Configure & Run Decoder MFT */
    printf("[4/4] Running WMF Async Hardware Decoder (%zu AUs)...\n", encodedAUs.size());
    UnlockAsyncMft(pDec);
    IMFMediaType *pDecIn = nullptr, *pDecOut = nullptr;
    MFCreateMediaType(&pDecIn);
    pDecIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pDecIn->SetGUID(MF_MT_SUBTYPE, codecSub);
    MFSetAttributeSize(pDecIn, MF_MT_FRAME_SIZE, w, h);
    MFSetAttributeRatio(pDecIn, MF_MT_FRAME_RATE, 30, 1);

    MFCreateMediaType(&pDecOut);
    pDecOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pDecOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(pDecOut, MF_MT_FRAME_SIZE, w, h);
    MFSetAttributeRatio(pDecOut, MF_MT_FRAME_RATE, 30, 1);

    pDec->SetInputType(0, pDecIn, 0);
    pDec->SetOutputType(0, pDecOut, 0);
    pDecIn->Release();
    pDecOut->Release();

    std::vector<std::vector<uint8_t>> decodedFrames;
    hr = RunAsyncMftPipeline(pDec, encodedAUs, decodedFrames);
    printf("  Decoded %zu frames (hr=0x%08lX)\n", decodedFrames.size(), (unsigned long)hr);

    /* Compute PSNR / SSIM metrics */
    double sumPsnr = 0.0, sumSsim = 0.0;
    size_t compared = (decodedFrames.size() < rawFrames.size()) ? decodedFrames.size() : rawFrames.size();
    for (size_t i = 0; i < compared; i++) {
        if (decodedFrames[i].size() >= (size_t)w * h) {
            double psnr = 0, ssim = 0;
            ComputePsnrSsimY(rawFrames[i].data(), decodedFrames[i].data(), w, h, &psnr, &ssim);
            sumPsnr += psnr;
            sumSsim += ssim;
        }
    }
    double avgPsnr = compared ? (sumPsnr / (double)compared) : 0.0;
    double avgSsim = compared ? (sumSsim / (double)compared) : 0.0;
    bool pass = (compared == nFrames && avgPsnr >= 28.0 && avgSsim >= 0.90);

    printf("WMF_MFT_ROUNDTRIP: %s | frames=%zu/%u | Avg PSNR-Y=%.2f dB | Avg SSIM-Y=%.4f\n",
           pass ? "PASS" : "FAIL", compared, nFrames, avgPsnr, avgSsim);

    IMFShutdown *pSd = nullptr;
    if (SUCCEEDED(pEnc->QueryInterface(IID_IMFShutdown, reinterpret_cast<void **>(&pSd)))) { pSd->Shutdown(); pSd->Release(); }
    if (SUCCEEDED(pDec->QueryInterface(IID_IMFShutdown, reinterpret_cast<void **>(&pSd)))) { pSd->Shutdown(); pSd->Release(); }
    pEnc->Release();
    pDec->Release();
    if (hDll) FreeLibrary(hDll);
    MFShutdown();
    CoUninitialize();
    return pass ? 0 : 1;
}
