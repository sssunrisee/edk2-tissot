/*
 * Shared IOCTL Interface between TissotPmic.sys (kernel) and TissotControl.exe (usermode)
 * SPDX-License-Identifier: BSD-2-Clause
 */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif

#define TISSOT_PMIC_DOS_NAME        L"\\\\.\\TissotPmic"
#define TISSOT_PMIC_NT_NAME         L"\\Device\\TissotPmic"
#define TISSOT_PMIC_SYM_NAME        L"\\DosDevices\\TissotPmic"

#define FILE_DEVICE_TISSOT          0x8953

#define IOCTL_TISSOT_GET_BRIGHTNESS CTL_CODE(FILE_DEVICE_TISSOT, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TISSOT_SET_BRIGHTNESS CTL_CODE(FILE_DEVICE_TISSOT, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TISSOT_VIBRATE        CTL_CODE(FILE_DEVICE_TISSOT, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TISSOT_READ_THERMAL   CTL_CODE(FILE_DEVICE_TISSOT, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TISSOT_READ_ACCEL     CTL_CODE(FILE_DEVICE_TISSOT, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TISSOT_GET_STATUS     CTL_CODE(FILE_DEVICE_TISSOT, 0x806, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _TISSOT_BRIGHTNESS {
    ULONG Level;      /* 0 .. 4095 (12-bit PMI8950 WLED4) */
    ULONG Percent;    /* 0 .. 100 */
} TISSOT_BRIGHTNESS, *PTISSOT_BRIGHTNESS;

typedef struct _TISSOT_VIBRATE {
    ULONG DurationMs; /* 10 .. 2000 ms */
} TISSOT_VIBRATE, *PTISSOT_VIBRATE;

typedef struct _TISSOT_THERMAL {
    ULONG SensorCount;
    LONG  TempDeciC[16]; /* Signed deci-Celsius (e.g. 425 = 42.5 C), -9999 if invalid */
} TISSOT_THERMAL, *PTISSOT_THERMAL;

typedef struct _TISSOT_ACCEL {
    ULONG Valid;
    UCHAR ChipId;
    SHORT RawX;
    SHORT RawY;
    SHORT RawZ;
} TISSOT_ACCEL, *PTISSOT_ACCEL;

typedef struct _TISSOT_PMIC_STATUS {
    ULONG BatteryPercent;
    UCHAR RawSoc;
    UCHAR ChgrSts;
    UCHAR UsbinSts;
    UCHAR OtgVbusOn;
    UCHAR PonRtSts;
    ULONG BrightnessLevel;
} TISSOT_PMIC_STATUS, *PTISSOT_PMIC_STATUS;
