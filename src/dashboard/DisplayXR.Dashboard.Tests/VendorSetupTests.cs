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
/// A vendor's own installer (dxr-get.md § A vendor's own installer): offered only when the engine
/// offers it, run as this user and never elevated, and never called installed unless it is there.
/// </summary>
public class VendorSetupTests
{
    private const string Offer = """
        ,"vendor_setup":{"id":"ultraleap-tracking","vendor":"Ultraleap","version":"6.2.0","size":629594088,"after":"Connect the camera once while this PC is online."}
        """;

    internal static string List(bool met, string offer = Offer, bool installed = true) => $$"""
        {"schema":2,"items":[{"id":"ultraleap","name":"DXR Ultraleap Hands","class":"input_provider","registered_id":"ultraleap",
          "publisher":"displayxr","installed":{{(installed ? "\"0.2.3\"" : "null")}},"available":"0.2.3","state":"{{(installed ? "current" : "missing")}}","installable":true,"receipt":true,
          "compatible":true,"size":1,"download":0,"prerequisites":[{"name":"Ultraleap tracking software","met":{{(met ? "true" : "false")}},
          "installable":false,"action":"none","info_url":"https://www.ultraleap.com/downloads/"{{offer}}}]}]}
        """;

    internal static (CatalogItem Item, CatalogPrereq Prereq) Row(string json)
    {
        Assert.True(CatalogList.TryParse(json, out var list));
        var i = Assert.Single(list!.Items);
        return (i, Assert.Single(i.Prerequisites));
    }

    [Fact]
    public void TheOffer_SaysWhoseSoftware_HowBig_AndWhoseLicence()
    {
        var (item, p) = Row(List(met: false));
        var v = p.VendorSetup!;
        Assert.Equal("Download and install Ultraleap's software (600 MB)\nUltraleap's installer will ask you to accept its licence", v.ButtonText);
        Assert.Contains("not part of DisplayXR", v.About);
        // The item's own install is as it was: it neither includes this nor asks for a licence.
        Assert.Equal(CatalogAction.None, item.Action);
        Assert.Null(item.MissingPrerequisite);
        Assert.Empty(LicenceGate.Needed(item.Prerequisites));
    }

    [Fact]
    public void NoOffer_FromAnOlderEngine_OrWhenPresent_OrMalformed()
    {
        var (_, old) = Row(List(met: false, offer: ""));
        Assert.Null(old.VendorSetup);
        Assert.Equal("Get it from www.ultraleap.com, then come back.", old.NextStep);
        Assert.Null(Row(List(met: true)).Prereq.VendorSetup);
        foreach (var bad in new[]
                 {
                     ",\"vendor_setup\":null", ",\"vendor_setup\":\"x\"", ",\"vendor_setup\":{}", Offer.Replace("ultraleap-tracking", "--catalog"),
                     Offer.Replace("\"Ultraleap\"", "\"\""), Offer.Replace("629594088", "0"),
                 })
            Assert.Null(Row(List(met: false, offer: bad)).Prereq.VendorSetup);
        // Installed silently with the item: the engine's way, not this one.
        Assert.Null(Row(List(met: false).Replace("\"installable\":false", "\"installable\":true")).Prereq.VendorSetup);
    }

    private static ComponentRow InstalledRow(string json, PlainState state, bool stale = false) =>
        new("ultraleap", new ComponentItem("DXR Ultraleap Hands", Level.Ok, Array.Empty<(string, Level)>(), Array.Empty<string>(), State: state),
            Row(json).Item, RowStatus.Installed, stale);

    [Theory]
    [InlineData(Offer)]
    [InlineData("")] // a catalog or engine with no offer: still said, with the link in Details
    public void AnInstalledItem_SaysOnItsRow_WhatItNeeds(string offer)
    {
        var row = InstalledRow(List(met: false, offer), PlainState.Ready);
        Assert.Equal("Needs Ultraleap tracking software, which is not on this PC yet.", row.MissingLine);
        Assert.Equal(offer.Length > 0, row.Missing!.VendorSetup is not null); // the row's button
        Assert.Equal(PlainStates.Chip(PlainState.NeedsAttention), row.Face.State); // not "Ready"
    }

    [Fact]
    public void ARowWithNothingMissing_IsAsItWas()
    {
        var there = InstalledRow(List(met: true), PlainState.Ready);
        Assert.Null(there.MissingLine);
        Assert.Equal(PlainStates.Chip(PlainState.Ready), there.Face.State);
        // Working anyway: never contradicted. Kept from an earlier read: nothing is claimed.
        Assert.Equal(PlainStates.Chip(PlainState.InUse), InstalledRow(List(met: false), PlainState.InUse).Face.State);
        Assert.Null(InstalledRow(List(met: false), PlainState.Ready, stale: true).MissingLine);
    }

    private static async Task<(CatalogOutcome Outcome, Engine Engine)> Run(int exit, string after, Action<Engine>? edit = null)
    {
        var e = new Engine { Exit = exit, After = after };
        edit?.Invoke(e);
        var (item, p) = Row(List(met: false));
        var o = await new CatalogService(e, new NoCli()).RunVendorSetupAsync(item, p, e.Phases.Add, CancellationToken.None);
        return (o, e);
    }

    [Fact]
    public async Task Installed_OnlyWhenItIsThere()
    {
        var (o, e) = await Run(0, List(met: true));
        Assert.True(o.Ok);
        Assert.Equal("Ultraleap tracking software is installed", o.Title);
        Assert.Equal("Connect the camera once while this PC is online.", o.Text); // nothing else to do by hand
        Assert.Equal(new[] { "vendor-setup", "ultraleap-tracking" }, Assert.Single(e.Detached).Args);

        // The engine says 0 and the list says it is not there: not installed.
        (o, _) = await Run(0, List(met: false));
        Assert.False(o.Ok);
        Assert.Equal("Ultraleap tracking software was not installed", o.Title);
    }

    // ── The last step: our own installer once more ──

    [Fact]
    public async Task AnInstalledItem_IsSetUpAgain_ThroughTheOrdinaryElevatedInstall()
    {
        var (o, e) = await Run(0, List(met: true));
        Assert.True(o.Ok);
        Assert.Null(o.Finish);
        var args = new[] { "install", "ultraleap", "--again", "--yes", "--json", "--no-runtime" };
        Assert.Equal(args, Assert.Single(e.Elevated).Args);
        Assert.Contains(e.Phases, p => p.Contains("DXR Ultraleap Hands is set up again") && p.Contains("permission for DisplayXR"));
    }

    [Fact]
    public async Task AnItemNotInstalledYet_IsNotTouched_AndIsNamedAsTheNextThing()
    {
        var e = new Engine { After = List(met: true, installed: false) };
        var (item, p) = Row(List(met: false, installed: false));
        var o = await new CatalogService(e, new NoCli()).RunVendorSetupAsync(item, p, _ => { }, CancellationToken.None);
        Assert.True(o.Ok);
        Assert.Equal("Now install DXR Ultraleap Hands. Connect the camera once while this PC is online.", o.Text);
        Assert.Empty(e.Elevated);
    }

    [Theory]
    [InlineData(ElevatedEnd.Declined, 0)] [InlineData(ElevatedEnd.StartFailed, 0)] [InlineData(ElevatedEnd.Exited, 30)]
    [InlineData(ElevatedEnd.Exited, 20)] [InlineData(ElevatedEnd.Exited, 40)] [InlineData(ElevatedEnd.Exited, -1073741819)]
    public async Task TheLastStep_DeclinedOrFailed_SaysWhatIsInstalled_WhatMayBeWrong_AndCanBeRunAgain(ElevatedEnd end, int code)
    {
        var (o, e) = await Run(0, List(met: true), x => x.FinishResult = new(end, code));
        Assert.False(o.Ok);
        Assert.Equal("Ultraleap tracking software is installed. One step is left", o.Title);
        Assert.Contains("hands may come out swapped", o.Text);
        Assert.Contains("\"Finish setting up DXR Ultraleap Hands\"", o.Text);
        e.FinishResult = null;
        var again = await new CatalogService(e, new NoCli()).FinishVendorSetupAsync(o.Finish!, _ => { }, CancellationToken.None);
        Assert.True(again.Ok);
        Assert.Single(e.Detached); // Ultraleap's installer is not opened a second time
    }

    [Fact]
    public async Task TheLastStep_IsNotDone_WhenNothingRan()
    {
        var (o, e) = await Run(0, List(met: true), x => x.UnelevatedExit = 0);
        Assert.Empty(e.Elevated);
        Assert.False(o.Ok);
        Assert.NotNull(o.Finish);
    }

    [Fact]
    public async Task TheLastStep_NeverRuns_WhenTheSoftwareIsNotThere_OrNobodyWaits()
    {
        foreach (int exit in new[] { 0, 46, 47, 48, 21 })
            Assert.Empty((await Run(exit, List(met: false))).Engine.Elevated);
        // "Stop waiting", and it ended in the background: no permission prompt out of nowhere, a button instead.
        var e = new Engine { After = List(met: true) };
        var (item, p) = Row(List(met: false));
        var o = await new CatalogService(e, new NoCli()).JudgeVendorSetupAsync(0, item, p, p.VendorSetup!);
        Assert.False(o.Ok);
        Assert.NotNull(o.Finish);
        Assert.Empty(e.Elevated);
    }

    // ── No CLI child of ours meanwhile ──

    private static (DashboardContext Ctx, FakeSource Feed, PendingCli Cli) Held(ICatalogEngine engine)
    {
        var feedSource = new FakeSource();
        var feed = new StatusFeed(feedSource, new ManualScheduler());
        feed.Hold();
        var cli = new PendingCli();
        return (new DashboardContext(feed, new CliProcessSource("no-such-cli"), cli, engine), feedSource, cli);
    }

    [Theory]
    [InlineData("ok")] [InlineData("cancelled")] [InlineData("stopped")] [InlineData("throws")]
    public async Task OurCliChildrenEnd_WhileItRuns_AndComeBack_WhateverTheEnd(string end)
    {
        var gate = new TaskCompletionSource<ElevatedResult>();
        var e = new Engine { After = List(met: end == "ok"), Gate = gate.Task };
        var (ctx, feed, cli) = Held(e);
        Assert.Equal(FeedMode.Watching, ctx.Feed.Mode);
        int before = feed.Children.Count;
        var (item, p) = Row(List(met: false));

        var run = ctx.RunVendorSetupAsync(item, p);
        Assert.Equal(FeedMode.Idle, ctx.Feed.Mode);
        Assert.True(feed.Children[^1].Stopped);
        ctx.Feed.Refresh();          // a page's Refresh, and a window coming back, start nothing
        ctx.Feed.SetPaused(true);
        ctx.Feed.SetPaused(false);
        Assert.Equal(before, feed.Children.Count);
        var asked = ctx.Cli.RunAsync(CliArgs.Words("info --json"), TimeSpan.FromSeconds(1));
        Assert.Equal(0, cli.Runs);

        if (end == "throws") gate.SetException(new InvalidOperationException("boom"));
        else gate.SetResult(end == "stopped" ? new(ElevatedEnd.StoppedWaiting, StillRunning: new TaskCompletionSource<int>().Task)
            : new(ElevatedEnd.Exited, end == "ok" ? 0 : 46));
        await run;
        Assert.Equal(FeedMode.Watching, ctx.Feed.Mode);
        Assert.Equal(before + 1, feed.Children.Count);
        await asked; // asked meanwhile: answered now, not lost
        Assert.True(cli.Runs >= 1);
        Assert.NotNull(ctx.CatalogResult);
    }

    // ── How far the download is ──

    [Fact]
    public void Progress_FollowsTheFile_ThenSaysTheInstallerIsOpen()
    {
        string dir = System.IO.Path.Combine(System.IO.Path.GetTempPath(), "dxr-vd-" + Guid.NewGuid().ToString("N"));
        try
        {
            var d = new VendorDownload(1000, DateTime.UtcNow, dir);
            Assert.Equal(new VendorDownload.State(null, false), d.Look()); // no folder yet
            var old = System.IO.Directory.CreateDirectory(System.IO.Path.Combine(dir, "run-old"));
            System.IO.File.WriteAllBytes(System.IO.Path.Combine(old.FullName, "x.exe"), new byte[1000]);
            var later = new VendorDownload(1000, DateTime.UtcNow.AddMinutes(1), dir);
            Assert.False(later.Look().Opened); // an earlier run's leftover
            old.Delete(true);
            System.IO.File.WriteAllBytes(System.IO.Path.Combine(dir, "abc.part"), new byte[250]);
            Assert.Equal(new VendorDownload.State(250, false), d.Look());
            var run = System.IO.Directory.CreateDirectory(System.IO.Path.Combine(dir, "run-1"));
            System.IO.File.Move(System.IO.Path.Combine(dir, "abc.part"), System.IO.Path.Combine(run.FullName, "x.exe"));
            Assert.Equal(new VendorDownload.State(1000, true), d.Look());
            run.Delete(true);
            Assert.True(d.Look().Opened); // never back to "downloading"
        }
        finally { try { System.IO.Directory.Delete(dir, true); } catch (System.IO.IOException) { } }
        var v = Row(List(met: false)).Prereq.VendorSetup!;
        Assert.Equal("Downloading from Ultraleap (600 MB). Then Ultraleap's installer opens in its own window.", v.Phase);
        Assert.StartsWith("Downloading from Ultraleap (300 MB of 600 MB).", v.Downloading(314572800));
        Assert.StartsWith("Ultraleap's installer is open. Follow its steps", v.OpenPhase);
    }

    [Theory]
    [InlineData(2)] [InlineData(10)] [InlineData(11)] [InlineData(20)] [InlineData(21)] [InlineData(30)] [InlineData(40)]
    [InlineData(46)] [InlineData(47)] [InlineData(48)] [InlineData(51)] [InlineData(-1073741819)]
    public async Task EveryOtherEnding_IsNotInstalled_AndLinksToTheVendor(int exit)
    {
        foreach (var list in new[] { List(met: false), List(met: true), "not json" })
        {
            var (o, _) = await Run(exit, list);
            Assert.False(o.Ok);
            Assert.DoesNotContain("is installed", o.Title);
            Assert.Equal("https://www.ultraleap.com/downloads/", o.Link!.Url.AbsoluteUri);
            Assert.Equal("Get it from Ultraleap's website", o.Link.Text);
            Assert.DoesNotContain(exit.ToString(), o.Title + o.Text); // words, not codes
        }
    }

    [Fact]
    public async Task Cancelled_IsCalm_AndWrongFileSaysItWasNotOpened()
    {
        var (o, _) = await Run(46, List(met: false));
        Assert.Equal(Level.Info, o.Level);
        Assert.Contains("closed or did not finish", o.Text);
        (o, _) = await Run(21, List(met: false));
        Assert.Contains("not opened", o.Text);
        Assert.Contains("Nothing was installed", o.Text);
    }

    [Fact]
    public async Task NeverElevated()
    {
        var (o, e) = await Run(0, List(met: true), x => x.AlreadyElevated = true);
        Assert.False(o.Ok);
        Assert.Empty(e.Detached); // not even started
        Assert.NotNull(o.Link);
        Assert.NotEqual("runas", DxrGetEngine.DetachedStartInfo("dxr-get.exe", CatalogCommands.VendorSetup("x")).Verb);
    }

    [Fact]
    public async Task NotStarted_AndStoppedWaiting()
    {
        var (o, _) = await Run(0, List(met: true), x => x.Result = new(ElevatedEnd.StartFailed, Error: "boom"));
        Assert.False(o.Ok);
        Assert.NotNull(o.Link);
        var still = new TaskCompletionSource<int>().Task;
        (o, _) = await Run(0, List(met: true), x => x.Result = new(ElevatedEnd.StoppedWaiting, StillRunning: still));
        Assert.False(o.Ok);
        Assert.Same(still, o.StillRunning);
    }

    internal sealed class Engine : ICatalogEngine
    {
        public int Exit;
        public string After = "";
        public ElevatedResult? Result;
        public readonly List<CliArgs> Detached = new();
        public EngineAvailability Availability => EngineAvailability.Ready;
        public string Path => "dxr-get.exe";
        public bool AlreadyElevated { get; set; }
        public Task<CliResult> RunAsync(CliArgs args, TimeSpan timeout, CancellationToken cancel) =>
            Task.FromResult(args.Args[0] == "install" ? new CliResult(UnelevatedExit, "{}", "", false, null) : new CliResult(0, After, "", false, null));
        public readonly List<CliArgs> Elevated = new();
        public readonly List<string> Phases = new();
        public ElevatedResult? FinishResult;
        public int UnelevatedExit = CatalogExit.NeedsAdmin;
        public Task<ElevatedResult>? Gate;
        public Task<ElevatedResult> RunElevatedAsync(CliArgs args, TimeSpan timeout, CancellationToken stopWaiting, Action? started = null)
        {
            if (args.Args[0] != "install") throw new InvalidOperationException("a vendor's installer is never started elevated");
            Elevated.Add(args);
            return Task.FromResult(FinishResult ?? new ElevatedResult(ElevatedEnd.Exited, 0));
        }
        public Task<ElevatedResult> RunDetachedAsync(CliArgs args, TimeSpan timeout, CancellationToken stopWaiting, Action? started = null)
        {
            Detached.Add(args);
            if (Gate is not null) return Gate;
            return Task.FromResult(Result ?? new ElevatedResult(ElevatedEnd.Exited, Exit));
        }
    }

    private sealed class PendingCli : IProcessSource
    {
        public int Runs;
        public IWatchProcess StartWatch(Action<string> onLine, Action<int?> onExit, Action<string> onNote) => throw new NotSupportedException();
        public Task<CliResult> RunAsync(CliArgs args, TimeSpan timeout, CancellationToken cancel = default)
        {
            Interlocked.Increment(ref Runs);
            return Task.FromResult(new CliResult(0, "{}", "", false, null));
        }
    }

    internal sealed class NoCli : IProcessSource
    {
        public IWatchProcess StartWatch(Action<string> onLine, Action<int?> onExit, Action<string> onNote) => throw new NotSupportedException();
        public Task<CliResult> RunAsync(CliArgs args, TimeSpan timeout, CancellationToken cancel = default) => throw new NotSupportedException();
    }
}
