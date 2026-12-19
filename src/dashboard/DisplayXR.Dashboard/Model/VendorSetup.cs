// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System.Linq;
using System.Text.Json;

namespace DisplayXR.Dashboard.Model;

/// <summary>
/// A prerequisite's <c>vendor_setup</c> (dxr-get.md § A vendor's own installer): the vendor's own
/// installer, which the engine downloads from the vendor, checks, and opens with its window shown.
/// The engine sends it only when it would run it: which vendor, signer and address is compiled into
/// the engine, never decided here or by the catalog. An older engine or catalog sends none, and the
/// page shows the link it always did.
/// </summary>
/// <param name="After">What the user still does once it is installed. "" when nothing.</param>
public sealed record VendorSetup(string Id, string Vendor, string Version, long Size, string After)
{
    public static VendorSetup? From(JsonElement prereq)
    {
        if (!prereq.TryGetProperty("vendor_setup", out var v) || v.ValueKind != JsonValueKind.Object) return null;
        var s = new VendorSetup(v.Str("id"), v.Str("vendor"), v.Str("version"), v.Long("size"), v.Str("after"));
        return CatalogList.IdIsSafe(s.Id) && s.Vendor.Length is > 0 and <= 60 && !s.Vendor.Any(char.IsControl) && s.Size > 0 ? s : null;
    }

    /// <summary>The button, in two lines: whose software, how big, and whose licence is asked for where.</summary>
    public string ButtonText =>
        $"Download and install {Vendor}'s software ({CatalogText.Bytes(Size)})\n{Vendor}'s installer will ask you to accept its licence";

    /// <summary>Above the button.</summary>
    public string About =>
        $"This is {Vendor}'s own software, not part of DisplayXR. It is downloaded from {Vendor} and checked, then {Vendor}'s installer opens in its own window. Windows asks for your permission.";

    public string Phase => Downloading(null);

    public string Downloading(long? done) =>
        $"Downloading from {Vendor} ({(done is { } d ? CatalogText.Bytes(d) + " of " : "")}{CatalogText.Bytes(Size)}). Then {Vendor}'s installer opens in its own window.";

    /// <summary>Once the download is complete.</summary>
    public string OpenPhase =>
        $"{Vendor}'s installer is open. Follow its steps and accept its licence there. If you don't see it, look for it in the taskbar.";

    /// <summary>"Get it from Ultraleap's website": every ending but success points here too.</summary>
    public string LinkText => $"Get it from {Vendor}'s website";
}

/// <summary>
/// The last step when the item was installed before the vendor's software: the item's own installer
/// once more. It turns off Ultraleap's OpenXR layer, which swaps the hands of a camera on the desk, and
/// can only do that once the layer is there. The Dashboard itself writes nothing of it.
/// </summary>
public sealed record VendorFinish(CatalogItem Item, CatalogPrereq Prereq, VendorSetup Setup)
{
    /// <summary>
    /// Offered because Ultraleap's own installer turned its OpenXR layer back on after the item had
    /// turned it off (<see cref="UltraleapLayer"/>), not right after the vendor's installer ran.
    /// </summary>
    public bool LayerBackOn { get; init; }

    public string ButtonText => $"Finish setting up {Item.Name}";

    public string Phase => LayerBackOn
        ? $"{Item.Name} is set up again to turn Ultraleap's OpenXR layer off, and Windows asks for your permission for DisplayXR."
        : $"{Prereq.Name} is installed. One more step: {Item.Name} is set up again so the two work together, and Windows asks for your permission for DisplayXR.";
}

/// <summary>How a vendor's installer ended, in words.</summary>
public static class VendorSetupText
{
    public const int StillMissing = 46, StillRunning = 47, Unsure = 48, MustNotElevate = 51;

    /// <summary>
    /// <paramref name="present"/>: what the list read afterwards says of the prerequisite; null when it
    /// could not be read. "Installed" needs the engine to have found it AND the list not to disagree.
    /// </summary>
    public static CatalogOutcome Describe(int code, CatalogPrereq p, VendorSetup v, bool? present) =>
        Judge(code, p.Name, v, present) with { Link = LinkOf(p, v) };

    /// <summary>The vendor's own page: the way that always works.</summary>
    private static OutcomeLink? LinkOf(CatalogPrereq p, VendorSetup v) =>
        SafeUrl.TryHttps(p.InfoUrl, out var u) ? new(v.LinkText, u!) : null;

    private static CatalogOutcome Judge(int code, string prereq, VendorSetup v, bool? present)
    {
        string page = $" You can also get it from {v.Vendor}'s website.";
        if (code == CatalogExit.Ok && present != false)
            return new(true, Level.Ok, $"{prereq} is installed",
                v.After, code);
        // It is there, whatever else happened: said, but never as a plain success.
        if (code == Unsure || (present == true && code is not (StillRunning or CatalogExit.Ok)))
            return new(false, Level.Warn, $"{prereq} is on this PC, but its installer reported a problem",
                $"Restart this PC and try it. If it doesn't work, run {v.Vendor}'s installer again." + page, code);
        return code switch
        {
            CatalogExit.Ok or StillMissing => new(false, Level.Info, $"{prereq} was not installed",
                $"{v.Vendor}'s installer was closed or did not finish. Start again whenever you like; the download is kept." + page, code),
            StillRunning => new(false, Level.Info, $"{v.Vendor}'s installer is still open",
                "Finish it in its own window (look in the taskbar), then press Refresh here." + page, code),
            CatalogExit.Offline => new(false, Level.Info, "You're offline",
                "The Catalog couldn't be reached, so nothing was downloaded. Connect and try again." + page, code),
            CatalogExit.BadSignature => new(false, Level.Warn, "The Catalog couldn't be verified",
                "Nothing was downloaded. Try again later." + page, code),
            CatalogExit.DownloadFailed => new(false, Level.Info, "The download didn't finish",
                "Nothing was installed. Check your connection and that there is enough free disk space, then try again: it picks up where it stopped." + page, code),
            CatalogExit.VerifyFailed => new(false, Level.Warn, "The download couldn't be verified",
                $"The file is not exactly the one DisplayXR expects from {v.Vendor}, so it was not opened and was deleted. Nothing was installed." + page, code),
            CatalogExit.InstallerFailed => new(false, Level.Warn, $"{v.Vendor}'s installer could not be opened",
                "Windows did not start it. Nothing was installed." + page, code),
            MustNotElevate => new(false, Level.Info, "Open the Dashboard normally to do this",
                $"It is running as administrator, and {v.Vendor}'s installer must ask for permission itself. Nothing was downloaded." + page, code),
            _ => new(false, Level.Info, $"{prereq} can't be installed from here right now",
                "Nothing was installed." + page, code),
        };
    }

    /// <summary>
    /// The vendor's software is there; <paramref name="code"/> is how the last step ended (null: not run,
    /// declined or not started). Anything but 0 is "one step is left", with the way to do it.
    /// </summary>
    public static CatalogOutcome Finished(VendorFinish f, int? code)
    {
        if (code == CatalogExit.Ok)
            return f.LayerBackOn ? new(true, Level.Ok, $"{f.Item.Name} is set up", "Ultraleap's OpenXR layer is off again. Restart OpenXR apps that are open.", code)
                : new(true, Level.Ok, $"{f.Prereq.Name} is installed", f.Setup.After, code);
        string why = code switch
        {
            null => "",
            CatalogExit.Offline or CatalogExit.DownloadFailed => "The download didn't finish. ",
            CatalogExit.InstallerFailed => "Its installer did not finish: close apps that use DisplayXR first. ",
            _ => "It could not be done just now. ",
        };
        if (f.LayerBackOn)
            return new(false, Level.Warn, $"{f.Item.Name} still needs setting up",
                $"{UltraleapLayer.Line} {why}Press \"{f.ButtonText}\" and choose Yes when Windows asks.", code) { Finish = f };
        return new(false, Level.Warn, $"{f.Prereq.Name} is installed. One step is left",
            $"{f.Item.Name} has to be set up again, or left and right hands may come out swapped. {why}Press \"{f.ButtonText}\" and choose Yes when Windows asks. Removing {f.Item.Name} and installing it again does the same. {f.Setup.After}".TrimEnd(), code)
            { Finish = f };
    }

    public static CatalogOutcome NotStarted(CatalogPrereq p, VendorSetup v) => new(false, Level.Warn, "The install engine did not start",
        $"Nothing was downloaded or installed. Try again, or get it from {v.Vendor}'s website.") { Link = LinkOf(p, v) };

    /// <summary>The wait ended, the work did not.</summary>
    public static CatalogOutcome StoppedWaiting(VendorSetup v) => new(false, Level.Info, "Still working in the background",
        $"The Dashboard stopped waiting. The download goes on, and {v.Vendor}'s installer opens when it is done; close that window if you don't want it. This page updates when it ends, or press Refresh.");
}
