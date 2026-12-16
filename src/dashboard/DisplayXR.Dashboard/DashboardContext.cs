// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading.Tasks;
using DisplayXR.Dashboard.Feed;
using DisplayXR.Dashboard.Model;

namespace DisplayXR.Dashboard;

/// <summary>
/// What the pages share: the status feed, and the one-shot CLI reads and
/// actions (info, perf, dp, selftest) with their last results. Lives on the
/// UI thread; <see cref="Changed"/> fires there.
/// </summary>
public sealed class DashboardContext
{
    public static readonly TimeSpan InfoTimeout = TimeSpan.FromSeconds(60);
    public static readonly TimeSpan ActionTimeout = TimeSpan.FromSeconds(30);
    public static readonly TimeSpan SelftestTimeout = TimeSpan.FromSeconds(90);

    public DashboardContext(StatusFeed feed, CliProcessSource cli, IProcessSource? runner = null, ICatalogEngine? engine = null)
    {
        Feed = feed;
        CliInfo = cli;
        Cli = _pausable = new PausableProcessSource(runner ?? cli);
        HotkeySuspend = new HotkeySuspend(Cli);
        Catalog = new CatalogService(engine ?? new DxrGetEngine(cli.CliPath), Cli);
    }

    private readonly PausableProcessSource _pausable;

    /// <summary>
    /// No <c>displayxr-cli</c> of ours runs or starts while held: each loads the hands plug-in and with it
    /// LeapC.dll, which Ultraleap's installer then cannot replace. The service is not touched: that
    /// installer closes and restarts it itself.
    /// </summary>
    private void HoldCli(bool hold)
    {
        Feed.SetHeldBack(hold);
        if (hold) _pausable.Pause(); else _pausable.Resume();
    }

    // ── Catalog (ADR-064 step 8) ────────────────────────────────────────────

    /// <summary>The install engine and the licence verbs, behind one class (Feed/CatalogService.cs).</summary>
    public CatalogService Catalog { get; }

    /// <summary>The last read of the catalog: the list, or why there is none.</summary>
    public CatalogRead? CatalogRead { get; private set; }
    public bool CatalogLoading { get; private set; }
    private DateTime? _catalogWhen;
    private bool _catalogReloadPending;

    /// <summary>The install / update / uninstall in flight (one at a time), and how the last one ended.</summary>
    public CatalogOperation? CatalogOp { get; private set; }
    public (string ItemId, CatalogOutcome Outcome)? CatalogResult { get; private set; }
    /// <summary>The verb <see cref="CatalogResult"/> is the end of.</summary>
    public CatalogVerb? CatalogResultVerb { get; private set; }

    /// <summary>
    /// The last catalog that was read in this session, and when: what the Components page keeps
    /// showing (marked as such) when a later read fails, so its rows do not vanish.
    /// </summary>
    public CatalogList? CatalogLastGood { get; private set; }
    public DateTime? CatalogLastGoodWhen { get; private set; }

    /// <summary>The key activation in flight, and how the last one ended. Neither ever holds the key.</summary>
    public string? ActivatingItem { get; private set; }
    public (string ItemId, ActivationOutcome Outcome)? ActivationResult { get; private set; }

    /// <summary>A catalog item the Components page is asked to open; the page consumes it.</summary>
    public CatalogFocus? CatalogFocus { get; set; }

    /// <summary>
    /// <c>list --json</c> through the engine: on Components show when older than 5 min, on Refresh and
    /// after an operation (<paramref name="force"/>). It reaches the network (bounded by the engine),
    /// so it is never polled, and never runs on the UI thread.
    /// </summary>
    public async Task LoadCatalogAsync(bool force = false)
    {
        if (CatalogLoading) { if (force) _catalogReloadPending = true; return; }
        if (!force && CatalogRead is not null && _catalogWhen is { } t && DateTime.Now - t < TimeSpan.FromMinutes(5)) return;
        CatalogLoading = true;
        Bump();
        try { CatalogRead = await Task.Run(() => Catalog.ListAsync()); }
        catch (Exception ex)
        {
            CatalogRead = Model.CatalogRead.From(-1, "", false, false, ex.Message);
            DashboardLog.Error("catalog list", ex);
        }
        finally
        {
            CatalogLoading = false;
            _catalogWhen = DateTime.Now;
        }
        if (CatalogRead is { Status: CatalogStatus.Ready, List: { } good })
        {
            CatalogLastGood = good;
            CatalogLastGoodWhen = _catalogWhen;
        }
        DashboardLog.Info($"catalog: {CatalogRead.Status}, {CatalogRead.List?.Items.Count ?? 0} item(s)");
        Bump();
        if (_catalogReloadPending)
        {
            _catalogReloadPending = false;
            await LoadCatalogAsync(force: true);
        }
    }

    /// <summary>
    /// Install, update or uninstall one item: bounded, cancellable (the wait, see
    /// <see cref="ICatalogEngine.RunElevatedAsync"/>), and always ending in an outcome the page
    /// shows. Then the catalog, and the item's class rows, are re-read.
    /// </summary>
    public async Task RunCatalogAsync(CatalogVerb verb, CatalogItem item)
    {
        if (CatalogBusy) return;
        // Third-party licence acceptance (dxr-get.md): before anything runs, a prerequisite whose
        // licence is not accepted on this machine is shown in the licence dialog. Cancel = nothing runs.
        IReadOnlyList<TermsAcceptance>? accepted = null;
        if (item.LicencesFor(verb) is { Count: > 0 } need)
        {
            accepted = await AskLicencesAsync(item, need);
            if (accepted is null)
            {
                CatalogResult = (item.Id, LicenceDeclined(item));
                CatalogResultVerb = verb;
                Bump();
                return;
            }
        }
        // Said of what is installed: the prerequisite, when only it is (the item is current).
        var op = new CatalogOperation(item.Id, item.SubjectOf(verb), verb, DateTime.Now);
        CatalogOp = op;
        CatalogResult = null;
        Bump();
        CatalogOutcome outcome;
        // The service is stopped for minutes while a prerequisite is updated, and a displayxr-cli of ours would
        // then load the conversion plug-ins itself and hold the files that are being replaced.
        var updates = item.UpdatesOnly(verb);
        try
        {
            DashboardLog.Info($"catalog: {verb} {item.Id}");
            if (updates is not null) HoldCli(true);
            void Phase(string p) => Avalonia.Threading.Dispatcher.UIThread.Post(() =>
            {
                if (!ReferenceEquals(CatalogOp, op)) return;
                op.Phase = p;
                Bump();
            });
            outcome = await Task.Run(() => Catalog.RunAsync(verb, item, Phase, op.StopWaiting.Token, accepted));
            // The engine still wants an acceptance (the list was stale, or the terms were revised
            // since it was read): ask once, from the engine's own plan, and run again.
            if (outcome.ExitCode == CatalogExit.NeedsAcceptance && verb != CatalogVerb.Uninstall
                && outcome.AcceptanceNeeded is { Count: > 0 } more && !op.StopWaiting.IsCancellationRequested)
            {
                var again = await AskLicencesAsync(item, more);
                if (again is null) outcome = LicenceDeclined(item);
                else
                {
                    var all = (accepted ?? Array.Empty<TermsAcceptance>()).Where(a => !again.Any(b => b.Name == a.Name)).Concat(again).ToArray();
                    outcome = await Task.Run(() => Catalog.RunAsync(verb, item, Phase, op.StopWaiting.Token, all));
                }
            }
            if (updates is not null && outcome.StillRunning is null)
            {
                HoldCli(false);
                var done = outcome;
                outcome = await Task.Run(() => Catalog.ConfirmUpdateAsync(done, updates, item, Phase, op.StopWaiting.Token));
            }
        }
        catch (Exception ex)
        {
            outcome = CatalogExit.StartFailed(ex.Message);
            DashboardLog.Error("catalog operation", ex);
        }
        if (updates is not null && outcome.StillRunning is null) HoldCli(false); // else when the engine ends (below)
        DashboardLog.Info($"catalog: {verb} {item.Id} -> {(outcome.Ok ? "ok" : "not done")} (exit {outcome.ExitCode?.ToString() ?? "-"}): {outcome.Title}");
        CatalogOp = null;
        CatalogResult = (item.Id, outcome);
        CatalogResultVerb = verb;
        op.StopWaiting.Dispose();
        // An update's engine that ended in this very moment goes this way too: its end is judged like any other.
        if (outcome.StillRunning is { } running && (updates is not null || !running.IsCompleted))
        {
            // The wait ended, the engine did not: nothing else may start until it has (it takes no lock).
            var background = new CatalogBackground(item.Id, item.SubjectOf(verb), verb);
            CatalogBackground = background;
            Bump();
            if (updates is not null) _ = ReleaseCliAfterAsync(running);
            _ = WatchBackgroundAsync(background, running, item, updates is null ? null : code =>
                Catalog.ConfirmUpdateAsync(CatalogExit.DescribeFor(verb, code, item), updates, item, _ => { }, _shutdown.Token));
            return;
        }
        Bump();
        await LoadCatalogAsync(force: true);
        if (outcome.Changed && item.PolicyClass is { } cls) await LoadPolicyAsync(cls, force: true);
    }

    /// <summary>
    /// Open the vendor's own installer of a missing prerequisite (dxr-get.md § A vendor's own
    /// installer). One at a time with installs, like them always ending in an outcome the page shows.
    /// </summary>
    public Task RunVendorSetupAsync(CatalogItem item, CatalogPrereq p) =>
        p.VendorSetup is not { } v ? Task.CompletedTask
            : VendorOperationAsync(item, p, v, p.Name, new VendorDownload(v.Size, DateTime.UtcNow), (phase, stop) => Catalog.RunVendorSetupAsync(item, p, phase, stop));

    /// <summary>Only the last step, when it was declined or failed (<see cref="VendorFinish"/>).</summary>
    public Task FinishVendorSetupAsync(VendorFinish f) =>
        VendorOperationAsync(f.Item, f.Prereq, f.Setup, f.Item.Name, null, (phase, stop) => Catalog.FinishVendorSetupAsync(f, phase, stop));

    private async Task VendorOperationAsync(CatalogItem item, CatalogPrereq p, VendorSetup v, string name, VendorDownload? download,
                                            Func<Action<string>, System.Threading.CancellationToken, Task<CatalogOutcome>> work)
    {
        if (CatalogBusy) return;
        var op = new CatalogOperation(item.Id, name, CatalogVerb.Install, DateTime.Now) { Download = download };
        CatalogOp = op;
        CatalogResult = null;
        Bump();
        CatalogOutcome outcome;
        try
        {
            DashboardLog.Info($"catalog: vendor-setup {v.Id}");
            HoldCli(true);
            outcome = await Task.Run(() => work(t => Avalonia.Threading.Dispatcher.UIThread.Post(() =>
            {
                if (!ReferenceEquals(CatalogOp, op)) return;
                if (t != v.Phase) op.Download = null; // past the vendor's part
                op.Phase = t;
                Bump();
            }), op.StopWaiting.Token));
        }
        catch (Exception ex)
        {
            outcome = VendorSetupText.NotStarted(p, v);
            DashboardLog.Error("vendor-setup", ex);
        }
        finally { HoldCli(false); } // whatever the end: done, failed, no longer waited for
        DashboardLog.Info($"catalog: vendor-setup {v.Id} -> {(outcome.Ok ? "ok" : "not done")} (exit {outcome.ExitCode?.ToString() ?? "-"}): {outcome.Title}");
        CatalogOp = null;
        CatalogResult = (item.Id, outcome);
        CatalogResultVerb = CatalogVerb.Install;
        op.StopWaiting.Dispose();
        if (outcome.StillRunning is { IsCompleted: false } running)
        {
            var background = new CatalogBackground(item.Id, p.Name, CatalogVerb.Install);
            CatalogBackground = background;
            Bump();
            _ = WatchBackgroundAsync(background, running, item, code => outcome.Finish is { } f
                ? Task.FromResult(VendorSetupText.Finished(f, code)) : Catalog.JudgeVendorSetupAsync(code, item, p, v));
            return;
        }
        Bump();
        await LoadCatalogAsync(force: true);
        if (outcome.Changed && item.PolicyClass is { } cls) await LoadPolicyAsync(cls, force: true);
    }

    /// <summary>
    /// Shows the licence dialog: set by the page that owns a window (the Components page). It returns
    /// what the user accepted, or null (Cancel, or no window to ask in): then nothing is installed.
    /// </summary>
    public Func<CatalogItem, IReadOnlyList<CatalogPrereq>, Task<IReadOnlyList<TermsAcceptance>?>>? LicencePrompt { get; set; }

    private async Task<IReadOnlyList<TermsAcceptance>?> AskLicencesAsync(CatalogItem item, IReadOnlyList<CatalogPrereq> need)
    {
        if (LicencePrompt is not { } ask)
        {
            DashboardLog.Warn($"catalog: {item.Id} needs a licence accepted and there is no window to ask in");
            return null;
        }
        try
        {
            var got = await ask(item, need);
            DashboardLog.Info($"catalog: {item.Id}: licence {(got is null ? "not accepted" : "accepted: " + string.Join(", ", got.Select(a => a.Name)))}");
            return got;
        }
        catch (Exception ex)
        {
            DashboardLog.Error("licence dialog", ex);
            return null;
        }
    }

    /// <summary>The licence dialog was cancelled: nothing ran. Said for what was asked (an installed item
    /// whose prerequisite was to be added is still installed).</summary>
    public static CatalogOutcome LicenceDeclined(CatalogItem item) => new(false, Level.Info, "Nothing was changed",
        item.Action == CatalogAction.InstallPrerequisite && item.MissingPrerequisite is { } p
            ? $"{p.Name} was not installed: its licence was not accepted. {item.Name} stays installed as it is. Start again whenever you like."
            : item.Action == CatalogAction.UpdatePrerequisite && item.UpdatablePrerequisite is { } u
            ? $"{u.Name} was not updated: its licence was not accepted. The one you have stays as it is. Start again whenever you like."
            : $"{item.Name} was not installed: the licence of what it installs with it was not accepted. Start again whenever you like.");

    /// <summary>
    /// The engine run whose wait ended (Stop waiting, or the timeout) while the engine was still at
    /// work. While it is set, Install / Update / Uninstall stay disabled. Cleared when the process is
    /// known to have exited, or by Refresh (the list then shows where things stand).
    /// </summary>
    public CatalogBackground? CatalogBackground { get; private set; }

    /// <summary>An install, update or uninstall is in flight or still finishing: no other may start.</summary>
    public bool CatalogBusy => CatalogOp is not null || CatalogBackground is not null;

    private async Task ReleaseCliAfterAsync(Task engine)
    {
        try { await engine; }
        catch (Exception ex) { DashboardLog.Warn($"catalog background: {ex.GetType().Name}"); }
        finally { HoldCli(false); } // however it ended
    }

    private async Task WatchBackgroundAsync(CatalogBackground background, Task<int> running, CatalogItem item,
                                            Func<int, Task<CatalogOutcome>>? judge = null)
    {
        CatalogOutcome outcome;
        try
        {
            int code = await running;
            outcome = judge is not null ? await judge(code)
                : CatalogExit.Describe(background.Verb, code, background.Name);
        }
        catch (Exception ex)
        {
            outcome = CatalogExit.StartFailed(ex.Message);
            DashboardLog.Warn($"catalog background: {ex.GetType().Name}");
        }
        if (_shutdown.IsCancellationRequested) return;
        DashboardLog.Info($"catalog: {background.Verb} {background.ItemId} ended in the background (exit {outcome.ExitCode?.ToString() ?? "-"})");
        if (ReferenceEquals(CatalogBackground, background)) CatalogBackground = null;
        CatalogResult = (background.ItemId, outcome);
        CatalogResultVerb = background.Verb;
        Bump();
        await LoadCatalogAsync(force: true);
        if (outcome.Changed && item.PolicyClass is { } cls) await LoadPolicyAsync(cls, force: true);
    }

    /// <summary>Refresh: the user asked to see where things stand; the list they get is the answer.</summary>
    public void ForgetCatalogBackground()
    {
        if (CatalogBackground is null) return;
        CatalogBackground = null;
        Bump();
    }

    private readonly System.Threading.CancellationTokenSource _shutdown = new();

    /// <summary>The window is closing: end the Dashboard's own waits and polls (never an engine run).</summary>
    public void Shutdown()
    {
        try { _shutdown.Cancel(); }
        catch (ObjectDisposedException) { }
    }

    /// <summary>Stop waiting for the operation in flight. The engine, once elevated, finishes on its own.</summary>
    public void StopWaitingForCatalog()
    {
        try { CatalogOp?.StopWaiting.Cancel(); }
        catch (ObjectDisposedException) { }
    }

    public void DismissCatalogResult()
    {
        CatalogResult = null;
        ActivationResult = null;
        Bump();
    }

    /// <summary>Deliver a pasted key to an installed component, then re-read its licence. The key is not kept.</summary>
    public async Task ActivateAsync(CatalogItem item, ComponentClass cls, string key)
    {
        if (ActivatingItem is not null) return;
        ActivatingItem = item.Id;
        ActivationResult = null;
        Bump();
        ActivationOutcome outcome;
        try { outcome = await Task.Run(() => Catalog.ActivateAsync(cls, item.ComponentId, item.Name, key)); }
        catch (Exception ex)
        {
            outcome = new ActivationOutcome(false, "The key could not be delivered", "Try again.");
            DashboardLog.Warn($"activate: {ex.GetType().Name}");
        }
        DashboardLog.Info($"catalog: activate {item.Id} -> {(outcome.Accepted ? "accepted" : "not accepted")}");
        ActivatingItem = null;
        ActivationResult = (item.Id, outcome);
        Bump();
        await LoadPolicyAsync(cls, force: true);
    }

    /// <summary>How the last press of Buy went (what was opened, or why nothing was), and the Buy still being finished.</summary>
    public (string ItemId, BuyPlan Plan)? BuyNote { get; private set; }
    public BuyPending? BuyPending { get; private set; }
    public string? BuyStarting { get; private set; }
    private readonly HashSet<string> _noBuy = new();

    /// <summary><c>activate-begin</c> said this item has no acceptable purchase page: no Buy button for it.</summary>
    public bool NoBuy(string itemId) => _noBuy.Contains(itemId);

    /// <summary>How often the licence is re-read while a Buy is pending (each read loads the class's components).</summary>
    public TimeSpan BuyPollInterval { get; set; } = TimeSpan.FromSeconds(15);

    private static string LicenceKey(PolicyRow? r) => r is null ? "" : $"{r.Licence}|{r.LicenceSource}|{r.LicenceExpires}";

    /// <summary>
    /// Buy (activation-deep-link.md §3): start the activation through the CLI, open what it says to
    /// open in the default browser, and, while the purchase may still be coming back through
    /// <c>displayxr://activate</c>, keep the item's licence fresh: on window focus and on a bounded
    /// poll that ends with the pending activation (15 minutes) or as soon as the licence changes.
    /// </summary>
    public async Task BuyAsync(CatalogItem item, ComponentClass cls, Uri? purchase, bool? deepLink)
    {
        if (BuyStarting is not null) return;
        BuyStarting = item.Id;
        BuyNote = null;
        Bump();
        BuyPlan plan;
        try { plan = await Task.Run(() => Catalog.BeginBuyAsync(cls, item.ComponentId, item.Name, purchase, deepLink)); }
        catch (Exception ex)
        {
            plan = BuyPlan.Fallback(item.Name, purchase);
            DashboardLog.Warn($"buy: {ex.GetType().Name}");
        }
        BuyStarting = null;
        if (plan.Kind == BuyKind.NoPurchasePage) _noBuy.Add(item.Id);
        if (plan.Opens && !OpenUrl(plan.Url!.AbsoluteUri))
            plan = plan with { Kind = BuyKind.NotNow, Title = "The browser didn't open", Text = "Try again. You can still paste a key." };
        BuyNote = (item.Id, plan);
        if (plan.Opens)
        {
            _policies.TryGetValue(cls, out var pl);
            // A purchase page without a return link still gets the focus refresh, for 15 minutes.
            var until = plan.Expires ?? DateTimeOffset.UtcNow.AddMinutes(15);
            var pending = new BuyPending(item.Id, item.Name, cls, item.ComponentId, plan, LicenceKey(pl?.Row(item.ComponentId)), until);
            BuyPending = pending;
            if (plan.Kind == BuyKind.OpenWithReturn) _ = PollBuyAsync(pending);
        }
        Bump();
    }

    /// <summary>Opens an https URL in the browser; replaceable in tests.</summary>
    public Func<string, bool> OpenUrl { get; set; } = UrlLauncher.Open;

    private async Task PollBuyAsync(BuyPending pending)
    {
        try
        {
            while (ReferenceEquals(BuyPending, pending) && DateTimeOffset.UtcNow < pending.Until)
            {
                await Task.Delay(BuyPollInterval, _shutdown.Token);
                if (!ReferenceEquals(BuyPending, pending)) return;
                await RefreshPendingBuyAsync();
            }
        }
        catch (OperationCanceledException) { return; } // the window is closing
        catch (Exception ex) { DashboardLog.Warn($"buy poll: {ex.GetType().Name}"); }
        if (ReferenceEquals(BuyPending, pending))
        {
            BuyPending = null; // the pending activation has ended: stop looking
            Bump();
        }
    }

    /// <summary>
    /// Re-read the licence of the item a Buy is pending for (the window came back to the front, or the
    /// poll ticked). When it changed, the Buy is over; when it is now licensed, say so.
    /// </summary>
    public async Task RefreshPendingBuyAsync()
    {
        if (BuyPending is not { } pending) return;
        if (DateTimeOffset.UtcNow >= pending.Until)
        {
            BuyPending = null;
            Bump();
            return;
        }
        await LoadPolicyAsync(pending.Class, force: true);
        if (!ReferenceEquals(BuyPending, pending)) return;
        _policies.TryGetValue(pending.Class, out var pl);
        var row = pl?.Row(pending.ComponentId);
        if (row is null || LicenceKey(row) == pending.LicenceWas) return;
        BuyPending = null;
        BuyNote = null;
        if (row.Licence == "licensed")
            ActivationResult = (pending.ItemId, new ActivationOutcome(true, $"{pending.Name} is activated", "Thank you. It is ready to use."));
        DashboardLog.Info($"catalog: licence of {pending.ItemId} is now '{row.Licence}'");
        Bump();
    }

    public void DismissBuyNote()
    {
        BuyNote = null;
        Bump();
    }

    /// <summary>Suspends the service's workspace hotkey while the capture box has focus.</summary>
    public HotkeySuspend HotkeySuspend { get; }

    public StatusFeed Feed { get; }
    /// <summary>Where the one-shot verbs run (the CLI, or the fixture source in --fixture mode).</summary>
    public IProcessSource Cli { get; }
    /// <summary>The resolved CLI, for the Developer page.</summary>
    public CliProcessSource CliInfo { get; }

    public InfoResult? Info { get; private set; }
    public bool InfoLoading { get; private set; }
    public string? InfoError { get; private set; }
    public DateTime? InfoWhen { get; private set; }

    public DpList? Dp { get; private set; }
    public string? DpError { get; private set; }

    public PerfState? Perf { get; private set; }
    public string? PerfError { get; private set; }
    public DateTime? PerfWhen { get; private set; }

    /// <summary><c>perf list --all --json</c>: the Developer page's read-only lever list (Phase 2A).</summary>
    public DevLeverList? PerfAll { get; private set; }
    public string? PerfAllError { get; private set; }
    public bool PerfAllLoading { get; private set; }
    /// <summary>The Developer settings section is expanded: Refresh re-reads the list.</summary>
    public bool PerfAllWanted { get; set; }
    private bool _perfAllReloadPending;

    public SelftestResult? Selftest { get; private set; }
    public bool SelftestRunning { get; private set; }
    public string? SelftestError { get; private set; }

    /// <summary>The last action's one-line result (perf / dp / runtime), shown under the controls that ran it.</summary>
    public string? LastAction { get; private set; }
    public bool LastActionFailed { get; private set; }
    public string? LastActionArea { get; private set; }
    public bool ActionRunning { get; private set; }

    /// <summary>Bumped on every change, so pages can key their rebuilds on it.</summary>
    public int Version { get; private set; }

    public event Action? Changed;

    public Action<string> Navigate { get; set; } = _ => { };
    public Func<string, Task> CopyText { get; set; } = _ => Task.CompletedTask;
    public Action<string> Toast { get; set; } = _ => { };

    private void Bump()
    {
        Version++;
        try { Changed?.Invoke(); }
        catch (Exception ex) { DashboardLog.Error("context listener", ex); }
    }

    /// <summary><c>info --json</c>: once per Home show, and on Refresh (never polled: it loads every plug-in).</summary>
    public async Task LoadInfoAsync(bool force)
    {
        if (InfoLoading || (Info is not null && !force)) return;
        InfoLoading = true;
        Bump();
        try
        {
            var r = await Cli.RunAsync(CliArgs.Words("info --json"), InfoTimeout);
            InfoResult? info = null;
            string? err = null;
            if (r.Started && !r.TimedOut && InfoResult.TryParse(r.Json, out info, out err))
            {
                Info = info;
                InfoError = null;
                InfoWhen = DateTime.Now;
                if (info!.Perf.Levers.Count > 0 && Perf is null) { Perf = info.Perf; PerfWhen = DateTime.Now; }
            }
            else
            {
                InfoError = r.Started && !r.TimedOut ? $"Could not read 'displayxr-cli info --json': {err}" : r.Summary;
            }
        }
        catch (Exception ex)
        {
            InfoError = ex.Message;
            DashboardLog.Error("info", ex);
        }
        finally
        {
            InfoLoading = false;
            Bump();
        }
    }

    public WorkspaceList? Workspace { get; private set; }
    public bool WorkspaceLoading { get; private set; }
    /// <summary>The CLI has no <c>workspace list</c> verb (predates phase 8): the launch row stays hidden.</summary>
    public bool WorkspaceUnsupported { get; private set; }
    private DateTime? _wsWhen;
    private bool _wsReloadPending;

    /// <summary><c>workspace list --json</c>: on Components show when older than 30 s, forced after a change.</summary>
    public async Task LoadWorkspaceAsync(bool force = false)
    {
        if (WorkspaceLoading) { if (force) _wsReloadPending = true; return; }
        if (!force && _wsWhen is { } t && DateTime.Now - t < TimeSpan.FromSeconds(30)) return;
        WorkspaceLoading = true;
        Bump();
        try
        {
            var r = await Cli.RunAsync(CliArgs.Words("workspace list --json"), InfoTimeout);
            if (r.Started && !r.TimedOut && WorkspaceList.TryParse(r.Json, out var ws))
            {
                Workspace = ws;
                WorkspaceUnsupported = false;
            }
            else if (r.Started && !r.TimedOut)
            {
                WorkspaceUnsupported = true; // unknown verb / no JSON: an older CLI
            }
            _wsWhen = DateTime.Now;
        }
        catch (Exception ex) { DashboardLog.Error("workspace list", ex); }
        finally { WorkspaceLoading = false; }
        Bump();
        if (_wsReloadPending)
        {
            _wsReloadPending = false;
            await LoadWorkspaceAsync(force: true);
        }
    }

    // ADR-054 N3e: the per-class policy (`dp|input|conv list --json`) the Components
    // page's controls read and, after every write, re-read. One read per class at a
    // time; never polled (dp / input list load every component headlessly, ~10 s).
    private readonly Dictionary<ComponentClass, PolicyList> _policies = new();
    private readonly Dictionary<ComponentClass, string> _policyErrors = new();
    private readonly Dictionary<ComponentClass, DateTime> _policyWhen = new();
    private readonly HashSet<ComponentClass> _policyLoading = new();
    private readonly HashSet<ComponentClass> _policyReloadPending = new();
    private readonly HashSet<ComponentClass> _policyUnsupported = new();

    public IReadOnlyDictionary<ComponentClass, PolicyList> Policies => _policies;
    public bool PolicyLoading(ComponentClass c) => _policyLoading.Contains(c);
    public string? PolicyError(ComponentClass c) => _policyErrors.TryGetValue(c, out var e) ? e : null;
    /// <summary>The CLI has no <c>&lt;class&gt; list --json</c> (predates N3): the controls stay hidden.</summary>
    public bool PolicyUnsupported(ComponentClass c) => _policyUnsupported.Contains(c);

    /// <summary>
    /// <c>&lt;class&gt; list --json</c>: on Components show when older than 30 s, forced after a
    /// change. What the page shows is what the CLI resolved, never what the click assumed.
    /// </summary>
    public async Task LoadPolicyAsync(ComponentClass cls, bool force = false, TimeSpan? maxAge = null)
    {
        if (_policyLoading.Contains(cls))
        {
            if (force) _policyReloadPending.Add(cls);
            return;
        }
        if (!force && _policyWhen.TryGetValue(cls, out var t) && DateTime.Now - t < (maxAge ?? TimeSpan.FromSeconds(30))) return;
        _policyLoading.Add(cls);
        Bump();
        try
        {
            var verb = new CliArgs(cls.Verb(), "list", "--json");
            var r = await Cli.RunAsync(verb, InfoTimeout);
            if (r.Ok && PolicyList.TryParse(cls, r.Json, out var list))
            {
                _policies[cls] = list!;
                _policyErrors.Remove(cls);
                _policyUnsupported.Remove(cls);
            }
            else if (r.Started && !r.TimedOut && !r.Ok && r.Stdout.Length == 0)
            {
                _policyUnsupported.Add(cls); // unknown verb: an older CLI
            }
            else _policyErrors[cls] = r.Ok ? $"Could not read 'displayxr-cli {verb}'." : r.Summary;
            _policyWhen[cls] = DateTime.Now;
        }
        catch (Exception ex) { _policyErrors[cls] = ex.Message; DashboardLog.Error(cls.Verb() + " list", ex); }
        finally { _policyLoading.Remove(cls); }
        Bump();
        if (_policyReloadPending.Remove(cls)) await LoadPolicyAsync(cls, force: true);
    }

    // ADR-065: each display driver's settings (`dp options <id> --json`), read lazily when its Details
    // are opened on Components, and again after a write. One read per driver at a time; never polled.
    private readonly Dictionary<string, DriverOptions> _driverOptions = new();
    private readonly HashSet<string> _driverOptionsLoading = new();
    private readonly HashSet<string> _driverOptionsReloadPending = new();
    private readonly HashSet<string> _driverOptionsFailed = new();

    /// <summary>The last read of a driver's settings failed (an earlier good read, if any, is still what <see cref="DriverOptionsOf"/> gives).</summary>
    public bool DriverOptionsReadFailed(string id) => _driverOptionsFailed.Contains(id);

    /// <summary>A driver's settings once read; an empty list when the CLI has none to give (failed, absent verb, unknown shape).</summary>
    public DriverOptions? DriverOptionsOf(string id) => _driverOptions.TryGetValue(id, out var o) ? o : null;
    public bool DriverOptionsLoading(string id) => _driverOptionsLoading.Contains(id);

    /// <summary>The driver the last Options write was for, and the key it changed (its reply shows on that row).</summary>
    public (string DriverId, string Key)? LastOptionWrite { get; private set; }

    /// <summary>
    /// <c>dp options &lt;id&gt; --json</c>: when the driver's Details are first opened, and forced after a
    /// write. A failure, an older CLI without the verb or an unknown document reads as no options,
    /// with no error banner (the attempt is in the log).
    /// </summary>
    public async Task LoadDriverOptionsAsync(string id, bool force = false)
    {
        if (_driverOptionsLoading.Contains(id))
        {
            if (force) _driverOptionsReloadPending.Add(id);
            return;
        }
        if (!force && (_driverOptions.ContainsKey(id) || _driverOptionsFailed.Contains(id))) return;
        _driverOptionsLoading.Add(id);
        Bump();
        try
        {
            var r = await Cli.RunAsync(OptionCommands.Read(id), InfoTimeout);
            if (DriverOptions.From(id, r.Ok, r.Json) is { } options)
            {
                _driverOptions[id] = options;
                _driverOptionsFailed.Remove(id);
            }
            else
            {
                // A failed read keeps what an earlier read said (the controls, the reply to a write).
                _driverOptionsFailed.Add(id);
                DashboardLog.Info($"dp options {id}: could not read ({r.Summary})");
            }
        }
        catch (Exception ex)
        {
            _driverOptionsFailed.Add(id);
            DashboardLog.Error("dp options", ex);
        }
        finally { _driverOptionsLoading.Remove(id); }
        Bump();
        if (_driverOptionsReloadPending.Remove(id)) await LoadDriverOptionsAsync(id, force: true);
    }

    /// <summary>Refresh: re-read the settings of every driver whose settings were read.</summary>
    public void RefreshDriverOptions()
    {
        foreach (var id in _driverOptions.Keys.Union(_driverOptionsFailed).ToArray()) _ = LoadDriverOptionsAsync(id, force: true);
    }

    /// <summary>One Options write (<c>dp set</c> / <c>dp unset</c>) through the shared action path, then that driver's settings are re-read.</summary>
    public async Task RunOptionWriteAsync(string driverId, string key, CliArgs command)
    {
        if (ActionRunning) return;
        LastOptionWrite = (driverId, key);
        await RunActionsAsync(OptionCommands.Area, command);
        await LoadDriverOptionsAsync(driverId, force: true);
    }

    /// <summary>
    /// Set a secret (<c>dp set &lt;id&gt; &lt;KEY&gt; --stdin</c>): <paramref name="value"/> goes to the CLI's standard
    /// input and nowhere else. It is not logged, not kept after this call, and never part of LastAction (the CLI
    /// confirms a secret as <c>&lt;set&gt;</c>). A CLI older than <c>--stdin</c> is told apart and said in words
    /// (<see cref="OptionCommands.SecretSetUnsupported"/>). Then that driver's settings are re-read.
    /// </summary>
    public async Task RunSecretWriteAsync(string driverId, string key, string value)
    {
        if (ActionRunning) return;
        LastOptionWrite = (driverId, key);
        ActionRunning = true;
        LastActionArea = OptionCommands.Area;
        Bump();
        var cmd = OptionCommands.SetStdin(driverId, key);
        try
        {
            DashboardLog.Info($"action: displayxr-cli {cmd} (value on standard input, not logged)");
            var r = await Cli.RunWithInputAsync(cmd, value, ActionTimeout);
            value = ""; // drop this frame's reference as soon as the write is done
            LastActionFailed = !r.Ok;
            LastAction = OptionCommands.IsStdinUnsupported(r) ? OptionCommands.SecretSetUnsupported : r.Report;
            if (!r.Ok) DashboardLog.Info($"action: {cmd} failed (exit {r.ExitCode})");
        }
        catch (Exception ex)
        {
            LastActionFailed = true;
            LastAction = ex.Message;
            DashboardLog.Error("action", ex);
        }
        finally
        {
            ActionRunning = false;
            Bump();
        }
        await LoadDriverOptionsAsync(driverId, force: true);
    }

    public bool DpLoading { get; private set; }
    private DateTime? _dpWhen;
    private bool _dpReloadPending;

    /// <summary>
    /// <c>dp list --json</c>. Since the per-screen overrides it loads every
    /// plug-in (a headless instance, ~10 s), so it is never polled: read when a
    /// page that needs it is shown and the last read is older than
    /// <paramref name="maxAge"/> (rapid page switching reuses it), on Refresh
    /// and after a change (<paramref name="force"/>), one read at a time.
    /// </summary>
    public async Task LoadDpAsync(bool force = false, TimeSpan? maxAge = null)
    {
        if (DpLoading)
        {
            // A change landed while an older read is in flight: read once more after it.
            if (force) _dpReloadPending = true;
            return;
        }
        if (!force && Dp is not null && _dpWhen is { } t && DateTime.Now - t < (maxAge ?? TimeSpan.FromSeconds(30))) return;
        DpLoading = true;
        Bump();
        try
        {
            var r = await Cli.RunAsync(CliArgs.Words("dp list --json"), InfoTimeout);
            if (r.Ok && DpList.TryParse(r.Json, out var list)) { Dp = list; DpError = null; _dpWhen = DateTime.Now; }
            else DpError = r.Ok ? "Could not read 'displayxr-cli dp list --json'." : r.Summary;
        }
        catch (Exception ex) { DpError = ex.Message; DashboardLog.Error("dp list", ex); }
        finally { DpLoading = false; }
        Bump();
        if (_dpReloadPending)
        {
            _dpReloadPending = false;
            await LoadDpAsync(force: true);
        }
    }

    public async Task LoadPerfAsync(bool force)
    {
        if (!force && PerfWhen is { } t && DateTime.Now - t < TimeSpan.FromSeconds(5)) return;
        try
        {
            var r = await Cli.RunAsync(CliArgs.Words("perf list --json"), ActionTimeout);
            if (r.Ok && PerfStateParser.TryParse(r.Json, out var p)) { Perf = p; PerfError = null; PerfWhen = DateTime.Now; }
            else PerfError = r.Ok ? "Could not read 'displayxr-cli perf list --json'." : r.Summary;
        }
        catch (Exception ex) { PerfError = ex.Message; DashboardLog.Error("perf list", ex); }
        Bump();
    }

    /// <summary>
    /// <c>perf list --all --json</c>: read when the Developer settings section is
    /// expanded, on Refresh and after a reset (<paramref name="force"/>) — never
    /// polled. One read at a time.
    /// </summary>
    public async Task LoadPerfAllAsync(bool force)
    {
        if (PerfAllLoading)
        {
            if (force) _perfAllReloadPending = true;
            return;
        }
        if (!force && PerfAll is not null) return;
        PerfAllLoading = true;
        Bump();
        try
        {
            var r = await Cli.RunAsync(CliArgs.Words("perf list --all --json"), ActionTimeout);
            if (r.Ok && DevLeverList.TryParse(r.Json, out var list)) { PerfAll = list; PerfAllError = null; }
            else PerfAllError = r.Ok ? "Could not read 'displayxr-cli perf list --all --json'." : r.Summary;
        }
        catch (Exception ex) { PerfAllError = ex.Message; DashboardLog.Error("perf list --all", ex); }
        finally { PerfAllLoading = false; }
        Bump();
        if (_perfAllReloadPending)
        {
            _perfAllReloadPending = false;
            await LoadPerfAllAsync(force: true);
        }
    }

    public async Task RunSelftestAsync()
    {
        if (SelftestRunning) return;
        SelftestRunning = true;
        SelftestError = null;
        Bump();
        try
        {
            var r = await Cli.RunAsync(CliArgs.Words("selftest --json"), SelftestTimeout);
            if (r.Started && !r.TimedOut && SelftestResult.TryParse(r.Json, DateTime.Now, out var st)) Selftest = st;
            else
            {
                SelftestError = r.Summary;
                DashboardLog.Warn($"selftest: exit {r.ExitCode}, timed out {r.TimedOut}, {r.Stdout.Length} bytes stdout; stderr tail: {Tail(r.Stderr)}");
            }
        }
        catch (Exception ex) { SelftestError = ex.Message; DashboardLog.Error("selftest", ex); }
        finally
        {
            SelftestRunning = false;
            Bump();
        }
    }

    /// <summary>
    /// Run CLI writes in order (one writer, the CLI; the dashboard never
    /// writes a setting itself), stop at the first failure, then re-read the
    /// resolved state: what the page shows is what the chain resolved, never
    /// what the click assumed.
    /// </summary>
    public async Task RunActionsAsync(string area, params CliArgs[] commands)
    {
        if (ActionRunning) return;
        ActionRunning = true;
        LastActionArea = area;
        Bump();
        try
        {
            CliResult? last = null;
            var notes = new List<string>();
            foreach (var cmd in commands)
            {
                DashboardLog.Info($"action: displayxr-cli {cmd}");
                last = await Cli.RunAsync(cmd, ActionTimeout);
                notes.AddRange(last.Notes);
                if (!last.Ok) break;
            }
            if (last is not null)
            {
                LastActionFailed = !last.Ok;
                // Verbatim: the CLI's own words (the pages say what needs admin) — its result line
                // and every note / warning of every command run, not only the first line.
                LastAction = CliResult.Compose(last.Summary, notes);
                foreach (var n in notes) DashboardLog.Info($"action: {n}");
            }
        }
        catch (Exception ex)
        {
            LastActionFailed = true;
            LastAction = ex.Message;
            DashboardLog.Error("action", ex);
        }
        finally
        {
            ActionRunning = false;
            Bump();
        }
        if (area is "perf" or "devperf") await LoadPerfAsync(force: true);
        if (area == "devperf" || (area == "perf" && PerfAll is not null)) await LoadPerfAllAsync(force: true);
        if (area is "dp" or "screen-dp") await LoadDpAsync(force: true);
        if (area == "workspace") await LoadWorkspaceAsync(force: true);
        if (area == "runtime") await LoadInfoAsync(force: true);
        // ADR-054 N3e: a policy write re-reads that class (and the DP list the Displays page shares).
        foreach (var c in ComponentClasses.All)
            if (area == PolicyCommands.Area(c))
            {
                await LoadPolicyAsync(c, force: true);
                if (c == ComponentClass.Display) await LoadDpAsync(force: true);
                // N6 Part 2: Enabled / Preferred change what the provider probe ranks (info's tracking block).
                if (c == ComponentClass.Tracking) await LoadInfoAsync(force: true);
            }
        // #2181: a per-app pin write re-reads the input list (pins + live holders).
        if (area == PolicyCommands.AppArea) await LoadPolicyAsync(ComponentClass.Input, force: true);
    }

    private static string Tail(string s) => s.Length <= 400 ? s : s[^400..];

    // ── Locally built models (conversion-provider-discovery.md §5.6.5) ─────
    // The rows come from `conv models list --json`; Build, Cancel, Remove and Withdraw are CLI
    // verbs. One build at a time from this Dashboard (the store allows one per recipe anyway).

    public ModelBuildList? ModelBuilds { get; private set; }
    public bool ModelBuildsLoading { get; private set; }
    /// <summary>The model building now (pack/model), its progress from <c>--events</c>.</summary>
    public string? BuildingKey { get; private set; }
    public BuildProgress? BuildNow { get; private set; }
    private IWatchProcess? _build;
    private readonly Dictionary<string, BuildProgress> _buildResults = new();
    private readonly HashSet<string> _buildTicks = new();

    /// <summary>How the last build of a model ended (its result line), until the next one.</summary>
    public BuildProgress? BuildResultOf(string key) => _buildResults.TryGetValue(key, out var r) ? r : null;
    /// <summary>The accept tick: kept for this session only, never pre-ticked, cleared after each build.</summary>
    public bool BuildTicked(string key) => _buildTicks.Contains(key);
    public void SetBuildTicked(string key, bool on)
    {
        if (on) _buildTicks.Add(key); else _buildTicks.Remove(key);
        Bump();
    }
    public void DismissBuildResult(string key)
    {
        if (_buildResults.Remove(key)) Bump();
    }

    /// <summary><c>conv models list --json</c>: on Components show, after every build action. An older CLI lists no buildable model.</summary>
    public async Task LoadModelBuildsAsync()
    {
        if (ModelBuildsLoading) return;
        ModelBuildsLoading = true;
        Bump();
        try
        {
            var r = await Cli.RunAsync(ModelBuildCommands.List, InfoTimeout);
            if (r.Started && !r.TimedOut && ModelBuildList.TryParse(r.Json, out var list)) ModelBuilds = list;
        }
        catch (Exception ex) { DashboardLog.Error("conv models list", ex); }
        finally { ModelBuildsLoading = false; }
        Bump();
    }

    /// <summary>
    /// Build: with the tick, <c>conv research on</c> first (the tick says it turns research-only
    /// models on for this user), then <c>conv models fetch … --accept-license … --events</c>, whose
    /// NDJSON lines drive the progress; the result line says how it ended.
    /// </summary>
    public async Task StartBuildAsync(BuildableModel m)
    {
        if (BuildingKey is not null) return;
        bool ticked = _buildTicks.Contains(m.Key);
        var commands = ModelBuildRow.BuildCommands(m, ticked);
        BuildingKey = m.Key;
        BuildNow = BuildProgress.Starting;
        _buildResults.Remove(m.Key);
        Bump();
        for (int i = 0; i < commands.Count - 1; i++)
        {
            DashboardLog.Info($"build: displayxr-cli {commands[i]}");
            var r = await Cli.RunAsync(commands[i], ActionTimeout);
            if (!r.Ok)
            {
                FinishBuild(m.Key, BuildNow with { Result = "policy", Hint = r.Summary });
                return;
            }
        }
        var fetch = commands[^1];
        DashboardLog.Info($"build: displayxr-cli {fetch}");
        try
        {
            _build = Cli.StartStream(fetch,
                line => Avalonia.Threading.Dispatcher.UIThread.Post(() =>
                {
                    if (BuildingKey != m.Key || BuildNow is null) return;
                    BuildNow = BuildNow.Apply(line);
                    Bump();
                }),
                code => Avalonia.Threading.Dispatcher.UIThread.Post(() =>
                {
                    var p = BuildNow ?? BuildProgress.Starting;
                    FinishBuild(m.Key, p.Result is null ? p with { Result = code == 0 ? "built" : "build-failed" } : p);
                }),
                note => DashboardLog.Info($"build: {note}"));
        }
        catch (Exception ex)
        {
            DashboardLog.Error("build", ex);
            FinishBuild(m.Key, BuildProgress.Starting with { Result = "build-failed", Hint = ex.Message });
        }
    }

    private void FinishBuild(string key, BuildProgress result)
    {
        DashboardLog.Info($"build: {key} -> {result.Result} {result.Hint}");
        _buildResults[key] = result;
        _buildTicks.Remove(key);
        BuildingKey = null;
        BuildNow = null;
        _build = null;
        Bump();
        _ = LoadModelBuildsAsync();
    }

    /// <summary>Cancel: the CLI creates the build's cancel file; the build ends <c>build-cancelled</c> on its own.</summary>
    public async Task CancelBuildAsync(BuildableModel m)
    {
        DashboardLog.Info($"build: displayxr-cli {ModelBuildCommands.Cancel(m)}");
        var r = await Cli.RunAsync(ModelBuildCommands.Cancel(m), ActionTimeout);
        if (!r.Ok) Toast("The build could not be cancelled. It stops on its own if the Dashboard is closed.");
    }

    public async Task RemoveBuiltModelAsync(BuildableModel m)
    {
        await RunActionsAsync("model-build", ModelBuildCommands.Remove(m));
        await LoadModelBuildsAsync();
    }

    /// <summary>Withdraw: this user's acceptance record goes; AllowResearchOnly stays as it is (Settings turns it off).</summary>
    public async Task WithdrawLicenceAsync(BuildLicence l)
    {
        await RunActionsAsync("model-build", ModelBuildCommands.Withdraw(l));
        await LoadModelBuildsAsync();
    }

    /// <summary>Get / Update the builder: its catalog item (<c>tool.catalog_id</c>) through the install engine, like every install here.</summary>
    public async Task GetBuilderAsync(BuildableModel m)
    {
        if (CatalogRead?.List?.Find(m.ToolCatalogId) is not { } item)
        {
            Toast("The model builder is not in the Catalog that could be read. Try again later.");
            return;
        }
        await RunCatalogAsync(item.HasUpdate ? CatalogVerb.Update : CatalogVerb.Install, item);
        await LoadModelBuildsAsync();
    }

    public bool HasMultipleAdapters => Info?.Gpu is { Probed: true } g && g.Adapters.Count > 1;

    public string? PreferredPlugin => Dp?.Preferred;

    public bool PerfNonDefault => Perf?.AnyNonDefault ?? false;

    public string ElevationNote => Ui.Elevation.IsElevated
        ? "The Dashboard is running as administrator, so it cannot read live status from DisplayXR. Start it from the Start menu, not as administrator, for live details."
        : "";

    public int AppClientCount => Feed.Snapshot?.Clients.Count(c => !c.IsDiag) ?? 0;
}
