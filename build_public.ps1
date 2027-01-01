#Requires -Version 5.1
# SPDX-License-Identifier: GPL-3.0-only
<#
.SYNOPSIS
    Clean build, full QA gate, disposable test-signing (zero LocalMachine pollution;
    private key immediately shredded), and release ZIP generator for
    NU-DDC Unofficial Minimal Driver v1.2.7 (Public Edition).
.PARAMETER AsioSdkDir
    Path to unpacked Steinberg ASIO SDK (must contain common\iasiodrv.h).
.PARAMETER Clean
    Clean build\ and release\ before building.
.PARAMETER CreateDisposableSignedRelease
    Generate a one-time disposable RSA-2048/SHA-256 test certificate, sign binaries
    and Win10/Win11 catalogs, immediately destroy the private key, and emit:
      - release\NU-DDC_Unofficial_Driver_v1.2.7_win64.zip
      - release\NU-DDC_Unofficial_Driver_v1.2.7_source.zip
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
    [ValidatePattern('^\d+\.\d+\.\d+$')]
    [string]$ReleaseVersion = '1.2.7'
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
    $displayArgs = New-Object System.Collections.Generic.List[string]
    $redactNext = $false
    foreach ($a in $Arguments) {
        if ($redactNext) {
            $displayArgs.Add('***')
            $redactNext = $false
        } else {
            $displayArgs.Add($a)
            if ($a -ieq '/p') { $redactNext = $true }
        }
    }
    Write-Host ">> `"$FilePath`" $($displayArgs -join ' ')" -ForegroundColor DarkGray
    & $FilePath @Arguments | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "Command failed (exit $LASTEXITCODE): $FilePath" }
}

function Find-VS2022 {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path -LiteralPath $vswhere)) { throw "vswhere.exe not found: $vswhere" }
    $p = @(& $vswhere -version '[17.0,18.0)' -products * -requires Microsoft.Component.MSBuild -latest -property installationPath) |
        Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | Select-Object -First 1
    if (-not $p) {
        $p = @(& $vswhere -products * -requires Microsoft.Component.MSBuild -latest -property installationPath) |
            Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | Select-Object -First 1
    }
    if (-not $p) { throw 'Visual Studio 2022 with MSBuild not found.' }
    return ([string]$p).Trim()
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
$msvcRoot = Join-Path $vsInstall 'VC\Tools\MSVC'
$dumpbin  = ''
foreach ($msvcDir in @(Get-ChildItem -LiteralPath $msvcRoot -Directory -ErrorAction SilentlyContinue |
    Sort-Object { try { [version]$_.Name } catch { [version]'0.0' } } -Descending)) {
    $cand = Join-Path $msvcDir.FullName 'bin\Hostx64\x64\dumpbin.exe'
    if (Test-Path -LiteralPath $cand -PathType Leaf) { $dumpbin = $cand; break }
}
if (-not $dumpbin) { throw "dumpbin.exe (Hostx64\x64) not found under $msvcRoot" }
$infverif  = Find-WdkTool -SubDir 'Tools' -RelPaths @('x64\infverif.exe', 'x86\infverif.exe')
$apival    = Find-WdkTool -SubDir 'bin' -RelPaths @('x64\apivalidator.exe')
$uniXml    = Find-WdkTool -SubDir 'build' -RelPaths @('universalDDIs\x64\UniversalDDIs.xml')

if ($Clean) {
    Write-Step 'Cleaning build\ and release\'
    foreach ($d in @($BuildRoot, $ReleaseDir)) {
        if (Test-Path -LiteralPath $d) { Remove-Item -LiteralPath $d -Recurse -Force }
    }
}
[void][System.IO.Directory]::CreateDirectory($BuildRoot)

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
$global:LASTEXITCODE = 0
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

# 6. Public Release Hygiene Gates (Static CRT, Zero Path Leakage, VersionInfo, INF/Script Parity)
Write-Step '6/7 Running Public Release Hygiene Gates (Static CRT / Zero Path Leak / VersionInfo)'
foreach ($uBin in @($dllAsio64, $dllAsio32, $exeCtl)) {
    $deps = (& $dumpbin /dependents $uBin 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $deps -notmatch '(?i)Image has the following dependencies:') {
        throw ("dumpbin /dependents failed (exit {0}) for {1}:`n{2}" -f $LASTEXITCODE, (Split-Path -Leaf $uBin), $deps)
    }
    if ($deps -match '(?i)(VCRUNTIME140|MSVCP140|CONCRT140)') {
        throw ("Dynamic VC++ runtime dependency detected in {0}:`n{1}" -f (Split-Path -Leaf $uBin), $deps)
    }
    Write-Host ("[OK] Static CRT verified (zero VCRUNTIME/MSVCP dependency): {0}" -f (Split-Path -Leaf $uBin)) -ForegroundColor Green
}

$allBins = @($sysParent, $sysKs, $dllAsio64, $dllAsio32, $exeCtl, $exeGui)
$expectedFileVer = $ReleaseVersion + '.0'
$expectedFileVerPattern = '^' + [regex]::Escape($expectedFileVer) + '$'
foreach ($b in $allBins) {
    $vi = (Get-Item -LiteralPath $b).VersionInfo
    if ($vi.FileVersion -notmatch $expectedFileVerPattern -or $vi.CompanyName -ne 'NU-DDC Unofficial Driver Project') {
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

# Verify INF DriverVer, script version constant, and strict 7-bit ASCII on scripts\*.ps1
$infVerRegex = '(?im)^\s*DriverVer\s*=\s*\d{2}/\d{2}/\d{4}\s*,\s*' + [regex]::Escape($expectedFileVer) + '\s*$'
foreach ($inf in @($infDirect, $infHybrid, $infKs)) {
    $infText = [System.IO.File]::ReadAllText($inf)
    if ($infText -notmatch $infVerRegex) {
        throw ("INF DriverVer mismatch in {0} (expected {1})" -f (Split-Path -Leaf $inf), $expectedFileVer)
    }
}
$commonPsPath = Join-Path $RepoRoot 'scripts\_nuddc_public_common.ps1'
$commonVerRegex = '(?m)^\s*\$script:NuddcPublicVersion\s*=\s*''' + [regex]::Escape($expectedFileVer) + ''''
if ([System.IO.File]::ReadAllText($commonPsPath) -notmatch $commonVerRegex) {
    throw ("scripts\_nuddc_public_common.ps1 NuddcPublicVersion mismatch (expected {0})" -f $expectedFileVer)
}
$asciiCheckedFiles = New-Object System.Collections.Generic.List[object]
foreach ($psFile in @(Get-ChildItem -LiteralPath (Join-Path $RepoRoot 'scripts') -Filter '*.ps1' -File)) {
    $asciiCheckedFiles.Add([PSCustomObject]@{ Label = "scripts\$($psFile.Name)"; Path = $psFile.FullName })
}
foreach ($infFile in @($infDirect, $infHybrid, $infKs)) {
    $asciiCheckedFiles.Add([PSCustomObject]@{ Label = "inf\$(Split-Path -Leaf $infFile)"; Path = $infFile })
}
$asciiCheckedFiles.Add([PSCustomObject]@{ Label = 'gui\build_gui.ps1'; Path = (Join-Path $RepoRoot 'gui\build_gui.ps1') })
foreach ($af in $asciiCheckedFiles) {
    $afBytes = [System.IO.File]::ReadAllBytes($af.Path)
    foreach ($pb in $afBytes) {
        if ($pb -ge 0x80) {
            throw ("Non-ASCII byte (0x{0:X2}) detected in {1}" -f $pb, $af.Label)
        }
    }
}
Write-Host ("[OK] INF DriverVer, script version (v{0}), and 7-bit ASCII (scripts\*.ps1, inf\*.inf, gui\build_gui.ps1) verified." -f $expectedFileVer) -ForegroundColor Green

if (-not $CreateDisposableSignedRelease) {
    Write-Host "`n[PASS] Clean public build & all QA gates PASSED (no signed ZIP requested)." -ForegroundColor Green
    exit 0
}

# 7. Disposable One-Time Test Signing (Zero LocalMachine Store Pollution; Private Key Immediately Destroyed)
Write-Step '7/7 Creating Disposable Test-Signed Release ZIP + GPLv3 Source ZIP + SHA256SUMS'
$inf2cat  = Find-WdkTool -SubDir 'bin' -RelPaths @('x86\inf2cat.exe', 'x64\inf2cat.exe')
$signtool = Find-WdkTool -SubDir 'bin' -RelPaths @('x64\signtool.exe', 'x86\signtool.exe')
[void][System.IO.Directory]::CreateDirectory($ReleaseDir)

$stageRoot  = Join-Path $BuildRoot '_release_stage'
$distRoot   = Join-Path $stageRoot ("NU-DDC_Unofficial_Driver_v{0}_win64" -f $ReleaseVersion)
$srcStage   = Join-Path $stageRoot ("NU-DDC_Unofficial_Driver_v{0}_source" -f $ReleaseVersion)
$tmpCertDir = Join-Path $BuildRoot '_disposable_cert'
if (Test-Path -LiteralPath $stageRoot)  { Remove-Item -LiteralPath $stageRoot -Recurse -Force }
if (Test-Path -LiteralPath $tmpCertDir) { Remove-Item -LiteralPath $tmpCertDir -Recurse -Force }
foreach ($d in @($distRoot, $srcStage, $tmpCertDir)) { [void][System.IO.Directory]::CreateDirectory($d) }

$pfxPath  = Join-Path $tmpCertDir 'disposable_key.pfx'
$cerPath  = Join-Path $distRoot 'cert\nuddc_public_test.cer'
[void][System.IO.Directory]::CreateDirectory((Split-Path -Parent $cerPath))

$certSubject = "CN=NUDDC-Unofficial-PublicTest-v$ReleaseVersion"
$pfxPassStr  = [Guid]::NewGuid().ToString('N') + 'A1!'
$pfxSecPass  = ConvertTo-SecureString -String $pfxPassStr -Force -AsPlainText
$createdThumb = ''

try {
    # Create temporary RSA-2048/SHA256 cert in CurrentUser\My (never touches LocalMachine),
    # export PFX + public CER, then IMMEDIATELY remove cert AND CNG private key from CurrentUser\My!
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
    try {
        Export-PfxCertificate -Cert $cert -FilePath $pfxPath -Password $pfxSecPass | Out-Null
        Export-Certificate -Cert $cert -FilePath $cerPath -Force | Out-Null
    } finally {
        $cert.Dispose()
    }
    Remove-Item -LiteralPath ("Cert:\CurrentUser\My\{0}" -f $createdThumb) -DeleteKey -Force
    Write-Host ("[OK] Disposable cert & CNG private key exported & removed from CurrentUser\My (Thumbprint={0})" -f $createdThumb) -ForegroundColor Green

    function Sign-WithPfx {
        param([string[]]$FilePaths)
        $signArgs = New-Object System.Collections.Generic.List[string]
        foreach ($tok in @('sign', '/fd', 'SHA256', '/f', $pfxPath, '/p', $pfxPassStr)) { $signArgs.Add($tok) }
        foreach ($fp in $FilePaths) { $signArgs.Add($fp) }
        Invoke-Checked $signtool $signArgs.ToArray()
    }

    # Sign shared binaries once in a single batched invocation (identical SHA-256 across Direct and Hybrid)
    $signedBinDir = Join-Path $BuildRoot '_signed_bins'
    if (Test-Path -LiteralPath $signedBinDir) { Remove-Item -LiteralPath $signedBinDir -Recurse -Force }
    [void][System.IO.Directory]::CreateDirectory($signedBinDir)

    $sParent = Join-Path $signedBinDir 'nuddc_drv.sys'
    $sKs     = Join-Path $signedBinDir 'nuddc_ks.sys'
    $sAsio64 = Join-Path $signedBinDir 'nuddc_asio64.dll'
    $sAsio32 = Join-Path $signedBinDir 'nuddc_asio32.dll'
    $sCtl    = Join-Path $signedBinDir 'nuddc-ctl.exe'
    $sGui    = Join-Path $signedBinDir 'NuddcPanel.exe'

    Copy-Item -LiteralPath $sysParent -Destination $sParent -Force
    Copy-Item -LiteralPath $sysKs     -Destination $sKs     -Force
    Copy-Item -LiteralPath $dllAsio64 -Destination $sAsio64 -Force
    Copy-Item -LiteralPath $dllAsio32 -Destination $sAsio32 -Force
    Copy-Item -LiteralPath $exeCtl    -Destination $sCtl    -Force
    Copy-Item -LiteralPath $exeGui    -Destination $sGui    -Force

    Sign-WithPfx -FilePaths @($sParent, $sKs, $sAsio64, $sAsio32, $sCtl, $sGui)

    # Generate & sign Windows 10 (2004+) + Windows 11 (21H2..25H2) catalogs in isolated dirs
    $osList = '/os:10_VB_X64,10_CO_X64,10_NI_X64,10_GE_X64'

    $stDirect = Join-Path $BuildRoot '_cat_direct'
    $stHybrid = Join-Path $BuildRoot '_cat_hybrid'
    $stKs     = Join-Path $BuildRoot '_cat_ks'
    foreach ($d in @($stDirect, $stHybrid, $stKs)) {
        if (Test-Path -LiteralPath $d) { Remove-Item -LiteralPath $d -Recurse -Force }
        [void][System.IO.Directory]::CreateDirectory($d)
    }

    Copy-Item -LiteralPath $sParent   -Destination (Join-Path $stDirect 'nuddc_drv.sys') -Force
    Copy-Item -LiteralPath $infDirect -Destination (Join-Path $stDirect 'nuddc_direct.inf') -Force
    Invoke-Checked $inf2cat @("/driver:$stDirect", $osList, '/uselocaltime')

    Copy-Item -LiteralPath $sParent   -Destination (Join-Path $stHybrid 'nuddc_drv.sys') -Force
    Copy-Item -LiteralPath $infHybrid -Destination (Join-Path $stHybrid 'nuddc_hybrid.inf') -Force
    Invoke-Checked $inf2cat @("/driver:$stHybrid", $osList, '/uselocaltime')

    Copy-Item -LiteralPath $sKs   -Destination (Join-Path $stKs 'nuddc_ks.sys') -Force
    Copy-Item -LiteralPath $infKs -Destination (Join-Path $stKs 'nuddc_ks.inf') -Force
    Invoke-Checked $inf2cat @("/driver:$stKs", $osList, '/uselocaltime')

    Sign-WithPfx -FilePaths @(
        (Join-Path $stDirect 'nuddc_direct.cat'),
        (Join-Path $stHybrid 'nuddc_hybrid.cat'),
        (Join-Path $stKs     'nuddc_ks.cat')
    )

    # Assemble binary release layout
    $dstDirect  = Join-Path $distRoot 'drivers\direct'
    $dstHybrid  = Join-Path $distRoot 'drivers\hybrid'
    $dstGui     = Join-Path $distRoot 'gui'
    $dstScripts = Join-Path $distRoot 'scripts'
    $dstDocs    = Join-Path $distRoot 'docs'
    foreach ($d in @($dstDirect, $dstHybrid, $dstGui, $dstScripts, $dstDocs)) { [void][System.IO.Directory]::CreateDirectory($d) }

    foreach ($f in @('nuddc_drv.sys', 'nuddc_direct.inf', 'nuddc_direct.cat')) {
        Copy-Item -LiteralPath (Join-Path $stDirect $f) -Destination (Join-Path $dstDirect $f) -Force
    }
    foreach ($f in @($sAsio64, $sAsio32, $sCtl)) {
        Copy-Item -LiteralPath $f -Destination (Join-Path $dstDirect (Split-Path -Leaf $f)) -Force
        Copy-Item -LiteralPath $f -Destination (Join-Path $dstHybrid (Split-Path -Leaf $f)) -Force
    }
    foreach ($f in @('nuddc_drv.sys', 'nuddc_hybrid.inf', 'nuddc_hybrid.cat')) {
        Copy-Item -LiteralPath (Join-Path $stHybrid $f) -Destination (Join-Path $dstHybrid $f) -Force
    }
    foreach ($f in @('nuddc_ks.sys', 'nuddc_ks.inf', 'nuddc_ks.cat')) {
        Copy-Item -LiteralPath (Join-Path $stKs $f) -Destination (Join-Path $dstHybrid $f) -Force
    }

    Copy-Item -LiteralPath $sGui -Destination (Join-Path $dstGui 'NuddcPanel.exe') -Force
    Get-ChildItem -LiteralPath (Join-Path $RepoRoot 'scripts') -File | ForEach-Object {
        Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $dstScripts $_.Name) -Force
    }
    $docsImagesSrc = Join-Path $RepoRoot 'docs\images'
    if (Test-Path -LiteralPath $docsImagesSrc -PathType Container) {
        Copy-Item -LiteralPath $docsImagesSrc -Destination (Join-Path $dstDocs 'images') -Recurse -Force
    }
    Copy-Item -LiteralPath (Join-Path $RepoRoot 'LICENSE') -Destination (Join-Path $distRoot 'LICENSE.txt') -Force
    Copy-Item -LiteralPath (Join-Path $RepoRoot 'THIRD_PARTY_NOTICES.txt') -Destination (Join-Path $distRoot 'THIRD_PARTY_NOTICES.txt') -Force
    Copy-Item -LiteralPath (Join-Path $RepoRoot 'README.md') -Destination (Join-Path $distRoot 'README.md') -Force
    Copy-Item -LiteralPath (Join-Path $RepoRoot 'CHANGELOG.md') -Destination (Join-Path $distRoot 'CHANGELOG.md') -Force
    Copy-Item -LiteralPath (Join-Path $RepoRoot 'はじめに読んでください.txt') -Destination (Join-Path $distRoot 'はじめに読んでください.txt') -Force
    Get-ChildItem -LiteralPath $RepoRoot -Filter '*.cmd' -File | ForEach-Object {
        Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $distRoot $_.Name) -Force
    }

    # Assemble clean GPLv3 source archive layout (ZERO binaries, ZERO asiosdk, ZERO personal files)
    foreach ($sub in @('driver', 'driver_ks', 'asio', 'ctl', 'include', 'inf', 'tests', 'scripts', 'docs')) {
        Copy-Item -LiteralPath (Join-Path $RepoRoot $sub) -Destination (Join-Path $srcStage $sub) -Recurse -Force
    }
    # Strip locally unpacked third-party Steinberg ASIO SDK if present under default path (asio\third_party\asiosdk)
    $stagedAsioThirdParty = Join-Path $srcStage 'asio\third_party'
    if (Test-Path -LiteralPath $stagedAsioThirdParty) {
        Remove-Item -LiteralPath $stagedAsioThirdParty -Recurse -Force
    }
    [void][System.IO.Directory]::CreateDirectory((Join-Path $srcStage 'gui'))
    Copy-Item -LiteralPath (Join-Path $RepoRoot 'gui\NuddcPanel.cs') -Destination (Join-Path $srcStage 'gui\NuddcPanel.cs') -Force
    Copy-Item -LiteralPath (Join-Path $RepoRoot 'gui\build_gui.ps1') -Destination (Join-Path $srcStage 'gui\build_gui.ps1') -Force
    foreach ($rf in @('LICENSE', 'THIRD_PARTY_NOTICES.txt', 'README.md', 'CHANGELOG.md', 'BUILDING.md', 'はじめに読んでください.txt', 'CMakeLists.txt', 'CMakePresets.json', '.gitattributes', '.gitignore', 'build_public.ps1')) {
        Copy-Item -LiteralPath (Join-Path $RepoRoot $rf) -Destination (Join-Path $srcStage $rf) -Force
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

    # Create ZIP archives and SHA256SUMS.txt in isolated staging first, then atomically
    # swap into $ReleaseDir with backup + rollback-on-catch (R5-S1: zero half-written state).
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $binZipLeaf = "NU-DDC_Unofficial_Driver_v{0}_win64.zip" -f $ReleaseVersion
    $srcZipLeaf = "NU-DDC_Unofficial_Driver_v{0}_source.zip" -f $ReleaseVersion
    $sumLeaf    = 'SHA256SUMS.txt'
    $stagedBinZip = Join-Path $stageRoot $binZipLeaf
    $stagedSrcZip = Join-Path $stageRoot $srcZipLeaf
    $stagedSum    = Join-Path $stageRoot $sumLeaf
    foreach ($z in @($stagedBinZip, $stagedSrcZip, $stagedSum)) {
        if (Test-Path -LiteralPath $z) { Remove-Item -LiteralPath $z -Force }
    }
    [System.IO.Compression.ZipFile]::CreateFromDirectory($distRoot, $stagedBinZip, [System.IO.Compression.CompressionLevel]::Optimal, $true)
    [System.IO.Compression.ZipFile]::CreateFromDirectory($srcStage, $stagedSrcZip, [System.IO.Compression.CompressionLevel]::Optimal, $true)

    # Generate SHA256SUMS.txt
    $sumLines = New-Object System.Collections.Generic.List[string]
    $sumLines.Add("# NU-DDC Unofficial Minimal Driver v$ReleaseVersion (Public Edition) - SHA-256 Checksums")
    $sumLines.Add("# Public Test Certificate Subject   : $certSubject")
    $sumLines.Add("# Public Test Certificate Thumbprint: $createdThumb (private key permanently destroyed)")
    $sumLines.Add("")
    foreach ($item in @($stagedBinZip, $stagedSrcZip)) {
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
    [System.IO.File]::WriteAllText($stagedSum, ($sumLines -join "`r`n") + "`r`n", $utf8NoBom)

    # Atomic backup + replace into $ReleaseDir with rollback-on-catch
    $releaseBackupDir = "{0}._rel_bak_{1}_{2}" -f $ReleaseDir.TrimEnd('\'), $PID, ([Guid]::NewGuid().ToString('N').Substring(0, 8))
    $releaseTargets   = @($binZipLeaf, $srcZipLeaf, $sumLeaf)
    $releaseModified  = $false
    $releaseSucceeded = $false
    $releaseRollbackOk = $false
    try {
        [void][System.IO.Directory]::CreateDirectory($releaseBackupDir)
        foreach ($leaf in $releaseTargets) {
            $dstPath = Join-Path $ReleaseDir $leaf
            if (Test-Path -LiteralPath $dstPath) {
                Copy-Item -LiteralPath $dstPath -Destination (Join-Path $releaseBackupDir $leaf) -Force -ErrorAction Stop
            }
        }
        $releaseModified = $true
        foreach ($leaf in $releaseTargets) {
            $srcPath = Join-Path $stageRoot $leaf
            $dstPath = Join-Path $ReleaseDir $leaf
            Copy-Item -LiteralPath $srcPath -Destination $dstPath -Force -ErrorAction Stop
        }
        $releaseSucceeded = $true
    } catch {
        if ($releaseModified) {
            Write-Warning ("Release artifact install failed ({0}); rolling back target files in {1}..." -f $_.Exception.Message, $ReleaseDir)
            $rbErrors = New-Object System.Collections.Generic.List[string]
            foreach ($leaf in $releaseTargets) {
                $dstPath = Join-Path $ReleaseDir $leaf
                $bakPath = Join-Path $releaseBackupDir $leaf
                try {
                    if (Test-Path -LiteralPath $bakPath) {
                        Copy-Item -LiteralPath $bakPath -Destination $dstPath -Force -ErrorAction Stop
                    } elseif (Test-Path -LiteralPath $dstPath) {
                        Remove-Item -LiteralPath $dstPath -Force -ErrorAction Stop
                    }
                } catch {
                    $rbErrors.Add(("{0}: {1}" -f $leaf, $_.Exception.Message))
                }
            }
            if ($rbErrors.Count -eq 0) {
                $releaseRollbackOk = $true
            } else {
                Write-Warning ("Rollback encountered errors (preserving backup dir {0}): {1}" -f $releaseBackupDir, ($rbErrors -join '; '))
            }
        }
        throw
    } finally {
        if (($releaseSucceeded -or (-not $releaseModified) -or $releaseRollbackOk) -and (Test-Path -LiteralPath $releaseBackupDir)) {
            Remove-Item -LiteralPath $releaseBackupDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    }

    Write-Host "`n=== RELEASE ARTIFACTS GENERATED ===" -ForegroundColor Green
    Get-ChildItem -LiteralPath $ReleaseDir -File | Select-Object Name, @{N='SizeKB';E={[math]::Round($_.Length/1KB,1)}} | Format-Table -AutoSize
} finally {
    # Permanently shred disposable PFX private key and remove any leftover CurrentUser cert + CNG key
    if ($createdThumb) {
        $rem = Get-Item -LiteralPath ("Cert:\CurrentUser\My\{0}" -f $createdThumb) -ErrorAction SilentlyContinue
        if ($rem) { Remove-Item -LiteralPath $rem.PSPath -DeleteKey -Force -ErrorAction SilentlyContinue }
    }
    if (Test-Path -LiteralPath $pfxPath) {
        try {
            $len = (Get-Item -LiteralPath $pfxPath).Length
            $rnd = New-Object byte[] ([Math]::Max(4096, $len))
            $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
            try { $rng.GetBytes($rnd) } finally { $rng.Dispose() }
            [System.IO.File]::WriteAllBytes($pfxPath, $rnd)
        } catch {}
        Remove-Item -LiteralPath $pfxPath -Force -ErrorAction SilentlyContinue
    }
    foreach ($tmp in @($tmpCertDir, $stageRoot, (Join-Path $BuildRoot '_signed_bins'), (Join-Path $BuildRoot '_cat_direct'), (Join-Path $BuildRoot '_cat_hybrid'), (Join-Path $BuildRoot '_cat_ks'))) {
        if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue }
    }
    Write-Host '[SECURITY] Disposable private key shredded & temporary signing artifacts removed.' -ForegroundColor Green
}

exit 0
