// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.IO;
using System.Linq;
using System.Text.Json.Nodes;
using System.Threading;
using System.Threading.Tasks;
using DisplayXR.Dashboard.Feed;
using DisplayXR.Dashboard.Model;
using Xunit;

namespace DisplayXR.Dashboard.Tests;

/// <summary>
/// A newer build of something an installed item needs (dxr-get.md § Updating a present prerequisite):
/// offered on the item's row, done only when asked for, and never called done when it is not.
/// </summary>
public class PrerequisiteUpdateTests
{
    private const string Name = "Leia conversion runtime";
    private static readonly string Sha = new('a', 64);

    private static CatalogItem Item(string state = "current", bool incomplete = false, bool accepted = true, string update = "default",
                                    bool compatible = true, bool met = true)
    {
        if (update == "default")
            update = $$"""
                ,"update":{"installed":"0.5.2-rc6","available":"0.5.2-rc8","incomplete":{{Json(incomplete)}},"size":293601280,
                "download":293601280,"needs_acceptance":{{Json(!accepted)}}}
                """;
        string json = $$"""
            {"schema":2,"items":[{"id":"leia-conversion","name":"DXR Leia Conversion","class":"conversion_provider",
              "registered_id":"leia-conversion","publisher":"displayxr","installed":"0.4.0","available":"0.4.0","state":"{{state}}",
              "installable":true,"receipt":true,"compatible":{{Json(compatible)}},"size":9437184,"download":0,
              "prerequisites":[{"name":"{{Name}}","met":{{Json(met)}},"installable":true,"action":"none",
                "terms_url":"https://example.com/EULA.txt","terms_sha256":"{{Sha}}","terms_accepted":{{Json(accepted)}},
                "needs_acceptance":false{{update}}}]}]}
            """;
        Assert.True(CatalogList.TryParse(json, out var list));
        return Assert.Single(list!.Items);
    }

    private static string Json(bool b) => b ? "true" : "false";

    private static ComponentRow Installed(CatalogItem i, bool stale = false) =>
        new("k", new ComponentItem(i.Name, Level.Ok, Array.Empty<(string, Level)>(), Array.Empty<string>(), State: PlainState.Ready), i,
            i.OffersUpdate ? RowStatus.UpdateAvailable : RowStatus.Installed, stale);

    [Fact]
    public void TheOffer_IsOnTheRow_InWords_AndCounted()
    {
        var i = Item();
        Assert.Equal(CatalogAction.UpdatePrerequisite, i.Action);
        Assert.False(i.HasUpdate); // the item itself is current
        Assert.Equal("0.4.0 installed", i.VersionText);
        var row = Installed(i);
        Assert.Equal(("Update available", Level.Info), row.StatusChip);
        Assert.Equal($"{Name}: 0.5.2-rc6 installed · 0.5.2-rc8 available.", row.PrereqUpdateLine);
        Assert.True(row.Shows(RowFilter.Updates));
        Assert.Equal(1, ComponentRows.Updates(new CatalogList(2, new[] { i })));
        Assert.Equal(PlainStates.Chip(PlainState.Ready), row.Face.State); // it works as it is
        var p = Assert.Single(i.Prerequisites);
        Assert.Equal(("Update available", Level.Info), p.Chip);
        Assert.Equal("0.5.2-rc6 installed · 0.5.2-rc8 available (280 MB).", p.NextStep);
        // A row kept from an earlier read offers nothing, and claims nothing.
        var stale = Installed(i, stale: true);
        Assert.Equal(CatalogAction.None, stale.Action);
        Assert.Null(stale.PrereqUpdateLine);
    }

    [Fact]
    public void TheJoinedRow_HasTheStatus()
    {
        var section = new ComponentSection("conversion_providers", "2D to 3D", "", 0, 0, "", Array.Empty<ComponentItem>());
        var rows = ComponentRows.Join(new[] { section }, new CatalogSource(new CatalogList(2, new[] { Item() }), false, true)).SelectMany(g => g.Rows);
        Assert.Equal(RowStatus.UpdateAvailable, Assert.Single(rows).Status);
    }

    [Theory]
    [InlineData("")] // an older engine, or nothing newer
    [InlineData(",\"update\":null")]
    [InlineData(",\"update\":{}")]
    [InlineData(",\"update\":{\"installed\":\"0.5.2-rc6\"}")]
    public void NoOffer_WhenTheEngineMakesNone(string update)
    {
        var i = Item(update: update);
        Assert.Equal(CatalogAction.None, i.Action);
        Assert.False(i.OffersUpdate);
        Assert.Null(Installed(i).PrereqUpdateLine);
        Assert.Equal("Ready on this machine.", Assert.Single(i.Prerequisites).NextStep);
    }

    [Fact]
    public void TheItemsOwnWorkComesFirst_AndNeverAsksForThePrerequisitesUpdate()
    {
        Assert.Equal(CatalogAction.Update, Item(state: "outdated").Action);
        Assert.Equal(CatalogAction.Install, Item(state: "not_installed").Action);
        Assert.Equal(CatalogAction.None, Item(compatible: false).Action);
        Assert.Equal(CatalogAction.None, Item(met: false).Action);
        const string flag = "--update-prerequisites";
        Assert.DoesNotContain(flag, CatalogCommands.For(CatalogVerb.Update, Item(state: "outdated")).Args);
        Assert.DoesNotContain(flag, CatalogCommands.For(CatalogVerb.Install, Item(state: "not_installed")).Args);
        Assert.DoesNotContain(flag, CatalogCommands.For(CatalogVerb.Install, Item()).Args);
        Assert.DoesNotContain(flag, CatalogCommands.For(CatalogVerb.Uninstall, Item()).Args);
        Assert.Equal(CatalogCommands.Install("leia-conversion").Args.Append(flag), CatalogCommands.For(CatalogVerb.Update, Item()).Args);
        // The item's own update does not ask for the licence of something it leaves alone.
        Assert.Empty(Item(state: "outdated", accepted: false).LicencesFor(CatalogVerb.Update));
    }

    [Fact]
    public void ItsLicence_IsAskedFor_InWordsOfAnUpdate()
    {
        Assert.Empty(Item(accepted: true).LicencesFor(CatalogVerb.Update)); // this text was accepted on this machine
        var i = Item(accepted: false);
        var need = i.LicencesFor(CatalogVerb.Update);
        Assert.Equal(Name, Assert.Single(need).Name);
        var m = new LicenceDialogModel(i.Name, need, prerequisitesOnly: true, updating: true);
        Assert.Equal("Update", m.InstallText);
        Assert.Equal($"Accept and update {Name}", m.InstallName);
        Assert.StartsWith($"Update {Name}, which", m.Intro);
        Assert.NotNull(need[0].Terms);
        Assert.Contains("before it is updated", need[0].TermsLine(i.Name));
        var declined = DashboardContext.LicenceDeclined(i);
        Assert.Contains($"{Name} was not updated", declined.Text);
        Assert.Contains("stays as it is", declined.Text);
        // Exit 44 from the elevated run, whose output cannot be read: the row says what to accept.
        Assert.Equal(need, CatalogService.AcceptanceFromPlan(null, i));
    }

    [Fact]
    public void AnUpdateThatDidNotFinish_IsSaid_AndOfferedAgain()
    {
        var i = Item(incomplete: true);
        Assert.Equal(CatalogAction.UpdatePrerequisite, i.Action);
        var row = Installed(i);
        Assert.Contains("did not finish", row.PrereqUpdateLine);
        Assert.Contains("Try again", row.PrereqUpdateLine);
        Assert.Equal(PlainStates.Chip(PlainState.NeedsAttention), row.Face.State); // never "Ready"
        Assert.Equal(("Update not finished", Level.Warn), Assert.Single(i.Prerequisites).Chip);
    }

    [Fact]
    public void OnlyTheEnginesSuccess_IsCalledOne()
    {
        var i = Item();
        Assert.Equal($"{Name} is up to date", CatalogExit.DescribeFor(CatalogVerb.Update, CatalogExit.Ok, i).Title);
        for (int code = 1; code < 70; code++)
        {
            var o = CatalogExit.DescribeFor(CatalogVerb.Update, code, i);
            Assert.Equal(code == CatalogExit.TermsNotRecorded, o.Ok);
            if (o.Ok) continue;
            Assert.DoesNotContain("up to date", o.Title + o.Text);
            Assert.DoesNotContain("is installed", o.Title + o.Text);
            Assert.DoesNotContain(i.Name + " ", o.Title); // the item is as it was
        }
        var busy = CatalogExit.DescribeFor(CatalogVerb.Update, CatalogExit.InUse, i);
        Assert.Contains("Nothing was changed", busy.Text);
        foreach (int code in new[] { CatalogExit.InstallerFailed, CatalogExit.NotUpdated })
        {
            var o = CatalogExit.DescribeFor(CatalogVerb.Update, code, i);
            Assert.Equal($"{Name} was not updated", o.Title);
            Assert.DoesNotContain("Nothing", o.Text); // that is not known
        }
    }

    /// <summary>The fixture file's item through the real service: offered, accepted, updated, gone; or failed and offered again.</summary>
    [Theory]
    [InlineData(0)]
    [InlineData(CatalogExit.InUse)]
    [InlineData(CatalogExit.InstallerFailed)]
    [InlineData(CatalogExit.NotUpdated)]
    public async Task ThroughTheService(int exit)
    {
        var doc = JsonNode.Parse(File.ReadAllText(TestData.Path("catalog-list.json")))!;
        if (exit != 0)
            foreach (var n in doc["items"]!.AsArray().Where(n => n!["id"]!.GetValue<string>() == "leia-conversion")) n!["fixture_exit"] = exit;
        string file = Path.GetTempFileName();
        try
        {
            File.WriteAllText(file, doc.ToJsonString());
            var engine = new FixtureCatalogEngine(file, TimeSpan.Zero);
            var service = new CatalogService(engine, new NoCli());
            async Task<CatalogItem> Read() => (await service.ListAsync(CancellationToken.None)).List!.Find("leia-conversion")!;
            var i = await Read();
            Assert.Equal(CatalogAction.UpdatePrerequisite, i.Action);
            var need = Assert.Single(i.LicencesFor(CatalogVerb.Update));
            var refused = await service.RunAsync(CatalogVerb.Update, i, _ => { }, CancellationToken.None);
            Assert.Equal(CatalogExit.NeedsAcceptance, refused.ExitCode);
            Assert.Equal(Name, Assert.Single(refused.AcceptanceNeeded!).Name);

            var o = await service.RunAsync(CatalogVerb.Update, i, _ => { }, CancellationToken.None,
                                           new[] { new TermsAcceptance(need.Name, need.TermsSha256!) });
            Assert.Equal(exit, o.ExitCode);
            Assert.Equal(exit == 0, o.Ok);
            var after = await Read();
            Assert.Equal(exit == 0 ? CatalogAction.None : CatalogAction.UpdatePrerequisite, after.Action);
            Assert.Equal(exit is CatalogExit.InstallerFailed or CatalogExit.NotUpdated, after.UpdatablePrerequisite?.Update!.Incomplete ?? false);
        }
        finally { File.Delete(file); }
    }

    private sealed class NoCli : IProcessSource
    {
        public IWatchProcess StartWatch(Action<string> onLine, Action<int?> onExit, Action<string> onNote) => throw new NotSupportedException();
        public Task<CliResult> RunAsync(CliArgs args, TimeSpan timeout, CancellationToken cancel = default) =>
            Task.FromResult(new CliResult(0, "", "", false, null));
    }
}
