/* SPDX-License-Identifier: MIT
 * OpenVpu.sys — Internal Driver Definitions for SM8550 Qualcomm Iris VPU30
 */
#ifndef OPEN_VPU_INTERNAL_H
#define OPEN_VPU_INTERNAL_H

#include <ntddk.h>
#include "../include/open_vpu_ioctl.h"

#define VPU_POOL_TAG                  'upVO' /* 'OVpu' */
#define VPU_MAX_SESSIONS              16u
#define VPU_MAX_IO_BUFS               16u
#define VPU_MAX_INT_BUFS              16u
#define VPU_NUM_VPP_PIPES             4u     /* SM8550 VPU30 = 4 VPP pipes */

/* ---------------- Physical Memory Map (SM8550) ---------------- */
#define VPU_GCC_BASE_PA               0x00100000ULL
#define VPU_GCC_SIZE                  0x00080000u
#define VPU_VIDEOCC_BASE_PA           0x0AAF0000ULL
#define VPU_VIDEOCC_SIZE              0x00010000u
#define VPU_IRIS_BASE_PA              0x0AA00000ULL
#define VPU_IRIS_SIZE                 0x000F0000u
#define VPU_SMMU_BASE_PA              0x15000000ULL
#define VPU_SMMU_SIZE                 0x00100000u
#define VPU_VIDEO_MEM_PA              0x9BB00000ULL
#define VPU_VIDEO_MEM_SIZE            0x00700000u

/* ---------------- GCC Video Clocks (offset from 0x00100000) ---------------- */
#define GCC_VIDEO_AHB_CBCR            0x32004u
#define GCC_VIDEO_AXI0_CBCR           0x32018u
#define GCC_VIDEO_XO_CBCR             0x32030u
#define CBCR_CLK_ENABLE               (1u << 0)
#define CBCR_HW_CTL                   (1u << 1)
#define CBCR_ARES                     (1u << 2)
#define CBCR_CLK_OFF                  (1u << 31)

/* ---------------- VideoCC Clocks, PLL0 & GDSCs (offset from 0x0AAF0000) ---------------- */
#define VIDEO_CC_PLL0_BASE            0x0000u
#define PLL_OFF_MODE                  0x00u
#define PLL_OFF_OPMODE                0x04u
#define PLL_OFF_STATE                 0x08u
#define PLL_OFF_STATUS                0x0Cu
#define PLL_OFF_L_VAL                 0x10u
#define PLL_OFF_ALPHA_VAL             0x14u
#define PLL_OFF_USER_CTL              0x18u
#define PLL_OFF_USER_CTL_U            0x1Cu
#define PLL_OFF_CONFIG_CTL            0x20u
#define PLL_OFF_CONFIG_CTL_U          0x24u
#define PLL_OFF_CONFIG_CTL_U1         0x28u
#define PLL_OFF_TEST_CTL              0x2Cu
#define PLL_OFF_TEST_CTL_U            0x30u
#define PLL_OFF_TEST_CTL_U1           0x34u
#define PLL_OFF_TEST_CTL_U2           0x38u

#define PLL_OUTCTRL                   (1u << 0)
#define PLL_RESET_N                   (1u << 2)
#define PLL_LOCK_DET                  (1u << 31)
#define PLL_OPMODE_STANDBY            0x0u
#define PLL_OPMODE_RUN                0x1u
#define PLL_OUT_MASK                  0x7u
#define TRION_PLL_CAL_VAL             0x44u

#define VIDEO_CC_MVS0_CMD_RCGR        0x8000u
#define VIDEO_CC_MVS0_CFG_RCGR        0x8004u
#define VIDEO_CC_MVS0C_GDSCR          0x804Cu
#define VIDEO_CC_MVS0C_CFG_GDSCR      0x8050u
#define VIDEO_CC_MVS0C_CBCR           0x8064u
#define VIDEO_CC_MVS0C_DIV2_CDIVR     0x8070u
#define VIDEO_CC_MVS0_GDSCR           0x80A4u
#define VIDEO_CC_MVS0_CFG_GDSCR       0x80A8u
#define VIDEO_CC_MVS0_CBCR            0x80B8u
#define VIDEO_CC_MVS0_DIV_CDIVR       0x80C4u
#define VIDEO_CC_AHB_CBCR             0x80F4u
#define VIDEO_CC_XO_CBCR              0x8124u
#define VIDEO_CC_SLEEP_CBCR           0x8140u

#define GDSCR_SW_COLLAPSE             (1u << 0)
#define GDSCR_HW_CONTROL              (1u << 1)
#define GDSCR_RETAIN_FF_ENABLE        (1u << 11)
#define GDSCR_CLK_DIS_WAIT_SHIFT      12u
#define GDSCR_EN_FEW_WAIT_SHIFT       16u
#define GDSCR_EN_REST_WAIT_SHIFT      20u
#define GDSCR_PWR_ON                  (1u << 31)
#define CFG_GDSCR_PWR_DOWN_COMPLETE   (1u << 15)
#define CFG_GDSCR_PWR_UP_COMPLETE     (1u << 16)

/* ---------------- Iris VPU30 MMIO (offset from 0x0AA00000) ---------------- */
#define IRIS_VCODEC_SS_IDLE_STATUSN   0x00070u
#define IRIS_AON_MVP_NOC_RESET_REQ    0x1F000u
#define IRIS_AON_MVP_NOC_RESET_ACK    0x1F004u
#define IRIS_CPU_CS_A2HSOFTINTCLR     0xA001Cu
#define IRIS_CTRL_INIT                0xA0048u
#define IRIS_CTRL_STATUS              0xA004Cu
#define IRIS_CTRL_STATUS_PC_READY     0x00000100u
#define IRIS_CTRL_STATUS_IDLE         0x40000000u
#define IRIS_QTBL_INFO                0xA0050u
#define IRIS_QTBL_ADDR                0xA0054u
#define IRIS_CPU_CS_SCIACMDARG3       0xA0058u
#define IRIS_SFR_ADDR                 0xA005Cu
#define IRIS_UC_REGION_ADDR           0xA0064u
#define IRIS_UC_REGION_SIZE           0xA0068u
#define IRIS_CPU_CS_H2XSOFTINTEN      0xA0148u
#define IRIS_CPU_IC_SOFTINT           0xA0150u
#define IRIS_CPU_CS_AHB_BRIDGE_RST    0xA0160u
#define IRIS_CPU_CS_X2RPMH            0xA0168u
#define IRIS_WRAPPER_INTR_STATUS      0xB000Cu
#define IRIS_WRAPPER_INTR_MASK        0xB0010u
#define IRIS_WRAPPER_DBG_LPI_CTRL     0xB0054u
#define IRIS_WRAPPER_DBG_LPI_STAT     0xB0058u
#define IRIS_WRAPPER_CPU_LPI_CTRL     0xB005Cu
#define IRIS_WRAPPER_CPU_LPI_STAT     0xB0060u
#define IRIS_WRAPPER_CORE_PWR_STAT    0xB0080u
#define IRIS_WRAPPER_CORE_CLK_CFG     0xB0088u
#define IRIS_WRAPPER_TZ_CPU_STATUS    0xC0010u
#define IRIS_WRAPPER_TZ_CTL_AXI_CLK   0xC0014u
#define IRIS_WRAPPER_TZ_QNS4_RESET    0xC0018u
#define IRIS_AON_MVP_NOC_LPI_CTRL     0xE0000u
#define IRIS_AON_MVP_NOC_LPI_STAT     0xE0004u

/* ---------------- SCM / PAS Constants ---------------- */
#define IRIS_PAS_ID                   9u
#define SCM_FN_PAS_INIT_IMAGE         0x42000201u
#define SCM_FN_PAS_MEM_SETUP          0x42000202u
#define SCM_FN_PAS_AUTH_AND_RESET     0x42000205u
#define SCM_FN_PAS_SHUTDOWN           0x42000206u
#define SCM_FN_MP_VIDEO_VAR           0x42000C08u
#define QCOM_SCM_INTERRUPTED          1u

/* ---------------- SMMU & IOVA Window ---------------- */
#define VPU_SID_NONPIXEL              0x1940u
#define VPU_SID_PIXEL                 0x1947u
#define VPU_IOVA_BASE                 0x26000000u
#define VPU_IOVA_UC_SIZE              0x01000000u /* 16 MiB reserved for HFI queues + SFR */
#define VPU_IOVA_POOL_BASE            0x27000000u
#define VPU_IOVA_POOL_LIMIT           0xDF000000u /* < 0xE0000000 dma_mask */

/* ---------------- HFI Gen 2 Constants ---------------- */
#define HFI_VIDEO_ARCH_LX             0x1u
#define IFACEQ_NUMQ                   3u
#define IFACEQ_CMDQ_ID                0u
#define IFACEQ_MSGQ_ID                1u
#define IFACEQ_DBGQ_ID                2u
#define IFACEQ_DFLT_QHDR              0x0101u
#define IFACEQ_QUEUE_SIZE             (1024u * 1024u) /* 1 MiB per queue */
#define IFACEQ_SFR_SIZE               4096u
#define IFACEQ_MAX_PKT_SIZE           8192u

/* HFI Packet Ports */
#define HFI_PORT_NONE                 0x00000000u
#define HFI_PORT_BITSTREAM            0x00000001u
#define HFI_PORT_RAW                  0x00000002u

/* HFI Payload Info */
#define HFI_PAYLOAD_NONE              0x00000000u
#define HFI_PAYLOAD_U32               0x00000001u
#define HFI_PAYLOAD_S32               0x00000002u
#define HFI_PAYLOAD_U64               0x00000003u
#define HFI_PAYLOAD_S64               0x00000004u
#define HFI_PAYLOAD_STRUCTURE         0x00000005u
#define HFI_PAYLOAD_BLOB              0x00000006u
#define HFI_PAYLOAD_STRING            0x00000007u
#define HFI_PAYLOAD_Q16               0x00000008u
#define HFI_PAYLOAD_U32_ENUM          0x00000009u
#define HFI_PAYLOAD_32_PACKED         0x0000000Au
#define HFI_PAYLOAD_U32_ARRAY         0x0000000Bu
#define HFI_PAYLOAD_S32_ARRAY         0x0000000Cu
#define HFI_PAYLOAD_64_PACKED         0x0000000Du

/* HFI Host Flags */
#define HFI_HOST_FLAGS_NONE              0x00000000u
#define HFI_HOST_FLAGS_INTR_REQUIRED     0x00000001u
#define HFI_HOST_FLAGS_RESPONSE_REQUIRED 0x00000002u
#define HFI_HOST_FLAGS_NON_DISCARDABLE   0x00000004u
#define HFI_HOST_FLAGS_GET_PROPERTY      0x00000008u

/* HFI Firmware Flags */
#define HFI_FW_FLAGS_SUCCESS          0x00000001u
#define HFI_FW_FLAGS_INFORMATION      0x00000002u
#define HFI_FW_FLAGS_SESSION_ERROR    0x00000004u
#define HFI_FW_FLAGS_SYSTEM_ERROR     0x00000008u

/* HFI Commands */
#define HFI_CMD_BEGIN                 0x01000000u
#define HFI_CMD_INIT                  0x01000001u
#define HFI_CMD_POWER_COLLAPSE        0x01000002u
#define HFI_CMD_OPEN                  0x01000003u
#define HFI_CMD_CLOSE                 0x01000004u
#define HFI_CMD_START                 0x01000005u
#define HFI_CMD_STOP                  0x01000006u
#define HFI_CMD_DRAIN                 0x01000007u
#define HFI_CMD_RESUME                0x01000008u
#define HFI_CMD_BUFFER                0x01000009u
#define HFI_CMD_SUBSCRIBE_MODE        0x0100000Bu
#define HFI_CMD_SETTINGS_CHANGE       0x0100000Cu
#define HFI_CMD_PAUSE                 0x01000011u
#define HFI_CMD_END                   0x01FFFFFFu

/* HFI Properties */
#define HFI_PROP_BEGIN                        0x03000000u
#define HFI_PROP_IMAGE_VERSION                0x03000001u
#define HFI_PROP_INTRA_FRAME_POWER_COLLAPSE   0x03000002u
#define HFI_PROP_UBWC_MAX_CHANNELS            0x03000003u
#define HFI_PROP_UBWC_MAL_LENGTH              0x03000004u
#define HFI_PROP_UBWC_HBB                     0x03000005u
#define HFI_PROP_UBWC_BANK_SWZL_LEVEL1        0x03000006u
#define HFI_PROP_UBWC_BANK_SWZL_LEVEL2        0x03000007u
#define HFI_PROP_UBWC_BANK_SWZL_LEVEL3        0x03000008u
#define HFI_PROP_UBWC_BANK_SPREADING          0x03000009u
#define HFI_PROP_CODEC                        0x03000100u
#define HFI_PROP_COLOR_FORMAT                 0x03000101u
#define HFI_PROP_BITSTREAM_RESOLUTION         0x03000103u
#define HFI_PROP_LINEAR_STRIDE_SCANLINE       0x03000104u
#define HFI_PROP_CROP_OFFSETS                 0x03000105u
#define HFI_PROP_PROFILE                      0x03000107u
#define HFI_PROP_LEVEL                        0x03000108u
#define HFI_PROP_TIER                         0x03000109u
#define HFI_PROP_STAGE                        0x0300010Au
#define HFI_PROP_PIPE                         0x0300010Bu
#define HFI_PROP_FRAME_RATE                   0x0300010Cu
#define HFI_PROP_LUMA_CHROMA_BIT_DEPTH        0x0300010Fu
#define HFI_PROP_CODED_FRAMES                 0x03000120u
#define HFI_PROP_CABAC_SESSION                0x03000121u
#define HFI_PROP_BUFFER_HOST_MAX_COUNT        0x03000123u
#define HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT   0x03000124u
#define HFI_PROP_PIC_ORDER_CNT_TYPE           0x03000128u
#define HFI_PROP_RATE_CONTROL                 0x0300012Au
#define HFI_PROP_TIME_DELTA_BASED_RC          0x0300012Bu
#define HFI_PROP_MIN_QP_PACKED                0x0300012Fu
#define HFI_PROP_MAX_QP_PACKED                0x03000130u
#define HFI_PROP_IR_RANDOM_PERIOD             0x03000131u
#define HFI_PROP_TOTAL_BITRATE                0x0300013Bu
#define HFI_PROP_REQUEST_SYNC_FRAME           0x03000145u
#define HFI_PROP_MAX_GOP_FRAMES               0x03000146u
#define HFI_PROP_MAX_B_FRAMES                 0x03000147u
#define HFI_PROP_SEQ_HEADER_MODE              0x03000149u
#define HFI_PROP_ROTATION                     0x0300014Bu
#define HFI_PROP_FLIP                         0x0300014Cu
#define HFI_PROP_SIGNAL_COLOR_INFO            0x03000155u
#define HFI_PROP_PICTURE_TYPE                 0x03000162u
#define HFI_PROP_DEC_DEFAULT_HEADER           0x03000168u
#define HFI_PROP_NO_OUTPUT                    0x0300016Au
#define HFI_PROP_WORST_COMPRESSION_RATIO      0x03000174u
#define HFI_PROP_WORST_COMPLEXITY_FACTOR      0x03000175u
#define HFI_PROP_RAW_RESOLUTION               0x03000178u
#define HFI_PROP_TOTAL_PEAK_BITRATE           0x0300017Cu
#define HFI_PROP_AV1_FILM_GRAIN_PRESENT       0x03000180u
#define HFI_PROP_AV1_SUPER_BLOCK_ENABLED      0x03000181u
#define HFI_PROP_OPB_ENABLE                   0x03000184u
#define HFI_PROP_UBWC_STRIDE_SCANLINE         0x03000190u
#define HFI_PROP_COMV_BUFFER_COUNT            0x03000193u
#define HFI_PROP_END                          0x03FFFFFFu

#define HFI_SESSION_ERROR_BEGIN               0x04000000u
#define HFI_SESSION_ERROR_END                 0x04FFFFFFu
#define HFI_SYSTEM_ERROR_BEGIN                0x05000000u
#define HFI_SYS_ERROR_WD_TIMEOUT              0x05000001u
#define HFI_SYSTEM_ERROR_END                  0x05FFFFFFu
#define HFI_INFORMATION_BEGIN                 0x06000000u
#define HFI_INFO_UNSUPPORTED                  0x06000001u
#define HFI_INFO_DATA_CORRUPT                 0x06000002u
#define HFI_INFO_BUFFER_OVERFLOW              0x06000004u
#define HFI_INFO_HFI_FLAG_DRAIN_LAST          0x06000006u
#define HFI_INFO_HFI_FLAG_PSC_LAST            0x06000007u
#define HFI_INFORMATION_END                   0x06FFFFFFu

#define HFI_DEFAULT_MAX_HOST_BUF_COUNT        64u
#define HFI_DEFAULT_SIGNAL_COLOR_INFO         ((5u << 26) | 3u) /* UNSPECIFIED video_format=5, MATRIX_RESERVED=3 */

#define HFI_MODE_PORT_SETTINGS_CHANGE         0x00000001u
#define HFI_MODE_PROPERTY                     0x00000002u

#define HFI_SEQ_HEADER_SEPERATE_FRAME         0x00000001u
#define HFI_SEQ_HEADER_JOINED_WITH_1ST_FRAME  0x00000002u
#define HFI_SEQ_HEADER_PREFIX_WITH_SYNC_FRAME 0x00000004u
#define HFI_SYNC_FRAME_WITH_SEQ_HDR           0x00000002u

/* HFI Buffer Types */
#define HFI_BUFFER_BITSTREAM                  0x00000001u
#define HFI_BUFFER_RAW                        0x00000002u
#define HFI_BUFFER_PARTIAL_DATA               0x00000005u
#define HFI_BUFFER_DPB                        0x00000006u
#define HFI_BUFFER_BIN                        0x00000007u
#define HFI_BUFFER_LINE                       0x00000008u
#define HFI_BUFFER_ARP                        0x00000009u
#define HFI_BUFFER_COMV                       0x0000000Au
#define HFI_BUFFER_NON_COMV                   0x0000000Bu
#define HFI_BUFFER_PERSIST                    0x0000000Cu
#define HFI_BUFFER_VPSS                       0x0000000Du

/* HFI Buffer Flags */
#define HFI_BUF_HOST_FLAG_RELEASE             0x00000001u
#define HFI_BUF_HOST_FLAG_CODEC_CONFIG        0x00000100u
#define HFI_BUF_HOST_FLAGS_CB_NON_SECURE      0x00000200u
#define HFI_BUF_FW_FLAG_RELEASE_DONE          0x00000001u
#define HFI_BUF_FW_FLAG_LAST                  0x10000000u
#define HFI_BUF_FW_FLAG_PSC_LAST              0x20000000u

/* Align / Helper Macros */
#define VPU_ALIGN(x, a)      (((x) + ((a) - 1u)) & ~((a) - 1u))
#define VPU_DIV_UP(x, d)     (((x) + (d) - 1u) / (d))
#define VPU_MAX(a, b)        (((a) > (b)) ? (a) : (b))
#define VPU_MIN(a, b)        (((a) < (b)) ? (a) : (b))

/* ---------------- Wire Structures (exact match to Linux iris_hfi_queue.h & gen2) ---------------- */
typedef struct _HFI_QUEUE_HEADER {
    ULONG  Status;
    ULONG  StartAddr;
    USHORT QueueType;
    USHORT HeaderType;
    ULONG  QSize;
    ULONG  PktSize;
    ULONG  PktDropCnt;
    ULONG  RxWm;
    ULONG  TxWm;
    ULONG  RxReq;
    ULONG  TxReq;
    ULONG  RxIrqStatus;
    ULONG  TxIrqStatus;
    ULONG  ReadIdx;
    ULONG  WriteIdx;
} HFI_QUEUE_HEADER;

typedef struct _HFI_QUEUE_TABLE_HEADER {
    ULONG            Version;
    ULONG            Size;
    ULONG            Qhdr0Offset;
    ULONG            QhdrSize;
    ULONG            NumQ;
    ULONG            NumActiveQ;
    PVOID            DeviceAddr;
    CHAR             Name[256];
    HFI_QUEUE_HEADER QHdr[IFACEQ_NUMQ];
} HFI_QUEUE_TABLE_HEADER;

typedef struct _HFI_HEADER {
    ULONG Size;
    ULONG SessionId;
    ULONG HeaderId;
    ULONG Reserved[4];
    ULONG NumPackets;
} HFI_HEADER;

typedef struct _HFI_PACKET {
    ULONG Size;
    ULONG Type;
    ULONG Flags;
    ULONG PayloadInfo;
    ULONG Port;
    ULONG PacketId;
    ULONG Reserved[2];
    ULONG Payload[1];
} HFI_PACKET;

typedef struct _HFI_BUFFER {
    ULONG     Type;
    ULONG     Index;
    ULONGLONG BaseAddress;
    ULONG     AddrOffset;
    ULONG     BufferSize;
    ULONG     DataOffset;
    ULONG     DataSize;
    ULONGLONG Timestamp;
    ULONG     Flags;
    ULONG     Reserved[5];
} HFI_BUFFER;

typedef struct _HFI_DEBUG_HEADER {
    ULONG Size;
    ULONG DebugLevel;
    ULONG Reserved[2];
} HFI_DEBUG_HEADER;

/* ---------------- SMC Wrapper ---------------- */
typedef struct _VPU_SMC_ARGS {
    ULONG_PTR Arg0, Arg1, Arg2, Arg3, Arg4, Arg5, Arg6, Arg7;
} VPU_SMC_ARGS;

VOID VpuArmCallSmc(VPU_SMC_ARGS *Args);

/* ---------------- DMA Buffer Allocation ---------------- */
typedef struct _VPU_DMA_BUF {
    PVOID      CpuVa;
    PMDL       Mdl;
    ULONGLONG  PhysAddr;         /* nonzero if contiguous */
    ULONG      Iova;
    ULONG      Size;             /* page-aligned allocation size */
    BOOLEAN    Contiguous;
} VPU_DMA_BUF;

/* ---------------- SMMU State ---------------- */
#define VPU_MAX_IOVA_REGIONS  256u

typedef struct _VPU_IOVA_REGION {
    ULONG   Base;
    ULONG   Size;
    BOOLEAN InUse;
} VPU_IOVA_REGION;

typedef struct _VPU_SMMU_STATE {
    volatile ULONG  *Base;
    BOOLEAN          Initialized;
    ULONG            CbIndex;
    ULONG            SmrSlotNonPixel;
    ULONG            SmrSlotPixel;
    ULONG            SavedSmrNonPixel;
    ULONG            SavedS2crNonPixel;
    ULONG            SavedSmrPixel;
    ULONG            SavedS2crPixel;

    /* 39-bit Stage-1 4KB page tables: L1 (1 pg) + L2[4] (4 pgs) + on-demand L3[4][512] */
    ULONGLONG       *L1Va;
    ULONGLONG        L1Pa;
    ULONGLONG       *L2Va[4];
    ULONGLONG        L2Pa[4];
    ULONGLONG       *L3Va[4][512];
    ULONGLONG        L3Pa[4][512];

    KSPIN_LOCK       Lock;
    ULONG            NextIovaCursor;
    VPU_IOVA_REGION  Regions[VPU_MAX_IOVA_REGIONS];
    ULONGLONG        AllocatedBytes;
} VPU_SMMU_STATE;

/* ---------------- Buffer Types (Internal) ---------------- */
typedef enum _VPU_BUF_KIND {
    VPU_BUF_INPUT = 0,
    VPU_BUF_OUTPUT,
    VPU_BUF_BIN,
    VPU_BUF_COMV,
    VPU_BUF_NON_COMV,
    VPU_BUF_LINE,
    VPU_BUF_DPB,
    VPU_BUF_PERSIST,
    VPU_BUF_ARP,
    VPU_BUF_VPSS,
    VPU_BUF_PARTIAL,
    VPU_BUF_SCRATCH_2,
    VPU_BUF_KIND_MAX
} VPU_BUF_KIND;

typedef struct _VPU_IO_SLOT {
    VPU_DMA_BUF  Dma;
    ULONG        Index;
    BOOLEAN      InFirmware;
    BOOLEAN      Ready;          /* for output: filled by FW, waiting for userspace dequeue */
    ULONG        DataSize;
    ULONG        DataOffset;
    ULONGLONG    TimestampNs;
    ULONG        Flags;
    ULONG        PictureType;
    ULONG        OrderSeq;
} VPU_IO_SLOT;

typedef struct _VPU_SUBCR_PARAMS {
    ULONG BitstreamResolution;
    ULONG CropOffsets[2];
    ULONG BitDepth;
    ULONG CodedFrames;
    ULONG FwMinCount;
    ULONG PicOrderCnt;
    ULONG ColorInfo;
    ULONG Profile;
    ULONG Level;
    ULONG Tier;
    ULONG FilmGrain;
    ULONG SuperBlock;
} VPU_SUBCR_PARAMS;

/* ---------------- Per-Session Context ---------------- */
typedef struct _VPU_SESSION {
    BOOLEAN          InUse;
    ULONG            SessionId;
    PFILE_OBJECT     OwnerFile;
    KMUTEX           Lock;

    ULONG            Codec;          /* VPU_CODEC_ID */
    BOOLEAN          IsEncode;
    ULONG            PixelFormat;    /* VPU_PIXFMT_NV12 or P010 */
    ULONG            Width;
    ULONG            Height;
    ULONG            AlignedWidth;
    ULONG            AlignedHeight;
    ULONG            StrideY;
    ULONG            ScanlinesY;
    ULONG            StrideUV;
    ULONG            ScanlinesUV;
    USHORT           CropLeft;
    USHORT           CropTop;
    USHORT           CropWidth;
    USHORT           CropHeight;

    ULONG            Bitrate;
    ULONG            FpsNum;
    ULONG            FpsDen;
    ULONG            GopLength;
    ULONG            RcMode;
    ULONG            Profile;
    ULONG            Level;
    ULONG            Tier;
    ULONG            Stage;
    ULONG            Pipe;
    BOOLEAN          LowLatency;
    BOOLEAN          PrependSpsPps;
    ULONG            QpMin;
    ULONG            QpMax;

    /* State flags */
    BOOLEAN          InputStarted;
    BOOLEAN          OutputStarted;
    BOOLEAN          IpscPending;
    BOOLEAN          InputPaused;
    BOOLEAN          OutputPaused;
    BOOLEAN          DrainPending;
    BOOLEAN          DrainDone;
    BOOLEAN          ErrorState;
    BOOLEAN          FmtChanged;
    ULONG            LastErrorCode;
    ULONG            FwMinCount;
    ULONG            DrainDiagCount;
    ULONG            InputFramesQueued;
    ULONG            OutputFramesReceived;
    volatile LONG    DeqTimeoutCount;

    VPU_SUBCR_PARAMS SrcSubcr;
    VPU_SUBCR_PARAMS DstSubcr;
    ULONG            LastPicType;
    ULONG            NextOutSeq;

    /* IO Buffer Pools */
    ULONG            InCount;
    ULONG            InBufSize;
    VPU_IO_SLOT      InSlots[VPU_MAX_IO_BUFS];
    KEVENT           InFreeEvent;

    ULONG            OutCount;
    ULONG            OutBufSize;
    VPU_IO_SLOT      OutSlots[VPU_MAX_IO_BUFS];
    KEVENT           OutReadyEvent;

    /* Internal Firmware Buffers */
    VPU_DMA_BUF      PersistBuf;
    VPU_DMA_BUF      ArpBuf;
    VPU_DMA_BUF      BinBuf;
    VPU_DMA_BUF      ComvBuf;
    VPU_DMA_BUF      NonComvBuf;
    VPU_DMA_BUF      LineBuf;
    VPU_DMA_BUF      PartialBuf;
    VPU_DMA_BUF      VpssBuf;
    VPU_DMA_BUF      Scratch2Buf;
    ULONG            DpbCount;
    VPU_DMA_BUF      DpbBufs[VPU_MAX_INT_BUFS];
    ULONG            RetiredCount;
    VPU_DMA_BUF      RetiredBufs[VPU_MAX_INT_BUFS];

    /* Sync events for HFI commands */
    KEVENT           CmdDoneEvent;
    KEVENT           DrcEvent;
    BOOLEAN          CmdOk;
    BOOLEAN          IpscPropsSet;
    BOOLEAN          OpscPropsSet;
} VPU_SESSION;

/* ---------------- Global Driver / Device Context ---------------- */
typedef struct _VPU_IFACE_Q {
    HFI_QUEUE_HEADER *QHdr;
    ULONG             DeviceAddr;
    PUCHAR            KernelVa;
} VPU_IFACE_Q;

typedef struct _VPU_CONTEXT {
    PDEVICE_OBJECT   DeviceObject;
    KMUTEX           LifecycleLock;  /* PASSIVE_LEVEL lock serializing boot/shutdown/standby/open/status */
    KMUTEX           CoreLock;

    /* Lifecycle, Shutdown & Modern Standby Power State */
    BOOLEAN          ShutdownRegistered;
    volatile LONG    SystemShuttingDown;
    BOOLEAN          StandbyPoweredOff;
    WCHAR            LastFwPath[260];
    ULONG            LastTargetMhz;
    PVOID            PowerCallbackHandle;
    PIO_WORKITEM     StandbyWorkItem;
    KSPIN_LOCK       StandbyWorkLock;
    BOOLEAN          StandbyWorkQueued;
    BOOLEAN          Unloading;
    KEVENT           StandbyWorkDoneEvent;
    volatile LONG    DisplayState;

    /* MMIO mappings */
    volatile ULONG  *GccBase;
    volatile ULONG  *VideoCcBase;
    volatile ULONG  *IrisBase;

    /* Hardware/Power State */
    ULONG            ClockState;
    ULONG            GdscState;
    ULONG            Pll0RateMhz;
    BOOLEAN          Booted;
    BOOLEAN          FwRunning;
    ULONG            LastBootStep;
    NTSTATUS         LastBootError;
    CHAR             FwVersion[128];

    /* SMMU */
    VPU_SMMU_STATE   Smmu;

    /* HFI Shared Queues & SFR */
    VPU_DMA_BUF      QueueMem;       /* QueueTable + 3 * 1 MiB queues + 4 KiB SFR */
    ULONG            QueueRegionSize;
    ULONG            SfrIova;
    PUCHAR           SfrVa;
    VPU_IFACE_Q      CmdQ;
    VPU_IFACE_Q      MsgQ;
    VPU_IFACE_Q      DbgQ;
    KSPIN_LOCK       CmdQLock;
    ULONG            HeaderId;
    ULONG            PacketId;

    /* Core init sync & response worker thread */
    KEVENT           SysInitEvent;
    BOOLEAN          SysInitOk;
    KEVENT           ImgVerEvent;
    KEVENT           StopThreadEvent;
    KEVENT           WakeThreadEvent;
    volatile LONG    StopThread;
    HANDLE           RespThreadHandle;
    PETHREAD         RespThreadObj;
    PUCHAR           RespScratch;

    /* Sessions */
    ULONG            NextSessionId;
    ULONG            ActiveSessions;
    volatile LONG    PendingOpenSessionId;
    VPU_SESSION      Sessions[VPU_MAX_SESSIONS];

    /* Stats & diagnostics */
    volatile LONG64  TotalFramesDecoded;
    volatile LONG64  TotalFramesEncoded;
    volatile LONG    DiagMsgLogCount;
} VPU_CONTEXT;

extern VPU_CONTEXT g_Vpu;

/* ---------------- Logging & Time Helpers (vpu_hw.c) ---------------- */
ULONGLONG VpuNowUs(VOID);
VOID      VpuStallUs(ULONG Us);
VOID      VpuSleepMs(ULONG Ms);
VOID      VpuLogInit(VOID);
VOID      VpuLogFlush(VOID);
VOID      VpuLogf(const char *Fmt, ...);

/* ---------------- Hardware / Clock / GDSC / SCM / FW (vpu_hw.c) ---------------- */
NTSTATUS  VpuHwMapMmio(VPU_CONTEXT *Ctx);
VOID      VpuHwUnmapMmio(VPU_CONTEXT *Ctx);
NTSTATUS  VpuHwPowerOn(VPU_CONTEXT *Ctx, ULONG TargetMhz);
NTSTATUS  VpuHwSetPll0Rate(VPU_CONTEXT *Ctx, ULONG TargetMhz);
VOID      VpuHwPowerOff(VPU_CONTEXT *Ctx);
NTSTATUS  VpuHwSwitchToHwMode(VPU_CONTEXT *Ctx);
NTSTATUS  VpuHwLoadAndAuthFirmware(VPU_CONTEXT *Ctx, PCWSTR FwPath);
VOID      VpuHwUnloadFirmware(VPU_CONTEXT *Ctx);
NTSTATUS  VpuHwBootFirmware(VPU_CONTEXT *Ctx);
BOOLEAN   VpuHwWaitPowerCollapseReady(VPU_CONTEXT *Ctx, BOOLEAN AfterPcCmd);
VOID      VpuHwRaiseInterrupt(VPU_CONTEXT *Ctx);
ULONG     VpuHwClearInterrupt(VPU_CONTEXT *Ctx);
VOID      VpuHwDumpDiag(VPU_CONTEXT *Ctx, const char *Tag);
ULONG_PTR VpuScmCall(ULONG Fn, ULONG_PTR ArgInfo, ULONG_PTR A0, ULONG_PTR A1, ULONG_PTR A2, ULONG_PTR A3, ULONG_PTR *Res1);

/* ---------------- SMMU (vpu_smmu.c) ---------------- */
NTSTATUS  VpuSmmuInit(VPU_CONTEXT *Ctx);
VOID      VpuSmmuDeinit(VPU_CONTEXT *Ctx);
NTSTATUS  VpuSmmuMapPages(VPU_SMMU_STATE *Smmu, ULONG Iova, ULONGLONG *PhysPages, ULONG PageCount, BOOLEAN Coherent);
VOID      VpuSmmuUnmapPages(VPU_SMMU_STATE *Smmu, ULONG Iova, ULONG PageCount);
ULONG     VpuSmmuAllocIova(VPU_SMMU_STATE *Smmu, ULONG Size);
VOID      VpuSmmuFreeIova(VPU_SMMU_STATE *Smmu, ULONG Iova);
VOID      VpuSmmuReadFaults(VPU_SMMU_STATE *Smmu, PULONG OutCbFsr, PULONG OutGfsr);
VOID      VpuSmmuReadFaultsEx(VPU_SMMU_STATE *Smmu, PULONG OutCbFsr, PULONG OutGfsr, PULONGLONG OutCbFar, PULONG OutCbFsynr0);

/* ---------------- DMA & VPU30 Buffer Sizing (vpu_buf.c) ---------------- */
NTSTATUS  VpuDmaAlloc(VPU_CONTEXT *Ctx, ULONG Size, ULONG FixedIova, BOOLEAN Contiguous, VPU_DMA_BUF *OutBuf);
VOID      VpuDmaFree(VPU_CONTEXT *Ctx, VPU_DMA_BUF *Buf);
ULONG     VpuCalcYuvSizeNv12(ULONG Width, ULONG Height);
ULONG     VpuCalcYuvSizeP010(ULONG Width, ULONG Height);
ULONG     VpuCalcYuvSizeQc08c(ULONG Width, ULONG Height);
ULONG     VpuCalcYuvSizeQc10c(ULONG Width, ULONG Height);
ULONG     VpuCalcBitstreamSize(BOOLEAN IsEncode, ULONG Codec, ULONG Width, ULONG Height, ULONG RcMode);
ULONG     VpuCalcInternalBufSize(const VPU_SESSION *Sess, VPU_BUF_KIND Kind);
ULONG     VpuCalcInternalBufCount(const VPU_SESSION *Sess, VPU_BUF_KIND Kind);

/* ---------------- HFI Gen 2 Engine & Sessions (vpu_hfi.c) ---------------- */
NTSTATUS  VpuHfiBoot(VPU_CONTEXT *Ctx, PCWSTR FwPath, ULONG TargetMhz, BOOLEAN ForceReboot);
VOID      VpuHfiShutdown(VPU_CONTEXT *Ctx);
VOID      VpuHfiIdlePowerOff(VPU_CONTEXT *Ctx);
VOID      VpuScheduleStandbyPowerOff(VPU_CONTEXT *Ctx);
NTSTATUS  VpuHfiOpenSession(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner, const VPU_OPEN_SESSION_REQ *Req, VPU_OPEN_SESSION_RSP *Rsp);
NTSTATUS  VpuHfiCloseSession(VPU_CONTEXT *Ctx, ULONG SessionId, PFILE_OBJECT Owner);
VOID      VpuHfiCloseSessionsForFile(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner);
NTSTATUS  VpuHfiQueueInput(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner, const VPU_QUEUE_INPUT_REQ *Req, const UCHAR *Data, ULONG MaxDataLen);
NTSTATUS  VpuHfiDequeueOutput(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner, const VPU_DEQUEUE_OUTPUT_REQ *Req, PUCHAR OutBuf, ULONG OutBufLen, PULONG OutWritten);
NTSTATUS  VpuHfiDrainSession(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner, ULONG SessionId, ULONG TimeoutMs);
NTSTATUS  VpuHfiFlushSession(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner, ULONG SessionId, ULONG TimeoutMs);
NTSTATUS  VpuHfiSetParam(VPU_CONTEXT *Ctx, PFILE_OBJECT Owner, const VPU_SET_PARAM_REQ *Req);

#endif /* OPEN_VPU_INTERNAL_H */
