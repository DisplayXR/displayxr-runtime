// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using DisplayXR.Dashboard.Feed;
using DisplayXR.Dashboard.Model;
using Xunit;

namespace DisplayXR.Dashboard.Tests;

/// <summary>
/// Ultraleap's own installer switched its OpenXR layer back on after DXR Ultraleap Hands turned it off:
/// the row says so and offers the item's own installer once more. Read from a fake registry.
/// </summary>
public class UltraleapLayerTests
{
    private const string Manifest = @"C:\Program Files\Ultraleap\OpenXR\UltraleapHandTracking.json";
    private const string DxrRuntime = @"C:\Program Files\DisplayXR\Runtime\DisplayXR_win64.json";

    private sealed class FakeHklm : IHklmReader
    {
        public readonly Dictionary<(string, string), object> Values = new();
        public bool Throws;

        public string? String(string key, string name) =>
            Throws ? throw new UnauthorizedAccessException() : Values.TryGetValue((key, name), out var v) ? v as string : null;

        public int? Dword(string key, string name) =>
            Throws ? throw new UnauthorizedAccessException() : Values.TryGetValue((key, name), out var v) && v is int i ? i : null;

        public IReadOnlyList<string> ValueNames(string key) =>
            Values.Keys.Where(k => k.Item1 == key).Select(k => k.Item2).ToArray();
    }

    /// <param name="recorded">DisabledUltraleapLayer written by the item's installer (the user chose "off").</param>
    /// <param name="layer">The implicit-layer DWORD; null = no value.</param>
    private static FakeHklm Reg(bool recorded, int? layer, string active = DxrRuntime)
    {
        var r = new FakeHklm();
        if (recorded) r.Values[(UltraleapLayer.OwnKey, UltraleapLayer.RecordValue)] = Manifest;
        if (layer is { } l) r.Values[(UltraleapLayer.LayerKey, Manifest)] = l;
        r.Values[(UltraleapLayer.KhronosKey, "ActiveRuntime")] = active;
        return r;
    }

    private static ComponentRow HandsRow(bool backOn, PlainState state = PlainState.Ready, bool stale = false)
    {
        var item = VendorSetupTests.Row(VendorSetupTests.List(met: true)).Item;
        return new ComponentRow("input_provider:ultraleap",
            new ComponentItem("DXR Ultraleap Hands", Level.Ok, Array.Empty<(string, Level)>(), Array.Empty<string>(), State: state),
            item, RowStatus.Installed, stale) { UltraleapLayerBackOn = backOn };
    }

    [Fact]
    public void RecordedAndBackOn_NeedsAttention_WithTheFinishButton()
    {
        Assert.True(UltraleapLayer.IsBackOn(true, Reg(recorded: true, layer: 0)));
        var row = HandsRow(UltraleapLayer.IsBackOn(true, Reg(recorded: true, layer: 0)));
        Assert.Equal(PlainStates.Chip(PlainState.NeedsAttention), row.Face.State);
        Assert.Equal("Ultraleap's software turned its OpenXR layer back on, which swaps the hands of a camera on the desk.", row.MissingLine);
        var left = Assert.IsType<VendorFinish>(row.SetupLeft);
        Assert.Equal("Finish setting up DXR Ultraleap Hands", left.ButtonText);
        Assert.Equal("ultraleap", left.Item.Id);
        Assert.True(left.LayerBackOn);
    }

    [Fact]
    public void RecordedAndOff_IsReady()
    {
        Assert.False(UltraleapLayer.IsBackOn(true, Reg(recorded: true, layer: 1)));
        var row = HandsRow(false);
        Assert.Equal(PlainStates.Chip(PlainState.Ready), row.Face.State);
        Assert.Null(row.MissingLine);
        Assert.Null(row.SetupLeft);
    }

    [Fact]
    public void NotRecorded_IsLeftAlone_EvenWithTheLayerOn()
    {
        // The user chose "keep", or DisplayXR was not the active runtime at install.
        Assert.False(UltraleapLayer.IsBackOn(true, Reg(recorded: false, layer: 0)));
    }

    [Fact]
    public void NotWindows_SaysNothing()
    {
        Assert.False(UltraleapLayer.IsBackOn(false, Reg(recorded: true, layer: 0)));
        Assert.False(UltraleapLayer.IsBackOn(true, null));
    }

    [Fact]
    public void AMissingValue_IsNotOn_TheLoaderOnlyLoadsRegisteredLayers()
    {
        Assert.False(UltraleapLayer.IsBackOn(true, Reg(recorded: true, layer: null)));
    }

    [Fact]
    public void AnotherUltraleapLayerValue_On_Counts()
    {
        // Ultraleap moved its manifest: the recorded name is gone, a new one reads 0.
        var r = Reg(recorded: true, layer: null);
        r.Values[(UltraleapLayer.LayerKey, @"D:\Ultraleap\OpenXR\UltraleapHandTracking.json")] = 0;
        r.Values[(UltraleapLayer.LayerKey, @"C:\Other\SomeOtherLayer.json")] = 0;
        Assert.True(UltraleapLayer.IsBackOn(true, r));
        r.Values[(UltraleapLayer.LayerKey, @"D:\Ultraleap\OpenXR\UltraleapHandTracking.json")] = 1;
        Assert.False(UltraleapLayer.IsBackOn(true, r)); // another vendor's layer is none of this
    }

    [Fact]
    public void AnotherActiveRuntime_SaysNothing_TheSilentInstallerWouldKeepTheLayer()
    {
        Assert.False(UltraleapLayer.IsBackOn(true, Reg(recorded: true, layer: 0, active: @"C:\Other\other_runtime.json")));
        var none = Reg(recorded: true, layer: 0);
        none.Values.Remove((UltraleapLayer.KhronosKey, "ActiveRuntime"));
        Assert.False(UltraleapLayer.IsBackOn(true, none));
    }

    [Fact]
    public void AReadError_SaysNothing()
    {
        var r = Reg(recorded: true, layer: 0);
        r.Throws = true;
        Assert.False(UltraleapLayer.IsBackOn(true, r));
    }

    [Fact]
    public void OnlyTheHandsRow_OnlyInstalled_NeverFromAnEarlierRead()
    {
        Assert.Null(HandsRow(true, stale: true).SetupLeft);
        Assert.Equal(PlainStates.Chip(PlainState.InUse), HandsRow(true, PlainState.InUse).Face.State); // working: not contradicted
        var notInstalled = VendorSetupTests.Row(VendorSetupTests.List(met: true, installed: false)).Item;
        Assert.Null(new ComponentRow("k", null, notInstalled, RowStatus.Available) { UltraleapLayerBackOn = true }.SetupLeft);
        var other = VendorSetupTests.Row(VendorSetupTests.List(met: true).Replace("\"id\":\"ultraleap\"", "\"id\":\"other\"")).Item;
        Assert.Null(new ComponentRow("k", null, other, RowStatus.Installed) { UltraleapLayerBackOn = true }.SetupLeft);
        // Ultraleap's software missing: that sentence and its button come first.
        var missing = VendorSetupTests.Row(VendorSetupTests.List(met: false)).Item;
        var m = new ComponentRow("k", null, missing, RowStatus.Installed) { UltraleapLayerBackOn = true };
        Assert.Null(m.SetupLeft);
        Assert.StartsWith("Needs ", m.MissingLine);
    }

    [Fact]
    public void Join_MarksOnlyTheHandsRow()
    {
        Assert.True(CatalogList.TryParse(VendorSetupTests.List(met: true), out var list));
        var source = new CatalogSource(list, false, true);
        var sections = new[] { new ComponentSection("input_providers", "input_providers", "", 0, 0, "", Array.Empty<ComponentItem>()) };
        var row = ComponentRows.Join(sections, source, null, ultraleapLayerBackOn: true)
            .SelectMany(g => g.Rows).Single(r => r.Catalog?.Id == "ultraleap");
        Assert.True(row.UltraleapLayerBackOn);
        Assert.False(ComponentRows.Join(sections, source).SelectMany(g => g.Rows).Single(r => r.Catalog?.Id == "ultraleap").UltraleapLayerBackOn);
    }

    [Fact]
    public async Task TheButton_RunsTheItemsInstallerAgain_AndSaysWhy()
    {
        var e = new VendorSetupTests.Engine { After = VendorSetupTests.List(met: true) };
        var left = HandsRow(true).SetupLeft!;
        var o = await new CatalogService(e, new VendorSetupTests.NoCli()).FinishVendorSetupAsync(left, e.Phases.Add, CancellationToken.None);
        Assert.True(o.Ok);
        Assert.Equal(new[] { "install", "ultraleap", "--again", "--yes", "--json", "--no-runtime" }, Assert.Single(e.Elevated).Args);
        Assert.Empty(e.Detached); // Ultraleap's installer is not opened
        Assert.Contains(e.Phases, p => p.Contains("turn Ultraleap's OpenXR layer off"));

        e.FinishResult = new ElevatedResult(ElevatedEnd.Exited, CatalogExit.InstallerFailed);
        var failed = await new CatalogService(e, new VendorSetupTests.NoCli()).FinishVendorSetupAsync(left, _ => { }, CancellationToken.None);
        Assert.False(failed.Ok);
        Assert.Same(left, failed.Finish); // the button stays on the message
        Assert.Contains(UltraleapLayer.Line, failed.Text);
    }
}
