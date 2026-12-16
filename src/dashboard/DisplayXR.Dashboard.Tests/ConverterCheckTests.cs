// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using DisplayXR.Dashboard.Feed;
using DisplayXR.Dashboard.Model;
using Xunit;

namespace DisplayXR.Dashboard.Tests;

/// <summary>
/// After an update of what a converter needs, "up to date" waits for the running service to convert with it
/// (dxr-get.md § Updating a present prerequisite).
/// </summary>
public class ConverterCheckTests
{
    private const string Id = "leia-conversion";

    /// <summary>The service over simulated time: what it lists, before and after a capability was told to load.</summary>
    private sealed class Service : IProcessSource
    {
        public double Now;
        public double StartsAt;
        public double LoadsFor = 5;
        public string Source = "service", Cold = "installed", End = "ready", Selected = Id;
        public bool NoRows;
        public double? WarmedAt;
        public readonly List<string> Calls = new();

        public ConverterCheck Check() => new(this, () => TimeSpan.FromSeconds(Now), (t, stop) =>
        {
            stop.ThrowIfCancellationRequested();
            Now += t.TotalSeconds;
            return Task.CompletedTask;
        });

        private string State => WarmedAt is not { } w ? Cold : Now < w + LoadsFor ? "warming" : End;

        public IWatchProcess StartWatch(Action<string> onLine, Action<int?> onExit, Action<string> onNote) => throw new NotSupportedException();

        public Task<CliResult> RunAsync(CliArgs args, TimeSpan timeout, CancellationToken cancel = default)
        {
            string line = string.Join(" ", args.Args);
            Calls.Add(line);
            if (line.StartsWith("conv warm", StringComparison.Ordinal))
            {
                Assert.Equal($"conv warm {Id} depth", line);
                WarmedAt = Now;
                return Task.FromResult(new CliResult(0, "depth: INSTALLED -> WARMING", "", false, null));
            }
            Assert.Equal("conv status --json", line);
            string source = Now < StartsAt ? "headless" : Source;
            // Once the capability is dead, selection falls through to the other converter.
            bool mine = Selected == Id && State != "failed";
            string rows = NoRows ? "" : $$"""
                {"provider":"{{Id}}","task":"depth","cap_id":1,"state":"{{State}}","selected":{{(mine ? "true" : "false")}}},
                """;
            return Task.FromResult(new CliResult(0, $$"""
                {"schema":1,"source":"{{source}}","tasks":[{{rows}}
                  {"provider":"open","task":"depth","cap_id":1,"state":"ready","selected":{{(mine ? "false" : "true")}}},
                  {"provider":null,"task":"gaussian","cap_id":0,"state":"absent","selected":false}]}
                """, "", false, null));
        }
    }

    [Fact]
    public async Task Works_OnlyWhenItWasToldToLoad_AndIsReady()
    {
        var s = new Service { StartsAt = 10, LoadsFor = 90 };
        Assert.Equal(ConverterState.Works, await s.Check().RunAsync(Id, default));
        Assert.Equal(1, s.Calls.Count(c => c.StartsWith("conv warm", StringComparison.Ordinal)));
        Assert.True(s.WarmedAt >= 10); // never asked headless
        Assert.True(s.Now >= s.WarmedAt + 90);
    }

    [Fact]
    public async Task ADeadConverter_IsFound_AlsoWhenAnotherTakesOver()
    {
        // Seen on a real machine: warming, then failed reason=load, until the service was restarted.
        var s = new Service { End = "failed" };
        Assert.Equal(ConverterState.Failed, await s.Check().RunAsync(Id, default));
        // Dead already when first looked at: nothing selects it, and nothing can be told to load.
        s = new Service { Cold = "failed" };
        Assert.Equal(ConverterState.Failed, await s.Check().RunAsync(Id, default));
        Assert.DoesNotContain(s.Calls, c => c.StartsWith("conv warm", StringComparison.Ordinal));
        // The service runs and does not list it at all.
        Assert.Equal(ConverterState.Failed, await new Service { NoRows = true }.Check().RunAsync(Id, default));
    }

    [Fact]
    public async Task EverythingElse_IsNotCalledWorking()
    {
        Assert.Equal(ConverterState.NoService, await new Service { Source = "headless" }.Check().RunAsync(Id, default));
        Assert.Equal(ConverterState.NotInUse, await new Service { Selected = "open" }.Check().RunAsync(Id, default));
        Assert.Equal(ConverterState.NotInUse, await new Service { Selected = "open", Cold = "ready" }.Check().RunAsync(Id, default));
        var slow = new Service { LoadsFor = 1e6 };
        Assert.Equal(ConverterState.Unknown, await slow.Check().RunAsync(Id, default));
        Assert.InRange(slow.Now, ConverterCheck.Timeout.TotalSeconds, ConverterCheck.Timeout.TotalSeconds + 5);
        using var stop = new CancellationTokenSource();
        stop.Cancel();
        Assert.Equal(ConverterState.Unknown, await new Service().Check().RunAsync(Id, stop.Token));
    }

    private static (CatalogItem Item, CatalogPrereq Prereq) Updated()
    {
        Assert.True(CatalogList.TryParse(File.ReadAllText(TestData.Path("catalog-list.json")), out var list));
        var i = list!.Find(Id)!;
        return (i, i.UpdatesOnly(CatalogVerb.Update)!);
    }

    [Fact]
    public async Task TheOutcome_SaysWhatIsKnown()
    {
        var (item, p) = Updated();
        var cli = new Service();
        var catalog = new CatalogService(new FixtureCatalogEngine(TestData.Path("catalog-list.json"), TimeSpan.Zero), cli);
        var ok = CatalogExit.DescribeFor(CatalogVerb.Update, 0, item);
        var phases = new List<string>();

        var works = await catalog.ConfirmUpdateAsync(ok, p, item, phases.Add, default, cli.Check());
        Assert.Equal(ok, works);
        Assert.Equal("Checking that it works…", Assert.Single(phases));

        foreach (var s in new[] { new Service { End = "failed" }, new Service { Source = "headless" }, new Service { LoadsFor = 1e6 } })
        {
            var o = await catalog.ConfirmUpdateAsync(ok, p, item, _ => { }, default, s.Check());
            Assert.False(o.Ok);
            Assert.True(o.Changed); // the build is there: the list is read again
            Assert.DoesNotContain("up to date", o.Title);
            Assert.Contains("was updated, but", o.Title);
            Assert.Contains("estart your computer", o.Text);
        }
        var other = await catalog.ConfirmUpdateAsync(ok, p, item, _ => { }, default, new Service { Selected = "open" }.Check());
        Assert.True(other.Ok);
        Assert.Contains("not tried", other.Text);

        // Nothing is asked after an update that did not happen, or after anything that is not one.
        var none = new Service();
        var failed = CatalogExit.DescribeFor(CatalogVerb.Update, CatalogExit.NotUpdated, item);
        Assert.Same(failed, await catalog.ConfirmUpdateAsync(failed, p, item, _ => { }, default, none.Check()));
        Assert.Same(ok, await catalog.ConfirmUpdateAsync(ok, null, item, _ => { }, default, none.Check()));
        Assert.Empty(none.Calls);
    }

    /// <summary>The engine at work until the test lets it end.</summary>
    private sealed class Engine : ICatalogEngine
    {
        public readonly TaskCompletionSource<int> Work = new(TaskCreationOptions.RunContinuationsAsynchronously);
        public int Started;
        public EngineAvailability Availability => EngineAvailability.Ready;
        public string Path => "dxr-get";
        public bool AlreadyElevated => false;
        public Task<CliResult> RunAsync(CliArgs args, TimeSpan timeout, CancellationToken cancel = default) =>
            Task.FromResult(args.Args[0] == "install" ? new CliResult(CatalogExit.NeedsAdmin, "", "", false, null)
                : new CliResult(0, File.ReadAllText(TestData.Path("catalog-list.json")), "", false, null));
        public Task<ElevatedResult> RunDetachedAsync(CliArgs args, TimeSpan timeout, CancellationToken stopWaiting, Action? started = null) =>
            throw new NotSupportedException();
        public async Task<ElevatedResult> RunElevatedAsync(CliArgs args, TimeSpan timeout, CancellationToken stopWaiting, Action? started = null)
        {
            Assert.Contains("--update-prerequisites", args.Args);
            Interlocked.Increment(ref Started);
            try { return new(ElevatedEnd.Exited, await Work.Task.WaitAsync(stopWaiting)); }
            catch (OperationCanceledException) { return new(ElevatedEnd.StoppedWaiting, StillRunning: Work.Task); }
        }
    }

    /// <summary>A CLI child of ours would load the plug-ins while the service is down; and after it, the service is asked.</summary>
    [Theory]
    [InlineData(false, 0)] [InlineData(false, CatalogExit.NotUpdated)]
    [InlineData(true, 0)] [InlineData(true, CatalogExit.InstallerFailed)]
    public async Task NoCliOfOurs_UntilTheEngineEnds_AlsoWhenNotWaitedFor(bool stopWaiting, int exit)
    {
        var engine = new Engine();
        var cli = new Service { LoadsFor = 0 }; // its clock does not move here
        var ctx = new DashboardContext(new StatusFeed(new FakeSource(), new ManualScheduler()), new CliProcessSource("no-such-cli"), cli, engine);
        var (item, p) = Updated();
        ctx.LicencePrompt = (_, need) => Task.FromResult<IReadOnlyList<TermsAcceptance>?>(need.Select(n => new TermsAcceptance(n.Name, n.TermsSha256!)).ToArray());
        var run = ctx.RunCatalogAsync(CatalogVerb.Update, item);
        for (int i = 0; i < 500 && engine.Started == 0; i++) await Task.Delay(10);
        Assert.Equal(1, engine.Started);
        if (stopWaiting)
        {
            ctx.StopWaitingForCatalog();
            await run;
            Assert.True(ctx.CatalogBusy);
            Assert.DoesNotContain("up to date", ctx.CatalogResult!.Value.Outcome.Title);
        }
        Assert.Empty(cli.Calls); // the engine is still at work
        engine.Work.SetResult(exit);
        await run;
        for (int i = 0; i < 1000 && ctx.CatalogBusy; i++) await Task.Delay(10);
        Assert.False(ctx.CatalogBusy);
        var o = ctx.CatalogResult!.Value.Outcome;
        Assert.Equal(exit == 0 ? $"{p.Name} is up to date" : $"{p.Name} was not updated", o.Title);
        Assert.Equal(exit == 0 ? 1 : 0, cli.Calls.Count(c => c.StartsWith("conv warm", StringComparison.Ordinal)));
        await ctx.Cli.RunAsync(new CliArgs("conv", "status", "--json"), TimeSpan.FromSeconds(1)).WaitAsync(TimeSpan.FromSeconds(5)); // not held any more
    }
}
