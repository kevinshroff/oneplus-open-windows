# OpenHexagonRpcd

Windows 11 ARM64 userspace reverse-RPC listener daemon for Qualcomm SM8550 ADSP `sensors_pd`.

## Purpose

On the OnePlus Open (SM8550), `sensors_pd` on the ADSP relies on an APPS-side FastRPC listener (`adsp_default_listener` / `adsp_listener` serving `apps_std`) to read sensor registry and calibration files from `/mnt/vendor/persist/sensors/` before registering `SNS_CLIENT_SVC` (IPCRTR service `400`).

Once `SNS_CLIENT_SVC` is up, `OpenChargerKeeper` (`ipcrtr_sensors.c`) subscribes to `lsm6dsv_0` accelerometer samples and feeds `OpenAccelHid.sys` for native Windows 11 Auto-Rotate.

## Shared Memory Partitioning

`OpenHexagonRpcd` uses the upper 32 KB (`0x8000..0xFFFF`, IOVA `0x3_10008000` via Stage-1 `apps_smmu` CB 13 `0x1003/0x80`) of `OpenChargerKeeper`'s contiguous shared buffer so it runs concurrently with `OpenAudio.sys` (which uses the lower 32 KB `0x0000..0x7FFF`) without conflict.
