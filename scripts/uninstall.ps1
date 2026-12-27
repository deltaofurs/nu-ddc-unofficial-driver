#Requires -Version 5.1
# SPDX-License-Identifier: GPL-3.0-only
<#
.SYNOPSIS
    Completely uninstalls NU-DDC Unofficial Minimal Driver, lets Windows PnP
    automatically re-bind the pre-existing Driver Store driver or Windows Inbox
    usbaudio2.sys, unregisters x64/x86 ASIO COM DLLs, cleans Program Files /
    ProgramData / registry, and removes the installed public test certificate
    from LocalMachine\Root & TrustedPublisher.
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
    if ($LogPath)      { $fwd.Add('-LogPath'); $fwd.Add($LogPath) }
    if ($NoPause) { $fwd.Add('-NoPause') } else { $fwd.Add('-PauseOnExit') }
    # Use TEMP as working directory so running from Program Files\NUDDC_Unofficial\scripts does not lock the folder being deleted.
    $rc = Invoke-NuddcAutoElevate -ScriptPath $PSCommandPath -ForwardArguments $fwd.ToArray() -WorkingDirectory ([System.IO.Path]::GetTempPath()) -NoPause:$NoPause
    exit $rc
}

$transcriptStarted = Start-NuddcOptionalTranscript -LogPath $LogPath
$exitCode = 0
$rebootRequired = $false

try {
    Assert-Nuddc64BitProcess
    Ensure-NuddcNativeInterops

    Write-Host '======================================================================' -ForegroundColor Cyan
    Write-Host ' NU-DDC Unofficial Minimal Driver - Complete Uninstall & Restore' -ForegroundColor Cyan
    Write-Host '======================================================================' -ForegroundColor Cyan

    # 1. Remove all custom NU-DDC driver packages from Driver Store (Child -> Parent)
    $cleanRes = Remove-AllNuddcCustomDriversPublic
    if ($cleanRes.RebootRequired) { $rebootRequired = $true }

    # 2. Trigger Windows PnP rescan so Driver Store re-binds any pre-existing driver or Windows Inbox
    [void](Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/scan-devices'))
    Write-Host '[OK] Triggered Windows PnP rescan to re-bind Windows Inbox / existing Driver Store driver.' -ForegroundColor Green

    # 3. Unregister ASIO COM (x64 & x86), remove Program Files (or schedule reboot delete) & HKLM keys
    $unregRes = Unregister-NuddcPublicUserSpace
    if ($unregRes -and $unregRes.RebootRequired) { $rebootRequired = $true }

    # 4. Remove public test certificate installed by this package (only our recorded thumbprints)
    $certCleanOk = $true
    if (-not $KeepTestCert) {
        $certCleanOk = Remove-NuddcInstalledPublicTestCert
    }

    # 5. Clean ProgramData state folder (preserve installed_cert.json if -KeepTestCert or cert removal failed)
    if ($KeepTestCert) {
        Write-Host ("[INFO] Preserved {0} (installed_cert.json kept because -KeepTestCert was specified)." -f $script:NuddcProgramDataDir) -ForegroundColor DarkGray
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
    if ($rebootRequired) {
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
