$ErrorActionPreference = "Stop"

Write-Host "=== Discovering WDK & SDK paths ==="
$wdkArm64Pkg = (Get-ChildItem "$PSScriptRoot\packages" -Directory -Filter "Microsoft.Windows.WDK.ARM64*")[0].FullName
$wdkX64Pkg   = (Get-ChildItem "$PSScriptRoot\packages" -Directory -Filter "Microsoft.Windows.WDK.x64*")[0].FullName

$wdkRoot     = Join-Path $wdkArm64Pkg "c"
$incVer      = (Get-ChildItem "$wdkRoot\Include" -Directory | Where-Object { $_.Name -like "10.*" } | Sort-Object Name -Descending)[0].Name
# Pick KMDF 1.31 (or 1.15) so drivers load on Windows 11 22H2 (22621) AND 24H2!
$kmdfAvail   = Get-ChildItem "$wdkRoot\Include\wdf\kmdf" -Directory | Select-Object -ExpandProperty Name
if ($kmdfAvail -contains "1.31") { $kmdfVer = "1.31" }
elseif ($kmdfAvail -contains "1.15") { $kmdfVer = "1.15" }
else { $kmdfVer = ($kmdfAvail | Sort-Object)[0] }
$kmdfParts   = $kmdfVer.Split(".")
$kmdfMaj     = $kmdfParts[0]
$kmdfMin     = $kmdfParts[1]

$kmInc       = "$wdkRoot\Include\$incVer\km"
$sharedInc   = "$wdkRoot\Include\$incVer\shared"
$crtInc      = "$wdkRoot\Include\$incVer\km\crt"
$kmdfInc     = "$wdkRoot\Include\wdf\kmdf\$kmdfVer"
$kmLib       = "$wdkRoot\Lib\$incVer\km\arm64"
$kmdfLib     = "$wdkRoot\Lib\wdf\kmdf\arm64\$kmdfVer"

$inf2cat     = (Get-ChildItem "$wdkX64Pkg" -Recurse -Filter "inf2cat.exe" | Select-Object -First 1).FullName
$signtool    = (Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin" -Recurse -Filter "signtool.exe" | Where-Object { $_.FullName -like "*\x64\*" } | Sort-Object FullName -Descending | Select-Object -First 1).FullName

Write-Host "WDK Version : $incVer (KMDF $kmdfMaj.$kmdfMin)"
Write-Host "KM Include  : $kmInc"
Write-Host "KM Lib      : $kmLib"
Write-Host "KMDF Lib    : $kmdfLib"
Write-Host "inf2cat     : $inf2cat"
Write-Host "signtool    : $signtool"
Write-Host "cl.exe      : $((Get-Command cl.exe).Source)"

$distDir = Join-Path $PSScriptRoot "dist\TissotWin11Drivers"
$objDir  = Join-Path $PSScriptRoot "obj"
Remove-Item -Recurse -Force $distDir, $objDir -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $distDir, $objDir | Out-Null

function Build-KmdfDriver {
    param(
        [string]$Name,
        [string]$SrcFile,
        [string]$InfFile,
        [string[]]$ExtraLibs = @()
    )
    Write-Host "`n=== Building ARM64 KMDF Driver: $Name.sys ==="
    $outSub = Join-Path $distDir $Name
    New-Item -ItemType Directory -Force -Path $outSub | Out-Null
    $obj = Join-Path $objDir "$Name.obj"
    $sys = Join-Path $outSub "$Name.sys"

    $clArgs = @(
        "/nologo", "/kernel", "/W3", "/O2", "/GS-", "/Zi", "/c",
        "/D_ARM64_", "/DARM64",
        "/DKMDF_VERSION_MAJOR=$kmdfMaj", "/DKMDF_VERSION_MINOR=$kmdfMin",
        "/DNTDDI_VERSION=0x0A00000C", "/D_WIN32_WINNT=0x0A00",
        "/DPOOL_NX_OPTIN=1", "/DPOOL_ZERO_DOWN_LEVEL_SUPPORT=1",
        "/I$kmInc", "/I$sharedInc", "/I$crtInc", "/I$kmdfInc",
        "/Fo$obj", "/Fd$objDir\$Name.pdb",
        $SrcFile
    )
    & cl.exe @clArgs
    if ($LASTEXITCODE -ne 0) { throw "cl.exe failed for $Name" }

    $libs = @(
        "$kmdfLib\WdfDriverEntry.lib",
        "$kmdfLib\WdfLdr.lib",
        "$kmLib\ntoskrnl.lib",
        "$kmLib\hal.lib",
        "$kmLib\wmilib.lib",
        "$kmLib\libcntpr.lib",
        "$kmLib\BufferOverflowFastFailK.lib"
    )
    # Find ARM64 runtime / interlocked / security cookie helper libs in WDK/MSVC
    foreach ($cand in @("$kmLib\arm64rt.lib", "$kmLib\BufferOverflowK.lib", "$kmLib\wdm.lib", "$kmLib\ntstrsafe.lib")) {
        if (Test-Path $cand) { $libs += $cand }
    }
    $msvcArm64Lib = ($env:LIB -split ";" | Where-Object { $_ -like "*MSVC*\lib\ARM64" } | Select-Object -First 1)
    if ($msvcArm64Lib) {
        Write-Host "MSVC ARM64 Libs: $msvcArm64Lib"
        foreach ($cand in @("$msvcArm64Lib\arm64rt.lib", "$msvcArm64Lib\libvcruntime.lib")) {
            if (Test-Path $cand) { $libs += $cand }
        }
    }
    foreach ($el in $ExtraLibs) {
        $libs += "$kmLib\$el"
    }

    $linkArgs = @(
        "/nologo", "/DRIVER", "/SUBSYSTEM:NATIVE,10.00", "/MACHINE:ARM64",
        "/NODEFAULTLIB", "/INTEGRITYCHECK", "/OPT:REF", "/OPT:ICF",
        "/ENTRY:FxDriverEntry",
        "/OUT:$sys",
        $obj
    ) + $libs

    & link.exe @linkArgs
    if ($LASTEXITCODE -ne 0) { throw "link.exe failed for $Name" }

    Copy-Item $InfFile (Join-Path $outSub "$Name.inf") -Force
}

Build-KmdfDriver -Name "TissotTouch"   -SrcFile "$PSScriptRoot\drivers\TissotTouch\TissotTouch.c"     -InfFile "$PSScriptRoot\drivers\TissotTouch\TissotTouch.inf"     -ExtraLibs @("vhfkm.lib")
Build-KmdfDriver -Name "TissotBattery" -SrcFile "$PSScriptRoot\drivers\TissotBattery\TissotBattery.c" -InfFile "$PSScriptRoot\drivers\TissotBattery\TissotBattery.inf" -ExtraLibs @("battc.lib")
Build-KmdfDriver -Name "TissotPmic"    -SrcFile "$PSScriptRoot\drivers\TissotPmic\TissotPmic.c"       -InfFile "$PSScriptRoot\drivers\TissotPmic\TissotPmic.inf"

Write-Host "`n=== Building ARM64 Usermode Tools (TissotSetup.exe & TissotControl.exe) ==="
& cl.exe /nologo /W3 /O2 /MT /Fe:"$distDir\TissotSetup.exe"   "$PSScriptRoot\tools\TissotSetup.c"   setupapi.lib newdev.lib
if ($LASTEXITCODE -ne 0) { throw "TissotSetup.exe compile failed" }

& cl.exe /nologo /W3 /O2 /MT /Fe:"$distDir\TissotControl.exe" "$PSScriptRoot\tools\TissotControl.c" user32.lib advapi32.lib
if ($LASTEXITCODE -ne 0) { throw "TissotControl.exe compile failed" }

Copy-Item "$PSScriptRoot\install_drivers.bat" "$distDir\install_drivers.bat" -Force

Write-Host "`n=== Generating Test-Signing Certificate & Signing Drivers ==="
$cert = New-SelfSignedCertificate -Type CodeSigningCert `
    -Subject "CN=Tissot WOA Project Test Signing" `
    -KeyAlgorithm RSA -KeyLength 2048 -HashAlgorithm SHA256 `
    -CertStoreLocation "Cert:\CurrentUser\My" `
    -NotAfter (Get-Date).AddYears(10)

$pfxPath = Join-Path $objDir "TissotTestCert.pfx"
$cerPath = Join-Path $distDir "TissotTestCert.cer"
$pwd     = ConvertTo-SecureString -String "tissot1234" -Force -AsPlainText
Export-PfxCertificate -Cert $cert -FilePath $pfxPath -Password $pwd | Out-Null
Export-Certificate    -Cert $cert -FilePath $cerPath | Out-Null

foreach ($drv in @("TissotTouch", "TissotBattery", "TissotPmic")) {
    $drvDir = Join-Path $distDir $drv
    & $signtool sign /f $pfxPath /p tissot1234 /fd SHA256 /v "$drvDir\$drv.sys"
    if ($LASTEXITCODE -ne 0) { throw "signtool failed for $drv.sys" }

    & $inf2cat /driver:"$drvDir" /os:10_VB_ARM64 /verbose
    if ($LASTEXITCODE -ne 0) { throw "inf2cat failed for $drv" }

    & $signtool sign /f $pfxPath /p tissot1234 /fd SHA256 /v "$drvDir\$drv.cat"
    if ($LASTEXITCODE -ne 0) { throw "signtool failed for $drv.cat" }
}

& $signtool sign /f $pfxPath /p tissot1234 /fd SHA256 /v "$distDir\TissotSetup.exe" "$distDir\TissotControl.exe"

Write-Host "`n=== Build Complete! Output files: ==="
Get-ChildItem -Recurse $distDir | Select-Object FullName, Length | Format-Table -AutoSize
