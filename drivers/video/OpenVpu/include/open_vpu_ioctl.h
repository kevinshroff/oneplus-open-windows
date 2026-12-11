/* SPDX-License-Identifier: MIT
 * OpenVpu — Shared Kernel/Userspace IOCTL ABI for SM8550 Qualcomm Iris VPU30
 * Target: OnePlus Open (SM8550 0x0AA00000, Windows 11 ARM64)
 */
#ifndef OPEN_VPU_IOCTL_H
#define OPEN_VPU_IOCTL_H

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UCHAR     vpu_u8;
typedef USHORT    vpu_u16;
typedef ULONG     vpu_u32;
typedef ULONGLONG vpu_u64;
typedef LONG      vpu_s32;
#else
#include <stdint.h>
#include <windows.h>
#include <winioctl.h>
typedef uint8_t   vpu_u8;
typedef uint16_t  vpu_u16;
typedef uint32_t  vpu_u32;
typedef uint64_t  vpu_u64;
typedef int32_t   vpu_s32;
#endif

#define OPENVPU_ABI_VERSION          0x00010000u
#define OPENVPU_DEVICE_NAME_W        L"\\Device\\OpenVpu"
#define OPENVPU_SYMLINK_NAME_W       L"\\??\\OpenVpu"
#define OPENVPU_USER_PATH_W          L"\\\\.\\OpenVpu"
#define OPENVPU_USER_PATH_A          "\\\\.\\OpenVpu"
#define OPENVPU_DEFAULT_FW_PATH_W    L"\\??\\C:\\OpenVpu\\fw\\vpu30_4v.mbn"

#define FILE_DEVICE_OPENVPU          0x00008350u

/* Control IOCTLs (METHOD_BUFFERED) */
#define IOCTL_VPU_GET_STATUS         CTL_CODE(FILE_DEVICE_OPENVPU, 0x800, METHOD_BUFFERED,   FILE_ANY_ACCESS)
#define IOCTL_VPU_BOOT               CTL_CODE(FILE_DEVICE_OPENVPU, 0x801, METHOD_BUFFERED,   FILE_ANY_ACCESS)
#define IOCTL_VPU_OPEN_SESSION       CTL_CODE(FILE_DEVICE_OPENVPU, 0x802, METHOD_BUFFERED,   FILE_ANY_ACCESS)
#define IOCTL_VPU_DRAIN              CTL_CODE(FILE_DEVICE_OPENVPU, 0x805, METHOD_BUFFERED,   FILE_ANY_ACCESS)
#define IOCTL_VPU_FLUSH              CTL_CODE(FILE_DEVICE_OPENVPU, 0x806, METHOD_BUFFERED,   FILE_ANY_ACCESS)
#define IOCTL_VPU_CLOSE_SESSION      CTL_CODE(FILE_DEVICE_OPENVPU, 0x807, METHOD_BUFFERED,   FILE_ANY_ACCESS)
#define IOCTL_VPU_SET_PARAM          CTL_CODE(FILE_DEVICE_OPENVPU, 0x808, METHOD_BUFFERED,   FILE_ANY_ACCESS)

/* Data-path IOCTLs (direct MDL mapping — zero extra I/O manager double copy) */
#define IOCTL_VPU_QUEUE_INPUT        CTL_CODE(FILE_DEVICE_OPENVPU, 0x803, METHOD_IN_DIRECT,  FILE_ANY_ACCESS)
#define IOCTL_VPU_DEQUEUE_OUTPUT     CTL_CODE(FILE_DEVICE_OPENVPU, 0x804, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)

/* Codec IDs (matching Iris HFI Gen 2 hfi_codec_type) */
typedef enum _VPU_CODEC_ID {
    VPU_CODEC_DECODE_H264 = 1,
    VPU_CODEC_ENCODE_H264 = 2,
    VPU_CODEC_DECODE_HEVC = 3,
    VPU_CODEC_ENCODE_HEVC = 4,
    VPU_CODEC_DECODE_VP9  = 5,
    VPU_CODEC_DECODE_AV1  = 7,
} VPU_CODEC_ID;

/* Pixel format IDs (matching Iris HFI Gen 2 hfi_color_format) */
typedef enum _VPU_PIXEL_FORMAT {
    VPU_PIXFMT_NV12       = 1,
    VPU_PIXFMT_NV12_UBWC  = 2,
    VPU_PIXFMT_P010       = 3,
    VPU_PIXFMT_TP10_UBWC  = 4,
} VPU_PIXEL_FORMAT;

/* Rate control modes (matching HFI Gen 2 hfi_rate_control) */
typedef enum _VPU_RC_MODE {
    VPU_RC_VBR_CFR  = 0,
    VPU_RC_CBR_CFR  = 1,
    VPU_RC_CQ       = 2,
    VPU_RC_OFF      = 3,
    VPU_RC_CBR_VFR  = 4,
} VPU_RC_MODE;

/* Buffer flags for QUEUE_INPUT / DEQUEUE_OUTPUT */
#define VPU_BUF_FLAG_EOS             0x00000001u
#define VPU_BUF_FLAG_KEYFRAME        0x00000002u
#define VPU_BUF_FLAG_CODEC_CONFIG    0x00000004u
#define VPU_BUF_FLAG_FMT_CHANGED     0x00000008u
#define VPU_BUF_FLAG_ERROR           0x00000010u
#define VPU_BUF_FLAG_CORRUPT         0x00000020u

/* Picture types (matching HFI_GEN2_PICTURE_*) */
#define VPU_PIC_TYPE_IDR             0x00000001u
#define VPU_PIC_TYPE_P               0x00000002u
#define VPU_PIC_TYPE_B               0x00000004u
#define VPU_PIC_TYPE_I               0x00000008u

/* Dynamic runtime parameter IDs (IOCTL_VPU_SET_PARAM) */
typedef enum _VPU_PARAM_ID {
    VPU_PARAM_BITRATE            = 1,
    VPU_PARAM_FORCE_KEYFRAME     = 2,
    VPU_PARAM_FRAMERATE          = 3,
    VPU_PARAM_GOP_LENGTH         = 4,
    VPU_PARAM_PEAK_BITRATE       = 5,
    VPU_PARAM_QP_MIN_MAX         = 6,
} VPU_PARAM_ID;

#pragma pack(push, 8)

typedef struct _VPU_STATUS_INFO {
    vpu_u32 AbiVersion;
    vpu_u32 Booted;
    vpu_u32 FwRunning;
    vpu_u32 ActiveSessions;
    vpu_u32 SmmuCbIndex;
    vpu_u32 SmmuSmrNonPixel;
    vpu_u32 SmmuSmrPixel;
    vpu_u32 SmmuCbFsr;
    vpu_u32 SmmuGfsr;
    vpu_u32 ClockState;          /* bitmask: bit0=GCC_AHB,1=GCC_XO,2=GCC_AXI0,3=VCC_AHB,4=VCC_XO,5=VCC_SLP,6=PLL0,7=MVS0C,8=MVS0 */
    vpu_u32 GdscState;           /* bitmask: bit0=MVS0C_ON, bit1=MVS0_ON, bit2=MVS0_HWMODE */
    vpu_u32 Pll0RateMhz;
    vpu_u32 CtrlStatus;
    vpu_u32 WrapperIntrStatus;
    vpu_u32 LastBootStep;
    vpu_s32 LastBootError;
    vpu_u64 TotalFramesDecoded;
    vpu_u64 TotalFramesEncoded;
    vpu_u64 IovaAllocatedBytes;
    char    FwVersion[128];
} VPU_STATUS_INFO;

typedef struct _VPU_BOOT_REQ {
    vpu_u32 ForceReboot;
    vpu_u32 TargetClockMhz;      /* 0 = default 720 MHz; supports 720, 1014, 1098, 1332, 1600 */
    wchar_t FirmwarePath[260];   /* empty = default \??\C:\OpenVpu\fw\vpu30_4v.mbn */
} VPU_BOOT_REQ;

typedef struct _VPU_OPEN_SESSION_REQ {
    vpu_u32 Codec;               /* VPU_CODEC_ID */
    vpu_u32 IsEncode;            /* 0 = decode, 1 = encode */
    vpu_u32 Width;               /* coded/raw width */
    vpu_u32 Height;              /* coded/raw height */
    vpu_u32 Bitrate;             /* bits/sec (encoder; 0 = auto) */
    vpu_u32 FpsNum;              /* e.g. 30 */
    vpu_u32 FpsDen;              /* e.g. 1 */
    vpu_u32 GopLength;           /* frames between keyframes (0 = default 60) */
    vpu_u32 RateControlMode;     /* VPU_RC_MODE */
    vpu_u32 PixelFormat;         /* VPU_PIXEL_FORMAT (default NV12) */
    vpu_u32 Profile;             /* V4L2/HFI profile enum (0xFFFFFFFF = auto) */
    vpu_u32 Level;               /* V4L2/HFI level enum (0xFFFFFFFF = auto) */
    vpu_u32 LowLatency;          /* 1 = STAGE_1 / low-latency */
    vpu_u32 PrependSpsPps;       /* 1 = prefix SPS/PPS on every IDR */
    vpu_u32 QpMin;               /* 0 = default (1) */
    vpu_u32 QpMax;               /* 0 = default (51) */
} VPU_OPEN_SESSION_REQ;

typedef struct _VPU_OPEN_SESSION_RSP {
    vpu_u32 SessionId;
    vpu_u32 AlignedWidth;
    vpu_u32 AlignedHeight;
    vpu_u32 StrideY;
    vpu_u32 ScanlinesY;
    vpu_u32 StrideUV;
    vpu_u32 ScanlinesUV;
    vpu_u32 MinInputBufSize;
    vpu_u32 MinOutputBufSize;
    vpu_u32 MinInputBufCount;
    vpu_u32 MinOutputBufCount;
    vpu_u32 Reserved;
} VPU_OPEN_SESSION_RSP;

typedef struct _VPU_QUEUE_INPUT_REQ {
    vpu_u32 SessionId;
    vpu_u32 DataSize;
    vpu_u32 Flags;               /* VPU_BUF_FLAG_* */
    vpu_u32 TimeoutMs;           /* 0 = default 5000 ms */
    vpu_u64 TimestampNs;
    vpu_u32 InputStrideY;        /* optional: 0 = tightly packed Width */
    vpu_u32 InputScanlinesY;     /* optional: 0 = tightly packed Height */
} VPU_QUEUE_INPUT_REQ;

typedef struct _VPU_DEQUEUE_OUTPUT_REQ {
    vpu_u32 SessionId;
    vpu_u32 TimeoutMs;           /* 0 = non-blocking poll; >0 = wait ms */
    vpu_u32 Flags;               /* reserved */
    vpu_u32 Reserved;
} VPU_DEQUEUE_OUTPUT_REQ;

/* Fixed 64-byte header placed at byte 0 of IOCTL_VPU_DEQUEUE_OUTPUT direct buffer,
 * immediately followed at byte 64 by DataSize bytes of decoded NV12/P010 or encoded bitstream. */
typedef struct _VPU_FRAME_META {
    vpu_u32 SessionId;
    vpu_u32 Width;
    vpu_u32 Height;
    vpu_u32 StrideY;
    vpu_u32 ScanlinesY;
    vpu_u32 StrideUV;
    vpu_u32 ScanlinesUV;
    vpu_u32 PixelFormat;
    vpu_u32 DataSize;
    vpu_u32 Flags;               /* VPU_BUF_FLAG_* */
    vpu_u32 PictureType;         /* VPU_PIC_TYPE_* */
    vpu_u32 Reserved;
    vpu_u64 TimestampNs;
    vpu_u16 CropLeft;
    vpu_u16 CropTop;
    vpu_u16 CropWidth;
    vpu_u16 CropHeight;
} VPU_FRAME_META;

typedef struct _VPU_SESSION_CMD_REQ {
    vpu_u32 SessionId;
    vpu_u32 TimeoutMs;
} VPU_SESSION_CMD_REQ;

typedef struct _VPU_SET_PARAM_REQ {
    vpu_u32 SessionId;
    vpu_u32 ParamId;             /* VPU_PARAM_ID */
    vpu_u32 Value0;
    vpu_u32 Value1;
} VPU_SET_PARAM_REQ;

#pragma pack(pop)

#endif /* OPEN_VPU_IOCTL_H */
