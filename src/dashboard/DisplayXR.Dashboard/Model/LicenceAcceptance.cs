// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.Collections.Generic;
using System.Linq;
using System.Text.Json;

namespace DisplayXR.Dashboard.Model;

// Third-party licence acceptance (docs/specs/runtime/dxr-get.md § Third-party licence acceptance).
// A prerequisite the catalog installs with an item (a vendor runtime) runs its installer silently,
// so its own licence page never appears. The engine therefore installs, updates or replaces it only
// when the caller passes `--accept-license <name>=<sha256>` for exactly the text the catalog names,
// or the machine has recorded that acceptance. This file is the Dashboard's half, all pure: the
// `dxr-get terms <name> --json` answer, and the dialog's rule (an UNCHECKED box, Install disabled
// until it is ticked, and never enabled for a text that did not verify).

/// <summary>One acceptance handed to the engine: <c>--accept-license &lt;Name&gt;=&lt;Sha256&gt;</c>.</summary>
public sealed record TermsAcceptance(string Name, string Sha256)
{
    /// <summary>The value of <c>--accept-license</c>. The engine splits it at the last '='.</summary>
    public string Arg => $"{Name}={Sha256.ToLowerInvariant()}";

    /// <summary>
    /// A name the engine can match and a hash of 64 hex digits. The name is one argument of an
    /// argument vector (spaces are fine); a control character or an empty name is not.
    /// </summary>
    public bool IsValid => Name.Length is > 0 and <= 128 && !Name.Any(char.IsControl) && LicenceGate.IsSha256(Sha256);
}

/// <summary><c>dxr-get terms &lt;name&gt; --json</c>: the licence text, and whether it is the one the catalog names.</summary>
public sealed record TermsRead(bool Verified, string Name, string? Url, string? Sha256, string? ActualSha256, string? Text,
                               bool Accepted, int ExitCode, string? Error)
{
    /// <summary>What one finished <c>terms --json</c> run means. A text is kept only when the engine verified it.</summary>
    public static TermsRead From(int exitCode, string json, bool started, bool timedOut, string? startError, string name)
    {
        if (!started) return Failed(name, exitCode, $"The install engine did not start{(startError is { Length: > 0 } ? $": {startError}" : ".")}");
        if (timedOut) return Failed(name, exitCode, "The licence could not be fetched in time. Check your connection, or open it in your browser.");
        string? url = null, sha = null, actual = null, text = null;
        bool verified = false, accepted = false;
        if (!string.IsNullOrWhiteSpace(json))
        {
            try
            {
                using var doc = JsonDocument.Parse(json);
                var r = doc.RootElement;
                if (r.ValueKind == JsonValueKind.Object)
                {
                    url = r.StrOrNull("url");
                    sha = r.StrOrNull("sha256");
                    actual = r.StrOrNull("actual_sha256");
                    verified = r.Bool("verified");
                    accepted = r.Bool("accepted");
                    text = r.StrOrNull("text");
                }
            }
            catch (JsonException) { }
        }
        // Verified means: the engine said so, exited 0, and the text it fetched hashes to the catalog's.
        bool ok = exitCode == CatalogExit.Ok && verified && text is not null && LicenceGate.IsSha256(sha)
                  && (actual is null || string.Equals(actual, sha, StringComparison.OrdinalIgnoreCase));
        if (ok) return new TermsRead(true, name, url, sha, actual, text, accepted, exitCode, null);
        string error = exitCode switch
        {
            CatalogExit.VerifyFailed or CatalogExit.Ok =>
                $"The licence text at this address is not the one the Catalog names (expected sha256 {Short(sha)}, got {Short(actual)}). It cannot be accepted here until that is fixed; nothing will be installed.",
            CatalogExit.DownloadFailed or CatalogExit.Offline => "The licence could not be fetched. Check your connection and try again, or open it in your browser.",
            CatalogExit.NotFetchable => $"The Catalog names no licence text for {name}.",
            _ => $"The licence could not be read (the install engine stopped with code {exitCode}).",
        };
        // Never keep an unverified text: it is not what the user would be accepting.
        return new TermsRead(false, name, url, sha, actual, null, accepted, exitCode, error);
    }

    private static TermsRead Failed(string name, int code, string why) => new(false, name, null, null, null, null, false, code, why);

    private static string Short(string? sha) => sha is { Length: >= 12 } s ? s[..12] + "…" : sha is { Length: > 0 } x ? x : "none";
}

/// <summary>The acceptance rule, for the page and the dialog.</summary>
public static class LicenceGate
{
    public static bool IsSha256(string? s) => s is { Length: 64 } && s.All(char.IsAsciiHexDigit);

    /// <summary>The prerequisites the user must accept before the item can be installed or updated. A recorded acceptance of the same text needs nothing.</summary>
    public static IReadOnlyList<CatalogPrereq> Needed(IEnumerable<CatalogPrereq> prereqs) =>
        prereqs.Where(p => p.NeedsAcceptance && !p.TermsAccepted).ToArray();

    /// <summary>
    /// May the box of <paramref name="p"/> be ticked? Only once the engine verified the text, and the
    /// text it verified is the one the item's plan names (the same sha256).
    /// </summary>
    public static bool CanTick(CatalogPrereq p, TermsRead? read) =>
        read is { Verified: true } && IsSha256(p.TermsSha256)
        && string.Equals(read.Sha256, p.TermsSha256, StringComparison.OrdinalIgnoreCase);

    /// <summary>The acceptance a ticked, verified entry gives; null for anything else.</summary>
    public static TermsAcceptance? Accept(CatalogPrereq p, TermsRead? read, bool ticked) =>
        ticked && CanTick(p, read) ? new TermsAcceptance(p.Name, p.TermsSha256!.ToLowerInvariant()) : null;
}

/// <summary>
/// The licence dialog's state, without the window: one entry per prerequisite to accept, each with
/// its fetched text and its box. Every box starts UNCHECKED; Install is enabled only when every box is
/// ticked over a verified text. Never pre-ticked, never ticked by anything but the user.
/// </summary>
public sealed class LicenceDialogModel
{
    public sealed class Entry
    {
        public Entry(CatalogPrereq prereq) => Prereq = prereq;
        public CatalogPrereq Prereq { get; }
        public TermsRead? Read { get; internal set; }
        public bool Ticked { get; internal set; }
        public bool Loading => Read is null;
        public bool CanTick => LicenceGate.CanTick(Prereq, Read);
        public string TickText => $"I agree to the {Prereq.Name} licence";
        /// <summary>The link that stays visible whatever happens to the fetch.</summary>
        public Uri? Link => SafeUrl.TryHttps(Prereq.TermsUrl, out var u) ? u : SafeUrl.TryHttps(Read?.Url, out var r) ? r : null;
    }

    public LicenceDialogModel(string itemName, IEnumerable<CatalogPrereq> needed)
    {
        ItemName = itemName;
        Entries = needed.Select(p => new Entry(p)).ToArray();
    }

    public string ItemName { get; }
    public IReadOnlyList<Entry> Entries { get; }

    public string Intro => Entries.Count == 1
        ? $"Installing {ItemName} also installs {Entries[0].Prereq.Name}, which comes under its own licence. Read it and accept it to continue."
        : $"Installing {ItemName} also installs software that comes under its own licences. Read and accept each one to continue.";

    public void SetRead(int i, TermsRead read)
    {
        Entries[i].Read = read;
        if (!Entries[i].CanTick) Entries[i].Ticked = false;
    }

    /// <summary>Ticking a box whose text did not verify does nothing.</summary>
    public void SetTicked(int i, bool ticked) => Entries[i].Ticked = ticked && Entries[i].CanTick;

    public bool CanInstall => Entries.Count > 0 && Entries.All(e => e.Ticked && e.CanTick);

    /// <summary>What Install hands to the engine; null while <see cref="CanInstall"/> is false.</summary>
    public IReadOnlyList<TermsAcceptance>? Result() =>
        CanInstall ? Entries.Select(e => LicenceGate.Accept(e.Prereq, e.Read, e.Ticked)!).ToArray() : null;
}
