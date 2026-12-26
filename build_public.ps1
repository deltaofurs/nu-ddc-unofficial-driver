#Requires -Version 5.1
# SPDX-License-Identifier: GPL-3.0-only
<#
.SYNOPSIS
    Clean build, full QA gate, disposable test-signing (zero LocalMachine pollution;
    private key immediately shredded), and release ZIP generator for
    NU-DDC Unofficial Minimal Driver v1.2.0 (Public Edition).
.PARAMETER AsioSdkDir
    Path to unpacked Steinberg ASIO SDK (must contain common\iasiodrv.h).
.PARAMETER Clean
    Clean build\ and release\ before building.
.PARAMETER CreateDisposableSignedRelease
    Generate a one-time disposable RSA-2048/SHA-256 test certificate, sign binaries
    and Win10/Win11 catalogs, immediately destroy the private key, and emit:
      - release\NU-DDC_Unofficial_Driver_v1.2.0_win64.zip
      - release\NU-DDC_Unofficial_Driver_v1.2.0_source.zip
      - release\SHA256SUMS.txt
.NOTES
    Windows PowerShell 5.1 compatible. UTF-8 with BOM (references Japanese README filename).
    NEVER touches LocalMachine certificate stores, bcdedit, PnP drivers, or private repo.
#>
[CmdletBinding()]
param(
    [string]$AsioSdkDir = '',
    [switch]$Clean,
    [switch]$CreateDisposableSignedRelease,
    [string]$ReleaseVersion = '1.2.0'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$RepoRoot   = $PSScriptRoot
$BuildRoot  = Join-Path $RepoRoot 'build'
$ReleaseDir = Join-Path $RepoRoot 'release'

if (-not $AsioSdkDir) {
    $AsioSdkDir = Join-Path $RepoRoot 'asio\third_party\asiosdk'
}
$AsioSdkDir = [System.IO.Path]::GetFullPath($AsioSdkDir)
if (-not (Test-Path -LiteralPath (Join-Path $AsioSdkDir 'common\iasiodrv.h'))) {
    throw ("Steinberg ASIO SDK header not found at '{0}\common\iasiodrv.h'. Pass -AsioSdkDir <path>." -f $AsioSdkDir)
}

function Write-Step { param([string]$Msg) Write-Host "`n=== $Msg ===" -ForegroundColor Cyan }

function Invoke-Checked {
    param([string]$FilePath, [string[]]$Arguments)
    Write-Host ">> `"$FilePath`" $($Arguments -join ' ')" -ForegroundColor DarkGray
    & $FilePath @Arguments | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "Command failed (exit $LASTEXITCODE): $FilePath" }
}

function Find-VS2022 {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path -LiteralPath $vswhere)) { throw "vswhere.exe not found: $vswhere" }
    $p = & $vswhere -version '[17.0,18.0)' -products * -requires Microsoft.Component.MSBuild -latest -property installationPath
    if (-not $p) { $p = & $vswhere -products * -requires Microsoft.Component.MSBuild -latest -property installationPath }
    if (-not $p) { throw 'Visual Studio 2022 with MSBuild not found.' }
    return $p.Trim()
}

function Find-WdkTool {
    param([string]$SubDir, [string[]]$RelPaths)
    $base = Join-Path "${env:ProgramFiles(x86)}\Windows Kits\10" $SubDir
    $vers = @(Get-ChildItem -LiteralPath $base -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '^10\.0\.\d+\.\d+$' } |
        Sort-Object { [version]$_.Name } -Descending)
    foreach ($v in $vers) {
        foreach ($r in $RelPaths) {
            $cand = Join-Path $v.FullName $r
            if (Test-Path -LiteralPath $cand) { return $cand }
        }
    }
    throw ("WDK tool not found under {0}: {1}" -f $base, ($RelPaths -join ', '))
}

$vsInstall = Find-VS2022
$msbuild   = Join-Path $vsInstall 'MSBuild\Current\Bin\amd64\MSBuild.exe'
if (-not (Test-Path -LiteralPath $msbuild)) { $msbuild = Join-Path $vsInstall 'MSBuild\Current\Bin\MSBuild.exe' }
$cmake     = Join-Path $vsInstall 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
if (-not (Test-Path -LiteralPath $cmake)) {
    $cmakeCmd = Get-Command 'cmake.exe' -ErrorAction SilentlyContinue
    if ($cmakeCmd) { $cmake = $cmakeCmd.Source }
    else { throw 'cmake.exe not found (install Visual Studio CMake tools or add standalone CMake to PATH).' }
}
$ctest     = Join-Path $vsInstall 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\ctest.exe'
if (-not (Test-Path -LiteralPath $ctest)) {
    $ctestCmd = Get-Command 'ctest.exe' -ErrorAction SilentlyContinue
    if ($ctestCmd) { $ctest = $ctestCmd.Source }
    else { throw 'ctest.exe not found (install Visual Studio CMake tools or add standalone CMake to PATH).' }
}
$dumpbin   = (Get-ChildItem (Join-Path $vsInstall 'VC\Tools\MSVC') -Recurse -Filter dumpbin.exe | Where-Object { $_.FullName -match 'Hostx64\\x64' } | Select-Object -First 1).FullName
$inf2cat   = Find-WdkTool -SubDir 'bin' -RelPaths @('x86\inf2cat.exe', 'x64\inf2cat.exe')
$signtool  = Find-WdkTool -SubDir 'bin' -RelPaths @('x64\signtool.exe', 'x86\signtool.exe')
$infverif  = Find-WdkTool -SubDir 'Tools' -RelPaths @('x64\infverif.exe', 'x86\infverif.exe')
$apival    = Find-WdkTool -SubDir 'bin' -RelPaths @('x64\apivalidator.exe')
$uniXml    = Find-WdkTool -SubDir 'build' -RelPaths @('universalDDIs\x64\UniversalDDIs.xml')

if ($Clean) {
    Write-Step 'Cleaning build\ and release\'
    foreach ($d in @($BuildRoot, $ReleaseDir)) {
        if (Test-Path -LiteralPath $d) { Remove-Item -LiteralPath $d -Recurse -Force }
    }
}
New-Item -ItemType Directory -Force -Path $BuildRoot | Out-Null

# 1. Build kernel drivers (x64 Release)
Write-Step '1/7 Building Kernel Drivers (nuddc_drv.sys & nuddc_ks.sys)'
Invoke-Checked $msbuild @((Join-Path $RepoRoot 'driver\nuddc_drv.vcxproj'), '/p:Configuration=Release', '/p:Platform=x64', '/m', '/v:minimal')
Invoke-Checked $msbuild @((Join-Path $RepoRoot 'driver_ks\nuddc_ks.vcxproj'), '/p:Configuration=Release', '/p:Platform=x64', '/m', '/v:minimal')

$sysParent = Join-Path $BuildRoot 'driver\x64\Release\nuddc_drv.sys'
$sysKs     = Join-Path $BuildRoot 'driver_ks\x64\Release\nuddc_ks.sys'

# 2. Build user-space x64 & x86 (static /MT CRT)
Write-Step '2/7 Building User-Space (nuddc_asio64.dll, nuddc_asio32.dll, nuddc-ctl.exe, unit tests)'
$x64Build = Join-Path $BuildRoot 'vs2022-x64'
$x86Build = Join-Path $BuildRoot 'vs2022-x86'
Invoke-Checked $cmake @('-S', $RepoRoot, '-B', $x64Build, '-G', 'Visual Studio 17 2022', '-A', 'x64', "-DNUDDC_ASIO_SDK_DIR=$AsioSdkDir", '-DNUDDC_BUILD_ASIO=ON', '-DNUDDC_BUILD_CTL=ON', '-DNUDDC_BUILD_TESTS=ON')
Invoke-Checked $cmake @('--build', $x64Build, '--config', 'Release', '--parallel')

Invoke-Checked $cmake @('-S', $RepoRoot, '-B', $x86Build, '-G', 'Visual Studio 17 2022', '-A', 'Win32', "-DNUDDC_ASIO_SDK_DIR=$AsioSdkDir", '-DNUDDC_BUILD_ASIO=ON', '-DNUDDC_BUILD_CTL=OFF', '-DNUDDC_BUILD_TESTS=OFF')
Invoke-Checked $cmake @('--build', $x86Build, '--config', 'Release', '--parallel')

$dllAsio64 = Join-Path $x64Build 'bin\Release\nuddc_asio64.dll'
$dllAsio32 = Join-Path $x86Build 'bin\Release\nuddc_asio32.dll'
$exeCtl    = Join-Path $x64Build 'bin\Release\nuddc-ctl.exe'

# 3. Run CTest unit tests (6 suites)
Write-Step '3/7 Running Unit Tests (CTest)'
Invoke-Checked $ctest @('--test-dir', $x64Build, '-C', 'Release', '--output-on-failure', '--parallel')

# 4. Build WPF GUI (/debug- clean binary) & run --self-test
Write-Step '4/7 Building WPF Control Panel (gui\NuddcPanel.exe) & Self-Test'
& (Join-Path $RepoRoot 'gui\build_gui.ps1') -RunSelfTest
if ($LASTEXITCODE -ne 0) { throw "GUI build/self-test failed (exit $LASTEXITCODE)" }
$exeGui = Join-Path $RepoRoot 'gui\NuddcPanel.exe'

# 5. InfVerif (/v /w & /v /u) + ApiValidator (Universal DDI)
Write-Step '5/7 Running InfVerif (/v /w, /v /u) & ApiValidator (Universal)'
$infDirect = Join-Path $RepoRoot 'inf\nuddc_direct.inf'
$infHybrid = Join-Path $RepoRoot 'inf\nuddc_hybrid.inf'
$infKs     = Join-Path $RepoRoot 'inf\nuddc_ks.inf'
foreach ($inf in @($infDirect, $infHybrid, $infKs)) {
    Invoke-Checked $infverif @('/v', '/w', $inf)
    Invoke-Checked $infverif @('/v', '/u', $inf)
}
Invoke-Checked $apival @("-DriverPackagePath:$sysParent", "-SupportedApiXmlFiles:$uniXml")
Invoke-Checked $apival @("-DriverPackagePath:$sysKs", "-SupportedApiXmlFiles:$uniXml")

# 6. Public Release Hygiene Gates (Static CRT, Zero Path Leakage, VersionInfo)
Write-Step '6/7 Running Public Release Hygiene Gates (Static CRT / Zero Path Leak / VersionInfo)'
foreach ($uBin in @($dllAsio64, $dllAsio32, $exeCtl)) {
    $deps = (& $dumpbin /dependents $uBin 2>&1) -join "`n"
    if ($deps -match '(?i)(VCRUNTIME140|MSVCP140|CONCRT140)') {
        throw ("Dynamic VC++ runtime dependency detected in {0}:`n{1}" -f (Split-Path -Leaf $uBin), $deps)
    }
    Write-Host ("[OK] Static CRT verified (zero VCRUNTIME/MSVCP dependency): {0}" -f (Split-Path -Leaf $uBin)) -ForegroundColor Green
}

$allBins = @($sysParent, $sysKs, $dllAsio64, $dllAsio32, $exeCtl, $exeGui)
foreach ($b in $allBins) {
    $vi = (Get-Item -LiteralPath $b).VersionInfo
    if ($vi.FileVersion -notmatch '^1\.2\.0\.0' -or $vi.CompanyName -ne 'NU-DDC Unofficial Driver Project') {
        throw ("VersionInfo mismatch in {0}: FileVer='{1}', Company='{2}'" -f (Split-Path -Leaf $b), $vi.FileVersion, $vi.CompanyName)
    }
    $bytes = [System.IO.File]::ReadAllBytes($b)
    $ascii = [System.Text.Encoding]::ASCII.GetString($bytes)
    $uni   = [System.Text.Encoding]::Unicode.GetString($bytes)
    $leakA = [regex]::Matches($ascii, '(?i)[A-Z]:\\Users\\|[A-Z]:\\[^\x00-\x1F"<>|*?]{3,160}\.(pdb|c|cpp|h|cs)')
    $leakU = [regex]::Matches($uni,   '(?i)[A-Z]:\\Users\\|[A-Z]:\\[^\x00-\x1F"<>|*?]{3,160}\.(pdb|c|cpp|h|cs)')
    if ($leakA.Count -gt 0 -or $leakU.Count -gt 0) {
        $vals = @($leakA | ForEach-Object { $_.Value }) + @($leakU | ForEach-Object { $_.Value })
        throw ("Local path / username leak detected in {0}: {1}" -f (Split-Path -Leaf $b), ($vals -join ', '))
    }
    Write-Host ("[OK] Clean binary verified (v{0}, 0 path leaks): {1}" -f $vi.FileVersion, (Split-Path -Leaf $b)) -ForegroundColor Green
}

if (-not $CreateDisposableSignedRelease) {
    Write-Host "`n[PASS] Clean public build & all QA gates PASSED (no signed ZIP requested)." -ForegroundColor Green
    exit 0
}

# 7. Disposable One-Time Test Signing (Zero LocalMachine Store Pollution; Private Key Immediately Destroyed)
Write-Step '7/7 Creating Disposable Test-Signed Release ZIP + GPLv3 Source ZIP + SHA256SUMS'
New-Item -ItemType Directory -Force -Path $ReleaseDir | Out-Null

$stageRoot  = Join-Path $BuildRoot '_release_stage'
$distRoot   = Join-Path $stageRoot ("NU-DDC_Unofficial_Driver_v{0}_win64" -f $ReleaseVersion)
$srcStage   = Join-Path $stageRoot ("NU-DDC_Unofficial_Driver_v{0}_source" -f $ReleaseVersion)
$tmpCertDir = Join-Path $BuildRoot '_disposable_cert'
if (Test-Path -LiteralPath $stageRoot)  { Remove-Item -LiteralPath $stageRoot -Recurse -Force }
if (Test-Path -LiteralPath $tmpCertDir) { Remove-Item -LiteralPath $tmpCertDir -Recurse -Force }
New-Item -ItemType Directory -Force -Path $distRoot, $srcStage, $tmpCertDir | Out-Null

$pfxPath  = Join-Path $tmpCertDir 'disposable_key.pfx'
$cerPath  = Join-Path $distRoot 'cert\nuddc_public_test.cer'
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $cerPath) | Out-Null

$certSubject = "CN=NUDDC-Unofficial-PublicTest-v$ReleaseVersion"
$pfxPassStr  = [Guid]::NewGuid().ToString('N') + 'A1!'
$pfxSecPass  = ConvertTo-SecureString -String $pfxPassStr -Force -AsPlainText
$createdThumb = ''

try {
    # Create temporary RSA-2048/SHA256 cert in CurrentUser\My (never touches LocalMachine),
    # export PFX + public CER, then IMMEDIATELY remove from CurrentUser\My!
    $cert = New-SelfSignedCertificate `
        -Type CodeSigningCert `
        -Subject $certSubject `
        -KeyAlgorithm RSA `
        -KeyLength 2048 `
        -HashAlgorithm SHA256 `
        -CertStoreLocation 'Cert:\CurrentUser\My' `
        -KeyExportPolicy Exportable `
        -NotBefore (Get-Date).AddDays(-2) `
        -NotAfter (Get-Date).AddYears(10)
    $createdThumb = $cert.Thumbprint
    Export-PfxCertificate -Cert $cert -FilePath $pfxPath -Password $pfxSecPass | Out-Null
    Export-Certificate -Cert $cert -FilePath $cerPath -Force | Out-Null
    Remove-Item -LiteralPath ("Cert:\CurrentUser\My\{0}" -f $createdThumb) -Force
    Write-Host ("[OK] Disposable cert exported & removed from CurrentUser\My (Thumbprint={0})" -f $createdThumb) -ForegroundColor Green

    function Sign-WithPfx {
        param([string]$FilePath)
        Invoke-Checked $signtool @('sign', '/fd', 'SHA256', '/f', $pfxPath, '/p', $pfxPassStr, $FilePath)
    }

    # Sign shared binaries once (identical SHA-256 across Direct and Hybrid)
    $signedBinDir = Join-Path $BuildRoot '_signed_bins'
    if (Test-Path -LiteralPath $signedBinDir) { Remove-Item -LiteralPath $signedBinDir -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $signedBinDir | Out-Null

    $sParent = Join-Path $signedBinDir 'nuddc_drv.sys'
    $sKs     = Join-Path $signedBinDir 'nuddc_ks.sys'
    $sAsio64 = Join-Path $signedBinDir 'nuddc_asio64.dll'
    $sAsio32 = Join-Path $signedBinDir 'nuddc_asio32.dll'
    $sCtl    = Join-Path $signedBinDir 'nuddc-ctl.exe'
    $sGui    = Join-Path $signedBinDir 'NuddcPanel.exe'

    Copy-Item $sysParent $sParent -Force
    Copy-Item $sysKs     $sKs     -Force
    Copy-Item $dllAsio64 $sAsio64 -Force
    Copy-Item $dllAsio32 $sAsio32 -Force
    Copy-Item $exeCtl    $sCtl    -Force
    Copy-Item $exeGui    $sGui    -Force

    foreach ($f in @($sParent, $sKs, $sAsio64, $sAsio32, $sCtl, $sGui)) {
        Sign-WithPfx -FilePath $f
    }

    # Generate & sign Windows 10 (2004+) + Windows 11 (21H2..25H2) catalogs in isolated dirs
    $osList = '/os:10_VB_X64,10_CO_X64,10_NI_X64,10_GE_X64'

    $stDirect = Join-Path $BuildRoot '_cat_direct'
    $stHybrid = Join-Path $BuildRoot '_cat_hybrid'
    $stKs     = Join-Path $BuildRoot '_cat_ks'
    foreach ($d in @($stDirect, $stHybrid, $stKs)) {
        if (Test-Path -LiteralPath $d) { Remove-Item -LiteralPath $d -Recurse -Force }
        New-Item -ItemType Directory -Force -Path $d | Out-Null
    }

    Copy-Item $sParent   (Join-Path $stDirect 'nuddc_drv.sys') -Force
    Copy-Item $infDirect (Join-Path $stDirect 'nuddc_direct.inf') -Force
    Invoke-Checked $inf2cat @("/driver:$stDirect", $osList, '/uselocaltime')
    Sign-WithPfx -FilePath (Join-Path $stDirect 'nuddc_direct.cat')

    Copy-Item $sParent   (Join-Path $stHybrid 'nuddc_drv.sys') -Force
    Copy-Item $infHybrid (Join-Path $stHybrid 'nuddc_hybrid.inf') -Force
    Invoke-Checked $inf2cat @("/driver:$stHybrid", $osList, '/uselocaltime')
    Sign-WithPfx -FilePath (Join-Path $stHybrid 'nuddc_hybrid.cat')

    Copy-Item $sKs   (Join-Path $stKs 'nuddc_ks.sys') -Force
    Copy-Item $infKs (Join-Path $stKs 'nuddc_ks.inf') -Force
    Invoke-Checked $inf2cat @("/driver:$stKs", $osList, '/uselocaltime')
    Sign-WithPfx -FilePath (Join-Path $stKs 'nuddc_ks.cat')

    # Assemble binary release layout
    $dstDirect  = Join-Path $distRoot 'drivers\direct'
    $dstHybrid  = Join-Path $distRoot 'drivers\hybrid'
    $dstGui     = Join-Path $distRoot 'gui'
    $dstScripts = Join-Path $distRoot 'scripts'
    $dstDocs    = Join-Path $distRoot 'docs'
    New-Item -ItemType Directory -Force -Path $dstDirect, $dstHybrid, $dstGui, $dstScripts, $dstDocs | Out-Null

    foreach ($f in @('nuddc_drv.sys', 'nuddc_direct.inf', 'nuddc_direct.cat')) {
        Copy-Item (Join-Path $stDirect $f) (Join-Path $dstDirect $f) -Force
    }
    foreach ($f in @($sAsio64, $sAsio32, $sCtl)) {
        Copy-Item $f (Join-Path $dstDirect (Split-Path -Leaf $f)) -Force
        Copy-Item $f (Join-Path $dstHybrid (Split-Path -Leaf $f)) -Force
    }
    foreach ($f in @('nuddc_drv.sys', 'nuddc_hybrid.inf', 'nuddc_hybrid.cat')) {
        Copy-Item (Join-Path $stHybrid $f) (Join-Path $dstHybrid $f) -Force
    }
    foreach ($f in @('nuddc_ks.sys', 'nuddc_ks.inf', 'nuddc_ks.cat')) {
        Copy-Item (Join-Path $stKs $f) (Join-Path $dstHybrid $f) -Force
    }

    Copy-Item $sGui (Join-Path $dstGui 'NuddcPanel.exe') -Force
    Copy-Item (Join-Path $RepoRoot 'scripts\*') $dstScripts -Force
    if (Test-Path -LiteralPath (Join-Path $RepoRoot 'docs\images')) {
        Copy-Item (Join-Path $RepoRoot 'docs\images') (Join-Path $dstDocs 'images') -Recurse -Force
    }
    Copy-Item (Join-Path $RepoRoot 'LICENSE') (Join-Path $distRoot 'LICENSE.txt') -Force
    Copy-Item (Join-Path $RepoRoot 'THIRD_PARTY_NOTICES.txt') (Join-Path $distRoot 'THIRD_PARTY_NOTICES.txt') -Force
    Copy-Item (Join-Path $RepoRoot 'README.md') (Join-Path $distRoot 'README.md') -Force
    Copy-Item (Join-Path $RepoRoot 'はじめに読んでください.txt') (Join-Path $distRoot 'はじめに読んでください.txt') -Force
    Get-ChildItem -LiteralPath $RepoRoot -Filter '*.cmd' -File | ForEach-Object {
        Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $distRoot $_.Name) -Force
    }

    # Assemble clean GPLv3 source archive layout (ZERO binaries, ZERO asiosdk, ZERO personal files)
    foreach ($sub in @('driver', 'driver_ks', 'asio', 'ctl', 'include', 'inf', 'tests', 'scripts', 'docs')) {
        Copy-Item -Path (Join-Path $RepoRoot $sub) -Destination (Join-Path $srcStage $sub) -Recurse -Force
    }
    New-Item -ItemType Directory -Force -Path (Join-Path $srcStage 'gui') | Out-Null
    Copy-Item (Join-Path $RepoRoot 'gui\NuddcPanel.cs') (Join-Path $srcStage 'gui\NuddcPanel.cs') -Force
    Copy-Item (Join-Path $RepoRoot 'gui\build_gui.ps1') (Join-Path $srcStage 'gui\build_gui.ps1') -Force
    foreach ($rf in @('LICENSE', 'THIRD_PARTY_NOTICES.txt', 'README.md', 'BUILDING.md', 'はじめに読んでください.txt', 'CMakeLists.txt', 'CMakePresets.json', '.gitignore', 'build_public.ps1')) {
        Copy-Item (Join-Path $RepoRoot $rf) (Join-Path $srcStage $rf) -Force
    }
    Get-ChildItem -LiteralPath $RepoRoot -Filter '*.cmd' -File | ForEach-Object {
        Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $srcStage $_.Name) -Force
    }
    # Assert zero third_party/asiosdk or compiled binaries leaked into source archive
    $badSrc = @(Get-ChildItem -LiteralPath $srcStage -Recurse -File | Where-Object {
        $_.Extension -in @('.exe', '.dll', '.sys', '.cat', '.pdb', '.cer', '.pfx') -or
        $_.FullName -match '\\asiosdk\\'
    })
    if ($badSrc.Count -gt 0) {
        throw ("Unexpected binary/SDK file in source archive: {0}" -f (($badSrc.FullName) -join ', '))
    }

    # Create ZIP archives using .NET Compression (UTF-8 safe for Japanese filenames)
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $binZipPath = Join-Path $ReleaseDir ("NU-DDC_Unofficial_Driver_v{0}_win64.zip" -f $ReleaseVersion)
    $srcZipPath = Join-Path $ReleaseDir ("NU-DDC_Unofficial_Driver_v{0}_source.zip" -f $ReleaseVersion)
    foreach ($z in @($binZipPath, $srcZipPath)) {
        if (Test-Path -LiteralPath $z) { Remove-Item -LiteralPath $z -Force }
    }
    [System.IO.Compression.ZipFile]::CreateFromDirectory($distRoot, $binZipPath, [System.IO.Compression.CompressionLevel]::Optimal, $true)
    [System.IO.Compression.ZipFile]::CreateFromDirectory($srcStage, $srcZipPath, [System.IO.Compression.CompressionLevel]::Optimal, $true)

    # Generate SHA256SUMS.txt
    $sumLines = New-Object System.Collections.Generic.List[string]
    $sumLines.Add("# NU-DDC Unofficial Minimal Driver v$ReleaseVersion (Public Edition) - SHA-256 Checksums")
    $sumLines.Add("# Public Test Certificate Subject   : $certSubject")
    $sumLines.Add("# Public Test Certificate Thumbprint: $createdThumb (private key permanently destroyed)")
    $sumLines.Add("")
    foreach ($item in @($binZipPath, $srcZipPath)) {
        $h = (Get-FileHash -LiteralPath $item -Algorithm SHA256).Hash.ToLowerInvariant()
        $sumLines.Add(("{0}  {1}" -f $h, (Split-Path -Leaf $item)))
    }
    $sumLines.Add("")
    $sumLines.Add("# Key signed binaries inside NU-DDC_Unofficial_Driver_v${ReleaseVersion}_win64.zip:")
    foreach ($relBin in @(
        'drivers\hybrid\nuddc_drv.sys',
        'drivers\hybrid\nuddc_ks.sys',
        'drivers\hybrid\nuddc_hybrid.cat',
        'drivers\hybrid\nuddc_ks.cat',
        'drivers\direct\nuddc_direct.cat',
        'drivers\hybrid\nuddc_asio64.dll',
        'drivers\hybrid\nuddc_asio32.dll',
        'drivers\hybrid\nuddc-ctl.exe',
        'gui\NuddcPanel.exe',
        'cert\nuddc_public_test.cer'
    )) {
        $fp = Join-Path $distRoot $relBin
        $h = (Get-FileHash -LiteralPath $fp -Algorithm SHA256).Hash.ToLowerInvariant()
        $sumLines.Add(("{0}  {1}" -f $h, ($relBin -replace '\\', '/')))
    }
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText((Join-Path $ReleaseDir 'SHA256SUMS.txt'), ($sumLines -join "`r`n") + "`r`n", $utf8NoBom)

    Write-Host "`n=== RELEASE ARTIFACTS GENERATED ===" -ForegroundColor Green
    Get-ChildItem -LiteralPath $ReleaseDir -File | Select-Object Name, @{N='SizeKB';E={[math]::Round($_.Length/1KB,1)}} | Format-Table -AutoSize
} finally {
    # Permanently shred disposable PFX private key and remove any leftover CurrentUser cert
    if ($createdThumb) {
        $rem = Get-Item -LiteralPath ("Cert:\CurrentUser\My\{0}" -f $createdThumb) -ErrorAction SilentlyContinue
        if ($rem) { Remove-Item -LiteralPath $rem.PSPath -Force -ErrorAction SilentlyContinue }
    }
    if (Test-Path -LiteralPath $pfxPath) {
        try {
            $len = (Get-Item -LiteralPath $pfxPath).Length
            $rnd = New-Object byte[] ([Math]::Max(4096, $len))
            $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
            $rng.GetBytes($rnd)
            $rng.Dispose()
            [System.IO.File]::WriteAllBytes($pfxPath, $rnd)
        } catch {}
        Remove-Item -LiteralPath $pfxPath -Force -ErrorAction SilentlyContinue
    }
    foreach ($tmp in @($tmpCertDir, $stageRoot, (Join-Path $BuildRoot '_signed_bins'), (Join-Path $BuildRoot '_cat_direct'), (Join-Path $BuildRoot '_cat_hybrid'), (Join-Path $BuildRoot '_cat_ks'))) {
        if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue }
    }
    Write-Host '[SECURITY] Disposable private key shredded & temporary signing artifacts removed.' -ForegroundColor Green
}
