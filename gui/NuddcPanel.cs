// SPDX-License-Identifier: GPL-3.0-only
// =============================================================================
// WATERFALL NU-DDC Native WPF Control Panel (NuddcPanel.cs)
// Clean RME / XMOS-inspired Light-Theme .NET 4.8 WPF Control Panel.
// Single-screen at-a-glance layout (zero tabs, zero main-screen scrolling),
// 1-click segmented toggles, always-visible plain-Japanese Guide Panel,
// dedicated light sub-windows (Diagnostics/Log, 15-Item Help).
//
// Strict scope: NU-DDC driver switching, live tuning, diagnostics.
// Zero external NuGet/DLLs. Zero tray residency. Zero background polling timers.
// Zero Regex. Compiles /warnaserror+ clean with built-in .NET 4.8 csc.exe.
// =============================================================================

using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Documents;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Markup;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Shapes;
using System.Windows.Threading;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;

[assembly: AssemblyTitle("NU-DDC Unofficial Control Panel")]
[assembly: AssemblyDescription("Unofficial light-theme WPF control panel for WATERFALL NU-DDC (GPL-3.0-only)")]
[assembly: AssemblyCompany("NU-DDC Unofficial Driver Project")]
[assembly: AssemblyProduct("NU-DDC Unofficial Minimal Driver")]
[assembly: AssemblyCopyright("Copyright (C) 2026 NU-DDC Unofficial Driver Project (GPL-3.0-only)")]
[assembly: AssemblyVersion("1.2.9.0")]
[assembly: AssemblyFileVersion("1.2.9.0")]

namespace NuddcPanel
{
    // =========================================================================
    // Win32 Native Interop (PnP, TelemetryLease IOCTL, Single-Instance, Console/Footprint)
    // =========================================================================
    internal static class NativeMethods
    {
        public static readonly Guid NuddcDeviceInterfaceGuid = new Guid("6E3D7A41-9B12-4F8C-A310-20B130660001");
        public const uint CM_LOCATE_DEVNODE_NORMAL = 0x00000000;
        public const uint CM_GET_DEVICE_INTERFACE_LIST_PRESENT = 0x00000000;
        public const uint CR_SUCCESS = 0x00000000;
        public const uint CR_BUFFER_SMALL = 0x0000001A;
        public const uint CM_MAX_DEVICE_INTERFACE_LIST_CHARS = 1048576U; // 2 MiB UTF-16 safety cap
        public const int CM_DEVICE_INTERFACE_LIST_MAX_RETRIES = 4;
        public const uint DN_NEED_RESTART = 0x00000100;
        public const uint DN_HAS_PROBLEM = 0x00000400;
        public const uint CM_PROB_NEED_RESTART = 14U;

        public const int ATTACH_PARENT_PROCESS = -1;
        public static readonly IntPtr HWND_BROADCAST = new IntPtr(0xffff);
        public const uint ASFW_ANY = 0xFFFFFFFFU;
        public const uint MSGFLT_ALLOW = 1U;

        public const int PROCESS_SYSTEM_DPI_AWARE = 1;
        public static readonly IntPtr DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = new IntPtr(-4);
        public const uint GR_GDIOBJECTS = 0;
        public const uint GR_USEROBJECTS = 1;

        [DllImport("user32.dll", SetLastError = false)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool SetProcessDPIAware();

        [DllImport("user32.dll", SetLastError = false)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool SetProcessDpiAwarenessContext(IntPtr dpiContext);

        [DllImport("shcore.dll", SetLastError = false)]
        public static extern int SetProcessDpiAwareness(int awareness);

        [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        public static extern uint RegisterWindowMessage(string lpString);

        [DllImport("user32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool PostMessage(IntPtr hWnd, uint msg, IntPtr wParam, IntPtr lParam);

        [DllImport("user32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool SetForegroundWindow(IntPtr hWnd);

        [DllImport("user32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool AllowSetForegroundWindow(uint dwProcessId);

        [DllImport("user32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool ChangeWindowMessageFilterEx(
            IntPtr hWnd,
            uint msg,
            uint action,
            IntPtr pChangeFilterStruct);

        internal static bool AllowWindowMessageAcrossUipi(IntPtr hwnd, uint msg)
        {
            if (hwnd == IntPtr.Zero || msg == 0U) { return false; }
            try
            {
                return ChangeWindowMessageFilterEx(hwnd, msg, MSGFLT_ALLOW, IntPtr.Zero);
            }
            catch (EntryPointNotFoundException)
            {
                return false;
            }
        }

        [DllImport("user32.dll")]
        public static extern uint GetGuiResources(IntPtr hProcess, uint uiFlags);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool AttachConsole(int dwProcessId);

        [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
        public static extern uint CM_Locate_DevNodeW(out uint pdnDevInst, string pDeviceID, uint ulFlags);

        [DllImport("cfgmgr32.dll")]
        public static extern uint CM_Get_DevNode_Status(out uint pulStatus, out uint pulProblemNumber, uint dnDevInst, uint ulFlags);

        [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
        public static extern uint CM_Get_Device_Interface_List_SizeW(
            out uint pulLen,
            ref Guid interfaceClassGuid,
            string pDeviceID,
            uint ulFlags);

        [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
        public static extern uint CM_Get_Device_Interface_ListW(
            ref Guid interfaceClassGuid,
            string pDeviceID,
            char[] buffer,
            uint bufferLen,
            uint ulFlags);

        public const uint GENERIC_READ = 0x80000000U;
        public const uint FILE_SHARE_READ = 0x00000001U;
        public const uint FILE_SHARE_WRITE = 0x00000002U;
        public const uint OPEN_EXISTING = 3U;
        public const uint FILE_ATTRIBUTE_NORMAL = 0x00000080U;
        public const uint IOCTL_NUDDC_SET_TELEMETRY_LEASE = 0x8000601CU;
        public const int ERROR_INVALID_FUNCTION = 1;
        public const int ERROR_ACCESS_DENIED = 5;
        public const int ERROR_SHARING_VIOLATION = 32;
        public const int ERROR_INSUFFICIENT_BUFFER = 122;
        public const int ERROR_BUSY = 170;

        public const string NuddcDosDeviceGuidSuffix = "#{6e3d7a41-9b12-4f8c-a310-20b130660001}";
        public const string NuddcPriorityVidPid = "VID_20B1&PID_3066";

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        public static extern uint QueryDosDeviceW(
            string lpDeviceName,
            [Out] char[] lpTargetPath,
            uint ucchMax);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        public static extern SafeFileHandle CreateFileW(
            string lpFileName,
            uint dwDesiredAccess,
            uint dwShareMode,
            IntPtr lpSecurityAttributes,
            uint dwCreationDisposition,
            uint dwFlagsAndAttributes,
            IntPtr hTemplateFile);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool DeviceIoControl(
            SafeFileHandle hDevice,
            uint dwIoControlCode,
            ref uint lpInBuffer,
            uint nInBufferSize,
            IntPtr lpOutBuffer,
            uint nOutBufferSize,
            out uint lpBytesReturned,
            IntPtr lpOverlapped);

        public static bool IsNuddcAccessConflictError(int win32Err)
        {
            return (win32Err == ERROR_SHARING_VIOLATION) ||
                   (win32Err == ERROR_BUSY) ||
                   (win32Err == ERROR_ACCESS_DENIED);
        }

        public static bool ContainsAsciiCaseInsensitive(char[] buf, int start, int len, string needle)
        {
            if (buf == null || string.IsNullOrEmpty(needle) || start < 0 || len < needle.Length || start + len > buf.Length)
            {
                return false;
            }
            int nLen = needle.Length;
            int maxI = start + len - nLen;
            for (int i = start; i <= maxI; i++)
            {
                bool match = true;
                for (int j = 0; j < nLen; j++)
                {
                    char a = buf[i + j];
                    char b = needle[j];
                    if (a >= 'A' && a <= 'Z') { a = (char)(a + ('a' - 'A')); }
                    if (b >= 'A' && b <= 'Z') { b = (char)(b + ('a' - 'A')); }
                    if (a != b)
                    {
                        match = false;
                        break;
                    }
                }
                if (match) { return true; }
            }
            return false;
        }

        // Zero-allocation Multi-SZ scan: allocates only the single winning string.
        public static string SelectPreferredNuddcDeviceInterfaceFromMultiSz(char[] multiSz, int charCount)
        {
            if (multiSz == null || charCount <= 0)
            {
                return null;
            }
            int limit = Math.Min(charCount, multiSz.Length);
            int firstStart = -1;
            int firstLen = 0;
            int idx = 0;
            while (idx < limit)
            {
                if (multiSz[idx] == '\0')
                {
                    break;
                }
                int start = idx;
                while (idx < limit && multiSz[idx] != '\0')
                {
                    idx++;
                }
                int segLen = idx - start;
                if (segLen > 0)
                {
                    if (firstStart < 0)
                    {
                        firstStart = start;
                        firstLen = segLen;
                    }
                    if (ContainsAsciiCaseInsensitive(multiSz, start, segLen, NuddcPriorityVidPid))
                    {
                        return new string(multiSz, start, segLen);
                    }
                }
                if (idx < limit && multiSz[idx] == '\0')
                {
                    idx++;
                }
            }
            return (firstStart >= 0) ? new string(multiSz, firstStart, firstLen) : null;
        }

        // Pure testable 2-pass QueryDosDeviceW buffer selector (Pass 0: GUID+VID/PID, Pass 1: GUID fallback).
        public static string SelectNuddcDosDeviceFromQueryBuffer(char[] dosBuf, int writtenChars)
        {
            if (dosBuf == null || writtenChars <= 0)
            {
                return null;
            }
            int limit = Math.Min(writtenChars, dosBuf.Length);
            for (int pass = 0; pass < 2; pass++)
            {
                int pos = 0;
                while (pos < limit)
                {
                    if (dosBuf[pos] == '\0') { break; }
                    int end = pos;
                    while (end < limit && dosBuf[end] != '\0') { end++; }
                    if (end >= limit) { break; }
                    int segLen = end - pos;
                    if (segLen > 0 && ContainsAsciiCaseInsensitive(dosBuf, pos, segLen, NuddcDosDeviceGuidSuffix))
                    {
                        bool isPriority = ContainsAsciiCaseInsensitive(dosBuf, pos, segLen, NuddcPriorityVidPid);
                        if ((pass == 0 && isPriority) || (pass == 1 && !isPriority))
                        {
                            return @"\\?\" + new string(dosBuf, pos, segLen);
                        }
                    }
                    pos = end + 1;
                }
            }
            return null;
        }

        public static string FindFirstNuddcDeviceInterfacePath()
        {
            Guid ifaceGuid = NuddcDeviceInterfaceGuid;
            for (int attempt = 0; attempt < CM_DEVICE_INTERFACE_LIST_MAX_RETRIES; attempt++)
            {
                uint len = 0U;
                uint sizeCr = CM_Get_Device_Interface_List_SizeW(
                    out len, ref ifaceGuid, null, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
                if (sizeCr != CR_SUCCESS || len <= 1U || len > CM_MAX_DEVICE_INTERFACE_LIST_CHARS)
                {
                    return null;
                }
                char[] buf = new char[len];
                uint listCr = CM_Get_Device_Interface_ListW(
                    ref ifaceGuid, null, buf, len, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
                if (listCr == CR_BUFFER_SMALL)
                {
                    continue;
                }
                if (listCr != CR_SUCCESS)
                {
                    return null;
                }
                return SelectPreferredNuddcDeviceInterfaceFromMultiSz(buf, (int)len);
            }
            return null;
        }

        // [RT6-1 / C2] Zero-DLL QueryDosDeviceW 2-pass discovery + single-CreateFileW direct open.
        // Falls back to cfgmgr32.dll ONLY on 0 live QueryDosDeviceW hits without an access conflict.
        public static SafeFileHandle TryOpenFirstNuddcDeviceHandle(uint desiredAccess, out int lastWin32Error, out bool accessConflict)
        {
            lastWin32Error = 0;
            accessConflict = false;

            int[] capTiers = new int[] { 16384, 65536, 262144, 524288 }; // 32 -> 128 -> 512 -> 1024 KiB
            char[] dosBuf = null;
            int writtenChars = 0;
            for (int tier = 0; tier < capTiers.Length; tier++)
            {
                char[] buf = new char[capTiers[tier]];
                uint res = QueryDosDeviceW(null, buf, (uint)buf.Length);
                if (res > 0U)
                {
                    dosBuf = buf;
                    writtenChars = (res <= (uint)buf.Length) ? (int)res : buf.Length;
                    break;
                }
                int err = Marshal.GetLastWin32Error();
                if (err != ERROR_INSUFFICIENT_BUFFER)
                {
                    break;
                }
            }

            if (dosBuf != null && writtenChars > 0)
            {
                int limit = Math.Min(writtenChars, dosBuf.Length);
                for (int pass = 0; pass < 2; pass++)
                {
                    int pos = 0;
                    while (pos < limit)
                    {
                        if (dosBuf[pos] == '\0') { break; }
                        int end = pos;
                        while (end < limit && dosBuf[end] != '\0') { end++; }
                        if (end >= limit) { break; }
                        int segLen = end - pos;
                        pos = end + 1;
                        if (segLen <= 0 || !ContainsAsciiCaseInsensitive(dosBuf, end - segLen, segLen, NuddcDosDeviceGuidSuffix))
                        {
                            continue;
                        }
                        bool isPriority = ContainsAsciiCaseInsensitive(dosBuf, end - segLen, segLen, NuddcPriorityVidPid);
                        if ((pass == 0 && !isPriority) || (pass == 1 && isPriority))
                        {
                            continue;
                        }
                        string candidate = @"\\?\" + new string(dosBuf, end - segLen, segLen);
                        SafeFileHandle h = CreateFileW(
                            candidate,
                            desiredAccess,
                            FILE_SHARE_READ | FILE_SHARE_WRITE,
                            IntPtr.Zero,
                            OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL,
                            IntPtr.Zero);
                        if (h != null && !h.IsInvalid)
                        {
                            return h;
                        }
                        int openErr = Marshal.GetLastWin32Error();
                        if (h != null) { h.Dispose(); }
                        if (IsNuddcAccessConflictError(openErr))
                        {
                            lastWin32Error = openErr;
                            accessConflict = true;
                            return null;
                        }
                    }
                }
            }

            // Cold fallback to cfgmgr32.dll only on 0 live QueryDosDeviceW hits.
            string cmPath = FindFirstNuddcDeviceInterfacePath();
            if (string.IsNullOrEmpty(cmPath))
            {
                return null;
            }
            SafeFileHandle hCm = CreateFileW(
                cmPath,
                desiredAccess,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                IntPtr.Zero,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                IntPtr.Zero);
            if (hCm != null && !hCm.IsInvalid)
            {
                return hCm;
            }
            lastWin32Error = Marshal.GetLastWin32Error();
            accessConflict = IsNuddcAccessConflictError(lastWin32Error);
            if (hCm != null) { hCm.Dispose(); }
            return null;
        }

        public static void EnableDpiAwareness()
        {
            try { if (SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) { return; } }
            catch (Exception) { }
            try { SetProcessDpiAwareness(PROCESS_SYSTEM_DPI_AWARE); return; }
            catch (Exception) { }
            try { SetProcessDPIAware(); }
            catch (Exception) { }
        }
    }

    // =========================================================================
    // Data Models
    // =========================================================================
    internal enum DriverBindingKind
    {
        NotConnected,
        EditionAAsioOnly,
        EditionBHybrid,
        VendorOemDriver,
        WindowsInbox,
        OtherOrError
    }

    internal enum DriverSwitchTarget
    {
        Hybrid,
        AsioOnly,
        UninstallRollback
    }

    internal sealed class DriverSwitchPlan
    {
        public string ActionTitle = string.Empty;
        public string ScriptFileName = string.Empty;
        public string ExtraArgs = string.Empty;
        public bool RequiresDeviceConnected;
    }

    internal sealed class ComboItem
    {
        public readonly string Label;
        public readonly string Value;

        public ComboItem(string label, string value)
        {
            Label = label;
            Value = value;
        }

        public override string ToString() { return Label; }
    }

    internal sealed class DropoutEvaluation
    {
        public bool HasError;
        public bool IsWarning;
        public long ErrorCount;
        public string PillText = "音切れ: 0回（正常）";
    }

    internal enum TelemetryLeaseAcquireStatus
    {
        Acquired,
        UnsupportedLegacy,
        Failed
    }

    internal sealed class TelemetryLeaseAcquireResult
    {
        public TelemetryLeaseAcquireStatus Status = TelemetryLeaseAcquireStatus.Failed;
        public string ErrorMessage = string.Empty;
    }

    // Persistent WDFFILEOBJECT telemetry lease holder (auto-released by kernel on close/crash/taskkill)
    internal sealed class TelemetryLeaseHandle : IDisposable
    {
        private readonly object _sync = new object();
        private SafeFileHandle _handle;
        private bool _disposed;

        public TelemetryLeaseAcquireResult Acquire()
        {
            TelemetryLeaseAcquireResult res = new TelemetryLeaseAcquireResult();
            lock (_sync)
            {
                if (_disposed)
                {
                    res.Status = TelemetryLeaseAcquireStatus.Failed;
                    res.ErrorMessage = "TelemetryLeaseHandle already disposed.";
                    return res;
                }
                if (_handle != null && !_handle.IsInvalid && !_handle.IsClosed)
                {
                    res.Status = TelemetryLeaseAcquireStatus.Acquired;
                    return res;
                }

                int openErr;
                bool openConflict;
                SafeFileHandle h = NativeMethods.TryOpenFirstNuddcDeviceHandle(
                    NativeMethods.GENERIC_READ, out openErr, out openConflict);
                if (h == null || h.IsInvalid)
                {
                    if (h != null) { h.Dispose(); }
                    res.Status = TelemetryLeaseAcquireStatus.Failed;
                    res.ErrorMessage = (openErr != 0)
                        ? ("CreateFileW failed (Win32=" + openErr.ToString(CultureInfo.InvariantCulture) + ").")
                        : "GUID_DEVINTERFACE_NUDDC device interface not found.";
                    return res;
                }

                uint enable = 1U;
                uint bytesRet = 0U;
                bool ok = NativeMethods.DeviceIoControl(
                    h,
                    NativeMethods.IOCTL_NUDDC_SET_TELEMETRY_LEASE,
                    ref enable,
                    4U,
                    IntPtr.Zero,
                    0U,
                    out bytesRet,
                    IntPtr.Zero);
                if (!ok)
                {
                    int err = Marshal.GetLastWin32Error();
                    h.Dispose();
                    if (err == NativeMethods.ERROR_INVALID_FUNCTION)
                    {
                        res.Status = TelemetryLeaseAcquireStatus.UnsupportedLegacy;
                        res.ErrorMessage = "Legacy driver without IOCTL_NUDDC_SET_TELEMETRY_LEASE.";
                    }
                    else
                    {
                        res.Status = TelemetryLeaseAcquireStatus.Failed;
                        res.ErrorMessage = "IOCTL_NUDDC_SET_TELEMETRY_LEASE failed (Win32=" + err.ToString(CultureInfo.InvariantCulture) + ").";
                    }
                    return res;
                }

                _handle = h;
                res.Status = TelemetryLeaseAcquireStatus.Acquired;
                return res;
            }
        }

        public void Release()
        {
            lock (_sync)
            {
                ReleaseLocked();
            }
        }

        private void ReleaseLocked()
        {
            if (_handle == null) { return; }
            SafeFileHandle h = _handle;
            _handle = null;
            try
            {
                if (!h.IsInvalid && !h.IsClosed)
                {
                    uint disable = 0U;
                    uint bytesRet = 0U;
                    NativeMethods.DeviceIoControl(
                        h,
                        NativeMethods.IOCTL_NUDDC_SET_TELEMETRY_LEASE,
                        ref disable,
                        4U,
                        IntPtr.Zero,
                        0U,
                        out bytesRet,
                        IntPtr.Zero);
                }
            }
            catch (Exception) { }
            finally
            {
                try { h.Dispose(); } catch (Exception) { }
            }
        }

        public void Dispose()
        {
            lock (_sync)
            {
                _disposed = true;
                ReleaseLocked();
            }
        }
    }

    internal sealed class CrystalLockEvaluation
    {
        public bool IsEnabled;
        public bool IsStopped;
        public bool IsTracking;
        public string PillText = "停止中";
    }

    internal sealed class GuideEntry
    {
        public string Key;
        public string Title;
        public string TechName;
        public bool TechNameFirst;
        public string RecommendedBadge;
        public string WhatItDoes;
        public string ImpactText;
        public string NoteText;

        public GuideEntry(string key, string title, string techName, string recommendedBadge, string whatItDoes, string impactText, string noteText)
            : this(key, title, techName, false, recommendedBadge, whatItDoes, impactText, noteText)
        {
        }

        public GuideEntry(string key, string title, string techName, bool techNameFirst, string recommendedBadge, string whatItDoes, string impactText, string noteText)
        {
            Key = key;
            Title = title;
            TechName = techName ?? string.Empty;
            TechNameFirst = techNameFirst;
            RecommendedBadge = recommendedBadge ?? string.Empty;
            WhatItDoes = whatItDoes ?? string.Empty;
            ImpactText = impactText ?? string.Empty;
            NoteText = noteText ?? string.Empty;
        }

        public string BuildHeadingPlainText()
        {
            if (string.IsNullOrEmpty(TechName)) { return Title ?? string.Empty; }
            if (TechNameFirst) { return TechName + "（" + (Title ?? string.Empty) + "）"; }
            return (Title ?? string.Empty) + "（" + TechName + "）";
        }
    }

    internal sealed class PnpDeviceSnapshot
    {
        public bool FoundPresent;
        public DriverBindingKind BindingKind = DriverBindingKind.NotConnected;
        public string BindingLabel = "未接続";
        public string InstanceId = string.Empty;
        public string Service = string.Empty;
        public string DeviceClass = string.Empty;
        public string Manufacturer = string.Empty;
        public string DriverVersion = string.Empty;
        public string DriverDate = string.Empty;
        public string InfPath = string.Empty;
        public uint ProblemCode;
        public bool NeedRestart;
        public int? EnableWasapiChild;
        public bool KsChildPresent;
        public uint KsChildProblemCode;
        public string KsChildService = string.Empty;
    }

    internal sealed class TuningSnapshot
    {
        public bool HasValues;
        public int Generation;
        public int UrbMsReq = 16;
        public int UrbMsEff = 16;
        public int QueueReq = 3;
        public int QueueEff = 3;
        public int ZeroCopy = 1;
        public string FbUrbReq = "auto";
        public int FbUrbEff = 16;
        public int FbAlign = 1;
        public string FbFilter = "ultra-pure";
        public string Pacing = "ds";
        public int IirShiftKReq = 6;
        public int IirShiftKEff = 6;
        public string StartMode = "explicit";
        public int StartMarginFrames;
        public string TargetAsioCpuArg = "auto";
        public string SimdMode = "sse2-nt";
        public int BatchMultiplier = 1;
        public int BatchMultiplierEff = 1;
        public int TelemetryMode;
        public int FbSparseReq = 1;
        public int ChainedMdlReq = 1;
        public int PpmCacheReq = 1;
        public bool FbSparseActive = true;
        public bool FbSparseFallback;
        public bool ChainedMdlActive = true;
        public bool ChainedMdlFallback;
        public int RateChangePrerollMs = 40;
        public int ExtFlagsRaw = 0x0507;
        public bool CrystalLockedReal;
        public bool Type2ActiveReal;
        public bool TelemLeaseActive;
        public string FbSparseStatus = "ON";
        public string ChainedMdlStatus = "ON";
        public string PpmCacheStatus = "ON";
        public string ClampedFlags = "none";

        public bool IsPrerollClamped
        {
            get
            {
                return !string.IsNullOrEmpty(ClampedFlags) &&
                       ClampedFlags.IndexOf("PrerollMs", StringComparison.OrdinalIgnoreCase) >= 0;
            }
        }

        public TuningSnapshot Clone() { return (TuningSnapshot)MemberwiseClone(); }
    }

    internal sealed class CustomPresetData
    {
        public int UrbMs = 16;
        public int Queue = 3;
        public int ZeroCopy = 1;
        public string FbUrb = "auto";
        public int FbAlign = 1;
        public int FbSparse = 1;
        public int ChainedMdl = 1;
        public string FbFilter = "ultra-pure";
        public int IirK = 6;
        public string Pacing = "ds";
        public string StartMode = "explicit";
        public int StartMarginFrames = -1;
        public string SimdMode = "sse2-nt";
        public int BatchRefill = 1;
        public int PpmCache = 1;
        public int PrerollMs = 40;
        public string TargetAsioCpu = "keep";
        public string BufferFrames = "auto";
        public string SavedAt = string.Empty;

        public static string NormalizeTargetAsioCpu(string raw)
        {
            if (string.IsNullOrEmpty(raw)) { return "keep"; }
            string s = raw.Trim().ToLowerInvariant();
            if (s.Length == 0 || s == "keep" || s == "unchanged") { return "keep"; }
            if (s == "auto" || s == "default") { return "auto"; }
            int cpu;
            if (int.TryParse(s, NumberStyles.Integer, CultureInfo.InvariantCulture, out cpu) &&
                cpu >= 0 && cpu <= 63)
            {
                return cpu.ToString(CultureInfo.InvariantCulture);
            }
            return "keep";
        }

        public static bool TargetAsioCpuMatches(string savedCpu, string liveCpuArg)
        {
            string normSaved = NormalizeTargetAsioCpu(savedCpu);
            if (string.Equals(normSaved, "keep", StringComparison.OrdinalIgnoreCase)) { return true; }
            string normLive = NormalizeTargetAsioCpu(liveCpuArg);
            if (string.Equals(normLive, "keep", StringComparison.OrdinalIgnoreCase)) { normLive = "auto"; }
            return string.Equals(normSaved, normLive, StringComparison.OrdinalIgnoreCase);
        }

        public static string NormalizeFbUrb(string raw)
        {
            if (string.IsNullOrEmpty(raw)) { return "auto"; }
            string s = raw.Trim().ToLowerInvariant();
            if (s == "auto" || s == "0") { return "auto"; }
            if (s == "4" || s == "8" || s == "16") { return s; }
            return "auto";
        }

        public static string NormalizeBufferFrames(string raw)
        {
            if (string.IsNullOrEmpty(raw)) { return "auto"; }
            string s = raw.Trim().ToLowerInvariant();
            if (s == "auto" || s == "0") { return "auto"; }
            if (s == "harmonic-long" || s == "harmonic_long" || s == "2") { return "harmonic-long"; }
            if (s == "harmonic" || s == "1") { return "harmonic"; }
            int frames;
            if (int.TryParse(s, NumberStyles.Integer, CultureInfo.InvariantCulture, out frames) &&
                frames >= 64 && frames <= 8192 && (frames % 8) == 0)
            {
                return frames.ToString(CultureInfo.InvariantCulture);
            }
            return "auto";
        }

        public static int NormalizeBatchMultiplier(int v)
        {
            return (v == 1 || v == 2 || v == 4 || v == 8) ? v : 1;
        }

        public static int NormalizeBatchMultiplier(string raw)
        {
            if (string.IsNullOrEmpty(raw)) { return 1; }
            string s = raw.Trim().ToLowerInvariant();
            if (s.EndsWith("x", StringComparison.Ordinal)) { s = s.Substring(0, s.Length - 1).Trim(); }
            int parsed;
            if (int.TryParse(s, NumberStyles.Integer, CultureInfo.InvariantCulture, out parsed))
            {
                return NormalizeBatchMultiplier(parsed);
            }
            return 1;
        }

        public static int NormalizeUrbMs(int v)
        {
            return (v == 1 || v == 2 || v == 4 || v == 8 || v == 16) ? v : 16;
        }

        public static string NormalizeFbFilter(string raw)
        {
            return (!string.IsNullOrEmpty(raw) && raw.Trim().StartsWith("legacy", StringComparison.OrdinalIgnoreCase))
                ? "legacy"
                : "ultra-pure";
        }

        public static string NormalizePacing(string raw)
        {
            if (string.IsNullOrEmpty(raw)) { return "ds"; }
            string s = raw.Trim();
            if (s.StartsWith("blk16", StringComparison.OrdinalIgnoreCase) ||
                s.StartsWith("infra-blk16", StringComparison.OrdinalIgnoreCase) ||
                s.StartsWith("infra_blk16", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "2", StringComparison.Ordinal))
            {
                return "blk16";
            }
            if (s.StartsWith("simple", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "1", StringComparison.Ordinal))
            {
                return "simple";
            }
            return "ds";
        }

        public static string NormalizeStartMode(string raw)
        {
            return (!string.IsNullOrEmpty(raw) && string.Equals(raw.Trim(), "asap", StringComparison.OrdinalIgnoreCase))
                ? "asap"
                : "explicit";
        }

        public static string NormalizeSimdMode(string raw)
        {
            if (string.IsNullOrEmpty(raw)) { return "sse2-nt"; }
            string s = raw.Trim();
            if (string.Equals(s, "sse2", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "0", StringComparison.Ordinal)) { return "sse2"; }
            if (string.Equals(s, "avx2", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "1", StringComparison.Ordinal)) { return "avx2"; }
            if (string.Equals(s, "sse2-nt", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "sse2_nt", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "2", StringComparison.Ordinal)) { return "sse2-nt"; }
            if (string.Equals(s, "no-simd-nt", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "no_simd_nt", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "nosimd-nt", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "nosimd_nt", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "0-simd-nt", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "movnti", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "4", StringComparison.Ordinal)) { return "no-simd-nt"; }
            if (string.Equals(s, "no-simd", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "no_simd", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "nosimd", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "0-simd", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "scalar", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "3", StringComparison.Ordinal)) { return "no-simd"; }
            return "sse2-nt";
        }

        public void NormalizeInPlace()
        {
            UrbMs = NormalizeUrbMs(UrbMs);
            Queue = (Queue >= 2 && Queue <= 6) ? Queue : 3;
            ZeroCopy = (ZeroCopy != 0) ? 1 : 0;
            FbUrb = NormalizeFbUrb(FbUrb);
            FbAlign = (FbAlign != 0) ? 1 : 0;
            FbSparse = (FbSparse != 0) ? 1 : 0;
            ChainedMdl = (ChainedMdl != 0) ? 1 : 0;
            FbFilter = NormalizeFbFilter(FbFilter);
            IirK = (IirK >= 0 && IirK <= 7) ? IirK : 6;
            Pacing = NormalizePacing(Pacing);
            StartMode = NormalizeStartMode(StartMode);
            StartMarginFrames = (StartMarginFrames == -1 || (StartMarginFrames >= 2 && StartMarginFrames <= 16)) ? StartMarginFrames : -1;
            SimdMode = NormalizeSimdMode(SimdMode);
            BatchRefill = NormalizeBatchMultiplier(BatchRefill);
            PpmCache = (PpmCache != 0) ? 1 : 0;
            PrerollMs = (PrerollMs == -1 || (PrerollMs >= 0 && PrerollMs <= 500)) ? PrerollMs : 40;
            TargetAsioCpu = NormalizeTargetAsioCpu(TargetAsioCpu);
            BufferFrames = NormalizeBufferFrames(BufferFrames);
            if (SavedAt == null) { SavedAt = string.Empty; }
        }

        public static CustomPresetData FromSnapshot(TuningSnapshot t, int? asioBufferFrames, string fallbackBufferVal)
        {
            return FromSnapshot(t, asioBufferFrames, fallbackBufferVal, null);
        }

        public static CustomPresetData FromSnapshot(TuningSnapshot t, int? asioBufferFrames, string fallbackBufferVal, int? unclampedPrerollFallback)
        {
            CustomPresetData d = new CustomPresetData();
            if (t != null)
            {
                d.UrbMs = t.UrbMsReq;
                d.Queue = t.QueueReq;
                d.ZeroCopy = (t.ZeroCopy != 0) ? 1 : 0;
                d.FbUrb = t.FbUrbReq;
                d.FbAlign = (t.FbAlign != 0) ? 1 : 0;
                d.FbSparse = (t.FbSparseReq != 0) ? 1 : 0;
                d.ChainedMdl = (t.ChainedMdlReq != 0) ? 1 : 0;
                d.FbFilter = t.FbFilter;
                d.IirK = t.IirShiftKReq;
                d.Pacing = t.Pacing;
                d.StartMode = t.StartMode;
                d.StartMarginFrames = (t.StartMarginFrames >= 2 && t.StartMarginFrames <= 16) ? t.StartMarginFrames : -1;
                d.SimdMode = t.SimdMode;
                d.BatchRefill = NormalizeBatchMultiplier(t.BatchMultiplier);
                d.PpmCache = (t.PpmCacheReq != 0) ? 1 : 0;
                string liveCpu = NormalizeTargetAsioCpu(t.TargetAsioCpuArg);
                // Public Edition built-in presets preserve user's --asio-cpu (generic auto/OS-managed policy):
                // persist explicit dedicated-core pins ("0".."63") so Custom recall restores them, while
                // default "auto" saves as "keep" so Custom recall never clobbers a later CLI CPU pin.
                d.TargetAsioCpu = (string.Equals(liveCpu, "auto", StringComparison.OrdinalIgnoreCase) ||
                                   string.Equals(liveCpu, "keep", StringComparison.OrdinalIgnoreCase))
                    ? "keep"
                    : liveCpu;
                if (t.IsPrerollClamped)
                {
                    if (unclampedPrerollFallback.HasValue &&
                        unclampedPrerollFallback.Value >= 0 && unclampedPrerollFallback.Value <= 500)
                    {
                        d.PrerollMs = unclampedPrerollFallback.Value;
                    }
                    else
                    {
                        // Unknown unclamped preroll (GUI opened while WASAPI Shared clamped it):
                        // store -1 sentinel so recall omits --preroll and preserves kernel RequestedPrerollMs.
                        d.PrerollMs = -1;
                    }
                }
                else
                {
                    d.PrerollMs = t.RateChangePrerollMs;
                }
            }
            if (asioBufferFrames.HasValue)
            {
                if (asioBufferFrames.Value == 0) { d.BufferFrames = "auto"; }
                else if (asioBufferFrames.Value == 1) { d.BufferFrames = "harmonic"; }
                else if (asioBufferFrames.Value == 2) { d.BufferFrames = "harmonic-long"; }
                else { d.BufferFrames = asioBufferFrames.Value.ToString(CultureInfo.InvariantCulture); }
            }
            else
            {
                d.BufferFrames = fallbackBufferVal;
            }
            d.SavedAt = DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss", CultureInfo.InvariantCulture);
            d.NormalizeInPlace();
            return d;
        }

        public bool MatchesTuning(TuningSnapshot t)
        {
            if (t == null || !t.HasValues) { return false; }
            return UrbMs == t.UrbMsReq &&
                   Queue == t.QueueReq &&
                   ((ZeroCopy != 0) == (t.ZeroCopy != 0)) &&
                   string.Equals(NormalizeFbUrb(FbUrb), NormalizeFbUrb(t.FbUrbReq), StringComparison.OrdinalIgnoreCase) &&
                   ((FbAlign != 0) == (t.FbAlign != 0)) &&
                   ((FbSparse != 0) == (t.FbSparseReq != 0)) &&
                   ((ChainedMdl != 0) == (t.ChainedMdlReq != 0)) &&
                   string.Equals(NormalizeFbFilter(FbFilter), NormalizeFbFilter(t.FbFilter), StringComparison.OrdinalIgnoreCase) &&
                   IirK == t.IirShiftKReq &&
                   string.Equals(NormalizePacing(Pacing), NormalizePacing(t.Pacing), StringComparison.OrdinalIgnoreCase) &&
                   string.Equals(NormalizeStartMode(StartMode), NormalizeStartMode(t.StartMode), StringComparison.OrdinalIgnoreCase) &&
                   (StartMarginFrames < 2 || t.StartMarginFrames < 2 || StartMarginFrames == t.StartMarginFrames) &&
                   string.Equals(NormalizeSimdMode(SimdMode), NormalizeSimdMode(t.SimdMode), StringComparison.OrdinalIgnoreCase) &&
                   NormalizeBatchMultiplier(BatchRefill) == NormalizeBatchMultiplier(t.BatchMultiplier) &&
                   ((PpmCache != 0) == (t.PpmCacheReq != 0)) &&
                   TargetAsioCpuMatches(TargetAsioCpu, t.TargetAsioCpuArg) &&
                   (t.IsPrerollClamped || PrerollMs < 0 || PrerollMs == t.RateChangePrerollMs);
        }

        public string ToTuneArgs()
        {
            return ToTuneArgs(false);
        }

        public string ToTuneArgs(bool liveMonitorOn)
        {
            string baseArgs = string.Format(
                CultureInfo.InvariantCulture,
                "tune --urb {0} --queue {1} --zerocopy {2} --fb-urb {3} --fb-align {4} --fb-sparse {5} --chained-mdl {6} --fb-filter {7} --k {8} --pacing {9} --start {10} --asio-cpu {15} --simd {11} --batch {12} --telem {13} --ppm-cache {14}",
                NormalizeUrbMs(UrbMs),
                (Queue >= 2 && Queue <= 6) ? Queue : 3,
                (ZeroCopy != 0) ? 1 : 0,
                NormalizeFbUrb(FbUrb),
                (FbAlign != 0) ? 1 : 0,
                (FbSparse != 0) ? 1 : 0,
                (ChainedMdl != 0) ? 1 : 0,
                NormalizeFbFilter(FbFilter),
                (IirK >= 0 && IirK <= 7) ? IirK : 6,
                NormalizePacing(Pacing),
                NormalizeStartMode(StartMode),
                NormalizeSimdMode(SimdMode),
                NormalizeBatchMultiplier(BatchRefill),
                liveMonitorOn ? 1 : 0,
                (PpmCache != 0) ? 1 : 0,
                NormalizeTargetAsioCpu(TargetAsioCpu));
            if (StartMarginFrames >= 2 && StartMarginFrames <= 16)
            {
                baseArgs += string.Format(CultureInfo.InvariantCulture, " --margin {0}", StartMarginFrames);
            }
            if (PrerollMs >= 0 && PrerollMs <= 500)
            {
                baseArgs += string.Format(CultureInfo.InvariantCulture, " --preroll {0}", PrerollMs);
            }
            return baseArgs;
        }

        public string BuildSummarySubtitle()
        {
            string baseText = string.Format(
                CultureInfo.InvariantCulture,
                "保存済み: URB {0}ms / Q{1} / IIR {2} / 疎FB {3}",
                UrbMs,
                Queue,
                IirK,
                (FbSparse != 0) ? "ON" : "OFF");
            string normFb = NormalizeFbUrb(FbUrb);
            if (!string.Equals(normFb, "auto", StringComparison.OrdinalIgnoreCase))
            {
                baseText += " / FB " + normFb + "ms";
            }
            int batch = NormalizeBatchMultiplier(BatchRefill);
            if (batch > 1) { baseText += " / Batch " + batch.ToString(CultureInfo.InvariantCulture) + "x"; }
            if (string.Equals(NormalizePacing(Pacing), "blk16", StringComparison.OrdinalIgnoreCase))
            {
                baseText += " / Blk16";
            }
            if (ZeroCopy == 0) { baseText += " / ZC OFF"; }
            return baseText;
        }

        public TuningSnapshot ToTuningSnapshotForMatch()
        {
            TuningSnapshot t = new TuningSnapshot();
            t.HasValues = true;
            t.UrbMsReq = NormalizeUrbMs(UrbMs);
            t.UrbMsEff = t.UrbMsReq;
            t.QueueReq = (Queue >= 2 && Queue <= 6) ? Queue : 3;
            t.QueueEff = t.QueueReq;
            t.ZeroCopy = (ZeroCopy != 0) ? 1 : 0;
            t.FbUrbReq = NormalizeFbUrb(FbUrb);
            t.FbAlign = (FbAlign != 0) ? 1 : 0;
            t.FbSparseReq = (FbSparse != 0) ? 1 : 0;
            t.ChainedMdlReq = (ChainedMdl != 0) ? 1 : 0;
            t.FbFilter = NormalizeFbFilter(FbFilter);
            t.IirShiftKReq = (IirK >= 0 && IirK <= 7) ? IirK : 6;
            t.IirShiftKEff = t.IirShiftKReq;
            t.Pacing = NormalizePacing(Pacing);
            t.StartMode = NormalizeStartMode(StartMode);
            t.StartMarginFrames = (StartMarginFrames >= 2 && StartMarginFrames <= 16) ? StartMarginFrames : 0;
            t.SimdMode = NormalizeSimdMode(SimdMode);
            t.BatchMultiplier = NormalizeBatchMultiplier(BatchRefill);
            t.PpmCacheReq = (PpmCache != 0) ? 1 : 0;
            t.RateChangePrerollMs = (PrerollMs >= 0 && PrerollMs <= 500) ? PrerollMs : 40;
            string normCpu = NormalizeTargetAsioCpu(TargetAsioCpu);
            t.TargetAsioCpuArg = string.Equals(normCpu, "keep", StringComparison.OrdinalIgnoreCase) ? "auto" : normCpu;
            return t;
        }

        public string BuildRevertSummarySubtitle()
        {
            return string.Format(
                CultureInfo.InvariantCulture,
                "クリックで保存済み設定に戻す（URB {0}ms / Q{1} / IIR {2}）",
                UrbMs,
                Queue,
                IirK);
        }
    }

    internal static class CustomPresetStore
    {
        public const string DefaultSubKey = @"Software\NuddcUnofficial\CustomPreset";

        public static CustomPresetData Load(string subKey)
        {
            if (string.IsNullOrEmpty(subKey)) { subKey = DefaultSubKey; }
            try
            {
                using (RegistryKey key = Registry.CurrentUser.OpenSubKey(subKey, false))
                {
                    if (key == null) { return null; }
                    if (key.GetValue("UrbMs") == null) { return null; }

                    CustomPresetData d = new CustomPresetData();
                    d.UrbMs = ReadInt(key, "UrbMs", 16);
                    d.Queue = ReadInt(key, "Queue", 3);
                    d.ZeroCopy = ReadInt(key, "ZeroCopy", 1);
                    d.FbUrb = ReadStr(key, "FbUrb", "auto");
                    d.FbAlign = ReadInt(key, "FbAlign", 1);
                    d.FbSparse = ReadInt(key, "FbSparse", 1);
                    d.ChainedMdl = ReadInt(key, "ChainedMdl", 1);
                    d.FbFilter = ReadStr(key, "FbFilter", "ultra-pure");
                    d.IirK = ReadInt(key, "IirK", 6);
                    d.Pacing = ReadStr(key, "Pacing", "ds");
                    d.StartMode = ReadStr(key, "StartMode", "explicit");
                    d.StartMarginFrames = ReadInt(key, "StartMarginFrames", -1);
                    d.SimdMode = ReadStr(key, "SimdMode", "sse2-nt");
                    d.BatchRefill = ReadInt(key, "BatchRefill", 1);
                    d.PpmCache = ReadInt(key, "PpmCache", 1);
                    d.PrerollMs = ReadInt(key, "PrerollMs", 40);
                    d.TargetAsioCpu = ReadStr(key, "TargetAsioCpu", "keep");
                    d.BufferFrames = ReadStr(key, "BufferFrames", "auto");
                    d.SavedAt = ReadStr(key, "SavedAt", string.Empty);
                    d.NormalizeInPlace();
                    return d;
                }
            }
            catch (Exception)
            {
                return null;
            }
        }

        public static bool Save(CustomPresetData data, string subKey)
        {
            if (data == null) { return false; }
            if (string.IsNullOrEmpty(subKey)) { subKey = DefaultSubKey; }
            data.NormalizeInPlace();
            if (string.IsNullOrEmpty(data.SavedAt))
            {
                data.SavedAt = DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss", CultureInfo.InvariantCulture);
            }
            try
            {
                using (RegistryKey key = Registry.CurrentUser.CreateSubKey(subKey))
                {
                    if (key == null) { return false; }
                    key.SetValue("UrbMs", data.UrbMs, RegistryValueKind.DWord);
                    key.SetValue("Queue", data.Queue, RegistryValueKind.DWord);
                    key.SetValue("ZeroCopy", data.ZeroCopy, RegistryValueKind.DWord);
                    key.SetValue("FbUrb", data.FbUrb, RegistryValueKind.String);
                    key.SetValue("FbAlign", data.FbAlign, RegistryValueKind.DWord);
                    key.SetValue("FbSparse", data.FbSparse, RegistryValueKind.DWord);
                    key.SetValue("ChainedMdl", data.ChainedMdl, RegistryValueKind.DWord);
                    key.SetValue("FbFilter", data.FbFilter, RegistryValueKind.String);
                    key.SetValue("IirK", data.IirK, RegistryValueKind.DWord);
                    key.SetValue("Pacing", data.Pacing, RegistryValueKind.String);
                    key.SetValue("StartMode", data.StartMode, RegistryValueKind.String);
                    key.SetValue("StartMarginFrames", data.StartMarginFrames, RegistryValueKind.DWord);
                    key.SetValue("SimdMode", data.SimdMode, RegistryValueKind.String);
                    key.SetValue("BatchRefill", data.BatchRefill, RegistryValueKind.DWord);
                    key.SetValue("PpmCache", data.PpmCache, RegistryValueKind.DWord);
                    key.SetValue("PrerollMs", data.PrerollMs, RegistryValueKind.DWord);
                    key.SetValue("TargetAsioCpu", data.TargetAsioCpu, RegistryValueKind.String);
                    key.SetValue("BufferFrames", data.BufferFrames, RegistryValueKind.String);
                    key.SetValue("SavedAt", data.SavedAt, RegistryValueKind.String);
                    return true;
                }
            }
            catch (Exception)
            {
                return false;
            }
        }

        public static void Delete(string subKey)
        {
            if (string.IsNullOrEmpty(subKey)) { return; }
            try { Registry.CurrentUser.DeleteSubKeyTree(subKey, false); }
            catch (Exception) { }
        }

        public static string GetBuiltInRecommendedBuffer(string builtInId)
        {
            if (string.Equals(builtInId, "ultra-quiet", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(builtInId, "balanced", StringComparison.OrdinalIgnoreCase))
            {
                return "auto";
            }
            if (string.Equals(builtInId, "low-latency", StringComparison.OrdinalIgnoreCase))
            {
                return "256";
            }
            if (string.Equals(builtInId, "compat", StringComparison.OrdinalIgnoreCase))
            {
                return "1024";
            }
            return string.Empty;
        }

        public static bool ShouldAutoSaveBeforeBuiltInSwitch(TuningSnapshot currentTuning, int sampleRateHz, CustomPresetData existingSaved)
        {
            if (currentTuning == null || !currentTuning.HasValues) { return false; }
            string matchedBuiltIn = DriverService.DetectMatchingPreset(currentTuning, sampleRateHz);
            if (!string.IsNullOrEmpty(matchedBuiltIn)) { return false; }
            if (existingSaved == null) { return true; }
            if (!string.Equals(CustomPresetData.NormalizeTargetAsioCpu(existingSaved.TargetAsioCpu), "keep", StringComparison.OrdinalIgnoreCase))
            {
                return false;
            }
            if (existingSaved.PrerollMs < 0)
            {
                return false;
            }
            // Evaluate existingSaved at canonical 48000 Hz (not live sampleRateHz which may be 0 or 384000)
            // so saved custom presets like Urb=8 K=4..6, Urb=4 K=4, or Urb=1 K=3 are never misclassified
            // as built-in ultra-quiet and overwritten.
            string existingBuiltIn = DriverService.DetectMatchingPreset(existingSaved.ToTuningSnapshotForMatch(), 48000);
            if (string.IsNullOrEmpty(existingBuiltIn)) { return false; }
            return string.Equals(
                CustomPresetData.NormalizeBufferFrames(existingSaved.BufferFrames),
                GetBuiltInRecommendedBuffer(existingBuiltIn),
                StringComparison.OrdinalIgnoreCase);
        }

        private static int ReadInt(RegistryKey key, string name, int fallback)
        {
            object val = key.GetValue(name);
            if (val == null) { return fallback; }
            int parsed;
            if (int.TryParse(Convert.ToString(val, CultureInfo.InvariantCulture), NumberStyles.Integer, CultureInfo.InvariantCulture, out parsed))
            {
                return parsed;
            }
            return fallback;
        }

        private static string ReadStr(RegistryKey key, string name, string fallback)
        {
            object val = key.GetValue(name);
            if (val == null) { return fallback; }
            string str = val as string;
            if (str != null) { return str; }
            if (val is int || val is uint || val is long || val is ulong)
            {
                return Convert.ToString(val, CultureInfo.InvariantCulture);
            }
            return fallback;
        }
    }

    internal sealed class DriverStatusSnapshot
    {
        public PnpDeviceSnapshot Pnp = new PnpDeviceSnapshot();
        public TuningSnapshot Tuning = new TuningSnapshot();
        public string PackagedDriverVersion = string.Empty;
        public string CtlExePath = string.Empty;
        public bool CustomDriverResponding;
        public DriverBindingKind ResolvedBindingKind = DriverBindingKind.NotConnected;
        public string ResolvedBindingLabel = "未確認";
        public string CapsEditionLine = string.Empty;
        public string DiagRaw = string.Empty;
        public string DiagOverall = string.Empty;
        public string StreamState = "-";
        public string StreamOwner = "-";
        public int SampleRateHz;
        public long ZeroCopyUrbs;
        public long CopyFallbackUrbs;
        public string ZeroCopyRateText = "-";
        public string ContiguousDmaText = "-";
        public string DmaBelow4GbText = "-";
        public long RingUnderrun;
        public long DroppedPackets;
        public long BadStartFrame;
        public string LastUsbdStatus = "0x00000000";
        public string FeedbackSummary = "-";
        public long DpcCount;
        public string DpcSummary = "-";
        public string EffectiveCpuCore = "-";
        public string AsioBufferDisplay = "自動 (1024/2048/4096)";
        public int? AsioBufferFrames;
        public bool NoMmcssDedicatedCore;
        public string LiveAsioScheduler = string.Empty;
    }

    internal sealed class CtlRunResult
    {
        public int ExitCode = -1;
        public string StdOut = string.Empty;
        public string StdErr = string.Empty;
        public double ElapsedMs;

        public string CombinedOutput
        {
            get
            {
                if (string.IsNullOrEmpty(StdErr)) { return StdOut; }
                if (string.IsNullOrEmpty(StdOut)) { return StdErr; }
                return StdOut.TrimEnd() + Environment.NewLine + StdErr;
            }
        }
    }

    internal sealed class ElevatedScriptResult
    {
        public int ExitCode = -1;
        public string CapturedLog = string.Empty;
        public string ErrorMessage = string.Empty;

        public bool IsUserCancelled { get { return ExitCode == 1223; } }
        public bool IsRebootRequired { get { return ExitCode == 3010; } }
        public bool IsSuccess { get { return ExitCode == 0; } }
    }

    // =========================================================================
    // Path Resolution & Zero-Regex Driver / CLI Service Layer
    // =========================================================================
    internal static class PathResolver
    {
        public static string GetProgramFilesInstallDir()
        {
            try
            {
                using (RegistryKey key = Registry.LocalMachine.OpenSubKey(@"Software\NuddcUnofficial", false))
                {
                    string installDir = (key != null) ? (key.GetValue("InstallDir") as string) : null;
                    if (!string.IsNullOrEmpty(installDir))
                    {
                        string trimmed = installDir.Trim().TrimEnd('\\', '/');
                        if (!string.IsNullOrEmpty(trimmed)) { return trimmed; }
                    }
                }
            }
            catch (Exception) { }
            string pf = Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles);
            if (!string.IsNullOrEmpty(pf))
            {
                return System.IO.Path.Combine(pf, "NUDDC_Unofficial");
            }
            return @"C:\Program Files\NUDDC_Unofficial";
        }

        public static string FindRepoRoot()
        {
            string exeDir = System.IO.Path.GetDirectoryName(Assembly.GetExecutingAssembly().Location) ?? Environment.CurrentDirectory;
            DirectoryInfo dir = new DirectoryInfo(exeDir);
            for (int depth = 0; depth < 3 && dir != null; depth++)
            {
                if (File.Exists(System.IO.Path.Combine(dir.FullName, "scripts", "install_or_switch.ps1"))) { return dir.FullName; }
                dir = dir.Parent;
            }
            if (File.Exists(System.IO.Path.Combine(Environment.CurrentDirectory, "scripts", "install_or_switch.ps1")))
            {
                return Environment.CurrentDirectory;
            }
            try
            {
                using (RegistryKey key = Registry.LocalMachine.OpenSubKey(@"Software\NuddcUnofficial", false))
                {
                    string pkgRoot = (key != null) ? (key.GetValue("PackageRoot") as string) : null;
                    if (!string.IsNullOrEmpty(pkgRoot) && File.Exists(System.IO.Path.Combine(pkgRoot, "scripts", "install_or_switch.ps1")))
                    {
                        return pkgRoot;
                    }
                }
            }
            catch (Exception) { }
            if (File.Exists(System.IO.Path.Combine(exeDir, "scripts", "uninstall.ps1")))
            {
                return exeDir;
            }
            DirectoryInfo parent = Directory.GetParent(exeDir);
            return (parent != null) ? parent.FullName : exeDir;
        }

        public static string FindCtlExe(string repoRoot)
        {
            string exeDir = System.IO.Path.GetDirectoryName(Assembly.GetExecutingAssembly().Location) ?? string.Empty;
            string installDir = GetProgramFilesInstallDir();
            string[] candidates = new string[]
            {
                System.IO.Path.Combine(repoRoot, "drivers", "hybrid", "nuddc-ctl.exe"),
                System.IO.Path.Combine(repoRoot, "drivers", "direct", "nuddc-ctl.exe"),
                System.IO.Path.Combine(repoRoot, "build", "vs2022-x64", "bin", "Release", "nuddc-ctl.exe"),
                System.IO.Path.Combine(exeDir, "nuddc-ctl.exe"),
                System.IO.Path.Combine(installDir, "nuddc-ctl.exe")
            };
            for (int i = 0; i < candidates.Length; i++)
            {
                if (!string.IsNullOrEmpty(candidates[i]) && File.Exists(candidates[i])) { return candidates[i]; }
            }
            return string.Empty;
        }

        public static string GetScriptPath(string repoRoot, string scriptFileName)
        {
            string exeDir = System.IO.Path.GetDirectoryName(Assembly.GetExecutingAssembly().Location) ?? string.Empty;
            return ResolveScriptPath(repoRoot, exeDir, GetProgramFilesInstallDir(), scriptFileName);
        }

        internal static string ResolveScriptPath(string repoRoot, string exeDir, string installDir, string scriptFileName)
        {
            string primary = System.IO.Path.Combine(repoRoot ?? string.Empty, "scripts", scriptFileName ?? string.Empty);
            if (!string.IsNullOrEmpty(primary) && File.Exists(primary)) { return primary; }

            if (!string.IsNullOrEmpty(exeDir))
            {
                string nextToExe = System.IO.Path.Combine(exeDir, "scripts", scriptFileName ?? string.Empty);
                if (File.Exists(nextToExe)) { return nextToExe; }
            }
            if (!string.IsNullOrEmpty(installDir))
            {
                string inInstall = System.IO.Path.Combine(installDir, "scripts", scriptFileName ?? string.Empty);
                if (File.Exists(inInstall)) { return inInstall; }
            }
            return primary;
        }
    }

    internal static class DriverService
    {
        private const string ParentUsbEnumSubKey = @"SYSTEM\CurrentControlSet\Enum\USB\VID_20B1&PID_3066";
        private const string KsChildEnumSubKey = @"SYSTEM\CurrentControlSet\Enum\NUDDC_ENUM\VID_20B1&PID_3066&KS";
        private const string HkcuBufferSubKey = @"Software\NuddcUnofficial";
        private const string HkcuBufferValueName = "PreferredBufferFrames";
        private const string HkcuNoMmcssValueName = "NoMmcssDedicatedCore";
        private const uint USBD_STATUS_CANCELED = 0xC0010000U;

        public static bool IsCustomDriverInterfacePresent()
        {
            try
            {
                int openErr;
                bool accessConflict;
                using (SafeFileHandle h = NativeMethods.TryOpenFirstNuddcDeviceHandle(
                    NativeMethods.GENERIC_READ, out openErr, out accessConflict))
                {
                    if (h != null && !h.IsInvalid)
                    {
                        return true;
                    }
                    return accessConflict;
                }
            }
            catch (Exception) { }
            return false;
        }

        public static bool IsAsioStreamRunning(DriverStatusSnapshot snap)
        {
            return snap != null &&
                   snap.CustomDriverResponding &&
                   string.Equals(snap.StreamState, "RUNNING", StringComparison.OrdinalIgnoreCase) &&
                   string.Equals(snap.StreamOwner, "ASIO", StringComparison.OrdinalIgnoreCase);
        }

        internal static bool HasPnpNeedRestart(PnpDeviceSnapshot pnp)
        {
            return pnp != null && pnp.FoundPresent &&
                   (pnp.NeedRestart ||
                    pnp.ProblemCode == NativeMethods.CM_PROB_NEED_RESTART ||
                    pnp.KsChildProblemCode == NativeMethods.CM_PROB_NEED_RESTART);
        }

        internal static bool HasPnpErrorProblem(PnpDeviceSnapshot pnp)
        {
            return pnp != null && pnp.FoundPresent &&
                   pnp.ProblemCode != 0U &&
                   pnp.ProblemCode != NativeMethods.CM_PROB_NEED_RESTART;
        }

        internal static string AppendPnpStatusSuffix(string baseLabel, PnpDeviceSnapshot pnp)
        {
            if (string.IsNullOrEmpty(baseLabel) || pnp == null || !pnp.FoundPresent) { return baseLabel; }
            bool hasRestart = HasPnpNeedRestart(pnp);
            bool hasOtherProblem = HasPnpErrorProblem(pnp);
            if (hasOtherProblem && hasRestart)
            {
                return string.Format(
                    CultureInfo.InvariantCulture,
                    "{0} [Code {1} / 要再起動]",
                    baseLabel,
                    pnp.ProblemCode);
            }
            if (hasOtherProblem)
            {
                return string.Format(
                    CultureInfo.InvariantCulture,
                    "{0} [Code {1}]",
                    baseLabel,
                    pnp.ProblemCode);
            }
            if (hasRestart)
            {
                return baseLabel + " [要再起動]";
            }
            return baseLabel;
        }

        public static bool IsHybridKsChildMissing(DriverStatusSnapshot snap)
        {
            if (snap == null || snap.ResolvedBindingKind != DriverBindingKind.EditionBHybrid) { return false; }
            if (!string.IsNullOrEmpty(snap.CapsEditionLine) &&
                snap.CapsEditionLine.IndexOf("NOT ATTACHED", StringComparison.OrdinalIgnoreCase) >= 0)
            {
                return true;
            }
            if (snap.Pnp != null && snap.Pnp.FoundPresent)
            {
                if (!snap.Pnp.KsChildPresent || snap.Pnp.KsChildProblemCode != 0U)
                {
                    return true;
                }
                if (!string.IsNullOrEmpty(snap.Pnp.KsChildService) &&
                    !string.Equals(snap.Pnp.KsChildService, "nuddc_ks", StringComparison.OrdinalIgnoreCase))
                {
                    return true;
                }
                if (string.IsNullOrEmpty(snap.Pnp.KsChildService) &&
                    !string.IsNullOrEmpty(snap.Pnp.InstanceId))
                {
                    return true;
                }
            }
            return false;
        }

        public static CrystalLockEvaluation EvaluateCrystalLockStatus(DriverStatusSnapshot snap)
        {
            CrystalLockEvaluation ev = new CrystalLockEvaluation();
            if (snap == null || !snap.CustomDriverResponding || snap.Tuning == null || !snap.Tuning.HasValues)
            {
                ev.IsEnabled = false;
                ev.IsStopped = true;
                ev.PillText = "停止中";
                return ev;
            }

            TuningSnapshot t = snap.Tuning;
            bool isUltraPure = string.Equals(t.FbFilter, "ultra-pure", StringComparison.OrdinalIgnoreCase);
            int effK = (t.IirShiftKReq <= 0) ? 0 : ((t.IirShiftKEff >= 0) ? t.IirShiftKEff : t.IirShiftKReq);

            if (!isUltraPure)
            {
                ev.IsEnabled = false;
                ev.IsStopped = false;
                ev.PillText = "○ OFF（FB Filter=標準）";
                return ev;
            }
            if (effK <= 0)
            {
                ev.IsEnabled = false;
                ev.IsStopped = false;
                ev.PillText = "○ OFF（IIR Shift K=0）";
                return ev;
            }

            int maxLockK = (snap.SampleRateHz >= 705600) ? 5 : ((snap.SampleRateHz >= 352800) ? 6 : 8);
            int lockK = effK + 2;
            if (lockK > maxLockK) { lockK = maxLockK; }
            if (lockK < effK) { lockK = effK; }
            ev.IsEnabled = true;
            ev.IsStopped = false;

            bool isRunning = string.Equals(snap.StreamState, "RUNNING", StringComparison.OrdinalIgnoreCase);
            if (isRunning && t.CrystalLockedReal)
            {
                string t2Suffix = t.Type2ActiveReal ? " T2" : string.Empty;
                ev.PillText = (lockK > effK)
                    ? string.Format(CultureInfo.InvariantCulture, "● LOCK (k={0}→{1}{2})", effK, lockK, t2Suffix)
                    : string.Format(CultureInfo.InvariantCulture, "● LOCK (k={0}{1})", effK, t2Suffix);
            }
            else if (isRunning)
            {
                ev.IsTracking = true;
                ev.PillText = (lockK > effK)
                    ? string.Format(CultureInfo.InvariantCulture, "◎ 追従中 (k={0}→{1})", effK, lockK)
                    : string.Format(CultureInfo.InvariantCulture, "◎ 追従中 (k={0})", effK);
            }
            else
            {
                ev.PillText = (lockK > effK)
                    ? string.Format(CultureInfo.InvariantCulture, "● 待機 (自動 k={0}→{1})", effK, lockK)
                    : string.Format(CultureInfo.InvariantCulture, "● 待機 (k={0} 維持)", effK);
            }
            return ev;
        }

        public static DropoutEvaluation EvaluateDropoutStatus(DriverStatusSnapshot snap)
        {
            DropoutEvaluation ev = new DropoutEvaluation();
            if (snap == null || !snap.CustomDriverResponding)
            {
                ev.HasError = false;
                ev.IsWarning = false;
                ev.ErrorCount = 0;
                ev.PillText = "音切れ: -";
                return ev;
            }

            uint usbdVal = 0U;
            TryParseHexUInt(snap.LastUsbdStatus, out usbdVal);

            bool isErrorState = string.Equals(snap.StreamState, "ERROR", StringComparison.OrdinalIgnoreCase);
            bool isRunning = string.Equals(snap.StreamState, "RUNNING", StringComparison.OrdinalIgnoreCase);
            bool hasDiagErr = !string.IsNullOrEmpty(snap.DiagOverall) &&
                              snap.DiagOverall.TrimStart().StartsWith("ERROR", StringComparison.OrdinalIgnoreCase);

            if (isErrorState)
            {
                ev.HasError = true;
                ev.IsWarning = false;
                ev.ErrorCount = snap.RingUnderrun + snap.DroppedPackets + snap.BadStartFrame;
                ev.PillText = "エラー停止";
                return ev;
            }

            if (!isRunning)
            {
                // When stopped/closed, canceling in-flight URBs yields USBD_STATUS_CANCELED (0xC0010000)
                // and counts remaining stop-time packets in DroppedPackets. Do NOT false-alarm!
                bool realUsbdErr = (usbdVal != 0U && usbdVal != USBD_STATUS_CANCELED);
                long realDrop = snap.RingUnderrun + snap.BadStartFrame;
                if (realDrop == 0L && !realUsbdErr && !hasDiagErr)
                {
                    ev.HasError = false;
                    ev.IsWarning = false;
                    ev.ErrorCount = 0;
                    ev.PillText = "音切れ: 0回（正常）";
                    return ev;
                }
                if (realDrop > 0L && !realUsbdErr && !hasDiagErr)
                {
                    ev.HasError = false;
                    ev.IsWarning = true;
                    ev.ErrorCount = realDrop;
                    ev.PillText = string.Format(CultureInfo.InvariantCulture, "前回音切れ: {0}回", realDrop);
                    return ev;
                }
                ev.HasError = true;
                ev.IsWarning = false;
                ev.ErrorCount = realDrop;
                ev.PillText = (realDrop > 0L)
                    ? string.Format(CultureInfo.InvariantCulture, "前回音切れ: {0}回", realDrop)
                    : "エラーあり（診断確認）";
                return ev;
            }

            long runningErr = snap.RingUnderrun + snap.DroppedPackets + snap.BadStartFrame;
            bool runningUsbdErr = (usbdVal != 0U);
            if (runningErr == 0L && !runningUsbdErr && !hasDiagErr)
            {
                ev.HasError = false;
                ev.IsWarning = false;
                ev.ErrorCount = 0;
                ev.PillText = "音切れ: 0回（正常）";
                return ev;
            }
            ev.HasError = true;
            ev.IsWarning = false;
            ev.ErrorCount = runningErr;
            ev.PillText = (runningErr > 0L)
                ? string.Format(CultureInfo.InvariantCulture, "音切れ: {0}回", runningErr)
                : "エラーあり（診断確認）";
            return ev;
        }

        public static void CarryForwardLiveTickContext(DriverStatusSnapshot prev, DriverStatusSnapshot fresh)
        {
            if (prev == null || fresh == null) { return; }
            fresh.Pnp = prev.Pnp;
            fresh.PackagedDriverVersion = prev.PackagedDriverVersion;
            fresh.CtlExePath = prev.CtlExePath;
            fresh.ResolvedBindingKind = prev.ResolvedBindingKind;
            fresh.ResolvedBindingLabel = prev.ResolvedBindingLabel;
            fresh.CapsEditionLine = prev.CapsEditionLine;
            fresh.AsioBufferDisplay = prev.AsioBufferDisplay;
            fresh.AsioBufferFrames = prev.AsioBufferFrames;
            fresh.NoMmcssDedicatedCore = prev.NoMmcssDedicatedCore;
            fresh.DiagRaw = prev.DiagRaw;

            uint liveUsbd = 0U;
            TryParseHexUInt(fresh.LastUsbdStatus, out liveUsbd);
            bool cleanRunning = string.Equals(fresh.StreamState, "RUNNING", StringComparison.OrdinalIgnoreCase) &&
                                fresh.RingUnderrun == 0L &&
                                fresh.DroppedPackets == 0L &&
                                fresh.BadStartFrame == 0L &&
                                liveUsbd == 0U;
            fresh.DiagOverall = cleanRunning ? string.Empty : prev.DiagOverall;
        }

        public static string DetectMatchingPreset(TuningSnapshot t, int sampleRateHz)
        {
            // Public Edition built-in presets (ultra-quiet/balanced/low-latency/compat) preserve
            // user's --asio-cpu via BuildLivePresetRequest (auto/OS-managed default), so preset
            // matching is intentionally CPU-agnostic.
            if (t == null || !t.HasValues) { return string.Empty; }
            if (CustomPresetData.NormalizeBatchMultiplier(t.BatchMultiplier) != 1)
            {
                return string.Empty;
            }

            bool prerollClamped = t.IsPrerollClamped;
            string normPacing = CustomPresetData.NormalizePacing(t.Pacing);
            bool commonModern = (t.ZeroCopy == 1) &&
                                (t.FbAlign == 1) &&
                                (t.FbSparseReq == 1) &&
                                (t.ChainedMdlReq == 1) &&
                                (t.PpmCacheReq == 1) &&
                                string.Equals(t.FbFilter, "ultra-pure", StringComparison.OrdinalIgnoreCase) &&
                                string.Equals(normPacing, "ds", StringComparison.OrdinalIgnoreCase) &&
                                string.Equals(t.StartMode, "explicit", StringComparison.OrdinalIgnoreCase) &&
                                string.Equals(CustomPresetData.NormalizeFbUrb(t.FbUrbReq), "auto", StringComparison.OrdinalIgnoreCase);

            bool isHigh352_384 = (sampleRateHz >= 352800 && sampleRateHz < 705600);
            bool isUltra705_768 = (sampleRateHz >= 705600);
            bool uqHigh352_384Variant =
                (t.UrbMsReq == 8 && (t.IirShiftKReq == 4 || t.IirShiftKReq == 5 || t.IirShiftKReq == 6)) ||
                (t.UrbMsReq == 4 && t.IirShiftKReq == 4);
            bool uqUltra705_768Variant = (t.UrbMsReq == 1 && t.IirShiftKReq == 3);
            bool uqUrbKMatch = (t.UrbMsReq == 16 && t.IirShiftKReq == 6) ||
                               (isHigh352_384 && uqHigh352_384Variant) ||
                               (isUltra705_768 && uqUltra705_768Variant) ||
                               (sampleRateHz <= 0 && (uqHigh352_384Variant || uqUltra705_768Variant));

            if (commonModern &&
                uqUrbKMatch &&
                t.QueueReq == 3 &&
                (t.StartMarginFrames < 2 || t.StartMarginFrames == 6) &&
                string.Equals(t.SimdMode, "sse2-nt", StringComparison.OrdinalIgnoreCase) &&
                (prerollClamped || t.RateChangePrerollMs == 40))
            {
                return "ultra-quiet";
            }

            if (commonModern &&
                t.UrbMsReq == 4 &&
                t.QueueReq == 3 &&
                t.IirShiftKReq == 5 &&
                (t.StartMarginFrames < 2 || t.StartMarginFrames == 6) &&
                string.Equals(t.SimdMode, "sse2", StringComparison.OrdinalIgnoreCase) &&
                (prerollClamped || t.RateChangePrerollMs == 40))
            {
                return "balanced";
            }

            if (commonModern &&
                t.UrbMsReq == 1 &&
                t.QueueReq == 2 &&
                t.IirShiftKReq == 3 &&
                (t.StartMarginFrames < 2 || t.StartMarginFrames == 3) &&
                string.Equals(t.SimdMode, "avx2", StringComparison.OrdinalIgnoreCase) &&
                (prerollClamped || t.RateChangePrerollMs == 0))
            {
                return "low-latency";
            }

            if (t.UrbMsReq == 8 &&
                t.QueueReq == 4 &&
                t.ZeroCopy == 0 &&
                string.Equals(t.FbUrbReq, "4", StringComparison.OrdinalIgnoreCase) &&
                t.FbAlign == 0 &&
                t.FbSparseReq == 0 &&
                t.ChainedMdlReq == 0 &&
                t.PpmCacheReq == 0 &&
                string.Equals(t.FbFilter, "legacy", StringComparison.OrdinalIgnoreCase) &&
                string.Equals(normPacing, "simple", StringComparison.OrdinalIgnoreCase) &&
                t.IirShiftKReq == 2 &&
                string.Equals(t.StartMode, "asap", StringComparison.OrdinalIgnoreCase) &&
                (t.StartMarginFrames < 2 || t.StartMarginFrames == 6) &&
                string.Equals(t.SimdMode, "avx2", StringComparison.OrdinalIgnoreCase) &&
                (prerollClamped || t.RateChangePrerollMs == 0))
            {
                return "compat";
            }

            return string.Empty;
        }

        public static string FormatSampleRateKhz(int hz)
        {
            if (hz <= 0) { return string.Empty; }
            if ((hz % 1000) == 0) { return (hz / 1000).ToString(CultureInfo.InvariantCulture) + " kHz"; }
            return (hz / 1000.0).ToString("0.#", CultureInfo.InvariantCulture) + " kHz";
        }

        public static DriverSwitchPlan DetermineSwitchPlan(DriverSwitchTarget target)
        {
            DriverSwitchPlan plan = new DriverSwitchPlan();

            if (target == DriverSwitchTarget.UninstallRollback)
            {
                plan.ActionTitle = "アンインストール（元のドライバへ戻す）";
                plan.ScriptFileName = "uninstall.ps1";
                plan.ExtraArgs = string.Empty;
                plan.RequiresDeviceConnected = false;
                return plan;
            }

            if (target == DriverSwitchTarget.Hybrid)
            {
                plan.ActionTitle = "Hybrid版（WASAPI + ASIO）へ切り替え";
                plan.ScriptFileName = "install_or_switch.ps1";
                plan.ExtraArgs = "-Edition Hybrid";
                plan.RequiresDeviceConnected = true;
                return plan;
            }

            plan.ActionTitle = "Direct版（WASAPIなし）へ切り替え";
            plan.ScriptFileName = "install_or_switch.ps1";
            plan.ExtraArgs = "-Edition Direct";
            plan.RequiresDeviceConnected = true;
            return plan;
        }

        public static string FormatFriendlySwitchError(string actionTitle, int exitCode, string errorMessage, string capturedLog)
        {
            string combined = ((errorMessage ?? string.Empty) + "\n" + (capturedLog ?? string.Empty));
            string headline = string.IsNullOrEmpty(actionTitle) ? "ドライバの切り替えに失敗しました。" : ("「" + actionTitle + "」を完了できませんでした。");
            string body = string.Empty;

            if (ContainsCI(combined, "SAFETY BLOCK") ||
                ContainsCI(combined, "non-NU-DDC product"))
            {
                body = "接続されている USB 機器（VID_20B1&PID_3066）が WATERFALL NU-DDC 以外の他社製 DAC/DDC と判定されたため、誤導入防止の安全ブロックが作動しました。\n" +
                       "本ドライバは WATERFALL NU-DDC 専用です。他社製品には使用しないでください。";
            }
            else if (ContainsCI(combined, "returned RebootRequired") ||
                     ContainsCI(combined, "Same-INF bound collision release") ||
                     ContainsCI(combined, "Same-INF bound collision could not be cleared"))
            {
                body = "他のアプリがデバイスまたは音声出力を使用中のため、再起動なしで切り替えできませんでした。\n" +
                       "foobar2000・Qobuz・Spotify・ブラウザ等をすべて閉じてからもう一度お試しください。改善しない場合は Windows を再起動してから再実行してください。";
            }
            else if (ContainsCI(combined, "Hybrid KS child") ||
                ContainsCI(combined, "KS child PDO not present") ||
                ContainsCI(combined, "Hybrid verification failed"))
            {
                body = "WASAPI（普段使いの音）用の子ドライバの接続確認が完了しませんでした。\n" +
                       "音楽アプリを閉じて NU-DDC の USB ケーブルを一度抜き差しし、もう一度「Hybrid版」を押してください。";
            }
            else if (ContainsCI(combined, "ProblemCode=52") ||
                     (!HasNon52ProblemCode(combined) &&
                      (ContainsCI(combined, "Test Signing") ||
                       ContainsCI(combined, "TESTSIGNING") ||
                       ContainsCI(combined, "0xE000022F") ||
                       ContainsCI(combined, "0xE0000242"))))
            {
                body = "Windows のテスト署名モードが無効のため、カスタムドライバを読み込めませんでした。\n" +
                       "テスト署名を有効にして Windows を再起動してから、もう一度お試しください。";
            }
            else if (ContainsCI(combined, "is not connected") ||
                     ContainsCI(combined, "not currently connected") ||
                     ContainsCI(combined, "ERROR_NO_SUCH_DEVINST") ||
                     ContainsCI(combined, "0xE000020B"))
            {
                body = "WATERFALL NU-DDC がパソコンに認識されていません。\n" +
                       "USB ケーブルの接続と電源を確認してから、もう一度お試しください。";
            }
            else if (ContainsCI(combined, "Access denied") ||
                     ContainsCI(combined, "ERROR_ACCESS_DENIED") ||
                     ContainsCI(combined, "0x00000005") ||
                     ContainsCI(combined, "Administrator privileges are required"))
            {
                body = "管理者権限での実行が許可されませんでした。\n" +
                       "もう一度ボタンを押し、Windows の管理者確認画面で「はい」を選択してください。";
            }
            else if (ContainsCI(combined, "ERROR_SHARING_VIOLATION") ||
                     ContainsCI(combined, "0x00000020") ||
                     ContainsCI(combined, "being used by another process"))
            {
                body = "音楽アプリがドライバを使用中のため、切り替えを完了できませんでした。\n" +
                       "foobar2000・Qobuz・Spotify・ブラウザ等を一度閉じてから、もう一度お試しください。";
            }
            else if (ContainsCI(combined, "Signature validation failed") ||
                     ContainsCI(combined, "CERT_E_UNTRUSTEDROOT") ||
                     ContainsCI(combined, "0x800B0109") ||
                     ContainsCI(combined, "0xE0000243") ||
                     ContainsCI(combined, "0xE000024B"))
            {
                body = "ドライバの署名またはテスト証明書の検証に失敗しました。\n" +
                       "もう一度ボタンを押して再実行するか、詳細ログをご確認ください。";
            }
            else if (ContainsCI(combined, "Driver package directory for Edition") ||
                     ContainsCI(combined, "Required package file missing"))
            {
                body = "切り替えに必要なドライバファイルが見つかりませんでした。\n" +
                       "ドライバパッケージが揃っているかご確認ください。";
            }
            else
            {
                string detail = ExtractCleanErrorReason(errorMessage, capturedLog);
                if (!string.IsNullOrEmpty(detail))
                {
                    body = "原因: " + detail + "\n" +
                           "音楽アプリを閉じて USB 接続を確認したうえで、もう一度お試しください。";
                }
                else
                {
                    body = "処理が途中で終了しました（終了コード: " + exitCode.ToString(CultureInfo.InvariantCulture) + "）。\n" +
                           "音楽アプリを閉じて USB 接続を確認したうえで、もう一度お試しください。";
                }
            }

            return headline + "\n\n" + body + "\n\n詳しいログは右上の「診断・ログ」で確認できます。";
        }

        private static bool ContainsCI(string haystack, string needle)
        {
            return !string.IsNullOrEmpty(haystack) &&
                   !string.IsNullOrEmpty(needle) &&
                   haystack.IndexOf(needle, StringComparison.OrdinalIgnoreCase) >= 0;
        }

        private static bool HasNon52ProblemCode(string text)
        {
            if (string.IsNullOrEmpty(text)) { return false; }
            int pos = 0;
            while (pos < text.Length)
            {
                int idx = text.IndexOf("ProblemCode=", pos, StringComparison.OrdinalIgnoreCase);
                if (idx < 0) { break; }
                int valStart = idx + "ProblemCode=".Length;
                int code;
                if (valStart < text.Length && TryParseLeadingInt(text, valStart, out code))
                {
                    if (code != 0 && code != 52) { return true; }
                }
                pos = valStart;
            }
            return false;
        }

        private static bool IsNoiseOrStackLine(string line)
        {
            if (string.IsNullOrEmpty(line)) { return true; }
            if (line.StartsWith("**********************", StringComparison.Ordinal)) { return true; }
            if (line.StartsWith("===", StringComparison.Ordinal)) { return true; }
            if (line.StartsWith("+", StringComparison.Ordinal)) { return true; }
            if (line.StartsWith("発生場所", StringComparison.Ordinal)) { return true; }
            if (line.StartsWith("At ", StringComparison.Ordinal) && line.IndexOf(":", StringComparison.Ordinal) >= 0) { return true; }
            if (line.StartsWith("Location", StringComparison.OrdinalIgnoreCase) && line.IndexOf(":", StringComparison.Ordinal) >= 0) { return true; }
            if (line.StartsWith("Stack", StringComparison.OrdinalIgnoreCase) && line.IndexOf(":", StringComparison.Ordinal) >= 0) { return true; }
            if (line.StartsWith("LogFile", StringComparison.OrdinalIgnoreCase) && line.IndexOf(":", StringComparison.Ordinal) >= 0) { return true; }
            if (line.IndexOf("CategoryInfo", StringComparison.OrdinalIgnoreCase) >= 0) { return true; }
            if (line.IndexOf("FullyQualifiedErrorId", StringComparison.OrdinalIgnoreCase) >= 0) { return true; }
            if (line.IndexOf("~~~~", StringComparison.Ordinal) >= 0) { return true; }
            if (line.IndexOf("throw (", StringComparison.OrdinalIgnoreCase) >= 0 ||
                line.IndexOf("throw \"", StringComparison.OrdinalIgnoreCase) >= 0 ||
                line.IndexOf("throw '", StringComparison.OrdinalIgnoreCase) >= 0) { return true; }
            return false;
        }

        private static string CleanSingleReason(string raw)
        {
            if (string.IsNullOrEmpty(raw)) { return string.Empty; }
            string s = raw.Trim();
            if (s.StartsWith("[FAILED]", StringComparison.OrdinalIgnoreCase)) { s = s.Substring(8).Trim(); }
            else if (s.StartsWith("[FAIL]", StringComparison.OrdinalIgnoreCase)) { s = s.Substring(6).Trim(); }
            else if (s.StartsWith("[ERROR]", StringComparison.OrdinalIgnoreCase)) { s = s.Substring(7).Trim(); }
            else if (s.StartsWith("[ERR]", StringComparison.OrdinalIgnoreCase)) { s = s.Substring(5).Trim(); }
            else if (s.StartsWith("Error", StringComparison.OrdinalIgnoreCase))
            {
                int colon = s.IndexOf(':');
                if (colon >= 0 && colon < 12) { s = s.Substring(colon + 1).Trim(); }
            }
            if (s.Length > 150) { s = s.Substring(0, 147) + "..."; }
            return s;
        }

        private static bool IsGenericFailedBanner(string cleaned)
        {
            return !string.IsNullOrEmpty(cleaned) &&
                   cleaned.StartsWith("Install / Switch", StringComparison.OrdinalIgnoreCase) &&
                   cleaned.EndsWith("failed!", StringComparison.OrdinalIgnoreCase);
        }

        private static string ExtractCleanErrorReason(string errorMessage, string capturedLog)
        {
            string combined = ((capturedLog ?? string.Empty) + "\n" + (errorMessage ?? string.Empty)).Replace("\r\n", "\n");
            string[] lines = combined.Split('\n');

            for (int i = 0; i < lines.Length; i++)
            {
                string ln = lines[i].Trim();
                if (IsNoiseOrStackLine(ln)) { continue; }
                if (ln.StartsWith("[FAIL]", StringComparison.OrdinalIgnoreCase))
                {
                    string c = CleanSingleReason(ln);
                    if (c.Length > 0) { return c; }
                }
            }

            for (int i = 0; i < lines.Length; i++)
            {
                string ln = lines[i].Trim();
                if (IsNoiseOrStackLine(ln)) { continue; }
                if (ln.StartsWith("Error", StringComparison.OrdinalIgnoreCase) && ln.IndexOf(':') > 0 && ln.IndexOf(':') < 12)
                {
                    string c = CleanSingleReason(ln);
                    if (c.Length > 0) { return c; }
                }
                if (ln.StartsWith("[ERROR]", StringComparison.OrdinalIgnoreCase) || ln.StartsWith("[ERR]", StringComparison.OrdinalIgnoreCase))
                {
                    string c = CleanSingleReason(ln);
                    if (c.Length > 0) { return c; }
                }
            }

            for (int i = 0; i < lines.Length; i++)
            {
                string ln = lines[i].Trim();
                if (IsNoiseOrStackLine(ln)) { continue; }
                if (ln.StartsWith("[FAILED]", StringComparison.OrdinalIgnoreCase))
                {
                    string c = CleanSingleReason(ln);
                    if (c.Length > 0 && !IsGenericFailedBanner(c)) { return c; }
                }
            }

            if (!string.IsNullOrEmpty(errorMessage))
            {
                string[] errLines = errorMessage.Replace("\r\n", "\n").Split('\n');
                for (int i = 0; i < errLines.Length; i++)
                {
                    string ln = errLines[i].Trim();
                    if (!IsNoiseOrStackLine(ln))
                    {
                        string c = CleanSingleReason(ln);
                        if (c.Length > 0 && !IsGenericFailedBanner(c)) { return c; }
                    }
                }
            }
            return string.Empty;
        }

        public static string GetEmbeddedVersion()
        {
            try
            {
                Version v = Assembly.GetExecutingAssembly().GetName().Version;
                if (v != null) { return v.ToString(4); }
            }
            catch (Exception) { }
            return "1.2.9.0";
        }

        public static string GetEmbeddedShortVersion()
        {
            string ver = GetEmbeddedVersion();
            return ver.EndsWith(".0", StringComparison.Ordinal) ? ver.Substring(0, ver.Length - 2) : ver;
        }

        public static string ParseInfDriverVersion(string infContent)
        {
            if (string.IsNullOrEmpty(infContent)) { return string.Empty; }
            int pos = 0;
            int len = infContent.Length;
            while (pos < len)
            {
                int nl = infContent.IndexOf('\n', pos);
                int end = (nl >= 0) ? nl : len;
                string line = infContent.Substring(pos, end - pos).Trim();
                pos = (nl >= 0) ? (nl + 1) : len;

                if (line.Length == 0 || line[0] == ';') { continue; }
                int semi = line.IndexOf(';');
                if (semi >= 0) { line = line.Substring(0, semi).Trim(); }
                int eq = line.IndexOf('=');
                if (eq <= 0) { continue; }
                string lhs = line.Substring(0, eq).Trim();
                if (!string.Equals(lhs, "DriverVer", StringComparison.OrdinalIgnoreCase)) { continue; }
                string rhs = line.Substring(eq + 1).Trim();
                int comma = rhs.IndexOf(',');
                if (comma >= 0 && comma + 1 < rhs.Length)
                {
                    string ver = rhs.Substring(comma + 1).Trim();
                    if (ver.Length > 0) { return ver; }
                }
            }
            return string.Empty;
        }

        public static bool IsNewerDriverVersion(string liveVer, string pkgVer)
        {
            if (string.IsNullOrEmpty(liveVer) || string.IsNullOrEmpty(pkgVer)) { return false; }
            string liveTrim = liveVer.Trim();
            string pkgTrim = pkgVer.Trim();
            if (string.Equals(liveTrim, pkgTrim, StringComparison.OrdinalIgnoreCase)) { return false; }

            Version vLive;
            Version vPkg;
            if (Version.TryParse(liveTrim, out vLive) && Version.TryParse(pkgTrim, out vPkg))
            {
                Version normLive = new Version(vLive.Major, vLive.Minor,
                    vLive.Build < 0 ? 0 : vLive.Build, vLive.Revision < 0 ? 0 : vLive.Revision);
                Version normPkg = new Version(vPkg.Major, vPkg.Minor,
                    vPkg.Build < 0 ? 0 : vPkg.Build, vPkg.Revision < 0 ? 0 : vPkg.Revision);
                return normPkg > normLive;
            }
            return false;
        }

        public static string ReadPackagedDriverVersion(string repoRoot)
        {
            if (!string.IsNullOrEmpty(repoRoot))
            {
                string[] candidates = new string[]
                {
                    System.IO.Path.Combine(repoRoot, "drivers", "hybrid", "nuddc_hybrid.inf"),
                    System.IO.Path.Combine(repoRoot, "drivers", "direct", "nuddc_direct.inf"),
                    System.IO.Path.Combine(repoRoot, "inf", "nuddc_hybrid.inf"),
                    System.IO.Path.Combine(repoRoot, "inf", "nuddc_direct.inf")
                };
                for (int i = 0; i < candidates.Length; i++)
                {
                    try
                    {
                        if (File.Exists(candidates[i]))
                        {
                            string ver = ParseInfDriverVersion(File.ReadAllText(candidates[i], Encoding.UTF8));
                            if (!string.IsNullOrEmpty(ver)) { return ver; }
                        }
                    }
                    catch (Exception) { }
                }
            }
            return GetEmbeddedVersion();
        }

        private static string FormatAsioBufferDisplay(int frames)
        {
            if (frames == 0) { return "自動 (1024/2048/4096)"; }
            if (frames == 1) { return "自動 (URB同期: 3528/3072/7056)"; }
            if (frames == 2) { return "自動 (URB同期・長: 7056/6144)"; }
            if (frames >= 64 && frames <= 8192 && (frames % 8) == 0)
            {
                return string.Format(CultureInfo.InvariantCulture, "{0} サンプル (固定)", frames);
            }
            return string.Format(CultureInfo.InvariantCulture, "{0} サンプル (範囲外)", frames);
        }

        private static void ReadPreferredBufferFromOpenKey(RegistryKey key, DriverStatusSnapshot snap)
        {
            if (snap == null) { return; }
            if (key == null)
            {
                snap.AsioBufferFrames = 0;
                snap.AsioBufferDisplay = FormatAsioBufferDisplay(0);
                return;
            }
            object val = key.GetValue(HkcuBufferValueName, null, RegistryValueOptions.DoNotExpandEnvironmentNames);
            if (val == null)
            {
                snap.AsioBufferFrames = 0;
                snap.AsioBufferDisplay = FormatAsioBufferDisplay(0);
                return;
            }
            // Strict REG_DWORD check matching C++ RegGetValueW(..., RRF_RT_REG_DWORD) so
            // REG_SZ / REG_QWORD entries never cause GUI <-> ASIO DLL disagreement.
            if (key.GetValueKind(HkcuBufferValueName) != RegistryValueKind.DWord || !(val is int))
            {
                snap.AsioBufferFrames = 0;
                snap.AsioBufferDisplay = FormatAsioBufferDisplay(0);
                return;
            }
            int frames = (int)val;
            snap.AsioBufferFrames = frames;
            snap.AsioBufferDisplay = FormatAsioBufferDisplay(frames);
        }

        public static void ReadPreferredBufferFromRegistry(DriverStatusSnapshot snap)
        {
            ReadPreferredBufferFromRegistry(snap, HkcuBufferSubKey);
        }

        public static void ReadPreferredBufferFromRegistry(DriverStatusSnapshot snap, string subKey)
        {
            if (snap == null) { return; }
            if (string.IsNullOrEmpty(subKey)) { subKey = HkcuBufferSubKey; }
            try
            {
                using (RegistryKey key = Registry.CurrentUser.OpenSubKey(subKey, false))
                {
                    ReadPreferredBufferFromOpenKey(key, snap);
                    return;
                }
            }
            catch (Exception) { }
            snap.AsioBufferDisplay = "不明";
        }

        // [C3] Single HKCU key open reading both PreferredBufferFrames & NoMmcssDedicatedCore.
        public static void ReadUserRegistrySettings(DriverStatusSnapshot snap)
        {
            ReadUserRegistrySettings(snap, HkcuBufferSubKey);
        }

        public static void ReadUserRegistrySettings(DriverStatusSnapshot snap, string subKey)
        {
            if (snap == null) { return; }
            if (string.IsNullOrEmpty(subKey)) { subKey = HkcuBufferSubKey; }
            snap.NoMmcssDedicatedCore = false;
            try
            {
                using (RegistryKey key = Registry.CurrentUser.OpenSubKey(subKey, false))
                {
                    ReadPreferredBufferFromOpenKey(key, snap);
                    if (key != null)
                    {
                        object nmVal = key.GetValue(HkcuNoMmcssValueName, null, RegistryValueOptions.DoNotExpandEnvironmentNames);
                        if (nmVal != null &&
                            key.GetValueKind(HkcuNoMmcssValueName) == RegistryValueKind.DWord &&
                            (nmVal is int) &&
                            (((int)nmVal) == 1))
                        {
                            snap.NoMmcssDedicatedCore = true;
                        }
                    }
                    return;
                }
            }
            catch (Exception) { }
            snap.AsioBufferDisplay = "不明";
        }

        // [C7b] Exact parity with ctl/ctl_core.cpp ParseBufferFramesArg + REG_DWORD write (< 0.3 ms, 0 process spawns).
        public static bool TryParsePreferredBufferArg(string valueArg, out int framesValue, out string errorMessage)
        {
            framesValue = 0;
            errorMessage = string.Empty;
            if (string.IsNullOrEmpty(valueArg))
            {
                errorMessage = "バッファサイズは auto / harmonic / harmonic-long または 64..8192（8の倍数）を指定してください。";
                return false;
            }
            string s = valueArg.Trim();
            if (string.Equals(s, "auto", StringComparison.OrdinalIgnoreCase) || string.Equals(s, "0", StringComparison.Ordinal))
            {
                framesValue = 0;
                return true;
            }
            if (string.Equals(s, "harmonic", StringComparison.OrdinalIgnoreCase) || string.Equals(s, "1", StringComparison.Ordinal))
            {
                framesValue = 1;
                return true;
            }
            if (string.Equals(s, "harmonic-long", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "harmonic_long", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(s, "2", StringComparison.Ordinal))
            {
                framesValue = 2;
                return true;
            }
            int parsed;
            if (!int.TryParse(s, NumberStyles.None, CultureInfo.InvariantCulture, out parsed) ||
                parsed < 64 || parsed > 8192 || (parsed % 8) != 0)
            {
                errorMessage = "バッファサイズは auto / harmonic / harmonic-long または 64..8192（8の倍数）を指定してください。";
                return false;
            }
            framesValue = parsed;
            return true;
        }

        public static bool WritePreferredBufferToRegistry(string valueArg, out int framesValue, out string errorMessage)
        {
            return WritePreferredBufferToRegistry(valueArg, HkcuBufferSubKey, out framesValue, out errorMessage);
        }

        public static bool WritePreferredBufferToRegistry(string valueArg, string subKey, out int framesValue, out string errorMessage)
        {
            if (!TryParsePreferredBufferArg(valueArg, out framesValue, out errorMessage))
            {
                return false;
            }
            if (string.IsNullOrEmpty(subKey))
            {
                errorMessage = "レジストリパスが空です。";
                return false;
            }
            try
            {
                using (RegistryKey key = Registry.CurrentUser.CreateSubKey(subKey))
                {
                    if (key == null)
                    {
                        errorMessage = "HKCU キーを作成/開けませんでした。";
                        return false;
                    }
                    key.SetValue(HkcuBufferValueName, framesValue, RegistryValueKind.DWord);
                    return true;
                }
            }
            catch (Exception ex)
            {
                errorMessage = ex.Message;
                return false;
            }
        }

        public static void ApplyPreferredBufferToSnapshot(DriverStatusSnapshot snap, int framesValue)
        {
            if (snap == null) { return; }
            snap.AsioBufferFrames = framesValue;
            snap.AsioBufferDisplay = FormatAsioBufferDisplay(framesValue);
        }

        public static bool ReadNoMmcssDedicatedCoreFromRegistry(string subKey)
        {
            if (string.IsNullOrEmpty(subKey)) { return false; }
            try
            {
                using (RegistryKey key = Registry.CurrentUser.OpenSubKey(subKey, false))
                {
                    if (key == null) { return false; }
                    object val = key.GetValue(HkcuNoMmcssValueName, null, RegistryValueOptions.DoNotExpandEnvironmentNames);
                    if (val == null) { return false; }
                    if (key.GetValueKind(HkcuNoMmcssValueName) != RegistryValueKind.DWord) { return false; }
                    return (val is int) && (((int)val) == 1);
                }
            }
            catch (Exception)
            {
                return false;
            }
        }

        public static bool WriteNoMmcssDedicatedCoreToRegistry(bool enabled, out string errorMessage)
        {
            return WriteNoMmcssDedicatedCoreToRegistry(enabled, HkcuBufferSubKey, out errorMessage);
        }

        public static bool WriteNoMmcssDedicatedCoreToRegistry(bool enabled, string subKey, out string errorMessage)
        {
            errorMessage = string.Empty;
            if (string.IsNullOrEmpty(subKey))
            {
                errorMessage = "レジストリパスが空です。";
                return false;
            }
            try
            {
                using (RegistryKey key = Registry.CurrentUser.CreateSubKey(subKey))
                {
                    if (key == null)
                    {
                        errorMessage = "HKCU キーを作成/開けませんでした。";
                        return false;
                    }
                    key.SetValue(HkcuNoMmcssValueName, enabled ? 1 : 0, RegistryValueKind.DWord);
                    return true;
                }
            }
            catch (Exception ex)
            {
                errorMessage = ex.Message;
                return false;
            }
        }

        internal static void ApplyDevNodeStatus(PnpDeviceSnapshot snap, uint status, uint problem)
        {
            if (snap == null) { return; }
            snap.ProblemCode = ((status & NativeMethods.DN_HAS_PROBLEM) != 0) ? problem : 0U;
            if ((status & NativeMethods.DN_NEED_RESTART) != 0 ||
                snap.ProblemCode == NativeMethods.CM_PROB_NEED_RESTART)
            {
                snap.NeedRestart = true;
            }
        }

        public static PnpDeviceSnapshot DetectPnpBinding()
        {
            PnpDeviceSnapshot snap = new PnpDeviceSnapshot();
            try
            {
                using (RegistryKey parentRoot = Registry.LocalMachine.OpenSubKey(ParentUsbEnumSubKey, false))
                {
                    if (parentRoot != null)
                    {
                        string[] instances = parentRoot.GetSubKeyNames();
                        for (int i = 0; i < instances.Length; i++)
                        {
                            string instName = instances[i];
                            string fullId = @"USB\VID_20B1&PID_3066\" + instName;
                            uint devInst;
                            if (NativeMethods.CM_Locate_DevNodeW(out devInst, fullId, NativeMethods.CM_LOCATE_DEVNODE_NORMAL) != NativeMethods.CR_SUCCESS)
                            {
                                continue;
                            }

                            uint status;
                            uint problem;
                            if (NativeMethods.CM_Get_DevNode_Status(out status, out problem, devInst, 0) == NativeMethods.CR_SUCCESS)
                            {
                                ApplyDevNodeStatus(snap, status, problem);
                            }

                            snap.FoundPresent = true;
                            snap.InstanceId = fullId;

                            using (RegistryKey instKey = parentRoot.OpenSubKey(instName, false))
                            {
                                if (instKey != null)
                                {
                                    snap.Service = Convert.ToString(instKey.GetValue("Service") ?? string.Empty);
                                    snap.DeviceClass = Convert.ToString(instKey.GetValue("Class") ?? string.Empty);
                                    snap.Manufacturer = CleanInfString(Convert.ToString(instKey.GetValue("Mfg") ?? string.Empty));

                                    string driverRegSubKey = Convert.ToString(instKey.GetValue("Driver") ?? string.Empty);
                                    if (!string.IsNullOrEmpty(driverRegSubKey))
                                    {
                                        try
                                        {
                                            using (RegistryKey clsKey = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Control\Class\" + driverRegSubKey, false))
                                            {
                                                if (clsKey != null)
                                                {
                                                    snap.DriverVersion = Convert.ToString(clsKey.GetValue("DriverVersion") ?? string.Empty).Trim();
                                                    snap.DriverDate = Convert.ToString(clsKey.GetValue("DriverDate") ?? string.Empty).Trim();
                                                    snap.InfPath = Convert.ToString(clsKey.GetValue("InfPath") ?? string.Empty).Trim();
                                                }
                                            }
                                        }
                                        catch (Exception) { }
                                    }

                                    using (RegistryKey devParams = instKey.OpenSubKey("Device Parameters", false))
                                    {
                                        object val = (devParams != null) ? devParams.GetValue("EnableWasapiChild") : null;
                                        int parsed;
                                        if (val != null && int.TryParse(Convert.ToString(val, CultureInfo.InvariantCulture), out parsed))
                                        {
                                            snap.EnableWasapiChild = parsed;
                                        }
                                    }
                                }
                            }
                            break;
                        }
                    }
                }

                if (snap.FoundPresent)
                {
                    using (RegistryKey childRoot = Registry.LocalMachine.OpenSubKey(KsChildEnumSubKey, false))
                    {
                        if (childRoot != null)
                        {
                            string[] childInstances = childRoot.GetSubKeyNames();
                            for (int i = 0; i < childInstances.Length; i++)
                            {
                                string childId = @"NUDDC_ENUM\VID_20B1&PID_3066&KS\" + childInstances[i];
                                uint childDevInst;
                                if (NativeMethods.CM_Locate_DevNodeW(out childDevInst, childId, NativeMethods.CM_LOCATE_DEVNODE_NORMAL) == NativeMethods.CR_SUCCESS)
                                {
                                    snap.KsChildPresent = true;
                                    uint cStatus;
                                    uint cProblem;
                                    if (NativeMethods.CM_Get_DevNode_Status(out cStatus, out cProblem, childDevInst, 0) == NativeMethods.CR_SUCCESS)
                                    {
                                        snap.KsChildProblemCode = ((cStatus & NativeMethods.DN_HAS_PROBLEM) != 0) ? cProblem : 0U;
                                        if ((cStatus & NativeMethods.DN_NEED_RESTART) != 0 ||
                                            snap.KsChildProblemCode == NativeMethods.CM_PROB_NEED_RESTART)
                                        {
                                            snap.NeedRestart = true;
                                        }
                                    }
                                    try
                                    {
                                        using (RegistryKey childKey = childRoot.OpenSubKey(childInstances[i], false))
                                        {
                                            if (childKey != null)
                                            {
                                                snap.KsChildService = Convert.ToString(childKey.GetValue("Service") ?? string.Empty);
                                            }
                                        }
                                    }
                                    catch (Exception) { }
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            catch (Exception) { }

            ClassifyPnpSnapshot(snap);
            return snap;
        }

        private static string CleanInfString(string raw)
        {
            if (string.IsNullOrEmpty(raw)) { return string.Empty; }
            int semi = raw.LastIndexOf(';');
            return (semi >= 0 && semi + 1 < raw.Length) ? raw.Substring(semi + 1).Trim() : raw.Trim();
        }

        internal static void ClassifyPnpSnapshot(PnpDeviceSnapshot snap)
        {
            if (!snap.FoundPresent)
            {
                snap.BindingKind = DriverBindingKind.NotConnected;
                snap.BindingLabel = "未接続";
                return;
            }

            string svc = (snap.Service ?? string.Empty).ToLowerInvariant();
            string cls = (snap.DeviceClass ?? string.Empty).ToLowerInvariant();
            string mfg = (snap.Manufacturer ?? string.Empty).ToLowerInvariant();

            if (svc == "nuddc_drv" || cls == "nuddcminimalusb")
            {
                if (snap.EnableWasapiChild.HasValue && snap.EnableWasapiChild.Value != 0)
                {
                    snap.BindingKind = DriverBindingKind.EditionBHybrid;
                    bool ksBound = snap.KsChildPresent &&
                                   snap.KsChildProblemCode == 0U &&
                                   string.Equals(snap.KsChildService, "nuddc_ks", StringComparison.OrdinalIgnoreCase);
                    snap.BindingLabel = ksBound
                        ? "Hybrid版（ASIO + WASAPI）"
                        : "Hybrid版（WASAPI未接続）";
                }
                else
                {
                    snap.BindingKind = DriverBindingKind.EditionAAsioOnly;
                    snap.BindingLabel = "Direct版（WASAPIなし）";
                }
            }
            else if (svc.StartsWith("xmosusbaudio") || svc.StartsWith("tusbaudio") ||
                     cls.IndexOf("xmosusbaudio", StringComparison.Ordinal) >= 0 ||
                     mfg.IndexOf("jlsounds", StringComparison.Ordinal) >= 0 ||
                     mfg.IndexOf("thesycon", StringComparison.Ordinal) >= 0)
            {
                snap.BindingKind = DriverBindingKind.VendorOemDriver;
                snap.BindingLabel = "メーカー / OEM ドライバ";
            }
            else if (svc == "usbccgp" || svc == "usbaudio2" || svc == "usbaudio" ||
                     mfg.IndexOf("microsoft", StringComparison.Ordinal) >= 0 ||
                     mfg.IndexOf("generic", StringComparison.Ordinal) >= 0)
            {
                snap.BindingKind = DriverBindingKind.WindowsInbox;
                snap.BindingLabel = "Windows 標準ドライバ";
            }
            else
            {
                snap.BindingKind = DriverBindingKind.OtherOrError;
                snap.BindingLabel = string.Format(
                    CultureInfo.InvariantCulture,
                    "その他 (Service={0})",
                    string.IsNullOrEmpty(snap.Service) ? "none" : snap.Service);
            }

            snap.BindingLabel = AppendPnpStatusSuffix(snap.BindingLabel, snap);
        }

        // Explicit StreamReader threads (joined on exit) intentionally kept instead of
        // .NET 4.8 ReadToEndAsync(), which retains permanent ThreadPool worker threads
        // and regresses process thread/handle footprint (Threads 11 -> 16).
        private sealed class StreamReaderBox
        {
            public StreamReader Reader;
            public string Text = string.Empty;

            public void ReadAll()
            {
                try { Text = Reader.ReadToEnd(); }
                catch (Exception) { Text = string.Empty; }
            }
        }

        internal delegate bool StartProcessGate(Process proc);

        public static CtlRunResult RunCtl(string ctlExe, string arguments, int timeoutMs)
        {
            return RunCtl(ctlExe, arguments, timeoutMs, null, null);
        }

        internal static CtlRunResult RunCtl(string ctlExe, string arguments, int timeoutMs, StartProcessGate startGate, Action<Process> onBeforeDispose)
        {
            CtlRunResult result = new CtlRunResult();
            if (string.IsNullOrEmpty(ctlExe) || !File.Exists(ctlExe))
            {
                result.ExitCode = -1;
                result.StdErr = "[ERR] nuddc-ctl.exe が見つかりません。";
                return result;
            }

            Stopwatch sw = Stopwatch.StartNew();
            try
            {
                ProcessStartInfo psi = new ProcessStartInfo();
                psi.FileName = ctlExe;
                psi.Arguments = arguments;
                psi.UseShellExecute = false;
                psi.CreateNoWindow = true;
                psi.RedirectStandardOutput = true;
                psi.RedirectStandardError = true;
                psi.StandardOutputEncoding = Encoding.UTF8;
                psi.StandardErrorEncoding = Encoding.UTF8;

                using (Process proc = new Process())
                {
                    proc.StartInfo = psi;
                    bool started = false;
                    try
                    {
                        if (startGate != null)
                        {
                            if (!startGate(proc))
                            {
                                result.ExitCode = -4;
                                result.StdErr = "[INFO] nuddc-ctl 実行を終了処理のため中断しました。";
                                return result;
                            }
                            started = true;
                        }
                        else
                        {
                            proc.Start();
                            started = true;
                        }

                        StreamReaderBox outBox = new StreamReaderBox { Reader = proc.StandardOutput };
                        StreamReaderBox errBox = new StreamReaderBox { Reader = proc.StandardError };
                        Thread tOut = new Thread(outBox.ReadAll) { IsBackground = true };
                        Thread tErr = new Thread(errBox.ReadAll) { IsBackground = true };
                        tOut.Start();
                        tErr.Start();

                        if (!proc.WaitForExit(timeoutMs))
                        {
                            try { proc.Kill(); } catch (Exception) { }
                            try { proc.WaitForExit(1000); } catch (Exception) { }
                            try { tOut.Join(500); } catch (Exception) { }
                            try { tErr.Join(500); } catch (Exception) { }
                            result.ExitCode = -2;
                            result.StdOut = outBox.Text ?? string.Empty;
                            result.StdErr = "[ERR] nuddc-ctl タイムアウト (" + timeoutMs + " ms)";
                        }
                        else
                        {
                            try { proc.WaitForExit(); } catch (Exception) { }
                            try { tOut.Join(1000); } catch (Exception) { }
                            try { tErr.Join(1000); } catch (Exception) { }
                            result.ExitCode = proc.ExitCode;
                            result.StdOut = outBox.Text ?? string.Empty;
                            result.StdErr = errBox.Text ?? string.Empty;
                        }
                    }
                    finally
                    {
                        if (started && onBeforeDispose != null)
                        {
                            onBeforeDispose(proc);
                        }
                    }
                }
            }
            catch (Exception ex)
            {
                result.ExitCode = -3;
                result.StdErr = "[ERR] nuddc-ctl 実行エラー: " + ex.Message;
            }
            finally
            {
                sw.Stop();
                result.ElapsedMs = sw.Elapsed.TotalMilliseconds;
            }
            return result;
        }

        // ---------------------------------------------------------------------
        // Zero-Regex Output Parsers (Aligned with ctl/main.cpp)
        // ---------------------------------------------------------------------
        private static bool TryGetKeyValue(string line, string keyPrefix, out string value)
        {
            value = string.Empty;
            if (!line.StartsWith(keyPrefix, StringComparison.Ordinal)) { return false; }
            int colon = line.IndexOf(':', keyPrefix.Length);
            if (colon < 0) { return false; }
            for (int i = keyPrefix.Length; i < colon; i++)
            {
                if (!char.IsWhiteSpace(line[i])) { return false; }
            }
            value = line.Substring(colon + 1).Trim();
            return true;
        }

        private static bool TryParseLeadingInt(string s, out int result)
        {
            return TryParseLeadingInt(s, 0, out result);
        }

        private static bool TryParseLeadingInt(string s, int startIndex, out int result)
        {
            result = 0;
            if (string.IsNullOrEmpty(s) || startIndex < 0 || startIndex >= s.Length) { return false; }
            int i = startIndex;
            while (i < s.Length && char.IsWhiteSpace(s[i])) { i++; }
            int start = i;
            if (i < s.Length && s[i] == '-') { i++; }
            while (i < s.Length && char.IsDigit(s[i])) { i++; }
            if (i == start || (i == start + 1 && s[start] == '-')) { return false; }
            return int.TryParse(s.Substring(start, i - start), NumberStyles.Integer, CultureInfo.InvariantCulture, out result);
        }

        private static bool TryParseLeadingLong(string s, out long result)
        {
            result = 0L;
            if (string.IsNullOrEmpty(s)) { return false; }
            int i = 0;
            while (i < s.Length && char.IsWhiteSpace(s[i])) { i++; }
            int start = i;
            while (i < s.Length && char.IsDigit(s[i])) { i++; }
            if (i == start) { return false; }
            return long.TryParse(s.Substring(start, i - start), NumberStyles.Integer, CultureInfo.InvariantCulture, out result);
        }

        private static string FirstToken(string s)
        {
            if (string.IsNullOrEmpty(s)) { return string.Empty; }
            int i = 0;
            while (i < s.Length && char.IsWhiteSpace(s[i])) { i++; }
            int start = i;
            while (i < s.Length && !char.IsWhiteSpace(s[i])) { i++; }
            return (i > start) ? s.Substring(start, i - start) : string.Empty;
        }

        private static string ExtractAfterMarker(string text, string marker)
        {
            int idx = text.IndexOf(marker, StringComparison.Ordinal);
            return (idx >= 0) ? text.Substring(idx + marker.Length).TrimStart() : string.Empty;
        }

        private static bool TryParseHexInt(string token, out int result)
        {
            result = 0;
            if (string.IsNullOrEmpty(token)) { return false; }
            string s = token.Trim();
            if (s.StartsWith("0x", StringComparison.OrdinalIgnoreCase)) { s = s.Substring(2); }
            if (s.Length == 0) { return false; }
            return int.TryParse(s, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out result);
        }

        private static bool TryParseHexUInt(string token, out uint result)
        {
            result = 0U;
            if (string.IsNullOrEmpty(token)) { return false; }
            string s = token.Trim();
            if (s.StartsWith("0x", StringComparison.OrdinalIgnoreCase)) { s = s.Substring(2); }
            if (s.Length == 0) { return false; }
            return uint.TryParse(s, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out result);
        }

        private static string NormalizeLiveSchedulerToken(string raw)
        {
            if (string.IsNullOrEmpty(raw)) { return string.Empty; }
            int start = 0;
            while (start < raw.Length && char.IsWhiteSpace(raw[start])) { start++; }
            int end = start;
            while (end < raw.Length)
            {
                char c = raw[end];
                if (char.IsWhiteSpace(c) || c == '|' || c == ')' || c == ',' || c == '.' || c == ';')
                {
                    break;
                }
                end++;
            }
            if (end <= start) { return string.Empty; }
            string tok = raw.Substring(start, end - start);
            if (string.Equals(tok, "NO-MMCSS", StringComparison.OrdinalIgnoreCase)) { return "NO-MMCSS"; }
            if (string.Equals(tok, "MMCSS", StringComparison.OrdinalIgnoreCase)) { return "MMCSS"; }
            if (string.Equals(tok, "idle", StringComparison.OrdinalIgnoreCase)) { return "idle"; }
            return string.Empty;
        }

        public static bool TryExtractLiveAsioSchedulerFromLine(string line, out string sched)
        {
            sched = string.Empty;
            if (string.IsNullOrEmpty(line)) { return false; }
            string trimmed = line.Trim();
            if (trimmed.Length == 0) { return false; }

            string val;
            if (TryGetKeyValue(trimmed, "ASIO Scheduler", out val))
            {
                string afterLive = ExtractAfterMarker(val, "live=");
                sched = NormalizeLiveSchedulerToken(afterLive);
                return sched.Length > 0;
            }
            if (TryGetKeyValue(trimmed, "ASIO Runtime", out val))
            {
                if (val.IndexOf("NO-MMCSS", StringComparison.OrdinalIgnoreCase) >= 0)
                {
                    sched = "NO-MMCSS";
                    return true;
                }
                if (val.IndexOf("MMCSS", StringComparison.OrdinalIgnoreCase) >= 0)
                {
                    sched = "MMCSS";
                    return true;
                }
                if (val.StartsWith("idle", StringComparison.OrdinalIgnoreCase))
                {
                    sched = "idle";
                    return true;
                }
            }

            string afterSched = ExtractAfterMarker(trimmed, "Sched=");
            if (afterSched.Length > 0)
            {
                sched = NormalizeLiveSchedulerToken(afterSched);
                if (sched.Length > 0) { return true; }
            }

            string afterLiveSched = ExtractAfterMarker(trimmed, "Live ASIO Scheduler=");
            if (afterLiveSched.Length > 0)
            {
                sched = NormalizeLiveSchedulerToken(afterLiveSched);
                if (sched.Length > 0) { return true; }
            }

            if (trimmed.IndexOf("ASIO Runtime (IOCTL 0x808):", StringComparison.OrdinalIgnoreCase) >= 0 &&
                trimmed.IndexOf("idle (SHM unmapped", StringComparison.OrdinalIgnoreCase) >= 0)
            {
                sched = "idle";
                return true;
            }

            return false;
        }

        public static void ParseCapsOutput(string text, DriverStatusSnapshot snap)
        {
            if (string.IsNullOrEmpty(text) || snap == null) { return; }

            int pos = 0;
            int len = text.Length;
            while (pos < len)
            {
                int nl = text.IndexOf('\n', pos);
                int end = (nl >= 0) ? nl : len;
                string line = text.Substring(pos, end - pos).Trim();
                pos = (nl >= 0) ? (nl + 1) : len;

                string ed;
                if (TryGetKeyValue(line, "Edition", out ed))
                {
                    snap.CapsEditionLine = ed;
                    if (ed.IndexOf("Hybrid", StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        snap.ResolvedBindingKind = DriverBindingKind.EditionBHybrid;
                        snap.ResolvedBindingLabel = AppendPnpStatusSuffix(
                            (ed.IndexOf("CONNECTED", StringComparison.OrdinalIgnoreCase) >= 0)
                                ? "Hybrid版（ASIO + WASAPI）"
                                : "Hybrid版（WASAPI未接続）",
                            snap.Pnp);
                    }
                    else if (ed.IndexOf("ASIO-Only", StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        snap.ResolvedBindingKind = DriverBindingKind.EditionAAsioOnly;
                        snap.ResolvedBindingLabel = AppendPnpStatusSuffix("Direct版（WASAPIなし）", snap.Pnp);
                    }
                    break;
                }
            }
        }

        public static void ParseStatsOutput(string text, DriverStatusSnapshot snap)
        {
            if (string.IsNullOrEmpty(text) || snap == null) { return; }

            int pos = 0;
            int len = text.Length;
            while (pos < len)
            {
                int nl = text.IndexOf('\n', pos);
                int end = (nl >= 0) ? nl : len;
                string line = text.Substring(pos, end - pos).Trim();
                pos = (nl >= 0) ? (nl + 1) : len;
                if (line.Length == 0) { continue; }

                string val;
                if (TryGetKeyValue(line, "State", out val))
                {
                    snap.StreamState = FirstToken(val);
                    string ownerPart = ExtractAfterMarker(val, "Owner:");
                    if (ownerPart.Length > 0) { snap.StreamOwner = FirstToken(ownerPart); }
                    int rate;
                    if (TryParseLeadingInt(ExtractAfterMarker(val, "Rate:"), out rate)) { snap.SampleRateHz = rate; }
                }
                else if (TryGetKeyValue(line, "Zero-Copy URBs", out val))
                {
                    long zc;
                    long fb;
                    TryParseLeadingLong(val, out zc);
                    string fbPart = ExtractAfterMarker(val, "Copy Fallback:");
                    TryParseLeadingLong(fbPart, out fb);
                    snap.ZeroCopyUrbs = zc;
                    snap.CopyFallbackUrbs = fb;

                    int pOpen = fbPart.IndexOf('(');
                    int pClose = (pOpen >= 0) ? fbPart.IndexOf(')', pOpen + 1) : -1;
                    if (pOpen >= 0 && pClose > pOpen + 1)
                    {
                        snap.ZeroCopyRateText = string.Format(CultureInfo.InvariantCulture, "{0} ({1} / {2})", fbPart.Substring(pOpen + 1, pClose - pOpen - 1).Trim(), zc, fb);
                    }
                    else
                    {
                        snap.ZeroCopyRateText = (zc + fb == 0L)
                            ? "待機中 (0 URB)"
                            : string.Format(CultureInfo.InvariantCulture, "{0} / {1}", zc, fb);
                    }
                }
                else if (TryGetKeyValue(line, "Contiguous DMA", out val))
                {
                    string hex = FirstToken(val);
                    int dmaFlags = 0;
                    TryParseHexInt(hex, out dmaFlags);
                    bool shmBelow4 = ((dmaFlags & 0x08) != 0) || (val.IndexOf("Shm<4GB", StringComparison.OrdinalIgnoreCase) >= 0);
                    bool outBelow4 = ((dmaFlags & 0x10) != 0) || (val.IndexOf("Out<4GB", StringComparison.OrdinalIgnoreCase) >= 0);
                    bool wasapiBelow4 = ((dmaFlags & 0x20) != 0) || (val.IndexOf("Wasapi<4GB", StringComparison.OrdinalIgnoreCase) >= 0);
                    bool fbBelow4 = ((dmaFlags & 0x40) != 0) || (val.IndexOf("Fb<4GB", StringComparison.OrdinalIgnoreCase) >= 0);
                    bool hasNo64k = ((dmaFlags & 0x80) != 0) || (val.IndexOf("WasapiNo64kSplit", StringComparison.OrdinalIgnoreCase) >= 0);
                    bool isAsioOwner = string.Equals(snap.StreamOwner, "ASIO", StringComparison.OrdinalIgnoreCase);
                    bool isWasapiOwner = string.Equals(snap.StreamOwner, "WASAPI", StringComparison.OrdinalIgnoreCase);

                    if (isAsioOwner && (snap.ZeroCopyUrbs > 0L || snap.CopyFallbackUrbs == 0L))
                    {
                        if (shmBelow4) { snap.DmaBelow4GbText = "<4GB"; }
                        else if (outBelow4 || fbBelow4) { snap.DmaBelow4GbText = "SHM 64b-SG / Pool<4GB"; }
                        else if (dmaFlags != 0) { snap.DmaBelow4GbText = ">4GB(64b-SG)"; }
                        else { snap.DmaBelow4GbText = "-"; }
                    }
                    else if (isWasapiOwner)
                    {
                        if (wasapiBelow4 && hasNo64k) { snap.DmaBelow4GbText = "<4GB+No64k"; }
                        else if (wasapiBelow4) { snap.DmaBelow4GbText = "<4GB"; }
                        else if (outBelow4 || fbBelow4) { snap.DmaBelow4GbText = "WaveRT 64b-SG / Pool<4GB"; }
                        else if (hasNo64k) { snap.DmaBelow4GbText = "No64k"; }
                        else if (dmaFlags != 0) { snap.DmaBelow4GbText = ">4GB(64b-SG)"; }
                        else { snap.DmaBelow4GbText = "-"; }
                    }
                    else
                    {
                        bool anyBelow4 = shmBelow4 || outBelow4 || wasapiBelow4 || fbBelow4;
                        if (anyBelow4 && hasNo64k) { snap.DmaBelow4GbText = "<4GB+No64k"; }
                        else if (shmBelow4 || wasapiBelow4) { snap.DmaBelow4GbText = "<4GB"; }
                        else if (outBelow4 || fbBelow4) { snap.DmaBelow4GbText = "Pool<4GB"; }
                        else if (hasNo64k) { snap.DmaBelow4GbText = "No64k"; }
                        else if (dmaFlags != 0) { snap.DmaBelow4GbText = ">4GB(FB)"; }
                        else { snap.DmaBelow4GbText = "-"; }
                    }

                    int pOpen = val.IndexOf('(');
                    int pClose = (pOpen >= 0) ? val.LastIndexOf(')') : -1;
                    if (pOpen >= 0 && pClose > pOpen + 1)
                    {
                        snap.ContiguousDmaText = string.Format(CultureInfo.InvariantCulture, "{0} ({1})", val.Substring(pOpen + 1, pClose - pOpen - 1).Trim(), hex);
                    }
                    else if (hex.Length > 0) { snap.ContiguousDmaText = hex; }
                }
                else if (TryGetKeyValue(line, "Ring Underrun", out val))
                {
                    long u, d, b;
                    if (TryParseLeadingLong(val, out u)) { snap.RingUnderrun = u; }
                    if (TryParseLeadingLong(ExtractAfterMarker(val, "Dropped Pkts:"), out d)) { snap.DroppedPackets = d; }
                    if (TryParseLeadingLong(ExtractAfterMarker(val, "BadStartFrame:"), out b)) { snap.BadStartFrame = b; }
                }
                else if (TryGetKeyValue(line, "Last USBD Stat", out val))
                {
                    string hex = FirstToken(val);
                    if (hex.Length > 0) { snap.LastUsbdStatus = hex; }
                }
                else if (TryGetKeyValue(line, "Last / Smooth", out val)) { snap.FeedbackSummary = val; }
                else if (TryGetKeyValue(line, "Values", out val))
                {
                    if (val.IndexOf("no valid feedback", StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        snap.FeedbackSummary = "(フィードバック待機中)";
                    }
                }
                else if (TryGetKeyValue(line, "DPC Count", out val))
                {
                    long dc;
                    if (TryParseLeadingLong(val, out dc)) { snap.DpcCount = dc; }
                }
                else if (TryGetKeyValue(line, "DPC Time (us)", out val)) { snap.DpcSummary = val; }
                else if (TryGetKeyValue(line, "Effective Core", out val))
                {
                    int bar = val.IndexOf('|');
                    snap.EffectiveCpuCore = (bar >= 0) ? val.Substring(0, bar).Trim() : val;
                }
                else
                {
                    string parsedSched;
                    if (TryExtractLiveAsioSchedulerFromLine(line, out parsedSched))
                    {
                        snap.LiveAsioScheduler = parsedSched;
                    }
                }
            }

            ParseTuningSection(text, snap.Tuning);
        }

        public static void ParseTuneHeader(string text, DriverStatusSnapshot snap)
        {
            if (string.IsNullOrEmpty(text) || snap == null) { return; }

            int pos = 0;
            int len = text.Length;
            while (pos < len)
            {
                int nl = text.IndexOf('\n', pos);
                int end = (nl >= 0) ? nl : len;
                string line = text.Substring(pos, end - pos).Trim();
                pos = (nl >= 0) ? (nl + 1) : len;
                if (line.Length == 0) { continue; }

                int idx = line.IndexOf("Live Tuning (", StringComparison.OrdinalIgnoreCase);
                if (idx < 0)
                {
                    idx = line.IndexOf("Applied Preset:", StringComparison.OrdinalIgnoreCase);
                }
                if (idx >= 0)
                {
                    int open = line.IndexOf('(', idx);
                    int close = (open >= 0) ? line.IndexOf(')', open + 1) : -1;
                    if (open >= 0 && close > open + 1)
                    {
                        string inner = line.Substring(open + 1, close - open - 1).Trim();
                        int rate;
                        bool parsedRate = TryParseLeadingInt(inner, out rate);
                        if (parsedRate) { snap.SampleRateHz = rate; }
                        string ownerPart = ExtractAfterMarker(inner, "Owner:");
                        if (ownerPart.Length > 0)
                        {
                            string ownerTok = FirstToken(ownerPart).TrimEnd(')', ',');
                            if (ownerTok.Length > 0)
                            {
                                snap.StreamOwner = ownerTok;
                                if (!string.Equals(ownerTok, "ASIO", StringComparison.OrdinalIgnoreCase))
                                {
                                    snap.LiveAsioScheduler = string.Empty;
                                }
                            }
                        }
                    }
                    break;
                }
            }
        }

        public static void ParseTuningSection(string text, TuningSnapshot t)
        {
            if (string.IsNullOrEmpty(text) || t == null) { return; }

            bool sawBatchLine = false;
            int pos = 0;
            int len = text.Length;
            while (pos < len)
            {
                int nl = text.IndexOf('\n', pos);
                int end = (nl >= 0) ? nl : len;
                string line = text.Substring(pos, end - pos).Trim();
                pos = (nl >= 0) ? (nl + 1) : len;
                if (line.Length == 0) { continue; }

                if (line.StartsWith("Tuning (Gen #", StringComparison.Ordinal))
                {
                    int gen;
                    if (TryParseLeadingInt(line.Substring("Tuning (Gen #".Length), out gen))
                    {
                        t.HasValues = true;
                        t.Generation = gen;
                    }
                    continue;
                }

                string val;
                int n1, n2;
                if (TryGetKeyValue(line, "URB Length", out val))
                {
                    if (TryParseLeadingInt(ExtractAfterMarker(val, "req "), out n1)) { t.HasValues = true; t.UrbMsReq = n1; }
                    if (TryParseLeadingInt(ExtractAfterMarker(val, "eff "), out n2)) { t.HasValues = true; t.UrbMsEff = n2; }
                }
                else if (TryGetKeyValue(line, "URB Queue", out val))
                {
                    if (TryParseLeadingInt(ExtractAfterMarker(val, "req "), out n1)) { t.QueueReq = n1; }
                    if (TryParseLeadingInt(ExtractAfterMarker(val, "eff "), out n2)) { t.QueueEff = n2; }
                }
                else if (TryGetKeyValue(line, "Zero-Copy DMA", out val))
                {
                    if (TryParseLeadingInt(val, out n1)) { t.ZeroCopy = n1; }
                }
                else if (TryGetKeyValue(line, "FB URB Length", out val))
                {
                    string reqTok = FirstToken(ExtractAfterMarker(val, "req ")).ToLowerInvariant();
                    if (reqTok == "auto" || reqTok == "0") { t.FbUrbReq = "auto"; }
                    else if (TryParseLeadingInt(reqTok, out n1)) { t.FbUrbReq = n1.ToString(CultureInfo.InvariantCulture); }
                    if (TryParseLeadingInt(ExtractAfterMarker(val, "eff "), out n2)) { t.FbUrbEff = n2; }
                }
                else if (TryGetKeyValue(line, "FB Phase Align", out val))
                {
                    if (TryParseLeadingInt(val, out n1)) { t.FbAlign = n1; }
                }
                else if (TryGetKeyValue(line, "FB Filter Mode", out val))
                {
                    t.FbFilter = FirstToken(val).StartsWith("legacy", StringComparison.OrdinalIgnoreCase) ? "legacy" : "ultra-pure";
                }
                else if (TryGetKeyValue(line, "Pacing Mode", out val))
                {
                    t.Pacing = CustomPresetData.NormalizePacing(FirstToken(val));
                }
                else if (TryGetKeyValue(line, "FB IIR Shift k", out val))
                {
                    if (TryParseLeadingInt(ExtractAfterMarker(val, "req "), out n1)) { t.IirShiftKReq = n1; }
                    if (TryParseLeadingInt(ExtractAfterMarker(val, "eff "), out n2)) { t.IirShiftKEff = n2; }
                }
                else if (TryGetKeyValue(line, "Start Mode", out val))
                {
                    t.StartMode = string.Equals(FirstToken(val), "asap", StringComparison.OrdinalIgnoreCase) ? "asap" : "explicit";
                    if (TryParseLeadingInt(ExtractAfterMarker(val, "margin "), out n1) && n1 >= 2 && n1 <= 16)
                    {
                        t.StartMarginFrames = n1;
                    }
                }
                else if (TryGetKeyValue(line, "Target ASIO CPU", out val))
                {
                    if (val.StartsWith("auto", StringComparison.OrdinalIgnoreCase) ||
                        val.StartsWith("default", StringComparison.OrdinalIgnoreCase))
                    {
                        t.TargetAsioCpuArg = "auto";
                    }
                    else if (TryParseLeadingInt(ExtractAfterMarker(val, "CPU #"), out n1))
                    {
                        t.TargetAsioCpuArg = n1.ToString(CultureInfo.InvariantCulture);
                    }
                    else
                    {
                        t.TargetAsioCpuArg = "auto";
                    }
                }
                else if (TryGetKeyValue(line, "ASIO SIMD Mode", out val))
                {
                    t.SimdMode = CustomPresetData.NormalizeSimdMode(FirstToken(val));
                }
                else if (TryGetKeyValue(line, "ASIO Batch", out val))
                {
                    int reqB, effB;
                    ParseBatchLine(val, out reqB, out effB);
                    t.BatchMultiplier = reqB;
                    t.BatchMultiplierEff = effB;
                    sawBatchLine = true;
                }
                else if (TryGetKeyValue(line, "Telemetry Mode", out val))
                {
                    if (TryParseLeadingInt(val, out n1)) { t.TelemetryMode = n1; }
                }
                else if (TryGetKeyValue(line, "Rate Preroll", out val))
                {
                    if (TryParseLeadingInt(val, out n1)) { t.RateChangePrerollMs = n1; }
                }
                else if (TryGetKeyValue(line, "Ext Flags", out val))
                {
                    int rawExt;
                    if (TryParseHexInt(FirstToken(val), out rawExt))
                    {
                        t.ExtFlagsRaw = rawExt;
                        t.FbSparseReq = ((rawExt & 0x0001) != 0) ? 1 : 0;
                        t.ChainedMdlReq = ((rawExt & 0x0002) != 0) ? 1 : 0;
                        t.PpmCacheReq = ((rawExt & 0x0004) != 0) ? 1 : 0;

                        t.FbSparseFallback = ((rawExt & 0x0200) != 0);
                        t.FbSparseActive = (t.FbSparseReq != 0 && !t.FbSparseFallback && (rawExt & 0x0100) != 0);
                        if (t.FbSparseReq == 0) { t.FbSparseStatus = "OFF"; }
                        else if (t.FbSparseFallback) { t.FbSparseStatus = "FALLBACK"; }
                        else if (t.FbSparseActive) { t.FbSparseStatus = "ON"; }
                        else { t.FbSparseStatus = "ON(req)"; }

                        t.ChainedMdlFallback = ((rawExt & 0x0800) != 0);
                        t.ChainedMdlActive = (t.ChainedMdlReq != 0 && !t.ChainedMdlFallback && (rawExt & 0x0400) != 0);
                        if (t.ChainedMdlReq == 0) { t.ChainedMdlStatus = "OFF"; }
                        else if (t.ChainedMdlFallback) { t.ChainedMdlStatus = "FALLBACK"; }
                        else if (t.ChainedMdlActive) { t.ChainedMdlStatus = "ON"; }
                        else { t.ChainedMdlStatus = "ON(req)"; }

                        t.PpmCacheStatus = (t.PpmCacheReq == 0) ? "OFF"
                            : (((rawExt & 0x1000) != 0) ? "HIT" : "ON");
                        t.CrystalLockedReal = ((rawExt & 0x2000) != 0);
                        t.Type2ActiveReal = ((rawExt & 0x4000) != 0);
                        t.TelemLeaseActive = ((rawExt & 0x8000) != 0);

                        if (!sawBatchLine)
                        {
                            int batchCode = (rawExt >> 6) & 0x03;
                            int batchMult = (batchCode == 1) ? 2 : ((batchCode == 2) ? 4 : ((batchCode == 3) ? 8 : 1));
                            t.BatchMultiplier = batchMult;
                            t.BatchMultiplierEff = batchMult;
                        }
                    }
                }
                else if (TryGetKeyValue(line, "Clamped Flags", out val)) { t.ClampedFlags = val; }
            }
        }

        private static void ParseBatchLine(string val, out int reqBatch, out int effBatch)
        {
            int req = 1;
            string reqPart = ExtractAfterMarker(val, "req ");
            if (reqPart.Length == 0) { reqPart = ExtractAfterMarker(val, "req="); }
            if (reqPart.Length > 0)
            {
                int n;
                if (TryParseLeadingInt(reqPart.Trim(), out n)) { req = CustomPresetData.NormalizeBatchMultiplier(n); }
            }
            else
            {
                int n;
                if (TryParseLeadingInt(val.Trim(), out n)) { req = CustomPresetData.NormalizeBatchMultiplier(n); }
                else { req = CustomPresetData.NormalizeBatchMultiplier(FirstToken(val)); }
            }

            int eff = req;
            string effPart = ExtractAfterMarker(val, "eff ");
            if (effPart.Length == 0) { effPart = ExtractAfterMarker(val, "eff="); }
            if (effPart.Length == 0) { effPart = ExtractAfterMarker(val, "effective "); }
            if (effPart.Length == 0) { effPart = ExtractAfterMarker(val, "effective="); }
            if (effPart.Length == 0) { effPart = ExtractAfterMarker(val, "->"); }
            if (effPart.Length > 0)
            {
                int n;
                if (TryParseLeadingInt(effPart.Trim(), out n)) { eff = CustomPresetData.NormalizeBatchMultiplier(n); }
            }
            reqBatch = req;
            effBatch = eff;
        }

        public static void ParseDiagOutput(string text, DriverStatusSnapshot snap)
        {
            if (string.IsNullOrEmpty(text) || snap == null) { return; }
            snap.DiagRaw = text;
            snap.DiagOverall = string.Empty;

            int pos = 0;
            int len = text.Length;
            while (pos < len)
            {
                int nl = text.IndexOf('\n', pos);
                int end = (nl >= 0) ? nl : len;
                string line = text.Substring(pos, end - pos).Trim();
                pos = (nl >= 0) ? (nl + 1) : len;

                string parsedSched;
                if (TryExtractLiveAsioSchedulerFromLine(line, out parsedSched))
                {
                    snap.LiveAsioScheduler = parsedSched;
                }

                string overall;
                if (TryGetKeyValue(line, "Overall", out overall))
                {
                    snap.DiagOverall = overall;
                    break;
                }
            }
        }

        public static void ParseBufferOutput(string text, DriverStatusSnapshot snap)
        {
            if (string.IsNullOrEmpty(text) || snap == null) { return; }
            int idx = text.IndexOf("PreferredBufferFrames", StringComparison.Ordinal);
            if (idx < 0) { return; }
            int eq = text.IndexOf('=', idx);
            if (eq < 0) { return; }
            int eol = text.IndexOf('\n', eq + 1);
            string raw = ((eol >= 0) ? text.Substring(eq + 1, eol - eq - 1) : text.Substring(eq + 1)).Trim();

            if (raw.StartsWith("harmonic-long", StringComparison.OrdinalIgnoreCase) ||
                raw.StartsWith("harmonic_long", StringComparison.OrdinalIgnoreCase) ||
                raw.StartsWith("2 ", StringComparison.OrdinalIgnoreCase) ||
                raw == "2")
            {
                snap.AsioBufferFrames = 2;
                snap.AsioBufferDisplay = "自動 (URB同期・長: 7056/6144)";
                return;
            }
            if (raw.StartsWith("harmonic", StringComparison.OrdinalIgnoreCase) ||
                raw.StartsWith("1 ", StringComparison.OrdinalIgnoreCase) ||
                raw == "1")
            {
                snap.AsioBufferFrames = 1;
                snap.AsioBufferDisplay = "自動 (URB同期: 3528/3072/7056)";
                return;
            }
            if (raw.StartsWith("auto", StringComparison.OrdinalIgnoreCase) ||
                raw.StartsWith("0 ", StringComparison.OrdinalIgnoreCase) ||
                raw == "0")
            {
                snap.AsioBufferFrames = 0;
                snap.AsioBufferDisplay = "自動 (1024/2048/4096)";
                return;
            }
            int frames;
            if (TryParseLeadingInt(raw, out frames))
            {
                snap.AsioBufferFrames = frames;
                if (frames == 0) { snap.AsioBufferDisplay = "自動 (1024/2048/4096)"; }
                else if (frames == 1) { snap.AsioBufferDisplay = "自動 (URB同期: 3528/3072/7056)"; }
                else if (frames == 2) { snap.AsioBufferDisplay = "自動 (URB同期・長: 7056/6144)"; }
                else if (frames >= 64 && frames <= 8192 && (frames % 8) == 0)
                {
                    snap.AsioBufferDisplay = string.Format(CultureInfo.InvariantCulture, "{0} サンプル (固定)", frames);
                }
                else
                {
                    snap.AsioBufferDisplay = string.Format(CultureInfo.InvariantCulture, "{0} サンプル (範囲外)", frames);
                }
            }
            else if (raw.Length > 0) { snap.AsioBufferDisplay = raw; }
        }

        public const string SnapshotMarkerCaps  = "<<<NUDDC_SNAPSHOT_CAPS>>>";
        public const string SnapshotMarkerStats = "<<<NUDDC_SNAPSHOT_STATS>>>";
        public const string SnapshotMarkerDiag  = "<<<NUDDC_SNAPSHOT_DIAG>>>";
        public const string SnapshotMarkerEnd   = "<<<NUDDC_SNAPSHOT_END>>>";

        public static bool ParseSnapshotOutput(string text, DriverStatusSnapshot snap)
        {
            if (string.IsNullOrEmpty(text) || snap == null) { return false; }

            int iCaps = text.IndexOf(SnapshotMarkerCaps, StringComparison.Ordinal);
            if (iCaps < 0) { return false; }
            int capsBodyStart = iCaps + SnapshotMarkerCaps.Length;

            int iStats = text.IndexOf(SnapshotMarkerStats, capsBodyStart, StringComparison.Ordinal);
            if (iStats < 0) { return false; }
            int statsBodyStart = iStats + SnapshotMarkerStats.Length;

            int iDiag = text.IndexOf(SnapshotMarkerDiag, statsBodyStart, StringComparison.Ordinal);
            if (iDiag < 0) { return false; }
            int diagBodyStart = iDiag + SnapshotMarkerDiag.Length;

            int iEnd = text.IndexOf(SnapshotMarkerEnd, diagBodyStart, StringComparison.Ordinal);
            if (iEnd < 0) { return false; }

            string capsSlice  = text.Substring(capsBodyStart, iStats - capsBodyStart);
            string statsSlice = text.Substring(statsBodyStart, iDiag - statsBodyStart);
            string diagSlice  = text.Substring(diagBodyStart, iEnd - diagBodyStart);

            ParseCapsOutput(capsSlice, snap);
            ParseStatsOutput(statsSlice, snap);
            if (!string.IsNullOrEmpty(diagSlice))
            {
                ParseDiagOutput(diagSlice, snap);
            }
            return true;
        }

        public static bool ShouldFallbackFromSnapshotToLegacy(CtlRunResult snapRes)
        {
            if (snapRes == null || snapRes.ExitCode == 0) { return false; }
            string combined = snapRes.CombinedOutput;
            return !string.IsNullOrEmpty(combined) &&
                   combined.IndexOf("Unknown command", StringComparison.OrdinalIgnoreCase) >= 0;
        }

        public static DriverStatusSnapshot ReadFullStatus(string repoRoot)
        {
            return ReadFullStatus(repoRoot, null, null, false, false);
        }

        internal static DriverStatusSnapshot ReadFullStatus(
            string repoRoot,
            string cachedPkgVer,
            string cachedCtlExe,
            bool skipInterfaceCheck,
            bool interfacePresent)
        {
            DriverStatusSnapshot snap = new DriverStatusSnapshot();
            snap.Pnp = DetectPnpBinding();
            snap.PackagedDriverVersion = !string.IsNullOrEmpty(cachedPkgVer)
                ? cachedPkgVer
                : ReadPackagedDriverVersion(repoRoot);
            snap.ResolvedBindingKind = snap.Pnp.BindingKind;
            snap.ResolvedBindingLabel = snap.Pnp.BindingLabel;
            snap.CtlExePath = (!string.IsNullOrEmpty(cachedCtlExe) && File.Exists(cachedCtlExe))
                ? cachedCtlExe
                : PathResolver.FindCtlExe(repoRoot);
            ReadUserRegistrySettings(snap);

            if (string.IsNullOrEmpty(snap.CtlExePath))
            {
                return snap;
            }

            bool hasIface = skipInterfaceCheck ? interfacePresent : IsCustomDriverInterfacePresent();
            if (!hasIface)
            {
                snap.CustomDriverResponding = false;
                return snap;
            }

            // [C1] Single-process nuddc-ctl snapshot (3 -> 1 process, 7 -> 4 IOCTLs).
            // Fall back to legacy 3-process caps/stats/diag ONLY when talking to an older
            // nuddc-ctl.exe reporting "Unknown command" (avoids disconnect retry storms).
            CtlRunResult snapRes = RunCtl(snap.CtlExePath, "snapshot", 4000);
            if (snapRes.ExitCode == 0 && ParseSnapshotOutput(snapRes.StdOut, snap))
            {
                snap.CustomDriverResponding = true;
                return snap;
            }

            if (!ShouldFallbackFromSnapshotToLegacy(snapRes))
            {
                snap.CustomDriverResponding = false;
                return snap;
            }

            CtlRunResult capsRes = RunCtl(snap.CtlExePath, "caps", 3000);
            if (capsRes.ExitCode == 0)
            {
                ParseCapsOutput(capsRes.StdOut, snap);

                CtlRunResult statsRes = RunCtl(snap.CtlExePath, "stats", 3000);
                if (statsRes.ExitCode == 0)
                {
                    snap.CustomDriverResponding = true;
                    ParseStatsOutput(statsRes.StdOut, snap);

                    CtlRunResult diagRes = RunCtl(snap.CtlExePath, "diag", 3000);
                    if (!string.IsNullOrEmpty(diagRes.StdOut)) { ParseDiagOutput(diagRes.StdOut, snap); }
                }
                else
                {
                    snap.CustomDriverResponding = false;
                }
            }
            else
            {
                snap.CustomDriverResponding = false;
            }
            return snap;
        }

        internal static string BuildElevatedWrapperCommand(
            string scriptPath,
            string extraArgs,
            string tempLogPath,
            string tempErrPath)
        {
            string sScript = (scriptPath ?? string.Empty).Replace("'", "''");
            string sLog = (tempLogPath ?? string.Empty).Replace("'", "''");
            string sErr = (tempErrPath ?? string.Empty).Replace("'", "''");
            string trimmedExtra = (extraArgs ?? string.Empty).Trim();

            StringBuilder sb = new StringBuilder(512);
            sb.Append("$ErrorActionPreference='Stop'; $rc=0; ");
            sb.AppendFormat(CultureInfo.InvariantCulture, "$s='{0}'; $lg='{1}'; $ef='{2}'; ", sScript, sLog, sErr);
            sb.Append("try { if (-not (Test-Path -LiteralPath $s -PathType Leaf)) { throw ('Script not found: ' + $s) } ");
            sb.Append("$global:LASTEXITCODE=0; $sp=@{ NoPause=$true; LogPath=$lg }; ");
            if (trimmedExtra.Length > 0) { sb.AppendFormat(CultureInfo.InvariantCulture, "& $s {0} @sp; ", trimmedExtra); }
            else { sb.Append("& $s @sp; "); }
            sb.Append("if ($null -ne $LASTEXITCODE) { if ($LASTEXITCODE -eq 3010) { $rc=3010 } elseif ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 259) { $rc=$LASTEXITCODE } } ");
            sb.Append("} catch { $msg='[ERROR] '+$_.Exception.Message; if ($_.InvocationInfo -and $_.InvocationInfo.PositionMessage) { $msg+=\"`r`n\"+$_.InvocationInfo.PositionMessage.Trim() } Write-Host $msg -ForegroundColor Red; try { [System.IO.File]::AppendAllText($ef,$msg+\"`r`n\",(New-Object System.Text.UTF8Encoding($false))) } catch {} $rc=1 }; exit $rc");
            return sb.ToString();
        }

        internal static string ResolvePowerShellExePath()
        {
            try
            {
                string sysDir = Environment.GetFolderPath(Environment.SpecialFolder.System);
                if (!string.IsNullOrEmpty(sysDir))
                {
                    string fullPs = System.IO.Path.Combine(sysDir, @"WindowsPowerShell\v1.0\powershell.exe");
                    if (File.Exists(fullPs)) { return fullPs; }
                }
            }
            catch (Exception) { }
            return "powershell.exe";
        }

        public static ElevatedScriptResult RunElevatedScript(
            string scriptPath,
            string extraArgs,
            string repoRoot)
        {
            ElevatedScriptResult res = new ElevatedScriptResult();
            if (string.IsNullOrEmpty(scriptPath) || !File.Exists(scriptPath))
            {
                res.ExitCode = -1;
                res.ErrorMessage = "スクリプトが見つかりません: " + scriptPath;
                return res;
            }

            string runId = Guid.NewGuid().ToString("N");
            string tempLog = System.IO.Path.Combine(System.IO.Path.GetTempPath(), "nuddc_gui_switch_" + runId + ".log");
            string tempErr = System.IO.Path.Combine(System.IO.Path.GetTempPath(), "nuddc_gui_switch_err_" + runId + ".log");

            string psCommand = BuildElevatedWrapperCommand(scriptPath, extraArgs, tempLog, tempErr);
            string encoded = Convert.ToBase64String(Encoding.Unicode.GetBytes(psCommand));

            bool isUninstall = string.Equals(
                System.IO.Path.GetFileName(scriptPath),
                "uninstall.ps1",
                StringComparison.OrdinalIgnoreCase);
            string workDir = isUninstall ? System.IO.Path.GetTempPath() : repoRoot;
            if (string.IsNullOrEmpty(workDir) || !Directory.Exists(workDir))
            {
                workDir = System.IO.Path.GetTempPath();
            }

            try
            {
                ProcessStartInfo psi = new ProcessStartInfo();
                psi.FileName = ResolvePowerShellExePath();
                psi.Arguments = "-NoProfile -ExecutionPolicy Bypass -EncodedCommand " + encoded;
                psi.UseShellExecute = true;
                psi.Verb = "runas";
                psi.WorkingDirectory = workDir;

                using (Process proc = Process.Start(psi))
                {
                    if (proc == null)
                    {
                        res.ExitCode = -1;
                        res.ErrorMessage = "昇格プロセスを起動できませんでした。";
                        return res;
                    }
                    proc.WaitForExit();
                    res.ExitCode = proc.ExitCode;
                }

                StringBuilder logSb = new StringBuilder();
                if (File.Exists(tempLog))
                {
                    string tail = ReadTailTextShared(tempLog, 140);
                    if (tail.Length > 0) { logSb.AppendLine(tail); }
                }

                if (File.Exists(tempErr))
                {
                    string errText = ReadTailTextShared(tempErr, 40);
                    if (errText.Length > 0)
                    {
                        logSb.AppendLine(errText);
                        if (string.IsNullOrEmpty(res.ErrorMessage)) { res.ErrorMessage = errText.Trim(); }
                    }
                }

                res.CapturedLog = logSb.ToString().Trim();
                return res;
            }
            catch (Win32Exception wex)
            {
                if (wex.NativeErrorCode == 1223)
                {
                    res.ExitCode = 1223;
                    res.ErrorMessage = "管理者確認がキャンセルされました。";
                    return res;
                }
                res.ExitCode = -1;
                res.ErrorMessage = "管理者起動エラー: " + wex.Message;
                return res;
            }
            catch (Exception ex)
            {
                res.ExitCode = -1;
                res.ErrorMessage = "スクリプト実行エラー: " + ex.Message;
                return res;
            }
            finally
            {
                TryDeleteFile(tempLog);
                TryDeleteFile(tempErr);
            }
        }

        private static void TryDeleteFile(string path)
        {
            try { if (!string.IsNullOrEmpty(path) && File.Exists(path)) { File.Delete(path); } }
            catch (Exception) { }
        }

        private static string ReadTailTextShared(string path, int maxLines)
        {
            try
            {
                List<string> all = new List<string>();
                using (FileStream fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite))
                using (StreamReader sr = new StreamReader(fs, Encoding.UTF8, true))
                {
                    string line;
                    while ((line = sr.ReadLine()) != null) { all.Add(line); }
                }
                int start = Math.Max(0, all.Count - maxLines);
                StringBuilder sb = new StringBuilder();
                for (int i = start; i < all.Count; i++) { sb.AppendLine(all[i]); }
                return sb.ToString();
            }
            catch (Exception) { return string.Empty; }
        }

        public static string ExtractFirstErrorLine(string text)
        {
            if (string.IsNullOrEmpty(text)) { return "(詳細なし)"; }
            string[] lines = text.Replace("\r\n", "\n").Split('\n');
            string firstNonEmpty = string.Empty;
            for (int i = 0; i < lines.Length; i++)
            {
                string ln = lines[i].Trim();
                if (ln.Length == 0) { continue; }
                if (firstNonEmpty.Length == 0) { firstNonEmpty = ln; }
                if (ln.StartsWith("[ERR]", StringComparison.OrdinalIgnoreCase) ||
                    ln.StartsWith("[ERROR]", StringComparison.OrdinalIgnoreCase) ||
                    ln.StartsWith("[FAIL]", StringComparison.OrdinalIgnoreCase) ||
                    ln.StartsWith("[FAILED]", StringComparison.OrdinalIgnoreCase))
                {
                    return ln;
                }
            }
            return (firstNonEmpty.Length > 0) ? firstNonEmpty : "(詳細なし)";
        }

        public static string BuildTechnicalSummaryLine(DriverStatusSnapshot snap)
        {
            if (snap == null || !snap.CustomDriverResponding || snap.Tuning == null) { return "詳細ステータス: カスタムドライバ未接続"; }
            int batchReq = CustomPresetData.NormalizeBatchMultiplier(snap.Tuning.BatchMultiplier);
            int batchEff = (snap.Tuning.BatchMultiplierEff > 0)
                ? CustomPresetData.NormalizeBatchMultiplier(snap.Tuning.BatchMultiplierEff)
                : batchReq;
            string batchText = (batchEff != batchReq)
                ? string.Format(CultureInfo.InvariantCulture, "{0}x->{1}x", batchReq, batchEff)
                : string.Format(CultureInfo.InvariantCulture, "{0}x", batchReq);
            string schedSuffix = (IsAsioStreamRunning(snap) &&
                                  (string.Equals(snap.LiveAsioScheduler, "NO-MMCSS", StringComparison.OrdinalIgnoreCase) ||
                                   string.Equals(snap.LiveAsioScheduler, "MMCSS", StringComparison.OrdinalIgnoreCase)))
                ? (" | Sched=" + snap.LiveAsioScheduler)
                : string.Empty;
            return string.Format(
                CultureInfo.InvariantCulture,
                "ZC={0} | DMA={1} | SparseFB={2} | ChainedMDL={3} | PPM={4} | Preroll={5}ms | SIMD={6} | Batch={7} | Clamp={8} | XRUN(U:{9}/D:{10}/SF:{11}){12}",
                string.IsNullOrEmpty(snap.ZeroCopyRateText) ? "-" : snap.ZeroCopyRateText,
                string.IsNullOrEmpty(snap.DmaBelow4GbText) ? "-" : snap.DmaBelow4GbText,
                snap.Tuning.FbSparseStatus,
                snap.Tuning.ChainedMdlStatus,
                snap.Tuning.PpmCacheStatus,
                snap.Tuning.RateChangePrerollMs,
                snap.Tuning.SimdMode,
                batchText,
                snap.Tuning.ClampedFlags,
                snap.RingUnderrun,
                snap.DroppedPackets,
                snap.BadStartFrame,
                schedSuffix);
        }
    }

    // =========================================================================
    // Plain-Japanese Everyday Guide Catalog (15 Settings + Driver/Preset/Buffer)
    // =========================================================================
    internal static class GuideCatalog
    {
        public static readonly GuideEntry DefaultWelcome = new GuideEntry(
            "welcome",
            "はじめての方へ（かんたん3ステップ）",
            string.Empty,
            "迷ったら初期設定でOK",
            "① 左上の「Hybrid版（ASIO + WASAPI）」を選ぶと、音楽アプリもブラウザも全部鳴ります。\n② 左中の「極限静音（おすすめ）」を選ぶと、ノイズ最小の最適バランスになります。",
            "③ あとは普段どおり音楽を再生するだけ！各項目にマウスを合わせると、ここにやさしい説明が表示されます。",
            string.Empty);

        public static readonly List<GuideEntry> All15Settings = Build15Settings();
        public static readonly GuideEntry NoMmcssAdvanced = new GuideEntry(
            "no-mmcss",
            "隔離コア限定 NO-MMCSS",
            "オプトイン・上級者向",
            false,
            "既定OFF（上級者限定）",
            "ASIO再生中にWindows（MMCSS）が裏で毎秒約196回行う優先度切替を止め、専用隔離コア上で一定の最上位優先度のまま動かします。",
            "前提2条件を満たす上級環境ではCPU優先度揺らぎが0回/秒になります。単一コア固定アプリ（例: CPU2等に隔離している場合）はそのコアへ自動追従します。",
            "通常環境はOFFのまま安全です（同コアに他アプリやOS処理が混ざると音切れします）。前提未達やCPU0/1時は自動で標準MMCSSへ戻り、次回ASIO再生から反映されます（UAC不要）。");
        public static readonly GuideEntry CrystalLockAuto = new GuideEntry(
            "crystal-lock",
            "2段階アダプティブ水晶ロック",
            "Crystal Lock",
            true,
            "自動連動（おすすめ：ON）",
            "曲の頭は設定したIIR Shift Kで素早く追従し、約4秒後にクロックが安定すると自動でさらに2段階滑らか（例：k=6→8）にロックする自動機能です。",
            "曲頭の素早いロックと、再生中の揺らぎを極限まで抑えた静かなクロック追従を両立します。ズレが起きた瞬間に自動で通常追従へ戻す安全機能付きです。",
            "「FB Filter（クロック揺らぎ除去）=高精度」かつ「IIR Shift K=1以上」で自動ONになります（専用スイッチはありません）。PPM Cache=ONと併用すると最速でロックします。");
        public static readonly GuideEntry AsioBufferGuide = new GuideEntry(
            "asio-buffer",
            "URB同期バッファ",
            "ASIO バッファ",
            false,
            "おすすめ：自動・URB同期 / 自動・標準",
            "USBの送信リズムにピッタリ揃うバッファを、曲の周波数に合わせて自動で選びます。",
            "・自動・URB同期（推奨）：リズムのズレ（うなり）をゼロにし、応答と静けさを両立します。\n・自動・URB同期 長め：待機時間をさらに延ばした超静音版（曲送り反応はややゆったり）。\n※「ASIO Batch」と併用すると、うなりゼロとCPU休止の延長を両立できます。",
            "変更後は音楽アプリで一度停止して再生し直すと反映されます（他の選択肢は従来方式）。\n176.4kHzのURB同期（通常・長め共通）および352.8kHzの8ms転送時は、手動で「ASIO Batch=2x」（40ms=5×8ms）を併用すると完全同期になります。");
        public static readonly Dictionary<string, GuideEntry> ByKey = BuildMap();

        private static List<GuideEntry> Build15Settings()
        {
            List<GuideEntry> list = new List<GuideEntry>(15);
            list.Add(new GuideEntry(
                "zerocopy", "メモリ直結", "Zero-Copy DMA", true, "おすすめ：ON",
                "音楽データをパソコン内でコピーし直さず、メモリからUSBへ直接送り出します。",
                "CPUの無駄な作業と電気ノイズが減り、静けさや見通しが良くなります。OFFは従来方式との比較用です。",
                "普段はONのままで問題ありません。"));

            list.Add(new GuideEntry(
                "fb-align", "送受信統一", "FB Phase Align", true, "おすすめ：ON",
                "音を送るタイミングと、NU-DDCから速度情報を受け取るタイミングを1つに揃えます。",
                "パソコンへの割り込み回数がまとまり、動作が静かで安定します。",
                "「Sparse FB（省通信 62.5Hz）」を有効にするためにもONが必要です。"));

            list.Add(new GuideEntry(
                "fb-sparse", "省通信 62.5Hz", "Sparse FB", true, "おすすめ：ON",
                "NU-DDCからの速度確認の通信を「毎秒1,000回」から「毎秒62.5回」へ1/16に減らします。",
                "USBケーブル上を行き交う無駄な通信が減り、背景の静寂感（USBノイズ低減）に効果的です。",
                "「StartMode=厳密」かつ「FB Phase Align=ON」のときに動作します。"));

            list.Add(new GuideEntry(
                "chained-mdl", "途切れなし転送", "Chained MDL", true, "おすすめ：ON",
                "メモリの末尾から先頭へ折り返す瞬間も、コピーを挟まずそのまま連続でUSBへ送ります。",
                "わずかなコピー発生もなくなり、常に100%直結転送を維持できます。",
                "「Zero-Copy DMA=ON」で有効。非対応のUSB端子では自動で安全な標準方式になります。"));

            list.Add(new GuideEntry(
                "ppm-cache", "曲頭クロック記憶", "PPM Cache", true, "おすすめ：ON",
                "NU-DDC内部のクロックのわずかなクセ（速度差）を再生レートごとに覚えておきます。",
                "次の曲の頭や一時停止の再開直後から、待ち時間なく安定したクロックで鳴り始めます。",
                "音質・安定性ともにメリットしかないためONがおすすめです。"));

            list.Add(new GuideEntry(
                "fb-filter", "クロック揺らぎ除去", "FB Filter", true, "おすすめ：高精度",
                "NU-DDCから届く速度情報に含まれる細かなブレや異常値を取り除いて滑らかに整えます。",
                "「高精度」はクロック追従の揺らぎを抑えて音が安定します。「標準」はシンプルな従来方式です。",
                "「高精度」かつ「IIR Shift K=1以上」のとき、Crystal Lock（2段階アダプティブ水晶ロック）が自動でONになります。"));

            list.Add(new GuideEntry(
                "pacing", "サンプル配分方式", "Pacing", true, "おすすめ：高精度 / 集中配分 (Blk16)",
                "USBへ送る音の粒（サンプル）の配り方を選びます（どの方式も音データは100%完全一致です）。",
                "・高精度 (推奨)：低域〜超低域の変動まで最小に保つ、もっとも素直な標準ベスト。\n・集中配分 (Blk16)：44.1kHz系で聞こえる帯域の細かな変動を、16ms周期の一定リズムへまとめます。\n・標準 (従来)：従来のシンプルな方式との比較用です。",
                "「集中配分 (Blk16)」は16ms転送時（192kHz以下）に有効です（352.8/384kHzは自動で「高精度」）。\n再生中に1クリックで聴き比べできます。"));

            list.Add(new GuideEntry(
                "start", "送信タイミング", "StartMode", true, "おすすめ：厳密",
                "USBへ音を送り出す時刻を「厳密にフレーム指定」するか「おまかせ（自動）」にするかを選びます。",
                "「厳密」は送信間隔が整い、Sparse FB（省通信 62.5Hz）も有効になります。「自動」は互換性重視の従来動作です。",
                string.Empty));

            list.Add(new GuideEntry(
                "urb", "USB転送間隔", "URB Length", true, "おすすめ：16 ms",
                "1回にまとめてUSBへ送る音の長さです。長くするほどパソコンが仕事をする回数が減ります。",
                "16ms（毎秒62.5回・送受信1:1同期）や8ms（毎秒125回）は静粛性重視、1〜2msは動画や操作の遅れを抑えたいとき向けです。",
                "352.8/384kHz再生時は最大8ms×同時3本（4ms以下指定時は最大4本・FB 16ms分離）、WASAPI共有モードでは音切れ防止のため自動で安全な値（例: 2ms）に調整されます。"));

            list.Add(new GuideEntry(
                "queue", "同時転送本数", "URB Queue", true, "おすすめ：3",
                "USBへあらかじめ並べておく「予約便」の本数です。",
                "少なすぎるとパソコンが重いときに音切れしやすく、多すぎると反応が少し遅れます。通常は「3」が最適です。",
                "352.8/384kHz再生時は、8ms転送時に最大3本（4ms以下指定時は最大4本・FB 16ms分離）へ自動調整されます。"));

            list.Add(new GuideEntry(
                "fb-urb", "速度確認間隔", "FB URB", true, "おすすめ：自動",
                "NU-DDCから「今の再生ペース」を受け取る間隔を選びます。",
                "間隔が長いほどパソコンへの割り込みが減って静かになります。「自動」なら384kHz以下で最適値16ms（62.5Hz）を選びます。",
                string.Empty));

            list.Add(new GuideEntry(
                "k", "速度追従滑らかさ", "IIR Shift K", true, "おすすめ：6",
                "クロック速度の微調整をどれくらいゆっくり滑らかに行うかの強さです（数字が大きいほど滑らか）。",
                "「6〜7」は細かな揺らぎを抑えた静かな追従、「0〜3」は変化に素早く反応します。普段は「6」がバランス最良です。",
                "「FB Filter=高精度」かつ「1以上」のとき、約4秒後に自動で+2段階深いCrystal Lock（例：6→8、352.8/384kHzは上限6）へ移行します。"));

            list.Add(new GuideEntry(
                "simd", "ASIO変換命令", "ASIO SIMD", true, "おすすめ：SSE2-NT / 0-SIMD-NT",
                "ASIOで受け取った音をNU-DDC向けに並べ替えるCPUの処理方式です（どれも音データは100%完全一致です）。",
                "・SSE2-NT (推奨・直書)：4音ずつ最短時間で終え、メモリへ直接書き込んでCPU間のやり取りをなくす標準方式。\n・0-SIMD-NT / 0-SIMD (純整数)：専用回路を休ませ整数処理だけで電力変動を抑える方式（-NTはメモリ直書）。\n・SSE2 (通常)：キャッシュ経由で4音ずつ処理する従来方式。",
                "ASIO再生時のみ有効です（WASAPIは常にシンプルな純整数方式）。AVX2は一番大きな回路を使う比較用です。\n再生中に1クリックで聴き比べできます。"));

            list.Add(new GuideEntry(
                "batch", "まとめ補充", "ASIO Batch", true, "おすすめ：1x（鑑賞は2x〜4xも可）",
                "CPUを起こす回数を1/2〜1/8に減らします（音データは100%完全一致です）。\nノイズの居場所を「耳に聞こえる帯域」から「耳に聞こえない超低域」へ引っ越しさせるイメージです。",
                "・1x（標準）：超低域のノイズまで最小に保つ基本設定。シーク反応も最速です。\n・2x〜4x（音楽鑑賞）：聞こえる帯域の静けさと超低域のバランスが良好です。\n・8x（上級・比較用）：CPUを最も長く休ませますが、操作の反応はゆったりになります。",
                "2x〜8xは音楽再生アプリ専用です（高すぎる倍率は自動で安全調整されます）。\n176.4kHzのURB同期（通常・長め共通）および352.8kHzの8ms転送時は、手動で「2x」（40ms=5×8ms）にするとリズムが完全一致します。"));

            list.Add(new GuideEntry(
                "preroll", "レート切替無音", "Rate Preroll", true, "おすすめ：40 ms",
                "44.1kHzから96kHzなど曲の周波数（サンプルレート）が変わる瞬間だけ、先頭にわずかな無音を入れます。",
                "DACの切り替え時に出やすい「プチッ」というポップ音を防ぎます。同じ周波数の曲どうしでは無音は入りません。",
                "曲頭が気になる場合や検証時は「0 ms (なし)」にも変更できます。"));

            return list;
        }

        private static Dictionary<string, GuideEntry> BuildMap()
        {
            Dictionary<string, GuideEntry> map = new Dictionary<string, GuideEntry>(StringComparer.OrdinalIgnoreCase);
            map[DefaultWelcome.Key] = DefaultWelcome;
            for (int i = 0; i < All15Settings.Count; i++)
            {
                map[All15Settings[i].Key] = All15Settings[i];
            }
            map[NoMmcssAdvanced.Key] = NoMmcssAdvanced;
            map[CrystalLockAuto.Key] = CrystalLockAuto;

            map["driver-hybrid"] = new GuideEntry(
                "driver-hybrid", "Hybrid版（WASAPI + ASIO）", "おすすめ・全アプリ対応", "非公式・GPLv3",
                "低遅延なASIO再生と、Windows標準の音（YouTube・Spotify・ブラウザ等）の両方を使える万能モードです。",
                "初回導入時は自動で公開テスト証明書を登録し、ドライバを適用します（テスト署名モード必須）。既存ドライバの退避コピーは行いません。",
                "ASIO is a registered trademark of Steinberg Media Technologies GmbH. 本品は非公式ドライバであり無保証です。");

            map["driver-asio"] = new GuideEntry(
                "driver-asio", "Direct版（WASAPIなし）", "WASAPI子デバイスなし", "ASIO特化・最軽量",
                "Windowsのシステム音（WASAPI）を完全に切り離し、ASIO対応プレーヤー専用に特化します。",
                "Windows音声サービスを介さない最小構成で、純度を重視したい方向けです。",
                "ブラウザやSpotifyなどWASAPIを使うアプリからは音が出なくなります。");

            map["driver-uninstall"] = new GuideEntry(
                "driver-uninstall", "アンインストール（元に戻す）", "標準 / 元のドライバへ自動復帰", "完全削除対応",
                "非公式カスタムドライバ・COM登録・テスト証明書を削除します。Windowsの既存ドライバには触れないため、元の環境またはWindows標準ドライバへ自動で戻ります。",
                "元の環境へ綺麗に戻したいときにいつでも実行できます。",
                "テスト署名モード自体をOFFにしたい場合は、アンインストール後に管理者コマンドで bcdedit /set testsigning off を実行し再起動してください。");

            map["preset-ultra-quiet"] = new GuideEntry(
                "preset-ultra-quiet", "音質モード：極限静音", "ultra-quiet", "おすすめ・最静粛",
                "USB転送間隔16ms（352.8/384kHz時は8ms×3本）・メモリ直結・省通信フィードバック・高精度フィルタ・SSE2-NTなど最静粛の最適設定を一括適用します。",
                "パソコンの割り込み回数（毎秒62.5回・送受信1:1同期）と電力変動を極限まで減らし、背景の静けさと見通しの良さを最優先にします。",
                "変更した設定はドライバ内に自動保存され、PC再起動後も自動で復元されます。");

            map["preset-balanced"] = new GuideEntry(
                "preset-balanced", "音質モード：バランス", "balanced", "静音と応答の両立",
                "USB転送間隔を4ms、速度追従をやや軽快（K=5）にしたバランス重視の設定を一括適用します。",
                "静粛性を保ちながら、曲送りやシーク操作のレスポンスも軽快にしたいときにおすすめです。",
                "再生を止めずにそのまま切り替えできます。");

            map["preset-low-latency"] = new GuideEntry(
                "preset-low-latency", "音質モード：低遅延", "low-latency", "反応スピード重視",
                "USB転送間隔1ms・同時転送2本・レート切替無音0msの最短遅延設定を一括適用します。",
                "動画視聴のリップシンクや、リアルタイムな操作応答を最優先したいときに適しています。",
                "割り込み回数が増えるため、重い作業中は音切れに注意してください。");

            map["preset-compat"] = new GuideEntry(
                "preset-compat", "音質モード：互換・比較用", "compat", "標準挙動との比較用",
                "メモリ直結OFF・省通信OFF・標準フィルタ・フル計測（TelemetryMode=1）など、一般的な標準ドライバに近い動作条件を一括適用します。",
                "「極限静音」と切り替えながら、各最適化の違いを手軽に聴き比べできます。",
                "比較互換のため計測（TelemetryMode=1）が有効になります。「極限静音」等へ戻すと自動で静音（OFF）に復帰します。");

            map["preset-custom"] = new GuideEntry(
                "preset-custom", "音質モード：カスタム（マイ設定）", "Custom Preset", "いつでも1クリック呼出",
                "右上の「現在設定をカスタム保存」で登録したお好みの全15項目設定（ASIO Batch含む・＋ASIOバッファ設定）を再生中のまま一括適用します。",
                "設定はパソコン（HKCU）に永続保存され、再起動後も呼び出せます（UAC不要）。",
                "未保存の状態で手動変更したまま別の音質モードを押すと、元の手動設定を自動でここに保護保存します。");

            map["preset-custom-save"] = new GuideEntry(
                "preset-custom-save", "現在設定をカスタム保存", "Save Custom Preset", "永続保存・UAC不要",
                "現在ドライバに反映されている右側の全15項目とASIOバッファ設定を「カスタム（マイ設定）」としてパソコンに保存します。",
                "お気に入りの組み合わせを登録しておけば、他のモードを試した後も1クリックで元のカスタム設定へ戻せます。",
                "すでに保存済みのカスタム設定がある場合、このボタンを押したときだけ上書き更新されます。");

            map[AsioBufferGuide.Key] = AsioBufferGuide;

            return map;
        }
    }

    // =========================================================================
    // Clean RME / XMOS Light-Theme Palette & Native WPF ResourceDictionary
    // =========================================================================
    internal static class UiTheme
    {
        public static readonly FontFamily UiFont = new FontFamily("Yu Gothic UI, Meiryo UI, Segoe UI");
        public static readonly FontFamily MonoFont = new FontFamily("Consolas, MS Gothic, Courier New");

        public static readonly SolidColorBrush CanvasBg = Freeze(0xF3, 0xF5, 0xF8);
        public static readonly SolidColorBrush CardBg = Freeze(0xFF, 0xFF, 0xFF);
        public static readonly SolidColorBrush CardBorder = Freeze(0xD6, 0xDC, 0xE5);
        public static readonly SolidColorBrush Hairline = Freeze(0xE5, 0xE9, 0xF0);
        public static readonly SolidColorBrush StatusBarBg = Freeze(0xE8, 0xEC, 0xF2);

        public static readonly SolidColorBrush TextPrimary = Freeze(0x11, 0x18, 0x27);
        public static readonly SolidColorBrush TextSecondary = Freeze(0x4B, 0x55, 0x63);
        public static readonly SolidColorBrush TextMuted = Freeze(0x6B, 0x72, 0x80);
        public static readonly SolidColorBrush TitleDark = Freeze(0x0F, 0x17, 0x2A);
        public static readonly SolidColorBrush TitleNavy = Freeze(0x1E, 0x3A, 0x5F);
        public static readonly SolidColorBrush LabelJaText = Freeze(0x33, 0x41, 0x55);

        public static readonly SolidColorBrush AccentBlue = Freeze(0x00, 0x67, 0xC0);
        public static readonly SolidColorBrush AccentBlueDark = Freeze(0x00, 0x54, 0x9E);
        public static readonly SolidColorBrush AccentSoftBg = Freeze(0xEF, 0xF6, 0xFF);
        public static readonly SolidColorBrush AccentSoftBorder = Freeze(0x93, 0xC5, 0xFD);
        public static readonly SolidColorBrush RowHoverBg = Freeze(0xF0, 0xF7, 0xFF);
        public static readonly SolidColorBrush RowHoverBorder = Freeze(0xBF, 0xDB, 0xFE);

        public static readonly SolidColorBrush GuideBg = Freeze(0xF8, 0xFB, 0xFF);
        public static readonly SolidColorBrush GuideBorder = RowHoverBorder;

        public static readonly SolidColorBrush GreenText = Freeze(0x15, 0x80, 0x3D);
        public static readonly SolidColorBrush GreenBg = Freeze(0xDC, 0xFC, 0xE7);
        public static readonly SolidColorBrush GreenBorder = Freeze(0x86, 0xEF, 0xAC);

        public static readonly SolidColorBrush AmberText = Freeze(0xB4, 0x53, 0x09);
        public static readonly SolidColorBrush AmberBg = Freeze(0xFE, 0xF3, 0xC7);
        public static readonly SolidColorBrush AmberBorder = Freeze(0xFC, 0xD3, 0x4D);
        public static readonly SolidColorBrush AmberActiveBorder = Freeze(0xD9, 0x77, 0x06);

        public static readonly SolidColorBrush RedText = Freeze(0xB9, 0x1C, 0x1C);
        public static readonly SolidColorBrush RedBg = Freeze(0xFE, 0xE2, 0xE2);
        public static readonly SolidColorBrush RedBorder = Freeze(0xFC, 0xA5, 0xA5);

        public static readonly SolidColorBrush NeutralPillText = Freeze(0x37, 0x41, 0x51);
        public static readonly SolidColorBrush NeutralPillBg = Freeze(0xF3, 0xF4, 0xF6);
        public static readonly SolidColorBrush NeutralPillBorder = Freeze(0xD1, 0xD5, 0xDB);

        public static readonly SolidColorBrush SegTrackBg = Freeze(0xF1, 0xF5, 0xF9);
        public static readonly SolidColorBrush SegTrackBorder = Freeze(0xCB, 0xD5, 0xE1);
        public static readonly SolidColorBrush SegOffActiveBg = Freeze(0x64, 0x74, 0x8B);
        public static readonly SolidColorBrush SegHoverBg = Freeze(0xE2, 0xE8, 0xF0);

        public static readonly SolidColorBrush White = CardBg;
        public static readonly SolidColorBrush Transparent = Brushes.Transparent;

        public static readonly Thickness Thickness0 = new Thickness(0);
        public static readonly Thickness Thickness1 = new Thickness(1);
        public static readonly Thickness Thickness2 = new Thickness(2);

        private static ResourceDictionary _sharedDict;

        private static SolidColorBrush Freeze(byte r, byte g, byte b)
        {
            SolidColorBrush brush = new SolidColorBrush(Color.FromRgb(r, g, b));
            brush.Freeze();
            return brush;
        }

        public static ResourceDictionary GetSharedResources()
        {
            if (_sharedDict != null) { return _sharedDict; }
            const string xaml =
@"<ResourceDictionary xmlns=""http://schemas.microsoft.com/winfx/2006/xaml/presentation""
                      xmlns:x=""http://schemas.microsoft.com/winfx/2006/xaml"">

  <Style x:Key=""LightButtonStyle"" TargetType=""Button"">
    <Setter Property=""Background"" Value=""#FFFFFF""/>
    <Setter Property=""Foreground"" Value=""#111827""/>
    <Setter Property=""BorderBrush"" Value=""#CBD5E1""/>
    <Setter Property=""BorderThickness"" Value=""1""/>
    <Setter Property=""Padding"" Value=""11,4""/>
    <Setter Property=""FontSize"" Value=""12""/>
    <Setter Property=""FontWeight"" Value=""SemiBold""/>
    <Setter Property=""Cursor"" Value=""Hand""/>
    <Setter Property=""SnapsToDevicePixels"" Value=""True""/>
    <Setter Property=""Template"">
      <Setter.Value>
        <ControlTemplate TargetType=""Button"">
          <Border x:Name=""bd"" Background=""{TemplateBinding Background}""
                  BorderBrush=""{TemplateBinding BorderBrush}""
                  BorderThickness=""{TemplateBinding BorderThickness}""
                  CornerRadius=""5"" Padding=""{TemplateBinding Padding}"">
            <ContentPresenter HorizontalAlignment=""Center"" VerticalAlignment=""Center"" RecognizesAccessKey=""True""/>
          </Border>
          <ControlTemplate.Triggers>
            <Trigger Property=""IsMouseOver"" Value=""True"">
              <Setter TargetName=""bd"" Property=""Background"" Value=""#F1F5F9""/>
              <Setter TargetName=""bd"" Property=""BorderBrush"" Value=""#94A3B8""/>
            </Trigger>
            <Trigger Property=""IsPressed"" Value=""True"">
              <Setter TargetName=""bd"" Property=""Background"" Value=""#E2E8F0""/>
              <Setter TargetName=""bd"" Property=""BorderBrush"" Value=""#64748B""/>
            </Trigger>
            <Trigger Property=""IsEnabled"" Value=""False"">
              <Setter TargetName=""bd"" Property=""Background"" Value=""#F8FAFC""/>
              <Setter TargetName=""bd"" Property=""BorderBrush"" Value=""#E2E8F0""/>
              <Setter Property=""Foreground"" Value=""#9CA3AF""/>
            </Trigger>
          </ControlTemplate.Triggers>
        </ControlTemplate>
      </Setter.Value>
    </Setter>
  </Style>

  <Style x:Key=""PrimaryButtonStyle"" TargetType=""Button"">
    <Setter Property=""Background"" Value=""#0067C0""/>
    <Setter Property=""Foreground"" Value=""#FFFFFF""/>
    <Setter Property=""BorderBrush"" Value=""#005A9E""/>
    <Setter Property=""BorderThickness"" Value=""1""/>
    <Setter Property=""Padding"" Value=""12,4""/>
    <Setter Property=""FontSize"" Value=""12""/>
    <Setter Property=""FontWeight"" Value=""SemiBold""/>
    <Setter Property=""Cursor"" Value=""Hand""/>
    <Setter Property=""SnapsToDevicePixels"" Value=""True""/>
    <Setter Property=""Template"">
      <Setter.Value>
        <ControlTemplate TargetType=""Button"">
          <Border x:Name=""bd"" Background=""{TemplateBinding Background}""
                  BorderBrush=""{TemplateBinding BorderBrush}""
                  BorderThickness=""{TemplateBinding BorderThickness}""
                  CornerRadius=""5"" Padding=""{TemplateBinding Padding}"">
            <ContentPresenter HorizontalAlignment=""Center"" VerticalAlignment=""Center"" RecognizesAccessKey=""True""/>
          </Border>
          <ControlTemplate.Triggers>
            <Trigger Property=""IsMouseOver"" Value=""True"">
              <Setter TargetName=""bd"" Property=""Background"" Value=""#005A9E""/>
              <Setter TargetName=""bd"" Property=""BorderBrush"" Value=""#004B87""/>
            </Trigger>
            <Trigger Property=""IsPressed"" Value=""True"">
              <Setter TargetName=""bd"" Property=""Background"" Value=""#004C87""/>
            </Trigger>
            <Trigger Property=""IsEnabled"" Value=""False"">
              <Setter TargetName=""bd"" Property=""Background"" Value=""#93C5FD""/>
              <Setter TargetName=""bd"" Property=""BorderBrush"" Value=""#93C5FD""/>
              <Setter Property=""Foreground"" Value=""#EFF6FF""/>
            </Trigger>
          </ControlTemplate.Triggers>
        </ControlTemplate>
      </Setter.Value>
    </Setter>
  </Style>

  <Style x:Key=""LinkButtonStyle"" TargetType=""Button"">
    <Setter Property=""Background"" Value=""Transparent""/>
    <Setter Property=""Foreground"" Value=""#0067C0""/>
    <Setter Property=""BorderThickness"" Value=""0""/>
    <Setter Property=""Padding"" Value=""4,1""/>
    <Setter Property=""FontSize"" Value=""11.5""/>
    <Setter Property=""FontWeight"" Value=""SemiBold""/>
    <Setter Property=""Cursor"" Value=""Hand""/>
    <Setter Property=""Template"">
      <Setter.Value>
        <ControlTemplate TargetType=""Button"">
          <Border Background=""Transparent"" Padding=""{TemplateBinding Padding}"">
            <ContentPresenter HorizontalAlignment=""Center"" VerticalAlignment=""Center""/>
          </Border>
          <ControlTemplate.Triggers>
            <Trigger Property=""IsMouseOver"" Value=""True"">
              <Setter Property=""Foreground"" Value=""#004B87""/>
            </Trigger>
          </ControlTemplate.Triggers>
        </ControlTemplate>
      </Setter.Value>
    </Setter>
  </Style>

  <Style x:Key=""LightComboBoxItemStyle"" TargetType=""ComboBoxItem"">
    <Setter Property=""Padding"" Value=""9,5""/>
    <Setter Property=""FontSize"" Value=""12""/>
    <Setter Property=""Foreground"" Value=""#111827""/>
    <Setter Property=""Background"" Value=""Transparent""/>
    <Setter Property=""Template"">
      <Setter.Value>
        <ControlTemplate TargetType=""ComboBoxItem"">
          <Border x:Name=""bd"" Background=""{TemplateBinding Background}"" Padding=""{TemplateBinding Padding}"" CornerRadius=""3"" Margin=""2,1"">
            <ContentPresenter VerticalAlignment=""Center""/>
          </Border>
          <ControlTemplate.Triggers>
            <Trigger Property=""IsHighlighted"" Value=""True"">
              <Setter TargetName=""bd"" Property=""Background"" Value=""#EFF6FF""/>
              <Setter Property=""Foreground"" Value=""#005A9E""/>
            </Trigger>
            <Trigger Property=""IsSelected"" Value=""True"">
              <Setter TargetName=""bd"" Property=""Background"" Value=""#DBEAFE""/>
              <Setter Property=""Foreground"" Value=""#004B87""/>
              <Setter Property=""FontWeight"" Value=""SemiBold""/>
            </Trigger>
          </ControlTemplate.Triggers>
        </ControlTemplate>
      </Setter.Value>
    </Setter>
  </Style>

  <Style x:Key=""LightComboBoxStyle"" TargetType=""ComboBox"">
    <Setter Property=""Background"" Value=""#FFFFFF""/>
    <Setter Property=""Foreground"" Value=""#111827""/>
    <Setter Property=""BorderBrush"" Value=""#CBD5E1""/>
    <Setter Property=""BorderThickness"" Value=""1""/>
    <Setter Property=""Height"" Value=""28""/>
    <Setter Property=""FontSize"" Value=""12""/>
    <Setter Property=""Cursor"" Value=""Hand""/>
    <Setter Property=""SnapsToDevicePixels"" Value=""True""/>
    <Setter Property=""ItemContainerStyle"" Value=""{StaticResource LightComboBoxItemStyle}""/>
    <Setter Property=""Template"">
      <Setter.Value>
        <ControlTemplate TargetType=""ComboBox"">
          <Grid>
            <ToggleButton x:Name=""ToggleBtn"" Focusable=""False"" ClickMode=""Press""
                          IsChecked=""{Binding IsDropDownOpen, Mode=TwoWay, RelativeSource={RelativeSource TemplatedParent}}"">
              <ToggleButton.Template>
                <ControlTemplate TargetType=""ToggleButton"">
                  <Border x:Name=""bd"" Background=""#FFFFFF"" BorderBrush=""#CBD5E1"" BorderThickness=""1"" CornerRadius=""4"">
                    <Grid>
                      <Grid.ColumnDefinitions>
                        <ColumnDefinition Width=""*""/>
                        <ColumnDefinition Width=""20""/>
                      </Grid.ColumnDefinitions>
                      <Path x:Name=""arrow"" Grid.Column=""1"" Data=""M 0 0 L 4 4 L 8 0"" Stroke=""#4B5563"" StrokeThickness=""1.5""
                            StrokeStartLineCap=""Round"" StrokeEndLineCap=""Round"" StrokeLineJoin=""Round""
                            HorizontalAlignment=""Center"" VerticalAlignment=""Center""/>
                    </Grid>
                  </Border>
                  <ControlTemplate.Triggers>
                    <Trigger Property=""IsMouseOver"" Value=""True"">
                      <Setter TargetName=""bd"" Property=""BorderBrush"" Value=""#0067C0""/>
                      <Setter TargetName=""bd"" Property=""Background"" Value=""#FAFCFF""/>
                      <Setter TargetName=""arrow"" Property=""Stroke"" Value=""#0067C0""/>
                    </Trigger>
                    <Trigger Property=""IsChecked"" Value=""True"">
                      <Setter TargetName=""bd"" Property=""BorderBrush"" Value=""#0067C0""/>
                    </Trigger>
                    <Trigger Property=""IsEnabled"" Value=""False"">
                      <Setter TargetName=""bd"" Property=""Background"" Value=""#F3F4F6""/>
                      <Setter TargetName=""bd"" Property=""BorderBrush"" Value=""#E5E7EB""/>
                      <Setter TargetName=""arrow"" Property=""Stroke"" Value=""#9CA3AF""/>
                    </Trigger>
                  </ControlTemplate.Triggers>
                </ControlTemplate>
              </ToggleButton.Template>
            </ToggleButton>
            <TextBlock x:Name=""ContentSite"" IsHitTestVisible=""False""
                       Text=""{Binding SelectedItem, RelativeSource={RelativeSource TemplatedParent}}""
                       Foreground=""{TemplateBinding Foreground}""
                       TextTrimming=""CharacterEllipsis"" TextWrapping=""NoWrap""
                       Margin=""7,0,20,0"" VerticalAlignment=""Center"" HorizontalAlignment=""Stretch""/>
            <Popup x:Name=""Popup"" Placement=""Bottom"" IsOpen=""{TemplateBinding IsDropDownOpen}""
                   AllowsTransparency=""True"" Focusable=""False"" PopupAnimation=""Fade"">
              <Border x:Name=""DropDownBorder"" MinWidth=""{TemplateBinding ActualWidth}"" MaxHeight=""260""
                      Background=""#FFFFFF"" BorderBrush=""#CBD5E1"" BorderThickness=""1"" CornerRadius=""5"" Margin=""0,2,0,0"" Padding=""2"">
                <ScrollViewer VerticalScrollBarVisibility=""Auto"" SnapsToDevicePixels=""True"">
                  <StackPanel IsItemsHost=""True"" KeyboardNavigation.DirectionalNavigation=""Contained""/>
                </ScrollViewer>
              </Border>
            </Popup>
          </Grid>
          <ControlTemplate.Triggers>
            <Trigger Property=""IsEnabled"" Value=""False"">
              <Setter Property=""Foreground"" Value=""#9CA3AF""/>
            </Trigger>
          </ControlTemplate.Triggers>
        </ControlTemplate>
      </Setter.Value>
    </Setter>
  </Style>

  <Style x:Key=""LightCheckBoxStyle"" TargetType=""CheckBox"">
    <Setter Property=""Foreground"" Value=""#374151""/>
    <Setter Property=""FontSize"" Value=""11.5""/>
    <Setter Property=""Cursor"" Value=""Hand""/>
    <Setter Property=""VerticalContentAlignment"" Value=""Center""/>
    <Setter Property=""Template"">
      <Setter.Value>
        <ControlTemplate TargetType=""CheckBox"">
          <StackPanel Orientation=""Horizontal"" VerticalAlignment=""Center"">
            <Border x:Name=""box"" Width=""16"" Height=""16"" CornerRadius=""3"" Background=""#FFFFFF""
                    BorderBrush=""#94A3B8"" BorderThickness=""1.2"" VerticalAlignment=""Center"" Margin=""0,0,7,0"">
              <Path x:Name=""chk"" Data=""M 3 8 L 6.5 11.5 L 13 4.5"" Stroke=""#FFFFFF"" StrokeThickness=""2""
                    StrokeStartLineCap=""Round"" StrokeEndLineCap=""Round"" StrokeLineJoin=""Round"" Visibility=""Collapsed""/>
            </Border>
            <ContentPresenter VerticalAlignment=""Center""/>
          </StackPanel>
          <ControlTemplate.Triggers>
            <Trigger Property=""IsChecked"" Value=""True"">
              <Setter TargetName=""box"" Property=""Background"" Value=""#0067C0""/>
              <Setter TargetName=""box"" Property=""BorderBrush"" Value=""#0067C0""/>
              <Setter TargetName=""chk"" Property=""Visibility"" Value=""Visible""/>
            </Trigger>
            <Trigger Property=""IsMouseOver"" Value=""True"">
              <Setter TargetName=""box"" Property=""BorderBrush"" Value=""#0067C0""/>
            </Trigger>
            <Trigger Property=""IsEnabled"" Value=""False"">
              <Setter TargetName=""box"" Property=""Background"" Value=""#F1F5F9""/>
              <Setter TargetName=""box"" Property=""BorderBrush"" Value=""#CBD5E1""/>
              <Setter Property=""Foreground"" Value=""#9CA3AF""/>
            </Trigger>
          </ControlTemplate.Triggers>
        </ControlTemplate>
      </Setter.Value>
    </Setter>
  </Style>

</ResourceDictionary>";
            _sharedDict = (ResourceDictionary)XamlReader.Parse(xaml);
            return _sharedDict;
        }

        public static void ComputeClampedWindowMetrics(
            Rect workArea,
            double prefWidth,
            double prefHeight,
            double minWidth,
            double minHeight,
            out double outWidth,
            out double outHeight,
            out double outMinWidth,
            out double outMinHeight)
        {
            outWidth = prefWidth;
            outHeight = prefHeight;
            outMinWidth = minWidth;
            outMinHeight = minHeight;
            if (workArea.Width > 0.0 && workArea.Height > 0.0)
            {
                double maxW = Math.Max(480.0, workArea.Width - 16.0);
                double maxH = Math.Max(360.0, workArea.Height - 16.0);
                outMinWidth = Math.Min(minWidth, maxW);
                outMinHeight = Math.Min(minHeight, maxH);
                outWidth = Math.Min(prefWidth, maxW);
                outHeight = Math.Min(prefHeight, maxH);
            }
        }

        public static void ApplyWindowDefaults(Window w, string title, double width, double height, double minWidth, double minHeight)
        {
            double clampedW, clampedH, clampedMinW, clampedMinH;
            ComputeClampedWindowMetrics(
                SystemParameters.WorkArea,
                width, height, minWidth, minHeight,
                out clampedW, out clampedH, out clampedMinW, out clampedMinH);

            w.Title = title;
            w.Width = clampedW;
            w.Height = clampedH;
            w.MinWidth = clampedMinW;
            w.MinHeight = clampedMinH;
            w.Background = CanvasBg;
            w.Foreground = TextPrimary;
            w.FontFamily = UiFont;
            w.FontSize = 12;
            w.UseLayoutRounding = true;
            w.SnapsToDevicePixels = true;
            TextOptions.SetTextFormattingMode(w, TextFormattingMode.Display);
            TextOptions.SetTextRenderingMode(w, TextRenderingMode.ClearType);
        }

        public static void ApplyElementDefaults(FrameworkElement fe)
        {
            fe.UseLayoutRounding = true;
            fe.SnapsToDevicePixels = true;
            TextOptions.SetTextFormattingMode(fe, TextFormattingMode.Display);
            TextOptions.SetTextRenderingMode(fe, TextRenderingMode.ClearType);
            TextElement.SetFontFamily(fe, UiFont);
            TextElement.SetFontSize(fe, 12);
            TextElement.SetForeground(fe, TextPrimary);
            ResourceDictionary shared = GetSharedResources();
            if (!fe.Resources.MergedDictionaries.Contains(shared))
            {
                fe.Resources.MergedDictionaries.Add(shared);
            }
        }

        public static Border CreateCard(Thickness padding)
        {
            Border b = new Border();
            b.Background = CardBg;
            b.BorderBrush = CardBorder;
            b.BorderThickness = Thickness1;
            b.CornerRadius = new CornerRadius(6);
            b.Padding = padding;
            b.SnapsToDevicePixels = true;
            return b;
        }

        public static Border CreatePill(out TextBlock textBlock, string text, SolidColorBrush fg, SolidColorBrush bg, SolidColorBrush border, double fontSize)
        {
            textBlock = new TextBlock();
            textBlock.Text = text;
            textBlock.FontSize = fontSize;
            textBlock.FontWeight = FontWeights.SemiBold;
            textBlock.Foreground = fg;
            textBlock.VerticalAlignment = VerticalAlignment.Center;

            Border b = new Border();
            b.Background = bg;
            b.BorderBrush = border;
            b.BorderThickness = Thickness1;
            b.CornerRadius = new CornerRadius(11);
            b.Padding = new Thickness(9, 2.5, 9, 2.5);
            b.VerticalAlignment = VerticalAlignment.Center;
            b.SnapsToDevicePixels = true;
            b.Child = textBlock;
            return b;
        }

        public static void SetPillVisual(Border pill, TextBlock textBlock, string text, SolidColorBrush fg, SolidColorBrush bg, SolidColorBrush border)
        {
            if (textBlock != null)
            {
                string nextText = text ?? string.Empty;
                if (!string.Equals(textBlock.Text, nextText, StringComparison.Ordinal)) { textBlock.Text = nextText; }
                if (!ReferenceEquals(textBlock.Foreground, fg)) { textBlock.Foreground = fg; }
            }
            if (pill != null)
            {
                if (!ReferenceEquals(pill.Background, bg)) { pill.Background = bg; }
                if (!ReferenceEquals(pill.BorderBrush, border)) { pill.BorderBrush = border; }
            }
        }

        public static Button CreateStyledButton(string text, string styleKey, double height)
        {
            Button btn = new Button();
            btn.Content = text;
            btn.Style = (Style)GetSharedResources()[styleKey];
            if (height > 0) { btn.Height = height; }
            return btn;
        }

        public static ComboBox CreateLightCombo(ComboItem[] items, int defaultIndex)
        {
            ComboBox cb = new ComboBox();
            cb.Style = (Style)GetSharedResources()["LightComboBoxStyle"];
            if (items != null)
            {
                for (int i = 0; i < items.Length; i++) { cb.Items.Add(items[i]); }
            }
            if (defaultIndex >= 0 && defaultIndex < cb.Items.Count) { cb.SelectedIndex = defaultIndex; }
            return cb;
        }
    }

    // =========================================================================
    // Custom Light Controls: SegmentedToggle, SelectableCard, SettingRow
    // =========================================================================
    internal sealed class SegmentedToggle : Border
    {
        public readonly string CliFlag;
        public readonly string ValueA;
        public readonly string ValueB;
        private readonly Border _segA;
        private readonly Border _segB;
        private readonly TextBlock _txtA;
        private readonly TextBlock _txtB;
        private bool _isA = true;
        private bool _enabledVisual = true;
        private bool _hoverA;
        private bool _hoverB;
        private bool _focused;
        private int _visualState = -1;

        public event Action<SegmentedToggle, string> ValueChanged;

        public SegmentedToggle(string cliFlag, string labelA, string valueA, string labelB, string valueB)
        {
            CliFlag = cliFlag;
            ValueA = valueA;
            ValueB = valueB;

            Background = UiTheme.SegTrackBg;
            BorderBrush = UiTheme.SegTrackBorder;
            BorderThickness = UiTheme.Thickness1;
            CornerRadius = new CornerRadius(5);
            Padding = UiTheme.Thickness2;
            Height = 26;
            Width = 114;
            Focusable = true;
            FocusVisualStyle = null;
            SnapsToDevicePixels = true;

            Grid grid = new Grid();
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });

            _segA = CreateSegment(labelA, out _txtA);
            _segB = CreateSegment(labelB, out _txtB);
            Grid.SetColumn(_segA, 0);
            Grid.SetColumn(_segB, 1);

            _segA.MouseEnter += delegate { _hoverA = true; UpdateVisuals(); };
            _segA.MouseLeave += delegate { _hoverA = false; UpdateVisuals(); };
            _segA.MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs e)
            {
                e.Handled = true;
                if (!_enabledVisual) { return; }
                if (!_isA)
                {
                    _isA = true;
                    UpdateVisuals();
                    if (ValueChanged != null) { ValueChanged(this, ValueA); }
                }
            };

            _segB.MouseEnter += delegate { _hoverB = true; UpdateVisuals(); };
            _segB.MouseLeave += delegate { _hoverB = false; UpdateVisuals(); };
            _segB.MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs e)
            {
                e.Handled = true;
                if (!_enabledVisual) { return; }
                if (_isA)
                {
                    _isA = false;
                    UpdateVisuals();
                    if (ValueChanged != null) { ValueChanged(this, ValueB); }
                }
            };

            grid.Children.Add(_segA);
            grid.Children.Add(_segB);
            Child = grid;

            GotKeyboardFocus += delegate { if (!_focused) { _focused = true; UpdateVisuals(); } };
            LostKeyboardFocus += delegate { if (_focused) { _focused = false; UpdateVisuals(); } };
            KeyDown += delegate(object s, KeyEventArgs e)
            {
                if (HandleKeyAction(e.Key, e.IsRepeat))
                {
                    e.Handled = true;
                }
            };

            UpdateVisuals();
        }

        internal Brush BorderBrushForTest { get { return BorderBrush; } }

        internal void SetKeyboardFocusVisualForTest(bool focused)
        {
            if (_focused == focused) { return; }
            _focused = focused;
            UpdateVisuals();
        }

        internal bool HandleKeyAction(Key key)
        {
            return HandleKeyAction(key, false);
        }

        internal bool HandleKeyAction(Key key, bool isRepeat)
        {
            if (!_enabledVisual) { return false; }
            bool nextA;
            if (key == Key.Space || key == Key.Enter)
            {
                nextA = !_isA;
            }
            else if (key == Key.Left)
            {
                nextA = true;
            }
            else if (key == Key.Right)
            {
                nextA = false;
            }
            else
            {
                return false;
            }

            // Swallow auto-repeat activation keys so ScrollViewer does not scroll and
            // holding Space/Enter on synchronous toggles (e.g. NO-MMCSS) cannot bounce OFF->ON.
            if (isRepeat)
            {
                return true;
            }

            if (_isA != nextA)
            {
                _isA = nextA;
                UpdateVisuals();
                if (ValueChanged != null) { ValueChanged(this, _isA ? ValueA : ValueB); }
            }
            return true;
        }

        private static Border CreateSegment(string label, out TextBlock tb)
        {
            tb = new TextBlock();
            tb.Text = label;
            tb.FontSize = 11.5;
            tb.HorizontalAlignment = HorizontalAlignment.Center;
            tb.VerticalAlignment = VerticalAlignment.Center;

            Border b = new Border();
            b.CornerRadius = new CornerRadius(3.5);
            b.Cursor = Cursors.Hand;
            b.SnapsToDevicePixels = true;
            b.Child = tb;
            return b;
        }

        public void SetValueSilent(string val)
        {
            bool nextA = string.Equals(val, ValueA, StringComparison.OrdinalIgnoreCase);
            if (_isA == nextA) { return; }
            _isA = nextA;
            UpdateVisuals();
        }

        public bool IsValueA { get { return _isA; } }

        public void SetInteractiveEnabled(bool enabled)
        {
            if (_enabledVisual == enabled && IsEnabled == enabled) { return; }
            _enabledVisual = enabled;
            IsEnabled = enabled;
            if (!enabled)
            {
                _hoverA = false;
                _hoverB = false;
                _focused = false;
            }
            Cursor = enabled ? Cursors.Hand : Cursors.Arrow;
            _segA.Cursor = Cursor;
            _segB.Cursor = Cursor;
            UpdateVisuals();
        }

        private void UpdateVisuals()
        {
            int nextState = (_enabledVisual ? 1 : 0) | (_isA ? 2 : 0) | (_hoverA ? 4 : 0) | (_hoverB ? 8 : 0) | (_focused ? 16 : 0);
            if (nextState == _visualState) { return; }
            _visualState = nextState;

            if (!_enabledVisual)
            {
                Background = UiTheme.NeutralPillBg;
                BorderBrush = UiTheme.Hairline;
                _segA.Background = _isA ? UiTheme.NeutralPillBorder : UiTheme.Transparent;
                _txtA.Foreground = _isA ? UiTheme.TextSecondary : UiTheme.TextMuted;
                _txtA.FontWeight = _isA ? FontWeights.SemiBold : FontWeights.Normal;
                _segB.Background = !_isA ? UiTheme.NeutralPillBorder : UiTheme.Transparent;
                _txtB.Foreground = !_isA ? UiTheme.TextSecondary : UiTheme.TextMuted;
                _txtB.FontWeight = !_isA ? FontWeights.SemiBold : FontWeights.Normal;
                return;
            }

            Background = UiTheme.SegTrackBg;
            BorderBrush = _focused ? UiTheme.AccentBlue : UiTheme.SegTrackBorder;

            if (_isA)
            {
                _segA.Background = UiTheme.AccentBlue;
                _txtA.Foreground = UiTheme.White;
                _txtA.FontWeight = FontWeights.SemiBold;

                _segB.Background = _hoverB ? UiTheme.SegHoverBg : UiTheme.Transparent;
                _txtB.Foreground = UiTheme.TextSecondary;
                _txtB.FontWeight = FontWeights.Normal;
            }
            else
            {
                _segA.Background = _hoverA ? UiTheme.SegHoverBg : UiTheme.Transparent;
                _txtA.Foreground = UiTheme.TextSecondary;
                _txtA.FontWeight = FontWeights.Normal;

                _segB.Background = UiTheme.SegOffActiveBg;
                _txtB.Foreground = UiTheme.White;
                _txtB.FontWeight = FontWeights.SemiBold;
            }
        }
    }

    internal sealed class SelectableCard : Border
    {
        private readonly TextBlock _txtTitle;
        private readonly TextBlock _txtSub;
        private readonly Border _badge;
        private readonly TextBlock _txtBadge;
        private bool _active;
        private bool _warningActive;
        private bool _hovered;
        private bool _pressed;
        private bool _focused;
        private bool _interactive = true;
        private string _badgeText = string.Empty;
        private int _visualState = -1;

        public event Action<SelectableCard> Clicked;
        public object ActionTag;

        public SelectableCard(string title, string subtitle, bool compact)
            : this(title, subtitle, compact, false)
        {
        }

        public SelectableCard(string title, string subtitle, bool compact, bool badgeOnSubRow)
        {
            CornerRadius = new CornerRadius(6);
            BorderThickness = UiTheme.Thickness1;
            Padding = compact ? new Thickness(9, 5, 9, 5) : new Thickness(10, 6, 10, 6);
            Cursor = Cursors.Hand;
            SnapsToDevicePixels = true;
            Focusable = true;
            FocusVisualStyle = null;

            Grid g = new Grid();
            g.VerticalAlignment = VerticalAlignment.Center;
            g.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            g.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });

            _badge = UiTheme.CreatePill(out _txtBadge, "使用中", UiTheme.GreenText, UiTheme.GreenBg, UiTheme.GreenBorder, badgeOnSubRow ? 9.5 : 10.2);
            _badge.Padding = badgeOnSubRow ? new Thickness(5, 0.5, 5, 0.5) : new Thickness(6, 0.5, 6, 0.5);
            _badge.Margin = new Thickness(4, 0, 0, 0);
            _badge.Visibility = Visibility.Collapsed;

            _txtTitle = new TextBlock();
            _txtTitle.Text = title;
            _txtTitle.FontSize = compact ? 11.8 : 12.2;
            _txtTitle.FontWeight = FontWeights.SemiBold;
            _txtTitle.Foreground = UiTheme.TitleDark;
            _txtTitle.TextTrimming = TextTrimming.CharacterEllipsis;
            _txtTitle.VerticalAlignment = VerticalAlignment.Center;

            _txtSub = new TextBlock();
            _txtSub.Text = subtitle;
            _txtSub.FontSize = compact ? 10.5 : 11.0;
            _txtSub.Foreground = UiTheme.LabelJaText;
            _txtSub.TextTrimming = TextTrimming.CharacterEllipsis;
            _txtSub.VerticalAlignment = VerticalAlignment.Center;

            if (badgeOnSubRow)
            {
                Grid.SetRow(_txtTitle, 0);
                g.Children.Add(_txtTitle);

                DockPanel subRow = new DockPanel { LastChildFill = true, Margin = new Thickness(0, 1.5, 0, 0) };
                DockPanel.SetDock(_badge, Dock.Right);
                subRow.Children.Add(_badge);
                subRow.Children.Add(_txtSub);
                Grid.SetRow(subRow, 1);
                g.Children.Add(subRow);
            }
            else
            {
                DockPanel topRow = new DockPanel { LastChildFill = true };
                DockPanel.SetDock(_badge, Dock.Right);
                topRow.Children.Add(_badge);
                topRow.Children.Add(_txtTitle);
                Grid.SetRow(topRow, 0);
                g.Children.Add(topRow);

                _txtSub.Margin = new Thickness(0, 1.5, 0, 0);
                Grid.SetRow(_txtSub, 1);
                g.Children.Add(_txtSub);
            }

            Child = g;

            MouseEnter += delegate { _hovered = true; UpdateVisuals(); };
            MouseLeave += delegate { _hovered = false; if (!IsMouseCaptured) { _pressed = false; } UpdateVisuals(); };
            MouseLeftButtonDown += delegate(object s, MouseButtonEventArgs e)
            {
                if (_interactive)
                {
                    _pressed = true;
                    e.Handled = true;
                    CaptureMouse();
                }
            };
            MouseLeftButtonUp += delegate(object s, MouseButtonEventArgs e)
            {
                bool wasPressed = _pressed;
                _pressed = false;
                if (IsMouseCaptured) { ReleaseMouseCapture(); }
                Point pt = e.GetPosition(this);
                bool inside = (pt.X >= 0.0 && pt.Y >= 0.0 && pt.X <= ActualWidth && pt.Y <= ActualHeight);
                if (_interactive && wasPressed && inside && Clicked != null)
                {
                    e.Handled = true;
                    Clicked(this);
                }
            };
            LostMouseCapture += delegate { _pressed = false; UpdateVisuals(); };
            GotKeyboardFocus += delegate { if (!_focused) { _focused = true; UpdateVisuals(); } };
            LostKeyboardFocus += delegate { if (_focused) { _focused = false; UpdateVisuals(); } };
            KeyDown += delegate(object s, KeyEventArgs e)
            {
                if (HandleKeyAction(e.Key, e.IsRepeat))
                {
                    e.Handled = true;
                }
            };

            UpdateVisuals();
        }

        internal Brush BorderBrushForTest { get { return BorderBrush; } }

        internal void SetKeyboardFocusVisualForTest(bool focused)
        {
            if (_focused == focused) { return; }
            _focused = focused;
            UpdateVisuals();
        }

        internal bool HandleKeyAction(Key key, bool isRepeat)
        {
            if (!_interactive || (key != Key.Enter && key != Key.Space)) { return false; }
            if (isRepeat) { return true; }
            if (Clicked != null) { Clicked(this); }
            return true;
        }

        public void SetText(string title, string subtitle)
        {
            string nextTitle = title ?? string.Empty;
            string nextSub = subtitle ?? string.Empty;
            if (!string.Equals(_txtTitle.Text, nextTitle, StringComparison.Ordinal)) { _txtTitle.Text = nextTitle; }
            if (!string.Equals(_txtSub.Text, nextSub, StringComparison.Ordinal)) { _txtSub.Text = nextSub; }
        }

        public void SetActiveState(bool active, bool warningStyle, string badgeText)
        {
            string nextBadge = badgeText ?? string.Empty;
            if (_active == active && _warningActive == warningStyle && string.Equals(_badgeText, nextBadge, StringComparison.Ordinal))
            {
                return;
            }
            _active = active;
            _warningActive = warningStyle;
            _badgeText = nextBadge;
            if (nextBadge.Length > 0)
            {
                if (_badge.Visibility != Visibility.Visible) { _badge.Visibility = Visibility.Visible; }
                if (warningStyle)
                {
                    UiTheme.SetPillVisual(_badge, _txtBadge, nextBadge, UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                }
                else
                {
                    UiTheme.SetPillVisual(_badge, _txtBadge, nextBadge, UiTheme.GreenText, UiTheme.GreenBg, UiTheme.GreenBorder);
                }
            }
            else if (_badge.Visibility != Visibility.Collapsed)
            {
                _badge.Visibility = Visibility.Collapsed;
            }
            UpdateVisuals();
        }

        public void SetInteractive(bool enabled)
        {
            if (_interactive == enabled && IsEnabled == enabled) { return; }
            _interactive = enabled;
            IsEnabled = enabled;
            if (!enabled)
            {
                _hovered = false;
                _pressed = false;
                _focused = false;
                if (IsMouseCaptured) { ReleaseMouseCapture(); }
            }
            Cursor = enabled ? Cursors.Hand : Cursors.Arrow;
            UpdateVisuals();
        }

        public string TitleText { get { return _txtTitle.Text; } }
        public string SubtitleText { get { return _txtSub.Text; } }
        public bool IsActiveState { get { return _active; } }
        public string BadgeText { get { return (_badge.Visibility == Visibility.Visible) ? _txtBadge.Text : string.Empty; } }
        public TextBlock TitleBlock { get { return _txtTitle; } }
        public TextBlock SubtitleBlock { get { return _txtSub; } }

        public double MeasureNaturalTitleWidth()
        {
            TextBlock probe = new TextBlock
            {
                FontFamily = UiTheme.UiFont,
                FontSize = _txtTitle.FontSize,
                FontWeight = _txtTitle.FontWeight,
                Text = _txtTitle.Text
            };
            TextOptions.SetTextFormattingMode(probe, TextFormattingMode.Display);
            probe.Measure(new Size(double.PositiveInfinity, double.PositiveInfinity));
            return probe.DesiredSize.Width;
        }

        public double MeasureNaturalSubtitleWidth()
        {
            TextBlock probe = new TextBlock
            {
                FontFamily = UiTheme.UiFont,
                FontSize = _txtSub.FontSize,
                FontWeight = _txtSub.FontWeight,
                Text = _txtSub.Text
            };
            TextOptions.SetTextFormattingMode(probe, TextFormattingMode.Display);
            probe.Measure(new Size(double.PositiveInfinity, double.PositiveInfinity));
            return probe.DesiredSize.Width;
        }

        private void UpdateVisuals()
        {
            int nextState = (_interactive ? 1 : 0) | (_active ? 2 : 0) | (_warningActive ? 4 : 0) | (_hovered ? 8 : 0) | (_focused ? 16 : 0);
            if (nextState == _visualState) { return; }
            _visualState = nextState;

            if (!_interactive)
            {
                Background = UiTheme.NeutralPillBg;
                BorderBrush = UiTheme.Hairline;
                BorderThickness = UiTheme.Thickness1;
                _txtTitle.Foreground = UiTheme.TextMuted;
                _txtSub.Foreground = UiTheme.TextMuted;
                return;
            }

            if (_active && _warningActive)
            {
                Background = UiTheme.AmberBg;
                BorderBrush = _focused ? UiTheme.AccentBlue : UiTheme.AmberActiveBorder;
                BorderThickness = UiTheme.Thickness2;
                _txtTitle.Foreground = UiTheme.AmberText;
                _txtSub.Foreground = UiTheme.AmberText;
            }
            else if (_active)
            {
                Background = UiTheme.AccentSoftBg;
                BorderBrush = _focused ? UiTheme.AccentBlueDark : UiTheme.AccentBlue;
                BorderThickness = UiTheme.Thickness2;
                _txtTitle.Foreground = UiTheme.AccentBlueDark;
                _txtSub.Foreground = UiTheme.TitleDark;
            }
            else if (_hovered || _focused)
            {
                Background = _hovered ? UiTheme.RowHoverBg : UiTheme.CardBg;
                BorderBrush = _focused ? UiTheme.AccentBlue : UiTheme.AccentSoftBorder;
                BorderThickness = UiTheme.Thickness1;
                _txtTitle.Foreground = UiTheme.TextPrimary;
                _txtSub.Foreground = UiTheme.TextSecondary;
            }
            else
            {
                Background = UiTheme.CardBg;
                BorderBrush = UiTheme.CardBorder;
                BorderThickness = UiTheme.Thickness1;
                _txtTitle.Foreground = UiTheme.TextPrimary;
                _txtSub.Foreground = UiTheme.TextSecondary;
            }
        }
    }

    internal sealed class SettingRowControl : Border
    {
        public readonly string TechName;
        public readonly string JaName;
        public readonly TextBlock LabelBlock;
        public readonly TextBlock EffTagBlock;
        private bool _highlighted;

        public SettingRowControl(string techName, string jaName, FrameworkElement inputControl)
        {
            TechName = techName ?? string.Empty;
            JaName = jaName ?? string.Empty;

            CornerRadius = new CornerRadius(5);
            BorderThickness = UiTheme.Thickness1;
            BorderBrush = UiTheme.Transparent;
            Background = UiTheme.Transparent;
            Padding = new Thickness(3, 2, 3, 2);
            VerticalAlignment = VerticalAlignment.Center;
            SnapsToDevicePixels = true;

            Grid g = new Grid();
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });

            LabelBlock = new TextBlock();
            LabelBlock.VerticalAlignment = VerticalAlignment.Center;
            LabelBlock.HorizontalAlignment = HorizontalAlignment.Left;
            LabelBlock.TextWrapping = TextWrapping.NoWrap;
            LabelBlock.TextTrimming = TextTrimming.CharacterEllipsis;
            LabelBlock.Margin = new Thickness(0, 0, 3, 0);

            Run runTech = new Run(TechName);
            runTech.FontSize = 11.5;
            runTech.FontWeight = FontWeights.SemiBold;
            runTech.Foreground = UiTheme.TitleDark;
            LabelBlock.Inlines.Add(runTech);

            if (!string.IsNullOrEmpty(JaName))
            {
                Run runJa = new Run("（" + JaName + "）");
                runJa.FontSize = 11.5;
                runJa.FontWeight = FontWeights.Medium;
                runJa.Foreground = UiTheme.TitleDark;
                LabelBlock.Inlines.Add(runJa);
            }

            Grid.SetColumn(LabelBlock, 0);
            g.Children.Add(LabelBlock);

            EffTagBlock = new TextBlock();
            EffTagBlock.Text = string.Empty;
            EffTagBlock.FontSize = 10.0;
            EffTagBlock.FontWeight = FontWeights.SemiBold;
            EffTagBlock.Foreground = UiTheme.AmberText;
            EffTagBlock.VerticalAlignment = VerticalAlignment.Center;
            EffTagBlock.Margin = new Thickness(0, 0, 3, 0);
            EffTagBlock.Visibility = Visibility.Collapsed;
            Grid.SetColumn(EffTagBlock, 1);
            g.Children.Add(EffTagBlock);

            inputControl.VerticalAlignment = VerticalAlignment.Center;
            Grid.SetColumn(inputControl, 2);
            g.Children.Add(inputControl);

            Child = g;
        }

        public double MeasureNaturalLabelWidth()
        {
            TextBlock probe = new TextBlock();
            probe.FontFamily = UiTheme.UiFont;
            TextOptions.SetTextFormattingMode(probe, TextFormattingMode.Display);
            probe.Inlines.Add(new Run(TechName) { FontSize = 11.5, FontWeight = FontWeights.SemiBold });
            if (!string.IsNullOrEmpty(JaName))
            {
                probe.Inlines.Add(new Run("（" + JaName + "）") { FontSize = 11.5, FontWeight = FontWeights.Medium });
            }
            probe.Measure(new Size(double.PositiveInfinity, double.PositiveInfinity));
            return probe.DesiredSize.Width;
        }

        public void SetEffectiveTag(string text)
        {
            string next = text ?? string.Empty;
            Visibility nextVis = (next.Length == 0) ? Visibility.Collapsed : Visibility.Visible;
            if (EffTagBlock.Visibility == nextVis && string.Equals(EffTagBlock.Text, next, StringComparison.Ordinal))
            {
                return;
            }
            EffTagBlock.Text = next;
            EffTagBlock.Visibility = nextVis;
        }

        public void SetRowHighlighted(bool highlighted)
        {
            if (_highlighted == highlighted) { return; }
            _highlighted = highlighted;
            if (_highlighted)
            {
                Background = UiTheme.RowHoverBg;
                BorderBrush = UiTheme.RowHoverBorder;
            }
            else
            {
                Background = UiTheme.Transparent;
                BorderBrush = UiTheme.Transparent;
            }
        }
    }

    // =========================================================================
    // Sub-Window 1: Diagnostics & Operation Log Window (Light Theme)
    // =========================================================================
    internal sealed class DiagnosticsWindow : Window
    {
        private readonly MainWindow _ownerMain;
        private readonly Grid _rootContent;
        private Button _btnTabOpLog;
        private Button _btnTabDiag;
        private Button _btnRunDiag;
        private Button _btnRunStats;
        private Button _btnRunCaps;
        private Button _btnLiveToggle;
        private TextBlock _txtLiveStrip;
        private TextBox _txtViewer;
        private bool _showingOpLog = true;
        private bool _isClosing;

        public bool IsShowingOpLog { get { return _showingOpLog; } }
        public bool IsClosing { get { return _isClosing; } }
        internal void MarkClosingForTest() { _isClosing = true; }
        internal void SimulateStateChangedForTest() { OnStateChanged(EventArgs.Empty); }
        public FrameworkElement RootContent { get { return _rootContent; } }
        internal string DiagViewerTextForTest { get { return (_txtViewer != null) ? (_txtViewer.Text ?? string.Empty) : string.Empty; } }
        internal Action CloseActionForTest;

        public DiagnosticsWindow(MainWindow ownerMain)
        {
            _ownerMain = ownerMain;
            UiTheme.ApplyWindowDefaults(this, "NU-DDC 非公式ドライバ — 診断・ログ", 860, 580, 680, 440);
            WindowStartupLocation = WindowStartupLocation.CenterOwner;

            _rootContent = BuildUi();
            Content = _rootContent;

            PreviewKeyDown += delegate(object s, KeyEventArgs e)
            {
                if (HandleWindowKeyAction(e.Key, e.IsRepeat, Keyboard.Modifiers))
                {
                    e.Handled = true;
                }
            };
            Closing += delegate(object s, CancelEventArgs e)
            {
                _isClosing = true;
                if (_ownerMain != null)
                {
                    _ownerMain.OnDiagnosticsWindowClosing();
                }
            };
            StateChanged += delegate
            {
                if (_ownerMain != null)
                {
                    _ownerMain.OnMonitorWindowStateChanged();
                }
            };
        }

        internal bool HandleWindowKeyAction(Key key, bool isRepeat, ModifierKeys modifiers)
        {
            if (key == Key.Escape && modifiers == ModifierKeys.None)
            {
                if (!isRepeat)
                {
                    if (CloseActionForTest != null) { CloseActionForTest(); }
                    else if (IsVisible) { Close(); }
                }
                return true;
            }
            return false;
        }

        private Grid BuildUi()
        {
            Grid root = new Grid();
            root.Background = UiTheme.CanvasBg;
            UiTheme.ApplyElementDefaults(root);
            root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });

            // Top Toolbar Bar (White)
            Border topBar = new Border();
            topBar.Background = UiTheme.CardBg;
            topBar.BorderBrush = UiTheme.CardBorder;
            topBar.BorderThickness = new Thickness(0, 0, 0, 1);
            topBar.Padding = new Thickness(14, 10, 14, 10);

            DockPanel dock = new DockPanel();
            dock.LastChildFill = false;

            StackPanel leftTools = new StackPanel();
            leftTools.Orientation = Orientation.Horizontal;
            leftTools.VerticalAlignment = VerticalAlignment.Center;

            // Segmented Switch: 操作ログ / 診断・統計結果
            Border swFrame = new Border();
            swFrame.Background = UiTheme.SegTrackBg;
            swFrame.BorderBrush = UiTheme.SegTrackBorder;
            swFrame.BorderThickness = UiTheme.Thickness1;
            swFrame.CornerRadius = new CornerRadius(5);
            swFrame.Padding = UiTheme.Thickness2;
            swFrame.Margin = new Thickness(0, 0, 12, 0);

            StackPanel swStack = new StackPanel();
            swStack.Orientation = Orientation.Horizontal;

            _btnTabOpLog = new Button();
            _btnTabOpLog.Content = "操作ログ";
            _btnTabOpLog.Height = 26;
            _btnTabOpLog.Padding = new Thickness(11, 0, 11, 0);
            _btnTabOpLog.FontSize = 12;
            _btnTabOpLog.Cursor = Cursors.Hand;
            _btnTabOpLog.BorderThickness = UiTheme.Thickness0;
            _btnTabOpLog.Click += delegate { SelectView(true); };

            _btnTabDiag = new Button();
            _btnTabDiag.Content = "診断・統計結果";
            _btnTabDiag.Height = 26;
            _btnTabDiag.Padding = new Thickness(11, 0, 11, 0);
            _btnTabDiag.FontSize = 12;
            _btnTabDiag.Cursor = Cursors.Hand;
            _btnTabDiag.BorderThickness = UiTheme.Thickness0;
            _btnTabDiag.Click += delegate { SelectView(false); };

            swStack.Children.Add(_btnTabOpLog);
            swStack.Children.Add(_btnTabDiag);
            swFrame.Child = swStack;
            leftTools.Children.Add(swFrame);

            _btnRunDiag = UiTheme.CreateStyledButton("詳細診断を実行", "PrimaryButtonStyle", 30);
            _btnRunDiag.Margin = new Thickness(0, 0, 6, 0);
            _btnRunDiag.Click += delegate { if (_ownerMain != null) { _ownerMain.StartDiagnosticReport("diag", "詳細診断"); } };
            leftTools.Children.Add(_btnRunDiag);

            _btnRunStats = UiTheme.CreateStyledButton("統計", "LightButtonStyle", 30);
            _btnRunStats.Margin = new Thickness(0, 0, 6, 0);
            _btnRunStats.Click += delegate { if (_ownerMain != null) { _ownerMain.StartDiagnosticReport("stats", "統計スナップショット"); } };
            leftTools.Children.Add(_btnRunStats);

            _btnRunCaps = UiTheme.CreateStyledButton("機能一覧", "LightButtonStyle", 30);
            _btnRunCaps.Margin = new Thickness(0, 0, 8, 0);
            _btnRunCaps.Click += delegate { if (_ownerMain != null) { _ownerMain.StartDiagnosticReport("caps", "機能一覧"); } };
            leftTools.Children.Add(_btnRunCaps);

            _btnLiveToggle = UiTheme.CreateStyledButton("ライブ監視: OFF", "LightButtonStyle", 30);
            _btnLiveToggle.Click += delegate { if (_ownerMain != null) { _ownerMain.ToggleLiveMonitorFromDiag(); } };
            leftTools.Children.Add(_btnLiveToggle);

            DockPanel.SetDock(leftTools, Dock.Left);
            dock.Children.Add(leftTools);

            StackPanel rightTools = new StackPanel();
            rightTools.Orientation = Orientation.Horizontal;
            rightTools.VerticalAlignment = VerticalAlignment.Center;

            Button btnCopy = UiTheme.CreateStyledButton("コピー", "LightButtonStyle", 30);
            btnCopy.Margin = new Thickness(0, 0, 6, 0);
            btnCopy.Click += OnCopyClicked;
            rightTools.Children.Add(btnCopy);

            Button btnClear = UiTheme.CreateStyledButton("クリア", "LightButtonStyle", 30);
            btnClear.Click += OnClearClicked;
            rightTools.Children.Add(btnClear);

            DockPanel.SetDock(rightTools, Dock.Right);
            dock.Children.Add(rightTools);

            topBar.Child = dock;
            Grid.SetRow(topBar, 0);
            root.Children.Add(topBar);

            // Live Telemetry Strip
            Border liveStrip = new Border();
            liveStrip.Background = UiTheme.GuideBg;
            liveStrip.BorderBrush = UiTheme.CardBorder;
            liveStrip.BorderThickness = new Thickness(0, 0, 0, 1);
            liveStrip.Padding = new Thickness(14, 6, 14, 6);

            _txtLiveStrip = new TextBlock();
            _txtLiveStrip.Text = "ライブ監視: OFF（既定・バックグラウンド通信ゼロで静音維持）";
            _txtLiveStrip.FontSize = 11.5;
            _txtLiveStrip.Foreground = UiTheme.TextSecondary;
            _txtLiveStrip.TextTrimming = TextTrimming.CharacterEllipsis;
            liveStrip.Child = _txtLiveStrip;
            Grid.SetRow(liveStrip, 1);
            root.Children.Add(liveStrip);

            // Main Selectable TextBox Card
            Border textCard = UiTheme.CreateCard(UiTheme.Thickness0);
            textCard.Margin = new Thickness(14, 12, 14, 14);

            _txtViewer = new TextBox();
            _txtViewer.IsReadOnly = true;
            _txtViewer.AcceptsReturn = true;
            _txtViewer.FontFamily = UiTheme.MonoFont;
            _txtViewer.FontSize = 11.5;
            _txtViewer.Background = UiTheme.CardBg;
            _txtViewer.Foreground = UiTheme.TextPrimary;
            _txtViewer.BorderThickness = UiTheme.Thickness0;
            _txtViewer.Padding = new Thickness(12, 10, 12, 10);
            _txtViewer.VerticalScrollBarVisibility = ScrollBarVisibility.Auto;
            _txtViewer.HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled;
            _txtViewer.TextWrapping = TextWrapping.Wrap;

            ContextMenu ctx = new ContextMenu();
            MenuItem miCopySel = new MenuItem { Header = "選択部分をコピー (Ctrl+C)" };
            miCopySel.Click += delegate
            {
                if (_txtViewer.SelectionLength > 0)
                {
                    try { Clipboard.SetText(_txtViewer.SelectedText); }
                    catch (Exception) { }
                }
            };
            MenuItem miCopyAll = new MenuItem { Header = "すべてコピー" };
            miCopyAll.Click += OnCopyClicked;
            MenuItem miSelectAll = new MenuItem { Header = "すべて選択 (Ctrl+A)" };
            miSelectAll.Click += delegate { _txtViewer.SelectAll(); _txtViewer.Focus(); };
            ctx.Items.Add(miCopySel);
            ctx.Items.Add(miCopyAll);
            ctx.Items.Add(new Separator());
            ctx.Items.Add(miSelectAll);
            _txtViewer.ContextMenu = ctx;

            textCard.Child = _txtViewer;
            Grid.SetRow(textCard, 2);
            root.Children.Add(textCard);

            ApplySegmentVisual();
            return root;
        }

        public void SelectView(bool showOpLog)
        {
            _showingOpLog = showOpLog;
            ApplySegmentVisual();
            RefreshText();
        }

        private static Style _cachedSegStyleActive;
        private static Style _cachedSegStyleInactive;

        internal Style TabOpLogStyleForTest { get { return (_btnTabOpLog != null) ? _btnTabOpLog.Style : null; } }
        internal Style TabDiagStyleForTest { get { return (_btnTabDiag != null) ? _btnTabDiag.Style : null; } }

        private void ApplySegmentVisual()
        {
            Style segStyleActive = GetSegBtnStyle(true);
            Style segStyleInactive = GetSegBtnStyle(false);
            Style opStyle = _showingOpLog ? segStyleActive : segStyleInactive;
            Style diagStyle = !_showingOpLog ? segStyleActive : segStyleInactive;
            if (!ReferenceEquals(_btnTabOpLog.Style, opStyle)) { _btnTabOpLog.Style = opStyle; }
            if (!ReferenceEquals(_btnTabDiag.Style, diagStyle)) { _btnTabDiag.Style = diagStyle; }
        }

        private static Style GetSegBtnStyle(bool active)
        {
            if (active)
            {
                if (_cachedSegStyleActive == null)
                {
                    _cachedSegStyleActive = BuildSegBtnStyle(true);
                }
                return _cachedSegStyleActive;
            }
            if (_cachedSegStyleInactive == null)
            {
                _cachedSegStyleInactive = BuildSegBtnStyle(false);
            }
            return _cachedSegStyleInactive;
        }

        private static Style BuildSegBtnStyle(bool active)
        {
            Style s = new Style(typeof(Button));
            s.Setters.Add(new Setter(Control.BackgroundProperty, active ? (Brush)UiTheme.AccentBlue : UiTheme.Transparent));
            s.Setters.Add(new Setter(Control.ForegroundProperty, active ? (Brush)UiTheme.White : UiTheme.TextSecondary));
            s.Setters.Add(new Setter(Control.FontWeightProperty, active ? FontWeights.SemiBold : FontWeights.Normal));
            s.Setters.Add(new Setter(Control.PaddingProperty, new Thickness(11, 0, 11, 0)));
            s.Setters.Add(new Setter(FrameworkElement.CursorProperty, Cursors.Hand));

            ControlTemplate tpl = new ControlTemplate(typeof(Button));
            FrameworkElementFactory bd = new FrameworkElementFactory(typeof(Border));
            bd.SetValue(Border.BackgroundProperty, new TemplateBindingExtension(Control.BackgroundProperty));
            bd.SetValue(Border.CornerRadiusProperty, new CornerRadius(3.5));
            bd.SetValue(Border.PaddingProperty, new TemplateBindingExtension(Control.PaddingProperty));
            FrameworkElementFactory cp = new FrameworkElementFactory(typeof(ContentPresenter));
            cp.SetValue(FrameworkElement.HorizontalAlignmentProperty, HorizontalAlignment.Center);
            cp.SetValue(FrameworkElement.VerticalAlignmentProperty, VerticalAlignment.Center);
            bd.AppendChild(cp);
            tpl.VisualTree = bd;
            s.Setters.Add(new Setter(Control.TemplateProperty, tpl));
            s.Seal();
            return s;
        }

        public void RefreshText()
        {
            if (_ownerMain == null || _txtViewer == null) { return; }
            string nextText = _showingOpLog ? _ownerMain.GetOperationLogText() : _ownerMain.GetDiagReportText();
            if (!string.Equals(_txtViewer.Text, nextText, StringComparison.Ordinal))
            {
                _txtViewer.Text = nextText;
                if (_showingOpLog) { _txtViewer.ScrollToEnd(); }
                else { _txtViewer.ScrollToHome(); }
            }
        }

        public void SetPreviewContent(string text, bool showDiag, string liveStripText)
        {
            _showingOpLog = !showDiag;
            ApplySegmentVisual();
            _txtViewer.Text = text ?? string.Empty;
            if (!string.IsNullOrEmpty(liveStripText)) { _txtLiveStrip.Text = liveStripText; }
        }

        internal string LiveStripText { get { return (_txtLiveStrip != null) ? (_txtLiveStrip.Text ?? string.Empty) : string.Empty; } }
        internal Button LiveToggleButtonForTest { get { return _btnLiveToggle; } }
        internal TextBlock LiveStripBlockForTest { get { return _txtLiveStrip; } }

        public void UpdateLiveMonitorVisual(bool isOn, string readoutText, bool busy, bool customReady)
        {
            if (_btnLiveToggle != null)
            {
                string nextContent = isOn ? "● ライブ監視: ON" : "ライブ監視: OFF";
                Brush nextBg = isOn ? UiTheme.AmberBg : UiTheme.CardBg;
                Brush nextBd = isOn ? UiTheme.AmberBorder : UiTheme.SegTrackBorder;
                Brush nextFg = isOn ? UiTheme.AmberText : UiTheme.TextPrimary;
                bool nextEn = !busy && (isOn || customReady);
                if (!string.Equals(_btnLiveToggle.Content as string, nextContent, StringComparison.Ordinal)) { _btnLiveToggle.Content = nextContent; }
                if (!ReferenceEquals(_btnLiveToggle.Background, nextBg)) { _btnLiveToggle.Background = nextBg; }
                if (!ReferenceEquals(_btnLiveToggle.BorderBrush, nextBd)) { _btnLiveToggle.BorderBrush = nextBd; }
                if (!ReferenceEquals(_btnLiveToggle.Foreground, nextFg)) { _btnLiveToggle.Foreground = nextFg; }
                if (_btnLiveToggle.IsEnabled != nextEn) { _btnLiveToggle.IsEnabled = nextEn; }
            }
            if (_txtLiveStrip != null && !string.IsNullOrEmpty(readoutText))
            {
                Brush nextStripFg = isOn ? UiTheme.AmberText : UiTheme.TextSecondary;
                if (!string.Equals(_txtLiveStrip.Text, readoutText, StringComparison.Ordinal)) { _txtLiveStrip.Text = readoutText; }
                if (!ReferenceEquals(_txtLiveStrip.Foreground, nextStripFg)) { _txtLiveStrip.Foreground = nextStripFg; }
            }
            bool idle = !busy;
            if (_btnRunDiag != null && _btnRunDiag.IsEnabled != idle) { _btnRunDiag.IsEnabled = idle; }
            if (_btnRunStats != null && _btnRunStats.IsEnabled != idle) { _btnRunStats.IsEnabled = idle; }
            if (_btnRunCaps != null && _btnRunCaps.IsEnabled != idle) { _btnRunCaps.IsEnabled = idle; }
        }

        private void OnCopyClicked(object sender, RoutedEventArgs e)
        {
            if (string.IsNullOrEmpty(_txtViewer.Text)) { return; }
            string toCopy = (_txtViewer.SelectionLength > 0) ? _txtViewer.SelectedText : _txtViewer.Text;
            try
            {
                Clipboard.SetText(toCopy);
                if (_ownerMain != null) { _ownerMain.SetStatusBarMessage("診断・ログをクリップボードへコピーしました", UiTheme.GreenText); }
            }
            catch (Exception) { }
        }

        private void OnClearClicked(object sender, RoutedEventArgs e)
        {
            if (_ownerMain == null) { return; }
            if (_showingOpLog) { _ownerMain.ClearOperationLog(); }
            else { _ownerMain.ClearDiagReport(); }
            RefreshText();
        }
    }

    // =========================================================================
    // Sub-Window 2: All 15 Settings + Auto/Buffer Plain-Japanese Help Window
    // =========================================================================
    internal sealed class HelpReferenceWindow : Window
    {
        public const string WindowHeadingText = "詳細設定 全15項目＋上級設定・自動機能・URB同期バッファのやさしい説明一覧";
        private readonly Grid _rootContent;
        private readonly List<string> _cardKeys = new List<string>(18);
        public FrameworkElement RootContent { get { return _rootContent; } }
        internal IList<string> CardOrderKeysForTest { get { return _cardKeys; } }
        internal string HeadingTextForTest { get { return WindowHeadingText; } }
        internal Action CloseActionForTest;

        public HelpReferenceWindow()
        {
            UiTheme.ApplyWindowDefaults(this, "NU-DDC 非公式ドライバ — 全項目のやさしい説明一覧", 780, 640, 640, 500);
            WindowStartupLocation = WindowStartupLocation.CenterOwner;

            _rootContent = BuildUi();
            Content = _rootContent;

            PreviewKeyDown += delegate(object s, KeyEventArgs e)
            {
                if (HandleWindowKeyAction(e.Key, e.IsRepeat, Keyboard.Modifiers))
                {
                    e.Handled = true;
                }
            };
        }

        internal bool HandleWindowKeyAction(Key key, bool isRepeat, ModifierKeys modifiers)
        {
            if (key == Key.Escape && modifiers == ModifierKeys.None)
            {
                if (!isRepeat)
                {
                    if (CloseActionForTest != null) { CloseActionForTest(); }
                    else if (IsVisible) { Close(); }
                }
                return true;
            }
            return false;
        }

        private Grid BuildUi()
        {
            Grid root = new Grid();
            root.Background = UiTheme.CanvasBg;
            UiTheme.ApplyElementDefaults(root);
            root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });

            Border head = new Border();
            head.Background = UiTheme.CardBg;
            head.BorderBrush = UiTheme.CardBorder;
            head.BorderThickness = new Thickness(0, 0, 0, 1);
            head.Padding = new Thickness(18, 12, 18, 12);

            StackPanel headStack = new StackPanel();
            headStack.Children.Add(new TextBlock
            {
                Text = WindowHeadingText,
                FontSize = 15,
                FontWeight = FontWeights.Bold,
                Foreground = UiTheme.TextPrimary
            });
            headStack.Children.Add(new TextBlock
            {
                Text = "詳細設定は音楽を再生したまま1クリックで変更できます。迷ったら緑の「おすすめ」設定でお使いください。",
                FontSize = 12,
                Foreground = UiTheme.TextSecondary,
                Margin = new Thickness(0, 3, 0, 0)
            });
            head.Child = headStack;
            Grid.SetRow(head, 0);
            root.Children.Add(head);

            ScrollViewer sv = new ScrollViewer();
            sv.VerticalScrollBarVisibility = ScrollBarVisibility.Auto;
            sv.HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled;
            sv.Padding = new Thickness(14, 12, 14, 14);

            StackPanel cards = new StackPanel();
            _cardKeys.Clear();
            for (int i = 0; i < GuideCatalog.All15Settings.Count; i++)
            {
                GuideEntry entry = GuideCatalog.All15Settings[i];
                if (string.Equals(entry.Key, "batch", StringComparison.OrdinalIgnoreCase))
                {
                    cards.Children.Add(BuildGuideCard(GuideCatalog.AsioBufferGuide, "左欄", true, false));
                    _cardKeys.Add(GuideCatalog.AsioBufferGuide.Key);
                }
                cards.Children.Add(BuildGuideCard(entry, (i + 1).ToString(CultureInfo.InvariantCulture), false, false));
                _cardKeys.Add(entry.Key);
            }
            cards.Children.Add(BuildGuideCard(GuideCatalog.NoMmcssAdvanced, "上級", true, true));
            _cardKeys.Add(GuideCatalog.NoMmcssAdvanced.Key);
            cards.Children.Add(BuildGuideCard(GuideCatalog.CrystalLockAuto, "自動", true, false));
            _cardKeys.Add(GuideCatalog.CrystalLockAuto.Key);

            sv.Content = cards;
            Grid.SetRow(sv, 1);
            root.Children.Add(sv);
            return root;
        }

        internal static Border BuildCardsRangePreview(int startZeroBased, int endZeroBasedInclusive, bool includeAsioBufferBeforeBatch, bool includeCrystalLock, string rangeHeading)
        {
            Grid root = new Grid();
            root.Background = UiTheme.CanvasBg;
            UiTheme.ApplyElementDefaults(root);
            root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });

            Border head = new Border();
            head.Background = UiTheme.CardBg;
            head.BorderBrush = UiTheme.CardBorder;
            head.BorderThickness = new Thickness(0, 0, 0, 1);
            head.Padding = new Thickness(18, 12, 18, 12);
            StackPanel headStack = new StackPanel();
            headStack.Children.Add(new TextBlock
            {
                Text = rangeHeading,
                FontSize = 15,
                FontWeight = FontWeights.Bold,
                Foreground = UiTheme.TextPrimary
            });
            headStack.Children.Add(new TextBlock
            {
                Text = "詳細設定は音楽を再生したまま1クリックで変更できます。迷ったら緑の「おすすめ」設定でお使いください。",
                FontSize = 12,
                Foreground = UiTheme.TextSecondary,
                Margin = new Thickness(0, 3, 0, 0)
            });
            head.Child = headStack;
            Grid.SetRow(head, 0);
            root.Children.Add(head);

            StackPanel cards = new StackPanel { Margin = new Thickness(14, 12, 14, 6) };
            for (int i = startZeroBased; i <= endZeroBasedInclusive && i < GuideCatalog.All15Settings.Count; i++)
            {
                GuideEntry entry = GuideCatalog.All15Settings[i];
                if (includeAsioBufferBeforeBatch && string.Equals(entry.Key, "batch", StringComparison.OrdinalIgnoreCase))
                {
                    cards.Children.Add(BuildGuideCard(GuideCatalog.AsioBufferGuide, "左欄", true, false));
                }
                cards.Children.Add(BuildGuideCard(entry, (i + 1).ToString(CultureInfo.InvariantCulture), false, false));
            }
            if (includeCrystalLock)
            {
                cards.Children.Add(BuildGuideCard(GuideCatalog.NoMmcssAdvanced, "上級", true, true));
                cards.Children.Add(BuildGuideCard(GuideCatalog.CrystalLockAuto, "自動", true, false));
            }
            Grid.SetRow(cards, 1);
            root.Children.Add(cards);

            Border wrap = new Border { Background = UiTheme.CanvasBg, Child = root };
            return wrap;
        }

        private static Border BuildGuideCard(GuideEntry g, string badgeLabel, bool isAutoFeature, bool isAmberAdvanced)
        {
            Border card = UiTheme.CreateCard(new Thickness(14, 10, 14, 10));
            card.Margin = new Thickness(0, 0, 0, 9);
            if (isAmberAdvanced)
            {
                card.Background = UiTheme.AmberBg;
                card.BorderBrush = UiTheme.AmberBorder;
            }
            else if (isAutoFeature)
            {
                card.Background = UiTheme.GuideBg;
                card.BorderBrush = UiTheme.GuideBorder;
            }

            StackPanel cs = new StackPanel();

            DockPanel top = new DockPanel();
            top.Margin = new Thickness(0, 0, 0, 6);

            TextBlock recTxt;
            Border recPill = UiTheme.CreatePill(
                out recTxt,
                g.RecommendedBadge,
                isAmberAdvanced ? UiTheme.AmberText : UiTheme.GreenText,
                isAmberAdvanced ? UiTheme.White : UiTheme.GreenBg,
                isAmberAdvanced ? UiTheme.AmberBorder : UiTheme.GreenBorder,
                11);
            DockPanel.SetDock(recPill, Dock.Right);
            top.Children.Add(recPill);

            StackPanel titleLeft = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center };
            Border numBadge = new Border
            {
                Background = isAmberAdvanced ? UiTheme.AmberText : (isAutoFeature ? UiTheme.AccentBlue : UiTheme.AccentSoftBg),
                BorderBrush = isAmberAdvanced ? UiTheme.AmberText : (isAutoFeature ? UiTheme.AccentBlue : UiTheme.GuideBorder),
                BorderThickness = UiTheme.Thickness1,
                CornerRadius = new CornerRadius(4),
                MinWidth = (isAutoFeature || isAmberAdvanced) ? 36 : 24,
                Height = 22,
                Padding = new Thickness((isAutoFeature || isAmberAdvanced) ? 6 : 0, 0, (isAutoFeature || isAmberAdvanced) ? 6 : 0, 0),
                Margin = new Thickness(0, 0, 8, 0)
            };
            numBadge.Child = new TextBlock
            {
                Text = badgeLabel,
                FontSize = (isAutoFeature || isAmberAdvanced) ? 10.8 : 11.5,
                FontWeight = FontWeights.Bold,
                Foreground = (isAutoFeature || isAmberAdvanced) ? UiTheme.White : UiTheme.AccentBlueDark,
                HorizontalAlignment = HorizontalAlignment.Center,
                VerticalAlignment = VerticalAlignment.Center
            };
            titleLeft.Children.Add(numBadge);

            TextBlock titleBlock = new TextBlock { VerticalAlignment = VerticalAlignment.Center };
            if (!string.IsNullOrEmpty(g.TechName) && g.TechNameFirst)
            {
                titleBlock.Inlines.Add(new Run(g.TechName)
                {
                    FontSize = 13.5,
                    FontWeight = FontWeights.Bold,
                    Foreground = UiTheme.TitleDark
                });
                titleBlock.Inlines.Add(new Run("（" + g.Title + "）")
                {
                    FontSize = 12.8,
                    FontWeight = FontWeights.SemiBold,
                    Foreground = UiTheme.TitleNavy
                });
            }
            else
            {
                titleBlock.Inlines.Add(new Run(g.Title)
                {
                    FontSize = 13.5,
                    FontWeight = FontWeights.Bold,
                    Foreground = UiTheme.TitleDark
                });
                if (!string.IsNullOrEmpty(g.TechName))
                {
                    titleBlock.Inlines.Add(new Run("（" + g.TechName + "）")
                    {
                        FontSize = 12.5,
                        FontWeight = FontWeights.SemiBold,
                        Foreground = UiTheme.TitleNavy
                    });
                }
            }
            titleLeft.Children.Add(titleBlock);

            top.Children.Add(titleLeft);
            cs.Children.Add(top);

            cs.Children.Add(BuildGuideLine("何をする設定？", g.WhatItDoes, UiTheme.AccentBlueDark, UiTheme.AccentSoftBg));
            cs.Children.Add(BuildGuideLine("音・安定性への影響", g.ImpactText, UiTheme.GreenText, UiTheme.GreenBg));
            if (!string.IsNullOrEmpty(g.NoteText))
            {
                cs.Children.Add(BuildGuideLine("補足", g.NoteText, UiTheme.AmberText, UiTheme.AmberBg));
            }

            card.Child = cs;
            return card;
        }

        private static Grid BuildGuideLine(string tag, string body, SolidColorBrush tagFg, SolidColorBrush tagBg)
        {
            Grid g = new Grid { Margin = new Thickness(0, 2, 0, 2) };
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(128) });
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });

            Border tagBox = new Border
            {
                Background = tagBg,
                CornerRadius = new CornerRadius(3),
                Padding = new Thickness(7, 2, 7, 2),
                HorizontalAlignment = HorizontalAlignment.Left,
                VerticalAlignment = VerticalAlignment.Top,
                Margin = new Thickness(0, 1, 8, 0)
            };
            tagBox.Child = new TextBlock { Text = tag, FontSize = 11, FontWeight = FontWeights.SemiBold, Foreground = tagFg };
            Grid.SetColumn(tagBox, 0);
            g.Children.Add(tagBox);

            TextBlock tb = new TextBlock
            {
                Text = body,
                FontSize = 12,
                Foreground = UiTheme.TextPrimary,
                TextWrapping = TextWrapping.Wrap,
                LineHeight = 18
            };
            Grid.SetColumn(tb, 1);
            g.Children.Add(tb);
            return g;
        }
    }

    // =========================================================================
    // Main Window — Clean RME / XMOS-Inspired Single-Screen Light Control Panel
    // =========================================================================
    internal sealed class MainWindow : Window
    {
        private readonly string _repoRoot;
        private readonly string _packagedDriverVersion;
        private readonly uint _showMeMessageId;
        private readonly bool _headlessMode;
        private readonly string _customPresetSubKey;
        private readonly Grid _rootContent;
        private string _cachedCtlExePath;
        private CustomPresetData _savedCustomPreset;
        private bool _preferCustomCardHighlight;

        // Top Header Pills & Buttons
        private Border _badgeVersion;
        private TextBlock _txtHeaderVersion;
        private Border _pillDriver;
        private TextBlock _txtPillDriver;
        private Border _pillStream;
        private TextBlock _txtPillStream;
        private Border _pillDropout;
        private TextBlock _txtPillDropout;
        private Button _btnRefresh;
        private Button _btnOpenDiag;

        // Left Column Controls
        private SelectableCard _cardDriverHybrid;
        private SelectableCard _cardDriverAsio;
        private SelectableCard _cardDriverUninstall;
        private TextBlock _txtDriverHelper;

        private Border _pillPresetCustom;
        private Button _btnSaveCustomPreset;
        private SelectableCard _cardPresetUltraQuiet;
        private SelectableCard _cardPresetBalanced;
        private SelectableCard _cardPresetLowLatency;
        private SelectableCard _cardPresetCompat;
        private SelectableCard _cardPresetCustom;
        private CheckBox _chkPresetAutoBuffer;

        private ComboBox _cmbAsioBuffer;
        private Button _btnApplyBuffer;

        // Right Column: 15 Tuning Controls + Dynamic Pill
        private Border _pillTuneStatus;
        private TextBlock _txtPillTuneStatus;
        private Button _btnReloadTuning;

        private SegmentedToggle _togZeroCopy;
        private SegmentedToggle _togFbAlign;
        private SegmentedToggle _togFbSparse;
        private SegmentedToggle _togChainedMdl;
        private SegmentedToggle _togPpmCache;
        private SegmentedToggle _togFbFilter;
        private SegmentedToggle _togStartMode;

        private ComboBox _cmbUrbMs;
        private ComboBox _cmbQueue;
        private ComboBox _cmbFbUrb;
        private ComboBox _cmbIirK;
        private ComboBox _cmbSimd;
        private ComboBox _cmbBatch;
        private ComboBox _cmbPrerollMs;
        private ComboBox _cmbPacing;

        private readonly List<SettingRowControl> _settingRows = new List<SettingRowControl>(15);
        private SettingRowControl _rowZeroCopy;
        private SettingRowControl _rowPacing;
        private SettingRowControl _rowUrbMs;
        private SettingRowControl _rowQueue;
        private SettingRowControl _rowChainedMdl;
        private SettingRowControl _rowFbSparse;
        private SettingRowControl _rowBatch;
        private SettingRowControl _rowPrerollMs;
        private SettingRowControl _activeHoverRow;
        private Border _rowNoMmcss;
        private TextBlock _txtNoMmcssLabel;
        private Border _pillNoMmcss;
        private TextBlock _txtPillNoMmcss;
        private SegmentedToggle _togNoMmcss;
        private bool _noMmcssHovered;
        private Border _rowCrystalLock;
        private TextBlock _txtCrystalLockLabel;
        private Border _pillCrystalLock;
        private TextBlock _txtPillCrystalLock;
        private bool _crystalLockHovered;

        // Right Column: Always-Visible Large Guide Panel
        private ScrollViewer _guideBodyScroll;
        private GuideEntry _currentGuideEntry;
        private TextBlock _txtGuideTitle;
        private string _currentGuideHeadingText = string.Empty;
        private Border _pillGuideRec;
        private TextBlock _txtGuideRec;
        private TextBlock _txtGuideWhat;
        private TextBlock _txtGuideImpact;
        private Grid _rowGuideNote;
        private TextBlock _txtGuideNote;

        // Bottom Status Bar
        private Ellipse _dotBottomStatus;
        private TextBlock _txtBottomStatus;

        // Sub-windows (created ONLY on click)
        private DiagnosticsWindow _diagWindow;
        private HelpReferenceWindow _helpWindow;
        private HwndSource _hwndSource;

        // Live Monitor Timer (STRICTLY OFF by default — created/started ONLY inside DiagnosticsWindow)
        private const string DefaultLiveMonitorOffReadout = "ライブ監視: OFF（既定・バックグラウンド通信ゼロで静音維持）";
        private const string MinimizeAutoStopReadout = "ライブ監視: 自動停止（最小化により静音復帰）";
        private DispatcherTimer _liveTimer;
        private bool _livePollInFlight;
        private bool _legacyTelemStartInFlight;
        private bool _stopLiveMonitorInFlight;
        private bool _pendingTelemetryStopAfterBusy;
        private bool _telemetryEnabledByUser;
        private bool _telemetryLeaseActive;
        private bool _liveMonitorAutoStoppedByMinimize;
        private readonly TelemetryLeaseHandle _telemLease = new TelemetryLeaseHandle();
        private readonly List<Action> _stopLiveMonitorContinuations = new List<Action>();
        private readonly object _activeTelemLock = new object();
        private Process _activeTelemProc;
        internal Action<Action<bool>> StopTelemetryRunnerForTest;
        internal Func<TelemetryLeaseAcquireResult> AcquireTelemetryLeaseForTest;
        internal Action ReleaseTelemetryLeaseForTest;
        private string _liveMonitorReadout = DefaultLiveMonitorOffReadout;

        // Logs & State
        internal enum DiagReportKind
        {
            Diag = 0,
            Stats = 1,
            Caps = 2,
            Cleared = 3
        }

        private readonly List<string> _opLogLines = new List<string>(256);
        private string _diagReportText = "「詳細診断を実行」「統計」「機能一覧」のいずれかを押すと、ドライバの詳細情報をここに表示します。";
        private DiagReportKind _activeDiagReportKind = DiagReportKind.Diag;
        private DriverStatusSnapshot _lastStatus = new DriverStatusSnapshot();
        private int? _lastUnclampedPrerollMs;
        private long _statusEpoch;
        private int _busyCount;
        private bool _suppressEvents;
        private bool _switchConfirmOpen;
        private bool _sessionEndingHooked;
        private bool _closing;
        internal Action RefreshActionForTest;
        internal Func<DriverStatusSnapshot> ReadFullStatusForTest;

        internal DiagReportKind ActiveDiagReportKindForTest { get { return _activeDiagReportKind; } }
        internal DriverStatusSnapshot LastStatusForTest { get { return _lastStatus; } }
        internal void BumpStatusEpochForTest() { ++_statusEpoch; }

        public bool IsBusy { get { return _busyCount > 0; } }
        public int BusyCount { get { return _busyCount; } }
        public bool IsClosing { get { return _closing; } }
        public int? LastUnclampedPrerollMs { get { return _lastUnclampedPrerollMs; } }
        public bool IsLiveMonitoringActive { get { return _liveTimer != null && _liveTimer.IsEnabled; } }
        internal bool IsStopLiveMonitorInFlight { get { return _stopLiveMonitorInFlight; } }
        internal bool IsPendingTelemetryStopAfterBusy { get { return _pendingTelemetryStopAfterBusy; } }
        internal bool IsTelemetryEnabledByUser { get { return _telemetryEnabledByUser; } }
        internal bool IsTelemetryLeaseActive { get { return _telemetryLeaseActive; } }
        internal bool IsLiveMonitorAutoStoppedByMinimize { get { return _liveMonitorAutoStoppedByMinimize; } }
        internal string CurrentLiveMonitorReadout { get { return _liveMonitorReadout; } }
        internal int OperationLogCountForTest { get { return _opLogLines.Count; } }
        internal TextBlock GuideTitleBlockForTest { get { return _txtGuideTitle; } }
        internal void InvokeLiveTimerTickForTest() { OnLiveTimerTick(this, EventArgs.Empty); }
        internal SelectableCard CardDriverHybrid { get { return _cardDriverHybrid; } }
        internal SelectableCard CardDriverAsio { get { return _cardDriverAsio; } }
        internal SelectableCard CardDriverUninstall { get { return _cardDriverUninstall; } }
        internal string CurrentDriverPillText { get { return _txtPillDriver != null ? _txtPillDriver.Text : string.Empty; } }

        internal void SetTelemetryEnabledByUserForTest(bool enabled)
        {
            _telemetryEnabledByUser = enabled;
        }

        internal bool CanStartDriverSwitch()
        {
            return !IsBusy && !_closing && !_switchConfirmOpen;
        }

        internal bool CanExecuteDriverSwitchAfterConfirm()
        {
            return !IsBusy && !_closing;
        }

        internal void AttachSubWindowsForTest(DiagnosticsWindow diag)
        {
            _diagWindow = diag;
        }

        internal void SetDialogGuardStateForTest(bool switchConfirmOpen, bool closing, bool liveTimerRunning)
        {
            _switchConfirmOpen = switchConfirmOpen;
            _closing = closing;
            if (liveTimerRunning)
            {
                if (_liveTimer == null)
                {
                    _liveTimer = new DispatcherTimer();
                    _liveTimer.Interval = TimeSpan.FromSeconds(1.0);
                }
                _liveTimer.Start();
            }
            else if (_liveTimer != null)
            {
                _liveTimer.Stop();
            }
            UpdateAllInteractiveStates();
        }
        public FrameworkElement RootContent { get { return _rootContent; } }
        public List<SettingRowControl> SettingRows { get { return _settingRows; } }
        public SelectableCard CardPresetCustom { get { return _cardPresetCustom; } }
        public Button SaveCustomPresetButton { get { return _btnSaveCustomPreset; } }
        public SelectableCard[] AllPresetCards { get { return new SelectableCard[] { _cardPresetUltraQuiet, _cardPresetBalanced, _cardPresetLowLatency, _cardPresetCompat, _cardPresetCustom }; } }
        internal SegmentedToggle[] AllSegmentedTogglesForTest { get { return new SegmentedToggle[] { _togZeroCopy, _togFbAlign, _togFbSparse, _togChainedMdl, _togPpmCache, _togFbFilter, _togStartMode, _togNoMmcss }; } }
        public bool IsUnsavedCustomPillVisible { get { return _pillPresetCustom != null && _pillPresetCustom.Visibility == Visibility.Visible; } }
        public string CurrentGuideTitle { get { return _currentGuideHeadingText; } }
        public string CurrentDriverHelperText { get { return _txtDriverHelper != null ? (_txtDriverHelper.Text ?? string.Empty) : string.Empty; } }
        internal string CurrentStatusBarText { get { return _txtBottomStatus != null ? (_txtBottomStatus.Text ?? string.Empty) : string.Empty; } }
        internal string CurrentDiagReportText { get { return _diagReportText ?? string.Empty; } }
        internal void ApplyFinishRefreshForTest(DriverStatusSnapshot snap) { FinishRefreshStatus(snap, true, null, null, true); }
        public string CurrentStreamPillText { get { return _txtPillStream != null ? _txtPillStream.Text : string.Empty; } }
        public string CurrentDropoutPillText { get { return _txtPillDropout != null ? _txtPillDropout.Text : string.Empty; } }
        public string CurrentTuneStatusPillText { get { return _txtPillTuneStatus != null ? _txtPillTuneStatus.Text : string.Empty; } }
        public string CurrentCrystalLockPillText { get { return _txtPillCrystalLock != null ? _txtPillCrystalLock.Text : string.Empty; } }
        public Border NoMmcssRowBorder { get { return _rowNoMmcss; } }
        public TextBlock NoMmcssLabelBlock { get { return _txtNoMmcssLabel; } }
        public string CurrentNoMmcssPillText { get { return _txtPillNoMmcss != null ? _txtPillNoMmcss.Text : string.Empty; } }
        public bool IsNoMmcssToggleEnabled { get { return _togNoMmcss != null && _togNoMmcss.IsEnabled; } }
        public bool IsNoMmcssSelectedOn { get { return _togNoMmcss != null && _togNoMmcss.IsValueA; } }
        public bool IsNoMmcssRowHighlighted { get { return _noMmcssHovered; } }
        internal bool CanToggleNoMmcss() { return !IsBusy && !_closing && !_switchConfirmOpen; }
        public Border CrystalLockRowBorder { get { return _rowCrystalLock; } }
        public TextBlock CrystalLockLabelBlock { get { return _txtCrystalLockLabel; } }
        public bool IsCrystalLockRowHighlighted { get { return _crystalLockHovered; } }
        public string CurrentUrbTagText { get { return (_rowUrbMs != null && _rowUrbMs.EffTagBlock.Visibility == Visibility.Visible) ? _rowUrbMs.EffTagBlock.Text : string.Empty; } }
        public string CurrentQueueTagText { get { return (_rowQueue != null && _rowQueue.EffTagBlock.Visibility == Visibility.Visible) ? _rowQueue.EffTagBlock.Text : string.Empty; } }
        public string CurrentPrerollTagText { get { return (_rowPrerollMs != null && _rowPrerollMs.EffTagBlock.Visibility == Visibility.Visible) ? _rowPrerollMs.EffTagBlock.Text : string.Empty; } }
        public string CurrentZeroCopyTagText { get { return (_rowZeroCopy != null && _rowZeroCopy.EffTagBlock.Visibility == Visibility.Visible) ? _rowZeroCopy.EffTagBlock.Text : string.Empty; } }
        public string CurrentPacingTagText { get { return (_rowPacing != null && _rowPacing.EffTagBlock.Visibility == Visibility.Visible) ? _rowPacing.EffTagBlock.Text : string.Empty; } }
        public string SelectedPrerollComboValue { get { return GetComboValue(_cmbPrerollMs); } }
        public string SelectedPacingComboValue { get { return GetComboValue(_cmbPacing); } }
        public string SelectedAsioBufferComboValue { get { return GetComboValue(_cmbAsioBuffer); } }
        public string SelectedSimdComboValue { get { return GetComboValue(_cmbSimd); } }
        public string SelectedBatchComboValue { get { return GetComboValue(_cmbBatch); } }
        public string CurrentHeaderVersionText { get { return _txtHeaderVersion != null ? _txtHeaderVersion.Text : string.Empty; } }
        internal ScrollViewer GuideBodyScroll { get { return _guideBodyScroll; } }
        internal SettingRowControl RowQueue { get { return _rowQueue; } }
        internal SettingRowControl RowBatch { get { return _rowBatch; } }

        public MainWindow(string repoRoot, uint showMeMessageId, bool headlessMode)
            : this(repoRoot, showMeMessageId, headlessMode, CustomPresetStore.DefaultSubKey)
        {
        }

        public MainWindow(string repoRoot, uint showMeMessageId, bool headlessMode, string customPresetSubKey)
        {
            _repoRoot = repoRoot;
            _packagedDriverVersion = DriverService.ReadPackagedDriverVersion(_repoRoot);
            _showMeMessageId = showMeMessageId;
            _headlessMode = headlessMode;
            _customPresetSubKey = string.IsNullOrEmpty(customPresetSubKey) ? CustomPresetStore.DefaultSubKey : customPresetSubKey;
            _savedCustomPreset = CustomPresetStore.Load(_customPresetSubKey);

            UiTheme.ApplyWindowDefaults(this, "NU-DDC 非公式コントロールパネル", 1180, 780, 1040, 680);
            WindowStartupLocation = WindowStartupLocation.CenterScreen;

            _rootContent = BuildMainLayout();
            ScrollViewer hostScroll = new ScrollViewer();
            hostScroll.HorizontalScrollBarVisibility = ScrollBarVisibility.Auto;
            hostScroll.VerticalScrollBarVisibility = ScrollBarVisibility.Auto;
            hostScroll.Background = UiTheme.CanvasBg;
            hostScroll.Focusable = false;
            hostScroll.Content = _rootContent;
            hostScroll.SizeChanged += delegate
            {
                double vw = hostScroll.ViewportWidth;
                double vh = hostScroll.ViewportHeight;
                if (vw > 0.0 && vh > 0.0)
                {
                    _rootContent.Width = (vw < 1024.0) ? 1024.0 : vw;
                    _rootContent.Height = (vh < 650.0) ? 650.0 : vh;
                }
            };
            Content = hostScroll;

            UpdateCustomPresetCardVisuals();
            ShowGuide(GuideCatalog.DefaultWelcome);
            UpdateAllInteractiveStates();

            PreviewKeyDown += delegate(object s, KeyEventArgs e)
            {
                if (HandleMainKeyAction(e.Key, e.IsRepeat, Keyboard.Modifiers))
                {
                    e.Handled = true;
                }
            };

            if (!_headlessMode)
            {
                Loaded += OnMainLoaded;
                Closing += OnMainClosing;
                StateChanged += delegate { OnMonitorWindowStateChanged(); };
                if (Application.Current != null)
                {
                    Application.Current.SessionEnding += OnAppSessionEnding;
                    _sessionEndingHooked = true;
                }
            }
        }

        public void SetSavedCustomPresetForTest(CustomPresetData preset)
        {
            _savedCustomPreset = preset;
            UpdateCustomPresetCardVisuals();
            UpdatePresetHighlight(_lastStatus);
        }

        public void SetPreferCustomCardHighlightForTest(bool prefer)
        {
            _preferCustomCardHighlight = prefer;
            UpdatePresetHighlight(_lastStatus);
        }

        internal bool HandleMainKeyAction(Key key, bool isRepeat, ModifierKeys modifiers)
        {
            if (key == Key.F5 && modifiers == ModifierKeys.None)
            {
                if (!isRepeat)
                {
                    if (RefreshActionForTest != null) { RefreshActionForTest(); }
                    else { StartRefreshStatus(false); }
                }
                return true;
            }
            return false;
        }

        protected override void OnSourceInitialized(EventArgs e)
        {
            base.OnSourceInitialized(e);
            if (_showMeMessageId != 0U)
            {
                _hwndSource = HwndSource.FromVisual(this) as HwndSource;
                if (_hwndSource != null)
                {
                    _hwndSource.AddHook(WndProcHook);
                    NativeMethods.AllowWindowMessageAcrossUipi(_hwndSource.Handle, _showMeMessageId);
                }
            }
        }

        private IntPtr WndProcHook(IntPtr hwnd, int msg, IntPtr wParam, IntPtr lParam, ref bool handled)
        {
            if (_showMeMessageId != 0U && msg == (int)_showMeMessageId)
            {
                if (WindowState == WindowState.Minimized) { WindowState = WindowState.Normal; }
                Activate();
                NativeMethods.SetForegroundWindow(hwnd);
                handled = true;
            }
            return IntPtr.Zero;
        }

        // =====================================================================
        // Layout Construction (Zero Tabs, Zero Main Scrolling, Crisp Light Cards)
        // =====================================================================
        private Grid BuildMainLayout()
        {
            Grid root = new Grid();
            root.Background = UiTheme.CanvasBg;
            UiTheme.ApplyElementDefaults(root);
            root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto }); // Top Header Bar
            root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) }); // Body
            root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(28) }); // Bottom Status Bar

            Border header = BuildTopHeaderBar();
            Grid.SetRow(header, 0);
            root.Children.Add(header);

            Grid body = BuildMainBody();
            Grid.SetRow(body, 1);
            root.Children.Add(body);

            Border statusBar = BuildBottomStatusBar();
            Grid.SetRow(statusBar, 2);
            root.Children.Add(statusBar);

            return root;
        }

        private Border BuildTopHeaderBar()
        {
            Border bar = new Border();
            bar.Background = UiTheme.CardBg;
            bar.BorderBrush = UiTheme.CardBorder;
            bar.BorderThickness = new Thickness(0, 0, 0, 1);
            bar.Padding = new Thickness(14, 9, 14, 9);

            Grid g = new Grid();
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto }); // Brand
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto }); // Divider
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) }); // Status Pills
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto }); // 3 Action Buttons

            // Brand
            StackPanel brand = new StackPanel { VerticalAlignment = VerticalAlignment.Center };
            brand.Children.Add(new TextBlock
            {
                Text = "NU-DDC 非公式ドライバ",
                FontSize = 15,
                FontWeight = FontWeights.Bold,
                Foreground = UiTheme.TextPrimary
            });
            StackPanel subRow = new StackPanel
            {
                Orientation = Orientation.Horizontal,
                VerticalAlignment = VerticalAlignment.Center,
                Margin = new Thickness(1, 1, 0, 0)
            };
            subRow.Children.Add(new TextBlock
            {
                Text = "コントロールパネル",
                FontSize = 10.5,
                Foreground = UiTheme.TextMuted,
                VerticalAlignment = VerticalAlignment.Center
            });
            _badgeVersion = new Border
            {
                Background = UiTheme.NeutralPillBg,
                BorderBrush = UiTheme.NeutralPillBorder,
                BorderThickness = UiTheme.Thickness1,
                CornerRadius = new CornerRadius(4),
                Padding = new Thickness(5, 0.5, 5, 0.5),
                Margin = new Thickness(6, 0, 0, 0),
                VerticalAlignment = VerticalAlignment.Center,
                SnapsToDevicePixels = true
            };
            _txtHeaderVersion = new TextBlock
            {
                Text = "v" + _packagedDriverVersion,
                FontSize = 10.2,
                FontWeight = FontWeights.SemiBold,
                Foreground = UiTheme.TextSecondary,
                VerticalAlignment = VerticalAlignment.Center
            };
            _badgeVersion.Child = _txtHeaderVersion;
            subRow.Children.Add(_badgeVersion);
            brand.Children.Add(subRow);
            Grid.SetColumn(brand, 0);
            g.Children.Add(brand);

            // Hairline separator
            Border sep = new Border
            {
                Width = 1,
                Height = 30,
                Background = UiTheme.CardBorder,
                Margin = new Thickness(14, 0, 14, 0),
                VerticalAlignment = VerticalAlignment.Center
            };
            Grid.SetColumn(sep, 1);
            g.Children.Add(sep);

            // 3 Crisp Status Pills
            WrapPanel pills = new WrapPanel
            {
                Orientation = Orientation.Horizontal,
                VerticalAlignment = VerticalAlignment.Center
            };

            _pillDriver = UiTheme.CreatePill(out _txtPillDriver, "● 状態確認中...", UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder, 11.5);
            _pillDriver.Margin = new Thickness(0, 2, 7, 2);

            _pillStream = UiTheme.CreatePill(out _txtPillStream, "待機中", UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder, 11.5);
            _pillStream.Margin = new Thickness(0, 2, 7, 2);

            _pillDropout = UiTheme.CreatePill(out _txtPillDropout, "音切れ: 0回（正常）", UiTheme.GreenText, UiTheme.GreenBg, UiTheme.GreenBorder, 11.5);
            _pillDropout.Margin = new Thickness(0, 2, 0, 2);

            pills.Children.Add(_pillDriver);
            pills.Children.Add(_pillStream);
            pills.Children.Add(_pillDropout);
            Grid.SetColumn(pills, 2);
            g.Children.Add(pills);

            // Right: 2 Clean Light Buttons
            StackPanel btns = new StackPanel
            {
                Orientation = Orientation.Horizontal,
                VerticalAlignment = VerticalAlignment.Center,
                Margin = new Thickness(10, 0, 0, 0)
            };

            _btnRefresh = UiTheme.CreateStyledButton("状態更新", "LightButtonStyle", 30);
            _btnRefresh.Margin = new Thickness(0, 0, 7, 0);
            _btnRefresh.Click += OnRefreshClicked;

            _btnOpenDiag = UiTheme.CreateStyledButton("診断・ログ", "LightButtonStyle", 30);
            _btnOpenDiag.Click += delegate { OpenDiagnosticsWindow(true); };

            btns.Children.Add(_btnRefresh);
            btns.Children.Add(_btnOpenDiag);
            Grid.SetColumn(btns, 3);
            g.Children.Add(btns);

            bar.Child = g;
            return bar;
        }

        private Grid BuildMainBody()
        {
            Grid body = new Grid();
            body.Margin = new Thickness(10, 10, 10, 10);
            body.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(0.33, GridUnitType.Star), MinWidth = 342, MaxWidth = 375 });
            body.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(8) });
            body.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(0.67, GridUnitType.Star) });

            Grid leftCol = BuildLeftColumn();
            Grid.SetColumn(leftCol, 0);
            body.Children.Add(leftCol);

            Grid rightCol = BuildRightColumn();
            Grid.SetColumn(rightCol, 2);
            body.Children.Add(rightCol);

            return body;
        }

        private Grid BuildLeftColumn()
        {
            Grid left = new Grid();
            left.RowDefinitions.Add(new RowDefinition { Height = new GridLength(0.88, GridUnitType.Star) });
            left.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1.12, GridUnitType.Star) });
            left.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });

            // Card 1: ドライバの切替
            Border drvCard = UiTheme.CreateCard(new Thickness(12, 8, 12, 8));
            drvCard.Margin = new Thickness(0, 0, 0, 8);

            Grid drvGrid = new Grid();
            drvGrid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            drvGrid.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
            drvGrid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });

            TextBlock drvHeader = new TextBlock { Text = "ドライバの切替", FontSize = 13, FontWeight = FontWeights.Bold, Foreground = UiTheme.TitleDark, Margin = new Thickness(0, 0, 0, 6) };
            Grid.SetRow(drvHeader, 0);
            drvGrid.Children.Add(drvHeader);

            UniformGrid drvStack = new UniformGrid { Columns = 1, Rows = 3 };

            _cardDriverHybrid = new SelectableCard("Hybrid版（おすすめ）", "WASAPI + ASIO 全アプリ対応", false);
            _cardDriverHybrid.Margin = new Thickness(0, 0, 0, 4);
            _cardDriverHybrid.ActionTag = DriverSwitchTarget.Hybrid;
            _cardDriverHybrid.Clicked += OnDriverCardClicked;
            AttachGuideHover(_cardDriverHybrid, "driver-hybrid");

            _cardDriverAsio = new SelectableCard("Direct版（WASAPIなし）", "ASIO特化・最軽量", false);
            _cardDriverAsio.Margin = new Thickness(0, 0, 0, 4);
            _cardDriverAsio.ActionTag = DriverSwitchTarget.AsioOnly;
            _cardDriverAsio.Clicked += OnDriverCardClicked;
            AttachGuideHover(_cardDriverAsio, "driver-asio");

            _cardDriverUninstall = new SelectableCard("元に戻す（アンインストール）", "削除して標準・元の環境へ戻す", false);
            _cardDriverUninstall.ActionTag = DriverSwitchTarget.UninstallRollback;
            _cardDriverUninstall.Clicked += OnDriverCardClicked;
            AttachGuideHover(_cardDriverUninstall, "driver-uninstall");

            drvStack.Children.Add(_cardDriverHybrid);
            drvStack.Children.Add(_cardDriverAsio);
            drvStack.Children.Add(_cardDriverUninstall);
            Grid.SetRow(drvStack, 1);
            drvGrid.Children.Add(drvStack);

            _txtDriverHelper = new TextBlock
            {
                Text = "音楽を止めてから選択（要テスト署名モード・無保証）",
                FontSize = 10.8,
                Foreground = UiTheme.TextMuted,
                Margin = new Thickness(1, 5, 0, 0),
                TextTrimming = TextTrimming.CharacterEllipsis
            };
            Grid.SetRow(_txtDriverHelper, 2);
            drvGrid.Children.Add(_txtDriverHelper);

            drvCard.Child = drvGrid;
            Grid.SetRow(drvCard, 0);
            left.Children.Add(drvCard);

            // Card 2: 音質モード (2x2 built-in + 5th full-width カスタム（マイ設定）)
            Border presetCard = UiTheme.CreateCard(new Thickness(12, 8, 12, 8));
            presetCard.Margin = new Thickness(0, 0, 0, 8);

            Grid presetGrid = new Grid();
            presetGrid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            presetGrid.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
            presetGrid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });

            DockPanel presetHead = new DockPanel { Margin = new Thickness(0, 0, 0, 6), LastChildFill = true };

            StackPanel presetHeadRight = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center };
            TextBlock unusedCustomPill;
            _pillPresetCustom = UiTheme.CreatePill(out unusedCustomPill, "カスタム", UiTheme.AccentBlueDark, UiTheme.AccentSoftBg, UiTheme.GuideBorder, 10.2);
            _pillPresetCustom.Padding = new Thickness(6, 1, 6, 1);
            _pillPresetCustom.Margin = new Thickness(0, 0, 5, 0);
            _pillPresetCustom.Visibility = Visibility.Collapsed;
            presetHeadRight.Children.Add(_pillPresetCustom);

            _btnSaveCustomPreset = UiTheme.CreateStyledButton("現在設定をカスタム保存", "LightButtonStyle", 24);
            _btnSaveCustomPreset.FontSize = 10.8;
            _btnSaveCustomPreset.Padding = new Thickness(8, 0, 8, 0);
            _btnSaveCustomPreset.Click += OnSaveCustomPresetClicked;
            AttachGuideHover(_btnSaveCustomPreset, "preset-custom-save");
            presetHeadRight.Children.Add(_btnSaveCustomPreset);

            DockPanel.SetDock(presetHeadRight, Dock.Right);
            presetHead.Children.Add(presetHeadRight);

            StackPanel pTitleStack = new StackPanel { Orientation = Orientation.Vertical, VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 6, 0) };
            pTitleStack.Children.Add(new TextBlock { Text = "音質モード", FontSize = 13, FontWeight = FontWeights.Bold, Foreground = UiTheme.TitleDark });
            pTitleStack.Children.Add(new TextBlock { Text = "再生中にそのまま変更OK", FontSize = 10.5, Foreground = UiTheme.LabelJaText, Margin = new Thickness(0, 0.5, 0, 0) });
            presetHead.Children.Add(pTitleStack);
            Grid.SetRow(presetHead, 0);
            presetGrid.Children.Add(presetHead);

            Grid presetCardsGrid = new Grid();
            presetCardsGrid.RowDefinitions.Add(new RowDefinition { Height = new GridLength(2, GridUnitType.Star) });
            presetCardsGrid.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });

            UniformGrid pTiles = new UniformGrid { Columns = 2, Rows = 2 };

            _cardPresetUltraQuiet = CreatePresetCard("極限静音（おすすめ）", "ノイズ最小・最静粛", "ultra-quiet", "preset-ultra-quiet", new Thickness(0, 0, 3, 3));
            _cardPresetBalanced = CreatePresetCard("バランス", "静音と応答の両立", "balanced", "preset-balanced", new Thickness(3, 0, 0, 3));
            _cardPresetLowLatency = CreatePresetCard("低遅延", "反応スピード重視", "low-latency", "preset-low-latency", new Thickness(0, 3, 3, 0));
            _cardPresetCompat = CreatePresetCard("互換・比較用", "標準挙動との比較用", "compat", "preset-compat", new Thickness(3, 3, 0, 0));

            pTiles.Children.Add(_cardPresetUltraQuiet);
            pTiles.Children.Add(_cardPresetBalanced);
            pTiles.Children.Add(_cardPresetLowLatency);
            pTiles.Children.Add(_cardPresetCompat);
            Grid.SetRow(pTiles, 0);
            presetCardsGrid.Children.Add(pTiles);

            _cardPresetCustom = new SelectableCard("カスタム（マイ設定）", "未保存 — 右上のボタンで現在の15項目を登録", true);
            _cardPresetCustom.Margin = new Thickness(0, 6, 0, 0);
            _cardPresetCustom.ActionTag = "custom";
            _cardPresetCustom.Clicked += OnCustomPresetCardClicked;
            AttachGuideHover(_cardPresetCustom, "preset-custom");
            Grid.SetRow(_cardPresetCustom, 1);
            presetCardsGrid.Children.Add(_cardPresetCustom);

            Grid.SetRow(presetCardsGrid, 1);
            presetGrid.Children.Add(presetCardsGrid);

            _chkPresetAutoBuffer = new CheckBox();
            _chkPresetAutoBuffer.Style = (Style)UiTheme.GetSharedResources()["LightCheckBoxStyle"];
            _chkPresetAutoBuffer.Content = "音質モードに合うASIOバッファも自動変更";
            _chkPresetAutoBuffer.Margin = new Thickness(1, 6, 0, 0);
            Grid.SetRow(_chkPresetAutoBuffer, 2);
            presetGrid.Children.Add(_chkPresetAutoBuffer);

            presetCard.Child = presetGrid;
            Grid.SetRow(presetCard, 1);
            left.Children.Add(presetCard);

            // Card 3: ASIO バッファサイズ
            Border bufCard = UiTheme.CreateCard(new Thickness(12, 8, 12, 8));
            AttachGuideHover(bufCard, "asio-buffer");

            StackPanel bufStack = new StackPanel();
            bufStack.Children.Add(new TextBlock { Text = "ASIO バッファサイズ", FontSize = 13, FontWeight = FontWeights.Bold, Foreground = UiTheme.TitleDark, Margin = new Thickness(0, 0, 0, 6) });

            Grid bufRow = new Grid();
            bufRow.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            bufRow.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });

            _cmbAsioBuffer = UiTheme.CreateLightCombo(new ComboItem[]
            {
                new ComboItem("自動・標準（迷ったらこれ）", "auto"),
                new ComboItem("自動・URB同期（音楽鑑賞おすすめ）", "harmonic"),
                new ComboItem("自動・URB同期 長め（超静音）", "harmonic-long"),
                new ComboItem("低遅延（256・動画 / ゲーム向け）", "256"),
                new ComboItem("標準固定（1024・比較用）", "1024"),
                new ComboItem("最大固定（8192・超静音比較用）", "8192")
            }, 0);
            _cmbAsioBuffer.Height = 30;
            AttachGuideHover(_cmbAsioBuffer, "asio-buffer");
            Grid.SetColumn(_cmbAsioBuffer, 0);
            bufRow.Children.Add(_cmbAsioBuffer);

            _btnApplyBuffer = UiTheme.CreateStyledButton("適用", "PrimaryButtonStyle", 30);
            _btnApplyBuffer.Width = 66;
            _btnApplyBuffer.Margin = new Thickness(8, 0, 0, 0);
            _btnApplyBuffer.Click += OnApplyBufferClicked;
            Grid.SetColumn(_btnApplyBuffer, 1);
            bufRow.Children.Add(_btnApplyBuffer);

            bufStack.Children.Add(bufRow);
            bufStack.Children.Add(new TextBlock
            {
                Text = "曲の周波数に合わせて自動調整します（次回ASIO再生から反映）",
                FontSize = 11,
                Foreground = UiTheme.TextMuted,
                Margin = new Thickness(1, 6, 0, 0),
                TextTrimming = TextTrimming.CharacterEllipsis
            });

            bufCard.Child = bufStack;
            Grid.SetRow(bufCard, 2);
            left.Children.Add(bufCard);

            return left;
        }

        private SelectableCard CreatePresetCard(string title, string sub, string presetId, string guideKey, Thickness margin)
        {
            SelectableCard card = new SelectableCard(title, sub, true, true);
            card.Margin = margin;
            card.ActionTag = presetId + "|" + title;
            card.Clicked += OnPresetCardClicked;
            AttachGuideHover(card, guideKey);
            return card;
        }

        private Grid BuildRightColumn()
        {
            Grid right = new Grid();
            right.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto }); // 15 Settings Card
            right.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star), MinHeight = 150 }); // Always-Visible Guide Panel

            Border settingsCard = Build15SettingsCard();
            settingsCard.Margin = new Thickness(0, 0, 0, 8);
            Grid.SetRow(settingsCard, 0);
            right.Children.Add(settingsCard);

            Border guideCard = BuildGuidePanelCard();
            Grid.SetRow(guideCard, 1);
            right.Children.Add(guideCard);

            return right;
        }

        private Border Build15SettingsCard()
        {
            Border card = UiTheme.CreateCard(new Thickness(8, 8, 8, 8));
            StackPanel stack = new StackPanel();

            // Header row
            DockPanel header = new DockPanel { Margin = new Thickness(0, 0, 0, 5) };

            StackPanel headRight = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center };
            _pillTuneStatus = UiTheme.CreatePill(out _txtPillTuneStatus, "全項目ダイレクト適用", UiTheme.GreenText, UiTheme.GreenBg, UiTheme.GreenBorder, 10.5);
            _pillTuneStatus.Padding = new Thickness(8, 2, 8, 2);
            _pillTuneStatus.Margin = new Thickness(0, 0, 8, 0);
            headRight.Children.Add(_pillTuneStatus);

            _btnReloadTuning = UiTheme.CreateStyledButton("現在値に戻す", "LightButtonStyle", 25);
            _btnReloadTuning.FontSize = 11;
            _btnReloadTuning.Padding = new Thickness(9, 0, 9, 0);
            _btnReloadTuning.Click += OnRefreshClicked;
            headRight.Children.Add(_btnReloadTuning);

            DockPanel.SetDock(headRight, Dock.Right);
            header.Children.Add(headRight);

            StackPanel headLeft = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center };
            headLeft.Children.Add(new TextBlock { Text = "詳細設定", FontSize = 13, FontWeight = FontWeights.Bold, Foreground = UiTheme.TitleDark, VerticalAlignment = VerticalAlignment.Center });
            headLeft.Children.Add(new TextBlock { Text = "（全15項目・再生中に1クリック即反映）", FontSize = 11.2, Foreground = UiTheme.LabelJaText, VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(2, 1, 0, 0) });
            header.Children.Add(headLeft);

            stack.Children.Add(header);

            // Subtle divider
            stack.Children.Add(new Border { Height = 1, Background = UiTheme.Hairline, Margin = new Thickness(0, 0, 0, 4) });

            // 8 rows x 2 columns grid (ALL 15 items visible with ZERO scroll!)
            Grid grid = new Grid();
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(0.945, GridUnitType.Star) });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(6) });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1.055, GridUnitType.Star) });
            for (int r = 0; r < 8; r++)
            {
                grid.RowDefinitions.Add(new RowDefinition { Height = new GridLength(32) });
            }

            // Left column: 8 rows (rows 0..7; Pacing stays in its original row 6 slot, StartMode in row 7)
            _togZeroCopy = CreateToggle("--zerocopy", "ON", "1", "OFF", "0");
            _togFbAlign = CreateToggle("--fb-align", "ON", "1", "OFF", "0");
            _togFbSparse = CreateToggle("--fb-sparse", "ON", "1", "OFF", "0");
            _togChainedMdl = CreateToggle("--chained-mdl", "ON", "1", "OFF", "0");
            _togPpmCache = CreateToggle("--ppm-cache", "ON", "1", "OFF", "0");
            _togFbFilter = CreateToggle("--fb-filter", "高精度", "ultra-pure", "標準", "legacy");
            _cmbPacing = CreateTuneCombo("--pacing", new ComboItem[]
            {
                new ComboItem("高精度 (推奨)", "ds"),
                new ComboItem("集中配分 (Blk16)", "blk16"),
                new ComboItem("標準 (従来)", "simple")
            }, 0);
            _togStartMode = CreateToggle("--start", "厳密", "explicit", "自動", "asap");

            _rowZeroCopy = AddSettingRow(grid, 0, 0, "zerocopy", "Zero-Copy DMA", "メモリ直結", _togZeroCopy);
            AddSettingRow(grid, 1, 0, "fb-align", "FB Phase Align", "送受信統一", _togFbAlign);
            _rowFbSparse = AddSettingRow(grid, 2, 0, "fb-sparse", "Sparse FB", "省通信 62.5Hz", _togFbSparse);
            _rowChainedMdl = AddSettingRow(grid, 3, 0, "chained-mdl", "Chained MDL", "途切れなし転送", _togChainedMdl);
            AddSettingRow(grid, 4, 0, "ppm-cache", "PPM Cache", "曲頭クロック記憶", _togPpmCache);
            AddSettingRow(grid, 5, 0, "fb-filter", "FB Filter", "クロック揺らぎ除去", _togFbFilter);
            _rowPacing = AddSettingRow(grid, 6, 0, "pacing", "Pacing", "サンプル配分方式", _cmbPacing);
            AddSettingRow(grid, 7, 0, "start", "StartMode", "送信タイミング", _togStartMode);

            // Right column: 7 Multi-Option ComboBoxes (rows 0..6, original layout preserved)
            _cmbUrbMs = CreateTuneCombo("--urb", new ComboItem[]
            {
                new ComboItem("1 ms", "1"),
                new ComboItem("2 ms", "2"),
                new ComboItem("4 ms", "4"),
                new ComboItem("8 ms", "8"),
                new ComboItem("16 ms (推奨)", "16")
            }, 4, 136);
            _cmbQueue = CreateTuneCombo("--queue", new ComboItem[]
            {
                new ComboItem("2", "2"),
                new ComboItem("3 (推奨)", "3"),
                new ComboItem("4", "4"),
                new ComboItem("5", "5"),
                new ComboItem("6", "6")
            }, 1, 136);
            _cmbFbUrb = CreateTuneCombo("--fb-urb", new ComboItem[]
            {
                new ComboItem("自動 (推奨)", "auto"),
                new ComboItem("4 ms", "4"),
                new ComboItem("8 ms", "8"),
                new ComboItem("16 ms", "16")
            }, 0, 136);
            _cmbIirK = CreateTuneCombo("--k", new ComboItem[]
            {
                new ComboItem("0 (最速)", "0"),
                new ComboItem("1", "1"),
                new ComboItem("2 (速い)", "2"),
                new ComboItem("3", "3"),
                new ComboItem("4", "4"),
                new ComboItem("5", "5"),
                new ComboItem("6 (推奨)", "6"),
                new ComboItem("7 (最滑らか)", "7")
            }, 6, 136);
            _cmbSimd = CreateTuneCombo("--simd", new ComboItem[]
            {
                new ComboItem("SSE2-NT (推奨・直書)", "sse2-nt"),
                new ComboItem("SSE2 (通常)", "sse2"),
                new ComboItem("0-SIMD (純整数)", "no-simd"),
                new ComboItem("0-SIMD-NT (純整数直書)", "no-simd-nt"),
                new ComboItem("AVX2 (比較用)", "avx2")
            }, 0, 136);
            _cmbBatch = CreateTuneCombo("--batch", new ComboItem[]
            {
                new ComboItem("1x (通常・推奨)", "1"),
                new ComboItem("2x (まとめ・再生専用)", "2"),
                new ComboItem("4x (まとめ・再生専用)", "4"),
                new ComboItem("8x (最大・再生専用)", "8")
            }, 0, 136);
            _cmbPrerollMs = CreateTuneCombo("--preroll", new ComboItem[]
            {
                new ComboItem("0 ms (なし)", "0"),
                new ComboItem("15 ms", "15"),
                new ComboItem("30 ms", "30"),
                new ComboItem("40 ms (推奨)", "40"),
                new ComboItem("50 ms", "50"),
                new ComboItem("80 ms", "80"),
                new ComboItem("100 ms", "100"),
                new ComboItem("200 ms", "200")
            }, 3, 136);

            _rowUrbMs = AddSettingRow(grid, 0, 2, "urb", "URB Length", "USB転送間隔", _cmbUrbMs);
            _rowQueue = AddSettingRow(grid, 1, 2, "queue", "URB Queue", "同時転送本数", _cmbQueue);
            AddSettingRow(grid, 2, 2, "fb-urb", "FB URB", "速度確認間隔", _cmbFbUrb);
            AddSettingRow(grid, 3, 2, "k", "IIR Shift K", "速度追従滑らかさ", _cmbIirK);
            AddSettingRow(grid, 4, 2, "simd", "ASIO SIMD", "ASIO変換命令", _cmbSimd);
            _rowBatch = AddSettingRow(grid, 5, 2, "batch", "ASIO Batch", "まとめ補充", _cmbBatch);
            _rowPrerollMs = AddSettingRow(grid, 6, 2, "preroll", "Rate Preroll", "レート切替無音", _cmbPrerollMs);

            // Subtle vertical divider between Left 8 and Right 7
            Border vSep = new Border
            {
                Width = 1,
                Background = UiTheme.Hairline,
                HorizontalAlignment = HorizontalAlignment.Center,
                Margin = new Thickness(0, 2, 0, 2)
            };
            Grid.SetColumn(vSep, 1);
            Grid.SetRowSpan(vSep, 8);
            grid.Children.Add(vSep);

            stack.Children.Add(grid);

            // Hairline separator + Advanced Dedicated-Core NO-MMCSS opt-in strip (strictly above Crystal Lock)
            stack.Children.Add(new Border { Height = 1, Background = UiTheme.Hairline, Margin = new Thickness(0, 4, 0, 3) });

            _rowNoMmcss = new Border
            {
                Height = 29,
                Background = UiTheme.Transparent,
                BorderBrush = UiTheme.Transparent,
                BorderThickness = UiTheme.Thickness1,
                CornerRadius = new CornerRadius(5),
                Padding = new Thickness(7, 2, 7, 2),
                Margin = new Thickness(0, 0, 0, 2),
                Cursor = Cursors.Hand,
                Focusable = false,
                SnapsToDevicePixels = true
            };
            DockPanel nmDock = new DockPanel { LastChildFill = true };

            StackPanel nmRight = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center };
            _pillNoMmcss = UiTheme.CreatePill(out _txtPillNoMmcss, "既定OFF（安全）", UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder, 10.4);
            _pillNoMmcss.Padding = new Thickness(7, 1.5, 7, 1.5);
            _pillNoMmcss.Margin = new Thickness(0, 0, 7, 0);
            _pillNoMmcss.VerticalAlignment = VerticalAlignment.Center;
            nmRight.Children.Add(_pillNoMmcss);

            _togNoMmcss = new SegmentedToggle("no-mmcss", "ON", "1", "OFF", "0");
            _togNoMmcss.Width = 92;
            _togNoMmcss.Height = 23;
            _togNoMmcss.SetValueSilent("0");
            _togNoMmcss.ValueChanged += OnNoMmcssToggleChanged;
            nmRight.Children.Add(_togNoMmcss);

            DockPanel.SetDock(nmRight, Dock.Right);
            nmDock.Children.Add(nmRight);

            StackPanel nmLeft = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 8, 0) };
            Border advTag = new Border
            {
                Background = UiTheme.AmberBg,
                BorderBrush = UiTheme.AmberBorder,
                BorderThickness = UiTheme.Thickness1,
                CornerRadius = new CornerRadius(4),
                Padding = new Thickness(5, 0.5, 5, 0.5),
                Margin = new Thickness(0, 0, 7, 0),
                VerticalAlignment = VerticalAlignment.Center
            };
            advTag.Child = new TextBlock { Text = "上級者向", FontSize = 10.0, FontWeight = FontWeights.Bold, Foreground = UiTheme.AmberText };
            nmLeft.Children.Add(advTag);

            _txtNoMmcssLabel = new TextBlock { VerticalAlignment = VerticalAlignment.Center, TextTrimming = TextTrimming.CharacterEllipsis };
            _txtNoMmcssLabel.Inlines.Add(new Run("隔離コア限定 NO-MMCSS") { FontSize = 12.2, FontWeight = FontWeights.Bold, Foreground = UiTheme.TitleDark });
            _txtNoMmcssLabel.Inlines.Add(new Run("（オプトイン）") { FontSize = 11.4, FontWeight = FontWeights.SemiBold, Foreground = UiTheme.TitleNavy });
            _txtNoMmcssLabel.Inlines.Add(new Run("  単一コア自動追従") { FontSize = 10.5, Foreground = UiTheme.TextMuted });
            nmLeft.Children.Add(_txtNoMmcssLabel);

            nmDock.Children.Add(nmLeft);
            _rowNoMmcss.Child = nmDock;

            Action highlightNoMmcss = delegate
            {
                HighlightSettingRow(null);
                SetNoMmcssRowHighlighted(true);
                ShowGuideByKey("no-mmcss");
            };
            _rowNoMmcss.MouseEnter += delegate { highlightNoMmcss(); };
            _rowNoMmcss.MouseLeftButtonDown += delegate { highlightNoMmcss(); };
            _rowNoMmcss.GotKeyboardFocus += delegate { highlightNoMmcss(); };
            _togNoMmcss.MouseEnter += delegate { highlightNoMmcss(); };
            _togNoMmcss.GotKeyboardFocus += delegate { highlightNoMmcss(); };
            stack.Children.Add(_rowNoMmcss);

            // Auto-linked Dual-Stage Adaptive Crystal Lock live indicator strip (strictly below NO-MMCSS)
            _rowCrystalLock = new Border
            {
                Height = 29,
                Background = UiTheme.Transparent,
                BorderBrush = UiTheme.Transparent,
                BorderThickness = UiTheme.Thickness1,
                CornerRadius = new CornerRadius(5),
                Padding = new Thickness(7, 2, 7, 2),
                Cursor = Cursors.Hand,
                Focusable = true,
                SnapsToDevicePixels = true
            };
            DockPanel clDock = new DockPanel { LastChildFill = true };

            _pillCrystalLock = UiTheme.CreatePill(out _txtPillCrystalLock, "確認中...", UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder, 10.6);
            _pillCrystalLock.Padding = new Thickness(8, 1.5, 8, 1.5);
            _pillCrystalLock.VerticalAlignment = VerticalAlignment.Center;
            DockPanel.SetDock(_pillCrystalLock, Dock.Right);
            clDock.Children.Add(_pillCrystalLock);

            StackPanel clLeft = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 8, 0) };
            Border autoTag = new Border
            {
                Background = UiTheme.AccentSoftBg,
                BorderBrush = UiTheme.GuideBorder,
                BorderThickness = UiTheme.Thickness1,
                CornerRadius = new CornerRadius(4),
                Padding = new Thickness(5, 0.5, 5, 0.5),
                Margin = new Thickness(0, 0, 7, 0),
                VerticalAlignment = VerticalAlignment.Center
            };
            autoTag.Child = new TextBlock { Text = "自動連動", FontSize = 10.0, FontWeight = FontWeights.Bold, Foreground = UiTheme.AccentBlueDark };
            clLeft.Children.Add(autoTag);

            _txtCrystalLockLabel = new TextBlock { VerticalAlignment = VerticalAlignment.Center, TextTrimming = TextTrimming.CharacterEllipsis };
            _txtCrystalLockLabel.Inlines.Add(new Run("Crystal Lock") { FontSize = 12.2, FontWeight = FontWeights.Bold, Foreground = UiTheme.TitleDark });
            _txtCrystalLockLabel.Inlines.Add(new Run("（2段階アダプティブ水晶ロック）") { FontSize = 11.6, FontWeight = FontWeights.SemiBold, Foreground = UiTheme.TitleNavy });
            _txtCrystalLockLabel.Inlines.Add(new Run("  FB Filter=高精度 & K≥1") { FontSize = 10.5, Foreground = UiTheme.TextMuted });
            clLeft.Children.Add(_txtCrystalLockLabel);

            clDock.Children.Add(clLeft);
            _rowCrystalLock.Child = clDock;

            _rowCrystalLock.MouseEnter += delegate
            {
                HighlightSettingRow(null);
                SetCrystalLockRowHighlighted(true);
                ShowGuideByKey("crystal-lock");
            };
            _rowCrystalLock.MouseLeftButtonDown += delegate
            {
                HighlightSettingRow(null);
                SetCrystalLockRowHighlighted(true);
                ShowGuideByKey("crystal-lock");
            };
            _rowCrystalLock.GotKeyboardFocus += delegate
            {
                HighlightSettingRow(null);
                SetCrystalLockRowHighlighted(true);
                ShowGuideByKey("crystal-lock");
            };
            stack.Children.Add(_rowCrystalLock);

            card.Child = stack;
            return card;
        }

        private SegmentedToggle CreateToggle(string cliFlag, string labelA, string valA, string labelB, string valB)
        {
            SegmentedToggle tog = new SegmentedToggle(cliFlag, labelA, valA, labelB, valB);
            tog.ValueChanged += OnSegmentedToggleChanged;
            return tog;
        }

        private ComboBox CreateTuneCombo(string cliFlag, ComboItem[] items, int defaultIndex)
        {
            return CreateTuneCombo(cliFlag, items, defaultIndex, 114);
        }

        private ComboBox CreateTuneCombo(string cliFlag, ComboItem[] items, int defaultIndex, double width)
        {
            ComboBox cb = UiTheme.CreateLightCombo(items, defaultIndex);
            cb.Width = width;
            cb.Height = 26;
            cb.FontSize = 11.2;
            cb.Tag = cliFlag;
            cb.SelectionChanged += OnTuneComboChanged;
            return cb;
        }

        private SettingRowControl AddSettingRow(Grid grid, int row, int col, string guideKey, string techName, string jaName, FrameworkElement inputControl)
        {
            SettingRowControl rowCtrl = new SettingRowControl(techName, jaName, inputControl);
            Grid.SetRow(rowCtrl, row);
            Grid.SetColumn(rowCtrl, col);
            grid.Children.Add(rowCtrl);
            _settingRows.Add(rowCtrl);

            MouseEventHandler onEnter = delegate
            {
                HighlightSettingRow(rowCtrl);
                ShowGuideByKey(guideKey);
            };
            KeyboardFocusChangedEventHandler onFocus = delegate
            {
                HighlightSettingRow(rowCtrl);
                ShowGuideByKey(guideKey);
            };
            rowCtrl.MouseEnter += onEnter;
            inputControl.MouseEnter += onEnter;
            inputControl.GotKeyboardFocus += onFocus;
            return rowCtrl;
        }

        private void AttachGuideHover(FrameworkElement elem, string guideKey)
        {
            elem.MouseEnter += delegate
            {
                HighlightSettingRow(null);
                ShowGuideByKey(guideKey);
            };
            elem.GotKeyboardFocus += delegate
            {
                HighlightSettingRow(null);
                ShowGuideByKey(guideKey);
            };
        }

        public void HighlightSettingRow(SettingRowControl target)
        {
            SetNoMmcssRowHighlighted(false);
            SetCrystalLockRowHighlighted(false);
            if (_activeHoverRow == target) { return; }
            if (_activeHoverRow != null) { _activeHoverRow.SetRowHighlighted(false); }
            _activeHoverRow = target;
            if (_activeHoverRow != null) { _activeHoverRow.SetRowHighlighted(true); }
        }

        internal void SetNoMmcssRowHighlighted(bool highlighted)
        {
            if (_noMmcssHovered == highlighted || _rowNoMmcss == null) { return; }
            _noMmcssHovered = highlighted;
            _rowNoMmcss.Background = highlighted ? UiTheme.AmberBg : UiTheme.Transparent;
            _rowNoMmcss.BorderBrush = highlighted ? UiTheme.AmberBorder : UiTheme.Transparent;
        }

        internal void SetCrystalLockRowHighlighted(bool highlighted)
        {
            if (_crystalLockHovered == highlighted || _rowCrystalLock == null) { return; }
            _crystalLockHovered = highlighted;
            _rowCrystalLock.Background = highlighted ? UiTheme.RowHoverBg : UiTheme.Transparent;
            _rowCrystalLock.BorderBrush = highlighted ? UiTheme.GuideBorder : UiTheme.Transparent;
        }

        private Border BuildGuidePanelCard()
        {
            Border outer = new Border();
            outer.Background = UiTheme.GuideBg;
            outer.BorderBrush = UiTheme.GuideBorder;
            outer.BorderThickness = UiTheme.Thickness1;
            outer.CornerRadius = new CornerRadius(6);
            outer.SnapsToDevicePixels = true;

            Grid split = new Grid();
            split.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(4) });
            split.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });

            Border stripe = new Border
            {
                Background = UiTheme.AccentBlue,
                CornerRadius = new CornerRadius(5, 0, 0, 5)
            };
            Grid.SetColumn(stripe, 0);
            split.Children.Add(stripe);

            Grid content = new Grid();
            content.Margin = new Thickness(13, 9, 13, 7);
            content.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            content.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
            content.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });

            // Guide Header
            DockPanel header = new DockPanel { Margin = new Thickness(0, 0, 0, 5) };

            Button btnOpenAllHelp = UiTheme.CreateStyledButton("全15項目の説明一覧", "LightButtonStyle", 25);
            btnOpenAllHelp.FontSize = 11.2;
            btnOpenAllHelp.Padding = new Thickness(10, 0, 10, 0);
            btnOpenAllHelp.Click += delegate { OpenHelpReferenceWindow(); };
            DockPanel.SetDock(btnOpenAllHelp, Dock.Right);
            header.Children.Add(btnOpenAllHelp);

            WrapPanel titleGroup = new WrapPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center };

            Border infoIcon = new Border
            {
                Width = 20,
                Height = 20,
                CornerRadius = new CornerRadius(10),
                Background = UiTheme.AccentBlue,
                Margin = new Thickness(0, 0, 8, 0),
                VerticalAlignment = VerticalAlignment.Center
            };
            infoIcon.Child = new TextBlock
            {
                Text = "i",
                FontSize = 12,
                FontWeight = FontWeights.Bold,
                Foreground = UiTheme.White,
                HorizontalAlignment = HorizontalAlignment.Center,
                VerticalAlignment = VerticalAlignment.Center
            };
            titleGroup.Children.Add(infoIcon);

            _txtGuideTitle = new TextBlock
            {
                FontSize = 13.8,
                FontWeight = FontWeights.Bold,
                Foreground = UiTheme.TitleDark,
                VerticalAlignment = VerticalAlignment.Center,
                Margin = new Thickness(0, 0, 8, 0)
            };
            titleGroup.Children.Add(_txtGuideTitle);

            _pillGuideRec = UiTheme.CreatePill(out _txtGuideRec, string.Empty, UiTheme.GreenText, UiTheme.GreenBg, UiTheme.GreenBorder, 11);
            _pillGuideRec.Padding = new Thickness(8, 1.5, 8, 1.5);
            titleGroup.Children.Add(_pillGuideRec);

            header.Children.Add(titleGroup);
            Grid.SetRow(header, 0);
            content.Children.Add(header);

            // Structured Guide Body (Large comfortable text, zero jargon; ScrollViewer guards high-DPI/shrunk windows)
            StackPanel bodyStack = new StackPanel { VerticalAlignment = VerticalAlignment.Top };

            bodyStack.Children.Add(BuildGuideRow("何をする設定？", UiTheme.AccentBlueDark, UiTheme.AccentSoftBg, out _txtGuideWhat));
            bodyStack.Children.Add(BuildGuideRow("音・安定性への影響", UiTheme.GreenText, UiTheme.GreenBg, out _txtGuideImpact));
            _rowGuideNote = BuildGuideRow("補足", UiTheme.AmberText, UiTheme.AmberBg, out _txtGuideNote);
            bodyStack.Children.Add(_rowGuideNote);

            _guideBodyScroll = new ScrollViewer
            {
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
                Focusable = false,
                Padding = new Thickness(0, 0, 2, 0),
                Content = bodyStack
            };

            Grid.SetRow(_guideBodyScroll, 1);
            content.Children.Add(_guideBodyScroll);

            Border tipSep = new Border
            {
                BorderBrush = UiTheme.GuideBorder,
                BorderThickness = new Thickness(0, 1, 0, 0),
                Padding = new Thickness(0, 4, 0, 0),
                Margin = new Thickness(0, 4, 0, 0)
            };
            tipSep.Child = new TextBlock
            {
                Text = "ヒント: 各項目にマウスを合わせると説明が切り替わり、ボタンやリストを選ぶと再生中のまま即反映されます。",
                FontSize = 11,
                Foreground = UiTheme.TextMuted,
                TextTrimming = TextTrimming.CharacterEllipsis
            };
            Grid.SetRow(tipSep, 2);
            content.Children.Add(tipSep);

            Grid.SetColumn(content, 1);
            split.Children.Add(content);
            outer.Child = split;
            return outer;
        }

        private static Grid BuildGuideRow(string badgeText, SolidColorBrush fg, SolidColorBrush bg, out TextBlock valueText)
        {
            Grid row = new Grid { Margin = new Thickness(0, 2.5, 0, 2.5) };
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(126) });
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });

            Border tag = new Border
            {
                Background = bg,
                CornerRadius = new CornerRadius(4),
                Padding = new Thickness(7, 2, 7, 2),
                HorizontalAlignment = HorizontalAlignment.Left,
                VerticalAlignment = VerticalAlignment.Top,
                Margin = new Thickness(0, 1, 8, 0)
            };
            tag.Child = new TextBlock { Text = badgeText, FontSize = 11.0, FontWeight = FontWeights.SemiBold, Foreground = fg };
            Grid.SetColumn(tag, 0);
            row.Children.Add(tag);

            valueText = new TextBlock
            {
                FontSize = 12.2,
                Foreground = UiTheme.TextPrimary,
                TextWrapping = TextWrapping.Wrap,
                LineHeight = 18,
                VerticalAlignment = VerticalAlignment.Center
            };
            Grid.SetColumn(valueText, 1);
            row.Children.Add(valueText);
            return row;
        }

        public void ShowGuideByKey(string key)
        {
            GuideEntry entry;
            if (!string.IsNullOrEmpty(key) && GuideCatalog.ByKey.TryGetValue(key, out entry))
            {
                ShowGuide(entry);
            }
        }

        public void ShowGuide(GuideEntry entry)
        {
            if (entry == null || _txtGuideTitle == null) { return; }
            if (ReferenceEquals(_currentGuideEntry, entry)) { return; }
            _currentGuideEntry = entry;
            if (_guideBodyScroll != null) { _guideBodyScroll.ScrollToTop(); }
            _currentGuideHeadingText = entry.BuildHeadingPlainText();
            _txtGuideTitle.Inlines.Clear();
            if (!string.IsNullOrEmpty(entry.TechName) && entry.TechNameFirst)
            {
                _txtGuideTitle.Inlines.Add(new Run(entry.TechName)
                {
                    FontSize = 13.8,
                    FontWeight = FontWeights.Bold,
                    Foreground = UiTheme.TitleDark
                });
                _txtGuideTitle.Inlines.Add(new Run("（" + entry.Title + "）")
                {
                    FontSize = 13.0,
                    FontWeight = FontWeights.SemiBold,
                    Foreground = UiTheme.TitleNavy
                });
            }
            else
            {
                _txtGuideTitle.Inlines.Add(new Run(entry.Title)
                {
                    FontSize = 13.8,
                    FontWeight = FontWeights.Bold,
                    Foreground = UiTheme.TitleDark
                });
                if (!string.IsNullOrEmpty(entry.TechName))
                {
                    _txtGuideTitle.Inlines.Add(new Run("（" + entry.TechName + "）")
                    {
                        FontSize = 12.8,
                        FontWeight = FontWeights.SemiBold,
                        Foreground = UiTheme.TitleNavy
                    });
                }
            }

            if (!string.IsNullOrEmpty(entry.RecommendedBadge))
            {
                bool isAmberRec = string.Equals(entry.Key, "no-mmcss", StringComparison.OrdinalIgnoreCase);
                UiTheme.SetPillVisual(
                    _pillGuideRec,
                    _txtGuideRec,
                    entry.RecommendedBadge,
                    isAmberRec ? UiTheme.AmberText : UiTheme.GreenText,
                    isAmberRec ? UiTheme.AmberBg : UiTheme.GreenBg,
                    isAmberRec ? UiTheme.AmberBorder : UiTheme.GreenBorder);
                _pillGuideRec.Visibility = Visibility.Visible;
            }
            else
            {
                _pillGuideRec.Visibility = Visibility.Collapsed;
            }

            _txtGuideWhat.Text = entry.WhatItDoes;
            _txtGuideImpact.Text = entry.ImpactText;
            if (!string.IsNullOrEmpty(entry.NoteText))
            {
                _txtGuideNote.Text = entry.NoteText;
                _rowGuideNote.Visibility = Visibility.Visible;
            }
            else
            {
                _txtGuideNote.Text = string.Empty;
                _rowGuideNote.Visibility = Visibility.Collapsed;
            }
        }

        private Border BuildBottomStatusBar()
        {
            Border bar = new Border();
            bar.Background = UiTheme.StatusBarBg;
            bar.BorderBrush = UiTheme.CardBorder;
            bar.BorderThickness = new Thickness(0, 1, 0, 0);
            bar.Padding = new Thickness(14, 0, 14, 0);

            DockPanel dock = new DockPanel { LastChildFill = true };

            Button btnBottomDiagLink = UiTheme.CreateStyledButton("診断・ログを開く ›", "LinkButtonStyle", 22);
            btnBottomDiagLink.VerticalAlignment = VerticalAlignment.Center;
            btnBottomDiagLink.Click += delegate { OpenDiagnosticsWindow(true); };
            DockPanel.SetDock(btnBottomDiagLink, Dock.Right);
            dock.Children.Add(btnBottomDiagLink);

            StackPanel left = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center };
            _dotBottomStatus = new Ellipse { Width = 7, Height = 7, Fill = UiTheme.GreenText, Margin = new Thickness(0, 0, 8, 0), VerticalAlignment = VerticalAlignment.Center };
            left.Children.Add(_dotBottomStatus);

            _txtBottomStatus = new TextBlock
            {
                Text = "準備完了",
                FontSize = 11.5,
                Foreground = UiTheme.TextSecondary,
                VerticalAlignment = VerticalAlignment.Center,
                TextTrimming = TextTrimming.CharacterEllipsis
            };
            left.Children.Add(_txtBottomStatus);
            dock.Children.Add(left);

            bar.Child = dock;
            return bar;
        }

        // =====================================================================
        // Sub-Window Launchers (Created ONLY when clicked)
        // =====================================================================
        private void OpenDiagnosticsWindow(bool showOpLog)
        {
            if (_closing) { return; }
            if (_diagWindow == null)
            {
                _diagWindow = new DiagnosticsWindow(this);
                _diagWindow.Owner = this;
                _diagWindow.Closed += delegate { _diagWindow = null; };
                _diagWindow.Show();
            }
            else
            {
                if (_diagWindow.WindowState == WindowState.Minimized) { _diagWindow.WindowState = WindowState.Normal; }
                _diagWindow.Activate();
            }
            _diagWindow.SelectView(showOpLog);
            SyncDiagWindowLiveVisual();
        }

        private void OpenHelpReferenceWindow()
        {
            if (_closing) { return; }
            if (_helpWindow == null)
            {
                _helpWindow = new HelpReferenceWindow();
                _helpWindow.Owner = this;
                _helpWindow.Closed += delegate { _helpWindow = null; };
                _helpWindow.Show();
            }
            else
            {
                if (_helpWindow.WindowState == WindowState.Minimized) { _helpWindow.WindowState = WindowState.Normal; }
                _helpWindow.Activate();
            }
        }

        // =====================================================================
        // Logging & Status Bar Helpers
        // =====================================================================
        public void SetStatusBarMessage(string message, SolidColorBrush dotBrush)
        {
            if (_closing) { return; }
            if (!Dispatcher.CheckAccess())
            {
                Dispatcher.BeginInvoke(new Action(delegate { SetStatusBarMessage(message, dotBrush); }));
                return;
            }
            string nextMsg = message ?? string.Empty;
            SolidColorBrush nextDot = (dotBrush != null) ? dotBrush : UiTheme.TextSecondary;
            if (!string.Equals(_txtBottomStatus.Text, nextMsg, StringComparison.Ordinal)) { _txtBottomStatus.Text = nextMsg; }
            if (!ReferenceEquals(_dotBottomStatus.Fill, nextDot)) { _dotBottomStatus.Fill = nextDot; }
        }

        public void AppendOpLog(string message)
        {
            if (_closing) { return; }
            if (!Dispatcher.CheckAccess())
            {
                Dispatcher.BeginInvoke(new Action(delegate { AppendOpLog(message); }));
                return;
            }
            string stamped = "[" + DateTime.Now.ToString("HH:mm:ss", CultureInfo.InvariantCulture) + "] " + (message ?? string.Empty);
            _opLogLines.Add(stamped);
            if (_opLogLines.Count > 2000) { _opLogLines.RemoveRange(0, _opLogLines.Count - 2000); }
            if (_diagWindow != null && _diagWindow.IsShowingOpLog) { _diagWindow.RefreshText(); }
        }

        public string GetOperationLogText()
        {
            return string.Join(Environment.NewLine, _opLogLines);
        }

        public string GetDiagReportText() { return _diagReportText ?? string.Empty; }
        public void ClearOperationLog() { _opLogLines.Clear(); }
        public void ClearDiagReport()
        {
            _activeDiagReportKind = DiagReportKind.Cleared;
            _diagReportText = string.Empty;
        }

        private string GetCtlExePath()
        {
            if (!string.IsNullOrEmpty(_cachedCtlExePath) && File.Exists(_cachedCtlExePath))
            {
                return _cachedCtlExePath;
            }
            _cachedCtlExePath = PathResolver.FindCtlExe(_repoRoot);
            return _cachedCtlExePath;
        }

        // =====================================================================
        // Background Worker Marshalling
        // =====================================================================
        public delegate T WorkFunc<T>();

        private sealed class BgWorkItem<T>
        {
            public MainWindow Owner;
            public WorkFunc<T> Work;
            public Action<T> OnDone;
            public Action<Exception> OnError;

            public void Execute(object state)
            {
                try
                {
                    T res = Work();
                    if (!Owner._closing)
                    {
                        Owner.Dispatcher.BeginInvoke(new Action(delegate { if (!Owner._closing && OnDone != null) { OnDone(res); } }));
                    }
                }
                catch (Exception ex)
                {
                    if (!Owner._closing)
                    {
                        Owner.Dispatcher.BeginInvoke(new Action(delegate { if (!Owner._closing && OnError != null) { OnError(ex); } }));
                    }
                }
            }
        }

        public void RunBackground<T>(WorkFunc<T> work, Action<T> onDone, Action<Exception> onError)
        {
            BgWorkItem<T> item = new BgWorkItem<T> { Owner = this, Work = work, OnDone = onDone, OnError = onError };
            Thread t = new Thread(new ParameterizedThreadStart(item.Execute)) { IsBackground = true };
            t.Start(null);
        }

        public void RunCtlAsync(string ctlExe, string args, int timeoutMs, Action<CtlRunResult> onDone, Action<Exception> onError)
        {
            RunBackground<CtlRunResult>(delegate { return DriverService.RunCtl(ctlExe, args, timeoutMs); }, onDone, onError);
        }

        private CtlRunResult RunTrackedTelemetryEnableCtl(string ctlExe, string args, int timeoutMs)
        {
            return DriverService.RunCtl(ctlExe, args, timeoutMs,
                delegate(Process proc)
                {
                    lock (_activeTelemLock)
                    {
                        if (_closing) { return false; }
                        proc.Start();
                        _activeTelemProc = proc;
                        return true;
                    }
                },
                delegate(Process proc)
                {
                    lock (_activeTelemLock)
                    {
                        if (ReferenceEquals(_activeTelemProc, proc))
                        {
                            _activeTelemProc = null;
                        }
                    }
                });
        }

        private void RunTrackedTelemetryEnableCtlAsync(string ctlExe, string args, int timeoutMs, Action<CtlRunResult> onDone, Action<Exception> onError)
        {
            RunBackground<CtlRunResult>(delegate { return RunTrackedTelemetryEnableCtl(ctlExe, args, timeoutMs); }, onDone, onError);
        }

        // =====================================================================
        // Startup, Refresh & Status UI Projection
        // =====================================================================
        private void OnMainLoaded(object sender, RoutedEventArgs e)
        {
            AppendOpLog("NU-DDC 非公式コントロールパネルを起動しました（GPL-3.0-only / 非公式・無保証 / 非常駐）。ASIO is a registered trademark of Steinberg Media Technologies GmbH.");
            AppendOpLog("リポジトリ: " + _repoRoot);
            StartRefreshStatus(true);
        }

        private void OnRefreshClicked(object sender, RoutedEventArgs e)
        {
            StartRefreshStatus(false);
        }

        public void StartRefreshStatus(bool silentIfClean)
        {
            StartRefreshStatus(silentIfClean, null, null);
        }

        public void StartRefreshStatus(bool silentIfClean, string overrideStatusMessage, SolidColorBrush overrideStatusBrush)
        {
            if (IsBusy || _closing || _switchConfirmOpen) { return; }
            long epoch = ++_statusEpoch;

            string pkgVer = _packagedDriverVersion;
            string cachedCtl = _cachedCtlExePath;
            Func<DriverStatusSnapshot> testReader = ReadFullStatusForTest;

            SetBusy(true);
            RunBackground<DriverStatusSnapshot>(
                delegate
                {
                    if (testReader != null) { return testReader(); }
                    return DriverService.ReadFullStatus(_repoRoot, pkgVer, cachedCtl, false, false);
                },
                delegate(DriverStatusSnapshot snap)
                {
                    bool stale = _closing || (epoch != _statusEpoch);
                    SetBusy(false);
                    if (stale || _closing) { return; }
                    FinishRefreshStatus(snap, silentIfClean, overrideStatusMessage, overrideStatusBrush, true);
                },
                delegate(Exception ex)
                {
                    bool stale = _closing || (epoch != _statusEpoch);
                    SetBusy(false);
                    if (stale || _closing) { return; }
                    AppendOpLog("[ERR] 状態取得エラー: " + ex.Message);
                    SetStatusBarMessage("状態取得エラー（診断・ログを確認してください）", UiTheme.RedText);
                });
        }

        private void ScheduleRefreshAfterBusy(bool silentIfClean, string overrideStatusMessage, SolidColorBrush overrideStatusBrush)
        {
            if (_closing) { return; }
            if (_stopLiveMonitorInFlight)
            {
                _stopLiveMonitorContinuations.Add(delegate
                {
                    StartRefreshStatus(silentIfClean, overrideStatusMessage, overrideStatusBrush);
                });
                return;
            }
            StartRefreshStatus(silentIfClean, overrideStatusMessage, overrideStatusBrush);
        }

        private void FinishRefreshStatus(DriverStatusSnapshot snap, bool silentIfClean, string overrideStatusMessage, SolidColorBrush overrideStatusBrush, bool updateInteractive)
        {
            if (snap != null && !string.IsNullOrEmpty(snap.CtlExePath))
            {
                _cachedCtlExePath = snap.CtlExePath;
            }
            if (snap != null && !string.IsNullOrEmpty(snap.DiagRaw))
            {
                _activeDiagReportKind = DiagReportKind.Diag;
            }
            if (snap != null && snap.CustomDriverResponding && !IsLiveMonitoringActive &&
                !_liveMonitorAutoStoppedByMinimize &&
                !string.IsNullOrEmpty(_liveMonitorReadout) &&
                _liveMonitorReadout.IndexOf("自動停止", StringComparison.Ordinal) >= 0)
            {
                _liveMonitorReadout = DefaultLiveMonitorOffReadout;
            }
            ApplyStatusToUiCore(snap, updateInteractive);
            if (!silentIfClean || !snap.CustomDriverResponding)
            {
                AppendOpLog(string.Format(
                    CultureInfo.InvariantCulture,
                    "[状態更新] {0} | State={1} | Owner={2} | Rate={3} | Buf={4}",
                    snap.ResolvedBindingLabel,
                    snap.StreamState,
                    snap.StreamOwner,
                    (snap.SampleRateHz > 0) ? (snap.SampleRateHz + " Hz") : "-",
                    snap.AsioBufferDisplay));
            }
            bool hasPnpProblem = (snap != null && DriverService.HasPnpErrorProblem(snap.Pnp));
            bool needRestart = (snap != null && DriverService.HasPnpNeedRestart(snap.Pnp));
            if (!string.IsNullOrEmpty(overrideStatusMessage))
            {
                SetStatusBarMessage(overrideStatusMessage, overrideStatusBrush ?? UiTheme.GreenText);
            }
            else if (hasPnpProblem && needRestart)
            {
                SetStatusBarMessage(
                    string.Format(CultureInfo.InvariantCulture, "ドライバエラー（Code {0} / 要再起動）— 診断・ログを確認してください", snap.Pnp.ProblemCode),
                    UiTheme.RedText);
            }
            else if (hasPnpProblem)
            {
                SetStatusBarMessage(
                    string.Format(CultureInfo.InvariantCulture, "状態を更新しました — {0}", snap.ResolvedBindingLabel),
                    UiTheme.RedText);
            }
            else if (needRestart)
            {
                SetStatusBarMessage("ドライバ反映に Windows の再起動が必要です（DN_NEED_RESTART）", UiTheme.AmberText);
            }
            else
            {
                SetStatusBarMessage(
                    string.Format(CultureInfo.InvariantCulture, "状態を更新しました — {0}", snap.ResolvedBindingLabel),
                    snap.CustomDriverResponding ? UiTheme.GreenText : UiTheme.TextSecondary);
            }
        }

        public void ApplyStatusToUi(DriverStatusSnapshot snap)
        {
            ApplyStatusToUiCore(snap, true);
        }

        private void ApplyStatusToUiCore(DriverStatusSnapshot snap, bool updateInteractive)
        {
            if (snap == null) { return; }
            _lastStatus = snap;
            if (_liveMonitorAutoStoppedByMinimize &&
                !IsLiveMonitoringActive &&
                snap.CustomDriverResponding &&
                !IsLiveMonitorVisibilityMinimized())
            {
                _liveMonitorAutoStoppedByMinimize = false;
                _liveMonitorReadout = DefaultLiveMonitorOffReadout;
            }
            if (!snap.CustomDriverResponding)
            {
                _lastUnclampedPrerollMs = null;
            }
            else if (snap.Tuning != null && snap.Tuning.HasValues && !snap.Tuning.IsPrerollClamped)
            {
                _lastUnclampedPrerollMs = snap.Tuning.RateChangePrerollMs;
            }

            bool hybridKsMissing = DriverService.IsHybridKsChildMissing(snap);
            bool hasNeedRestart = DriverService.HasPnpNeedRestart(snap.Pnp);
            bool hasPnpProblem = DriverService.HasPnpErrorProblem(snap.Pnp);
            bool customUnresponsive = (!snap.CustomDriverResponding && !string.IsNullOrEmpty(snap.CtlExePath));

            // 0. Top Header Version Badge (live installed driver version vs built package)
            UpdateVersionHeader(snap);

            // 1. Top Header Driver Pill
            switch (snap.ResolvedBindingKind)
            {
                case DriverBindingKind.EditionBHybrid:
                    if (hasPnpProblem)
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver,
                            string.Format(CultureInfo.InvariantCulture, "▲ Hybrid版（エラー Code {0}）", snap.Pnp.ProblemCode),
                            UiTheme.RedText, UiTheme.RedBg, UiTheme.RedBorder);
                    }
                    else if (hasNeedRestart)
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "▲ Hybrid版（要再起動）", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                    }
                    else if (customUnresponsive)
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "▲ Hybrid版（未応答）", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                    }
                    else if (hybridKsMissing)
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "▲ Hybrid版（WASAPI未接続）", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                    }
                    else
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "● Hybrid版（ASIO + WASAPI）稼働中", UiTheme.GreenText, UiTheme.GreenBg, UiTheme.GreenBorder);
                    }
                    break;
                case DriverBindingKind.EditionAAsioOnly:
                    if (hasPnpProblem)
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver,
                            string.Format(CultureInfo.InvariantCulture, "▲ Direct版（エラー Code {0}）", snap.Pnp.ProblemCode),
                            UiTheme.RedText, UiTheme.RedBg, UiTheme.RedBorder);
                    }
                    else if (hasNeedRestart)
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "▲ Direct版（要再起動）", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                    }
                    else if (customUnresponsive)
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "▲ Direct版（未応答）", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                    }
                    else
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "● Direct版（WASAPIなし）稼働中", UiTheme.AccentBlueDark, UiTheme.AccentSoftBg, UiTheme.AccentSoftBorder);
                    }
                    break;
                case DriverBindingKind.VendorOemDriver:
                    if (hasPnpProblem)
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver,
                            string.Format(CultureInfo.InvariantCulture, "▲ メーカー/OEMドライバ（エラー Code {0}）", snap.Pnp.ProblemCode),
                            UiTheme.RedText, UiTheme.RedBg, UiTheme.RedBorder);
                    }
                    else if (hasNeedRestart)
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "▲ メーカー/OEMドライバ（要再起動）", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                    }
                    else
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "● メーカー/OEMドライバ 稼働中", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                    }
                    break;
                case DriverBindingKind.WindowsInbox:
                    if (hasPnpProblem)
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver,
                            string.Format(CultureInfo.InvariantCulture, "▲ Windows標準（エラー Code {0}）", snap.Pnp.ProblemCode),
                            UiTheme.RedText, UiTheme.RedBg, UiTheme.RedBorder);
                    }
                    else if (hasNeedRestart)
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "▲ Windows標準（要再起動）", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                    }
                    else
                    {
                        UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "● Windows標準 稼働中", UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder);
                    }
                    break;
                case DriverBindingKind.NotConnected:
                    UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "● 未接続", UiTheme.RedText, UiTheme.RedBg, UiTheme.RedBorder);
                    break;
                default:
                    UiTheme.SetPillVisual(_pillDriver, _txtPillDriver, "▲ 状態要確認", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                    break;
            }

            // 2. Top Header Stream Pill
            if (!snap.CustomDriverResponding)
            {
                string idleLabel = (snap.ResolvedBindingKind == DriverBindingKind.NotConnected) ? "USB未検出" : "待機中";
                UiTheme.SetPillVisual(_pillStream, _txtPillStream, idleLabel, UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder);
            }
            else if (string.Equals(snap.StreamState, "ERROR", StringComparison.OrdinalIgnoreCase))
            {
                UiTheme.SetPillVisual(_pillStream, _txtPillStream, "エラー停止", UiTheme.RedText, UiTheme.RedBg, UiTheme.RedBorder);
            }
            else if (string.Equals(snap.StreamState, "SUSPENDED", StringComparison.OrdinalIgnoreCase))
            {
                UiTheme.SetPillVisual(_pillStream, _txtPillStream, "スリープ待機", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
            }
            else if (string.Equals(snap.StreamState, "RUNNING", StringComparison.OrdinalIgnoreCase))
            {
                string rateStr = DriverService.FormatSampleRateKhz(snap.SampleRateHz);
                bool hasOwner = !string.IsNullOrEmpty(snap.StreamOwner) && snap.StreamOwner != "-" && !string.Equals(snap.StreamOwner, "NONE", StringComparison.OrdinalIgnoreCase);
                string sText = hasOwner && rateStr.Length > 0
                    ? string.Format(CultureInfo.InvariantCulture, "再生中: {0} {1}", snap.StreamOwner, rateStr)
                    : (rateStr.Length > 0 ? ("再生中: " + rateStr) : "再生中");
                UiTheme.SetPillVisual(_pillStream, _txtPillStream, sText, UiTheme.AccentBlueDark, UiTheme.AccentSoftBg, UiTheme.AccentSoftBorder);
            }
            else
            {
                UiTheme.SetPillVisual(_pillStream, _txtPillStream, "待機中", UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder);
            }

            // 3. Top Header Dropout Pill (False-Alarm Fixed + ERROR & Historical CLOSED)
            DropoutEvaluation dropEval = DriverService.EvaluateDropoutStatus(snap);
            if (!snap.CustomDriverResponding)
            {
                UiTheme.SetPillVisual(_pillDropout, _txtPillDropout, "音切れ: -", UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder);
            }
            else if (dropEval.HasError)
            {
                UiTheme.SetPillVisual(_pillDropout, _txtPillDropout, dropEval.PillText, UiTheme.RedText, UiTheme.RedBg, UiTheme.RedBorder);
            }
            else if (dropEval.IsWarning)
            {
                UiTheme.SetPillVisual(_pillDropout, _txtPillDropout, dropEval.PillText, UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
            }
            else
            {
                UiTheme.SetPillVisual(_pillDropout, _txtPillDropout, dropEval.PillText, UiTheme.GreenText, UiTheme.GreenBg, UiTheme.GreenBorder);
            }

            // 4. Left Card 1: Driver Mode Cards Active Highlight
            bool isHybrid = (snap.ResolvedBindingKind == DriverBindingKind.EditionBHybrid);
            bool isAsioOnly = (snap.ResolvedBindingKind == DriverBindingKind.EditionAAsioOnly);
            bool isNonCustom = (snap.ResolvedBindingKind == DriverBindingKind.VendorOemDriver ||
                                snap.ResolvedBindingKind == DriverBindingKind.WindowsInbox);

            bool hybridWarn = isHybrid && (hasPnpProblem || hasNeedRestart || customUnresponsive || hybridKsMissing);
            string hybridBadge = !isHybrid ? string.Empty
                : (hasPnpProblem ? "エラー" : (hasNeedRestart ? "要再起動" : (customUnresponsive ? "要確認" : (hybridKsMissing ? "要修復" : "使用中"))));
            bool asioWarn = isAsioOnly && (hasPnpProblem || hasNeedRestart || customUnresponsive);
            string asioBadge = !isAsioOnly ? string.Empty
                : (hasPnpProblem ? "エラー" : (hasNeedRestart ? "要再起動" : (customUnresponsive ? "要確認" : "使用中")));

            _cardDriverHybrid.SetActiveState(isHybrid, hybridWarn, hybridBadge);
            _cardDriverAsio.SetActiveState(isAsioOnly, asioWarn, asioBadge);
            bool nonCustomWarn = isNonCustom && (hasPnpProblem || hasNeedRestart);
            string nonCustomBadge = !isNonCustom ? string.Empty
                : (hasPnpProblem ? "エラー" : (hasNeedRestart ? "要再起動" : "標準/既存"));
            _cardDriverUninstall.SetActiveState(isNonCustom, nonCustomWarn, nonCustomBadge);

            bool deviceMissing = (snap.Pnp != null && !snap.Pnp.FoundPresent);
            string nextHelperText = deviceMissing
                ? "NU-DDC が見つかりません。USB ケーブルの接続を確認してください"
                : (hasPnpProblem
                    ? string.Format(
                        CultureInfo.InvariantCulture,
                        hasNeedRestart
                            ? "ドライバエラー（Code {0} / 要再起動）が発生しています（診断を確認）"
                            : "ドライバエラー（Code {0}）が発生しています（診断を確認）",
                        snap.Pnp.ProblemCode)
                    : (hasNeedRestart
                        ? "ドライバ反映に再起動が必要です（Windows を再起動してください）"
                        : "音楽を止めてから選択（要テスト署名モード・無保証）"));
            SolidColorBrush nextHelperFg = deviceMissing
                ? UiTheme.AmberText
                : (hasPnpProblem ? UiTheme.RedText : (hasNeedRestart ? UiTheme.AmberText : UiTheme.TextMuted));
            if (!string.Equals(_txtDriverHelper.Text, nextHelperText, StringComparison.Ordinal)) { _txtDriverHelper.Text = nextHelperText; }
            if (!ReferenceEquals(_txtDriverHelper.Foreground, nextHelperFg)) { _txtDriverHelper.Foreground = nextHelperFg; }

            // 5. Left Card 2: Matching Sound Preset Highlight
            UpdatePresetHighlight(snap);

            // 6. Left Card 3: ASIO Buffer Sync
            SyncAsioBufferCombo(snap.AsioBufferFrames);

            // 7. Right Card 1: 15 Tuning Controls + Advanced NO-MMCSS + Dynamic Status Pill
            SyncTuningControlsFromSnapshot(snap.Tuning, snap.CustomDriverResponding);
            SyncNoMmcssRowVisual(snap.NoMmcssDedicatedCore, snap.LiveAsioScheduler, DriverService.IsAsioStreamRunning(snap));
            UpdateTuningStatusPill(snap);

            if (!snap.CustomDriverResponding)
            {
                _activeDiagReportKind = DiagReportKind.Diag;
                _diagReportText =
                    "=== カスタムドライバ未接続 ===" + Environment.NewLine +
                    "[INFO] 現在のドライバ状態: " + snap.ResolvedBindingLabel + Environment.NewLine +
                    (hasPnpProblem
                        ? (string.Format(
                               CultureInfo.InvariantCulture,
                               hasNeedRestart
                                   ? "[ERR]  デバイスエラー（Code {0}）および要再起動状態（DN_NEED_RESTART）が検出されています。ドライバ状態を確認してください。"
                                   : "[ERR]  デバイスエラー（Code {0}）が検出されています。テスト署名やドライバ状態を確認してください。",
                               snap.Pnp.ProblemCode) + Environment.NewLine)
                        : (hasNeedRestart
                            ? ("[WARN] デバイスが要再起動状態（DN_NEED_RESTART）です。Windows を再起動してドライバ反映を完了してください。" + Environment.NewLine)
                            : string.Empty)) +
                    "[INFO] 「詳細診断を実行」「統計」「機能一覧」は Hybrid版 または Direct版 の稼働中に取得できます。";
            }
            else if (_activeDiagReportKind == DiagReportKind.Diag && !string.IsNullOrEmpty(snap.DiagRaw))
            {
                _diagReportText = snap.DiagRaw;
            }
            if (_diagWindow != null) { _diagWindow.RefreshText(); }

            if (updateInteractive)
            {
                UpdateAllInteractiveStates();
            }
        }

        private void UpdateVersionHeader(DriverStatusSnapshot snap)
        {
            if (_badgeVersion == null || _txtHeaderVersion == null) { return; }
            string liveVer = (snap != null && snap.Pnp != null && !string.IsNullOrEmpty(snap.Pnp.DriverVersion))
                ? snap.Pnp.DriverVersion.Trim()
                : string.Empty;
            string pkgVer = (snap != null && !string.IsNullOrEmpty(snap.PackagedDriverVersion))
                ? snap.PackagedDriverVersion.Trim()
                : _packagedDriverVersion;

            bool isCustom = snap != null &&
                            (snap.ResolvedBindingKind == DriverBindingKind.EditionAAsioOnly ||
                             snap.ResolvedBindingKind == DriverBindingKind.EditionBHybrid);

            string nextTitle;
            string nextTip;
            if (isCustom && !string.IsNullOrEmpty(liveVer))
            {
                bool hasUpdate = DriverService.IsNewerDriverVersion(liveVer, pkgVer);
                if (hasUpdate)
                {
                    UiTheme.SetPillVisual(_badgeVersion, _txtHeaderVersion,
                        "v" + liveVer + " (最新 v" + pkgVer + ")",
                        UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                    nextTip = "現在稼働中: v" + liveVer + "\nビルド済み最新: v" + pkgVer + "\n左の「ドライバの切替」から最新版へ更新できます。";
                }
                else
                {
                    UiTheme.SetPillVisual(_badgeVersion, _txtHeaderVersion,
                        "v" + liveVer,
                        UiTheme.AccentBlueDark, UiTheme.AccentSoftBg, UiTheme.AccentSoftBorder);
                    nextTip = "稼働中ドライバ: v" + liveVer + "（最新版適用済み）";
                    if (snap.Pnp != null && (!string.IsNullOrEmpty(snap.Pnp.InfPath) || !string.IsNullOrEmpty(snap.Pnp.DriverDate)))
                    {
                        nextTip += "\n" + (snap.Pnp.InfPath ?? string.Empty) +
                                   ((!string.IsNullOrEmpty(snap.Pnp.InfPath) && !string.IsNullOrEmpty(snap.Pnp.DriverDate)) ? " / " : string.Empty) +
                                   (snap.Pnp.DriverDate ?? string.Empty);
                    }
                }
                nextTitle = "NU-DDC 非公式コントロールパネル v" + liveVer;
            }
            else if (!string.IsNullOrEmpty(liveVer))
            {
                UiTheme.SetPillVisual(_badgeVersion, _txtHeaderVersion,
                    "v" + liveVer,
                    UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder);
                nextTip = "稼働中ドライバ: v" + liveVer +
                    (!string.IsNullOrEmpty(pkgVer) ? ("\nビルド済み公開版: v" + pkgVer) : string.Empty);
                nextTitle = "NU-DDC 非公式コントロールパネル (v" + liveVer + ")";
            }
            else
            {
                string disp = !string.IsNullOrEmpty(pkgVer) ? ("v" + pkgVer) : ("v" + DriverService.GetEmbeddedVersion());
                UiTheme.SetPillVisual(_badgeVersion, _txtHeaderVersion,
                    disp,
                    UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder);
                nextTip = "ビルド済みパッケージ: " + disp;
                nextTitle = "NU-DDC 非公式コントロールパネル " + disp;
            }

            if (!string.Equals(_badgeVersion.ToolTip as string, nextTip, StringComparison.Ordinal))
            {
                _badgeVersion.ToolTip = nextTip;
            }
            if (!string.Equals(Title, nextTitle, StringComparison.Ordinal))
            {
                Title = nextTitle;
            }
        }

        private void UpdateCustomPresetCardVisuals()
        {
            UpdateCustomPresetCardVisuals(false);
        }

        private void UpdateCustomPresetCardVisuals(bool isUnsavedRevert)
        {
            if (_cardPresetCustom == null) { return; }
            string sub;
            if (_savedCustomPreset == null)
            {
                sub = "未保存 — 右上のボタンで現在の15項目を登録";
            }
            else if (isUnsavedRevert)
            {
                sub = _savedCustomPreset.BuildRevertSummarySubtitle();
            }
            else
            {
                sub = _savedCustomPreset.BuildSummarySubtitle();
            }
            _cardPresetCustom.SetText("カスタム（マイ設定）", sub);
        }

        private void UpdatePresetHighlight(DriverStatusSnapshot snap)
        {
            bool hasLive = (snap != null && snap.CustomDriverResponding && snap.Tuning != null && snap.Tuning.HasValues);
            string matchedBuiltIn = hasLive
                ? DriverService.DetectMatchingPreset(snap.Tuning, snap.SampleRateHz)
                : string.Empty;
            bool exactCustomMatch = hasLive &&
                                    _savedCustomPreset != null &&
                                    _savedCustomPreset.MatchesTuning(snap.Tuning);
            bool matchesSavedCustom = exactCustomMatch &&
                                      (_preferCustomCardHighlight || string.IsNullOrEmpty(matchedBuiltIn));
            string effectiveBuiltIn = matchesSavedCustom ? string.Empty : matchedBuiltIn;

            bool isUnsavedCustom = hasLive && string.IsNullOrEmpty(effectiveBuiltIn) && !matchesSavedCustom;
            bool customCardActive = matchesSavedCustom || isUnsavedCustom;
            string customBadge = matchesSavedCustom
                ? "選択中"
                : (isUnsavedCustom ? "適用中（未保存）" : string.Empty);

            UpdateCustomPresetCardVisuals(isUnsavedCustom);

            _cardPresetUltraQuiet.SetActiveState(effectiveBuiltIn == "ultra-quiet", false, (effectiveBuiltIn == "ultra-quiet") ? "適用中" : string.Empty);
            _cardPresetBalanced.SetActiveState(effectiveBuiltIn == "balanced", false, (effectiveBuiltIn == "balanced") ? "適用中" : string.Empty);
            _cardPresetLowLatency.SetActiveState(effectiveBuiltIn == "low-latency", false, (effectiveBuiltIn == "low-latency") ? "適用中" : string.Empty);
            _cardPresetCompat.SetActiveState(effectiveBuiltIn == "compat", false, (effectiveBuiltIn == "compat") ? "適用中" : string.Empty);
            _cardPresetCustom.SetActiveState(customCardActive, isUnsavedCustom, customBadge);

            Visibility nextCustomPillVis = isUnsavedCustom ? Visibility.Visible : Visibility.Collapsed;
            if (_pillPresetCustom.Visibility != nextCustomPillVis) { _pillPresetCustom.Visibility = nextCustomPillVis; }
        }

        internal void RefreshTuningVisualsFromLastStatus()
        {
            if (_lastStatus == null) { return; }
            SyncTuningControlsFromSnapshot(_lastStatus.Tuning, _lastStatus.CustomDriverResponding);
            SyncNoMmcssRowFromLastStatus();
            UpdatePresetHighlight(_lastStatus);
            UpdateTuningStatusPill(_lastStatus);
            if (_liveMonitorAutoStoppedByMinimize &&
                !IsLiveMonitoringActive &&
                _lastStatus.CustomDriverResponding &&
                !IsLiveMonitorVisibilityMinimized())
            {
                _liveMonitorAutoStoppedByMinimize = false;
                _liveMonitorReadout = DefaultLiveMonitorOffReadout;
            }
            SyncDiagWindowLiveVisual();
        }

        private void UpdateTuningStatusPill(DriverStatusSnapshot snap)
        {
            UpdateCrystalLockIndicator(snap);
            if (snap == null || !snap.CustomDriverResponding || snap.Tuning == null)
            {
                UiTheme.SetPillVisual(_pillTuneStatus, _txtPillTuneStatus, "カスタムドライバで有効", UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder);
                _rowUrbMs.SetEffectiveTag(string.Empty);
                if (_rowQueue != null) { _rowQueue.SetEffectiveTag(string.Empty); }
                _rowChainedMdl.SetEffectiveTag(string.Empty);
                _rowFbSparse.SetEffectiveTag(string.Empty);
                if (_rowZeroCopy != null) { _rowZeroCopy.SetEffectiveTag(string.Empty); }
                if (_rowPacing != null) { _rowPacing.SetEffectiveTag(string.Empty); }
                if (_rowBatch != null) { _rowBatch.SetEffectiveTag(string.Empty); }
                if (_rowPrerollMs != null) { _rowPrerollMs.SetEffectiveTag(string.Empty); }
                return;
            }

            TuningSnapshot t = snap.Tuning;
            if (_rowBatch != null)
            {
                int bReq = CustomPresetData.NormalizeBatchMultiplier(t.BatchMultiplier);
                int bEff = (t.BatchMultiplierEff > 0)
                    ? CustomPresetData.NormalizeBatchMultiplier(t.BatchMultiplierEff)
                    : bReq;
                _rowBatch.SetEffectiveTag((bEff != bReq)
                    ? string.Format(CultureInfo.InvariantCulture, "→{0}x", bEff)
                    : string.Empty);
            }

            string clamp = t.ClampedFlags ?? "none";
            bool hasUrbEff = t.HasValues && t.UrbMsEff > 0;
            bool hasQueueEff = t.HasValues && t.QueueEff > 0;
            bool urbClamped = hasUrbEff && (t.UrbMsEff != t.UrbMsReq);
            bool queueClamped = hasQueueEff && (t.QueueEff != t.QueueReq);
            bool zeroCopyClamped = clamp.IndexOf("ZERO_COPY", StringComparison.OrdinalIgnoreCase) >= 0;
            bool pacingClamped = clamp.IndexOf("PACING", StringComparison.OrdinalIgnoreCase) >= 0;

            if (urbClamped || queueClamped)
            {
                bool isWasapi = string.Equals(snap.StreamOwner, "WASAPI", StringComparison.OrdinalIgnoreCase) ||
                                clamp.IndexOf("WaveRt", StringComparison.OrdinalIgnoreCase) >= 0;
                string prefix = isWasapi
                    ? "WASAPI再生中は"
                    : ((snap.SampleRateHz >= 352800)
                        ? (DriverService.FormatSampleRateKhz(snap.SampleRateHz) + "再生時は")
                        : "安全のため");
                string singleTail = isWasapi ? "になります" : "に調整中";
                string msg;
                if (urbClamped && queueClamped)
                {
                    msg = string.Format(CultureInfo.InvariantCulture, "{0}転送間隔{1}ms・同時本数{2}本に自動調整中", prefix, t.UrbMsEff, t.QueueEff);
                }
                else if (urbClamped)
                {
                    msg = string.Format(CultureInfo.InvariantCulture, "{0}転送間隔が自動で{1}ms{2}", prefix, t.UrbMsEff, singleTail);
                }
                else
                {
                    msg = string.Format(CultureInfo.InvariantCulture, "{0}同時本数が自動で{1}本{2}", prefix, t.QueueEff, singleTail);
                }
                UiTheme.SetPillVisual(_pillTuneStatus, _txtPillTuneStatus, msg, UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
            }
            else if (zeroCopyClamped)
            {
                UiTheme.SetPillVisual(_pillTuneStatus, _txtPillTuneStatus, "16/24-bit PCMは通常転送へ自動調整中", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
            }
            else if (pacingClamped)
            {
                UiTheme.SetPillVisual(_pillTuneStatus, _txtPillTuneStatus, "16ms未満のためPacingを高精度へ自動調整中", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
            }
            else if (!string.Equals(clamp, "none", StringComparison.OrdinalIgnoreCase) && clamp.Length > 0)
            {
                UiTheme.SetPillVisual(_pillTuneStatus, _txtPillTuneStatus, "安全制限を自動適用中", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
            }
            else
            {
                UiTheme.SetPillVisual(_pillTuneStatus, _txtPillTuneStatus, "全項目ダイレクト適用", UiTheme.GreenText, UiTheme.GreenBg, UiTheme.GreenBorder);
            }

            _rowUrbMs.SetEffectiveTag(urbClamped ? string.Format(CultureInfo.InvariantCulture, "→{0}ms", t.UrbMsEff) : string.Empty);
            if (_rowQueue != null)
            {
                _rowQueue.SetEffectiveTag(queueClamped ? string.Format(CultureInfo.InvariantCulture, "→Q{0}", t.QueueEff) : string.Empty);
            }

            // Helpful inline indicators for Chained MDL, Sparse FB, Zero-Copy, Pacing, and clamped Rate Preroll
            string cmTag = t.ChainedMdlFallback
                ? "(非対応)"
                : ((t.ChainedMdlReq != 0 && !t.ChainedMdlActive) ? "(待機)" : string.Empty);
            string spTag = t.FbSparseFallback
                ? "(非対応/FB)"
                : ((t.FbSparseReq != 0 && !t.FbSparseActive) ? "(待機)" : string.Empty);
            _rowChainedMdl.SetEffectiveTag(cmTag);
            _rowFbSparse.SetEffectiveTag(spTag);
            if (_rowZeroCopy != null) { _rowZeroCopy.SetEffectiveTag(zeroCopyClamped ? "(Copy)" : string.Empty); }
            if (_rowPacing != null) { _rowPacing.SetEffectiveTag(pacingClamped ? "→高精度" : string.Empty); }
            if (_rowPrerollMs != null)
            {
                _rowPrerollMs.SetEffectiveTag(t.IsPrerollClamped
                    ? string.Format(CultureInfo.InvariantCulture, "→{0}ms", t.RateChangePrerollMs)
                    : string.Empty);
            }
        }

        private void UpdateCrystalLockIndicator(DriverStatusSnapshot snap)
        {
            if (_pillCrystalLock == null || _txtPillCrystalLock == null) { return; }
            CrystalLockEvaluation cl = DriverService.EvaluateCrystalLockStatus(snap);
            if (cl.IsStopped)
            {
                UiTheme.SetPillVisual(_pillCrystalLock, _txtPillCrystalLock, cl.PillText, UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder);
            }
            else if (cl.IsTracking)
            {
                UiTheme.SetPillVisual(_pillCrystalLock, _txtPillCrystalLock, cl.PillText, UiTheme.AccentBlueDark, UiTheme.AccentSoftBg, UiTheme.AccentSoftBorder);
            }
            else if (cl.IsEnabled)
            {
                UiTheme.SetPillVisual(_pillCrystalLock, _txtPillCrystalLock, cl.PillText, UiTheme.GreenText, UiTheme.GreenBg, UiTheme.GreenBorder);
            }
            else
            {
                UiTheme.SetPillVisual(_pillCrystalLock, _txtPillCrystalLock, cl.PillText, UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
            }
        }

        private void SyncAsioBufferCombo(int? frames)
        {
            if (!frames.HasValue) { return; }
            _suppressEvents = true;
            try
            {
                string val;
                string fallbackLabel;
                if (frames.Value == 0)
                {
                    val = "auto";
                    fallbackLabel = "自動・標準（迷ったらこれ）";
                }
                else if (frames.Value == 1)
                {
                    val = "harmonic";
                    fallbackLabel = "自動・URB同期（音楽鑑賞おすすめ）";
                }
                else if (frames.Value == 2)
                {
                    val = "harmonic-long";
                    fallbackLabel = "自動・URB同期 長め（超静音）";
                }
                else
                {
                    val = frames.Value.ToString(CultureInfo.InvariantCulture);
                    bool validCustom = (frames.Value >= 64 && frames.Value <= 8192 && (frames.Value % 8) == 0);
                    fallbackLabel = validCustom
                        ? (val + " サンプル")
                        : (val + " サンプル (範囲外)");
                }
                SelectComboValueOrAppend(_cmbAsioBuffer, val, fallbackLabel);
            }
            finally { _suppressEvents = false; }
        }

        private void SyncTuningControlsFromSnapshot(TuningSnapshot t, bool customResponding)
        {
            if (t == null || (!t.HasValues && customResponding)) { return; }
            if (t.HasValues && !t.IsPrerollClamped)
            {
                _lastUnclampedPrerollMs = t.RateChangePrerollMs;
            }
            _suppressEvents = true;
            try
            {
                _togZeroCopy.SetValueSilent(t.ZeroCopy.ToString(CultureInfo.InvariantCulture));
                _togFbAlign.SetValueSilent(t.FbAlign.ToString(CultureInfo.InvariantCulture));
                _togFbSparse.SetValueSilent(t.FbSparseReq.ToString(CultureInfo.InvariantCulture));
                _togChainedMdl.SetValueSilent(t.ChainedMdlReq.ToString(CultureInfo.InvariantCulture));
                _togPpmCache.SetValueSilent(t.PpmCacheReq.ToString(CultureInfo.InvariantCulture));
                _togFbFilter.SetValueSilent(t.FbFilter);
                _togStartMode.SetValueSilent(t.StartMode);

                SelectComboValue(_cmbUrbMs, t.UrbMsReq.ToString(CultureInfo.InvariantCulture));
                SelectComboValue(_cmbQueue, t.QueueReq.ToString(CultureInfo.InvariantCulture));
                SelectComboValue(_cmbFbUrb, CustomPresetData.NormalizeFbUrb(t.FbUrbReq));
                SelectComboValue(_cmbIirK, t.IirShiftKReq.ToString(CultureInfo.InvariantCulture));
                SelectComboValue(_cmbSimd, CustomPresetData.NormalizeSimdMode(t.SimdMode));
                SelectComboValue(_cmbBatch, CustomPresetData.NormalizeBatchMultiplier(t.BatchMultiplier).ToString(CultureInfo.InvariantCulture));
                if (t.IsPrerollClamped)
                {
                    if (_lastUnclampedPrerollMs.HasValue)
                    {
                        RemoveComboValue(_cmbPrerollMs, "clamped");
                        int disp = _lastUnclampedPrerollMs.Value;
                        SelectComboValueOrAppend(_cmbPrerollMs, disp.ToString(CultureInfo.InvariantCulture), disp + " ms");
                    }
                    else
                    {
                        SelectComboValueOrAppend(_cmbPrerollMs, "clamped", "制限中 (" + t.RateChangePrerollMs.ToString(CultureInfo.InvariantCulture) + "ms)");
                    }
                }
                else
                {
                    RemoveComboValue(_cmbPrerollMs, "clamped");
                    SelectComboValueOrAppend(_cmbPrerollMs, t.RateChangePrerollMs.ToString(CultureInfo.InvariantCulture), t.RateChangePrerollMs + " ms");
                }
                SelectComboValue(_cmbPacing, CustomPresetData.NormalizePacing(t.Pacing));
            }
            finally { _suppressEvents = false; }
        }

        private static void RemoveComboValue(ComboBox cb, string value)
        {
            if (cb == null || string.IsNullOrEmpty(value)) { return; }
            for (int i = cb.Items.Count - 1; i >= 0; i--)
            {
                ComboItem item = cb.Items[i] as ComboItem;
                if (item != null && string.Equals(item.Value, value, StringComparison.OrdinalIgnoreCase))
                {
                    cb.Items.RemoveAt(i);
                }
            }
        }

        private static bool SelectComboValue(ComboBox cb, string value)
        {
            if (cb == null || string.IsNullOrEmpty(value)) { return false; }
            for (int i = 0; i < cb.Items.Count; i++)
            {
                ComboItem item = cb.Items[i] as ComboItem;
                if (item != null && string.Equals(item.Value, value, StringComparison.OrdinalIgnoreCase))
                {
                    if (cb.SelectedIndex != i) { cb.SelectedIndex = i; }
                    return true;
                }
            }
            return false;
        }

        private static void SelectComboValueOrAppend(ComboBox cb, string value, string fallbackLabel)
        {
            if (cb == null || string.IsNullOrEmpty(value)) { return; }
            if (SelectComboValue(cb, value)) { return; }
            cb.Items.Add(new ComboItem(fallbackLabel, value));
            cb.SelectedIndex = cb.Items.Count - 1;
        }

        private static string GetComboValue(ComboBox cb)
        {
            ComboItem item = (cb != null) ? (cb.SelectedItem as ComboItem) : null;
            return (item != null) ? item.Value : string.Empty;
        }

        // =====================================================================
        // Left Column Actions: Driver Switching, Sound Presets, ASIO Buffer
        // =====================================================================
        private void OnDriverCardClicked(SelectableCard card)
        {
            if (IsBusy || _closing || _switchConfirmOpen || card == null || !(card.ActionTag is DriverSwitchTarget)) { return; }
            DriverSwitchTarget target = (DriverSwitchTarget)card.ActionTag;
            DriverSwitchPlan plan = DriverService.DetermineSwitchPlan(target);
            StartDriverSwitch(plan);
        }

        private void StartDriverSwitch(DriverSwitchPlan plan)
        {
            if (!CanStartDriverSwitch() || plan == null) { return; }
            string scriptPath = PathResolver.GetScriptPath(_repoRoot, plan.ScriptFileName);
            if (!File.Exists(scriptPath))
            {
                AppendOpLog("[ERR] スクリプトが見つかりません: " + scriptPath);
                SetStatusBarMessage("切り替え用パッケージが見つかりません", UiTheme.RedText);
                string zipName = "NU-DDC_Unofficial_Driver_v" + DriverService.GetEmbeddedShortVersion() + "_win64.zip";
                string missingMsg = string.Equals(plan.ScriptFileName, "install_or_switch.ps1", StringComparison.OrdinalIgnoreCase)
                    ? ("ドライバ切替用パッケージ（scripts / drivers フォルダ）が見つかりませんでした。\n\n配布 ZIP（" + zipName + "）を展開したフォルダが移動・削除されている可能性があります。\nZIP を再度すべて展開し、展開フォルダ内の「0_コントロールパネルを開く.cmd」から起動してください。\n\n（音質モード・詳細設定・アンインストールはこの画面のまま利用できます）")
                    : ("アンインストール用スクリプトが見つかりませんでした。\n\n配布 ZIP（" + zipName + "）をすべて展開し、展開フォルダ内の「4_アンインストール（元のドライバへ戻す）.cmd」を実行してください。");
                MessageBox.Show(this, missingMsg, "パッケージが見つかりません", MessageBoxButton.OK, MessageBoxImage.Information);
                return;
            }

            string deviceWarn = (plan.RequiresDeviceConnected && _lastStatus.Pnp != null && !_lastStatus.Pnp.FoundPresent)
                ? "\n※ 注意: 現在 NU-DDC が認識されていません。USB ケーブルの接続を確認してください。\n"
                : string.Empty;

            string confirmMsg = string.Format(
                CultureInfo.InvariantCulture,
                "「{0}」を実行します。{1}\n・再生中の音楽アプリは事前に停止してください。\n・Windows の管理者確認画面が表示されたら「はい」を押してください。\n・完了後、画面の状態を自動で更新します。\n\n続行しますか？",
                plan.ActionTitle, deviceWarn);

            _switchConfirmOpen = true;
            UpdateAllInteractiveStates();
            MessageBoxResult confirmRes;
            try
            {
                confirmRes = MessageBox.Show(this, confirmMsg, "ドライバ切り替えの確認", MessageBoxButton.YesNo, MessageBoxImage.Question);
            }
            finally
            {
                _switchConfirmOpen = false;
                UpdateAllInteractiveStates();
            }

            if (confirmRes != MessageBoxResult.Yes)
            {
                AppendOpLog("[キャンセル] " + plan.ActionTitle + " を中止しました。");
                return;
            }

            if (!CanExecuteDriverSwitchAfterConfirm())
            {
                AppendOpLog("[キャンセル] 確認中に状態が変化したため " + plan.ActionTitle + " を中止しました。");
                return;
            }

            Action launch = delegate { ExecuteElevatedSwitch(plan, scriptPath); };
            if (_telemetryLeaseActive || _telemetryEnabledByUser || IsLiveMonitoringActive) { StopLiveMonitoring(true, launch); }
            else { launch(); }
        }

        private void ExecuteElevatedSwitch(DriverSwitchPlan plan, string scriptPath)
        {
            if (!CanExecuteDriverSwitchAfterConfirm()) { return; }
            ++_statusEpoch;
            SetBusy(true);
            SetStatusBarMessage(plan.ActionTitle + " を実行中...", UiTheme.AccentBlue);
            AppendOpLog("[CMD] 管理者実行: " + plan.ScriptFileName + (string.IsNullOrEmpty(plan.ExtraArgs) ? string.Empty : (" " + plan.ExtraArgs)));

            RunBackground<ElevatedScriptResult>(
                delegate { return DriverService.RunElevatedScript(scriptPath, plan.ExtraArgs, _repoRoot); },
                delegate(ElevatedScriptResult res) { HandleElevatedSwitchResult(plan, res); },
                delegate(Exception ex)
                {
                    SetBusy(false);
                    AppendOpLog("[ERR] ドライバ切替例外: " + ex.Message);
                    SetStatusBarMessage("ドライバ切り替えに失敗しました（診断・ログを確認）", UiTheme.RedText);
                    StartRefreshStatus(false);
                });
        }

        private void HandleElevatedSwitchResult(DriverSwitchPlan plan, ElevatedScriptResult res)
        {
            SetBusy(false);
            _cachedCtlExePath = null;

            if (res.IsUserCancelled)
            {
                AppendOpLog("[キャンセル] " + res.ErrorMessage);
                SetStatusBarMessage("管理者確認がキャンセルされました", UiTheme.AmberText);
            }
            else if (res.IsSuccess)
            {
                AppendOpLog("[OK] " + plan.ActionTitle + " が正常完了しました (exit code 0)。");
                AppendScriptLogTail(res.CapturedLog, 30);
                SetStatusBarMessage(plan.ActionTitle + " が完了しました", UiTheme.GreenText);
            }
            else if (res.IsRebootRequired)
            {
                AppendOpLog("[WARN] " + plan.ActionTitle + " は準備完了しました (exit code 3010: 再起動または USB 抜き差しで反映)。");
                AppendScriptLogTail(res.CapturedLog, 30);
                SetStatusBarMessage("準備完了 — 再起動または USB 抜き差しで反映されます", UiTheme.AmberText);
                MessageBox.Show(
                    this,
                    plan.ActionTitle + " の準備が完了しました。\n\nWindows を再起動するか、NU-DDC の USB ケーブルを一度抜き差しすると反映されます。",
                    "再起動または再接続が必要です",
                    MessageBoxButton.OK,
                    MessageBoxImage.Information);
            }
            else
            {
                AppendOpLog("[ERR] " + plan.ActionTitle + " が失敗しました (exit code " + res.ExitCode + ")。" + res.ErrorMessage);
                AppendScriptLogTail(res.CapturedLog, 80);
                SetStatusBarMessage(plan.ActionTitle + " に失敗しました（診断・ログを確認）", UiTheme.RedText);
                string friendlyErr = DriverService.FormatFriendlySwitchError(plan.ActionTitle, res.ExitCode, res.ErrorMessage, res.CapturedLog);
                MessageBox.Show(this, friendlyErr, "ドライバ切り替えエラー", MessageBoxButton.OK, MessageBoxImage.Error);
            }

            StartRefreshStatus(false);
        }

        private void AppendScriptLogTail(string logText, int maxLines)
        {
            if (string.IsNullOrEmpty(logText)) { return; }
            string[] lines = logText.Replace("\r\n", "\n").Split('\n');
            int printed = 0;
            for (int i = Math.Max(0, lines.Length - (maxLines + 8)); i < lines.Length && printed < maxLines; i++)
            {
                string ln = lines[i].Trim();
                if (ln.Length == 0 || ln.StartsWith("**********************", StringComparison.Ordinal)) { continue; }
                AppendOpLog("  | " + ln);
                printed++;
            }
        }

        internal sealed class CustomRecallResult
        {
            public CtlRunResult TuneRes;
            public bool BufferRequested;
            public bool BufferSucceeded;
            public int BufferFrames;
            public string BufferError = string.Empty;
        }

        internal static string BuildPresetCtlArgs(string presetId, bool saveBuffer, bool keepTelemetry)
        {
            return "preset " + presetId +
                   (saveBuffer ? " --save-buffer" : string.Empty) +
                   (keepTelemetry ? " --keep-telemetry" : string.Empty);
        }

        private void OnSaveCustomPresetClicked(object sender, RoutedEventArgs e)
        {
            if (IsBusy || _closing || _switchConfirmOpen) { return; }
            if (!_lastStatus.CustomDriverResponding || !_lastStatus.Tuning.HasValues)
            {
                MessageBox.Show(this, "現在「" + _lastStatus.ResolvedBindingLabel + "」のためカスタム設定を保存できません。\n先に左上のボタンで「Hybrid版」または「Direct版」へ切り替えてください。", "カスタムドライバ未接続", MessageBoxButton.OK, MessageBoxImage.Information);
                return;
            }

            CustomPresetData data = CustomPresetData.FromSnapshot(_lastStatus.Tuning, _lastStatus.AsioBufferFrames, GetComboValue(_cmbAsioBuffer), _lastUnclampedPrerollMs);
            if (CustomPresetStore.Save(data, _customPresetSubKey))
            {
                _savedCustomPreset = data;
                _preferCustomCardHighlight = true;
                UpdateCustomPresetCardVisuals();
                UpdatePresetHighlight(_lastStatus);
                AppendOpLog("[OK] 現在の15項目を「カスタム（マイ設定）」に保存しました (" + data.BuildSummarySubtitle() + " / ASIOバッファ=" + data.BufferFrames + ")。");
                SetStatusBarMessage("現在の全15項目を「カスタム（マイ設定）」に保存しました", UiTheme.GreenText);
            }
            else
            {
                AppendOpLog("[ERR] カスタム設定の保存 (HKCU) に失敗しました。");
                SetStatusBarMessage("カスタム設定の保存に失敗しました", UiTheme.RedText);
            }
        }

        private void OnCustomPresetCardClicked(SelectableCard card)
        {
            if (IsBusy || _closing || _switchConfirmOpen) { return; }
            if (!_lastStatus.CustomDriverResponding)
            {
                MessageBox.Show(this, "現在「" + _lastStatus.ResolvedBindingLabel + "」のため音質モードを変更できません。\n先に左上のボタンで「Hybrid版」または「Direct版」へ切り替えてください。", "カスタムドライバ未接続", MessageBoxButton.OK, MessageBoxImage.Information);
                return;
            }
            if (_savedCustomPreset == null)
            {
                CustomPresetData reloaded = CustomPresetStore.Load(_customPresetSubKey);
                if (reloaded != null)
                {
                    _savedCustomPreset = reloaded;
                    UpdateCustomPresetCardVisuals();
                }
            }
            if (_savedCustomPreset == null)
            {
                ShowGuideByKey("preset-custom");
                SetStatusBarMessage("カスタム設定が未保存です — 右上の「現在設定をカスタム保存」で現在の15項目を登録してください", UiTheme.AmberText);
                AppendOpLog("[INFO] 「カスタム（マイ設定）」は未保存のため適用をスキップしました。");
                return;
            }

            string ctl = GetCtlExePath();
            if (string.IsNullOrEmpty(ctl)) { AppendOpLog("[ERR] nuddc-ctl.exe が見つかりません。"); return; }

            CustomPresetData target = _savedCustomPreset;
            /* When FileObject TelemetryLease is active, keep ActiveTuning.TelemetryMode=0 untouched */
            bool legacyTelemOn = !_telemetryLeaseActive && (IsLiveMonitoringActive || _telemetryEnabledByUser);
            string tuneArgs = target.ToTuneArgs(legacyTelemOn);
            bool applyBuf = (_chkPresetAutoBuffer.IsChecked == true) && !string.IsNullOrEmpty(target.BufferFrames);

            ++_statusEpoch;
            SetBusy(true);
            AppendOpLog("[CMD] nuddc-ctl " + tuneArgs + " (カスタム（マイ設定）)");

            RunBackground<CustomRecallResult>(
                delegate
                {
                    CustomRecallResult r = new CustomRecallResult();
                    r.BufferRequested = applyBuf;
                    r.TuneRes = legacyTelemOn
                        ? RunTrackedTelemetryEnableCtl(ctl, tuneArgs, 3000)
                        : DriverService.RunCtl(ctl, tuneArgs, 3000);
                    if (r.TuneRes.ExitCode == 0 && applyBuf)
                    {
                        int bufFrames;
                        string bufErr;
                        if (DriverService.WritePreferredBufferToRegistry(target.BufferFrames, out bufFrames, out bufErr))
                        {
                            r.BufferSucceeded = true;
                            r.BufferFrames = bufFrames;
                        }
                        else
                        {
                            r.BufferSucceeded = false;
                            r.BufferError = bufErr ?? "unknown";
                        }
                    }
                    return r;
                },
                delegate(CustomRecallResult r)
                {
                    bool needRefresh = false;
                    string doneMsg = null;
                    SolidColorBrush doneBrush = UiTheme.GreenText;
                    if (r != null && r.TuneRes != null && r.TuneRes.ExitCode == 0)
                    {
                        if (target.PrerollMs >= 0 && target.PrerollMs <= 500) { _lastUnclampedPrerollMs = target.PrerollMs; }
                        _preferCustomCardHighlight = true;
                        DriverService.ParseTuneHeader(r.TuneRes.StdOut, _lastStatus);
                        DriverService.ParseTuningSection(r.TuneRes.StdOut, _lastStatus.Tuning);
                        AppendOpLog(string.Format(CultureInfo.InvariantCulture, "[OK] 音質モード「カスタム（マイ設定）」を反映しました ({0:F0} ms)。", r.TuneRes.ElapsedMs));
                        LogImportantNotes(r.TuneRes.StdOut);
                        if (r.BufferRequested)
                        {
                            if (r.BufferSucceeded)
                            {
                                DriverService.ApplyPreferredBufferToSnapshot(_lastStatus, r.BufferFrames);
                                SyncAsioBufferCombo(_lastStatus.AsioBufferFrames);
                                AppendOpLog("[OK] 保存済み ASIO バッファ (" + target.BufferFrames + ") も反映しました。");
                            }
                            else
                            {
                                AppendOpLog("[WARN] 保存済み ASIO バッファの反映に失敗: " + (string.IsNullOrEmpty(r.BufferError) ? "unknown" : r.BufferError));
                            }
                        }
                        RefreshTuningVisualsFromLastStatus();
                        doneMsg = "音質モード「カスタム（マイ設定）」を反映しました";
                        SetStatusBarMessage(doneMsg, UiTheme.GreenText);
                    }
                    else
                    {
                        AppendOpLog("[ERR] カスタム設定の適用失敗: " + ((r != null && r.TuneRes != null) ? DriverService.ExtractFirstErrorLine(r.TuneRes.CombinedOutput) : "unknown"));
                        doneMsg = "カスタム設定の適用に失敗しました";
                        doneBrush = UiTheme.RedText;
                        SetStatusBarMessage(doneMsg, UiTheme.RedText);
                        needRefresh = true;
                    }
                    SetBusy(false);
                    if (needRefresh)
                    {
                        ScheduleRefreshAfterBusy(true, doneMsg, doneBrush);
                    }
                },
                delegate(Exception ex)
                {
                    SetBusy(false);
                    AppendOpLog("[ERR] カスタム設定適用例外: " + ex.Message);
                    SetStatusBarMessage("カスタム設定の適用中にエラーが発生しました", UiTheme.RedText);
                });
        }

        private void OnPresetCardClicked(SelectableCard card)
        {
            if (IsBusy || _closing || _switchConfirmOpen || card == null) { return; }
            string tag = card.ActionTag as string;
            if (string.IsNullOrEmpty(tag)) { return; }
            int bar = tag.IndexOf('|');
            if (bar <= 0) { return; }
            string presetId = tag.Substring(0, bar);
            string presetLabel = tag.Substring(bar + 1);

            if (!_lastStatus.CustomDriverResponding)
            {
                MessageBox.Show(this, "現在「" + _lastStatus.ResolvedBindingLabel + "」のため音質モードを変更できません。\n先に左上のボタンで「Hybrid版」または「Direct版」へ切り替えてください。", "カスタムドライバ未接続", MessageBoxButton.OK, MessageBoxImage.Information);
                return;
            }
            string ctl = GetCtlExePath();
            if (string.IsNullOrEmpty(ctl)) { AppendOpLog("[ERR] nuddc-ctl.exe が見つかりません。"); return; }

            // Anti-loss safety net: if user tweaked settings manually and no CustomPreset is saved yet, snapshot first!
            bool autoSavedCustom = false;
            if (CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(_lastStatus.Tuning, _lastStatus.SampleRateHz, _savedCustomPreset))
            {
                CustomPresetData snap = CustomPresetData.FromSnapshot(_lastStatus.Tuning, _lastStatus.AsioBufferFrames, GetComboValue(_cmbAsioBuffer), _lastUnclampedPrerollMs);
                if (CustomPresetStore.Save(snap, _customPresetSubKey))
                {
                    _savedCustomPreset = snap;
                    autoSavedCustom = true;
                    UpdateCustomPresetCardVisuals();
                    AppendOpLog("[INFO] 手動設定を「カスタム（マイ設定）」に自動保存しました (" + snap.BuildSummarySubtitle() + ")。");
                }
            }

            bool saveBuf = (_chkPresetAutoBuffer.IsChecked == true);
            /* FileObject TelemetryLease survives preset switches transparently without mutating TelemetryMode=1;
               in legacy pre-0x807 mode, pass --keep-telemetry on the single preset invocation. */
            bool keepTelem = !_telemetryLeaseActive && (IsLiveMonitoringActive || _telemetryEnabledByUser);
            string args = BuildPresetCtlArgs(presetId, saveBuf, keepTelem);
            ++_statusEpoch;
            SetBusy(true);
            AppendOpLog("[CMD] nuddc-ctl " + args + " (" + presetLabel + ")");
            RunBackground<CtlRunResult>(
                delegate
                {
                    return keepTelem
                        ? RunTrackedTelemetryEnableCtl(ctl, args, 3000)
                        : DriverService.RunCtl(ctl, args, 3000);
                },
                delegate(CtlRunResult presetRes)
                {
                    bool needRefresh = false;
                    string doneMsg = null;
                    SolidColorBrush doneBrush = UiTheme.GreenText;
                    if (presetRes != null && presetRes.ExitCode == 0)
                    {
                        _preferCustomCardHighlight = false;
                        if (presetId == "ultra-quiet" || presetId == "balanced") { _lastUnclampedPrerollMs = 40; }
                        else if (presetId == "low-latency" || presetId == "compat") { _lastUnclampedPrerollMs = 0; }
                        DriverService.ParseTuneHeader(presetRes.StdOut, _lastStatus);
                        DriverService.ParseTuningSection(presetRes.StdOut, _lastStatus.Tuning);
                        if (saveBuf)
                        {
                            DriverService.ReadPreferredBufferFromRegistry(_lastStatus);
                            SyncAsioBufferCombo(_lastStatus.AsioBufferFrames);
                        }
                        RefreshTuningVisualsFromLastStatus();
                        AppendOpLog(string.Format(CultureInfo.InvariantCulture, "[OK] 音質モード「{0}」を反映しました ({1:F0} ms)。", presetLabel, presetRes.ElapsedMs));
                        if (string.Equals(presetId, "compat", StringComparison.OrdinalIgnoreCase))
                        {
                            AppendOpLog("[INFO] 「互換・比較用」は標準挙動との比較のため計測（TelemetryMode=1）を有効にします。「極限静音」等へ戻すと自動で静音（OFF）に復帰します。");
                        }
                        doneMsg = autoSavedCustom
                            ? "手動設定を「カスタム」に自動保存して切り替えました"
                            : ("音質モード「" + presetLabel + "」を反映しました");
                        SetStatusBarMessage(doneMsg, UiTheme.GreenText);
                        LogImportantNotes(presetRes.StdOut);
                    }
                    else
                    {
                        AppendOpLog("[ERR] 音質モード適用失敗: " + (presetRes != null ? DriverService.ExtractFirstErrorLine(presetRes.CombinedOutput) : "unknown"));
                        doneMsg = "音質モードの適用に失敗しました";
                        doneBrush = UiTheme.RedText;
                        SetStatusBarMessage(doneMsg, UiTheme.RedText);
                        needRefresh = true;
                    }
                    SetBusy(false);
                    if (needRefresh)
                    {
                        ScheduleRefreshAfterBusy(true, doneMsg, doneBrush);
                    }
                },
                delegate(Exception ex)
                {
                    SetBusy(false);
                    AppendOpLog("[ERR] 音質モード適用例外: " + ex.Message);
                    SetStatusBarMessage("音質モード適用中にエラーが発生しました", UiTheme.RedText);
                });
        }

        private void OnApplyBufferClicked(object sender, RoutedEventArgs e)
        {
            if (IsBusy || _closing || _switchConfirmOpen) { return; }
            string val = GetComboValue(_cmbAsioBuffer);
            if (string.IsNullOrEmpty(val)) { return; }

            // [C7b] Direct HKCU REG_DWORD write (< 0.3 ms, 0 nuddc-ctl.exe process spawn,
            // exact same validation as ctl/main.cpp).
            ++_statusEpoch;
            int framesVal;
            string writeErr;
            if (DriverService.WritePreferredBufferToRegistry(val, out framesVal, out writeErr))
            {
                string friendly;
                if (framesVal == 0) { friendly = "自動・標準（1024 / 2048 / 4096）"; }
                else if (framesVal == 1) { friendly = "自動・URB同期（曲の周波数に自動合わせ）"; }
                else if (framesVal == 2) { friendly = "自動・URB同期 長め（超静音・自動合わせ）"; }
                else { friendly = framesVal.ToString(CultureInfo.InvariantCulture) + " サンプル"; }
                DriverService.ApplyPreferredBufferToSnapshot(_lastStatus, framesVal);
                AppendOpLog("[OK] ASIO バッファサイズを更新しました (HKCU直接書込): " + friendly + "（次回再生から反映）");
                SetStatusBarMessage("ASIO バッファを「" + friendly + "」に設定しました（次回再生から反映）", UiTheme.GreenText);
            }
            else
            {
                AppendOpLog("[ERR] ASIO バッファ設定失敗: " + writeErr);
                SetStatusBarMessage("ASIO バッファ設定に失敗しました", UiTheme.RedText);
            }
        }

        private void SyncNoMmcssRowVisual(bool enabled, string liveAsioScheduler, bool asioStreamRunning)
        {
            if (_togNoMmcss == null || _pillNoMmcss == null || _txtPillNoMmcss == null) { return; }
            bool prevSup = _suppressEvents;
            _suppressEvents = true;
            try
            {
                _togNoMmcss.SetValueSilent(enabled ? "1" : "0");
            }
            finally
            {
                _suppressEvents = prevSup;
            }
            bool liveNoMmcss = asioStreamRunning &&
                               string.Equals(liveAsioScheduler, "NO-MMCSS", StringComparison.OrdinalIgnoreCase);
            bool liveMmcss = asioStreamRunning &&
                             string.Equals(liveAsioScheduler, "MMCSS", StringComparison.OrdinalIgnoreCase);
            if (liveNoMmcss)
            {
                if (enabled)
                {
                    UiTheme.SetPillVisual(_pillNoMmcss, _txtPillNoMmcss, "● NO-MMCSS 稼働中", UiTheme.GreenText, UiTheme.GreenBg, UiTheme.GreenBorder);
                }
                else
                {
                    UiTheme.SetPillVisual(_pillNoMmcss, _txtPillNoMmcss, "稼働中→次回OFF", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                }
            }
            else if (enabled)
            {
                if (liveMmcss)
                {
                    UiTheme.SetPillVisual(_pillNoMmcss, _txtPillNoMmcss, "ON（現在MMCSS）", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                }
                else
                {
                    UiTheme.SetPillVisual(_pillNoMmcss, _txtPillNoMmcss, "ON（次回ASIO反映）", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                }
            }
            else
            {
                UiTheme.SetPillVisual(_pillNoMmcss, _txtPillNoMmcss, "既定OFF（安全）", UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder);
            }
        }

        private void SyncNoMmcssRowFromLastStatus()
        {
            bool enabled = (_lastStatus != null && _lastStatus.NoMmcssDedicatedCore);
            string liveSched = (_lastStatus != null) ? _lastStatus.LiveAsioScheduler : string.Empty;
            bool asioRunning = DriverService.IsAsioStreamRunning(_lastStatus);
            SyncNoMmcssRowVisual(enabled, liveSched, asioRunning);
        }

        private void OnNoMmcssToggleChanged(SegmentedToggle toggle, string newVal)
        {
            if (_suppressEvents || _headlessMode) { return; }
            if (IsBusy || _closing || _switchConfirmOpen)
            {
                SyncNoMmcssRowFromLastStatus();
                return;
            }
            bool wantEnable = string.Equals(newVal, "1", StringComparison.Ordinal);
            bool prevState = (_lastStatus != null && _lastStatus.NoMmcssDedicatedCore);
            if (wantEnable == prevState)
            {
                SyncNoMmcssRowFromLastStatus();
                return;
            }

            if (wantEnable)
            {
                _switchConfirmOpen = true;
                UpdateAllInteractiveStates();
                MessageBoxResult confirm;
                try
                {
                    confirm = MessageBox.Show(
                        this,
                        "【上級者向け・オプトイン機能】\n\n" +
                        "隔離コア限定 NO-MMCSS を有効にしますか？\n\n" +
                        "● 効果：ASIO 再生中に Windows（MMCSS）が毎秒約 196 回行う優先度切替を止め、専用コア上で一定の最上位優先度（降格 0 回）で動かします。\n\n" +
                        "● 前提となる 2 条件（未達時は自動で標準 MMCSS へ安全復帰）：\n" +
                        "  1. 音楽プレーヤーを専用隔離コア（CPU #2 以上・単一コア固定）で動かすこと（単一コア固定アプリはそのコアへ自動追従します）\n" +
                        "  2. 音楽プレーヤーのプロセス優先度を「高（HIGH）」以上にすること\n\n" +
                        "⚠ 注意：同じコアに他アプリや Windows 処理（audiodg / dwm 等）が混ざると音切れする恐れがあります（ドライバ側では他アプリが完全に隔離されているか自動判定できません）。通常環境では OFF（既定）をおすすめします。\n\n" +
                        "※ 設定は HKCU に保存され（UAC 不要）、次回の ASIO 再生開始時から反映されます。",
                        "隔離コア限定 NO-MMCSS の有効化確認",
                        MessageBoxButton.YesNo,
                        MessageBoxImage.Warning,
                        MessageBoxResult.No);
                }
                finally
                {
                    _switchConfirmOpen = false;
                    UpdateAllInteractiveStates();
                }

                if (_closing || IsBusy || confirm != MessageBoxResult.Yes)
                {
                    SyncNoMmcssRowFromLastStatus();
                    return;
                }
            }

            // Advance _statusEpoch BEFORE HKCU write so any in-flight live-monitor tick cannot
            // overwrite the committed opt-in state with a stale pre-toggle snapshot.
            ++_statusEpoch;
            string writeErr;
            if (DriverService.WriteNoMmcssDedicatedCoreToRegistry(wantEnable, out writeErr))
            {
                if (_lastStatus != null) { _lastStatus.NoMmcssDedicatedCore = wantEnable; }
                SyncNoMmcssRowFromLastStatus();
                if (wantEnable)
                {
                    AppendOpLog("[OK] 隔離コア限定 NO-MMCSS を ON（HKCU NoMmcssDedicatedCore=1）に保存しました（次回 ASIO 再生から反映・5重安全ガード付）。");
                    SetStatusBarMessage("隔離コア限定 NO-MMCSS を ON に保存しました（次回 ASIO 再生から反映）", UiTheme.AmberText);
                }
                else
                {
                    AppendOpLog("[OK] 隔離コア限定 NO-MMCSS を既定 OFF（HKCU NoMmcssDedicatedCore=0）に戻しました（次回 ASIO 再生から標準 MMCSS）。");
                    SetStatusBarMessage("隔離コア限定 NO-MMCSS を既定 OFF（安全）に戻しました", UiTheme.GreenText);
                }
            }
            else
            {
                SyncNoMmcssRowFromLastStatus();
                AppendOpLog("[ERR] NO-MMCSS 設定の保存に失敗しました: " + writeErr);
                SetStatusBarMessage("NO-MMCSS 設定の保存に失敗しました", UiTheme.RedText);
            }
        }

        // =====================================================================
        // Right Column Actions: Instant 1-Click Live Tuning (15 Items)
        // =====================================================================
        private void OnSegmentedToggleChanged(SegmentedToggle toggle, string newVal)
        {
            if (_suppressEvents || _headlessMode) { return; }
            if (IsBusy || _closing || _switchConfirmOpen || !_lastStatus.CustomDriverResponding)
            {
                SyncTuningControlsFromSnapshot(_lastStatus.Tuning, _lastStatus.CustomDriverResponding);
                return;
            }
            ApplySingleTuneFlag(toggle.CliFlag, newVal);
        }

        private void OnTuneComboChanged(object sender, SelectionChangedEventArgs e)
        {
            if (_suppressEvents || _headlessMode) { return; }
            if (IsBusy || _closing || _switchConfirmOpen || !_lastStatus.CustomDriverResponding)
            {
                SyncTuningControlsFromSnapshot(_lastStatus.Tuning, _lastStatus.CustomDriverResponding);
                return;
            }
            ComboBox cb = sender as ComboBox;
            string flag = (cb != null) ? (cb.Tag as string) : null;
            string val = GetComboValue(cb);
            if (string.IsNullOrEmpty(flag) || string.IsNullOrEmpty(val)) { return; }
            if (string.Equals(flag, "--preroll", StringComparison.OrdinalIgnoreCase) &&
                string.Equals(val, "clamped", StringComparison.OrdinalIgnoreCase))
            {
                return;
            }
            ApplySingleTuneFlag(flag, val);
        }

        internal static string BuildSingleTuneCtlArgs(
            string flag,
            string value,
            int currentTelemetryMode,
            bool legacyTelemetryByUser,
            bool telemetryLeaseActive,
            bool liveMonitorActive)
        {
            bool needClearCompatTelem =
                !string.Equals(flag, "--telem", StringComparison.OrdinalIgnoreCase) &&
                currentTelemetryMode != 0 &&
                !legacyTelemetryByUser &&
                (telemetryLeaseActive || !liveMonitorActive);
            return "tune " + flag + " " + value + (needClearCompatTelem ? " --telem 0" : string.Empty);
        }

        private void ApplySingleTuneFlag(string flag, string value)
        {
            string ctl = GetCtlExePath();
            if (string.IsNullOrEmpty(ctl))
            {
                AppendOpLog("[ERR] nuddc-ctl.exe が見つかりません。");
                SyncTuningControlsFromSnapshot(_lastStatus.Tuning, _lastStatus.CustomDriverResponding);
                return;
            }

            int curTelem = (_lastStatus != null && _lastStatus.Tuning != null && _lastStatus.Tuning.HasValues)
                ? _lastStatus.Tuning.TelemetryMode
                : 0;
            string args = BuildSingleTuneCtlArgs(
                flag,
                value,
                curTelem,
                _telemetryEnabledByUser,
                _telemetryLeaseActive,
                IsLiveMonitoringActive);
            ++_statusEpoch;
            SetBusy(true);
            AppendOpLog("[CMD] nuddc-ctl " + args);
            RunCtlAsync(ctl, args, 3000,
                delegate(CtlRunResult res)
                {
                    bool needDisconnectRefresh = false;
                    if (res.ExitCode == 0)
                    {
                        DriverService.ParseTuneHeader(res.StdOut, _lastStatus);
                        DriverService.ParseTuningSection(res.StdOut, _lastStatus.Tuning);
                        if (string.Equals(flag, "--preroll", StringComparison.OrdinalIgnoreCase))
                        {
                            int explicitPreroll;
                            if (int.TryParse(value, NumberStyles.Integer, CultureInfo.InvariantCulture, out explicitPreroll) &&
                                explicitPreroll >= 0 && explicitPreroll <= 500)
                            {
                                _lastUnclampedPrerollMs = explicitPreroll;
                            }
                        }
                        else if (_lastStatus.Tuning.HasValues && !_lastStatus.Tuning.IsPrerollClamped)
                        {
                            _lastUnclampedPrerollMs = _lastStatus.Tuning.RateChangePrerollMs;
                        }
                        if (!string.IsNullOrEmpty(DriverService.DetectMatchingPreset(_lastStatus.Tuning, _lastStatus.SampleRateHz)))
                        {
                            _preferCustomCardHighlight = false;
                        }
                        RefreshTuningVisualsFromLastStatus();
                        AppendOpLog(string.Format(CultureInfo.InvariantCulture, "[OK] 詳細設定を反映しました ({0} {1} / {2:F0} ms)", flag, value, res.ElapsedMs));
                        SetStatusBarMessage("詳細設定を即座に反映しました", UiTheme.GreenText);
                        LogImportantNotes(res.StdOut);
                    }
                    else
                    {
                        AppendOpLog("[ERR] 詳細設定の反映失敗: " + DriverService.ExtractFirstErrorLine(res.CombinedOutput));
                        SetStatusBarMessage("詳細設定の反映に失敗しました（診断・ログを確認）", UiTheme.RedText);
                        SyncTuningControlsFromSnapshot(_lastStatus.Tuning, _lastStatus.CustomDriverResponding);
                        needDisconnectRefresh = !DriverService.IsCustomDriverInterfacePresent();
                    }
                    SetBusy(false);
                    if (needDisconnectRefresh)
                    {
                        ScheduleRefreshAfterBusy(true, "詳細設定の反映に失敗しました（デバイス未接続）", UiTheme.RedText);
                    }
                },
                delegate(Exception ex)
                {
                    SetBusy(false);
                    AppendOpLog("[ERR] 詳細設定適用例外: " + ex.Message);
                    SyncTuningControlsFromSnapshot(_lastStatus.Tuning, _lastStatus.CustomDriverResponding);
                });
        }

        private void LogImportantNotes(string text)
        {
            if (string.IsNullOrEmpty(text)) { return; }
            string[] lines = text.Replace("\r\n", "\n").Split('\n');
            for (int i = 0; i < lines.Length; i++)
            {
                string ln = lines[i].Trim();
                if (ln.StartsWith("[NOTE]", StringComparison.OrdinalIgnoreCase) ||
                    ln.StartsWith("[WARN]", StringComparison.OrdinalIgnoreCase) ||
                    ln.StartsWith("[OK]", StringComparison.OrdinalIgnoreCase))
                {
                    AppendOpLog("  " + ln);
                }
            }
        }

        // =====================================================================
        // Diagnostics & On-Demand Live Monitor (OFF by default, ONLY in Diag Window)
        // =====================================================================
        public void StartDiagnosticReport(string subCmd, string title)
        {
            if (IsBusy || _closing || _switchConfirmOpen) { return; }
            if (!_lastStatus.CustomDriverResponding)
            {
                _activeDiagReportKind = DiagReportKind.Diag;
                _diagReportText =
                    "=== カスタムドライバ未接続 ===" + Environment.NewLine +
                    "[INFO] 現在のドライバ状態: " + _lastStatus.ResolvedBindingLabel + Environment.NewLine +
                    "[INFO] nuddc-ctl " + subCmd + " は Hybrid版 または Direct版 の稼働中に取得できます。";
                if (_diagWindow != null) { _diagWindow.SelectView(false); }
                AppendOpLog("[WARN] " + title + ": 現在 " + _lastStatus.ResolvedBindingLabel + " のため取得できません。");
                return;
            }
            string ctl = GetCtlExePath();
            if (string.IsNullOrEmpty(ctl)) { AppendOpLog("[ERR] nuddc-ctl.exe が見つかりません。"); return; }

            long epoch = ++_statusEpoch;
            SetBusy(true);
            AppendOpLog("[CMD] nuddc-ctl " + subCmd);
            RunCtlAsync(ctl, subCmd, 4000,
                delegate(CtlRunResult res)
                {
                    bool stale = _closing || (epoch != _statusEpoch);
                    SetBusy(false);
                    if (stale || _closing) { return; }
                    CompleteDiagnosticReport(subCmd, title, res);
                },
                delegate(Exception ex)
                {
                    bool stale = _closing || (epoch != _statusEpoch);
                    SetBusy(false);
                    if (stale || _closing) { return; }
                    AppendOpLog("[ERR] 診断取得例外: " + ex.Message);
                });
        }

        internal void CompleteDiagnosticReport(string subCmd, string title, CtlRunResult res)
        {
            if (string.Equals(subCmd, "stats", StringComparison.OrdinalIgnoreCase))
            {
                _activeDiagReportKind = DiagReportKind.Stats;
            }
            else if (string.Equals(subCmd, "caps", StringComparison.OrdinalIgnoreCase))
            {
                _activeDiagReportKind = DiagReportKind.Caps;
            }
            else
            {
                _activeDiagReportKind = DiagReportKind.Diag;
            }

            int exitCode = (res != null) ? res.ExitCode : -1;
            _diagReportText = (res == null || string.IsNullOrEmpty(res.CombinedOutput))
                ? ("(出力なし / exit code " + exitCode + ")")
                : res.CombinedOutput;

            if (exitCode == 0)
            {
                AppendOpLog("[OK] " + title + " を取得しました。");
                if (string.Equals(subCmd, "diag", StringComparison.OrdinalIgnoreCase))
                {
                    _lastStatus.LiveAsioScheduler = string.Empty;
                    DriverService.ParseDiagOutput(res.StdOut, _lastStatus);
                    ApplyStatusToUi(_lastStatus);
                }
                else if (string.Equals(subCmd, "stats", StringComparison.OrdinalIgnoreCase))
                {
                    DriverStatusSnapshot fresh = new DriverStatusSnapshot();
                    fresh.CustomDriverResponding = true;
                    DriverService.ParseStatsOutput(res.StdOut, fresh);
                    DriverService.CarryForwardLiveTickContext(_lastStatus, fresh);
                    ApplyStatusToUi(fresh);
                }
            }
            else
            {
                AppendOpLog("[WARN] " + title + " 終了コード " + exitCode);
            }

            if (_diagWindow != null) { _diagWindow.SelectView(false); }
        }

        internal bool IsLiveMonitorVisibilityMinimized()
        {
            return WindowState == WindowState.Minimized ||
                   (_diagWindow != null && _diagWindow.WindowState == WindowState.Minimized);
        }

        internal void OnMonitorWindowStateChanged()
        {
            if (_closing || !IsLiveMonitorVisibilityMinimized()) { return; }
            if (_stopLiveMonitorInFlight || _pendingTelemetryStopAfterBusy) { return; }
            if (IsLiveMonitoringActive || _telemetryLeaseActive || _telemetryEnabledByUser)
            {
                StopLiveMonitoring(true, null);
                _liveMonitorAutoStoppedByMinimize = true;
                _liveMonitorReadout = MinimizeAutoStopReadout;
                AppendOpLog("[INFO] ウィンドウ最小化を検出したため、ライブ統計監視を自動停止しました（静音復帰）。");
                SyncDiagWindowLiveVisual();
            }
        }

        internal bool ShouldAbortLiveMonitorStart(DiagnosticsWindow expectedDiag)
        {
            return _diagWindow == null ||
                   _diagWindow.IsClosing ||
                   (expectedDiag != null && !ReferenceEquals(_diagWindow, expectedDiag)) ||
                   _closing ||
                   _switchConfirmOpen ||
                   IsLiveMonitorVisibilityMinimized();
        }

        internal void CompleteLiveMonitorStart(DiagnosticsWindow expectedDiag, CtlRunResult res, Action restoreTelemetryAction)
        {
            if (res == null || res.ExitCode != 0)
            {
                AppendOpLog("[WARN] ライブ監視を開始できません: " + (res != null ? DriverService.ExtractFirstErrorLine(res.CombinedOutput) : "unknown"));
                return;
            }
            if (ShouldAbortLiveMonitorStart(expectedDiag))
            {
                _telemetryEnabledByUser = true;
                AppendOpLog("[INFO] ウィンドウが閉じられた（または最小化・状態が変化した）ため、ライブ監視を開始せず TelemetryMode=0 へ復帰します。");
                if (restoreTelemetryAction != null)
                {
                    restoreTelemetryAction();
                }
                else
                {
                    StopLiveMonitoring(true, null);
                }
                return;
            }
            _liveMonitorAutoStoppedByMinimize = false;
            _telemetryEnabledByUser = true;
            if (_liveTimer == null)
            {
                _liveTimer = new DispatcherTimer();
                _liveTimer.Interval = TimeSpan.FromSeconds(1.0);
                _liveTimer.Tick += OnLiveTimerTick;
            }
            _liveTimer.Start();
            _liveMonitorReadout = "ライブ監視 ON（1秒ごとに統計取得中...）";
            AppendOpLog("[INFO] ライブ統計監視を ON にしました（TelemetryMode=1 / ウィンドウを閉じると自動 OFF）。");
            SyncDiagWindowLiveVisual();
            if (!_headlessMode)
            {
                OnLiveTimerTick(this, EventArgs.Empty);
            }
        }

        private void ReleaseActiveTelemetryLease()
        {
            _telemetryLeaseActive = false;
            if (_lastStatus != null && _lastStatus.Tuning != null)
            {
                _lastStatus.Tuning.TelemLeaseActive = false;
                _lastStatus.Tuning.ExtFlagsRaw &= ~0x8000;
            }
            if (ReleaseTelemetryLeaseForTest != null)
            {
                ReleaseTelemetryLeaseForTest();
            }
            else
            {
                _telemLease.Release();
            }
        }

        internal void CompleteLiveMonitorLeaseStart(DiagnosticsWindow expectedDiag, TelemetryLeaseAcquireResult leaseRes)
        {
            if (leaseRes == null || leaseRes.Status != TelemetryLeaseAcquireStatus.Acquired)
            {
                AppendOpLog("[WARN] ライブ監視リースを取得できません: " + (leaseRes != null ? leaseRes.ErrorMessage : "unknown"));
                return;
            }
            if (ShouldAbortLiveMonitorStart(expectedDiag))
            {
                ReleaseActiveTelemetryLease();
                AppendOpLog("[INFO] ウィンドウが閉じられた（または最小化・状態が変化した）ため、TelemetryLease を即時解放しました。");
                return;
            }
            _liveMonitorAutoStoppedByMinimize = false;
            _telemetryLeaseActive = true;
            if (_liveTimer == null)
            {
                _liveTimer = new DispatcherTimer();
                _liveTimer.Interval = TimeSpan.FromSeconds(1.0);
                _liveTimer.Tick += OnLiveTimerTick;
            }
            _liveTimer.Start();
            _liveMonitorReadout = "ライブ監視 ON（TelemetryLease / 1秒ごとに統計取得中...）";
            AppendOpLog("[INFO] ライブ統計監視を ON にしました（FileObject TelemetryLease / 終了・異常終了時にカーネル自動解放）。");
            SyncDiagWindowLiveVisual();
            if (!_headlessMode)
            {
                OnLiveTimerTick(this, EventArgs.Empty);
            }
        }

        public void ToggleLiveMonitorFromDiag()
        {
            if (IsBusy || _closing || _switchConfirmOpen) { return; }
            if (IsLiveMonitoringActive)
            {
                StopLiveMonitoring(true, null);
                return;
            }
            if (!_lastStatus.CustomDriverResponding)
            {
                AppendOpLog("[WARN] カスタムドライバ未接続のためライブ監視を開始できません。");
                return;
            }

            DiagnosticsWindow expectedDiag = _diagWindow;
            ++_statusEpoch;
            SetBusy(true);

            // Prefer lifetime-bound FileObject TelemetryLease (zero TelemetryMode mutation, crash-safe)
            Action<TelemetryLeaseAcquireResult> handleLeaseResult = delegate(TelemetryLeaseAcquireResult leaseRes)
            {
                if (leaseRes != null && leaseRes.Status == TelemetryLeaseAcquireStatus.Acquired)
                {
                    SetBusy(false);
                    CompleteLiveMonitorLeaseStart(expectedDiag, leaseRes);
                    return;
                }
                if (leaseRes != null && leaseRes.Status == TelemetryLeaseAcquireStatus.UnsupportedLegacy)
                {
                    if (ShouldAbortLiveMonitorStart(expectedDiag))
                    {
                        SetBusy(false);
                        return;
                    }
                    string legacyCtl = GetCtlExePath();
                    if (string.IsNullOrEmpty(legacyCtl))
                    {
                        SetBusy(false);
                        AppendOpLog("[ERR] nuddc-ctl.exe が見つかりません。");
                        return;
                    }
                    // Legacy driver fallback: use tune --telem 1
                    _legacyTelemStartInFlight = true;
                    RunTrackedTelemetryEnableCtlAsync(legacyCtl, "tune --telem 1", 3000,
                        delegate(CtlRunResult res)
                        {
                            _legacyTelemStartInFlight = false;
                            SetBusy(false);
                            CompleteLiveMonitorStart(expectedDiag, res, null);
                        },
                        delegate(Exception ex)
                        {
                            _legacyTelemStartInFlight = false;
                            SetBusy(false);
                            AppendOpLog("[ERR] ライブ統計監視開始エラー: " + ex.Message);
                        });
                    return;
                }
                SetBusy(false);
                CompleteLiveMonitorLeaseStart(expectedDiag, leaseRes);
            };

            if (AcquireTelemetryLeaseForTest != null)
            {
                handleLeaseResult(AcquireTelemetryLeaseForTest());
                return;
            }

            if (string.IsNullOrEmpty(GetCtlExePath()))
            {
                SetBusy(false);
                AppendOpLog("[ERR] nuddc-ctl.exe が見つかりません。");
                return;
            }

            RunBackground<TelemetryLeaseAcquireResult>(
                delegate { return _telemLease.Acquire(); },
                handleLeaseResult,
                delegate(Exception ex)
                {
                    SetBusy(false);
                    AppendOpLog("[ERR] ライブ統計監視リース開始エラー: " + ex.Message);
                });
        }

        internal void HandleLivePollFailure(string reason)
        {
            const string autoStopReadout = "ライブ監視: 自動停止（デバイス応答なし — 接続確認後に再開してください）";
            bool needLegacyRestore = !_telemetryLeaseActive && (_telemetryEnabledByUser || _stopLiveMonitorInFlight);

            if (_liveTimer != null) { _liveTimer.Stop(); }
            if (_telemetryLeaseActive) { ReleaseActiveTelemetryLease(); }
            _liveMonitorAutoStoppedByMinimize = false;
            AppendOpLog("[WARN] ライブ監視の統計取得に失敗したため自動停止しました: " + (string.IsNullOrEmpty(reason) ? "unknown" : reason));

            Action finishAutoStop = delegate
            {
                if (_closing) { return; }
                _liveMonitorReadout = autoStopReadout;
                SyncDiagWindowLiveVisual();
                if (!_headlessMode && !IsBusy && !_switchConfirmOpen)
                {
                    StartRefreshStatus(false);
                }
            };

            if (needLegacyRestore)
            {
                StopLiveMonitoring(true, finishAutoStop);
                if (!_closing)
                {
                    _liveMonitorReadout = autoStopReadout;
                    SyncDiagWindowLiveVisual();
                }
                return;
            }

            _telemetryEnabledByUser = false;
            _pendingTelemetryStopAfterBusy = false;
            finishAutoStop();
        }

        private void OnLiveTimerTick(object sender, EventArgs e)
        {
            if (IsLiveMonitorVisibilityMinimized())
            {
                OnMonitorWindowStateChanged();
                return;
            }
            if (_livePollInFlight || IsBusy || _closing || _switchConfirmOpen || !IsLiveMonitoringActive) { return; }
            string ctl = GetCtlExePath();
            if (string.IsNullOrEmpty(ctl))
            {
                HandleLivePollFailure("nuddc-ctl.exe が見つかりません。");
                return;
            }
            long epoch = _statusEpoch;
            _livePollInFlight = true;
            RunCtlAsync(ctl, "stats", 1800,
                delegate(CtlRunResult res)
                {
                    _livePollInFlight = false;
                    if (_closing || _switchConfirmOpen || !IsLiveMonitoringActive) { return; }
                    if (_busyCount > 0 || epoch != _statusEpoch) { return; }
                    if (res == null || res.ExitCode != 0)
                    {
                        HandleLivePollFailure(res != null ? DriverService.ExtractFirstErrorLine(res.CombinedOutput) : "unknown");
                        return;
                    }

                    DriverStatusSnapshot fresh = new DriverStatusSnapshot();
                    fresh.CustomDriverResponding = true;
                    DriverService.ParseStatsOutput(res.StdOut, fresh);
                    DriverService.CarryForwardLiveTickContext(_lastStatus, fresh);

                    _liveMonitorReadout = string.Format(
                        CultureInfo.InvariantCulture,
                        "DPC({0}): {1} | {2} | FB: {3} | {4}",
                        fresh.DpcCount, fresh.DpcSummary, fresh.EffectiveCpuCore, fresh.FeedbackSummary, DriverService.BuildTechnicalSummaryLine(fresh));
                    ApplyStatusToUi(fresh);
                },
                delegate(Exception ex)
                {
                    _livePollInFlight = false;
                    if (_closing || _switchConfirmOpen || !IsLiveMonitoringActive) { return; }
                    if (_busyCount > 0 || epoch != _statusEpoch) { return; }
                    HandleLivePollFailure(ex != null ? ex.Message : "unknown");
                });
        }

        private void DrainStopLiveMonitorContinuations()
        {
            if (_stopLiveMonitorContinuations.Count == 0) { return; }
            Action[] pending = _stopLiveMonitorContinuations.ToArray();
            _stopLiveMonitorContinuations.Clear();
            for (int i = 0; i < pending.Length; i++)
            {
                if (pending[i] != null) { pending[i](); }
            }
        }

        public void StopLiveMonitoring(bool restoreTelemetryToZero, Action onCompleted)
        {
            if (_liveTimer != null) { _liveTimer.Stop(); }
            _liveMonitorAutoStoppedByMinimize = false;
            _liveMonitorReadout = DefaultLiveMonitorOffReadout;

            if (_telemetryLeaseActive)
            {
                ReleaseActiveTelemetryLease();
                AppendOpLog("[INFO] ライブ統計監視を OFF に戻しました（TelemetryLease 解放 / 静音復帰）。");
            }
            SyncDiagWindowLiveVisual();

            if (restoreTelemetryToZero && (_telemetryEnabledByUser || _stopLiveMonitorInFlight))
            {
                if (_stopLiveMonitorInFlight)
                {
                    if (onCompleted != null) { _stopLiveMonitorContinuations.Add(onCompleted); }
                    return;
                }
                if (IsBusy)
                {
                    _pendingTelemetryStopAfterBusy = true;
                    if (onCompleted != null) { _stopLiveMonitorContinuations.Add(onCompleted); }
                    return;
                }

                if (onCompleted != null) { _stopLiveMonitorContinuations.Add(onCompleted); }

                Action<bool, string> finishStop = delegate(bool ok, string errDetail)
                {
                    _stopLiveMonitorInFlight = false;
                    _pendingTelemetryStopAfterBusy = false;
                    _telemetryEnabledByUser = false;
                    if (ok)
                    {
                        if (_lastStatus != null && _lastStatus.Tuning != null)
                        {
                            _lastStatus.Tuning.TelemetryMode = 0;
                        }
                        AppendOpLog("[INFO] ライブ統計監視を OFF に戻しました（TelemetryMode=0 / 静音復帰）。");
                    }
                    else
                    {
                        AppendOpLog("[WARN] TelemetryMode=0 への復帰に失敗しました（デバイス未接続の可能性）: " + (string.IsNullOrEmpty(errDetail) ? "unknown" : errDetail));
                    }
                    Action[] pending = _stopLiveMonitorContinuations.ToArray();
                    _stopLiveMonitorContinuations.Clear();
                    SetBusy(false);
                    SyncDiagWindowLiveVisual();
                    for (int i = 0; i < pending.Length; i++)
                    {
                        if (pending[i] != null) { pending[i](); }
                    }
                };

                if (StopTelemetryRunnerForTest != null)
                {
                    ++_statusEpoch;
                    _stopLiveMonitorInFlight = true;
                    _pendingTelemetryStopAfterBusy = false;
                    SetBusy(true);
                    StopTelemetryRunnerForTest(delegate(bool ok) { finishStop(ok, ok ? string.Empty : "simulated failure"); });
                    return;
                }

                string ctl = GetCtlExePath();
                if (!string.IsNullOrEmpty(ctl))
                {
                    ++_statusEpoch;
                    _stopLiveMonitorInFlight = true;
                    _pendingTelemetryStopAfterBusy = false;
                    SetBusy(true);
                    RunCtlAsync(ctl, "tune --telem 0", 2000,
                        delegate(CtlRunResult res)
                        {
                            bool ok = (res != null && res.ExitCode == 0);
                            string errDetail = ok ? string.Empty : (res != null ? DriverService.ExtractFirstErrorLine(res.CombinedOutput) : "unknown");
                            finishStop(ok, errDetail);
                        },
                        delegate(Exception ex)
                        {
                            finishStop(false, ex != null ? ex.Message : "unknown");
                        });
                    return;
                }

                _telemetryEnabledByUser = false;
                _pendingTelemetryStopAfterBusy = false;
                SyncDiagWindowLiveVisual();
                DrainStopLiveMonitorContinuations();
                return;
            }
            if (onCompleted != null) { onCompleted(); }
        }

        public void OnDiagnosticsWindowClosing()
        {
            if (IsLiveMonitoringActive || _telemetryLeaseActive || _telemetryEnabledByUser || _stopLiveMonitorInFlight)
            {
                StopLiveMonitoring(true, null);
            }
        }

        private void SyncDiagWindowLiveVisual()
        {
            bool liveOn = IsLiveMonitoringActive;
            bool locked = IsBusy || _switchConfirmOpen;
            if (_btnOpenDiag != null)
            {
                string nextBtnLabel = liveOn ? "● 診断・ログ" : "診断・ログ";
                if (!string.Equals(_btnOpenDiag.Content as string, nextBtnLabel, StringComparison.Ordinal))
                {
                    _btnOpenDiag.Content = nextBtnLabel;
                }
            }
            if (_diagWindow != null)
            {
                bool customReady = (_lastStatus != null && _lastStatus.CustomDriverResponding);
                bool isAutoStopAlert = !string.IsNullOrEmpty(_liveMonitorReadout) &&
                                       _liveMonitorReadout.IndexOf("自動停止", StringComparison.Ordinal) >= 0;
                string displayReadout = liveOn
                    ? _liveMonitorReadout
                    : ((!isAutoStopAlert && customReady)
                        ? ("静粛スナップショット (監視OFF): " + DriverService.BuildTechnicalSummaryLine(_lastStatus))
                        : _liveMonitorReadout);
                _diagWindow.UpdateLiveMonitorVisual(liveOn, displayReadout, locked, customReady);
            }
        }

        private static void SetEnabledIfChanged(UIElement elem, bool enabled)
        {
            if (elem != null && elem.IsEnabled != enabled) { elem.IsEnabled = enabled; }
        }

        // =====================================================================
        // Busy Lock & Clean Exit
        // =====================================================================
        public void SetBusy(bool busy)
        {
            if (busy)
            {
                _busyCount++;
            }
            else if (_busyCount > 0)
            {
                _busyCount--;
            }
            Cursor nextCursor = IsBusy ? Cursors.Wait : Cursors.Arrow;
            if (!ReferenceEquals(Cursor, nextCursor)) { Cursor = nextCursor; }
            UpdateAllInteractiveStates();

            if (!busy && _busyCount == 0 && _pendingTelemetryStopAfterBusy && !_closing && !_stopLiveMonitorInFlight)
            {
                _pendingTelemetryStopAfterBusy = false;
                if (_telemetryEnabledByUser)
                {
                    bool preserveMinimizeNotice = _liveMonitorAutoStoppedByMinimize;
                    StopLiveMonitoring(true, null);
                    if (preserveMinimizeNotice)
                    {
                        _liveMonitorAutoStoppedByMinimize = true;
                        _liveMonitorReadout = MinimizeAutoStopReadout;
                        SyncDiagWindowLiveVisual();
                    }
                }
                else
                {
                    DrainStopLiveMonitorContinuations();
                }
            }
        }

        public void UpdateAllInteractiveStates()
        {
            bool idle = !IsBusy && !_switchConfirmOpen;
            bool customReady = (_lastStatus != null && _lastStatus.CustomDriverResponding);
            bool liveControlOk = idle && customReady;

            SetEnabledIfChanged(_btnRefresh, idle);
            _cardDriverHybrid.SetInteractive(idle);
            _cardDriverAsio.SetInteractive(idle);
            _cardDriverUninstall.SetInteractive(idle);

            _cardPresetUltraQuiet.SetInteractive(liveControlOk);
            _cardPresetBalanced.SetInteractive(liveControlOk);
            _cardPresetLowLatency.SetInteractive(liveControlOk);
            _cardPresetCompat.SetInteractive(liveControlOk);
            _cardPresetCustom.SetInteractive(liveControlOk);
            SetEnabledIfChanged(_btnSaveCustomPreset, liveControlOk);
            SetEnabledIfChanged(_chkPresetAutoBuffer, liveControlOk);

            SetEnabledIfChanged(_cmbAsioBuffer, idle);
            SetEnabledIfChanged(_btnApplyBuffer, idle);
            if (_togNoMmcss != null) { _togNoMmcss.SetInteractiveEnabled(idle); }
            SetEnabledIfChanged(_btnReloadTuning, liveControlOk);

            _togZeroCopy.SetInteractiveEnabled(liveControlOk);
            _togFbAlign.SetInteractiveEnabled(liveControlOk);
            _togFbSparse.SetInteractiveEnabled(liveControlOk);
            _togChainedMdl.SetInteractiveEnabled(liveControlOk);
            _togPpmCache.SetInteractiveEnabled(liveControlOk);
            _togFbFilter.SetInteractiveEnabled(liveControlOk);
            _togStartMode.SetInteractiveEnabled(liveControlOk);

            SetEnabledIfChanged(_cmbUrbMs, liveControlOk);
            SetEnabledIfChanged(_cmbQueue, liveControlOk);
            SetEnabledIfChanged(_cmbFbUrb, liveControlOk);
            SetEnabledIfChanged(_cmbIirK, liveControlOk);
            SetEnabledIfChanged(_cmbSimd, liveControlOk);
            SetEnabledIfChanged(_cmbBatch, liveControlOk);
            SetEnabledIfChanged(_cmbPrerollMs, liveControlOk);
            SetEnabledIfChanged(_cmbPacing, liveControlOk);

            SyncDiagWindowLiveVisual();
        }

        private void OnAppSessionEnding(object sender, SessionEndingCancelEventArgs e)
        {
            PerformSyncExitCleanup();
        }

        private void OnMainClosing(object sender, CancelEventArgs e)
        {
            PerformSyncExitCleanup();
        }

        internal void PerformSyncExitCleanup()
        {
            if (_sessionEndingHooked && Application.Current != null)
            {
                Application.Current.SessionEnding -= OnAppSessionEnding;
                _sessionEndingHooked = false;
            }
            if (_hwndSource != null)
            {
                try { _hwndSource.RemoveHook(WndProcHook); } catch (Exception) { }
                _hwndSource = null;
            }
            lock (_activeTelemLock)
            {
                _closing = true;
                Process activeTelem = _activeTelemProc;
                if (activeTelem != null)
                {
                    try
                    {
                        if (!activeTelem.WaitForExit(500))
                        {
                            try { activeTelem.Kill(); } catch (Exception) { }
                            try { activeTelem.WaitForExit(300); } catch (Exception) { }
                        }
                    }
                    catch (Exception) { }
                    _activeTelemProc = null;
                }
            }
            if (_liveTimer != null)
            {
                _liveTimer.Stop();
                _liveTimer.Tick -= OnLiveTimerTick;
                _liveTimer = null;
            }
            _stopLiveMonitorContinuations.Clear();

            if (_telemetryLeaseActive && ReleaseTelemetryLeaseForTest != null)
            {
                ReleaseActiveTelemetryLease();
            }
            else
            {
                _telemetryLeaseActive = false;
                if (_lastStatus != null && _lastStatus.Tuning != null)
                {
                    _lastStatus.Tuning.TelemLeaseActive = false;
                    _lastStatus.Tuning.ExtFlagsRaw &= ~0x8000;
                }
            }
            _telemLease.Dispose();

            bool needReset = _telemetryEnabledByUser || _legacyTelemStartInFlight || _pendingTelemetryStopAfterBusy || _stopLiveMonitorInFlight;
            _liveMonitorAutoStoppedByMinimize = false;
            _telemetryEnabledByUser = false;
            _legacyTelemStartInFlight = false;
            _pendingTelemetryStopAfterBusy = false;
            _stopLiveMonitorInFlight = false;

            if (!_headlessMode && needReset)
            {
                string ctl = GetCtlExePath();
                if (!string.IsNullOrEmpty(ctl))
                {
                    DriverService.RunCtl(ctl, "tune --telem 0", 1500);
                }
            }
        }
    }

    // =========================================================================
    // Offscreen Preview Renderer (--dump-previews <dir>) — ZERO Visible Windows!
    // =========================================================================
    internal static class PreviewDumper
    {
        public static int DumpAll(string outDir)
        {
            try
            {
                if (string.IsNullOrEmpty(outDir)) { return 1; }
                Directory.CreateDirectory(outDir);

                string repoRoot = PathResolver.FindRepoRoot();

                // Always synthesize clean Public Edition state (never leak host hardware/CPU details)
                DriverStatusSnapshot mainSnap = SelfTestRunner.BuildSyntheticHybridSnapshot(PathResolver.FindCtlExe(repoRoot), "ASIO", true);
                mainSnap.SampleRateHz = 44100;
                mainSnap.AsioBufferFrames = 1;
                mainSnap.AsioBufferDisplay = "自動 (URB同期: 3528/3072/7056)";
                mainSnap.Tuning.SimdMode = "sse2-nt";
                mainSnap.Tuning.BatchMultiplier = 1;
                mainSnap.Tuning.BatchMultiplierEff = 1;
                mainSnap.Tuning.Pacing = "ds";

                // 1. Main Window (1180 x 780 @ 144 DPI = 1770 x 1170 px) highlighting ASIO Batch row + live guide
                MainWindow mw = new MainWindow(repoRoot, 0U, true);
                mw.ApplyStatusToUi(mainSnap);
                mw.SetStatusBarMessage("状態を更新しました — Hybrid版（ASIO + WASAPI）", UiTheme.GreenText);
                mw.HighlightSettingRow(mw.RowBatch);
                mw.ShowGuideByKey("batch");
                RenderElementToPng(mw.RootContent, 1180, 780, 144.0, System.IO.Path.Combine(outDir, "preview_main.png"));

                // 2. Diagnostics Window (1140 x 590 @ 144 DPI = 1710 x 885 px)
                DiagnosticsWindow dw = new DiagnosticsWindow(mw);
                string diagSample =
                    "=== NU-DDC Unofficial Minimal Diagnostic Report (nuddc-ctl v1.2.9.0) ===\r\n" +
                    "[OK]   Kernel IOCTLs: TelemetryLease (0x807) + Live ASIO Info (0x808) ACTIVE.\r\n" +
                    "[OK]   Windows TESTSIGNING boot option: ACTIVE.\r\n" +
                    "[OK]   ASIO COM InprocServer32: x64=OK | x86=OK.\r\n" +
                    "[OK]   Installed ASIO DLL directory clean (0 leftover *.old.* stale DLLs).\r\n" +
                    "[OK]   Live PnP Driver: v1.2.9.0 (nuddc_hybrid.inf).\r\n" +
                    "[OK]   NU-DDC USB selective-suspend / D3-idle flags: DISABLED (0).\r\n" +
                    "[OK]   Edition: Hybrid (ASIO + WASAPI | KS Child: CONNECTED).\r\n" +
                    "[OK]   USB ID matches WATERFALL NU-DDC (VID_20B1&PID_3066).\r\n" +
                    "[OK]   UAC2 topology verified (AC=0, Sel=40, Clk=41, FU=10, DFU=2 isolated).\r\n" +
                    "[OK]   Feature Unit 10 bit-perfect guard active (flags=0x4).\r\n" +
                    "[OK]   Stream state: RUNNING (Owner: ASIO, 44100 Hz, PCM32).\r\n" +
                    "[OK]   Zero XRUN / dropped packets / BadStartFrame / USBD errors.\r\n" +
                    "[OK]   DMA Zero-Copy=1 (zc_urbs=1280, copy_fallback=0, 100.00% ZC).\r\n" +
                    "[OK]   DMA Pools: <4GB (Out<4GB|Fb<4GB); ASIO Zero-Copy SHM uses native 64-bit SG DMA.\r\n" +
                    "[OK]   Chained MDL (100% Zero-Copy wrap): ACTIVE (xHCI ChainedMdls supported; 0% wrap copy).\r\n" +
                    "[OK]   Feedback filter=ultra-pure, fb_urb=16ms, fb_align=1, valid=320, smoothed=5.51250 (+0.1 ppm).\r\n" +
                    "[OK]   Sparse 1-pkt FB (62.5 Hz): ACTIVE (OUT-end MSI coalesced).\r\n" +
                    "[OK]   ExtFlags=0x7507 (FbSparse=ON, ChainedMdl=ON, PpmCache=HIT, CrystalLock=LOCKED, Type2=ACTIVE).\r\n" +
                    "[OK]   Telemetry=0 (Silent), ASIO SIMD=sse2-nt, ASIO Batch=1x, RatePreroll=40ms.\r\n" +
                    "[OK]   ASIO Runtime (IOCTL 0x808): ACTIVE_OWNER | TargetCPU=auto (OS scheduler) | Buf=3528 fr.\r\n" +
                    "[OK]   No tuning parameters clamped.\r\n" +
                    "[OK]   Streaming EP0 silence verified (DebugEp0PollMs=0, polls=0).\r\n" +
                    "[OK]   HKCU PreferredBufferFrames=harmonic (3528 / 3072 / 7056)\r\n\r\n" +
                    "Overall: HEALTHY (0 errors, 0 warnings)";
                dw.SetPreviewContent(
                    diagSample,
                    true,
                    "静粛スナップショット（監視OFF）：ZC=100.00% | DMA=SHM 64b-SG / Pool<4GB | SparseFB=ON | ChainedMDL=ON | PPM=HIT | Preroll=40ms | SIMD=sse2-nt | Batch=1x | Clamp=none | XRUN(U:0/D:0/SF:0)");
                RenderElementToPng(dw.RootContent, 1140, 590, 144.0, System.IO.Path.Combine(outDir, "preview_diag.png"));

                // 3. Help Reference Window (780 x 640 @ 144 DPI) + Card range previews for visual QA (6..10 & 11..15+Buffer+CrystalLock)
                HelpReferenceWindow hw = new HelpReferenceWindow();
                RenderElementToPng(hw.RootContent, 780, 640, 144.0, System.IO.Path.Combine(outDir, "preview_help.png"));

                Border help6To10 = HelpReferenceWindow.BuildCardsRangePreview(
                    5, 9, false, false,
                    "詳細設定 説明一覧（6〜10：FB Filter / Pacing / StartMode / URB Length / URB Queue）");
                RenderAutoHeightElementToPng(help6To10, 780, 144.0, System.IO.Path.Combine(outDir, "preview_help_6_10.png"));

                Border help11To15 = HelpReferenceWindow.BuildCardsRangePreview(
                    10, 14, true, true,
                    "詳細設定 説明一覧（11〜15＋URB同期バッファ＋上級設定＋Crystal Lock）");
                RenderAutoHeightElementToPng(help11To15, 780, 144.0, System.IO.Path.Combine(outDir, "preview_help_11_15.png"));

                Console.WriteLine("[OK] Dumped 5 offscreen 144-DPI WPF previews to: " + outDir);
                return 0;
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine("[ERR] --dump-previews failed: " + ex);
                return 1;
            }
        }

        private static void RenderAutoHeightElementToPng(FrameworkElement elem, int width, double dpi, string filePath)
        {
            UiTheme.ApplyElementDefaults(elem);
            elem.Width = width;
            elem.Measure(new Size(width, double.PositiveInfinity));
            int h = Math.Max(200, (int)Math.Ceiling(elem.DesiredSize.Height) + 8);
            RenderElementToPng(elem, width, h, dpi, filePath);
        }

        private static void RenderElementToPng(FrameworkElement elem, int width, int height, double dpi, string filePath)
        {
            // Detach from Window or ScrollViewer so RenderTargetBitmap works purely offscreen without creating any HWND
            ContentControl parentCc = elem.Parent as ContentControl;
            if (parentCc != null) { parentCc.Content = null; }
            elem.Width = double.NaN;
            elem.Height = double.NaN;

            Border host = new Border();
            host.Background = UiTheme.CanvasBg;
            host.Width = width;
            host.Height = height;
            host.Child = elem;
            UiTheme.ApplyElementDefaults(host);

            Size sz = new Size(width, height);
            host.Measure(sz);
            host.Arrange(new Rect(0, 0, width, height));
            host.UpdateLayout();

            int pxW = (int)Math.Round(width * (dpi / 96.0));
            int pxH = (int)Math.Round(height * (dpi / 96.0));
            RenderTargetBitmap rtb = new RenderTargetBitmap(pxW, pxH, dpi, dpi, PixelFormats.Pbgra32);
            rtb.Render(host);

            PngBitmapEncoder enc = new PngBitmapEncoder();
            enc.Frames.Add(BitmapFrame.Create(rtb));
            using (FileStream fs = new FileStream(filePath, FileMode.Create, FileAccess.Write))
            {
                enc.Save(fs);
            }
            host.Child = null;
        }
    }

    // =========================================================================
    // Headless Self-Test Suite (--self-test) — Zero Windows Shown, Exit 0
    // =========================================================================
    internal static class SelfTestRunner
    {
        public static int Run()
        {
            if (Console.IsOutputRedirected)
            {
                try
                {
                    StreamWriter utf8Out = new StreamWriter(Console.OpenStandardOutput(), new UTF8Encoding(false));
                    utf8Out.AutoFlush = true;
                    Console.SetOut(utf8Out);
                }
                catch (Exception) { }
            }
            else
            {
                NativeMethods.AttachConsole(NativeMethods.ATTACH_PARENT_PROCESS);
                try { Console.OutputEncoding = Encoding.UTF8; } catch (Exception) { }
            }

            List<string> failures = new List<string>();
            Console.WriteLine("=== NU-DDC Unofficial WPF GUI Self-Test (--self-test) ===");

            string repoRoot = PathResolver.FindRepoRoot();
            string ctlExe = PathResolver.FindCtlExe(repoRoot);
            Console.WriteLine("[INFO] RepoRoot   : " + repoRoot);
            Console.WriteLine("[INFO] nuddc-ctl  : " + (string.IsNullOrEmpty(ctlExe) ? "(not found)" : ctlExe));

            if (string.IsNullOrEmpty(ctlExe) || !File.Exists(ctlExe)) { failures.Add("nuddc-ctl.exe not found."); }
            else { Console.WriteLine("[PASS] nuddc-ctl.exe path resolution OK"); }

            string[] requiredScripts = new string[] { "_nuddc_public_common.ps1", "install_or_switch.ps1", "uninstall.ps1" };
            bool scriptsOk = true;
            for (int i = 0; i < requiredScripts.Length; i++)
            {
                string sp = PathResolver.GetScriptPath(repoRoot, requiredScripts[i]);
                if (!File.Exists(sp)) { failures.Add("Missing switch script: " + sp); scriptsOk = false; }
            }
            if (scriptsOk) { Console.WriteLine("[PASS] All 3 public driver scripts resolved OK"); }

            DriverStatusSnapshot liveSnap = DriverService.ReadFullStatus(repoRoot);
            Console.WriteLine(string.Format(CultureInfo.InvariantCulture,
                "[PASS] Read-only PnP/HKCU probe OK | Binding={0} | PnPService={1} | Buffer={2}",
                liveSnap.ResolvedBindingLabel,
                string.IsNullOrEmpty(liveSnap.Pnp.Service) ? "(none)" : liveSnap.Pnp.Service,
                liveSnap.AsioBufferDisplay));

            VerifyParsers(failures);
            VerifyCfgMgr32MultiSzSelector(failures);
            VerifyDropoutFalseAlarmFix(failures);
            VerifyPresetDetection(failures);
            VerifyCustomPresetStoreAndAntiLoss(failures);
            VerifyElevatedScriptWrapper(failures);
            VerifySmartAutoSetupPlanner(failures, repoRoot);
            VerifyFriendlyErrorFormatter(failures);
            VerifyModalReentrancyAndLifecycleGuards(failures, repoRoot, ctlExe);
            VerifyWpfDiffGuardsAndZeroWmSetText(failures, repoRoot, ctlExe);
            VerifyMinimizeAutoStopAndStickyAlert(failures, repoRoot, ctlExe);
            VerifyWpfLayoutAndDpiIntegrity(failures, repoRoot, ctlExe);

            ReportProcessFootprint(failures);

            if (failures.Count > 0)
            {
                Console.WriteLine();
                for (int i = 0; i < failures.Count; i++) { Console.WriteLine("[FAIL] " + failures[i]); }
                Console.WriteLine("RESULT: FAILED (" + failures.Count + " issue(s))");
                return 1;
            }
            Console.WriteLine("RESULT: ALL SELF-TESTS PASSED (exit 0)");
            return 0;
        }

        private static void VerifyCfgMgr32MultiSzSelector(List<string> failures)
        {
            int before = failures.Count;
            uint maxChars = NativeMethods.CM_MAX_DEVICE_INTERFACE_LIST_CHARS;
            int maxRetries = NativeMethods.CM_DEVICE_INTERFACE_LIST_MAX_RETRIES;
            uint crBufSmall = NativeMethods.CR_BUFFER_SMALL;
            if (maxChars != 1048576U || maxRetries != 4 || crBufSmall != 0x0000001AU)
            {
                failures.Add("NativeMethods cfgmgr32 retry/cap constants mismatch.");
            }
            if (NativeMethods.SelectPreferredNuddcDeviceInterfaceFromMultiSz(null, 0) != null ||
                NativeMethods.SelectPreferredNuddcDeviceInterfaceFromMultiSz(new char[] { '\0' }, 1) != null ||
                NativeMethods.SelectPreferredNuddcDeviceInterfaceFromMultiSz(new char[] { '\0', '\0' }, 2) != null)
            {
                failures.Add("SelectPreferredNuddcDeviceInterfaceFromMultiSz should return null for empty/NUL inputs.");
            }
            char[] multiPref = "\\\\?\\usb#vid_9999&pid_0001#other\0\\\\?\\usb#VID_20B1&PID_3066#0001\0\0".ToCharArray();
            string picked = NativeMethods.SelectPreferredNuddcDeviceInterfaceFromMultiSz(multiPref, multiPref.Length);
            if (picked != "\\\\?\\usb#VID_20B1&PID_3066#0001")
            {
                failures.Add("SelectPreferredNuddcDeviceInterfaceFromMultiSz did not prioritize VID_20B1&PID_3066 (got '" + (picked ?? "(null)") + "').");
            }
            char[] fallbackOnly = "\\\\?\\usb#generic_first\0\\\\?\\usb#generic_second\0\0".ToCharArray();
            string fbPicked = NativeMethods.SelectPreferredNuddcDeviceInterfaceFromMultiSz(fallbackOnly, fallbackOnly.Length);
            if (fbPicked != "\\\\?\\usb#generic_first")
            {
                failures.Add("SelectPreferredNuddcDeviceInterfaceFromMultiSz fallback failed (got '" + (fbPicked ?? "(null)") + "').");
            }
            char[] noTerminator = "\\\\?\\usb#vid_20b1&pid_3066#unterm".ToCharArray();
            string utPicked = NativeMethods.SelectPreferredNuddcDeviceInterfaceFromMultiSz(noTerminator, noTerminator.Length);
            if (utPicked != "\\\\?\\usb#vid_20b1&pid_3066#unterm")
            {
                failures.Add("SelectPreferredNuddcDeviceInterfaceFromMultiSz unterminated buffer guard failed.");
            }
            // [RT6-1] QueryDosDeviceW 2-pass selector & access conflict error classification
            if (!NativeMethods.IsNuddcAccessConflictError(NativeMethods.ERROR_SHARING_VIOLATION) ||
                !NativeMethods.IsNuddcAccessConflictError(NativeMethods.ERROR_BUSY) ||
                !NativeMethods.IsNuddcAccessConflictError(NativeMethods.ERROR_ACCESS_DENIED) ||
                NativeMethods.IsNuddcAccessConflictError(2))
            {
                failures.Add("IsNuddcAccessConflictError classification mismatch.");
            }
            char[] dosPriority = ("COM1\0USB#VID_9999&PID_0001#other#" + "{6e3d7a41-9b12-4f8c-a310-20b130660001}\0" +
                                  "USB#VID_20B1&PID_3066#0001#{6E3D7A41-9B12-4F8C-A310-20B130660001}\0\0").ToCharArray();
            string dosPicked = NativeMethods.SelectNuddcDosDeviceFromQueryBuffer(dosPriority, dosPriority.Length + 100);
            if (dosPicked != @"\\?\USB#VID_20B1&PID_3066#0001#{6E3D7A41-9B12-4F8C-A310-20B130660001}")
            {
                failures.Add("SelectNuddcDosDeviceFromQueryBuffer priority pass failed (got '" + (dosPicked ?? "(null)") + "').");
            }
            char[] dosFallback = ("COM1\0USB#VID_9999&PID_0001#fallback#{6e3d7a41-9b12-4f8c-a310-20b130660001}\0\0").ToCharArray();
            string dosFbPicked = NativeMethods.SelectNuddcDosDeviceFromQueryBuffer(dosFallback, dosFallback.Length);
            if (dosFbPicked != @"\\?\USB#VID_9999&PID_0001#fallback#{6e3d7a41-9b12-4f8c-a310-20b130660001}")
            {
                failures.Add("SelectNuddcDosDeviceFromQueryBuffer fallback pass failed (got '" + (dosFbPicked ?? "(null)") + "').");
            }
            if (failures.Count == before) { Console.WriteLine("[PASS] NativeMethods QueryDosDeviceW 2-pass & cfgmgr32 Multi-SZ selectors OK"); }
        }

        private static void VerifyDropoutFalseAlarmFix(List<string> failures)
        {
            int before = failures.Count;

            // Case 1: Stopped (CLOSED), Dropped=69, LastUsbdStatus=0 -> MUST BE GREEN 0回（正常）
            DriverStatusSnapshot s1 = new DriverStatusSnapshot();
            s1.CustomDriverResponding = true;
            s1.StreamState = "CLOSED";
            s1.RingUnderrun = 0;
            s1.DroppedPackets = 69;
            s1.BadStartFrame = 0;
            s1.LastUsbdStatus = "0x00000000";
            s1.DiagOverall = "WARNINGS (1 warning)";
            DropoutEvaluation e1 = DriverService.EvaluateDropoutStatus(s1);
            if (e1.HasError || e1.PillText != "音切れ: 0回（正常）")
            {
                failures.Add("Dropout false-alarm check failed (CLOSED + 0x00000000): " + e1.PillText);
            }

            // Case 2: Stopped (CLOSED), Dropped=69, LastUsbdStatus=0xC0010000 (USBD_STATUS_CANCELED on stop) -> MUST BE GREEN 0回（正常）
            DriverStatusSnapshot s2 = new DriverStatusSnapshot();
            s2.CustomDriverResponding = true;
            s2.StreamState = "CLOSED";
            s2.RingUnderrun = 0;
            s2.DroppedPackets = 69;
            s2.BadStartFrame = 0;
            s2.LastUsbdStatus = "0xC0010000";
            DropoutEvaluation e2 = DriverService.EvaluateDropoutStatus(s2);
            if (e2.HasError || e2.PillText != "音切れ: 0回（正常）")
            {
                failures.Add("Dropout false-alarm check failed (CLOSED + USBD_STATUS_CANCELED): " + e2.PillText);
            }

            // Case 3: RUNNING with real underrun -> MUST BE ERROR
            DriverStatusSnapshot s3 = new DriverStatusSnapshot();
            s3.CustomDriverResponding = true;
            s3.StreamState = "RUNNING";
            s3.RingUnderrun = 2;
            s3.DroppedPackets = 1;
            s3.BadStartFrame = 0;
            s3.LastUsbdStatus = "0x00000000";
            DropoutEvaluation e3 = DriverService.EvaluateDropoutStatus(s3);
            if (!e3.HasError || e3.ErrorCount != 3 || e3.PillText != "音切れ: 3回")
            {
                failures.Add("Dropout RUNNING real error check failed: " + e3.PillText);
            }

            // Case 4: CLOSED with RingUnderrun > 0 -> amber historical warning 前回音切れ: 1回
            DriverStatusSnapshot s4 = new DriverStatusSnapshot();
            s4.CustomDriverResponding = true;
            s4.StreamState = "CLOSED";
            s4.RingUnderrun = 1;
            s4.LastUsbdStatus = "0x00000000";
            DropoutEvaluation e4 = DriverService.EvaluateDropoutStatus(s4);
            if (!e4.IsWarning || e4.HasError || e4.ErrorCount != 1 || e4.PillText != "前回音切れ: 1回")
            {
                failures.Add("Dropout CLOSED historical underrun check failed: " + e4.PillText);
            }

            // Case 5: StreamState == ERROR with empty DiagOverall -> MUST BE RED エラー停止
            DriverStatusSnapshot s5 = new DriverStatusSnapshot();
            s5.CustomDriverResponding = true;
            s5.StreamState = "ERROR";
            s5.LastUsbdStatus = "0x00000000";
            s5.DiagOverall = string.Empty;
            DropoutEvaluation e5 = DriverService.EvaluateDropoutStatus(s5);
            if (!e5.HasError || e5.IsWarning || e5.PillText != "エラー停止")
            {
                failures.Add("Dropout ERROR state check failed: " + e5.PillText);
            }

            // Case 6: Stale DiagOverall cleared on Live Monitor clean RUNNING recovery
            DriverStatusSnapshot prevErr = new DriverStatusSnapshot();
            prevErr.DiagOverall = "ERRORS (1 error, 0 warnings)";
            DriverStatusSnapshot freshClean = new DriverStatusSnapshot();
            freshClean.CustomDriverResponding = true;
            freshClean.StreamState = "RUNNING";
            freshClean.RingUnderrun = 0;
            freshClean.DroppedPackets = 0;
            freshClean.BadStartFrame = 0;
            freshClean.LastUsbdStatus = "0x00000000";
            DriverService.CarryForwardLiveTickContext(prevErr, freshClean);
            DropoutEvaluation e6 = DriverService.EvaluateDropoutStatus(freshClean);
            if (!string.IsNullOrEmpty(freshClean.DiagOverall) || e6.HasError || e6.PillText != "音切れ: 0回（正常）")
            {
                failures.Add("Stale DiagOverall was not cleared on clean RUNNING recovery: " + freshClean.DiagOverall + " / " + e6.PillText);
            }

            if (failures.Count == before) { Console.WriteLine("[PASS] Dropout status evaluation (CLOSED/CANCELED/ERROR/stale-DiagOverall/historical) OK"); }
        }

        private static void VerifyPresetDetection(List<string> failures)
        {
            int before = failures.Count;
            TuningSnapshot t = new TuningSnapshot();
            t.HasValues = true;
            if (DriverService.DetectMatchingPreset(t, 48000) != "ultra-quiet")
            {
                failures.Add("Preset detection failed for ultra-quiet at 48 kHz.");
            }
            // ultra-quiet (UrbMsReq=16, IirShiftKReq=6) must match at ANY rate (0 Hz, 352.8 kHz, 384 kHz, 768 kHz)
            if (DriverService.DetectMatchingPreset(t, 0) != "ultra-quiet" ||
                DriverService.DetectMatchingPreset(t, 352800) != "ultra-quiet" ||
                DriverService.DetectMatchingPreset(t, 384000) != "ultra-quiet" ||
                DriverService.DetectMatchingPreset(t, 768000) != "ultra-quiet")
            {
                failures.Add("ultra-quiet (16ms/k=6) failed to match at 0/352.8/384/768 kHz.");
            }
            // 352.8/384 kHz 8ms x Q3 (K=4/5/6) AND legacy 4ms/k=4 must match ultra-quiet without flagging custom
            int[] uqHighKs = new int[] { 4, 5, 6 };
            for (int ki = 0; ki < uqHighKs.Length; ki++)
            {
                TuningSnapshot uq384_8 = t.Clone(); uq384_8.UrbMsReq = 8; uq384_8.IirShiftKReq = uqHighKs[ki];
                if (DriverService.DetectMatchingPreset(uq384_8, 352800) != "ultra-quiet" ||
                    DriverService.DetectMatchingPreset(uq384_8, 384000) != "ultra-quiet" ||
                    DriverService.DetectMatchingPreset(uq384_8, 0) != "ultra-quiet" ||
                    CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(uq384_8, 0, null))
                {
                    failures.Add("ultra-quiet (8ms/k=" + uqHighKs[ki] + ") failed to match at 352.8/384/0 kHz or triggered stopped auto-save.");
                }
                if (DriverService.DetectMatchingPreset(uq384_8, 48000) != string.Empty ||
                    DriverService.DetectMatchingPreset(uq384_8, 192000) != string.Empty)
                {
                    failures.Add("Manual 8ms/k=" + uqHighKs[ki] + " at <=192 kHz should remain custom.");
                }
            }
            TuningSnapshot uq384BadK3 = t.Clone(); uq384BadK3.UrbMsReq = 8; uq384BadK3.IirShiftKReq = 3;
            TuningSnapshot uq384BadK7 = t.Clone(); uq384BadK7.UrbMsReq = 8; uq384BadK7.IirShiftKReq = 7;
            if (DriverService.DetectMatchingPreset(uq384BadK3, 384000) != string.Empty ||
                DriverService.DetectMatchingPreset(uq384BadK7, 384000) != string.Empty ||
                DriverService.DetectMatchingPreset(uq384BadK3, 0) != string.Empty ||
                DriverService.DetectMatchingPreset(uq384BadK7, 0) != string.Empty)
            {
                failures.Add("Manual 8ms with K=3 or K=7 at 384 kHz or stopped 0 Hz must remain custom.");
            }
            TuningSnapshot uq384 = t.Clone(); uq384.UrbMsReq = 4; uq384.IirShiftKReq = 4;
            if (DriverService.DetectMatchingPreset(uq384, 384000) != "ultra-quiet")
            {
                failures.Add("ultra-quiet (legacy 4ms/k=4) failed to match at 384 kHz.");
            }
            // Stopped (0 Hz) after 384/768 kHz ultra-quiet must NOT falsely flag custom or trigger auto-save
            if (DriverService.DetectMatchingPreset(uq384, 0) != "ultra-quiet" ||
                CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(uq384, 0, null))
            {
                failures.Add("384 kHz stopped ultra-quiet (4ms/k=4 at 0 Hz) falsely flagged custom.");
            }
            TuningSnapshot uq768 = t.Clone(); uq768.UrbMsReq = 1; uq768.IirShiftKReq = 3;
            if (DriverService.DetectMatchingPreset(uq768, 768000) != "ultra-quiet" ||
                DriverService.DetectMatchingPreset(uq768, 0) != "ultra-quiet")
            {
                failures.Add("768 kHz ultra-quiet (1ms/k=3) failed to match at 768 kHz or stopped 0 Hz.");
            }
            if (DriverService.DetectMatchingPreset(uq384, 48000) != string.Empty)
            {
                failures.Add("Manual 4ms/k=4 while actively playing 48 kHz should remain custom.");
            }
            // WASAPI Shared PrerollMs clamp (40 -> 0) must still match ultra-quiet & balanced
            TuningSnapshot uqPrerollClamped = t.Clone();
            uqPrerollClamped.RateChangePrerollMs = 0;
            uqPrerollClamped.ClampedFlags = "UrbMs|WaveRtBuffer|PrerollMs";
            if (DriverService.DetectMatchingPreset(uqPrerollClamped, 48000) != "ultra-quiet")
            {
                failures.Add("ultra-quiet failed to match when PrerollMs clamped by WASAPI Shared.");
            }
            t.UrbMsReq = 4; t.IirShiftKReq = 5; t.SimdMode = "sse2";
            if (DriverService.DetectMatchingPreset(t, 48000) != "balanced")
            {
                failures.Add("Preset detection failed for balanced.");
            }
            TuningSnapshot balPrerollClamped = t.Clone();
            balPrerollClamped.RateChangePrerollMs = 0;
            balPrerollClamped.ClampedFlags = "PrerollMs";
            if (DriverService.DetectMatchingPreset(balPrerollClamped, 48000) != "balanced")
            {
                failures.Add("balanced failed to match when PrerollMs clamped.");
            }
            t.UrbMsReq = 1; t.QueueReq = 2; t.IirShiftKReq = 3; t.SimdMode = "avx2"; t.RateChangePrerollMs = 0;
            if (DriverService.DetectMatchingPreset(t, 48000) != "low-latency")
            {
                failures.Add("Preset detection failed for low-latency.");
            }
            // G3 (Public Edition generic CPU policy): built-in presets preserve user's --asio-cpu via
            // BuildLivePresetRequest (auto/OS-managed default), so all 4 built-in presets MUST remain
            // CPU-agnostic (NO hardcoded CPU #1/#2 requirement) and MUST NOT trigger spurious auto-save.
            {
                TuningSnapshot uqCpu3 = new TuningSnapshot(); uqCpu3.HasValues = true; uqCpu3.TargetAsioCpuArg = "3";
                TuningSnapshot balCpu3 = new TuningSnapshot(); balCpu3.HasValues = true; balCpu3.UrbMsReq = 4; balCpu3.IirShiftKReq = 5; balCpu3.SimdMode = "sse2"; balCpu3.TargetAsioCpuArg = "3";
                TuningSnapshot lowCpuAuto = t.Clone(); lowCpuAuto.TargetAsioCpuArg = "auto";
                TuningSnapshot lowCpu3 = t.Clone(); lowCpu3.TargetAsioCpuArg = "3";
                TuningSnapshot compatCpu3 = new TuningSnapshot();
                compatCpu3.HasValues = true;
                compatCpu3.UrbMsReq = 8; compatCpu3.QueueReq = 4; compatCpu3.ZeroCopy = 0;
                compatCpu3.FbUrbReq = "4"; compatCpu3.FbAlign = 0; compatCpu3.FbSparseReq = 0;
                compatCpu3.ChainedMdlReq = 0; compatCpu3.PpmCacheReq = 0;
                compatCpu3.FbFilter = "legacy"; compatCpu3.Pacing = "simple";
                compatCpu3.IirShiftKReq = 2; compatCpu3.StartMode = "asap";
                compatCpu3.SimdMode = "avx2"; compatCpu3.RateChangePrerollMs = 0;
                compatCpu3.TargetAsioCpuArg = "3";
                if (DriverService.DetectMatchingPreset(uqCpu3, 48000) != "ultra-quiet" ||
                    DriverService.DetectMatchingPreset(balCpu3, 48000) != "balanced" ||
                    DriverService.DetectMatchingPreset(lowCpuAuto, 48000) != "low-latency" ||
                    DriverService.DetectMatchingPreset(lowCpu3, 48000) != "low-latency" ||
                    DriverService.DetectMatchingPreset(compatCpu3, 48000) != "compat" ||
                    CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(uqCpu3, 48000, null))
                {
                    failures.Add("G3: Public Edition built-in presets must remain CPU-agnostic across auto and explicit --asio-cpu pins.");
                }
            }
            t.UrbMsReq = 16;
            if (DriverService.DetectMatchingPreset(t, 48000) != string.Empty)
            {
                failures.Add("Preset detection should return empty for custom settings.");
            }
            // BatchMultiplier != 1 must not match built-in presets
            TuningSnapshot uqBatch = new TuningSnapshot(); uqBatch.HasValues = true; uqBatch.BatchMultiplier = 4;
            if (DriverService.DetectMatchingPreset(uqBatch, 48000) != string.Empty)
            {
                failures.Add("Preset detection must reject BatchMultiplier=4 for built-in ultra-quiet.");
            }
            // Pacing = blk16 must NOT match any built-in preset (treated as Custom)
            TuningSnapshot uqBlk16 = new TuningSnapshot(); uqBlk16.HasValues = true; uqBlk16.Pacing = "blk16";
            if (DriverService.DetectMatchingPreset(uqBlk16, 48000) != string.Empty ||
                DriverService.DetectMatchingPreset(uqBlk16, 44100) != string.Empty)
            {
                failures.Add("Preset detection must reject Pacing=blk16 for built-in presets.");
            }
            // M-6: StartMarginFrames must match built-in defaults (6 for uq/bal/compat, 3 for low-latency; 0=unparsed compat)
            {
                TuningSnapshot uqMargin6 = new TuningSnapshot(); uqMargin6.HasValues = true; uqMargin6.StartMarginFrames = 6;
                TuningSnapshot uqMargin12 = new TuningSnapshot(); uqMargin12.HasValues = true; uqMargin12.StartMarginFrames = 12;
                TuningSnapshot uqMargin3 = new TuningSnapshot(); uqMargin3.HasValues = true; uqMargin3.StartMarginFrames = 3;
                TuningSnapshot lowMargin3 = new TuningSnapshot();
                lowMargin3.HasValues = true; lowMargin3.UrbMsReq = 1; lowMargin3.QueueReq = 2;
                lowMargin3.IirShiftKReq = 3; lowMargin3.SimdMode = "avx2"; lowMargin3.RateChangePrerollMs = 0;
                lowMargin3.StartMarginFrames = 3;
                TuningSnapshot lowMargin6 = lowMargin3.Clone(); lowMargin6.StartMarginFrames = 6;
                TuningSnapshot balMargin6 = new TuningSnapshot();
                balMargin6.HasValues = true; balMargin6.UrbMsReq = 4; balMargin6.IirShiftKReq = 5; balMargin6.SimdMode = "sse2";
                balMargin6.StartMarginFrames = 6;
                TuningSnapshot balMargin12 = balMargin6.Clone(); balMargin12.StartMarginFrames = 12;
                TuningSnapshot compatMargin6 = new TuningSnapshot();
                compatMargin6.HasValues = true; compatMargin6.UrbMsReq = 8; compatMargin6.QueueReq = 4; compatMargin6.ZeroCopy = 0;
                compatMargin6.FbUrbReq = "4"; compatMargin6.FbAlign = 0; compatMargin6.FbSparseReq = 0;
                compatMargin6.ChainedMdlReq = 0; compatMargin6.PpmCacheReq = 0;
                compatMargin6.FbFilter = "legacy"; compatMargin6.Pacing = "simple";
                compatMargin6.IirShiftKReq = 2; compatMargin6.StartMode = "asap";
                compatMargin6.SimdMode = "avx2"; compatMargin6.RateChangePrerollMs = 0;
                compatMargin6.StartMarginFrames = 6;
                TuningSnapshot compatMargin12 = compatMargin6.Clone(); compatMargin12.StartMarginFrames = 12;
                if (DriverService.DetectMatchingPreset(uqMargin6, 48000) != "ultra-quiet" ||
                    DriverService.DetectMatchingPreset(uqMargin12, 48000) != string.Empty ||
                    DriverService.DetectMatchingPreset(uqMargin3, 48000) != string.Empty ||
                    DriverService.DetectMatchingPreset(balMargin6, 48000) != "balanced" ||
                    DriverService.DetectMatchingPreset(balMargin12, 48000) != string.Empty ||
                    DriverService.DetectMatchingPreset(lowMargin3, 48000) != "low-latency" ||
                    DriverService.DetectMatchingPreset(lowMargin6, 48000) != string.Empty ||
                    DriverService.DetectMatchingPreset(compatMargin6, 48000) != "compat" ||
                    DriverService.DetectMatchingPreset(compatMargin12, 48000) != string.Empty)
                {
                    failures.Add("M-6: Preset detection failed StartMarginFrames check (uq/bal/compat=6, low-latency=3, custom=other).");
                }
            }
            if (failures.Count == before) { Console.WriteLine("[PASS] Sound Mode preset auto-highlight detector (Preroll clamp + multi-rate + Batch + Blk16 + Margin) OK"); }
        }

        private static void VerifyCustomPresetStoreAndAntiLoss(List<string> failures)
        {
            int before = failures.Count;
            string testSubKey = @"Software\NuddcUnofficial\_SelfTest_CustomPreset_" + Guid.NewGuid().ToString("N");
            try
            {
                if (CustomPresetStore.Load(testSubKey) != null)
                {
                    failures.Add("CustomPresetStore.Load should return null for missing key.");
                }

                TuningSnapshot customSnap = new TuningSnapshot();
                customSnap.HasValues = true;
                customSnap.UrbMsReq = 16;
                customSnap.QueueReq = 4;
                customSnap.ZeroCopy = 0;
                customSnap.FbUrbReq = "8";
                customSnap.FbAlign = 0;
                customSnap.FbSparseReq = 0;
                customSnap.ChainedMdlReq = 0;
                customSnap.FbFilter = "legacy";
                customSnap.IirShiftKReq = 7;
                customSnap.Pacing = "simple";
                customSnap.StartMode = "asap";
                customSnap.SimdMode = "no-simd-nt";
                customSnap.BatchMultiplier = 4;
                customSnap.PpmCacheReq = 0;
                customSnap.RateChangePrerollMs = 80;

                CustomPresetData toSave = CustomPresetData.FromSnapshot(customSnap, 3528, "auto");
                if (!CustomPresetStore.Save(toSave, testSubKey))
                {
                    failures.Add("CustomPresetStore.Save returned false.");
                }

                CustomPresetData loaded = CustomPresetStore.Load(testSubKey);
                if (loaded == null)
                {
                    failures.Add("CustomPresetStore.Load returned null after Save.");
                }
                else
                {
                    if (loaded.UrbMs != 16 || loaded.Queue != 4 || loaded.ZeroCopy != 0 ||
                        loaded.FbUrb != "8" || loaded.FbAlign != 0 || loaded.FbSparse != 0 ||
                        loaded.ChainedMdl != 0 || loaded.FbFilter != "legacy" || loaded.IirK != 7 ||
                        loaded.Pacing != "simple" || loaded.StartMode != "asap" || loaded.SimdMode != "no-simd-nt" ||
                        loaded.BatchRefill != 4 || loaded.PpmCache != 0 || loaded.PrerollMs != 80 || loaded.BufferFrames != "3528" ||
                        string.IsNullOrEmpty(loaded.SavedAt))
                    {
                        failures.Add("CustomPresetStore roundtrip mismatch on one or more of the 17 persisted fields.");
                    }

                    if (!loaded.MatchesTuning(customSnap))
                    {
                        failures.Add("CustomPresetData.MatchesTuning failed on identical 15-field TuningSnapshot.");
                    }

                    // Flip each of the 15 persisted tuning fields independently and ensure MatchesTuning rejects every single difference
                    for (int field = 0; field < 15; field++)
                    {
                        TuningSnapshot mut = customSnap.Clone();
                        switch (field)
                        {
                            case 0: mut.UrbMsReq = 8; break;
                            case 1: mut.QueueReq = 3; break;
                            case 2: mut.ZeroCopy = 1; break;
                            case 3: mut.FbUrbReq = "auto"; break;
                            case 4: mut.FbAlign = 1; break;
                            case 5: mut.FbSparseReq = 1; break;
                            case 6: mut.ChainedMdlReq = 1; break;
                            case 7: mut.FbFilter = "ultra-pure"; break;
                            case 8: mut.IirShiftKReq = 6; break;
                            case 9: mut.Pacing = "ds"; break;
                            case 10: mut.StartMode = "explicit"; break;
                            case 11: mut.SimdMode = "sse2"; break;
                            case 12: mut.PpmCacheReq = 1; break;
                            case 13: mut.RateChangePrerollMs = 40; break;
                            case 14: mut.BatchMultiplier = 1; break;
                        }
                        if (loaded.MatchesTuning(mut))
                        {
                            failures.Add("CustomPresetData.MatchesTuning failed to detect difference in field #" + field);
                        }
                    }

                    // WASAPI Shared clamp: MatchesTuning ignores clamped PrerollMs mismatch & FromSnapshot preserves unclamped preroll
                    TuningSnapshot clampedCustom = customSnap.Clone();
                    clampedCustom.RateChangePrerollMs = 0;
                    clampedCustom.ClampedFlags = "UrbMs|WaveRtBuffer|PrerollMs";
                    if (!loaded.MatchesTuning(clampedCustom))
                    {
                        failures.Add("CustomPresetData.MatchesTuning rejected clamped PrerollMs.");
                    }
                    CustomPresetData preservedFromClamped = CustomPresetData.FromSnapshot(clampedCustom, 2048, "auto", 80);
                    if (preservedFromClamped.PrerollMs != 80)
                    {
                        failures.Add("CustomPresetData.FromSnapshot lost unclamped preroll (got " + preservedFromClamped.PrerollMs + ").");
                    }

                    string tuneArgs = loaded.ToTuneArgs();
                    if (!tuneArgs.Contains("--urb 16") || !tuneArgs.Contains("--queue 4") || !tuneArgs.Contains("--zerocopy 0") ||
                        !tuneArgs.Contains("--fb-urb 8") || !tuneArgs.Contains("--fb-align 0") || !tuneArgs.Contains("--fb-sparse 0") ||
                        !tuneArgs.Contains("--chained-mdl 0") || !tuneArgs.Contains("--fb-filter legacy") || !tuneArgs.Contains("--k 7") ||
                        !tuneArgs.Contains("--pacing simple") || !tuneArgs.Contains("--start asap") || !tuneArgs.Contains("--simd no-simd-nt") ||
                        !tuneArgs.Contains("--batch 4") ||
                        !tuneArgs.Contains("--ppm-cache 0") || !tuneArgs.Contains("--preroll 80") ||
                        tuneArgs.Contains("--margin") || !tuneArgs.Contains("--asio-cpu keep") || !tuneArgs.Contains("--telem 0"))
                    {
                        failures.Add("CustomPresetData.ToTuneArgs() missing expected flags or leaked --margin on sentinel -1: " + tuneArgs);
                    }
                    string tuneArgsLive = loaded.ToTuneArgs(true);
                    if (tuneArgsLive.Contains("--margin") || !tuneArgsLive.Contains("--asio-cpu keep") ||
                        !tuneArgsLive.Contains("--batch 4") || !tuneArgsLive.Contains("--telem 1"))
                    {
                        failures.Add("CustomPresetData.ToTuneArgs(true) missing expected flags or leaked --margin on sentinel -1: " + tuneArgsLive);
                    }

                    // M-6: ParseTuningSection margin parsing, StartMarginFrames roundtrip (12 / 3), and legacy missing/-1 omission
                    DriverStatusSnapshot parsedM12 = new DriverStatusSnapshot();
                    DriverService.ParseStatsOutput("Tuning (Gen #7)\nStart Mode       : explicit (margin 12 ms)\n", parsedM12);
                    DriverStatusSnapshot parsedM3 = new DriverStatusSnapshot();
                    DriverService.ParseStatsOutput("Tuning (Gen #8)\nStart Mode       : asap (margin 3 ms)\n", parsedM3);
                    DriverStatusSnapshot parsedMNone = new DriverStatusSnapshot();
                    DriverService.ParseStatsOutput("Tuning (Gen #9)\nStart Mode       : explicit\n", parsedMNone);
                    DriverStatusSnapshot parsedMBad = new DriverStatusSnapshot();
                    DriverService.ParseStatsOutput("Tuning (Gen #10)\nStart Mode       : explicit (margin 99 ms)\n", parsedMBad);
                    if (parsedM12.Tuning.StartMode != "explicit" || parsedM12.Tuning.StartMarginFrames != 12 ||
                        parsedM3.Tuning.StartMode != "asap" || parsedM3.Tuning.StartMarginFrames != 3 ||
                        parsedMNone.Tuning.StartMarginFrames != 0 || parsedMBad.Tuning.StartMarginFrames != 0)
                    {
                        failures.Add("M-6: ParseTuningSection StartMarginFrames parsing failed (12=" + parsedM12.Tuning.StartMarginFrames +
                                     ", 3=" + parsedM3.Tuning.StartMarginFrames + ", none=" + parsedMNone.Tuning.StartMarginFrames +
                                     ", bad=" + parsedMBad.Tuning.StartMarginFrames + ").");
                    }

                    TuningSnapshot m12Snap = customSnap.Clone(); m12Snap.StartMarginFrames = 12;
                    CustomPresetData m12Save = CustomPresetData.FromSnapshot(m12Snap, 2048, "auto");
                    CustomPresetStore.Save(m12Save, testSubKey);
                    CustomPresetData m12Load = CustomPresetStore.Load(testSubKey);
                    TuningSnapshot m6Mismatch = m12Snap.Clone(); m6Mismatch.StartMarginFrames = 6;
                    if (m12Load == null || m12Load.StartMarginFrames != 12 ||
                        !m12Load.ToTuneArgs().Contains("--margin 12") ||
                        !m12Load.ToTuneArgs(true).Contains("--margin 12") ||
                        !m12Load.MatchesTuning(m12Snap) ||
                        m12Load.MatchesTuning(m6Mismatch) ||
                        !m12Load.MatchesTuning(customSnap))
                    {
                        failures.Add("M-6: StartMarginFrames=12 roundtrip / ToTuneArgs / MatchesTuning failed.");
                    }

                    TuningSnapshot m3Snap = customSnap.Clone(); m3Snap.StartMarginFrames = 3;
                    CustomPresetData m3Save = CustomPresetData.FromSnapshot(m3Snap, 256, "auto");
                    CustomPresetStore.Save(m3Save, testSubKey);
                    CustomPresetData m3Load = CustomPresetStore.Load(testSubKey);
                    if (m3Load == null || m3Load.StartMarginFrames != 3 ||
                        !m3Load.ToTuneArgs().Contains("--margin 3") ||
                        !m3Load.ToTuneArgs(true).Contains("--margin 3"))
                    {
                        failures.Add("M-6: StartMarginFrames=3 roundtrip / ToTuneArgs failed.");
                    }

                    using (RegistryKey legacyMarginKey = Registry.CurrentUser.OpenSubKey(testSubKey, true))
                    {
                        if (legacyMarginKey != null) { legacyMarginKey.DeleteValue("StartMarginFrames", false); }
                    }
                    CustomPresetData legacyMarginLoad = CustomPresetStore.Load(testSubKey);
                    if (legacyMarginLoad == null || legacyMarginLoad.StartMarginFrames != -1 ||
                        legacyMarginLoad.ToTuneArgs().Contains("--margin") ||
                        legacyMarginLoad.ToTuneArgs(true).Contains("--margin"))
                    {
                        failures.Add("M-6: Legacy HKCU preset lacking StartMarginFrames must load -1 and omit --margin.");
                    }
                    using (RegistryKey badMarginKey = Registry.CurrentUser.OpenSubKey(testSubKey, true))
                    {
                        if (badMarginKey != null) { badMarginKey.SetValue("StartMarginFrames", 99, RegistryValueKind.DWord); }
                    }
                    CustomPresetData badMarginLoad = CustomPresetStore.Load(testSubKey);
                    if (badMarginLoad == null || badMarginLoad.StartMarginFrames != -1 ||
                        badMarginLoad.ToTuneArgs().Contains("--margin"))
                    {
                        failures.Add("M-6: Out-of-range StartMarginFrames=99 must normalize to -1 and omit --margin.");
                    }
                    CustomPresetStore.Save(toSave, testSubKey);

                    // Unknown unclamped preroll (fresh launch while WASAPI Shared clamped it) saves -1 and omits --preroll on recall
                    CustomPresetData unknownPrerollSave = CustomPresetData.FromSnapshot(clampedCustom, 2048, "auto", null);
                    if (unknownPrerollSave.PrerollMs != -1 || unknownPrerollSave.ToTuneArgs().Contains("--preroll"))
                    {
                        failures.Add("Unknown clamped preroll should save -1 and omit --preroll (got PrerollMs=" + unknownPrerollSave.PrerollMs + ", args=" + unknownPrerollSave.ToTuneArgs() + ").");
                    }
                    CustomPresetStore.Save(unknownPrerollSave, testSubKey);
                    CustomPresetData reloadedUnknownPreroll = CustomPresetStore.Load(testSubKey);
                    if (reloadedUnknownPreroll == null || reloadedUnknownPreroll.PrerollMs != -1 ||
                        reloadedUnknownPreroll.ToTuneArgs().Contains("--preroll") ||
                        !reloadedUnknownPreroll.MatchesTuning(customSnap))
                    {
                        failures.Add("CustomPresetStore -1 preserve-preroll roundtrip failed.");
                    }

                    string summary = loaded.BuildSummarySubtitle();
                    if (!summary.Contains("URB 16ms") || !summary.Contains("Q4") || !summary.Contains("IIR 7") ||
                        !summary.Contains("疎FB OFF") || !summary.Contains("Batch 4x"))
                    {
                        failures.Add("CustomPresetData.BuildSummarySubtitle() unexpected: " + summary);
                    }

                    // v1.2.2 SIMD default & backwards-compatibility checks:
                    //   (a) NormalizeSimdMode("") / unknown -> "sse2-nt"; explicit "sse2" preserved.
                    //   (b) Missing "SimdMode" HKCU value falls back to "sse2-nt".
                    //   (c) Explicitly saved "SimdMode" = "sse2" in HKCU loads back as "sse2".
                    if (CustomPresetData.NormalizeSimdMode("") != "sse2-nt" ||
                        CustomPresetData.NormalizeSimdMode("bogus-mode") != "sse2-nt" ||
                        CustomPresetData.NormalizeSimdMode("sse2") != "sse2" ||
                        CustomPresetData.NormalizeSimdMode("0") != "sse2")
                    {
                        failures.Add("NormalizeSimdMode sse2-nt default / explicit sse2 preservation check failed.");
                    }
                    using (RegistryKey kMissing = Registry.CurrentUser.OpenSubKey(testSubKey, true))
                    {
                        if (kMissing != null) { kMissing.DeleteValue("SimdMode", false); }
                    }
                    CustomPresetData missingSimdLoaded = CustomPresetStore.Load(testSubKey);
                    if (missingSimdLoaded == null || missingSimdLoaded.SimdMode != "sse2-nt")
                    {
                        failures.Add("CustomPresetStore.Load missing SimdMode fallback expected 'sse2-nt', got '" +
                                     (missingSimdLoaded != null ? missingSimdLoaded.SimdMode : "<null>") + "'.");
                    }
                    using (RegistryKey kLegacySse2 = Registry.CurrentUser.OpenSubKey(testSubKey, true))
                    {
                        if (kLegacySse2 != null) { kLegacySse2.SetValue("SimdMode", "sse2", RegistryValueKind.String); }
                    }
                    CustomPresetData legacySse2Loaded = CustomPresetStore.Load(testSubKey);
                    if (legacySse2Loaded == null || legacySse2Loaded.SimdMode != "sse2")
                    {
                        failures.Add("CustomPresetStore.Load explicit 'sse2' compat check failed (got '" +
                                     (legacySse2Loaded != null ? legacySse2Loaded.SimdMode : "<null>") + "').");
                    }
                }

                // Verify corrupt non-string HKCU registry value types (REG_BINARY / REG_MULTI_SZ) do not crash or leak "System.Byte[]"
                using (RegistryKey corruptKey = Registry.CurrentUser.OpenSubKey(testSubKey, true))
                {
                    if (corruptKey != null)
                    {
                        corruptKey.SetValue("FbUrb", new byte[] { 1, 2, 3 }, RegistryValueKind.Binary);
                        corruptKey.SetValue("SavedAt", new byte[] { 4, 5, 6 }, RegistryValueKind.Binary);
                        corruptKey.SetValue("BufferFrames", new byte[] { 7, 8 }, RegistryValueKind.Binary);
                        corruptKey.SetValue("Pacing", new string[] { "bad", "multi" }, RegistryValueKind.MultiString);
                    }
                }
                CustomPresetData corruptLoaded = CustomPresetStore.Load(testSubKey);
                if (corruptLoaded == null ||
                    corruptLoaded.FbUrb != "auto" ||
                    corruptLoaded.SavedAt != string.Empty ||
                    corruptLoaded.BufferFrames != "auto" ||
                    corruptLoaded.Pacing != "ds")
                {
                    failures.Add("CustomPresetStore.Load mishandled corrupt REG_BINARY / REG_MULTI_SZ values.");
                }
                // Restore clean values for subsequent roundtrip checks
                CustomPresetStore.Save(toSave, testSubKey);

                // Verify backward compatibility when BatchRefill or TargetAsioCpu value is missing from legacy HKCU CustomPreset
                using (RegistryKey legacyKey = Registry.CurrentUser.OpenSubKey(testSubKey, true))
                {
                    if (legacyKey != null)
                    {
                        legacyKey.DeleteValue("BatchRefill", false);
                        legacyKey.DeleteValue("TargetAsioCpu", false);
                    }
                }
                CustomPresetData legacyLoaded = CustomPresetStore.Load(testSubKey);
                if (legacyLoaded == null || legacyLoaded.BatchRefill != 1 || legacyLoaded.TargetAsioCpu != "keep" ||
                    !legacyLoaded.ToTuneArgs().Contains("--asio-cpu keep"))
                {
                    failures.Add("CustomPresetStore legacy backward-compat failed when BatchRefill/TargetAsioCpu key missing.");
                }

                // G3 (Public Edition): TargetAsioCpu normalization, dedicated-core roundtrip, "keep"/"auto"/corrupt-HKCU checks
                if (CustomPresetData.NormalizeTargetAsioCpu(null) != "keep" ||
                    CustomPresetData.NormalizeTargetAsioCpu(string.Empty) != "keep" ||
                    CustomPresetData.NormalizeTargetAsioCpu("   ") != "keep" ||
                    CustomPresetData.NormalizeTargetAsioCpu("keep") != "keep" ||
                    CustomPresetData.NormalizeTargetAsioCpu("KEEP") != "keep" ||
                    CustomPresetData.NormalizeTargetAsioCpu("unchanged") != "keep" ||
                    CustomPresetData.NormalizeTargetAsioCpu("auto") != "auto" ||
                    CustomPresetData.NormalizeTargetAsioCpu("AUTO") != "auto" ||
                    CustomPresetData.NormalizeTargetAsioCpu("default") != "auto" ||
                    CustomPresetData.NormalizeTargetAsioCpu("DEFAULT") != "auto" ||
                    CustomPresetData.NormalizeTargetAsioCpu("-1") != "keep" ||
                    CustomPresetData.NormalizeTargetAsioCpu("64") != "keep" ||
                    CustomPresetData.NormalizeTargetAsioCpu("999") != "keep" ||
                    CustomPresetData.NormalizeTargetAsioCpu("abc") != "keep" ||
                    CustomPresetData.NormalizeTargetAsioCpu("0") != "0" ||
                    CustomPresetData.NormalizeTargetAsioCpu("2") != "2" ||
                    CustomPresetData.NormalizeTargetAsioCpu("3") != "3" ||
                    CustomPresetData.NormalizeTargetAsioCpu("63") != "63")
                {
                    failures.Add("G3: CustomPresetData.NormalizeTargetAsioCpu validation failed.");
                }
                TuningSnapshot cpu3Snap = customSnap.Clone();
                cpu3Snap.TargetAsioCpuArg = "3";
                CustomPresetData cpu3Data = CustomPresetData.FromSnapshot(cpu3Snap, 2048, "auto");
                CustomPresetStore.Save(cpu3Data, testSubKey);
                CustomPresetData reloadedCpu3 = CustomPresetStore.Load(testSubKey);
                if (reloadedCpu3 == null || reloadedCpu3.TargetAsioCpu != "3" ||
                    !reloadedCpu3.ToTuneArgs().Contains("--asio-cpu 3") ||
                    !reloadedCpu3.ToTuneArgs(true).Contains("--asio-cpu 3") ||
                    !reloadedCpu3.MatchesTuning(cpu3Snap))
                {
                    failures.Add("G3: CustomPresetStore dedicated-core TargetAsioCpu='3' roundtrip / ToTuneArgs / MatchesTuning failed.");
                }
                TuningSnapshot cpuAutoSnap = customSnap.Clone(); cpuAutoSnap.TargetAsioCpuArg = "auto";
                TuningSnapshot cpu0Snap = customSnap.Clone(); cpu0Snap.TargetAsioCpuArg = "0";
                TuningSnapshot cpu4Snap = customSnap.Clone(); cpu4Snap.TargetAsioCpuArg = "4";
                if (reloadedCpu3 != null &&
                    (reloadedCpu3.MatchesTuning(cpuAutoSnap) || reloadedCpu3.MatchesTuning(cpu0Snap) || reloadedCpu3.MatchesTuning(cpu4Snap)))
                {
                    failures.Add("G3: Saved TargetAsioCpu='3' falsely matched auto/0/4.");
                }
                // Public default "auto" saves as "keep" so recalling Custom never clobbers a later CLI CPU pin
                CustomPresetData keepCpuData = CustomPresetData.FromSnapshot(cpuAutoSnap, 2048, "auto");
                if (keepCpuData.TargetAsioCpu != "keep" ||
                    !keepCpuData.ToTuneArgs().Contains("--asio-cpu keep") ||
                    !keepCpuData.MatchesTuning(cpuAutoSnap) ||
                    !keepCpuData.MatchesTuning(cpu3Snap))
                {
                    failures.Add("G3: Public default 'auto' snapshot must save TargetAsioCpu='keep', emit '--asio-cpu keep', and match auto/pinned live states.");
                }
                // Explicit HKCU TargetAsioCpu='auto'/'default' emits '--asio-cpu auto' and distinguishes explicit CPU pins
                using (RegistryKey autoCpuKey = Registry.CurrentUser.OpenSubKey(testSubKey, true))
                {
                    if (autoCpuKey != null) { autoCpuKey.SetValue("TargetAsioCpu", "auto", RegistryValueKind.String); }
                }
                CustomPresetData explicitAutoCpu = CustomPresetStore.Load(testSubKey);
                if (explicitAutoCpu == null || explicitAutoCpu.TargetAsioCpu != "auto" ||
                    !explicitAutoCpu.ToTuneArgs().Contains("--asio-cpu auto") ||
                    !explicitAutoCpu.MatchesTuning(cpuAutoSnap) ||
                    explicitAutoCpu.MatchesTuning(cpu3Snap))
                {
                    failures.Add("G3: Explicit HKCU TargetAsioCpu='auto' roundtrip / ToTuneArgs / MatchesTuning failed.");
                }
                string[] badCpuRegVals = new string[] { "", "-1", "64", "bad", "keep" };
                for (int bi = 0; bi < badCpuRegVals.Length; bi++)
                {
                    using (RegistryKey corruptKey = Registry.CurrentUser.OpenSubKey(testSubKey, true))
                    {
                        if (corruptKey != null) { corruptKey.SetValue("TargetAsioCpu", badCpuRegVals[bi], RegistryValueKind.String); }
                    }
                    CustomPresetData sanitized = CustomPresetStore.Load(testSubKey);
                    if (sanitized == null || sanitized.TargetAsioCpu != "keep" || !sanitized.ToTuneArgs().Contains("--asio-cpu keep"))
                    {
                        failures.Add("G3: Corrupt/keep HKCU TargetAsioCpu='" + badCpuRegVals[bi] + "' did not normalize to 'keep'.");
                    }
                }
                using (RegistryKey binCpuKey = Registry.CurrentUser.OpenSubKey(testSubKey, true))
                {
                    if (binCpuKey != null) { binCpuKey.SetValue("TargetAsioCpu", new byte[] { 1, 2 }, RegistryValueKind.Binary); }
                }
                CustomPresetData binCpuLoaded = CustomPresetStore.Load(testSubKey);
                if (binCpuLoaded == null || binCpuLoaded.TargetAsioCpu != "keep" || !binCpuLoaded.ToTuneArgs().Contains("--asio-cpu keep"))
                {
                    failures.Add("G3: Corrupt REG_BINARY HKCU TargetAsioCpu did not fall back to 'keep'.");
                }
                // Anti-loss MUST protect an existing saved CustomPreset that pins an explicit TargetAsioCpu='3'
                TuningSnapshot uqPinnedSnap = new TuningSnapshot(); uqPinnedSnap.HasValues = true; uqPinnedSnap.TargetAsioCpuArg = "3";
                CustomPresetData uqPinnedSaved = CustomPresetData.FromSnapshot(uqPinnedSnap, 1024, "auto");
                if (CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(customSnap, 48000, uqPinnedSaved))
                {
                    failures.Add("G3: Anti-loss MUST NOT overwrite an existing CustomPreset with explicit TargetAsioCpu='3'.");
                }

                // Verify "auto", "harmonic", and "harmonic-long" buffer roundtrips
                CustomPresetData autoBufData = CustomPresetData.FromSnapshot(customSnap, 0, "1024");
                CustomPresetStore.Save(autoBufData, testSubKey);
                CustomPresetData reloadedAuto = CustomPresetStore.Load(testSubKey);
                if (reloadedAuto == null || reloadedAuto.BufferFrames != "auto")
                {
                    failures.Add("CustomPresetStore failed 'auto' buffer roundtrip.");
                }
                CustomPresetData harmBufData = CustomPresetData.FromSnapshot(customSnap, 1, "auto");
                CustomPresetStore.Save(harmBufData, testSubKey);
                CustomPresetData reloadedHarm = CustomPresetStore.Load(testSubKey);
                if (reloadedHarm == null || reloadedHarm.BufferFrames != "harmonic")
                {
                    failures.Add("CustomPresetStore failed 'harmonic' buffer roundtrip.");
                }
                CustomPresetData harmLongBufData = CustomPresetData.FromSnapshot(customSnap, 2, "auto");
                CustomPresetStore.Save(harmLongBufData, testSubKey);
                CustomPresetData reloadedHarmLong = CustomPresetStore.Load(testSubKey);
                if (reloadedHarmLong == null || reloadedHarmLong.BufferFrames != "harmonic-long")
                {
                    failures.Add("CustomPresetStore failed 'harmonic-long' buffer roundtrip.");
                }

                // Verify NormalizePacing and CustomPresetStore roundtrip with blk16
                if (CustomPresetData.NormalizePacing("blk16") != "blk16" ||
                    CustomPresetData.NormalizePacing("infra-blk16") != "blk16" ||
                    CustomPresetData.NormalizePacing("2") != "blk16" ||
                    CustomPresetData.NormalizePacing("simple") != "simple" ||
                    CustomPresetData.NormalizePacing("1") != "simple" ||
                    CustomPresetData.NormalizePacing("ds") != "ds" ||
                    CustomPresetData.NormalizePacing("0") != "ds" ||
                    CustomPresetData.NormalizePacing(string.Empty) != "ds")
                {
                    failures.Add("CustomPresetData.NormalizePacing failed for blk16/simple/ds aliases.");
                }
                TuningSnapshot blk16Snap = new TuningSnapshot();
                blk16Snap.HasValues = true;
                blk16Snap.Pacing = "blk16";
                CustomPresetData blk16Data = CustomPresetData.FromSnapshot(blk16Snap, 1, "harmonic");
                CustomPresetStore.Save(blk16Data, testSubKey);
                CustomPresetData reloadedBlk16 = CustomPresetStore.Load(testSubKey);
                if (reloadedBlk16 == null || reloadedBlk16.Pacing != "blk16" ||
                    !reloadedBlk16.MatchesTuning(blk16Snap) ||
                    !reloadedBlk16.ToTuneArgs().Contains("--pacing blk16") ||
                    !reloadedBlk16.BuildSummarySubtitle().Contains("Blk16"))
                {
                    failures.Add("CustomPresetStore blk16 roundtrip / ToTuneArgs / BuildSummarySubtitle failed.");
                }
                TuningSnapshot dsSnapMismatch = blk16Snap.Clone(); dsSnapMismatch.Pacing = "ds";
                if (reloadedBlk16 != null && reloadedBlk16.MatchesTuning(dsSnapMismatch))
                {
                    failures.Add("CustomPresetData.MatchesTuning failed to distinguish blk16 from ds.");
                }

                // Verify anti-loss auto-save safety net logic
                TuningSnapshot builtInUq = new TuningSnapshot(); builtInUq.HasValues = true;
                TuningSnapshot uninit = new TuningSnapshot(); uninit.HasValues = false;
                if (!CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(customSnap, 48000, null))
                {
                    failures.Add("Anti-loss should trigger when manual settings modified and no CustomPreset saved yet.");
                }
                if (CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(customSnap, 48000, loaded))
                {
                    failures.Add("Anti-loss MUST NOT overwrite an already-saved CustomPreset.");
                }
                if (CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(builtInUq, 48000, null))
                {
                    failures.Add("Anti-loss should not trigger when live settings already match a built-in preset.");
                }
                if (CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(uninit, 48000, null))
                {
                    failures.Add("Anti-loss should not trigger when TuningSnapshot.HasValues is false.");
                }

                // M-7: Anti-loss protection for saved Custom Presets (canonical 48000 Hz + buffer + margin + PrerollMs < 0)
                if (CustomPresetStore.GetBuiltInRecommendedBuffer("ultra-quiet") != "auto" ||
                    CustomPresetStore.GetBuiltInRecommendedBuffer("balanced") != "auto" ||
                    CustomPresetStore.GetBuiltInRecommendedBuffer("low-latency") != "256" ||
                    CustomPresetStore.GetBuiltInRecommendedBuffer("compat") != "1024" ||
                    CustomPresetStore.GetBuiltInRecommendedBuffer("unknown") != string.Empty)
                {
                    failures.Add("M-7: GetBuiltInRecommendedBuffer mapping mismatch.");
                }

                // (a) Saved ultra-quiet tuning with non-default BufferFrames (harmonic / harmonic-long / 2048 / 3528) MUST be protected
                string[] protectedBufs = new string[] { "harmonic", "harmonic-long", "2048", "3528" };
                for (int pb = 0; pb < protectedBufs.Length; pb++)
                {
                    CustomPresetData uqWithCustomBuf = CustomPresetData.FromSnapshot(builtInUq, null, protectedBufs[pb]);
                    if (CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(customSnap, 48000, uqWithCustomBuf))
                    {
                        failures.Add("M-7: Anti-loss falsely overwrote saved ultra-quiet CustomPreset with BufferFrames='" + protectedBufs[pb] + "'.");
                    }
                }
                // True built-in mirror with matching recommended buffer CAN be auto-saved over
                CustomPresetData uqTrueMirror = CustomPresetData.FromSnapshot(builtInUq, 0, "auto");
                if (!CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(customSnap, 48000, uqTrueMirror))
                {
                    failures.Add("M-7: Anti-loss should allow auto-save when existingSaved truly mirrors ultra-quiet + 'auto'.");
                }
                TuningSnapshot lowLatBuiltIn = new TuningSnapshot();
                lowLatBuiltIn.HasValues = true; lowLatBuiltIn.UrbMsReq = 1; lowLatBuiltIn.QueueReq = 2;
                lowLatBuiltIn.IirShiftKReq = 3; lowLatBuiltIn.SimdMode = "avx2"; lowLatBuiltIn.RateChangePrerollMs = 0;
                CustomPresetData lowLatCustomBuf = CustomPresetData.FromSnapshot(lowLatBuiltIn, 0, "auto");
                CustomPresetData lowLatRecBuf = CustomPresetData.FromSnapshot(lowLatBuiltIn, 256, "256");
                if (CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(customSnap, 48000, lowLatCustomBuf) ||
                    !CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(customSnap, 48000, lowLatRecBuf))
                {
                    failures.Add("M-7: Anti-loss low-latency recommended buffer ('256' vs 'auto') check failed.");
                }

                // (b) Saved Urb=8 K=4/5/6, Urb=4 K=4, or Urb=1 K=3 MUST be protected even when live rate is 0 Hz or 384/768 kHz
                int[,] savedHighVariants = new int[,] { { 8, 4 }, { 8, 5 }, { 8, 6 }, { 4, 4 }, { 1, 3 } };
                int[] liveRatesForM7 = new int[] { 0, 48000, 384000, 768000 };
                for (int vi = 0; vi < savedHighVariants.GetLength(0); vi++)
                {
                    TuningSnapshot sv = builtInUq.Clone();
                    sv.UrbMsReq = savedHighVariants[vi, 0];
                    sv.IirShiftKReq = savedHighVariants[vi, 1];
                    CustomPresetData savedVar = CustomPresetData.FromSnapshot(sv, 0, "auto");
                    for (int ri = 0; ri < liveRatesForM7.Length; ri++)
                    {
                        if (CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(customSnap, liveRatesForM7[ri], savedVar))
                        {
                            failures.Add("M-7: Anti-loss falsely overwrote saved Urb=" + sv.UrbMsReq + ",K=" + sv.IirShiftKReq +
                                         " CustomPreset at live sampleRateHz=" + liveRatesForM7[ri] + ".");
                        }
                    }
                }
                // Stopped 0 Hz currentTuning matching 384 kHz ultra-quiet (Urb=8, K=5) with existingSaved==null still returns false
                TuningSnapshot stoppedUq384 = builtInUq.Clone(); stoppedUq384.UrbMsReq = 8; stoppedUq384.IirShiftKReq = 5;
                if (CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(stoppedUq384, 0, null))
                {
                    failures.Add("M-7: Stopped 0 Hz Urb=8 K=5 currentTuning should NOT trigger spurious auto-save when existingSaved==null.");
                }

                // (c) Saved ultra-quiet + 'auto' + custom StartMarginFrames=12 MUST be protected
                TuningSnapshot uqMargin12Snap = builtInUq.Clone(); uqMargin12Snap.StartMarginFrames = 12;
                CustomPresetData uqMargin12Saved = CustomPresetData.FromSnapshot(uqMargin12Snap, 0, "auto");
                if (CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(customSnap, 48000, uqMargin12Saved))
                {
                    failures.Add("M-7: Anti-loss falsely overwrote saved CustomPreset with StartMarginFrames=12.");
                }

                // (d) Saved ultra-quiet + 'auto' + uncertain PrerollMs=-1 MUST be protected
                CustomPresetData uqUnknownPreroll = CustomPresetData.FromSnapshot(builtInUq, 0, "auto");
                uqUnknownPreroll.PrerollMs = -1;
                if (CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(customSnap, 48000, uqUnknownPreroll))
                {
                    failures.Add("M-7: Anti-loss falsely overwrote saved CustomPreset with PrerollMs=-1.");
                }
            }
            finally
            {
                CustomPresetStore.Delete(testSubKey);
            }

            if (CustomPresetStore.Load(testSubKey) != null)
            {
                failures.Add("CustomPresetStore.Delete failed to remove temporary self-test subkey.");
            }
            if (failures.Count == before)
            {
                Console.WriteLine("[PASS] CustomPresetStore HKCU roundtrip (17 fields + BatchRefill + harmonic), 15-field matching & anti-loss OK");
            }
        }

        private static void VerifyWpfLayoutAndDpiIntegrity(List<string> failures, string repoRoot, string ctlExe)
        {
            int before = failures.Count;
            string isolatedKey = @"Software\NuddcUnofficial\_SelfTest_Layout_" + Guid.NewGuid().ToString("N");

            DriverStatusSnapshot oemSnap = BuildSyntheticVendorOemSnapshot(ctlExe);
            DriverStatusSnapshot hybridAsioSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
            DriverStatusSnapshot hybridWasapiSnap = BuildSyntheticHybridSnapshot(ctlExe, "WASAPI", true);
            hybridWasapiSnap.Tuning.UrbMsReq = 8;
            hybridWasapiSnap.Tuning.UrbMsEff = 2;
            hybridWasapiSnap.Tuning.RateChangePrerollMs = 0;
            hybridWasapiSnap.Tuning.ClampedFlags = "UrbMs|WaveRtBuffer|PrerollMs";
            DriverStatusSnapshot hybridKsMissingSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", false);
            DriverStatusSnapshot asioOnlySnap = BuildSyntheticAsioOnlySnapshot(ctlExe);
            DriverStatusSnapshot notConnectedSnap = BuildSyntheticNotConnectedSnapshot(ctlExe);

            // Check 100% (1180x780), 125% (1080x700), 150% (1040x680) DIPs
            double[,] sizes = new double[,]
            {
                { 1180.0, 780.0 },
                { 1080.0, 700.0 },
                { 1040.0, 680.0 }
            };
            string[] dpiLabels = new string[] { "100% (1180x780)", "125% (1080x700)", "150% (1040x680)" };

            for (int d = 0; d < dpiLabels.Length; d++)
            {
                MainWindow mw = new MainWindow(repoRoot, 0U, true, isolatedKey);
                if (mw.Visibility == Visibility.Visible) { failures.Add("MainWindow became visible during --self-test."); }
                if (mw.IsLiveMonitoringActive) { failures.Add("Live monitor must be OFF by default."); }
                if (mw.SettingRows.Count != 15) { failures.Add("Expected 15 setting rows, found " + mw.SettingRows.Count); }
                if (mw.CurrentCrystalLockPillText != "確認中...") { failures.Add("CrystalLock pill must start neutral '確認中...' before probe, got: " + mw.CurrentCrystalLockPillText); }

                // Apply all 6 states
                mw.ApplyStatusToUi(oemSnap);
                mw.ApplyStatusToUi(notConnectedSnap);
                mw.ApplyStatusToUi(asioOnlySnap);
                mw.ApplyStatusToUi(hybridKsMissingSnap);
                mw.ApplyStatusToUi(hybridAsioSnap);
                mw.ApplyStatusToUi(hybridWasapiSnap);

                // Verify WASAPI Shared PrerollMs clamp preserves _lastUnclampedPrerollMs (40) in combo + shows →0ms tag
                if (mw.LastUnclampedPrerollMs != 40 || mw.SelectedPrerollComboValue != "40" || mw.CurrentPrerollTagText != "→0ms")
                {
                    failures.Add(string.Format(CultureInfo.InvariantCulture, "Preroll clamp UI mismatch (unclamped={0}, combo={1}, tag='{2}')", mw.LastUnclampedPrerollMs, mw.SelectedPrerollComboValue, mw.CurrentPrerollTagText));
                }

                // Verify unsaved custom state highlights Custom card with amber frame + header pill
                if (!mw.IsUnsavedCustomPillVisible || !mw.CardPresetCustom.IsActiveState || mw.CardPresetCustom.BadgeText != "適用中（未保存）")
                {
                    failures.Add("Unsaved custom state should frame Custom card with '適用中（未保存）' and show header pill.");
                }
                if (mw.CardPresetCustom.SubtitleText.IndexOf("未保存", StringComparison.Ordinal) < 0)
                {
                    failures.Add("Expected empty custom card subtitle, got: " + mw.CardPresetCustom.SubtitleText);
                }

                // Verify saved custom preset active highlight ("選択中") and subtitle update
                CustomPresetData savedCustom = CustomPresetData.FromSnapshot(hybridWasapiSnap.Tuning, 1024, "auto", mw.LastUnclampedPrerollMs);
                mw.SetSavedCustomPresetForTest(savedCustom);
                if (!mw.CardPresetCustom.IsActiveState || mw.CardPresetCustom.BadgeText != "選択中")
                {
                    failures.Add("Custom preset card did not highlight with '選択中' badge when matching live tuning.");
                }
                if (mw.IsUnsavedCustomPillVisible)
                {
                    failures.Add("Unsaved custom header pill should collapse when live tuning matches saved CustomPreset.");
                }
                if (mw.CardPresetCustom.SubtitleText.IndexOf("URB 8ms", StringComparison.Ordinal) < 0)
                {
                    failures.Add("Saved custom card subtitle missing URB 8ms: " + mw.CardPresetCustom.SubtitleText);
                }

                // Saved custom identical to built-in ultra-quiet must NOT double-highlight both cards!
                CustomPresetData builtInClone = CustomPresetData.FromSnapshot(hybridAsioSnap.Tuning, 0, "auto", 40);
                mw.ApplyStatusToUi(hybridAsioSnap);
                mw.SetPreferCustomCardHighlightForTest(false);
                mw.SetSavedCustomPresetForTest(builtInClone);
                if (!mw.AllPresetCards[0].IsActiveState || mw.CardPresetCustom.IsActiveState)
                {
                    failures.Add("Double preset highlight occurred when saved custom matches built-in ultra-quiet.");
                }

                // Explicit custom selection / save highlights Custom card exclusively even when identical to built-in
                mw.SetPreferCustomCardHighlightForTest(true);
                if (mw.AllPresetCards[0].IsActiveState || !mw.CardPresetCustom.IsActiveState || mw.CardPresetCustom.BadgeText != "選択中")
                {
                    failures.Add("Explicit custom selection failed to highlight Custom card exclusively when matching built-in.");
                }
                mw.SetPreferCustomCardHighlightForTest(false);
                if (!CustomPresetStore.ShouldAutoSaveBeforeBuiltInSwitch(hybridWasapiSnap.Tuning, 48000, builtInClone))
                {
                    failures.Add("Anti-loss auto-save should protect manual tweaks when existing custom only mirrors built-in.");
                }

                // StreamState == ERROR must set both Stream Pill and Dropout Pill to エラー停止
                DriverStatusSnapshot errSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                errSnap.StreamState = "ERROR";
                errSnap.DiagOverall = string.Empty;
                mw.ApplyStatusToUi(errSnap);
                if (mw.CurrentStreamPillText != "エラー停止" || mw.CurrentDropoutPillText != "エラー停止")
                {
                    failures.Add("ERROR stream pill/dropout pill mismatch: " + mw.CurrentStreamPillText + " / " + mw.CurrentDropoutPillText);
                }

                // Refcounted SetBusy must tolerate overlapping busy calls without premature unlock
                mw.SetBusy(true);
                mw.SetBusy(true);
                mw.SetBusy(false);
                if (!mw.IsBusy || mw.BusyCount != 1)
                {
                    failures.Add("Refcounted SetBusy unlocked prematurely (BusyCount=" + mw.BusyCount + ").");
                }
                mw.SetBusy(false);
                mw.SetBusy(false);
                if (mw.IsBusy || mw.BusyCount != 0)
                {
                    failures.Add("Refcounted SetBusy failed to return cleanly to 0 (BusyCount=" + mw.BusyCount + ").");
                }

                // SyncAsioBufferCombo must accept CLI-set valid non-dropdown buffer (384) via SelectComboValueOrAppend
                DriverStatusSnapshot customBufSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                customBufSnap.AsioBufferFrames = 384;
                mw.ApplyStatusToUi(customBufSnap);
                if (mw.SelectedAsioBufferComboValue != "384")
                {
                    failures.Add("SyncAsioBufferCombo failed to select custom 384 frames (got '" + mw.SelectedAsioBufferComboValue + "').");
                }

                // Restore hybridWasapiSnap and test unsaved-pill + revert subtitle layout width
                mw.ApplyStatusToUi(hybridAsioSnap);
                mw.ApplyStatusToUi(hybridWasapiSnap);
                CustomPresetData otherSaved = CustomPresetData.FromSnapshot(hybridAsioSnap.Tuning, 1024, "auto", 40);
                otherSaved.UrbMs = 16; otherSaved.Queue = 4; otherSaved.IirK = 7; otherSaved.FbSparse = 0;
                mw.SetSavedCustomPresetForTest(otherSaved);
                if (!mw.IsUnsavedCustomPillVisible)
                {
                    failures.Add("Unsaved custom header pill should reappear when live tuning differs from both built-in and saved CustomPreset.");
                }
                if (mw.CardPresetCustom.SubtitleText.IndexOf("クリックで保存済み設定に戻す", StringComparison.Ordinal) < 0)
                {
                    failures.Add("Custom preset card revert subtitle missing when unsaved tweaks active: " + mw.CardPresetCustom.SubtitleText);
                }

                // G3 UI highlight checks under Public Edition's generic CPU policy:
                // (a) ultra-quiet + --asio-cpu 3 still highlights ultra-quiet (BuildLivePresetRequest preserves CPU pin)
                // (b) saved custom with explicit TargetAsioCpu='3' highlights Custom ('選択中') on CPU #3 and flips to
                //     unsaved ('適用中（未保存）') when live CPU diverges to 'auto' or '4'.
                if (d == 0)
                {
                    DriverStatusSnapshot uqCpu3UiSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                    uqCpu3UiSnap.Tuning.TargetAsioCpuArg = "3";
                    mw.SetPreferCustomCardHighlightForTest(false);
                    mw.SetSavedCustomPresetForTest(null);
                    mw.ApplyStatusToUi(uqCpu3UiSnap);
                    if (!mw.AllPresetCards[0].IsActiveState || mw.CardPresetCustom.IsActiveState || mw.IsUnsavedCustomPillVisible)
                    {
                        failures.Add("G3: Public Edition ultra-quiet + --asio-cpu 3 must remain highlighted as ultra-quiet.");
                    }

                    DriverStatusSnapshot customCpu3UiSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                    customCpu3UiSnap.Tuning.UrbMsReq = 8;
                    customCpu3UiSnap.Tuning.UrbMsEff = 8;
                    customCpu3UiSnap.Tuning.TargetAsioCpuArg = "3";
                    CustomPresetData savedCpu3Ui = CustomPresetData.FromSnapshot(customCpu3UiSnap.Tuning, 1024, "auto", 40);
                    mw.SetPreferCustomCardHighlightForTest(false);
                    mw.SetSavedCustomPresetForTest(savedCpu3Ui);
                    mw.ApplyStatusToUi(customCpu3UiSnap);
                    if (mw.AllPresetCards[0].IsActiveState || !mw.CardPresetCustom.IsActiveState ||
                        mw.CardPresetCustom.BadgeText != "選択中" || mw.IsUnsavedCustomPillVisible)
                    {
                        failures.Add("G3: Saved custom (URB 8ms + --asio-cpu 3) failed '選択中' highlight when live CPU matches #3.");
                    }
                    DriverStatusSnapshot customCpuAutoUiSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                    customCpuAutoUiSnap.Tuning.UrbMsReq = 8;
                    customCpuAutoUiSnap.Tuning.UrbMsEff = 8;
                    customCpuAutoUiSnap.Tuning.TargetAsioCpuArg = "auto";
                    mw.ApplyStatusToUi(customCpuAutoUiSnap);
                    if (!mw.CardPresetCustom.IsActiveState || mw.CardPresetCustom.BadgeText != "適用中（未保存）" || !mw.IsUnsavedCustomPillVisible)
                    {
                        failures.Add("G3: Saved custom with TargetAsioCpu='3' must show unsaved highlight when live CPU diverges to 'auto'.");
                    }

                    // Restore state for subsequent hybridWasapiSnap assertions
                    mw.SetSavedCustomPresetForTest(otherSaved);
                    mw.ApplyStatusToUi(hybridAsioSnap);
                    mw.ApplyStatusToUi(hybridWasapiSnap);
                }

                if (mw.CurrentDropoutPillText != "音切れ: 0回（正常）")
                {
                    failures.Add("Unexpected dropout pill on healthy Hybrid WASAPI: " + mw.CurrentDropoutPillText);
                }
                if (mw.CurrentTuneStatusPillText != "WASAPI再生中は転送間隔が自動で2msになります" ||
                    mw.CurrentUrbTagText != "→2ms" ||
                    mw.CurrentQueueTagText != string.Empty)
                {
                    failures.Add("Expected WASAPI URB-only 2ms clamp pill/tags, got: '" + mw.CurrentTuneStatusPillText + "' / '" + mw.CurrentUrbTagText + "' / '" + mw.CurrentQueueTagText + "'");
                }

                // Fresh MainWindow launched while WASAPI Shared clamps preroll MUST NOT fabricate 40ms
                if (d == 0)
                {
                    MainWindow mwFresh = new MainWindow(repoRoot, 0U, true, isolatedKey);
                    mwFresh.ApplyStatusToUi(hybridWasapiSnap);
                    if (mwFresh.LastUnclampedPrerollMs.HasValue ||
                        mwFresh.SelectedPrerollComboValue != "clamped" ||
                        mwFresh.CurrentPrerollTagText != "→0ms")
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture,
                            "Fresh WASAPI Shared launch fabricated preroll (unclamped={0}, combo='{1}', tag='{2}')",
                            mwFresh.LastUnclampedPrerollMs.HasValue ? mwFresh.LastUnclampedPrerollMs.Value.ToString(CultureInfo.InvariantCulture) : "null",
                            mwFresh.SelectedPrerollComboValue, mwFresh.CurrentPrerollTagText));
                    }
                    CustomPresetData freshClampedCustom = CustomPresetData.FromSnapshot(hybridWasapiSnap.Tuning, 1024, "auto", mwFresh.LastUnclampedPrerollMs);
                    if (freshClampedCustom.PrerollMs != -1 ||
                        freshClampedCustom.ToTuneArgs().IndexOf("--preroll", StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        failures.Add("CustomPresetData saved while clamped must use preserve sentinel -1 and omit --preroll.");
                    }
                    mwFresh.ApplyStatusToUi(hybridAsioSnap);
                    if (!mwFresh.LastUnclampedPrerollMs.HasValue || mwFresh.LastUnclampedPrerollMs.Value != 40 || mwFresh.SelectedPrerollComboValue != "40")
                    {
                        failures.Add("After leaving WASAPI Shared clamp, preroll did not recover to 40ms.");
                    }

                    // Verify [A-2] distinct clamp pill texts & inline tags:
                    // (1) WASAPI URB-only clamp
                    DriverStatusSnapshot wasapiUrbOnlySnap = BuildSyntheticHybridSnapshot(ctlExe, "WASAPI", true);
                    wasapiUrbOnlySnap.Tuning.UrbMsReq = 16; wasapiUrbOnlySnap.Tuning.UrbMsEff = 2;
                    wasapiUrbOnlySnap.Tuning.QueueReq = 3; wasapiUrbOnlySnap.Tuning.QueueEff = 3;
                    wasapiUrbOnlySnap.Tuning.ClampedFlags = "UrbMs|WaveRtBuffer";
                    mwFresh.ApplyStatusToUi(wasapiUrbOnlySnap);
                    if (mwFresh.CurrentTuneStatusPillText != "WASAPI再生中は転送間隔が自動で2msになります" ||
                        mwFresh.CurrentUrbTagText != "→2ms" ||
                        mwFresh.CurrentQueueTagText != string.Empty)
                    {
                        failures.Add("WASAPI URB-only clamp pill/tag mismatch: '" + mwFresh.CurrentTuneStatusPillText + "' / '" + mwFresh.CurrentUrbTagText + "' / '" + mwFresh.CurrentQueueTagText + "'");
                    }

                    // (2) WASAPI Queue-only clamp (e.g. Event 100ms 16xQ2)
                    DriverStatusSnapshot wasapiQueueOnlySnap = BuildSyntheticHybridSnapshot(ctlExe, "WASAPI", true);
                    wasapiQueueOnlySnap.Tuning.UrbMsReq = 16; wasapiQueueOnlySnap.Tuning.UrbMsEff = 16;
                    wasapiQueueOnlySnap.Tuning.QueueReq = 3; wasapiQueueOnlySnap.Tuning.QueueEff = 2;
                    wasapiQueueOnlySnap.Tuning.ClampedFlags = "Queue|WaveRtBuffer";
                    mwFresh.ApplyStatusToUi(wasapiQueueOnlySnap);
                    if (mwFresh.CurrentTuneStatusPillText != "WASAPI再生中は同時本数が自動で2本になります" ||
                        mwFresh.CurrentUrbTagText != string.Empty ||
                        mwFresh.CurrentQueueTagText != "→Q2")
                    {
                        failures.Add("WASAPI Queue-only clamp pill/tag mismatch: '" + mwFresh.CurrentTuneStatusPillText + "' / '" + mwFresh.CurrentUrbTagText + "' / '" + mwFresh.CurrentQueueTagText + "'");
                    }

                    // (3) WASAPI URB + Queue simultaneous clamp
                    DriverStatusSnapshot wasapiBothClampSnap = BuildSyntheticHybridSnapshot(ctlExe, "WASAPI", true);
                    wasapiBothClampSnap.Tuning.UrbMsReq = 16; wasapiBothClampSnap.Tuning.UrbMsEff = 2;
                    wasapiBothClampSnap.Tuning.QueueReq = 3; wasapiBothClampSnap.Tuning.QueueEff = 2;
                    wasapiBothClampSnap.Tuning.ClampedFlags = "UrbMs|Queue|WaveRtBuffer";
                    mwFresh.ApplyStatusToUi(wasapiBothClampSnap);
                    if (mwFresh.CurrentTuneStatusPillText != "WASAPI再生中は転送間隔2ms・同時本数2本に自動調整中" ||
                        mwFresh.CurrentUrbTagText != "→2ms" ||
                        mwFresh.CurrentQueueTagText != "→Q2")
                    {
                        failures.Add("WASAPI URB+Queue clamp pill/tag mismatch: '" + mwFresh.CurrentTuneStatusPillText + "' / '" + mwFresh.CurrentUrbTagText + "' / '" + mwFresh.CurrentQueueTagText + "'");
                    }

                    // (4) Safe fallback when HasValues == false or Eff == 0: NEVER render "0ms" or "→Q0"!
                    DriverStatusSnapshot noValuesClampSnap = BuildSyntheticHybridSnapshot(ctlExe, "WASAPI", true);
                    noValuesClampSnap.Tuning.HasValues = false;
                    noValuesClampSnap.Tuning.UrbMsReq = 16; noValuesClampSnap.Tuning.UrbMsEff = 0;
                    noValuesClampSnap.Tuning.QueueReq = 3; noValuesClampSnap.Tuning.QueueEff = 0;
                    noValuesClampSnap.Tuning.ClampedFlags = "UrbMs|Queue|WaveRtBuffer";
                    mwFresh.ApplyStatusToUi(noValuesClampSnap);
                    if (mwFresh.CurrentTuneStatusPillText != "安全制限を自動適用中" ||
                        mwFresh.CurrentTuneStatusPillText.IndexOf("0ms", StringComparison.Ordinal) >= 0 ||
                        mwFresh.CurrentUrbTagText != string.Empty ||
                        mwFresh.CurrentQueueTagText != string.Empty)
                    {
                        failures.Add("HasValues=false clamp fallback rendered invalid text/tag: '" + mwFresh.CurrentTuneStatusPillText + "' / '" + mwFresh.CurrentUrbTagText + "' / '" + mwFresh.CurrentQueueTagText + "'");
                    }

                    DriverStatusSnapshot noValuesNonZeroSnap = BuildSyntheticHybridSnapshot(ctlExe, "WASAPI", true);
                    noValuesNonZeroSnap.Tuning.HasValues = false;
                    noValuesNonZeroSnap.Tuning.UrbMsReq = 16; noValuesNonZeroSnap.Tuning.UrbMsEff = 2;
                    noValuesNonZeroSnap.Tuning.QueueReq = 3; noValuesNonZeroSnap.Tuning.QueueEff = 2;
                    noValuesNonZeroSnap.Tuning.ClampedFlags = "UrbMs|Queue|WaveRtBuffer";
                    mwFresh.ApplyStatusToUi(noValuesNonZeroSnap);
                    if (mwFresh.CurrentTuneStatusPillText != "安全制限を自動適用中" ||
                        mwFresh.CurrentUrbTagText != string.Empty ||
                        mwFresh.CurrentQueueTagText != string.Empty)
                    {
                        failures.Add("HasValues=false (nonzero eff) clamp fallback failed: '" + mwFresh.CurrentTuneStatusPillText + "' / '" + mwFresh.CurrentUrbTagText + "' / '" + mwFresh.CurrentQueueTagText + "'");
                    }

                    DriverStatusSnapshot zeroUrbEffSnap = BuildSyntheticHybridSnapshot(ctlExe, "WASAPI", true);
                    zeroUrbEffSnap.Tuning.HasValues = true;
                    zeroUrbEffSnap.Tuning.UrbMsReq = 16; zeroUrbEffSnap.Tuning.UrbMsEff = 0;
                    zeroUrbEffSnap.Tuning.QueueReq = 3; zeroUrbEffSnap.Tuning.QueueEff = 3;
                    zeroUrbEffSnap.Tuning.ClampedFlags = "UrbMs|WaveRtBuffer";
                    mwFresh.ApplyStatusToUi(zeroUrbEffSnap);
                    if (mwFresh.CurrentTuneStatusPillText != "安全制限を自動適用中" ||
                        mwFresh.CurrentTuneStatusPillText.IndexOf("0ms", StringComparison.Ordinal) >= 0 ||
                        mwFresh.CurrentUrbTagText != string.Empty ||
                        mwFresh.CurrentQueueTagText != string.Empty)
                    {
                        failures.Add("UrbMsEff=0 clamp fallback rendered invalid 0ms/tag: '" + mwFresh.CurrentTuneStatusPillText + "' / '" + mwFresh.CurrentUrbTagText + "' / '" + mwFresh.CurrentQueueTagText + "'");
                    }

                    DriverStatusSnapshot zeroQueueEffSnap = BuildSyntheticHybridSnapshot(ctlExe, "WASAPI", true);
                    zeroQueueEffSnap.Tuning.HasValues = true;
                    zeroQueueEffSnap.Tuning.UrbMsReq = 16; zeroQueueEffSnap.Tuning.UrbMsEff = 16;
                    zeroQueueEffSnap.Tuning.QueueReq = 3; zeroQueueEffSnap.Tuning.QueueEff = 0;
                    zeroQueueEffSnap.Tuning.ClampedFlags = "Queue|WaveRtBuffer";
                    mwFresh.ApplyStatusToUi(zeroQueueEffSnap);
                    if (mwFresh.CurrentTuneStatusPillText != "安全制限を自動適用中" ||
                        mwFresh.CurrentUrbTagText != string.Empty ||
                        mwFresh.CurrentQueueTagText != string.Empty)
                    {
                        failures.Add("QueueEff=0 clamp fallback rendered invalid Q0/tag: '" + mwFresh.CurrentTuneStatusPillText + "' / '" + mwFresh.CurrentUrbTagText + "' / '" + mwFresh.CurrentQueueTagText + "'");
                    }

                    DriverStatusSnapshot zeroUrbValidQueueSnap = BuildSyntheticHybridSnapshot(ctlExe, "WASAPI", true);
                    zeroUrbValidQueueSnap.Tuning.HasValues = true;
                    zeroUrbValidQueueSnap.Tuning.UrbMsReq = 16; zeroUrbValidQueueSnap.Tuning.UrbMsEff = 0;
                    zeroUrbValidQueueSnap.Tuning.QueueReq = 3; zeroUrbValidQueueSnap.Tuning.QueueEff = 2;
                    zeroUrbValidQueueSnap.Tuning.ClampedFlags = "UrbMs|Queue|WaveRtBuffer";
                    mwFresh.ApplyStatusToUi(zeroUrbValidQueueSnap);
                    if (mwFresh.CurrentTuneStatusPillText != "WASAPI再生中は同時本数が自動で2本になります" ||
                        mwFresh.CurrentTuneStatusPillText.IndexOf("0ms", StringComparison.Ordinal) >= 0 ||
                        mwFresh.CurrentUrbTagText != string.Empty ||
                        mwFresh.CurrentQueueTagText != "→Q2")
                    {
                        failures.Add("Partial UrbMsEff=0 + QueueEff=2 clamp mismatch: '" + mwFresh.CurrentTuneStatusPillText + "' / '" + mwFresh.CurrentUrbTagText + "' / '" + mwFresh.CurrentQueueTagText + "'");
                    }

                    DriverStatusSnapshot asio384Snap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                    asio384Snap.SampleRateHz = 384000;
                    asio384Snap.Tuning.UrbMsReq = 16; asio384Snap.Tuning.UrbMsEff = 8;
                    asio384Snap.Tuning.ClampedFlags = "UrbMs|IirShiftK";
                    mwFresh.ApplyStatusToUi(asio384Snap);
                    if (mwFresh.CurrentTuneStatusPillText != "384 kHz再生時は転送間隔が自動で8msに調整中")
                    {
                        failures.Add("384kHz ASIO 8ms clamp pill mismatch: " + mwFresh.CurrentTuneStatusPillText);
                    }
                    asio384Snap.Tuning.UrbMsEff = 4;
                    mwFresh.ApplyStatusToUi(asio384Snap);
                    if (mwFresh.CurrentTuneStatusPillText != "384 kHz再生時は転送間隔が自動で4msに調整中")
                    {
                        failures.Add("384kHz ASIO legacy 4ms clamp pill mismatch: " + mwFresh.CurrentTuneStatusPillText);
                    }

                    DriverStatusSnapshot zcClampSnap = BuildSyntheticHybridSnapshot(ctlExe, "WASAPI", true);
                    zcClampSnap.Tuning.ClampedFlags = "ZERO_COPY";
                    mwFresh.ApplyStatusToUi(zcClampSnap);
                    if (mwFresh.CurrentTuneStatusPillText != "16/24-bit PCMは通常転送へ自動調整中" ||
                        mwFresh.CurrentZeroCopyTagText != "(Copy)")
                    {
                        failures.Add("ZERO_COPY clamp pill/tag mismatch: '" + mwFresh.CurrentTuneStatusPillText + "' / '" + mwFresh.CurrentZeroCopyTagText + "'");
                    }

                    DriverStatusSnapshot pacingClampSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                    pacingClampSnap.Tuning.UrbMsReq = 8; pacingClampSnap.Tuning.UrbMsEff = 8;
                    pacingClampSnap.Tuning.Pacing = "blk16";
                    pacingClampSnap.Tuning.ClampedFlags = "PACING";
                    mwFresh.ApplyStatusToUi(pacingClampSnap);
                    if (mwFresh.CurrentTuneStatusPillText != "16ms未満のためPacingを高精度へ自動調整中" ||
                        mwFresh.CurrentPacingTagText != "→高精度")
                    {
                        failures.Add("PACING clamp pill/tag mismatch: '" + mwFresh.CurrentTuneStatusPillText + "' / '" + mwFresh.CurrentPacingTagText + "'");
                    }
                }

                // Verify bilingual high-contrast guide titles
                mw.ShowGuideByKey("fb-filter");
                if (mw.CurrentGuideTitle != "FB Filter（クロック揺らぎ除去）")
                {
                    failures.Add("Guide panel title mismatch for fb-filter: " + mw.CurrentGuideTitle);
                }
                mw.ShowGuideByKey("preset-custom");
                if (mw.CurrentGuideTitle.IndexOf("カスタム（マイ設定）", StringComparison.Ordinal) < 0)
                {
                    failures.Add("Guide panel missing preset-custom entry: " + mw.CurrentGuideTitle);
                }
                mw.ShowGuideByKey("preset-custom-save");
                if (mw.CurrentGuideTitle.IndexOf("現在設定をカスタム保存", StringComparison.Ordinal) < 0)
                {
                    failures.Add("Guide panel missing preset-custom-save entry: " + mw.CurrentGuideTitle);
                }
                mw.ShowGuideByKey("fb-sparse");
                if (mw.CurrentGuideTitle != "Sparse FB（省通信 62.5Hz）")
                {
                    failures.Add("Guide panel did not update for fb-sparse: " + mw.CurrentGuideTitle);
                }
                mw.ShowGuideByKey("crystal-lock");
                if (mw.CurrentGuideTitle != "Crystal Lock（2段階アダプティブ水晶ロック）")
                {
                    failures.Add("Guide panel did not update for crystal-lock: " + mw.CurrentGuideTitle);
                }
                mw.ShowGuideByKey("simd");
                if (mw.CurrentGuideTitle != "ASIO SIMD（ASIO変換命令）")
                {
                    failures.Add("Guide panel did not update for simd: " + mw.CurrentGuideTitle);
                }
                mw.ShowGuideByKey("batch");
                if (mw.CurrentGuideTitle != "ASIO Batch（まとめ補充）")
                {
                    failures.Add("Guide panel did not update for batch: " + mw.CurrentGuideTitle);
                }

                // Verify combo sync (SIMD, Batch, Buffer, Blk16 Pacing), plain-Japanese guides, and forbidden-term guard
                GuideEntry batchGuide = GuideCatalog.ByKey["batch"];
                GuideEntry bufGuide = GuideCatalog.ByKey["asio-buffer"];
                GuideEntry pacingGuide = GuideCatalog.ByKey["pacing"];
                GuideEntry simdGuide = GuideCatalog.ByKey["simd"];
                if (batchGuide == null ||
                    batchGuide.WhatItDoes.IndexOf("1/2", StringComparison.Ordinal) < 0 ||
                    batchGuide.WhatItDoes.IndexOf("耳に聞こえる帯域", StringComparison.Ordinal) < 0 ||
                    batchGuide.ImpactText.IndexOf("・1x（標準）", StringComparison.Ordinal) < 0 ||
                    batchGuide.ImpactText.IndexOf("・2x〜4x（音楽鑑賞）", StringComparison.Ordinal) < 0 ||
                    batchGuide.ImpactText.IndexOf("・8x（上級・比較用）", StringComparison.Ordinal) < 0 ||
                    batchGuide.NoteText.IndexOf("音楽再生アプリ専用", StringComparison.Ordinal) < 0 ||
                    batchGuide.NoteText.IndexOf("通常・長め共通", StringComparison.Ordinal) < 0 ||
                    bufGuide == null ||
                    bufGuide.ImpactText.IndexOf("自動・URB同期", StringComparison.Ordinal) < 0 ||
                    bufGuide.NoteText.IndexOf("停止して再生し直すと反映", StringComparison.Ordinal) < 0 ||
                    bufGuide.NoteText.IndexOf("通常・長め共通", StringComparison.Ordinal) < 0 ||
                    pacingGuide == null ||
                    pacingGuide.RecommendedBadge != "おすすめ：高精度 / 集中配分 (Blk16)" ||
                    pacingGuide.ImpactText.IndexOf("・高精度 (推奨)", StringComparison.Ordinal) < 0 ||
                    pacingGuide.ImpactText.IndexOf("・集中配分 (Blk16)", StringComparison.Ordinal) < 0 ||
                    pacingGuide.NoteText.IndexOf("16ms転送時", StringComparison.Ordinal) < 0 ||
                    simdGuide == null ||
                    simdGuide.ImpactText.IndexOf("・SSE2-NT (推奨・直書)", StringComparison.Ordinal) < 0 ||
                    simdGuide.ImpactText.IndexOf("・0-SIMD-NT / 0-SIMD (純整数)", StringComparison.Ordinal) < 0)
                {
                    failures.Add("Plain-Japanese Batch/Buffer/Pacing/SIMD guide text missing required clarifications.");
                }

                // Forbidden jargon / mistranslation guard across ALL GuideCatalog entries
                string[] forbiddenGuideTerms = new string[]
                {
                    "中高域", "Parseval", "非絶縁", "極端な超低域", "movntdq",
                    "Snoop HitM", "dI/dt", "1次ΔΣ", "起床回数", "L2スヌープ"
                };
                foreach (GuideEntry ge in GuideCatalog.ByKey.Values)
                {
                    string combined = (ge.Title ?? string.Empty) + "\n" +
                                      (ge.RecommendedBadge ?? string.Empty) + "\n" +
                                      (ge.WhatItDoes ?? string.Empty) + "\n" +
                                      (ge.ImpactText ?? string.Empty) + "\n" +
                                      (ge.NoteText ?? string.Empty);
                    for (int ft = 0; ft < forbiddenGuideTerms.Length; ft++)
                    {
                        if (combined.IndexOf(forbiddenGuideTerms[ft], StringComparison.OrdinalIgnoreCase) >= 0)
                        {
                            failures.Add(string.Format(CultureInfo.InvariantCulture,
                                "Forbidden term '{0}' detected in GuideCatalog entry '{1}'.",
                                forbiddenGuideTerms[ft], ge.Key));
                        }
                    }
                }
                mw.ShowGuideByKey("pacing");
                if (mw.CurrentGuideTitle != "Pacing（サンプル配分方式）")
                {
                    failures.Add("Guide panel did not update for pacing: " + mw.CurrentGuideTitle);
                }
                DriverStatusSnapshot v20Snap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                v20Snap.Tuning.SimdMode = "no-simd-nt";
                v20Snap.Tuning.BatchMultiplier = 8;
                v20Snap.Tuning.BatchMultiplierEff = 2;
                v20Snap.Tuning.Pacing = "blk16";
                v20Snap.AsioBufferFrames = 1;
                mw.ApplyStatusToUi(v20Snap);
                if (mw.SelectedSimdComboValue != "no-simd-nt" || mw.SelectedBatchComboValue != "8" ||
                    mw.SelectedPacingComboValue != "blk16" || mw.SelectedAsioBufferComboValue != "harmonic")
                {
                    failures.Add(string.Format(CultureInfo.InvariantCulture,
                        "UI sync mismatch (simd={0}, batch={1}, pacing={2}, buf={3})",
                        mw.SelectedSimdComboValue, mw.SelectedBatchComboValue, mw.SelectedPacingComboValue, mw.SelectedAsioBufferComboValue));
                }
                v20Snap.Tuning.Pacing = "simple";
                v20Snap.Tuning.BatchMultiplier = 4;
                v20Snap.Tuning.BatchMultiplierEff = 4;
                v20Snap.AsioBufferFrames = 2;
                mw.ApplyStatusToUi(v20Snap);
                if (mw.SelectedPacingComboValue != "simple" || mw.SelectedAsioBufferComboValue != "harmonic-long")
                {
                    failures.Add("Simple pacing or harmonic-long UI sync failed.");
                }
                v20Snap.Tuning.Pacing = "ds";
                mw.ApplyStatusToUi(v20Snap);
                if (mw.SelectedPacingComboValue != "ds")
                {
                    failures.Add("DS pacing UI sync failed.");
                }
                mw.ApplyStatusToUi(hybridWasapiSnap);

                // Verify Crystal Lock real-kernel status logic across all states
                if (mw.CurrentCrystalLockPillText != "● LOCK (k=6→8 T2)")
                {
                    failures.Add("Crystal Lock expected real LOCK (k=6->8 T2) on ultra-quiet RUNNING, got: " + mw.CurrentCrystalLockPillText);
                }
                DriverStatusSnapshot clTrack = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                clTrack.Tuning.CrystalLockedReal = false;
                clTrack.Tuning.Type2ActiveReal = false;
                mw.ApplyStatusToUi(clTrack);
                if (mw.CurrentCrystalLockPillText != "◎ 追従中 (k=6→8)")
                {
                    failures.Add("Crystal Lock expected tracking pill before lock, got: " + mw.CurrentCrystalLockPillText);
                }
                DriverStatusSnapshot clIdle = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                clIdle.StreamState = "READY";
                clIdle.Tuning.CrystalLockedReal = false;
                clIdle.Tuning.Type2ActiveReal = false;
                mw.ApplyStatusToUi(clIdle);
                if (mw.CurrentCrystalLockPillText != "● 待機 (自動 k=6→8)")
                {
                    failures.Add("Crystal Lock expected standby pill when idle, got: " + mw.CurrentCrystalLockPillText);
                }
                DriverStatusSnapshot cl384 = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                cl384.SampleRateHz = 384000;
                cl384.Tuning.IirShiftKReq = 4;
                cl384.Tuning.IirShiftKEff = 4;
                mw.ApplyStatusToUi(cl384);
                if (mw.CurrentCrystalLockPillText != "● LOCK (k=4→6 T2)")
                {
                    failures.Add("Crystal Lock expected real LOCK (k=4->6 T2) at 384k, got: " + mw.CurrentCrystalLockPillText);
                }
                DriverStatusSnapshot clLegacy = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                clLegacy.Tuning.FbFilter = "legacy";
                mw.ApplyStatusToUi(clLegacy);
                if (mw.CurrentCrystalLockPillText != "○ OFF（FB Filter=標準）")
                {
                    failures.Add("Crystal Lock expected OFF (legacy), got: " + mw.CurrentCrystalLockPillText);
                }
                DriverStatusSnapshot clZeroK = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                clZeroK.Tuning.IirShiftKReq = 0;
                clZeroK.Tuning.IirShiftKEff = 0;
                mw.ApplyStatusToUi(clZeroK);
                if (mw.CurrentCrystalLockPillText != "○ OFF（IIR Shift K=0）")
                {
                    failures.Add("Crystal Lock expected OFF (K=0), got: " + mw.CurrentCrystalLockPillText);
                }
                mw.ApplyStatusToUi(BuildSyntheticVendorOemSnapshot(ctlExe));
                if (mw.CurrentCrystalLockPillText != "停止中")
                {
                    failures.Add("Crystal Lock expected 停止中 on OEM driver, got: " + mw.CurrentCrystalLockPillText);
                }
                DriverStatusSnapshot suspSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                suspSnap.StreamState = "SUSPENDED";
                mw.ApplyStatusToUi(suspSnap);
                if (mw.CurrentStreamPillText != "スリープ待機")
                {
                    failures.Add("SUSPENDED stream pill expected 'スリープ待機', got: " + mw.CurrentStreamPillText);
                }
                mw.ApplyStatusToUi(hybridWasapiSnap);
                mw.ShowGuideByKey("crystal-lock");

                // Measure & Arrange purely offscreen (detach content cleanly from ScrollViewer/Window)
                FrameworkElement root = mw.RootContent;
                ContentControl rootParent = root.Parent as ContentControl;
                if (rootParent != null) { rootParent.Content = null; }
                root.Width = double.NaN;
                root.Height = double.NaN;
                Size avail = new Size(sizes[d, 0], sizes[d, 1]);
                root.Measure(avail);
                root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                root.UpdateLayout();

                if (root.DesiredSize.Width > avail.Width + 2.0)
                {
                    failures.Add(string.Format(CultureInfo.InvariantCulture, "MainWindow horizontal overflow at {0}: desired {1:F1} > {2:F1}", dpiLabels[d], root.DesiredSize.Width, avail.Width));
                }
                if (root.DesiredSize.Height > avail.Height + 2.0)
                {
                    failures.Add(string.Format(CultureInfo.InvariantCulture, "MainWindow vertical overflow at {0}: desired {1:F1} > {2:F1}", dpiLabels[d], root.DesiredSize.Height, avail.Height));
                }

                // Check all 5 preset cards + save button have non-zero bounds, inside window, zero sibling overlap, and zero text truncation!
                SelectableCard[] presetCards = mw.AllPresetCards;
                List<Rect> presetRects = new List<Rect>(presetCards.Length + 1);
                for (int p = 0; p < presetCards.Length; p++)
                {
                    SelectableCard pc = presetCards[p];
                    if (pc.ActualWidth < 120.0 || pc.ActualHeight < 36.0)
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture, "PresetCard[{0}] too small at {1}: {2:F1}x{3:F1}", p, dpiLabels[d], pc.ActualWidth, pc.ActualHeight));
                        continue;
                    }
                    double natTitleW = pc.MeasureNaturalTitleWidth();
                    if (natTitleW > pc.TitleBlock.ActualWidth + 1.5)
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture, "PresetCard[{0}] ({1}) title truncated at {2}: needed {3:F1} > actual {4:F1}", p, pc.TitleText, dpiLabels[d], natTitleW, pc.TitleBlock.ActualWidth));
                    }
                    double natSubW = pc.MeasureNaturalSubtitleWidth();
                    if (natSubW > pc.SubtitleBlock.ActualWidth + 1.5)
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture, "PresetCard[{0}] ({1}) subtitle truncated at {2}: needed {3:F1} > actual {4:F1}", p, pc.TitleText, dpiLabels[d], natSubW, pc.SubtitleBlock.ActualWidth));
                    }
                    Rect pb = pc.TransformToAncestor(root).TransformBounds(new Rect(0, 0, pc.ActualWidth, pc.ActualHeight));
                    if (pb.Right > avail.Width + 1.0 || pb.Bottom > avail.Height + 1.0)
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture, "PresetCard[{0}] clipped outside window at {1}: {2}", p, dpiLabels[d], pb));
                    }
                    for (int prev = 0; prev < presetRects.Count; prev++)
                    {
                        Rect inter = Rect.Intersect(presetRects[prev], pb);
                        if (!inter.IsEmpty && inter.Width > 1.0 && inter.Height > 1.0)
                        {
                            failures.Add(string.Format(CultureInfo.InvariantCulture, "PresetCard[{0}] overlaps PresetCard[{1}] at {2}", p, prev, dpiLabels[d]));
                        }
                    }
                    presetRects.Add(pb);
                }

                // Also verify Ultra-Quiet card WITH '適用中' badge visible has zero title/subtitle truncation at this DPI!
                mw.ApplyStatusToUi(hybridAsioSnap);
                root.Measure(avail);
                root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                root.UpdateLayout();
                SelectableCard uqCard = mw.AllPresetCards[0];
                if (!uqCard.IsActiveState || uqCard.BadgeText != "適用中")
                {
                    failures.Add("Ultra-Quiet preset card did not show '適用中' badge on hybridAsioSnap.");
                }
                if (uqCard.MeasureNaturalTitleWidth() > uqCard.TitleBlock.ActualWidth + 1.5)
                {
                    failures.Add(string.Format(CultureInfo.InvariantCulture, "Ultra-Quiet title truncated with badge at {0}: needed {1:F1} > actual {2:F1}", dpiLabels[d], uqCard.MeasureNaturalTitleWidth(), uqCard.TitleBlock.ActualWidth));
                }
                if (uqCard.MeasureNaturalSubtitleWidth() > uqCard.SubtitleBlock.ActualWidth + 1.5)
                {
                    failures.Add(string.Format(CultureInfo.InvariantCulture, "Ultra-Quiet subtitle truncated with badge at {0}: needed {1:F1} > actual {2:F1}", dpiLabels[d], uqCard.MeasureNaturalSubtitleWidth(), uqCard.SubtitleBlock.ActualWidth));
                }
                Button saveBtn = mw.SaveCustomPresetButton;
                if (saveBtn.ActualWidth < 90.0 || saveBtn.ActualHeight < 20.0)
                {
                    failures.Add(string.Format(CultureInfo.InvariantCulture, "SaveCustomPresetButton too small at {0}: {1:F1}x{2:F1}", dpiLabels[d], saveBtn.ActualWidth, saveBtn.ActualHeight));
                }

                // Check all 15 setting rows have non-zero bounds, inside container, zero sibling overlap, AND ZERO label truncation!
                List<Rect> rowRects = new List<Rect>(15);
                for (int r = 0; r < mw.SettingRows.Count; r++)
                {
                    SettingRowControl rc = mw.SettingRows[r];
                    if (rc.ActualWidth < 180.0 || rc.ActualHeight < 28.0)
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture, "SettingRow[{0}] too small at {1}: {2:F1}x{3:F1}", r, dpiLabels[d], rc.ActualWidth, rc.ActualHeight));
                        continue;
                    }
                    double natLabelW = rc.MeasureNaturalLabelWidth();
                    if (natLabelW > rc.LabelBlock.ActualWidth + 1.5)
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture, "SettingRow[{0}] ({1}) label truncated at {2}: needed {3:F1} > actual {4:F1}", r, rc.TechName, dpiLabels[d], natLabelW, rc.LabelBlock.ActualWidth));
                    }
                    GeneralTransform tx = rc.TransformToAncestor(root);
                    Rect b = tx.TransformBounds(new Rect(0, 0, rc.ActualWidth, rc.ActualHeight));
                    if (b.Right > avail.Width + 1.0 || b.Bottom > avail.Height + 1.0)
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture, "SettingRow[{0}] clipped outside window at {1}: {2}", r, dpiLabels[d], b));
                    }
                    for (int prev = 0; prev < rowRects.Count; prev++)
                    {
                        Rect inter = Rect.Intersect(rowRects[prev], b);
                        if (!inter.IsEmpty && inter.Width > 1.0 && inter.Height > 1.0)
                        {
                            failures.Add(string.Format(CultureInfo.InvariantCulture, "SettingRow[{0}] overlaps row[{1}] at {2}", r, prev, dpiLabels[d]));
                        }
                    }
                    rowRects.Add(b);
                }

                // Also verify zero overflow, zero label truncation, and zero Blk16 custom subtitle truncation when Blk16 + Batch eff tag + pacing guide are active!
                v20Snap.Tuning.BatchMultiplier = 8;
                v20Snap.Tuning.BatchMultiplierEff = 2;
                v20Snap.Tuning.Pacing = "blk16";
                CustomPresetData blk16CustomCheck = CustomPresetData.FromSnapshot(v20Snap.Tuning, 1, "harmonic", 40);
                blk16CustomCheck.BatchRefill = 1;
                DriverStatusSnapshot blk16CustomLive = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                blk16CustomLive.Tuning.Pacing = "blk16";
                mw.ApplyStatusToUi(blk16CustomLive);
                mw.SetSavedCustomPresetForTest(blk16CustomCheck);
                mw.ShowGuideByKey("pacing");
                root.Measure(avail);
                root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                root.UpdateLayout();
                if (root.DesiredSize.Width > avail.Width + 2.0 || root.DesiredSize.Height > avail.Height + 2.0)
                {
                    failures.Add(string.Format(CultureInfo.InvariantCulture, "MainWindow overflow with Blk16 pacing guide active at {0}: desired {1:F1}x{2:F1} > {3:F1}x{4:F1}",
                        dpiLabels[d], root.DesiredSize.Width, root.DesiredSize.Height, avail.Width, avail.Height));
                }
                if (mw.CardPresetCustom.MeasureNaturalSubtitleWidth() > mw.CardPresetCustom.SubtitleBlock.ActualWidth + 1.5)
                {
                    failures.Add(string.Format(CultureInfo.InvariantCulture, "Blk16 Custom preset subtitle truncated at {0}: needed {1:F1} > actual {2:F1} ('{3}')",
                        dpiLabels[d], mw.CardPresetCustom.MeasureNaturalSubtitleWidth(), mw.CardPresetCustom.SubtitleBlock.ActualWidth, mw.CardPresetCustom.SubtitleText));
                }
                mw.ApplyStatusToUi(v20Snap);
                mw.ShowGuideByKey("batch");
                root.Measure(avail);
                root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                root.UpdateLayout();
                if (root.DesiredSize.Width > avail.Width + 2.0 || root.DesiredSize.Height > avail.Height + 2.0)
                {
                    failures.Add(string.Format(CultureInfo.InvariantCulture, "MainWindow overflow with Batch guide active at {0}: desired {1:F1}x{2:F1} > {3:F1}x{4:F1}",
                        dpiLabels[d], root.DesiredSize.Width, root.DesiredSize.Height, avail.Width, avail.Height));
                }

                // On standard main window (1180x780), all refreshed guides + NO-MMCSS guide MUST fit without showing a vertical scrollbar
                if (avail.Width >= 1180.0 && avail.Height >= 780.0 && mw.GuideBodyScroll != null)
                {
                    string[] zeroScrollKeys = new string[] { "asio-buffer", "pacing", "simd", "batch", "no-mmcss" };
                    for (int zk = 0; zk < zeroScrollKeys.Length; zk++)
                    {
                        mw.ShowGuideByKey(zeroScrollKeys[zk]);
                        root.Measure(avail);
                        root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                        root.UpdateLayout();
                        if (mw.GuideBodyScroll.ComputedVerticalScrollBarVisibility == Visibility.Visible ||
                            mw.GuideBodyScroll.ExtentHeight > mw.GuideBodyScroll.ViewportHeight + 1.0)
                        {
                            failures.Add(string.Format(CultureInfo.InvariantCulture,
                                "Guide panel showed scrollbar on 1180x780 for '{0}' at {1}: extent={2:F1} > viewport={3:F1}",
                                zeroScrollKeys[zk], dpiLabels[d], mw.GuideBodyScroll.ExtentHeight, mw.GuideBodyScroll.ViewportHeight));
                        }
                    }
                    mw.ShowGuideByKey("batch");
                    root.Measure(avail);
                    root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                    root.UpdateLayout();
                }
                for (int r = 0; r < mw.SettingRows.Count; r++)
                {
                    SettingRowControl rc = mw.SettingRows[r];
                    double natLabelW = rc.MeasureNaturalLabelWidth();
                    if (natLabelW > rc.LabelBlock.ActualWidth + 1.5)
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture, "SettingRow[{0}] ({1}) label truncated with BatchEff active at {2}: needed {3:F1} > actual {4:F1}", r, rc.TechName, dpiLabels[d], natLabelW, rc.LabelBlock.ActualWidth));
                    }
                }
                // Verify zero overflow and zero _rowQueue / _rowUrbMs / _rowPrerollMs label truncation at 100%/125%/150% DPI with →2ms, →Q2, and →0ms inline tags active!
                DriverStatusSnapshot dpiQueueClampSnap = BuildSyntheticHybridSnapshot(ctlExe, "WASAPI", true);
                dpiQueueClampSnap.Tuning.UrbMsReq = 16; dpiQueueClampSnap.Tuning.UrbMsEff = 2;
                dpiQueueClampSnap.Tuning.QueueReq = 3; dpiQueueClampSnap.Tuning.QueueEff = 2;
                dpiQueueClampSnap.Tuning.RateChangePrerollMs = 0;
                dpiQueueClampSnap.Tuning.ClampedFlags = "UrbMs|Queue|WaveRtBuffer|PrerollMs";
                mw.ApplyStatusToUi(dpiQueueClampSnap);
                root.Measure(avail);
                root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                root.UpdateLayout();
                if (mw.RowQueue == null || mw.CurrentQueueTagText != "→Q2" || mw.CurrentUrbTagText != "→2ms" || mw.CurrentPrerollTagText != "→0ms")
                {
                    failures.Add("RowQueue binding or inline tag missing in DPI check at " + dpiLabels[d]);
                }
                else
                {
                    double natQueueW = mw.RowQueue.MeasureNaturalLabelWidth();
                    if (natQueueW > mw.RowQueue.LabelBlock.ActualWidth + 1.5)
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture, "RowQueue label truncated with ->Q2 tag at {0}: needed {1:F1} > actual {2:F1}", dpiLabels[d], natQueueW, mw.RowQueue.LabelBlock.ActualWidth));
                    }
                    if (root.DesiredSize.Width > avail.Width + 2.0 || root.DesiredSize.Height > avail.Height + 2.0)
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture, "MainWindow overflow with URB+Queue clamp pill/tags at {0}: desired {1:F1}x{2:F1} > {3:F1}x{4:F1}",
                            dpiLabels[d], root.DesiredSize.Width, root.DesiredSize.Height, avail.Width, avail.Height));
                    }
                }
                for (int r = 0; r < mw.SettingRows.Count; r++)
                {
                    SettingRowControl rc = mw.SettingRows[r];
                    double natLabelW = rc.MeasureNaturalLabelWidth();
                    if (natLabelW > rc.LabelBlock.ActualWidth + 1.5)
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture, "SettingRow[{0}] ({1}) label truncated with URB+Queue clamp tags at {2}: needed {3:F1} > actual {4:F1}", r, rc.TechName, dpiLabels[d], natLabelW, rc.LabelBlock.ActualWidth));
                    }
                }
                v20Snap.Tuning.BatchMultiplier = 4;
                v20Snap.Tuning.BatchMultiplierEff = 4;
                mw.ApplyStatusToUi(hybridWasapiSnap);
                mw.ShowGuideByKey("crystal-lock");
                root.Measure(avail);
                root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                root.UpdateLayout();

                // G2: Verify all 8 SegmentedToggle controls are keyboard-focusable with BorderBrush-only 0-shift focus
                // and Space/Enter/Left/Right + auto-repeat hardening at 100/125/150% DPI.
                SegmentedToggle[] allToggles = mw.AllSegmentedTogglesForTest;
                if (allToggles.Length != 8)
                {
                    failures.Add("G2: Expected 8 SegmentedToggle controls, found " + allToggles.Length);
                }
                for (int ti = 0; ti < allToggles.Length; ti++)
                {
                    SegmentedToggle tog = allToggles[ti];
                    if (tog == null || !tog.Focusable || tog.FocusVisualStyle != null || tog.BorderThickness != UiTheme.Thickness1)
                    {
                        failures.Add("G2: SegmentedToggle[" + ti + "] missing Focusable=true / FocusVisualStyle=null / Thickness1 at " + dpiLabels[d]);
                    }
                }
                if (allToggles.Length == 8)
                {
                    Size sizeBeforeFocus = root.DesiredSize;
                    allToggles[0].SetKeyboardFocusVisualForTest(true);
                    allToggles[7].SetKeyboardFocusVisualForTest(true);
                    root.Measure(avail);
                    root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                    root.UpdateLayout();
                    if (Math.Abs(root.DesiredSize.Width - sizeBeforeFocus.Width) > 0.1 ||
                        Math.Abs(root.DesiredSize.Height - sizeBeforeFocus.Height) > 0.1 ||
                        root.DesiredSize.Width > avail.Width + 2.0 ||
                        root.DesiredSize.Height > avail.Height + 2.0)
                    {
                        failures.Add("G2: SegmentedToggle keyboard focus border caused layout shift/overflow at " + dpiLabels[d]);
                    }
                    allToggles[0].SetKeyboardFocusVisualForTest(false);
                    allToggles[7].SetKeyboardFocusVisualForTest(false);
                }
                if (d == 0)
                {
                    SegmentedToggle probeTog = new SegmentedToggle("--test", "ON", "1", "OFF", "0");
                    int firedCount = 0;
                    string lastFired = string.Empty;
                    probeTog.ValueChanged += delegate(SegmentedToggle s, string v) { firedCount++; lastFired = v; };
                    probeTog.SetKeyboardFocusVisualForTest(true);
                    if (!ReferenceEquals(probeTog.BorderBrushForTest, UiTheme.AccentBlue) || probeTog.BorderThickness != UiTheme.Thickness1)
                    {
                        failures.Add("G2: SegmentedToggle focus visual must highlight BorderBrush with AccentBlue and keep Thickness1.");
                    }
                    probeTog.SetKeyboardFocusVisualForTest(false);
                    if (!ReferenceEquals(probeTog.BorderBrushForTest, UiTheme.SegTrackBorder) || probeTog.BorderThickness != UiTheme.Thickness1)
                    {
                        failures.Add("G2: SegmentedToggle blur visual did not restore SegTrackBorder.");
                    }
                    if (!probeTog.HandleKeyAction(Key.Space) || probeTog.IsValueA || firedCount != 1 || lastFired != "0" ||
                        !probeTog.HandleKeyAction(Key.Enter) || !probeTog.IsValueA || firedCount != 2 || lastFired != "1" ||
                        !probeTog.HandleKeyAction(Key.Left) || !probeTog.IsValueA || firedCount != 2 ||
                        !probeTog.HandleKeyAction(Key.Right) || probeTog.IsValueA || firedCount != 3 || lastFired != "0" ||
                        !probeTog.HandleKeyAction(Key.Right) || probeTog.IsValueA || firedCount != 3 ||
                        !probeTog.HandleKeyAction(Key.Left) || !probeTog.IsValueA || firedCount != 4 || lastFired != "1" ||
                        probeTog.HandleKeyAction(Key.Tab))
                    {
                        failures.Add("G2: SegmentedToggle keyboard Space/Enter/Left/Right state transitions failed.");
                    }
                    if (!probeTog.HandleKeyAction(Key.Space, true) || !probeTog.IsValueA || firedCount != 4 ||
                        !probeTog.HandleKeyAction(Key.Enter, true) || !probeTog.IsValueA || firedCount != 4 ||
                        !probeTog.HandleKeyAction(Key.Left, true) || !probeTog.IsValueA || firedCount != 4 ||
                        !probeTog.HandleKeyAction(Key.Right, true) || !probeTog.IsValueA || firedCount != 4 ||
                        probeTog.HandleKeyAction(Key.Tab, true))
                    {
                        failures.Add("G2: SegmentedToggle repeat-key guard failed to swallow Space/Enter/Left/Right without firing.");
                    }
                    probeTog.SetKeyboardFocusVisualForTest(true);
                    probeTog.SetInteractiveEnabled(false);
                    if (!ReferenceEquals(probeTog.BorderBrushForTest, UiTheme.Hairline) ||
                        probeTog.HandleKeyAction(Key.Space) || probeTog.HandleKeyAction(Key.Enter) ||
                        probeTog.HandleKeyAction(Key.Left) || probeTog.HandleKeyAction(Key.Right) ||
                        firedCount != 4)
                    {
                        failures.Add("G2: Disabled SegmentedToggle failed to block keyboard activation or clear focus border.");
                    }
                }

                if (mw.NoMmcssRowBorder == null || mw.NoMmcssRowBorder.ActualWidth < 300.0 || mw.NoMmcssRowBorder.ActualHeight < 24.0)
                {
                    failures.Add("NoMmcssRowBorder missing or collapsed at " + dpiLabels[d]);
                }
                if (mw.CrystalLockRowBorder == null || mw.CrystalLockRowBorder.ActualWidth < 300.0 || mw.CrystalLockRowBorder.ActualHeight < 24.0)
                {
                    failures.Add("CrystalLockRowBorder missing or collapsed at " + dpiLabels[d]);
                }
                else
                {
                    Rect clBounds = mw.CrystalLockRowBorder.TransformToAncestor(root).TransformBounds(new Rect(0, 0, mw.CrystalLockRowBorder.ActualWidth, mw.CrystalLockRowBorder.ActualHeight));
                    if (mw.NoMmcssRowBorder != null)
                    {
                        Rect nmBounds = mw.NoMmcssRowBorder.TransformToAncestor(root).TransformBounds(new Rect(0, 0, mw.NoMmcssRowBorder.ActualWidth, mw.NoMmcssRowBorder.ActualHeight));
                        if (nmBounds.Right > avail.Width + 1.0 || nmBounds.Bottom > avail.Height + 1.0)
                        {
                            failures.Add(string.Format(CultureInfo.InvariantCulture, "NoMmcssRowBorder clipped outside window at {0}: {1}", dpiLabels[d], nmBounds));
                        }
                        if (clBounds.Top < nmBounds.Bottom - 1.0)
                        {
                            failures.Add(string.Format(CultureInfo.InvariantCulture, "NoMmcssRowBorder must be strictly above CrystalLockRowBorder at {0}: nmBottom={1:F1}, clTop={2:F1}", dpiLabels[d], nmBounds.Bottom, clBounds.Top));
                        }
                        // Verify NO-MMCSS row label zero truncation in BOTH default OFF and widest amber ON states,
                        // and verify toggle stays interactive on OEM / disconnected states (HKCU setting).
                        DriverStatusSnapshot nmOnSnap = BuildSyntheticVendorOemSnapshot(ctlExe);
                        nmOnSnap.NoMmcssDedicatedCore = true;
                        mw.ApplyStatusToUi(nmOnSnap);
                        root.Measure(avail);
                        root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                        root.UpdateLayout();
                        if (!mw.IsNoMmcssSelectedOn || mw.CurrentNoMmcssPillText != "ON（次回ASIO反映）" || !mw.IsNoMmcssToggleEnabled)
                        {
                            failures.Add(string.Format(CultureInfo.InvariantCulture, "NO-MMCSS ON state/interactivity mismatch on OEM snap at {0} (on={1}, pill='{2}', enabled={3})", dpiLabels[d], mw.IsNoMmcssSelectedOn, mw.CurrentNoMmcssPillText, mw.IsNoMmcssToggleEnabled));
                        }
                        if (mw.NoMmcssLabelBlock != null)
                        {
                            mw.NoMmcssLabelBlock.Measure(new Size(double.PositiveInfinity, double.PositiveInfinity));
                            if (mw.NoMmcssLabelBlock.DesiredSize.Width > mw.NoMmcssLabelBlock.ActualWidth + 1.5)
                            {
                                failures.Add(string.Format(CultureInfo.InvariantCulture, "NoMmcss label truncated (ON pill) at {0}: needed {1:F1} > actual {2:F1}", dpiLabels[d], mw.NoMmcssLabelBlock.DesiredSize.Width, mw.NoMmcssLabelBlock.ActualWidth));
                            }
                        }
                        // Verify live on-demand Sched=NO-MMCSS / MMCSS pill states & zero label truncation at every DPI
                        DriverStatusSnapshot nmLiveSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                        nmLiveSnap.NoMmcssDedicatedCore = true;
                        nmLiveSnap.LiveAsioScheduler = "NO-MMCSS";
                        mw.ApplyStatusToUi(nmLiveSnap);
                        root.Measure(avail);
                        root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                        root.UpdateLayout();
                        if (mw.CurrentNoMmcssPillText != "● NO-MMCSS 稼働中")
                        {
                            failures.Add("NO-MMCSS live active pill mismatch at " + dpiLabels[d] + ": '" + mw.CurrentNoMmcssPillText + "'");
                        }
                        if (mw.NoMmcssLabelBlock != null)
                        {
                            mw.NoMmcssLabelBlock.Measure(new Size(double.PositiveInfinity, double.PositiveInfinity));
                            if (mw.NoMmcssLabelBlock.DesiredSize.Width > mw.NoMmcssLabelBlock.ActualWidth + 1.5)
                            {
                                failures.Add(string.Format(CultureInfo.InvariantCulture, "NoMmcss label truncated (live NO-MMCSS pill) at {0}: needed {1:F1} > actual {2:F1}", dpiLabels[d], mw.NoMmcssLabelBlock.DesiredSize.Width, mw.NoMmcssLabelBlock.ActualWidth));
                            }
                        }
                        nmLiveSnap.NoMmcssDedicatedCore = false;
                        mw.ApplyStatusToUi(nmLiveSnap);
                        if (mw.CurrentNoMmcssPillText != "稼働中→次回OFF")
                        {
                            failures.Add("NO-MMCSS live-on/toggle-off pill mismatch at " + dpiLabels[d] + ": '" + mw.CurrentNoMmcssPillText + "'");
                        }
                        nmLiveSnap.NoMmcssDedicatedCore = true;
                        nmLiveSnap.LiveAsioScheduler = "MMCSS";
                        mw.ApplyStatusToUi(nmLiveSnap);
                        if (mw.CurrentNoMmcssPillText != "ON（現在MMCSS）")
                        {
                            failures.Add("NO-MMCSS opt-in ON with live MMCSS pill mismatch at " + dpiLabels[d] + ": '" + mw.CurrentNoMmcssPillText + "'");
                        }
                        // [2B] Idle SHM_MAPPED (READY) and WASAPI active must NOT show ON（現在MMCSS）
                        nmLiveSnap.StreamState = "READY";
                        nmLiveSnap.StreamOwner = "NONE";
                        mw.ApplyStatusToUi(nmLiveSnap);
                        if (mw.CurrentNoMmcssPillText != "ON（次回ASIO反映）")
                        {
                            failures.Add("Idle SHM_MAPPED READY should show ON（次回ASIO反映） at " + dpiLabels[d] + ", got: '" + mw.CurrentNoMmcssPillText + "'");
                        }
                        nmLiveSnap.StreamState = "RUNNING";
                        nmLiveSnap.StreamOwner = "WASAPI";
                        mw.ApplyStatusToUi(nmLiveSnap);
                        if (mw.CurrentNoMmcssPillText != "ON（次回ASIO反映）")
                        {
                            failures.Add("WASAPI active with stale/SHM MMCSS should show ON（次回ASIO反映） at " + dpiLabels[d] + ", got: '" + mw.CurrentNoMmcssPillText + "'");
                        }
                        // Verify DN_NEED_RESTART and combined Code 52 + DN_NEED_RESTART layout stay zero-overflow at every DPI
                        DriverStatusSnapshot restartDpiSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                        restartDpiSnap.Pnp.NeedRestart = true;
                        mw.ApplyStatusToUi(restartDpiSnap);
                        root.Measure(avail);
                        root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                        root.UpdateLayout();
                        if (mw.CurrentDriverPillText != "▲ Hybrid版（要再起動）" ||
                            mw.CardDriverHybrid.BadgeText != "要再起動" ||
                            mw.CurrentDriverHelperText.IndexOf("再起動が必要", StringComparison.Ordinal) < 0 ||
                            root.DesiredSize.Width > avail.Width + 2.0 ||
                            root.DesiredSize.Height > avail.Height + 2.0)
                        {
                            failures.Add("NeedRestart UI layout/guidance check failed at " + dpiLabels[d] + ": pill='" + mw.CurrentDriverPillText + "', badge='" + mw.CardDriverHybrid.BadgeText + "'");
                        }
                        restartDpiSnap.CustomDriverResponding = false;
                        restartDpiSnap.Pnp.ProblemCode = 52U;
                        mw.ApplyStatusToUi(restartDpiSnap);
                        root.Measure(avail);
                        root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                        root.UpdateLayout();
                        if (mw.CurrentDriverPillText != "▲ Hybrid版（エラー Code 52）" ||
                            mw.CardDriverHybrid.BadgeText != "エラー" ||
                            mw.CurrentDriverHelperText.IndexOf("Code 52", StringComparison.Ordinal) < 0 ||
                            root.DesiredSize.Width > avail.Width + 2.0 ||
                            root.DesiredSize.Height > avail.Height + 2.0)
                        {
                            failures.Add("Combined Code 52 + NeedRestart layout/guidance failed at " + dpiLabels[d] + ": pill='" + mw.CurrentDriverPillText + "', helper='" + mw.CurrentDriverHelperText + "'");
                        }
                        mw.ShowGuideByKey("no-mmcss");
                        if (mw.CurrentGuideTitle.IndexOf("隔離コア限定 NO-MMCSS", StringComparison.Ordinal) < 0)
                        {
                            failures.Add("Guide panel did not update for no-mmcss: " + mw.CurrentGuideTitle);
                        }
                        mw.SetNoMmcssRowHighlighted(true);
                        mw.HighlightSettingRow(null);
                        if (mw.IsNoMmcssRowHighlighted)
                        {
                            failures.Add("HighlightSettingRow(null) failed to clear NoMmcss row highlight at " + dpiLabels[d]);
                        }
                        // Verify _switchConfirmOpen blocks NO-MMCSS toggle re-entrancy cleanly
                        mw.SetDialogGuardStateForTest(true, false, false);
                        if (mw.CanToggleNoMmcss() || mw.IsNoMmcssToggleEnabled)
                        {
                            failures.Add("NO-MMCSS toggle remained enabled while _switchConfirmOpen=true at " + dpiLabels[d]);
                        }
                        mw.SetDialogGuardStateForTest(false, false, false);
                        mw.ApplyStatusToUi(hybridWasapiSnap);
                        if (mw.IsNoMmcssSelectedOn || mw.CurrentNoMmcssPillText != "既定OFF（安全）")
                        {
                            failures.Add("NO-MMCSS default OFF pill/toggle mismatch at " + dpiLabels[d]);
                        }
                    }
                    if (clBounds.Right > avail.Width + 1.0 || clBounds.Bottom > avail.Height + 1.0)
                    {
                        failures.Add(string.Format(CultureInfo.InvariantCulture, "CrystalLockRowBorder clipped outside window at {0}: {1}", dpiLabels[d], clBounds));
                    }
                    // Verify zero label truncation even with widest OFF pill text
                    mw.ApplyStatusToUi(clLegacy);
                    root.Measure(avail);
                    root.Arrange(new Rect(0, 0, avail.Width, avail.Height));
                    root.UpdateLayout();
                    if (mw.CrystalLockLabelBlock != null)
                    {
                        mw.CrystalLockLabelBlock.Measure(new Size(double.PositiveInfinity, double.PositiveInfinity));
                        if (mw.CrystalLockLabelBlock.DesiredSize.Width > mw.CrystalLockLabelBlock.ActualWidth + 1.5)
                        {
                            failures.Add(string.Format(CultureInfo.InvariantCulture, "CrystalLock label truncated at {0}: needed {1:F1} > actual {2:F1}", dpiLabels[d], mw.CrystalLockLabelBlock.DesiredSize.Width, mw.CrystalLockLabelBlock.ActualWidth));
                        }
                    }
                    mw.SetCrystalLockRowHighlighted(true);
                    mw.HighlightSettingRow(null);
                    if (mw.IsCrystalLockRowHighlighted)
                    {
                        failures.Add("HighlightSettingRow(null) failed to clear CrystalLock row highlight at " + dpiLabels[d]);
                    }
                }

                // Also verify both sub-windows measure & arrange cleanly without throwing or showing,
                // and verify HelpReferenceWindow heading & card order (NoMmcssAdvanced directly above CrystalLockAuto).
                DiagnosticsWindow dw = new DiagnosticsWindow(mw);
                FrameworkElement dRoot = dw.RootContent; dw.Content = null;
                dRoot.Measure(new Size(860, 580)); dRoot.Arrange(new Rect(0, 0, 860, 580)); dRoot.UpdateLayout();

                HelpReferenceWindow hw = new HelpReferenceWindow();
                if (hw.HeadingTextForTest != "詳細設定 全15項目＋上級設定・自動機能・URB同期バッファのやさしい説明一覧")
                {
                    failures.Add("HelpReferenceWindow heading mismatch: " + hw.HeadingTextForTest);
                }
                int idxNoMmcss = hw.CardOrderKeysForTest.IndexOf("no-mmcss");
                int idxCrystal = hw.CardOrderKeysForTest.IndexOf("crystal-lock");
                if (idxNoMmcss < 0 || idxCrystal < 0 || idxNoMmcss + 1 != idxCrystal)
                {
                    failures.Add(string.Format(CultureInfo.InvariantCulture, "HelpReferenceWindow card order mismatch: no-mmcss={0}, crystal-lock={1}", idxNoMmcss, idxCrystal));
                }
                FrameworkElement hRoot = hw.RootContent; hw.Content = null;
                hRoot.Measure(new Size(780, 640)); hRoot.Arrange(new Rect(0, 0, 780, 640)); hRoot.UpdateLayout();

                if (dw.Visibility == Visibility.Visible || hw.Visibility == Visibility.Visible)
                {
                    failures.Add("Sub-window became visible during --self-test.");
                }
            }

            if (failures.Count == before)
            {
                Console.WriteLine("[PASS] WPF Light UI single-screen 15-item bilingual labels, 5 preset cards, harmonic/8192 buffer, guide panel, 2 sub-windows & 100%/125%/150% DPI zero-clipping/zero-overlap OK (0 windows shown)");
            }
        }

        private static void ReportProcessFootprint(List<string> failures)
        {
            using (Process cur = Process.GetCurrentProcess())
            {
                cur.Refresh();
                uint gdi = NativeMethods.GetGuiResources(cur.Handle, NativeMethods.GR_GDIOBJECTS);
                uint usr = NativeMethods.GetGuiResources(cur.Handle, NativeMethods.GR_USEROBJECTS);

                long exeBytes = 0;
                try
                {
                    string exePath = Assembly.GetExecutingAssembly().Location;
                    if (!string.IsNullOrEmpty(exePath) && File.Exists(exePath)) { exeBytes = new FileInfo(exePath).Length; }
                }
                catch (Exception) { }

                int threadCount = cur.Threads.Count;
                Console.WriteLine(string.Format(
                    CultureInfo.InvariantCulture,
                    "[METRIC] SelfTest Footprint | EXE={0:N0} B | WorkingSet={1:F2} MB | Private={2:F2} MB | Handles={3} | Threads={4} | GDI={5} | USER={6}",
                    exeBytes, cur.WorkingSet64 / 1048576.0, cur.PrivateMemorySize64 / 1048576.0, cur.HandleCount, threadCount, gdi, usr));
                if (threadCount > 12)
                {
                    failures.Add("SelfTest thread footprint regressed above 12 (Threads=" + threadCount.ToString(CultureInfo.InvariantCulture) + ").");
                }
            }
        }

        private static DriverStatusSnapshot BuildSyntheticNotConnectedSnapshot(string ctlExe)
        {
            DriverStatusSnapshot snap = new DriverStatusSnapshot();
            snap.CtlExePath = ctlExe;
            snap.Pnp.FoundPresent = false;
            snap.Pnp.BindingKind = DriverBindingKind.NotConnected;
            snap.Pnp.BindingLabel = "未接続";
            snap.ResolvedBindingKind = DriverBindingKind.NotConnected;
            snap.ResolvedBindingLabel = "未接続";
            snap.AsioBufferFrames = 0;
            snap.AsioBufferDisplay = "自動 (1024/2048/4096)";
            return snap;
        }

        private static DriverStatusSnapshot BuildSyntheticVendorOemSnapshot(string ctlExe)
        {
            DriverStatusSnapshot snap = new DriverStatusSnapshot();
            snap.CtlExePath = ctlExe;
            snap.Pnp.FoundPresent = true;
            snap.Pnp.Service = "xmosusbaudiost2023";
            snap.Pnp.BindingKind = DriverBindingKind.VendorOemDriver;
            snap.Pnp.BindingLabel = "メーカー / OEM ドライバ";
            snap.ResolvedBindingKind = DriverBindingKind.VendorOemDriver;
            snap.ResolvedBindingLabel = snap.Pnp.BindingLabel;
            snap.AsioBufferFrames = 0;
            snap.AsioBufferDisplay = "自動 (1024/2048/4096)";
            return snap;
        }

        private static DriverStatusSnapshot BuildSyntheticAsioOnlySnapshot(string ctlExe)
        {
            DriverStatusSnapshot snap = new DriverStatusSnapshot();
            snap.CtlExePath = ctlExe;
            snap.CustomDriverResponding = true;
            snap.Pnp.FoundPresent = true;
            snap.Pnp.Service = "nuddc_drv";
            snap.Pnp.EnableWasapiChild = 0;
            DriverService.ParseCapsOutput("Edition : ASIO-Only\n", snap);
            snap.StreamState = "IDLE";
            snap.StreamOwner = "NONE";
            snap.AsioBufferFrames = 0;
            snap.AsioBufferDisplay = "自動 (1024/2048/4096)";
            return snap;
        }

        internal static DriverStatusSnapshot BuildSyntheticHybridSnapshot(string ctlExe, string owner, bool ksAttached)
        {
            DriverStatusSnapshot snap = new DriverStatusSnapshot();
            snap.CtlExePath = ctlExe;
            snap.CustomDriverResponding = true;
            snap.Pnp.FoundPresent = true;
            snap.Pnp.Service = "nuddc_drv";
            snap.Pnp.DriverVersion = "1.2.9.0";
            snap.Pnp.DriverDate = "01-02-2027";
            snap.Pnp.InfPath = "oem23.inf";
            snap.PackagedDriverVersion = "1.2.9.0";
            snap.Pnp.EnableWasapiChild = 1;
            snap.Pnp.KsChildPresent = ksAttached;
            snap.Pnp.KsChildProblemCode = 0U;
            snap.Pnp.KsChildService = ksAttached ? "nuddc_ks" : string.Empty;

            string ksTag = ksAttached ? "CONNECTED" : "NOT ATTACHED";
            DriverService.ParseCapsOutput("Edition : Hybrid (ASIO + WASAPI | KS Child: " + ksTag + ")\nChainedMdls : SUPPORTED (100% Zero-Copy wrap)\n", snap);
            string dmaLine = string.Equals(owner, "WASAPI", StringComparison.OrdinalIgnoreCase)
                ? "  Contiguous DMA : 0xE6 (OutDmaBufContig|WasapiBufContig|Out<4GB|Wasapi<4GB|Fb<4GB|WasapiNo64kSplit)\n"
                : "  Contiguous DMA : 0x5B (ShmContig|OutDmaBufContig|Shm<4GB|Out<4GB|Fb<4GB)\n";
            DriverService.ParseStatsOutput(
                "  State : RUNNING | Owner: " + owner + " | Rate: 192000 Hz | Format: PCM_S32LE\n" +
                "  Zero-Copy URBs : 1024 | Copy Fallback: 0 (100.00% ZC)\n" +
                dmaLine +
                "  Ring Underrun : 0 | Dropped Pkts: 0 | BadStartFrame: 0\n" +
                "  Last USBD Stat : 0x00000000\n" +
                "  Last / Smooth : 24.00012 (5.0 ppm) | smooth 24.00005 (2.1 ppm)\n" +
                "  DPC Count : 1024\n" +
                "  DPC Time (us) : last=12 | avg=14.25 | max=38\n" +
                "  Effective Core : CPU #1 | Migrations: 0\n" +
                "Tuning (Gen #7):\n" +
                "  URB Length : req 16 ms -> eff 16 ms\n" +
                "  URB Queue : req 3 -> eff 3\n" +
                "  Zero-Copy DMA : 1 (Partial-MDL)\n" +
                "  FB URB Length : req auto -> eff 16 ms\n" +
                "  FB Phase Align : 1 (Explicit aligned)\n" +
                "  FB Filter Mode : ultra-pure (Q16.48 Hampel+2nd)\n" +
                "  Pacing Mode : ds (DeltaSigma1st)\n" +
                "  FB Capture : 4 valid packets\n" +
                "  FB IIR Shift k : req 6 -> eff 6\n" +
                "  Start Mode : explicit (margin 6 ms)\n" +
                "  Debug EP0 Poll : 0 ms (OFF - silent)\n" +
                "  Target ASIO CPU: auto (OS scheduler)\n" +
                "  ASIO SIMD Mode : sse2-nt\n" +
                "  ASIO Batch     : 1x\n" +
                "  Telemetry Mode : 0 (Silent)\n" +
                "  Rate Preroll   : 40 ms (rate-change only)\n" +
                "  Ext Flags      : 0x7507 (FbSparse=ON, ChainedMdl=ON, PpmCache=HIT, CrystalLock=LOCKED, Type2=ON)\n" +
                "  Clamped Flags : none\n", snap);
            DriverService.ParseDiagOutput("[OK] Edition: Hybrid\nOverall: HEALTHY (0 errors, 0 warnings)\n", snap);
            DriverService.ParseBufferOutput("Value : PreferredBufferFrames = 1024 frames (fixed override)\n", snap);
            return snap;
        }

        private static void VerifySmartAutoSetupPlanner(List<string> failures, string repoRoot)
        {
            int before = failures.Count;
            DriverSwitchPlan pHybrid = DriverService.DetermineSwitchPlan(DriverSwitchTarget.Hybrid);
            DriverSwitchPlan pDirect = DriverService.DetermineSwitchPlan(DriverSwitchTarget.AsioOnly);
            DriverSwitchPlan pUninst = DriverService.DetermineSwitchPlan(DriverSwitchTarget.UninstallRollback);
            if (pHybrid.ScriptFileName != "install_or_switch.ps1" || pHybrid.ExtraArgs != "-Edition Hybrid")
            {
                failures.Add("Public planner mismatch for Hybrid.");
            }
            if (pDirect.ScriptFileName != "install_or_switch.ps1" || pDirect.ExtraArgs != "-Edition Direct")
            {
                failures.Add("Public planner mismatch for Direct.");
            }
            if (pUninst.ScriptFileName != "uninstall.ps1")
            {
                failures.Add("Public planner mismatch for Uninstall.");
            }

            // Verify ResolveScriptPath finds uninstall.ps1 bundled in exeDir/installDir when repoRoot lacks scripts/
            string tempDir = System.IO.Path.Combine(System.IO.Path.GetTempPath(), "nuddc_selftest_uninst_" + Guid.NewGuid().ToString("N"));
            try
            {
                string fakeInstall = System.IO.Path.Combine(tempDir, "install");
                string fakeInstallScripts = System.IO.Path.Combine(fakeInstall, "scripts");
                string fakeMissingRepo = System.IO.Path.Combine(tempDir, "deleted_zip");
                Directory.CreateDirectory(fakeInstallScripts);
                string bundledUninstall = System.IO.Path.Combine(fakeInstallScripts, "uninstall.ps1");
                File.WriteAllText(bundledUninstall, "# dummy", Encoding.ASCII);

                string resolved = PathResolver.ResolveScriptPath(fakeMissingRepo, fakeInstall, fakeInstall, "uninstall.ps1");
                if (!string.Equals(resolved, bundledUninstall, StringComparison.OrdinalIgnoreCase))
                {
                    failures.Add("ResolveScriptPath failed to find bundled uninstall.ps1 (got '" + resolved + "').");
                }
            }
            finally
            {
                try { if (Directory.Exists(tempDir)) { Directory.Delete(tempDir, true); } } catch (Exception) { }
            }

            // Verify WorkArea clamping for 150%/175%/200% DPI 1080p screens
            double w150, h150, mw150, mh150;
            UiTheme.ComputeClampedWindowMetrics(new Rect(0, 0, 1280, 688), 1180, 780, 1040, 680, out w150, out h150, out mw150, out mh150);
            if (w150 > 1264.0 || h150 > 672.0 || mh150 > 672.0)
            {
                failures.Add("150% DPI WorkArea clamp failed.");
            }
            double w200, h200, mw200, mh200;
            UiTheme.ComputeClampedWindowMetrics(new Rect(0, 0, 960, 516), 1180, 780, 1040, 680, out w200, out h200, out mw200, out mh200);
            if (w200 > 944.0 || h200 > 500.0 || mw200 > 944.0 || mh200 > 500.0)
            {
                failures.Add("200% DPI WorkArea clamp failed.");
            }

            if (failures.Count == before) { Console.WriteLine("[PASS] Public driver switch planner, bundled uninstall & High-DPI clamp OK"); }
        }

        private static void VerifyFriendlyErrorFormatter(List<string> failures)
        {
            int before = failures.Count;

            string rawPsStack =
                "[FAIL] Hybrid KS child class is 'Unknown' (expected MEDIA): NUDDC_ENUM\\VID_20B1&PID_3066&KS\\0\r\n" +
                "Error    : Verification gate failed for Hybrid (1 issue(s)).\r\n" +
                "発生場所 C:\\repo\\scripts\\_nuddc_public_common.ps1:1429 文字:9\r\n" +
                "+         throw (\"Verification gate failed...\")\r\n" +
                "+         ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~\r\n";

            string m1 = DriverService.FormatFriendlySwitchError("Hybrid版へ切り替え", 1, rawPsStack, rawPsStack);
            if (m1.IndexOf("WASAPI", StringComparison.Ordinal) < 0 ||
                m1.IndexOf("診断・ログ", StringComparison.Ordinal) < 0 ||
                m1.IndexOf("発生場所", StringComparison.Ordinal) >= 0 ||
                m1.IndexOf("throw (", StringComparison.Ordinal) >= 0)
            {
                failures.Add("Friendly error formatter leaked stack trace or missed KS child guide: " + m1);
            }

            string m2 = DriverService.FormatFriendlySwitchError("Hybrid版へ切り替え", 1, "Windows Test Signing mode is NOT active", string.Empty);
            if (m2.IndexOf("テスト署名", StringComparison.Ordinal) < 0 || m2.IndexOf("診断・ログ", StringComparison.Ordinal) < 0)
            {
                failures.Add("Friendly error formatter missed Test Signing guide.");
            }

            string m3 = DriverService.FormatFriendlySwitchError("Direct版へ切り替え", 1, "WATERFALL NU-DDC (USB\\VID_20B1&PID_3066) is not connected. Connect NU-DDC, power it on, and retry.", string.Empty);
            if (m3.IndexOf("USB ケーブル", StringComparison.Ordinal) < 0)
            {
                failures.Add("Friendly error formatter missed Public Edition disconnected device guide: " + m3);
            }

            string mSig = DriverService.FormatFriendlySwitchError("Hybrid版へ切り替え", 1, "Signature validation failed for 'nuddc_drv.sys' (Status=NotTrusted).", string.Empty);
            if (mSig.IndexOf("署名", StringComparison.Ordinal) < 0)
            {
                failures.Add("Friendly error formatter missed Public Edition signature validation failure guide: " + mSig);
            }

            string mPkgDir = DriverService.FormatFriendlySwitchError("Hybrid版へ切り替え", 1, "Driver package directory for Edition 'Hybrid' not found under 'C:\\pkg'.", string.Empty);
            if (mPkgDir.IndexOf("ドライバファイルが見つかりませんでした", StringComparison.Ordinal) < 0)
            {
                failures.Add("Friendly error formatter missed Public Edition missing package dir guide: " + mPkgDir);
            }

            string mUninstFailed = DriverService.FormatFriendlySwitchError("アンインストール", 1, string.Empty, "[FAILED] Uninstall error: Access to registry path failed.");
            if (mUninstFailed.IndexOf("Uninstall error: Access to registry path failed.", StringComparison.Ordinal) < 0 ||
                mUninstFailed.IndexOf("終了コード", StringComparison.Ordinal) >= 0)
            {
                failures.Add("Friendly error formatter missed [FAILED] reason from uninstall.ps1: " + mUninstFailed);
            }

            string mSwitchBanner = DriverService.FormatFriendlySwitchError("Hybrid版へ切り替え", 1, string.Empty,
                "======================================================================\r\n" +
                " [FAILED] Install / Switch (Hybrid) failed!\r\n" +
                "======================================================================\r\n" +
                "Error: Driver bind verification failed for USB\\VID_20B1&PID_3066\\0\r\n");
            if (mSwitchBanner.IndexOf("Driver bind verification failed", StringComparison.Ordinal) < 0 ||
                mSwitchBanner.IndexOf("Install / Switch (Hybrid) failed!", StringComparison.Ordinal) >= 0)
            {
                failures.Add("Friendly error formatter picked generic [FAILED] banner over specific Error: line: " + mSwitchBanner);
            }

            string mCode10 = DriverService.FormatFriendlySwitchError("Hybrid版へ切り替え", 1, string.Empty,
                "Error: Device USB\\VID_20B1&PID_3066\\0 reported PnP ProblemCode=10 after bind (Code 52 = signature/testsigning issue).");
            if (mCode10.IndexOf("テスト署名", StringComparison.Ordinal) >= 0 ||
                mCode10.IndexOf("ProblemCode=10", StringComparison.Ordinal) < 0)
            {
                failures.Add("Friendly error formatter misclassified non-52 ProblemCode=10 as Test Signing: " + mCode10);
            }

            string mCode52 = DriverService.FormatFriendlySwitchError("Hybrid版へ切り替え", 1, string.Empty,
                "Error: Device USB\\VID_20B1&PID_3066\\0 reported PnP ProblemCode=52 after bind.");
            if (mCode52.IndexOf("テスト署名", StringComparison.Ordinal) < 0)
            {
                failures.Add("Friendly error formatter missed ProblemCode=52 Test Signing guidance: " + mCode52);
            }

            string m4 = DriverService.FormatFriendlySwitchError("Hybrid版へ切り替え", 1, "ERROR_ACCESS_DENIED: Access denied", string.Empty);
            if (m4.IndexOf("管理者権限", StringComparison.Ordinal) < 0)
            {
                failures.Add("Friendly error formatter missed Access Denied guide.");
            }

            string mSafety = DriverService.FormatFriendlySwitchError("Hybrid版へ切り替え", 1, "SAFETY BLOCK: Connected USB\\VID_20B1&PID_3066 device appears to be a non-NU-DDC product ('Topping D30').", string.Empty);
            if (mSafety.IndexOf("安全ブロック", StringComparison.Ordinal) < 0 ||
                mSafety.IndexOf("他社製", StringComparison.Ordinal) < 0)
            {
                failures.Add("Friendly error formatter missed SAFETY BLOCK Japanese guidance: " + mSafety);
            }

            string mCollision = DriverService.FormatFriendlySwitchError(
                "Hybrid版へ切り替え",
                1,
                "Same-INF bound collision release returned RebootRequired (3010) before staging Hybrid package (oem10.inf (nuddc_hybrid.inf)).",
                string.Empty);
            if (mCollision.IndexOf("再起動なしで切り替えできませんでした", StringComparison.Ordinal) < 0 ||
                mCollision.IndexOf("foobar2000", StringComparison.Ordinal) < 0 ||
                mCollision.IndexOf("Windows を再起動", StringComparison.Ordinal) < 0)
            {
                failures.Add("Friendly error formatter missed TA-T1-6 Same-INF RebootRequired guidance: " + mCollision);
            }

            string mCollisionNotCleared = DriverService.FormatFriendlySwitchError(
                "Hybrid版へ切り替え",
                1,
                "Same-INF bound collision could not be cleared before staging Hybrid package (oem11.inf (nuddc_ks.inf)). Close all audio apps or reboot Windows and retry.",
                string.Empty);
            if (mCollisionNotCleared.IndexOf("再起動なしで切り替えできませんでした", StringComparison.Ordinal) < 0 ||
                mCollisionNotCleared.IndexOf("foobar2000", StringComparison.Ordinal) < 0 ||
                mCollisionNotCleared.IndexOf("Windows を再起動", StringComparison.Ordinal) < 0)
            {
                failures.Add("Friendly error formatter missed TA-T1-6 non-3010 Same-INF could-not-be-cleared guidance: " + mCollisionNotCleared);
            }

            string mCollisionWarnThenCode52 = DriverService.FormatFriendlySwitchError(
                "Hybrid版へ切り替え",
                1,
                "Device USB\\VID_20B1&PID_3066\\0 reported PnP ProblemCode=52 after bind (Code 52 = signature/testsigning issue).",
                "WARNING: Same-INF bound collision detected but no bound custom parent OEM package found on USB\\VID_20B1&PID_3066; proceeding with phantom and unbound DriverStore cleanup.\r\n" +
                "Error: Device USB\\VID_20B1&PID_3066\\0 reported PnP ProblemCode=52 after bind (Code 52 = signature/testsigning issue).\r\n");
            if (mCollisionWarnThenCode52.IndexOf("テスト署名", StringComparison.Ordinal) < 0 ||
                mCollisionWarnThenCode52.IndexOf("再起動なしで切り替えできませんでした", StringComparison.Ordinal) >= 0)
            {
                failures.Add("Friendly error formatter let non-fatal Same-INF warning hijack ProblemCode=52 Test Signing guidance: " + mCollisionWarnThenCode52);
            }

            string rawUnknown = "発生場所 C:\\x.ps1:10\n+ throw 'boom'\n[FAIL] Custom unexpected reason 42\n+ CategoryInfo : NotSpecified";
            string m5 = DriverService.FormatFriendlySwitchError("ドライバ切替", 1, rawUnknown, rawUnknown);
            if (m5.IndexOf("Custom unexpected reason 42", StringComparison.Ordinal) < 0 ||
                m5.IndexOf("発生場所", StringComparison.Ordinal) >= 0 ||
                m5.IndexOf("CategoryInfo", StringComparison.Ordinal) >= 0)
            {
                failures.Add("Friendly error fallback failed to strip stack noise: " + m5);
            }

            if (failures.Count == before) { Console.WriteLine("[PASS] Friendly Japanese error formatter (Public scripts / [FAILED] / Code10 vs Code52 / SAFETY BLOCK / 0 stack leaks) OK"); }
        }

        private static void VerifyParsers(List<string> failures)
        {
            DriverStatusSnapshot s = BuildSyntheticHybridSnapshot("nuddc-ctl.exe", "ASIO", true);
            int before = failures.Count;
            if (s.ResolvedBindingKind != DriverBindingKind.EditionBHybrid || s.StreamState != "RUNNING" || s.SampleRateHz != 192000 ||
                s.ZeroCopyUrbs != 1024 || !s.ZeroCopyRateText.Contains("100.00% ZC") || !s.ContiguousDmaText.Contains("Shm<4GB") ||
                s.DmaBelow4GbText != "<4GB" ||
                s.DpcCount != 1024 || s.EffectiveCpuCore != "CPU #1" || s.DiagOverall != "HEALTHY (0 errors, 0 warnings)" ||
                !s.AsioBufferFrames.HasValue || s.AsioBufferFrames.Value != 1024 ||
                s.Tuning.Generation != 7 || s.Tuning.UrbMsEff != 16 || s.Tuning.QueueEff != 3 || s.Tuning.FbUrbReq != "auto" ||
                s.Tuning.FbUrbEff != 16 || s.Tuning.FbFilter != "ultra-pure" || s.Tuning.Pacing != "ds" ||
                s.Tuning.IirShiftKEff != 6 || s.Tuning.TargetAsioCpuArg != "auto" || s.Tuning.SimdMode != "sse2-nt" ||
                s.Tuning.BatchMultiplier != 1 ||
                s.Tuning.FbSparseReq != 1 || s.Tuning.ChainedMdlReq != 1 || s.Tuning.PpmCacheReq != 1 ||
                s.Tuning.RateChangePrerollMs != 40 || s.Tuning.FbSparseStatus != "ON" ||
                s.Tuning.ChainedMdlStatus != "ON" || s.Tuning.PpmCacheStatus != "HIT")
            {
                failures.Add("Zero-Regex parser check failed.");
            }
            if (DriverService.FormatSampleRateKhz(44100) != "44.1 kHz" ||
                DriverService.FormatSampleRateKhz(48000) != "48 kHz" ||
                DriverService.FormatSampleRateKhz(352800) != "352.8 kHz")
            {
                failures.Add("FormatSampleRateKhz check failed.");
            }
            DriverStatusSnapshot w = BuildSyntheticHybridSnapshot("nuddc-ctl.exe", "WASAPI", true);
            if (w.DmaBelow4GbText != "<4GB+No64k")
            {
                failures.Add("WASAPI No64kSplit DMA parser check failed: " + w.DmaBelow4GbText);
            }
            DriverStatusSnapshot asioReal52 = new DriverStatusSnapshot();
            DriverService.ParseStatsOutput(
                "  State : RUNNING | Owner: ASIO | Rate: 44100 Hz | Format: PCM_S32LE\n" +
                "  Zero-Copy URBs : 512 | Copy Fallback: 0 (100.00% ZC)\n" +
                "  Contiguous DMA : 0x52 (OutDmaBufContig|Out<4GB|Fb<4GB)\n", asioReal52);
            if (asioReal52.DmaBelow4GbText != "SHM 64b-SG / Pool<4GB")
            {
                failures.Add("Honest 0x52 ASIO ZC DMA display check failed: got '" + asioReal52.DmaBelow4GbText + "'");
            }
            DriverStatusSnapshot adv = new DriverStatusSnapshot();
            DriverService.ParseStatsOutput(
                "Tuning (Gen #9):\n" +
                "  URB Length     : req 16 ms -> eff 16 ms\n" +
                "  ASIO SIMD Mode : sse2-nt\n" +
                "  ASIO Batch     : 4x\n" +
                "  Rate Preroll   : 200 ms (rate-change only)\n" +
                "  Ext Flags      : 0x0A87 (FbSparse=FALLBACK, ChainedMdl=FALLBACK, PpmCache=ON)\n", adv);
            if (adv.Tuning.UrbMsReq != 16 || adv.Tuning.UrbMsEff != 16 || adv.Tuning.SimdMode != "sse2-nt" ||
                adv.Tuning.BatchMultiplier != 4 ||
                adv.Tuning.RateChangePrerollMs != 200 || adv.Tuning.FbSparseStatus != "FALLBACK" ||
                adv.Tuning.FbSparseActive || !adv.Tuning.FbSparseFallback ||
                adv.Tuning.ChainedMdlStatus != "FALLBACK" || adv.Tuning.ChainedMdlActive ||
                !adv.Tuning.ChainedMdlFallback || adv.Tuning.PpmCacheStatus != "ON")
            {
                failures.Add("Advanced Urb16 / sse2-nt / Batch4x / ExtFlags fallback parser check failed.");
            }
            DriverStatusSnapshot noSimdSnap = new DriverStatusSnapshot();
            DriverService.ParseStatsOutput(
                "Tuning (Gen #10):\n" +
                "  ASIO SIMD Mode : no-simd\n" +
                "  ASIO Batch     : 8x\n", noSimdSnap);
            if (noSimdSnap.Tuning.SimdMode != "no-simd" || noSimdSnap.Tuning.BatchMultiplier != 8 ||
                CustomPresetData.NormalizeSimdMode("no-simd") != "no-simd" ||
                CustomPresetData.NormalizeSimdMode("scalar") != "no-simd")
            {
                failures.Add("no-simd / Batch 8x parser check failed.");
            }
            DriverStatusSnapshot noSimdNtSnap = new DriverStatusSnapshot();
            DriverService.ParseStatsOutput("Tuning (Gen #11):\n  ASIO SIMD Mode : no-simd-nt\n  Ext Flags : 0x00C7\n", noSimdNtSnap);
            if (noSimdNtSnap.Tuning.SimdMode != "no-simd-nt" ||
                noSimdNtSnap.Tuning.BatchMultiplier != 8 ||
                CustomPresetData.NormalizeSimdMode("no-simd-nt") != "no-simd-nt" ||
                CustomPresetData.NormalizeSimdMode("movnti") != "no-simd-nt" ||
                CustomPresetData.NormalizeSimdMode("0-simd-nt") != "no-simd-nt" ||
                CustomPresetData.NormalizeSimdMode("4") != "no-simd-nt")
            {
                failures.Add("no-simd-nt / ExtFlags bit-fallback parser check failed (got simd='" + noSimdNtSnap.Tuning.SimdMode + "', batch=" + noSimdNtSnap.Tuning.BatchMultiplier + ").");
            }
            // Verify harmonic, harmonic-long, and mult-of-8 ASIO buffer parsing
            DriverStatusSnapshot harmSnap = new DriverStatusSnapshot();
            DriverService.ParseBufferOutput("Value : PreferredBufferFrames = harmonic (3528 / 3072 / 7056)\n", harmSnap);
            DriverStatusSnapshot harmLongSnap = new DriverStatusSnapshot();
            DriverService.ParseBufferOutput("Value : PreferredBufferFrames = harmonic-long (7056 / 6144)\n", harmLongSnap);
            DriverStatusSnapshot fixed3528Snap = new DriverStatusSnapshot();
            DriverService.ParseBufferOutput("Value : PreferredBufferFrames = 3528 frames (fixed override)\n", fixed3528Snap);
            if (!harmSnap.AsioBufferFrames.HasValue || harmSnap.AsioBufferFrames.Value != 1 ||
                !harmLongSnap.AsioBufferFrames.HasValue || harmLongSnap.AsioBufferFrames.Value != 2 ||
                harmLongSnap.AsioBufferDisplay != "自動 (URB同期・長: 7056/6144)" ||
                !fixed3528Snap.AsioBufferFrames.HasValue || fixed3528Snap.AsioBufferFrames.Value != 3528 ||
                fixed3528Snap.AsioBufferDisplay != "3528 サンプル (固定)" ||
                CustomPresetData.NormalizeBufferFrames("harmonic") != "harmonic" ||
                CustomPresetData.NormalizeBufferFrames("harmonic-long") != "harmonic-long" ||
                CustomPresetData.NormalizeBufferFrames("3528") != "3528" ||
                CustomPresetData.NormalizeBufferFrames("3072") != "3072" ||
                CustomPresetData.NormalizeBufferFrames("6144") != "6144" ||
                CustomPresetData.NormalizeBufferFrames("7056") != "7056" ||
                CustomPresetData.NormalizeBufferFrames("136") != "136" ||
                CustomPresetData.NormalizeBufferFrames("132") != "auto")
            {
                failures.Add("Harmonic / harmonic-long / mult-of-8 ASIO buffer display or normalizer failed.");
            }
            DriverStatusSnapshot reqOnly = new DriverStatusSnapshot();
            DriverService.ParseStatsOutput(
                "Tuning (Gen #10):\n" +
                "  Ext Flags      : 0x0007 (FbSparse=ON(req), ChainedMdl=ON(req), PpmCache=ON)\n", reqOnly);
            if (reqOnly.Tuning.ExtFlagsRaw != 0x0007 || reqOnly.Tuning.FbSparseReq != 1 || reqOnly.Tuning.FbSparseActive ||
                reqOnly.Tuning.FbSparseFallback || reqOnly.Tuning.FbSparseStatus != "ON(req)" ||
                reqOnly.Tuning.ChainedMdlReq != 1 || reqOnly.Tuning.ChainedMdlActive ||
                reqOnly.Tuning.ChainedMdlFallback || reqOnly.Tuning.ChainedMdlStatus != "ON(req)" ||
                reqOnly.Tuning.PpmCacheStatus != "ON")
            {
                failures.Add("ExtFlags requested-but-inactive (0x0007 -> ON(req)) parser check failed.");
            }
            DriverStatusSnapshot bad = new DriverStatusSnapshot();
            DriverService.ParseCapsOutput("Edition : ASIO-Only\n", bad);
            DriverService.ParseStatsOutput("  URB Length : req ??? -> eff ???\n  FB URB Length : req 0 -> eff 16 ms\n  Values : (no valid feedback yet)\n  Contiguous DMA : 0x0 (none (NonPagedPool fallback))\n", bad);
            DriverService.ParseTuneHeader("=== Applied Live Tuning (384000 Hz, Owner: ASIO) ===\n", bad);
            DriverService.ParseBufferOutput("PreferredBufferFrames = 0 (auto)\n", bad);
            if (bad.ResolvedBindingKind != DriverBindingKind.EditionAAsioOnly || !bad.AsioBufferFrames.HasValue || bad.AsioBufferFrames.Value != 0 ||
                bad.AsioBufferDisplay != "自動 (1024/2048/4096)" || bad.Tuning.FbUrbReq != "auto" ||
                bad.SampleRateHz != 384000 || bad.StreamOwner != "ASIO" ||
                bad.ContiguousDmaText != "none (NonPagedPool fallback) (0x0)")
            {
                failures.Add("Malformed/ASIO-Only/ContiguousDmaText parser check failed (Contig='" + bad.ContiguousDmaText + "').");
            }
            DriverStatusSnapshot presetHdr = new DriverStatusSnapshot();
            DriverService.ParseTuneHeader("=== Applied Preset: ultra-quiet (384000 Hz, Owner: ASIO) ===\n", presetHdr);
            if (presetHdr.SampleRateHz != 384000 || presetHdr.StreamOwner != "ASIO")
            {
                failures.Add("ParseTuneHeader failed on Applied Preset header (rate=" + presetHdr.SampleRateHz + ", owner='" + presetHdr.StreamOwner + "').");
            }
            DriverStatusSnapshot v19ParseA = new DriverStatusSnapshot();
            DriverService.ParseStatsOutput(
                "Tuning (Gen #12):\n" +
                "  ASIO Batch     : req 8x -> eff 2x (playback-only)\n", v19ParseA);
            DriverStatusSnapshot v19ParseB = new DriverStatusSnapshot();
            DriverService.ParseStatsOutput(
                "Tuning (Gen #13):\n" +
                "  ASIO Batch     : 4x (eff 2x)\n", v19ParseB);
            if (v19ParseA.Tuning.BatchMultiplier != 8 || v19ParseA.Tuning.BatchMultiplierEff != 2 ||
                v19ParseB.Tuning.BatchMultiplier != 4 || v19ParseB.Tuning.BatchMultiplierEff != 2)
            {
                failures.Add("Batch req/eff parser check failed.");
            }
            DriverStatusSnapshot v20Blk16Parse = new DriverStatusSnapshot();
            DriverService.ParseStatsOutput(
                "Tuning (Gen #14):\n" +
                "  Pacing Mode : blk16 (Infra-Pace Blk16)\n", v20Blk16Parse);
            DriverStatusSnapshot v20SimpleParse = new DriverStatusSnapshot();
            DriverService.ParseStatsOutput(
                "Tuning (Gen #15):\n" +
                "  Pacing Mode : simple (SimpleChunk)\n", v20SimpleParse);
            if (v20Blk16Parse.Tuning.Pacing != "blk16" || v20SimpleParse.Tuning.Pacing != "simple")
            {
                failures.Add("Pacing Mode blk16/simple parser check failed (got '" + v20Blk16Parse.Tuning.Pacing + "', '" + v20SimpleParse.Tuning.Pacing + "').");
            }
            s.NoMmcssDedicatedCore = true;
            DriverStatusSnapshot carried = new DriverStatusSnapshot();
            DriverService.CarryForwardLiveTickContext(s, carried);
            if (carried.PackagedDriverVersion != "1.2.9.0")
            {
                failures.Add("CarryForwardLiveTickContext failed to preserve PackagedDriverVersion (got '" + carried.PackagedDriverVersion + "').");
            }
            if (!carried.NoMmcssDedicatedCore)
            {
                failures.Add("CarryForwardLiveTickContext failed to preserve NoMmcssDedicatedCore=true across live tick.");
            }
            // Isolated HKCU strict REG_DWORD == 1 round-trip test for NoMmcssDedicatedCore
            string isoNoMmcssKey = @"Software\NuddcUnofficial\_SelfTest_NoMmcss_" + Guid.NewGuid().ToString("N");
            try
            {
                if (DriverService.ReadNoMmcssDedicatedCoreFromRegistry(isoNoMmcssKey))
                {
                    failures.Add("NoMmcssDedicatedCore absent key should read false.");
                }
                string regErr;
                if (!DriverService.WriteNoMmcssDedicatedCoreToRegistry(true, isoNoMmcssKey, out regErr) ||
                    !DriverService.ReadNoMmcssDedicatedCoreFromRegistry(isoNoMmcssKey))
                {
                    failures.Add("NoMmcssDedicatedCore round-trip true failed: " + regErr);
                }
                if (!DriverService.WriteNoMmcssDedicatedCoreToRegistry(false, isoNoMmcssKey, out regErr) ||
                    DriverService.ReadNoMmcssDedicatedCoreFromRegistry(isoNoMmcssKey))
                {
                    failures.Add("NoMmcssDedicatedCore round-trip false failed: " + regErr);
                }
                using (RegistryKey k = Registry.CurrentUser.CreateSubKey(isoNoMmcssKey))
                {
                    if (k != null)
                    {
                        k.SetValue("NoMmcssDedicatedCore", 2, RegistryValueKind.DWord);
                        if (DriverService.ReadNoMmcssDedicatedCoreFromRegistry(isoNoMmcssKey))
                        {
                            failures.Add("NoMmcssDedicatedCore DWORD=2 must read false.");
                        }
                        k.SetValue("NoMmcssDedicatedCore", "1", RegistryValueKind.String);
                        if (DriverService.ReadNoMmcssDedicatedCoreFromRegistry(isoNoMmcssKey))
                        {
                            failures.Add("NoMmcssDedicatedCore REG_SZ '1' must be rejected (read false).");
                        }
                        k.SetValue("NoMmcssDedicatedCore", 1L, RegistryValueKind.QWord);
                        if (DriverService.ReadNoMmcssDedicatedCoreFromRegistry(isoNoMmcssKey))
                        {
                            failures.Add("NoMmcssDedicatedCore REG_QWORD 1 must be rejected (read false).");
                        }
                    }
                }
            }
            finally
            {
                try { Registry.CurrentUser.DeleteSubKeyTree(isoNoMmcssKey, false); } catch (Exception) { }
            }
            if (!s.Tuning.CrystalLockedReal || !s.Tuning.Type2ActiveReal || s.Tuning.TelemLeaseActive)
            {
                failures.Add("ExtFlags bit 13/14/15 parsing mismatch.");
            }
            // Verify ExtractFirstErrorLine prioritizes [ERR]/[FAIL]/[FAILED] over preceding stdout banner lines
            string mixedErr = DriverService.ExtractFirstErrorLine("=== Applied Preset: ultra-quiet (48000 Hz, Owner: ASIO) ===\r\nTuning (Gen #2):\r\n[ERR] Failed to save HKCU buffer setting: access denied\r\n");
            if (mixedErr != "[ERR] Failed to save HKCU buffer setting: access denied")
            {
                failures.Add("ExtractFirstErrorLine failed to prioritize [ERR] line over stdout banner (got '" + mixedErr + "').");
            }
            // Verify TryGetKeyValue rejects prefix collisions (e.g. StateTransition vs State)
            DriverStatusSnapshot prefixTest = new DriverStatusSnapshot();
            DriverService.ParseStatsOutput("  StateTransition : BOGUS\n  State : RUNNING | Owner: ASIO | Rate: 48000 Hz\n", prefixTest);
            if (prefixTest.StreamState != "RUNNING" || prefixTest.StreamOwner != "ASIO" || prefixTest.SampleRateHz != 48000)
            {
                failures.Add("TryGetKeyValue prefix-collision guard failed (state='" + prefixTest.StreamState + "').");
            }
            // Verify ParseDiagOutput resets stale DiagOverall when Overall line is absent
            DriverStatusSnapshot staleDiag = new DriverStatusSnapshot();
            staleDiag.DiagOverall = "ERRORS (1 error, 0 warnings)";
            DriverService.ParseDiagOutput("[INFO] partial diagnostic output without overall line\n", staleDiag);
            if (!string.IsNullOrEmpty(staleDiag.DiagOverall))
            {
                failures.Add("ParseDiagOutput failed to clear stale DiagOverall (got '" + staleDiag.DiagOverall + "').");
            }
            // Verify ParseBufferOutput marks invalid/out-of-range frames as (範囲外)
            DriverStatusSnapshot badBufSnap = new DriverStatusSnapshot();
            DriverService.ParseBufferOutput("Value : PreferredBufferFrames = 132 frames (fixed override) [WARN: out of range or not a multiple of 8]\n", badBufSnap);
            if (badBufSnap.AsioBufferDisplay != "132 サンプル (範囲外)")
            {
                failures.Add("ParseBufferOutput failed to classify non-multiple-of-8 frame count as out-of-range (got '" + badBufSnap.AsioBufferDisplay + "').");
            }

            // [C1] Verify nuddc-ctl snapshot parser (healthy + diag ERRORS + malformed + Unknown command fallback)
            {
                string sampleSnapshot =
                    DriverService.SnapshotMarkerCaps + "\r\n" +
                    "Edition     : Hybrid (ASIO + WASAPI | KS Child: CONNECTED)\r\n" +
                    DriverService.SnapshotMarkerStats + "\r\n" +
                    "  State          : RUNNING | Owner: ASIO | Rate: 96000 Hz | Format: PCM_S32LE\r\n" +
                    "Tuning (Gen #7):\r\n" +
                    "  URB Length     : req 16 ms -> eff 16 ms\r\n" +
                    "  URB Queue      : req 3 -> eff 3\r\n" +
                    DriverService.SnapshotMarkerDiag + "\r\n" +
                    "[ERR]  Synthetic error line\r\n" +
                    "Overall: ERRORS (1 error, 0 warning)\r\n" +
                    DriverService.SnapshotMarkerEnd + "\r\n";
                DriverStatusSnapshot snapParsed = new DriverStatusSnapshot();
                if (!DriverService.ParseSnapshotOutput(sampleSnapshot, snapParsed) ||
                    snapParsed.ResolvedBindingKind != DriverBindingKind.EditionBHybrid ||
                    snapParsed.StreamState != "RUNNING" ||
                    snapParsed.SampleRateHz != 96000 ||
                    !snapParsed.Tuning.HasValues ||
                    !snapParsed.DiagOverall.StartsWith("ERRORS", StringComparison.Ordinal))
                {
                    failures.Add("ParseSnapshotOutput failed on valid snapshot with diag ERRORS.");
                }
                if (DriverService.ParseSnapshotOutput("incomplete output without markers", new DriverStatusSnapshot()))
                {
                    failures.Add("ParseSnapshotOutput must return false when snapshot markers are missing.");
                }
                CtlRunResult legacyUnknown = new CtlRunResult { ExitCode = 1, StdErr = "[ERR] Unknown command 'snapshot'. Run 'nuddc-ctl --help'." };
                CtlRunResult disconnectedErr = new CtlRunResult { ExitCode = 1, StdErr = "[ERR] WATERFALL NU-DDC is not connected." };
                CtlRunResult okSnap = new CtlRunResult { ExitCode = 0, StdOut = sampleSnapshot };
                if (!DriverService.ShouldFallbackFromSnapshotToLegacy(legacyUnknown) ||
                    DriverService.ShouldFallbackFromSnapshotToLegacy(disconnectedErr) ||
                    DriverService.ShouldFallbackFromSnapshotToLegacy(okSnap))
                {
                    failures.Add("ShouldFallbackFromSnapshotToLegacy contract mismatch.");
                }
            }

            // [C2] Verify zero-regex on-demand Sched=NO-MMCSS / MMCSS / idle extraction (stats, diag, snapshot) & DN_NEED_RESTART propagation
            {
                string parsedSched;
                if (!DriverService.TryExtractLiveAsioSchedulerFromLine("  ASIO Scheduler : live=NO-MMCSS | HKCU NoMmcssDedicatedCore=1 (opt-in ON)", out parsedSched) || parsedSched != "NO-MMCSS" ||
                    !DriverService.TryExtractLiveAsioSchedulerFromLine("  ASIO Scheduler : live=MMCSS | HKCU NoMmcssDedicatedCore=0 (OFF)", out parsedSched) || parsedSched != "MMCSS" ||
                    !DriverService.TryExtractLiveAsioSchedulerFromLine("  ASIO Scheduler : live=idle | HKCU NoMmcssDedicatedCore=1 (opt-in ON)", out parsedSched) || parsedSched != "idle" ||
                    !DriverService.TryExtractLiveAsioSchedulerFromLine("  ASIO Runtime   : CPU #4 (target #4, NO-MMCSS) | Buf=1024 fr | RingCap=32768 fr", out parsedSched) || parsedSched != "NO-MMCSS" ||
                    !DriverService.TryExtractLiveAsioSchedulerFromLine("  ASIO Runtime   : CPU #4 (target auto, MMCSS) | Buf=1024 fr | RingCap=32768 fr", out parsedSched) || parsedSched != "MMCSS" ||
                    !DriverService.TryExtractLiveAsioSchedulerFromLine("  ASIO Runtime   : idle (SHM unmapped; target auto)", out parsedSched) || parsedSched != "idle" ||
                    !DriverService.TryExtractLiveAsioSchedulerFromLine("[OK]   ASIO Runtime (IOCTL 0x808): ACTIVE_OWNER | Worker=CPU #4 (target #4) | Sched=NO-MMCSS | Buf=1024 fr.", out parsedSched) || parsedSched != "NO-MMCSS" ||
                    !DriverService.TryExtractLiveAsioSchedulerFromLine("[OK]   ASIO Runtime (IOCTL 0x808): SHM_MAPPED | Worker=pending (target auto) | Sched=MMCSS | Buf=1024 fr.", out parsedSched) || parsedSched != "MMCSS" ||
                    !DriverService.TryExtractLiveAsioSchedulerFromLine("[OK]   HKCU NoMmcssDedicatedCore=1 (opt-in ON) | Live ASIO Scheduler=NO-MMCSS.", out parsedSched) || parsedSched != "NO-MMCSS" ||
                    !DriverService.TryExtractLiveAsioSchedulerFromLine("[OK]   ASIO Runtime (IOCTL 0x808): idle (SHM unmapped; target auto).", out parsedSched) || parsedSched != "idle" ||
                    DriverService.TryExtractLiveAsioSchedulerFromLine("[OK]   No tuning parameters clamped.", out parsedSched))
                {
                    failures.Add("TryExtractLiveAsioSchedulerFromLine failed on one or more stats/diag lines (last='" + parsedSched + "').");
                }

                DriverStatusSnapshot schedSnap = new DriverStatusSnapshot();
                string schedSnapshotText =
                    DriverService.SnapshotMarkerCaps + "\n" +
                    "Edition     : Hybrid (ASIO + WASAPI | KS Child: CONNECTED)\n" +
                    DriverService.SnapshotMarkerStats + "\n" +
                    "  State          : RUNNING | Owner: ASIO | Rate: 96000 Hz | Format: PCM_S32LE\n" +
                    "  ASIO Runtime   : CPU #4 (target #4, NO-MMCSS) | Buf=1024 fr | RingCap=32768 fr | LowWater=1024 fr | Blocks=42\n" +
                    "  ASIO Scheduler : live=NO-MMCSS | HKCU NoMmcssDedicatedCore=1 (opt-in ON)\n" +
                    DriverService.SnapshotMarkerDiag + "\n" +
                    "[OK]   ASIO Runtime (IOCTL 0x808): ACTIVE_OWNER | Worker=CPU #4 (target #4) | Sched=NO-MMCSS | Buf=1024 fr | RingCap=32768 fr | LowWater=1024 fr.\n" +
                    "Overall: HEALTHY (0 errors, 0 warnings)\n" +
                    DriverService.SnapshotMarkerEnd + "\n";
                if (!DriverService.ParseSnapshotOutput(schedSnapshotText, schedSnap) ||
                    schedSnap.LiveAsioScheduler != "NO-MMCSS")
                {
                    failures.Add("ParseSnapshotOutput failed to extract LiveAsioScheduler=NO-MMCSS (got '" + schedSnap.LiveAsioScheduler + "').");
                }
                schedSnap.CustomDriverResponding = true;
                string techWithSched = DriverService.BuildTechnicalSummaryLine(schedSnap);
                if (techWithSched.IndexOf("Sched=NO-MMCSS", StringComparison.Ordinal) < 0)
                {
                    failures.Add("BuildTechnicalSummaryLine missing Sched=NO-MMCSS (got '" + techWithSched + "').");
                }
                schedSnap.LiveAsioScheduler = "idle";
                string techIdleSched = DriverService.BuildTechnicalSummaryLine(schedSnap);
                if (techIdleSched.IndexOf("Sched=", StringComparison.Ordinal) >= 0)
                {
                    failures.Add("BuildTechnicalSummaryLine should omit Sched= when idle (got '" + techIdleSched + "').");
                }

                // [2A/2B] Verify ParseTuneHeader clears stale LiveAsioScheduler when Owner != ASIO, and BuildTechnicalSummaryLine gates Sched= on ASIO RUNNING
                schedSnap.LiveAsioScheduler = "NO-MMCSS";
                schedSnap.StreamState = "READY";
                schedSnap.StreamOwner = "ASIO";
                if (DriverService.BuildTechnicalSummaryLine(schedSnap).IndexOf("Sched=", StringComparison.Ordinal) >= 0)
                {
                    failures.Add("BuildTechnicalSummaryLine must omit Sched= when ASIO is READY/stopped.");
                }
                schedSnap.StreamState = "RUNNING";
                schedSnap.StreamOwner = "WASAPI";
                if (DriverService.BuildTechnicalSummaryLine(schedSnap).IndexOf("Sched=", StringComparison.Ordinal) >= 0)
                {
                    failures.Add("BuildTechnicalSummaryLine must omit Sched= when WASAPI owns the stream.");
                }
                schedSnap.StreamOwner = "ASIO";
                schedSnap.LiveAsioScheduler = "NO-MMCSS";
                DriverService.ParseTuneHeader("=== Applied Live Tuning (48000 Hz, Owner: ASIO) ===\n", schedSnap);
                if (schedSnap.LiveAsioScheduler != "NO-MMCSS")
                {
                    failures.Add("ParseTuneHeader should preserve LiveAsioScheduler when Owner stays ASIO.");
                }
                DriverService.ParseTuneHeader("=== Applied Live Tuning (0 Hz, Owner: NONE) ===\n", schedSnap);
                if (!string.IsNullOrEmpty(schedSnap.LiveAsioScheduler) || schedSnap.StreamOwner != "NONE")
                {
                    failures.Add("ParseTuneHeader failed to clear stale LiveAsioScheduler on Owner: NONE (got '" + schedSnap.LiveAsioScheduler + "').");
                }
                schedSnap.LiveAsioScheduler = "NO-MMCSS";
                DriverService.ParseTuneHeader("=== Applied Preset: ultra-quiet (48000 Hz, Owner: WASAPI) ===\n", schedSnap);
                if (!string.IsNullOrEmpty(schedSnap.LiveAsioScheduler) || schedSnap.StreamOwner != "WASAPI")
                {
                    failures.Add("ParseTuneHeader failed to clear stale LiveAsioScheduler on Owner: WASAPI (got '" + schedSnap.LiveAsioScheduler + "').");
                }

                // [3C] ParseCapsOutput must preserve PnP [要再起動] / [Code X / 要再起動] suffix when present
                DriverStatusSnapshot capsRestartSnap = new DriverStatusSnapshot();
                capsRestartSnap.Pnp.FoundPresent = true;
                capsRestartSnap.Pnp.NeedRestart = true;
                DriverService.ParseCapsOutput("Edition     : Hybrid (ASIO + WASAPI | KS Child: CONNECTED)\n", capsRestartSnap);
                if (capsRestartSnap.ResolvedBindingLabel != "Hybrid版（ASIO + WASAPI） [要再起動]")
                {
                    failures.Add("ParseCapsOutput dropped [要再起動] suffix (got '" + capsRestartSnap.ResolvedBindingLabel + "').");
                }
                capsRestartSnap.Pnp.ProblemCode = 10U;
                DriverService.ParseCapsOutput("Edition     : ASIO-Only\n", capsRestartSnap);
                if (capsRestartSnap.ResolvedBindingLabel != "Direct版（WASAPIなし） [Code 10 / 要再起動]")
                {
                    failures.Add("ParseCapsOutput dropped [Code 10 / 要再起動] suffix (got '" + capsRestartSnap.ResolvedBindingLabel + "').");
                }

                // Verify DN_NEED_RESTART (0x100) and CM_PROB_NEED_RESTART (14) propagation in ApplyDevNodeStatus / ClassifyPnpSnapshot
                PnpDeviceSnapshot pnpRestartFlag = new PnpDeviceSnapshot { FoundPresent = true, Service = "nuddc_drv", EnableWasapiChild = 0 };
                DriverService.ApplyDevNodeStatus(pnpRestartFlag, NativeMethods.DN_NEED_RESTART, 0U);
                DriverService.ClassifyPnpSnapshot(pnpRestartFlag);
                if (!pnpRestartFlag.NeedRestart || pnpRestartFlag.ProblemCode != 0U ||
                    pnpRestartFlag.BindingLabel.IndexOf("[要再起動]", StringComparison.Ordinal) < 0)
                {
                    failures.Add("DN_NEED_RESTART propagation failed (NeedRestart=" + pnpRestartFlag.NeedRestart + ", Label='" + pnpRestartFlag.BindingLabel + "').");
                }

                PnpDeviceSnapshot pnpCode14 = new PnpDeviceSnapshot { FoundPresent = true, Service = "nuddc_drv", EnableWasapiChild = 1, KsChildPresent = true, KsChildService = "nuddc_ks" };
                DriverService.ApplyDevNodeStatus(pnpCode14, NativeMethods.DN_HAS_PROBLEM, NativeMethods.CM_PROB_NEED_RESTART);
                DriverService.ClassifyPnpSnapshot(pnpCode14);
                if (!pnpCode14.NeedRestart || pnpCode14.ProblemCode != NativeMethods.CM_PROB_NEED_RESTART ||
                    pnpCode14.BindingLabel.IndexOf("[要再起動]", StringComparison.Ordinal) < 0)
                {
                    failures.Add("CM_PROB_NEED_RESTART (14) propagation failed (NeedRestart=" + pnpCode14.NeedRestart + ", Label='" + pnpCode14.BindingLabel + "').");
                }

                PnpDeviceSnapshot pnpCode10AndRestart = new PnpDeviceSnapshot { FoundPresent = true, Service = "nuddc_drv", EnableWasapiChild = 0 };
                DriverService.ApplyDevNodeStatus(pnpCode10AndRestart, NativeMethods.DN_HAS_PROBLEM | NativeMethods.DN_NEED_RESTART, 10U);
                DriverService.ClassifyPnpSnapshot(pnpCode10AndRestart);
                if (!pnpCode10AndRestart.NeedRestart || pnpCode10AndRestart.ProblemCode != 10U ||
                    pnpCode10AndRestart.BindingLabel.IndexOf("Code 10", StringComparison.Ordinal) < 0 ||
                    pnpCode10AndRestart.BindingLabel.IndexOf("要再起動", StringComparison.Ordinal) < 0)
                {
                    failures.Add("Combined Code 10 + DN_NEED_RESTART label mismatch: '" + pnpCode10AndRestart.BindingLabel + "'.");
                }
            }

            // [Part A / C3 / C7b] Strict REG_DWORD ReadPreferredBufferFromRegistry + direct HKCU WritePreferredBufferToRegistry + single-open ReadUserRegistrySettings
            {
                string isoPrefBufKey = @"Software\NuddcUnofficial\_SelfTest_PrefBuf_" + Guid.NewGuid().ToString("N");
                try
                {
                    DriverStatusSnapshot regSnap = new DriverStatusSnapshot();
                    DriverService.ReadPreferredBufferFromRegistry(regSnap, isoPrefBufKey);
                    if (regSnap.AsioBufferFrames != 0)
                    {
                        failures.Add("Absent PreferredBufferFrames must default to 0 (auto).");
                    }
                    int writtenFrames;
                    string bufErr;
                    string[] validInputs = new string[] { "auto", "harmonic", "harmonic-long", "64", "512", "3528", "8192" };
                    int[] expectedFrames = new int[] { 0, 1, 2, 64, 512, 3528, 8192 };
                    for (int vi = 0; vi < validInputs.Length; vi++)
                    {
                        if (!DriverService.WritePreferredBufferToRegistry(validInputs[vi], isoPrefBufKey, out writtenFrames, out bufErr) ||
                            writtenFrames != expectedFrames[vi])
                        {
                            failures.Add("WritePreferredBufferToRegistry failed for '" + validInputs[vi] + "': " + bufErr);
                        }
                        DriverService.ReadPreferredBufferFromRegistry(regSnap, isoPrefBufKey);
                        if (regSnap.AsioBufferFrames != expectedFrames[vi])
                        {
                            failures.Add("ReadPreferredBufferFromRegistry round-trip mismatch for '" + validInputs[vi] + "'.");
                        }
                    }
                    string[] invalidInputs = new string[] { "", "3", "63", "65", "100", "8200", "-8", "bogus" };
                    for (int ii = 0; ii < invalidInputs.Length; ii++)
                    {
                        if (DriverService.WritePreferredBufferToRegistry(invalidInputs[ii], isoPrefBufKey, out writtenFrames, out bufErr))
                        {
                            failures.Add("WritePreferredBufferToRegistry must reject invalid input '" + invalidInputs[ii] + "'.");
                        }
                    }
                    // Strict RegistryValueKind.DWord check: REG_SZ & REG_QWORD MUST NOT be accepted as fixed buffer sizes
                    using (RegistryKey k = Registry.CurrentUser.CreateSubKey(isoPrefBufKey))
                    {
                        if (k != null)
                        {
                            k.SetValue("PreferredBufferFrames", "1024", RegistryValueKind.String);
                            DriverService.ReadPreferredBufferFromRegistry(regSnap, isoPrefBufKey);
                            if (regSnap.AsioBufferFrames != 0)
                            {
                                failures.Add("ReadPreferredBufferFromRegistry must reject REG_SZ '1024' (got " + regSnap.AsioBufferFrames + ").");
                            }
                            k.SetValue("PreferredBufferFrames", 1024L, RegistryValueKind.QWord);
                            DriverService.ReadPreferredBufferFromRegistry(regSnap, isoPrefBufKey);
                            if (regSnap.AsioBufferFrames != 0)
                            {
                                failures.Add("ReadPreferredBufferFromRegistry must reject REG_QWORD 1024 (got " + regSnap.AsioBufferFrames + ").");
                            }
                            // Single-open ReadUserRegistrySettings reads both DWORDs cleanly
                            k.SetValue("PreferredBufferFrames", 3528, RegistryValueKind.DWord);
                            k.SetValue("NoMmcssDedicatedCore", 1, RegistryValueKind.DWord);
                            DriverStatusSnapshot combinedSnap = new DriverStatusSnapshot();
                            DriverService.ReadUserRegistrySettings(combinedSnap, isoPrefBufKey);
                            if (combinedSnap.AsioBufferFrames != 3528 || !combinedSnap.NoMmcssDedicatedCore)
                            {
                                failures.Add("ReadUserRegistrySettings single-open read mismatch.");
                            }
                        }
                    }
                }
                finally
                {
                    try { Registry.CurrentUser.DeleteSubKeyTree(isoPrefBufKey, false); } catch (Exception) { }
                }
            }
            if (failures.Count == before) { Console.WriteLine("[PASS] Zero-Regex output parsers (caps/stats/diag/snapshot/buffer/strict-DWORD/HKCU-write) OK"); }
        }

        private static void VerifyElevatedScriptWrapper(List<string> failures)
        {
            int before = failures.Count;
            string cmdSwitch = DriverService.BuildElevatedWrapperCommand(@"C:\Downloads\[Audio] NU-DDC (1)\scripts\install_or_switch.ps1", "-Edition Hybrid", @"C:\t\log.txt", @"C:\t\err.txt");
            string cmdUninst = DriverService.BuildElevatedWrapperCommand(@"C:\Program Files\NUDDC_Unofficial\scripts\uninstall.ps1", string.Empty, @"C:\t\log.txt", @"C:\t\err.txt");
            if (!cmdSwitch.Contains("-Edition Hybrid") ||
                !cmdSwitch.Contains("Test-Path -LiteralPath $s") ||
                cmdSwitch.Contains("Get-Command") ||
                !cmdSwitch.Contains("NoPause=$true") ||
                !cmdSwitch.Contains("LogPath=$lg") ||
                !cmdUninst.Contains("$LASTEXITCODE -eq 3010"))
            {
                failures.Add("Elevated wrapper command check failed: " + cmdSwitch);
            }
            ElevatedScriptResult r1 = new ElevatedScriptResult(); r1.ExitCode = 1223;
            ElevatedScriptResult r2 = new ElevatedScriptResult(); r2.ExitCode = 3010;
            ElevatedScriptResult r3 = new ElevatedScriptResult(); r3.ExitCode = 0;
            // Clean exit-0 with warning log mentioning "RebootRequired (3010)" / "Reboot Windows" MUST NOT trigger IsRebootRequired!
            ElevatedScriptResult r4 = new ElevatedScriptResult();
            r4.ExitCode = 0;
            r4.CapturedLog = "WARNING: Audio app running. Stop playback before switching to avoid RebootRequired (3010) or DLL file locks. Reboot Windows if needed.";
            if (!r1.IsUserCancelled || !r2.IsRebootRequired || r2.IsSuccess || !r3.IsSuccess || r3.IsRebootRequired || r4.IsRebootRequired || !r4.IsSuccess)
            {
                failures.Add("ElevatedScriptResult classification failed.");
            }

            // Verify single-setting tweak after compat auto-appends --telem 0 unless legacy live monitor is active
            if (MainWindow.BuildSingleTuneCtlArgs("--zerocopy", "1", 1, false, false, false) != "tune --zerocopy 1 --telem 0" ||
                MainWindow.BuildSingleTuneCtlArgs("--simd", "sse2", 1, false, true, true) != "tune --simd sse2 --telem 0" ||
                MainWindow.BuildSingleTuneCtlArgs("--simd", "sse2", 1, true, false, true) != "tune --simd sse2" ||
                MainWindow.BuildSingleTuneCtlArgs("--simd", "sse2", 0, false, false, false) != "tune --simd sse2")
            {
                failures.Add("BuildSingleTuneCtlArgs telemetry auto-clear mismatch.");
            }

            string psPath = DriverService.ResolvePowerShellExePath();
            if (string.IsNullOrEmpty(psPath) || !psPath.EndsWith("powershell.exe", StringComparison.OrdinalIgnoreCase))
            {
                failures.Add("ResolvePowerShellExePath returned unexpected value: " + psPath);
            }

            if (failures.Count == before) { Console.WriteLine("[PASS] Elevated script wrapper (wildcard-safe/-NoPause/-LogPath/3010/1223/psExe) & auto-telem-clear OK"); }
        }

        private static void VerifyModalReentrancyAndLifecycleGuards(List<string> failures, string repoRoot, string ctlExe)
        {
            int before = failures.Count;
            string isolatedKey = @"Software\NuddcUnofficial\_SelfTest_Guards_" + Guid.NewGuid().ToString("N");
            MainWindow mw = new MainWindow(repoRoot, 0U, true, isolatedKey);
            DiagnosticsWindow dw = new DiagnosticsWindow(mw);
            try
            {
                mw.AttachSubWindowsForTest(dw);
                DriverStatusSnapshot snap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                snap.AsioBufferFrames = 8192;
                snap.AsioBufferDisplay = "8192 サンプル (固定)";
                mw.ApplyStatusToUi(snap);

                // Verify 8192 ASIO buffer option & normalization + header version badge
                if (CustomPresetData.NormalizeBufferFrames("8192") != "8192" ||
                    CustomPresetData.NormalizeBufferFrames("8256") != "auto" ||
                    mw.SelectedAsioBufferComboValue != "8192")
                {
                    failures.Add("8192 ASIO buffer normalization or combo selection failed (got '" + mw.SelectedAsioBufferComboValue + "').");
                }
                if (DriverService.ParseInfDriverVersion("[Version]\r\nDriverVersion = 01/02/2027,9.9.9.9\r\nDriverVer = 01/02/2027,1.2.9.0 ; comment\r\n") != "1.2.9.0" ||
                    DriverService.ParseInfDriverVersion("[Version]\r\nDriverVersion = 01/02/2027,9.9.9.9\r\n") != string.Empty ||
                    !DriverService.IsNewerDriverVersion("1.2.8.0", "1.2.9.0") ||
                    DriverService.IsNewerDriverVersion("1.2.9.0", "1.2.9.0") ||
                    DriverService.IsNewerDriverVersion("1.2.10.0", "1.2.9.0") ||
                    DriverService.IsNewerDriverVersion("1.2.9", "1.2.9.0") ||
                    DriverService.IsNewerDriverVersion("1.10.0.0", "1.2.9.0") ||
                    !DriverService.IsNewerDriverVersion("1.2.9.0", "1.10.0.0") ||
                    mw.CurrentHeaderVersionText != "v1.2.9.0")
                {
                    failures.Add("Header version badge / ParseInfDriverVersion / IsNewerDriverVersion check failed (got '" + mw.CurrentHeaderVersionText + "').");
                }
                snap.Pnp.DriverVersion = "1.2.8.0";
                mw.ApplyStatusToUi(snap);
                if (mw.CurrentHeaderVersionText != "v1.2.8.0 (最新 v1.2.9.0)")
                {
                    failures.Add("Header version badge update-available check failed (got '" + mw.CurrentHeaderVersionText + "').");
                }
                snap.Pnp.DriverVersion = "1.2.10.0";
                mw.ApplyStatusToUi(snap);
                if (mw.CurrentHeaderVersionText != "v1.2.10.0")
                {
                    failures.Add("Header version badge newer-live-than-pkg check failed (got '" + mw.CurrentHeaderVersionText + "').");
                }
                snap.Pnp.DriverVersion = "1.2.9.0";
                mw.ApplyStatusToUi(snap);

                // Verify quiet-mode DiagnosticsWindow snapshot strip (zero timers, shows SHM 64b-SG / Pool<4GB)
                DriverStatusSnapshot quietSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                quietSnap.DmaBelow4GbText = "SHM 64b-SG / Pool<4GB";
                mw.ApplyStatusToUi(quietSnap);
                if (mw.IsLiveMonitoringActive ||
                    dw.LiveStripText.IndexOf("静粛スナップショット", StringComparison.Ordinal) < 0 ||
                    dw.LiveStripText.IndexOf("SHM 64b-SG / Pool<4GB", StringComparison.Ordinal) < 0)
                {
                    failures.Add("Quiet-mode DiagnosticsWindow strip check failed (got '" + dw.LiveStripText + "').");
                }
                mw.ApplyStatusToUi(snap);

                // Verify PathResolver.FindCtlExe and ReadPackagedDriverVersion prefer repo drivers\hybrid over Program Files
                string tempCtlRoot = System.IO.Path.Combine(System.IO.Path.GetTempPath(), "nuddc_ctl_prec_" + Guid.NewGuid().ToString("N"));
                try
                {
                    string fakeHybridCtl = System.IO.Path.Combine(tempCtlRoot, "drivers", "hybrid", "nuddc-ctl.exe");
                    string fakeHybridInf = System.IO.Path.Combine(tempCtlRoot, "drivers", "hybrid", "nuddc_hybrid.inf");
                    Directory.CreateDirectory(System.IO.Path.GetDirectoryName(fakeHybridCtl));
                    File.WriteAllText(fakeHybridCtl, "dummy", Encoding.ASCII);
                    File.WriteAllText(fakeHybridInf, "[Version]\r\nDriverVer = 01/02/2027,1.2.9.0\r\n", Encoding.ASCII);
                    string resolvedCtl = PathResolver.FindCtlExe(tempCtlRoot);
                    if (!string.Equals(resolvedCtl, fakeHybridCtl, StringComparison.OrdinalIgnoreCase))
                    {
                        failures.Add("PathResolver.FindCtlExe did not prefer repo drivers\\hybrid over Program Files (got '" + resolvedCtl + "').");
                    }
                    string pkgVer = DriverService.ReadPackagedDriverVersion(tempCtlRoot);
                    if (pkgVer != "1.2.9.0")
                    {
                        failures.Add("DriverService.ReadPackagedDriverVersion failed on drivers\\hybrid\\nuddc_hybrid.inf (got '" + pkgVer + "').");
                    }
                }
                finally
                {
                    try { if (Directory.Exists(tempCtlRoot)) { Directory.Delete(tempCtlRoot, true); } } catch (Exception) { }
                }

                // 1. MainWindow StartDriverSwitch & post-MessageBox re-entrancy guards
                if (!mw.CanStartDriverSwitch() || !mw.CanExecuteDriverSwitchAfterConfirm() || !mw.CardDriverHybrid.IsEnabled)
                {
                    failures.Add("Idle MainWindow should allow driver switch.");
                }

                mw.SetDialogGuardStateForTest(true, false, false);
                if (mw.CanStartDriverSwitch() || mw.CardDriverHybrid.IsEnabled)
                {
                    failures.Add("_switchConfirmOpen must block re-entrant driver switch and disable driver cards.");
                }
                mw.SetDialogGuardStateForTest(false, false, false);

                // 2. ToggleLiveMonitorFromDiag race when _diagWindow is closed/closing while tune --telem 1 is in flight
                mw.AttachSubWindowsForTest(null);
                bool restoreCalled = false;
                CtlRunResult okTelem = new CtlRunResult();
                okTelem.ExitCode = 0;
                mw.CompleteLiveMonitorStart(dw, okTelem, delegate { restoreCalled = true; });
                if (mw.IsLiveMonitoringActive || !restoreCalled)
                {
                    failures.Add("Closing DiagnosticsWindow during tune --telem 1 must NOT start _liveTimer and MUST trigger telemetry restore.");
                }

                // Also test replaced & closing DiagnosticsWindow instances
                DiagnosticsWindow dw2 = new DiagnosticsWindow(mw);
                mw.AttachSubWindowsForTest(dw2);
                if (!mw.ShouldAbortLiveMonitorStart(dw) || mw.ShouldAbortLiveMonitorStart(dw2))
                {
                    failures.Add("Replaced DiagnosticsWindow instance check mismatch.");
                }
                DiagnosticsWindow dwClosing = new DiagnosticsWindow(mw);
                dwClosing.MarkClosingForTest();
                mw.AttachSubWindowsForTest(dwClosing);
                if (!mw.ShouldAbortLiveMonitorStart(dwClosing))
                {
                    failures.Add("DiagnosticsWindow.IsClosing must abort live monitor start.");
                }
                mw.AttachSubWindowsForTest(dw2);

                // 2b. StopLiveMonitoring re-entrancy & deferred stop during IsBusy + failure cleanup
                int stopRunnerCalls = 0;
                Action<bool> capturedFinishStop = null;
                mw.StopTelemetryRunnerForTest = delegate(Action<bool> finishCb)
                {
                    stopRunnerCalls++;
                    capturedFinishStop = finishCb;
                };
                try
                {
                    // (a) Closing DiagnosticsWindow while StartDriverSwitch's StopLiveMonitoring is in flight MUST NOT spawn #2 or drop switch
                    mw.SetTelemetryEnabledByUserForTest(true);
                    mw.SetDialogGuardStateForTest(false, false, true);
                    bool switchAllowedOnComplete = false;
                    mw.StopLiveMonitoring(true, delegate { switchAllowedOnComplete = mw.CanExecuteDriverSwitchAfterConfirm(); });
                    if (!mw.IsStopLiveMonitorInFlight || mw.BusyCount != 1 || stopRunnerCalls != 1)
                    {
                        failures.Add("Initial StopLiveMonitoring state invalid (inFlight=" + mw.IsStopLiveMonitorInFlight + ", busy=" + mw.BusyCount + ", calls=" + stopRunnerCalls + ").");
                    }
                    mw.OnDiagnosticsWindowClosing();
                    if (mw.BusyCount != 1 || stopRunnerCalls != 1)
                    {
                        failures.Add("Re-entrant OnDiagnosticsWindowClosing spawned duplicate stop or inflated BusyCount (busy=" + mw.BusyCount + ", calls=" + stopRunnerCalls + ").");
                    }
                    if (capturedFinishStop != null) { capturedFinishStop(true); }
                    if (mw.IsStopLiveMonitorInFlight || mw.BusyCount != 0 || mw.IsTelemetryEnabledByUser || !switchAllowedOnComplete)
                    {
                        failures.Add("Confirmed driver switch continuation dropped or state leaked (busy=" + mw.BusyCount + ", telem=" + mw.IsTelemetryEnabledByUser + ", switchOk=" + switchAllowedOnComplete + ").");
                    }

                    // (b) Closing DiagnosticsWindow while IsBusy (e.g. tune/preset in flight) MUST defer tune --telem 0 until BusyCount==0
                    stopRunnerCalls = 0;
                    capturedFinishStop = null;
                    mw.SetTelemetryEnabledByUserForTest(true);
                    mw.SetDialogGuardStateForTest(false, false, true);
                    mw.SetBusy(true);
                    mw.OnDiagnosticsWindowClosing();
                    if (mw.IsLiveMonitoringActive || mw.BusyCount != 1 || stopRunnerCalls != 0 || !mw.IsPendingTelemetryStopAfterBusy)
                    {
                        failures.Add("Deferred stop during IsBusy failed (live=" + mw.IsLiveMonitoringActive + ", busy=" + mw.BusyCount + ", calls=" + stopRunnerCalls + ", pending=" + mw.IsPendingTelemetryStopAfterBusy + ").");
                    }
                    mw.SetBusy(false);
                    if (stopRunnerCalls != 1 || !mw.IsStopLiveMonitorInFlight || mw.BusyCount != 1 || mw.IsPendingTelemetryStopAfterBusy)
                    {
                        failures.Add("Deferred stop did not drain cleanly when BusyCount reached 0 (calls=" + stopRunnerCalls + ", inFlight=" + mw.IsStopLiveMonitorInFlight + ", busy=" + mw.BusyCount + ").");
                    }
                    // Simulate failure on device disconnect -> MUST still clear _telemetryEnabledByUser
                    if (capturedFinishStop != null) { capturedFinishStop(false); }
                    if (mw.BusyCount != 0 || mw.IsStopLiveMonitorInFlight || mw.IsTelemetryEnabledByUser)
                    {
                        failures.Add("Failed StopLiveMonitoring left BusyCount or _telemetryEnabledByUser stuck.");
                    }

                    // (c) M-8: Legacy pre-0x807 HandleLivePollFailure restores tune --telem 0 asynchronously on both
                    //     transient timeout (ok=true) and disconnect (ok=false), preserves "自動停止" readout,
                    //     guards _closing cleanly (R1), and leaves modern TelemetryLease at 0 process spawns.
                    stopRunnerCalls = 0;
                    capturedFinishStop = null;
                    snap.Tuning.TelemetryMode = 1;
                    mw.SetTelemetryEnabledByUserForTest(true);
                    mw.SetDialogGuardStateForTest(false, false, true);
                    mw.HandleLivePollFailure("transient poll timeout");
                    if (mw.IsLiveMonitoringActive || stopRunnerCalls != 1 || !mw.IsStopLiveMonitorInFlight ||
                        mw.BusyCount != 1 || mw.CurrentLiveMonitorReadout.IndexOf("自動停止", StringComparison.Ordinal) < 0)
                    {
                        failures.Add("M-8: Legacy HandleLivePollFailure did not launch async tune --telem 0 cleanly (calls=" +
                                     stopRunnerCalls + ", inFlight=" + mw.IsStopLiveMonitorInFlight + ", busy=" + mw.BusyCount + ").");
                    }
                    if (capturedFinishStop != null) { capturedFinishStop(true); }
                    if (mw.IsLiveMonitoringActive || mw.IsStopLiveMonitorInFlight || mw.IsTelemetryEnabledByUser ||
                        mw.BusyCount != 0 || snap.Tuning.TelemetryMode != 0 ||
                        mw.CurrentLiveMonitorReadout.IndexOf("自動停止", StringComparison.Ordinal) < 0)
                    {
                        failures.Add("M-8: Legacy HandleLivePollFailure transient-timeout completion leaked state or lost 自動停止 readout.");
                    }

                    // (c2) Legacy pre-0x807 genuine disconnect (capturedFinishStop(false))
                    stopRunnerCalls = 0;
                    capturedFinishStop = null;
                    mw.SetTelemetryEnabledByUserForTest(true);
                    mw.SetDialogGuardStateForTest(false, false, true);
                    mw.HandleLivePollFailure("device disconnected");
                    if (stopRunnerCalls != 1 || !mw.IsStopLiveMonitorInFlight)
                    {
                        failures.Add("M-8: Legacy HandleLivePollFailure disconnect did not invoke StopTelemetryRunnerForTest.");
                    }
                    if (capturedFinishStop != null) { capturedFinishStop(false); }
                    if (mw.IsLiveMonitoringActive || mw.IsStopLiveMonitorInFlight || mw.IsTelemetryEnabledByUser ||
                        mw.BusyCount != 0 || mw.CurrentLiveMonitorReadout.IndexOf("自動停止", StringComparison.Ordinal) < 0)
                    {
                        failures.Add("M-8: Legacy HandleLivePollFailure disconnect completion leaked state or lost 自動停止 readout.");
                    }

                    // (c3) M-8 R1: Close-safe continuation guard when _closing becomes true before finishStop completes
                    stopRunnerCalls = 0;
                    capturedFinishStop = null;
                    mw.SetTelemetryEnabledByUserForTest(true);
                    mw.SetDialogGuardStateForTest(false, false, true);
                    mw.HandleLivePollFailure("closing race timeout");
                    mw.SetDialogGuardStateForTest(false, true, false);
                    if (capturedFinishStop != null) { capturedFinishStop(true); }
                    mw.SetDialogGuardStateForTest(false, false, false);
                    if (mw.IsStopLiveMonitorInFlight || mw.IsTelemetryEnabledByUser || mw.BusyCount != 0)
                    {
                        failures.Add("M-8 R1: Closing-race completion leaked state (inFlight=" + mw.IsStopLiveMonitorInFlight + ", busy=" + mw.BusyCount + ").");
                    }

                    // (d) TelemetryLease: acquires without mutating TelemetryMode=1, releases cleanly on stop & poll failure (0 ctl spawns), and rejects Acquire after Dispose
                    int leaseReleaseCalls = 0;
                    mw.AcquireTelemetryLeaseForTest = delegate
                    {
                        TelemetryLeaseAcquireResult lr = new TelemetryLeaseAcquireResult();
                        lr.Status = TelemetryLeaseAcquireStatus.Acquired;
                        return lr;
                    };
                    mw.ReleaseTelemetryLeaseForTest = delegate { leaseReleaseCalls++; };
                    mw.AttachSubWindowsForTest(dw2);
                    mw.ToggleLiveMonitorFromDiag();
                    if (!mw.IsLiveMonitoringActive || !mw.IsTelemetryLeaseActive || mw.IsTelemetryEnabledByUser)
                    {
                        failures.Add("TelemetryLease live monitor start state mismatch.");
                    }
                    bool leaseContFired = false;
                    mw.StopLiveMonitoring(true, delegate { leaseContFired = true; });
                    if (mw.IsLiveMonitoringActive || mw.IsTelemetryLeaseActive || leaseReleaseCalls != 1 || !leaseContFired)
                    {
                        failures.Add("TelemetryLease StopLiveMonitoring did not release lease immediately.");
                    }
                    // Modern TelemetryLease HandleLivePollFailure: releases lease with 0 StopTelemetryRunnerForTest calls
                    stopRunnerCalls = 0;
                    mw.ToggleLiveMonitorFromDiag();
                    mw.SetDialogGuardStateForTest(false, false, true);
                    mw.HandleLivePollFailure("modern lease poll timeout");
                    if (mw.IsLiveMonitoringActive || mw.IsTelemetryLeaseActive || leaseReleaseCalls != 2 ||
                        stopRunnerCalls != 0 || mw.BusyCount != 0 ||
                        mw.CurrentLiveMonitorReadout.IndexOf("自動停止", StringComparison.Ordinal) < 0)
                    {
                        failures.Add("M-8: Modern TelemetryLease HandleLivePollFailure unexpectedly spawned ctl or leaked lease (rel=" +
                                     leaseReleaseCalls + ", ctlCalls=" + stopRunnerCalls + ").");
                    }
                    using (TelemetryLeaseHandle disposedLease = new TelemetryLeaseHandle())
                    {
                        disposedLease.Dispose();
                        TelemetryLeaseAcquireResult afterDispose = disposedLease.Acquire();
                        if (afterDispose == null || afterDispose.Status != TelemetryLeaseAcquireStatus.Failed)
                        {
                            failures.Add("Disposed TelemetryLeaseHandle should refuse subsequent Acquire().");
                        }
                    }

                    // (e) PnP ProblemCode != 0 on custom edition must display RED error pill & warning card badge (never false healthy)
                    DriverStatusSnapshot directCode52 = BuildSyntheticAsioOnlySnapshot(ctlExe);
                    directCode52.CustomDriverResponding = false;
                    directCode52.Pnp.ProblemCode = 52U;
                    mw.ApplyStatusToUi(directCode52);
                    if (mw.CurrentDriverPillText != "▲ Direct版（エラー Code 52）" || mw.CardDriverAsio.BadgeText != "エラー" || mw.LastUnclampedPrerollMs.HasValue)
                    {
                        failures.Add("PnP Code 52 on Direct edition misrendered pill/card or kept stale preroll: '" + mw.CurrentDriverPillText + "' / '" + mw.CardDriverAsio.BadgeText + "'");
                    }
                    DriverStatusSnapshot hybridCode10 = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", false);
                    hybridCode10.CustomDriverResponding = false;
                    hybridCode10.Pnp.ProblemCode = 10U;
                    mw.ApplyStatusToUi(hybridCode10);
                    if (mw.CurrentDriverPillText != "▲ Hybrid版（エラー Code 10）" || mw.CardDriverHybrid.BadgeText != "エラー")
                    {
                        failures.Add("PnP Code 10 on Hybrid edition misrendered pill/card: '" + mw.CurrentDriverPillText + "' / '" + mw.CardDriverHybrid.BadgeText + "'");
                    }
                    // (e2) DN_NEED_RESTART / CM_PROB_NEED_RESTART (14) guides user to reboot without false Code 14 error
                    DriverStatusSnapshot directNeedRestart = BuildSyntheticAsioOnlySnapshot(ctlExe);
                    directNeedRestart.CustomDriverResponding = false;
                    directNeedRestart.Pnp.NeedRestart = true;
                    mw.ApplyStatusToUi(directNeedRestart);
                    if (mw.CurrentDriverPillText != "▲ Direct版（要再起動）" ||
                        mw.CardDriverAsio.BadgeText != "要再起動" ||
                        mw.CurrentDriverHelperText.IndexOf("再起動が必要", StringComparison.Ordinal) < 0 ||
                        mw.IsLiveMonitoringActive)
                    {
                        failures.Add("DN_NEED_RESTART on Direct edition misrendered pill/card/helper: '" + mw.CurrentDriverPillText + "' / '" + mw.CardDriverAsio.BadgeText + "'");
                    }
                    DriverStatusSnapshot hybridCode14 = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", false);
                    hybridCode14.CustomDriverResponding = false;
                    hybridCode14.Pnp.ProblemCode = NativeMethods.CM_PROB_NEED_RESTART;
                    mw.ApplyStatusToUi(hybridCode14);
                    if (mw.CurrentDriverPillText != "▲ Hybrid版（要再起動）" || mw.CardDriverHybrid.BadgeText != "要再起動")
                    {
                        failures.Add("CM_PROB_NEED_RESTART (14) on Hybrid edition misrendered pill/card: '" + mw.CurrentDriverPillText + "' / '" + mw.CardDriverHybrid.BadgeText + "'");
                    }
                    DriverStatusSnapshot oemNeedRestart = BuildSyntheticVendorOemSnapshot(ctlExe);
                    oemNeedRestart.Pnp.NeedRestart = true;
                    mw.ApplyStatusToUi(oemNeedRestart);
                    if (mw.CurrentDriverPillText != "▲ メーカー/OEMドライバ（要再起動）")
                    {
                        failures.Add("DN_NEED_RESTART on OEM driver misrendered pill: '" + mw.CurrentDriverPillText + "'");
                    }
                    // (e3) [3A/3B] Code 52 + DN_NEED_RESTART never masked in status bar/helper/pill; unplugged (!FoundPresent) never fires DN_NEED_RESTART
                    DriverStatusSnapshot directCode52AndRestart = BuildSyntheticAsioOnlySnapshot(ctlExe);
                    directCode52AndRestart.CustomDriverResponding = false;
                    directCode52AndRestart.Pnp.ProblemCode = 52U;
                    directCode52AndRestart.Pnp.NeedRestart = true;
                    DriverService.ClassifyPnpSnapshot(directCode52AndRestart.Pnp);
                    directCode52AndRestart.ResolvedBindingLabel = directCode52AndRestart.Pnp.BindingLabel;
                    mw.ApplyFinishRefreshForTest(directCode52AndRestart);
                    if (mw.CurrentDriverPillText != "▲ Direct版（エラー Code 52）" ||
                        mw.CardDriverAsio.BadgeText != "エラー" ||
                        mw.CurrentDriverHelperText.IndexOf("Code 52", StringComparison.Ordinal) < 0 ||
                        mw.CurrentStatusBarText.IndexOf("Code 52", StringComparison.Ordinal) < 0 ||
                        mw.CurrentDiagReportText.IndexOf("Code 52", StringComparison.Ordinal) < 0)
                    {
                        failures.Add("Code 52 + DN_NEED_RESTART masked real error (pill='" + mw.CurrentDriverPillText + "', helper='" + mw.CurrentDriverHelperText + "', status='" + mw.CurrentStatusBarText + "').");
                    }
                    DriverStatusSnapshot oemCode10AndRestart = BuildSyntheticVendorOemSnapshot(ctlExe);
                    oemCode10AndRestart.Pnp.ProblemCode = 10U;
                    oemCode10AndRestart.Pnp.NeedRestart = true;
                    mw.ApplyStatusToUi(oemCode10AndRestart);
                    if (mw.CurrentDriverPillText != "▲ メーカー/OEMドライバ（エラー Code 10）" ||
                        mw.CardDriverUninstall.BadgeText != "エラー")
                    {
                        failures.Add("Code 10 + DN_NEED_RESTART on OEM masked error: '" + mw.CurrentDriverPillText + "' / '" + mw.CardDriverUninstall.BadgeText + "'");
                    }
                    DriverStatusSnapshot unpluggedGhostRestart = BuildSyntheticNotConnectedSnapshot(ctlExe);
                    unpluggedGhostRestart.Pnp.NeedRestart = true;
                    unpluggedGhostRestart.Pnp.KsChildProblemCode = NativeMethods.CM_PROB_NEED_RESTART;
                    mw.ApplyFinishRefreshForTest(unpluggedGhostRestart);
                    if (mw.CurrentDriverPillText != "● 未接続" ||
                        mw.CurrentDriverHelperText.IndexOf("見つかりません", StringComparison.Ordinal) < 0 ||
                        mw.CurrentStatusBarText.IndexOf("DN_NEED_RESTART", StringComparison.Ordinal) >= 0 ||
                        mw.CurrentDiagReportText.IndexOf("DN_NEED_RESTART", StringComparison.Ordinal) >= 0)
                    {
                        failures.Add("Unplugged (!FoundPresent) ghost NeedRestart leaked into status/diag (status='" + mw.CurrentStatusBarText + "').");
                    }
                    DriverStatusSnapshot ksCode14Only = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", false);
                    ksCode14Only.Pnp.KsChildProblemCode = NativeMethods.CM_PROB_NEED_RESTART;
                    mw.ApplyFinishRefreshForTest(ksCode14Only);
                    if (mw.CurrentDriverPillText != "▲ Hybrid版（要再起動）" ||
                        mw.CardDriverHybrid.BadgeText != "要再起動" ||
                        mw.CurrentStatusBarText.IndexOf("DN_NEED_RESTART", StringComparison.Ordinal) < 0)
                    {
                        failures.Add("KS child CM_PROB_NEED_RESTART (14) did not trigger NeedRestart guidance (pill='" + mw.CurrentDriverPillText + "', status='" + mw.CurrentStatusBarText + "').");
                    }
                    mw.ApplyStatusToUi(snap);

                    // (f) Headless CompleteLiveMonitorStart on active DiagnosticsWindow starts cleanly without spawning ctl, and Stop clears TelemetryMode
                    snap.Tuning.TelemetryMode = 1;
                    mw.AttachSubWindowsForTest(dw2);
                    mw.CompleteLiveMonitorStart(dw2, okTelem, null);
                    if (!mw.IsLiveMonitoringActive || !mw.IsTelemetryEnabledByUser)
                    {
                        failures.Add("CompleteLiveMonitorStart failed on active DiagnosticsWindow in headless mode.");
                    }
                    stopRunnerCalls = 0;
                    capturedFinishStop = null;
                    mw.StopLiveMonitoring(true, null);
                    if (capturedFinishStop != null) { capturedFinishStop(true); }
                    if (snap.Tuning.TelemetryMode != 0 || mw.IsLiveMonitoringActive || mw.IsTelemetryEnabledByUser)
                    {
                        failures.Add("StopLiveMonitoring did not clear cached Tuning.TelemetryMode back to 0.");
                    }
                }
                finally
                {
                    mw.StopTelemetryRunnerForTest = null;
                    mw.AcquireTelemetryLeaseForTest = null;
                    mw.ReleaseTelemetryLeaseForTest = null;
                }

                // 3. Preset CLI args, cached Diagnostics styles, & compat guide clarity
                if (MainWindow.BuildPresetCtlArgs("ultra-quiet", true, true) != "preset ultra-quiet --save-buffer --keep-telemetry" ||
                    MainWindow.BuildPresetCtlArgs("balanced", false, true) != "preset balanced --keep-telemetry" ||
                    MainWindow.BuildPresetCtlArgs("compat", false, false) != "preset compat")
                {
                    failures.Add("BuildPresetCtlArgs mismatch.");
                }
                dw.SelectView(true);
                Style activeStyle1 = dw.TabOpLogStyleForTest;
                Style inactiveStyle1 = dw.TabDiagStyleForTest;
                dw.SelectView(false);
                Style activeStyle2 = dw.TabDiagStyleForTest;
                Style inactiveStyle2 = dw.TabOpLogStyleForTest;
                if (activeStyle1 == null || inactiveStyle1 == null ||
                    !ReferenceEquals(activeStyle1, activeStyle2) ||
                    !ReferenceEquals(inactiveStyle1, inactiveStyle2) ||
                    ReferenceEquals(activeStyle1, inactiveStyle1) ||
                    !activeStyle1.IsSealed || !inactiveStyle1.IsSealed)
                {
                    failures.Add("DiagnosticsWindow segment Styles must be sealed cached static singletons.");
                }
                GuideEntry compatGuide = GuideCatalog.ByKey["preset-compat"];
                if (compatGuide == null || compatGuide.NoteText.IndexOf("TelemetryMode=1", StringComparison.Ordinal) < 0)
                {
                    failures.Add("preset-compat guide must document TelemetryMode=1 parity behavior.");
                }

                // 3c. Round 4 G-R4-1..G-R4-4 coverage (Live Monitor viewer preservation, UIPI/ASFW interop, keyboard A11y, async StartRefreshStatus)
                {
                    // G-R4-1: Viewing stats/caps/cleared in DiagnosticsWindow MUST NOT be overwritten by 1 s Live Monitor ticks;
                    //         CompleteDiagnosticReport("stats") MUST also sync _lastStatus via ParseStatsOutput.
                    mw.AttachSubWindowsForTest(dw);
                    DriverStatusSnapshot g1Base = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                    g1Base.DiagRaw = "=== DIAG BASELINE REPORT ===\nOverall: HEALTHY (0 errors, 0 warnings)\n";
                    mw.ApplyStatusToUi(g1Base);
                    dw.SelectView(false);
                    if (dw.DiagViewerTextForTest != g1Base.DiagRaw)
                    {
                        failures.Add("G-R4-1: Initial diag viewer text mismatch.");
                    }

                    string statsReportOut =
                        "=== WATERFALL NU-DDC Live Stats ===\n" +
                        "Stream:\n" +
                        "  State          : RUNNING | Owner: ASIO | Rate: 192000 Hz | Format: PCM_S32LE\n" +
                        "  Frames / Pkts  : 960000 frames / 40000 packets\n" +
                        "DMA & Zero-Copy:\n" +
                        "  Zero-Copy URBs : 100 | Copy Fallback: 0 (100.00% ZC)\n" +
                        "  Contiguous DMA : 0x5B (ShmContig|OutDmaBufContig|Shm<4GB|Out<4GB|Fb<4GB)\n" +
                        "Errors:\n" +
                        "  Ring Underrun  : 0 | Dropped Pkts: 0 | BadStartFrame: 0\n" +
                        "  Last USBD Stat : 0x00000000\n" +
                        "DPC:\n" +
                        "  DPC Count      : 55\n" +
                        "  DPC Time (us)  : last=9 avg=10.50 max=19\n" +
                        "  Effective Core : CPU #1 | Migrations: 0\n" +
                        "Tuning (Gen #12):\n" +
                        "  URB Length     : req 16 ms -> eff 16 ms\n" +
                        "  URB Queue      : req 3 -> eff 3\n" +
                        "  Zero-Copy DMA  : 1 (Partial-MDL)\n" +
                        "  FB URB Length  : req auto -> eff 16 ms\n" +
                        "  FB Phase Align : 1 (Explicit aligned)\n" +
                        "  FB Filter Mode : ultra-pure\n" +
                        "  Pacing Mode    : ds\n" +
                        "  FB Capture     : 4 valid packets\n" +
                        "  FB IIR Shift k : req 6 -> eff 6\n" +
                        "  Start Mode     : explicit (margin 6 ms)\n" +
                        "  Target ASIO CPU: CPU #2\n" +
                        "  ASIO SIMD Mode : sse2-nt\n" +
                        "  ASIO Batch     : req 1x -> eff 1x\n" +
                        "  Telemetry Mode : 0\n" +
                        "  Rate Preroll   : 40 ms\n" +
                        "  Ext Flags      : 0x0507 (FbSparse=ON, ChainedMdl=ON, PpmCache=ON)\n" +
                        "  Clamped Flags  : none\n";
                    mw.CompleteDiagnosticReport("stats", "統計スナップショット", new CtlRunResult { ExitCode = 0, StdOut = statsReportOut });
                    if (mw.ActiveDiagReportKindForTest != MainWindow.DiagReportKind.Stats ||
                        mw.LastStatusForTest.SampleRateHz != 192000 ||
                        mw.LastStatusForTest.DpcCount != 55L ||
                        dw.DiagViewerTextForTest != statsReportOut)
                    {
                        failures.Add("G-R4-1: CompleteDiagnosticReport('stats') failed to sync _lastStatus or preserve stats viewer text.");
                    }

                    // Simulate 1 s Live Monitor tick carrying forward stale DiagRaw -> MUST NOT overwrite stats view!
                    DriverStatusSnapshot liveTick = new DriverStatusSnapshot { CustomDriverResponding = true };
                    DriverService.ParseStatsOutput(statsReportOut.Replace("DPC Count      : 55", "DPC Count      : 77"), liveTick);
                    DriverService.CarryForwardLiveTickContext(mw.LastStatusForTest, liveTick);
                    mw.ApplyStatusToUi(liveTick);
                    if (mw.LastStatusForTest.DpcCount != 77L || dw.DiagViewerTextForTest != statsReportOut)
                    {
                        failures.Add("G-R4-1: 1 s live monitor tick overwrote stats viewer with stale DiagRaw.");
                    }

                    // Caps view also preserved across 1 s Live Monitor ticks
                    string capsReportOut = "=== WATERFALL NU-DDC Device Capabilities ===\nPath : mock\n";
                    mw.CompleteDiagnosticReport("caps", "機能一覧", new CtlRunResult { ExitCode = 0, StdOut = capsReportOut });
                    DriverStatusSnapshot liveTick2 = new DriverStatusSnapshot { CustomDriverResponding = true };
                    DriverService.ParseStatsOutput(statsReportOut.Replace("DPC Count      : 55", "DPC Count      : 88"), liveTick2);
                    DriverService.CarryForwardLiveTickContext(mw.LastStatusForTest, liveTick2);
                    mw.ApplyStatusToUi(liveTick2);
                    if (mw.ActiveDiagReportKindForTest != MainWindow.DiagReportKind.Caps || dw.DiagViewerTextForTest != capsReportOut)
                    {
                        failures.Add("G-R4-1: 1 s live monitor tick overwrote caps viewer with stale DiagRaw.");
                    }

                    // Cleared view also preserved across 1 s Live Monitor ticks
                    mw.ClearDiagReport();
                    dw.RefreshText();
                    mw.ApplyStatusToUi(liveTick2);
                    if (mw.ActiveDiagReportKindForTest != MainWindow.DiagReportKind.Cleared || dw.DiagViewerTextForTest.Length != 0)
                    {
                        failures.Add("G-R4-1: 1 s live monitor tick resurrected stale DiagRaw after ClearDiagReport.");
                    }

                    // Explicit FinishRefreshStatus (via StartRefreshStatus) MUST restore fresh DiagRaw from Cleared / Stats / Caps
                    try
                    {
                        DriverStatusSnapshot refreshFromCleared = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                        refreshFromCleared.DiagRaw = "=== EXPLICIT REFRESH DIAG (CLEARED) ===\nOverall: HEALTHY\n";
                        mw.ReadFullStatusForTest = delegate { return refreshFromCleared; };
                        mw.StartRefreshStatus(true);
                        PumpDispatcherUntil(delegate { return !mw.IsBusy; }, 3000);
                        if (mw.ActiveDiagReportKindForTest != MainWindow.DiagReportKind.Diag ||
                            dw.DiagViewerTextForTest != refreshFromCleared.DiagRaw)
                        {
                            failures.Add("G-R4-1: Explicit StartRefreshStatus/FinishRefreshStatus failed to restore DiagRaw from Cleared.");
                        }

                        // Stats -> LiveMonitorTick preserves Stats -> explicit StartRefreshStatus restores DiagRaw
                        mw.CompleteDiagnosticReport("stats", "統計スナップショット", new CtlRunResult { ExitCode = 0, StdOut = statsReportOut });
                        mw.ApplyStatusToUi(liveTick2);
                        if (mw.ActiveDiagReportKindForTest != MainWindow.DiagReportKind.Stats || dw.DiagViewerTextForTest != statsReportOut)
                        {
                            failures.Add("G-R4-1: LiveMonitorTick failed to preserve Stats before explicit refresh check.");
                        }
                        DriverStatusSnapshot refreshFromStats = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                        refreshFromStats.DiagRaw = "=== EXPLICIT REFRESH DIAG (STATS) ===\nOverall: HEALTHY\n";
                        mw.ReadFullStatusForTest = delegate { return refreshFromStats; };
                        mw.StartRefreshStatus(true);
                        PumpDispatcherUntil(delegate { return !mw.IsBusy; }, 3000);
                        if (mw.ActiveDiagReportKindForTest != MainWindow.DiagReportKind.Diag ||
                            dw.DiagViewerTextForTest != refreshFromStats.DiagRaw)
                        {
                            failures.Add("G-R4-1: Explicit StartRefreshStatus/FinishRefreshStatus failed to restore DiagRaw from Stats.");
                        }

                        // Caps -> LiveMonitorTick preserves Caps -> explicit StartRefreshStatus restores DiagRaw
                        mw.CompleteDiagnosticReport("caps", "機能一覧", new CtlRunResult { ExitCode = 0, StdOut = capsReportOut });
                        mw.ApplyStatusToUi(liveTick2);
                        if (mw.ActiveDiagReportKindForTest != MainWindow.DiagReportKind.Caps || dw.DiagViewerTextForTest != capsReportOut)
                        {
                            failures.Add("G-R4-1: LiveMonitorTick failed to preserve Caps before explicit refresh check.");
                        }
                        DriverStatusSnapshot refreshFromCaps = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                        refreshFromCaps.DiagRaw = "=== EXPLICIT REFRESH DIAG (CAPS) ===\nOverall: HEALTHY\n";
                        mw.ReadFullStatusForTest = delegate { return refreshFromCaps; };
                        mw.StartRefreshStatus(true);
                        PumpDispatcherUntil(delegate { return !mw.IsBusy; }, 3000);
                        if (mw.ActiveDiagReportKindForTest != MainWindow.DiagReportKind.Diag ||
                            dw.DiagViewerTextForTest != refreshFromCaps.DiagRaw)
                        {
                            failures.Add("G-R4-1: Explicit StartRefreshStatus/FinishRefreshStatus failed to restore DiagRaw from Caps.");
                        }
                    }
                    finally
                    {
                        mw.ReadFullStatusForTest = null;
                    }

                    // Returning to explicit diag restores Diag tracking
                    mw.CompleteDiagnosticReport("diag", "詳細診断", new CtlRunResult { ExitCode = 0, StdOut = g1Base.DiagRaw });
                    if (mw.ActiveDiagReportKindForTest != MainWindow.DiagReportKind.Diag || dw.DiagViewerTextForTest != g1Base.DiagRaw)
                    {
                        failures.Add("G-R4-1: Returning to diag did not restore DiagReportKind.Diag.");
                    }

                    // G-R4-2: AllowSetForegroundWindow & ChangeWindowMessageFilterEx P/Invoke bindings & null guards
                    try
                    {
                        NativeMethods.AllowSetForegroundWindow(NativeMethods.ASFW_ANY);
                        bool nullUipi = NativeMethods.AllowWindowMessageAcrossUipi(IntPtr.Zero, 0xC000U);
                        bool invalidHwndUipi = NativeMethods.ChangeWindowMessageFilterEx(IntPtr.Zero, 0xC000U, NativeMethods.MSGFLT_ALLOW, IntPtr.Zero);
                        if (nullUipi || invalidHwndUipi)
                        {
                            failures.Add("G-R4-2: ChangeWindowMessageFilterEx unexpectedly succeeded on IntPtr.Zero.");
                        }
                    }
                    catch (Exception ex)
                    {
                        failures.Add("G-R4-2: Win32 foreground/UIPI P/Invoke binding failed: " + ex.Message);
                    }

                    // G-R4-3: SelectableCard e.IsRepeat guard + 0 px layout-shift focus border, _rowNoMmcss.Focusable==false, Esc close, F5 refresh
                    SelectableCard scKey = new SelectableCard("CardA", "SubA", false);
                    int cardClicks = 0;
                    scKey.Clicked += delegate { cardClicks++; };
                    if (!scKey.HandleKeyAction(Key.Space, false) || cardClicks != 1 ||
                        !scKey.HandleKeyAction(Key.Space, true) || cardClicks != 1 ||
                        !scKey.HandleKeyAction(Key.Enter, true) || cardClicks != 1 ||
                        !scKey.HandleKeyAction(Key.Enter, false) || cardClicks != 2 ||
                        scKey.HandleKeyAction(Key.A, false))
                    {
                        failures.Add("G-R4-3: SelectableCard e.IsRepeat guard or key activation mismatch (clicks=" + cardClicks + ").");
                    }
                    Thickness thickInactive = scKey.BorderThickness;
                    scKey.SetKeyboardFocusVisualForTest(true);
                    if (!ReferenceEquals(scKey.BorderBrushForTest, UiTheme.AccentBlue) || scKey.BorderThickness != thickInactive)
                    {
                        failures.Add("G-R4-3: SelectableCard inactive focus border shifted thickness or missed AccentBlue.");
                    }
                    scKey.SetActiveState(true, false, "使用中");
                    Thickness thickActive = scKey.BorderThickness;
                    if (!ReferenceEquals(scKey.BorderBrushForTest, UiTheme.AccentBlueDark) || scKey.BorderThickness != thickActive)
                    {
                        failures.Add("G-R4-3: SelectableCard active focus border shifted thickness or missed AccentBlueDark.");
                    }
                    scKey.SetKeyboardFocusVisualForTest(false);
                    if (!ReferenceEquals(scKey.BorderBrushForTest, UiTheme.AccentBlue) || scKey.BorderThickness != thickActive)
                    {
                        failures.Add("G-R4-3: SelectableCard active blur border shifted thickness.");
                    }
                    if (mw.NoMmcssRowBorder == null || mw.NoMmcssRowBorder.Focusable)
                    {
                        failures.Add("G-R4-3: _rowNoMmcss.Focusable must be false to avoid duplicate Tab stop next to _togNoMmcss.");
                    }

                    int diagEscCloses = 0;
                    dw.CloseActionForTest = delegate { diagEscCloses++; };
                    if (!dw.HandleWindowKeyAction(Key.Escape, false, ModifierKeys.None) || diagEscCloses != 1 ||
                        !dw.HandleWindowKeyAction(Key.Escape, true, ModifierKeys.None) || diagEscCloses != 1 ||
                        dw.HandleWindowKeyAction(Key.Escape, false, ModifierKeys.Control))
                    {
                        failures.Add("G-R4-3: DiagnosticsWindow Esc close handler mismatch.");
                    }
                    dw.CloseActionForTest = null;

                    HelpReferenceWindow hwKey = new HelpReferenceWindow();
                    int helpEscCloses = 0;
                    hwKey.CloseActionForTest = delegate { helpEscCloses++; };
                    if (!hwKey.HandleWindowKeyAction(Key.Escape, false, ModifierKeys.None) || helpEscCloses != 1 ||
                        !hwKey.HandleWindowKeyAction(Key.Escape, true, ModifierKeys.None) || helpEscCloses != 1)
                    {
                        failures.Add("G-R4-3: HelpReferenceWindow Esc close handler mismatch.");
                    }
                    hwKey.CloseActionForTest = null;

                    int f5Refreshes = 0;
                    mw.RefreshActionForTest = delegate { f5Refreshes++; };
                    if (!mw.HandleMainKeyAction(Key.F5, false, ModifierKeys.None) || f5Refreshes != 1 ||
                        !mw.HandleMainKeyAction(Key.F5, true, ModifierKeys.None) || f5Refreshes != 1 ||
                        mw.HandleMainKeyAction(Key.F5, false, ModifierKeys.Control))
                    {
                        failures.Add("G-R4-3: MainWindow F5 refresh handler mismatch.");
                    }
                    mw.RefreshActionForTest = null;

                    // G-R4-4: StartRefreshStatus runs strictly off UI thread via RunBackground and honors _statusEpoch guard
                    int uiTid = Thread.CurrentThread.ManagedThreadId;
                    int workerTid = 0;
                    using (ManualResetEvent gate = new ManualResetEvent(false))
                    using (ManualResetEvent workDone = new ManualResetEvent(false))
                    {
                        DriverStatusSnapshot asyncSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                        asyncSnap.SampleRateHz = 384000;
                        mw.ReadFullStatusForTest = delegate
                        {
                            gate.WaitOne(2000);
                            workerTid = Thread.CurrentThread.ManagedThreadId;
                            workDone.Set();
                            return asyncSnap;
                        };
                        mw.StartRefreshStatus(true);
                        if (!mw.IsBusy || workerTid != 0)
                        {
                            failures.Add("G-R4-4: StartRefreshStatus blocked UI thread or failed to set busy before background execution.");
                        }
                        gate.Set();
                        if (!workDone.WaitOne(3000) || workerTid == 0 || workerTid == uiTid)
                        {
                            failures.Add("G-R4-4: StartRefreshStatus worker did not execute off UI thread.");
                        }
                        PumpDispatcherUntil(delegate { return !mw.IsBusy; }, 3000);
                        if (mw.IsBusy || mw.LastStatusForTest.SampleRateHz != 384000)
                        {
                            failures.Add("G-R4-4: StartRefreshStatus failed to apply async snapshot or clear busy state.");
                        }

                        // Verify _statusEpoch drops stale completion without leaking IsBusy
                        gate.Reset();
                        workDone.Reset();
                        DriverStatusSnapshot staleSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                        staleSnap.SampleRateHz = 44100;
                        mw.ReadFullStatusForTest = delegate
                        {
                            gate.WaitOne(2000);
                            workDone.Set();
                            return staleSnap;
                        };
                        mw.StartRefreshStatus(true);
                        mw.BumpStatusEpochForTest();
                        gate.Set();
                        workDone.WaitOne(3000);
                        PumpDispatcherUntil(delegate { return !mw.IsBusy; }, 3000);
                        if (mw.IsBusy || mw.LastStatusForTest.SampleRateHz != 384000)
                        {
                            failures.Add("G-R4-4: Stale StartRefreshStatus completion was not dropped by _statusEpoch guard or leaked IsBusy.");
                        }

                        // Verify flushing _pendingTelemetryStopAfterBusy (++_statusEpoch inside SetBusy(false)) does NOT self-cancel completed StartRefreshStatus
                        int deferredStopCalls = 0;
                        Action<bool> deferredStopCb = null;
                        mw.StopTelemetryRunnerForTest = delegate(Action<bool> finishCb)
                        {
                            deferredStopCalls++;
                            deferredStopCb = finishCb;
                        };
                        try
                        {
                            gate.Reset();
                            workDone.Reset();
                            DriverStatusSnapshot deferredSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                            deferredSnap.SampleRateHz = 192000;
                            deferredSnap.DiagRaw = "=== G-R4-4 DEFERRED STOP REFRESH ===\n";
                            mw.ReadFullStatusForTest = delegate
                            {
                                gate.WaitOne(2000);
                                workDone.Set();
                                return deferredSnap;
                            };
                            mw.SetTelemetryEnabledByUserForTest(true);
                            mw.StartRefreshStatus(true, "G-R4-4 deferred ok", UiTheme.GreenText);
                            mw.OnDiagnosticsWindowClosing();
                            if (!mw.IsPendingTelemetryStopAfterBusy || deferredStopCalls != 0)
                            {
                                failures.Add("G-R4-4: Expected deferred telemetry stop during StartRefreshStatus.");
                            }
                            gate.Set();
                            workDone.WaitOne(3000);
                            PumpDispatcherUntil(delegate { return deferredStopCalls == 1; }, 3000);
                            if (deferredStopCalls != 1 || !mw.IsStopLiveMonitorInFlight ||
                                mw.LastStatusForTest.SampleRateHz != 192000 ||
                                dw.DiagViewerTextForTest != deferredSnap.DiagRaw)
                            {
                                failures.Add("G-R4-4: Flushing _pendingTelemetryStopAfterBusy self-canceled StartRefreshStatus completion.");
                            }
                            if (deferredStopCb != null) { deferredStopCb(true); }
                            if (mw.IsBusy || mw.IsStopLiveMonitorInFlight || mw.IsTelemetryEnabledByUser)
                            {
                                failures.Add("G-R4-4: Deferred telemetry stop cleanup leaked busy or telemetry state.");
                            }
                        }
                        finally
                        {
                            mw.SetTelemetryEnabledByUserForTest(false);
                            mw.StopTelemetryRunnerForTest = null;
                            mw.ReadFullStatusForTest = null;
                        }
                    }
                    mw.ApplyStatusToUi(snap);
                }

                // 4. SessionEnding / Sync exit cleanup stops timer and marks closing cleanly
                mw.PerformSyncExitCleanup();
                if (!mw.IsClosing || mw.IsLiveMonitoringActive)
                {
                    failures.Add("PerformSyncExitCleanup failed to mark closing and stop live timer.");
                }

                if (mw.Visibility == Visibility.Visible || dw.Visibility == Visibility.Visible || dw2.Visibility == Visibility.Visible || dwClosing.Visibility == Visibility.Visible)
                {
                    failures.Add("Self-test unexpectedly showed a window.");
                }
            }
            finally
            {
                mw.SetDialogGuardStateForTest(false, true, false);
            }

            if (failures.Count == before)
            {
                Console.WriteLine("[PASS] 8192 buffer UI, modal re-entrancy guards, DiagnosticsWindow live-monitor race, G-R4-1..4, & SessionEnding exit cleanup OK");
            }
        }

        private static void PumpDispatcherUntil(Func<bool> predicate, int timeoutMs)
        {
            Stopwatch sw = Stopwatch.StartNew();
            while (!predicate() && sw.ElapsedMilliseconds < timeoutMs)
            {
                DispatcherFrame frame = new DispatcherFrame();
                Dispatcher.CurrentDispatcher.BeginInvoke(
                    DispatcherPriority.Background,
                    new DispatcherOperationCallback(delegate(object arg)
                    {
                        ((DispatcherFrame)arg).Continue = false;
                        return null;
                    }),
                    frame);
                Dispatcher.PushFrame(frame);
                if (!predicate()) { Thread.Sleep(5); }
            }
        }

        private static void VerifyWpfDiffGuardsAndZeroWmSetText(List<string> failures, string repoRoot, string ctlExe)
        {
            int before = failures.Count;
            string isolatedKey = @"Software\NuddcUnofficial\_SelfTest_DiffGuards_" + Guid.NewGuid().ToString("N");
            MainWindow mw = new MainWindow(repoRoot, 0U, true, isolatedKey);
            DiagnosticsWindow dw = new DiagnosticsWindow(mw);
            try
            {
                mw.AttachSubWindowsForTest(dw);

                // 1. Static UiTheme.Thickness{0,1,2} cache integrity
                if (UiTheme.Thickness0 != new Thickness(0) ||
                    UiTheme.Thickness1 != new Thickness(1) ||
                    UiTheme.Thickness2 != new Thickness(2))
                {
                    failures.Add("UiTheme.Thickness{0,1,2} static cache values mismatch.");
                }

                // 2. SetPillVisual diff-guard & state transitions (including null text safety)
                TextBlock pillTb;
                Border pill = UiTheme.CreatePill(out pillTb, "初期状態", UiTheme.GreenText, UiTheme.GreenBg, UiTheme.GreenBorder, 11.0);
                string initPillRef = pillTb.Text;
                UiTheme.SetPillVisual(pill, pillTb, new string("初期状態".ToCharArray()), UiTheme.GreenText, UiTheme.GreenBg, UiTheme.GreenBorder);
                if (!ReferenceEquals(pillTb.Text, initPillRef) || !ReferenceEquals(pill.Background, UiTheme.GreenBg))
                {
                    failures.Add("SetPillVisual failed to skip identical text/brush assignment.");
                }
                UiTheme.SetPillVisual(pill, pillTb, "警告状態", UiTheme.AmberText, UiTheme.AmberBg, UiTheme.AmberBorder);
                if (pillTb.Text != "警告状態" || !ReferenceEquals(pillTb.Foreground, UiTheme.AmberText) ||
                    !ReferenceEquals(pill.Background, UiTheme.AmberBg) || !ReferenceEquals(pill.BorderBrush, UiTheme.AmberBorder))
                {
                    failures.Add("SetPillVisual failed to transition to Amber state.");
                }
                UiTheme.SetPillVisual(pill, pillTb, null, UiTheme.NeutralPillText, UiTheme.NeutralPillBg, UiTheme.NeutralPillBorder);
                if (pillTb.Text != string.Empty)
                {
                    failures.Add("SetPillVisual null text should normalize to empty string.");
                }

                // 3. SegmentedToggle diff-guard & state transitions
                SegmentedToggle seg = new SegmentedToggle("--test", "ON", "1", "OFF", "0");
                if (!seg.IsValueA || seg.BorderThickness != UiTheme.Thickness1 || seg.Padding != UiTheme.Thickness2)
                {
                    failures.Add("SegmentedToggle initial state or cached Thickness mismatch.");
                }
                seg.SetValueSilent("0");
                if (seg.IsValueA) { failures.Add("SegmentedToggle failed transition A -> B."); }
                seg.SetValueSilent("0"); // identical no-op
                seg.SetInteractiveEnabled(false);
                if (seg.IsEnabled || !ReferenceEquals(seg.Background, UiTheme.NeutralPillBg))
                {
                    failures.Add("SegmentedToggle disabled visual transition failed.");
                }
                seg.SetInteractiveEnabled(false); // identical no-op
                seg.SetInteractiveEnabled(true);
                seg.SetValueSilent("1");
                if (!seg.IsEnabled || !seg.IsValueA || !ReferenceEquals(seg.Background, UiTheme.SegTrackBg))
                {
                    failures.Add("SegmentedToggle re-enable / transition B -> A failed.");
                }

                // 4. SelectableCard diff-guard, Thickness{1,2}, & SetText no-op
                SelectableCard card = new SelectableCard("タイトル", "サブ", true);
                string origTitleRef = card.TitleText;
                card.SetText(new string("タイトル".ToCharArray()), new string("サブ".ToCharArray()));
                if (!ReferenceEquals(card.TitleText, origTitleRef))
                {
                    failures.Add("SelectableCard.SetText overwrote identical title string.");
                }
                card.SetActiveState(true, false, "適用中");
                if (!card.IsActiveState || card.BorderThickness != UiTheme.Thickness2 || card.BadgeText != "適用中" || !ReferenceEquals(card.BorderBrush, UiTheme.AccentBlue))
                {
                    failures.Add("SelectableCard active normal transition failed.");
                }
                card.SetActiveState(true, true, "要確認");
                if (card.BorderThickness != UiTheme.Thickness2 || card.BadgeText != "要確認" || !ReferenceEquals(card.BorderBrush, UiTheme.AmberActiveBorder))
                {
                    failures.Add("SelectableCard active warning transition failed.");
                }
                card.SetActiveState(false, false, string.Empty);
                if (card.IsActiveState || card.BorderThickness != UiTheme.Thickness1 || card.BadgeText != string.Empty)
                {
                    failures.Add("SelectableCard inactive transition failed.");
                }
                card.SetInteractive(false);
                if (card.IsEnabled || card.BorderThickness != UiTheme.Thickness1 || !ReferenceEquals(card.Background, UiTheme.NeutralPillBg))
                {
                    failures.Add("SelectableCard disabled transition failed.");
                }
                card.SetInteractive(true);
                if (!card.IsEnabled || !ReferenceEquals(card.Background, UiTheme.CardBg))
                {
                    failures.Add("SelectableCard re-enable transition failed.");
                }

                // 5. SettingRowControl diff-guard & transitions
                SettingRowControl row = new SettingRowControl("TestOpt", "テスト", new Border());
                row.SetRowHighlighted(true);
                if (!ReferenceEquals(row.Background, UiTheme.RowHoverBg) || !ReferenceEquals(row.BorderBrush, UiTheme.RowHoverBorder))
                {
                    failures.Add("SettingRowControl highlight ON transition failed.");
                }
                row.SetRowHighlighted(true); // no-op
                row.SetRowHighlighted(false);
                if (!ReferenceEquals(row.Background, UiTheme.Transparent) || !ReferenceEquals(row.BorderBrush, UiTheme.Transparent))
                {
                    failures.Add("SettingRowControl highlight OFF transition failed.");
                }
                row.SetEffectiveTag("→2ms");
                string effRef = row.EffTagBlock.Text;
                row.SetEffectiveTag(new string("→2ms".ToCharArray()));
                if (row.EffTagBlock.Visibility != Visibility.Visible || !ReferenceEquals(row.EffTagBlock.Text, effRef))
                {
                    failures.Add("SettingRowControl.SetEffectiveTag failed diff-guard.");
                }
                row.SetEffectiveTag(string.Empty);
                if (row.EffTagBlock.Visibility != Visibility.Collapsed)
                {
                    failures.Add("SettingRowControl.SetEffectiveTag failed to collapse.");
                }

                // 6. ShowGuide null-safety & ReferenceEquals early return
                mw.ShowGuideByKey("urb");
                Inline firstInlineBefore = (mw.GuideTitleBlockForTest != null) ? mw.GuideTitleBlockForTest.Inlines.FirstInline : null;
                string guideTitleBefore = mw.CurrentGuideTitle;
                mw.ShowGuide(null);
                mw.ShowGuideByKey("urb");
                Inline firstInlineAfter = (mw.GuideTitleBlockForTest != null) ? mw.GuideTitleBlockForTest.Inlines.FirstInline : null;
                if (mw.CurrentGuideTitle != guideTitleBefore || !ReferenceEquals(firstInlineBefore, firstInlineAfter))
                {
                    failures.Add("ShowGuide failed null-safety or ReferenceEquals early return.");
                }
                mw.ShowGuideByKey("batch");
                Inline firstInlineChanged = (mw.GuideTitleBlockForTest != null) ? mw.GuideTitleBlockForTest.Inlines.FirstInline : null;
                if (mw.CurrentGuideTitle == guideTitleBefore || ReferenceEquals(firstInlineBefore, firstInlineChanged))
                {
                    failures.Add("ShowGuide failed to update when switching to a different GuideEntry.");
                }

                // 7. UpdateVersionHeader 0 WM_SETTEXT on 1 Hz live monitor ticks + RefreshTuningVisualsFromLastStatus quiet banner sync
                DriverStatusSnapshot tickSnap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                mw.ApplyStatusToUi(tickSnap);
                string stableTitleRef = mw.Title;
                int titleChangedCount = 0;
                DependencyPropertyDescriptor titleDpd = DependencyPropertyDescriptor.FromProperty(Window.TitleProperty, typeof(Window));
                EventHandler onTitleChanged = delegate { titleChangedCount++; };
                titleDpd.AddValueChanged(mw, onTitleChanged);
                try
                {
                    for (int tick = 1; tick <= 3; tick++)
                    {
                        DriverStatusSnapshot nextTick = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                        nextTick.DpcCount = 1024 + tick * 62;
                        nextTick.ZeroCopyUrbs = 1024 + tick * 62;
                        mw.ApplyStatusToUi(nextTick);
                    }
                    if (titleChangedCount != 0 || !ReferenceEquals(mw.Title, stableTitleRef))
                    {
                        failures.Add("UpdateVersionHeader caused Title churn (WM_SETTEXT) during 1 Hz live ticks (count=" + titleChangedCount + ").");
                    }
                    DriverStatusSnapshot olderVer = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                    olderVer.Pnp.DriverVersion = "1.2.2.0";
                    mw.ApplyStatusToUi(olderVer);
                    if (titleChangedCount != 1 || mw.Title.IndexOf("1.2.2.0", StringComparison.Ordinal) < 0)
                    {
                        failures.Add("UpdateVersionHeader failed to update Title when DriverVersion changed (count=" + titleChangedCount + ", title='" + mw.Title + "').");
                    }
                    mw.ApplyStatusToUi(tickSnap);
                }
                finally
                {
                    titleDpd.RemoveValueChanged(mw, onTitleChanged);
                }

                // 8. DiagnosticsWindow.UpdateLiveMonitorVisual diff-guard & state transitions
                dw.UpdateLiveMonitorVisual(false, "静粛テストA", false, true);
                string stripRefA = dw.LiveStripBlockForTest.Text;
                object btnRefA = dw.LiveToggleButtonForTest.Content;
                dw.UpdateLiveMonitorVisual(false, new string("静粛テストA".ToCharArray()), false, true);
                if (!ReferenceEquals(dw.LiveStripBlockForTest.Text, stripRefA) || !ReferenceEquals(dw.LiveToggleButtonForTest.Content, btnRefA))
                {
                    failures.Add("DiagnosticsWindow.UpdateLiveMonitorVisual overwrote identical text/content.");
                }
                dw.UpdateLiveMonitorVisual(true, "ライブ実行中", true, true);
                if (!ReferenceEquals(dw.LiveToggleButtonForTest.Background, UiTheme.AmberBg) ||
                    dw.LiveToggleButtonForTest.IsEnabled ||
                    !ReferenceEquals(dw.LiveStripBlockForTest.Foreground, UiTheme.AmberText))
                {
                    failures.Add("DiagnosticsWindow.UpdateLiveMonitorVisual ON+busy transition failed.");
                }
                dw.UpdateLiveMonitorVisual(false, "静粛テストB", false, true);
                if (!ReferenceEquals(dw.LiveToggleButtonForTest.Background, UiTheme.CardBg) ||
                    !dw.LiveToggleButtonForTest.IsEnabled ||
                    !ReferenceEquals(dw.LiveStripBlockForTest.Foreground, UiTheme.TextSecondary))
                {
                    failures.Add("DiagnosticsWindow.UpdateLiveMonitorVisual OFF+idle transition failed.");
                }

                // 9. RefreshTuningVisualsFromLastStatus syncs DiagnosticsWindow quiet snapshot banner AND NO-MMCSS pill immediately
                tickSnap.NoMmcssDedicatedCore = true;
                tickSnap.LiveAsioScheduler = "NO-MMCSS";
                mw.ApplyStatusToUi(tickSnap);
                if (mw.CurrentNoMmcssPillText != "● NO-MMCSS 稼働中" ||
                    dw.LiveStripText.IndexOf("Sched=NO-MMCSS", StringComparison.Ordinal) < 0)
                {
                    failures.Add("Setup for RefreshTuningVisualsFromLastStatus NO-MMCSS live check failed (pill='" + mw.CurrentNoMmcssPillText + "', strip='" + dw.LiveStripText + "').");
                }
                tickSnap.Tuning.SimdMode = "no-simd-nt";
                tickSnap.Tuning.BatchMultiplier = 4;
                tickSnap.Tuning.BatchMultiplierEff = 4;
                DriverService.ParseTuneHeader("=== Applied Live Tuning (0 Hz, Owner: NONE) ===\n", tickSnap);
                mw.RefreshTuningVisualsFromLastStatus();
                if (mw.SelectedSimdComboValue != "no-simd-nt" || mw.SelectedBatchComboValue != "4" ||
                    mw.CurrentNoMmcssPillText != "ON（次回ASIO反映）" ||
                    dw.LiveStripText.IndexOf("静粛スナップショット", StringComparison.Ordinal) < 0 ||
                    dw.LiveStripText.IndexOf("SIMD=no-simd-nt", StringComparison.Ordinal) < 0 ||
                    dw.LiveStripText.IndexOf("Batch=4x", StringComparison.Ordinal) < 0 ||
                    dw.LiveStripText.IndexOf("Sched=", StringComparison.Ordinal) >= 0)
                {
                    failures.Add("RefreshTuningVisualsFromLastStatus failed to sync DiagnosticsWindow/NO-MMCSS pill (pill='" + mw.CurrentNoMmcssPillText + "', strip='" + dw.LiveStripText + "').");
                }
                // [2C] Legacy diag (no scheduler lines) after clearing LiveAsioScheduler must NOT resurrect stale NO-MMCSS
                tickSnap.StreamState = "RUNNING";
                tickSnap.StreamOwner = "ASIO";
                tickSnap.LiveAsioScheduler = string.Empty;
                DriverService.ParseDiagOutput("[OK]   No tuning parameters clamped.\nOverall: HEALTHY (0 errors, 0 warnings)\n", tickSnap);
                mw.ApplyStatusToUi(tickSnap);
                if (mw.CurrentNoMmcssPillText != "ON（次回ASIO反映）" ||
                    dw.LiveStripText.IndexOf("Sched=", StringComparison.Ordinal) >= 0)
                {
                    failures.Add("Legacy diag without scheduler line retained stale LiveAsioScheduler (pill='" + mw.CurrentNoMmcssPillText + "').");
                }
            }
            finally
            {
                mw.SetDialogGuardStateForTest(false, true, false);
            }

            if (failures.Count == before)
            {
                Console.WriteLine("[PASS] WPF redraw diff guards, UiTheme.Thickness{0,1,2}, ShowGuide ReferenceEquals, 0 WM_SETTEXT, & RefreshTuningVisualsFromLastStatus OK");
            }
        }

        private static void VerifyMinimizeAutoStopAndStickyAlert(List<string> failures, string repoRoot, string ctlExe)
        {
            int before = failures.Count;
            string isolatedKey = @"Software\NuddcUnofficial\_SelfTest_MinStop_" + Guid.NewGuid().ToString("N");
            MainWindow mw = new MainWindow(repoRoot, 0U, true, isolatedKey);
            DiagnosticsWindow dw = new DiagnosticsWindow(mw);
            try
            {
                mw.AttachSubWindowsForTest(dw);
                DriverStatusSnapshot snap = BuildSyntheticHybridSnapshot(ctlExe, "ASIO", true);
                mw.ApplyStatusToUi(snap);

                int leaseReleaseCalls = 0;
                int stopRunnerCalls = 0;
                Action<bool> capturedFinishStop = null;
                mw.AcquireTelemetryLeaseForTest = delegate
                {
                    return new TelemetryLeaseAcquireResult { Status = TelemetryLeaseAcquireStatus.Acquired };
                };
                mw.ReleaseTelemetryLeaseForTest = delegate { leaseReleaseCalls++; };
                mw.StopTelemetryRunnerForTest = delegate(Action<bool> finishCb)
                {
                    stopRunnerCalls++;
                    capturedFinishStop = finishCb;
                };

                // 1. Default OFF mode: minimizing DiagnosticsWindow / MainWindow is a 100% no-op
                int logBeforeOff = mw.OperationLogCountForTest;
                dw.WindowState = WindowState.Minimized;
                dw.SimulateStateChangedForTest();
                mw.WindowState = WindowState.Minimized;
                mw.OnMonitorWindowStateChanged();
                if (mw.OperationLogCountForTest != logBeforeOff || mw.IsLiveMonitorAutoStoppedByMinimize || leaseReleaseCalls != 0)
                {
                    failures.Add("Minimize in default OFF mode unexpectedly logged or mutated state.");
                }
                mw.WindowState = WindowState.Normal;
                dw.WindowState = WindowState.Normal;

                // 2. DiagnosticsWindow minimize auto-stops TelemetryLease via StateChanged + duplicate call harmless
                mw.ToggleLiveMonitorFromDiag();
                if (!mw.IsLiveMonitoringActive || !mw.IsTelemetryLeaseActive)
                {
                    failures.Add("Failed to start TelemetryLease live monitor before DiagnosticsWindow minimize test.");
                }
                int logBeforeDiagMin = mw.OperationLogCountForTest;
                dw.WindowState = WindowState.Minimized;
                dw.SimulateStateChangedForTest(); // dispatches DiagnosticsWindow.StateChanged -> OnMonitorWindowStateChanged
                if (!mw.IsLiveMonitorVisibilityMinimized() ||
                    mw.IsLiveMonitoringActive ||
                    mw.IsTelemetryLeaseActive ||
                    leaseReleaseCalls != 1 ||
                    !mw.IsLiveMonitorAutoStoppedByMinimize ||
                    mw.CurrentLiveMonitorReadout.IndexOf("最小化により静音復帰", StringComparison.Ordinal) < 0 ||
                    dw.LiveStripText.IndexOf("最小化により静音復帰", StringComparison.Ordinal) < 0)
                {
                    failures.Add("DiagnosticsWindow minimize failed to auto-stop TelemetryLease cleanly (live=" + mw.IsLiveMonitoringActive + ", lease=" + mw.IsTelemetryLeaseActive + ", rel=" + leaseReleaseCalls + ", strip='" + dw.LiveStripText + "').");
                }
                int logAfterDiagMin = mw.OperationLogCountForTest;
                if (logAfterDiagMin <= logBeforeDiagMin)
                {
                    failures.Add("DiagnosticsWindow minimize did not append operation log notice.");
                }
                // Duplicate minimize event must be completely harmless
                dw.SimulateStateChangedForTest();
                mw.OnMonitorWindowStateChanged();
                if (leaseReleaseCalls != 1 || mw.OperationLogCountForTest != logAfterDiagMin)
                {
                    failures.Add("Duplicate minimize event caused extra release or duplicate log.");
                }

                // 3. ShouldAbortLiveMonitorStart while DiagnosticsWindow is minimized
                if (!mw.ShouldAbortLiveMonitorStart(dw))
                {
                    failures.Add("ShouldAbortLiveMonitorStart must return true while DiagnosticsWindow is minimized.");
                }
                mw.CompleteLiveMonitorLeaseStart(dw, new TelemetryLeaseAcquireResult { Status = TelemetryLeaseAcquireStatus.Acquired });
                if (mw.IsLiveMonitoringActive || mw.IsTelemetryLeaseActive || leaseReleaseCalls != 2)
                {
                    failures.Add("CompleteLiveMonitorLeaseStart while DiagnosticsWindow minimized did not immediately release lease.");
                }

                // 4. Duplicate minimize events during IsBusy on legacy driver NEVER double-log / double-stop
                dw.WindowState = WindowState.Normal;
                mw.ApplyStatusToUi(snap); // clears sticky alert after restore
                if (mw.IsLiveMonitorAutoStoppedByMinimize || dw.LiveStripText.IndexOf("静粛スナップショット", StringComparison.Ordinal) < 0)
                {
                    failures.Add("ApplyStatusToUi after restore did not clear sticky minimize alert (strip='" + dw.LiveStripText + "').");
                }
                stopRunnerCalls = 0;
                capturedFinishStop = null;
                mw.SetTelemetryEnabledByUserForTest(true);
                mw.SetDialogGuardStateForTest(false, false, true);
                mw.SetBusy(true);
                int logBeforeBusyMin = mw.OperationLogCountForTest;
                dw.WindowState = WindowState.Minimized;
                dw.SimulateStateChangedForTest();
                int logAfterBusyMin1 = mw.OperationLogCountForTest;
                if (mw.IsLiveMonitoringActive || !mw.IsPendingTelemetryStopAfterBusy || stopRunnerCalls != 0 ||
                    !mw.IsLiveMonitorAutoStoppedByMinimize || logAfterBusyMin1 != logBeforeBusyMin + 1)
                {
                    failures.Add("Legacy minimize during IsBusy did not defer stop or log exactly once (pending=" + mw.IsPendingTelemetryStopAfterBusy + ", logs=" + (logAfterBusyMin1 - logBeforeBusyMin) + ").");
                }
                dw.SimulateStateChangedForTest(); // duplicate while IsBusy
                mw.OnMonitorWindowStateChanged();
                if (mw.OperationLogCountForTest != logAfterBusyMin1 || stopRunnerCalls != 0)
                {
                    failures.Add("Duplicate minimize during IsBusy double-logged or double-stopped.");
                }
                mw.SetBusy(false); // drains deferred stop
                if (stopRunnerCalls != 1 || !mw.IsStopLiveMonitorInFlight)
                {
                    failures.Add("Deferred stop after minimize did not launch when BusyCount returned to 0.");
                }
                dw.SimulateStateChangedForTest(); // duplicate while _stopLiveMonitorInFlight
                mw.OnMonitorWindowStateChanged();
                if (stopRunnerCalls != 1 || mw.OperationLogCountForTest != logAfterBusyMin1)
                {
                    failures.Add("Duplicate minimize during _stopLiveMonitorInFlight double-logged or double-stopped.");
                }
                if (capturedFinishStop != null) { capturedFinishStop(true); }
                if (mw.IsStopLiveMonitorInFlight || mw.IsTelemetryEnabledByUser ||
                    !mw.IsLiveMonitorAutoStoppedByMinimize ||
                    dw.LiveStripText.IndexOf("最小化により静音復帰", StringComparison.Ordinal) < 0)
                {
                    failures.Add("Deferred stop completion failed to preserve minimize auto-stop notice (strip='" + dw.LiveStripText + "').");
                }

                // 5. MainWindow minimize: ShouldAbortLiveMonitorStart, auto-stop, OnLiveTimerTick guard, NO auto-resume, alert persists right after restore
                dw.WindowState = WindowState.Normal;
                mw.ApplyStatusToUi(snap);
                leaseReleaseCalls = 0;
                mw.ToggleLiveMonitorFromDiag();
                mw.WindowState = WindowState.Minimized;
                if (!mw.IsLiveMonitorVisibilityMinimized() || !mw.ShouldAbortLiveMonitorStart(dw))
                {
                    failures.Add("MainWindow minimize not detected by IsLiveMonitorVisibilityMinimized / ShouldAbortLiveMonitorStart.");
                }
                // Verify OnLiveTimerTick top guard stops live monitor when MainWindow is minimized
                mw.InvokeLiveTimerTickForTest();
                if (mw.IsLiveMonitoringActive || mw.IsTelemetryLeaseActive || leaseReleaseCalls != 1 || !mw.IsLiveMonitorAutoStoppedByMinimize)
                {
                    failures.Add("OnLiveTimerTick minimize guard failed to auto-stop live monitoring.");
                }
                // Verify CompleteLiveMonitorStart while MainWindow minimized aborts and triggers restore
                bool legacyAbortRestored = false;
                mw.CompleteLiveMonitorStart(dw, new CtlRunResult { ExitCode = 0 }, delegate { legacyAbortRestored = true; });
                if (mw.IsLiveMonitoringActive || !legacyAbortRestored)
                {
                    failures.Add("CompleteLiveMonitorStart while MainWindow minimized did not abort/restore.");
                }
                mw.SetTelemetryEnabledByUserForTest(false);

                // While STILL minimized, ApplyStatusToUi and RefreshTuningVisualsFromLastStatus MUST NOT prematurely clear the alert
                mw.ApplyStatusToUi(snap);
                mw.RefreshTuningVisualsFromLastStatus();
                if (!mw.IsLiveMonitorAutoStoppedByMinimize || dw.LiveStripText.IndexOf("最小化により静音復帰", StringComparison.Ordinal) < 0)
                {
                    failures.Add("Minimize alert was prematurely cleared while MainWindow was still minimized.");
                }

                // Restore MainWindow -> NO auto-resume, AND alert MUST persist right after restore!
                mw.WindowState = WindowState.Normal;
                mw.OnMonitorWindowStateChanged();
                if (mw.IsLiveMonitoringActive || mw.IsTelemetryLeaseActive ||
                    !mw.IsLiveMonitorAutoStoppedByMinimize ||
                    mw.CurrentLiveMonitorReadout.IndexOf("最小化により静音復帰", StringComparison.Ordinal) < 0 ||
                    dw.LiveStripText.IndexOf("最小化により静音復帰", StringComparison.Ordinal) < 0)
                {
                    failures.Add("After restore, live monitor either auto-resumed or lost minimize notice too early (live=" + mw.IsLiveMonitoringActive + ", strip='" + dw.LiveStripText + "').");
                }

                // 6. Subsequent RefreshTuningVisualsFromLastStatus() (preset/custom/tune apply) clears sticky alert back to quiet snapshot banner!
                snap.Tuning.SimdMode = "no-simd";
                mw.RefreshTuningVisualsFromLastStatus();
                if (mw.IsLiveMonitorAutoStoppedByMinimize ||
                    mw.CurrentLiveMonitorReadout.IndexOf("自動停止", StringComparison.Ordinal) >= 0 ||
                    dw.LiveStripText.IndexOf("静粛スナップショット", StringComparison.Ordinal) < 0 ||
                    dw.LiveStripText.IndexOf("SIMD=no-simd", StringComparison.Ordinal) < 0)
                {
                    failures.Add("RefreshTuningVisualsFromLastStatus after restore did not clear sticky alert back to quiet snapshot banner (strip='" + dw.LiveStripText + "').");
                }

                // 7. Subsequent ApplyStatusToUi(snap) ALSO clears sticky alert back to quiet snapshot banner!
                mw.ToggleLiveMonitorFromDiag();
                mw.WindowState = WindowState.Minimized;
                mw.OnMonitorWindowStateChanged();
                mw.WindowState = WindowState.Normal;
                if (!mw.IsLiveMonitorAutoStoppedByMinimize)
                {
                    failures.Add("MainWindow OnMonitorWindowStateChanged failed to set minimize alert.");
                }
                snap.Tuning.SimdMode = "sse2-nt";
                mw.ApplyStatusToUi(snap);
                if (mw.IsLiveMonitorAutoStoppedByMinimize ||
                    dw.LiveStripText.IndexOf("静粛スナップショット", StringComparison.Ordinal) < 0 ||
                    dw.LiveStripText.IndexOf("SIMD=sse2-nt", StringComparison.Ordinal) < 0)
                {
                    failures.Add("ApplyStatusToUi after restore did not clear sticky alert back to quiet snapshot banner (strip='" + dw.LiveStripText + "').");
                }
            }
            finally
            {
                mw.StopTelemetryRunnerForTest = null;
                mw.AcquireTelemetryLeaseForTest = null;
                mw.ReleaseTelemetryLeaseForTest = null;
                mw.SetDialogGuardStateForTest(false, true, false);
            }

            if (failures.Count == before)
            {
                Console.WriteLine("[PASS] Minimize auto-stop (Diag/Main, IsBusy duplicate guard, ShouldAbort, tick guard, no auto-resume, sticky-alert reset) OK");
            }
        }
    }

    // =========================================================================
    // Application Entry Point (WPF + Single-Instance + --self-test + --dump-previews)
    // =========================================================================
    internal static class Program
    {
        private const string SingleInstanceMutexName = @"Local\NUDDC_UNOFFICIAL_CONTROL_PANEL_SINGLE_INSTANCE";
        private const string ShowMeWindowMsgName = "NUDDC_UNOFFICIAL_CONTROL_PANEL_SHOW_ME";

        [STAThread]
        private static int Main(string[] args)
        {
            NativeMethods.EnableDpiAwareness();

            if (args != null)
            {
                for (int i = 0; i < args.Length; i++)
                {
                    if (string.Equals(args[i], "--self-test", StringComparison.OrdinalIgnoreCase))
                    {
                        return SelfTestRunner.Run();
                    }
                    if (string.Equals(args[i], "--dump-previews", StringComparison.OrdinalIgnoreCase) && i + 1 < args.Length)
                    {
                        return PreviewDumper.DumpAll(args[i + 1]);
                    }
                }
            }

            uint showMeMsg = NativeMethods.RegisterWindowMessage(ShowMeWindowMsgName);
            bool createdNew;
            using (Mutex singleInstanceMutex = new Mutex(true, SingleInstanceMutexName, out createdNew))
            {
                if (!createdNew)
                {
                    if (showMeMsg != 0U)
                    {
                        NativeMethods.AllowSetForegroundWindow(NativeMethods.ASFW_ANY);
                        NativeMethods.PostMessage(NativeMethods.HWND_BROADCAST, showMeMsg, IntPtr.Zero, IntPtr.Zero);
                    }
                    return 0;
                }

                Application app = new Application();
                app.ShutdownMode = ShutdownMode.OnMainWindowClose;
                string repoRoot = PathResolver.FindRepoRoot();
                MainWindow mainWindow = new MainWindow(repoRoot, showMeMsg, false);
                app.Run(mainWindow);
                return 0;
            }
        }
    }
}
