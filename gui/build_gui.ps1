#Requires -Version 5.1
# SPDX-License-Identifier: GPL-3.0-only
<#
.SYNOPSIS
    Builds NU-DDC Unofficial Control Panel (gui\NuddcPanel.exe) using the built-in
    .NET Framework 4.8 C# compiler (csc.exe) with zero external dependencies and
    zero embedded local PDB paths by default (public release clean binary).
.PARAMETER EmitSymbols
    Optional switch for developer debugging (writes build\symbols\NuddcPanel.pdb).
    Omitted by default so public binaries contain zero local filesystem paths.
.PARAMETER RunSelfTest
    Runs gui\NuddcPanel.exe --self-test immediately after a successful build.
.NOTES
    Windows PowerShell 5.1 compatible. Pure 7-bit ASCII.
#>
[CmdletBinding()]
param(
    [switch]$EmitSymbols,
    [switch]$RunSelfTest
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$guiDir   = $PSScriptRoot
$repoRoot = Split-Path -Parent $guiDir
$symDir   = Join-Path $repoRoot 'build\symbols'
$srcPath  = Join-Path $guiDir 'NuddcPanel.cs'
$outExe   = Join-Path $guiDir 'NuddcPanel.exe'
$outPdb   = Join-Path $symDir 'NuddcPanel.pdb'
$dotnet64 = Join-Path $env:SystemRoot 'Microsoft.NET\Framework64\v4.0.30319'
$cscPath  = Join-Path $dotnet64 'csc.exe'
$wpfDir   = Join-Path $dotnet64 'WPF'

$wpfWindowsBase   = Join-Path $wpfDir 'WindowsBase.dll'
$wpfPresCore      = Join-Path $wpfDir 'PresentationCore.dll'
$wpfPresFramework = Join-Path $wpfDir 'PresentationFramework.dll'

Write-Host '=== Building NU-DDC Unofficial Control Panel (WPF, gui\NuddcPanel.exe) ===' -ForegroundColor Cyan

if (-not (Test-Path -LiteralPath $cscPath)) {
    throw "Built-in .NET Framework 4.x C# compiler not found: $cscPath"
}
foreach ($dll in @($wpfWindowsBase, $wpfPresCore, $wpfPresFramework)) {
    if (-not (Test-Path -LiteralPath $dll)) {
        throw "Required .NET Framework WPF assembly not found: $dll"
    }
}
if (-not (Test-Path -LiteralPath $srcPath)) {
    throw "GUI source file not found: $srcPath"
}

$cscArgs = New-Object System.Collections.Generic.List[string]
$cscArgs.Add('/nologo')
$cscArgs.Add('/noconfig')
$cscArgs.Add('/target:winexe')
$cscArgs.Add('/platform:x64')
$cscArgs.Add('/optimize+')
$cscArgs.Add('/highentropyva+')
if ($EmitSymbols) {
    if (-not (Test-Path -LiteralPath $symDir)) {
        [void][System.IO.Directory]::CreateDirectory($symDir)
    }
    $cscArgs.Add('/debug:pdbonly')
    $cscArgs.Add(("/pdb:{0}" -f $outPdb))
} else {
    $cscArgs.Add('/debug-')
}
$cscArgs.Add('/filealign:512')
$cscArgs.Add('/warnaserror+')
$cscArgs.Add('/utf8output')
$cscArgs.Add('/codepage:65001')
$cscArgs.Add('/r:System.dll')
$cscArgs.Add('/r:System.Xaml.dll')
$cscArgs.Add(("/r:{0}" -f $wpfWindowsBase))
$cscArgs.Add(("/r:{0}" -f $wpfPresCore))
$cscArgs.Add(("/r:{0}" -f $wpfPresFramework))
$cscArgs.Add(("/out:{0}" -f $outExe))
$cscArgs.Add($srcPath)

& $cscPath @($cscArgs.ToArray())
$rc = $LASTEXITCODE
if ($rc -ne 0) {
    throw "csc.exe failed with exit code $rc"
}
if (-not (Test-Path -LiteralPath $outExe)) {
    throw "Build reported exit code 0 but output executable was not created: $outExe"
}

$fi   = Get-Item -LiteralPath $outExe
$hash = (Get-FileHash -LiteralPath $outExe -Algorithm SHA256).Hash
Write-Host ("[OK] Built {0} ({1:N0} bytes, SHA256={2})" -f $fi.FullName, $fi.Length, $hash) -ForegroundColor Green

if ($RunSelfTest) {
    Write-Host ''
    Write-Host 'Running NuddcPanel.exe --self-test ...' -ForegroundColor Cyan
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName               = $outExe
    $psi.Arguments              = '--self-test'
    $psi.UseShellExecute        = $false
    $psi.CreateNoWindow         = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError  = $true
    $psi.StandardOutputEncoding = [System.Text.Encoding]::UTF8
    $psi.StandardErrorEncoding  = [System.Text.Encoding]::UTF8

    $proc = $null
    $stRc = -1
    $stdOut = ''
    $stdErr = ''
    $timedOut = $false
    try {
        $proc = [System.Diagnostics.Process]::Start($psi)
        if ($null -eq $proc) {
            throw "Failed to launch self-test process: $outExe"
        }
        $outTask = $proc.StandardOutput.ReadToEndAsync()
        $errTask = $proc.StandardError.ReadToEndAsync()
        if (-not $proc.WaitForExit(60000)) {
            $timedOut = $true
            try { $proc.Kill() } catch {}
            try { [void]$proc.WaitForExit(3000) } catch {}
        } else {
            $proc.WaitForExit()
            $stRc = $proc.ExitCode
        }
        try { if ($outTask.Wait(3000)) { $stdOut = $outTask.Result } } catch {}
        try { if ($errTask.Wait(3000)) { $stdErr = $errTask.Result } } catch {}
    } finally {
        if ($null -ne $proc) {
            $proc.Dispose()
        }
    }

    if ($stdOut) { Write-Host $stdOut.TrimEnd() }
    if ($stdErr) { Write-Host $stdErr.TrimEnd() -ForegroundColor Red }
    if ($timedOut) {
        throw "NuddcPanel.exe --self-test timed out after 60 seconds (possible modal window hang)."
    }
    if ($stRc -ne 0) {
        throw "NuddcPanel.exe --self-test failed with exit code $stRc"
    }
    Write-Host '[OK] Self-test passed (exit code 0).' -ForegroundColor Green
}
