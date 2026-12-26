/*
 * TissotPmic.sys — Xiaomi Mi A1 (MSM8953 + PMI8950) Hardware Control Driver
 * Exposes \\.\TissotPmic for:
 *   1. PMI8950 WLED4 Display Backlight (SID 3 0xD900, 2 strings: 0x57/0x58, 0x67/0x68, SYNC 0x47)
 *   2. PMI8950 Haptics ERM Vibration Motor (SID 3 0xC000)
 *   3. MSM8953 TSENS v2 16-Sensor SoC Thermal Monitor (0x004A9000, TM_Sn_STATUS @ 0x00A0)
 *   4. Bosch BMI120 Accelerometer @ 0x68 over TLMM GPIO 14 (SDA) / GPIO 15 (SCL) bit-bang I2C
 *   5. Live PMIC diagnostics (Fuel Gauge SoC, Charger, USBIN, OTG VBUS, PON keys)
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <ntddk.h>
#include <wdf.h>
#include "..\..\common\msm8953_hw.h"
#include "..\..\common\tissot_ioctl.h"

/* PMI8950 WLED4 Sink (SID 3, 0xD900) registers verified from drivers/video/backlight/qcom-wled.c */
#define WLED4_SINK_REG_SYNC             0x47U
#define WLED4_SINK_REG_BRIGHT(n)        ((UCHAR)(0x57U + ((n) * 0x10U)))
#define WLED4_MAX_BRIGHTNESS            4095UL
#define WLED4_NUM_STRINGS               2U

/* PMI8950 Haptics (SID 3, 0xC000) registers */
#define HAP_EN_CTL1_REG                 0x46U
#define HAP_ACT_TYPE_REG                0x4CU
#define HAP_PLAY_MODE_REG               0x4DU
#define HAP_VMAX_CFG_REG                0x51U
#define HAP_PLAY_REG                    0x70U

/* MSM8953 TSENS v2 (0x004A9000) */
#define TSENS_TM_SN_STATUS_OFF(n)       (0x00A0UL + (4UL * (n)))
#define TSENS_VALID_BIT                 (1UL << 21)

/* Bosch BMI120 Accelerometer on bit-banged TLMM GPIO 14 (SDA) / GPIO 15 (SCL) */
#define BMI120_I2C_ADDR                 0x68U
#define BMI120_REG_CHIP_ID              0x00U
#define BMI120_REG_ACC_X_LSB            0x12U
#define BMI120_REG_CMD                  0x7EU

typedef struct _PMIC_DEVICE_CTX {
    WDFDEVICE    Device;
    SPMI_CHANNEL WledSinkCh;
    SPMI_CHANNEL HapticsCh;
    SPMI_CHANNEL FgCh;
    SPMI_CHANNEL ChgrCh;
    SPMI_CHANNEL BatIfCh;
    SPMI_CHANNEL UsbinCh;
    SPMI_CHANNEL PonCh;

    PUCHAR       TsensBase;
    PUCHAR       GpioSda;
    PUCHAR       GpioScl;

    BOOLEAN      WledOk;
    BOOLEAN      HapticsOk;
    BOOLEAN      BmiInitDone;
    ULONG        CurBrightness;
    FAST_MUTEX   HwLock;
} PMIC_DEVICE_CTX, *PPMIC_DEVICE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PMIC_DEVICE_CTX, GetPmicCtx)

/* ================= Bit-Banged Open-Drain I2C on TLMM GPIO 14 / 15 ================= */
static __forceinline VOID
GpioI2cSetLine(PUCHAR GpioPage, BOOLEAN High)
{
    if (High) {
        /* Input with pull-up -> open-drain HIGH */
        WRITE_REGISTER_ULONG((PULONG)(GpioPage + TLMM_CFG_OFF), 3UL);
    } else {
        /* Output LOW (OE=bit9, OUT=0) */
        WRITE_REGISTER_ULONG((PULONG)(GpioPage + TLMM_IN_OUT_OFF), 0UL);
        WRITE_REGISTER_ULONG((PULONG)(GpioPage + TLMM_CFG_OFF), (1UL << 9) | (1UL << 6));
    }
}

static __forceinline BOOLEAN
GpioI2cReadLine(PUCHAR GpioPage)
{
    return ((READ_REGISTER_ULONG((PULONG)(GpioPage + TLMM_IN_OUT_OFF)) & 1UL) != 0UL);
}

static VOID
GpioI2cStart(PPMIC_DEVICE_CTX Ctx)
{
    GpioI2cSetLine(Ctx->GpioSda, TRUE);
    GpioI2cSetLine(Ctx->GpioScl, TRUE);
    KeStallExecutionProcessor(5);
    GpioI2cSetLine(Ctx->GpioSda, FALSE);
    KeStallExecutionProcessor(5);
    GpioI2cSetLine(Ctx->GpioScl, FALSE);
    KeStallExecutionProcessor(5);
}

static VOID
GpioI2cStop(PPMIC_DEVICE_CTX Ctx)
{
    GpioI2cSetLine(Ctx->GpioSda, FALSE);
    KeStallExecutionProcessor(5);
    GpioI2cSetLine(Ctx->GpioScl, TRUE);
    KeStallExecutionProcessor(5);
    GpioI2cSetLine(Ctx->GpioSda, TRUE);
    KeStallExecutionProcessor(5);
}

static BOOLEAN
GpioI2cWriteByte(PPMIC_DEVICE_CTX Ctx, UCHAR Byte)
{
    INT i;
    BOOLEAN ack;

    for (i = 7; i >= 0; i--) {
        GpioI2cSetLine(Ctx->GpioSda, ((Byte >> i) & 1U) != 0U);
        KeStallExecutionProcessor(3);
        GpioI2cSetLine(Ctx->GpioScl, TRUE);
        KeStallExecutionProcessor(5);
        GpioI2cSetLine(Ctx->GpioScl, FALSE);
        KeStallExecutionProcessor(3);
    }
    GpioI2cSetLine(Ctx->GpioSda, TRUE);
    KeStallExecutionProcessor(3);
    GpioI2cSetLine(Ctx->GpioScl, TRUE);
    KeStallExecutionProcessor(5);
    ack = !GpioI2cReadLine(Ctx->GpioSda);
    GpioI2cSetLine(Ctx->GpioScl, FALSE);
    KeStallExecutionProcessor(3);
    return ack;
}

static UCHAR
GpioI2cReadByte(PPMIC_DEVICE_CTX Ctx, BOOLEAN SendAck)
{
    INT i;
    UCHAR val = 0;

    GpioI2cSetLine(Ctx->GpioSda, TRUE);
    for (i = 7; i >= 0; i--) {
        KeStallExecutionProcessor(3);
        GpioI2cSetLine(Ctx->GpioScl, TRUE);
        KeStallExecutionProcessor(5);
        if (GpioI2cReadLine(Ctx->GpioSda)) {
            val |= (UCHAR)(1U << i);
        }
        GpioI2cSetLine(Ctx->GpioScl, FALSE);
        KeStallExecutionProcessor(3);
    }
    GpioI2cSetLine(Ctx->GpioSda, !SendAck);
    KeStallExecutionProcessor(3);
    GpioI2cSetLine(Ctx->GpioScl, TRUE);
    KeStallExecutionProcessor(5);
    GpioI2cSetLine(Ctx->GpioScl, FALSE);
    GpioI2cSetLine(Ctx->GpioSda, TRUE);
    KeStallExecutionProcessor(3);
    return val;
}

static BOOLEAN
BmiWriteReg(PPMIC_DEVICE_CTX Ctx, UCHAR Reg, UCHAR Val)
{
    BOOLEAN ok = FALSE;
    GpioI2cStart(Ctx);
    if (GpioI2cWriteByte(Ctx, (UCHAR)(BMI120_I2C_ADDR << 1)) &&
        GpioI2cWriteByte(Ctx, Reg) &&
        GpioI2cWriteByte(Ctx, Val)) {
        ok = TRUE;
    }
    GpioI2cStop(Ctx);
    return ok;
}

static BOOLEAN
BmiReadRegs(PPMIC_DEVICE_CTX Ctx, UCHAR Reg, PUCHAR Buf, ULONG Len)
{
    ULONG i;
    GpioI2cStart(Ctx);
    if (!GpioI2cWriteByte(Ctx, (UCHAR)(BMI120_I2C_ADDR << 1)) ||
        !GpioI2cWriteByte(Ctx, Reg)) {
        GpioI2cStop(Ctx);
        return FALSE;
    }
    GpioI2cStart(Ctx);
    if (!GpioI2cWriteByte(Ctx, (UCHAR)((BMI120_I2C_ADDR << 1) | 1U))) {
        GpioI2cStop(Ctx);
        return FALSE;
    }
    for (i = 0; i < Len; i++) {
        Buf[i] = GpioI2cReadByte(Ctx, (i + 1) < Len);
    }
    GpioI2cStop(Ctx);
    return TRUE;
}

/* ================= PMI8950 WLED4 Backlight ================= */
static BOOLEAN
WledSetBrightness(PPMIC_DEVICE_CTX Ctx, ULONG Level)
{
    UCHAR lsb, msb;
    UCHAR s;

    if (!Ctx->WledOk) return FALSE;
    if (Level > WLED4_MAX_BRIGHTNESS) Level = WLED4_MAX_BRIGHTNESS;
    if (Level < 40UL) Level = 40UL; /* Keep display visible (prevent accidental pitch black) */

    lsb = (UCHAR)(Level & 0xFFUL);
    msb = (UCHAR)((Level >> 8) & 0x0FUL);

    for (s = 0; s < WLED4_NUM_STRINGS; s++) {
        UCHAR reg = WLED4_SINK_REG_BRIGHT(s);
        SpmiWriteByte(&Ctx->WledSinkCh, reg, lsb);
        SpmiWriteByte(&Ctx->WledSinkCh, (UCHAR)(reg + 1U), msb);
    }
    /* Sync strings 0 & 1 (mask 0x03) then clear */
    SpmiWriteByte(&Ctx->WledSinkCh, WLED4_SINK_REG_SYNC, 0x03U);
    KeStallExecutionProcessor(20);
    SpmiWriteByte(&Ctx->WledSinkCh, WLED4_SINK_REG_SYNC, 0x00U);

    Ctx->CurBrightness = Level;
    return TRUE;
}

static ULONG
WledGetBrightness(PPMIC_DEVICE_CTX Ctx)
{
    UCHAR lsb = 0, msb = 0;
    if (Ctx->WledOk &&
        SpmiReadByte(&Ctx->WledSinkCh, WLED4_SINK_REG_BRIGHT(0), &lsb) &&
        SpmiReadByte(&Ctx->WledSinkCh, (UCHAR)(WLED4_SINK_REG_BRIGHT(0) + 1U), &msb)) {
        Ctx->CurBrightness = (ULONG)lsb | (((ULONG)(msb & 0x0FU)) << 8);
    }
    return Ctx->CurBrightness;
}

/* ================= IOCTL Dispatcher ================= */
static VOID
EvtIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLen, size_t InLen, ULONG IoControlCode)
{
    WDFDEVICE dev = WdfIoQueueGetDevice(Queue);
    PPMIC_DEVICE_CTX ctx = GetPmicCtx(dev);
    NTSTATUS status = STATUS_SUCCESS;
    size_t info = 0;

    UNREFERENCED_PARAMETER(OutLen);
    UNREFERENCED_PARAMETER(InLen);

    ExAcquireFastMutex(&ctx->HwLock);

    switch (IoControlCode) {
    case IOCTL_TISSOT_GET_BRIGHTNESS: {
        PTISSOT_BRIGHTNESS out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, NULL);
        if (NT_SUCCESS(status)) {
            out->Level = WledGetBrightness(ctx);
            out->Percent = (out->Level * 100UL) / WLED4_MAX_BRIGHTNESS;
            info = sizeof(*out);
        }
        break;
    }

    case IOCTL_TISSOT_SET_BRIGHTNESS: {
        PTISSOT_BRIGHTNESS in = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (NT_SUCCESS(status)) {
            ULONG level = in->Level;
            if (level == 0 && in->Percent > 0) {
                ULONG pct = (in->Percent > 100UL) ? 100UL : in->Percent;
                level = (pct * WLED4_MAX_BRIGHTNESS) / 100UL;
            }
            if (!WledSetBrightness(ctx, level)) {
                status = STATUS_DEVICE_NOT_READY;
            }
        }
        break;
    }

    case IOCTL_TISSOT_VIBRATE: {
        PTISSOT_VIBRATE in = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (NT_SUCCESS(status) && ctx->HapticsOk) {
            ULONG ms = in->DurationMs;
            LARGE_INTEGER delay;
            if (ms < 10UL) ms = 10UL;
            if (ms > 1500UL) ms = 1500UL;

            /* Configure ERM direct play @ ~2.5V and pulse */
            SpmiWriteByte(&ctx->HapticsCh, HAP_ACT_TYPE_REG, 0x01U);  /* ERM */
            SpmiWriteByte(&ctx->HapticsCh, HAP_PLAY_MODE_REG, 0x00U); /* Direct */
            SpmiWriteByte(&ctx->HapticsCh, HAP_VMAX_CFG_REG, 0x16U);  /* ~2.5V */
            SpmiWriteByte(&ctx->HapticsCh, HAP_EN_CTL1_REG, 0x80U);   /* Enable */
            SpmiWriteByte(&ctx->HapticsCh, HAP_PLAY_REG, 0x80U);      /* Play */

            ExReleaseFastMutex(&ctx->HwLock);
            delay.QuadPart = -(LONGLONG)ms * 10000LL;
            KeDelayExecutionThread(KernelMode, FALSE, &delay);
            ExAcquireFastMutex(&ctx->HwLock);

            SpmiWriteByte(&ctx->HapticsCh, HAP_PLAY_REG, 0x00U);
            SpmiWriteByte(&ctx->HapticsCh, HAP_EN_CTL1_REG, 0x00U);
        } else if (NT_SUCCESS(status)) {
            status = STATUS_DEVICE_NOT_READY;
        }
        break;
    }

    case IOCTL_TISSOT_READ_THERMAL: {
        PTISSOT_THERMAL out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, NULL);
        if (NT_SUCCESS(status)) {
            ULONG i;
            out->SensorCount = 16;
            for (i = 0; i < 16; i++) {
                ULONG reg = READ_REGISTER_ULONG((PULONG)(ctx->TsensBase + TSENS_TM_SN_STATUS_OFF(i)));
                if ((reg & TSENS_VALID_BIT) != 0UL) {
                    /* Signed 10-bit deci-Celsius (bits [9:0]) */
                    LONG raw = (LONG)(reg & 0x3FFUL);
                    if (raw & 0x200L) raw |= ~0x3FFL;
                    out->TempDeciC[i] = raw;
                } else {
                    out->TempDeciC[i] = -9999;
                }
            }
            info = sizeof(*out);
        }
        break;
    }

    case IOCTL_TISSOT_READ_ACCEL: {
        PTISSOT_ACCEL out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, NULL);
        if (NT_SUCCESS(status)) {
            UCHAR chipId = 0;
            UCHAR xyz[6] = { 0 };
            RtlZeroMemory(out, sizeof(*out));

            if (BmiReadRegs(ctx, BMI120_REG_CHIP_ID, &chipId, 1)) {
                out->ChipId = chipId;
                if (!ctx->BmiInitDone) {
                    /* Put BMI120 accelerometer into Normal Mode (CMD = 0x11) */
                    BmiWriteReg(ctx, BMI120_REG_CMD, 0x11U);
                    KeStallExecutionProcessor(4000);
                    ctx->BmiInitDone = TRUE;
                }
                if (BmiReadRegs(ctx, BMI120_REG_ACC_X_LSB, xyz, 6)) {
                    out->RawX = (SHORT)((USHORT)xyz[0] | ((USHORT)xyz[1] << 8));
                    out->RawY = (SHORT)((USHORT)xyz[2] | ((USHORT)xyz[3] << 8));
                    out->RawZ = (SHORT)((USHORT)xyz[4] | ((USHORT)xyz[5] << 8));
                    out->Valid = 1;
                }
            }
            info = sizeof(*out);
        }
        break;
    }

    case IOCTL_TISSOT_GET_STATUS: {
        PTISSOT_PMIC_STATUS out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, NULL);
        if (NT_SUCCESS(status)) {
            UCHAR v = 0;
            RtlZeroMemory(out, sizeof(*out));
            if (SpmiReadByte(&ctx->FgCh, 0x09U, &v)) {
                out->RawSoc = v;
                out->BatteryPercent = ((ULONG)v * 100UL + 127UL) / 255UL;
            }
            if (SpmiReadByte(&ctx->ChgrCh, 0x0EU, &v)) out->ChgrSts = v;
            if (SpmiReadByte(&ctx->UsbinCh, 0x10U, &v)) out->UsbinSts = v;
            if (SpmiReadByte(&ctx->BatIfCh, 0x42U, &v)) out->OtgVbusOn = (v & 1U);
            if (SpmiReadByte(&ctx->PonCh, 0x10U, &v)) out->PonRtSts = v;
            out->BrightnessLevel = WledGetBrightness(ctx);
            info = sizeof(*out);
        }
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    ExReleaseFastMutex(&ctx->HwLock);
    WdfRequestCompleteWithInformation(Request, status, info);
}

static NTSTATUS
EvtDevicePrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResRaw, WDFCMRESLIST ResTrans)
{
    PPMIC_DEVICE_CTX ctx = GetPmicCtx(Device);
    UNREFERENCED_PARAMETER(ResRaw);
    UNREFERENCED_PARAMETER(ResTrans);

    ctx->TsensBase = (PUCHAR)MapPhysPage(MSM8953_TSENS_TM_PA);
    ctx->GpioSda   = (PUCHAR)MapPhysPage(MSM8953_TLMM_GPIO_PA(GPIO_SENSORS_SDA));
    ctx->GpioScl   = (PUCHAR)MapPhysPage(MSM8953_TLMM_GPIO_PA(GPIO_SENSORS_SCL));
    if (!ctx->TsensBase || !ctx->GpioSda || !ctx->GpioScl) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ctx->WledOk    = SpmiOpenChannel(PPID_PMI8950_WLED_SINK, TRUE, &ctx->WledSinkCh);
    ctx->HapticsOk = SpmiOpenChannel(PPID_PMI8950_HAPTICS, TRUE, &ctx->HapticsCh);
    SpmiOpenChannel(PPID_PMI8950_FG_SOC, FALSE, &ctx->FgCh);
    SpmiOpenChannel(PPID_PMI8950_SMBCHG_CHGR, FALSE, &ctx->ChgrCh);
    SpmiOpenChannel(PPID_PMI8950_SMBCHG_BATIF, FALSE, &ctx->BatIfCh);
    SpmiOpenChannel(PPID_PMI8950_SMBCHG_USBIN, FALSE, &ctx->UsbinCh);
    SpmiOpenChannel(PPID_PM8953_PON, FALSE, &ctx->PonCh);

    WledGetBrightness(ctx);
    return STATUS_SUCCESS;
}

static NTSTATUS
EvtDeviceReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResTrans)
{
    PPMIC_DEVICE_CTX ctx = GetPmicCtx(Device);
    UNREFERENCED_PARAMETER(ResTrans);

    SpmiCloseChannel(&ctx->WledSinkCh);
    SpmiCloseChannel(&ctx->HapticsCh);
    SpmiCloseChannel(&ctx->FgCh);
    SpmiCloseChannel(&ctx->ChgrCh);
    SpmiCloseChannel(&ctx->BatIfCh);
    SpmiCloseChannel(&ctx->UsbinCh);
    SpmiCloseChannel(&ctx->PonCh);
    UnmapPhysPage((PVOID*)&ctx->TsensBase);
    UnmapPhysPage((PVOID*)&ctx->GpioSda);
    UnmapPhysPage((PVOID*)&ctx->GpioScl);
    return STATUS_SUCCESS;
}

static NTSTATUS
EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG qCfg;
    WDFDEVICE device;
    PPMIC_DEVICE_CTX ctx;
    NTSTATUS status;
    DECLARE_CONST_UNICODE_STRING(ntName, TISSOT_PMIC_NT_NAME);
    DECLARE_CONST_UNICODE_STRING(symName, TISSOT_PMIC_SYM_NAME);

    UNREFERENCED_PARAMETER(Driver);

    status = WdfDeviceInitAssignName(DeviceInit, &ntName);
    if (!NT_SUCCESS(status)) return status;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtDevicePrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtDeviceReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, PMIC_DEVICE_CTX);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) return status;

    ctx = GetPmicCtx(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;
    ExInitializeFastMutex(&ctx->HwLock);

    status = WdfDeviceCreateSymbolicLink(device, &symName);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchSequential);
    qCfg.EvtIoDeviceControl = EvtIoDeviceControl;
    return WdfIoQueueCreate(device, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
