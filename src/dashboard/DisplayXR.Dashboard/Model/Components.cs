// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.Collections.Generic;
using System.Globalization;
using System.Linq;
using System.Text.Json;

namespace DisplayXR.Dashboard.Model;

// "What is plugged into the runtime", by ROLE, never by product: the runtime
// knows that a workspace controller can connect to host 3D windows, not which
// product that is. Names, vendors and backends are shown verbatim as the
// components report them; the dashboard adds no product wording of its own.

/// <summary>The extra <c>info --json</c> blocks the Components page reads (all optional).</summary>
public sealed record InfoComponents(
    IReadOnlyList<RegisteredController> WorkspaceControllers, bool WorkspaceControllersKnown,
    IReadOnlyList<InputProviderRow> InputProviders, InputSummary? Input, RigRole? Rig,
    LiftModule? Lift, IReadOnlyList<(string Key, string Value)>? StereoCamera, TrackingSummary? Tracking = null)
{
    public static readonly InfoComponents Empty = new(Array.Empty<RegisteredController>(), false,
        Array.Empty<InputProviderRow>(), null, null, null, null);

    /// <summary>Read from the root of <c>info --json</c>; every block may be missing or shaped differently.</summary>
    public static InfoComponents Read(JsonElement root)
    {
        bool wcKnown = root.ValueKind == JsonValueKind.Object && root.TryGetProperty("workspace_controllers", out var wcArr)
                       && wcArr.ValueKind == JsonValueKind.Array;
        var controllers = RegisteredController.ReadAll(root, "workspace_controllers");

        // input_providers: today one summary object; a per-provider array is accepted too
        // (either top-level, or as "providers" inside the summary).
        var providers = new List<InputProviderRow>();
        InputSummary? input = null;
        if (root.ValueKind == JsonValueKind.Object && root.TryGetProperty("input_providers", out var ip))
        {
            IEnumerable<JsonElement> rows = Array.Empty<JsonElement>();
            if (ip.ValueKind == JsonValueKind.Array) rows = ip.EnumerateArray();
            else if (ip.ValueKind == JsonValueKind.Object)
            {
                input = new InputSummary(ip.Int("registered"), ip.Bool("hardware_present"), ip.Bool("evaluated"),
                                         ip.Bool("force_qwerty"), ip.StrOrNull("active_id"), ip.Str("note"));
                rows = ip.Arr("providers");
            }
            providers.AddRange(rows.Where(r => r.ValueKind == JsonValueKind.Object).Select(r => new InputProviderRow(
                r.Str("name", r.Str("display_name", r.Str("id"))), r.Str("id"), r.Bool("hardware_present"),
                r.Bool("active"), r.Str("note"))));
        }

        RigRole? rig = root.Obj("rig_role") is { } rg
            ? new RigRole(rg.Bool("evaluated"), rg.StrOrNull("device"), rg.Str("note")) : null;

        LiftModule? lift = root.Obj("lift_caps") is { } lc
            ? new LiftModule(lc.Bool("probed"), lc.Bool("malformed"), lc.StrOrNull("backend"), lc.Long("modes"),
                             lc.Has("state") ? lc.Long("state") : null, lc.Int("max_streams"), lc.Int("max_views"), lc.Str("note"),
                             // Which module the plug-in found and why it is (not) usable. Absent keys
                             // = an older runtime or plug-in: nothing new is shown.
                             lc.StrOrNull("module_status"), lc.StrOrNull("module_version"), lc.StrOrNull("module_detail"))
            : null;

        var cam = root.Obj("stereo_camera") ?? root.Obj("camera");
        IReadOnlyList<(string, string)>? camera = cam is { } c
            ? c.EnumerateObject().Where(p => p.Value.ValueKind is JsonValueKind.String or JsonValueKind.Number
                                                 or JsonValueKind.True or JsonValueKind.False)
               .Select(p => (p.Name, p.Value.ValueKind == JsonValueKind.String ? p.Value.GetString() ?? "" : p.Value.GetRawText()))
               .ToArray()
            : null;

        // ADR-054 N6 Part 2: the viewer-tracking class (absent from a CLI that predates it).
        var tracking = root.ValueKind == JsonValueKind.Object ? TrackingSummary.Read(root) : null;

        return new InfoComponents(controllers, wcKnown, providers, input, rig, lift, camera, tracking);
    }
}

/// <summary>How a workspace controller is launched (phase 8); null when the CLI predates it.</summary>
public sealed record LaunchConfig(string Mode, string? Hotkey, string Source)
{
    public bool Disabled => Mode == "disabled";
}

/// <summary>
/// A registered workspace controller, from <c>info --json</c>
/// <c>workspace_controllers[]</c> or <c>workspace list --json</c>
/// <c>controllers[]</c> (same shape). <see cref="Connected"/> is null when the
/// source cannot know (headless).
/// </summary>
public sealed record RegisteredController(string Id, string Name, string Version, string Exe, IReadOnlyList<string> Actions,
                                          string Vendor = "", bool? Connected = null, long? Pid = null, LaunchConfig? Launch = null)
{
    public static RegisteredController Read(JsonElement e)
    {
        var l = e.Obj("launch");
        return new RegisteredController(
            e.Str("id"), e.Str("display_name", e.Str("name")), e.Str("version"), e.Str("binary", e.Str("exe")),
            e.Arr("actions").Select(a => a.ValueKind == JsonValueKind.String ? a.GetString() ?? ""
                                       : a.ValueKind == JsonValueKind.Object ? a.Str("name", a.Str("id")) : "")
             .Where(a => a.Length > 0).ToArray(),
            e.Str("vendor"),
            e.Has("connected") && e.GetProperty("connected").ValueKind is JsonValueKind.True or JsonValueKind.False ? e.Bool("connected") : null,
            e.Has("pid") && e.GetProperty("pid").ValueKind == JsonValueKind.Number ? e.Long("pid") : null,
            l is { } lo ? new LaunchConfig(lo.Str("mode", "auto"), lo.StrOrNull("hotkey"), lo.Str("source", "default")) : null);
    }

    public static IReadOnlyList<RegisteredController> ReadAll(JsonElement root, string key) =>
        root.Arr(key).Where(e => e.ValueKind == JsonValueKind.Object).Select(Read).Where(c => c.Id.Length > 0 || c.Name.Length > 0).ToArray();
}

/// <summary><c>displayxr-cli workspace list --json</c> (phase 8).</summary>
public sealed record WorkspaceList(string? ActiveId, IReadOnlyList<RegisteredController> Controllers)
{
    public static bool TryParse(string? json, out WorkspaceList? list)
    {
        list = null;
        if (string.IsNullOrWhiteSpace(json)) return false;
        try
        {
            using var doc = JsonDocument.Parse(json);
            var root = doc.RootElement;
            if (root.ValueKind != JsonValueKind.Object || !root.Has("controllers")) return false;
            list = new WorkspaceList(root.StrOrNull("active_id"), RegisteredController.ReadAll(root, "controllers"));
            return true;
        }
        catch (Exception ex) when (ex is JsonException or InvalidOperationException) { return false; }
    }
}
public sealed record InputProviderRow(string Name, string Id, bool HardwarePresent, bool Active, string Note);
public sealed record InputSummary(int Registered, bool HardwarePresent, bool Evaluated, bool ForceQwerty, string? ActiveId, string Note);
public sealed record RigRole(bool Evaluated, string? Device, string Note);
public sealed record LiftModule(bool Probed, bool Malformed, string? Backend, long Modes, long? State, int MaxStreams, int MaxViews, string Note,
                                string? ModuleStatus = null, string? ModuleVersion = null, string? ModuleDetail = null)
{
    /// <summary>
    /// The chip for <see cref="ModuleStatus"/> (a lowercase enum from the plug-in), or null when the
    /// runtime / plug-in does not report it. An unknown value is shown verbatim, neutral, never an error.
    /// </summary>
    public (string Text, Level Level)? ModuleChip => ModuleStatus switch
    {
        null or "" => null,
        "ready" => ("module ready", Level.Ok),
        "activating" => ("module activating", Level.Info),
        "absent" => ("module not installed", Level.Plain),
        "too_old" => ("module too old", Level.Warn),
        "unlicensed" => ("module unlicensed", Level.Warn),
        "load_failed" => ("module failed to load", Level.Warn),
        "disabled" => ("module turned off", Level.Plain),
        var other => (other, Level.Plain),
    };
}

/// <summary>
/// The one plain word a row may carry for its state, beside its status. Every technical state a
/// component reports (load verdict, Enabled value, provenance verdict, probe, connection) maps onto
/// one of these (<see cref="PlainStates"/>); the technical words themselves are kept for the row's
/// Details (<see cref="ComponentItem.DetailFacts"/>).
/// </summary>
public enum PlainState
{
    /// <summary>No state word (a connected client, a summary line, a catalog row with nothing installed).</summary>
    None,
    /// <summary>Doing its job now: the active display processor, a selected conversion provider, a serving tracker, a connected controller.</summary>
    InUse,
    /// <summary>Loaded or usable, and not the one in use.</summary>
    Ready,
    /// <summary>Registered and allowed, not loaded or not needed now.</summary>
    Standby,
    /// <summary>Its Enabled value (or the loader's verdict) says off.</summary>
    TurnedOff,
    /// <summary>Has no switch of its own, and nothing of its kind is turned on (the conversion module while no converter is selected for any task).</summary>
    Off,
    /// <summary>Installed, and cannot do its job on this machine: a conversion provider whose probe declined (<c>PROBE_DECLINED</c>). Its Enabled value changes nothing.</summary>
    NotAvailable,
    /// <summary>Refused or failed: the provenance gate, a load failure, malformed descriptors, a failing task.</summary>
    NeedsAttention,
}

/// <summary>The pure mapping from the components' technical states to <see cref="PlainState"/>, and its words.</summary>
public static class PlainStates
{
    /// <summary>The chip of a state word; null for <see cref="PlainState.None"/>.</summary>
    public static (string Text, Level Level)? Chip(PlainState s) => s switch
    {
        PlainState.InUse => ("In use", Level.Ok),
        PlainState.Ready => ("Ready", Level.Plain),
        PlainState.Standby => ("Standby", Level.Plain),
        PlainState.TurnedOff => ("Turned off", Level.Plain),
        PlainState.Off => ("Off", Level.Plain),
        PlainState.NotAvailable => ("Not available on this PC", Level.Plain),
        PlainState.NeedsAttention => ("Needs attention", Level.Warn),
        _ => null,
    };

    /// <summary>
    /// The loader's verdicts that are not a failure (u_status_snapshot.c <c>load_is_failure</c>, plus
    /// the conversion class's <c>BUILT_IN</c>, <c>DISABLED</c> and an unreported value); every other verdict is one.
    /// </summary>
    private static bool LoadIsFailure(string load) =>
        load is not ("" or "UNKNOWN" or "ACTIVE" or "LOADED" or "DECLINED" or "NOT_ATTEMPTED" or "NOT_LOADED" or "BUILT_IN" or "DISABLED");

    /// <summary>What the policy row alone decides: refused by the provenance gate, or turned off.</summary>
    private static PlainState? ByPolicy(PolicyRow? r) =>
        r is { Untrusted: true } ? PlainState.NeedsAttention
        : r is { EnabledKnown: true, Enabled: false } ? PlainState.TurnedOff
        : null;

    /// <summary>
    /// A display processor: ACTIVE = In use, LOADED = Ready, DISABLED = Turned off, any failure verdict
    /// (UNTRUSTED, LOAD_FAILED, ABI_MISMATCH, ...) = Needs attention, otherwise (NOT_ATTEMPTED, DECLINED) Standby.
    /// </summary>
    public static PlainState DisplayProcessor(string load, PolicyRow? policy) =>
        ByPolicy(policy) ?? load switch
        {
            "ACTIVE" => PlainState.InUse,
            "LOADED" => PlainState.Ready,
            "DISABLED" => PlainState.TurnedOff,
            var l when LoadIsFailure(l) => PlainState.NeedsAttention,
            _ => PlainState.Standby,
        };

    /// <summary>
    /// The conversion class's load verdict for a provider that loaded and whose probe then said "not
    /// on this machine" (target_conv_status.c: <c>probe()</c> returned XRT_ERROR_PROBER_NOT_SUPPORTED).
    /// It is not a failure and not a provider to turn on: it has no capability here whatever its
    /// Enabled value says.
    /// </summary>
    public const string ProbeDeclined = "PROBE_DECLINED";

    /// <summary>
    /// Whether a conversion provider's load verdict is a failure. <c>NEGOTIATED</c> is the conversion
    /// loader's word for "loaded" (target_conversion_plugin_status_str) and <see cref="ProbeDeclined"/>
    /// is "not on this machine": neither is one. <c>PROBE_FAILED</c> and the loader's refusals are.
    /// </summary>
    public static bool ConversionLoadIsFailure(string load) =>
        load is not ("NEGOTIATED" or ProbeDeclined) && LoadIsFailure(load);

    /// <summary>
    /// A conversion provider: a declined probe = Not available on this PC (decided first: its Enabled
    /// value changes nothing); malformed, a failure verdict or a failing task = Needs attention; off
    /// (its Enabled value or the snapshot's flag) = Turned off; superseded = Standby; selected for a
    /// task = In use; loaded or built in = Ready; otherwise Standby.
    /// </summary>
    public static PlainState ConversionProvider(string load, bool enabled, bool hidden, bool malformed, bool selected,
                                                Level worstTask, PolicyRow? policy)
    {
        if (load == ProbeDeclined) return PlainState.NotAvailable;
        if (malformed || policy is { Untrusted: true } || ConversionLoadIsFailure(load) || worstTask is Level.Warn or Level.Critical)
            return PlainState.NeedsAttention;
        if (ByPolicy(policy) is { } p) return p;
        if (!enabled || load == "DISABLED") return PlainState.TurnedOff;
        if (hidden) return PlainState.Standby;
        if (selected) return PlainState.InUse;
        return load is "LOADED" or "ACTIVE" or "NEGOTIATED" or "BUILT_IN" ? PlainState.Ready : PlainState.Standby;
    }

    /// <summary>
    /// An input provider: In use only when it is the selected one AND its hardware is known to be
    /// present; selected without hardware (absent, or not known) = Ready, like a provider whose
    /// hardware is present but is not selected; otherwise Standby. ("Selected" is <c>input list
    /// --json</c> <c>active</c>: the provider the arbiter would pick, whether or not a device is
    /// plugged in.)
    /// </summary>
    public static PlainState InputProvider(bool active, bool? hardwarePresent, PolicyRow? policy) =>
        ByPolicy(policy) ?? (active && hardwarePresent == true ? PlainState.InUse
                             : active || hardwarePresent == true ? PlainState.Ready
                             : PlainState.Standby);

    /// <summary>The row line of an input provider that is the selected one while no device of it is connected.</summary>
    public const string NoDeviceLine = "No device connected";

    /// <summary>A viewer-tracking provider: serving a screen = In use, its probe found a usable source = Ready, otherwise Standby.</summary>
    public static PlainState TrackingProvider(bool serving, bool usableSource, PolicyRow? policy) =>
        ByPolicy(policy) ?? (serving ? PlainState.InUse : usableSource ? PlainState.Ready : PlainState.Standby);

    /// <summary>A workspace controller: connected = In use, registered and not running = Standby.</summary>
    public static PlainState Controller(bool connected) => connected ? PlainState.InUse : PlainState.Standby;

    /// <summary>The conversion module: malformed or a module that cannot be used = Needs attention, turned off, available = Ready.</summary>
    public static PlainState ConversionModule(bool malformed, bool present, string? moduleStatus) =>
        malformed || moduleStatus is "too_old" or "unlicensed" or "load_failed" ? PlainState.NeedsAttention
        : moduleStatus == "disabled" ? PlainState.TurnedOff
        : present ? PlainState.Ready
        : PlainState.Standby;

    /// <summary>A model pack: installed = Ready; downloading, partly installed, evicted or absent (fetched on use) = Standby.</summary>
    public static PlainState ModelPack(string state) => state == "installed" ? PlainState.Ready : PlainState.Standby;
}

/// <summary>
/// A row's chips, each with the label it carries in the row's Details ("Load state: LOADED",
/// "Signature: signed by ..."). The row itself shows none of them (only its status, one
/// <see cref="PlainState"/> word and "Works with your display"); nothing is dropped.
/// </summary>
public sealed class ChipList
{
    private readonly List<(string Text, Level Level)> _chips = new();
    private readonly List<(string Label, string Text)> _facts = new();

    public void Add(string label, string text, Level level)
    {
        _chips.Add((text, level));
        _facts.Add((label, text));
    }

    public void Add(string label, (string Text, Level Level)? chip)
    {
        if (chip is { } c) Add(label, c.Text, c.Level);
    }

    public IReadOnlyList<(string Text, Level Level)> Chips => _chips.ToArray();
    public IReadOnlyList<(string Label, string Text)> Facts => _facts.ToArray();
}

/// <summary>One row of a Components section.</summary>
/// <param name="BuiltIn">Part of the runtime binary itself (the conversion class's built-in adapter, load verdict
/// <c>BUILT_IN</c>), known even before the class's policy list has been read.</param>
/// <param name="Facts">Each chip with its label, for the row's Details; null = the chips under the label "State".</param>
/// <param name="State">The one plain state word the row shows.</param>
/// <param name="Lines">The row's technical lines (registration, claims, tasks, notes), verbatim; they are listed in
/// Details, labelled by <paramref name="LineFacts"/> (each one under "Note" when that is null).</param>
/// <param name="Summary">The one plain line the row shows under its name (publisher · version, what it drives); null for none.</param>
public sealed record ComponentItem(string Name, Level Level, IReadOnlyList<(string Text, Level Level)> Chips, IReadOnlyList<string> Lines,
                                   RegisteredController? Controller = null, PolicyRow? Policy = null, string? Id = null,
                                   bool BuiltIn = false, IReadOnlyList<(string Label, string Text)>? Facts = null,
                                   PlainState State = PlainState.None, string? Summary = null,
                                   IReadOnlyList<(string Label, string Text)>? LineFacts = null, string? Badge = null)
{
    /// <summary>What the row's Details lists, label by label: its state facts, then its technical lines.</summary>
    public IReadOnlyList<(string Label, string Text)> DetailFacts =>
        (Facts ?? Chips.Select(c => ("State", c.Text)).ToArray())
        .Concat(LineFacts ?? Lines.Where(l => l.Length > 0).Select(l => ("Note", l)).ToArray()).ToArray();
}

/// <summary>One role: what it is, how many are registered / connected, and its rows.</summary>
public sealed record ComponentSection(string Id, string Title, string Role, int Count, int Connected,
                                      string ConnectedLine, IReadOnlyList<ComponentItem> Items, bool Collapsed = false)
{
    public bool IsEmpty => Items.Count == 0;
}

public static class Components
{
    public const string ControllerClass = "CONTROLLER";
    public const string PresentOwnerClass = "PRESENT_OWNER";
    public const string DiagClass = "DIAG";

    private static string Sep => StatusText.Sep;

    private static string Plural(int n, string one, string many) => StatusText.Plural(n, one, many);

    /// <summary>A row's plain line: who makes it and which version ("Acme · version 1.2"), plus one plain fact; null when there is none.</summary>
    public static string? PublisherLine(string vendor, string version, string? extra = null)
    {
        var p = new[] { vendor, version.Length > 0 ? "version " + version : "", extra ?? "" }.Where(x => x.Length > 0).ToArray();
        return p.Length > 0 ? string.Join(Sep, p) : null;
    }

    /// <summary>
    /// Which displays a display driver drives, in plain words: "drives your main display", "drives
    /// Acer DS1", "drives 2 displays"; null when it drives none (the state word says enough).
    /// </summary>
    public static string? DrivesLine(IReadOnlyList<Screen> claimed) => claimed.Count switch
    {
        0 => null,
        1 when claimed[0].Roles.OsMain => "drives your main display",
        1 => $"drives {StatusText.ScreenName(claimed[0])}",
        var n => $"drives {n} displays",
    };

    /// <summary>Every section of Components, in page order: what you have and what you can add. Sections whose source is absent are omitted (stereo camera); running programs are <see cref="RunningPrograms"/>.</summary>
    public static IReadOnlyList<ComponentSection> Build(StatusSnapshot? s, InfoComponents? info, WorkspaceList? workspace = null,
                                                        IReadOnlyDictionary<ComponentClass, PolicyList>? policies = null)
    {
        info ??= InfoComponents.Empty;
        // ADR-054 N3e: the per-class policy (`dp|input|conv list --json`) joins the rows by id.
        static PolicyList? Of(IReadOnlyDictionary<ComponentClass, PolicyList>? d, ComponentClass c) =>
            d is not null && d.TryGetValue(c, out var l) ? l : null;
        // `workspace list --json` (live connected / pid / launch) supersedes info's copy of the same array.
        if (workspace is not null)
            info = info with { WorkspaceControllers = workspace.Controllers, WorkspaceControllersKnown = true };
        var list = new List<ComponentSection>
        {
            DisplayProcessors(s, Of(policies, ComponentClass.Display)),
            WorkspaceController(s, info),
            InputProviders(info, Of(policies, ComponentClass.Input)),
            // With no converter selected for any task, the module's card says so instead of "Standby".
            Conversion(info, NoConverterLine(s, Of(policies, ComponentClass.Conversion)), s),
        };
        // ADR-053: only from a CLI whose snapshot carries the conversion rows.
        if (s is { ConvKnown: true }) list.Add(ConversionProviders(s, Of(policies, ComponentClass.Conversion)));
        // ADR-053 P4: the model store's packs (a CLI that predates the store sends none).
        if (s is { Packs.Count: > 0 }) list.Add(ModelPacks(s));
        // ADR-054 N6 Part 2: only from a CLI that has the tracking class (`tracking list` or info's block).
        // Shown beside the input providers: both feed the viewer / user into the runtime.
        if (Tracking.Section(s, Of(policies, ComponentClass.Tracking), info.Tracking) is { } tr)
            list.Insert(list.FindIndex(x => x.Id == "input_providers") + 1, tr);
        if (StereoCamera(info) is { } cam) list.Add(cam);
        return list;
    }

    /// <summary>
    /// The running programs, by role: apps with their own window (present owners) and status readers
    /// (diagnostics clients). They are processes, not things to install, so they are shown under
    /// Troubleshooting > Running 3D apps rather than on Components.
    /// </summary>
    public static IReadOnlyList<ComponentSection> RunningPrograms(StatusSnapshot? s) => new[]
    {
        ByClass(s, "present_owners", "Apps with their own window", PresentOwnerClass,
            "Apps, such as a browser, that show their own window while DisplayXR adds the 3D."),
        ByClass(s, "diagnostics", "Status readers", DiagClass,
            "Programs that only read DisplayXR's status, such as this Dashboard.", collapsed: true),
    };

    public static ComponentSection DisplayProcessors(StatusSnapshot? s, PolicyList? policy = null)
    {
        var items = new List<ComponentItem>();
        int active = 0;
        foreach (var p in s?.Plugins ?? Array.Empty<PluginInfo>())
        {
            bool isActive = p.Load == "ACTIVE";
            if (isActive) active++;
            var chips = new ChipList();
            chips.Add("Load state", p.Load.Length > 0 ? p.Load : "UNKNOWN", isActive ? Level.Ok : Level.Plain);
            chips.Add("Platform", p.PlatformState, StatusText.PluginLevel(p) is Level.Ok or Level.Plain ? Level.Plain : StatusText.PluginLevel(p));
            if (p.Fallback) chips.Add("Role", "FALLBACK", Level.Plain);
            var pol = policy?.Row(p.Id);
            AddPolicyChips(chips, pol);
            var claimed = s!.Screens.Where(x => x.Claim.PluginId == p.Id).ToList();
            var claims = claimed.Select(x =>
                $"{(StatusText.ShortDevice(x.DeviceName) is { Length: > 0 } d ? d : StatusText.ScreenName(x))} ({x.Claim.Confidence})").ToList();
            string registration = string.Join(Sep, new[] { p.Vendor, p.Version.Length > 0 ? "version " + p.Version : "", $"{p.Id}", $"ProbeOrder {p.ProbeOrder}" }
                .Where(x => x.Length > 0));
            string claimLine = claims.Count > 0 ? "Claims " + string.Join(", ", claims) : "Claims no screen";
            var lines = new List<string> { registration, claimLine };
            var lineFacts = new List<(string, string)> { ("Registration", $"{p.Id}{Sep}ProbeOrder {p.ProbeOrder}"), ("Displays", claimLine) };
            if (p.Hint.Length > 0) { lines.Add(p.Hint); lineFacts.Add(("Note", p.Hint)); }
            if (StatusText.RemedyLine(p.Remedy) is { } upd) { lines.Add(upd); lineFacts.Add(("Update", upd)); } // ADR-045 Am. 2026-11-22
            items.Add(new ComponentItem(p.Name.Length > 0 ? p.Name : p.Id, StatusText.PluginLevel(p), chips.Chips, lines, Policy: pol, Id: p.Id,
                                        Facts: chips.Facts, State: PlainStates.DisplayProcessor(p.Load, pol),
                                        Summary: PublisherLine(p.Vendor, p.Version, DrivesLine(claimed)), LineFacts: lineFacts));
        }
        return new ComponentSection("display_processors", "Displays",
            "Make every DisplayXR app show 3D on your display. A display driver turns what an app draws into what your kind of 3D display shows.",
            items.Count, active, $"{items.Count} installed{Sep}{active} in use", items);
    }

    public static ComponentSection WorkspaceController(StatusSnapshot? s, InfoComponents info)
    {
        var connected = (s?.Clients ?? Array.Empty<Client>()).Where(c => c.Class == ControllerClass).ToList();
        bool workspaceOn = s?.Workspace.Enabled ?? false;
        string? snapName = s?.Workspace.Controller;
        var items = new List<ComponentItem>();
        var matched = new HashSet<long>();

        foreach (var reg in info.WorkspaceControllers)
        {
            var client = connected.FirstOrDefault(c => !matched.Contains(c.Id) && (reg.Pid is { } pid ? c.Pid == pid : Matches(reg, c)));
            if (client is not null) matched.Add(client.Id);
            bool isConnected = reg.Connected ?? client is not null;
            string name = reg.Name.Length > 0 ? reg.Name : reg.Id;
            var lines = new List<string> { Line(name, isConnected, workspaceOn) };
            var lineFacts = new List<(string, string)> { ("Status", lines[0]) };
            var detail = new[] { reg.Vendor, reg.Id.Length > 0 && reg.Id != name ? reg.Id : "", reg.Version.Length > 0 ? "version " + reg.Version : "", reg.Exe }
                .Where(x => x.Length > 0).ToArray();
            if (detail.Length > 0) { lines.Add(string.Join(Sep, detail)); lineFacts.Add(("Registration", lines[^1])); }
            if (client is not null) { lines.Add(ClientLine(client)); lineFacts.Add(("Process", lines[^1])); }
            else if (isConnected && reg.Pid is { } p) { lines.Add($"pid {p}"); lineFacts.Add(("Process", lines[^1])); }
            if (reg.Actions.Count > 0) { lines.Add("Actions: " + string.Join(", ", reg.Actions)); lineFacts.Add(("Actions", string.Join(", ", reg.Actions))); }
            // What the launch box used to carry as chips: the row face carries no technical chip.
            if (reg.Launch is { } launch) lineFacts.Add(("Shortcut", $"set by: {launch.Source}{Sep}mode: {launch.Mode}"));
            string state = isConnected ? (client?.Pid ?? reg.Pid) is { } cp ? $"connected (pid {cp})" : "connected" : "registered, not running";
            items.Add(new ComponentItem(name, isConnected ? Level.Ok : Level.Plain,
                new[] { (state, isConnected ? Level.Ok : Level.Plain) }, lines, reg, State: PlainStates.Controller(isConnected),
                Summary: PublisherLine(reg.Vendor, reg.Version), LineFacts: lineFacts));
        }
        foreach (var c in connected.Where(c => !matched.Contains(c.Id)))
        {
            string name = c.Name.Length > 0 ? c.Name : snapName ?? $"client {c.Id}";
            items.Add(new ComponentItem(name, Level.Ok, new[] { ("connected", Level.Ok) },
                new[] { Line(name, true, workspaceOn), ClientLine(c) }, State: PlainStates.Controller(true),
                LineFacts: new[] { ("Status", Line(name, true, workspaceOn)), ("Process", ClientLine(c)) }));
        }
        if (items.Count == 0 && snapName is not null)
            items.Add(new ComponentItem(snapName, workspaceOn ? Level.Info : Level.Plain, new[] { ("not connected", Level.Plain) },
                new[] { Line(snapName, false, workspaceOn) }, State: PlainStates.Controller(false),
                LineFacts: new[] { ("Status", Line(snapName, false, workspaceOn)) }));

        int nConnected = Math.Max(connected.Count, info.WorkspaceControllers.Count(r => r.Connected == true));
        string summary = nConnected > 0 ? $"{nConnected} running" : "not running";
        return new ComponentSection("workspace_controller", "Spatial desktop",
            "Arrange several 3D apps together on your display. It opens with its shortcut.",
            items.Count, nConnected, $"{summary}{Sep}{(workspaceOn ? "turned on" : "turned off")}"
                + (info.WorkspaceControllersKnown ? $"{Sep}{info.WorkspaceControllers.Count} installed" : ""),
            items);
    }

    private static string Line(string name, bool connected, bool workspaceOn) =>
        $"Workspace controller: {name}{Sep}{(connected ? "connected" : "not connected")}{Sep}workspace {(workspaceOn ? "on" : "off")}";

    private static bool Matches(RegisteredController reg, Client c)
    {
        static string Stem(string p)
        {
            string f = p.Replace('/', '\\');
            int i = f.LastIndexOf('\\');
            f = i >= 0 ? f[(i + 1)..] : f;
            return f.EndsWith(".exe", StringComparison.OrdinalIgnoreCase) ? f[..^4] : f;
        }
        string cn = Stem(c.Name);
        return (reg.Exe.Length > 0 && string.Equals(Stem(reg.Exe), cn, StringComparison.OrdinalIgnoreCase))
            || (reg.Name.Length > 0 && string.Equals(reg.Name, c.Name, StringComparison.OrdinalIgnoreCase))
            || (reg.Id.Length > 0 && string.Equals(reg.Id, cn, StringComparison.OrdinalIgnoreCase));
    }

    private static string ClientLine(Client c)
    {
        var parts = new List<string> { $"pid {c.Pid}", $"id {c.Id}" };
        var flags = StatusText.ClientFlags(c).ToList();
        if (flags.Count > 0) parts.Add(string.Join(" ", flags));
        if (c.Window is { } w) parts.Add("window " + StatusText.WindowText(w));
        return string.Join(Sep, parts);
    }

    public static ComponentSection ByClass(StatusSnapshot? s, string id, string title, string cls, string role, bool collapsed = false)
    {
        var clients = (s?.Clients ?? Array.Empty<Client>()).Where(c => c.Class == cls).ToList();
        var items = clients.Select(c => new ComponentItem(StatusText.ClientName(c), Level.Ok,
            StatusText.ClientFlags(c).Select(f => (f, f == "focused" ? Level.Ok : Level.Plain)).ToArray(),
            new[] { ClientLine(c) }, Facts: StatusText.ClientFlags(c).Select(f => ("Flags", f)).ToArray(),
            LineFacts: new[] { ("Process", ClientLine(c)) })).ToArray();
        return new ComponentSection(id, title, role, items.Length, items.Length,
            items.Length == 0 ? (s is { IsService: true } ? "none running" : "shown when DisplayXR runs in the background") : $"{items.Length} running",
            items, collapsed);
    }

    public static ComponentSection InputProviders(InfoComponents info, PolicyList? policy = null)
    {
        var items = new List<ComponentItem>();
        if (policy is { Rows.Count: > 0 })
        {
            // ADR-054 N3e: `input list --json` names every registered provider (info's
            // input_providers is a summary on most CLIs); its rows carry the policy, info's
            // per-provider rows (when present) add hardware presence and the note.
            foreach (var r in policy.Rows)
            {
                var ip = info.InputProviders.FirstOrDefault(x => x.Id == r.Id);
                bool active = r.Active || ip is { Active: true };
                bool? hardware = InputHardware(info, r.Id);
                var state = PlainStates.InputProvider(active, hardware, r);
                // Selected, and its device known to be absent: the face says so instead of the publisher line
                // (which moves to Details). Not known: nothing is claimed either way.
                bool noDevice = active && hardware == false && state == PlainState.Ready;
                string? publisher = PublisherLine(r.Vendor, r.Version);
                var chips = new ChipList();
                if (ip is not null) chips.Add("Hardware", ip.HardwarePresent ? "hardware present" : "hardware absent", ip.HardwarePresent ? Level.Ok : Level.Plain);
                if (active) chips.Add("State", "active", Level.Ok);
                AddPolicyChips(chips, r);
                var lines = new List<string>();
                if (ip is { Note.Length: > 0 }) lines.Add(ip.Note);
                else if (r.Untrusted && r.ProvenanceReason is { Length: > 0 } why) lines.Add(why);
                IReadOnlyList<(string, string)>? lineFacts = null;
                if (noDevice && publisher is not null)
                    lineFacts = new[] { ("Publisher", publisher) }.Concat(lines.Select(l => ("Note", l))).ToArray();
                items.Add(new ComponentItem(r.Name.Length > 0 ? r.Name : r.Id,
                    state == PlainState.InUse ? Level.Ok : r.Untrusted ? Level.Warn : Level.Plain,
                    chips.Chips, lines, Policy: r, Facts: chips.Facts, State: state,
                    Summary: noDevice ? PlainStates.NoDeviceLine : publisher, LineFacts: lineFacts));
            }
        }
        else
            foreach (var p in info.InputProviders)
                items.Add(new ComponentItem(p.Name.Length > 0 ? p.Name : p.Id, p.Active && p.HardwarePresent ? Level.Ok : Level.Plain,
                    new[] { (p.HardwarePresent ? "hardware present" : "hardware absent", p.HardwarePresent ? Level.Ok : Level.Plain) }
                        .Concat(p.Active ? new[] { ("active", Level.Ok) } : Array.Empty<(string, Level)>()).ToArray(),
                    p.Note.Length > 0 ? new[] { p.Note } : Array.Empty<string>(), Id: p.Id,
                    Facts: new[] { ("Hardware", p.HardwarePresent ? "hardware present" : "hardware absent") }
                        .Concat(p.Active ? new[] { ("State", "active") } : Array.Empty<(string, string)>()).ToArray(),
                    State: PlainStates.InputProvider(p.Active, p.HardwarePresent, null),
                    Summary: p.Active && !p.HardwarePresent ? PlainStates.NoDeviceLine : null));
        if (items.Count == 0 && info.Input is { } sum)
        {
            var lines = new List<string> { sum.Note };
            if (sum.ActiveId is { Length: > 0 } a) lines.Insert(0, "Active: " + a);
            if (sum.ForceQwerty) lines.Add("Keyboard / mouse forced");
            items.Add(new ComponentItem($"{Plural(sum.Registered, "provider", "providers")} registered",
                sum.Evaluated ? Level.Ok : Level.Plain,
                new[]
                {
                    (sum.HardwarePresent ? "hardware present" : "hardware absent", sum.HardwarePresent ? Level.Ok : Level.Plain),
                    (sum.Evaluated ? "evaluated" : "not evaluated", Level.Plain),
                }, lines,
                Facts: new[] { ("Hardware", sum.HardwarePresent ? "hardware present" : "hardware absent"),
                               ("Evaluation", sum.Evaluated ? "evaluated" : "not evaluated") }));
        }
        if (info.Rig is { } rig)
            items.Add(new ComponentItem("Rig (navigation) role", rig.Evaluated ? Level.Ok : Level.Plain,
                new[] { (rig.Evaluated ? "evaluated" : "not evaluated", Level.Plain) },
                new[] { rig.Device is { Length: > 0 } d ? $"Device: {d}" : "", rig.Note }.Where(x => x.Length > 0).ToArray(),
                Facts: new[] { ("Evaluation", rig.Evaluated ? "evaluated" : "not evaluated") }));
        int registered = policy is { Rows.Count: > 0 } ? policy.Rows.Count
                       : info.InputProviders.Count > 0 ? info.InputProviders.Count : info.Input?.Registered ?? 0;
        int connected = info.InputProviders.Count > 0 ? info.InputProviders.Count(p => p.HardwarePresent)
                      : info.Input is { HardwarePresent: true } ? 1 : 0;
        return new ComponentSection("input_providers", "Input",
            "Controllers, hands and pens for your apps. Without a device, the keyboard and mouse do the job.",
            registered, connected,
            info.Input is null && info.InputProviders.Count == 0 && policy is null ? "not read yet"
                : $"{registered} installed{Sep}{(connected > 0 ? "device connected" : "no device connected")}",
            items);
    }

    /// <summary>
    /// Whether the hardware of input provider <paramref name="id"/> is present, from <c>info --json</c>
    /// <c>input_providers</c>: its own row's <c>hardware_present</c> when the CLI lists providers; else
    /// the summary's <c>hardware_present</c> when the summary is about this provider
    /// (<c>active_id</c>), or when it says no provider's hardware is present (the section's "no device
    /// connected"). Null when not known (info not read, or the summary is about another provider).
    /// </summary>
    public static bool? InputHardware(InfoComponents info, string id)
    {
        if (info.InputProviders.FirstOrDefault(x => x.Id == id) is { } row) return row.HardwarePresent;
        if (info.InputProviders.Count > 0) return null;
        if (info.Input is not { } sum) return null;
        if (sum.ActiveId == id || !sum.HardwarePresent) return sum.HardwarePresent;
        return null;
    }

    /// <summary>
    /// The row name of the display driver's converter, in every state (available or not, a backend
    /// named or not). Its backend id (the plug-in's own word) is a line of Details, never the name.
    /// </summary>
    public const string ModuleName = "Converter";

    /// <summary>What <c>lift_caps.backend</c> reads when the conversion service, not the display driver, answers.</summary>
    public const string ConversionServiceBackend = "conversion";

    /// <summary>
    /// The real backend behind the conversion service's generic <see cref="ConversionServiceBackend"/>
    /// (#2975): the <c>backend</c> of each task's selected capability in the status snapshot, e.g.
    /// <c>onnxruntime-cpu</c> after a GPU warm fell back to the CPU. One backend reads as itself; several
    /// name their tasks (<c>onnxruntime-dml (Depth from a photo), onnxruntime-cpu (Depth from video)</c>).
    /// Null when the snapshot names none (no task selected, or a CLI that predates the task backend).
    /// </summary>
    public static string? SelectedBackends(StatusSnapshot? s)
    {
        if (s is null) return null;
        var groups = s.Tasks.Where(t => t.Selected && t.Backend.Length > 0)
                      .GroupBy(t => t.Backend, StringComparer.Ordinal)
                      .ToList();
        if (groups.Count == 0) return null;
        if (groups.Count == 1) return groups[0].Key;
        return string.Join(", ", groups.Select(g =>
            $"{g.Key} ({string.Join(", ", g.Select(t => StatusText.ConversionTaskLabel(t.Task)).Distinct())})"));
    }

    /// <summary>
    /// The converter the display driver reports (<c>info --json</c> <c>lift_caps</c>).
    /// <paramref name="noConverter"/> is <see cref="NoConverterLine"/>: when it is set and the display
    /// driver has no converter, the card reads "Off" with that sentence, never "Standby" with "none available".
    /// <paramref name="s"/> supplies the real backend when the conversion service answers for the
    /// display driver (<see cref="SelectedBackends"/>); without it the Backend line reads as reported.
    /// </summary>
    public static ComponentSection Conversion(InfoComponents info, string? noConverter = null, StatusSnapshot? s = null)
    {
        var items = new List<ComponentItem>();
        var l = info.Lift;
        // backend "conversion" is the runtime's conversion service answering (ipc_server_conv.c): its
        // providers have their own section. It is not a converter in the display driver.
        bool service = l?.Backend == ConversionServiceBackend;
        bool present = l is { Probed: true, Malformed: false } && !service && (l.Modes != 0 || l.Backend is { Length: > 0 });
        if (l is not null && (l.Probed || l.Note.Length > 0))
        {
            var lines = new List<string>();
            if (l.Probed)
                lines.Add(string.Join(Sep, new[]
                {
                    $"modes 0x{l.Modes.ToString("x", CultureInfo.InvariantCulture)}",
                    l.State is { } st ? $"state {st}" : "",
                    l.MaxStreams > 0 ? $"{l.MaxStreams} streams" : "",
                    l.MaxViews > 0 ? $"up to {l.MaxViews} views" : "",
                }.Where(x => x.Length > 0)));
            // Which module the plug-in found (its own version string) and, when it is not usable, why.
            // module_detail is the plug-in's prose: shown as-is, never parsed.
            if (l.ModuleChip is not null)
            {
                string version = l.ModuleVersion is { Length: > 0 } v ? $"Module {v}" : "";
                string detail = l.ModuleDetail ?? "";
                string line = string.Join(Sep, new[] { version, detail }.Where(x => x.Length > 0));
                if (line.Length > 0) lines.Insert(0, line);
            }
            if (l.Note.Length > 0) lines.Add(l.Note);
            var chips = new ChipList();
            chips.Add("State", l.Malformed ? "malformed" : present ? "available" : l.Probed ? "none" : "not probed",
                      l.Malformed ? Level.Critical : present ? Level.Ok : Level.Plain);
            chips.Add("Module", l.ModuleChip);
            var state = PlainStates.ConversionModule(l.Malformed, present, l.ModuleStatus);
            bool off = noConverter is not null && state == PlainState.Standby;
            var lineFacts = lines.Select(x => ("Details", x)).ToList();
            // The service's generic word names no backend: the selected capabilities' own do (#2975).
            string? backend = service ? SelectedBackends(s) ?? l.Backend : l.Backend;
            if (backend is { Length: > 0 }) lineFacts.Insert(0, ("Backend", backend));
            items.Add(new ComponentItem(ModuleName,
                l.Malformed ? Level.Critical : present ? Level.Ok : Level.Plain,
                chips.Chips, lines, Facts: chips.Facts, State: off ? PlainState.Off : state,
                Summary: off ? noConverter : null, LineFacts: lineFacts));
        }
        return new ComponentSection("conversion", "2D to 3D in the display driver",
            "A 2D-to-3D converter that your display driver reports. Any app can ask it for depth or 3D views.",
            present ? 1 : 0, present ? 1 : 0, l is null ? "not read yet" : present ? "1 available" : noConverter ?? "none available", items);
    }

    /// <summary>The state chip of one task row: READY green, waited-for states blue, terminal states amber.</summary>
    public static (string Text, Level Level) TaskChip(ConvTask t) => t.State switch
    {
        "READY" => ("ready", Level.Ok),
        "INSTALLED" => ("installed (cold)", Level.Info),
        "WARMING" => (t.Progress > 0 ? $"warming {Math.Round(t.Progress * 100)}%" : "warming", Level.Info),
        "DOWNLOADING" => (t.Progress > 0 ? $"downloading {Math.Round(t.Progress * 100)}%" : "downloading", Level.Info),
        "EVICTED" => ("evicted (idle)", Level.Info),
        "DISABLED" => ("disabled", Level.Plain),
        "ABSENT" => ("absent", Level.Plain),
        "FAILED" when t.Reason == "crash_loop" => ("crash loop", Level.Critical),
        "FAILED" => ($"failed ({t.Reason})", Level.Warn),
        "UNLICENSED" => ("unlicensed", Level.Warn),
        "INCOMPATIBLE" => ("incompatible", Level.Warn),
        var other => (other.ToLowerInvariant(), Level.Plain),
    };

    /// <summary>The id of the conversion class's built-in adapter over a display driver's own converter.</summary>
    public const string BuiltInConverterId = "dp-lift";

    /// <summary>The built-in adapter's row name. Its registered name and id are lines of Details.</summary>
    public const string BuiltInConverterName = "Converter in the display driver";

    /// <summary>The one plain line under the built-in adapter's name.</summary>
    public const string BuiltInConverterLine = "Built into the runtime for display drivers that carry their own converter.";

    /// <summary>The section line when no task has a converter and a provider that could convert is turned off.</summary>
    public const string NoConverterOn = "No 2D-to-3D converter is turned on.";

    /// <summary>The section line when no installed provider could convert on this machine, whatever is turned on.</summary>
    public const string NoConverterInstalled = "No 2D-to-3D converter is installed.";

    /// <summary>The conversion class's built-in adapter: by its load verdict, its id, or the policy row's <c>built_in</c>.</summary>
    public static bool IsBuiltInConverter(ConvProvider p, PolicyRow? pol = null) =>
        p.Load == "BUILT_IN" || p.Id == BuiltInConverterId || pol is { BuiltIn: true };

    /// <summary>A built-in adapter the CLI reports as hidden (superseded by a provider): never a row of the page.</summary>
    public static bool IsHiddenBuiltIn(ConvProvider p, PolicyRow? pol = null) => p.Hidden && IsBuiltInConverter(p, pol);

    /// <summary>What a conversion provider row means for <see cref="NoConverterLine"/>.</summary>
    public enum ConverterUse
    {
        /// <summary>Cannot convert on this machine whatever its switch says: its probe declined (<c>load</c> = <c>PROBE_DECLINED</c>), or it is the built-in adapter the CLI reports <c>hidden</c>. Not counted.</summary>
        Unavailable,
        /// <summary>Could convert, and is turned off: <c>enabled</c> false, <c>load</c> = <c>DISABLED</c>, or <c>conv list</c> reports its Enabled value off.</summary>
        TurnedOff,
        /// <summary>Turned on and broken: a failure load verdict, the provenance gate, or malformed descriptors. Its row reads "Needs attention".</summary>
        Broken,
        /// <summary>The built-in adapter, shown: it has no switch.</summary>
        BuiltIn,
        /// <summary>Turned on and able to serve (selected or not: warming, a model or a prerequisite missing).</summary>
        Usable,
    }

    /// <summary>
    /// Classify one provider from what the CLI reports about it: the snapshot row's <c>load</c>,
    /// <c>enabled</c>, <c>hidden</c> and <c>bad_descriptors</c>, and the <c>conv list</c> row's
    /// <c>enabled</c> / <c>enabled_source</c> / <c>built_in</c> / <c>load</c>. A declined probe is
    /// decided first: the provider has no capability here, so its Enabled value says nothing.
    /// (A provider that is turned off is never loaded or probed, so it is taken as one that could convert.)
    /// </summary>
    public static ConverterUse UseOf(ConvProvider p, PolicyRow? pol = null)
    {
        if (IsHiddenBuiltIn(p, pol) || p.Load == PlainStates.ProbeDeclined) return ConverterUse.Unavailable;
        if (IsBuiltInConverter(p, pol)) return ConverterUse.BuiltIn;
        if (!p.Enabled || p.Load == "DISABLED" || pol is { EnabledKnown: true, Enabled: false }) return ConverterUse.TurnedOff;
        if (p.BadDescriptors > 0 || pol is { Untrusted: true } || PlainStates.ConversionLoadIsFailure(p.Load)) return ConverterUse.Broken;
        return ConverterUse.Usable;
    }

    /// <summary>
    /// Why nothing converts, in one sentence. It is about what can convert, not about the Enabled
    /// values alone. Null when a converter is selected for a task or when the CLI predates the
    /// conversion rows. Otherwise, by <see cref="UseOf"/> over the providers, first match:
    /// a turned-on provider that can serve = null (the count line stays; its own row says what it is
    /// waiting for); a provider that could convert is turned off = <see cref="NoConverterOn"/> (a
    /// provider whose probe declined is not one that is on, whatever its Enabled value);
    /// a broken provider or a shown built-in adapter = null (the row says why);
    /// no provider, or only ones that cannot convert here = <see cref="NoConverterInstalled"/>.
    /// </summary>
    public static string? NoConverterLine(StatusSnapshot? s, PolicyList? policy = null)
    {
        if (s is not { ConvKnown: true } || s.Tasks.Any(t => t.Selected)) return null;
        var uses = s.Providers.Select(p => UseOf(p, policy?.Row(p.Id))).ToArray();
        if (uses.Contains(ConverterUse.Usable)) return null;
        if (uses.Contains(ConverterUse.TurnedOff)) return NoConverterOn;
        if (uses.Contains(ConverterUse.Broken) || uses.Contains(ConverterUse.BuiltIn)) return null;
        return NoConverterInstalled;
    }

    /// <summary>
    /// ADR-053 conversion providers, from the status snapshot: one row per provider with its
    /// load / platform state, and one line per task it declares (its readiness and whether
    /// selection picked it). Provider names are the providers' own registration, verbatim; the
    /// built-in adapter has a plain name of its own (<see cref="BuiltInConverterName"/>) and is
    /// not a row while the CLI reports it hidden. The count line never prints a zero.
    /// </summary>
    public static ComponentSection ConversionProviders(StatusSnapshot s, PolicyList? policy = null)
    {
        var items = new List<ComponentItem>();
        var providers = s.Providers;
        for (int i = 0; i < providers.Count; i++)
        {
            var p = providers[i];
            var pol = policy?.Row(p.Id);
            bool builtIn = IsBuiltInConverter(p, pol);
            // Superseded by a provider: not a row (the index i still counts it, the tasks name providers by index).
            if (builtIn && p.Hidden) continue;
            bool malformed = p.BadDescriptors > 0;
            bool usable = p.Enabled && !p.Hidden && !malformed && p.CapCount > 0 && p.Load != PlainStates.ProbeDeclined;
            var chips = new ChipList();
            chips.Add("Load state", p.Load.Length > 0 ? p.Load : "UNKNOWN", usable ? Level.Ok : Level.Plain);
            if (malformed) chips.Add("Descriptors", "malformed", Level.Critical);
            // Enabled: the policy row's chip names the source ("disabled (user)"); the snapshot's
            // bare flag only when `conv list` has not said (or predates enabled_source).
            if (pol?.EnabledChip is { } ec) chips.Add("Enabled setting", ec);
            else if (!p.Enabled) chips.Add("Enabled setting", "disabled", Level.Plain);
            if (p.Hidden) chips.Add("Visibility", "superseded", Level.Plain);
            if (p.Fallback) chips.Add("Role", "FALLBACK", Level.Plain);
            chips.Add("Signature", pol?.ProvenanceChip);
            if (pol is { Untrusted: true }) chips.Add("Publisher check", "Blocked: publisher not verified", Level.Warn);
            var lines = new List<string>
            {
                string.Join(Sep, new[]
                {
                    p.Vendor, p.Version.Length > 0 ? "version " + p.Version : "", p.Id, $"ProbeOrder {p.ProbeOrder}",
                    p.Hosting.Replace('_', '-'), p.LicenceExempt ? "licence: grandfathered" : "licence " + p.LicenceClass,
                }.Where(x => x.Length > 0)),
            };
            var lineFacts = new List<(string, string)>
            {
                ("Registration", string.Join(Sep, new[]
                {
                    p.Id, $"ProbeOrder {p.ProbeOrder}", p.Hosting.Replace('_', '-'),
                    p.LicenceExempt ? "licence: grandfathered" : "licence " + p.LicenceClass,
                }.Where(x => x.Length > 0))),
            };
            // The built-in adapter's own registration name is technical: a line of Details, not the row's name.
            if (builtIn && p.Name.Length > 0) lineFacts.Insert(0, ("Registered name", p.Name));
            if (malformed)
            {
                lines.Add($"{Plural(p.BadDescriptors, "capability", "capabilities")} rejected: {p.DescriptorError}");
                lineFacts.Add(("Descriptors", lines[^1]));
            }
            foreach (var t in s.Tasks.Where(t => t.ProviderIndex == i))
            {
                var (text, _) = TaskChip(t);
                string sel = t.Selected ? "selected" : t.Order is null ? t.Verdict : $"#{t.Order + 1} ({t.Verdict})";
                string load = t.Streams + t.JobsQueued > 0 ? $"{Sep}{t.Streams} streams, {t.JobsQueued} jobs" : "";
                // The label is the task in plain words; its id (what `conv use` takes) ends the line.
                string taskName = $"{StatusText.ConversionTaskLabel(t.Task)}{(t.Composed ? " (depth + view synthesis)" : "")}";
                // The capability's backend (the provider's own word, e.g. a CPU fallback) when it names one.
                string backend = t.Backend.Length > 0 ? $"{Sep}backend {t.Backend}" : "";
                string taskLine = $"{text}{Sep}{sel}{load}{backend}" + (t.CpuStaging ? $"{Sep}CPU staging" : "") + $"{Sep}id {t.Task}";
                lines.Add($"{taskName}: {taskLine}");
                lineFacts.Add((taskName, taskLine));
            }
            if (p.Hint.Length > 0) { lines.Add(p.Hint); lineFacts.Add(("Note", p.Hint)); }
            var worst = s.Tasks.Where(t => t.ProviderIndex == i).Select(TaskChip).Select(c => c.Level)
                         .DefaultIfEmpty(Level.Plain).Max();
            bool selected = s.Tasks.Any(t => t.ProviderIndex == i && t.Selected);
            items.Add(new ComponentItem(builtIn ? BuiltInConverterName : p.Name.Length > 0 ? p.Name : p.Id,
                malformed ? Level.Critical : worst is Level.Critical or Level.Warn ? worst : usable ? Level.Ok : Level.Plain,
                chips.Chips, lines, Policy: pol, Id: p.Id, BuiltIn: builtIn,
                Facts: chips.Facts, State: PlainStates.ConversionProvider(p.Load, p.Enabled, p.Hidden, malformed, selected, worst, pol),
                Summary: builtIn ? BuiltInConverterLine : PublisherLine(p.Vendor, p.Version), LineFacts: lineFacts));
        }
        var served = s.Tasks.Where(t => t.Selected).Select(t => t.Task).Distinct().ToArray();
        int ready = s.Tasks.Count(t => t.Selected && t.State == "READY");
        return new ComponentSection("conversion_providers", "2D to 3D",
            "Turn photos and video into 3D. DisplayXR picks one 2D-to-3D converter for each job, and every app shares it.",
            items.Count, ready,
            NoConverterLine(s, policy) ?? string.Join(Sep, new[]
            {
                // Non-zero parts only: a zero is never printed.
                items.Count > 0 ? $"{items.Count} installed" : "",
                served.Length > 0 ? $"in use for {Plural(served.Length, "task", "tasks")}" : "",
                ready > 0 ? $"{ready} ready" : "",
                s.IsService ? "" : "DisplayXR isn't running in the background",
            }.Where(x => x.Length > 0)),
            items);
    }

    /// <summary>ADR-054 N3e: the policy chips a row carries — Enabled (and its source), Preferred, the provenance verdict.</summary>
    public static void AddPolicyChips(ChipList chips, PolicyRow? pol)
    {
        if (pol is null) return;
        chips.Add("Enabled setting", pol.EnabledChip);
        if (pol.Preferred) chips.Add("Preference", "your choice", Level.Info);
        if (pol.Untrusted) chips.Add("Publisher check", "Blocked: publisher not verified", Level.Warn);
        chips.Add("Signature", pol.ProvenanceChip);
        chips.Add("Licence", pol.LicenceChip); // ADR-054 N5: what the component says about its licence
    }

    /// <summary>The state chip of one model pack: installed green, downloading blue with its percentage, evicted amber.</summary>
    public static (string Text, Level Level) PackChip(ConvPack p) => p.State switch
    {
        "installed" => ("installed", Level.Ok),
        "downloading" => (p.Progress >= 0 ? $"downloading {Math.Round(p.Progress * 100)}%" : "downloading", Level.Info),
        "evicted" => ("evicted (re-downloads on use)", Level.Warn),
        "partial" => ("partly installed", Level.Info),
        "absent" => ("not installed (downloads on use)", Level.Plain),
        var other => (other, Level.Plain),
    };

    private static string Megabytes(long bytes) =>
        bytes >= 1024L * 1024L ? $"{Math.Round(bytes / (1024.0 * 1024.0))} MB" : $"{Math.Max(0, bytes / 1024)} KB";

    /// <summary>
    /// ADR-053 P4: one row per model pack in the runtime-owned store (installed / downloading with
    /// progress / evicted), read from disk by the CLI. Models a pack's provider downloads on demand
    /// are never a failure: a pack that is absent or evicted fetches on first use.
    /// </summary>
    public static ComponentSection ModelPacks(StatusSnapshot s)
    {
        var items = new List<ComponentItem>();
        foreach (var p in s.Packs)
        {
            var chip = PackChip(p);
            var lines = new List<string>
            {
                string.Join(Sep, new[]
                {
                    p.Provider.Length > 0 ? "for " + p.Provider : "",
                    $"{p.ModelsInstalled} of {Plural(p.Models, "model", "models")} installed",
                    $"{Megabytes(p.BytesInstalled)} of {Megabytes(p.BytesTotal)}",
                }.Where(x => x.Length > 0)),
            };
            if (p.State == "downloading" && p.DownloadTotal > 0)
                lines.Add($"downloading {Megabytes(p.DownloadDone)} of {Megabytes(p.DownloadTotal)}");
            if (p.ResearchModels > 0)
                lines.Add($"{Plural(p.ResearchModels, "model is", "models are")} non-commercial: used only with AllowResearchOnly");
            items.Add(new ComponentItem(p.Pack, chip.Level, new[] { chip }, lines, State: PlainStates.ModelPack(p.State),
                Summary: lines[0].Length > 0 ? lines[0] : null, LineFacts: lines.Skip(1).Select(x => ("Note", x)).ToArray()));
        }
        int installed = s.Packs.Count(p => p.State == "installed");
        return new ComponentSection("conversion_models", "2D-to-3D models",
            "Models the 2D-to-3D converters use, kept in one place on this PC. A missing model downloads the first time it is needed.",
            s.Packs.Count, installed,
            $"{installed} of {Plural(s.Packs.Count, "pack", "packs")} installed"
              + (s.ModelStoreRoot is { Length: > 0 } r ? $"{Sep}{r}" : ""),
            items);
    }

    public static ComponentSection? StereoCamera(InfoComponents info)
    {
        if (info.StereoCamera is not { } kv) return null;
        var item = new ComponentItem("Stereo camera", Level.Plain, Array.Empty<(string, Level)>(),
            kv.Select(p => $"{p.Key}: {p.Value}").ToArray(), LineFacts: kv.Select(p => (p.Key, p.Value)).ToArray());
        return new ComponentSection("stereo_camera", "Stereo camera",
            "A camera with two lenses that gives apps left and right pictures through DisplayXR.",
            1, 0, "reported by DisplayXR", new[] { item });
    }
}
