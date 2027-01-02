#Requires -Version 5.1
# SPDX-License-Identifier: GPL-3.0-only
<#
.SYNOPSIS
    Shared helper library for NU-DDC Unofficial Minimal Driver (Public Edition v1.2.8).
    Zero WDK / Visual Studio / vendor OEM driver dependency.
    Never exports, copies, or deletes pre-existing third-party OEM drivers.
.NOTES
    Windows PowerShell 5.1 compatible. Pure 7-bit ASCII.
#>

Set-StrictMode -Version Latest

$script:NuddcPublicVersion          = '1.2.8.0'
$script:NuddcParentHardwareId       = 'USB\VID_20B1&PID_3066'
$script:NuddcKsChildHardwareId      = 'NUDDC_ENUM\VID_20B1&PID_3066&KS'
$script:NuddcInstallDir             = Join-Path $env:ProgramFiles 'NUDDC_Unofficial'
$script:NuddcProgramDataDir         = Join-Path $env:ProgramData 'NUDDC_Unofficial'
$script:NuddcRegHklmKey             = 'HKLM:\Software\NuddcUnofficial'
$script:NuddcPnpUtilExe             = Join-Path $env:SystemRoot 'System32\pnputil.exe'
$script:NuddcAsioClsid                = '{6E3D7A41-9B12-4F8C-A310-20B130660012}'
$script:NuddcServiceName              = 'nuddc_drv'
$script:NuddcKsServiceName            = 'nuddc_ks'
$script:NuddcParentSysName            = 'nuddc_drv.sys'
$script:NuddcKsSysName                = 'nuddc_ks.sys'
$script:NuddcCustomChildInfNames      = @('nuddc_ks.inf')
$script:NuddcCustomParentInfNames     = @('nuddc_hybrid.inf', 'nuddc_direct.inf', 'nuddc_asio_only.inf', 'nuddc_drv.inf')
$script:NuddcMmDevicesRenderRegSubKey = 'SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\Render'
$script:NuddcMmDevPropEndpointDevId   = '{b3f8fa53-0004-438e-9003-51a46e139bfc},2'
$script:NuddcMmDevPropFriendlyName    = '{a45c254e-df1c-4efd-8020-67d146a850e0},14'
$script:NuddcMmDevPropDeviceDesc      = '{a45c254e-df1c-4efd-8020-67d146a850e0},2'
$script:NuddcKnownForeignKeywords     = @('topping', 'd30', 'd50', 'd10', 'e30', 'smsl', 'su-8', 'su-9', 'm500', 'gustard', 'fiio', 'ifi', 'khadas', 'singxer', 'denafrips', 'holo', 'dx3', 'dx7', 'sabaj', 'loxjie', 'audio-gd', 'aune', 'shanling', 'cayin', 'yulong', 'douk', 'diyinhk')

function Get-NuddcPublicRoot {
    param([string]$ScriptDir)
    return (Split-Path -Parent $ScriptDir)
}

function Test-NuddcIsAdministrator {
    $identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Assert-Nuddc64BitProcess {
    if ([Environment]::Is64BitOperatingSystem -and -not [Environment]::Is64BitProcess) {
        throw '64-bit Windows PowerShell is required for PnP driver installation. Launch %SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe.'
    }
}

function Get-NuddcPowerShellExePath {
    # Always use System32 for RunAs elevation (64-bit AppInfo cannot resolve 32-bit-only Sysnative).
    $sys32Ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    if (Test-Path -LiteralPath $sys32Ps) { return $sys32Ps }
    return 'powershell.exe'
}

function Wait-NuddcPauseIfInteractive {
    param([string]$Prompt = 'Press Enter to close this window')
    $canPrompt = $false
    try { $canPrompt = [Environment]::UserInteractive -and (-not [Console]::IsInputRedirected) }
    catch { $canPrompt = [Environment]::UserInteractive }
    if ($canPrompt) {
        Write-Host ''
        try { [void](Read-Host $Prompt) } catch {}
    }
}

function Format-NuddcProcessArgument {
    param([string]$Value)
    if ($null -eq $Value -or $Value -eq '') { return '""' }
    if ($Value -notmatch '[\s"]') { return $Value }
    $escaped = $Value -replace '(\\*)"', '$1$1\"'
    $escaped = $escaped -replace '(\\+)$', '$1$1'
    return ('"{0}"' -f $escaped)
}

function Invoke-NuddcAutoElevate {
    param(
        [Parameter(Mandatory = $true)][string]$ScriptPath,
        [string[]]$ForwardArguments = @(),
        [string]$WorkingDirectory = '',
        [switch]$NoPause
    )
    Write-Host 'Administrator privileges are required. Requesting UAC elevation...' -ForegroundColor Yellow
    $psExe = Get-NuddcPowerShellExePath
    $argList = New-Object System.Collections.Generic.List[string]
    $argList.Add('-NoProfile')
    $argList.Add('-ExecutionPolicy')
    $argList.Add('Bypass')
    $argList.Add('-File')
    $argList.Add((Format-NuddcProcessArgument -Value $ScriptPath))
    foreach ($a in $ForwardArguments) { $argList.Add((Format-NuddcProcessArgument -Value $a)) }

    $spParams = @{
        FilePath     = $psExe
        Verb         = 'RunAs'
        ArgumentList = $argList.ToArray()
        Wait         = $true
        PassThru     = $true
        ErrorAction  = 'Stop'
    }
    if ($WorkingDirectory -and (Test-Path -LiteralPath $WorkingDirectory)) {
        $spParams['WorkingDirectory'] = $WorkingDirectory
    }
    try {
        $proc = Start-Process @spParams
        if ($null -ne $proc) { return [int]$proc.ExitCode }
        return 0
    } catch {
        $cur = $_.Exception
        $win32 = $null
        while ($null -ne $cur) {
            if ($cur -is [System.ComponentModel.Win32Exception]) { $win32 = $cur; break }
            $cur = $cur.InnerException
        }
        $skipPause = $NoPause.IsPresent -or ($env:NUDDC_CMD_LAUNCHER -eq '1')
        if ($null -ne $win32 -and $win32.NativeErrorCode -eq 1223) {
            Write-Host '[WARN] UAC elevation was canceled by user (1223).' -ForegroundColor Yellow
            if (-not $skipPause) { Wait-NuddcPauseIfInteractive -Prompt 'Press Enter to close' }
            return 1223
        }
        Write-Host ("[ERROR] UAC elevation failed: {0}" -f $_.Exception.Message) -ForegroundColor Red
        if (-not $skipPause) { Wait-NuddcPauseIfInteractive -Prompt 'Press Enter to close' }
        return 1
    }
}

function Invoke-NuddcNativeCommand {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [string[]]$Arguments = @(),
        [int]$TimeoutMs = 120000
    )
    $oemCp = [System.Globalization.CultureInfo]::CurrentCulture.TextInfo.OEMCodePage
    $enc = if ($oemCp -gt 0) { [System.Text.Encoding]::GetEncoding($oemCp) } else { [System.Text.Encoding]::Default }
    $argString = (@($Arguments | ForEach-Object { Format-NuddcProcessArgument -Value $_ })) -join ' '
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName               = $FilePath
    $psi.Arguments              = $argString
    $psi.UseShellExecute        = $false
    $psi.CreateNoWindow         = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError  = $true
    $psi.StandardOutputEncoding = $enc
    $psi.StandardErrorEncoding  = $enc

    $proc = New-Object System.Diagnostics.Process
    $proc.StartInfo = $psi
    $stdOut = ''; $stdErr = ''; $exitCode = -1; $timedOut = $false
    try {
        [void]$proc.Start()
        $outTask = $proc.StandardOutput.ReadToEndAsync()
        $errTask = $proc.StandardError.ReadToEndAsync()
        if (-not $proc.WaitForExit($TimeoutMs)) {
            $timedOut = $true
            try { $proc.Kill() } catch {}
        } else {
            $proc.WaitForExit()
            $exitCode = [int]$proc.ExitCode
        }
        try { if ($outTask.Wait(2000)) { $stdOut = $outTask.Result } } catch {}
        try { if ($errTask.Wait(2000)) { $stdErr = $errTask.Result } } catch {}
    } finally {
        $proc.Dispose()
    }
    if ($timedOut) { throw ("Command timed out ({0} ms): {1} {2}" -f $TimeoutMs, $FilePath, $argString) }
    $combined = if ([string]::IsNullOrEmpty($stdErr)) { $stdOut } elseif ([string]::IsNullOrEmpty($stdOut)) { $stdErr } else { $stdOut.TrimEnd() + [Environment]::NewLine + $stdErr }
    return [PSCustomObject]@{ ExitCode = $exitCode; StdOut = $stdOut; StdErr = $stdErr; Combined = $combined }
}

function Start-NuddcOptionalTranscript {
    param([string]$LogPath)
    if ([string]::IsNullOrWhiteSpace($LogPath)) { return $false }
    try {
        $dir = Split-Path -Parent $LogPath
        if ($dir -and -not (Test-Path -LiteralPath $dir)) { [void][System.IO.Directory]::CreateDirectory($dir) }
        Start-Transcript -LiteralPath $LogPath -Force | Out-Null
        return $true
    } catch { return $false }
}

function Stop-NuddcOptionalTranscript {
    param([bool]$Started)
    if ($Started) { try { Stop-Transcript | Out-Null } catch {} }
}

function Test-NuddcTestSigningActive {
    $ctrlProps = Get-ItemProperty -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Control' -Name SystemStartOptions -ErrorAction SilentlyContinue
    $startOpts = if ($ctrlProps -and ($ctrlProps.PSObject.Properties.Name -contains 'SystemStartOptions') -and $null -ne $ctrlProps.SystemStartOptions) { [string]$ctrlProps.SystemStartOptions } else { '' }
    return ($startOpts -match '(?i)\bTESTSIGNING\b')
}

function Assert-NuddcTestSigningActivePublic {
    if (-not (Test-NuddcTestSigningActive)) {
        Write-Host ''
        Write-Host '======================================================================' -ForegroundColor Yellow
        Write-Host ' [ACTION REQUIRED] Windows Test Signing Mode is NOT enabled' -ForegroundColor Yellow
        Write-Host '======================================================================' -ForegroundColor Yellow
        Write-Host 'Because this is an unofficial community kernel driver without a paid'
        Write-Host 'Microsoft WHQL/EV signature, Windows requires Test Signing Mode:'
        Write-Host '  1. Back up your BitLocker recovery key first (if BitLocker is enabled).'
        Write-Host '  2. Disable Secure Boot in UEFI/BIOS (Windows 11 blocks testsigning while Secure Boot is ON).'
        Write-Host '  3. Open an Administrator PowerShell/Command Prompt and run:'
        Write-Host '       bcdedit /set testsigning on'
        Write-Host '  4. Reboot Windows, then re-run this installer.'
        Write-Host 'Note: Anti-cheat games (Vanguard, Easy Anti-Cheat, etc.) will not run while Test Signing is ON.'
        Write-Host ''
        throw 'Windows Test Signing mode is NOT active in the current boot session (TESTSIGNING missing in SystemStartOptions).'
    }
}

function Ensure-NuddcNativeInterops {
    if (-not ('NuddcPublicInterop' -as [type])) {
        $code = @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32;

public sealed class NuddcPnpDeviceInfo
{
    public string InstanceId;
    public bool Present;
    public string Status;
    public int ProblemCode;
    public bool IsStarted;
    public bool NeedRestart;
    public uint DevNodeStatus;
    public string Service;
    public string Class;
    public string FriendlyName;
    public string DeviceDesc;
    public string Manufacturer;
    public string BusReportedDeviceDesc;
    public string DriverInfPath;
}

public static class NuddcPublicInterop
{
    private const uint CR_SUCCESS = 0;
    private const uint CR_BUFFER_SMALL = 0x0000001A;
    private const uint CM_LOCATE_DEVNODE_NORMAL = 0x00000000;
    private const uint CM_LOCATE_DEVNODE_PHANTOM = 0x00000001;
    private const uint DN_STARTED = 0x00000008;
    private const uint DN_NEED_RESTART = 0x00000100;
    private const uint DN_HAS_PROBLEM = 0x00000400;
    private const uint DN_PRIVATE_PROBLEM = 0x00008000;
    private const uint CM_PROB_NEED_RESTART = 14;
    private const int CM_PROB_PHANTOM = 45;
    private const uint CM_REENUMERATE_NORMAL = 0x00000000;
    private const uint CM_REENUMERATE_SYNCHRONOUS = 0x00000001;
    private const uint CM_REENUMERATE_RETRY_INSTALLATION = 0x00000002;
    private const uint DEVPROP_TYPE_STRING = 0x00000012;
    private const uint INSTALLFLAG_FORCE = 0x00000001;
    private const uint MOVEFILE_DELAY_UNTIL_REBOOT = 0x00000004;

    [StructLayout(LayoutKind.Sequential)]
    private struct DEVPROPKEY
    {
        public Guid fmtid;
        public uint pid;
    }

    private static readonly DEVPROPKEY DEVPKEY_Device_DeviceDesc            = new DEVPROPKEY { fmtid = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), pid = 2 };
    private static readonly DEVPROPKEY DEVPKEY_Device_Service               = new DEVPROPKEY { fmtid = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), pid = 6 };
    private static readonly DEVPROPKEY DEVPKEY_Device_Class                 = new DEVPROPKEY { fmtid = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), pid = 9 };
    private static readonly DEVPROPKEY DEVPKEY_Device_Manufacturer          = new DEVPROPKEY { fmtid = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), pid = 13 };
    private static readonly DEVPROPKEY DEVPKEY_Device_FriendlyName          = new DEVPROPKEY { fmtid = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), pid = 14 };
    private static readonly DEVPROPKEY DEVPKEY_Device_BusReportedDeviceDesc = new DEVPROPKEY { fmtid = new Guid("540b947e-8b40-45bc-a8a2-6a0b894cbda2"), pid = 4 };
    private static readonly DEVPROPKEY DEVPKEY_Device_DriverInfPath         = new DEVPROPKEY { fmtid = new Guid("a8b865dd-2e3d-4094-ad97-e593a70c75d6"), pid = 5 };

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool MoveFileExW(string lpExistingFileName, string lpNewFileName, uint dwFlags);

    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
    private static extern uint CM_Locate_DevNodeW(out uint pdnDevInst, string pDeviceID, uint ulFlags);

    [DllImport("cfgmgr32.dll")]
    private static extern uint CM_Get_DevNode_Status(out uint pulStatus, out uint pulProblemNumber, uint dnDevInst, uint ulFlags);

    [DllImport("cfgmgr32.dll")]
    private static extern uint CM_Reenumerate_DevNode(uint dnDevInst, uint ulFlags);

    [DllImport("cfgmgr32.dll")]
    private static extern uint CM_Get_Device_ID_Size(out uint pulLen, uint dnDevInst, uint ulFlags);

    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
    private static extern uint CM_Get_Device_IDW(uint dnDevInst, StringBuilder Buffer, uint BufferLen, uint ulFlags);

    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
    private static extern uint CM_Get_DevNode_PropertyW(
        uint dnDevInst,
        ref DEVPROPKEY PropertyKey,
        out uint PropertyType,
        byte[] PropertyBuffer,
        ref uint PropertyBufferSize,
        uint ulFlags);

    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool SetupGetInfDriverStoreLocationW(
        string FileName, IntPtr AlternatePlatformInfo, string LocaleName,
        StringBuilder ReturnBuffer, uint ReturnBufferSize, out uint RequiredSize);

    [DllImport("newdev.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool UpdateDriverForPlugAndPlayDevicesW(
        IntPtr hwndParent, string HardwareId, string FullInfPath,
        uint InstallFlags, [MarshalAs(UnmanagedType.Bool)] out bool bRebootRequired);

    private static string GetCanonicalDeviceId(uint devInst, string fallback)
    {
        uint charLen = 0;
        uint cr = CM_Get_Device_ID_Size(out charLen, devInst, 0);
        uint cap = (cr == CR_SUCCESS && charLen > 0u && charLen < 4096u) ? (charLen + 1u) : 512u;
        StringBuilder sb = new StringBuilder((int)cap);
        if (CM_Get_Device_IDW(devInst, sb, cap, 0) == CR_SUCCESS && sb.Length > 0)
        {
            return sb.ToString();
        }
        return string.IsNullOrEmpty(fallback) ? string.Empty : fallback;
    }

    private static string GetDevNodeStringProperty(uint devInst, DEVPROPKEY key, byte[] scratch)
    {
        uint propType = 0;
        byte[] buf = scratch ?? new byte[1024];
        uint cb = (uint)buf.Length;
        uint cr = CM_Get_DevNode_PropertyW(devInst, ref key, out propType, buf, ref cb, 0);
        if (cr == CR_BUFFER_SMALL && propType == DEVPROP_TYPE_STRING && cb >= 2u && cb <= 65536u)
        {
            buf = new byte[cb];
            cr = CM_Get_DevNode_PropertyW(devInst, ref key, out propType, buf, ref cb, 0);
            if (cr == CR_BUFFER_SMALL && propType == DEVPROP_TYPE_STRING && cb >= 2u && cb <= 65536u)
            {
                buf = new byte[cb];
                cr = CM_Get_DevNode_PropertyW(devInst, ref key, out propType, buf, ref cb, 0);
            }
        }
        if (cr != CR_SUCCESS || propType != DEVPROP_TYPE_STRING || cb < 2u)
        {
            return string.Empty;
        }
        int byteLen = (int)cb;
        if (byteLen > buf.Length) { byteLen = buf.Length; }
        byteLen &= ~1;
        if (byteLen < 2) { return string.Empty; }
        string s = Encoding.Unicode.GetString(buf, 0, byteLen);
        int nul = s.IndexOf('\0');
        return (nul >= 0) ? s.Substring(0, nul) : s;
    }

    public static int GetProblemCode(string instanceId)
    {
        if (string.IsNullOrEmpty(instanceId)) return -1;
        uint devInst = 0;
        if (CM_Locate_DevNodeW(out devInst, instanceId, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) return -2;
        uint status = 0, prob = 0;
        if (CM_Get_DevNode_Status(out status, out prob, devInst, 0) != CR_SUCCESS) return -3;
        if ((status & DN_HAS_PROBLEM) != 0) return (int)prob;
        if ((status & DN_PRIVATE_PROBLEM) != 0) return -4;
        return 0;
    }

    public static string GetDeviceService(string instanceId)
    {
        if (string.IsNullOrEmpty(instanceId)) return string.Empty;
        uint devInst = 0;
        if (CM_Locate_DevNodeW(out devInst, instanceId, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) return string.Empty;
        return GetDevNodeStringProperty(devInst, DEVPKEY_Device_Service, null).Trim();
    }

    private static NuddcPnpDeviceInfo QueryDeviceInternal(string instanceId, bool presentOnly, byte[] scratch)
    {
        if (string.IsNullOrEmpty(instanceId)) return null;
        uint devInst = 0;
        bool isPresent = (CM_Locate_DevNodeW(out devInst, instanceId, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS);
        if (!isPresent)
        {
            if (presentOnly) return null;
            if (CM_Locate_DevNodeW(out devInst, instanceId, CM_LOCATE_DEVNODE_PHANTOM) != CR_SUCCESS)
            {
                return null;
            }
        }
        uint status = 0, prob = 0;
        bool hasStatus = isPresent && (CM_Get_DevNode_Status(out status, out prob, devInst, 0) == CR_SUCCESS);
        string statusStr;
        int problemCode;
        bool isStarted = false;
        bool needRestart = false;
        if (!isPresent)
        {
            statusStr = "Unknown";
            problemCode = CM_PROB_PHANTOM;
        }
        else if (!hasStatus)
        {
            statusStr = "Unknown";
            problemCode = -3;
        }
        else
        {
            isStarted = ((status & DN_STARTED) != 0);
            needRestart = ((status & DN_NEED_RESTART) != 0) ||
                          (((status & DN_HAS_PROBLEM) != 0) && (prob == CM_PROB_NEED_RESTART));
            if ((status & DN_HAS_PROBLEM) != 0)
            {
                statusStr = "Error";
                problemCode = (int)prob;
            }
            else if ((status & DN_PRIVATE_PROBLEM) != 0)
            {
                statusStr = "Error";
                problemCode = -4;
            }
            else
            {
                statusStr = "OK";
                problemCode = 0;
            }
        }
        string canonicalId = GetCanonicalDeviceId(devInst, instanceId);
        string devDesc = GetDevNodeStringProperty(devInst, DEVPKEY_Device_DeviceDesc, scratch);
        string friendly = GetDevNodeStringProperty(devInst, DEVPKEY_Device_FriendlyName, scratch);
        if (string.IsNullOrEmpty(friendly)) { friendly = devDesc; }
        return new NuddcPnpDeviceInfo
        {
            InstanceId = canonicalId,
            Present = isPresent,
            Status = statusStr,
            ProblemCode = problemCode,
            IsStarted = isStarted,
            NeedRestart = needRestart,
            DevNodeStatus = hasStatus ? status : 0u,
            Service = GetDevNodeStringProperty(devInst, DEVPKEY_Device_Service, scratch).Trim(),
            Class = GetDevNodeStringProperty(devInst, DEVPKEY_Device_Class, scratch),
            FriendlyName = friendly,
            DeviceDesc = devDesc,
            Manufacturer = GetDevNodeStringProperty(devInst, DEVPKEY_Device_Manufacturer, scratch),
            BusReportedDeviceDesc = GetDevNodeStringProperty(devInst, DEVPKEY_Device_BusReportedDeviceDesc, scratch),
            DriverInfPath = GetDevNodeStringProperty(devInst, DEVPKEY_Device_DriverInfPath, scratch)
        };
    }

    public static NuddcPnpDeviceInfo QueryDevice(string instanceId, bool presentOnly)
    {
        return QueryDeviceInternal(instanceId, presentOnly, new byte[1024]);
    }

    public static NuddcPnpDeviceInfo QueryPresentDevice(string instanceId)
    {
        return QueryDeviceInternal(instanceId, true, new byte[1024]);
    }

    public static NuddcPnpDeviceInfo[] QueryPresentDevices(string enumerator, string hwIdFilter, bool prefixMatch)
    {
        return QueryDevices(enumerator, hwIdFilter, prefixMatch, true);
    }

    private static string ReadInfPathFromClassReg(string instanceId)
    {
        if (string.IsNullOrEmpty(instanceId)) { return string.Empty; }
        try
        {
            string driverKeyRel = null;
            using (RegistryKey instKey = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Enum\" + instanceId, false))
            {
                if (instKey != null)
                {
                    driverKeyRel = instKey.GetValue("Driver") as string;
                }
            }
            if (string.IsNullOrEmpty(driverKeyRel)) { return string.Empty; }
            driverKeyRel = driverKeyRel.Trim().TrimStart('\\');
            if (driverKeyRel.Length == 0 || driverKeyRel.IndexOf("..", StringComparison.Ordinal) >= 0)
            {
                return string.Empty;
            }
            using (RegistryKey classKey = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Control\Class\" + driverKeyRel, false))
            {
                if (classKey != null)
                {
                    string infPath = classKey.GetValue("InfPath") as string;
                    if (!string.IsNullOrEmpty(infPath))
                    {
                        return infPath.Trim();
                    }
                }
            }
        }
        catch (Exception) { }
        return string.Empty;
    }

    private static NuddcPnpDeviceInfo QueryDisconnectedDeviceInternal(string instanceId, byte[] scratch)
    {
        if (string.IsNullOrEmpty(instanceId)) return null;
        uint devInst = 0;
        // Strictly reject any present DevNode (NEVER return a present device).
        if (CM_Locate_DevNodeW(out devInst, instanceId, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS)
        {
            return null;
        }
        // Strictly require a real disconnected phantom DevNode in PnP manager.
        if (CM_Locate_DevNodeW(out devInst, instanceId, CM_LOCATE_DEVNODE_PHANTOM) != CR_SUCCESS || devInst == 0)
        {
            return null;
        }
        string canonicalId = GetCanonicalDeviceId(devInst, instanceId);
        string devDesc = GetDevNodeStringProperty(devInst, DEVPKEY_Device_DeviceDesc, scratch);
        string friendly = GetDevNodeStringProperty(devInst, DEVPKEY_Device_FriendlyName, scratch);
        if (string.IsNullOrEmpty(friendly)) { friendly = devDesc; }
        string driverInfPath = GetDevNodeStringProperty(devInst, DEVPKEY_Device_DriverInfPath, scratch).Trim();
        if (string.IsNullOrEmpty(driverInfPath))
        {
            driverInfPath = ReadInfPathFromClassReg(canonicalId);
        }
        return new NuddcPnpDeviceInfo
        {
            InstanceId = canonicalId,
            Present = false,
            Status = "Disconnected",
            ProblemCode = -2,
            IsStarted = false,
            NeedRestart = false,
            DevNodeStatus = 0u,
            Service = GetDevNodeStringProperty(devInst, DEVPKEY_Device_Service, scratch).Trim(),
            Class = GetDevNodeStringProperty(devInst, DEVPKEY_Device_Class, scratch),
            FriendlyName = friendly,
            DeviceDesc = devDesc,
            Manufacturer = GetDevNodeStringProperty(devInst, DEVPKEY_Device_Manufacturer, scratch),
            BusReportedDeviceDesc = GetDevNodeStringProperty(devInst, DEVPKEY_Device_BusReportedDeviceDesc, scratch),
            DriverInfPath = driverInfPath
        };
    }

    public static NuddcPnpDeviceInfo[] QueryDisconnectedDevices(string enumerator, string hwIdFilter, bool prefixMatch)
    {
        List<NuddcPnpDeviceInfo> list = new List<NuddcPnpDeviceInfo>();
        if (string.IsNullOrEmpty(enumerator))
        {
            return list.ToArray();
        }
        HashSet<string> seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        byte[] scratch = new byte[1024];
        try
        {
            using (RegistryKey enumRoot = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Enum\" + enumerator, false))
            {
                if (enumRoot == null) { return list.ToArray(); }
                bool enumerateAll = string.IsNullOrEmpty(hwIdFilter);
                string[] hwKeys = (enumerateAll || prefixMatch) ? enumRoot.GetSubKeyNames() : new string[] { hwIdFilter };
                for (int h = 0; h < hwKeys.Length; h++)
                {
                    string hwName = hwKeys[h];
                    if (!enumerateAll && prefixMatch && !hwName.StartsWith(hwIdFilter, StringComparison.OrdinalIgnoreCase))
                    {
                        continue;
                    }
                    try
                    {
                        using (RegistryKey hwKey = enumRoot.OpenSubKey(hwName, false))
                        {
                            if (hwKey == null) { continue; }
                            string[] instNames = hwKey.GetSubKeyNames();
                            for (int i = 0; i < instNames.Length; i++)
                            {
                                string fullId = enumerator + "\\" + hwName + "\\" + instNames[i];
                                NuddcPnpDeviceInfo info = QueryDisconnectedDeviceInternal(fullId, scratch);
                                if (info != null && seen.Add(info.InstanceId))
                                {
                                    list.Add(info);
                                }
                            }
                        }
                    }
                    catch (Exception) { }
                }
            }
        }
        catch (Exception) { }
        return list.ToArray();
    }

    public static NuddcPnpDeviceInfo[] QueryDevices(string enumerator, string hwIdFilter, bool prefixMatch, bool presentOnly)
    {
        List<NuddcPnpDeviceInfo> list = new List<NuddcPnpDeviceInfo>();
        if (string.IsNullOrEmpty(enumerator))
        {
            return list.ToArray();
        }
        HashSet<string> seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        byte[] scratch = new byte[1024];
        try
        {
            using (RegistryKey enumRoot = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Enum\" + enumerator, false))
            {
                if (enumRoot == null) { return list.ToArray(); }
                bool enumerateAll = string.IsNullOrEmpty(hwIdFilter);
                string[] hwKeys = (enumerateAll || prefixMatch) ? enumRoot.GetSubKeyNames() : new string[] { hwIdFilter };
                for (int h = 0; h < hwKeys.Length; h++)
                {
                    string hwName = hwKeys[h];
                    if (!enumerateAll && prefixMatch && !hwName.StartsWith(hwIdFilter, StringComparison.OrdinalIgnoreCase))
                    {
                        continue;
                    }
                    try
                    {
                        using (RegistryKey hwKey = enumRoot.OpenSubKey(hwName, false))
                        {
                            if (hwKey == null) { continue; }
                            string[] instNames = hwKey.GetSubKeyNames();
                            for (int i = 0; i < instNames.Length; i++)
                            {
                                string fullId = enumerator + "\\" + hwName + "\\" + instNames[i];
                                NuddcPnpDeviceInfo info = QueryDeviceInternal(fullId, presentOnly, scratch);
                                if (info != null && seen.Add(info.InstanceId))
                                {
                                    list.Add(info);
                                }
                            }
                        }
                    }
                    catch (Exception) { }
                }
            }
        }
        catch (Exception) { }
        return list.ToArray();
    }

    public static string GetDriverStoreLocation(string infName)
    {
        if (string.IsNullOrEmpty(infName)) return string.Empty;
        uint req = 0;
        var sb = new StringBuilder(1024);
        if (SetupGetInfDriverStoreLocationW(infName, IntPtr.Zero, null, sb, (uint)sb.Capacity, out req))
            return sb.ToString();
        if (Marshal.GetLastWin32Error() == 122 && req > (uint)sb.Capacity && req <= 32768)
        {
            sb = new StringBuilder((int)req);
            if (SetupGetInfDriverStoreLocationW(infName, IntPtr.Zero, null, sb, (uint)sb.Capacity, out req))
                return sb.ToString();
        }
        return string.Empty;
    }

    public static bool ReenumerateInstance(string instanceId)
    {
        return ReenumerateInstance(instanceId, false);
    }

    public static bool ReenumerateInstance(string instanceId, bool retryInstallation)
    {
        if (string.IsNullOrEmpty(instanceId)) return false;
        uint devInst = 0;
        if (CM_Locate_DevNodeW(out devInst, instanceId, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        {
            return false;
        }
        uint flags = CM_REENUMERATE_SYNCHRONOUS;
        if (retryInstallation)
        {
            flags |= CM_REENUMERATE_RETRY_INSTALLATION;
        }
        return (CM_Reenumerate_DevNode(devInst, flags) == CR_SUCCESS);
    }

    public static int ForceBindHardwareId(string hwId, string fullInfPath, out bool rebootRequired)
    {
        rebootRequired = false;
        bool ok = UpdateDriverForPlugAndPlayDevicesW(IntPtr.Zero, hwId, fullInfPath, INSTALLFLAG_FORCE, out rebootRequired);
        return ok ? 0 : Marshal.GetLastWin32Error();
    }

    public static bool ScheduleDeleteOnReboot(string path)
    {
        if (string.IsNullOrEmpty(path)) return false;
        return MoveFileExW(path, null, MOVEFILE_DELAY_UNTIL_REBOOT);
    }
}
'@
        Add-Type -TypeDefinition $code -Language CSharp -ErrorAction Stop
    }
}

function Get-NuddcDeviceServiceName {
    param($Device)
    if ($null -eq $Device) { return '' }
    $sp = $Device.PSObject.Properties['Service']
    if ($null -ne $sp -and $null -ne $sp.Value) {
        $s = ([string]$sp.Value).Trim()
        if ($s -or ($Device -is [NuddcPnpDeviceInfo])) { return $s }
    }
    $idProp = $Device.PSObject.Properties['InstanceId']
    if ($null -ne $idProp -and $idProp.Value) {
        Ensure-NuddcNativeInterops
        return [NuddcPublicInterop]::GetDeviceService([string]$idProp.Value)
    }
    return ''
}

function Get-NuddcPnpDevices {
    param(
        [Parameter(Mandatory = $true)]
        [ValidateSet('USB', 'NUDDC_ENUM', 'TUSBAUDIO_ENUM', 'SWD\MMDEVAPI', 'AllNuDdc')]
        [string]$Root,
        [string]$HardwareIdFilter = '',
        [switch]$PrefixMatch,
        [switch]$PresentOnly
    )
    Ensure-NuddcNativeInterops
    $po = $PresentOnly.IsPresent
    if ($Root -eq 'SWD\MMDEVAPI') {
        $allSwd = [NuddcPublicInterop]::QueryDevices('SWD', 'MMDEVAPI', $false, $po)
        if ([string]::IsNullOrEmpty($HardwareIdFilter)) { return $allSwd }
        $filtered = New-Object System.Collections.Generic.List[object]
        foreach ($d in $allSwd) {
            if ($null -eq $d -or [string]::IsNullOrEmpty($d.InstanceId)) { continue }
            $matched = if ($PrefixMatch.IsPresent) {
                $d.InstanceId.StartsWith($HardwareIdFilter, [System.StringComparison]::OrdinalIgnoreCase)
            } else {
                $d.InstanceId.Equals($HardwareIdFilter, [System.StringComparison]::OrdinalIgnoreCase)
            }
            if ($matched) { $filtered.Add($d) }
        }
        return $filtered.ToArray()
    }
    if ($Root -eq 'AllNuDdc') {
        $combined = New-Object System.Collections.Generic.List[object]
        $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
        foreach ($item in [NuddcPublicInterop]::QueryDevices('USB', 'VID_20B1&PID_3066', $true, $po)) {
            if ($null -ne $item -and $seen.Add($item.InstanceId)) { $combined.Add($item) }
        }
        foreach ($item in [NuddcPublicInterop]::QueryDevices('NUDDC_ENUM', 'VID_20B1&PID_3066', $true, $po)) {
            if ($null -ne $item -and $seen.Add($item.InstanceId)) { $combined.Add($item) }
        }
        foreach ($item in [NuddcPublicInterop]::QueryDevices('TUSBAUDIO_ENUM', '', $false, $po)) {
            if ($null -ne $item -and $seen.Add($item.InstanceId)) { $combined.Add($item) }
        }
        return $combined.ToArray()
    }
    return [NuddcPublicInterop]::QueryDevices($Root, $HardwareIdFilter, $PrefixMatch.IsPresent, $po)
}

function Get-NuddcPresentTargetDevices {
    return (Get-NuddcPnpDevices -Root 'USB' -HardwareIdFilter 'VID_20B1&PID_3066' -PresentOnly)
}

function Get-NuddcPresentKsChildDevices {
    return (Get-NuddcPnpDevices -Root 'NUDDC_ENUM' -HardwareIdFilter 'VID_20B1&PID_3066&KS' -PrefixMatch -PresentOnly)
}

function Assert-NuddcTargetDeviceSafety {
    <#
    .SYNOPSIS
        Prevents accidental binding to non-NU-DDC USB devices sharing XMOS reference ID
        VID_20B1&PID_3066 (such as Topping D30 or SMSL DACs).
    #>
    param(
        [Parameter(Mandatory = $true)]$UsbDevices,
        [switch]$ForceDeviceMatch
    )
    Ensure-NuddcNativeInterops
    foreach ($d in @($UsbDevices)) {
        if ($null -eq $d) { continue }
        $instId   = if ($d.PSObject.Properties['InstanceId'] -and $d.InstanceId) { [string]$d.InstanceId } else { '' }
        $friendly = if ($d.PSObject.Properties['FriendlyName'] -and $d.FriendlyName) { [string]$d.FriendlyName } else { '' }
        $busDesc  = if ($d.PSObject.Properties['BusReportedDeviceDesc'] -and $d.BusReportedDeviceDesc) { [string]$d.BusReportedDeviceDesc } else { '' }
        $mfg      = if ($d.PSObject.Properties['Manufacturer'] -and $d.Manufacturer) { [string]$d.Manufacturer } else { '' }
        $devDesc  = if ($d.PSObject.Properties['DeviceDesc'] -and $d.DeviceDesc) { [string]$d.DeviceDesc } else { '' }

        if ($instId -and (-not $busDesc -or -not $mfg -or -not $devDesc)) {
            $live = [NuddcPublicInterop]::QueryPresentDevice($instId)
            if ($null -ne $live) {
                if (-not $busDesc -and $live.BusReportedDeviceDesc) { $busDesc = [string]$live.BusReportedDeviceDesc }
                if (-not $mfg -and $live.Manufacturer) { $mfg = [string]$live.Manufacturer }
                if (-not $devDesc -and $live.DeviceDesc) { $devDesc = [string]$live.DeviceDesc }
                if (-not $friendly -and $live.FriendlyName) { $friendly = [string]$live.FriendlyName }
            }
        }

        $combined = ("$friendly $devDesc $busDesc $mfg").Trim()
        Write-Host ("Detected VID_20B1&PID_3066 device: Friendly='{0}' | DevDesc='{1}' | BusDesc='{2}' | Mfg='{3}' | Instance='{4}'" -f $friendly, $devDesc, $busDesc, $mfg, $instId) -ForegroundColor Cyan

        foreach ($kw in $script:NuddcKnownForeignKeywords) {
            $pattern = '(?i)(?<![A-Za-z0-9])' + [regex]::Escape($kw) + '(?![A-Za-z0-9])'
            if ($combined -match $pattern) {
                if (-not $ForceDeviceMatch) {
                    throw ("SAFETY BLOCK: Connected USB\VID_20B1&PID_3066 device appears to be a non-NU-DDC product ('{0}' / '{1}' / '{2}', matched '{3}'). This unofficial driver is ONLY for WATERFALL NU-DDC. Pass -ForceDeviceMatch only if you are certain." -f $friendly, $devDesc, $busDesc, $kw)
                }
                Write-Warning ("-ForceDeviceMatch specified; proceeding despite foreign device keyword '{0}'." -f $kw)
            }
        }
    }
}

function Resolve-NuddcPublicPackageDir {
    param(
        [Parameter(Mandatory = $true)][string]$PublicRoot,
        [Parameter(Mandatory = $true)][ValidateSet('Hybrid', 'Direct')][string]$Edition
    )
    $relDir = if ($Edition -eq 'Hybrid') { 'drivers\hybrid' } else { 'drivers\direct' }
    $pkgDir = Join-Path $PublicRoot $relDir
    if (Test-Path -LiteralPath $pkgDir -PathType Container) { return $pkgDir }
    throw ("Driver package directory for Edition '{0}' not found under '{1}'." -f $Edition, $PublicRoot)
}

function Get-NuddcTrackedCertThumbprints {
    param([Parameter(Mandatory = $true)][string]$RecordPath)
    $list = New-Object System.Collections.Generic.List[string]
    if (-not (Test-Path -LiteralPath $RecordPath -PathType Leaf)) {
        return ,$list
    }
    $rec = (Get-Content -LiteralPath $RecordPath -Raw) | ConvertFrom-Json
    if ($null -ne $rec) {
        if ($rec.PSObject.Properties['Thumbprints'] -and $null -ne $rec.Thumbprints) {
            foreach ($tp in @($rec.Thumbprints)) {
                $tStr = if ($null -ne $tp) { ([string]$tp).Trim().ToUpperInvariant() } else { '' }
                if ($tStr -match '^[0-9A-F]{40}$' -and -not $list.Contains($tStr)) { $list.Add($tStr) }
            }
        }
        if ($rec.PSObject.Properties['Thumbprint'] -and $rec.Thumbprint) {
            $tStr = ([string]$rec.Thumbprint).Trim().ToUpperInvariant()
            if ($tStr -match '^[0-9A-F]{40}$' -and -not $list.Contains($tStr)) { $list.Add($tStr) }
        }
    }
    return ,$list
}

function Import-NuddcPublicTestCertificateIfPresent {
    <#
    .SYNOPSIS
        Imports the bundled public-key-only test certificate (cert\nuddc_public_test.cer)
        into LocalMachine\Root and LocalMachine\TrustedPublisher if not already trusted,
        recording its thumbprint in C:\ProgramData\NUDDC_Unofficial\installed_cert.json
        so uninstall.ps1 can cleanly remove it later.
    #>
    param([Parameter(Mandatory = $true)][string]$PublicRoot)

    $cerPath = Join-Path $PublicRoot 'cert\nuddc_public_test.cer'
    if (-not (Test-Path -LiteralPath $cerPath -PathType Leaf)) {
        Write-Host '[INFO] No bundled public test .cer found; assuming driver package is already trusted.' -ForegroundColor DarkGray
        return ''
    }

    $certObj = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($cerPath)
    $normThumb = ''
    $subj      = ''
    try {
        $normThumb = ([string]$certObj.Thumbprint).Trim().ToUpperInvariant()
        $subj      = [string]$certObj.Subject

        $inRoot = Test-Path -LiteralPath ("Cert:\LocalMachine\Root\{0}" -f $normThumb)
        $inPub  = Test-Path -LiteralPath ("Cert:\LocalMachine\TrustedPublisher\{0}" -f $normThumb)

        $addedRoot = $false
        $addedPub  = $false
        if (-not $inRoot) {
            $rootStore = New-Object System.Security.Cryptography.X509Certificates.X509Store(
                [System.Security.Cryptography.X509Certificates.StoreName]::Root,
                [System.Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine)
            $rootStore.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
            try { $rootStore.Add($certObj) } finally { $rootStore.Close() }
            $addedRoot = $true
            Write-Host ("[OK] Imported public test cert into LocalMachine\Root: {0} ({1})" -f $subj, $normThumb) -ForegroundColor Green
        }
        if (-not $inPub) {
            $pubStore = New-Object System.Security.Cryptography.X509Certificates.X509Store(
                [System.Security.Cryptography.X509Certificates.StoreName]::TrustedPublisher,
                [System.Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine)
            $pubStore.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
            try { $pubStore.Add($certObj) } finally { $pubStore.Close() }
            $addedPub = $true
            Write-Host ("[OK] Imported public test cert into LocalMachine\TrustedPublisher: {0} ({1})" -f $subj, $normThumb) -ForegroundColor Green
        }
        if (-not $addedRoot -and -not $addedPub) {
            Write-Host ("[SKIP] Public test certificate already trusted: {0} ({1})" -f $subj, $normThumb) -ForegroundColor DarkGray
        }
    } finally {
        $certObj.Dispose()
    }

    [void][System.IO.Directory]::CreateDirectory($script:NuddcProgramDataDir)
    $certRecordPath = Join-Path $script:NuddcProgramDataDir 'installed_cert.json'
    $trackedList = New-Object System.Collections.Generic.List[string]
    if (Test-Path -LiteralPath $certRecordPath -PathType Leaf) {
        try {
            $trackedList = Get-NuddcTrackedCertThumbprints -RecordPath $certRecordPath
        } catch {}
    }
    if ($normThumb -and -not $trackedList.Contains($normThumb)) {
        $trackedList.Add($normThumb)
    }
    $rec = [ordered]@{
        Subject      = $subj
        Thumbprint   = $normThumb
        Thumbprints  = @($trackedList.ToArray())
        InstalledUtc = (Get-Date).ToUniversalTime().ToString('o')
    }
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($certRecordPath, ($rec | ConvertTo-Json -Depth 3) + [Environment]::NewLine, $utf8NoBom)
    return $normThumb
}

function Assert-NuddcPublicPackageFilesPresent {
    param(
        [Parameter(Mandatory = $true)][string[]]$RequiredFiles
    )
    foreach ($f in $RequiredFiles) {
        if (-not (Test-Path -LiteralPath $f -PathType Leaf)) {
            throw ("Required package file missing: {0}" -f $f)
        }
    }
}

function Assert-NuddcPublicPackageSigned {
    param(
        [Parameter(Mandatory = $true)][string[]]$RequiredFiles,
        [Parameter(Mandatory = $true)][string[]]$SignedFiles
    )
    Assert-NuddcPublicPackageFilesPresent -RequiredFiles $RequiredFiles
    foreach ($sf in $SignedFiles) {
        $sig = Get-AuthenticodeSignature -LiteralPath $sf
        if ($null -eq $sig -or $sig.Status -ne 'Valid') {
            $st = if ($null -ne $sig) { [string]$sig.Status } else { 'Unknown' }
            $sm = if ($null -ne $sig -and $sig.StatusMessage) { "; $($sig.StatusMessage)" } else { '' }
            throw ("Signature validation failed for '{0}' (Status={1}{2}). Ensure public test certificate is imported and trusted." -f (Split-Path -Leaf $sf), $st, $sm)
        }
    }
    Write-Host ("[OK] Authenticode signature preflight PASSED ({0} signed file(s))." -f $SignedFiles.Count) -ForegroundColor Green
}

function Get-NuddcPublishedOemInfs {
    Ensure-NuddcNativeInterops
    $items = New-Object System.Collections.Generic.List[object]
    $winInfDir = Join-Path $env:SystemRoot 'inf'
    Get-ChildItem -LiteralPath $winInfDir -Filter 'oem*.inf' -File -ErrorAction SilentlyContinue | ForEach-Object {
        $dsPath = [NuddcPublicInterop]::GetDriverStoreLocation($_.Name)
        if ($dsPath) {
            $items.Add([PSCustomObject]@{
                OemInf         = $_.Name.ToLowerInvariant()
                OriginalInf    = (Split-Path -Leaf $dsPath).ToLowerInvariant()
                DriverStoreInf = $dsPath
                DriverStoreDir = (Split-Path -Parent $dsPath)
            })
        }
    }
    return $items.ToArray()
}

function Resolve-NuddcPublicFullPath {
    <#
    .SYNOPSIS
        Resolves a filesystem path (including relative paths and paths with [ ] brackets)
        against PowerShell's current FileSystem location rather than .NET's process CWD.
    #>
    param(
        [AllowEmptyString()][string]$Path = ''
    )
    if ([string]::IsNullOrWhiteSpace($Path)) { return '' }
    $trimmed = $Path.Trim()
    if (($trimmed -match '^[A-Za-z]:[\\/]') -or $trimmed.StartsWith('\\')) {
        return [System.IO.Path]::GetFullPath($trimmed)
    }
    $psCwd = (Get-Location -PSProvider FileSystem).ProviderPath
    if ($trimmed.StartsWith('\') -or $trimmed.StartsWith('/')) {
        $driveRoot = [System.IO.Path]::GetPathRoot($psCwd)
        if (-not [string]::IsNullOrEmpty($driveRoot)) {
            return [System.IO.Path]::GetFullPath((Join-Path $driveRoot $trimmed.TrimStart('\', '/')))
        }
    }
    return [System.IO.Path]::GetFullPath((Join-Path $psCwd $trimmed))
}

function Get-NuddcPublicFileSha256 {
    <#
    .SYNOPSIS
        Computes uppercase 64-hex SHA-256 using FileShare.ReadWrite | FileShare.Delete
        and a FIPS-compliant SHA-256 provider so kernel-mapped DriverStore .sys binaries
        and FIPS-enabled Windows hosts never fail.
    #>
    param(
        [Parameter(Mandatory = $true)][string]$Path
    )
    $fullPath = Resolve-NuddcPublicFullPath -Path $Path
    if ([string]::IsNullOrWhiteSpace($fullPath) -or -not [System.IO.File]::Exists($fullPath)) {
        throw ("File not found for SHA-256 calculation: {0}" -f $Path)
    }
    $share = [System.IO.FileShare]::ReadWrite -bor [System.IO.FileShare]::Delete
    $fs = [System.IO.File]::Open($fullPath, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, $share)
    try {
        $sha = $null
        try {
            $sha = New-Object System.Security.Cryptography.SHA256Cng
        } catch {
            $sha = New-Object System.Security.Cryptography.SHA256CryptoServiceProvider
        }
        try {
            $hashBytes = $sha.ComputeHash($fs)
            return ([System.BitConverter]::ToString($hashBytes) -replace '-', '').ToUpperInvariant()
        } finally {
            $sha.Dispose()
        }
    } finally {
        $fs.Dispose()
    }
}

function Get-NuddcPublicPairedSysNameForInf {
    param(
        [AllowEmptyString()][string]$InfName = ''
    )
    if ([string]::IsNullOrWhiteSpace($InfName)) { return '' }
    $leaf = (Split-Path -Leaf $InfName.Trim()).ToLowerInvariant()
    if (@($script:NuddcCustomChildInfNames) -contains $leaf) {
        return $script:NuddcKsSysName
    }
    if (@($script:NuddcCustomParentInfNames) -contains $leaf) {
        return $script:NuddcParentSysName
    }
    return ''
}

function Get-NuddcPublicDriverStorePackageInfo {
    <#
    .SYNOPSIS
        Resolves a published oem*.inf (or DriverInfPath) to its DriverStore folder,
        original INF filename, .inf SHA-256, and paired .sys SHA-256 (WMI-free).
    #>
    param(
        [AllowEmptyString()][string]$OemInf = '',
        [string]$ExpectedSysFileName = ''
    )
    if ([string]::IsNullOrWhiteSpace($OemInf)) { return $null }
    Ensure-NuddcNativeInterops

    $trimmed = $OemInf.Trim()
    $oemLeaf = (Split-Path -Leaf $trimmed).ToLowerInvariant()
    if ([string]::IsNullOrWhiteSpace($oemLeaf)) { return $null }

    $dsInfPath = [NuddcPublicInterop]::GetDriverStoreLocation($oemLeaf)
    if ([string]::IsNullOrWhiteSpace($dsInfPath) -and ($trimmed -ine $oemLeaf) -and (Test-Path -LiteralPath $trimmed -PathType Leaf)) {
        $dsInfPath = [NuddcPublicInterop]::GetDriverStoreLocation($trimmed)
    }
    if ([string]::IsNullOrWhiteSpace($dsInfPath) -or -not (Test-Path -LiteralPath $dsInfPath -PathType Leaf)) {
        return $null
    }

    $dsDir   = Split-Path -Parent $dsInfPath
    $origInf = (Split-Path -Leaf $dsInfPath).ToLowerInvariant()
    $infSha  = ''
    try {
        $infSha = Get-NuddcPublicFileSha256 -Path $dsInfPath
    } catch {
        $infSha = ''
    }

    $sysName = if (-not [string]::IsNullOrWhiteSpace($ExpectedSysFileName)) {
        (Split-Path -Leaf $ExpectedSysFileName.Trim()).ToLowerInvariant()
    } else {
        Get-NuddcPublicPairedSysNameForInf -InfName $origInf
    }

    $sysPath   = ''
    $sysExists = $false
    $sysSha    = ''
    if (-not [string]::IsNullOrWhiteSpace($sysName)) {
        $candSys = Join-Path $dsDir $sysName
        if (Test-Path -LiteralPath $candSys -PathType Leaf) {
            $sysPath   = $candSys
            $sysExists = $true
            try {
                $sysSha = Get-NuddcPublicFileSha256 -Path $candSys
            } catch {
                $sysSha = ''
            }
        }
    }

    return [PSCustomObject]@{
        OemInf         = $oemLeaf
        OriginalInf    = $origInf
        DriverStoreDir = $dsDir
        DriverStoreInf = $dsInfPath
        InfSha256      = $infSha
        SysFileName    = $sysName
        DriverStoreSys = $sysPath
        SysExists      = $sysExists
        SysSha256      = $sysSha
        IsCustomChild  = (@($script:NuddcCustomChildInfNames) -contains $origInf)
        IsCustomParent = (@($script:NuddcCustomParentInfNames) -contains $origInf)
    }
}

function Write-NuddcPublicPackageSha256Summary {
    <#
    .SYNOPSIS
        Computes and logs SHA-256 digests of the signed package .inf and .sys files
        about to be staged/installed.
    #>
    param(
        [Parameter(Mandatory = $true)][ValidateSet('Hybrid', 'Direct')][string]$Edition,
        [Parameter(Mandatory = $true)][string]$PkgDir
    )
    $parentInfName = if ($Edition -eq 'Hybrid') { 'nuddc_hybrid.inf' } else { 'nuddc_direct.inf' }
    $parentInfPath = Join-Path $PkgDir $parentInfName
    $parentSysPath = Join-Path $PkgDir $script:NuddcParentSysName
    $parentInfSha  = Get-NuddcPublicFileSha256 -Path $parentInfPath
    $parentSysSha  = Get-NuddcPublicFileSha256 -Path $parentSysPath

    Write-Host ("[SHA256] Signed package ({0}):" -f $Edition) -ForegroundColor Cyan
    Write-Host ("  {0,-18} = {1}" -f $parentInfName, $parentInfSha) -ForegroundColor DarkGray
    Write-Host ("  {0,-18} = {1}" -f $script:NuddcParentSysName, $parentSysSha) -ForegroundColor DarkGray

    $ksInfPath = ''
    $ksInfSha  = ''
    $ksSysPath = ''
    $ksSysSha  = ''
    if ($Edition -eq 'Hybrid') {
        $ksInfPath = Join-Path $PkgDir 'nuddc_ks.inf'
        $ksSysPath = Join-Path $PkgDir $script:NuddcKsSysName
        $ksInfSha  = Get-NuddcPublicFileSha256 -Path $ksInfPath
        $ksSysSha  = Get-NuddcPublicFileSha256 -Path $ksSysPath
        Write-Host ("  {0,-18} = {1}" -f 'nuddc_ks.inf', $ksInfSha) -ForegroundColor DarkGray
        Write-Host ("  {0,-18} = {1}" -f $script:NuddcKsSysName, $ksSysSha) -ForegroundColor DarkGray
    }

    return [PSCustomObject]@{
        Edition         = $Edition
        PkgDir          = $PkgDir
        ParentInfName   = $parentInfName
        ParentInfPath   = $parentInfPath
        ParentInfSha256 = $parentInfSha
        ParentSysPath   = $parentSysPath
        ParentSysSha256 = $parentSysSha
        KsInfPath       = $ksInfPath
        KsInfSha256     = $ksInfSha
        KsSysPath       = $ksSysPath
        KsSysSha256     = $ksSysSha
    }
}

function Get-NuddcPublicBoundCustomOemInfSet {
    <#
    .SYNOPSIS
        Returns the set of published custom oem*.inf names currently bound to LIVE
        (Present) NU-DDC parent and KS child devices (WMI-free).
    #>
    param(
        [object[]]$ParentDevices = $null,
        [object[]]$KsChildDevices = $null
    )
    $allSet    = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    $parentSet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    $childSet  = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)

    $liveParents = if ($PSBoundParameters.ContainsKey('ParentDevices')) {
        if ($null -eq $ParentDevices) { @() } else { @($ParentDevices | Where-Object { $null -ne $_ }) }
    } else {
        @(Get-NuddcPresentTargetDevices | Where-Object { $null -ne $_ })
    }

    $liveKids = if ($PSBoundParameters.ContainsKey('KsChildDevices')) {
        if ($null -eq $KsChildDevices) { @() } else { @($KsChildDevices | Where-Object { $null -ne $_ }) }
    } else {
        @(Get-NuddcPresentKsChildDevices | Where-Object { $null -ne $_ })
    }

    $liveParentCount = 0
    foreach ($p in @($liveParents)) {
        if ($p.PSObject.Properties['Present'] -and (-not [bool]$p.Present)) { continue }
        $liveParentCount++
        $rawInf = if ($p.PSObject.Properties['DriverInfPath'] -and $p.DriverInfPath) { ([string]$p.DriverInfPath).Trim() } else { '' }
        if ([string]::IsNullOrWhiteSpace($rawInf)) { continue }
        $leaf = (Split-Path -Leaf $rawInf).ToLowerInvariant()
        if ($leaf -notmatch '^oem\d+\.inf$') { continue }
        $svc = (Get-NuddcDeviceServiceName -Device $p)
        $isCustom = $false
        $pkg = Get-NuddcPublicDriverStorePackageInfo -OemInf $leaf
        if ($null -ne $pkg) {
            if ($pkg.IsCustomParent -or $pkg.IsCustomChild) { $isCustom = $true }
        } elseif ($svc -ieq $script:NuddcServiceName) {
            $isCustom = $true
        }
        if ($isCustom) {
            [void]$parentSet.Add($leaf)
            [void]$allSet.Add($leaf)
        }
    }

    $liveKsCount = 0
    $liveKsWithUnknownInf = $false
    foreach ($k in @($liveKids)) {
        if ($k.PSObject.Properties['Present'] -and (-not [bool]$k.Present)) { continue }
        $liveKsCount++
        $rawInf = if ($k.PSObject.Properties['DriverInfPath'] -and $k.DriverInfPath) { ([string]$k.DriverInfPath).Trim() } else { '' }
        if ([string]::IsNullOrWhiteSpace($rawInf)) {
            $liveKsWithUnknownInf = $true
            continue
        }
        $leaf = (Split-Path -Leaf $rawInf).ToLowerInvariant()
        if ($leaf -notmatch '^oem\d+\.inf$') {
            $kSvc = (Get-NuddcDeviceServiceName -Device $k)
            if ($kSvc -ieq $script:NuddcKsServiceName) { $liveKsWithUnknownInf = $true }
            continue
        }
        $isCustomKs = $false
        $pkg = Get-NuddcPublicDriverStorePackageInfo -OemInf $leaf
        if ($null -ne $pkg) {
            if ($pkg.IsCustomChild -or $pkg.IsCustomParent) { $isCustomKs = $true }
        } else {
            # Fail-safe: any oem*.inf bound to a live NUDDC_ENUM KS child must never be deleted.
            $isCustomKs = $true
        }
        if ($isCustomKs) {
            [void]$childSet.Add($leaf)
            [void]$allSet.Add($leaf)
        }
    }

    $allArr    = @($allSet | Sort-Object)
    $parentArr = @($parentSet | Sort-Object)
    $childArr  = @($childSet | Sort-Object)

    return [PSCustomObject]@{
        AllOemInfs                   = [string[]]$allArr
        ParentOemInfs                = [string[]]$parentArr
        ChildOemInfs                 = [string[]]$childArr
        OemSet                       = $allSet
        ParentOemSet                 = $parentSet
        ChildOemSet                  = $childSet
        LiveParentCount              = $liveParentCount
        LiveKsChildCount             = $liveKsCount
        HasLiveKsChildWithUnknownInf = $liveKsWithUnknownInf
    }
}

function Wait-NuddcPublicKsChildAbsent {
    <#
    .SYNOPSIS
        Polls cfgmgr32 (WMI-free) until NUDDC_ENUM\VID_20B1&PID_3066&KS child PDO(s)
        are absent, optionally also requiring all present parent devices to be detached
        from nuddc_drv.
    #>
    param(
        [int]$TimeoutSeconds = 6,
        [int]$PollIntervalMs = 250,
        [switch]$RequireParentOffNuddcDrv
    )
    if ($TimeoutSeconds -lt 0) { $TimeoutSeconds = 0 }
    if ($PollIntervalMs -lt 50) { $PollIntervalMs = 50 }

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $satisfied = $false
    $ksAbsent = $false
    $parentOff = $false
    $kids = @()
    $parentsOnNuddc = New-Object System.Collections.Generic.List[string]

    while ($true) {
        $kids = @(Get-NuddcPresentKsChildDevices | Where-Object { $null -ne $_ })
        $ksAbsent = ($kids.Count -eq 0)

        $parents = @(Get-NuddcPresentTargetDevices | Where-Object { $null -ne $_ })
        $parentsOnNuddc = New-Object System.Collections.Generic.List[string]
        foreach ($p in @($parents)) {
            $svc = (Get-NuddcDeviceServiceName -Device $p)
            if ($svc -ieq $script:NuddcServiceName) {
                $parentsOnNuddc.Add([string]$p.InstanceId)
            }
        }
        $parentOff = ($parentsOnNuddc.Count -eq 0)

        $satisfied = if ($RequireParentOffNuddcDrv.IsPresent) {
            ($ksAbsent -and $parentOff)
        } else {
            $ksAbsent
        }
        if ($satisfied) { break }
        if ($sw.Elapsed.TotalSeconds -ge $TimeoutSeconds) { break }
        Start-Sleep -Milliseconds $PollIntervalMs
    }
    $sw.Stop()

    return [PSCustomObject]@{
        Satisfied              = $satisfied
        KsChildAbsent          = $ksAbsent
        ParentOffNuddcDrv      = $parentOff
        RemainingKsChildCount  = @($kids).Count
        RemainingKsChildIds    = @($kids | ForEach-Object { [string]$_.InstanceId })
        ParentsOnNuddcDrvCount = $parentsOnNuddc.Count
        ParentsOnNuddcDrvIds   = @($parentsOnNuddc.ToArray())
        ElapsedMs              = [int]$sw.ElapsedMilliseconds
    }
}

function Remove-NuddcPublicPublishedCustomInfsOrdered {
    <#
    .SYNOPSIS
        Zero-Zombie safe custom INF deletion helper.
        INVARIANT 1: NEVER passes /uninstall to pnputil /delete-driver for nuddc_ks.inf!
                     nuddc_ks.inf ALWAYS uses /delete-driver <oem> /force only.
        INVARIANT 2: Refuses to delete any nuddc_ks.inf currently bound to a live
                     NUDDC_ENUM\VID_20B1&PID_3066&KS child device.
        INVARIANT 3: Only touches NU-DDC custom INFs; never deletes third-party OEM INFs.
    #>
    param(
        [ValidateSet('ParentOnly', 'ChildOnly', 'ParentThenChild', 'ChildThenParent')]
        [string]$Scope = 'ParentThenChild',
        [string[]]$TargetOriginalInfs = @(),
        [string[]]$ExcludeOemInfs = @(),
        [switch]$UninstallParentDevices,
        [switch]$AllowDeleteBoundParent
    )
    $rebootRequired = $false
    $removed   = New-Object System.Collections.Generic.List[string]
    $skipExcl  = New-Object System.Collections.Generic.List[string]
    $skipBound = New-Object System.Collections.Generic.List[string]
    $failed    = New-Object System.Collections.Generic.List[string]

    $excludeSet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($ex in @($ExcludeOemInfs)) {
        if (-not [string]::IsNullOrWhiteSpace($ex)) {
            $leafEx = (Split-Path -Leaf $ex.Trim()).ToLowerInvariant()
            if ($leafEx) { [void]$excludeSet.Add($leafEx) }
        }
    }

    $orderedScope = switch ($Scope) {
        'ParentOnly'      { @($script:NuddcCustomParentInfNames) }
        'ChildOnly'       { @($script:NuddcCustomChildInfNames) }
        'ChildThenParent' { @($script:NuddcCustomChildInfNames) + @($script:NuddcCustomParentInfNames) }
        default           { @($script:NuddcCustomParentInfNames) + @($script:NuddcCustomChildInfNames) }
    }

    $targetList = New-Object System.Collections.Generic.List[string]
    if (@($TargetOriginalInfs).Count -gt 0) {
        $reqSet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
        foreach ($ti in @($TargetOriginalInfs)) {
            if (-not [string]::IsNullOrWhiteSpace($ti)) {
                [void]$reqSet.Add((Split-Path -Leaf $ti.Trim()).ToLowerInvariant())
            }
        }
        foreach ($allowed in @($orderedScope)) {
            if ($reqSet.Contains($allowed)) { $targetList.Add($allowed) }
        }
    } else {
        foreach ($allowed in @($orderedScope)) { $targetList.Add($allowed) }
    }

    $allOems = @(Get-NuddcPublishedOemInfs | Where-Object { $null -ne $_ })
    $boundState = Get-NuddcPublicBoundCustomOemInfSet

    foreach ($origName in @($targetList.ToArray())) {
        $isCustomChild  = (@($script:NuddcCustomChildInfNames) -contains $origName)
        $isCustomParent = (@($script:NuddcCustomParentInfNames) -contains $origName)
        if (-not $isCustomChild -and -not $isCustomParent) { continue }

        $matchedOems = @($allOems | Where-Object { $_.OriginalInf -ieq $origName })
        if ($matchedOems.Count -eq 0) { continue }

        # Re-query live bound state right before deleting child INFs in case parent removal just detached child.
        if ($isCustomChild) {
            $boundState = Get-NuddcPublicBoundCustomOemInfSet
        }

        foreach ($m in @($matchedOems)) {
            $oem = $m.OemInf
            if ($excludeSet.Contains($oem)) {
                $skipExcl.Add($oem)
                continue
            }

            if ($isCustomChild) {
                if ($boundState.ChildOemSet.Contains($oem) -or $boundState.HasLiveKsChildWithUnknownInf) {
                    Write-Warning ("Refusing to delete {0} ({1}): currently bound to a live NUDDC_ENUM KS child device." -f $oem, $origName)
                    $skipBound.Add($oem)
                    continue
                }
                # Zero-Zombie invariant: NEVER pass /uninstall for nuddc_ks.inf!
                $pnpArgs = @('/delete-driver', $oem, '/force')
            } else {
                if (-not $AllowDeleteBoundParent.IsPresent -and $boundState.ParentOemSet.Contains($oem)) {
                    Write-Host ("[SKIP] Preserving currently bound parent package: {0} ({1})" -f $oem, $origName) -ForegroundColor DarkGray
                    $skipBound.Add($oem)
                    continue
                }
                if ($UninstallParentDevices.IsPresent) {
                    $pnpArgs = @('/delete-driver', $oem, '/uninstall', '/force')
                } else {
                    $pnpArgs = @('/delete-driver', $oem, '/force')
                }
            }

            if ($isCustomChild -and (@($pnpArgs) -contains '/uninstall')) {
                throw ("Internal safety violation: /uninstall is strictly forbidden for child INF {0} ({1})." -f $oem, $origName)
            }

            $modeLabel = if (@($pnpArgs) -contains '/uninstall') { '/uninstall /force' } else { '/force' }
            Write-Host ("Removing custom driver package ({0}): {1} ({2})" -f $modeLabel, $oem, $origName) -ForegroundColor Yellow
            $res = Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments $pnpArgs
            if ($res.ExitCode -eq 3010) {
                $rebootRequired = $true
                $removed.Add($oem)
            } elseif ($res.ExitCode -eq 0) {
                $removed.Add($oem)
            } else {
                $failed.Add($oem)
                $detail = if ($res.Combined) { " ($($res.Combined.Trim()))" } else { '' }
                Write-Warning ("pnputil /delete-driver {0} ({1}) returned exit code {2}{3}" -f $oem, $modeLabel, $res.ExitCode, $detail)
            }
        }
    }

    return [PSCustomObject]@{
        RebootRequired         = $rebootRequired
        RemovedOemInfs         = @($removed.ToArray())
        SkippedExcludedOemInfs = @($skipExcl.ToArray())
        SkippedBoundOemInfs    = @($skipBound.ToArray())
        FailedOemInfs          = @($failed.ToArray())
    }
}

function Remove-NuddcPublicStaleUnboundPackages {
    <#
    .SYNOPSIS
        Pre-staging cleanup of stale unbound custom driver packages (/force only, no /uninstall).
        Preserves all live bound custom OEM INFs and any DriverStore package whose .inf and .sys
        SHA-256 already match the expected signed package files.
    #>
    param(
        [string[]]$ExpectedInfPaths = @(),
        [string[]]$TargetOriginalInfs = @(),
        [string[]]$ExcludeOemInfs = @()
    )
    $expectedByOrigInf = @{}
    foreach ($infPath in @($ExpectedInfPaths)) {
        if ([string]::IsNullOrWhiteSpace($infPath)) { continue }
        $fullInf = Resolve-NuddcPublicFullPath -Path $infPath
        if (-not [System.IO.File]::Exists($fullInf)) { continue }
        $origInf = (Split-Path -Leaf $fullInf).ToLowerInvariant()
        $infSha  = Get-NuddcPublicFileSha256 -Path $fullInf
        $sysName = Get-NuddcPublicPairedSysNameForInf -InfName $origInf
        $sysSha  = ''
        if (-not [string]::IsNullOrWhiteSpace($sysName)) {
            $sysPath = Join-Path (Split-Path -Parent $fullInf) $sysName
            if (Test-Path -LiteralPath $sysPath -PathType Leaf) {
                $sysSha = Get-NuddcPublicFileSha256 -Path $sysPath
            }
        }
        $expectedByOrigInf[$origInf] = [PSCustomObject]@{
            InfSha256   = $infSha
            SysFileName = $sysName
            SysSha256   = $sysSha
        }
    }

    $bound = Get-NuddcPublicBoundCustomOemInfSet
    $keepSet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($bOem in @($bound.AllOemInfs)) {
        if (-not [string]::IsNullOrWhiteSpace($bOem)) { [void]$keepSet.Add($bOem) }
    }
    foreach ($exOem in @($ExcludeOemInfs)) {
        if (-not [string]::IsNullOrWhiteSpace($exOem)) {
            [void]$keepSet.Add((Split-Path -Leaf $exOem.Trim()).ToLowerInvariant())
        }
    }

    $preservedMatching = New-Object System.Collections.Generic.List[string]
    $allCustomInfs = @($script:NuddcCustomParentInfNames) + @($script:NuddcCustomChildInfNames)
    $published = @(Get-NuddcPublishedOemInfs | Where-Object { $null -ne $_ })
    foreach ($pub in @($published)) {
        if (@($allCustomInfs) -notcontains $pub.OriginalInf) { continue }
        if ($keepSet.Contains($pub.OemInf)) { continue }
        if ($expectedByOrigInf.ContainsKey($pub.OriginalInf)) {
            $exp = $expectedByOrigInf[$pub.OriginalInf]
            $pkg = Get-NuddcPublicDriverStorePackageInfo -OemInf $pub.OemInf -ExpectedSysFileName $exp.SysFileName
            if ($null -ne $pkg) {
                $infOk = (-not [string]::IsNullOrWhiteSpace($exp.InfSha256)) -and ($pkg.InfSha256 -ieq $exp.InfSha256)
                $sysOk = if ([string]::IsNullOrWhiteSpace($exp.SysFileName)) {
                    $true
                } else {
                    $pkg.SysExists -and (-not [string]::IsNullOrWhiteSpace($exp.SysSha256)) -and ($pkg.SysSha256 -ieq $exp.SysSha256)
                }
                if ($infOk -and $sysOk) {
                    [void]$keepSet.Add($pub.OemInf)
                    $preservedMatching.Add($pub.OemInf)
                }
            }
        }
    }

    $keepArr = @($keepSet)
    $remRes = Remove-NuddcPublicPublishedCustomInfsOrdered `
        -Scope 'ParentThenChild' `
        -TargetOriginalInfs $TargetOriginalInfs `
        -ExcludeOemInfs $keepArr

    return [PSCustomObject]@{
        RebootRequired           = $remRes.RebootRequired
        RemovedOemInfs           = $remRes.RemovedOemInfs
        PreservedBoundOemInfs    = @($bound.AllOemInfs)
        PreservedMatchingOemInfs = @($preservedMatching.ToArray())
        SkippedBoundOemInfs      = $remRes.SkippedBoundOemInfs
        FailedOemInfs            = $remRes.FailedOemInfs
    }
}

function Remove-NuddcPublicDisconnectedStaleKsPhantoms {
    <#
    .SYNOPSIS
        TA-T1-5: Removes strictly NON-PRESENT disconnected phantom DevNodes under
        NUDDC_ENUM\VID_20B1* via 'pnputil /remove-device <InstanceId>' so
        subsequent 'pnputil /delete-driver <ks_oem> /force' (NO /uninstall)
        never fails with 0xE000023D (INF still in use by phantom device).
        NEVER touches any present device and NEVER runs /uninstall on nuddc_ks.inf.
    #>
    param(
        [string[]]$OnlyMatchingOemInfs = @(),
        [string[]]$ExcludeOemInfs      = @(),
        [object[]]$PhantomDevices      = $null,
        [scriptblock]$LiveProblemCodeResolver = $null,
        [scriptblock]$RemoveCommandRunner     = $null
    )

    $useSyntheticPhantoms = $PSBoundParameters.ContainsKey('PhantomDevices')
    if ((-not $useSyntheticPhantoms) -or ($null -eq $LiveProblemCodeResolver)) {
        Ensure-NuddcNativeInterops
    }

    $onlySet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($o in @($OnlyMatchingOemInfs)) {
        if (-not [string]::IsNullOrWhiteSpace($o)) {
            [void]$onlySet.Add((Split-Path -Leaf $o.Trim()).ToLowerInvariant())
        }
    }

    $exclSet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($e in @($ExcludeOemInfs)) {
        if (-not [string]::IsNullOrWhiteSpace($e)) {
            [void]$exclSet.Add((Split-Path -Leaf $e.Trim()).ToLowerInvariant())
        }
    }

    $removedIds     = New-Object System.Collections.Generic.List[string]
    $rebootRequired = $false

    $phantoms = if ($useSyntheticPhantoms) {
        if ($null -eq $PhantomDevices) { @() } else { @($PhantomDevices | Where-Object { $null -ne $_ }) }
    } else {
        @([NuddcPublicInterop]::QueryDisconnectedDevices('NUDDC_ENUM', 'VID_20B1', $true))
    }

    foreach ($p in @($phantoms)) {
        if ($null -eq $p) { continue }
        # Guard #1: strictly non-present phantom records only
        if ($p.PSObject.Properties['Present'] -and [bool]$p.Present) { continue }
        $instId = if ($p.PSObject.Properties['InstanceId'] -and -not [string]::IsNullOrWhiteSpace([string]$p.InstanceId)) { ([string]$p.InstanceId).Trim() } else { '' }
        # Guard #2: strictly NUDDC_ENUM\VID_20B1* only (never USB parent, never TUSBAUDIO_ENUM, never SWD)
        if ($instId -notmatch '(?i)^NUDDC_ENUM\\VID_20B1') { continue }

        $rawInf = if ($p.PSObject.Properties['DriverInfPath'] -and -not [string]::IsNullOrWhiteSpace([string]$p.DriverInfPath)) { ([string]$p.DriverInfPath).Trim() } else { '' }
        $oemLeaf = if (-not [string]::IsNullOrWhiteSpace($rawInf)) {
            (Split-Path -Leaf $rawInf).ToLowerInvariant()
        } else {
            ''
        }
        if ($onlySet.Count -gt 0) {
            if ([string]::IsNullOrWhiteSpace($oemLeaf) -or (-not $onlySet.Contains($oemLeaf))) {
                continue
            }
        }
        if ($exclSet.Count -gt 0 -and (-not [string]::IsNullOrWhiteSpace($oemLeaf)) -and $exclSet.Contains($oemLeaf)) {
            continue
        }

        # Guard #3: live non-presence double-check immediately prior to removal (ProblemCode == -2 iff absent)
        $liveProb = if ($null -ne $LiveProblemCodeResolver) {
            [int](& $LiveProblemCodeResolver $instId)
        } else {
            [NuddcPublicInterop]::GetProblemCode($instId)
        }
        if ($liveProb -ne -2) {
            Write-Warning ("Skipping phantom removal for {0}: DevNode is currently present (ProblemCode={1})." -f $instId, $liveProb)
            continue
        }

        Write-Host ("[CLEAN] Removing disconnected NUDDC_ENUM KS phantom DevNode: {0} (Inf='{1}')..." -f $instId, $oemLeaf) -ForegroundColor Yellow
        $rmRes = if ($null -ne $RemoveCommandRunner) {
            & $RemoveCommandRunner $instId
        } else {
            Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/remove-device', $instId)
        }
        if ($null -ne $rmRes -and $rmRes.PSObject.Properties['Combined'] -and $rmRes.Combined) {
            Write-Host ([string]$rmRes.Combined).TrimEnd()
        }
        $rmExit = if ($null -ne $rmRes -and $rmRes.PSObject.Properties['ExitCode']) { [int]$rmRes.ExitCode } else { 1 }
        if ($rmExit -eq 3010) {
            $rebootRequired = $true
            $removedIds.Add($instId)
            Write-Warning ("pnputil /remove-device {0} returned exit code 3010." -f $instId)
        } elseif ($rmExit -eq 0) {
            $removedIds.Add($instId)
        } else {
            Write-Warning ("pnputil /remove-device {0} returned exit code {1}." -f $instId, $rmExit)
        }
    }

    return [PSCustomObject]@{
        RemovedInstanceIds = @($removedIds.ToArray())
        RemovedCount       = $removedIds.Count
        RebootRequired     = $rebootRequired
    }
}

function Find-NuddcPublicSameInfCollisions {
    <#
    .SYNOPSIS
        Scans published DriverStore oem*.inf packages (or synthetic test records) for any
        same-INF strong-name collision: identical .inf SHA-256 to the expected build while
        the paired .sys SHA-256 is missing or differs.
    #>
    param(
        [Parameter(Mandatory = $true)][hashtable]$ExpectedByInfName,
        [object[]]$Packages = $null
    )
    $collisions = New-Object System.Collections.Generic.List[object]
    $useSynthetic = $PSBoundParameters.ContainsKey('Packages')

    if ($useSynthetic) {
        $scanList = if ($null -eq $Packages) { @() } else { @($Packages | Where-Object { $null -ne $_ }) }
        foreach ($dsInfo in @($scanList)) {
            $oem = if ($dsInfo.PSObject.Properties['OemInf'] -and $dsInfo.OemInf) {
                (Split-Path -Leaf ([string]$dsInfo.OemInf).Trim()).ToLowerInvariant()
            } else { '' }
            $orig = if ($dsInfo.PSObject.Properties['OriginalInf'] -and $dsInfo.OriginalInf) {
                ([string]$dsInfo.OriginalInf).ToLowerInvariant()
            } else { '' }
            if ($oem -notmatch '(?i)^oem\d+\.inf$' -or (-not $ExpectedByInfName.ContainsKey($orig))) { continue }
            $spec = $ExpectedByInfName[$orig]
            $sysFile = if ($spec.ContainsKey('SysFileName') -and -not [string]::IsNullOrWhiteSpace([string]$spec.SysFileName)) { [string]$spec.SysFileName } else { $script:NuddcParentSysName }
            $expSys  = if ($spec.ContainsKey('ExpectedSysSha256') -and $null -ne $spec.ExpectedSysSha256) { [string]$spec.ExpectedSysSha256 } else { '' }
            $expInf  = if ($spec.ContainsKey('ExpectedInfSha256') -and $null -ne $spec.ExpectedInfSha256) { [string]$spec.ExpectedInfSha256 } else { '' }
            if ([string]::IsNullOrWhiteSpace($expSys) -or [string]::IsNullOrWhiteSpace($expInf)) { continue }
            $infShaVal = if ($dsInfo.PSObject.Properties['InfSha256'] -and $null -ne $dsInfo.InfSha256) { [string]$dsInfo.InfSha256 } else { '' }
            $sysExists = if ($dsInfo.PSObject.Properties['SysExists']) { [bool]$dsInfo.SysExists } else { $false }
            $sysShaVal = if ($dsInfo.PSObject.Properties['SysSha256'] -and $null -ne $dsInfo.SysSha256) { [string]$dsInfo.SysSha256 } else { '' }
            $infMatch = (-not [string]::IsNullOrWhiteSpace($infShaVal)) -and ($infShaVal -ieq $expInf)
            $sysMatch = $sysExists -and (-not [string]::IsNullOrWhiteSpace($sysShaVal)) -and ($sysShaVal -ieq $expSys)
            if ($infMatch -and (-not $sysMatch)) {
                $collisions.Add([PSCustomObject]@{
                    OemInf      = $oem
                    OriginalInf = $orig
                    SysFileName = $sysFile
                })
            }
        }
        return $collisions.ToArray()
    }

    Ensure-NuddcNativeInterops
    $infDir = Join-Path $env:SystemRoot 'inf'
    if (Test-Path -LiteralPath $infDir) {
        $oemFiles = @(Get-ChildItem -LiteralPath $infDir -Filter 'oem*.inf' -File -ErrorAction SilentlyContinue)
        foreach ($f in @($oemFiles)) {
            $oem = $f.Name.ToLowerInvariant()
            if ($oem -notmatch '(?i)^oem\d+\.inf$') { continue }
            $dsPath = [NuddcPublicInterop]::GetDriverStoreLocation($oem)
            if ([string]::IsNullOrWhiteSpace($dsPath)) { continue }
            $orig = (Split-Path -Leaf $dsPath).ToLowerInvariant()
            if (-not $ExpectedByInfName.ContainsKey($orig)) { continue }

            $spec = $ExpectedByInfName[$orig]
            $sysFile = if ($spec.ContainsKey('SysFileName') -and -not [string]::IsNullOrWhiteSpace([string]$spec.SysFileName)) { [string]$spec.SysFileName } else { $script:NuddcParentSysName }
            $expSys  = if ($spec.ContainsKey('ExpectedSysSha256') -and $null -ne $spec.ExpectedSysSha256) { [string]$spec.ExpectedSysSha256 } else { '' }
            $expInf  = if ($spec.ContainsKey('ExpectedInfSha256') -and $null -ne $spec.ExpectedInfSha256) { [string]$spec.ExpectedInfSha256 } else { '' }
            if ([string]::IsNullOrWhiteSpace($expSys) -or [string]::IsNullOrWhiteSpace($expInf)) { continue }

            $dsInfo = Get-NuddcPublicDriverStorePackageInfo -OemInf $oem -ExpectedSysFileName $sysFile
            if ($null -ne $dsInfo) {
                $infShaVal = if ($null -ne $dsInfo.InfSha256) { [string]$dsInfo.InfSha256 } else { '' }
                $sysShaVal = if ($null -ne $dsInfo.SysSha256) { [string]$dsInfo.SysSha256 } else { '' }
                $infMatch = (-not [string]::IsNullOrWhiteSpace($infShaVal)) -and ($infShaVal -ieq $expInf)
                $sysMatch = ([bool]$dsInfo.SysExists) -and (-not [string]::IsNullOrWhiteSpace($sysShaVal)) -and ($sysShaVal -ieq $expSys)
                if ($infMatch -and (-not $sysMatch)) {
                    $collisions.Add([PSCustomObject]@{
                        OemInf      = $oem
                        OriginalInf = $orig
                        SysFileName = $sysFile
                    })
                }
            }
        }
    }
    return $collisions.ToArray()
}

function Clear-NuddcPublicSameInfBoundCollision {
    <#
    .SYNOPSIS
        TA-T1-6: Resolves Windows DriverStore same-INF strong-name deduplication deadlock
        for in-place Public Edition upgrades (Hybrid -> Hybrid or Direct -> Direct):
        when ANY currently bound custom OEM package (nuddc_hybrid.inf, nuddc_direct.inf,
        nuddc_asio_only.inf, nuddc_drv.inf, or nuddc_ks.inf) has identical INF SHA-256 to
        the staged INF while its DriverStore .sys SHA-256 differs, backs up ONLY bound
        custom NU-DDC DriverStore folder(s) into $env:TEMP (when -PreSwitchState is passed),
        releases ONLY the bound parent custom OEM package via
        'pnputil /delete-driver <parent_oem> /uninstall /force' (NEVER /uninstall on
        nuddc_ks.inf!), waits for NUDDC_ENUM to disconnect, removes disconnected KS
        phantoms & stale unbound packages, re-scans DriverStore oem*.inf, and returns
        ParentRebootRequired / RemainingCollisions / CollisionCleared.
    #>
    param(
        [Parameter(Mandatory = $true)][hashtable]$ExpectedByInfName,
        [string[]]$ExpectedInfPaths          = @(),
        [ref]$DriverModified,
        [object]$PreSwitchState              = $null,
        [string[]]$BoundOemInfs              = $null,
        [object[]]$ParentDevices             = $null,
        [object[]]$PostScanPackages          = $null,
        [hashtable]$DriverStorePackageMap    = $null,
        [scriptblock]$ParentDeleteRunner     = $null,
        [scriptblock]$WaitKsAbsentRunner     = $null,
        [scriptblock]$PhantomCleanRunner     = $null,
        [scriptblock]$StaleCleanRunner       = $null
    )

    $useSyntheticMap = $PSBoundParameters.ContainsKey('DriverStorePackageMap') -and ($null -ne $DriverStorePackageMap)
    $needNativeInterop = (-not $useSyntheticMap) -or
        (-not $PSBoundParameters.ContainsKey('BoundOemInfs')) -or
        (-not $PSBoundParameters.ContainsKey('ParentDevices')) -or
        (-not $PSBoundParameters.ContainsKey('PostScanPackages')) -or
        ($null -eq $WaitKsAbsentRunner) -or
        ($null -eq $PhantomCleanRunner) -or
        ($null -eq $StaleCleanRunner)
    if ($needNativeInterop) {
        Ensure-NuddcNativeInterops
    }

    $resolveStorePkg = {
        param([string]$OemKey, [string]$SysFile)
        if ($useSyntheticMap) {
            if ($DriverStorePackageMap.ContainsKey($OemKey)) {
                return $DriverStorePackageMap[$OemKey]
            }
            foreach ($mk in @($DriverStorePackageMap.Keys)) {
                if ([string]$mk -ieq $OemKey) { return $DriverStorePackageMap[$mk] }
            }
            return $null
        }
        return (Get-NuddcPublicDriverStorePackageInfo -OemInf $OemKey -ExpectedSysFileName $SysFile)
    }

    $boundOems = if ($PSBoundParameters.ContainsKey('BoundOemInfs')) {
        if ($null -eq $BoundOemInfs) { @() } else { @($BoundOemInfs | Where-Object { -not [string]::IsNullOrWhiteSpace([string]$_) }) }
    } else {
        @((Get-NuddcPublicBoundCustomOemInfSet).AllOemInfs)
    }

    $collisions = New-Object System.Collections.Generic.List[object]
    foreach ($rawOem in @($boundOems)) {
        $oemLower = (Split-Path -Leaf ([string]$rawOem).Trim()).ToLowerInvariant()
        if ($oemLower -notmatch '(?i)^oem\d+\.inf$') { continue }
        $dsInfo = & $resolveStorePkg $oemLower ''
        if ($null -eq $dsInfo -or [string]::IsNullOrWhiteSpace([string]$dsInfo.OriginalInf)) { continue }
        $origLeaf = ([string]$dsInfo.OriginalInf).ToLowerInvariant()
        if (-not $ExpectedByInfName.ContainsKey($origLeaf)) { continue }

        $spec = $ExpectedByInfName[$origLeaf]
        $sysFileName = if ($spec.ContainsKey('SysFileName') -and -not [string]::IsNullOrWhiteSpace([string]$spec.SysFileName)) { [string]$spec.SysFileName } else { $script:NuddcParentSysName }
        $expSysHash  = if ($spec.ContainsKey('ExpectedSysSha256') -and $null -ne $spec.ExpectedSysSha256) { [string]$spec.ExpectedSysSha256 } else { '' }
        $expInfHash  = if ($spec.ContainsKey('ExpectedInfSha256') -and $null -ne $spec.ExpectedInfSha256) { [string]$spec.ExpectedInfSha256 } else { '' }
        if ([string]::IsNullOrWhiteSpace($expSysHash) -or [string]::IsNullOrWhiteSpace($expInfHash)) {
            continue
        }

        if (-not $useSyntheticMap) {
            $dsInfo = Get-NuddcPublicDriverStorePackageInfo -OemInf $oemLower -ExpectedSysFileName $sysFileName
            if ($null -eq $dsInfo) { continue }
        }

        $infMatches = (-not [string]::IsNullOrWhiteSpace([string]$dsInfo.InfSha256)) -and ([string]$dsInfo.InfSha256 -ieq $expInfHash)
        $sysMatches = ([bool]$dsInfo.SysExists) -and (-not [string]::IsNullOrWhiteSpace([string]$dsInfo.SysSha256)) -and ([string]$dsInfo.SysSha256 -ieq $expSysHash)

        if ($infMatches -and (-not $sysMatches)) {
            $collisions.Add([PSCustomObject]@{
                OemInf      = $oemLower
                OriginalInf = $origLeaf
                SysFileName = $sysFileName
                StoreSysSha = if ($dsInfo.SysSha256) { [string]$dsInfo.SysSha256 } else { '' }
                ExpSysSha   = $expSysHash
            })
        }
    }

    if ($collisions.Count -eq 0) {
        return [PSCustomObject]@{
            CollisionDetected    = $false
            CollisionCleared     = $false
            RemainingCollisions  = @()
            ReleasedParents      = @()
            RebootRequired       = $false
            ParentRebootRequired = $false
            RollbackBackupDir    = ''
        }
    }

    foreach ($c in @($collisions.ToArray())) {
        $storeShort = if ([string]::IsNullOrWhiteSpace($c.StoreSysSha)) { '<missing>' } else { $c.StoreSysSha.Substring(0, [Math]::Min(16, $c.StoreSysSha.Length)) }
        $expShort   = $c.ExpSysSha.Substring(0, [Math]::Min(16, $c.ExpSysSha.Length))
        Write-Host ("[COLLISION] Bound {0} ({1}) shares identical INF SHA-256 with staged build while {2} differs (store={3}.., staged={4}..)." -f `
            $c.OemInf, $c.OriginalInf, $c.SysFileName, $storeShort, $expShort) -ForegroundColor Yellow
    }

    # Locate ONLY bound parent custom OEM packages (nuddc_hybrid.inf / nuddc_direct.inf / nuddc_asio_only.inf / nuddc_drv.inf).
    # NEVER pass /uninstall on nuddc_ks.inf!
    $boundParentOems = New-Object System.Collections.Generic.List[object]
    $seenParent = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    $usbParents = if ($PSBoundParameters.ContainsKey('ParentDevices')) {
        if ($null -eq $ParentDevices) { @() } else { @($ParentDevices | Where-Object { $null -ne $_ }) }
    } else {
        @(Get-NuddcPresentTargetDevices | Where-Object { $null -ne $_ })
    }
    foreach ($p in @($usbParents)) {
        if (-not $p.PSObject.Properties['DriverInfPath'] -or [string]::IsNullOrWhiteSpace([string]$p.DriverInfPath)) { continue }
        $pOem = (Split-Path -Leaf ([string]$p.DriverInfPath).Trim()).ToLowerInvariant()
        if ($pOem -notmatch '(?i)^oem\d+\.inf$') { continue }
        if ($seenParent.Contains($pOem)) { continue }
        $pPkg = & $resolveStorePkg $pOem $script:NuddcParentSysName
        if ($null -eq $pPkg -or [string]::IsNullOrWhiteSpace([string]$pPkg.OriginalInf)) { continue }
        $pOrig = ([string]$pPkg.OriginalInf).ToLowerInvariant()
        if (@($script:NuddcCustomParentInfNames) -contains $pOrig) {
            [void]$seenParent.Add($pOem)
            $boundParentOems.Add([PSCustomObject]@{ OemInf = $pOem; OriginalInf = $pOrig })
        }
    }

    $rebootRequired       = $false
    $parentRebootRequired = $false
    $releasedParents      = New-Object System.Collections.Generic.List[string]
    $rollbackBackupDir    = ''

    if ($boundParentOems.Count -gt 0) {
        # TA-T1-6: Copy ONLY bound custom NU-DDC DriverStore folder(s) into $env:TEMP BEFORE
        # deleting the bound parent package so catch-block rollback can re-stage & restore cleanly.
        if ($null -ne $PreSwitchState -and
            $PreSwitchState.PSObject.Properties['ParentWasNuddcDrv'] -and
            [bool]$PreSwitchState.ParentWasNuddcDrv) {
            $existingBackup = if ($PreSwitchState.PSObject.Properties['RollbackBackupDir'] -and $PreSwitchState.RollbackBackupDir) {
                [string]$PreSwitchState.RollbackBackupDir
            } else { '' }
            if ([string]::IsNullOrWhiteSpace($existingBackup)) {
                try {
                    $bkRes = Backup-NuddcPublicCustomDriverStoreForRollback -PreSwitchState $PreSwitchState
                    if ($null -ne $bkRes -and $bkRes.BackedUp) {
                        $rollbackBackupDir = $bkRes.BackupDir
                        Write-Host ("[INFO] Backed up bound custom DriverStore package(s) for rollback: {0}" -f $bkRes.BackupDir) -ForegroundColor DarkGray
                    }
                } catch {
                    Write-Warning ("Could not back up bound custom DriverStore package for rollback: {0}" -f $_.Exception.Message)
                }
            } else {
                $rollbackBackupDir = $existingBackup
            }
        }

        # Arm rollback protection BEFORE modifying the active bound driver.
        if ($null -ne $DriverModified) {
            $DriverModified.Value = $true
        }
        foreach ($bp in @($boundParentOems.ToArray())) {
            if (@($script:NuddcCustomChildInfNames) -contains $bp.OriginalInf) {
                throw ("Internal safety violation: /uninstall is strictly forbidden for child INF {0} ({1})." -f $bp.OemInf, $bp.OriginalInf)
            }
            Write-Host ("[COLLISION] Releasing bound parent custom package {0} ({1}) via /delete-driver /uninstall /force (never /uninstall nuddc_ks.inf)..." -f $bp.OemInf, $bp.OriginalInf) -ForegroundColor Yellow
            $delRes = if ($null -ne $ParentDeleteRunner) {
                & $ParentDeleteRunner $bp.OemInf
            } else {
                Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/delete-driver', $bp.OemInf, '/uninstall', '/force')
            }
            if ($null -ne $delRes -and $delRes.PSObject.Properties['Combined'] -and $delRes.Combined) {
                Write-Host ([string]$delRes.Combined).TrimEnd()
            }
            $delExit = if ($null -ne $delRes -and $delRes.PSObject.Properties['ExitCode']) { [int]$delRes.ExitCode } else { 1 }
            if ($delExit -eq 3010) {
                $rebootRequired       = $true
                $parentRebootRequired = $true
                $releasedParents.Add($bp.OemInf)
                Write-Warning ("pnputil /delete-driver {0} /uninstall /force returned exit code 3010." -f $bp.OemInf)
            } elseif ($delExit -eq 0) {
                $releasedParents.Add($bp.OemInf)
            } else {
                Write-Warning ("pnputil /delete-driver {0} /uninstall /force returned exit code {1}." -f $bp.OemInf, $delExit)
            }
        }

        $waitRes = if ($null -ne $WaitKsAbsentRunner) {
            & $WaitKsAbsentRunner
        } else {
            Wait-NuddcPublicKsChildAbsent -TimeoutSeconds 8 -RequireParentOffNuddcDrv
        }
        if ($null -ne $waitRes -and (-not $waitRes.KsChildAbsent -or -not $waitRes.ParentOffNuddcDrv)) {
            Write-Warning ("Same-INF collision release wait timed out: ParentsOnNuddcDrv={0}, RemainingKsChild={1}." -f $waitRes.ParentsOnNuddcDrvCount, $waitRes.RemainingKsChildCount)
        }
    } else {
        Write-Warning 'Same-INF bound collision detected but no bound custom parent OEM package found on USB\VID_20B1&PID_3066; proceeding with phantom and unbound DriverStore cleanup.'
    }

    $phRes = if ($null -ne $PhantomCleanRunner) {
        & $PhantomCleanRunner
    } else {
        Remove-NuddcPublicDisconnectedStaleKsPhantoms
    }
    if ($null -ne $phRes -and $phRes.RebootRequired) { $rebootRequired = $true }

    $staleRes = if ($null -ne $StaleCleanRunner) {
        & $StaleCleanRunner
    } else {
        Remove-NuddcPublicStaleUnboundPackages -ExpectedInfPaths $ExpectedInfPaths
    }
    if ($null -ne $staleRes -and $staleRes.RebootRequired) { $rebootRequired = $true }

    # TA-T1-6: Re-scan DriverStore oem*.inf after release/cleanup to verify whether any same-INF mismatch still blocks staging
    $remArr = @(if ($PSBoundParameters.ContainsKey('PostScanPackages')) {
        Find-NuddcPublicSameInfCollisions -ExpectedByInfName $ExpectedByInfName -Packages $PostScanPackages
    } else {
        Find-NuddcPublicSameInfCollisions -ExpectedByInfName $ExpectedByInfName
    })

    return [PSCustomObject]@{
        CollisionDetected    = $true
        CollisionCleared     = ($remArr.Count -eq 0)
        RemainingCollisions  = $remArr
        ReleasedParents      = @($releasedParents.ToArray())
        RebootRequired       = $rebootRequired
        ParentRebootRequired = $parentRebootRequired
        RollbackBackupDir    = $rollbackBackupDir
    }
}

function Invoke-NuddcPublicStageDriverInf {
    <#
    .SYNOPSIS
        Stages an INF into the Windows DriverStore via pnputil /add-driver (accepting 0, 259, 3010)
        and extracts any locale-independent oemXX.inf candidates from output.
    #>
    param(
        [Parameter(Mandatory = $true)][string]$InfPath
    )
    $fullInf = Resolve-NuddcPublicFullPath -Path $InfPath
    if ([string]::IsNullOrWhiteSpace($fullInf) -or -not [System.IO.File]::Exists($fullInf)) {
        throw ("INF file not found for staging: {0}" -f $InfPath)
    }
    $res = Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/add-driver', $fullInf)
    if ($res.Combined) { Write-Host $res.Combined.TrimEnd() }

    $ec = [int]$res.ExitCode
    $reboot = ($ec -eq 3010)
    if ($ec -ne 0 -and $ec -ne 259 -and $ec -ne 3010) {
        throw ("pnputil /add-driver failed for {0} (exit {1})" -f (Split-Path -Leaf $fullInf), $ec)
    }

    $oemCandidates = New-Object System.Collections.Generic.List[string]
    if (-not [string]::IsNullOrEmpty($res.Combined)) {
        $rxMatches = [regex]::Matches($res.Combined, '(?i)\boem\d+\.inf\b')
        foreach ($rxm in $rxMatches) {
            $cand = $rxm.Value.ToLowerInvariant()
            if (-not $oemCandidates.Contains($cand)) { $oemCandidates.Add($cand) }
        }
    }
    $firstOem = if ($oemCandidates.Count -gt 0) { $oemCandidates[0] } else { '' }

    return [PSCustomObject]@{
        InfPath          = $fullInf
        OriginalInf      = (Split-Path -Leaf $fullInf).ToLowerInvariant()
        ExitCode         = $ec
        RebootRequired   = $reboot
        PublishedOemInf  = $firstOem
        CandidateOemInfs = @($oemCandidates.ToArray())
        CombinedOutput   = $res.Combined
    }
}

function Resolve-NuddcPublicStagedOemInf {
    <#
    .SYNOPSIS
        Resolves the exact published oem*.inf matching the signed .inf + paired .sys SHA-256
        in DriverStore. Handles pnputil exit codes 0 / 259 / 3010; when pnputil returns 259
        or empty OEM output, brute-force scans DriverStore oem*.inf by .sys + .inf SHA-256.
        Hard-fails (throws) if no exact match exists in DriverStore.
    #>
    param(
        [Parameter(Mandatory = $true)][string]$InfPath,
        [string]$SysPath = '',
        [object]$StageResult = $null,
        [string[]]$CandidateOemInfs = @(),
        [int]$ExitCode = 0,
        [object[]]$PublishedPackages = $null
    )
    $fullInf = Resolve-NuddcPublicFullPath -Path $InfPath
    if ([string]::IsNullOrWhiteSpace($fullInf) -or -not [System.IO.File]::Exists($fullInf)) {
        throw ("INF file not found for DriverStore resolution: {0}" -f $InfPath)
    }
    $expectedOrigInf = (Split-Path -Leaf $fullInf).ToLowerInvariant()

    $expectedSysName = ''
    $resolvedSysPath = ''
    if (-not [string]::IsNullOrWhiteSpace($SysPath)) {
        $resolvedSysPath = Resolve-NuddcPublicFullPath -Path $SysPath
        $expectedSysName = (Split-Path -Leaf $resolvedSysPath).ToLowerInvariant()
    } else {
        $expectedSysName = Get-NuddcPublicPairedSysNameForInf -InfName $expectedOrigInf
        if (-not [string]::IsNullOrWhiteSpace($expectedSysName)) {
            $resolvedSysPath = Join-Path (Split-Path -Parent $fullInf) $expectedSysName
        }
    }

    $expectedInfSha = Get-NuddcPublicFileSha256 -Path $fullInf
    $expectedSysSha = ''
    if (-not [string]::IsNullOrWhiteSpace($expectedSysName)) {
        if (-not [System.IO.File]::Exists($resolvedSysPath)) {
            throw ("Expected paired driver binary '{0}' not found next to '{1}'." -f $expectedSysName, $fullInf)
        }
        $expectedSysSha = Get-NuddcPublicFileSha256 -Path $resolvedSysPath
    }

    $effExitCode = $ExitCode
    if ($null -ne $StageResult -and $StageResult.PSObject.Properties['ExitCode'] -and $null -ne $StageResult.ExitCode) {
        $effExitCode = [int]$StageResult.ExitCode
    }
    if ($effExitCode -ne 0 -and $effExitCode -ne 259 -and $effExitCode -ne 3010) {
        throw ("Cannot resolve staged DriverStore package for {0}: pnputil exited with {1}." -f $expectedOrigInf, $effExitCode)
    }

    $candList = New-Object System.Collections.Generic.List[string]
    if ($null -ne $StageResult) {
        if ($StageResult.PSObject.Properties['PublishedOemInf'] -and -not [string]::IsNullOrWhiteSpace([string]$StageResult.PublishedOemInf)) {
            $cLeaf = (Split-Path -Leaf ([string]$StageResult.PublishedOemInf).Trim()).ToLowerInvariant()
            if ($cLeaf -and -not $candList.Contains($cLeaf)) { $candList.Add($cLeaf) }
        }
        if ($StageResult.PSObject.Properties['CandidateOemInfs'] -and $null -ne $StageResult.CandidateOemInfs) {
            foreach ($cItem in @($StageResult.CandidateOemInfs)) {
                if (-not [string]::IsNullOrWhiteSpace([string]$cItem)) {
                    $cLeaf = (Split-Path -Leaf ([string]$cItem).Trim()).ToLowerInvariant()
                    if ($cLeaf -and -not $candList.Contains($cLeaf)) { $candList.Add($cLeaf) }
                }
            }
        }
    }
    foreach ($cArg in @($CandidateOemInfs)) {
        if (-not [string]::IsNullOrWhiteSpace($cArg)) {
            $cLeaf = (Split-Path -Leaf $cArg.Trim()).ToLowerInvariant()
            if ($cLeaf -and -not $candList.Contains($cLeaf)) { $candList.Add($cLeaf) }
        }
    }

    $useSynthetic = $PSBoundParameters.ContainsKey('PublishedPackages') -and ($null -ne $PublishedPackages)
    $syntheticList = if ($useSynthetic) { @($PublishedPackages | Where-Object { $null -ne $_ }) } else { @() }

    $testPkgMatch = {
        param($Pkg)
        if ($null -eq $Pkg) { return $false }
        if (-not $Pkg.PSObject.Properties['OemInf'] -or [string]::IsNullOrWhiteSpace([string]$Pkg.OemInf)) { return $false }
        if (-not $Pkg.PSObject.Properties['OriginalInf'] -or ([string]$Pkg.OriginalInf -ine $expectedOrigInf)) { return $false }
        if (-not $Pkg.PSObject.Properties['InfSha256'] -or $null -eq $Pkg.InfSha256 -or ([string]$Pkg.InfSha256 -ine $expectedInfSha)) { return $false }
        if (-not [string]::IsNullOrWhiteSpace($expectedSysName)) {
            $sSha    = if ($Pkg.PSObject.Properties['SysSha256'] -and $Pkg.SysSha256) { [string]$Pkg.SysSha256 } else { '' }
            $sExists = if ($Pkg.PSObject.Properties['SysExists']) { [bool]$Pkg.SysExists } else { -not [string]::IsNullOrWhiteSpace($sSha) }
            if (-not $sExists -or ($sSha -ine $expectedSysSha)) { return $false }
        }
        return $true
    }

    $matchedPkg  = $null
    $resolvedVia = ''

    # Phase 1: Validate explicit oem*.inf candidate(s) reported by pnputil
    foreach ($candOem in @($candList.ToArray())) {
        $pkg = if ($useSynthetic) {
            @($syntheticList | Where-Object { $_.PSObject.Properties['OemInf'] -and ([string]$_.OemInf -ieq $candOem) }) | Select-Object -First 1
        } else {
            Get-NuddcPublicDriverStorePackageInfo -OemInf $candOem -ExpectedSysFileName $expectedSysName
        }
        if (& $testPkgMatch $pkg) {
            $matchedPkg  = $pkg
            $resolvedVia = 'PnpUtilOutput'
            break
        }
    }

    # Phase 2: Brute-force DriverStore SHA-256 scan (required on exit 259 / empty pnputil output / stale cache)
    $sameInfNotes = New-Object System.Collections.Generic.List[string]
    if ($null -eq $matchedPkg) {
        $allPkgs = New-Object System.Collections.Generic.List[object]
        if ($useSynthetic) {
            foreach ($sp in @($syntheticList)) { $allPkgs.Add($sp) }
        } else {
            $pubList = @(Get-NuddcPublishedOemInfs | Where-Object { $null -ne $_ -and $_.OriginalInf -ieq $expectedOrigInf })
            foreach ($pub in @($pubList)) {
                $info = Get-NuddcPublicDriverStorePackageInfo -OemInf $pub.OemInf -ExpectedSysFileName $expectedSysName
                if ($null -ne $info) { $allPkgs.Add($info) }
            }
        }

        $exactMatches = New-Object System.Collections.Generic.List[object]
        foreach ($candPkg in @($allPkgs.ToArray())) {
            if (& $testPkgMatch $candPkg) {
                $exactMatches.Add($candPkg)
            } elseif ($candPkg.PSObject.Properties['OriginalInf'] -and ([string]$candPkg.OriginalInf -ieq $expectedOrigInf)) {
                $cOem = if ($candPkg.PSObject.Properties['OemInf']) { [string]$candPkg.OemInf } else { '?' }
                $cInf = if ($candPkg.PSObject.Properties['InfSha256'] -and $candPkg.InfSha256) { ([string]$candPkg.InfSha256).Substring(0, [Math]::Min(12, ([string]$candPkg.InfSha256).Length)) } else { 'none' }
                $cSys = if ($candPkg.PSObject.Properties['SysSha256'] -and $candPkg.SysSha256) { ([string]$candPkg.SysSha256).Substring(0, [Math]::Min(12, ([string]$candPkg.SysSha256).Length)) } else { 'missing' }
                $sameInfNotes.Add(("{0}(inf={1}..,sys={2}..)" -f $cOem, $cInf, $cSys))
            }
        }

        if ($exactMatches.Count -gt 0) {
            # Pick highest numeric oem<N>.inf deterministically when multiple identical packages exist.
            $sortedMatches = @($exactMatches.ToArray() | Sort-Object -Descending -Property @{
                Expression = {
                    $mNum = [regex]::Match([string]$_.OemInf, '(?i)^oem(\d+)\.inf$')
                    if ($mNum.Success) { [int]$mNum.Groups[1].Value } else { -1 }
                }
            })
            $matchedPkg  = $sortedMatches[0]
            $resolvedVia = 'DriverStoreHashScan'
        }
    }

    if ($null -eq $matchedPkg) {
        $foundSummary = if ($sameInfNotes.Count -gt 0) { $sameInfNotes.ToArray() -join ', ' } else { 'none' }
        $expInfShort  = $expectedInfSha.Substring(0, [Math]::Min(12, $expectedInfSha.Length))
        $expSysShort  = if ($expectedSysSha) { $expectedSysSha.Substring(0, [Math]::Min(12, $expectedSysSha.Length)) } else { 'n/a' }
        throw ("DriverStore SHA-256 staging verification failed for {0} (pnputil exit={1}): no DriverStore package matches expected inf={2}.. and sys={3}.. (found same-INF packages: {4}). A stale DriverStore cache with the same INF hash may be blocking installation; run uninstall or purge stale packages and retry." -f $expectedOrigInf, $effExitCode, $expInfShort, $expSysShort, $foundSummary)
    }

    $dsDir = if ($matchedPkg.PSObject.Properties['DriverStoreDir']) { [string]$matchedPkg.DriverStoreDir } else { '' }
    $dsInf = if ($matchedPkg.PSObject.Properties['DriverStoreInf']) { [string]$matchedPkg.DriverStoreInf } else { '' }
    $dsSys = if ($matchedPkg.PSObject.Properties['DriverStoreSys']) { [string]$matchedPkg.DriverStoreSys } else { '' }

    return [PSCustomObject]@{
        OemInf         = ([string]$matchedPkg.OemInf).ToLowerInvariant()
        OriginalInf    = $expectedOrigInf
        DriverStoreDir = $dsDir
        DriverStoreInf = $dsInf
        DriverStoreSys = $dsSys
        InfSha256      = $expectedInfSha
        SysSha256      = $expectedSysSha
        SysFileName    = $expectedSysName
        ExitCode       = $effExitCode
        RebootRequired = ($effExitCode -eq 3010)
        ResolvedVia    = $resolvedVia
    }
}

function Invoke-NuddcPublicBindHardwareId {
    <#
    .SYNOPSIS
        Force-binds a hardware ID to an already-staged INF via UpdateDriverForPlugAndPlayDevicesW
        (with optional pnputil /install fallback).
    #>
    param(
        [Parameter(Mandatory = $true)][string]$HardwareId,
        [Parameter(Mandatory = $true)][string]$InfPath,
        [switch]$SkipPnpUtilFallback
    )
    Ensure-NuddcNativeInterops
    $fullInf = Resolve-NuddcPublicFullPath -Path $InfPath
    $reboot = $false
    $usedFallback = $false

    $bindReboot = $false
    $rc = [NuddcPublicInterop]::ForceBindHardwareId($HardwareId, $fullInf, [ref]$bindReboot)
    if ($bindReboot) { $reboot = $true }
    if ($rc -ne 0) {
        if ($SkipPnpUtilFallback.IsPresent) {
            throw ("UpdateDriverForPlugAndPlayDevicesW({0} -> {1}) failed with Win32 error {2} (0x{2:X8})." -f $HardwareId, (Split-Path -Leaf $fullInf), $rc)
        }
        $usedFallback = $true
        Write-Warning ("UpdateDriverForPlugAndPlayDevicesW({0}) returned Win32 error {1} (0x{1:X8}); trying pnputil /install..." -f $HardwareId, $rc)
        $instRes = Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/add-driver', $fullInf, '/install')
        if ($instRes.Combined) { Write-Host $instRes.Combined.TrimEnd() }
        if ($instRes.ExitCode -eq 3010) { $reboot = $true }
        elseif ($instRes.ExitCode -ne 0 -and $instRes.ExitCode -ne 259) {
            throw ("Driver bind failed for {0} -> {1} (NewDev={2}, PnpUtil={3})" -f $HardwareId, (Split-Path -Leaf $fullInf), $rc, $instRes.ExitCode)
        }
    }

    return [PSCustomObject]@{
        RebootRequired = $reboot
        ForceBindError = [int]$rc
        UsedFallback   = $usedFallback
    }
}

function Test-NuddcPublicKsChildMatchesStaged {
    <#
    .SYNOPSIS
        Strictly verifies that a live KS child PDO (NUDDC_ENUM\VID_20B1&PID_3066&KS) is
        healthy (OK, ProblemCode=0, Started, !NeedRestart, Class=MEDIA, Service=nuddc_ks)
        and its live DriverStore package matches OriginalInf==nuddc_ks.inf + .inf SHA-256
        + .sys SHA-256 (plus exact oemXX.inf when -RequireExactOemInf is set).
        NEVER returns $true on empty StagedKsOemInf or empty expected hashes.
    #>
    param(
        [Parameter(Mandatory = $true)]$KsChildDevice,
        [AllowEmptyString()][string]$StagedKsOemInf = '',
        [AllowEmptyString()][string]$ExpectedInfSha256 = '',
        [AllowEmptyString()][string]$ExpectedSysSha256 = '',
        [switch]$RequireExactOemInf,
        [object]$DriverStorePackageInfo = $null
    )
    if ($null -eq $KsChildDevice) { return $false }

    # Hard guard: empty staged OEM or empty/malformed hashes NEVER count as a match.
    if ([string]::IsNullOrWhiteSpace($StagedKsOemInf)) { return $false }
    if ([string]::IsNullOrWhiteSpace($ExpectedInfSha256) -or ($ExpectedInfSha256 -notmatch '^[0-9A-Fa-f]{64}$')) { return $false }
    if ([string]::IsNullOrWhiteSpace($ExpectedSysSha256) -or ($ExpectedSysSha256 -notmatch '^[0-9A-Fa-f]{64}$')) { return $false }

    $stagedOem = (Split-Path -Leaf $StagedKsOemInf.Trim()).ToLowerInvariant()
    if ([string]::IsNullOrWhiteSpace($stagedOem)) { return $false }

    if ($KsChildDevice.PSObject.Properties['Present'] -and (-not [bool]$KsChildDevice.Present)) { return $false }
    if (-not $KsChildDevice.PSObject.Properties['Status'] -or ([string]$KsChildDevice.Status -ne 'OK')) { return $false }
    if (-not $KsChildDevice.PSObject.Properties['ProblemCode'] -or ([int]$KsChildDevice.ProblemCode -ne 0)) { return $false }
    if (-not $KsChildDevice.PSObject.Properties['IsStarted'] -or (-not [bool]$KsChildDevice.IsStarted)) { return $false }
    if ($KsChildDevice.PSObject.Properties['NeedRestart'] -and [bool]$KsChildDevice.NeedRestart) { return $false }
    if (-not $KsChildDevice.PSObject.Properties['Class'] -or ([string]$KsChildDevice.Class -ine 'MEDIA')) { return $false }

    $kSvc = (Get-NuddcDeviceServiceName -Device $KsChildDevice)
    if ($kSvc -ine $script:NuddcKsServiceName) { return $false }

    $rawBoundInf = if ($KsChildDevice.PSObject.Properties['DriverInfPath'] -and $KsChildDevice.DriverInfPath) {
        ([string]$KsChildDevice.DriverInfPath).Trim()
    } else { '' }
    if ([string]::IsNullOrWhiteSpace($rawBoundInf)) { return $false }
    $boundOem = (Split-Path -Leaf $rawBoundInf).ToLowerInvariant()
    if ([string]::IsNullOrWhiteSpace($boundOem)) { return $false }

    if ($RequireExactOemInf.IsPresent -and ($boundOem -ine $stagedOem)) { return $false }

    $pkg = if ($null -ne $DriverStorePackageInfo) {
        $DriverStorePackageInfo
    } else {
        Get-NuddcPublicDriverStorePackageInfo -OemInf $boundOem -ExpectedSysFileName $script:NuddcKsSysName
    }
    if ($null -eq $pkg) { return $false }

    if (-not $pkg.PSObject.Properties['OriginalInf'] -or ([string]$pkg.OriginalInf -ine 'nuddc_ks.inf')) { return $false }
    if (-not $pkg.PSObject.Properties['InfSha256'] -or ([string]$pkg.InfSha256 -ine $ExpectedInfSha256)) { return $false }
    $sysExists = if ($pkg.PSObject.Properties['SysExists']) { [bool]$pkg.SysExists } else { $false }
    if (-not $sysExists) { return $false }
    if (-not $pkg.PSObject.Properties['SysSha256'] -or ([string]$pkg.SysSha256 -ine $ExpectedSysSha256)) { return $false }

    if ($RequireExactOemInf.IsPresent) {
        if (-not $pkg.PSObject.Properties['OemInf'] -or ([string]$pkg.OemInf -ine $stagedOem)) { return $false }
    }

    return $true
}

function Assert-NuddcPublicLiveDriverStorePackageMatches {
    <#
    .SYNOPSIS
        CRITICAL POST-BIND / PRE-PURGE INTEGRITY GATE.
        Resolves the live bound DriverInfPath for every NU-DDC parent (and Hybrid KS child)
        into DriverStore and asserts exact .inf + .sys SHA-256 match against the signed files
        in $PkgDir. Throws immediately on any mismatch.
    #>
    param(
        [Parameter(Mandatory = $true)][ValidateSet('Hybrid', 'Direct')][string]$Edition,
        [Parameter(Mandatory = $true)][string]$PkgDir,
        [string[]]$ParentInstanceIds = @(),
        [string]$ExpectedParentOemInf = '',
        [string]$ExpectedKsOemInf = '',
        [object[]]$ParentDevices = $null,
        [object[]]$KsChildDevices = $null,
        [hashtable]$DriverStorePackageMap = $null
    )
    $parentInfName = if ($Edition -eq 'Hybrid') { 'nuddc_hybrid.inf' } else { 'nuddc_direct.inf' }
    $parentInfPath = Join-Path $PkgDir $parentInfName
    $parentSysPath = Join-Path $PkgDir $script:NuddcParentSysName
    $expParentInfSha = Get-NuddcPublicFileSha256 -Path $parentInfPath
    $expParentSysSha = Get-NuddcPublicFileSha256 -Path $parentSysPath

    $expKsInfSha = ''
    $expKsSysSha = ''
    if ($Edition -eq 'Hybrid') {
        $ksInfPath   = Join-Path $PkgDir 'nuddc_ks.inf'
        $ksSysPath   = Join-Path $PkgDir $script:NuddcKsSysName
        $expKsInfSha = Get-NuddcPublicFileSha256 -Path $ksInfPath
        $expKsSysSha = Get-NuddcPublicFileSha256 -Path $ksSysPath
    }

    $resolvePkg = {
        param([string]$OemKey, [string]$SysFile)
        if ($null -ne $DriverStorePackageMap) {
            if ($DriverStorePackageMap.ContainsKey($OemKey)) {
                return $DriverStorePackageMap[$OemKey]
            }
            foreach ($mapKey in @($DriverStorePackageMap.Keys)) {
                if ([string]$mapKey -ieq $OemKey) { return $DriverStorePackageMap[$mapKey] }
            }
            return $null
        }
        return (Get-NuddcPublicDriverStorePackageInfo -OemInf $OemKey -ExpectedSysFileName $SysFile)
    }

    $liveParents = if ($PSBoundParameters.ContainsKey('ParentDevices')) {
        if ($null -eq $ParentDevices) { @() } else { @($ParentDevices | Where-Object { $null -ne $_ }) }
    } else {
        @(Get-NuddcPresentTargetDevices | Where-Object { $null -ne $_ })
    }

    $checkedParents = New-Object System.Collections.Generic.List[object]
    if (@($ParentInstanceIds).Count -gt 0) {
        foreach ($reqId in @($ParentInstanceIds)) {
            $hit = @($liveParents | Where-Object { $_.PSObject.Properties['InstanceId'] -and ([string]$_.InstanceId -ieq $reqId) }) | Select-Object -First 1
            if ($null -eq $hit) {
                throw ("Live DriverStore SHA-256 verification failed: parent device '{0}' is not present." -f $reqId)
            }
            $checkedParents.Add($hit)
        }
    } else {
        foreach ($p in @($liveParents)) { $checkedParents.Add($p) }
    }

    if ($checkedParents.Count -eq 0) {
        throw ("Live DriverStore SHA-256 verification failed: no present NU-DDC parent device found for Edition '{0}'." -f $Edition)
    }

    $verifiedParentOems = New-Object System.Collections.Generic.List[string]
    $expParentOemNorm = if (-not [string]::IsNullOrWhiteSpace($ExpectedParentOemInf)) {
        (Split-Path -Leaf $ExpectedParentOemInf.Trim()).ToLowerInvariant()
    } else { '' }

    foreach ($pDev in @($checkedParents.ToArray())) {
        $parentInstId = if ($pDev.PSObject.Properties['InstanceId'] -and $pDev.InstanceId) { [string]$pDev.InstanceId } else { '<unknown>' }
        $pRaw = if ($pDev.PSObject.Properties['DriverInfPath'] -and $pDev.DriverInfPath) { ([string]$pDev.DriverInfPath).Trim() } else { '' }
        if ([string]::IsNullOrWhiteSpace($pRaw)) {
            throw ("Live DriverStore SHA-256 verification failed: parent device {0} has empty DriverInfPath." -f $parentInstId)
        }
        $pOem = (Split-Path -Leaf $pRaw).ToLowerInvariant()
        $pPkg = & $resolvePkg $pOem $script:NuddcParentSysName
        if ($null -eq $pPkg) {
            throw ("Live DriverStore SHA-256 verification failed: could not resolve DriverStore location for parent INF '{0}' on {1}." -f $pOem, $parentInstId)
        }
        if (-not $pPkg.PSObject.Properties['OriginalInf'] -or ([string]$pPkg.OriginalInf -ine $parentInfName)) {
            $actOrig = if ($pPkg.PSObject.Properties['OriginalInf']) { [string]$pPkg.OriginalInf } else { '<none>' }
            throw ("Live DriverStore SHA-256 verification failed for parent {0}: bound '{1}' resolves to '{2}' (expected '{3}')." -f $parentInstId, $pOem, $actOrig, $parentInfName)
        }
        $actInfSha = if ($pPkg.PSObject.Properties['InfSha256'] -and $pPkg.InfSha256) { [string]$pPkg.InfSha256 } else { '<empty>' }
        if ($actInfSha -ine $expParentInfSha) {
            throw ("Live DriverStore SHA-256 mismatch for parent {0} ({1} -> {2}): INF SHA-256 actual={3}, expected={4}." -f $parentInstId, $pOem, $parentInfName, $actInfSha, $expParentInfSha)
        }
        $actSysExists = if ($pPkg.PSObject.Properties['SysExists']) { [bool]$pPkg.SysExists } else { $false }
        $actSysSha    = if ($pPkg.PSObject.Properties['SysSha256'] -and $pPkg.SysSha256) { [string]$pPkg.SysSha256 } else { '<missing>' }
        if (-not $actSysExists -or ($actSysSha -ine $expParentSysSha)) {
            throw ("Live DriverStore SHA-256 mismatch for parent {0} ({1} -> {2}): stale/mismatched nuddc_drv.sys detected (actual={3}, expected={4})." -f $parentInstId, $pOem, $parentInfName, $actSysSha, $expParentSysSha)
        }
        if ($expParentOemNorm -and ($pOem -ine $expParentOemNorm)) {
            Write-Warning ("Parent {0} bound to {1} instead of staged {2}, but both .inf and nuddc_drv.sys SHA-256 match signed package." -f $parentInstId, $pOem, $expParentOemNorm)
        }
        if (-not $verifiedParentOems.Contains($pOem)) { $verifiedParentOems.Add($pOem) }
    }

    $verifiedKsOems = New-Object System.Collections.Generic.List[string]
    if ($Edition -eq 'Hybrid') {
        $liveKids = if ($PSBoundParameters.ContainsKey('KsChildDevices')) {
            if ($null -eq $KsChildDevices) { @() } else { @($KsChildDevices | Where-Object { $null -ne $_ }) }
        } else {
            @(Get-NuddcPresentKsChildDevices | Where-Object { $null -ne $_ })
        }
        if (@($liveKids).Count -lt $checkedParents.Count) {
            throw ("Live DriverStore SHA-256 verification failed: Hybrid WaveRT KS child count ({0}) is less than parent count ({1})." -f @($liveKids).Count, $checkedParents.Count)
        }
        $expKsOemNorm = if (-not [string]::IsNullOrWhiteSpace($ExpectedKsOemInf)) {
            (Split-Path -Leaf $ExpectedKsOemInf.Trim()).ToLowerInvariant()
        } else { '' }

        foreach ($kDev in @($liveKids)) {
            $ksInstId = if ($kDev.PSObject.Properties['InstanceId'] -and $kDev.InstanceId) { [string]$kDev.InstanceId } else { '<unknown>' }
            $kRaw = if ($kDev.PSObject.Properties['DriverInfPath'] -and $kDev.DriverInfPath) { ([string]$kDev.DriverInfPath).Trim() } else { '' }
            if ([string]::IsNullOrWhiteSpace($kRaw)) {
                throw ("Live DriverStore SHA-256 verification failed: Hybrid WaveRT KS child {0} has empty DriverInfPath." -f $ksInstId)
            }
            $kOem = (Split-Path -Leaf $kRaw).ToLowerInvariant()
            $kPkg = & $resolvePkg $kOem $script:NuddcKsSysName
            if ($null -eq $kPkg) {
                throw ("Live DriverStore SHA-256 verification failed: could not resolve DriverStore location for Hybrid WaveRT KS child INF '{0}' on {1}." -f $kOem, $ksInstId)
            }
            if (-not $kPkg.PSObject.Properties['OriginalInf'] -or ([string]$kPkg.OriginalInf -ine 'nuddc_ks.inf')) {
                $actOrig = if ($kPkg.PSObject.Properties['OriginalInf']) { [string]$kPkg.OriginalInf } else { '<none>' }
                throw ("Live DriverStore SHA-256 verification failed for Hybrid WaveRT KS child {0}: bound '{1}' resolves to '{2}' (expected 'nuddc_ks.inf')." -f $ksInstId, $kOem, $actOrig)
            }
            $actInfSha = if ($kPkg.PSObject.Properties['InfSha256'] -and $kPkg.InfSha256) { [string]$kPkg.InfSha256 } else { '<empty>' }
            if ($actInfSha -ine $expKsInfSha) {
                throw ("Live DriverStore SHA-256 mismatch for Hybrid WaveRT KS child {0} ({1} -> nuddc_ks.inf): INF SHA-256 actual={2}, expected={3}." -f $ksInstId, $kOem, $actInfSha, $expKsInfSha)
            }
            $actSysExists = if ($kPkg.PSObject.Properties['SysExists']) { [bool]$kPkg.SysExists } else { $false }
            $actSysSha    = if ($kPkg.PSObject.Properties['SysSha256'] -and $kPkg.SysSha256) { [string]$kPkg.SysSha256 } else { '<missing>' }
            if (-not $actSysExists -or ($actSysSha -ine $expKsSysSha)) {
                throw ("Live DriverStore SHA-256 mismatch for Hybrid WaveRT KS child {0} ({1} -> nuddc_ks.inf): stale/mismatched nuddc_ks.sys detected (actual={2}, expected={3})." -f $ksInstId, $kOem, $actSysSha, $expKsSysSha)
            }
            if ($expKsOemNorm -and ($kOem -ine $expKsOemNorm)) {
                Write-Warning ("Hybrid WaveRT KS child {0} bound to {1} instead of staged {2}, but both .inf and nuddc_ks.sys SHA-256 match signed package." -f $ksInstId, $kOem, $expKsOemNorm)
            }
            if (-not $verifiedKsOems.Contains($kOem)) { $verifiedKsOems.Add($kOem) }
        }
    }

    Write-Host ("[OK] Live DriverStore SHA-256 verified for {0} parent ({1}: {2}.. / nuddc_drv.sys {3}..)." -f $Edition, ($verifiedParentOems.ToArray() -join ', '), $expParentInfSha.Substring(0, 12), $expParentSysSha.Substring(0, 12)) -ForegroundColor Green
    if ($Edition -eq 'Hybrid') {
        Write-Host ("[OK] Live DriverStore SHA-256 verified for Hybrid WaveRT KS child ({0}: {1}.. / nuddc_ks.sys {2}..)." -f ($verifiedKsOems.ToArray() -join ', '), $expKsInfSha.Substring(0, 12), $expKsSysSha.Substring(0, 12)) -ForegroundColor Green
    }

    return [PSCustomObject]@{
        Edition         = $Edition
        Verified        = $true
        ParentOemInfs   = @($verifiedParentOems.ToArray())
        ParentInfName   = $parentInfName
        ParentInfSha256 = $expParentInfSha
        ParentSysSha256 = $expParentSysSha
        KsChildOemInfs  = @($verifiedKsOems.ToArray())
        KsInfSha256     = $expKsInfSha
        KsSysSha256     = $expKsSysSha
    }
}

function Get-NuddcPublicKsMmdevapiEndpointReport {
    <#
    .SYNOPSIS
        WMI-free SWD\MMDEVAPI render endpoint report strictly scoped to
        NUDDC_ENUM\VID_20B1&PID_3066&KS via direct HKLM MMDevices registry reads
        cross-referenced with cfgmgr32.dll.
    #>
    Ensure-NuddcNativeInterops
    $endpoints            = New-Object System.Collections.Generic.List[object]
    $activeGuids          = New-Object System.Collections.Generic.List[string]
    $disabledPresentGuids = New-Object System.Collections.Generic.List[string]
    $presentGuids         = New-Object System.Collections.Generic.List[string]
    $allGuids             = New-Object System.Collections.Generic.List[string]

    $scopePattern = '(?i)^(\{\d+\}\.)?NUDDC_ENUM\\VID_20B1&PID_3066&KS(\\|$)'
    $renderRoot = $null
    try {
        $renderRoot = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($script:NuddcMmDevicesRenderRegSubKey, $false)
        if ($null -ne $renderRoot) {
            $subNames = @($renderRoot.GetSubKeyNames())
            foreach ($guidKeyName in @($subNames)) {
                if ([string]::IsNullOrWhiteSpace($guidKeyName)) { continue }
                $epKey = $null
                $propKey = $null
                try {
                    $epKey = $renderRoot.OpenSubKey($guidKeyName, $false)
                    if ($null -eq $epKey) { continue }
                    $propKey = $epKey.OpenSubKey('Properties', $false)
                    if ($null -eq $propKey) { continue }

                    $rawEpDevIdObj = $propKey.GetValue($script:NuddcMmDevPropEndpointDevId, $null)
                    $rawEpDevId = if ($null -ne $rawEpDevIdObj) { ([string]$rawEpDevIdObj).Trim() } else { '' }
                    if ([string]::IsNullOrWhiteSpace($rawEpDevId)) { continue }
                    if ($rawEpDevId -notmatch $scopePattern) { continue }

                    $rawStateObj = $epKey.GetValue('DeviceState', $null)
                    $mmState = -1
                    if ($null -ne $rawStateObj) {
                        try { $mmState = [int]$rawStateObj } catch { $mmState = -1 }
                    }

                    $stateName = switch ($mmState) {
                        1           { 'ACTIVE' }
                        2           { 'DISABLED' }
                        0x10000001  { 'DISABLED(0x10000001)' }
                        4           { 'NOTPRESENT' }
                        0x10000004  { 'DISABLED_NOTPRESENT(0x10000004)' }
                        8           { 'UNPLUGGED' }
                        -1          { 'UNKNOWN' }
                        default     { '0x' + [Convert]::ToString($mmState, 16).ToUpperInvariant().PadLeft(8, '0') }
                    }

                    $guidLower = $guidKeyName.Trim().ToLowerInvariant()
                    $ksChildId = $rawEpDevId -replace '^\{\d+\}\.', ''
                    $swdQueryId = "SWD\MMDEVAPI\{0.0.0.00000000}.$guidKeyName"
                    $swdInfo = [NuddcPublicInterop]::QueryDevice($swdQueryId, $false)

                    $swdPresent = ($null -ne $swdInfo) -and [bool]$swdInfo.Present
                    $swdStatus  = if ($null -ne $swdInfo) { [string]$swdInfo.Status } else { 'Absent' }
                    $swdProb    = if ($null -ne $swdInfo) { [int]$swdInfo.ProblemCode } else { -1 }
                    $swdStarted = if ($null -ne $swdInfo) { [bool]$swdInfo.IsStarted } else { $false }
                    $swdCanonId = if ($null -ne $swdInfo -and -not [string]::IsNullOrEmpty($swdInfo.InstanceId)) { [string]$swdInfo.InstanceId } else { $swdQueryId }

                    $friendly = if ($null -ne $swdInfo -and -not [string]::IsNullOrEmpty($swdInfo.FriendlyName)) {
                        [string]$swdInfo.FriendlyName
                    } else {
                        $fnObj = $propKey.GetValue($script:NuddcMmDevPropFriendlyName, $null)
                        if ($null -ne $fnObj -and -not [string]::IsNullOrWhiteSpace([string]$fnObj)) {
                            [string]$fnObj
                        } else {
                            $ddObj = $propKey.GetValue($script:NuddcMmDevPropDeviceDesc, $null)
                            if ($null -ne $ddObj) { [string]$ddObj } else { '' }
                        }
                    }

                    $isActive   = ($mmState -eq 1)
                    $isDisabled = ($mmState -eq 2) -or ($mmState -eq 0x10000001)
                    $endpoints.Add([PSCustomObject]@{
                        EndpointGuid      = $guidLower
                        SwdInstanceId     = $swdCanonId
                        EndpointDeviceId  = $rawEpDevId
                        KsChildInstanceId = $ksChildId
                        MmDeviceState     = $mmState
                        StateName         = $stateName
                        IsActive          = $isActive
                        IsDisabled        = $isDisabled
                        SwdPresent        = $swdPresent
                        SwdStatus         = $swdStatus
                        SwdProblemCode    = $swdProb
                        SwdIsStarted      = $swdStarted
                        FriendlyName      = $friendly
                    })

                    if (-not $allGuids.Contains($guidLower)) { $allGuids.Add($guidLower) }
                    if ($isActive -and -not $activeGuids.Contains($guidLower)) { $activeGuids.Add($guidLower) }
                    if ($isDisabled -and $swdPresent -and -not $disabledPresentGuids.Contains($guidLower)) { $disabledPresentGuids.Add($guidLower) }
                    if ($swdPresent -and -not $presentGuids.Contains($guidLower)) { $presentGuids.Add($guidLower) }
                } catch {
                    # Ignore ACL-restricted or concurrently changing unrelated keys
                } finally {
                    if ($null -ne $propKey) { $propKey.Dispose() }
                    if ($null -ne $epKey) { $epKey.Dispose() }
                }
            }
        }
    } catch {
        Write-Warning ("Could not inspect MMDevices Audio Render registry: {0}" -f $_.Exception.Message)
    } finally {
        if ($null -ne $renderRoot) { $renderRoot.Dispose() }
    }

    $sortedActive          = @($activeGuids.ToArray() | Sort-Object -Unique)
    $sortedDisabledPresent = @($disabledPresentGuids.ToArray() | Sort-Object -Unique)
    $sortedPresent         = @($presentGuids.ToArray() | Sort-Object -Unique)
    $sortedAll             = @($allGuids.ToArray() | Sort-Object -Unique)

    return [PSCustomObject]@{
        TotalCount           = $endpoints.Count
        ActiveCount          = $sortedActive.Count
        DisabledPresentCount = $sortedDisabledPresent.Count
        PresentCount         = $sortedPresent.Count
        ActiveGuids          = [string[]]$sortedActive
        DisabledPresentGuids = [string[]]$sortedDisabledPresent
        PresentGuids         = [string[]]$sortedPresent
        AllGuids             = [string[]]$sortedAll
        Endpoints            = @($endpoints.ToArray())
    }
}

function Wait-NuddcPublicKsMmdevapiReady {
    <#
    .SYNOPSIS
        Polls Get-NuddcPublicKsMmdevapiEndpointReport until AudioEndpointBuilder settles
        for Hybrid ((ActiveCount + DisabledPresentCount) >= ExpectedActiveCount & PresentCount >= ExpectedActiveCount)
        or Direct (ActiveCount <= MaxAllowedCount & PresentCount <= MaxAllowedCount), then returns the latest report.
    #>
    param(
        [Parameter(Mandatory = $true)][ValidateSet('Hybrid', 'Direct')][string]$Edition,
        [int]$ExpectedActiveCount = 1,
        [int]$TimeoutSeconds = 8,
        [int]$PollIntervalMs = 250,
        [int]$MaxAllowedCount = 0
    )
    if ($TimeoutSeconds -lt 0) { $TimeoutSeconds = 0 }
    if ($PollIntervalMs -lt 50) { $PollIntervalMs = 50 }
    if ($MaxAllowedCount -lt 0) { $MaxAllowedCount = 0 }

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $report = $null
    while ($true) {
        $report = Get-NuddcPublicKsMmdevapiEndpointReport
        $disPres = if ($report.PSObject.Properties['DisabledPresentCount'] -and $null -ne $report.DisabledPresentCount) { [int]$report.DisabledPresentCount } else { 0 }
        $ready = if ($Edition -eq 'Hybrid') {
            (($report.ActiveCount + $disPres) -ge $ExpectedActiveCount) -and ($report.PresentCount -ge $ExpectedActiveCount)
        } else {
            ($report.ActiveCount -le $MaxAllowedCount) -and ($report.PresentCount -le $MaxAllowedCount)
        }
        if ($ready) { break }
        if ($sw.Elapsed.TotalSeconds -ge $TimeoutSeconds) { break }
        Start-Sleep -Milliseconds $PollIntervalMs
    }
    $sw.Stop()
    return $report
}

function ConvertTo-NuddcPublicMmdevapiSummary {
    param([object]$ReportObj)
    if ($null -eq $ReportObj) { return $null }

    $eps = @()
    if ($ReportObj.PSObject.Properties['Endpoints'] -and $null -ne $ReportObj.Endpoints) {
        $eps = @($ReportObj.Endpoints | Where-Object { $null -ne $_ })
    }

    $activeGuids = New-Object System.Collections.Generic.List[string]
    if ($ReportObj.PSObject.Properties['ActiveGuids'] -and $null -ne $ReportObj.ActiveGuids) {
        foreach ($g in @($ReportObj.ActiveGuids)) {
            if (-not [string]::IsNullOrWhiteSpace([string]$g)) {
                $gn = ([string]$g).Trim().ToLowerInvariant()
                if (-not $activeGuids.Contains($gn)) { $activeGuids.Add($gn) }
            }
        }
    } elseif ($eps.Count -gt 0) {
        foreach ($ep in @($eps)) {
            $isAct = ($ep.PSObject.Properties['MmDeviceState'] -and ([int]$ep.MmDeviceState -eq 1)) -or
                     ($ep.PSObject.Properties['IsActive'] -and [bool]$ep.IsActive)
            if ($isAct -and $ep.PSObject.Properties['EndpointGuid'] -and -not [string]::IsNullOrWhiteSpace([string]$ep.EndpointGuid)) {
                $gn = ([string]$ep.EndpointGuid).Trim().ToLowerInvariant()
                if (-not $activeGuids.Contains($gn)) { $activeGuids.Add($gn) }
            }
        }
    }

    $disabledPresentGuids = New-Object System.Collections.Generic.List[string]
    if ($ReportObj.PSObject.Properties['DisabledPresentGuids'] -and $null -ne $ReportObj.DisabledPresentGuids) {
        foreach ($g in @($ReportObj.DisabledPresentGuids)) {
            if (-not [string]::IsNullOrWhiteSpace([string]$g)) {
                $gn = ([string]$g).Trim().ToLowerInvariant()
                if (-not $disabledPresentGuids.Contains($gn)) { $disabledPresentGuids.Add($gn) }
            }
        }
    } elseif ($eps.Count -gt 0) {
        foreach ($ep in @($eps)) {
            $epDis = ($ep.PSObject.Properties['IsDisabled'] -and [bool]$ep.IsDisabled) -or
                     ($ep.PSObject.Properties['MmDeviceState'] -and (([int]$ep.MmDeviceState -eq 2) -or ([int]$ep.MmDeviceState -eq 0x10000001)))
            $epPres = $ep.PSObject.Properties['SwdPresent'] -and [bool]$ep.SwdPresent
            if ($epDis -and $epPres -and $ep.PSObject.Properties['EndpointGuid'] -and -not [string]::IsNullOrWhiteSpace([string]$ep.EndpointGuid)) {
                $gn = ([string]$ep.EndpointGuid).Trim().ToLowerInvariant()
                if (-not $disabledPresentGuids.Contains($gn)) { $disabledPresentGuids.Add($gn) }
            }
        }
    }

    $presentGuids = New-Object System.Collections.Generic.List[string]
    if ($ReportObj.PSObject.Properties['PresentGuids'] -and $null -ne $ReportObj.PresentGuids) {
        foreach ($g in @($ReportObj.PresentGuids)) {
            if (-not [string]::IsNullOrWhiteSpace([string]$g)) {
                $gn = ([string]$g).Trim().ToLowerInvariant()
                if (-not $presentGuids.Contains($gn)) { $presentGuids.Add($gn) }
            }
        }
    } elseif ($eps.Count -gt 0) {
        foreach ($ep in @($eps)) {
            if ($ep.PSObject.Properties['SwdPresent'] -and [bool]$ep.SwdPresent -and
                $ep.PSObject.Properties['EndpointGuid'] -and -not [string]::IsNullOrWhiteSpace([string]$ep.EndpointGuid)) {
                $gn = ([string]$ep.EndpointGuid).Trim().ToLowerInvariant()
                if (-not $presentGuids.Contains($gn)) { $presentGuids.Add($gn) }
            }
        }
    }

    $activeCount = if ($ReportObj.PSObject.Properties['ActiveCount'] -and $null -ne $ReportObj.ActiveCount) {
        [int]$ReportObj.ActiveCount
    } elseif ($activeGuids.Count -gt 0) {
        $activeGuids.Count
    } else {
        @($eps | Where-Object {
            ($_.PSObject.Properties['MmDeviceState'] -and ([int]$_.MmDeviceState -eq 1)) -or
            ($_.PSObject.Properties['IsActive'] -and [bool]$_.IsActive)
        }).Count
    }

    $disabledPresentCount = if ($ReportObj.PSObject.Properties['DisabledPresentCount'] -and $null -ne $ReportObj.DisabledPresentCount) {
        [int]$ReportObj.DisabledPresentCount
    } elseif ($disabledPresentGuids.Count -gt 0) {
        $disabledPresentGuids.Count
    } else {
        @($eps | Where-Object {
            (($_.PSObject.Properties['IsDisabled'] -and [bool]$_.IsDisabled) -or
             ($_.PSObject.Properties['MmDeviceState'] -and (([int]$_.MmDeviceState -eq 2) -or ([int]$_.MmDeviceState -eq 0x10000001)))) -and
            ($_.PSObject.Properties['SwdPresent'] -and [bool]$_.SwdPresent)
        }).Count
    }

    $presentCount = if ($ReportObj.PSObject.Properties['PresentCount'] -and $null -ne $ReportObj.PresentCount) {
        [int]$ReportObj.PresentCount
    } elseif ($presentGuids.Count -gt 0) {
        $presentGuids.Count
    } else {
        @($eps | Where-Object { $_.PSObject.Properties['SwdPresent'] -and [bool]$_.SwdPresent }).Count
    }

    $totalCount = if ($ReportObj.PSObject.Properties['TotalCount'] -and $null -ne $ReportObj.TotalCount) {
        [int]$ReportObj.TotalCount
    } elseif ($eps.Count -gt 0) {
        $eps.Count
    } else {
        [Math]::Max($activeCount, $presentCount)
    }

    return [PSCustomObject]@{
        TotalCount           = $totalCount
        ActiveCount          = $activeCount
        DisabledPresentCount = $disabledPresentCount
        PresentCount         = $presentCount
        ActiveGuids          = [string[]]@($activeGuids.ToArray() | Sort-Object -Unique)
        DisabledPresentGuids = [string[]]@($disabledPresentGuids.ToArray() | Sort-Object -Unique)
        PresentGuids         = [string[]]@($presentGuids.ToArray() | Sort-Object -Unique)
    }
}

function Test-NuddcPublicKsMmdevapiEndpoints {
    <#
    .SYNOPSIS
        Verification gate for SWD\MMDEVAPI render endpoints under NUDDC_ENUM\VID_20B1&PID_3066&KS.
        - Hybrid: requires PresentCount >= ExpectedActiveCount; supports user-disabled
                  (DeviceState=2 / 0x10000001) endpoints with WARN instead of hard fail;
                  allows pre-existing zombies with 0 new increase (WARN) across both
                  Hybrid->Hybrid and Direct->Hybrid; fails on missing devnodes or any zombie increase.
        - Direct: requires 0 active AND 0 present (or <= pre-existing zombie ceiling when
                  BaselineReport proves 0 new zombies after NUDDC_ENUM unplug, emitting WARN).
    #>
    param(
        [Parameter(Mandatory = $true)][ValidateSet('Hybrid', 'Direct')][string]$Edition,
        [object]$Report = $null,
        [object]$BaselineReport = $null,
        [int]$ExpectedActiveCount = 1,
        [bool]$PriorKsChildPresent = $true,
        [int]$PriorParentCount = 1,
        [switch]$ThrowOnFailure
    )
    if ($null -eq $Report) {
        $Report = Get-NuddcPublicKsMmdevapiEndpointReport
    }
    if ($PriorParentCount -lt 0) { $PriorParentCount = 0 }

    $cur  = ConvertTo-NuddcPublicMmdevapiSummary -ReportObj $Report
    $base = if ($null -ne $BaselineReport) { ConvertTo-NuddcPublicMmdevapiSummary -ReportObj $BaselineReport } else { $null }

    $passed   = $true
    $status   = 'PASS'
    $warnings = New-Object System.Collections.Generic.List[string]
    $failures = New-Object System.Collections.Generic.List[string]

    $preservedGuids = New-Object System.Collections.Generic.List[string]
    $newActiveGuids = New-Object System.Collections.Generic.List[string]
    $guidPreserved  = $false

    if ($null -ne $base) {
        $baseSet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
        foreach ($bg in @($base.ActiveGuids)) { [void]$baseSet.Add($bg) }
        foreach ($cg in @($cur.ActiveGuids)) {
            if ($baseSet.Contains($cg)) {
                $preservedGuids.Add($cg)
            } else {
                $newActiveGuids.Add($cg)
            }
        }
        if (@($base.ActiveGuids).Count -gt 0 -and $preservedGuids.Count -gt 0) {
            if ($preservedGuids.Count -eq @($base.ActiveGuids).Count -and @($cur.ActiveGuids).Count -eq @($base.ActiveGuids).Count) {
                $guidPreserved = $true
            }
        }
    }

    $activeDelta  = if ($null -ne $base) { $cur.ActiveCount - $base.ActiveCount } else { 0 }
    $presentDelta = if ($null -ne $base) { $cur.PresentCount - $base.PresentCount } else { 0 }

    if ($Edition -eq 'Hybrid') {
        $effectiveReadyCount = $cur.ActiveCount + $cur.DisabledPresentCount

        $maxAllowedActive = $ExpectedActiveCount
        $maxAllowedPresent = $ExpectedActiveCount
        if ($null -ne $base) {
            if ($PriorKsChildPresent) {
                $maxAllowedActive  = [Math]::Max($ExpectedActiveCount, $base.ActiveCount)
                $maxAllowedPresent = [Math]::Max($ExpectedActiveCount, $base.PresentCount)
            } else {
                # Prior mode had no live NUDDC_ENUM child; any baseline endpoint was already a pre-existing zombie.
                $maxAllowedActive  = $base.ActiveCount + $ExpectedActiveCount
                $maxAllowedPresent = $base.PresentCount + $ExpectedActiveCount
            }
        }

        if ($cur.PresentCount -lt $ExpectedActiveCount) {
            $passed = $false
            $status = 'FAIL'
            $failures.Add(("SWD\MMDEVAPI Hybrid gate failed: only {0} present SWD\MMDEVAPI devnode(s) under NUDDC_ENUM\VID_20B1&PID_3066&KS (expected at least {1}; Active={2}, DisabledPresent={3})." -f $cur.PresentCount, $ExpectedActiveCount, $cur.ActiveCount, $cur.DisabledPresentCount))
        } elseif ($cur.ActiveCount -lt $ExpectedActiveCount) {
            if ($effectiveReadyCount -ge $ExpectedActiveCount) {
                if ($cur.PresentCount -gt $maxAllowedPresent) {
                    $passed = $false
                    $status = 'FAIL'
                    $deltaDesc = if ($null -ne $base) {
                        "baseline Present=$($base.PresentCount) -> current Present=$($cur.PresentCount) (allowed ceiling=$maxAllowedPresent)"
                    } else {
                        "current Present=$($cur.PresentCount) (expected $ExpectedActiveCount)"
                    }
                    $failures.Add(("SWD\MMDEVAPI Hybrid gate failed: present SWD\MMDEVAPI devnode increase detected ({0})." -f $deltaDesc))
                } else {
                    $status = 'WARN'
                    $disWarn = ("NU-DDC WASAPI playback endpoint is present but disabled in Windows Sound Settings (Active={0}, DisabledPresent={1}, Present={2}, expected {3}). Re-enable it in Windows Sound Settings if you need WASAPI playback." -f $cur.ActiveCount, $cur.DisabledPresentCount, $cur.PresentCount, $ExpectedActiveCount)
                    $warnings.Add($disWarn)
                    Write-Warning $disWarn
                }
            } else {
                $passed = $false
                $status = 'FAIL'
                $failures.Add(("SWD\MMDEVAPI Hybrid gate failed: only {0} active (MmDeviceState=1) SWD\MMDEVAPI render endpoint(s) under NUDDC_ENUM\VID_20B1&PID_3066&KS (expected {1}; DisabledPresent={2}, Present={3})." -f $cur.ActiveCount, $ExpectedActiveCount, $cur.DisabledPresentCount, $cur.PresentCount))
            }
        } elseif ($cur.ActiveCount -eq $ExpectedActiveCount) {
            if ($cur.PresentCount -gt $ExpectedActiveCount) {
                if ($cur.PresentCount -le $maxAllowedPresent) {
                    $status = 'WARN'
                    $warnMsg = ("Pre-existing extra present SWD\MMDEVAPI devnode(s) detected (Active={0}, Present={1}, allowed={2}, delta={3})." -f $cur.ActiveCount, $cur.PresentCount, $maxAllowedPresent, $presentDelta)
                    $warnings.Add($warnMsg)
                    Write-Warning $warnMsg
                } else {
                    $passed = $false
                    $status = 'FAIL'
                    $deltaDesc = if ($null -ne $base) {
                        "baseline Present=$($base.PresentCount) -> current Present=$($cur.PresentCount) (allowed ceiling=$maxAllowedPresent)"
                    } else {
                        "current Present=$($cur.PresentCount) (expected $ExpectedActiveCount)"
                    }
                    $failures.Add(("SWD\MMDEVAPI Hybrid gate failed: extra/increased present SWD\MMDEVAPI devnode(s) detected ({0})." -f $deltaDesc))
                }
            }
            if ($passed) {
                $guidText = if (@($cur.ActiveGuids).Count -gt 0) { $cur.ActiveGuids -join ', ' } else { 'n/a' }
                if ($status -eq 'PASS') {
                    Write-Host ("[OK] Hybrid SWD\MMDEVAPI verification PASSED (Active={0}, Present={1}, GUID={2})." -f $cur.ActiveCount, $cur.PresentCount, $guidText) -ForegroundColor Green
                } else {
                    Write-Host ("[OK] Hybrid SWD\MMDEVAPI verification completed with warning (Active={0}, Present={1}, GUID={2})." -f $cur.ActiveCount, $cur.PresentCount, $guidText) -ForegroundColor Yellow
                }
                if ($guidPreserved) {
                    Write-Host ("[OK] Hybrid audio endpoint GUID preserved across switch: {0}" -f ($preservedGuids.ToArray() -join ', ')) -ForegroundColor Green
                }
            }
        } else {
            # ActiveCount > ExpectedActiveCount
            if ($null -ne $base -and $cur.ActiveCount -le $maxAllowedActive -and $cur.PresentCount -le $maxAllowedPresent) {
                $status = 'WARN'
                $warnMsg = ("Pre-existing zombie SWD\MMDEVAPI endpoints detected before switch (Active={0} -> {1}, Present={2} -> {3}, allowed={4}/{5}). No new zombie endpoint was created by this switch." -f $base.ActiveCount, $cur.ActiveCount, $base.PresentCount, $cur.PresentCount, $maxAllowedActive, $maxAllowedPresent)
                $warnings.Add($warnMsg)
                Write-Warning $warnMsg
                if ($guidPreserved) {
                    Write-Host ("[INFO] Existing active endpoint GUID(s) remained unchanged: {0}" -f ($preservedGuids.ToArray() -join ', ')) -ForegroundColor DarkGray
                }
            } else {
                $passed = $false
                $status = 'FAIL'
                $deltaDesc = if ($null -ne $base) {
                    "baseline Active=$($base.ActiveCount)/Present=$($base.PresentCount) -> current Active=$($cur.ActiveCount)/Present=$($cur.PresentCount) (allowed ceiling=$maxAllowedActive/$maxAllowedPresent, ActiveDelta=$activeDelta, PresentDelta=$presentDelta)"
                } else {
                    "current Active=$($cur.ActiveCount)/Present=$($cur.PresentCount) (expected $ExpectedActiveCount)"
                }
                $guidText = if (@($cur.ActiveGuids).Count -gt 0) { $cur.ActiveGuids -join ', ' } else { 'n/a' }
                $failures.Add(("SWD\MMDEVAPI Hybrid gate failed: zombie SWD\MMDEVAPI endpoint increase detected ({0}; ActiveGuids={1})." -f $deltaDesc, $guidText))
            }
        }
    } else {
        # Direct (ASIO-only): 0 active AND 0 present, or <= pre-existing zombie ceiling when baseline proves no new zombie
        $directMaxActive  = 0
        $directMaxPresent = 0
        if ($null -ne $base) {
            if ($PriorKsChildPresent) {
                $directMaxActive  = [Math]::Max(0, $base.ActiveCount - $PriorParentCount)
                $directMaxPresent = [Math]::Max(0, $base.PresentCount - $PriorParentCount)
            } else {
                $directMaxActive  = $base.ActiveCount
                $directMaxPresent = $base.PresentCount
            }
        }

        if ($cur.ActiveCount -eq 0 -and $cur.PresentCount -eq 0) {
            Write-Host '[OK] Direct SWD\MMDEVAPI verification PASSED (Active=0, Present=0, zero WASAPI endpoints).' -ForegroundColor Green
        } elseif ($null -ne $base -and $cur.ActiveCount -le $directMaxActive -and $cur.PresentCount -le $directMaxPresent) {
            $status = 'WARN'
            $warnMsg = ("Pre-existing zombie SWD\MMDEVAPI endpoint(s) remain after switching to Direct (Active={0} -> {1}, Present={2} -> {3}, allowed={4}/{5}). NUDDC_ENUM is unplugged and no new zombie was created; reboot Windows to clear pre-existing stale endpoints." -f $base.ActiveCount, $cur.ActiveCount, $base.PresentCount, $cur.PresentCount, $directMaxActive, $directMaxPresent)
            $warnings.Add($warnMsg)
            Write-Warning $warnMsg
        } else {
            if ($cur.ActiveCount -gt $directMaxActive) {
                $passed = $false
                $status = 'FAIL'
                $guidText = if (@($cur.ActiveGuids).Count -gt 0) { $cur.ActiveGuids -join ', ' } else { 'n/a' }
                $failures.Add(("Direct SWD\MMDEVAPI verification failed: found {0} active (MmDeviceState=1) NUDDC_ENUM endpoint(s) (expected <= {1}; GUIDs={2})." -f $cur.ActiveCount, $directMaxActive, $guidText))
            }
            if ($cur.PresentCount -gt $directMaxPresent) {
                $passed = $false
                $status = 'FAIL'
                $guidText = if (@($cur.PresentGuids).Count -gt 0) { $cur.PresentGuids -join ', ' } else { 'n/a' }
                $failures.Add(("Direct SWD\MMDEVAPI verification failed: found {0} present SWD\MMDEVAPI NUDDC_ENUM devnode(s) (expected <= {1}; GUIDs={2})." -f $cur.PresentCount, $directMaxPresent, $guidText))
            }
        }
    }

    if (-not $passed) {
        foreach ($f in @($failures.ToArray())) {
            Write-Host ("[FAIL] {0}" -f $f) -ForegroundColor Red
        }
    }

    $result = [PSCustomObject]@{
        Edition              = $Edition
        Passed               = $passed
        Status               = $status
        ActiveCount          = $cur.ActiveCount
        DisabledPresentCount = $cur.DisabledPresentCount
        PresentCount         = $cur.PresentCount
        TotalCount           = $cur.TotalCount
        BaselineActiveCount  = if ($null -ne $base) { $base.ActiveCount } else { -1 }
        BaselinePresentCount = if ($null -ne $base) { $base.PresentCount } else { -1 }
        ActiveDelta          = $activeDelta
        GuidPreserved        = $guidPreserved
        PreservedGuids       = @($preservedGuids.ToArray())
        ActiveGuids          = @($cur.ActiveGuids)
        DisabledPresentGuids = @($cur.DisabledPresentGuids)
        PresentGuids         = @($cur.PresentGuids)
        NewActiveGuids       = @($newActiveGuids.ToArray())
        Warnings             = @($warnings.ToArray())
        Failures             = @($failures.ToArray())
        Report               = $Report
    }

    if (-not $passed -and $ThrowOnFailure.IsPresent) {
        throw ($failures.ToArray() -join ' | ')
    }
    return $result
}

function Get-NuddcPublicPreSwitchState {
    <#
    .SYNOPSIS
        Captures a read-only pre-switch snapshot (bound parent/KS DriverStore paths,
        previous edition, EnableWasapiChild, and baseline SWD\MMDEVAPI report) so
        install_or_switch.ps1 can safely restore the previously bound custom edition
        on switch failure without ever passing /uninstall to nuddc_ks.inf.
    #>
    param(
        [object[]]$ParentDevices = $null
    )
    $liveParents = if ($PSBoundParameters.ContainsKey('ParentDevices') -and $null -ne $ParentDevices) {
        @($ParentDevices | Where-Object { $null -ne $_ })
    } else {
        @(Get-NuddcPresentTargetDevices | Where-Object { $null -ne $_ })
    }
    $liveKids = @(Get-NuddcPresentKsChildDevices | Where-Object { $null -ne $_ })

    $parentWasNuddc = $false
    $prevEdition = ''
    $parentOem = ''
    $parentDsInf = ''
    $prevEnableWasapi = -1

    if (@($liveParents).Count -gt 0) {
        $p0 = $liveParents[0]
        $pSvc = (Get-NuddcDeviceServiceName -Device $p0)
        $parentWasNuddc = ($pSvc -ieq $script:NuddcServiceName)

        if ($p0.PSObject.Properties['InstanceId'] -and $p0.InstanceId) {
            $devParamPath = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($p0.InstanceId)\Device Parameters"
            $ewProps = Get-ItemProperty -LiteralPath $devParamPath -Name 'EnableWasapiChild' -ErrorAction SilentlyContinue
            if ($ewProps -and ($ewProps.PSObject.Properties.Name -contains 'EnableWasapiChild') -and $null -ne $ewProps.EnableWasapiChild) {
                $prevEnableWasapi = [int]$ewProps.EnableWasapiChild
            }
        }

        if ($parentWasNuddc -and $p0.PSObject.Properties['DriverInfPath'] -and $p0.DriverInfPath) {
            $parentOem = (Split-Path -Leaf ([string]$p0.DriverInfPath).Trim()).ToLowerInvariant()
            $pPkg = Get-NuddcPublicDriverStorePackageInfo -OemInf $parentOem -ExpectedSysFileName $script:NuddcParentSysName
            if ($null -ne $pPkg) {
                $parentDsInf = $pPkg.DriverStoreInf
                if ($pPkg.OriginalInf -ieq 'nuddc_hybrid.inf') {
                    $prevEdition = 'Hybrid'
                } elseif ($pPkg.OriginalInf -ieq 'nuddc_direct.inf' -or $pPkg.OriginalInf -ieq 'nuddc_asio_only.inf') {
                    $prevEdition = 'Direct'
                } elseif ($prevEnableWasapi -eq 1) {
                    $prevEdition = 'Hybrid'
                } elseif ($prevEnableWasapi -eq 0) {
                    $prevEdition = 'Direct'
                }
            }
        }
    }

    $ksOem = ''
    $ksDsInf = ''
    if (@($liveKids).Count -gt 0) {
        $k0 = $liveKids[0]
        if ($k0.PSObject.Properties['DriverInfPath'] -and $k0.DriverInfPath) {
            $ksOem = (Split-Path -Leaf ([string]$k0.DriverInfPath).Trim()).ToLowerInvariant()
            $kPkg = Get-NuddcPublicDriverStorePackageInfo -OemInf $ksOem -ExpectedSysFileName $script:NuddcKsSysName
            if ($null -ne $kPkg -and $kPkg.OriginalInf -ieq 'nuddc_ks.inf') {
                $ksDsInf = $kPkg.DriverStoreInf
            }
        }
    }

    $baselineMm = Get-NuddcPublicKsMmdevapiEndpointReport

    return [PSCustomObject]@{
        ParentWasNuddcDrv          = $parentWasNuddc
        PreviousEdition            = $prevEdition
        ParentOemInf               = $parentOem
        ParentDriverStoreInf       = $parentDsInf
        KsChildPresent             = (@($liveKids).Count -gt 0)
        KsOemInf                   = $ksOem
        KsDriverStoreInf           = $ksDsInf
        PreviousEnableWasapiChild  = $prevEnableWasapi
        BaselineMmdevapiReport     = $baselineMm
        RollbackBackupDir          = ''
        BackupParentDriverStoreInf = ''
        BackupParentInfSha256      = ''
        BackupParentSysSha256      = ''
        BackupKsDriverStoreInf     = ''
        BackupKsInfSha256          = ''
        BackupKsSysSha256          = ''
    }
}

function Copy-NuddcPublicDriverStoreDirForRollback {
    param(
        [Parameter(Mandatory = $true)][string]$SourceDir,
        [Parameter(Mandatory = $true)][string]$DestinationDir
    )
    if (-not (Test-Path -LiteralPath $SourceDir -PathType Container)) {
        throw ("Source DriverStore directory not found: {0}" -f $SourceDir)
    }
    [void][System.IO.Directory]::CreateDirectory($DestinationDir)
    $share = [System.IO.FileShare]::ReadWrite -bor [System.IO.FileShare]::Delete
    $entries = @(Get-ChildItem -LiteralPath $SourceDir -Force -ErrorAction Stop)
    foreach ($entry in @($entries)) {
        if (($entry.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { continue }
        if ($entry -is [System.IO.DirectoryInfo]) {
            Copy-NuddcPublicDriverStoreDirForRollback -SourceDir $entry.FullName -DestinationDir (Join-Path $DestinationDir $entry.Name)
            continue
        }
        if ($entry.Extension -ieq '.pnf') { continue }
        $dstFile = Join-Path $DestinationDir $entry.Name
        $inStream = [System.IO.File]::Open($entry.FullName, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, $share)
        try {
            $outStream = [System.IO.File]::Create($dstFile)
            try {
                $inStream.CopyTo($outStream)
            } finally {
                $outStream.Dispose()
            }
        } finally {
            $inStream.Dispose()
        }
    }
}

function Remove-NuddcPublicRollbackBackup {
    param(
        [AllowEmptyString()][string]$BackupDir = ''
    )
    if ([string]::IsNullOrWhiteSpace($BackupDir)) { return }
    try {
        $fullDir = Resolve-NuddcPublicFullPath -Path $BackupDir
        $leaf = Split-Path -Leaf $fullDir
        if ($leaf -notmatch '^nuddc_rollback_[0-9]+_[0-9A-Fa-f]{12}$') {
            Write-Warning ("Refusing to delete unexpected rollback backup path: {0}" -f $fullDir)
            return
        }
        if (Test-Path -LiteralPath $fullDir -PathType Container) {
            Remove-Item -LiteralPath $fullDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    } catch {
        Write-Warning ("Could not remove temporary rollback backup '{0}': {1}" -f $BackupDir, $_.Exception.Message)
    }
}

function Backup-NuddcPublicCustomDriverStoreForRollback {
    <#
    .SYNOPSIS
        Copies ONLY currently bound custom NU-DDC DriverStore folder(s) (parent
        nuddc_hybrid.inf / nuddc_direct.inf / nuddc_asio_only.inf / nuddc_drv.inf
        + live nuddc_ks.inf when Hybrid) into a temporary rollback backup folder
        under $env:TEMP so Invoke-NuddcPublicSafeRollbackRestore can re-stage and
        restore them if TA-T1-6 same-INF collision release deletes the live
        DriverStore\FileRepository folder before a later error aborts switching.
        NEVER copies, exports, or touches third-party OEM drivers.
    #>
    param(
        [Parameter(Mandatory = $true)]$PreSwitchState,
        [string]$BackupRootParent = ''
    )
    if ($null -eq $PreSwitchState -or
        (-not $PreSwitchState.PSObject.Properties['ParentWasNuddcDrv']) -or
        (-not [bool]$PreSwitchState.ParentWasNuddcDrv)) {
        return [PSCustomObject]@{
            BackedUp        = $false
            BackupDir       = ''
            BackupParentInf = ''
            BackupKsInf     = ''
            Message         = 'Previous driver is not custom nuddc_drv; refusing to back up non-custom driver.'
        }
    }

    $parentDsInf = if ($PreSwitchState.PSObject.Properties['ParentDriverStoreInf'] -and $PreSwitchState.ParentDriverStoreInf) {
        [string]$PreSwitchState.ParentDriverStoreInf
    } else { '' }
    if ([string]::IsNullOrWhiteSpace($parentDsInf) -or (-not (Test-Path -LiteralPath $parentDsInf -PathType Leaf))) {
        return [PSCustomObject]@{
            BackedUp        = $false
            BackupDir       = ''
            BackupParentInf = ''
            BackupKsInf     = ''
            Message         = 'Bound custom parent DriverStore INF not found on disk.'
        }
    }

    $parentLeaf = (Split-Path -Leaf $parentDsInf).ToLowerInvariant()
    if (@($script:NuddcCustomParentInfNames) -notcontains $parentLeaf) {
        return [PSCustomObject]@{
            BackedUp        = $false
            BackupDir       = ''
            BackupParentInf = ''
            BackupKsInf     = ''
            Message         = ("Refusing to back up non-custom parent INF '{0}'." -f $parentLeaf)
        }
    }

    $parentDsDir = Split-Path -Parent $parentDsInf
    if ([string]::IsNullOrWhiteSpace($parentDsDir) -or (-not (Test-Path -LiteralPath $parentDsDir -PathType Container))) {
        return [PSCustomObject]@{
            BackedUp        = $false
            BackupDir       = ''
            BackupParentInf = ''
            BackupKsInf     = ''
            Message         = 'Bound custom parent DriverStore folder not found on disk.'
        }
    }

    $tempBase = if (-not [string]::IsNullOrWhiteSpace($BackupRootParent)) {
        Resolve-NuddcPublicFullPath -Path $BackupRootParent
    } else {
        [System.IO.Path]::GetTempPath()
    }
    $backupDirName = "nuddc_rollback_{0}_{1}" -f $PID, ([Guid]::NewGuid().ToString('N').Substring(0, 12))
    $backupDir = Join-Path $tempBase $backupDirName

    $backupParentInf = ''
    $backupParentInfSha = ''
    $backupParentSysSha = ''
    $backupKsInf = ''
    $backupKsInfSha = ''
    $backupKsSysSha = ''

    try {
        [void][System.IO.Directory]::CreateDirectory($backupDir)
        $parentDstDir = Join-Path $backupDir 'parent'
        Copy-NuddcPublicDriverStoreDirForRollback -SourceDir $parentDsDir -DestinationDir $parentDstDir

        $candParentInf = Join-Path $parentDstDir $parentLeaf
        if (-not (Test-Path -LiteralPath $candParentInf -PathType Leaf)) {
            throw ("Backed-up parent INF missing after copy: {0}" -f $candParentInf)
        }
        $backupParentInf = $candParentInf
        try { $backupParentInfSha = Get-NuddcPublicFileSha256 -Path $backupParentInf } catch { $backupParentInfSha = '' }
        $bkParentSys = Join-Path $parentDstDir $script:NuddcParentSysName
        if (Test-Path -LiteralPath $bkParentSys -PathType Leaf) {
            try { $backupParentSysSha = Get-NuddcPublicFileSha256 -Path $bkParentSys } catch { $backupParentSysSha = '' }
        }

        $ksDsInf = if ($PreSwitchState.PSObject.Properties['KsDriverStoreInf'] -and $PreSwitchState.KsDriverStoreInf) {
            [string]$PreSwitchState.KsDriverStoreInf
        } else { '' }
        if (-not [string]::IsNullOrWhiteSpace($ksDsInf) -and (Test-Path -LiteralPath $ksDsInf -PathType Leaf)) {
            $ksLeaf = (Split-Path -Leaf $ksDsInf).ToLowerInvariant()
            if (@($script:NuddcCustomChildInfNames) -contains $ksLeaf) {
                $ksDsDir = Split-Path -Parent $ksDsInf
                if (-not [string]::IsNullOrWhiteSpace($ksDsDir) -and (Test-Path -LiteralPath $ksDsDir -PathType Container)) {
                    $ksDstDir = Join-Path $backupDir 'ks'
                    Copy-NuddcPublicDriverStoreDirForRollback -SourceDir $ksDsDir -DestinationDir $ksDstDir
                    $candKsInf = Join-Path $ksDstDir $ksLeaf
                    if (Test-Path -LiteralPath $candKsInf -PathType Leaf) {
                        $backupKsInf = $candKsInf
                        try { $backupKsInfSha = Get-NuddcPublicFileSha256 -Path $backupKsInf } catch { $backupKsInfSha = '' }
                        $bkKsSys = Join-Path $ksDstDir $script:NuddcKsSysName
                        if (Test-Path -LiteralPath $bkKsSys -PathType Leaf) {
                            try { $backupKsSysSha = Get-NuddcPublicFileSha256 -Path $bkKsSys } catch { $backupKsSysSha = '' }
                        }
                    }
                }
            }
        }

        $PreSwitchState | Add-Member -MemberType NoteProperty -Name 'RollbackBackupDir'          -Value $backupDir          -Force
        $PreSwitchState | Add-Member -MemberType NoteProperty -Name 'BackupParentDriverStoreInf' -Value $backupParentInf    -Force
        $PreSwitchState | Add-Member -MemberType NoteProperty -Name 'BackupParentInfSha256'      -Value $backupParentInfSha -Force
        $PreSwitchState | Add-Member -MemberType NoteProperty -Name 'BackupParentSysSha256'      -Value $backupParentSysSha -Force
        $PreSwitchState | Add-Member -MemberType NoteProperty -Name 'BackupKsDriverStoreInf'     -Value $backupKsInf        -Force
        $PreSwitchState | Add-Member -MemberType NoteProperty -Name 'BackupKsInfSha256'          -Value $backupKsInfSha     -Force
        $PreSwitchState | Add-Member -MemberType NoteProperty -Name 'BackupKsSysSha256'          -Value $backupKsSysSha     -Force

        return [PSCustomObject]@{
            BackedUp        = $true
            BackupDir       = $backupDir
            BackupParentInf = $backupParentInf
            BackupKsInf     = $backupKsInf
            Message         = 'Backed up bound custom NU-DDC DriverStore package(s) for safe rollback.'
        }
    } catch {
        Remove-NuddcPublicRollbackBackup -BackupDir $backupDir
        throw
    }
}

function Clear-NuddcPublicRollbackReverseCollision {
    <#
    .SYNOPSIS
        Clears reverse DriverStore same-INF deduplication collisions before rollback re-stages
        backed-up custom NU-DDC packages (e.g. when a same-INF upgrade failed in Step 7-10 after
        staging or binding the new .sys under the identical .inf SHA-256).
        Invokes Clear-NuddcPublicSameInfBoundCollision WITHOUT -PreSwitchState (preserving the
        temporary rollback backup) and NEVER passes /uninstall on nuddc_ks.inf.
    #>
    param(
        [AllowEmptyString()][string]$ParentInfPath = '',
        [bool]$ParentFromBackup = $false,
        [AllowEmptyString()][string]$ParentInfSha256 = '',
        [AllowEmptyString()][string]$ParentSysSha256 = '',
        [AllowEmptyString()][string]$KsInfPath = '',
        [bool]$KsFromBackup = $false,
        [AllowEmptyString()][string]$KsInfSha256 = '',
        [AllowEmptyString()][string]$KsSysSha256 = '',
        [scriptblock]$CollisionClearRunner = $null,
        [scriptblock]$PhantomCleanRunner   = $null,
        [scriptblock]$StaleCleanRunner     = $null
    )
    if ((-not $ParentFromBackup) -and (-not $KsFromBackup)) {
        return [PSCustomObject]@{
            Attempted        = $false
            CollisionCleared = $false
            RebootRequired   = $false
            ExpectedInfPaths = @()
        }
    }

    $rbExpectedMap = @{}
    $rbExpInfList = New-Object System.Collections.Generic.List[string]

    if (-not [string]::IsNullOrWhiteSpace($ParentInfPath) -and (Test-Path -LiteralPath $ParentInfPath -PathType Leaf)) {
        $pOrig = (Split-Path -Leaf $ParentInfPath).ToLowerInvariant()
        if (@($script:NuddcCustomParentInfNames) -contains $pOrig) {
            $rbExpInfList.Add($ParentInfPath)
            if ($ParentFromBackup) {
                $pInfSha = $ParentInfSha256
                if ([string]::IsNullOrWhiteSpace($pInfSha)) {
                    try { $pInfSha = Get-NuddcPublicFileSha256 -Path $ParentInfPath } catch { $pInfSha = '' }
                }
                $pSysSha = $ParentSysSha256
                if ([string]::IsNullOrWhiteSpace($pSysSha)) {
                    $pSysPath = Join-Path (Split-Path -Parent $ParentInfPath) $script:NuddcParentSysName
                    if (Test-Path -LiteralPath $pSysPath -PathType Leaf) {
                        try { $pSysSha = Get-NuddcPublicFileSha256 -Path $pSysPath } catch { $pSysSha = '' }
                    }
                }
                if ((-not [string]::IsNullOrWhiteSpace($pInfSha)) -and (-not [string]::IsNullOrWhiteSpace($pSysSha))) {
                    $rbExpectedMap[$pOrig] = @{
                        SysFileName       = $script:NuddcParentSysName
                        ExpectedSysSha256 = $pSysSha
                        ExpectedInfSha256 = $pInfSha
                    }
                }
            }
        }
    }

    if (-not [string]::IsNullOrWhiteSpace($KsInfPath) -and (Test-Path -LiteralPath $KsInfPath -PathType Leaf)) {
        $kOrig = (Split-Path -Leaf $KsInfPath).ToLowerInvariant()
        if (@($script:NuddcCustomChildInfNames) -contains $kOrig) {
            if (-not $rbExpInfList.Contains($KsInfPath)) { $rbExpInfList.Add($KsInfPath) }
            if ($KsFromBackup) {
                $kInfSha = $KsInfSha256
                if ([string]::IsNullOrWhiteSpace($kInfSha)) {
                    try { $kInfSha = Get-NuddcPublicFileSha256 -Path $KsInfPath } catch { $kInfSha = '' }
                }
                $kSysSha = $KsSysSha256
                if ([string]::IsNullOrWhiteSpace($kSysSha)) {
                    $kSysPath = Join-Path (Split-Path -Parent $KsInfPath) $script:NuddcKsSysName
                    if (Test-Path -LiteralPath $kSysPath -PathType Leaf) {
                        try { $kSysSha = Get-NuddcPublicFileSha256 -Path $kSysPath } catch { $kSysSha = '' }
                    }
                }
                if ((-not [string]::IsNullOrWhiteSpace($kInfSha)) -and (-not [string]::IsNullOrWhiteSpace($kSysSha))) {
                    $rbExpectedMap[$kOrig] = @{
                        SysFileName       = $script:NuddcKsSysName
                        ExpectedSysSha256 = $kSysSha
                        ExpectedInfSha256 = $kInfSha
                    }
                }
            }
        }
    }

    $rbExpInfPaths = @($rbExpInfList.ToArray())
    if ($rbExpectedMap.Count -eq 0) {
        return [PSCustomObject]@{
            Attempted        = $false
            CollisionCleared = $false
            RebootRequired   = $false
            ExpectedInfPaths = $rbExpInfPaths
        }
    }

    $rebootRequired = $false
    # Invoke WITHOUT -PreSwitchState so the active temporary rollback backup dir is preserved.
    $rbCol = if ($null -ne $CollisionClearRunner) {
        & $CollisionClearRunner $rbExpectedMap $rbExpInfPaths
    } else {
        Clear-NuddcPublicSameInfBoundCollision -ExpectedByInfName $rbExpectedMap -ExpectedInfPaths $rbExpInfPaths
    }
    if ($null -ne $rbCol -and $rbCol.PSObject.Properties['RebootRequired'] -and [bool]$rbCol.RebootRequired) {
        $rebootRequired = $true
    }
    $cleared = ($null -ne $rbCol -and $rbCol.PSObject.Properties['CollisionCleared'] -and [bool]$rbCol.CollisionCleared)

    if (-not $cleared) {
        $rbPh = if ($null -ne $PhantomCleanRunner) {
            & $PhantomCleanRunner
        } else {
            Remove-NuddcPublicDisconnectedStaleKsPhantoms
        }
        if ($null -ne $rbPh -and $rbPh.PSObject.Properties['RebootRequired'] -and [bool]$rbPh.RebootRequired) {
            $rebootRequired = $true
        }

        $rbStale = if ($null -ne $StaleCleanRunner) {
            & $StaleCleanRunner $rbExpInfPaths
        } else {
            Remove-NuddcPublicStaleUnboundPackages -ExpectedInfPaths $rbExpInfPaths
        }
        if ($null -ne $rbStale -and $rbStale.PSObject.Properties['RebootRequired'] -and [bool]$rbStale.RebootRequired) {
            $rebootRequired = $true
        }
    }

    return [PSCustomObject]@{
        Attempted        = $true
        CollisionCleared = $cleared
        RebootRequired   = $rebootRequired
        ExpectedInfPaths = $rbExpInfPaths
    }
}

function Invoke-NuddcPublicSafeRollbackRestore {
    <#
    .SYNOPSIS
        Best-effort zero-zombie rollback when a live switch fails after mutating the parent binding.
        Restores the previously bound custom DriverStore parent INF first (and in-place KS INF for
        Hybrid) without ever issuing /uninstall on nuddc_ks.inf or deleting third-party drivers.
        Falls back to temporary custom rollback backups when the original DriverStore folder was
        deleted during TA-T1-6 same-INF collision release, clears any reverse same-INF DriverStore
        deduplication collision before re-staging via Invoke-NuddcPublicStageDriverInf, and accepts
        the newly assigned oem*.inf.
    #>
    param(
        [Parameter(Mandatory = $true)]$PreSwitchState,
        [string[]]$ParentInstanceIds = @()
    )
    if ($null -eq $PreSwitchState -or (-not $PreSwitchState.ParentWasNuddcDrv)) {
        return [PSCustomObject]@{
            Attempted      = $false
            Restored       = $false
            RebootRequired = $false
            Message        = 'Previous driver was not nuddc_drv; skipping automatic custom rollback.'
        }
    }

    $prevEdition = if ($PreSwitchState.PSObject.Properties['PreviousEdition'] -and $PreSwitchState.PreviousEdition) {
        [string]$PreSwitchState.PreviousEdition
    } else { '' }

    $parentInfToUse = ''
    $parentFromBackup = $false
    $liveParentDsInf = if ($PreSwitchState.PSObject.Properties['ParentDriverStoreInf'] -and $PreSwitchState.ParentDriverStoreInf) {
        [string]$PreSwitchState.ParentDriverStoreInf
    } else { '' }
    if (-not [string]::IsNullOrWhiteSpace($liveParentDsInf) -and
        (Test-Path -LiteralPath $liveParentDsInf -PathType Leaf)) {
        $parentInfToUse = $liveParentDsInf
    } elseif ($PreSwitchState.PSObject.Properties['BackupParentDriverStoreInf'] -and
        (-not [string]::IsNullOrWhiteSpace([string]$PreSwitchState.BackupParentDriverStoreInf)) -and
        (Test-Path -LiteralPath ([string]$PreSwitchState.BackupParentDriverStoreInf) -PathType Leaf)) {
        $bkParentLeaf = (Split-Path -Leaf ([string]$PreSwitchState.BackupParentDriverStoreInf)).ToLowerInvariant()
        if (@($script:NuddcCustomParentInfNames) -contains $bkParentLeaf) {
            $parentInfToUse = [string]$PreSwitchState.BackupParentDriverStoreInf
            $parentFromBackup = $true
        }
    }

    if ([string]::IsNullOrWhiteSpace($parentInfToUse)) {
        return [PSCustomObject]@{
            Attempted      = $false
            Restored       = $false
            RebootRequired = $false
            Message        = 'Previous DriverStore parent INF is no longer present on disk and no rollback backup is available; cannot auto-restore.'
        }
    }

    $origParentLabel = if ($PreSwitchState.PSObject.Properties['ParentOemInf'] -and -not [string]::IsNullOrWhiteSpace([string]$PreSwitchState.ParentOemInf)) {
        (Split-Path -Leaf ([string]$PreSwitchState.ParentOemInf).Trim()).ToLowerInvariant()
    } else {
        (Split-Path -Leaf $parentInfToUse).ToLowerInvariant()
    }
    $backupNote = if ($parentFromBackup) { ', from rollback backup' } else { '' }
    Write-Warning ("Attempting zero-zombie rollback to previous {0} driver ({1}{2})..." -f $(if ($prevEdition) { $prevEdition } else { 'custom' }), $origParentLabel, $backupNote)
    $reboot = $false
    try {
        $targetParentIds = @($ParentInstanceIds | Where-Object { -not [string]::IsNullOrWhiteSpace([string]$_) })
        if ($targetParentIds.Count -eq 0) {
            $targetParentIds = @(Get-NuddcPresentTargetDevices | Where-Object { $null -ne $_ } | ForEach-Object { [string]$_.InstanceId })
        }
        $expectedCount = [Math]::Max(1, $targetParentIds.Count)

        $parentBindInfPath = $parentInfToUse
        $targetParentOem = if ($PreSwitchState.PSObject.Properties['ParentOemInf'] -and -not [string]::IsNullOrWhiteSpace([string]$PreSwitchState.ParentOemInf)) {
            (Split-Path -Leaf ([string]$PreSwitchState.ParentOemInf).Trim()).ToLowerInvariant()
        } else { '' }
        $parentExpectedOrigInf = (Split-Path -Leaf $parentInfToUse).ToLowerInvariant()
        $parentExpectedInfSha = if ($PreSwitchState.PSObject.Properties['BackupParentInfSha256'] -and $PreSwitchState.BackupParentInfSha256) {
            [string]$PreSwitchState.BackupParentInfSha256
        } else { '' }
        $parentExpectedSysSha = if ($PreSwitchState.PSObject.Properties['BackupParentSysSha256'] -and $PreSwitchState.BackupParentSysSha256) {
            [string]$PreSwitchState.BackupParentSysSha256
        } else { '' }

        $ksInfToUse = ''
        $ksBindInfPath = ''
        $ksFromBackup = $false
        $targetKsOem = if ($PreSwitchState.PSObject.Properties['KsOemInf'] -and -not [string]::IsNullOrWhiteSpace([string]$PreSwitchState.KsOemInf)) {
            (Split-Path -Leaf ([string]$PreSwitchState.KsOemInf).Trim()).ToLowerInvariant()
        } else { '' }
        $ksExpectedInfSha = if ($PreSwitchState.PSObject.Properties['BackupKsInfSha256'] -and $PreSwitchState.BackupKsInfSha256) {
            [string]$PreSwitchState.BackupKsInfSha256
        } else { '' }
        $ksExpectedSysSha = if ($PreSwitchState.PSObject.Properties['BackupKsSysSha256'] -and $PreSwitchState.BackupKsSysSha256) {
            [string]$PreSwitchState.BackupKsSysSha256
        } else { '' }

        if ($prevEdition -eq 'Hybrid') {
            $liveKsDsInf = if ($PreSwitchState.PSObject.Properties['KsDriverStoreInf'] -and $PreSwitchState.KsDriverStoreInf) {
                [string]$PreSwitchState.KsDriverStoreInf
            } else { '' }
            if (-not [string]::IsNullOrWhiteSpace($liveKsDsInf) -and
                (Test-Path -LiteralPath $liveKsDsInf -PathType Leaf)) {
                $ksInfToUse = $liveKsDsInf
                $ksBindInfPath = $ksInfToUse
            } elseif ($PreSwitchState.PSObject.Properties['BackupKsDriverStoreInf'] -and
                (-not [string]::IsNullOrWhiteSpace([string]$PreSwitchState.BackupKsDriverStoreInf)) -and
                (Test-Path -LiteralPath ([string]$PreSwitchState.BackupKsDriverStoreInf) -PathType Leaf)) {
                $bkKsLeaf = (Split-Path -Leaf ([string]$PreSwitchState.BackupKsDriverStoreInf)).ToLowerInvariant()
                if (@($script:NuddcCustomChildInfNames) -contains $bkKsLeaf) {
                    $ksInfToUse = [string]$PreSwitchState.BackupKsDriverStoreInf
                    $ksBindInfPath = $ksInfToUse
                    $ksFromBackup = $true
                }
            }
        }

        # Clear any reverse DriverStore same-INF deduplication collision (e.g. post-Step-7/8/9/10
        # failure where the new failing .sys shares the backup's .inf SHA-256) BEFORE re-staging.
        if ($parentFromBackup -or $ksFromBackup) {
            $rbRevCol = Clear-NuddcPublicRollbackReverseCollision `
                -ParentInfPath $parentInfToUse `
                -ParentFromBackup $parentFromBackup `
                -ParentInfSha256 $parentExpectedInfSha `
                -ParentSysSha256 $parentExpectedSysSha `
                -KsInfPath $ksInfToUse `
                -KsFromBackup $ksFromBackup `
                -KsInfSha256 $ksExpectedInfSha `
                -KsSysSha256 $ksExpectedSysSha
            if ($null -ne $rbRevCol -and $rbRevCol.RebootRequired) {
                $reboot = $true
            }
        }

        if ($parentFromBackup) {
            Write-Host ("[INFO] Original DriverStore parent INF ({0}) was deleted; re-staging from rollback backup..." -f $origParentLabel) -ForegroundColor Yellow
            $parentStageRes = Invoke-NuddcPublicStageDriverInf -InfPath $parentInfToUse
            if ($parentStageRes.RebootRequired) { $reboot = $true }
            $restagedParentOem = ''
            try {
                $resolvedParent = Resolve-NuddcPublicStagedOemInf -InfPath $parentInfToUse -StageResult $parentStageRes
                $restagedParentOem = $resolvedParent.OemInf
                if (-not [string]::IsNullOrWhiteSpace($resolvedParent.DriverStoreInf) -and
                    (Test-Path -LiteralPath $resolvedParent.DriverStoreInf -PathType Leaf)) {
                    $parentBindInfPath = $resolvedParent.DriverStoreInf
                }
                if ([string]::IsNullOrWhiteSpace($parentExpectedSysSha) -and $resolvedParent.SysSha256) {
                    $parentExpectedSysSha = [string]$resolvedParent.SysSha256
                }
            } catch {
                Write-Warning ("Could not resolve exact re-staged parent OEM INF from rollback backup: {0}" -f $_.Exception.Message)
                if (-not [string]::IsNullOrWhiteSpace($parentStageRes.PublishedOemInf)) {
                    $restagedParentOem = $parentStageRes.PublishedOemInf
                }
            }
            # Accept the newly assigned oem*.inf instead of requiring the deleted old oem*.inf number.
            $targetParentOem = $restagedParentOem
        }

        if ($prevEdition -eq 'Hybrid' -and $ksFromBackup -and (-not [string]::IsNullOrWhiteSpace($ksInfToUse))) {
            $origKsLabel = if ($targetKsOem) { $targetKsOem } else { 'nuddc_ks.inf' }
            Write-Host ("[INFO] Original DriverStore KS INF ({0}) was deleted; re-staging from rollback backup..." -f $origKsLabel) -ForegroundColor Yellow
            try {
                $ksStageRes = Invoke-NuddcPublicStageDriverInf -InfPath $ksInfToUse
                if ($ksStageRes.RebootRequired) { $reboot = $true }
                $restagedKsOem = ''
                try {
                    $resolvedKs = Resolve-NuddcPublicStagedOemInf -InfPath $ksInfToUse -StageResult $ksStageRes
                    $restagedKsOem = $resolvedKs.OemInf
                    if (-not [string]::IsNullOrWhiteSpace($resolvedKs.DriverStoreInf) -and
                        (Test-Path -LiteralPath $resolvedKs.DriverStoreInf -PathType Leaf)) {
                        $ksBindInfPath = $resolvedKs.DriverStoreInf
                    }
                    if ([string]::IsNullOrWhiteSpace($ksExpectedSysSha) -and $resolvedKs.SysSha256) {
                        $ksExpectedSysSha = [string]$resolvedKs.SysSha256
                    }
                } catch {
                    Write-Warning ("Could not resolve exact re-staged KS OEM INF from rollback backup: {0}" -f $_.Exception.Message)
                    if (-not [string]::IsNullOrWhiteSpace($ksStageRes.PublishedOemInf)) {
                        $restagedKsOem = $ksStageRes.PublishedOemInf
                    }
                }
                # Accept the newly assigned KS oem*.inf instead of requiring the deleted old oem*.inf number.
                $targetKsOem = $restagedKsOem
            } catch {
                Write-Warning ("Could not re-stage KS INF from rollback backup: {0}" -f $_.Exception.Message)
                $targetKsOem = ''
            }
        }

        $wantChild = if ($PreSwitchState.PreviousEdition -eq 'Hybrid') { 1 } elseif ($PreSwitchState.PreviousEdition -eq 'Direct') { 0 } else { $PreSwitchState.PreviousEnableWasapiChild }
        if ($wantChild -ge 0 -and $targetParentIds.Count -gt 0) {
            Set-NuddcEnableWasapiChildRegValue -Value $wantChild -InstanceIds $targetParentIds
        }

        # Parent-first bind so KMDF parent cleanly manages child PDO without /uninstall on nuddc_ks.inf
        $bindRes = Invoke-NuddcPublicBindHardwareId -HardwareId $script:NuddcParentHardwareId -InfPath $parentBindInfPath
        if ($bindRes.RebootRequired) { $reboot = $true }
        if ($wantChild -ge 0 -and $targetParentIds.Count -gt 0) {
            Set-NuddcEnableWasapiChildRegValue -Value $wantChild -InstanceIds $targetParentIds
        }
        [void](Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/scan-devices'))

        # Verify parent recovery before declaring rollback restored or polling KS child
        $parentVerified = $false
        $parentFailReason = ''

        if (-not $reboot -and $targetParentIds.Count -gt 0) {
            $allParentsOk = $true
            foreach ($rbPid in @($targetParentIds)) {
                $pOk = $false
                for ($pi = 0; $pi -lt 10; $pi++) {
                    $pDev = [NuddcPublicInterop]::QueryPresentDevice($rbPid)
                    $pPc  = [NuddcPublicInterop]::GetProblemCode($rbPid)
                    if ($null -ne $pDev) {
                        if ($pDev.NeedRestart -or $pPc -eq 14) {
                            $reboot = $true
                            $parentFailReason = "Parent $rbPid requires Windows restart or USB replug."
                            break
                        }
                        if ($pPc -ne 0) {
                            $parentFailReason = "Parent $rbPid reported ProblemCode=$pPc after rollback."
                            break
                        }
                        $pSvc = (Get-NuddcDeviceServiceName -Device $pDev)
                        $pOem = if ($pDev.DriverInfPath) { (Split-Path -Leaf ([string]$pDev.DriverInfPath).Trim()).ToLowerInvariant() } else { '' }
                        $pOemMatch = $false
                        if ($targetParentOem) {
                            if ($pOem -ieq $targetParentOem) {
                                $pOemMatch = $true
                            } elseif ($parentFromBackup -and ($pOem -match '(?i)^oem\d+\.inf$')) {
                                $livePPkg = Get-NuddcPublicDriverStorePackageInfo -OemInf $pOem -ExpectedSysFileName $script:NuddcParentSysName
                                if ($null -ne $livePPkg -and $livePPkg.IsCustomParent -and ($livePPkg.OriginalInf -ieq $parentExpectedOrigInf)) {
                                    if ([string]::IsNullOrWhiteSpace($parentExpectedSysSha) -or ($livePPkg.SysExists -and ($livePPkg.SysSha256 -ieq $parentExpectedSysSha))) {
                                        $pOemMatch = $true
                                        $targetParentOem = $pOem
                                    }
                                }
                            }
                        } elseif ($parentFromBackup) {
                            if ($pOem -match '(?i)^oem\d+\.inf$') {
                                $livePPkg = Get-NuddcPublicDriverStorePackageInfo -OemInf $pOem -ExpectedSysFileName $script:NuddcParentSysName
                                if ($null -ne $livePPkg -and $livePPkg.IsCustomParent -and ($livePPkg.OriginalInf -ieq $parentExpectedOrigInf)) {
                                    if ([string]::IsNullOrWhiteSpace($parentExpectedSysSha) -or ($livePPkg.SysExists -and ($livePPkg.SysSha256 -ieq $parentExpectedSysSha))) {
                                        $pOemMatch = $true
                                        $targetParentOem = $pOem
                                    }
                                }
                            }
                        } else {
                            $pOemMatch = $true
                        }
                        if ($pDev.IsStarted -and ($pSvc -ieq $script:NuddcServiceName) -and $pOemMatch) {
                            $pOk = $true
                            break
                        }
                    }
                    Start-Sleep -Milliseconds 250
                }
                if ($reboot) { $allParentsOk = $false; break }
                if (-not $pOk) {
                    $allParentsOk = $false
                    if (-not $parentFailReason) {
                        $expectParentDesc = if (-not [string]::IsNullOrWhiteSpace($targetParentOem)) { $targetParentOem } else { $parentExpectedOrigInf }
                        $parentFailReason = "Parent $rbPid did not return to started nuddc_drv ($expectParentDesc) state."
                    }
                    break
                }
            }
            $parentVerified = $allParentsOk
        } elseif (-not $reboot -and $targetParentIds.Count -eq 0) {
            $parentFailReason = 'No present NU-DDC parent device found after rollback bind.'
        }

        $childVerified = $true
        $childFailReason = ''
        if (-not $reboot -and $parentVerified) {
            if ($PreSwitchState.PreviousEdition -eq 'Hybrid' -and
                -not [string]::IsNullOrWhiteSpace($ksBindInfPath) -and
                (Test-Path -LiteralPath $ksBindInfPath -PathType Leaf)) {
                $ksReady = $false
                $ksNeedsRestart = $false
                $triedKsBind = $false
                $ksFirstSeen = -1
                $maxRi = 16
                for ($ri = 0; $ri -lt $maxRi; $ri++) {
                    $rKids = @(Get-NuddcPresentKsChildDevices | Where-Object { $null -ne $_ })
                    if ($rKids.Count -ge $expectedCount) {
                        if ($ksFirstSeen -lt 0) {
                            $ksFirstSeen = $ri
                            $maxRi = [Math]::Max($maxRi, [Math]::Min(32, $ksFirstSeen + 12))
                        }
                        $allOk = $true
                        foreach ($rk in @($rKids)) {
                            $rkRestart = ($rk.PSObject.Properties['NeedRestart'] -and [bool]$rk.NeedRestart) -or ($rk.ProblemCode -eq 14)
                            if ($rkRestart) {
                                $ksNeedsRestart = $true
                                $reboot = $true
                                $allOk = $false
                                break
                            }
                            $rkSvc = (Get-NuddcDeviceServiceName -Device $rk)
                            $rkOem = if ($rk.PSObject.Properties['DriverInfPath'] -and $rk.DriverInfPath) {
                                (Split-Path -Leaf ([string]$rk.DriverInfPath).Trim()).ToLowerInvariant()
                            } else { '' }
                            $oemMatch = $false
                            if ($targetKsOem) {
                                if ($rkOem -ieq $targetKsOem) {
                                    $oemMatch = $true
                                } elseif ($ksFromBackup -and ($rkOem -match '(?i)^oem\d+\.inf$')) {
                                    $liveKPkg = Get-NuddcPublicDriverStorePackageInfo -OemInf $rkOem -ExpectedSysFileName $script:NuddcKsSysName
                                    if ($null -ne $liveKPkg -and $liveKPkg.IsCustomChild) {
                                        if ([string]::IsNullOrWhiteSpace($ksExpectedSysSha) -or ($liveKPkg.SysExists -and ($liveKPkg.SysSha256 -ieq $ksExpectedSysSha))) {
                                            $oemMatch = $true
                                            $targetKsOem = $rkOem
                                        }
                                    }
                                }
                            } elseif ($ksFromBackup) {
                                if ($rkOem -match '(?i)^oem\d+\.inf$') {
                                    $liveKPkg = Get-NuddcPublicDriverStorePackageInfo -OemInf $rkOem -ExpectedSysFileName $script:NuddcKsSysName
                                    if ($null -ne $liveKPkg -and $liveKPkg.IsCustomChild) {
                                        if ([string]::IsNullOrWhiteSpace($ksExpectedSysSha) -or ($liveKPkg.SysExists -and ($liveKPkg.SysSha256 -ieq $ksExpectedSysSha))) {
                                            $oemMatch = $true
                                            $targetKsOem = $rkOem
                                        }
                                    }
                                }
                            } else {
                                $oemMatch = $true
                            }
                            if ($rk.Status -ne 'OK' -or $rk.ProblemCode -ne 0 -or (-not $rk.IsStarted) -or ($rkSvc -ine $script:NuddcKsServiceName) -or (-not $oemMatch)) {
                                $allOk = $false
                                break
                            }
                        }
                        if ($ksNeedsRestart) {
                            Write-Warning 'Rollback detected Hybrid WaveRT KS child NeedRestart (Code 14 / DN_NEED_RESTART); reboot or USB replug required.'
                            break
                        }
                        if ($allOk) { $ksReady = $true; break }
                        if (($ri - $ksFirstSeen) -ge 4 -and -not $triedKsBind) {
                            $triedKsBind = $true
                            $maxRi = [Math]::Max($maxRi, [Math]::Min(36, $ri + 10))
                            $ksBind = Invoke-NuddcPublicBindHardwareId -HardwareId $script:NuddcKsChildHardwareId -InfPath $ksBindInfPath
                            if ($ksBind.RebootRequired) {
                                $reboot = $true
                                break
                            }
                            [void](Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/scan-devices'))
                        }
                    }
                    Start-Sleep -Milliseconds 250
                }
                if (-not $ksReady) {
                    $childVerified = $false
                    if (-not $ksNeedsRestart -and -not $reboot) {
                        $childFailReason = 'Rollback restored parent Hybrid driver, but WaveRT KS child did not finish re-binding within timeout.'
                        Write-Warning $childFailReason
                    }
                } else {
                    # TA-T1-5: Clear disconnected stale KS phantoms excluding restored KS OEM (never /uninstall nuddc_ks.inf)
                    $rbExcludes = New-Object System.Collections.Generic.List[string]
                    if (-not [string]::IsNullOrWhiteSpace($targetKsOem)) { $rbExcludes.Add($targetKsOem) }
                    foreach ($rkLive in @(Get-NuddcPresentKsChildDevices | Where-Object { $null -ne $_ })) {
                        if ($rkLive.PSObject.Properties['DriverInfPath'] -and -not [string]::IsNullOrWhiteSpace([string]$rkLive.DriverInfPath)) {
                            $rkLiveOem = (Split-Path -Leaf ([string]$rkLive.DriverInfPath).Trim()).ToLowerInvariant()
                            if (-not $rbExcludes.Contains($rkLiveOem)) { $rbExcludes.Add($rkLiveOem) }
                        }
                    }
                    $rbPhRes = Remove-NuddcPublicDisconnectedStaleKsPhantoms -ExcludeOemInfs @($rbExcludes.ToArray())
                    if ($rbPhRes.RebootRequired) { $reboot = $true }
                }
            } elseif ($PreSwitchState.PreviousEdition -eq 'Direct') {
                $rbWait = Wait-NuddcPublicKsChildAbsent -TimeoutSeconds 6
                if (-not $rbWait.KsChildAbsent) {
                    $childVerified = $false
                    $reboot = $true
                    $childFailReason = ("Rollback restored parent Direct driver, but NUDDC_ENUM child remained present ({0}); reboot or USB replug required." -f ($rbWait.RemainingKsChildIds -join ', '))
                    Write-Warning $childFailReason
                } else {
                    # TA-T1-5: Clear disconnected stale KS phantoms after Direct rollback confirms NUDDC_ENUM absent
                    $rbPhRes = Remove-NuddcPublicDisconnectedStaleKsPhantoms
                    if ($rbPhRes.RebootRequired) { $reboot = $true }
                }
            }
        } elseif (-not $reboot -and (-not $parentVerified)) {
            $childVerified = $false
            Write-Warning ("Rollback parent verification incomplete: {0}" -f $parentFailReason)
        }

        $restoredParentLabel = if (-not [string]::IsNullOrWhiteSpace($targetParentOem)) { $targetParentOem } else { $origParentLabel }
        $fullyRestored = $parentVerified -and $childVerified -and (-not $reboot)
        if ($fullyRestored) {
            Write-Host ("[OK] Zero-zombie rollback restored previous driver ({0})." -f $restoredParentLabel) -ForegroundColor Yellow
            $msg = ("Restored previous driver ({0})." -f $restoredParentLabel)
        } elseif ($reboot) {
            $msg = if ($childFailReason) { $childFailReason } elseif ($parentFailReason) { $parentFailReason } else { ("Rollback of previous driver ({0}) requires Windows reboot or USB replug." -f $restoredParentLabel) }
            Write-Warning $msg
        } else {
            $msg = if ($childFailReason) { $childFailReason } elseif ($parentFailReason) { $parentFailReason } else { ("Rollback of previous driver ({0}) did not fully verify." -f $restoredParentLabel) }
        }

        return [PSCustomObject]@{
            Attempted      = $true
            Restored       = $fullyRestored
            RebootRequired = $reboot
            Message        = $msg
        }
    } catch {
        Write-Warning ("Automatic rollback failed: {0}" -f $_.Exception.Message)
        return [PSCustomObject]@{
            Attempted      = $true
            Restored       = $false
            RebootRequired = $reboot
            Message        = $_.Exception.Message
        }
    }
}

function Remove-AllNuddcCustomDriversPublic {
    <#
    .SYNOPSIS
        Backward-compatible complete removal of NU-DDC custom driver packages using
        Zero-Zombie ordering:
        1. Detach & remove custom parent INFs first (/uninstall /force).
        2. Wait for parent off nuddc_drv AND NUDDC_ENUM child absence (6s).
        3. ONLY IF parent is off nuddc_drv and child is absent, remove nuddc_ks.inf
           with /force ONLY (NEVER /uninstall!).
    #>
    $rebootRequired = $false
    $parentRes = Remove-NuddcPublicPublishedCustomInfsOrdered `
        -Scope 'ParentOnly' `
        -UninstallParentDevices `
        -AllowDeleteBoundParent
    if ($parentRes.RebootRequired) { $rebootRequired = $true }
    if (@($parentRes.FailedOemInfs).Count -gt 0) { $rebootRequired = $true }

    [void](Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/scan-devices'))
    $waitRes = Wait-NuddcPublicKsChildAbsent -TimeoutSeconds 6 -RequireParentOffNuddcDrv

    $childRemoved = @()
    $childSkipped = @()
    $childFailed  = @()
    if ($waitRes.Satisfied) {
        # TA-T1-5: Remove disconnected NUDDC_ENUM KS phantoms right before -NoUninstall (/force only) nuddc_ks.inf purge
        $phRes = Remove-NuddcPublicDisconnectedStaleKsPhantoms
        if ($phRes.RebootRequired) { $rebootRequired = $true }
        $childRes = Remove-NuddcPublicPublishedCustomInfsOrdered -Scope 'ChildOnly'
        if ($childRes.RebootRequired) { $rebootRequired = $true }
        $childRemoved = @($childRes.RemovedOemInfs)
        $childSkipped = @($childRes.SkippedBoundOemInfs)
        $childFailed  = @($childRes.FailedOemInfs)
        if ($childSkipped.Count -gt 0 -or $childFailed.Count -gt 0) { $rebootRequired = $true }
    } else {
        $rebootRequired = $true
        Write-Warning ("Skipping nuddc_ks.inf purge because NUDDC_ENUM child or nuddc_drv parent is still active (ParentsOnNuddcDrv={0}, RemainingKsChild={1}). Reboot or replug NU-DDC and retry." -f $waitRes.ParentsOnNuddcDrvCount, $waitRes.RemainingKsChildCount)
    }

    return [PSCustomObject]@{
        RebootRequired      = $rebootRequired
        ParentDetached      = $waitRes.ParentOffNuddcDrv
        KsChildAbsent       = $waitRes.KsChildAbsent
        RemovedOemInfs      = @($parentRes.RemovedOemInfs) + @($childRemoved)
        SkippedBoundOemInfs = @($parentRes.SkippedBoundOemInfs) + @($childSkipped)
        FailedOemInfs       = @($parentRes.FailedOemInfs) + @($childFailed)
    }
}

function Set-NuddcEnableWasapiChildRegValue {
    param(
        [Parameter(Mandatory = $true)][int]$Value,
        [Parameter(Mandatory = $true)][string[]]$InstanceIds
    )
    foreach ($id in $InstanceIds) {
        $regPath = "HKLM:\SYSTEM\CurrentControlSet\Enum\$id\Device Parameters"
        if (Test-Path -LiteralPath $regPath) {
            try {
                New-ItemProperty -LiteralPath $regPath -Name 'EnableWasapiChild' -Value $Value -PropertyType DWord -Force | Out-Null
            } catch {
                Write-Warning ("Could not pre-set EnableWasapiChild={0} on {1}: {2}" -f $Value, $id, $_.Exception.Message)
            }
        }
    }
}

function Invoke-NuddcStageAndBind {
    param(
        [Parameter(Mandatory = $true)][string]$HardwareId,
        [Parameter(Mandatory = $true)][string]$InfPath
    )
    Ensure-NuddcNativeInterops
    $fullInf = Resolve-NuddcPublicFullPath -Path $InfPath
    $reboot = $false

    $stageRes = Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/add-driver', $fullInf)
    if ($stageRes.Combined) { Write-Host $stageRes.Combined.TrimEnd() }
    if ($stageRes.ExitCode -eq 3010) { $reboot = $true }
    elseif ($stageRes.ExitCode -ne 0 -and $stageRes.ExitCode -ne 259) {
        throw ("pnputil /add-driver failed for {0} (exit {1})" -f (Split-Path -Leaf $fullInf), $stageRes.ExitCode)
    }

    $bindReboot = $false
    $rc = [NuddcPublicInterop]::ForceBindHardwareId($HardwareId, $fullInf, [ref]$bindReboot)
    if ($bindReboot) { $reboot = $true }
    if ($rc -ne 0) {
        Write-Warning ("UpdateDriverForPlugAndPlayDevicesW({0}) returned Win32 error {1} (0x{1:X8}); trying pnputil /install..." -f $HardwareId, $rc)
        $instRes = Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/add-driver', $fullInf, '/install')
        if ($instRes.Combined) { Write-Host $instRes.Combined.TrimEnd() }
        if ($instRes.ExitCode -eq 3010) { $reboot = $true }
        elseif ($instRes.ExitCode -ne 0 -and $instRes.ExitCode -ne 259) {
            throw ("Driver bind failed for {0} -> {1} (NewDev={2}, PnpUtil={3})" -f $HardwareId, (Split-Path -Leaf $fullInf), $rc, $instRes.ExitCode)
        }
    }
    return $reboot
}

function Install-NuddcLockedBinary {
    param(
        [Parameter(Mandatory = $true)][string]$SourcePath,
        [Parameter(Mandatory = $true)][string]$DestinationPath,
        [Parameter(Mandatory = $true)][string]$Label
    )
    $srcFull = Resolve-NuddcPublicFullPath -Path $SourcePath
    $dstFull = Resolve-NuddcPublicFullPath -Path $DestinationPath
    if ([System.IO.File]::Exists($dstFull)) {
        $srcHash = Get-NuddcPublicFileSha256 -Path $srcFull
        $dstHash = Get-NuddcPublicFileSha256 -Path $dstFull
        if ($srcHash -eq $dstHash) {
            Unblock-File -LiteralPath $dstFull -ErrorAction SilentlyContinue
            return [PSCustomObject]@{ RebootRequired = $false }
        }
    }
    try {
        Copy-Item -LiteralPath $srcFull -Destination $dstFull -Force -ErrorAction Stop
        Unblock-File -LiteralPath $dstFull -ErrorAction SilentlyContinue
        return [PSCustomObject]@{ RebootRequired = $false }
    } catch {
        if (-not [System.IO.File]::Exists($dstFull)) {
            throw
        }
        # Atomic rename-replace for in-use DLL/EXE + schedule reboot deletion of .old backup
        Ensure-NuddcNativeInterops
        $backupOld = "{0}.old.{1}" -f $dstFull, ([DateTime]::UtcNow.ToString('yyyyMMddHHmmssfff'))
        Move-Item -LiteralPath $dstFull -Destination $backupOld -Force -ErrorAction Stop
        try {
            Copy-Item -LiteralPath $srcFull -Destination $dstFull -Force -ErrorAction Stop
            Unblock-File -LiteralPath $dstFull -ErrorAction SilentlyContinue
        } catch {
            try { Move-Item -LiteralPath $backupOld -Destination $dstFull -Force -ErrorAction SilentlyContinue } catch {}
            throw
        }
        [void][NuddcPublicInterop]::ScheduleDeleteOnReboot($backupOld)
        Write-Warning ("{0} was in use; replaced via rename ({1}, scheduled for deletion on reboot). Restart audio players to load the new binary." -f $Label, (Split-Path -Leaf $backupOld))
        return [PSCustomObject]@{ RebootRequired = $true }
    }
}

function Sync-NuddcPublicUserSpace {
    param(
        [Parameter(Mandatory = $true)][string]$PkgDir,
        [Parameter(Mandatory = $true)][string]$PublicRoot
    )
    $dstDir = $script:NuddcInstallDir
    [void][System.IO.Directory]::CreateDirectory($dstDir)
    $reboot = $false

    # Clean old *.old.* leftovers if unlocked
    Get-ChildItem -LiteralPath $dstDir -Filter '*.old.*' -File -ErrorAction SilentlyContinue | ForEach-Object {
        try { Remove-Item -LiteralPath $_.FullName -Force -ErrorAction Stop } catch {}
    }

    foreach ($bin in @('nuddc-ctl.exe', 'nuddc_asio64.dll', 'nuddc_asio32.dll')) {
        $src = Join-Path $PkgDir $bin
        if (Test-Path -LiteralPath $src -PathType Leaf) {
            $r = Install-NuddcLockedBinary -SourcePath $src -DestinationPath (Join-Path $dstDir $bin) -Label $bin
            if ($r.RebootRequired) { $reboot = $true }
        }
    }

    # Copy GUI panel into Program Files as well so DAW controlPanel() works even if ZIP folder is moved/deleted
    $guiSrc = Join-Path $PublicRoot 'gui\NuddcPanel.exe'
    $installedGui = Join-Path $dstDir 'NuddcPanel.exe'
    if (Test-Path -LiteralPath $guiSrc -PathType Leaf) {
        $rGui = Install-NuddcLockedBinary -SourcePath $guiSrc -DestinationPath $installedGui -Label 'NuddcPanel.exe'
        if ($rGui.RebootRequired) { $reboot = $true }
    }

    # Copy uninstall scripts into Program Files\NUDDC_Unofficial\scripts so DAW-launched GUI can
    # always uninstall cleanly even if the user later deletes or moves the extracted Downloads ZIP.
    $dstScriptsDir = Join-Path $dstDir 'scripts'
    [void][System.IO.Directory]::CreateDirectory($dstScriptsDir)
    foreach ($scName in @('uninstall.ps1', '_nuddc_public_common.ps1')) {
        $scSrc = Join-Path (Join-Path $PublicRoot 'scripts') $scName
        $scDst = Join-Path $dstScriptsDir $scName
        if (Test-Path -LiteralPath $scSrc -PathType Leaf) {
            $fullSrc = Resolve-NuddcPublicFullPath -Path $scSrc
            $fullDst = Resolve-NuddcPublicFullPath -Path $scDst
            if ($fullSrc -ine $fullDst) {
                Copy-Item -LiteralPath $scSrc -Destination $scDst -Force -ErrorAction Stop
                Unblock-File -LiteralPath $scDst -ErrorAction SilentlyContinue
            }
        }
    }

    # Register HKLM InstallDir/PackageRoot and PanelPath (admin-protected) for CLI/GUI/IASIO::controlPanel()
    if (-not (Test-Path -LiteralPath $script:NuddcRegHklmKey)) {
        New-Item -Path $script:NuddcRegHklmKey -Force | Out-Null
    }
    New-ItemProperty -LiteralPath $script:NuddcRegHklmKey -Name 'InstallDir' -Value $dstDir -PropertyType String -Force | Out-Null
    New-ItemProperty -LiteralPath $script:NuddcRegHklmKey -Name 'PackageRoot' -Value (Resolve-NuddcPublicFullPath -Path $PublicRoot) -PropertyType String -Force | Out-Null
    if (Test-Path -LiteralPath $installedGui -PathType Leaf) {
        New-ItemProperty -LiteralPath $script:NuddcRegHklmKey -Name 'PanelPath' -Value $installedGui -PropertyType String -Force | Out-Null
    }

    # Register x64 & x86 ASIO COM DLLs
    $regsvr64 = Join-Path $env:SystemRoot 'System32\regsvr32.exe'
    $regsvr32 = Join-Path $env:SystemRoot 'SysWOW64\regsvr32.exe'
    $asio64 = Join-Path $dstDir 'nuddc_asio64.dll'
    if (Test-Path -LiteralPath $asio64 -PathType Leaf) {
        $r64 = Invoke-NuddcNativeCommand -FilePath $regsvr64 -Arguments @('/s', $asio64)
        if ($r64.ExitCode -ne 0) { throw ("regsvr32 (x64) failed for {0} (exit {1})" -f $asio64, $r64.ExitCode) }
        Write-Host ("[OK] Registered 64-bit ASIO COM DLL: {0}" -f $asio64) -ForegroundColor Green
    }
    $asio32 = Join-Path $dstDir 'nuddc_asio32.dll'
    if (Test-Path -LiteralPath $asio32 -PathType Leaf) {
        if (Test-Path -LiteralPath $regsvr32 -PathType Leaf) {
            $r32 = Invoke-NuddcNativeCommand -FilePath $regsvr32 -Arguments @('/s', $asio32)
            if ($r32.ExitCode -ne 0) { Write-Warning ("regsvr32 (x86) returned exit {0} for {1}" -f $r32.ExitCode, $asio32) }
            else { Write-Host ("[OK] Registered 32-bit ASIO COM DLL: {0}" -f $asio32) -ForegroundColor Green }
        } else {
            Write-Warning ("SysWOW64 regsvr32.exe not found; skipped 32-bit ASIO COM registration for {0}" -f $asio32)
        }
    }

    return [PSCustomObject]@{ RebootRequired = $reboot }
}

function Unregister-NuddcPublicUserSpace {
    param(
        [switch]$PreserveScripts
    )
    $dstDir = $script:NuddcInstallDir
    $reboot = $false
    $regsvr64 = Join-Path $env:SystemRoot 'System32\regsvr32.exe'
    $regsvr32 = Join-Path $env:SystemRoot 'SysWOW64\regsvr32.exe'
    $asio64 = Join-Path $dstDir 'nuddc_asio64.dll'
    $asio32 = Join-Path $dstDir 'nuddc_asio32.dll'
    if ((Test-Path -LiteralPath $asio64 -PathType Leaf) -and (Test-Path -LiteralPath $regsvr64 -PathType Leaf)) {
        [void](Invoke-NuddcNativeCommand -FilePath $regsvr64 -Arguments @('/u', '/s', $asio64))
    }
    if ((Test-Path -LiteralPath $asio32 -PathType Leaf) -and (Test-Path -LiteralPath $regsvr32 -PathType Leaf)) {
        [void](Invoke-NuddcNativeCommand -FilePath $regsvr32 -Arguments @('/u', '/s', $asio32))
    }
    # Defensive cleanup of COM/ASIO registry keys in case DLL was already moved
    foreach ($rk in @(
        "HKLM:\SOFTWARE\ASIO\NU-DDC Unofficial Minimal",
        "HKLM:\SOFTWARE\WOW6432Node\ASIO\NU-DDC Unofficial Minimal",
        "HKLM:\SOFTWARE\Classes\CLSID\$($script:NuddcAsioClsid)",
        "HKLM:\SOFTWARE\Classes\WOW6432Node\CLSID\$($script:NuddcAsioClsid)",
        $script:NuddcRegHklmKey
    )) {
        if (Test-Path -LiteralPath $rk) {
            Remove-Item -LiteralPath $rk -Recurse -Force -ErrorAction SilentlyContinue
            if (Test-Path -LiteralPath $rk) {
                Write-Warning ("Could not remove registry key: {0}" -f $rk)
            }
        }
    }
    if (Test-Path -LiteralPath $dstDir) {
        if ($PreserveScripts.IsPresent) {
            # Driver removal is incomplete and requires re-running uninstall after reboot/replug;
            # remove installed binaries while preserving Program Files\NUDDC_Unofficial\scripts.
            $scriptsSubDir = (Join-Path $dstDir 'scripts').TrimEnd('\')
            $topItems = @(Get-ChildItem -LiteralPath $dstDir -Force -ErrorAction SilentlyContinue)
            foreach ($item in $topItems) {
                if ($item.PSIsContainer -and ($item.FullName.TrimEnd('\') -ieq $scriptsSubDir)) { continue }
                try {
                    Remove-Item -LiteralPath $item.FullName -Recurse -Force -ErrorAction Stop
                } catch {
                    Ensure-NuddcNativeInterops
                    if (-not $item.PSIsContainer) {
                        [void][NuddcPublicInterop]::ScheduleDeleteOnReboot($item.FullName)
                    }
                    $reboot = $true
                }
            }
            Write-Warning ("Preserved {0} so uninstall can be re-run cleanly after reboot/replug." -f $scriptsSubDir)
            return [PSCustomObject]@{ RebootRequired = $reboot }
        }

        # Ensure our own working directory does not lock Program Files\NUDDC_Unofficial during removal.
        try {
            $curPath = [System.IO.Path]::GetFullPath((Get-Location).ProviderPath).TrimEnd('\')
            $dstNorm = [System.IO.Path]::GetFullPath($dstDir).TrimEnd('\')
            if ($curPath -ieq $dstNorm -or $curPath.StartsWith($dstNorm + '\', [System.StringComparison]::OrdinalIgnoreCase)) {
                Set-Location -LiteralPath ([System.IO.Path]::GetTempPath())
            }
        } catch {}

        try {
            Remove-Item -LiteralPath $dstDir -Recurse -Force -ErrorAction Stop
            Write-Host ("[OK] Removed {0}" -f $dstDir) -ForegroundColor Green
        } catch {
            Ensure-NuddcNativeInterops
            $scheduledCount = 0
            $remFiles = @(Get-ChildItem -LiteralPath $dstDir -Recurse -File -Force -ErrorAction SilentlyContinue)
            foreach ($rf in $remFiles) {
                try {
                    Remove-Item -LiteralPath $rf.FullName -Force -ErrorAction Stop
                } catch {
                    if ([NuddcPublicInterop]::ScheduleDeleteOnReboot($rf.FullName)) {
                        $scheduledCount++
                    }
                    $reboot = $true
                }
            }
            $remDirs = @(Get-ChildItem -LiteralPath $dstDir -Recurse -Directory -Force -ErrorAction SilentlyContinue |
                Sort-Object { $_.FullName.Length } -Descending)
            foreach ($rd in $remDirs) {
                try {
                    Remove-Item -LiteralPath $rd.FullName -Force -ErrorAction Stop
                } catch {
                    [void][NuddcPublicInterop]::ScheduleDeleteOnReboot($rd.FullName)
                    $reboot = $true
                }
            }
            if (Test-Path -LiteralPath $dstDir) {
                try {
                    Remove-Item -LiteralPath $dstDir -Force -ErrorAction Stop
                } catch {
                    [void][NuddcPublicInterop]::ScheduleDeleteOnReboot($dstDir)
                    $reboot = $true
                }
            }
            if ($reboot) {
                Write-Warning ("Some files in {0} were in use (e.g. running NuddcPanel.exe or loaded ASIO DLL); scheduled {1} locked item(s) and folder for automatic deletion on next reboot." -f $dstDir, $scheduledCount)
            } else {
                Write-Host ("[OK] Removed {0}" -f $dstDir) -ForegroundColor Green
            }
        }
    }
    return [PSCustomObject]@{ RebootRequired = $reboot }
}

function Remove-NuddcInstalledPublicTestCert {
    $certRecordPath = Join-Path $script:NuddcProgramDataDir 'installed_cert.json'
    if (-not (Test-Path -LiteralPath $certRecordPath -PathType Leaf)) {
        return $true
    }
    try {
        $thumbs = Get-NuddcTrackedCertThumbprints -RecordPath $certRecordPath
    } catch {
        Write-Warning ("Could not read public test certificate record ({0}): {1}" -f $certRecordPath, $_.Exception.Message)
        return $false
    }

    if ($thumbs.Count -eq 0) {
        return $true
    }

    $allClean = $true
    foreach ($thumb in $thumbs) {
        foreach ($store in @('Cert:\LocalMachine\TrustedPublisher', 'Cert:\LocalMachine\Root')) {
            try {
                $certItemPath = "{0}\{1}" -f $store, $thumb
                if (Test-Path -LiteralPath $certItemPath) {
                    Remove-Item -LiteralPath $certItemPath -Force -ErrorAction Stop
                    Write-Host ("[OK] Removed public test certificate ({0}) from {1}" -f $thumb, $store) -ForegroundColor Green
                }
            } catch {
                $allClean = $false
                Write-Warning ("Could not remove public test certificate ({0}) from {1}: {2}" -f $thumb, $store, $_.Exception.Message)
            }
        }
    }
    return $allClean
}
