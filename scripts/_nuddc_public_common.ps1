#Requires -Version 5.1
# SPDX-License-Identifier: GPL-3.0-only
<#
.SYNOPSIS
    Shared helper library for NU-DDC Unofficial Minimal Driver (Public Edition v1.2.4).
    Zero WDK / Visual Studio / vendor OEM driver dependency.
    Never exports, copies, or deletes pre-existing third-party OEM drivers.
.NOTES
    Windows PowerShell 5.1 compatible. Pure 7-bit ASCII.
#>

Set-StrictMode -Version Latest

$script:NuddcPublicVersion          = '1.2.4.0'
$script:NuddcParentHardwareId       = 'USB\VID_20B1&PID_3066'
$script:NuddcKsChildHardwareId      = 'NUDDC_ENUM\VID_20B1&PID_3066&KS'
$script:NuddcInstallDir             = Join-Path $env:ProgramFiles 'NUDDC_Unofficial'
$script:NuddcProgramDataDir         = Join-Path $env:ProgramData 'NUDDC_Unofficial'
$script:NuddcRegHklmKey             = 'HKLM:\Software\NuddcUnofficial'
$script:NuddcPnpUtilExe             = Join-Path $env:SystemRoot 'System32\pnputil.exe'
$script:NuddcAsioClsid              = '{6E3D7A41-9B12-4F8C-A310-20B130660012}'
$script:NuddcCustomChildInfNames    = @('nuddc_ks.inf')
$script:NuddcCustomParentInfNames   = @('nuddc_hybrid.inf', 'nuddc_direct.inf', 'nuddc_asio_only.inf', 'nuddc_drv.inf')
$script:NuddcKnownForeignKeywords   = @('topping', 'd30', 'd50', 'd10', 'e30', 'smsl', 'su-8', 'su-9', 'm500', 'gustard', 'fiio', 'ifi', 'khadas', 'singxer', 'denafrips', 'holo', 'dx3', 'dx7', 'sabaj', 'loxjie', 'audio-gd', 'aune', 'shanling', 'cayin', 'yulong', 'douk', 'diyinhk')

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
    private const uint DN_HAS_PROBLEM = 0x00000400;
    private const uint DN_PRIVATE_PROBLEM = 0x00008000;
    private const int CM_PROB_PHANTOM = 45;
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
                OemInf      = $_.Name.ToLowerInvariant()
                OriginalInf = (Split-Path -Leaf $dsPath).ToLowerInvariant()
            })
        }
    }
    return $items.ToArray()
}

function Remove-AllNuddcCustomDriversPublic {
    $rebootRequired = $false
    $allOems = Get-NuddcPublishedOemInfs
    if ($null -eq $allOems) { $allOems = @() } else { $allOems = @($allOems) }
    $orderedTargets = @($script:NuddcCustomChildInfNames + $script:NuddcCustomParentInfNames)

    foreach ($origName in $orderedTargets) {
        $matchedOems = @($allOems | Where-Object { $null -ne $_ -and $_.OriginalInf -ieq $origName })
        foreach ($m in $matchedOems) {
            Write-Host ("Removing existing custom driver package: {0} ({1})" -f $m.OemInf, $m.OriginalInf) -ForegroundColor Yellow
            $res = Invoke-NuddcNativeCommand -FilePath $script:NuddcPnpUtilExe -Arguments @('/delete-driver', $m.OemInf, '/uninstall', '/force')
            if ($res.ExitCode -eq 3010) { $rebootRequired = $true }
            elseif ($res.ExitCode -ne 0) {
                $detail = if ($res.Combined) { " ($($res.Combined.Trim()))" } else { '' }
                Write-Warning ("pnputil /delete-driver {0} returned exit code {1}{2}" -f $m.OemInf, $res.ExitCode, $detail)
            }
        }
    }
    return [PSCustomObject]@{ RebootRequired = $rebootRequired }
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
    $fullInf = [System.IO.Path]::GetFullPath($InfPath)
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
    if (Test-Path -LiteralPath $DestinationPath -PathType Leaf) {
        $srcHash = (Get-FileHash -LiteralPath $SourcePath -Algorithm SHA256).Hash
        $dstHash = (Get-FileHash -LiteralPath $DestinationPath -Algorithm SHA256).Hash
        if ($srcHash -eq $dstHash) {
            Unblock-File -LiteralPath $DestinationPath -ErrorAction SilentlyContinue
            return [PSCustomObject]@{ RebootRequired = $false }
        }
    }
    try {
        Copy-Item -LiteralPath $SourcePath -Destination $DestinationPath -Force -ErrorAction Stop
        Unblock-File -LiteralPath $DestinationPath -ErrorAction SilentlyContinue
        return [PSCustomObject]@{ RebootRequired = $false }
    } catch {
        if (-not (Test-Path -LiteralPath $DestinationPath -PathType Leaf)) {
            throw
        }
        # Atomic rename-replace for in-use DLL/EXE + schedule reboot deletion of .old backup
        Ensure-NuddcNativeInterops
        $backupOld = "{0}.old.{1}" -f $DestinationPath, ([DateTime]::UtcNow.ToString('yyyyMMddHHmmssfff'))
        Move-Item -LiteralPath $DestinationPath -Destination $backupOld -Force -ErrorAction Stop
        try {
            Copy-Item -LiteralPath $SourcePath -Destination $DestinationPath -Force -ErrorAction Stop
            Unblock-File -LiteralPath $DestinationPath -ErrorAction SilentlyContinue
        } catch {
            try { Move-Item -LiteralPath $backupOld -Destination $DestinationPath -Force -ErrorAction SilentlyContinue } catch {}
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
            $fullSrc = [System.IO.Path]::GetFullPath($scSrc)
            $fullDst = [System.IO.Path]::GetFullPath($scDst)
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
    New-ItemProperty -LiteralPath $script:NuddcRegHklmKey -Name 'PackageRoot' -Value ([System.IO.Path]::GetFullPath($PublicRoot)) -PropertyType String -Force | Out-Null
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
