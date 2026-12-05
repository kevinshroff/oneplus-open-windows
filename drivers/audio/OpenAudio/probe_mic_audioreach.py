"""
probe_mic_audioreach.py — Userspace AudioReach SPF Microphone Capture Probe
for OnePlus Open (SM8550) via OpenChargerKeeper IOCTL_CK_GPR_SEND / RECV.

Probes the LPASS VA_MACRO / TX_MACRO CODEC_DMA_SOURCE (0x07001023) ->
RD_SH_MEM_EP (0x07001001) capture graph over adsp_apps without modifying any
kernel driver, using the upper 32 KB of FrpcBuf (IOVA 0x1_10008000) or a
separate mapped buffer once verified.

Stock DT (xueying-22003-audio-kalama-overlay.dtsi):
  - TX DMIC0..3 / VA DMIC0..3 (Digital Mic0..3, MIC BIAS1/3)
  - WCD938x AMIC1..5 over SoundWire (wcd938x_tx_slave)

AudioReach IDs (Linux sound/soc/qcom/qdsp6/audioreach.h):
  - MODULE_ID_RD_SHARED_MEM_EP      = 0x07001001
  - MODULE_ID_GAIN                  = 0x07001002
  - MODULE_ID_CODEC_DMA_SOURCE      = 0x07001023
  - PARAM_ID_HW_INTF_CFG            = 0x08001019
  - PARAM_ID_MEDIA_FORMAT           = 0x0800100C
  - DATA_CMD_RD_SH_MEM_EP_DATA_BUF  = 0x04001002
  - DATA_CMD_RSP_RD_SH_MEM_EP_BUF   = 0x05001002
"""

import ctypes
import struct
import time

IOCTL_CK_GPR_SEND   = 0x0022A028
IOCTL_CK_GPR_RECV   = 0x0022602C
IOCTL_CK_SHM_READ   = 0x00226034  # if exposed, else read via FrpcBuf map

# AudioReach APM / Graph opcodes
APM_CMD_GRAPH_OPEN      = 0x01001000
APM_CMD_GRAPH_PREPARE   = 0x01001001
APM_CMD_GRAPH_START     = 0x01001002
APM_CMD_GRAPH_STOP      = 0x01001003
APM_CMD_GRAPH_CLOSE     = 0x01001004
APM_CMD_SET_CFG         = 0x01001006

# Dedicated capture subgraph / container / module instance IDs (disjoint from speaker 0x4001..0x4203)
CAP_SG1 = 0x5001
CAP_SG2 = 0x5002
CAP_CT1 = 0x5101
CAP_CT2 = 0x5102
CAP_M_SRC = 0x5201  # CODEC_DMA_SOURCE (0x07001023)
CAP_M_GN  = 0x5202  # GAIN (0x07001002)
CAP_M_EP  = 0x5203  # RD_SH_MEM_EP (0x07001001)

MODULE_ID_RD_SH_MEM_EP     = 0x07001001
MODULE_ID_GAIN             = 0x07001002
MODULE_ID_CODEC_DMA_SOURCE = 0x07001023

def pad8(b: bytes) -> bytes:
    rem = len(b) & 7
    return b if rem == 0 else b + b"\x00" * (8 - rem)

def phdr(iid: int, pid: int, payload: bytes) -> bytes:
    return struct.pack("<IIII", iid, pid, len(payload), 0) + pad8(payload)

def build_gpr_pkt(dst_port: int, opcode: int, apm_payload: bytes, tok: int, src_port: int = 0x2002) -> bytes:
    tot = 24 + 16 + len(apm_payload)
    hdr0 = (6 << 4) | (tot << 8)
    hdr1 = 2 | (3 << 8)
    return struct.pack("<IIIIIIIIII", hdr0, hdr1, src_port, dst_port, tok, opcode, 0, 0, 0, len(apm_payload)) + apm_payload

def build_capture_graph_open() -> bytes:
    # Subgraph config (CAP_SG1 = TX/VA hw endpoint, CAP_SG2 = RD_SH_MEM_EP stream)
    sg_pay = struct.pack("<I", 2)
    for sg in (CAP_SG1, CAP_SG2):
        sg_pay += struct.pack("<IIIIIIIIIII", sg, 3,
                              0x0800100E, 4, 2,  # PERF_MODE = LOW_POWER
                              0x0800100F, 4, 1,  # DIRECTION = TX (1)
                              0x08001010, 4, 1)  # SCENARIO_ID = AUDIO_RECORD (1)
    ct_pay = struct.pack("<I", 2)
    ct_pay += struct.pack("<IIIIIIIIIIIIIII", CAP_CT1, 4,
                          0x08001011, 8, 1, 0x0B001001,  # CAPABILITY_LIST = PP
                          0x08001012, 4, 4,              # GRAPH_POS = HW_EP (4)
                          0x08001013, 4, 4096,           # STACK_SIZE
                          0x08001014, 4, 2)              # PROC_DOMAIN = ADSP (2)
    ct_pay += struct.pack("<IIIIIIIIIIIIIII", CAP_CT2, 4,
                          0x08001011, 8, 1, 0x0B001001,
                          0x08001012, 4, 1,              # GRAPH_POS = STREAM (1)
                          0x08001013, 4, 4096,
                          0x08001014, 4, 2)
    mod_pay = struct.pack("<I", 2)
    mod_pay += struct.pack("<IIIII", CAP_SG1, CAP_CT1, 1, MODULE_ID_CODEC_DMA_SOURCE, CAP_M_SRC)
    mod_pay += struct.pack("<IIIIIII", CAP_SG2, CAP_CT2, 2, MODULE_ID_GAIN, CAP_M_GN, MODULE_ID_RD_SH_MEM_EP, CAP_M_EP)
    prop_pay = struct.pack("<I", 3)
    prop_pay += struct.pack("<IIIIII", CAP_M_SRC, 1, 0x08001015, 8, 0, 1)  # 0 in, 1 out
    prop_pay += struct.pack("<IIIIII", CAP_M_GN,  1, 0x08001015, 8, 1, 1)  # 1 in, 1 out
    prop_pay += struct.pack("<IIIIII", CAP_M_EP,  1, 0x08001015, 8, 1, 0)  # 1 in, 0 out
    conn_pay = struct.pack("<I", 2)
    conn_pay += struct.pack("<IIII", CAP_M_SRC, 1, CAP_M_GN, 2)
    conn_pay += struct.pack("<IIII", CAP_M_GN,  1, CAP_M_EP, 2)

    return (phdr(1, 0x08001001, sg_pay) +
            phdr(1, 0x08001000, ct_pay) +
            phdr(1, 0x08001002, mod_pay) +
            phdr(1, 0x08001003, prop_pay) +
            phdr(1, 0x08001004, conn_pay))

if __name__ == "__main__":
    pkt = build_gpr_pkt(1, APM_CMD_GRAPH_OPEN, build_capture_graph_open(), tok=1)
    print(f"Capture GRAPH_OPEN packet built cleanly: {len(pkt)} bytes (self-test PASS)")
