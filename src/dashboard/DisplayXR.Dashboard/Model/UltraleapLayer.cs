// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.Collections.Generic;
using System.Linq;

namespace DisplayXR.Dashboard.Model;

/// <summary>Reads HKLM (64-bit view), never writes. Injected so tests never touch the real registry.</summary>
public interface IHklmReader
{
    /// <summary>A string value; null when the key or value is missing or not a string.</summary>
    string? String(string key, string name);

    /// <summary>A DWORD value; null when the key or value is missing or not a DWORD.</summary>
    int? Dword(string key, string name);

    /// <summary>The value names of a key; empty when the key is missing.</summary>
    IReadOnlyList<string> ValueNames(string key);
}

/// <summary>
/// Ultraleap's implicit OpenXR layer, switched back on behind DXR Ultraleap Hands' back. Its own
/// installer (displayxr-ultraleap, <c>UlCheckImplicitLayer</c>) turns the layer off (the implicit-layer
/// DWORD = 1) when the user chooses so, and records the value it changed as
/// <c>HKLM\Software\DisplayXR\Plugins\Ultraleap</c> <c>DisabledUltraleapLayer</c>. Ultraleap's own
/// installer (a fresh install, a repair, its updater) sets the layer back to 0, which puts the camera in
/// head-mounted mode and swaps the hands of a camera on the desk. This only reads; the fix is the item's
/// own installer once more (<see cref="VendorFinish"/>, <c>install ultraleap --again</c>), elevated by
/// the engine like any install.
/// </summary>
public static class UltraleapLayer
{
    public const string ItemId = "ultraleap";
    public const string OwnKey = @"Software\DisplayXR\Plugins\Ultraleap";
    public const string RecordValue = "DisabledUltraleapLayer";
    public const string LayerKey = @"SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit";
    public const string KhronosKey = @"SOFTWARE\Khronos\OpenXR\1";
    private const string LayerMarker = "UltraleapHandTracking";

    /// <summary>The row's sentence while the layer is back on.</summary>
    public const string Line = "Ultraleap's software turned its OpenXR layer back on, which swaps the hands of a camera on the desk.";

    /// <summary>
    /// True when the layer the user had turned off is on again and the item's installer, run once
    /// more, would turn it off. All of:
    /// <list type="bullet">
    /// <item>Windows (the layer and the record exist only there);</item>
    /// <item><c>DisabledUltraleapLayer</c> is recorded: the user chose "off". Not recorded (chose
    /// "keep", or DisplayXR was not the active runtime at install) = nothing to say;</item>
    /// <item>an Ultraleap implicit-layer value reads 0 (enabled): the recorded one, or another
    /// <c>UltraleapHandTracking</c> value (Ultraleap moved its manifest). A missing value is not
    /// "on": the OpenXR loader only loads implicit layers registered there, so a manifest file on
    /// disk without its value is not loaded;</item>
    /// <item>DisplayXR is the machine's active OpenXR runtime: the item's silent installer decides
    /// "off" from exactly that, so otherwise running it again would leave the layer on.</item>
    /// </list>
    /// Any read failure counts as "nothing to say".
    /// </summary>
    public static bool IsBackOn(bool isWindows, IHklmReader? reg)
    {
        if (!isWindows || reg is null) return false;
        try
        {
            string? recorded = reg.String(OwnKey, RecordValue);
            if (string.IsNullOrWhiteSpace(recorded)) return false;
            string? active = reg.String(KhronosKey, "ActiveRuntime");
            if (active is null || active.IndexOf("DisplayXR", StringComparison.OrdinalIgnoreCase) < 0) return false;
            var names = reg.ValueNames(LayerKey)
                .Where(n => n.IndexOf(LayerMarker, StringComparison.OrdinalIgnoreCase) >= 0)
                .Append(recorded)
                .Distinct(StringComparer.OrdinalIgnoreCase);
            return names.Any(n => reg.Dword(LayerKey, n) == 0);
        }
        catch (Exception)
        {
            return false;
        }
    }

    /// <summary>
    /// The last step to offer on the item: its own installer once more. The prerequisite is the one
    /// the catalog lists for Ultraleap's software (met, so it carries no download offer of its own).
    /// </summary>
    public static VendorFinish Finish(CatalogItem item)
    {
        var p = item.Prerequisites.FirstOrDefault(q => q.Name.Contains("Ultraleap", StringComparison.OrdinalIgnoreCase))
                ?? new CatalogPrereq("Ultraleap tracking software", true, false, null);
        return new VendorFinish(item, p, new VendorSetup("ultraleap-tracking", "Ultraleap", "", 1, "")) { LayerBackOn = true };
    }
}
