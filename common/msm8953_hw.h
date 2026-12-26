/*
 * Shared Hardware Register Definitions & Safe SPMI / TLMM Helpers
 * for Xiaomi Mi A1 (tissot / Qualcomm MSM8953 + PM8953 + PMI8950)
 *
 * All addresses verified directly against live Mi A1 DTB and UEFI bringup.
 * SPDX-License-Identifier: BSD-2-Clause
 */
#pragma once

#include <ntddk.h>

/* ================= MSM8953 Physical MMIO Bases ================= */
#define MSM8953_TLMM_BASE           0x01000000ULL
#define MSM8953_TLMM_GPIO_PA(n)     (MSM8953_TLMM_BASE + ((ULONG64)(n) * 0x1000ULL))
#define TLMM_CFG_OFF                0x0000UL
#define TLMM_IN_OUT_OFF             0x0004UL

#define MSM8953_GCC_BLSP1_VOTE_PA   0x01845000ULL
#define GCC_BLSP1_AHB_VOTE_OFF      0x0004UL
#define MSM8953_GCC_QUP3_I2C_PA     0x01804000ULL
#define GCC_QUP3_RCGR_CMD_OFF       0x0000UL
#define GCC_QUP3_RCGR_CFG_OFF       0x0004UL
#define GCC_QUP3_CBCR_OFF           0x0020UL

#define MSM8953_QUP3_I2C_PA         0x078B7000ULL
#define MSM8953_TSENS_TM_PA         0x004A9000ULL

/* ================= SPMI PMIC Arbiter v2 ================= */
#define SPMI_ARB_CORE_PA            0x0200F000ULL
#define SPMI_ARB_CHNLS_PA           0x02400000ULL
#define SPMI_ARB_OBSRVR_PA          0x02C00000ULL
#define SPMI_ARB_APID_MAP_OFF(n)    (0x0800UL + 4UL * (n))
#define SPMI_ARB_CHNL_PA(base, n)   ((base) + (0x8000ULL * (ULONG64)(n)))

#define SPMI_ARB_CMD_OFF            0x00UL
#define SPMI_ARB_STATUS_OFF         0x08UL
#define SPMI_ARB_WDATA0_OFF         0x10UL
#define SPMI_ARB_RDATA0_OFF         0x18UL

#define SPMI_OP_EXT_WRITEL          0UL
#define SPMI_OP_EXT_READL           1UL

/* Verified Xiaomi Mi A1 PM8953 (SID 0/1) & PMI8950 (SID 2/3) PPIDs */
#define PPID_PM8953_PON             0x008U  /* SID 0, 0x0800: Power + VolDown */
#define PPID_PMI8950_SMBCHG_CHGR    0x210U  /* SID 2, 0x1000: Charger Status */
#define PPID_PMI8950_SMBCHG_BATIF   0x212U  /* SID 2, 0x1200: BatIf + OTG 5V */
#define PPID_PMI8950_SMBCHG_USBIN   0x213U  /* SID 2, 0x1300: USB Input Status */
#define PPID_PMI8950_FG_SOC         0x240U  /* SID 2, 0x4000: Fuel Gauge SoC */
#define PPID_PMI8950_HAPTICS        0x3C0U  /* SID 3, 0xC000: ERM Haptics */
#define PPID_PMI8950_WLED_CTRL      0x3D8U  /* SID 3, 0xD800: WLED4 Control */
#define PPID_PMI8950_WLED_SINK      0x3D9U  /* SID 3, 0xD900: WLED4 Sink */

/* ================= Verified Mi A1 GPIOs ================= */
#define GPIO_I2C3_SDA               10U
#define GPIO_I2C3_SCL               11U
#define GPIO_SENSORS_SDA            14U
#define GPIO_SENSORS_SCL            15U
#define GPIO_HALL_SENSOR            44U
#define GPIO_TOUCH_RST              64U
#define GPIO_TOUCH_IRQ              65U
#define GPIO_VOL_UP                 85U

typedef struct _SPMI_CHANNEL {
    INT32  Apid;
    PUCHAR ObsBase;
    PUCHAR WrBase;
} SPMI_CHANNEL, *PSPMI_CHANNEL;

static __forceinline PVOID
MapPhysPage(ULONG64 PhysAddr)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)PhysAddr;
    return MmMapIoSpace(pa, PAGE_SIZE, MmNonCached);
}

static __forceinline VOID
UnmapPhysPage(PVOID* Ptr)
{
    if (Ptr && *Ptr) {
        MmUnmapIoSpace(*Ptr, PAGE_SIZE);
        *Ptr = NULL;
    }
}

static __forceinline BOOLEAN
SpmiOpenChannel(USHORT Ppid, BOOLEAN NeedWrite, PSPMI_CHANNEL Ch)
{
    PUCHAR core;
    UINT32 apid;

    RtlZeroMemory(Ch, sizeof(*Ch));
    Ch->Apid = -1;

    core = (PUCHAR)MapPhysPage(SPMI_ARB_CORE_PA);
    if (!core) {
        return FALSE;
    }

    for (apid = 0; apid < 512U; apid++) {
        ULONG val = READ_REGISTER_ULONG((PULONG)(core + SPMI_ARB_APID_MAP_OFF(apid)));
        if (((val >> 8) & 0xFFFU) == Ppid) {
            Ch->Apid = (INT32)apid;
            break;
        }
    }

    MmUnmapIoSpace(core, PAGE_SIZE);

    if (Ch->Apid < 0) {
        return FALSE;
    }

    Ch->ObsBase = (PUCHAR)MapPhysPage(SPMI_ARB_CHNL_PA(SPMI_ARB_OBSRVR_PA, (UINT32)Ch->Apid));
    if (!Ch->ObsBase) {
        Ch->Apid = -1;
        return FALSE;
    }

    if (NeedWrite) {
        Ch->WrBase = (PUCHAR)MapPhysPage(SPMI_ARB_CHNL_PA(SPMI_ARB_CHNLS_PA, (UINT32)Ch->Apid));
        if (!Ch->WrBase) {
            UnmapPhysPage((PVOID*)&Ch->ObsBase);
            Ch->Apid = -1;
            return FALSE;
        }
    }

    return TRUE;
}

static __forceinline VOID
SpmiCloseChannel(PSPMI_CHANNEL Ch)
{
    if (!Ch) return;
    UnmapPhysPage((PVOID*)&Ch->ObsBase);
    UnmapPhysPage((PVOID*)&Ch->WrBase);
    Ch->Apid = -1;
}

static __forceinline BOOLEAN
SpmiReadByte(PSPMI_CHANNEL Ch, UCHAR RegOff, PUCHAR OutVal)
{
    ULONG cmd, sts;
    ULONG timeout;

    if (!Ch || !Ch->ObsBase || !OutVal) {
        return FALSE;
    }

    cmd = (SPMI_OP_EXT_READL << 27) | ((ULONG)RegOff << 4);
    WRITE_REGISTER_ULONG((PULONG)(Ch->ObsBase + SPMI_ARB_CMD_OFF), cmd);

    for (timeout = 0; timeout < 10000UL; timeout++) {
        sts = READ_REGISTER_ULONG((PULONG)(Ch->ObsBase + SPMI_ARB_STATUS_OFF));
        if (sts != 0UL) {
            if ((sts & 1UL) != 0UL) {
                *OutVal = (UCHAR)(READ_REGISTER_ULONG((PULONG)(Ch->ObsBase + SPMI_ARB_RDATA0_OFF)) & 0xFFUL);
                return TRUE;
            }
            return FALSE;
        }
        KeStallExecutionProcessor(1);
    }
    return FALSE;
}

static __forceinline BOOLEAN
SpmiWriteByte(PSPMI_CHANNEL Ch, UCHAR RegOff, UCHAR Val)
{
    ULONG cmd, sts;
    ULONG timeout;

    if (!Ch || !Ch->WrBase) {
        return FALSE;
    }

    WRITE_REGISTER_ULONG((PULONG)(Ch->WrBase + SPMI_ARB_WDATA0_OFF), (ULONG)Val);
    cmd = (SPMI_OP_EXT_WRITEL << 27) | ((ULONG)RegOff << 4);
    WRITE_REGISTER_ULONG((PULONG)(Ch->WrBase + SPMI_ARB_CMD_OFF), cmd);

    for (timeout = 0; timeout < 10000UL; timeout++) {
        sts = READ_REGISTER_ULONG((PULONG)(Ch->WrBase + SPMI_ARB_STATUS_OFF));
        if (sts != 0UL) {
            return ((sts & 1UL) != 0UL);
        }
        KeStallExecutionProcessor(1);
    }
    return FALSE;
}
