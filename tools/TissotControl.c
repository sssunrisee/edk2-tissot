/*
 * TissotControl.exe — Xiaomi Mi A1 Windows 11 Hardware Control Utility (ARM64)
 * Controls PMI8950 Backlight, ERM Haptics, TSENS Thermal, BMI120 Auto-Rotate,
 * Screen Rotation, and Windows 11 Performance Optimization for Basic Display.
 * SPDX-License-Identifier: BSD-2-Clause
 */
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "..\common\tissot_ioctl.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")

static HANDLE OpenPmic(void)
{
    return CreateFileW(TISSOT_PMIC_DOS_NAME, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

static BOOL SetRotation(DWORD Orientation)
{
    DEVMODEW dm;
    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm)) return FALSE;

    BOOL curPortrait = (dm.dmDisplayOrientation == DMDO_DEFAULT || dm.dmDisplayOrientation == DMDO_180);
    BOOL newPortrait = (Orientation == DMDO_DEFAULT || Orientation == DMDO_180);
    if (curPortrait != newPortrait) {
        DWORD tmp = dm.dmPelsWidth;
        dm.dmPelsWidth = dm.dmPelsHeight;
        dm.dmPelsHeight = tmp;
    }
    dm.dmDisplayOrientation = Orientation;
    dm.dmFields = DM_DISPLAYORIENTATION | DM_PELSWIDTH | DM_PELSHEIGHT;
    return (ChangeDisplaySettingsExW(NULL, &dm, NULL, CDS_UPDATEREGISTRY, NULL) == DISP_CHANGE_SUCCESSFUL);
}

static void OptimizeWin11(void)
{
    HKEY hKey;
    DWORD zero = 0, two = 2;

    if (RegCreateKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0, NULL, 0, KEY_SET_VALUE, NULL, &hKey, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(hKey, L"EnableTransparency", 0, REG_DWORD, (const BYTE*)&zero, sizeof(zero));
        RegCloseKey(hKey);
    }

    if (RegCreateKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\VisualEffects",
            0, NULL, 0, KEY_SET_VALUE, NULL, &hKey, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(hKey, L"VisualFXSetting", 0, REG_DWORD, (const BYTE*)&two, sizeof(two));
        RegCloseKey(hKey);
    }

    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Desktop\\WindowMetrics",
            0, NULL, 0, KEY_SET_VALUE, NULL, &hKey, NULL) == ERROR_SUCCESS) {
        const WCHAR off[] = L"0";
        RegSetValueExW(hKey, L"MinAnimate", 0, REG_SZ, (const BYTE*)off, sizeof(off));
        RegCloseKey(hKey);
    }

    BOOL fFalse = FALSE;
    SystemParametersInfoW(SPI_SETCLIENTAREAANIMATION, 0, (PVOID)FALSE, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
    SystemParametersInfoW(SPI_SETMENUANIMATION, 0, (PVOID)FALSE, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
    SystemParametersInfoW(SPI_SETDRAGFULLWINDOWS, FALSE, NULL, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
    SystemParametersInfoW(SPI_SETUIEFFECTS, 0, (PVOID)&fFalse, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);

    wprintf(L"OK: Disabled Win11 transparency (Mica/Acrylic) & animations for smooth Basic Display!\n");
}

static void PrintStatus(HANDLE h)
{
    TISSOT_PMIC_STATUS st;
    TISSOT_THERMAL th;
    TISSOT_ACCEL ac;
    DWORD br = 0;

    if (DeviceIoControl(h, IOCTL_TISSOT_GET_STATUS, NULL, 0, &st, sizeof(st), &br, NULL)) {
        wprintf(L"=== Xiaomi Mi A1 PMIC Status ===\n");
        wprintf(L"  Battery    : %lu%% (RawSoC=0x%02X, Chgr=0x%02X, UsbIn=0x%02X)\n",
                st.BatteryPercent, st.RawSoc, st.ChgrSts, st.UsbinSts);
        wprintf(L"  OTG 5V VBUS: %s\n", st.OtgVbusOn ? L"ON" : L"OFF");
        wprintf(L"  PON Keys   : 0x%02X (Pwr=%u, VolDown=%u)\n", st.PonRtSts, st.PonRtSts & 1, (st.PonRtSts >> 1) & 1);
        wprintf(L"  Backlight  : %lu / 4095 (%lu%%)\n", st.BrightnessLevel, (st.BrightnessLevel * 100UL) / 4095UL);
    }

    if (DeviceIoControl(h, IOCTL_TISSOT_READ_THERMAL, NULL, 0, &th, sizeof(th), &br, NULL)) {
        wprintf(L"=== MSM8953 TSENS Temperatures ===\n ");
        for (ULONG i = 0; i < th.SensorCount && i < 16; i++) {
            if (th.TempDeciC[i] > -500) {
                wprintf(L" S%lu:%ld.%ldC", i, th.TempDeciC[i] / 10, abs(th.TempDeciC[i] % 10));
            }
        }
        wprintf(L"\n");
    }

    if (DeviceIoControl(h, IOCTL_TISSOT_READ_ACCEL, NULL, 0, &ac, sizeof(ac), &br, NULL)) {
        wprintf(L"=== BMI120 Accelerometer ===\n");
        wprintf(L"  Valid=%lu ChipID=0x%02X X=%d Y=%d Z=%d\n", ac.Valid, ac.ChipId, ac.RawX, ac.RawY, ac.RawZ);
    }
}

int wmain(int argc, wchar_t* argv[])
{
    if (argc >= 2 && _wcsicmp(argv[1], L"optimize") == 0) {
        OptimizeWin11();
        return 0;
    }

    if (argc >= 3 && _wcsicmp(argv[1], L"rotate") == 0) {
        int deg = _wtoi(argv[2]);
        DWORD o = DMDO_DEFAULT;
        if (deg == 90) o = DMDO_90;
        else if (deg == 180) o = DMDO_180;
        else if (deg == 270) o = DMDO_270;
        wprintf(SetRotation(o) ? L"Rotated display to %d deg.\n" : L"Rotate failed.\n", deg);
        return 0;
    }

    HANDLE h = OpenPmic();
    if (h == INVALID_HANDLE_VALUE) {
        wprintf(L"ERROR: Cannot open %s (err=%lu). Install TissotPmic.sys first!\n",
                TISSOT_PMIC_DOS_NAME, GetLastError());
        return 1;
    }

    if (argc < 2 || _wcsicmp(argv[1], L"status") == 0) {
        PrintStatus(h);
    } else if (_wcsicmp(argv[1], L"brightness") == 0 && argc >= 3) {
        TISSOT_BRIGHTNESS b = { 0, (ULONG)_wtoi(argv[2]) };
        DWORD br = 0;
        if (DeviceIoControl(h, IOCTL_TISSOT_SET_BRIGHTNESS, &b, sizeof(b), NULL, 0, &br, NULL)) {
            wprintf(L"Backlight set to %lu%%\n", b.Percent);
        } else {
            wprintf(L"Backlight IOCTL failed (%lu)\n", GetLastError());
        }
    } else if (_wcsicmp(argv[1], L"vibrate") == 0) {
        TISSOT_VIBRATE v = { (argc >= 3) ? (ULONG)_wtoi(argv[2]) : 150UL };
        DWORD br = 0;
        DeviceIoControl(h, IOCTL_TISSOT_VIBRATE, &v, sizeof(v), NULL, 0, &br, NULL);
        wprintf(L"Vibrated %lu ms.\n", v.DurationMs);
    } else if (_wcsicmp(argv[1], L"autorotate") == 0) {
        DWORD lastOrient = 0xFFFFFFFFUL;
        wprintf(L"BMI120 Auto-Rotate daemon running (Ctrl+C to stop)...\n");
        for (;;) {
            TISSOT_ACCEL ac;
            DWORD br = 0;
            if (DeviceIoControl(h, IOCTL_TISSOT_READ_ACCEL, NULL, 0, &ac, sizeof(ac), &br, NULL) && ac.Valid) {
                /* Mi A1 mount matrix: screen X=RawY, screen Y=RawX */
                int ax = abs(ac.RawX);
                int ay = abs(ac.RawY);
                DWORD target = lastOrient;
                if (ax > 11000 && ay < 6000) {
                    target = (ac.RawX > 0) ? DMDO_DEFAULT : DMDO_180;
                } else if (ay > 11000 && ax < 6000) {
                    target = (ac.RawY > 0) ? DMDO_90 : DMDO_270;
                }
                if (target != 0xFFFFFFFFUL && target != lastOrient) {
                    if (SetRotation(target)) lastOrient = target;
                }
            }
            Sleep(500);
        }
    } else {
        wprintf(L"Xiaomi Mi A1 Hardware Control (TissotControl.exe)\n");
        wprintf(L"  status              - Show Battery, Backlight, TSENS Temp & BMI120 Accel\n");
        wprintf(L"  brightness <5..100> - Set screen backlight brightness percent\n");
        wprintf(L"  vibrate [ms]        - Trigger PMI8950 ERM haptics motor\n");
        wprintf(L"  rotate <0|90|180|270> - Rotate display immediately\n");
        wprintf(L"  autorotate          - Live BMI120 gravity auto-rotation loop\n");
        wprintf(L"  optimize            - Disable Win11 Mica/Acrylic & animations for max speed\n");
    }

    CloseHandle(h);
    return 0;
}
