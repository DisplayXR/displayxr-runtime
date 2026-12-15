// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.IO;
using System.Linq;

namespace DisplayXR.Dashboard.Feed;

/// <summary>
/// How far <c>dxr-get vendor-setup</c> is, read from the files it works on (dxr-get.md § A vendor's
/// own installer): the growing <c>*.part</c>, then the whole file in this run's own <c>run-*</c>
/// folder. For the progress bar only: how it ended is never judged from here.
/// </summary>
public sealed class VendorDownload
{
    private readonly string _dir;
    private readonly long _size;
    private readonly DateTime _since;
    private bool _opened;

    public VendorDownload(long size, DateTime startedUtc, string? dir = null)
    {
        _size = size;
        _since = startedUtc.AddSeconds(-2);
        _dir = dir ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "DisplayXR", "VendorSetup");
    }

    /// <param name="Done">Bytes so far; null: not known.</param>
    /// <param name="Opened">The download is complete and the installer's turn has come.</param>
    public readonly record struct State(long? Done, bool Opened);

    public State Look()
    {
        if (_opened) return new(_size, true);
        try
        {
            var dir = new DirectoryInfo(_dir);
            if (!dir.Exists) return default;
            // A folder an earlier run left behind is not this run's.
            _opened = dir.EnumerateDirectories("run-*").Any(d => d.CreationTimeUtc >= _since && d.EnumerateFiles("*.exe").Any());
            if (_opened) return new(_size, true);
            // A new FileInfo asks for the size now; the one from the listing can be old while the file grows.
            var part = dir.EnumerateFiles("*.part").Select(f => new FileInfo(f.FullName)).OrderByDescending(f => f.LastWriteTimeUtc).FirstOrDefault();
            return new(part is null ? null : Math.Min(part.Length, _size), false);
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { return default; }
    }
}
