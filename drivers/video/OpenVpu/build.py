#!/usr/bin/env python3
"""Portable cross-build script for OpenVpu (Qualcomm SM8550 Iris VPU30) on Windows 11 ARM64.

Required environment variables (or override defaults):
  LLVM_BIN    Directory containing clang, clang++, lld-link, llvm-readobj
  WDK_ROOT    Extracted Windows Driver Kit root (containing wdk/c/Include/10.0.26100.0/km and sdk/c/Include/...)
  XWIN_ROOT   xwin MSVC CRT + Windows SDK root (containing crt/ and sdk/)
  KM_LIBS     Directory containing ARM64 kernel libs (ntoskrnl.lib, hal.lib, libcntpr.lib, bufferoverflowfastfailk.lib)
  OUT_DIR     Build output directory (default: ./build)
"""
import hashlib
import os
import struct
import subprocess
import sys

SRC = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.abspath(os.environ.get("OUT_DIR", os.path.join(SRC, "build")))
OBJ = os.path.join(OUT, "obj")

LLVM_BIN = os.environ.get("LLVM_BIN", "/opt/homebrew/opt/llvm@20/bin")
LLD_BIN  = os.environ.get("LLD_BIN", "/opt/homebrew/opt/lld@20/bin")
CLANG    = os.path.join(LLVM_BIN, "clang")
CLANGXX  = os.path.join(LLVM_BIN, "clang++")
LLD      = os.path.join(LLD_BIN, "lld-link")
WDK_ROOT = os.environ["WDK_ROOT"]
XWIN     = os.environ["XWIN_ROOT"]
KM_LIBS  = os.environ["KM_LIBS"]

os.makedirs(OBJ, exist_ok=True)


def run(cmd, tag):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print(f"FAIL {tag} rc={r.returncode}:\n{r.stdout}\n{r.stderr}", file=sys.stderr)
        sys.exit(1)
    if r.stderr.strip():
        print(f"WARN {tag}:\n{r.stderr.strip()}")
    print(f"OK   {tag}")


def patch_sys_pe(path):
    data = bytearray(open(path, "rb").read())
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    optsz = struct.unpack_from("<H", data, pe + 20)[0]
    sec_off = pe + 24 + optsz
    for i in range(nsec):
        o = sec_off + i * 40
        name = bytes(data[o : o + 8]).rstrip(b"\x00").decode("ascii", "replace")
        ch = struct.unpack_from("<I", data, o + 36)[0]
        if name in (".text", ".rdata", ".data", ".pdata", ".xdata"):
            ch |= 0x08000000  # IMAGE_SCN_MEM_NOT_PAGED
        elif name == "INIT":
            ch |= 0x02000000  # IMAGE_SCN_MEM_DISCARDABLE
        struct.pack_into("<I", data, o + 36, ch)
    ck_off = pe + 24 + 64
    struct.pack_into("<I", data, ck_off, 0)
    padded = data + (b"\x00" if len(data) % 2 else b"")
    s = 0
    for i in range(0, len(padded), 2):
        if i == ck_off or i == ck_off + 2:
            continue
        s += padded[i] | (padded[i + 1] << 8)
        s = (s & 0xFFFF) + (s >> 16)
    s = (s & 0xFFFF) + (s >> 16)
    ck = (s + len(data)) & 0xFFFFFFFF
    struct.pack_into("<I", data, ck_off, ck)
    with open(path, "wb") as f:
        f.write(data)
    return ck


def main():
    km_cflags = [
        CLANG, "--target=aarch64-pc-windows-msvc",
        "-ffreestanding", "-fms-extensions", "-fms-compatibility",
        "-fno-stack-protector", "-mno-outline-atomics", "-O2", "-std=c11",
        "-D_ARM64_=1", "-DARM64", "-D_WIN64", "-DWIN64", "-D_KERNEL_MODE",
        "-DNTDDI_VERSION=0x0A00000C", "-D_WIN32_WINNT=0x0A00", "-DWINVER=0x0A00",
        "-Wall", "-Wextra",
        "-Wno-pragma-pack", "-Wno-microsoft", "-Wno-ignored-attributes", "-Wno-nonportable-include-path",
        "-isystem", f"{WDK_ROOT}/wdk/c/Include/10.0.26100.0/km",
        "-isystem", f"{WDK_ROOT}/sdk/c/Include/10.0.26100.0/shared",
        "-isystem", f"{WDK_ROOT}/sdk/c/Include/10.0.26100.0/ucrt",
        "-isystem", f"{XWIN}/crt/include",
        f"-I{SRC}/include",
        f"-I{SRC}/kmd",
    ]

    km_objs = []
    for fn in ("vpu_hw.c", "vpu_smmu.c", "vpu_buf.c", "vpu_hfi.c", "vpu_driver.c"):
        obj = os.path.join(OBJ, f"{fn[:-2]}.obj")
        run(km_cflags + ["-c", os.path.join(SRC, "kmd", fn), "-o", obj], f"clang {fn}")
        km_objs.append(obj)

    smc_obj = os.path.join(OBJ, "vpu_smc.obj")
    run([CLANG, "--target=aarch64-pc-windows-msvc", "-c", os.path.join(SRC, "kmd", "vpu_smc.S"), "-o", smc_obj], "clang vpu_smc.S")
    km_objs.append(smc_obj)

    out_sys = os.path.join(OUT, "OpenVpu.sys")
    km_libs = [os.path.join(KM_LIBS, l) for l in ("ntoskrnl.lib", "hal.lib", "libcntpr.lib", "bufferoverflowfastfailk.lib")]
    run([
        LLD, "/machine:arm64", "/driver", "/entry:DriverEntry",
        "/subsystem:native,10.00", "/osversion:10.0", "/nodefaultlib",
        "/dynamicbase", "/nxcompat", "/tsaware:no", "/integritycheck",
        "/opt:ref", "/opt:icf", "/incremental:no",
        f"/out:{out_sys}",
    ] + km_objs + km_libs, "lld-link OpenVpu.sys")
    ck = patch_sys_pe(out_sys)
    print(f"OK   PE-patched OpenVpu.sys (CheckSum=0x{ck:08x})")

    um_common = [
        "--target=aarch64-pc-windows-msvc",
        "-O2", "-D_ARM64_", "-DARM64", "-DWIN32", "-D_WIN64", "-DWIN64",
        "-DUNICODE", "-D_UNICODE", "-D_WIN32_WINNT=0x0A00",
        "-fms-extensions", "-fms-compatibility", "-mno-outline-atomics",
        "-Wall", "-Wextra",
        "-Wno-pragma-pack", "-Wno-nonportable-include-path", "-Wno-microsoft",
        "-Wno-unused-parameter",
        "-isystem", f"{XWIN}/crt/include",
        "-isystem", f"{XWIN}/sdk/include/ucrt",
        "-isystem", f"{XWIN}/sdk/include/um",
        "-isystem", f"{XWIN}/sdk/include/shared",
        f"-I{SRC}/include",
        f"-I{SRC}/mft",
    ]

    run([CLANG] + um_common + ["-c", os.path.join(SRC, "tools", "vpu_test.c"), "-o", os.path.join(OBJ, "vpu_test.obj")], "clang vpu_test.c")
    out_cli = os.path.join(OUT, "vpu_test.exe")
    run([
        LLD, "/machine:arm64", "/subsystem:console,10.00",
        "/dynamicbase", "/nxcompat", "/opt:ref", "/opt:icf", "/incremental:no",
        f"/libpath:{XWIN}/crt/lib/aarch64",
        f"/libpath:{XWIN}/sdk/lib/ucrt/aarch64",
        f"/libpath:{XWIN}/sdk/lib/um/aarch64",
        f"/out:{out_cli}",
        os.path.join(OBJ, "vpu_test.obj"),
        "libcmt.lib", "libvcruntime.lib", "libucrt.lib", "kernel32.Lib",
    ], "lld-link vpu_test.exe")

    cxx_flags = [CLANGXX] + um_common + ["-std=c++17", "-fno-exceptions", "-fno-rtti"]

    run(cxx_flags + ["-c", os.path.join(SRC, "mft", "open_vpu_mft.cpp"), "-o", os.path.join(OBJ, "open_vpu_mft.obj")], "clang++ open_vpu_mft.cpp")
    out_dll = os.path.join(OUT, "OpenVpuMft.dll")
    run([
        LLD, "/machine:arm64", "/dll", "/subsystem:windows,10.00",
        "/dynamicbase", "/nxcompat", "/opt:ref", "/opt:icf", "/incremental:no",
        f"/def:{os.path.join(SRC, 'mft', 'open_vpu_mft.def')}",
        f"/libpath:{XWIN}/crt/lib/aarch64",
        f"/libpath:{XWIN}/sdk/lib/ucrt/aarch64",
        f"/libpath:{XWIN}/sdk/lib/um/aarch64",
        f"/out:{out_dll}",
        os.path.join(OBJ, "open_vpu_mft.obj"),
        "libcmt.lib", "libvcruntime.lib", "libucrt.lib",
        "kernel32.Lib", "User32.Lib", "AdvAPI32.Lib",
        "Ole32.Lib", "OleAut32.Lib", "Uuid.Lib",
        "Mfplat.lib", "mfuuid.lib", "d3d11.lib",
    ], "lld-link OpenVpuMft.dll")

    run(cxx_flags + ["-c", os.path.join(SRC, "mft", "vpu_mft_test.cpp"), "-o", os.path.join(OBJ, "vpu_mft_test.obj")], "clang++ vpu_mft_test.cpp")
    out_mft_test = os.path.join(OUT, "vpu_mft_test.exe")
    run([
        LLD, "/machine:arm64", "/subsystem:console,10.00",
        "/dynamicbase", "/nxcompat", "/opt:ref", "/opt:icf", "/incremental:no",
        f"/libpath:{XWIN}/crt/lib/aarch64",
        f"/libpath:{XWIN}/sdk/lib/ucrt/aarch64",
        f"/libpath:{XWIN}/sdk/lib/um/aarch64",
        f"/out:{out_mft_test}",
        os.path.join(OBJ, "vpu_mft_test.obj"),
        "libcmt.lib", "libvcruntime.lib", "libucrt.lib",
        "kernel32.Lib", "Ole32.Lib", "OleAut32.Lib", "Uuid.Lib",
        "Mfplat.lib", "mfuuid.lib", "d3d11.lib",
    ], "lld-link vpu_mft_test.exe")

    for p in (out_sys, out_cli, out_dll, out_mft_test):
        b = open(p, "rb").read()
        print(f"  {os.path.basename(p):20s} {len(b):10d} B  sha256={hashlib.sha256(b).hexdigest()}")


if __name__ == "__main__":
    main()
