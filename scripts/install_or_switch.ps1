#Requires -Version 5.1
# SPDX-License-Identifier: GPL-3.0-only
<#
.SYNOPSIS
    Installs or switches NU-DDC Unofficial Minimal Driver (Edition Hybrid or Direct).
    Zero WDK / Visual Studio / vendor OEM driver dependency.
    Zero-Zombie KS switching + DriverStore SHA-256 integrity protection.
    Never exports, copies, or deletes pre-existing third-party drivers.
.PARAMETER Edition
    'Hybrid' (ASIO + WASAPI, recommended) or 'Direct' (ASIO-only, zero WASAPI).
.PARAMETER ForceDeviceMatch
    Bypass foreign VID_20B1&PID_3066 product name safety block.
.PARAMETER PkgDir
    Optional explicit driver package directory override. Defaults to drivers\hybrid
    or drivers\direct under the package root.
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
    [switch]$NoElevate,
    [string]$PkgDir = ''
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
    if (-not [string]::IsNullOrWhiteSpace($LogPath)) { $fwd.Add('-LogPath'); $fwd.Add((Resolve-NuddcPublicFullPath -Path $LogPath)) }
    if (-not [string]::IsNullOrWhiteSpace($PkgDir))  { $fwd.Add('-PkgDir');  $fwd.Add((Resolve-NuddcPublicFullPath -Path $PkgDir)) }
    if ($NoPause) { $fwd.Add('-NoPause') } else { $fwd.Add('-PauseOnExit') }
    $fwd.Add('-NoElevate')
    $rc = Invoke-NuddcAutoElevate -ScriptPath $PSCommandPath -ForwardArguments $fwd.ToArray() -WorkingDirectory $pubRoot -NoPause:$NoPause
    exit $rc
}

$resolvedLogPath = if (-not [string]::IsNullOrWhiteSpace($LogPath)) { Resolve-NuddcPublicFullPath -Path $LogPath } else { '' }
$transcriptStarted = Start-NuddcOptionalTranscript -LogPath $resolvedLogPath
$exitCode = 0
$rebootRequired = $false
$bindRebootRequired = $false
$parentCollisionRebootRequired = $false
$preSwitchState = $null
$parentIds = @()
$driverBindingMutated = $false

try {
    Assert-Nuddc64BitProcess
    Ensure-NuddcNativeInterops

    Write-Host '======================================================================' -ForegroundColor Cyan
    Write-Host (" NU-DDC Unofficial Minimal Driver v{0} - Install / Switch ({1})" -f $script:NuddcPublicVersion, $Edition) -ForegroundColor Cyan
    Write-Host '======================================================================' -ForegroundColor Cyan

    # 1. Verify Windows Test Signing mode is active
    Assert-NuddcTestSigningActivePublic

    # 2. Resolve package directory (no system mutation yet)
    if (-not [string]::IsNullOrWhiteSpace($PkgDir)) {
        $resolvedPkgDir = Resolve-NuddcPublicFullPath -Path $PkgDir
        if (-not (Test-Path -LiteralPath $resolvedPkgDir -PathType Container)) {
            throw ("Driver package directory for Edition '{0}' not found at '{1}'." -f $Edition, $PkgDir)
        }
    } else {
        $resolvedPkgDir = Resolve-NuddcPublicPackageDir -PublicRoot $pubRoot -Edition $Edition
    }

    # 3. Verify NU-DDC is connected and NOT a foreign VID_20B1&PID_3066 device (before touching cert stores!)
    $usbDevs = @(Get-NuddcPresentTargetDevices | Where-Object { $null -ne $_ })
    if ($usbDevs.Count -eq 0) {
        throw 'WATERFALL NU-DDC (USB\VID_20B1&PID_3066) is not connected. Connect NU-DDC, power it on, and retry.'
    }
    Assert-NuddcTargetDeviceSafety -UsbDevices $usbDevs -ForceDeviceMatch:$ForceDeviceMatch
    $parentIds = @($usbDevs | ForEach-Object { [string]$_.InstanceId })

    # 4. Verify required package files exist BEFORE touching cert stores, then import cert,
    #    validate Authenticode signatures, and log signed .inf/.sys SHA-256 digests.
    if ($Edition -eq 'Hybrid') {
        $parentInf        = Join-Path $resolvedPkgDir 'nuddc_hybrid.inf'
        $parentSys        = Join-Path $resolvedPkgDir 'nuddc_drv.sys'
        $parentCat        = Join-Path $resolvedPkgDir 'nuddc_hybrid.cat'
        $ksInf            = Join-Path $resolvedPkgDir 'nuddc_ks.inf'
        $ksSys            = Join-Path $resolvedPkgDir 'nuddc_ks.sys'
        $ksCat            = Join-Path $resolvedPkgDir 'nuddc_ks.cat'
        $reqFiles         = @($parentInf, $parentSys, $parentCat, $ksInf, $ksSys, $ksCat)
        $signedFiles      = @($parentSys, $parentCat, $ksSys, $ksCat)
        $expectedInfPaths = @($parentInf, $ksInf)
    } else {
        $parentInf        = Join-Path $resolvedPkgDir 'nuddc_direct.inf'
        $parentSys        = Join-Path $resolvedPkgDir 'nuddc_drv.sys'
        $parentCat        = Join-Path $resolvedPkgDir 'nuddc_direct.cat'
        $ksInf            = ''
        $ksSys            = ''
        $reqFiles         = @($parentInf, $parentSys, $parentCat)
        $signedFiles      = @($parentSys, $parentCat)
        $expectedInfPaths = @($parentInf)
    }
    Assert-NuddcPublicPackageFilesPresent -RequiredFiles $reqFiles
    [void](Import-NuddcPublicTestCertificateIfPresent -PublicRoot $pubRoot)
    Assert-NuddcPublicPackageSigned -RequiredFiles $reqFiles -SignedFiles $signedFiles
    $pkgHashes = Write-NuddcPublicPackageSha256Summary -Edition $Edition -PkgDir $resolvedPkgDir

    # 5. Capture pre-switch driver state and baseline SWD\MMDEVAPI endpoint report BEFORE switching
    $preSwitchState = Get-NuddcPublicPreSwitchState -ParentDevices $usbDevs
    $baselineMmdevapi = $preSwitchState.BaselineMmdevapiReport
    $baseActiveGuidText = if (@($baselineMmdevapi.ActiveGuids).Count -gt 0) {
        $baselineMmdevapi.ActiveGuids -join ', '
    } else {
        'none'
    }
    Write-Host ("[INFO] Baseline SWD\MMDEVAPI (NUDDC_ENUM): Active={0}, Present={1}, Total={2}, ActiveGuids={3}" -f $baselineMmdevapi.ActiveCount, $baselineMmdevapi.PresentCount, $baselineMmdevapi.TotalCount, $baseActiveGuidText) -ForegroundColor DarkGray

    # 6. Pre-stage Zero-Zombie hygiene (TA-T1-6 + TA-T1-5):
    #    (a) Detect same-INF bound collision (identical .inf SHA-256 with different .sys SHA-256).
    #        Backs up ONLY bound custom NU-DDC DriverStore folder(s) to $env:TEMP before releasing
    #        ONLY the bound parent package (/uninstall /force, NEVER nuddc_ks.inf), clears
    #        disconnected KS phantoms & stale unbound packages, and re-scans oem*.inf.
    #        On ParentRebootRequired (3010) or unresolved collision, abort BEFORE staging; set
    #        $parentCollisionRebootRequired ONLY on ParentRebootRequired so catch-block rollback
    #        stays active if parent was already released. Non-parent 3010 with CollisionCleared=$true
    #        propagates $rebootRequired=$true and proceeds cleanly to staging/binding.
    #    (b) Otherwise clear disconnected KS phantoms, purge ONLY stale unbound custom packages
    #        (/force only, NO /uninstall; never blanket Remove-All), and verify no unbound/phantom
    #        same-INF collision remains before Step 7 staging.
    $expectedPkgMap = if ($Edition -eq 'Hybrid') {
        @{
            'nuddc_ks.inf' = @{
                SysFileName       = $script:NuddcKsSysName
                ExpectedSysSha256 = $pkgHashes.KsSysSha256
                ExpectedInfSha256 = $pkgHashes.KsInfSha256
            }
            'nuddc_hybrid.inf' = @{
                SysFileName       = $script:NuddcParentSysName
                ExpectedSysSha256 = $pkgHashes.ParentSysSha256
                ExpectedInfSha256 = $pkgHashes.ParentInfSha256
            }
            'nuddc_direct.inf'    = @{ SysFileName = $script:NuddcParentSysName; ExpectedSysSha256 = ''; ExpectedInfSha256 = '' }
            'nuddc_asio_only.inf' = @{ SysFileName = $script:NuddcParentSysName; ExpectedSysSha256 = ''; ExpectedInfSha256 = '' }
            'nuddc_drv.inf'       = @{ SysFileName = $script:NuddcParentSysName; ExpectedSysSha256 = ''; ExpectedInfSha256 = '' }
        }
    } else {
        @{
            'nuddc_direct.inf' = @{
                SysFileName       = $script:NuddcParentSysName
                ExpectedSysSha256 = $pkgHashes.ParentSysSha256
                ExpectedInfSha256 = $pkgHashes.ParentInfSha256
            }
            'nuddc_hybrid.inf'    = @{ SysFileName = $script:NuddcParentSysName; ExpectedSysSha256 = ''; ExpectedInfSha256 = '' }
            'nuddc_asio_only.inf' = @{ SysFileName = $script:NuddcParentSysName; ExpectedSysSha256 = ''; ExpectedInfSha256 = '' }
            'nuddc_drv.inf'       = @{ SysFileName = $script:NuddcParentSysName; ExpectedSysSha256 = ''; ExpectedInfSha256 = '' }
        }
    }
    $collisionRes = Clear-NuddcPublicSameInfBoundCollision `
        -ExpectedByInfName $expectedPkgMap `
        -ExpectedInfPaths $expectedInfPaths `
        -DriverModified ([ref]$driverBindingMutated) `
        -PreSwitchState $preSwitchState
    if ($collisionRes.CollisionDetected -and ($collisionRes.ParentRebootRequired -or (-not $collisionRes.CollisionCleared))) {
        if ($collisionRes.ParentRebootRequired) {
            $rebootRequired = $true
            $parentCollisionRebootRequired = $true
        }
        $remCollisions = @($collisionRes.RemainingCollisions)
        $remText = if ($remCollisions.Count -gt 0) {
            ($remCollisions | ForEach-Object { "{0} ({1})" -f $_.OemInf, $_.OriginalInf }) -join ', '
        } else {
            'active driver handle still held'
        }
        if ($collisionRes.ParentRebootRequired -or $collisionRes.RebootRequired) {
            throw ("Same-INF bound collision release returned RebootRequired (3010) before staging {0} package ({1}). Close all audio apps (foobar2000/Qobuz/Spotify/browsers) or reboot Windows and retry." -f $Edition, $remText)
        }
        throw ("Same-INF bound collision could not be cleared before staging {0} package ({1}). Close all audio apps or reboot Windows and retry." -f $Edition, $remText)
    }
    if ($collisionRes.RebootRequired) { $rebootRequired = $true }
    if (-not $collisionRes.CollisionCleared) {
        $prePhRes = Remove-NuddcPublicDisconnectedStaleKsPhantoms
        if ($prePhRes.RebootRequired) { $rebootRequired = $true }
        $preCleanRes = Remove-NuddcPublicStaleUnboundPackages -ExpectedInfPaths $expectedInfPaths
        if ($preCleanRes.RebootRequired) { $rebootRequired = $true }
        if (@($preCleanRes.RemovedOemInfs).Count -gt 0) {
            Write-Host ("[OK] Pre-cleaned stale unbound custom package(s): {0}" -f ($preCleanRes.RemovedOemInfs -join ', ')) -ForegroundColor DarkGray
        }
        if (@($preCleanRes.FailedOemInfs).Count -gt 0 -or @($preCleanRes.SkippedBoundOemInfs).Count -gt 0 -or $preCleanRes.RebootRequired -or $prePhRes.RebootRequired) {
            $unboundCollisions = @(Find-NuddcPublicSameInfCollisions -ExpectedByInfName $expectedPkgMap)
            if ($unboundCollisions.Count -gt 0) {
                $remText = ($unboundCollisions | ForEach-Object { "{0} ({1})" -f $_.OemInf, $_.OriginalInf }) -join ', '
                if ($preCleanRes.RebootRequired -or $prePhRes.RebootRequired) {
                    throw ("Same-INF bound collision release returned RebootRequired (3010) before staging {0} package ({1}). Close all audio apps (foobar2000/Qobuz/Spotify/browsers) or reboot Windows and retry." -f $Edition, $remText)
                }
                throw ("Same-INF bound collision could not be cleared before staging {0} package ({1}). Close all audio apps or reboot Windows and retry." -f $Edition, $remText)
            }
        }
    }

    # 7. Stage signed INF(s) and resolve staged oem*.inf via SHA-256 (exit-259 safe; abort before bind on mismatch)
    $stagedKsOemInf = ''
    $stagedParentOemInf = ''

    if ($Edition -eq 'Hybrid') {
        $ksStageRes = Invoke-NuddcPublicStageDriverInf -InfPath $ksInf
        if ($ksStageRes.RebootRequired) { $rebootRequired = $true }
        $ksResolved = Resolve-NuddcPublicStagedOemInf -InfPath $ksInf -SysPath $ksSys -StageResult $ksStageRes
        $stagedKsOemInf = $ksResolved.OemInf
        Write-Host ("[OK] Staged Hybrid KS driver in DriverStore: {0} -> nuddc_ks.inf (via {1}, sys={2}..)" -f $stagedKsOemInf, $ksResolved.ResolvedVia, $ksResolved.SysSha256.Substring(0, 12)) -ForegroundColor Green
    }

    $parentStageRes = Invoke-NuddcPublicStageDriverInf -InfPath $parentInf
    if ($parentStageRes.RebootRequired) { $rebootRequired = $true }
    $parentResolved = Resolve-NuddcPublicStagedOemInf -InfPath $parentInf -SysPath $parentSys -StageResult $parentStageRes
    $stagedParentOemInf = $parentResolved.OemInf
    Write-Host ("[OK] Staged {0} parent driver in DriverStore: {1} -> {2} (via {3}, sys={4}..)" -f $Edition, $stagedParentOemInf, $parentResolved.OriginalInf, $parentResolved.ResolvedVia, $parentResolved.SysSha256.Substring(0, 12)) -ForegroundColor Green

    # 8. Parent-first binding: set EnableWasapiChild and bind USB\VID_20B1&PID_3066
    #    - Hybrid (EnableWasapiChild=1): parent enumerates/retains NUDDC_ENUM child PDO
    #    - Direct (EnableWasapiChild=0): KMDF parent cleanly unplugs NUDDC_ENUM (zero zombie HSWDEVICE)
    $wantChild = if ($Edition -eq 'Hybrid') { 1 } else { 0 }
    $driverBindingMutated = $true
    Set-NuddcEnableWasapiChildRegValue -Value $wantChild -InstanceIds $parentIds

    $parentBindRes = Invoke-NuddcPublicBindHardwareId -HardwareId $script:NuddcParentHardwareId -InfPath $parentInf
    if ($parentBindRes.RebootRequired) {
        $bindRebootRequired = $true
        $rebootRequired = $true
    }
    [void](Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/scan-devices'))

    # 9. Post-bind parent health, bound service, NeedRestart, and EnableWasapiChild verification
    #    (Run BEFORE waiting on Hybrid KS child or Direct absence so parent Code 52 or WHQL OEM outranking is never masked!)
    if (-not $bindRebootRequired) {
        Start-Sleep -Milliseconds 1500
        foreach ($parentId in @($parentIds)) {
            $matchedDev = $null
            $pc = -2
            for ($waitTry = 0; $waitTry -lt 12; $waitTry++) {
                $matchedDev = [NuddcPublicInterop]::QueryPresentDevice($parentId)
                $pc = [NuddcPublicInterop]::GetProblemCode($parentId)
                if ($null -ne $matchedDev) {
                    if ($matchedDev.NeedRestart -or $pc -eq 14) { break }
                    if ($pc -ne 0) { break }
                    if ($matchedDev.IsStarted) { break }
                }
                Start-Sleep -Milliseconds 250
            }

            if (($null -ne $matchedDev -and $matchedDev.NeedRestart) -or $pc -eq 14) {
                Write-Warning ("Device {0} requires Windows restart or USB replug to activate the updated driver." -f $parentId)
                $bindRebootRequired = $true
                $rebootRequired = $true
                break
            }
            if ($pc -ne 0) {
                $codeNote = if ($pc -eq 52) { ' (Code 52 = signature/testsigning issue)' } else { '' }
                throw ("Device {0} reported PnP ProblemCode={1} after bind{2}." -f $parentId, $pc, $codeNote)
            }
            if ($null -eq $matchedDev) {
                $matchedDev = [PSCustomObject]@{ InstanceId = $parentId }
            }
            $boundSvc = (Get-NuddcDeviceServiceName -Device $matchedDev)
            if ($boundSvc -ine $script:NuddcServiceName) {
                throw ("Driver bind verification failed for {0}: expected Service='nuddc_drv' but Windows kept Service='{1}' (an existing WHQL/OEM driver may have outranked this test-signed package). Close all audio apps, replug NU-DDC, and retry." -f $parentId, $(if ($boundSvc) { $boundSvc } else { 'none' }))
            }
            $devParamPath = "HKLM:\SYSTEM\CurrentControlSet\Enum\$parentId\Device Parameters"
            $ewProps = Get-ItemProperty -LiteralPath $devParamPath -Name 'EnableWasapiChild' -ErrorAction SilentlyContinue
            $actualChild = if ($ewProps -and ($ewProps.PSObject.Properties.Name -contains 'EnableWasapiChild') -and $null -ne $ewProps.EnableWasapiChild) { [int]$ewProps.EnableWasapiChild } else { -1 }
            if ($actualChild -ne $wantChild) {
                throw ("Edition verification failed for {0}: EnableWasapiChild={1} (expected {2} for {3})." -f $parentId, $actualChild, $wantChild, $Edition)
            }
        }
        if (-not $bindRebootRequired) {
            Write-Host ("[OK] Post-bind parent device health verified (Service=nuddc_drv, EnableWasapiChild={0}, ProblemCode=0)." -f $wantChild) -ForegroundColor Green
        }
    }

    # 10. Mode-specific child handling, live DriverStore SHA-256 assertion, SWD\MMDEVAPI verification gate,
    #     and post-verification stale package purge (/force only; runs STRICTLY AFTER both gates succeed so
    #     auto-rollback retains the previous DriverStore INFs on any failure).
    if (-not $bindRebootRequired) {
        if ($Edition -eq 'Hybrid') {
            # 10a. Wait for Hybrid WaveRT KS child PDO(s) and perform in-place ForceBindHardwareId ONLY if
            #      unbound or not matching staged nuddc_ks.inf (SHA-256 + exact OEM).
            $ksBound = $false
            $triedKsForceBind = $false
            $ksFirstSeenIter = -1
            $ksForceBindIter = -1
            $maxIter = 32

            for ($iter = 0; $iter -lt $maxIter; $iter++) {
                $kids = @(Get-NuddcPresentKsChildDevices | Where-Object { $null -ne $_ })
                if ($kids.Count -ge $parentIds.Count) {
                    if ($ksFirstSeenIter -lt 0) {
                        $ksFirstSeenIter = $iter
                        $maxIter = [Math]::Max($maxIter, [Math]::Min(64, $ksFirstSeenIter + 12))
                    }

                    $anyKidNeedsRestart = (@($kids | Where-Object { $_.NeedRestart -or $_.ProblemCode -eq 14 }).Count -gt 0)
                    if ($anyKidNeedsRestart) {
                        Write-Warning 'Hybrid WaveRT KS child PDO reported NeedRestart; reboot Windows or replug NU-DDC to activate WASAPI endpoint.'
                        $bindRebootRequired = $true
                        $rebootRequired = $true
                        break
                    }

                    $allExactMatch = $true
                    foreach ($kid in @($kids)) {
                        $exactOk = Test-NuddcPublicKsChildMatchesStaged `
                            -KsChildDevice $kid `
                            -StagedKsOemInf $stagedKsOemInf `
                            -ExpectedInfSha256 $pkgHashes.KsInfSha256 `
                            -ExpectedSysSha256 $pkgHashes.KsSysSha256 `
                            -RequireExactOemInf
                        if (-not $exactOk) {
                            $allExactMatch = $false
                            break
                        }
                    }
                    if ($allExactMatch) {
                        $ksBound = $true
                        Write-Host ("[OK] Hybrid WaveRT KS child bound & matched staged {0} (Class=MEDIA, Service=nuddc_ks)." -f $stagedKsOemInf) -ForegroundColor Green
                        break
                    }

                    # If in-place ForceBindHardwareId already ran and settled, accept an identical-hash
                    # DriverStore sibling only if both .inf and nuddc_ks.sys SHA-256 strictly match.
                    if ($triedKsForceBind -and ($iter - $ksForceBindIter) -ge 4) {
                        $allHashMatch = $true
                        foreach ($kid in @($kids)) {
                            $hashOk = Test-NuddcPublicKsChildMatchesStaged `
                                -KsChildDevice $kid `
                                -StagedKsOemInf $stagedKsOemInf `
                                -ExpectedInfSha256 $pkgHashes.KsInfSha256 `
                                -ExpectedSysSha256 $pkgHashes.KsSysSha256
                            if (-not $hashOk) {
                                $allHashMatch = $false
                                break
                            }
                        }
                        if ($allHashMatch) {
                            $ksBound = $true
                            Write-Host '[OK] Hybrid WaveRT KS child bound & SHA-256 matched signed nuddc_ks package (Class=MEDIA, Service=nuddc_ks).' -ForegroundColor Green
                            break
                        }
                    }

                    if (-not $triedKsForceBind -and ($iter - $ksFirstSeenIter) -ge 4) {
                        $triedKsForceBind = $true
                        $ksForceBindIter = $iter
                        $maxIter = [Math]::Max($maxIter, [Math]::Min(64, $ksForceBindIter + 10))
                        Write-Host ("[INFO] Updating Hybrid WaveRT KS child PDO in-place to staged {0}..." -f $stagedKsOemInf) -ForegroundColor Cyan
                        $ksBindRes = Invoke-NuddcPublicBindHardwareId -HardwareId $script:NuddcKsChildHardwareId -InfPath $ksInf
                        if ($ksBindRes.RebootRequired) {
                            $bindRebootRequired = $true
                            $rebootRequired = $true
                            break
                        }
                        [void](Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/scan-devices'))
                    }
                } elseif ($iter -eq 4 -or $iter -eq 12) {
                    foreach ($parentId in @($parentIds)) {
                        [void][NuddcPublicInterop]::ReenumerateInstance($parentId, $true)
                    }
                    [void](Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/scan-devices'))
                }
                Start-Sleep -Milliseconds 250
            }

            if (-not $bindRebootRequired) {
                $finalKids = @(Get-NuddcPresentKsChildDevices | Where-Object { $null -ne $_ })
                if (@($finalKids | Where-Object { $_.NeedRestart -or $_.ProblemCode -eq 14 }).Count -gt 0) {
                    Write-Warning 'Hybrid WaveRT KS child PDO requires Windows restart or USB replug to complete activation.'
                    $bindRebootRequired = $true
                    $rebootRequired = $true
                } elseif (-not $ksBound) {
                    if ($finalKids.Count -lt $parentIds.Count) {
                        throw ("Hybrid WaveRT KS child PDO not present ({0}/{1} enumerated). Close audio apps, replug NU-DDC, and retry." -f $finalKids.Count, $parentIds.Count)
                    }
                    foreach ($fKid in @($finalKids)) {
                        if ($fKid.ProblemCode -ne 0) {
                            $kNote = if ($fKid.ProblemCode -eq 52) { ' (Code 52 = signature/testsigning issue)' } else { '' }
                            throw ("Hybrid WaveRT KS child ({0}) reported ProblemCode={1}{2}." -f $fKid.InstanceId, $fKid.ProblemCode, $kNote)
                        }
                    }
                }
            }

            if (-not $bindRebootRequired) {
                # 10b. CRITICAL ORDER: Assert live DriverStore .sys + .inf SHA-256 matches signed package
                #      for BOTH parent and KS child STRICTLY BEFORE purging stale old packages!
                $liveVerifyRes = Assert-NuddcPublicLiveDriverStorePackageMatches `
                    -Edition 'Hybrid' `
                    -PkgDir $resolvedPkgDir `
                    -ParentInstanceIds $parentIds `
                    -ExpectedParentOemInf $stagedParentOemInf `
                    -ExpectedKsOemInf $stagedKsOemInf

                if (-not $ksBound) {
                    throw 'Hybrid KS child verification failed: device did not reach healthy started MEDIA/nuddc_ks state.'
                }

                # 10c. Run SWD\MMDEVAPI single-active verification gate against baseline BEFORE purging
                #      stale old packages so Invoke-NuddcPublicSafeRollbackRestore still has the previous
                #      DriverStore INFs on disk if MMDEVAPI verification fails.
                $mmReport = Wait-NuddcPublicKsMmdevapiReady -Edition 'Hybrid' -ExpectedActiveCount $parentIds.Count -TimeoutSeconds 8
                [void](Test-NuddcPublicKsMmdevapiEndpoints `
                    -Edition 'Hybrid' `
                    -Report $mmReport `
                    -BaselineReport $baselineMmdevapi `
                    -ExpectedActiveCount $parentIds.Count `
                    -PriorKsChildPresent:$preSwitchState.KsChildPresent `
                    -PriorParentCount $parentIds.Count `
                    -ThrowOnFailure)

                # Kernel bind + SHA-256 + SWD\MMDEVAPI all verified: disarm kernel rollback before purging old INFs
                $driverBindingMutated = $false

                # 10d. AFTER both SHA-256 and SWD\MMDEVAPI verification succeed, purge only stale old
                #      custom packages excluding live bound OEMs AND $staged*OemInf (/force only,
                #      NEVER /uninstall on nuddc_ks.inf).
                $boundAfter = Get-NuddcPublicBoundCustomOemInfSet
                $excludeList = New-Object System.Collections.Generic.List[string]
                foreach ($keepOem in (@($boundAfter.AllOemInfs) + @($liveVerifyRes.ParentOemInfs) + @($liveVerifyRes.KsChildOemInfs) + @($stagedParentOemInf, $stagedKsOemInf))) {
                    if (-not [string]::IsNullOrWhiteSpace([string]$keepOem)) {
                        $normOem = ([string]$keepOem).Trim().ToLowerInvariant()
                        if (-not $excludeList.Contains($normOem)) { $excludeList.Add($normOem) }
                    }
                }
                $postPhRes = Remove-NuddcPublicDisconnectedStaleKsPhantoms -ExcludeOemInfs @($excludeList.ToArray())
                if ($postPhRes.RebootRequired) {
                    Write-Warning 'Post-bind removal of disconnected NUDDC_ENUM KS phantoms reported exit code 3010.'
                }
                $postPurgeRes = Remove-NuddcPublicPublishedCustomInfsOrdered `
                    -Scope 'ParentThenChild' `
                    -ExcludeOemInfs @($excludeList.ToArray())
                if ($postPurgeRes.RebootRequired) { $rebootRequired = $true }
                if (@($postPurgeRes.FailedOemInfs).Count -gt 0) {
                    Write-Warning ("Could not purge stale custom package(s) immediately: {0}" -f ($postPurgeRes.FailedOemInfs -join ', '))
                    $rebootRequired = $true
                }
                if (@($postPurgeRes.RemovedOemInfs).Count -gt 0) {
                    Write-Host ("[OK] Purged stale old custom package(s): {0}" -f ($postPurgeRes.RemovedOemInfs -join ', ')) -ForegroundColor DarkGray
                }
            }
        } else {
            # Direct (ASIO-only) flow:
            # 10a. Wait for KMDF parent (EnableWasapiChild=0) to cleanly unplug NUDDC_ENUM child PDO
            $ksWaitRes = Wait-NuddcPublicKsChildAbsent -TimeoutSeconds 6
            if (-not $ksWaitRes.KsChildAbsent) {
                $remKids = @(Get-NuddcPresentKsChildDevices | Where-Object { $null -ne $_ })
                if (@($remKids | Where-Object { $_.NeedRestart -or $_.ProblemCode -eq 14 }).Count -gt 0) {
                    Write-Warning 'NUDDC_ENUM KS child reported NeedRestart while switching to Direct mode; reboot Windows or replug NU-DDC.'
                    $bindRebootRequired = $true
                    $rebootRequired = $true
                } else {
                    throw ("Direct mode verification failed: NUDDC_ENUM KS child PDO remained present after 6s ({0}). Skipping nuddc_ks.inf purge to prevent zombie audio endpoints." -f ($ksWaitRes.RemainingKsChildIds -join ', '))
                }
            } else {
                Write-Host ("[OK] NUDDC_ENUM KS child cleanly unplugged ({0} ms)." -f $ksWaitRes.ElapsedMs) -ForegroundColor Green
            }

            if (-not $bindRebootRequired) {
                # 10b. CRITICAL ORDER: Assert live parent DriverStore nuddc_drv.sys + nuddc_direct.inf
                #      SHA-256 matches signed package STRICTLY BEFORE purging nuddc_ks.inf & old parent INFs!
                $liveVerifyRes = Assert-NuddcPublicLiveDriverStorePackageMatches `
                    -Edition 'Direct' `
                    -PkgDir $resolvedPkgDir `
                    -ParentInstanceIds $parentIds `
                    -ExpectedParentOemInf $stagedParentOemInf

                # 10c. Run SWD\MMDEVAPI gate verifying 0 active/present (or no new zombies if pre-existing
                #      zombies were already present before switch) BEFORE purging stale old packages so
                #      auto-rollback retains previous DriverStore INFs if MMDEVAPI verification fails.
                $directMaxAllowed = if ($preSwitchState.KsChildPresent) {
                    [Math]::Max(0, [Math]::Max($baselineMmdevapi.ActiveCount, $baselineMmdevapi.PresentCount) - $parentIds.Count)
                } else {
                    [Math]::Max($baselineMmdevapi.ActiveCount, $baselineMmdevapi.PresentCount)
                }
                $mmReport = Wait-NuddcPublicKsMmdevapiReady -Edition 'Direct' -ExpectedActiveCount 0 -TimeoutSeconds 8 -MaxAllowedCount $directMaxAllowed
                [void](Test-NuddcPublicKsMmdevapiEndpoints `
                    -Edition 'Direct' `
                    -Report $mmReport `
                    -BaselineReport $baselineMmdevapi `
                    -ExpectedActiveCount 0 `
                    -PriorKsChildPresent:$preSwitchState.KsChildPresent `
                    -PriorParentCount $parentIds.Count `
                    -ThrowOnFailure)

                # Kernel bind + SHA-256 + SWD\MMDEVAPI all verified: disarm kernel rollback before purging old INFs
                $driverBindingMutated = $false

                # 10d. AFTER SHA-256 and SWD\MMDEVAPI verification succeed (and NUDDC_ENUM is confirmed absent),
                #      purge nuddc_ks.inf and stale old parent INFs via /force-only ordered removal (NO /uninstall!).
                $boundAfter = Get-NuddcPublicBoundCustomOemInfSet
                $excludeList = New-Object System.Collections.Generic.List[string]
                foreach ($keepOem in (@($boundAfter.AllOemInfs) + @($liveVerifyRes.ParentOemInfs) + @($stagedParentOemInf))) {
                    if (-not [string]::IsNullOrWhiteSpace([string]$keepOem)) {
                        $normOem = ([string]$keepOem).Trim().ToLowerInvariant()
                        if (-not $excludeList.Contains($normOem)) { $excludeList.Add($normOem) }
                    }
                }
                $postPhRes = Remove-NuddcPublicDisconnectedStaleKsPhantoms
                if ($postPhRes.RebootRequired) {
                    Write-Warning 'Post-bind removal of disconnected NUDDC_ENUM KS phantoms reported exit code 3010.'
                }
                $postPurgeRes = Remove-NuddcPublicPublishedCustomInfsOrdered `
                    -Scope 'ChildThenParent' `
                    -ExcludeOemInfs @($excludeList.ToArray())
                if ($postPurgeRes.RebootRequired) { $rebootRequired = $true }
                if (@($postPurgeRes.RemovedOemInfs).Count -gt 0) {
                    Write-Host ("[OK] Purged nuddc_ks.inf / stale custom package(s): {0}" -f ($postPurgeRes.RemovedOemInfs -join ', ')) -ForegroundColor DarkGray
                }
                if (@($postPurgeRes.SkippedBoundOemInfs).Count -gt 0) {
                    Write-Warning ("Could not purge package(s) still bound to a live device: {0}" -f ($postPurgeRes.SkippedBoundOemInfs -join ', '))
                    $rebootRequired = $true
                }
                if (@($postPurgeRes.FailedOemInfs).Count -gt 0) {
                    Write-Warning ("Could not purge nuddc_ks.inf / stale custom package(s) immediately: {0}" -f ($postPurgeRes.FailedOemInfs -join ', '))
                    $rebootRequired = $true
                }
            }
        }
    }

    # Kernel driver step completed (verified active or staged pending reboot); do not roll back kernel on Step 11 user-space errors
    $driverBindingMutated = $false

    # 11. Install user-space DLLs, CLI, GUI panel & register ASIO COM (x64 & x86)
    $syncRes = Sync-NuddcPublicUserSpace -PkgDir $resolvedPkgDir -PublicRoot $pubRoot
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
    $errMsg = $_.Exception.Message
    Write-Host ''
    Write-Host '======================================================================' -ForegroundColor Red
    Write-Host (" [FAILED] Install / Switch ({0}) failed!" -f $Edition) -ForegroundColor Red
    Write-Host '======================================================================' -ForegroundColor Red
    Write-Host ("Error: {0}" -f $errMsg) -ForegroundColor Red

    if ($driverBindingMutated -and (-not $parentCollisionRebootRequired)) {
        $needFallbackScan = $false
        if ($null -ne $preSwitchState -and $preSwitchState.ParentWasNuddcDrv) {
            try {
                $rbRes = Invoke-NuddcPublicSafeRollbackRestore -PreSwitchState $preSwitchState -ParentInstanceIds $parentIds
                if ($null -ne $rbRes -and $rbRes.Attempted) {
                    Write-Host ("[INFO] Safe rollback result: Restored={0}, RebootRequired={1} ({2})" -f $rbRes.Restored, $rbRes.RebootRequired, $rbRes.Message) -ForegroundColor Yellow
                    if (-not $rbRes.Restored -and (-not $rbRes.RebootRequired)) {
                        $needFallbackScan = $true
                    }
                } else {
                    $rbMsg = if ($null -ne $rbRes -and $rbRes.PSObject.Properties['Message'] -and $rbRes.Message) { [string]$rbRes.Message } else { 'Automatic custom rollback was not attempted.' }
                    Write-Warning ("Safe rollback not attempted: {0}" -f $rbMsg)
                    $needFallbackScan = $true
                }
            } catch {
                Write-Warning ("Safe rollback handler failed: {0}" -f $_.Exception.Message)
                $needFallbackScan = $true
            }
        } else {
            Write-Warning 'Previous driver was not nuddc_drv; skipping automatic custom rollback and triggering PnP rescan.'
            $needFallbackScan = $true
        }

        if ($needFallbackScan) {
            try {
                [void](Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/scan-devices'))
                Write-Host '[INFO] Triggered Windows PnP rescan so an existing or Inbox driver can re-bind.' -ForegroundColor Yellow
            } catch {
                Write-Warning ("Fallback pnputil /scan-devices failed: {0}" -f $_.Exception.Message)
            }
        }
    }
} finally {
    if ($null -ne $preSwitchState -and
        $preSwitchState.PSObject.Properties['RollbackBackupDir'] -and
        (-not [string]::IsNullOrWhiteSpace([string]$preSwitchState.RollbackBackupDir))) {
        Remove-NuddcPublicRollbackBackup -BackupDir ([string]$preSwitchState.RollbackBackupDir)
        $preSwitchState.RollbackBackupDir = ''
    }
    Stop-NuddcOptionalTranscript -Started $transcriptStarted
    if ($PauseOnExit -and -not $NoPause) {
        Wait-NuddcPauseIfInteractive -Prompt 'Press Enter to close this window'
    }
}

exit $exitCode
