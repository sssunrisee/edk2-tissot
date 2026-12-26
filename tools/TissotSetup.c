/*
 * TissotSetup.exe — Zero-dependency ARM64 Root-Enumerated PnP Driver Installer
 * Replaces devcon.exe: creates ROOT\TISSOT_* device if absent, installs INF cleanly.
 * Usage: TissotSetup.exe <HardwareId> <FullPathToInf>
 * SPDX-License-Identifier: BSD-2-Clause
 */
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <stdio.h>

#ifndef MAX_CLASS_NAME_LEN
#define MAX_CLASS_NAME_LEN 32
#endif

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "newdev.lib")

static BOOL
DeviceExists(LPCWSTR HardwareId)
{
    HDEVINFO hDev = SetupDiGetClassDevsW(NULL, L"ROOT", NULL, DIGCF_ALLCLASSES);
    SP_DEVINFO_DATA devData;
    DWORD idx = 0;
    BOOL found = FALSE;

    if (hDev == INVALID_HANDLE_VALUE) return FALSE;
    devData.cbSize = sizeof(devData);

    while (SetupDiEnumDeviceInfo(hDev, idx++, &devData)) {
        WCHAR buf[512];
        if (SetupDiGetDeviceRegistryPropertyW(hDev, &devData, SPDRP_HARDWAREID, NULL, (PBYTE)buf, sizeof(buf), NULL)) {
            LPCWSTR p = buf;
            while (*p) {
                if (_wcsicmp(p, HardwareId) == 0) {
                    found = TRUE;
                    break;
                }
                p += wcslen(p) + 1;
            }
            if (found) break;
        }
    }
    SetupDiDestroyDeviceInfoList(hDev);
    return found;
}

int wmain(int argc, wchar_t* argv[])
{
    GUID classGuid;
    WCHAR className[MAX_CLASS_NAME_LEN];
    WCHAR fullInf[MAX_PATH];
    HDEVINFO devInfoSet = INVALID_HANDLE_VALUE;
    SP_DEVINFO_DATA devInfoData;
    WCHAR hwIdMulti[256];
    BOOL rebootReq = FALSE;

    if (argc < 3) {
        wprintf(L"Usage: TissotSetup.exe <HardwareId> <PathToInf>\n");
        return 1;
    }

    LPCWSTR hwId = argv[1];
    if (!GetFullPathNameW(argv[2], MAX_PATH, fullInf, NULL)) {
        wprintf(L"ERROR: Invalid INF path: %s\n", argv[2]);
        return 2;
    }

    if (!SetupDiGetINFClassW(fullInf, &classGuid, className, MAX_CLASS_NAME_LEN, NULL)) {
        wprintf(L"ERROR: SetupDiGetINFClassW failed (%lu) for %s\n", GetLastError(), fullInf);
        return 3;
    }

    if (!DeviceExists(hwId)) {
        devInfoSet = SetupDiCreateDeviceInfoList(&classGuid, NULL);
        if (devInfoSet == INVALID_HANDLE_VALUE) {
            wprintf(L"ERROR: SetupDiCreateDeviceInfoList failed (%lu)\n", GetLastError());
            return 4;
        }

        devInfoData.cbSize = sizeof(devInfoData);
        if (!SetupDiCreateDeviceInfoW(devInfoSet, className, &classGuid, NULL, NULL, DICD_GENERATE_ID, &devInfoData)) {
            wprintf(L"ERROR: SetupDiCreateDeviceInfoW failed (%lu)\n", GetLastError());
            SetupDiDestroyDeviceInfoList(devInfoSet);
            return 5;
        }

        ZeroMemory(hwIdMulti, sizeof(hwIdMulti));
        wcsncpy_s(hwIdMulti, 254, hwId, _TRUNCATE);
        if (!SetupDiSetDeviceRegistryPropertyW(devInfoSet, &devInfoData, SPDRP_HARDWAREID,
                                               (const BYTE*)hwIdMulti,
                                               (DWORD)((wcslen(hwIdMulti) + 2) * sizeof(WCHAR)))) {
            wprintf(L"ERROR: SetupDiSetDeviceRegistryPropertyW failed (%lu)\n", GetLastError());
            SetupDiDestroyDeviceInfoList(devInfoSet);
            return 6;
        }

        if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, devInfoSet, &devInfoData)) {
            wprintf(L"ERROR: DIF_REGISTERDEVICE failed (%lu)\n", GetLastError());
            SetupDiDestroyDeviceInfoList(devInfoSet);
            return 7;
        }
        SetupDiDestroyDeviceInfoList(devInfoSet);
        wprintf(L"Created device %s\n", hwId);
    } else {
        wprintf(L"Device %s already exists, updating driver...\n", hwId);
    }

    if (!UpdateDriverForPlugAndPlayDevicesW(NULL, hwId, fullInf, INSTALLFLAG_FORCE, &rebootReq)) {
        wprintf(L"ERROR: UpdateDriverForPlugAndPlayDevicesW failed (%lu / 0x%08lX)\n", GetLastError(), GetLastError());
        return 8;
    }

    wprintf(L"SUCCESS: Installed %s -> %s (RebootRequired=%d)\n", hwId, fullInf, rebootReq ? 1 : 0);
    return 0;
}
