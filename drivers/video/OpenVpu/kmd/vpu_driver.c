/* SPDX-License-Identifier: MIT
 * OpenVpu.sys — WDM Non-PnP Service Driver Entry, Unload & IOCTL Dispatcher
 * Device: \Device\OpenVpu  |  Symlink: \??\OpenVpu  (userspace \\.\OpenVpu)
 * Hot-loadable via: sc create OpenVpu type= kernel start= demand binPath= ... && sc start OpenVpu
 */
#include "open_vpu.h"

VPU_CONTEXT g_Vpu;

/* GUID_CONSOLE_DISPLAY_STATE {6FE69556-704A-47A0-8F24-C28D936FDA47} */
static const GUID VPU_GUID_CONSOLE_DISPLAY_STATE = {
    0x6FE69556u, 0x704Au, 0x47A0u, { 0x8Fu, 0x24u, 0xC2u, 0x8Du, 0x93u, 0x6Fu, 0xDAu, 0x47u }
};

static VOID FillStatusInfo(VPU_CONTEXT *Ctx, VPU_STATUS_INFO *Info) {
    RtlZeroMemory(Info, sizeof(*Info));
    KeWaitForSingleObject(&Ctx->LifecycleLock, Executive, KernelMode, FALSE, NULL);
    Info->AbiVersion         = OPENVPU_ABI_VERSION;
    Info->Booted             = Ctx->Booted ? 1u : 0u;
    Info->FwRunning          = Ctx->FwRunning ? 1u : 0u;
    Info->ActiveSessions     = Ctx->ActiveSessions;
    Info->SmmuCbIndex        = Ctx->Smmu.Initialized ? Ctx->Smmu.CbIndex : 0xFFFFFFFFu;
    Info->SmmuSmrNonPixel    = Ctx->Smmu.Initialized ? (0x80000000u | VPU_SID_NONPIXEL) : 0u;
    Info->SmmuSmrPixel       = Ctx->Smmu.Initialized ? (0x80000000u | VPU_SID_PIXEL) : 0u;
    VpuSmmuReadFaults(&Ctx->Smmu, &Info->SmmuCbFsr, &Info->SmmuGfsr);
    Info->ClockState         = Ctx->ClockState;
    Info->GdscState          = Ctx->GdscState;
    Info->Pll0RateMhz        = Ctx->Pll0RateMhz;
    if (Ctx->IrisBase && (Ctx->ClockState & (1u << 7))) {
        Info->CtrlStatus        = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->IrisBase + IRIS_CTRL_STATUS));
        Info->WrapperIntrStatus = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Ctx->IrisBase + IRIS_WRAPPER_INTR_STATUS));
    }
    Info->LastBootStep       = Ctx->LastBootStep;
    Info->LastBootError      = (LONG)Ctx->LastBootError;
    Info->TotalFramesDecoded = (ULONGLONG)Ctx->TotalFramesDecoded;
    Info->TotalFramesEncoded = (ULONGLONG)Ctx->TotalFramesEncoded;
    Info->IovaAllocatedBytes = Ctx->Smmu.AllocatedBytes;
    RtlCopyMemory(Info->FwVersion, Ctx->FwVersion, sizeof(Info->FwVersion));
    KeReleaseMutex(&Ctx->LifecycleLock, FALSE);
}

static NTSTATUS VpuDispatchCreate(PDEVICE_OBJECT DevObj, PIRP Irp) {
    UNREFERENCED_PARAMETER(DevObj);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS VpuDispatchCleanupClose(PDEVICE_OBJECT DevObj, PIRP Irp) {
    UNREFERENCED_PARAMETER(DevObj);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    if (sp && sp->FileObject) {
        /* Guarantee crashed / exiting userspace apps never leak VPU sessions or DMA */
        VpuHfiCloseSessionsForFile(&g_Vpu, sp->FileObject);
    }
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS VpuDispatchIoctl(PDEVICE_OBJECT DevObj, PIRP Irp) {
    UNREFERENCED_PARAMETER(DevObj);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code     = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen    = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen   = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID sysBuf   = Irp->AssociatedIrp.SystemBuffer;
    PFILE_OBJECT fo = sp->FileObject;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info  = 0;

    switch (code) {
    case IOCTL_VPU_GET_STATUS:
        if (outLen < sizeof(VPU_STATUS_INFO) || !sysBuf) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            FillStatusInfo(&g_Vpu, (VPU_STATUS_INFO *)sysBuf);
            info   = sizeof(VPU_STATUS_INFO);
            status = STATUS_SUCCESS;
        }
        break;

    case IOCTL_VPU_BOOT: {
        PCWSTR fwPath = NULL;
        ULONG targetMhz = 720u;
        BOOLEAN force = FALSE;
        if (inLen >= sizeof(VPU_BOOT_REQ) && sysBuf) {
            VPU_BOOT_REQ req;
            RtlCopyMemory(&req, sysBuf, sizeof(req));
            req.FirmwarePath[ARRAYSIZE(req.FirmwarePath) - 1] = L'\0';
            if (req.FirmwarePath[0]) fwPath = req.FirmwarePath;
            if (req.TargetClockMhz)  targetMhz = req.TargetClockMhz;
            force = (req.ForceReboot != 0u);
            status = VpuHfiBoot(&g_Vpu, fwPath, targetMhz, force);
        } else {
            status = VpuHfiBoot(&g_Vpu, NULL, 720u, FALSE);
        }
        if (outLen >= sizeof(VPU_STATUS_INFO) && sysBuf) {
            FillStatusInfo(&g_Vpu, (VPU_STATUS_INFO *)sysBuf);
            info = sizeof(VPU_STATUS_INFO);
        }
        break;
    }

    case IOCTL_VPU_OPEN_SESSION:
        if (inLen < sizeof(VPU_OPEN_SESSION_REQ) || outLen < sizeof(VPU_OPEN_SESSION_RSP) || !sysBuf) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            VPU_OPEN_SESSION_REQ req;
            VPU_OPEN_SESSION_RSP rsp;
            RtlCopyMemory(&req, sysBuf, sizeof(req));
            status = VpuHfiOpenSession(&g_Vpu, fo, &req, &rsp);
            if (NT_SUCCESS(status)) {
                RtlCopyMemory(sysBuf, &rsp, sizeof(rsp));
                info = sizeof(rsp);
            }
        }
        break;

    case IOCTL_VPU_QUEUE_INPUT:
        if (inLen < sizeof(VPU_QUEUE_INPUT_REQ) || !sysBuf) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            const VPU_QUEUE_INPUT_REQ *req = (const VPU_QUEUE_INPUT_REQ *)sysBuf;
            const UCHAR *dataPtr = NULL;
            ULONG dataLen = 0;
            if (Irp->MdlAddress && outLen > 0) {
                dataPtr = (const UCHAR *)MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
                if (!dataPtr) {
                    status = STATUS_INSUFFICIENT_RESOURCES;
                    break;
                }
                dataLen = outLen;
            }
            status = VpuHfiQueueInput(&g_Vpu, fo, req, dataPtr, dataLen);
            if (NT_SUCCESS(status)) info = req->DataSize;
        }
        break;

    case IOCTL_VPU_DEQUEUE_OUTPUT:
        if (inLen < sizeof(VPU_DEQUEUE_OUTPUT_REQ) || outLen < sizeof(VPU_FRAME_META) || !sysBuf || !Irp->MdlAddress) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            const VPU_DEQUEUE_OUTPUT_REQ *req = (const VPU_DEQUEUE_OUTPUT_REQ *)sysBuf;
            PUCHAR outPtr = (PUCHAR)MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
            if (!outPtr) {
                status = STATUS_INSUFFICIENT_RESOURCES;
            } else {
                ULONG written = 0;
                status = VpuHfiDequeueOutput(&g_Vpu, fo, req, outPtr, outLen, &written);
                info = written;
            }
        }
        break;

    case IOCTL_VPU_DRAIN:
        if (inLen < sizeof(VPU_SESSION_CMD_REQ) || !sysBuf) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            const VPU_SESSION_CMD_REQ *req = (const VPU_SESSION_CMD_REQ *)sysBuf;
            status = VpuHfiDrainSession(&g_Vpu, fo, req->SessionId, req->TimeoutMs);
        }
        break;

    case IOCTL_VPU_FLUSH:
        if (inLen < sizeof(VPU_SESSION_CMD_REQ) || !sysBuf) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            const VPU_SESSION_CMD_REQ *req = (const VPU_SESSION_CMD_REQ *)sysBuf;
            status = VpuHfiFlushSession(&g_Vpu, fo, req->SessionId, req->TimeoutMs);
        }
        break;

    case IOCTL_VPU_CLOSE_SESSION:
        if (inLen < sizeof(VPU_SESSION_CMD_REQ) || !sysBuf) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            const VPU_SESSION_CMD_REQ *req = (const VPU_SESSION_CMD_REQ *)sysBuf;
            status = VpuHfiCloseSession(&g_Vpu, req->SessionId, fo);
        }
        break;

    case IOCTL_VPU_SET_PARAM:
        if (inLen < sizeof(VPU_SET_PARAM_REQ) || !sysBuf) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            const VPU_SET_PARAM_REQ *req = (const VPU_SET_PARAM_REQ *)sysBuf;
            status = VpuHfiSetParam(&g_Vpu, fo, req);
        }
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    Irp->IoStatus.Status      = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

/* ---------------- Modern Standby Display-Off Auto-Power-Off ---------------- */
static VOID VpuStandbyPowerOffWork(PDEVICE_OBJECT DevObj, PVOID Context) {
    UNREFERENCED_PARAMETER(DevObj);
    VPU_CONTEXT *Ctx = (VPU_CONTEXT *)Context;
    if (Ctx) {
        VpuHfiIdlePowerOff(Ctx);
        KIRQL irql;
        KeAcquireSpinLock(&Ctx->StandbyWorkLock, &irql);
        Ctx->StandbyWorkQueued = FALSE;
        KeSetEvent(&Ctx->StandbyWorkDoneEvent, IO_NO_INCREMENT, FALSE);
        KeReleaseSpinLock(&Ctx->StandbyWorkLock, irql);
    }
}

VOID VpuScheduleStandbyPowerOff(VPU_CONTEXT *Ctx) {
    if (!Ctx) return;
    KIRQL irql;
    BOOLEAN shouldQueue = FALSE;
    KeAcquireSpinLock(&Ctx->StandbyWorkLock, &irql);
    if (!Ctx->Unloading && !Ctx->StandbyWorkQueued && Ctx->StandbyWorkItem &&
        Ctx->Booted && Ctx->ActiveSessions == 0u &&
        InterlockedCompareExchange(&Ctx->SystemShuttingDown, 0, 0) == 0) {
        Ctx->StandbyWorkQueued = TRUE;
        KeClearEvent(&Ctx->StandbyWorkDoneEvent);
        shouldQueue = TRUE;
    }
    KeReleaseSpinLock(&Ctx->StandbyWorkLock, irql);

    if (shouldQueue) {
        IoQueueWorkItem(Ctx->StandbyWorkItem, VpuStandbyPowerOffWork, DelayedWorkQueue, Ctx);
    }
}

static NTSTATUS VpuPowerSettingCallback(LPCGUID SettingGuid, PVOID Value, ULONG ValueLength, PVOID Context) {
    VPU_CONTEXT *Ctx = (VPU_CONTEXT *)Context;
    if (!Ctx || !SettingGuid || !Value || ValueLength < sizeof(ULONG)) {
        return STATUS_SUCCESS;
    }
    if (RtlCompareMemory(SettingGuid, &VPU_GUID_CONSOLE_DISPLAY_STATE, sizeof(GUID)) != sizeof(GUID)) {
        return STATUS_SUCCESS;
    }

    ULONG dispState = *(const ULONG *)Value; /* 0 = Display OFF, 1 = ON, 2 = DIMMED */
    InterlockedExchange(&Ctx->DisplayState, (LONG)dispState);

    if (dispState == 0u) {
        VpuScheduleStandbyPowerOff(Ctx);
    }
    return STATUS_SUCCESS;
}

/* ---------------- System Shutdown / Reboot Notification (IRP_MJ_SHUTDOWN) ---------------- */
static NTSTATUS VpuDispatchShutdown(PDEVICE_OBJECT DevObj, PIRP Irp) {
    UNREFERENCED_PARAMETER(DevObj);
    VpuLogf("DRV: IRP_MJ_SHUTDOWN — shutting down Iris VPU30 before system reset");
    VpuLogFlush();

    InterlockedExchange(&g_Vpu.SystemShuttingDown, 1);
    VpuHfiShutdown(&g_Vpu);

    VpuLogf("DRV: IRP_MJ_SHUTDOWN complete");
    VpuLogFlush();

    Irp->IoStatus.Status      = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static VOID VpuDriverUnload(PDRIVER_OBJECT DriverObject) {
    VpuLogf("DRV: OpenVpu DriverUnload starting...");
    VpuLogFlush();

    InterlockedExchange(&g_Vpu.SystemShuttingDown, 1);
    {
        KIRQL irql;
        KeAcquireSpinLock(&g_Vpu.StandbyWorkLock, &irql);
        g_Vpu.Unloading = TRUE;
        KeReleaseSpinLock(&g_Vpu.StandbyWorkLock, irql);
    }

    if (g_Vpu.ShutdownRegistered && DriverObject->DeviceObject) {
        IoUnregisterShutdownNotification(DriverObject->DeviceObject);
        g_Vpu.ShutdownRegistered = FALSE;
    }

    /* PoUnregisterPowerSettingCallback waits for any in-flight callback to return,
     * guaranteeing no new standby work item can be queued after it completes. */
    if (g_Vpu.PowerCallbackHandle) {
        PoUnregisterPowerSettingCallback(g_Vpu.PowerCallbackHandle);
        g_Vpu.PowerCallbackHandle = NULL;
    }

    /* Wait for any already-queued standby work item to finish before freeing it or deleting device */
    KeWaitForSingleObject(&g_Vpu.StandbyWorkDoneEvent, Executive, KernelMode, FALSE, NULL);
    if (g_Vpu.StandbyWorkItem) {
        IoFreeWorkItem(g_Vpu.StandbyWorkItem);
        g_Vpu.StandbyWorkItem = NULL;
    }

    VpuHfiShutdown(&g_Vpu);

    UNICODE_STRING symLink;
    RtlInitUnicodeString(&symLink, OPENVPU_SYMLINK_NAME_W);
    IoDeleteSymbolicLink(&symLink);

    if (DriverObject->DeviceObject) {
        IoDeleteDevice(DriverObject->DeviceObject);
        g_Vpu.DeviceObject = NULL;
    }

    VpuLogf("DRV: OpenVpu unloaded cleanly");
    VpuLogFlush();
}

/* Standard NTOSKRNL exports (declared in ntifs.h) for setting device DACL */
NTSYSAPI NTSTATUS NTAPI ObOpenObjectByPointer(
    _In_ PVOID Object, _In_ ULONG HandleAttributes, _In_opt_ PACCESS_STATE PassedAccessState,
    _In_ ACCESS_MASK DesiredAccess, _In_opt_ POBJECT_TYPE ObjectType,
    _In_ KPROCESSOR_MODE AccessMode, _Out_ PHANDLE Handle);
NTSYSAPI NTSTATUS NTAPI ZwSetSecurityObject(
    _In_ HANDLE Handle, _In_ SECURITY_INFORMATION SecurityInformation,
    _In_ PSECURITY_DESCRIPTOR SecurityDescriptor);

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    UNREFERENCED_PARAMETER(RegistryPath);

    RtlZeroMemory(&g_Vpu, sizeof(g_Vpu));
    VpuLogInit();
    VpuLogf("DRV: OpenVpu.sys DriverEntry (SM8550 Iris VPU30, ABI 0x%08x)", OPENVPU_ABI_VERSION);

    KeInitializeMutex(&g_Vpu.LifecycleLock, 0);
    KeInitializeMutex(&g_Vpu.CoreLock, 0);
    KeInitializeSpinLock(&g_Vpu.CmdQLock);
    KeInitializeSpinLock(&g_Vpu.StandbyWorkLock);
    KeInitializeEvent(&g_Vpu.SysInitEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&g_Vpu.ImgVerEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&g_Vpu.StopThreadEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&g_Vpu.WakeThreadEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&g_Vpu.StandbyWorkDoneEvent, NotificationEvent, TRUE);
    g_Vpu.DisplayState  = 1;
    g_Vpu.LastTargetMhz = 720u;

    UNICODE_STRING devName, symLink;
    RtlInitUnicodeString(&devName, OPENVPU_DEVICE_NAME_W);
    RtlInitUnicodeString(&symLink, OPENVPU_SYMLINK_NAME_W);

    PDEVICE_OBJECT devObj = NULL;
    NTSTATUS st = IoCreateDevice(DriverObject, 0, &devName, FILE_DEVICE_OPENVPU,
                                 0, FALSE, &devObj);
    if (!NT_SUCCESS(st)) {
        VpuLogf("DRV: IoCreateDevice failed st=0x%08x", (ULONG)st);
        VpuLogFlush();
        return st;
    }

    /* Grant non-admin users & AppContainer (Media Player, Chrome, Edge WMF MFT) RW access to \\.\OpenVpu */
    {
        ULONGLONG sdBuf[8]; /* >= SECURITY_DESCRIPTOR_MIN_LENGTH (40 B on 64-bit), 8-byte aligned */
        PSECURITY_DESCRIPTOR sd = (PSECURITY_DESCRIPTOR)sdBuf;
        RtlZeroMemory(sdBuf, sizeof(sdBuf));
        HANDLE hDev = NULL;
        if (NT_SUCCESS(RtlCreateSecurityDescriptor(sd, SECURITY_DESCRIPTOR_REVISION)) &&
            NT_SUCCESS(RtlSetDaclSecurityDescriptor(sd, TRUE, NULL, FALSE)) &&
            NT_SUCCESS(ObOpenObjectByPointer(devObj, OBJ_KERNEL_HANDLE, NULL, WRITE_DAC,
                                             NULL, KernelMode, &hDev))) {
            NTSTATUS secSt = ZwSetSecurityObject(hDev, DACL_SECURITY_INFORMATION, sd);
            VpuLogf("DRV: Set permissive DACL on \\Device\\OpenVpu st=0x%08x", (ULONG)secSt);
            ZwClose(hDev);
        }
    }

    devObj->Flags |= DO_BUFFERED_IO;
    devObj->Flags &= ~DO_DEVICE_INITIALIZING;

    st = IoCreateSymbolicLink(&symLink, &devName);
    if (!NT_SUCCESS(st)) {
        VpuLogf("DRV: IoCreateSymbolicLink failed st=0x%08x", (ULONG)st);
        IoDeleteDevice(devObj);
        VpuLogFlush();
        return st;
    }

    g_Vpu.DeviceObject = devObj;
    DriverObject->DriverUnload                         = VpuDriverUnload;
    DriverObject->MajorFunction[IRP_MJ_CREATE]         = VpuDispatchCreate;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP]        = VpuDispatchCleanupClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = VpuDispatchCleanupClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = VpuDispatchIoctl;
    DriverObject->MajorFunction[IRP_MJ_SHUTDOWN]       = VpuDispatchShutdown;

    /* Register Windows shutdown/reboot notification so Iris VPU30 (PAS=9, PLL0, GDSCs, CB12)
     * is cleanly powered off before every system reboot/shutdown! */
    NTSTATUS sdSt = IoRegisterShutdownNotification(devObj);
    g_Vpu.ShutdownRegistered = NT_SUCCESS(sdSt);
    VpuLogf("DRV: IoRegisterShutdownNotification st=0x%08x", (ULONG)sdSt);

    /* Register Modern Standby display-state callback to power off idle Iris VPU30 (0 mW) on display OFF */
    g_Vpu.StandbyWorkItem = IoAllocateWorkItem(devObj);
    if (g_Vpu.StandbyWorkItem) {
        NTSTATUS pwrSt = PoRegisterPowerSettingCallback(devObj,
                                                        &VPU_GUID_CONSOLE_DISPLAY_STATE,
                                                        VpuPowerSettingCallback,
                                                        &g_Vpu,
                                                        &g_Vpu.PowerCallbackHandle);
        VpuLogf("DRV: PoRegisterPowerSettingCallback(DISPLAY_STATE) st=0x%08x", (ULONG)pwrSt);
        if (!NT_SUCCESS(pwrSt)) {
            IoFreeWorkItem(g_Vpu.StandbyWorkItem);
            g_Vpu.StandbyWorkItem = NULL;
        }
    } else {
        VpuLogf("DRV: IoAllocateWorkItem failed (standby auto-power-off disabled)");
    }

    VpuLogf("DRV: \\Device\\OpenVpu ready (symlink \\??\\OpenVpu)");
    VpuLogFlush();
    return STATUS_SUCCESS;
}
