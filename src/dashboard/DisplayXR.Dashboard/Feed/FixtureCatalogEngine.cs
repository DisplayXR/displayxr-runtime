// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.IO;
using System.Linq;
using System.Text.Json.Nodes;
using System.Threading;
using System.Threading.Tasks;
using DisplayXR.Dashboard.Model;

namespace DisplayXR.Dashboard.Feed;

/// <summary>
/// <c>--fixture</c> with a <c>catalog-list.json</c> beside the snapshot file: the install engine,
/// simulated in memory, so the catalog rows of the Components page can be laid out and clicked through on any platform with
/// no network, no engine and no permission prompt. The file is a <c>dxr-get list --json</c> document
/// (or the engine's offline document, <c>{"offline":true,…}</c>, to see the offline view).
///
/// <para><c>install</c> / <c>uninstall</c> follow the engine's order of answers: what elevation cannot
/// fix first, then exit 50, then the elevated run (a short delay), which moves the item's state. Two
/// keys an item may carry, for the unhappy paths: <c>"fixture_exit": N</c> (the install ends with
/// that exit code; 10, 11 and 41 are answered before the prompt, the rest after it) and
/// <c>"fixture_prompt": "declined"</c> (the permission prompt is answered No).</para>
///
/// <para>Third-party licence acceptance: a prerequisite with <c>"needs_acceptance": true</c> makes
/// <c>install</c> answer 44 (with the plan's <c>prerequisites</c> on stdout) unless the call carries
/// <c>--accept-license &lt;name&gt;=&lt;its terms_sha256&gt;</c>. <c>terms &lt;name&gt; --json</c> answers from the
/// document's top-level <c>"fixture_terms": {"&lt;name&gt;": "&lt;text&gt;"}</c> (a UTF-8 text) or
/// <c>{"&lt;name&gt;": {"base64": "..."}}</c> (raw bytes: a UTF-16 text, a text with a NUL), hashed here, and
/// answered like the engine: the exact bytes as <c>bytes_base64</c> with the <c>encoding</c> found. A text whose
/// hash is not the prerequisite's <c>terms_sha256</c>, or that no front end can show exactly, is exit 21.
/// Fixture texts only.</para>
/// </summary>
public sealed class FixtureCatalogEngine : ICatalogEngine
{
    private readonly JsonObject _doc;
    private readonly object _gate = new();
    private readonly TimeSpan _work;

    public FixtureCatalogEngine(string path, TimeSpan? work = null)
    {
        Path = path;
        _doc = JsonNode.Parse(File.ReadAllText(path)) as JsonObject ?? new JsonObject();
        _work = work ?? TimeSpan.FromSeconds(3);
    }

    /// <summary><c>catalog-list.json</c> beside the fixture file, when there is one.</summary>
    public static FixtureCatalogEngine? Beside(string fixturePath)
    {
        try
        {
            string file = System.IO.Path.Combine(System.IO.Path.GetDirectoryName(System.IO.Path.GetFullPath(fixturePath)) ?? ".", "catalog-list.json");
            return File.Exists(file) ? new FixtureCatalogEngine(file) : null;
        }
        catch (Exception ex)
        {
            DashboardLog.Warn($"fixture catalog: {ex.Message}");
            return null;
        }
    }

    public EngineAvailability Availability => EngineAvailability.Ready;
    public string Path { get; }
    public bool AlreadyElevated => false;

    private bool OfflineDoc => _doc["offline"]?.GetValue<bool>() == true;

    private JsonObject? Item(string id) =>
        (_doc["items"] as JsonArray)?.OfType<JsonObject>().FirstOrDefault(i => i["id"]?.GetValue<string>() == id);

    private static CliResult Exit(int code, string stdout = "", string stderr = "") => new(code, stdout, stderr, false, null);

    public Task<CliResult> RunAsync(CliArgs args, TimeSpan timeout, CancellationToken cancel)
    {
        var a = args.Args.ToArray();
        lock (_gate)
        {
            if (a is ["list", "--installed", "--json"])
            {
                var have = new JsonArray(((_doc["items"] ?? _doc["receipts"]) as JsonArray ?? new JsonArray()).OfType<JsonObject>()
                    .Where(i => i["receipt"]?.GetValue<bool>() == true)
                    .Select(i => (JsonNode)new JsonObject
                    {
                        ["id"] = i["id"]?.GetValue<string>(), ["name"] = i["name"]?.GetValue<string>(),
                        ["class"] = i["class"]?.GetValue<string>(), ["publisher"] = i["publisher"]?.GetValue<string>() ?? "",
                        ["version"] = i["installed"]?.GetValue<string>() ?? "", ["can_uninstall"] = i["can_uninstall"]?.GetValue<bool>() == true,
                    }).ToArray());
                return Task.FromResult(Exit(0, new JsonObject { ["installed"] = have }.ToJsonString()));
            }
            if (OfflineDoc && a is ["list" or "install", ..])
                return Task.FromResult(Exit(CatalogExit.Offline, _doc.ToJsonString(), "OFFLINE: the DisplayXR catalog could not be reached (or it has expired)."));
            if (a is ["list", ..]) return Task.FromResult(Exit(0, _doc.ToJsonString()));
            if (a is ["terms", var name, ..]) return Task.FromResult(Terms(name));
            if (a is ["install", var id, ..])
            {
                if (Item(id) is not { } it) return Task.FromResult(Exit(CatalogExit.NotFetchable));
                int forced = it["fixture_exit"]?.GetValue<int>() ?? 0;
                if (forced is CatalogExit.Offline or CatalogExit.BadSignature or CatalogExit.Incompatible) return Task.FromResult(Exit(forced));
                if (it["compatible"]?.GetValue<bool>() == false) return Task.FromResult(Exit(CatalogExit.Incompatible));
                if (!a.Contains("--again") && it["state"]?.GetValue<string>() is "current" or "newer" && !Updates(it, a)) return Task.FromResult(Exit(0));
                // The engine's order: acceptance (44) is judged before elevation (50).
                if (Unaccepted(it, a) is { Count: > 0 } need)
                    return Task.FromResult(Exit(CatalogExit.NeedsAcceptance, new JsonObject { ["for"] = id, ["prerequisites"] = need }.ToJsonString(),
                                                "requires accepting a licence: --accept-license <name>=<sha256>"));
                return Task.FromResult(Exit(CatalogExit.NeedsAdmin, "", "installing needs an elevated process"));
            }
            if (a is ["uninstall", var uid, ..])
            {
                if (Item(uid) is not { } it || it["receipt"]?.GetValue<bool>() != true) return Task.FromResult(Exit(CatalogExit.NoReceipt));
                // A receipt without an uninstall command: refused before any prompt, like the engine.
                if (it["can_uninstall"]?.GetValue<bool>() != true) return Task.FromResult(Exit(CatalogExit.CannotUninstall));
                if (it["fixture_uninstall_exit"]?.GetValue<int>() is CatalogExit.CannotUninstall) return Task.FromResult(Exit(CatalogExit.CannotUninstall));
                return Task.FromResult(Exit(CatalogExit.NeedsAdmin));
            }
        }
        return Task.FromResult(Exit(CatalogExit.Usage, "", $"fixture: unsupported '{args}'"));
    }

    public async Task<ElevatedResult> RunElevatedAsync(CliArgs args, TimeSpan timeout, CancellationToken stopWaiting, Action? started = null)
    {
        var a = args.Args.ToArray();
        string id = a.Length > 1 ? a[1] : "";
        JsonObject? it;
        lock (_gate) it = Item(id);
        if (it is null) return new(ElevatedEnd.Exited, CatalogExit.NotFetchable);
        if (it["fixture_prompt"]?.GetValue<string>() == "declined") return new(ElevatedEnd.Declined);
        lock (_gate)
            if (a[0] == "install" && Unaccepted(it, a).Count > 0) return new(ElevatedEnd.Exited, CatalogExit.NeedsAcceptance);
        started?.Invoke();
        // Like the real engine, the work is never interrupted: stopping the wait leaves it running.
        var work = Task.Run(async () =>
        {
            await Task.Delay(_work).ConfigureAwait(false);
            return Finish(a, it);
        });
        try { return new(ElevatedEnd.Exited, await work.WaitAsync(stopWaiting).ConfigureAwait(false)); }
        catch (OperationCanceledException) { return new(ElevatedEnd.StoppedWaiting, StillRunning: work); }
    }

    /// <summary>
    /// <c>vendor-setup &lt;id&gt;</c>: ends with the prerequisite's <c>"fixture_vendor_exit"</c>; 0 (or none) also
    /// makes it present, as the vendor's installer would.
    /// </summary>
    public async Task<ElevatedResult> RunDetachedAsync(CliArgs args, TimeSpan timeout, CancellationToken stopWaiting, Action? started = null)
    {
        if (args.Args.ToArray() is not ["vendor-setup", var setup]) return new(ElevatedEnd.Exited, CatalogExit.Usage);
        started?.Invoke();
        var work = Task.Run(async () =>
        {
            await Task.Delay(_work).ConfigureAwait(false);
            lock (_gate)
            {
                var q = (_doc["items"] as JsonArray ?? new JsonArray()).OfType<JsonObject>()
                    .SelectMany(i => (i["prerequisites"] as JsonArray ?? new JsonArray()).OfType<JsonObject>())
                    .FirstOrDefault(x => x["vendor_setup"]?["id"]?.GetValue<string>() == setup);
                if (q is null) return CatalogExit.NotFetchable;
                int code = q["fixture_vendor_exit"]?.GetValue<int>() ?? 0;
                if (code == 0) q["met"] = true;
                return code;
            }
        });
        try { return new(ElevatedEnd.Exited, await work.WaitAsync(stopWaiting).ConfigureAwait(false)); }
        catch (OperationCanceledException) { return new(ElevatedEnd.StoppedWaiting, StillRunning: work); }
    }

    /// <summary>The prerequisites of <paramref name="it"/> that need acceptance and that <paramref name="a"/> does not accept.</summary>
    private static JsonArray Unaccepted(JsonObject it, string[] a)
    {
        var accepted = new System.Collections.Generic.List<string>();
        for (int i = 0; i + 1 < a.Length; i++)
            if (a[i] == "--accept-license") accepted.Add(a[i + 1]);
        var need = new JsonArray();
        foreach (var q in (it["prerequisites"] as JsonArray ?? new JsonArray()).OfType<JsonObject>())
        {
            bool update = a.Contains("--update-prerequisites") && q["update"]?["needs_acceptance"]?.GetValue<bool>() == true;
            if (q["needs_acceptance"]?.GetValue<bool>() != true && !update) continue;
            string want = $"{q["name"]?.GetValue<string>()}={q["terms_sha256"]?.GetValue<string>()}";
            if (!accepted.Any(x => string.Equals(x, want, StringComparison.OrdinalIgnoreCase))) 
            {
                var n = q.DeepClone();
                n["needs_acceptance"] = true; // as in the engine's plan
                need.Add(n);
            }
        }
        return need;
    }

    /// <summary><c>terms &lt;name&gt; --json</c> from <c>fixture_terms</c>.</summary>
    private CliResult Terms(string name)
    {
        var q = (_doc["items"] as JsonArray ?? new JsonArray()).OfType<JsonObject>()
            .SelectMany(i => (i["prerequisites"] as JsonArray ?? new JsonArray()).OfType<JsonObject>())
            .FirstOrDefault(x => x["name"]?.GetValue<string>() == name && x["terms_url"] is not null);
        // A string is a UTF-8 text; {"base64": "..."} is raw bytes (a UTF-16 text, a text with a NUL).
        var served = _doc["fixture_terms"]?[name];
        byte[]? bytes = served switch
        {
            JsonValue v when v.TryGetValue<string>(out var text) => System.Text.Encoding.UTF8.GetBytes(text),
            JsonObject o when o["base64"]?.GetValue<string>() is { } b => Convert.FromBase64String(b),
            _ => null,
        };
        if (q is null || bytes is null) return Exit(CatalogExit.NotFetchable);
        string want = q["terms_sha256"]?.GetValue<string>() ?? "";
        string got = Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(bytes)).ToLowerInvariant();
        bool ok = string.Equals(want, got, StringComparison.OrdinalIgnoreCase);
        // Like the engine: the exact bytes (base64) and the encoding found; a verified text no front
        // end can show exactly is exit 21 with displayable false.
        bool shown = TermsText.TryDecode(bytes, out var encoding, out _, out var why);
        var answer = new JsonObject
        {
            ["name"] = name, ["url"] = q["terms_url"]?.GetValue<string>(), ["sha256"] = want,
            ["size"] = bytes.Length, ["actual_sha256"] = got, ["verified"] = ok,
            ["accepted"] = ok && shown && q["terms_accepted"]?.GetValue<bool>() == true,
            ["recorded"] = q["terms_accepted"]?.GetValue<bool>() == true,
            ["encoding"] = encoding, ["displayable"] = shown,
        };
        if (ok) answer["bytes_base64"] = Convert.ToBase64String(bytes);
        if (!shown) answer["display_error"] = why;
        return Exit(ok && shown ? 0 : CatalogExit.VerifyFailed, answer.ToJsonString());
    }

    /// <summary><c>--update-prerequisites</c>, and a prerequisite with an <c>update</c>.</summary>
    private static bool Updates(JsonObject it, string[] a) =>
        a.Contains("--update-prerequisites")
        && (it["prerequisites"] as JsonArray ?? new JsonArray()).OfType<JsonObject>().Any(q => q["update"] is JsonObject);

    private int Finish(string[] a, JsonObject it)
    {
        lock (_gate)
        {
            if (a[0] == "install")
            {
                bool updates = Updates(it, a);
                if (it["fixture_exit"]?.GetValue<int>() is { } forced and not 0)
                {
                    // Like the engine: an update that started and was not verified is offered again as such.
                    if (updates && forced is CatalogExit.InstallerFailed or CatalogExit.NotUpdated)
                        foreach (var q in (it["prerequisites"] as JsonArray)!.OfType<JsonObject>())
                            if (q["update"] is JsonObject u) u["incomplete"] = true;
                    return forced;
                }
                if (updates)
                    foreach (var q in (it["prerequisites"] as JsonArray)!.OfType<JsonObject>()) q.Remove("update");
                it["installed"] = it["available"]?.GetValue<string>();
                it["state"] = "current";
                // The prerequisites came with it; their accepted licences are recorded.
                foreach (var q in (it["prerequisites"] as JsonArray ?? new JsonArray()).OfType<JsonObject>())
                {
                    if (q["installable"]?.GetValue<bool>() != true) continue;
                    q["met"] = true;
                    q["action"] = "none";
                    if (q["terms_url"] is not null) { q["terms_accepted"] = true; q["needs_acceptance"] = false; }
                }
                it["receipt"] = true;
                // "fixture_no_uninstall": the item installs from an entry that names no uninstall command.
                it["can_uninstall"] = it["fixture_no_uninstall"]?.GetValue<bool>() != true;
                it["download"] = 0;
                return 0;
            }
            if (a[0] == "uninstall")
            {
                it["installed"] = null;
                it["state"] = "not_installed";
                it["receipt"] = false;
                it["can_uninstall"] = false;
                it["download"] = it["size"]?.GetValue<long>() ?? 0;
                return 0;
            }
        }
        return CatalogExit.Usage;
    }
}
