/*
 * TissotTouch.sys — Xiaomi Mi A1 (MSM8953) FocalTech FT5406 5-Finger Multitouch
 * & Hardware Buttons (VolUp / VolDown / Power) KMDF + VHF Driver for Windows 11 ARM64
 *
 * Hardware verified directly from live msm8953-xiaomi-tissot.dtb:
 *   - BLSP1 QUP3 I2C v2.2.1 @ 0x078B7000 (100 kHz, 19.2 MHz XO)
 *   - TLMM GPIO 10 (SDA), 11 (SCL) -> func 2 (blsp_i2c3)
 *   - TLMM GPIO 64 (Touch RST active-low), 65 (Touch IRQ active-low)
 *   - FocalTech FT5406 @ 7-bit I2C addr 0x38 (1080x1920, 5 simultaneous contacts)
 *   - TLMM GPIO 85 (Volume Up, active-low)
 *   - PM8953 PON @ SPMI SID 0 0x0810: BIT 0 = Power, BIT 1 = Volume Down
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <ntddk.h>
#include <wdf.h>
#include <vhf.h>
#include "..\..\common\msm8953_hw.h"

#define TOUCH_MAX_CONTACTS  5
#define TOUCH_MAX_X         1080
#define TOUCH_MAX_Y         1920
#define FT5X06_I2C_ADDR     0x38U

/* QUP v2.2.1 Register Offsets */
#define QUP_CONFIG          0x000UL
#define QUP_STATE           0x004UL
#define QUP_IO_MODE         0x008UL
#define QUP_SW_RESET        0x00CUL
#define QUP_OPERATIONAL     0x018UL
#define QUP_ERROR_FLAGS     0x01CUL
#define QUP_ERROR_FLAGS_EN  0x020UL
#define QUP_OUT_FIFO_BASE   0x110UL
#define QUP_MX_WRITE_CNT    0x150UL
#define QUP_MX_READ_CNT     0x208UL
#define QUP_IN_FIFO_BASE    0x218UL
#define QUP_I2C_CLK_CTL     0x400UL
#define QUP_I2C_STATUS      0x404UL
#define QUP_I2C_MASTER_GEN  0x408UL

#define QUP_STATE_RESET     0UL
#define QUP_STATE_RUN       1UL
#define QUP_STATE_VALID     (1UL << 2)
#define QUP_IN_NOT_EMPTY    (1UL << 5)
#define QUP_I2C_NACK_FLAG   (1UL << 3)

#define QUP_TAG_V2_START       0x81U
#define QUP_TAG_V2_DATAWR      0x82U
#define QUP_TAG_V2_DATARD_STOP 0x87U

/* Windows 10/11 Precision 5-Finger Multitouch HID Descriptor */
#define FINGER_COLLECTION \
    0x09, 0x22,       /* Usage (Finger) */ \
    0xA1, 0x02,       /* Collection (Logical) */ \
    0x09, 0x42,       /*   Usage (Tip Switch) */ \
    0x09, 0x32,       /*   Usage (In Range) */ \
    0x15, 0x00,       /*   Logical Minimum (0) */ \
    0x25, 0x01,       /*   Logical Maximum (1) */ \
    0x75, 0x01,       /*   Report Size (1) */ \
    0x95, 0x02,       /*   Report Count (2) */ \
    0x81, 0x02,       /*   Input (Data,Var,Abs) */ \
    0x75, 0x06,       /*   Report Size (6) */ \
    0x95, 0x01,       /*   Report Count (1) */ \
    0x81, 0x03,       /*   Input (Const,Var,Abs) */ \
    0x09, 0x51,       /*   Usage (Contact Identifier) */ \
    0x75, 0x08,       /*   Report Size (8) */ \
    0x95, 0x01,       /*   Report Count (1) */ \
    0x15, 0x00,       /*   Logical Minimum (0) */ \
    0x25, 0x0F,       /*   Logical Maximum (15) */ \
    0x81, 0x02,       /*   Input (Data,Var,Abs) */ \
    0x05, 0x01,       /*   Usage Page (Generic Desktop) */ \
    0x09, 0x30,       /*   Usage (X) */ \
    0x15, 0x00,       /*   Logical Minimum (0) */ \
    0x26, 0x38, 0x04, /*   Logical Maximum (1080) */ \
    0x35, 0x00,       /*   Physical Minimum (0) */ \
    0x46, 0xA8, 0x02, /*   Physical Maximum (680 = 68.0mm) */ \
    0x55, 0x0E,       /*   Unit Exponent (-2 -> 0.1mm) */ \
    0x65, 0x11,       /*   Unit (SI Linear: cm) */ \
    0x75, 0x10,       /*   Report Size (16) */ \
    0x95, 0x01,       /*   Report Count (1) */ \
    0x81, 0x02,       /*   Input (Data,Var,Abs) */ \
    0x09, 0x31,       /*   Usage (Y) */ \
    0x26, 0x80, 0x07, /*   Logical Maximum (1920) */ \
    0x46, 0xC4, 0x04, /*   Physical Maximum (1220 = 122.0mm) */ \
    0x81, 0x02,       /*   Input (Data,Var,Abs) */ \
    0x05, 0x0D,       /*   Usage Page (Digitizers) */ \
    0x55, 0x00,       /*   Unit Exponent (0) */ \
    0x65, 0x00,       /*   Unit (None) */ \
    0xC0              /* End Collection */

static const UCHAR g_TouchReportDescriptor[] = {
    0x05, 0x0D,       /* Usage Page (Digitizers) */
    0x09, 0x04,       /* Usage (Touch Screen) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, 0x01,       /*   Report ID (1) */
    FINGER_COLLECTION,
    FINGER_COLLECTION,
    FINGER_COLLECTION,
    FINGER_COLLECTION,
    FINGER_COLLECTION,
    0x05, 0x0D,       /*   Usage Page (Digitizers) */
    0x09, 0x56,       /*   Usage (Scan Time) */
    0x55, 0x0C,       /*   Unit Exponent (-4 -> 100us) */
    0x66, 0x01, 0x10, /*   Unit (SI Time: Seconds) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x27, 0xFF, 0xFF, 0x00, 0x00, /* Logical Maximum (65535) */
    0x75, 0x10,       /*   Report Size (16) */
    0x95, 0x01,       /*   Report Count (1) */
    0x81, 0x02,       /*   Input (Data,Var,Abs) */
    0x55, 0x00,       /*   Unit Exponent (0) */
    0x65, 0x00,       /*   Unit (None) */
    0x09, 0x54,       /*   Usage (Contact Count) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x05,       /*   Logical Maximum (5) */
    0x75, 0x08,       /*   Report Size (8) */
    0x95, 0x01,       /*   Report Count (1) */
    0x81, 0x02,       /*   Input (Data,Var,Abs) */
    0x85, 0x02,       /*   Report ID (2 - Feature) */
    0x09, 0x55,       /*   Usage (Contact Count Maximum) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x05,       /*   Logical Maximum (5) */
    0x75, 0x08,       /*   Report Size (8) */
    0x95, 0x01,       /*   Report Count (1) */
    0xB1, 0x02,       /*   Feature (Data,Var,Abs) */
    0xC0              /* End Collection */
};

/* Hardware Buttons HID Descriptor: Consumer Control (VolUp/VolDown) + System Sleep */
static const UCHAR g_ButtonsReportDescriptor[] = {
    0x05, 0x0C,       /* Usage Page (Consumer) */
    0x09, 0x01,       /* Usage (Consumer Control) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, 0x01,       /*   Report ID (1) */
    0x09, 0xE9,       /*   Usage (Volume Increment) */
    0x09, 0xEA,       /*   Usage (Volume Decrement) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x01,       /*   Logical Maximum (1) */
    0x75, 0x01,       /*   Report Size (1) */
    0x95, 0x02,       /*   Report Count (2) */
    0x81, 0x02,       /*   Input (Data,Var,Abs) */
    0x75, 0x06,       /*   Report Size (6) */
    0x95, 0x01,       /*   Report Count (1) */
    0x81, 0x03,       /*   Input (Const,Var,Abs) */
    0xC0,             /* End Collection */

    0x05, 0x01,       /* Usage Page (Generic Desktop) */
    0x09, 0x80,       /* Usage (System Control) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, 0x02,       /*   Report ID (2) */
    0x09, 0x82,       /*   Usage (System Sleep) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x01,       /*   Logical Maximum (1) */
    0x75, 0x01,       /*   Report Size (1) */
    0x95, 0x01,       /*   Report Count (1) */
    0x81, 0x02,       /*   Input (Data,Var,Abs) */
    0x75, 0x07,       /*   Report Size (7) */
    0x95, 0x01,       /*   Report Count (1) */
    0x81, 0x03,       /*   Input (Const,Var,Abs) */
    0xC0              /* End Collection */
};

#pragma pack(push, 1)
typedef struct _TOUCH_CONTACT_REPORT {
    UCHAR  Flags;     /* bit0 = TipSwitch, bit1 = InRange */
    UCHAR  ContactId;
    USHORT X;
    USHORT Y;
} TOUCH_CONTACT_REPORT;

typedef struct _TOUCH_INPUT_REPORT {
    UCHAR                ReportId; /* 1 */
    TOUCH_CONTACT_REPORT Contacts[TOUCH_MAX_CONTACTS];
    USHORT               ScanTime;
    UCHAR                ContactCount;
} TOUCH_INPUT_REPORT;

typedef struct _BTN_REPORT {
    UCHAR ReportId;
    UCHAR Bits;
} BTN_REPORT;
#pragma pack(pop)

typedef struct _TOUCH_DEVICE_CTX {
    WDFDEVICE    Device;
    VHFHANDLE    VhfTouch;
    VHFHANDLE    VhfButtons;

    PUCHAR       QupBase;
    PUCHAR       GccVoteBase;
    PUCHAR       GccQup3Base;
    PUCHAR       GpioSda;
    PUCHAR       GpioScl;
    PUCHAR       GpioRst;
    PUCHAR       GpioIrq;
    PUCHAR       GpioVolUp;
    SPMI_CHANNEL PonCh;

    BOOLEAN      TouchPresent;
    BOOLEAN      PonPresent;

    KEVENT       StopEvent;
    PKTHREAD     PollThread;
} TOUCH_DEVICE_CTX, *PTOUCH_DEVICE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(TOUCH_DEVICE_CTX, GetTouchCtx)

static BOOLEAN
QupSetState(PUCHAR Qup, ULONG State)
{
    ULONG i, cur;
    for (i = 0; i < 5000UL; i++) {
        cur = READ_REGISTER_ULONG((PULONG)(Qup + QUP_STATE));
        if ((cur & QUP_STATE_VALID) != 0UL) break;
        KeStallExecutionProcessor(1);
    }
    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_STATE), State);
    for (i = 0; i < 5000UL; i++) {
        cur = READ_REGISTER_ULONG((PULONG)(Qup + QUP_STATE));
        if (((cur & QUP_STATE_VALID) != 0UL) && ((cur & 3UL) == State)) {
            return TRUE;
        }
        KeStallExecutionProcessor(1);
    }
    return FALSE;
}

static VOID
QupInitHardware(PTOUCH_DEVICE_CTX Ctx)
{
    ULONG val, i;
    LARGE_INTEGER delay;

    /* 1. Enable GCC BLSP1 AHB + QUP3 I2C 19.2 MHz XO clock */
    val = READ_REGISTER_ULONG((PULONG)(Ctx->GccVoteBase + GCC_BLSP1_AHB_VOTE_OFF));
    WRITE_REGISTER_ULONG((PULONG)(Ctx->GccVoteBase + GCC_BLSP1_AHB_VOTE_OFF), val | (1UL << 10));
    KeStallExecutionProcessor(50);

    WRITE_REGISTER_ULONG((PULONG)(Ctx->GccQup3Base + GCC_QUP3_RCGR_CFG_OFF), 0UL);
    WRITE_REGISTER_ULONG((PULONG)(Ctx->GccQup3Base + GCC_QUP3_RCGR_CMD_OFF), 1UL);
    for (i = 0; i < 1000UL; i++) {
        if ((READ_REGISTER_ULONG((PULONG)(Ctx->GccQup3Base + GCC_QUP3_RCGR_CMD_OFF)) & 1UL) == 0UL) break;
        KeStallExecutionProcessor(1);
    }
    val = READ_REGISTER_ULONG((PULONG)(Ctx->GccQup3Base + GCC_QUP3_CBCR_OFF));
    WRITE_REGISTER_ULONG((PULONG)(Ctx->GccQup3Base + GCC_QUP3_CBCR_OFF), val | 1UL);
    KeStallExecutionProcessor(100);

    /* 2. Configure TLMM GPIO 10 (SDA), 11 (SCL) -> func 2 (blsp_i2c3), pull-up */
    WRITE_REGISTER_ULONG((PULONG)(Ctx->GpioSda + TLMM_CFG_OFF), (2UL << 2) | 3UL);
    WRITE_REGISTER_ULONG((PULONG)(Ctx->GpioScl + TLMM_CFG_OFF), (2UL << 2) | 3UL);

    /* 3. Configure VolUp GPIO 85 (input, pull-up) and Touch IRQ GPIO 65 (input, pull-up) */
    WRITE_REGISTER_ULONG((PULONG)(Ctx->GpioVolUp + TLMM_CFG_OFF), 3UL);
    WRITE_REGISTER_ULONG((PULONG)(Ctx->GpioIrq + TLMM_CFG_OFF), 3UL);

    /* 4. Pulse Touch Reset GPIO 64 (active-low 10ms, then wait 160ms for FT5406 boot) */
    WRITE_REGISTER_ULONG((PULONG)(Ctx->GpioRst + TLMM_CFG_OFF), (1UL << 9) | (3UL << 6));
    WRITE_REGISTER_ULONG((PULONG)(Ctx->GpioRst + TLMM_IN_OUT_OFF), 0UL);
    delay.QuadPart = -100000LL; /* 10 ms */
    KeDelayExecutionThread(KernelMode, FALSE, &delay);
    WRITE_REGISTER_ULONG((PULONG)(Ctx->GpioRst + TLMM_IN_OUT_OFF), 2UL);
    delay.QuadPart = -1600000LL; /* 160 ms */
    KeDelayExecutionThread(KernelMode, FALSE, &delay);

    WRITE_REGISTER_ULONG((PULONG)(Ctx->QupBase + QUP_SW_RESET), 1UL);
    KeStallExecutionProcessor(100);
    QupSetState(Ctx->QupBase, QUP_STATE_RESET);
}

static BOOLEAN
QupI2cReadRegs(PUCHAR Qup, UCHAR Addr7, UCHAR RegAddr, PUCHAR Buf, UCHAR Len)
{
    UCHAR tx[8];
    UCHAR rx[40];
    ULONG rxCount = 0;
    ULONG timeout, i;

    if (Len == 0 || Len > 32) return FALSE;

    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_SW_RESET), 1UL);
    KeStallExecutionProcessor(20);
    if (!QupSetState(Qup, QUP_STATE_RESET)) return FALSE;

    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_CONFIG), (1UL << 13) | (1UL << 12) | (2UL << 8) | 7UL);
    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_IO_MODE), (1UL << 15) | (1UL << 14));
    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_I2C_MASTER_GEN), (1UL << 1));
    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_ERROR_FLAGS), 0xFFFFFFFFUL);
    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_ERROR_FLAGS_EN), 0UL);
    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_OPERATIONAL), 0x000FF0UL);

    tx[0] = QUP_TAG_V2_START;
    tx[1] = (UCHAR)(Addr7 << 1);
    tx[2] = QUP_TAG_V2_DATAWR;
    tx[3] = 1U;
    tx[4] = RegAddr;
    tx[5] = QUP_TAG_V2_START;
    tx[6] = (UCHAR)((Addr7 << 1) | 1U);
    tx[7] = QUP_TAG_V2_DATARD_STOP;

    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_MX_WRITE_CNT), 9UL);
    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_MX_READ_CNT), (ULONG)Len + 2UL);

    if (!QupSetState(Qup, QUP_STATE_RUN)) return FALSE;

    /* 100 kHz I2C from 19.2 MHz XO */
    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_I2C_CLK_CTL), (3UL << 8) | 0x5DUL);

    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_OUT_FIFO_BASE),
        (ULONG)tx[0] | ((ULONG)tx[1] << 8) | ((ULONG)tx[2] << 16) | ((ULONG)tx[3] << 24));
    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_OUT_FIFO_BASE),
        (ULONG)tx[4] | ((ULONG)tx[5] << 8) | ((ULONG)tx[6] << 16) | ((ULONG)tx[7] << 24));
    WRITE_REGISTER_ULONG((PULONG)(Qup + QUP_OUT_FIFO_BASE), (ULONG)Len);

    for (timeout = 0; timeout < 8000UL; timeout++) {
        ULONG i2cSts = READ_REGISTER_ULONG((PULONG)(Qup + QUP_I2C_STATUS));
        if ((i2cSts & QUP_I2C_NACK_FLAG) != 0UL) {
            QupSetState(Qup, QUP_STATE_RESET);
            return FALSE;
        }
        if ((READ_REGISTER_ULONG((PULONG)(Qup + QUP_OPERATIONAL)) & QUP_IN_NOT_EMPTY) != 0UL) {
            ULONG word = READ_REGISTER_ULONG((PULONG)(Qup + QUP_IN_FIFO_BASE));
            for (i = 0; i < 4 && rxCount < sizeof(rx); i++) {
                rx[rxCount++] = (UCHAR)((word >> (i * 8)) & 0xFFUL);
            }
            if (rxCount >= (ULONG)Len + 2UL) break;
        }
        KeStallExecutionProcessor(5);
    }

    QupSetState(Qup, QUP_STATE_RESET);

    if (rxCount < (ULONG)Len + 2UL) return FALSE;
    for (i = 0; i < Len; i++) {
        Buf[i] = rx[i + 2];
    }
    return TRUE;
}

static VOID
EvtVhfGetFeature(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
    )
{
    UNREFERENCED_PARAMETER(VhfClientContext);
    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket->reportId == 2 && HidTransferPacket->reportBufferLen >= 2) {
        HidTransferPacket->reportBuffer[0] = 2;
        HidTransferPacket->reportBuffer[1] = TOUCH_MAX_CONTACTS;
        VhfAsyncOperationComplete(VhfOperationHandle, STATUS_SUCCESS);
    } else {
        VhfAsyncOperationComplete(VhfOperationHandle, STATUS_INVALID_PARAMETER);
    }
}

static VOID
TouchPollThreadProc(PVOID StartContext)
{
    PTOUCH_DEVICE_CTX ctx = (PTOUCH_DEVICE_CTX)StartContext;
    LARGE_INTEGER interval;
    BOOLEAN hadContacts = FALSE;
    UCHAR prevVolBits = 0;
    UCHAR prevPwrBit = 0;
    USHORT scanTicks = 0;

    interval.QuadPart = -160000LL; /* ~16 ms (62.5 Hz) */

    for (;;) {
        NTSTATUS waitSt = KeWaitForSingleObject(&ctx->StopEvent, Executive, KernelMode, FALSE, &interval);
        if (waitSt == STATUS_SUCCESS) {
            break;
        }

        scanTicks += 160; /* 16 ms in 100us units */

        /* ---- 1. Poll FocalTech FT5406 5-Finger Multitouch ---- */
        if (ctx->TouchPresent && ctx->VhfTouch != NULL) {
            UCHAR tdStatus = 0;
            if (QupI2cReadRegs(ctx->QupBase, FT5X06_I2C_ADDR, 0x02U, &tdStatus, 1U)) {
                UCHAR count = tdStatus & 0x0FU;
                if (count > TOUCH_MAX_CONTACTS) {
                    count = 0;
                }

                if (count > 0) {
                    UCHAR raw[TOUCH_MAX_CONTACTS * 6];
                    if (QupI2cReadRegs(ctx->QupBase, FT5X06_I2C_ADDR, 0x03U, raw, (UCHAR)(count * 6U))) {
                        TOUCH_INPUT_REPORT rep;
                        HID_XFER_PACKET pkt;
                        UCHAR active = 0;
                        UCHAR i;

                        RtlZeroMemory(&rep, sizeof(rep));
                        rep.ReportId = 1;
                        rep.ScanTime = scanTicks;

                        for (i = 0; i < count; i++) {
                            UCHAR ev = (raw[i * 6] >> 6) & 0x03U;
                            USHORT x = (USHORT)(((USHORT)(raw[i * 6] & 0x0FU) << 8) | raw[i * 6 + 1]);
                            UCHAR id = (raw[i * 6 + 2] >> 4) & 0x0FU;
                            USHORT y = (USHORT)(((USHORT)(raw[i * 6 + 2] & 0x0FU) << 8) | raw[i * 6 + 3]);

                            if (x > TOUCH_MAX_X) x = TOUCH_MAX_X;
                            if (y > TOUCH_MAX_Y) y = TOUCH_MAX_Y;

                            /* ev 0=Down, 2=Contact -> TipSwitch|InRange; ev 1=Lift -> Up */
                            if (ev == 0 || ev == 2) {
                                rep.Contacts[active].Flags = 0x03; /* TipSwitch + InRange */
                                rep.Contacts[active].ContactId = id;
                                rep.Contacts[active].X = x;
                                rep.Contacts[active].Y = y;
                                active++;
                            }
                        }

                        rep.ContactCount = active;
                        pkt.reportBuffer = (PUCHAR)&rep;
                        pkt.reportBufferLen = sizeof(rep);
                        pkt.reportId = 1;
                        VhfReadReportSubmit(ctx->VhfTouch, &pkt);
                        hadContacts = (active > 0);
                    }
                } else if (hadContacts) {
                    /* All fingers lifted: submit final release packet */
                    TOUCH_INPUT_REPORT rep;
                    HID_XFER_PACKET pkt;
                    RtlZeroMemory(&rep, sizeof(rep));
                    rep.ReportId = 1;
                    rep.ScanTime = scanTicks;
                    rep.ContactCount = 0;
                    pkt.reportBuffer = (PUCHAR)&rep;
                    pkt.reportBufferLen = sizeof(rep);
                    pkt.reportId = 1;
                    VhfReadReportSubmit(ctx->VhfTouch, &pkt);
                    hadContacts = FALSE;
                }
            }
        }

        /* ---- 2. Poll Hardware Buttons (VolUp GPIO85, VolDown & Power PM8953 PON) ---- */
        if (ctx->VhfButtons != NULL) {
            UCHAR volBits = 0;
            UCHAR pwrBit = 0;

            /* Volume Up: TLMM GPIO 85 active-low (IN bit 0 == 0 when pressed) */
            if ((READ_REGISTER_ULONG((PULONG)(ctx->GpioVolUp + TLMM_IN_OUT_OFF)) & 1UL) == 0UL) {
                volBits |= 0x01;
            }

            /* Volume Down (BIT 1) & Power (BIT 0): PM8953 PON_INT_RT_STS (0x0810) */
            if (ctx->PonPresent) {
                UCHAR ponSts = 0;
                if (SpmiReadByte(&ctx->PonCh, 0x10U, &ponSts)) {
                    if ((ponSts & 0x02U) != 0U) volBits |= 0x02;
                    if ((ponSts & 0x01U) != 0U) pwrBit = 0x01;
                }
            }

            if (volBits != prevVolBits) {
                BTN_REPORT brep = { 1, volBits };
                HID_XFER_PACKET pkt = { (PUCHAR)&brep, sizeof(brep), 1 };
                VhfReadReportSubmit(ctx->VhfButtons, &pkt);
                prevVolBits = volBits;
            }

            if (pwrBit != prevPwrBit) {
                BTN_REPORT brep = { 2, pwrBit };
                HID_XFER_PACKET pkt = { (PUCHAR)&brep, sizeof(brep), 2 };
                VhfReadReportSubmit(ctx->VhfButtons, &pkt);
                prevPwrBit = pwrBit;
            }
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS
EvtDevicePrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResRaw, WDFCMRESLIST ResTrans)
{
    PTOUCH_DEVICE_CTX ctx = GetTouchCtx(Device);
    VHF_CONFIG vhfCfg;
    NTSTATUS status;
    UCHAR chipId[2] = { 0, 0 };
    HANDLE threadHandle = NULL;

    UNREFERENCED_PARAMETER(ResRaw);
    UNREFERENCED_PARAMETER(ResTrans);

    ctx->QupBase     = (PUCHAR)MapPhysPage(MSM8953_QUP3_I2C_PA);
    ctx->GccVoteBase = (PUCHAR)MapPhysPage(MSM8953_GCC_BLSP1_VOTE_PA);
    ctx->GccQup3Base = (PUCHAR)MapPhysPage(MSM8953_GCC_QUP3_I2C_PA);
    ctx->GpioSda     = (PUCHAR)MapPhysPage(MSM8953_TLMM_GPIO_PA(GPIO_I2C3_SDA));
    ctx->GpioScl     = (PUCHAR)MapPhysPage(MSM8953_TLMM_GPIO_PA(GPIO_I2C3_SCL));
    ctx->GpioRst     = (PUCHAR)MapPhysPage(MSM8953_TLMM_GPIO_PA(GPIO_TOUCH_RST));
    ctx->GpioIrq     = (PUCHAR)MapPhysPage(MSM8953_TLMM_GPIO_PA(GPIO_TOUCH_IRQ));
    ctx->GpioVolUp   = (PUCHAR)MapPhysPage(MSM8953_TLMM_GPIO_PA(GPIO_VOL_UP));

    if (!ctx->QupBase || !ctx->GccVoteBase || !ctx->GccQup3Base ||
        !ctx->GpioSda || !ctx->GpioScl || !ctx->GpioRst || !ctx->GpioIrq || !ctx->GpioVolUp) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    QupInitHardware(ctx);
    ctx->TouchPresent = QupI2cReadRegs(ctx->QupBase, FT5X06_I2C_ADDR, 0xA3U, chipId, 2U);
    ctx->PonPresent   = SpmiOpenChannel(PPID_PM8953_PON, FALSE, &ctx->PonCh);

    /* Create VHF Virtual HID Touchscreen */
    if (ctx->TouchPresent) {
        VHF_CONFIG_INIT(&vhfCfg,
                        WdfDeviceWdmGetDeviceObject(Device),
                        sizeof(g_TouchReportDescriptor),
                        (PUCHAR)g_TouchReportDescriptor);
        vhfCfg.VendorID  = 0x2808; /* FocalTech */
        vhfCfg.ProductID = 0x5406;
        vhfCfg.VersionNumber = 0x0100;
        vhfCfg.VhfClientContext = ctx;
        vhfCfg.EvtVhfAsyncOperationGetFeature = EvtVhfGetFeature;

        status = VhfCreate(&vhfCfg, &ctx->VhfTouch);
        if (NT_SUCCESS(status)) {
            VhfStart(ctx->VhfTouch);
        }
    }

    /* Create VHF Virtual HID Buttons */
    VHF_CONFIG_INIT(&vhfCfg,
                    WdfDeviceWdmGetDeviceObject(Device),
                    sizeof(g_ButtonsReportDescriptor),
                    (PUCHAR)g_ButtonsReportDescriptor);
    vhfCfg.VendorID  = 0x2717; /* Xiaomi */
    vhfCfg.ProductID = 0x8953;
    vhfCfg.VersionNumber = 0x0100;
    vhfCfg.VhfClientContext = ctx;

    status = VhfCreate(&vhfCfg, &ctx->VhfButtons);
    if (NT_SUCCESS(status)) {
        VhfStart(ctx->VhfButtons);
    }

    /* Start passive-level polling thread */
    KeInitializeEvent(&ctx->StopEvent, NotificationEvent, FALSE);
    status = PsCreateSystemThread(&threadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL, TouchPollThreadProc, ctx);
    if (NT_SUCCESS(status)) {
        ObReferenceObjectByHandle(threadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID*)&ctx->PollThread, NULL);
        ZwClose(threadHandle);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS
EvtDeviceReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResTrans)
{
    PTOUCH_DEVICE_CTX ctx = GetTouchCtx(Device);
    UNREFERENCED_PARAMETER(ResTrans);

    if (ctx->PollThread) {
        KeSetEvent(&ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(ctx->PollThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(ctx->PollThread);
        ctx->PollThread = NULL;
    }

    if (ctx->VhfTouch) {
        VhfDelete(ctx->VhfTouch, TRUE);
        ctx->VhfTouch = NULL;
    }
    if (ctx->VhfButtons) {
        VhfDelete(ctx->VhfButtons, TRUE);
        ctx->VhfButtons = NULL;
    }

    SpmiCloseChannel(&ctx->PonCh);
    UnmapPhysPage((PVOID*)&ctx->QupBase);
    UnmapPhysPage((PVOID*)&ctx->GccVoteBase);
    UnmapPhysPage((PVOID*)&ctx->GccQup3Base);
    UnmapPhysPage((PVOID*)&ctx->GpioSda);
    UnmapPhysPage((PVOID*)&ctx->GpioScl);
    UnmapPhysPage((PVOID*)&ctx->GpioRst);
    UnmapPhysPage((PVOID*)&ctx->GpioIrq);
    UnmapPhysPage((PVOID*)&ctx->GpioVolUp);

    return STATUS_SUCCESS;
}

static NTSTATUS
EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDFDEVICE device;
    PTOUCH_DEVICE_CTX ctx;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware = EvtDevicePrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware = EvtDeviceReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, TOUCH_DEVICE_CTX);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = GetTouchCtx(device);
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
