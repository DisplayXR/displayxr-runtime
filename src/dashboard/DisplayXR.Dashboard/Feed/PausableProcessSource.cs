// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.Threading;
using System.Threading.Tasks;
using DisplayXR.Dashboard.Model;

namespace DisplayXR.Dashboard.Feed;

/// <summary>
/// The pages' <c>displayxr-cli</c>, which can be held back for a while: a CLI process loads the
/// installed plug-ins and what they link, so while a vendor's installer replaces such a file none may
/// start (it would keep the file locked). A call made meanwhile starts when <see cref="Resume"/> is
/// called; nothing is refused and nothing is lost.
/// </summary>
public sealed class PausableProcessSource : IProcessSource
{
    private readonly IProcessSource _inner;
    private readonly object _gate = new();
    private TaskCompletionSource? _paused;

    public PausableProcessSource(IProcessSource inner) { _inner = inner; }

    public void Pause()
    {
        lock (_gate) _paused ??= new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
    }

    public void Resume()
    {
        TaskCompletionSource? p;
        lock (_gate) { p = _paused; _paused = null; }
        p?.SetResult();
    }

    private Task Open()
    {
        lock (_gate) return _paused?.Task ?? Task.CompletedTask;
    }

    public IWatchProcess StartWatch(Action<string> onLine, Action<int?> onExit, Action<string> onNote) =>
        _inner.StartWatch(onLine, onExit, onNote);

    public IWatchProcess StartStream(CliArgs args, Action<string> onLine, Action<int?> onExit, Action<string> onNote) =>
        _inner.StartStream(args, onLine, onExit, onNote);

    public async Task<CliResult> RunAsync(CliArgs args, TimeSpan timeout, CancellationToken cancel = default)
    {
        await Open().WaitAsync(cancel).ConfigureAwait(false);
        return await _inner.RunAsync(args, timeout, cancel).ConfigureAwait(false);
    }

    public async Task<CliResult> RunWithInputAsync(CliArgs args, string input, TimeSpan timeout, CancellationToken cancel = default)
    {
        await Open().WaitAsync(cancel).ConfigureAwait(false);
        return await _inner.RunWithInputAsync(args, input, timeout, cancel).ConfigureAwait(false);
    }
}
