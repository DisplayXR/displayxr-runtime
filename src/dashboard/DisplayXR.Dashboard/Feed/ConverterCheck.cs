// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.Collections.Generic;
using System.Linq;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;
using DisplayXR.Dashboard.Model;

namespace DisplayXR.Dashboard.Feed;

/// <summary>What the running service says about a converter after something it needs was updated.</summary>
public enum ConverterState
{
    /// <summary>One of its capabilities was asked to load and is ready.</summary>
    Works,
    /// <summary>It reports a failure, and kept doing so.</summary>
    Failed,
    /// <summary>Another converter is chosen for every task, or it is turned off: there is nothing to ask it.</summary>
    NotInUse,
    /// <summary>The service did not come back.</summary>
    NoService,
    /// <summary>No answer in time, or no longer waited for.</summary>
    Unknown,
}

/// <summary>
/// Is a converter available again (dxr-get.md § Updating a present prerequisite)? Asked of the service,
/// never headless: a service that kept old files is exactly what this must find.
/// </summary>
public sealed class ConverterCheck
{
    public static readonly TimeSpan Interval = TimeSpan.FromSeconds(1);
    /// <summary>For the service to start and to list the converter.</summary>
    public static readonly TimeSpan ServiceTimeout = TimeSpan.FromSeconds(60);
    /// <summary>A failure must last this long: the first load after a start may be retried.</summary>
    public static readonly TimeSpan FailedFor = TimeSpan.FromSeconds(15);
    /// <summary>A first load can compile for minutes.</summary>
    public static readonly TimeSpan Timeout = TimeSpan.FromMinutes(5);
    private static readonly TimeSpan CallTimeout = TimeSpan.FromSeconds(20);

    private static readonly string[] Dead = { "failed", "absent", "incompatible", "unlicensed" };

    private readonly IProcessSource _cli;
    private readonly Func<TimeSpan> _now;
    private readonly Func<TimeSpan, CancellationToken, Task> _wait;

    public ConverterCheck(IProcessSource cli, Func<TimeSpan>? now = null, Func<TimeSpan, CancellationToken, Task>? wait = null)
    {
        _cli = cli;
        var clock = System.Diagnostics.Stopwatch.StartNew();
        _now = now ?? (() => clock.Elapsed);
        _wait = wait ?? Task.Delay;
    }

    public static CliArgs Status => new("conv", "status", "--json");

    /// <summary>Warm one task (the service's current choice for it). It returns at once.</summary>
    public static CliArgs Warm(string id, string task) => new("conv", "warm", id, task);

    private sealed record Row(string Task, int Cap, string State, bool Selected);

    /// <summary>The rows of <paramref name="id"/>; null when the answer is not the running service's.</summary>
    private static IReadOnlyList<Row>? Rows(string json, string id)
    {
        try
        {
            using var doc = JsonDocument.Parse(json);
            var root = doc.RootElement;
            if (root.GetProperty("source").GetString() != "service") return null;
            return root.GetProperty("tasks").EnumerateArray()
                .Where(t => t.TryGetProperty("provider", out var p) && p.ValueKind == JsonValueKind.String && p.GetString() == id)
                .Select(t => new Row(t.GetProperty("task").GetString() ?? "", t.GetProperty("cap_id").GetInt32(),
                                     t.GetProperty("state").GetString() ?? "", t.GetProperty("selected").GetBoolean()))
                .ToArray();
        }
        catch (Exception ex) when (ex is JsonException or KeyNotFoundException or InvalidOperationException or FormatException) { return null; }
    }

    public async Task<ConverterState> RunAsync(string id, CancellationToken stop)
    {
        var start = _now();
        Row? asked = null;              // the capability that was told to load
        TimeSpan? failing = null, idle = null;
        bool seen = false;              // the service answered
        try
        {
            while (_now() - start < Timeout)
            {
                var r = await _cli.RunAsync(Status, CallTimeout, stop).ConfigureAwait(false);
                var rows = r.Started && !r.TimedOut && r.ExitCode == 0 ? Rows(r.Json, id) : null;
                var now = _now();
                seen |= rows is not null;
                if (rows is not { Count: > 0 })
                {
                    // Not there (any more): the service is starting, or went away.
                    failing = idle = null;
                    if (asked is null && now - start >= ServiceTimeout) return seen ? ConverterState.Failed : ConverterState.NoService;
                }
                else
                {
                    var mine = asked is null ? null : rows.FirstOrDefault(x => x.Task == asked.Task && x.Cap == asked.Cap);
                    bool dead = asked is null ? !rows.Any(x => x.Selected) && rows.Any(x => Dead.Contains(x.State))
                                              : mine is null || Dead.Contains(mine.State);
                    failing = dead ? failing ?? now : null;
                    if (failing is { } f && now - f >= FailedFor) return ConverterState.Failed;
                    if (mine?.State == "ready") return ConverterState.Works;
                    if (asked is null && !dead)
                    {
                        if (rows.FirstOrDefault(x => x.Selected) is { } pick)
                        {
                            idle = null;
                            var w = await _cli.RunAsync(Warm(id, pick.Task), CallTimeout, stop).ConfigureAwait(false);
                            if (w.Started && !w.TimedOut && w.ExitCode == 0) asked = pick;
                        }
                        else
                        {
                            idle ??= now;
                            if (now - idle >= FailedFor) return ConverterState.NotInUse;
                        }
                    }
                }
                await _wait(Interval, stop).ConfigureAwait(false);
            }
        }
        catch (OperationCanceledException) { }
        return ConverterState.Unknown;
    }
}
