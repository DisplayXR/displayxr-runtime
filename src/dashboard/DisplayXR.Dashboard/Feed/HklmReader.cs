// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.Collections.Generic;
using DisplayXR.Dashboard.Model;
using Microsoft.Win32;

namespace DisplayXR.Dashboard.Feed;

/// <summary>
/// HKLM, 64-bit view, opened read-only (the Dashboard runs as the user and never writes there).
/// Windows only; every call returns "missing" elsewhere or on any error.
/// </summary>
public sealed class HklmReader : IHklmReader
{
    public static readonly HklmReader Instance = new();

    private static RegistryKey? Open(string key)
    {
        if (!OperatingSystem.IsWindows()) return null;
        try
        {
            using var hklm = RegistryKey.OpenBaseKey(RegistryHive.LocalMachine, RegistryView.Registry64);
            return hklm.OpenSubKey(key, writable: false);
        }
        catch (Exception) { return null; }
    }

    public string? String(string key, string name)
    {
        using var k = Open(key);
        try { return k?.GetValue(name) as string; }
        catch (Exception) { return null; }
    }

    public int? Dword(string key, string name)
    {
        using var k = Open(key);
        try { return k?.GetValue(name) is int v && k.GetValueKind(name) == RegistryValueKind.DWord ? v : null; }
        catch (Exception) { return null; }
    }

    public IReadOnlyList<string> ValueNames(string key)
    {
        using var k = Open(key);
        try { return k?.GetValueNames() ?? Array.Empty<string>(); }
        catch (Exception) { return Array.Empty<string>(); }
    }
}
