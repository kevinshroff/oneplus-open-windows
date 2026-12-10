/*
 * OpenHexagonRpcd — Windows 11 ARM64 FastRPC sensors_pd reverse-RPC listener daemon
 * for OnePlus Open (Qualcomm SM8550).
 *
 * Bridges ADSP sensors_pd (via OpenChargerKeeper fastrpcglink-apps-dsp + SMMU CB 13)
 * to C:\OpenG81\persist so sensors_pd loads its registry/calibration and brings up
 * SNS_CLIENT_SVC (IPCRTR service 400) for lsm6dsv_0 -> OpenAccelHid.sys autorotate.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* ---- OpenChargerKeeper IOCTLs ---- */
#define IOCTL_CK_FRPC_INFO   0x0022601Cu
#define IOCTL_CK_FRPC_SEND   0x0022A020u
#define IOCTL_CK_FRPC_READ   0x00226024u
#define IOCTL_CK_SHM_WRITE   0x0022A034u
#define IOCTL_CK_SMMU_ADSP   0x0022E038u
#define IOCTL_CK_HYP_ASSIGN  0x0022E03Cu

/* Upper 24 KB of FrpcBuf (0xA000..0xFFFF) is reserved for FastRPC so it never collides with OpenAudio PCM (0x0000..0x9600) */
#define FRPC_SHM_BASE_OFF    0xA000u
#define FRPC_IOVA_BASE       ((3ULL << 32) | 0x6000A000ULL)
#define FRPC_META_OFF        0x0000u
#define FRPC_DATA_OFF        0x0400u
#define FRPC_MAX_DATA        0x5A00u

#define FASTRPC_INIT_HANDLE          1u
#define FASTRPC_STATIC_HANDLE_REMOTECTL 0u
#define FASTRPC_RMID_INIT_ATTACH     0u
#define FASTRPC_RMID_INIT_ATTACH_SNS 8u
#define SENSORS_PD_DOMAIN            0u /* ROOT_PD = 0 */

#define FASTRPC_SCALARS(method, inbufs, outbufs) \
    ((((uint32_t)(method) & 0xFFu) << 24) | (((uint32_t)(inbufs) & 0xFFu) << 16) | (((uint32_t)(outbufs) & 0xFFu) << 8))

/* apps_std method IDs (Qualcomm Hexagon remote_filesystem / apps_std.idl) */
#define APPS_STD_FOPEN                 0u
#define APPS_STD_FREOPEN               1u
#define APPS_STD_FFLUSH                2u
#define APPS_STD_FCLOSE                3u
#define APPS_STD_FREAD                 4u
#define APPS_STD_FWRITE                5u
#define APPS_STD_FGETPOS               6u
#define APPS_STD_FSETPOS               7u
#define APPS_STD_FTELL                 8u
#define APPS_STD_FSEEK                 9u
#define APPS_STD_REWIND                10u
#define APPS_STD_FLEN                  11u
#define APPS_STD_FEOF                  12u
#define APPS_STD_FERROR                13u
#define APPS_STD_CLEARERR              14u
#define APPS_STD_FPRINT_LOG            15u
#define APPS_STD_GETENV                16u
#define APPS_STD_SETENV                17u
#define APPS_STD_UNSETENV              18u
#define APPS_STD_FOPEN_WITH_ENV        19u
#define APPS_STD_GET_SEARCH_PATHS_ENV  20u
#define APPS_STD_FGETS                 21u
#define APPS_STD_STAT                  22u
#define APPS_STD_FTRUNC                23u
#define APPS_STD_OPENDIR               24u
#define APPS_STD_CLOSEDIR              25u
#define APPS_STD_READDIR               26u
#define APPS_STD_MKDIR                 27u
#define APPS_STD_RM                    28u

#pragma pack(push, 1)
typedef struct {
    int32_t  pid;
    int32_t  tid;
    uint64_t ctx;
    uint32_t handle;
    uint32_t sc;
    uint64_t addr;
    uint64_t size;
} FASTRPC_MSG;

typedef struct {
    uint64_t pv;
    uint64_t len;
} FASTRPC_REMOTE_ARG;

typedef struct {
    uint32_t num;
    uint32_t pgidx;
} FASTRPC_INVOKE_BUF;

typedef struct {
    uint64_t addr;
    uint64_t size;
} FASTRPC_PHY_PAGE;
#pragma pack(pop)

typedef struct {
    void    *ptr;
    uint32_t len;
} RPC_BUF;

static HANDLE g_Ck = INVALID_HANDLE_VALUE;
static uint32_t g_CtxSeq = 1;
static int32_t g_Pid = 1010;
static char g_RootDir[MAX_PATH] = "C:\\OpenG81\\persist";

#define MAX_OPEN_FILES 64
static FILE *g_Files[MAX_OPEN_FILES];

static int ShmWrite(uint32_t relOff, const void *data, uint32_t len) {
    uint32_t absOff = FRPC_SHM_BASE_OFF + relOff;
    uint8_t *buf = (uint8_t*)malloc(4u + len);
    if (!buf) return 0;
    memcpy(buf, &absOff, 4);
    if (len > 0 && data) memcpy(buf + 4, data, len);
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(g_Ck, IOCTL_CK_SHM_WRITE, buf, 4u + len, NULL, 0, &ret, NULL);
    free(buf);
    return ok ? 1 : 0;
}

static int ShmRead(uint32_t relOff, void *out, uint32_t len) {
    uint8_t full[65536];
    DWORD ret = 0;
    if (!DeviceIoControl(g_Ck, IOCTL_CK_FRPC_READ, NULL, 0, full, sizeof(full), &ret, NULL)) return 0;
    uint32_t absOff = FRPC_SHM_BASE_OFF + relOff;
    if (absOff + len > ret) return 0;
    memcpy(out, full + absOff, len);
    return 1;
}

static uint32_t GetFrpcRspCount(int32_t *lastRetval, uint64_t *lastCtx) {
    uint8_t info[256];
    DWORD ret = 0;
    memset(info, 0, sizeof(info));
    if (!DeviceIoControl(g_Ck, IOCTL_CK_FRPC_INFO, NULL, 0, info, sizeof(info), &ret, NULL) || ret < 40)
        return 0;
    uint32_t cnt = 0;
    memcpy(&cnt, info + 20, 4);
    if (lastRetval) memcpy(lastRetval, info + 28, 4);
    if (lastCtx)    memcpy(lastCtx,    info + 32, 8);
    return cnt;
}

static int FastRpcInvoke(uint32_t handle, uint32_t sc, RPC_BUF *inBufs, uint32_t nIn, RPC_BUF *outBufs, uint32_t nOut, int32_t *retvalOut) {
    uint32_t totalBufs = nIn + nOut;
    if (totalBufs > 16) return -1;

    uint32_t outOffs[16];
    uint32_t metaSize = 0;
    if (totalBufs > 0) {
        uint8_t meta[1024];
        memset(meta, 0, sizeof(meta));
        FASTRPC_REMOTE_ARG *rpra = (FASTRPC_REMOTE_ARG*)meta;
        FASTRPC_INVOKE_BUF *list = (FASTRPC_INVOKE_BUF*)(meta + totalBufs * sizeof(FASTRPC_REMOTE_ARG));
        FASTRPC_PHY_PAGE *pages  = (FASTRPC_PHY_PAGE*)((uint8_t*)list + totalBufs * sizeof(FASTRPC_INVOKE_BUF));

        for (uint32_t i = 0; i < totalBufs; i++) {
            RPC_BUF *b = (i < nIn) ? &inBufs[i] : &outBufs[i - nIn];
            uint32_t curOff = 0x1000u * (i + 1u);
            if (curOff + b->len > 0x6000u) return -2;
            rpra[i].pv    = 0;
            rpra[i].len   = b->len;
            list[i].num   = (b->len > 0) ? 1u : 0u;
            list[i].pgidx = i;
            pages[i].addr = FRPC_IOVA_BASE + curOff;
            pages[i].size = b->len;
            if (i < nIn && b->len > 0 && b->ptr) {
                if (!ShmWrite(curOff, b->ptr, b->len)) return -3;
            } else if (i >= nIn) {
                outOffs[i - nIn] = curOff;
            }
        }

        metaSize = (totalBufs * (uint32_t)(sizeof(FASTRPC_REMOTE_ARG) + sizeof(FASTRPC_INVOKE_BUF) + sizeof(FASTRPC_PHY_PAGE)) + 127u) & ~127u;
        if (!ShmWrite(FRPC_META_OFF, meta, metaSize)) return -4;
    }

    uint32_t preCnt = GetFrpcRspCount(NULL, NULL);
    FASTRPC_MSG msg;
    memset(&msg, 0, sizeof(msg));
    msg.pid    = g_Pid;
    msg.tid    = g_Pid;
    msg.ctx    = (((uint64_t)(++g_CtxSeq)) << 4) | SENSORS_PD_DOMAIN;
    msg.handle = handle;
    msg.sc     = sc;
    msg.addr   = (totalBufs > 0) ? (FRPC_IOVA_BASE + FRPC_META_OFF) : 0ULL;
    msg.size   = metaSize;

    DWORD ret = 0;
    if (!DeviceIoControl(g_Ck, IOCTL_CK_FRPC_SEND, &msg, sizeof(msg), NULL, 0, &ret, NULL)) return -5;

    for (int t = 0; t < 100; t++) {
        Sleep(20);
        int32_t rv = 0; uint64_t rctx = 0;
        uint32_t cnt = GetFrpcRspCount(&rv, &rctx);
        if (cnt > preCnt) {
            if (retvalOut) *retvalOut = rv;
            for (uint32_t i = 0; i < nOut; i++) {
                if (outBufs[i].len > 0 && outBufs[i].ptr) {
                    ShmRead(outOffs[i], outBufs[i].ptr, outBufs[i].len);
                }
            }
            return 0;
        }
    }
    return -6; /* timeout */
}

static void MapPersistPath(const char *dspPath, char *winPath, size_t winCap) {
    const char *p = dspPath;
    if (strncmp(p, "/mnt/vendor/persist/", 20) == 0) p += 20;
    else if (strncmp(p, "/vendor/etc/", 12) == 0)    p += 12;
    else if (strncmp(p, "/persist/", 9) == 0)        p += 9;
    else if (*p == '/')                              p += 1;
    snprintf(winPath, winCap, "%s\\%s", g_RootDir, p);
    for (char *c = winPath; *c; c++) { if (*c == '/') *c = '\\'; }
}

static int HandleAppsStd(uint32_t sc, uint8_t *inData, uint32_t inLen, uint8_t *outData, uint32_t *outLen) {
    uint32_t method = (sc >> 24) & 0xFFu;
    *outLen = 0;
    switch (method) {
    case APPS_STD_FOPEN: {
        const char *name = (const char*)inData;
        const char *mode = name + strlen(name) + 1;
        char path[MAX_PATH];
        MapPersistPath(name, path, sizeof(path));
        FILE *f = fopen(path, (mode && mode[0]) ? mode : "rb");
        if (!f) return -1;
        for (int i = 1; i < MAX_OPEN_FILES; i++) {
            if (!g_Files[i]) {
                g_Files[i] = f;
                uint32_t fd = (uint32_t)i;
                memcpy(outData, &fd, 4);
                *outLen = 4;
                return 0;
            }
        }
        fclose(f);
        return -1;
    }
    case APPS_STD_FCLOSE: {
        if (inLen < 4) return -1;
        uint32_t fd = *(uint32_t*)inData;
        if (fd > 0 && fd < MAX_OPEN_FILES && g_Files[fd]) {
            fclose(g_Files[fd]);
            g_Files[fd] = NULL;
            return 0;
        }
        return -1;
    }
    case APPS_STD_FREAD: {
        if (inLen < 8) return -1;
        uint32_t fd = *(uint32_t*)(inData + 0);
        uint32_t req = *(uint32_t*)(inData + 4);
        if (fd == 0 || fd >= MAX_OPEN_FILES || !g_Files[fd]) return -1;
        if (req > 16384) req = 16384;
        size_t got = fread(outData + 8, 1, req, g_Files[fd]);
        uint32_t got32 = (uint32_t)got;
        uint32_t eof32 = feof(g_Files[fd]) ? 1u : 0u;
        memcpy(outData + 0, &got32, 4);
        memcpy(outData + 4, &eof32, 4);
        *outLen = 8u + got32;
        return 0;
    }
    case APPS_STD_FLEN: {
        if (inLen < 4) return -1;
        uint32_t fd = *(uint32_t*)inData;
        if (fd == 0 || fd >= MAX_OPEN_FILES || !g_Files[fd]) return -1;
        long cur = ftell(g_Files[fd]);
        fseek(g_Files[fd], 0, SEEK_END);
        uint64_t sz = (uint64_t)ftell(g_Files[fd]);
        fseek(g_Files[fd], cur, SEEK_SET);
        memcpy(outData, &sz, 8);
        *outLen = 8;
        return 0;
    }
    case APPS_STD_FSEEK: {
        if (inLen < 12) return -1;
        uint32_t fd = *(uint32_t*)(inData + 0);
        int32_t off = *(int32_t*)(inData + 4);
        int32_t wh  = *(int32_t*)(inData + 8);
        if (fd == 0 || fd >= MAX_OPEN_FILES || !g_Files[fd]) return -1;
        return fseek(g_Files[fd], off, wh) == 0 ? 0 : -1;
    }
    case APPS_STD_GETENV: {
        const char *var = (const char*)inData;
        if (strcmp(var, "ADSP_LIBRARY_PATH") == 0 || strcmp(var, "DSP_LIBRARY_PATH") == 0) {
            uint32_t l = (uint32_t)strlen(g_RootDir) + 1u;
            memcpy(outData, g_RootDir, l);
            *outLen = l;
            return 0;
        }
        return -1;
    }
    default:
        return -1;
    }
}

static int RemotectlOpen(const char *name, uint32_t *handleOut) {
    uint32_t nameLen = (uint32_t)strlen(name) + 1u;
    char errStr[128];
    memset(errStr, 0, sizeof(errStr));
    uint32_t hdr[2] = { nameLen, (uint32_t)sizeof(errStr) };
    uint32_t outHdr[2] = { 0u, 0u };
    RPC_BUF inB[2]  = { { hdr, sizeof(hdr) }, { (void*)name, nameLen } };
    RPC_BUF outB[2] = { { outHdr, sizeof(outHdr) }, { errStr, sizeof(errStr) } };
    int32_t rv = -1;
    int rc = FastRpcInvoke(FASTRPC_STATIC_HANDLE_REMOTECTL, FASTRPC_SCALARS(0, 2, 2), inB, 2, outB, 2, &rv);
    if (rc != 0 || rv != 0) {
        printf("remotectl_open(%s) failed rc=%d rv=0x%X err=%s\n", name, rc, (uint32_t)rv, errStr);
        fflush(stdout);
        return -1;
    }
    *handleOut = outHdr[0];
    printf("remotectl_open(%s) -> handle=0x%X\n", name, *handleOut);
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1) strncpy(g_RootDir, argv[1], sizeof(g_RootDir) - 1);
    printf("OpenHexagonRpcd starting (persist root=%s)...\n", g_RootDir);

    g_Ck = CreateFileA("\\\\.\\OpenChargerKeeper", GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (g_Ck == INVALID_HANDLE_VALUE) {
        printf("Failed to open \\\\.\\OpenChargerKeeper err=%lu\n", GetLastError());
        return 1;
    }

    /* 1. Bind BOTH stock kalama.dtsi cb10 SIDs (0x1003/0x80 AND 0x1063/0x00) to shared Stage-1 CB 11 */
    uint32_t smmuReq1[3] = { 2u, 0x1003u, 0x0080u };
    uint32_t smmuReq2[3] = { 2u, 0x1063u, 0x0000u };
    uint8_t smmuRsp[256];
    DWORD ret = 0;
    DeviceIoControl(g_Ck, IOCTL_CK_SMMU_ADSP, smmuReq1, sizeof(smmuReq1), smmuRsp, sizeof(smmuRsp), &ret, NULL);
    DeviceIoControl(g_Ck, IOCTL_CK_SMMU_ADSP, smmuReq2, sizeof(smmuReq2), smmuRsp, sizeof(smmuRsp), &ret, NULL);

    g_Pid = (int32_t)GetCurrentProcessId();
    /* 2. Try INIT_CREATE_STATIC (m=8, in=3: {tgid, namelen, 1}, "sensorspd", {iova, size}) */
    const char *pdName = "sensorspd";
    uint32_t pdNameLen = (uint32_t)strlen(pdName) + 1u;
    uint32_t stArgs[3] = { (uint32_t)g_Pid, pdNameLen, 1u };
    uint64_t pgDesc[2] = { FRPC_IOVA_BASE + 0x3000ULL, 4096ULL };
    RPC_BUF att3[3] = { { stArgs, sizeof(stArgs) }, { (void*)pdName, pdNameLen }, { pgDesc, sizeof(pgDesc) } };
    int32_t rv = -1;
    int rc = FastRpcInvoke(FASTRPC_INIT_HANDLE, FASTRPC_SCALARS(8u, 3, 0), att3, 3, NULL, 0, &rv);
    printf("INIT_CREATE_STATIC(m=8, in=3, sensorspd, pgDesc) rc=%d rv=0x%X\n", rc, (uint32_t)rv);
    fflush(stdout);
    if (rc != 0 || rv != 0) {
        uint32_t clientId = (uint32_t)g_Pid;
        RPC_BUF att1[1] = { { &clientId, sizeof(clientId) } };
        rc = FastRpcInvoke(FASTRPC_INIT_HANDLE, FASTRPC_SCALARS(0u, 1, 0), att1, 1, NULL, 0, &rv);
        printf("INIT_ATTACH(m=0, in=1) rc=%d rv=0x%X\n", rc, (uint32_t)rv);
        fflush(stdout);
        if (rc != 0 || rv != 0) return 3;
    }
    printf("Attached to ADSP FastRPC! pid=%d rv=0x%X\n", g_Pid, (uint32_t)rv);
    fflush(stdout);

    /* 3. Initialize adsp_listener_init2 (h=3, m=3) on ROOT_PD (pd=0) */
    uint32_t hListener = 3u;
    rc = FastRpcInvoke(hListener, FASTRPC_SCALARS(3 /*init2*/, 0, 0), NULL, 0, NULL, 0, &rv);
    printf("adsp_listener_init2(h=3,m=3) rc=%d rv=0x%X\n", rc, (uint32_t)rv);
    fflush(stdout);

    uint32_t prevCtx = 0;
    int32_t  prevResult = 0;
    uint8_t  outBuf[4096];
    uint32_t outBufLen = 0;
    uint8_t  inBuf[4096];

    for (int iter = 0; iter < 5; iter++) {
        uint32_t reqHdr[4] = { prevCtx, (uint32_t)prevResult, outBufLen, (uint32_t)sizeof(inBuf) };
        uint32_t rspHdr[4] = { 0, 0, 0, 0 }; /* ctx, handle, sc, bufsLenReq (16B!) */
        RPC_BUF inB[2]  = { { reqHdr, 16u }, { outBuf, outBufLen } };
        RPC_BUF outB[2] = { { rspHdr, 16u }, { inBuf, sizeof(inBuf) } };
        rc = FastRpcInvoke(hListener, FASTRPC_SCALARS(4 /*next2*/, 2, 2), inB, 2, outB, 2, &rv);
        printf("next2[%d]: rc=%d rv=0x%X ctx=0x%X h=0x%X sc=0x%X reqLen=%u\n",
               iter, rc, (uint32_t)rv, rspHdr[0], rspHdr[1], rspHdr[2], rspHdr[3]);
        fflush(stdout);
        if (rc != 0 || rv != 0) {
            Sleep(200);
            continue;
        }
        prevCtx = rspHdr[0];
        uint32_t rSc = rspHdr[2];
        uint32_t rInLen = rspHdr[3];
        if (rInLen > sizeof(inBuf)) rInLen = sizeof(inBuf);
        prevResult = HandleAppsStd(rSc, inBuf, rInLen, outBuf, &outBufLen);
    }
    return 0;
}
