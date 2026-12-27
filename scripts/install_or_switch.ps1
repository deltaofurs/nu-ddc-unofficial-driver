#Requires -Version 5.1
# SPDX-License-Identifier: GPL-3.0-only
<#
.SYNOPSIS
    Installs or switches NU-DDC Unofficial Minimal Driver (Edition Hybrid or Direct).
    Zero WDK / Visual Studio / vendor OEM driver dependency.
    Never exports, copies, or deletes pre-existing third-party drivers.
.PARAMETER Edition
    'Hybrid' (ASIO + WASAPI, recommended) or 'Direct' (ASIO-only, zero WASAPI).
.PARAMETER ForceDeviceMatch
    Bypass foreign VID_20B1&PID_3066 product name safety block.
.NOTES
    Windows PowerShell 5.1 compatible. Pure 7-bit ASCII.
#>
[CmdletBinding()]
param(
    [ValidateSet('Hybrid', 'Direct')]
    [string]$Edition = 'Hybrid',
    [switch]$ForceDeviceMatch,
    [string]$LogPath = '',
    [switch]$NoPause,
    [switch]$PauseOnExit,
    [switch]$NoElevate
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

. (Join-Path $PSScriptRoot '_nuddc_public_common.ps1')

$pubRoot = Get-NuddcPublicRoot -ScriptDir $PSScriptRoot

if (-not (Test-NuddcIsAdministrator)) {
    if ($NoElevate) {
        Write-Host '[ERROR] Administrator privileges are required.' -ForegroundColor Red
        exit 1
    }
    $fwd = New-Object System.Collections.Generic.List[string]
    $fwd.Add('-Edition'); $fwd.Add($Edition)
    if ($ForceDeviceMatch) { $fwd.Add('-ForceDeviceMatch') }
    if ($LogPath)          { $fwd.Add('-LogPath'); $fwd.Add($LogPath) }
    if ($NoPause) { $fwd.Add('-NoPause') } else { $fwd.Add('-PauseOnExit') }
    $rc = Invoke-NuddcAutoElevate -ScriptPath $PSCommandPath -ForwardArguments $fwd.ToArray() -WorkingDirectory $pubRoot -NoPause:$NoPause
    exit $rc
}

$transcriptStarted = Start-NuddcOptionalTranscript -LogPath $LogPath
$exitCode = 0
$rebootRequired = $false

try {
    Assert-Nuddc64BitProcess
    Ensure-NuddcNativeInterops

    Write-Host '======================================================================' -ForegroundColor Cyan
    Write-Host (" NU-DDC Unofficial Minimal Driver v{0} - Install / Switch ({1})" -f $script:NuddcPublicVersion, $Edition) -ForegroundColor Cyan
    Write-Host '======================================================================' -ForegroundColor Cyan

    # 1. Verify Windows Test Signing mode is active
    Assert-NuddcTestSigningActivePublic

    # 2. Resolve package directory (no system mutation yet)
    $pkgDir = Resolve-NuddcPublicPackageDir -PublicRoot $pubRoot -Edition $Edition

    # 3. Verify NU-DDC is connected and NOT a foreign VID_20B1&PID_3066 device (before touching cert stores!)
    $usbDevs = Get-NuddcPresentTargetDevices
    if ($null -eq $usbDevs) { $usbDevs = @() } else { $usbDevs = @($usbDevs) }
    if ($usbDevs.Count -eq 0) {
        throw 'WATERFALL NU-DDC (USB\VID_20B1&PID_3066) is not connected. Connect NU-DDC, power it on, and retry.'
    }
    Assert-NuddcTargetDeviceSafety -UsbDevices $usbDevs -ForceDeviceMatch:$ForceDeviceMatch
    $parentIds = @($usbDevs | ForEach-Object { $_.InstanceId })

    # 4. Verify required package files exist BEFORE touching cert stores, then import cert and validate signatures
    if ($Edition -eq 'Hybrid') {
        $parentInf = Join-Path $pkgDir 'nuddc_hybrid.inf'
        $parentSys = Join-Path $pkgDir 'nuddc_drv.sys'
        $parentCat = Join-Path $pkgDir 'nuddc_hybrid.cat'
        $ksInf     = Join-Path $pkgDir 'nuddc_ks.inf'
        $ksSys     = Join-Path $pkgDir 'nuddc_ks.sys'
        $ksCat     = Join-Path $pkgDir 'nuddc_ks.cat'
        $reqFiles    = @($parentInf, $parentSys, $parentCat, $ksInf, $ksSys, $ksCat)
        $signedFiles = @($parentSys, $parentCat, $ksSys, $ksCat)
    } else {
        $parentInf = Join-Path $pkgDir 'nuddc_direct.inf'
        $parentSys = Join-Path $pkgDir 'nuddc_drv.sys'
        $parentCat = Join-Path $pkgDir 'nuddc_direct.cat'
        $ksInf     = ''
        $reqFiles    = @($parentInf, $parentSys, $parentCat)
        $signedFiles = @($parentSys, $parentCat)
    }
    Assert-NuddcPublicPackageFilesPresent -RequiredFiles $reqFiles
    [void](Import-NuddcPublicTestCertificateIfPresent -PublicRoot $pubRoot)
    Assert-NuddcPublicPackageSigned -RequiredFiles $reqFiles -SignedFiles $signedFiles

    # 5. Clean any prior custom driver packages only (Child -> Parent; pre-existing OEM/Inbox drivers untouched)
    $cleanRes = Remove-AllNuddcCustomDriversPublic
    if ($cleanRes.RebootRequired) { $rebootRequired = $true }

    # 6. Set EnableWasapiChild and bind driver(s)
    $wantChild = if ($Edition -eq 'Hybrid') { 1 } else { 0 }
    Set-NuddcEnableWasapiChildRegValue -Value $wantChild -InstanceIds $parentIds

    if ($Edition -eq 'Hybrid') {
        $ksStage = Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/add-driver', ([System.IO.Path]::GetFullPath($ksInf)))
        if ($ksStage.Combined) { Write-Host $ksStage.Combined.TrimEnd() }
        if ($ksStage.ExitCode -eq 3010) { $rebootRequired = $true }
        elseif ($ksStage.ExitCode -ne 0 -and $ksStage.ExitCode -ne 259) {
            throw ("Failed to stage nuddc_ks.inf (exit {0})" -f $ksStage.ExitCode)
        }
    }

    if (Invoke-NuddcStageAndBind -HardwareId $script:NuddcParentHardwareId -InfPath $parentInf) {
        $rebootRequired = $true
    }
    Set-NuddcEnableWasapiChildRegValue -Value $wantChild -InstanceIds $parentIds
    [void](Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/scan-devices'))

    # 7. Post-bind 1.5-second parent health, bound service, and EnableWasapiChild verification
    #    (Run BEFORE waiting on Hybrid KS child so parent Code 52 or WHQL OEM outranking is never masked as 3010!)
    if (-not $rebootRequired) {
        Start-Sleep -Milliseconds 1500
        $postDevs = Get-NuddcPresentTargetDevices
        if ($null -eq $postDevs) { $postDevs = @() } else { $postDevs = @($postDevs) }
        foreach ($id in $parentIds) {
            $pc = [NuddcPublicInterop]::GetProblemCode($id)
            if ($pc -ne 0) {
                $codeNote = if ($pc -eq 52) { ' (Code 52 = signature/testsigning issue)' } else { '' }
                throw ("Device {0} reported PnP ProblemCode={1} after bind{2}." -f $id, $pc, $codeNote)
            }
            $matchedDev = $postDevs | Where-Object { $null -ne $_ -and $null -ne $_.InstanceId -and $_.InstanceId -ieq $id } | Select-Object -First 1
            if ($null -eq $matchedDev) { $matchedDev = [PSCustomObject]@{ InstanceId = $id } }
            $boundSvc = (Get-NuddcDeviceServiceName -Device $matchedDev)
            if ($boundSvc -ine 'nuddc_drv') {
                throw ("Driver bind verification failed for {0}: expected Service='nuddc_drv' but Windows kept Service='{1}' (an existing WHQL/OEM driver may have outranked this test-signed package). Close all audio apps, replug NU-DDC, and retry." -f $id, $(if ($boundSvc) { $boundSvc } else { 'none' }))
            }
            $devParamPath = "HKLM:\SYSTEM\CurrentControlSet\Enum\$id\Device Parameters"
            $ewProps = Get-ItemProperty -LiteralPath $devParamPath -Name 'EnableWasapiChild' -ErrorAction SilentlyContinue
            $actualChild = if ($ewProps -and ($ewProps.PSObject.Properties.Name -contains 'EnableWasapiChild') -and $null -ne $ewProps.EnableWasapiChild) { [int]$ewProps.EnableWasapiChild } else { -1 }
            if ($actualChild -ne $wantChild) {
                throw ("Edition verification failed for {0}: EnableWasapiChild={1} (expected {2} for {3})." -f $id, $actualChild, $wantChild, $Edition)
            }
        }
        Write-Host ("[OK] Post-bind device health verified (Service=nuddc_drv, EnableWasapiChild={0}, ProblemCode=0)." -f $wantChild) -ForegroundColor Green
    }

    # 8. If Hybrid, ensure KS child PDO(s) bind cleanly
    if ($Edition -eq 'Hybrid' -and -not $rebootRequired) {
        $ksBound = $false
        $triedKsForceBind = $false
        for ($i = 0; $i -lt 24; $i++) {
            $kids = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
                Where-Object { $null -ne $_ -and $null -ne $_.InstanceId -and $_.InstanceId -like 'NUDDC_ENUM\VID_20B1&PID_3066&KS*' })
            if ($kids.Count -ge $parentIds.Count) {
                $allKidsReady = $true
                foreach ($kid in $kids) {
                    $kSvc = (Get-NuddcDeviceServiceName -Device $kid).ToLowerInvariant()
                    if ($kid.Status -ne 'OK' -or $kid.Class -ne 'MEDIA' -or $kSvc -ne 'nuddc_ks') {
                        $allKidsReady = $false
                        break
                    }
                }
                if ($allKidsReady) {
                    $ksBound = $true
                    Write-Host '[OK] Hybrid WaveRT KS child bound (Class=MEDIA, Service=nuddc_ks).' -ForegroundColor Green
                    break
                }
                if ($i -ge 4 -and -not $triedKsForceBind) {
                    $triedKsForceBind = $true
                    if (Invoke-NuddcStageAndBind -HardwareId $script:NuddcKsChildHardwareId -InfPath $ksInf) {
                        $rebootRequired = $true
                        break
                    }
                    [void](Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/scan-devices'))
                }
            }
            Start-Sleep -Milliseconds 250
        }
        if (-not $ksBound -and -not $rebootRequired) {
            Write-Warning 'Hybrid KS child PDO (NUDDC_ENUM\VID_20B1&PID_3066&KS) did not finish binding within timeout; reboot Windows or replug NU-DDC to activate WASAPI endpoint.'
            $rebootRequired = $true
        }
    }

    # 9. Install user-space DLLs, CLI, GUI panel & register ASIO COM (x64 & x86)
    $syncRes = Sync-NuddcPublicUserSpace -PkgDir $pkgDir -PublicRoot $pubRoot
    if ($syncRes.RebootRequired) { $rebootRequired = $true }

    if ($rebootRequired) {
        Write-Host ''
        Write-Host ("=== REBOOT OR USB REPLUG REQUIRED (3010): Edition {0} staged ===" -f $Edition) -ForegroundColor Yellow
        $exitCode = 3010
    } else {
        Write-Host ''
        Write-Host ("=== SUCCESS: NU-DDC Unofficial Minimal Driver ({0}) is now active ===" -f $Edition) -ForegroundColor Green
        $exitCode = 0
    }
} catch {
    $exitCode = 1
    Write-Host ''
    Write-Host '======================================================================' -ForegroundColor Red
    Write-Host (" [FAILED] Install / Switch ({0}) failed!" -f $Edition) -ForegroundColor Red
    Write-Host '======================================================================' -ForegroundColor Red
    Write-Host ("Error: {0}" -f $_.Exception.Message) -ForegroundColor Red
} finally {
    Stop-NuddcOptionalTranscript -Started $transcriptStarted
    if ($PauseOnExit -and -not $NoPause) {
        Wait-NuddcPauseIfInteractive -Prompt 'Press Enter to close this window'
    }
}

exit $exitCode
