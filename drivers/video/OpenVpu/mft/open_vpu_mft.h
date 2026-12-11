/* SPDX-License-Identifier: MIT
 * OpenVpuMft.dll — Shared CLSIDs and declarations for Windows Media Foundation
 * Async Hardware Decoder & Encoder MFTs (SM8550 Qualcomm Iris VPU30)
 */
#ifndef OPEN_VPU_MFT_H
#define OPEN_VPU_MFT_H

#include <windows.h>
#include <guiddef.h>

/* {7B3E4A10-9F52-4C81-A6D0-8550AA000001} */
static const GUID CLSID_OpenVpuDecoderMft = {
    0x7B3E4A10, 0x9F52, 0x4C81, { 0xA6, 0xD0, 0x85, 0x50, 0xAA, 0x00, 0x00, 0x01 }
};

/* {7B3E4A10-9F52-4C81-A6D0-8550AA000002} */
static const GUID CLSID_OpenVpuEncoderMft = {
    0x7B3E4A10, 0x9F52, 0x4C81, { 0xA6, 0xD0, 0x85, 0x50, 0xAA, 0x00, 0x00, 0x02 }
};

/* Standard WMF AV1 subtype GUID: FCC('AV01') = {31305641-0000-0010-8000-00AA00389B71} */
static const GUID OPENVPU_MFVideoFormat_AV01 = {
    0x31305641, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 }
};

#define OPENVPU_DECODER_CLSID_STR L"{7B3E4A10-9F52-4C81-A6D0-8550AA000001}"
#define OPENVPU_ENCODER_CLSID_STR L"{7B3E4A10-9F52-4C81-A6D0-8550AA000002}"

#endif /* OPEN_VPU_MFT_H */
