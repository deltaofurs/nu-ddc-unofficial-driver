#Requires -Version 5.1
# SPDX-License-Identifier: GPL-3.0-only
<#
.SYNOPSIS
    Completely uninstalls NU-DDC Unofficial Minimal Driver using Zero-Zombie ordering
    (parent custom INFs detached first -> wait for parent off nuddc_drv and NUDDC_ENUM
    child absence -> purge nuddc_ks.inf with /force only, never /uninstall), lets
    Windows PnP automatically re-bind the pre-existing Driver Store driver or Windows
    Inbox usbaudio2.sys, unregisters x64/x86 ASIO COM DLLs, cleans Program Files /
    ProgramData / registry, and removes the installed public test certificate from
    LocalMachine\Root & TrustedPublisher.
.NOTES
    Windows PowerShell 5.1 compatible. Pure 7-bit ASCII.
#>
[CmdletBinding()]
param(
    [switch]$KeepTestCert,
    [string]$LogPath = '',
    [switch]$NoPause,
    [switch]$PauseOnExit,
    [switch]$NoElevate
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

. (Join-Path $PSScriptRoot '_nuddc_public_common.ps1')

if (-not (Test-NuddcIsAdministrator)) {
    if ($NoElevate) {
        Write-Host '[ERROR] Administrator privileges are required.' -ForegroundColor Red
        exit 1
    }
    $fwd = New-Object System.Collections.Generic.List[string]
    if ($KeepTestCert) { $fwd.Add('-KeepTestCert') }
    if (-not [string]::IsNullOrWhiteSpace($LogPath)) { $fwd.Add('-LogPath'); $fwd.Add((Resolve-NuddcPublicFullPath -Path $LogPath)) }
    if ($NoPause) { $fwd.Add('-NoPause') } else { $fwd.Add('-PauseOnExit') }
    $fwd.Add('-NoElevate')
    # Use TEMP as working directory so running from Program Files\NUDDC_Unofficial\scripts does not lock the folder being deleted.
    $rc = Invoke-NuddcAutoElevate -ScriptPath $PSCommandPath -ForwardArguments $fwd.ToArray() -WorkingDirectory ([System.IO.Path]::GetTempPath()) -NoPause:$NoPause
    exit $rc
}

$resolvedLogPath = if (-not [string]::IsNullOrWhiteSpace($LogPath)) { Resolve-NuddcPublicFullPath -Path $LogPath } else { '' }
$transcriptStarted = Start-NuddcOptionalTranscript -LogPath $resolvedLogPath
$exitCode = 0
$rebootRequired = $false
$driverRemovalIncomplete = $false

try {
    Assert-Nuddc64BitProcess
    Ensure-NuddcNativeInterops

    Write-Host '======================================================================' -ForegroundColor Cyan
    Write-Host ' NU-DDC Unofficial Minimal Driver - Complete Uninstall & Restore' -ForegroundColor Cyan
    Write-Host '======================================================================' -ForegroundColor Cyan

    # 1. Zero-Zombie ordered custom driver removal (never touches third-party OEM drivers):
    #    Step 1a: Remove parent custom INF(s) FIRST (nuddc_hybrid.inf, nuddc_direct.inf, nuddc_asio_only.inf, nuddc_drv.inf)
    #             so USB\VID_20B1&PID_3066 detaches from nuddc_drv and KMDF parent cleanly unplugs NUDDC_ENUM.
    $parentCleanRes = Remove-NuddcPublicPublishedCustomInfsOrdered `
        -Scope 'ParentOnly' `
        -UninstallParentDevices `
        -AllowDeleteBoundParent
    if ($parentCleanRes.RebootRequired) { $rebootRequired = $true }
    if (@($parentCleanRes.FailedOemInfs).Count -gt 0) {
        Write-Warning ("One or more parent custom INF package(s) could not be removed immediately: {0}" -f ($parentCleanRes.FailedOemInfs -join ', '))
        $rebootRequired = $true
        $driverRemovalIncomplete = $true
    }

    #    Step 1b: Trigger PnP rescan and wait for parent off nuddc_drv AND NUDDC_ENUM child absence (6s)
    [void](Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/scan-devices'))
    $detachWait = Wait-NuddcPublicKsChildAbsent -TimeoutSeconds 6 -RequireParentOffNuddcDrv

    #    Step 1c: ONLY IF BOTH parent is off nuddc_drv AND NUDDC_ENUM is confirmed absent ($detachWait.Satisfied),
    #             purge nuddc_ks.inf using /delete-driver <oem> /force WITHOUT /uninstall.
    #             Never delete nuddc_ks.inf if parent detachment did not complete!
    if ($detachWait.Satisfied) {
        Write-Host ("[OK] Parent detached from nuddc_drv and NUDDC_ENUM child absent ({0} ms)." -f $detachWait.ElapsedMs) -ForegroundColor Green
        # TA-T1-5: Remove disconnected NUDDC_ENUM KS phantoms right before -NoUninstall (/force only) nuddc_ks.inf purge
        $phRes = Remove-NuddcPublicDisconnectedStaleKsPhantoms
        if ($phRes.RebootRequired) { $rebootRequired = $true }
        $childCleanRes = Remove-NuddcPublicPublishedCustomInfsOrdered -Scope 'ChildOnly'
        if ($childCleanRes.RebootRequired) { $rebootRequired = $true }
        if (@($childCleanRes.SkippedBoundOemInfs).Count -gt 0) {
            Write-Warning ("Skipped bound nuddc_ks.inf package(s) to prevent zombie audio endpoints: {0}" -f ($childCleanRes.SkippedBoundOemInfs -join ', '))
            $rebootRequired = $true
            $driverRemovalIncomplete = $true
        }
        if (@($childCleanRes.FailedOemInfs).Count -gt 0) {
            Write-Warning ("Could not remove nuddc_ks.inf package(s) immediately: {0}" -f ($childCleanRes.FailedOemInfs -join ', '))
            $rebootRequired = $true
            $driverRemovalIncomplete = $true
        }
    } else {
        $parentListText = if (@($detachWait.ParentsOnNuddcDrvIds).Count -gt 0) { $detachWait.ParentsOnNuddcDrvIds -join ', ' } else { 'none' }
        $childListText  = if (@($detachWait.RemainingKsChildIds).Count -gt 0) { $detachWait.RemainingKsChildIds -join ', ' } else { 'none' }
        $publishedKsOems = @(Get-NuddcPublishedOemInfs | Where-Object { $null -ne $_ -and (@($script:NuddcCustomChildInfNames) -contains $_.OriginalInf) })
        if ($publishedKsOems.Count -gt 0) {
            Write-Warning ("Skipping nuddc_ks.inf removal because parent detachment did not complete (ParentsOnNuddcDrv={0} [{1}], RemainingKsChild={2} [{3}]). Close audio apps, reboot Windows or replug NU-DDC, and re-run uninstall." -f $detachWait.ParentsOnNuddcDrvCount, $parentListText, $detachWait.RemainingKsChildCount, $childListText)
            $driverRemovalIncomplete = $true
        } else {
            Write-Warning ("Parent device has not finished detaching from nuddc_drv (ParentsOnNuddcDrv={0} [{1}]). Close audio apps, reboot Windows or replug NU-DDC, and re-run uninstall if custom driver remains active." -f $detachWait.ParentsOnNuddcDrvCount, $parentListText)
            $driverRemovalIncomplete = $true
        }
        $rebootRequired = $true
    }

    # 2. Trigger Windows PnP rescan so Driver Store re-binds any pre-existing third-party driver or Windows Inbox
    [void](Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/scan-devices'))
    Write-Host '[OK] Triggered Windows PnP rescan to re-bind Windows Inbox / existing Driver Store driver.' -ForegroundColor Green

    $postMm = if ($detachWait.KsChildAbsent) {
        Wait-NuddcPublicKsMmdevapiReady -Edition 'Direct' -ExpectedActiveCount 0 -TimeoutSeconds 4
    } else {
        Get-NuddcPublicKsMmdevapiEndpointReport
    }
    if ($postMm.ActiveCount -eq 0 -and $postMm.PresentCount -eq 0) {
        Write-Host '[OK] Verified 0 active and 0 present NUDDC_ENUM SWD\MMDEVAPI endpoints after uninstall.' -ForegroundColor Green
    } else {
        Write-Warning ("Remaining NUDDC_ENUM SWD\MMDEVAPI endpoint(s) detected (Active={0}, Present={1}); reboot Windows or replug NU-DDC if playback devices remain listed." -f $postMm.ActiveCount, $postMm.PresentCount)
    }

    # 3. Unregister ASIO COM (x64 & x86), remove Program Files (preserving uninstall scripts if driver removal is incomplete) & HKLM keys
    $unregRes = Unregister-NuddcPublicUserSpace -PreserveScripts:$driverRemovalIncomplete
    if ($unregRes -and $unregRes.RebootRequired) { $rebootRequired = $true }

    # 4. Remove public test certificate installed by this package (preserve if driver removal is incomplete to avoid Code 52 before re-run)
    $certCleanOk = $true
    if ($driverRemovalIncomplete) {
        Write-Warning 'Preserved public test certificate because custom driver package removal is not complete yet; re-run uninstall after reboot/replug.'
    } elseif (-not $KeepTestCert) {
        $certCleanOk = Remove-NuddcInstalledPublicTestCert
    }

    # 5. Clean ProgramData state folder (preserve installed_cert.json if -KeepTestCert, driver removal incomplete, or cert removal failed)
    if ($KeepTestCert) {
        Write-Host ("[INFO] Preserved {0} (installed_cert.json kept because -KeepTestCert was specified)." -f $script:NuddcProgramDataDir) -ForegroundColor DarkGray
    } elseif ($driverRemovalIncomplete) {
        Write-Warning ("Preserved {0}\installed_cert.json until remaining custom driver packages are removed on re-run." -f $script:NuddcProgramDataDir)
    } elseif (-not $certCleanOk) {
        Write-Warning ("Preserved {0}\installed_cert.json because one or more test certificates could not be removed; retry uninstall as Administrator." -f $script:NuddcProgramDataDir)
    } elseif (Test-Path -LiteralPath $script:NuddcProgramDataDir) {
        try {
            Remove-Item -LiteralPath $script:NuddcProgramDataDir -Recurse -Force -ErrorAction Stop
            Write-Host ("[OK] Removed {0}" -f $script:NuddcProgramDataDir) -ForegroundColor Green
        } catch {
            Write-Warning ("Could not remove {0}: {1}" -f $script:NuddcProgramDataDir, $_.Exception.Message)
        }
    }

    Write-Host ''
    if ($driverRemovalIncomplete) {
        Write-Host '=== UNINSTALL INCOMPLETE (3010): Reboot Windows or replug NU-DDC, then re-run uninstall ===' -ForegroundColor Yellow
        $exitCode = 3010
    } elseif ($rebootRequired) {
        Write-Host '=== UNINSTALL STAGED (3010): Reboot Windows or replug NU-DDC to finalize ===' -ForegroundColor Yellow
        $exitCode = 3010
    } else {
        Write-Host '=== UNINSTALL COMPLETE: NU-DDC Unofficial Minimal Driver removed cleanly ===' -ForegroundColor Green
        $exitCode = 0
    }
    Write-Host ''
    Write-Host '[Optional] If you no longer need Windows Test Signing mode:' -ForegroundColor Cyan
    Write-Host '  1. Run in Administrator Command Prompt:  bcdedit /set testsigning off'
    Write-Host '  2. Reboot Windows (and re-enable Secure Boot in UEFI/BIOS if desired).'
} catch {
    $exitCode = 1
    Write-Host ("[FAILED] Uninstall error: {0}" -f $_.Exception.Message) -ForegroundColor Red
} finally {
    Stop-NuddcOptionalTranscript -Started $transcriptStarted
    if ($PauseOnExit -and -not $NoPause) {
        Wait-NuddcPauseIfInteractive -Prompt 'Press Enter to close this window'
    }
}

exit $exitCode
