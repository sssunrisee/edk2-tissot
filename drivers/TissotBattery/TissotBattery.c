/*
 * TissotBattery.sys — Xiaomi Mi A1 (MSM8953 + PMI8950) Native Windows 11 Battery
 * Miniclass Driver (battc.sys) over SPMI PMIC Arbiter v2
 *
 * Hardware verified from live msm8953-xiaomi-tissot.dtb:
 *   - Battery Design Capacity : 3080 mAh @ 3.85 V = 11858 mWh (3.4V..4.4V Li-Ion)
 *   - PMI8950 Fuel Gauge SoC  : SPMI SID 2, 0x4000 (PPID 0x240), reg 0x09 (0..255 -> 0..100%)
 *   - PMI8950 SMBCHG Charger  : SPMI SID 2, 0x1000 (PPID 0x210), reg 0x0E (CHGR_STS)
 *   - PMI8950 SMBCHG USBIN    : SPMI SID 2, 0x1300 (PPID 0x213), reg 0x10 (USBIN_RT_STS)
 *
 * Exposes native Windows taskbar battery icon, live %, and charging status.
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <ntddk.h>
#include <wdf.h>
#include <batclass.h>
#include "..\..\common\msm8953_hw.h"

#define TISSOT_DESIGN_MWH       11858UL /* 3080 mAh * 3.85 V */
#define TISSOT_NOMINAL_MV       3850UL
#define TISSOT_BATTERY_TAG      1UL

typedef struct _BATT_DEVICE_CTX {
    WDFDEVICE    Device;
    PVOID        ClassHandle;
    SPMI_CHANNEL FgCh;
    SPMI_CHANNEL ChgrCh;
    SPMI_CHANNEL UsbinCh;
    BOOLEAN      FgOk;
    BOOLEAN      ChgrOk;
    BOOLEAN      UsbinOk;
    ULONG        LastPct;
    ULONG        LastPowerState;
    WDFTIMER     PollTimer;
} BATT_DEVICE_CTX, *PBATT_DEVICE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BATT_DEVICE_CTX, GetBattCtx)

static VOID
ReadHardwareBattery(PBATT_DEVICE_CTX Ctx, PULONG OutPct, PULONG OutState)
{
    UCHAR socRaw = 128;
    UCHAR chgrSts = 0;
    UCHAR usbinSts = 0;
    ULONG pct = Ctx->LastPct ? Ctx->LastPct : 50;
    ULONG state = BATTERY_DISCHARGING;

    if (Ctx->FgOk && SpmiReadByte(&Ctx->FgCh, 0x09U, &socRaw)) {
        pct = ((ULONG)socRaw * 100UL + 127UL) / 255UL;
        if (pct > 100UL) pct = 100UL;
    }

    if (Ctx->UsbinOk && SpmiReadByte(&Ctx->UsbinCh, 0x10U, &usbinSts)) {
        /* USBIN_PLUGIN_RT_STS (bit 4 or bit 0 depending on rev, check CHGR_STS too) */
        BOOLEAN usbPresent = ((usbinSts & 0x11U) != 0U);
        UCHAR chgType = 0;
        if (Ctx->ChgrOk && SpmiReadByte(&Ctx->ChgrCh, 0x0EU, &chgrSts)) {
            chgType = (chgrSts >> 1) & 0x03U; /* 1=Pre, 2=Fast, 3=Taper */
        }

        if (chgType != 0U) {
            state = BATTERY_POWER_ON_LINE | BATTERY_CHARGING;
        } else if (usbPresent) {
            state = BATTERY_POWER_ON_LINE;
        } else {
            state = BATTERY_DISCHARGING;
        }
    }

    if (pct <= 5UL && (state & BATTERY_CHARGING) == 0UL) {
        state |= BATTERY_CRITICAL;
    }

    *OutPct = pct;
    *OutState = state;
}

static NTSTATUS
TissotBattQueryTag(PVOID Context, PULONG BatteryTag)
{
    UNREFERENCED_PARAMETER(Context);
    *BatteryTag = TISSOT_BATTERY_TAG;
    return STATUS_SUCCESS;
}

static NTSTATUS
TissotBattQueryInformation(
    PVOID Context,
    ULONG BatteryTag,
    BATTERY_QUERY_INFORMATION_LEVEL Level,
    LONG AtRate,
    PVOID Buffer,
    ULONG BufferLength,
    PULONG ReturnedLength
    )
{
    PBATT_DEVICE_CTX ctx = (PBATT_DEVICE_CTX)Context;
    NTSTATUS status = STATUS_SUCCESS;
    PVOID src = NULL;
    ULONG len = 0;

    BATTERY_INFORMATION bi;
    BATTERY_REPORTING_SCALE scale;
    ULONG val = 0;
    static const WCHAR devName[] = L"Xiaomi Mi A1 Battery (BM31)";
    static const WCHAR mfgName[] = L"Xiaomi / Qualcomm PMI8950";
    static const WCHAR serial[]  = L"TISSOT-BM31-3080";
    static const WCHAR uid[]     = L"MSM8953-PMI8950-FG";

    UNREFERENCED_PARAMETER(AtRate);

    if (BatteryTag != TISSOT_BATTERY_TAG) {
        return STATUS_NO_SUCH_DEVICE;
    }

    switch (Level) {
    case BatteryInformation:
        RtlZeroMemory(&bi, sizeof(bi));
        bi.Capabilities = BATTERY_SYSTEM_BATTERY;
        bi.Technology = 1; /* Secondary rechargeable */
        bi.Chemistry[0] = 'L'; bi.Chemistry[1] = 'I'; bi.Chemistry[2] = 'O'; bi.Chemistry[3] = 'N';
        bi.DesignedCapacity = TISSOT_DESIGN_MWH;
        bi.FullChargedCapacity = TISSOT_DESIGN_MWH;
        bi.DefaultAlert1 = TISSOT_DESIGN_MWH / 20; /* 5% */
        bi.DefaultAlert2 = TISSOT_DESIGN_MWH / 10; /* 10% */
        bi.CriticalBias = 0;
        bi.CycleCount = 0;
        src = &bi;
        len = sizeof(bi);
        break;

    case BatteryGranularityInformation:
        scale.Granularity = TISSOT_DESIGN_MWH / 100;
        scale.Capacity = TISSOT_DESIGN_MWH;
        src = &scale;
        len = sizeof(scale);
        break;

    case BatteryEstimatedTime:
        val = BATTERY_UNKNOWN_TIME;
        src = &val;
        len = sizeof(val);
        break;

    case BatteryTemperature:
        val = 3000; /* 300.0 K (~27 C) */
        src = &val;
        len = sizeof(val);
        break;

    case BatteryDeviceName:
        src = (PVOID)devName;
        len = sizeof(devName);
        break;

    case BatteryManufactureName:
        src = (PVOID)mfgName;
        len = sizeof(mfgName);
        break;

    case BatterySerialNumber:
        src = (PVOID)serial;
        len = sizeof(serial);
        break;

    case BatteryUniqueID:
        src = (PVOID)uid;
        len = sizeof(uid);
        break;

    default:
        UNREFERENCED_PARAMETER(ctx);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    *ReturnedLength = len;
    if (BufferLength < len) {
        status = STATUS_BUFFER_TOO_SMALL;
    } else if (src && len > 0) {
        RtlCopyMemory(Buffer, src, len);
    }
    return status;
}

static NTSTATUS
TissotBattQueryStatus(PVOID Context, ULONG BatteryTag, PBATTERY_STATUS BatteryStatus)
{
    PBATT_DEVICE_CTX ctx = (PBATT_DEVICE_CTX)Context;
    ULONG pct = 50, state = BATTERY_DISCHARGING;

    if (BatteryTag != TISSOT_BATTERY_TAG) {
        return STATUS_NO_SUCH_DEVICE;
    }

    ReadHardwareBattery(ctx, &pct, &state);
    ctx->LastPct = pct;
    ctx->LastPowerState = state;

    BatteryStatus->PowerState = state;
    BatteryStatus->Capacity = (TISSOT_DESIGN_MWH * pct) / 100UL;
    BatteryStatus->Voltage = 3400UL + (pct * 9UL); /* 3.4V .. 4.3V estimate */
    BatteryStatus->Rate = BATTERY_UNKNOWN_RATE;
    return STATUS_SUCCESS;
}

static NTSTATUS
TissotBattSetStatusNotify(PVOID Context, ULONG BatteryTag, PBATTERY_NOTIFY BatteryNotify)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(BatteryNotify);
    return (BatteryTag == TISSOT_BATTERY_TAG) ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
}

static NTSTATUS
TissotBattDisableStatusNotify(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    return STATUS_SUCCESS;
}

static NTSTATUS
TissotBattSetInformation(PVOID Context, ULONG BatteryTag, BATTERY_SET_INFORMATION_LEVEL Level, PVOID Buffer)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(BatteryTag);
    UNREFERENCED_PARAMETER(Level);
    UNREFERENCED_PARAMETER(Buffer);
    return STATUS_NOT_SUPPORTED;
}

static VOID
EvtBattPollTimer(WDFTIMER Timer)
{
    WDFDEVICE dev = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PBATT_DEVICE_CTX ctx = GetBattCtx(dev);
    ULONG pct = ctx->LastPct;
    ULONG state = ctx->LastPowerState;

    ReadHardwareBattery(ctx, &pct, &state);
    if (pct != ctx->LastPct || state != ctx->LastPowerState) {
        ctx->LastPct = pct;
        ctx->LastPowerState = state;
        if (ctx->ClassHandle) {
            BatteryClassStatusNotify(ctx->ClassHandle);
        }
    }
}

static NTSTATUS
EvtWdmDeviceControl(WDFDEVICE Device, PIRP Irp)
{
    PBATT_DEVICE_CTX ctx = GetBattCtx(Device);
    NTSTATUS status;

    if (ctx && ctx->ClassHandle) {
        status = BatteryClassIoctl(ctx->ClassHandle, Irp);
        if (status != STATUS_NOT_SUPPORTED) {
            /* battc.sys has already completed or pended Irp */
            return status;
        }
    }

    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}

static NTSTATUS
EvtDevicePrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResRaw, WDFCMRESLIST ResTrans)
{
    PBATT_DEVICE_CTX ctx = GetBattCtx(Device);
    BATTERY_MINIPORT_INFO bmi;
    NTSTATUS status;
    WDF_TIMER_CONFIG timerCfg;
    WDF_OBJECT_ATTRIBUTES timerAttrs;

    UNREFERENCED_PARAMETER(ResRaw);
    UNREFERENCED_PARAMETER(ResTrans);

    ctx->FgOk    = SpmiOpenChannel(PPID_PMI8950_FG_SOC, FALSE, &ctx->FgCh);
    ctx->ChgrOk  = SpmiOpenChannel(PPID_PMI8950_SMBCHG_CHGR, FALSE, &ctx->ChgrCh);
    ctx->UsbinOk = SpmiOpenChannel(PPID_PMI8950_SMBCHG_USBIN, FALSE, &ctx->UsbinCh);

    ReadHardwareBattery(ctx, &ctx->LastPct, &ctx->LastPowerState);

    RtlZeroMemory(&bmi, sizeof(bmi));
    bmi.MajorVersion = BATTERY_CLASS_MAJOR_VERSION;
    bmi.MinorVersion = BATTERY_CLASS_MINOR_VERSION;
    bmi.Context = ctx;
    bmi.QueryTag = TissotBattQueryTag;
    bmi.QueryInformation = TissotBattQueryInformation;
    bmi.SetInformation = TissotBattSetInformation;
    bmi.QueryStatus = TissotBattQueryStatus;
    bmi.SetStatusNotify = TissotBattSetStatusNotify;
    bmi.DisableStatusNotify = TissotBattDisableStatusNotify;
    bmi.Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    bmi.DeviceName = NULL;

    status = BatteryClassInitializeDevice(&bmi, &ctx->ClassHandle);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerCfg, EvtBattPollTimer, 10000); /* Every 10 sec */
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttrs);
    timerAttrs.ParentObject = Device;
    timerAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    if (NT_SUCCESS(WdfTimerCreate(&timerCfg, &timerAttrs, &ctx->PollTimer))) {
        WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_SEC(5));
    }

    return STATUS_SUCCESS;
}

static NTSTATUS
EvtDeviceReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResTrans)
{
    PBATT_DEVICE_CTX ctx = GetBattCtx(Device);
    UNREFERENCED_PARAMETER(ResTrans);

    if (ctx->PollTimer) {
        WdfTimerStop(ctx->PollTimer, TRUE);
        WdfObjectDelete(ctx->PollTimer);
        ctx->PollTimer = NULL;
    }
    if (ctx->ClassHandle) {
        BatteryClassUnload(ctx->ClassHandle);
        ctx->ClassHandle = NULL;
    }
    SpmiCloseChannel(&ctx->FgCh);
    SpmiCloseChannel(&ctx->ChgrCh);
    SpmiCloseChannel(&ctx->UsbinCh);
    return STATUS_SUCCESS;
}

static NTSTATUS
EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDFDEVICE device;
    PBATT_DEVICE_CTX ctx;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_BATTERY);
    WdfDeviceInitSetPowerPageable(DeviceInit);

    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(
        DeviceInit,
        EvtWdmDeviceControl,
        IRP_MJ_DEVICE_CONTROL,
        NULL,
        0);
    if (!NT_SUCCESS(status)) return status;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtDevicePrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtDeviceReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, BATT_DEVICE_CTX);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) return status;

    ctx = GetBattCtx(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;
    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
