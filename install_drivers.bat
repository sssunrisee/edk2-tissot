@echo off
title Xiaomi Mi A1 (tissot) Windows 11 ARM64 Driver Pack Installer
echo ==============================================================
echo  Xiaomi Mi A1 (tissot) - Windows 11 ARM64 Driver Installer
echo  1. TissotTouch.sys   (FT5406 5-Finger Touch + Vol/Power Keys)
echo  2. TissotBattery.sys (Native Windows Battery Icon - PMI8950)
echo  3. TissotPmic.sys    (Backlight + Haptics + TSENS + BMI120)
echo  4. Win11 UI Speed Optimization (Disable Mica/Animations)
echo ==============================================================
echo.

cd /d "%~dp0"

echo [1/5] Installing test-signing certificate into Root & TrustedPublisher...
certutil -addstore -f Root TissotTestCert.cer >nul 2>&1
certutil -addstore -f TrustedPublisher TissotTestCert.cer >nul 2>&1

echo [2/5] Installing TissotTouch (Touchscreen + VolUp/VolDown/Power)...
TissotSetup.exe ROOT\TISSOT_TOUCH "%~dp0TissotTouch\TissotTouch.inf"

echo [3/5] Installing TissotBattery (Native Battery % + Charging)...
TissotSetup.exe ROOT\TISSOT_BATTERY "%~dp0TissotBattery\TissotBattery.inf"

echo [4/5] Installing TissotPmic (Backlight + Haptics + Thermal + Accel)...
TissotSetup.exe ROOT\TISSOT_PMIC "%~dp0TissotPmic\TissotPmic.inf"

echo [5/5] Optimizing Windows 11 UI for Basic Display + Checking Hardware...
TissotControl.exe optimize
TissotControl.exe status

echo.
echo ==============================================================
echo  ALL DONE! Touch, Buttons, Battery, Backlight & Sensors Ready!
echo  Try: TissotControl.exe brightness 60
echo       TissotControl.exe vibrate 150
echo       TissotControl.exe rotate 90
echo ==============================================================
pause
