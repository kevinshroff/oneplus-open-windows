/* SPDX-License-Identifier: MIT
 * OpenVpuMft.dll — Windows Media Foundation Async Hardware MFT (Decoder & Encoder)
 * Target: OnePlus Open (SM8550 Qualcomm Iris VPU30, Windows 11 ARM64)
 *
 * Implements:
 *   - CLSID_OpenVpuDecoderMft (MFT_CATEGORY_VIDEO_DECODER): H264/HEVC/VP90/AV01 -> NV12 / P010
 *   - CLSID_OpenVpuEncoderMft (MFT_CATEGORY_VIDEO_ENCODER): NV12 -> H264 / HEVC
 *   - IMFTransform + IMFMediaEventGenerator + IMFShutdown + ICodecAPI
 *   - MFT_MESSAGE_SET_D3D_MANAGER (IMFDXGIDeviceManager -> D3D11 NV12 texture output & input readback)
 *     with automatic CPU IMFMediaBuffer fallback
 *   - COM InprocServer32 + MFTRegister / MFTUnregister in DllRegisterServer / DllUnregisterServer
 */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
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
#include <dxgi.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../include/open_vpu_ioctl.h"
#include "open_vpu_mft.h"

/* ---------------- Global Module State ---------------- */
static HMODULE g_hModule   = nullptr;
static LONG    g_cObjects  = 0;
static LONG    g_cLocks    = 0;

static void ModuleAddRef()  { InterlockedIncrement(&g_cObjects); }
static void ModuleRelease() { InterlockedDecrement(&g_cObjects); }

/* ---------------- Simple Bounded Sample FIFO ---------------- */
static const uint32_t kMaxPendingSamples = 64;

/* Concurrent overlapped IOCTL helper so ProcessInput, ProcessMessage(DRAIN), and
 * OutputWorkerLoop never serialize behind each other on Windows FILE_OBJECT->Lock! */
static BOOL VpuIoctlOverlapped(HANDLE hDev, DWORD code,
                               LPVOID inBuf, DWORD inLen,
                               LPVOID outBuf, DWORD outLen,
                               DWORD *outBytes, HANDLE hReusableEvt = nullptr) {
    OVERLAPPED ov = {};
    HANDLE hEvt = hReusableEvt;
    bool ownEvt = false;
    if (!hEvt) {
        hEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hEvt) return FALSE;
        ownEvt = true;
    } else {
        ResetEvent(hEvt);
    }
    ov.hEvent = hEvt;

    DWORD br = 0;
    BOOL ok = DeviceIoControl(hDev, code, inBuf, inLen, outBuf, outLen, &br, &ov);
    if (!ok) {
        DWORD err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            ok = GetOverlappedResult(hDev, &ov, &br, TRUE);
            if (!ok) err = GetLastError();
        }
        if (!ok) {
            if (ownEvt) CloseHandle(hEvt);
            if (outBytes) *outBytes = br;
            SetLastError(err);
            return FALSE;
        }
    }
    if (ownEvt) CloseHandle(hEvt);
    if (outBytes) *outBytes = br;
    return TRUE;
}

struct SampleQueue {
    IMFSample *items[kMaxPendingSamples];
    uint32_t   head;
    uint32_t   tail;
    uint32_t   count;

    SampleQueue() : head(0), tail(0), count(0) { memset(items, 0, sizeof(items)); }
    ~SampleQueue() { Clear(); }

    bool Push(IMFSample *s) {
        if (count >= kMaxPendingSamples || !s) return false;
        s->AddRef();
        items[tail] = s;
        tail = (tail + 1u) % kMaxPendingSamples;
        count++;
        return true;
    }

    IMFSample *Pop() {
        if (count == 0) return nullptr;
        IMFSample *s = items[head];
        items[head] = nullptr;
        head = (head + 1u) % kMaxPendingSamples;
        count--;
        return s;
    }

    void Clear() {
        while (count > 0) {
            IMFSample *s = Pop();
            if (s) s->Release();
        }
    }
};

/* ---------------- OpenVpuMft Implementation (Decoder & Encoder) ---------------- */
class OpenVpuMft final
    : public IMFTransform
    , public IMFMediaEventGenerator
    , public IMFShutdown
    , public ICodecAPI
{
public:
    explicit OpenVpuMft(bool isEncode)
        : m_refCount(1)
        , m_isEncode(isEncode)
        , m_shutdown(false)
        , m_streaming(false)
        , m_draining(false)
        , m_eosNotified(false)
        , m_stopWorker(0)
        , m_pAttrs(nullptr)
        , m_pEventQueue(nullptr)
        , m_pInputType(nullptr)
        , m_pOutputType(nullptr)
        , m_pDxgiManager(nullptr)
        , m_hDxgiDevice(nullptr)
        , m_hVpu(INVALID_HANDLE_VALUE)
        , m_sessionId(0)
        , m_workerThread(nullptr)
        , m_codec(isEncode ? VPU_CODEC_ENCODE_H264 : VPU_CODEC_DECODE_H264)
        , m_width(1280)
        , m_height(720)
        , m_fpsNum(30)
        , m_fpsDen(1)
        , m_bitrate(4000000)
        , m_peakBitrate(6000000)
        , m_gopLength(60)
        , m_rcMode(VPU_RC_VBR_CFR)
        , m_lowLatency(0)
        , m_qpMin(0)
        , m_qpMax(0)
        , m_pixelFormat(VPU_PIXFMT_NV12)
        , m_strideY(1280)
        , m_scanlinesY(736)
        , m_pendingNeedInput(0)
        , m_fmtChanged(false)
        , m_ioBuf(nullptr)
        , m_ioBufCap(0)
    {
        ModuleAddRef();
        InitializeCriticalSection(&m_cs);
    }

    HRESULT Init() {
        HRESULT hr = MFCreateAttributes(&m_pAttrs, 8);
        if (FAILED(hr)) return hr;
        m_pAttrs->SetUINT32(MF_TRANSFORM_ASYNC, TRUE);
        m_pAttrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, FALSE);
        m_pAttrs->SetUINT32(MF_SA_D3D11_AWARE, TRUE);
        m_pAttrs->SetUINT32(MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE, TRUE);
        m_pAttrs->SetString(MFT_ENUM_HARDWARE_URL_Attribute, L"OpenVpu_SM8550_Iris_VPU30");
        m_pAttrs->SetString(MFT_FRIENDLY_NAME_Attribute,
                            m_isEncode ? L"OpenVpu SM8550 Iris VPU30 Hardware Encoder"
                                       : L"OpenVpu SM8550 Iris VPU30 Hardware Decoder");

        hr = MFCreateEventQueue(&m_pEventQueue);
        if (FAILED(hr)) return hr;

        m_ioBufCap = sizeof(VPU_FRAME_META) + 16u * 1024u * 1024u;
        m_ioBuf = (uint8_t *)malloc(m_ioBufCap);
        if (!m_ioBuf) return E_OUTOFMEMORY;

        return S_OK;
    }

    /* -------- IUnknown -------- */
    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IMFTransform) {
            *ppv = static_cast<IMFTransform *>(this);
        } else if (riid == IID_IMFMediaEventGenerator) {
            *ppv = static_cast<IMFMediaEventGenerator *>(this);
        } else if (riid == IID_IMFShutdown) {
            *ppv = static_cast<IMFShutdown *>(this);
        } else if (riid == __uuidof(ICodecAPI)) {
            *ppv = static_cast<ICodecAPI *>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return (ULONG)InterlockedIncrement(&m_refCount);
    }

    STDMETHODIMP_(ULONG) Release() override {
        ULONG c = (ULONG)InterlockedDecrement(&m_refCount);
        if (c == 0) delete this;
        return c;
    }

    /* -------- IMFTransform: Stream & Attribute Discovery -------- */
    STDMETHODIMP GetStreamLimits(DWORD *pdwInputMinimum, DWORD *pdwInputMaximum,
                                 DWORD *pdwOutputMinimum, DWORD *pdwOutputMaximum) override {
        if (!pdwInputMinimum || !pdwInputMaximum || !pdwOutputMinimum || !pdwOutputMaximum) return E_POINTER;
        *pdwInputMinimum = *pdwInputMaximum = 1;
        *pdwOutputMinimum = *pdwOutputMaximum = 1;
        return S_OK;
    }

    STDMETHODIMP GetStreamCount(DWORD *pcInputStreams, DWORD *pcOutputStreams) override {
        if (!pcInputStreams || !pcOutputStreams) return E_POINTER;
        *pcInputStreams = 1;
        *pcOutputStreams = 1;
        return S_OK;
    }

    STDMETHODIMP GetStreamIDs(DWORD, DWORD *, DWORD, DWORD *) override { return E_NOTIMPL; }

    STDMETHODIMP GetInputStreamInfo(DWORD dwInputStreamID, MFT_INPUT_STREAM_INFO *pInfo) override {
        if (dwInputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!pInfo) return E_POINTER;
        EnterCriticalSection(&m_cs);
        memset(pInfo, 0, sizeof(*pInfo));
        pInfo->dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES | MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER;
        pInfo->cbSize  = m_isEncode ? (m_width * m_height * 3u / 2u) : 4096u;
        LeaveCriticalSection(&m_cs);
        return S_OK;
    }

    STDMETHODIMP GetOutputStreamInfo(DWORD dwOutputStreamID, MFT_OUTPUT_STREAM_INFO *pInfo) override {
        if (dwOutputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!pInfo) return E_POINTER;
        EnterCriticalSection(&m_cs);
        memset(pInfo, 0, sizeof(*pInfo));
        pInfo->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES | MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER |
                         MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
        pInfo->cbSize  = m_isEncode ? (1024u * 1024u) : (m_width * m_height * 3u / 2u);
        LeaveCriticalSection(&m_cs);
        return S_OK;
    }

    STDMETHODIMP GetAttributes(IMFAttributes **ppAttributes) override {
        if (!ppAttributes) return E_POINTER;
        *ppAttributes = m_pAttrs;
        if (m_pAttrs) m_pAttrs->AddRef();
        return S_OK;
    }

    STDMETHODIMP GetInputStreamAttributes(DWORD dwInputStreamID, IMFAttributes **ppAttributes) override {
        if (dwInputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!ppAttributes) return E_POINTER;
        return MFCreateAttributes(ppAttributes, 2);
    }

    STDMETHODIMP GetOutputStreamAttributes(DWORD dwOutputStreamID, IMFAttributes **ppAttributes) override {
        if (dwOutputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!ppAttributes) return E_POINTER;
        HRESULT hr = MFCreateAttributes(ppAttributes, 4);
        if (SUCCEEDED(hr)) {
            (*ppAttributes)->SetUINT32(MF_SA_D3D11_AWARE, TRUE);
        }
        return hr;
    }

    STDMETHODIMP DeleteInputStream(DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP AddInputStreams(DWORD, DWORD *) override { return E_NOTIMPL; }

    /* -------- IMFTransform: Media Type Negotiation -------- */
    STDMETHODIMP GetInputAvailableType(DWORD dwInputStreamID, DWORD dwTypeIndex, IMFMediaType **ppType) override {
        if (dwInputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!ppType) return E_POINTER;
        *ppType = nullptr;

        GUID sub = GUID_NULL;
        if (!m_isEncode) {
            static const GUID kDecIn[] = {
                MFVideoFormat_H264, MFVideoFormat_HEVC, MFVideoFormat_VP90, OPENVPU_MFVideoFormat_AV01
            };
            if (dwTypeIndex >= 4) return MF_E_NO_MORE_TYPES;
            sub = kDecIn[dwTypeIndex];
        } else {
            if (dwTypeIndex >= 1) return MF_E_NO_MORE_TYPES;
            sub = MFVideoFormat_NV12;
        }

        IMFMediaType *mt = nullptr;
        HRESULT hr = MFCreateMediaType(&mt);
        if (FAILED(hr)) return hr;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, sub);
        *ppType = mt;
        return S_OK;
    }

    STDMETHODIMP GetOutputAvailableType(DWORD dwOutputStreamID, DWORD dwTypeIndex, IMFMediaType **ppType) override {
        if (dwOutputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!ppType) return E_POINTER;
        *ppType = nullptr;

        EnterCriticalSection(&m_cs);
        GUID sub = GUID_NULL;
        if (!m_isEncode) {
            if (dwTypeIndex == 0) sub = (m_pixelFormat == VPU_PIXFMT_P010) ? MFVideoFormat_P010 : MFVideoFormat_NV12;
            else if (dwTypeIndex == 1) sub = (m_pixelFormat == VPU_PIXFMT_P010) ? MFVideoFormat_NV12 : MFVideoFormat_P010;
            else { LeaveCriticalSection(&m_cs); return MF_E_NO_MORE_TYPES; }
        } else {
            static const GUID kEncOut[] = { MFVideoFormat_H264, MFVideoFormat_HEVC };
            if (dwTypeIndex >= 2) { LeaveCriticalSection(&m_cs); return MF_E_NO_MORE_TYPES; }
            sub = kEncOut[dwTypeIndex];
        }

        uint32_t w = m_width, h = m_height, fn = m_fpsNum, fd = m_fpsDen;
        LeaveCriticalSection(&m_cs);

        IMFMediaType *mt = nullptr;
        HRESULT hr = MFCreateMediaType(&mt);
        if (FAILED(hr)) return hr;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, sub);
        MFSetAttributeSize(mt, MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(mt, MF_MT_FRAME_RATE, fn, fd);
        mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (!m_isEncode) {
            UINT32 stride = (sub == MFVideoFormat_P010) ? (w * 2u) : w;
            mt->SetUINT32(MF_MT_DEFAULT_STRIDE, stride);
            mt->SetUINT32(MF_MT_SAMPLE_SIZE, (sub == MFVideoFormat_P010) ? (w * h * 3u) : (w * h * 3u / 2u));
        }
        *ppType = mt;
        return S_OK;
    }

    STDMETHODIMP SetInputType(DWORD dwInputStreamID, IMFMediaType *pType, DWORD dwFlags) override {
        if (dwInputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (m_shutdown) return MF_E_SHUTDOWN;

        EnterCriticalSection(&m_cs);
        if (!pType) {
            if (!(dwFlags & MFT_SET_TYPE_TEST_ONLY)) {
                if (m_pInputType) { m_pInputType->Release(); m_pInputType = nullptr; }
            }
            LeaveCriticalSection(&m_cs);
            return S_OK;
        }

        GUID major = GUID_NULL, sub = GUID_NULL;
        if (FAILED(pType->GetGUID(MF_MT_MAJOR_TYPE, &major)) || major != MFMediaType_Video ||
            FAILED(pType->GetGUID(MF_MT_SUBTYPE, &sub))) {
            LeaveCriticalSection(&m_cs);
            return MF_E_INVALIDMEDIATYPE;
        }

        uint32_t codec = m_codec;
        if (!m_isEncode) {
            if (sub == MFVideoFormat_H264)           codec = VPU_CODEC_DECODE_H264;
            else if (sub == MFVideoFormat_HEVC)      codec = VPU_CODEC_DECODE_HEVC;
            else if (sub == MFVideoFormat_VP90)      codec = VPU_CODEC_DECODE_VP9;
            else if (sub == OPENVPU_MFVideoFormat_AV01) codec = VPU_CODEC_DECODE_AV1;
            else { LeaveCriticalSection(&m_cs); return MF_E_INVALIDMEDIATYPE; }
        } else {
            if (sub != MFVideoFormat_NV12) { LeaveCriticalSection(&m_cs); return MF_E_INVALIDMEDIATYPE; }
        }

        UINT32 w = 0, h = 0, fn = 30, fd = 1;
        bool hasSize = SUCCEEDED(MFGetAttributeSize(pType, MF_MT_FRAME_SIZE, &w, &h)) && w >= 96 && h >= 96;
        if (m_isEncode && !hasSize) {
            LeaveCriticalSection(&m_cs);
            return MF_E_INVALIDMEDIATYPE;
        }
        MFGetAttributeRatio(pType, MF_MT_FRAME_RATE, &fn, &fd);

        if (!(dwFlags & MFT_SET_TYPE_TEST_ONLY)) {
            if (m_pInputType) m_pInputType->Release();
            m_pInputType = pType;
            m_pInputType->AddRef();
            m_codec = codec;
            if (hasSize) { m_width = w; m_height = h; }
            if (fn && fd) { m_fpsNum = fn; m_fpsDen = fd; }
        }

        LeaveCriticalSection(&m_cs);
        return S_OK;
    }

    STDMETHODIMP SetOutputType(DWORD dwOutputStreamID, IMFMediaType *pType, DWORD dwFlags) override {
        if (dwOutputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (m_shutdown) return MF_E_SHUTDOWN;

        EnterCriticalSection(&m_cs);
        if (!pType) {
            if (!(dwFlags & MFT_SET_TYPE_TEST_ONLY)) {
                if (m_pOutputType) { m_pOutputType->Release(); m_pOutputType = nullptr; }
            }
            LeaveCriticalSection(&m_cs);
            return S_OK;
        }

        GUID major = GUID_NULL, sub = GUID_NULL;
        if (FAILED(pType->GetGUID(MF_MT_MAJOR_TYPE, &major)) || major != MFMediaType_Video ||
            FAILED(pType->GetGUID(MF_MT_SUBTYPE, &sub))) {
            LeaveCriticalSection(&m_cs);
            return MF_E_INVALIDMEDIATYPE;
        }

        uint32_t codec = m_codec;
        uint32_t pixFmt = m_pixelFormat;
        if (!m_isEncode) {
            if (sub == MFVideoFormat_NV12) pixFmt = VPU_PIXFMT_NV12;
            else if (sub == MFVideoFormat_P010) pixFmt = VPU_PIXFMT_P010;
            else { LeaveCriticalSection(&m_cs); return MF_E_INVALIDMEDIATYPE; }
        } else {
            if (sub == MFVideoFormat_H264)      codec = VPU_CODEC_ENCODE_H264;
            else if (sub == MFVideoFormat_HEVC) codec = VPU_CODEC_ENCODE_HEVC;
            else { LeaveCriticalSection(&m_cs); return MF_E_INVALIDMEDIATYPE; }
        }

        UINT32 w = 0, h = 0, br = 0, fn = 0, fd = 0;
        if (SUCCEEDED(MFGetAttributeSize(pType, MF_MT_FRAME_SIZE, &w, &h)) && w >= 96 && h >= 96) {
            if (!(dwFlags & MFT_SET_TYPE_TEST_ONLY)) { m_width = w; m_height = h; }
        }
        if (SUCCEEDED(pType->GetUINT32(MF_MT_AVG_BITRATE, &br)) && br > 0) {
            if (!(dwFlags & MFT_SET_TYPE_TEST_ONLY)) m_bitrate = br;
        }
        if (SUCCEEDED(MFGetAttributeRatio(pType, MF_MT_FRAME_RATE, &fn, &fd)) && fn && fd) {
            if (!(dwFlags & MFT_SET_TYPE_TEST_ONLY)) { m_fpsNum = fn; m_fpsDen = fd; }
        }

        if (!(dwFlags & MFT_SET_TYPE_TEST_ONLY)) {
            if (m_pOutputType) m_pOutputType->Release();
            m_pOutputType = pType;
            m_pOutputType->AddRef();
            m_codec = codec;
            m_pixelFormat = pixFmt;
        }

        LeaveCriticalSection(&m_cs);
        return S_OK;
    }

    STDMETHODIMP GetInputCurrentType(DWORD dwInputStreamID, IMFMediaType **ppType) override {
        if (dwInputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!ppType) return E_POINTER;
        EnterCriticalSection(&m_cs);
        *ppType = m_pInputType;
        if (m_pInputType) m_pInputType->AddRef();
        HRESULT hr = m_pInputType ? S_OK : MF_E_TRANSFORM_TYPE_NOT_SET;
        LeaveCriticalSection(&m_cs);
        return hr;
    }

    STDMETHODIMP GetOutputCurrentType(DWORD dwOutputStreamID, IMFMediaType **ppType) override {
        if (dwOutputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!ppType) return E_POINTER;
        EnterCriticalSection(&m_cs);
        *ppType = m_pOutputType;
        if (m_pOutputType) m_pOutputType->AddRef();
        HRESULT hr = m_pOutputType ? S_OK : MF_E_TRANSFORM_TYPE_NOT_SET;
        LeaveCriticalSection(&m_cs);
        return hr;
    }

    STDMETHODIMP GetInputStatus(DWORD dwInputStreamID, DWORD *pdwFlags) override {
        if (dwInputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!pdwFlags) return E_POINTER;
        *pdwFlags = MFT_INPUT_STATUS_ACCEPT_DATA;
        return S_OK;
    }

    STDMETHODIMP GetOutputStatus(DWORD *pdwFlags) override {
        if (!pdwFlags) return E_POINTER;
        EnterCriticalSection(&m_cs);
        *pdwFlags = (m_outQueue.count > 0) ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0;
        LeaveCriticalSection(&m_cs);
        return S_OK;
    }

    STDMETHODIMP SetOutputBounds(LONGLONG, LONGLONG) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessEvent(DWORD, IMFMediaEvent *) override { return E_NOTIMPL; }

    /* -------- IMFTransform: Messages (Streaming, Drain, Flush, D3D Manager) -------- */
    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE eMessage, ULONG_PTR ulParam) override {
        if (m_shutdown) return MF_E_SHUTDOWN;
        HRESULT hr = S_OK;

        switch (eMessage) {
        case MFT_MESSAGE_SET_D3D_MANAGER: {
            EnterCriticalSection(&m_cs);
            ReleaseDxgiManagerLocked();
            if (ulParam) {
                IUnknown *pUnk = reinterpret_cast<IUnknown *>(ulParam);
                IMFDXGIDeviceManager *pMgr = nullptr;
                hr = pUnk->QueryInterface(IID_IMFDXGIDeviceManager, reinterpret_cast<void **>(&pMgr));
                if (SUCCEEDED(hr) && pMgr) {
                    m_pDxgiManager = pMgr;
                    m_pDxgiManager->OpenDeviceHandle(&m_hDxgiDevice);
                }
            }
            LeaveCriticalSection(&m_cs);
            return hr;
        }

        case MFT_MESSAGE_NOTIFY_BEGIN_STREAMING:
        case MFT_MESSAGE_NOTIFY_START_OF_STREAM: {
            EnterCriticalSection(&m_cs);
            hr = EnsureSessionStartedLocked();
            if (SUCCEEDED(hr) && eMessage == MFT_MESSAGE_NOTIFY_START_OF_STREAM) {
                /* Request initial batch of inputs (up to 4 pipelined) */
                for (int i = 0; i < 4; i++) {
                    m_pendingNeedInput++;
                    m_pEventQueue->QueueEventParamVar(METransformNeedInput, GUID_NULL, S_OK, nullptr);
                }
            }
            LeaveCriticalSection(&m_cs);
            return hr;
        }

        case MFT_MESSAGE_COMMAND_FLUSH: {
            HANDLE hVpu = INVALID_HANDLE_VALUE;
            uint32_t sessId = 0;
            EnterCriticalSection(&m_cs);
            m_outQueue.Clear();
            m_draining = false;
            m_eosNotified = false;
            hVpu   = m_hVpu;
            sessId = m_sessionId;
            LeaveCriticalSection(&m_cs);
            if (hVpu != INVALID_HANDLE_VALUE && sessId) {
                VPU_SESSION_CMD_REQ cmd = { sessId, 2000 };
                DWORD br = 0;
                VpuIoctlOverlapped(hVpu, IOCTL_VPU_FLUSH, &cmd, sizeof(cmd), nullptr, 0, &br);
            }
            return S_OK;
        }

        case MFT_MESSAGE_COMMAND_DRAIN:
        case MFT_MESSAGE_NOTIFY_END_OF_STREAM: {
            HANDLE hVpu = INVALID_HANDLE_VALUE;
            uint32_t sessId = 0;
            bool doDrain = false;
            EnterCriticalSection(&m_cs);
            if (m_hVpu != INVALID_HANDLE_VALUE && m_sessionId && !m_draining) {
                m_draining = true;
                hVpu       = m_hVpu;
                sessId     = m_sessionId;
                doDrain    = true;
            } else if (!m_streaming) {
                m_pEventQueue->QueueEventParamVar(METransformDrainComplete, GUID_NULL, S_OK, nullptr);
            }
            LeaveCriticalSection(&m_cs);
            /* Call IOCTL_VPU_DRAIN outside m_cs so OutputWorkerLoop never stalls on m_cs
             * while VpuHfiDrainSession waits for decoder FIRST_IPSC! */
            if (doDrain) {
                VPU_SESSION_CMD_REQ cmd = { sessId, 5000 };
                DWORD br = 0;
                VpuIoctlOverlapped(hVpu, IOCTL_VPU_DRAIN, &cmd, sizeof(cmd), nullptr, 0, &br);
            }
            return S_OK;
        }

        case MFT_MESSAGE_NOTIFY_END_STREAMING: {
            StopSession();
            return S_OK;
        }

        default:
            return S_OK;
        }
    }

    /* -------- IMFTransform: Data Path (ProcessInput / ProcessOutput) -------- */
    STDMETHODIMP ProcessInput(DWORD dwInputStreamID, IMFSample *pSample, DWORD) override {
        if (dwInputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!pSample) return E_POINTER;
        if (m_shutdown) return MF_E_SHUTDOWN;

        EnterCriticalSection(&m_cs);
        HRESULT hr = EnsureSessionStartedLocked();
        if (FAILED(hr)) { LeaveCriticalSection(&m_cs); return hr; }

        HANDLE hVpu = m_hVpu;
        uint32_t sessId = m_sessionId;
        bool isEnc = m_isEncode;
        uint32_t w = m_width, h = m_height;
        LeaveCriticalSection(&m_cs);

        LONGLONG sampleTimeHns = 0;
        pSample->GetSampleTime(&sampleTimeHns);
        uint64_t tsNs = (sampleTimeHns > 0) ? ((uint64_t)sampleTimeHns * 100ULL) : 0ULL;

        IMFMediaBuffer *pBuf = nullptr;
        hr = pSample->ConvertToContiguousBuffer(&pBuf);
        if (FAILED(hr) || !pBuf) return hr;

        uint8_t *tempStaging = nullptr;
        const uint8_t *srcPtr = nullptr;
        uint32_t srcLen = 0;
        uint32_t inStrideY = isEnc ? w : 0;
        uint32_t inScanY   = isEnc ? h : 0;

        /* Check if encoder received a D3D11 DXGI surface buffer */
        IMFDXGIBuffer *pDxgiBuf = nullptr;
        if (isEnc && SUCCEEDED(pBuf->QueryInterface(IID_IMFDXGIBuffer, reinterpret_cast<void **>(&pDxgiBuf))) && pDxgiBuf) {
            ID3D11Texture2D *pTex = nullptr;
            if (SUCCEEDED(pDxgiBuf->GetResource(IID_ID3D11Texture2D, reinterpret_cast<void **>(&pTex))) && pTex) {
                tempStaging = ReadbackD3D11Nv12(pTex, w, h, &srcLen);
                srcPtr = tempStaging;
                pTex->Release();
            }
            pDxgiBuf->Release();
        }

        BYTE *lockedPtr = nullptr;
        DWORD maxLen = 0, curLen = 0;
        if (!srcPtr) {
            hr = pBuf->Lock(&lockedPtr, &maxLen, &curLen);
            if (FAILED(hr)) { pBuf->Release(); return hr; }
            srcPtr = lockedPtr;
            srcLen = curLen;
        }

        VPU_QUEUE_INPUT_REQ qreq = {};
        qreq.SessionId       = sessId;
        qreq.DataSize        = srcLen;
        qreq.TimestampNs     = tsNs;
        qreq.TimeoutMs       = 5000;
        qreq.InputStrideY    = inStrideY;
        qreq.InputScanlinesY = inScanY;

        DWORD br = 0;
        BOOL ok = VpuIoctlOverlapped(hVpu, IOCTL_VPU_QUEUE_INPUT, &qreq, sizeof(qreq),
                                     const_cast<uint8_t *>(srcPtr), srcLen, &br);

        if (lockedPtr) pBuf->Unlock();
        if (tempStaging) free(tempStaging);
        pBuf->Release();

        if (!ok) return HRESULT_FROM_WIN32(GetLastError());

        EnterCriticalSection(&m_cs);
        if (!m_draining && m_streaming) {
            m_pEventQueue->QueueEventParamVar(METransformNeedInput, GUID_NULL, S_OK, nullptr);
        }
        LeaveCriticalSection(&m_cs);
        return S_OK;
    }

    STDMETHODIMP ProcessOutput(DWORD, DWORD cOutputBufferCount,
                               MFT_OUTPUT_DATA_BUFFER *pOutputSamples, DWORD *pdwStatus) override {
        if (!pOutputSamples || !pdwStatus || cOutputBufferCount < 1) return E_INVALIDARG;
        if (m_shutdown) return MF_E_SHUTDOWN;
        *pdwStatus = 0;
        pOutputSamples[0].dwStatus = 0;
        pOutputSamples[0].pEvents  = nullptr;

        EnterCriticalSection(&m_cs);
        if (m_fmtChanged) {
            m_fmtChanged = false;
            pOutputSamples[0].dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
            LeaveCriticalSection(&m_cs);
            return MF_E_TRANSFORM_STREAM_CHANGE;
        }

        IMFSample *sample = m_outQueue.Pop();
        LeaveCriticalSection(&m_cs);

        if (!sample) return MF_E_TRANSFORM_NEED_MORE_INPUT;
        pOutputSamples[0].pSample = sample; /* transfers ownership to caller */
        return S_OK;
    }

    /* -------- IMFMediaEventGenerator -------- */
    STDMETHODIMP GetEvent(DWORD dwFlags, IMFMediaEvent **ppEvent) override {
        return m_pEventQueue ? m_pEventQueue->GetEvent(dwFlags, ppEvent) : MF_E_SHUTDOWN;
    }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback *pCallback, IUnknown *punkState) override {
        return m_pEventQueue ? m_pEventQueue->BeginGetEvent(pCallback, punkState) : MF_E_SHUTDOWN;
    }
    STDMETHODIMP EndGetEvent(IMFAsyncResult *pResult, IMFMediaEvent **ppEvent) override {
        return m_pEventQueue ? m_pEventQueue->EndGetEvent(pResult, ppEvent) : MF_E_SHUTDOWN;
    }
    STDMETHODIMP QueueEvent(MediaEventType met, REFGUID guidExtendedType, HRESULT hrStatus, const PROPVARIANT *pvValue) override {
        return m_pEventQueue ? m_pEventQueue->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue) : MF_E_SHUTDOWN;
    }

    /* -------- IMFShutdown -------- */
    STDMETHODIMP Shutdown() override {
        StopSession();
        EnterCriticalSection(&m_cs);
        m_shutdown = true;
        if (m_pEventQueue) m_pEventQueue->Shutdown();
        ReleaseDxgiManagerLocked();
        LeaveCriticalSection(&m_cs);
        return S_OK;
    }

    STDMETHODIMP GetShutdownStatus(MFSHUTDOWN_STATUS *pStatus) override {
        if (!pStatus) return E_POINTER;
        *pStatus = m_shutdown ? MFSHUTDOWN_COMPLETED : MFSHUTDOWN_INITIATED;
        return m_shutdown ? S_OK : MF_E_INVALIDREQUEST;
    }

    /* -------- ICodecAPI -------- */
    STDMETHODIMP IsSupported(const GUID *Api) override {
        if (!Api) return E_POINTER;
        if (*Api == CODECAPI_AVEncCommonRateControlMode ||
            *Api == CODECAPI_AVEncCommonMeanBitRate ||
            *Api == CODECAPI_AVEncCommonMaxBitRate ||
            *Api == CODECAPI_AVLowLatencyMode ||
            *Api == CODECAPI_AVEncMPVGOPSize ||
            *Api == CODECAPI_AVEncVideoForceKeyFrame ||
            *Api == CODECAPI_AVEncVideoMinQP ||
            *Api == CODECAPI_AVEncVideoMaxQP) {
            return S_OK;
        }
        return E_NOTIMPL;
    }

    STDMETHODIMP IsModifiable(const GUID *Api) override { return IsSupported(Api); }

    STDMETHODIMP GetParameterRange(const GUID *Api, VARIANT *ValueMin, VARIANT *ValueMax, VARIANT *SteppingDelta) override {
        if (!Api || !ValueMin || !ValueMax || !SteppingDelta) return E_POINTER;
        VariantInit(ValueMin); VariantInit(ValueMax); VariantInit(SteppingDelta);
        if (*Api == CODECAPI_AVEncCommonMeanBitRate || *Api == CODECAPI_AVEncCommonMaxBitRate) {
            ValueMin->vt = ValueMax->vt = SteppingDelta->vt = VT_UI4;
            ValueMin->ulVal = 64000; ValueMax->ulVal = 120000000; SteppingDelta->ulVal = 1000;
            return S_OK;
        }
        if (*Api == CODECAPI_AVEncVideoMinQP || *Api == CODECAPI_AVEncVideoMaxQP) {
            ValueMin->vt = ValueMax->vt = SteppingDelta->vt = VT_UI4;
            ValueMin->ulVal = 1; ValueMax->ulVal = 51; SteppingDelta->ulVal = 1;
            return S_OK;
        }
        return E_NOTIMPL;
    }

    STDMETHODIMP GetParameterValues(const GUID *, VARIANT **, ULONG *) override { return E_NOTIMPL; }

    STDMETHODIMP GetDefaultValue(const GUID *Api, VARIANT *Value) override {
        return GetValue(Api, Value);
    }

    STDMETHODIMP GetValue(const GUID *Api, VARIANT *Value) override {
        if (!Api || !Value) return E_POINTER;
        VariantInit(Value);
        EnterCriticalSection(&m_cs);
        HRESULT hr = S_OK;
        if (*Api == CODECAPI_AVEncCommonMeanBitRate) {
            Value->vt = VT_UI4; Value->ulVal = m_bitrate;
        } else if (*Api == CODECAPI_AVEncCommonMaxBitRate) {
            Value->vt = VT_UI4; Value->ulVal = m_peakBitrate;
        } else if (*Api == CODECAPI_AVEncCommonRateControlMode) {
            Value->vt = VT_UI4;
            Value->ulVal = (m_rcMode == VPU_RC_CBR_CFR) ? eAVEncCommonRateControlMode_CBR
                         : (m_rcMode == VPU_RC_CQ)      ? eAVEncCommonRateControlMode_Quality
                                                        : eAVEncCommonRateControlMode_UnconstrainedVBR;
        } else if (*Api == CODECAPI_AVLowLatencyMode) {
            Value->vt = VT_BOOL; Value->boolVal = m_lowLatency ? VARIANT_TRUE : VARIANT_FALSE;
        } else if (*Api == CODECAPI_AVEncMPVGOPSize) {
            Value->vt = VT_UI4; Value->ulVal = m_gopLength;
        } else if (*Api == CODECAPI_AVEncVideoMinQP) {
            Value->vt = VT_UI4; Value->ulVal = m_qpMin;
        } else if (*Api == CODECAPI_AVEncVideoMaxQP) {
            Value->vt = VT_UI4; Value->ulVal = m_qpMax;
        } else {
            hr = E_NOTIMPL;
        }
        LeaveCriticalSection(&m_cs);
        return hr;
    }

    STDMETHODIMP SetValue(const GUID *Api, VARIANT *Value) override {
        if (!Api || !Value) return E_POINTER;
        EnterCriticalSection(&m_cs);
        uint32_t uval = (Value->vt == VT_UI4) ? Value->ulVal :
                        (Value->vt == VT_I4)  ? (uint32_t)Value->lVal :
                        (Value->vt == VT_BOOL) ? (Value->boolVal ? 1u : 0u) : 0u;
        HRESULT hr = S_OK;
        if (*Api == CODECAPI_AVEncCommonMeanBitRate) {
            m_bitrate = uval;
            SendDynamicParamLocked(VPU_PARAM_BITRATE, m_bitrate, 0);
        } else if (*Api == CODECAPI_AVEncCommonMaxBitRate) {
            m_peakBitrate = uval;
            SendDynamicParamLocked(VPU_PARAM_PEAK_BITRATE, m_peakBitrate, 0);
        } else if (*Api == CODECAPI_AVEncCommonRateControlMode) {
            if (uval == eAVEncCommonRateControlMode_CBR) m_rcMode = VPU_RC_CBR_CFR;
            else if (uval == eAVEncCommonRateControlMode_Quality) m_rcMode = VPU_RC_CQ;
            else m_rcMode = VPU_RC_VBR_CFR;
        } else if (*Api == CODECAPI_AVLowLatencyMode) {
            m_lowLatency = uval ? 1u : 0u;
        } else if (*Api == CODECAPI_AVEncMPVGOPSize) {
            m_gopLength = uval;
            SendDynamicParamLocked(VPU_PARAM_GOP_LENGTH, m_gopLength, 0);
        } else if (*Api == CODECAPI_AVEncVideoForceKeyFrame) {
            if (uval) SendDynamicParamLocked(VPU_PARAM_FORCE_KEYFRAME, 1, 0);
        } else if (*Api == CODECAPI_AVEncVideoMinQP) {
            m_qpMin = uval;
            SendDynamicParamLocked(VPU_PARAM_QP_MIN_MAX, m_qpMin, m_qpMax);
        } else if (*Api == CODECAPI_AVEncVideoMaxQP) {
            m_qpMax = uval;
            SendDynamicParamLocked(VPU_PARAM_QP_MIN_MAX, m_qpMin, m_qpMax);
        } else {
            hr = E_NOTIMPL;
        }
        LeaveCriticalSection(&m_cs);
        return hr;
    }

    STDMETHODIMP RegisterForEvent(const GUID *, LONG_PTR) override { return E_NOTIMPL; }
    STDMETHODIMP UnregisterForEvent(const GUID *) override { return E_NOTIMPL; }
    STDMETHODIMP SetAllDefaults() override { return S_OK; }
    STDMETHODIMP SetValueWithNotify(const GUID *Api, VARIANT *Value, GUID **, ULONG *c) override {
        if (c) *c = 0;
        return SetValue(Api, Value);
    }
    STDMETHODIMP SetAllDefaultsWithNotify(GUID **, ULONG *c) override { if (c) *c = 0; return S_OK; }
    STDMETHODIMP GetAllSettings(IStream *) override { return E_NOTIMPL; }
    STDMETHODIMP SetAllSettings(IStream *) override { return E_NOTIMPL; }
    STDMETHODIMP SetAllSettingsWithNotify(IStream *, GUID **, ULONG *c) override { if (c) *c = 0; return E_NOTIMPL; }

private:
    ~OpenVpuMft() {
        StopSession();
        ReleaseDxgiManagerLocked();
        if (m_pInputType)  m_pInputType->Release();
        if (m_pOutputType) m_pOutputType->Release();
        if (m_pEventQueue) { m_pEventQueue->Shutdown(); m_pEventQueue->Release(); }
        if (m_pAttrs)      m_pAttrs->Release();
        if (m_ioBuf)       free(m_ioBuf);
        DeleteCriticalSection(&m_cs);
        ModuleRelease();
    }

    void ReleaseDxgiManagerLocked() {
        if (m_pDxgiManager) {
            if (m_hDxgiDevice) {
                m_pDxgiManager->CloseDeviceHandle(m_hDxgiDevice);
                m_hDxgiDevice = nullptr;
            }
            m_pDxgiManager->Release();
            m_pDxgiManager = nullptr;
        }
    }

    void SendDynamicParamLocked(uint32_t id, uint32_t v0, uint32_t v1) {
        if (m_hVpu == INVALID_HANDLE_VALUE || !m_sessionId) return;
        VPU_SET_PARAM_REQ req = { m_sessionId, id, v0, v1 };
        DWORD br = 0;
        VpuIoctlOverlapped(m_hVpu, IOCTL_VPU_SET_PARAM, &req, sizeof(req), nullptr, 0, &br);
    }

    HRESULT EnsureSessionStartedLocked() {
        if (m_streaming && m_sessionId) return S_OK;
        if (!m_pInputType || !m_pOutputType) return MF_E_TRANSFORM_TYPE_NOT_SET;

        if (m_hVpu == INVALID_HANDLE_VALUE) {
            m_hVpu = CreateFileA(OPENVPU_USER_PATH_A, GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_OVERLAPPED, nullptr);
            if (m_hVpu == INVALID_HANDLE_VALUE) {
                return HRESULT_FROM_WIN32(GetLastError());
            }
            /* Auto-boot VPU if not yet booted */
            VPU_STATUS_INFO st = {};
            DWORD br = 0;
            if (VpuIoctlOverlapped(m_hVpu, IOCTL_VPU_GET_STATUS, nullptr, 0, &st, sizeof(st), &br) && !st.Booted) {
                VPU_BOOT_REQ breq = {};
                breq.TargetClockMhz = 720;
                VpuIoctlOverlapped(m_hVpu, IOCTL_VPU_BOOT, &breq, sizeof(breq), &st, sizeof(st), &br);
            }
        }

        VPU_OPEN_SESSION_REQ oreq = {};
        oreq.Codec           = m_codec;
        oreq.IsEncode        = m_isEncode ? 1u : 0u;
        oreq.Width           = m_width;
        oreq.Height          = m_height;
        oreq.Bitrate         = m_bitrate;
        oreq.FpsNum          = m_fpsNum;
        oreq.FpsDen          = m_fpsDen;
        oreq.GopLength       = m_gopLength;
        oreq.RateControlMode = m_rcMode;
        oreq.PixelFormat     = m_pixelFormat;
        oreq.Profile         = 0xFFFFFFFFu;
        oreq.Level           = 0xFFFFFFFFu;
        oreq.LowLatency      = m_lowLatency;
        oreq.PrependSpsPps   = 1u;
        oreq.QpMin           = m_qpMin;
        oreq.QpMax           = m_qpMax;

        VPU_OPEN_SESSION_RSP orsp = {};
        DWORD br = 0;
        if (!VpuIoctlOverlapped(m_hVpu, IOCTL_VPU_OPEN_SESSION, &oreq, sizeof(oreq), &orsp, sizeof(orsp), &br)) {
            return HRESULT_FROM_WIN32(GetLastError());
        }

        m_sessionId  = orsp.SessionId;
        m_strideY     = orsp.StrideY;
        m_scanlinesY  = orsp.ScanlinesY;
        m_draining    = false;
        m_eosNotified = false;
        m_streaming   = true;
        InterlockedExchange(&m_stopWorker, 0);

        m_workerThread = CreateThread(nullptr, 0, OutputWorkerThunk, this, 0, nullptr);
        if (!m_workerThread) {
            m_streaming = false;
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    void StopSession() {
        HANDLE hThread = nullptr;
        EnterCriticalSection(&m_cs);
        InterlockedExchange(&m_stopWorker, 1);
        hThread = m_workerThread;
        m_workerThread = nullptr;
        m_streaming = false;
        LeaveCriticalSection(&m_cs);

        if (hThread) {
            WaitForSingleObject(hThread, 3000);
            CloseHandle(hThread);
        }

        EnterCriticalSection(&m_cs);
        m_outQueue.Clear();
        if (m_hVpu != INVALID_HANDLE_VALUE) {
            if (m_sessionId) {
                VPU_SESSION_CMD_REQ cmd = { m_sessionId, 2000 };
                DWORD br = 0;
                VpuIoctlOverlapped(m_hVpu, IOCTL_VPU_CLOSE_SESSION, &cmd, sizeof(cmd), nullptr, 0, &br);
                m_sessionId = 0;
            }
            CloseHandle(m_hVpu);
            m_hVpu = INVALID_HANDLE_VALUE;
        }
        LeaveCriticalSection(&m_cs);
    }

    /* D3D11 NV12 staging readback for encoder input when DXGI surfaces are provided */
    uint8_t *ReadbackD3D11Nv12(ID3D11Texture2D *pSrcTex, uint32_t w, uint32_t h, uint32_t *outLen) {
        ID3D11Device *pDev = nullptr;
        pSrcTex->GetDevice(&pDev);
        if (!pDev) return nullptr;
        ID3D11DeviceContext *pCtx = nullptr;
        pDev->GetImmediateContext(&pCtx);

        D3D11_TEXTURE2D_DESC desc = {};
        pSrcTex->GetDesc(&desc);
        desc.Usage          = D3D11_USAGE_STAGING;
        desc.BindFlags      = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags      = 0;

        ID3D11Texture2D *pStage = nullptr;
        uint8_t *out = nullptr;
        if (SUCCEEDED(pDev->CreateTexture2D(&desc, nullptr, &pStage)) && pStage) {
            pCtx->CopyResource(pStage, pSrcTex);
            D3D11_MAPPED_SUBRESOURCE mapped = {};
            if (SUCCEEDED(pCtx->Map(pStage, 0, D3D11_MAP_READ, 0, &mapped))) {
                uint32_t need = w * h * 3u / 2u;
                out = (uint8_t *)malloc(need);
                if (out) {
                    const uint8_t *src = static_cast<const uint8_t *>(mapped.pData);
                    for (uint32_t y = 0; y < h; y++) {
                        memcpy(out + (size_t)y * w, src + (size_t)y * mapped.RowPitch, w);
                    }
                    const uint8_t *srcUv = src + (size_t)desc.Height * mapped.RowPitch;
                    uint8_t *dstUv = out + (size_t)w * h;
                    for (uint32_t y = 0; y < h / 2u; y++) {
                        memcpy(dstUv + (size_t)y * w, srcUv + (size_t)y * mapped.RowPitch, w);
                    }
                    *outLen = need;
                }
                pCtx->Unmap(pStage, 0);
            }
            pStage->Release();
        }
        if (pCtx) pCtx->Release();
        pDev->Release();
        return out;
    }

    /* Create D3D11 NV12 texture buffer (if DXGI manager active) or CPU NV12 memory buffer */
    HRESULT BuildDecodedSample(const VPU_FRAME_META *m, const uint8_t *payload, IMFSample **ppSample) {
        uint32_t cw = m->CropWidth  ? m->CropWidth  : m->Width;
        uint32_t ch = m->CropHeight ? m->CropHeight : m->Height;
        uint32_t sY  = m->StrideY ? m->StrideY : cw;
        uint32_t scY = m->ScanlinesY ? m->ScanlinesY : ch;
        uint32_t sUV = m->StrideUV ? m->StrideUV : sY;
        bool isP010  = (m->PixelFormat == VPU_PIXFMT_P010);
        uint32_t rowBytes = isP010 ? (cw * 2u) : cw;
        uint32_t tightSz  = rowBytes * ch * 3u / 2u;

        IMFMediaBuffer *pBuf = nullptr;
        HRESULT hr = E_FAIL;

        /* Attempt D3D11 DXGI NV12/P010 texture path if IMFDXGIDeviceManager is bound */
        EnterCriticalSection(&m_cs);
        IMFDXGIDeviceManager *pMgr = m_pDxgiManager;
        HANDLE hDev = m_hDxgiDevice;
        if (pMgr) pMgr->AddRef();
        LeaveCriticalSection(&m_cs);

        if (pMgr && hDev) {
            ID3D11Device *pDev = nullptr;
            if (SUCCEEDED(pMgr->LockDevice(hDev, IID_ID3D11Device, reinterpret_cast<void **>(&pDev), TRUE)) && pDev) {
                uint8_t *tight = (uint8_t *)malloc(tightSz);
                if (tight) {
                    for (uint32_t y = 0; y < ch; y++) {
                        memcpy(tight + (size_t)y * rowBytes, payload + (size_t)y * sY, rowBytes);
                    }
                    const uint8_t *srcUv = payload + (size_t)sY * scY;
                    uint8_t *dstUv = tight + (size_t)rowBytes * ch;
                    for (uint32_t y = 0; y < ch / 2u; y++) {
                        memcpy(dstUv + (size_t)y * rowBytes, srcUv + (size_t)y * sUV, rowBytes);
                    }

                    D3D11_TEXTURE2D_DESC td = {};
                    td.Width            = cw;
                    td.Height           = ch;
                    td.MipLevels        = 1;
                    td.ArraySize        = 1;
                    td.Format           = isP010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
                    td.SampleDesc.Count = 1;
                    td.Usage            = D3D11_USAGE_DEFAULT;
                    td.BindFlags        = D3D11_BIND_SHADER_RESOURCE;

                    D3D11_SUBRESOURCE_DATA initData = { tight, rowBytes, tightSz };
                    ID3D11Texture2D *pTex = nullptr;
                    if (SUCCEEDED(pDev->CreateTexture2D(&td, &initData, &pTex)) && pTex) {
                        hr = MFCreateDXGISurfaceBuffer(IID_ID3D11Texture2D, pTex, 0, FALSE, &pBuf);
                        pTex->Release();
                    }
                    free(tight);
                }
                pDev->Release();
                pMgr->UnlockDevice(hDev, FALSE);
            }
            pMgr->Release();
        }

        /* CPU IMFMediaBuffer fallback */
        if (FAILED(hr) || !pBuf) {
            hr = MFCreateMemoryBuffer(tightSz, &pBuf);
            if (FAILED(hr)) return hr;
            BYTE *dst = nullptr;
            if (SUCCEEDED(pBuf->Lock(&dst, nullptr, nullptr))) {
                for (uint32_t y = 0; y < ch; y++) {
                    memcpy(dst + (size_t)y * rowBytes, payload + (size_t)y * sY, rowBytes);
                }
                const uint8_t *srcUv = payload + (size_t)sY * scY;
                uint8_t *dstUv = dst + (size_t)rowBytes * ch;
                for (uint32_t y = 0; y < ch / 2u; y++) {
                    memcpy(dstUv + (size_t)y * rowBytes, srcUv + (size_t)y * sUV, rowBytes);
                }
                pBuf->Unlock();
                pBuf->SetCurrentLength(tightSz);
            }
        }

        IMFSample *pSample = nullptr;
        hr = MFCreateSample(&pSample);
        if (SUCCEEDED(hr)) {
            pSample->AddBuffer(pBuf);
            pSample->SetSampleTime((LONGLONG)(m->TimestampNs / 100ULL));
            if (m_fpsNum && m_fpsDen) {
                pSample->SetSampleDuration((LONGLONG)(10000000ULL * m_fpsDen / m_fpsNum));
            }
            *ppSample = pSample;
        }
        pBuf->Release();
        return hr;
    }

    HRESULT BuildEncodedSample(const VPU_FRAME_META *m, const uint8_t *payload, IMFSample **ppSample) {
        IMFMediaBuffer *pBuf = nullptr;
        HRESULT hr = MFCreateMemoryBuffer(m->DataSize, &pBuf);
        if (FAILED(hr)) return hr;
        BYTE *dst = nullptr;
        if (SUCCEEDED(pBuf->Lock(&dst, nullptr, nullptr))) {
            memcpy(dst, payload, m->DataSize);
            pBuf->Unlock();
            pBuf->SetCurrentLength(m->DataSize);
        }
        IMFSample *pSample = nullptr;
        hr = MFCreateSample(&pSample);
        if (SUCCEEDED(hr)) {
            pSample->AddBuffer(pBuf);
            pSample->SetSampleTime((LONGLONG)(m->TimestampNs / 100ULL));
            if (m_fpsNum && m_fpsDen) {
                pSample->SetSampleDuration((LONGLONG)(10000000ULL * m_fpsDen / m_fpsNum));
            }
            if (m->Flags & VPU_BUF_FLAG_KEYFRAME) {
                pSample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
            }
            *ppSample = pSample;
        }
        pBuf->Release();
        return hr;
    }

    static DWORD WINAPI OutputWorkerThunk(LPVOID param) {
        return static_cast<OpenVpuMft *>(param)->OutputWorkerLoop();
    }

    DWORD OutputWorkerLoop() {
        HANDLE hWorkerEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        while (InterlockedCompareExchange(&m_stopWorker, 0, 0) == 0) {
            HANDLE hVpu = INVALID_HANDLE_VALUE;
            uint32_t sessId = 0;
            bool eosNotified = false;
            bool queueFull = false;
            EnterCriticalSection(&m_cs);
            hVpu        = m_hVpu;
            sessId      = m_sessionId;
            eosNotified = m_eosNotified;
            queueFull   = (m_outQueue.count >= kMaxPendingSamples);
            LeaveCriticalSection(&m_cs);

            if (hVpu == INVALID_HANDLE_VALUE || !sessId || eosNotified) {
                Sleep(10);
                continue;
            }
            if (queueFull) {
                Sleep(2);
                continue;
            }

            VPU_DEQUEUE_OUTPUT_REQ dreq = { sessId, 50, 0, 0 };
            memset(m_ioBuf, 0, sizeof(VPU_FRAME_META));
            DWORD br = 0;
            BOOL ok = VpuIoctlOverlapped(hVpu, IOCTL_VPU_DEQUEUE_OUTPUT, &dreq, sizeof(dreq),
                                         m_ioBuf, (DWORD)m_ioBufCap, &br, hWorkerEvt);
            if (!ok || br < sizeof(VPU_FRAME_META)) {
                DWORD err = ok ? ERROR_NO_MORE_ITEMS : GetLastError();
                if (err != ERROR_SEM_TIMEOUT && err != ERROR_NO_MORE_ITEMS && err != ERROR_TIMEOUT) {
                    Sleep(5);
                }
                continue;
            }

            VPU_FRAME_META *m = reinterpret_cast<VPU_FRAME_META *>(m_ioBuf);
            const uint8_t *payload = m_ioBuf + sizeof(VPU_FRAME_META);

            if (!m_isEncode && (m->Flags & VPU_BUF_FLAG_FMT_CHANGED)) {
                uint32_t nw = m->CropWidth  ? m->CropWidth  : m->Width;
                uint32_t nh = m->CropHeight ? m->CropHeight : m->Height;
                EnterCriticalSection(&m_cs);
                if (nw != m_width || nh != m_height || m->PixelFormat != m_pixelFormat) {
                    m_width       = nw;
                    m_height      = nh;
                    m_pixelFormat = m->PixelFormat;
                    m_fmtChanged  = true;
                    m_pEventQueue->QueueEventParamVar(METransformHaveOutput, GUID_NULL, S_OK, nullptr);
                }
                LeaveCriticalSection(&m_cs);
            }

            if (m->DataSize > 0) {
                IMFSample *pSample = nullptr;
                HRESULT hr = m_isEncode ? BuildEncodedSample(m, payload, &pSample)
                                        : BuildDecodedSample(m, payload, &pSample);
                if (SUCCEEDED(hr) && pSample) {
                    EnterCriticalSection(&m_cs);
                    bool pushed = m_outQueue.Push(pSample);
                    if (pushed) {
                        m_pEventQueue->QueueEventParamVar(METransformHaveOutput, GUID_NULL, S_OK, nullptr);
                    }
                    LeaveCriticalSection(&m_cs);
                    pSample->Release();
                }
            }

            if (m->Flags & VPU_BUF_FLAG_EOS) {
                EnterCriticalSection(&m_cs);
                if (!m_eosNotified) {
                    m_eosNotified = true;
                    m_draining = false;
                    m_pEventQueue->QueueEventParamVar(METransformDrainComplete, GUID_NULL, S_OK, nullptr);
                }
                LeaveCriticalSection(&m_cs);
            }
        }
        if (hWorkerEvt) CloseHandle(hWorkerEvt);
        return 0;
    }

    volatile LONG          m_refCount;
    bool                   m_isEncode;
    bool                   m_shutdown;
    bool                   m_streaming;
    bool                   m_draining;
    bool                   m_eosNotified;
    volatile LONG          m_stopWorker;
    CRITICAL_SECTION       m_cs;

    IMFAttributes         *m_pAttrs;
    IMFMediaEventQueue    *m_pEventQueue;
    IMFMediaType          *m_pInputType;
    IMFMediaType          *m_pOutputType;
    IMFDXGIDeviceManager  *m_pDxgiManager;
    HANDLE                 m_hDxgiDevice;

    HANDLE                 m_hVpu;
    uint32_t               m_sessionId;
    HANDLE                 m_workerThread;

    uint32_t               m_codec;
    uint32_t               m_width;
    uint32_t               m_height;
    uint32_t               m_fpsNum;
    uint32_t               m_fpsDen;
    uint32_t               m_bitrate;
    uint32_t               m_peakBitrate;
    uint32_t               m_gopLength;
    uint32_t               m_rcMode;
    uint32_t               m_lowLatency;
    uint32_t               m_qpMin;
    uint32_t               m_qpMax;
    uint32_t               m_pixelFormat;
    uint32_t               m_strideY;
    uint32_t               m_scanlinesY;
    uint32_t               m_pendingNeedInput;
    bool                   m_fmtChanged;

    SampleQueue            m_outQueue;
    uint8_t               *m_ioBuf;
    size_t                 m_ioBufCap;
};

/* ---------------- COM Class Factory ---------------- */
class OpenVpuClassFactory final : public IClassFactory {
public:
    explicit OpenVpuClassFactory(bool isEncode) : m_refCount(1), m_isEncode(isEncode) { ModuleAddRef(); }
    ~OpenVpuClassFactory() { ModuleRelease(); }

    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override  { return (ULONG)InterlockedIncrement(&m_refCount); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG c = (ULONG)InterlockedDecrement(&m_refCount);
        if (c == 0) delete this;
        return c;
    }

    STDMETHODIMP CreateInstance(IUnknown *pUnkOuter, REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;

        OpenVpuMft *obj = new OpenVpuMft(m_isEncode);
        if (!obj) return E_OUTOFMEMORY;
        HRESULT hr = obj->Init();
        if (SUCCEEDED(hr)) {
            hr = obj->QueryInterface(riid, ppv);
        }
        obj->Release();
        return hr;
    }

    STDMETHODIMP LockServer(BOOL fLock) override {
        if (fLock) InterlockedIncrement(&g_cLocks);
        else       InterlockedDecrement(&g_cLocks);
        return S_OK;
    }

private:
    volatile LONG m_refCount;
    bool          m_isEncode;
};

/* ---------------- Registry & MFT Registration Helpers ---------------- */
static HRESULT RegisterComClass(const wchar_t *clsidStr, const wchar_t *friendlyName) {
    wchar_t dllPath[MAX_PATH] = {0};
    if (!GetModuleFileNameW(g_hModule, dllPath, MAX_PATH)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    wchar_t keyPath[256];
    wsprintfW(keyPath, L"CLSID\\%s", clsidStr);
    HKEY hKey = nullptr;
    LONG rc = RegCreateKeyExW(HKEY_CLASSES_ROOT, keyPath, 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr);
    if (rc != ERROR_SUCCESS) return HRESULT_FROM_WIN32(rc);
    RegSetValueExW(hKey, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE *>(friendlyName),
                   (DWORD)((wcslen(friendlyName) + 1) * sizeof(wchar_t)));

    HKEY hInproc = nullptr;
    rc = RegCreateKeyExW(hKey, L"InprocServer32", 0, nullptr, 0, KEY_WRITE, nullptr, &hInproc, nullptr);
    if (rc == ERROR_SUCCESS) {
        RegSetValueExW(hInproc, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE *>(dllPath),
                       (DWORD)((wcslen(dllPath) + 1) * sizeof(wchar_t)));
        const wchar_t *model = L"Both";
        RegSetValueExW(hInproc, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE *>(model),
                       (DWORD)((wcslen(model) + 1) * sizeof(wchar_t)));
        RegCloseKey(hInproc);
    }
    RegCloseKey(hKey);
    return HRESULT_FROM_WIN32(rc);
}

static void UnregisterComClass(const wchar_t *clsidStr) {
    wchar_t keyPath[256];
    wsprintfW(keyPath, L"CLSID\\%s", clsidStr);
    RegDeleteTreeW(HKEY_CLASSES_ROOT, keyPath);
}

/* ---------------- Standard COM DLL Exports ---------------- */
extern "C" BOOL WINAPI DllMain(HINSTANCE hInstance, DWORD dwReason, LPVOID) {
    if (dwReason == DLL_PROCESS_ATTACH) {
        g_hModule = hInstance;
        DisableThreadLibraryCalls(hInstance);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow(void) {
    return (g_cObjects == 0 && g_cLocks == 0) ? S_OK : S_FALSE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID *ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    bool isEncode = false;
    if (rclsid == CLSID_OpenVpuDecoderMft) {
        isEncode = false;
    } else if (rclsid == CLSID_OpenVpuEncoderMft) {
        isEncode = true;
    } else {
        return CLASS_E_CLASSNOTAVAILABLE;
    }

    OpenVpuClassFactory *cf = new OpenVpuClassFactory(isEncode);
    if (!cf) return E_OUTOFMEMORY;
    HRESULT hr = cf->QueryInterface(riid, ppv);
    cf->Release();
    return hr;
}

STDAPI DllRegisterServer(void) {
    HRESULT hr = RegisterComClass(OPENVPU_DECODER_CLSID_STR, L"OpenVpu SM8550 Iris VPU30 Hardware Decoder");
    if (FAILED(hr)) return hr;
    hr = RegisterComClass(OPENVPU_ENCODER_CLSID_STR, L"OpenVpu SM8550 Iris VPU30 Hardware Encoder");
    if (FAILED(hr)) return hr;

    const UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_LOCALMFT;

    /* Register Hardware Video Decoder MFT */
    MFT_REGISTER_TYPE_INFO decIn[] = {
        { MFMediaType_Video, MFVideoFormat_H264 },
        { MFMediaType_Video, MFVideoFormat_HEVC },
        { MFMediaType_Video, MFVideoFormat_VP90 },
        { MFMediaType_Video, OPENVPU_MFVideoFormat_AV01 },
    };
    MFT_REGISTER_TYPE_INFO decOut[] = {
        { MFMediaType_Video, MFVideoFormat_NV12 },
        { MFMediaType_Video, MFVideoFormat_P010 },
    };
    hr = MFTRegister(CLSID_OpenVpuDecoderMft, MFT_CATEGORY_VIDEO_DECODER,
                     const_cast<LPWSTR>(L"OpenVpu SM8550 Iris VPU30 Hardware Decoder"),
                     flags, 4, decIn, 2, decOut, nullptr);
    if (FAILED(hr)) return hr;

    /* Register Hardware Video Encoder MFT */
    MFT_REGISTER_TYPE_INFO encIn[] = {
        { MFMediaType_Video, MFVideoFormat_NV12 },
    };
    MFT_REGISTER_TYPE_INFO encOut[] = {
        { MFMediaType_Video, MFVideoFormat_H264 },
        { MFMediaType_Video, MFVideoFormat_HEVC },
    };
    hr = MFTRegister(CLSID_OpenVpuEncoderMft, MFT_CATEGORY_VIDEO_ENCODER,
                     const_cast<LPWSTR>(L"OpenVpu SM8550 Iris VPU30 Hardware Encoder"),
                     flags, 1, encIn, 2, encOut, nullptr);
    return hr;
}

STDAPI DllUnregisterServer(void) {
    MFTUnregister(CLSID_OpenVpuDecoderMft);
    MFTUnregister(CLSID_OpenVpuEncoderMft);
    UnregisterComClass(OPENVPU_DECODER_CLSID_STR);
    UnregisterComClass(OPENVPU_ENCODER_CLSID_STR);
    return S_OK;
}
