// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.Collections.Generic;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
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

/// <summary>
/// <c>dxr-get terms &lt;name&gt; --json</c>: the licence text, and whether it is the one the catalog names.
/// <see cref="Text"/> is set only when it is exactly the bytes whose SHA-256 the user would accept, decoded
/// here without loss (<see cref="TermsText"/>), in the encoding the engine declared (<see cref="Encoding"/>).
/// </summary>
public sealed record TermsRead(bool Verified, string Name, string? Url, string? Sha256, string? ActualSha256, string? Text,
                               bool Accepted, int ExitCode, string? Error, string? Encoding = null)
{
    /// <summary>
    /// What one finished <c>terms --json</c> run means. The engine hands over the licence bytes exactly as
    /// it hashed them (<c>bytes_base64</c>) with the encoding it found; they are hashed again HERE, and
    /// decoded here with the same strict rules as the engine. A text is kept only when all of that holds:
    /// what the user reads is then exactly what their acceptance names.
    /// </summary>
    public static TermsRead From(int exitCode, string json, bool started, bool timedOut, string? startError, string name)
    {
        if (!started) return Failed(name, exitCode, $"The install engine did not start{(startError is { Length: > 0 } ? $": {startError}" : ".")}");
        if (timedOut) return Failed(name, exitCode, "The licence could not be fetched in time. Check your connection, or open it in your browser.");
        string? url = null, sha = null, actual = null, b64 = null, declared = null, displayError = null;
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
                    b64 = r.StrOrNull("bytes_base64");
                    declared = r.StrOrNull("encoding");
                    displayError = r.StrOrNull("display_error");
                }
            }
            catch (JsonException) { }
        }
        byte[]? bytes = null;
        if (b64 is not null)
        {
            try { bytes = Convert.FromBase64String(b64); }
            catch (FormatException) { }
        }
        // The bytes are the catalog's text: they hash, here, to the hash it names.
        bool hashOk = bytes is not null && LicenceGate.IsSha256(sha)
                      && string.Equals(Convert.ToHexString(SHA256.HashData(bytes)), sha, StringComparison.OrdinalIgnoreCase);
        string? text = null, found = null, why = displayError;
        bool shown = hashOk && TermsText.TryDecode(bytes!, out found, out text, out why);
        if (shown && !string.Equals(found, declared, StringComparison.Ordinal))
        {
            shown = false;
            text = null;
            why = "the text is not in the encoding the install engine names";
        }
        bool ok = exitCode == CatalogExit.Ok && verified && shown
                  && (actual is null || string.Equals(actual, sha, StringComparison.OrdinalIgnoreCase));
        if (ok) return new TermsRead(true, name, url, sha, actual, text, accepted, exitCode, null, found);
        string error =
            verified && (hashOk || displayError is not null) && !shown
                ? $"This licence text cannot be shown here exactly as it is ({why ?? "not displayable"}). It cannot be accepted here, and nothing will be installed. Read it in your browser."
                : exitCode switch
                {
                    CatalogExit.VerifyFailed or CatalogExit.Ok =>
                        $"The licence text at this address is not the one the Catalog names (expected sha256 {Short(sha)}, got {Short(actual)}). It cannot be accepted here until that is fixed; nothing will be installed.",
                    CatalogExit.DownloadFailed or CatalogExit.Offline => "The licence could not be fetched. Check your connection and try again, or open it in your browser.",
                    CatalogExit.NotFetchable => $"The Catalog names no licence text for {name}.",
                    _ => $"The licence could not be read (the install engine stopped with code {exitCode}).",
                };
        // Never keep a text that is not exactly what the user would be accepting.
        // Nor say it was accepted: a record for the catalog's hash is not an acceptance of these bytes.
        return new TermsRead(false, name, url, sha, actual, null, false, exitCode, error, found);
    }

    private static TermsRead Failed(string name, int code, string why) => new(false, name, null, null, null, null, false, code, why);

    private static string Short(string? sha) => sha is { Length: >= 12 } s ? s[..12] + "…" : sha is { Length: > 0 } x ? x : "none";
}

/// <summary>
/// A licence text as bytes, decoded for display exactly: the C# twin of the engine's
/// <c>src/xrt/targets/get/get_terms_text.c</c>, held to the same rules. Accepted: UTF-8 without a BOM,
/// UTF-8 with its BOM, UTF-16 LE / BE with its BOM; strictly valid (no overlong UTF-8, no surrogate in
/// UTF-8, no unpaired surrogate or odd length in UTF-16). Refused: a NUL, any other C0 control but TAB,
/// LF, CR and FF, DEL, and the C1 controls (U+0080..U+009F) — characters a screen does not show as
/// themselves. Anything refused is never offered for acceptance.
/// </summary>
public static class TermsText
{
    /// <summary>The encoding words of <c>dxr-get terms --json</c>.</summary>
    public const string Utf8 = "utf-8", Utf8Bom = "utf-8-bom", Utf16Le = "utf-16le", Utf16Be = "utf-16be";

    public static bool TryDecode(byte[] bytes, out string? encoding, out string? text, out string? why)
    {
        encoding = null;
        text = null;
        why = null;
        string enc = Utf8;
        int at = 0;
        if (bytes.Length >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) (enc, at) = (Utf8Bom, 3);
        else if (bytes.Length >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) (enc, at) = (Utf16Le, 2);
        else if (bytes.Length >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) (enc, at) = (Utf16Be, 2);
        bool wide = enc is Utf16Le or Utf16Be;
        if (wide && (bytes.Length - at) % 2 != 0)
        {
            why = "UTF-16 text of an odd number of bytes";
            return false;
        }
        Encoding decoder = wide
            ? new UnicodeEncoding(bigEndian: enc == Utf16Be, byteOrderMark: false, throwOnInvalidBytes: true)
            : new UTF8Encoding(encoderShouldEmitUTF8Identifier: false, throwOnInvalidBytes: true);
        string s;
        try { s = decoder.GetString(bytes, at, bytes.Length - at); }
        catch (DecoderFallbackException)
        {
            why = wide ? "an unpaired UTF-16 surrogate" : "not valid UTF-8";
            return false;
        }
        foreach (var r in s.EnumerateRunes())
        {
            int cp = r.Value;
            if (cp == 0)
            {
                why = "a NUL character";
                return false;
            }
            bool shownAsItself = cp < 0x20 ? cp is 0x09 or 0x0A or 0x0D or 0x0C : cp != 0x7F && cp is not (>= 0x80 and <= 0x9F);
            if (!shownAsItself)
            {
                why = "a control character a screen does not show as itself";
                return false;
            }
        }
        encoding = enc;
        text = s;
        return true;
    }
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

    /// <param name="prerequisitesOnly">The item is installed and current: only its missing
    /// prerequisites are installed (<see cref="CatalogAction.InstallPrerequisite"/>). Everything the
    /// dialog says is then said of them, never of installing the item.</param>
    /// <param name="updating">They are present and are updated (<see cref="CatalogAction.UpdatePrerequisite"/>).</param>
    public LicenceDialogModel(string itemName, IEnumerable<CatalogPrereq> needed, bool prerequisitesOnly = false, bool updating = false)
    {
        ItemName = itemName;
        Entries = needed.Select(p => new Entry(p)).ToArray();
        PrerequisitesOnly = prerequisitesOnly;
        Updating = updating;
    }

    public string ItemName { get; }
    public IReadOnlyList<Entry> Entries { get; }
    public bool PrerequisitesOnly { get; }
    public bool Updating { get; }

    /// <summary>What Install installs: the prerequisite (prerequisites only, one of them), else the item.</summary>
    public string Subject => PrerequisitesOnly && Entries.Count == 1 ? Entries[0].Prereq.Name
        : PrerequisitesOnly ? $"what {ItemName} needs" : ItemName;

    /// <summary>The window title: "Licence for LeiaSR Runtime" when only it is installed.</summary>
    public string Title => PrerequisitesOnly && Entries.Count == 1 ? $"Licence for {Entries[0].Prereq.Name}"
        : PrerequisitesOnly ? $"Licences for what {ItemName} needs" : $"Licence for {ItemName}";

    /// <summary>The accessible name of the Install button.</summary>
    public string InstallName => $"Accept and {(Updating ? "update" : "install")} {Subject}";

    /// <summary>The button's text.</summary>
    public string InstallText => Updating ? "Update" : "Install";

    public string Intro => PrerequisitesOnly
        ? Entries.Count == 1
            ? $"{InstallText} {Entries[0].Prereq.Name}, which {ItemName} needs. It comes under its own licence. Read it and accept it to continue."
            : $"{InstallText} what {ItemName} needs. It comes under its own licences. Read and accept each one to continue."
        : Entries.Count == 1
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
