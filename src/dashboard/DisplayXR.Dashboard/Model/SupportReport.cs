// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.IO;
using System.Text;
using System.Text.Json;
using DisplayXR.Dashboard.Feed;

namespace DisplayXR.Dashboard.Model;

/// <summary>
/// "Copy report" and "Save report…": the CLI builds the support report
/// (<c>displayxr-cli report</c>: status, info, the ActiveRuntime chain, installed
/// components, providers and the newest logs, redacted) and the dashboard only
/// carries it — to the clipboard, or to a zip the user picks. When the CLI is
/// missing or fails, Copy report falls back to the status snapshot the feed
/// already holds, as it did before the CLI could build a report, and says so.
/// </summary>
public static class SupportReport
{
    /// <summary>The report loads the plug-ins headless when the service is down, and reads the logs.</summary>
    public static readonly TimeSpan Timeout = TimeSpan.FromSeconds(120);

    /// <summary>What the report document names itself (<c>"report"</c> at its root).</summary>
    public const string Kind = "displayxr-support-report";

    public static CliArgs CopyArgs => CliArgs.Words("report --json");

    /// <summary>The zip path is one argument whatever it contains (spaces, quotes, any script).</summary>
    public static CliArgs SaveArgs(string zipPath) => new("report", "--json", "--zip", zipPath);

    public static string DefaultFileName(DateTime now) => $"displayxr-report-{now:yyyyMMdd-HHmmss}.zip";

    /// <summary>
    /// The report to copy, indented; null when the run produced none (the CLI is
    /// missing, timed out, failed, or printed something that is not the report).
    /// </summary>
    public static string? CopyText(CliResult r)
    {
        if (!r.Ok) return null;
        try
        {
            using var doc = JsonDocument.Parse(r.Json);
            if (doc.RootElement.ValueKind != JsonValueKind.Object ||
                !doc.RootElement.TryGetProperty("report", out var kind) ||
                kind.ValueKind != JsonValueKind.String || kind.GetString() != Kind)
                return null;
            return Indent(doc);
        }
        catch (JsonException)
        {
            return null;
        }
    }

    /// <summary>
    /// The old "Copy report": the status snapshot the feed holds, indented (as is
    /// when it does not parse), or a note when there is none yet.
    /// </summary>
    public static string StatusFallback(string? rawStatusJson)
    {
        if (rawStatusJson is null) return "{ \"note\": \"no status snapshot yet\" }";
        try
        {
            using var doc = JsonDocument.Parse(rawStatusJson);
            return Indent(doc);
        }
        catch (JsonException)
        {
            return rawStatusJson;
        }
    }

    /// <summary>Why the full report could not be built, in one line a person can act on.</summary>
    public static string FailureNote(CliResult r)
    {
        if (!r.Started) return $"Full report unavailable ({r.StartError})";
        if (r.TimedOut) return "Full report unavailable (displayxr-cli report did not finish in time)";
        if (IsOldCli(r)) return "Full report unavailable (this displayxr-cli has no 'report'; update the runtime)";
        return $"Full report unavailable ({r.Summary})";
    }

    /// <summary>The outcome of <c>report --json --zip &lt;path&gt;</c>: saved or not, and a line for the toast.</summary>
    public static (bool Ok, string Message) SaveOutcome(CliResult r, string zipPath)
    {
        string name = Path.GetFileName(zipPath);
        if (!r.Started) return (false, $"Could not save the report: {r.StartError}");
        if (r.TimedOut) return (false, "Could not save the report: displayxr-cli report did not finish in time");
        try
        {
            using var doc = JsonDocument.Parse(r.Json);
            var root = doc.RootElement;
            bool ok = root.TryGetProperty("ok", out var okEl) && okEl.ValueKind == JsonValueKind.True;
            if (ok && r.ExitCode == 0) return (true, $"Report saved: {name}");
            string why = root.TryGetProperty("error", out var e) && e.ValueKind == JsonValueKind.String
                ? e.GetString() ?? "" : r.Summary;
            return (false, $"Could not save the report: {why}");
        }
        catch (JsonException)
        {
            return (false, IsOldCli(r)
                ? "Could not save the report: this displayxr-cli has no 'report'; update the runtime"
                : $"Could not save the report: {r.Summary}");
        }
    }

    /// <summary>A CLI from before <c>report</c>: it prints its help with "Unknown command 'report'".</summary>
    private static bool IsOldCli(CliResult r) =>
        r.Stderr.Contains("Unknown command 'report'", StringComparison.Ordinal) ||
        r.Stdout.Contains("Unknown command 'report'", StringComparison.Ordinal);

    private static string Indent(JsonDocument doc)
    {
        using var ms = new MemoryStream();
        using (var w = new Utf8JsonWriter(ms, new JsonWriterOptions
        {
            Indented = true,
            // Keep "<user>", "<redacted>" and non-ASCII readable in the pasted text.
            Encoder = System.Text.Encodings.Web.JavaScriptEncoder.UnsafeRelaxedJsonEscaping,
        }))
            doc.WriteTo(w);
        return Encoding.UTF8.GetString(ms.ToArray());
    }
}
