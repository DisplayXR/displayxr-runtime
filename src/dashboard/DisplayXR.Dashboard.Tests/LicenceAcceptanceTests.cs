// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json.Nodes;
using System.Threading;
using System.Threading.Tasks;
using DisplayXR.Dashboard.Feed;
using DisplayXR.Dashboard.Model;
using Xunit;

namespace DisplayXR.Dashboard.Tests;

/// <summary>
/// Third-party licence acceptance (dxr-get.md § Third-party licence acceptance): a prerequisite the
/// catalog installs with an item under its own licence is installed only after the user accepted that
/// exact text (its sha256). What is pinned here: the new fields of <c>list --json</c>, the engine
/// command line (<c>--accept-license &lt;name&gt;=&lt;sha&gt;</c>, <c>--front-end dashboard</c>,
/// <c>--accepted-by</c>), the reading of <c>terms --json</c>, and the dialog's rule: the box starts
/// unchecked, Install stays disabled until it is ticked, a text that did not verify can never be
/// accepted, and a recorded acceptance of the same text asks nothing.
///
/// <para>Every licence text and hash here is a FIXTURE, never a real one: the real texts change.</para>
/// </summary>
public class LicenceAcceptanceTests
{
    private const string FixtureText = "FIXTURE TERMS v1. Not a real licence.\n";
    private const string RevisedText = "FIXTURE TERMS v2. Not a real licence; revised.\n";
    private static readonly string Sha = Hash(FixtureText);
    private static readonly string RevisedSha = Hash(RevisedText);

    private static string Hash(string text) => Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(text))).ToLowerInvariant();

    private static string Row(bool needs, bool accepted, string sha) => $$"""
    {"schema":2,"items":[
      {"id":"leia-sr","name":"Leia SR display processor","class":"display_processor","registered_id":"leia-sr",
       "publisher":"displayxr","tier":"listed","installed":null,"available":"2.23.0","state":"not_installed","installable":true,
       "receipt":false,"aliases":[],"recommended":false,"research":false,"detected":"none","size":10,"download":10,"compatible":true,
       "prerequisites":[{"name":"Fixture Runtime","met":false,"installable":true,"replaceable":false,"action":"install",
         "terms_url":"https://example.com/fixture/eula.txt","terms_sha256":"{{sha}}","terms_size":40,
         "terms_accepted":{{(accepted ? "true" : "false")}},"needs_acceptance":{{(needs ? "true" : "false")}}}]}
    ]}
    """;

    private static CatalogItem Item(bool needs = true, bool accepted = false, string? sha = null)
    {
        Assert.True(CatalogList.TryParse(Row(needs, accepted, sha ?? Sha), out var list));
        return Assert.Single(list!.Items);
    }

    private static TermsRead Verified(string sha, string text) =>
        TermsRead.From(0, new JsonObject { ["name"] = "Fixture Runtime", ["url"] = "https://example.com/fixture/eula.txt",
            ["sha256"] = sha, ["actual_sha256"] = sha, ["verified"] = true, ["text"] = text }.ToJsonString(), true, false, null, "Fixture Runtime");

    // ── list --json ─────────────────────────────────────────────────────────

    [Fact]
    public void Prerequisite_ReadsTheAcceptanceFields()
    {
        var p = Assert.Single(Item().Prerequisites);
        Assert.Equal(Sha, p.TermsSha256);
        Assert.Equal(40, p.TermsSize);
        Assert.True(p.NeedsAcceptance);
        Assert.False(p.TermsAccepted);
        Assert.Equal("https://example.com/fixture/eula.txt", p.Terms?.AbsoluteUri);
        Assert.StartsWith("Requires accepting Fixture Runtime's licence", p.TermsLine("Leia SR display processor"));
        Assert.DoesNotContain("which installing", p.TermsLine("x"));
        Assert.Single(LicenceGate.Needed(Item().Prerequisites));
    }

    [Fact]
    public void ARecordedAcceptanceOfTheSameText_AsksNothing()
    {
        // The engine reports the machine's record: accepted, nothing needed. No dialog.
        Assert.Empty(LicenceGate.Needed(Item(needs: false, accepted: true).Prerequisites));
        // An engine that predates the fields: nothing to ask either (it installs as it always did).
        Assert.True(CatalogList.TryParse(Row(false, false, Sha).Replace(",\"needs_acceptance\":false", ""), out var old));
        Assert.Empty(LicenceGate.Needed(old!.Items[0].Prerequisites));
    }

    // ── the engine command line ─────────────────────────────────────────────

    [Fact]
    public void Install_WithAnAcceptance_PassesTheExactText_AndTheEvidence()
    {
        var args = CatalogCommands.Install("leia-sr", new[] { new TermsAcceptance("Fixture Runtime", Sha.ToUpperInvariant()) }, @"PC\alice");
        Assert.Equal(new[]
        {
            "install", "leia-sr", "--yes", "--json", "--no-runtime",
            "--accept-license", $"Fixture Runtime={Sha}",
            "--front-end", "dashboard", "--accepted-by", @"PC\alice",
        }, args.Args);
        // None accepted: the plain command, byte for byte.
        Assert.Equal(CatalogCommands.Install("leia-sr").Args, CatalogCommands.Install("leia-sr", null).Args);
        Assert.Equal(CatalogCommands.Install("leia-sr").Args, CatalogCommands.Install("leia-sr", Array.Empty<TermsAcceptance>()).Args);
        // An acceptance that is not one never reaches the engine.
        Assert.Throws<ArgumentException>(() => CatalogCommands.Install("leia-sr", new[] { new TermsAcceptance("Fixture Runtime", "abc") }));
        Assert.Throws<ArgumentException>(() => CatalogCommands.Install("leia-sr", new[] { new TermsAcceptance("bad\nname", Sha) }));
        // The elevated run carries them too, as an argument vector.
        var psi = DxrGetEngine.ElevatedStartInfo(@"C:\x\dxr-get.exe", args);
        Assert.Contains($"Fixture Runtime={Sha}", psi.ArgumentList);
        Assert.Equal(new[] { "terms", "Fixture Runtime", "--json" }, CatalogCommands.Terms("Fixture Runtime").Args);
    }

    // ── terms --json ────────────────────────────────────────────────────────

    [Fact]
    public void Terms_AVerifiedText_IsKept_AMismatch_IsAnErrorWithNoText()
    {
        var ok = Verified(Sha, FixtureText);
        Assert.True(ok.Verified);
        Assert.Equal(FixtureText, ok.Text);

        string mismatch = new JsonObject { ["name"] = "Fixture Runtime", ["sha256"] = Sha, ["actual_sha256"] = RevisedSha, ["verified"] = false }.ToJsonString();
        var bad = TermsRead.From(CatalogExit.VerifyFailed, mismatch, true, false, null, "Fixture Runtime");
        Assert.False(bad.Verified);
        Assert.Null(bad.Text);
        Assert.Contains("not the one the Catalog names", bad.Error);
        Assert.Contains(Sha[..12], bad.Error);

        // Exit 0 with a text the engine did not call verified, or whose hash differs: not verified either.
        string lies = new JsonObject { ["sha256"] = Sha, ["actual_sha256"] = RevisedSha, ["verified"] = true, ["text"] = RevisedText }.ToJsonString();
        Assert.False(TermsRead.From(0, lies, true, false, null, "Fixture Runtime").Verified);
        Assert.False(TermsRead.From(CatalogExit.DownloadFailed, "", true, false, null, "Fixture Runtime").Verified);
        Assert.False(TermsRead.From(-1, "", false, false, "no exe", "Fixture Runtime").Verified);
    }

    // ── the dialog's rule ───────────────────────────────────────────────────

    [Fact]
    public void Dialog_StartsUnchecked_AndInstallStaysDisabledUntilTicked()
    {
        var m = new LicenceDialogModel("Leia SR display processor", LicenceGate.Needed(Item().Prerequisites));
        Assert.False(m.Entries[0].Ticked);
        Assert.False(m.CanInstall);
        Assert.Null(m.Result());
        Assert.Equal("I agree to the Fixture Runtime licence", m.Entries[0].TickText);

        m.SetTicked(0, true); // before the text arrived: ignored
        Assert.False(m.Entries[0].Ticked);
        m.SetRead(0, Verified(Sha, FixtureText));
        Assert.False(m.CanInstall); // verified, still not ticked
        m.SetTicked(0, true);
        Assert.True(m.CanInstall);
        var accepted = Assert.Single(m.Result()!);
        Assert.Equal(new TermsAcceptance("Fixture Runtime", Sha), accepted);
        m.SetTicked(0, false);
        Assert.False(m.CanInstall);
    }

    [Fact]
    public void Dialog_AMismatchOrARevisedText_CanNeverBeAccepted()
    {
        var m = new LicenceDialogModel("x", LicenceGate.Needed(Item().Prerequisites));
        m.SetRead(0, TermsRead.From(CatalogExit.VerifyFailed,
            new JsonObject { ["sha256"] = Sha, ["actual_sha256"] = RevisedSha, ["verified"] = false }.ToJsonString(), true, false, null, "Fixture Runtime"));
        m.SetTicked(0, true);
        Assert.False(m.Entries[0].CanTick);
        Assert.False(m.CanInstall);
        Assert.NotNull(m.Entries[0].Link); // the link stays

        // The engine verified a text, but not the one this plan names (the terms were revised since the
        // list was read): that is not an acceptance of what will be installed.
        var r = new LicenceDialogModel("x", LicenceGate.Needed(Item().Prerequisites));
        r.SetRead(0, Verified(RevisedSha, RevisedText));
        r.SetTicked(0, true);
        Assert.False(r.CanInstall);
    }

    // ── the service ─────────────────────────────────────────────────────────

    [Fact]
    public async Task Exit44_IsAnsweredBeforeAnyPrompt_WithThePlansPrerequisites()
    {
        string plan = new JsonObject
        {
            ["for"] = "leia-sr",
            ["prerequisites"] = new JsonArray(new JsonObject
            {
                ["name"] = "Fixture Runtime", ["met"] = false, ["installable"] = true, ["action"] = "install",
                ["terms_url"] = "https://example.com/fixture/eula.txt", ["terms_sha256"] = RevisedSha,
                ["terms_accepted"] = false, ["needs_acceptance"] = true,
            }),
        }.ToJsonString();
        var engine = new Engine { First = new CliResult(CatalogExit.NeedsAcceptance, plan, "", false, null) };
        // The list said "accepted" (stale): the engine's plan, with the revised hash, is what is asked.
        var outcome = await new CatalogService(engine, new NoCli()).RunAsync(CatalogVerb.Install, Item(needs: false, accepted: true), _ => { }, default);
        Assert.False(outcome.Ok);
        Assert.Equal(CatalogExit.NeedsAcceptance, outcome.ExitCode);
        Assert.Contains("licence accepted first", outcome.Title);
        Assert.Equal(0, engine.ElevatedRuns);
        var p = Assert.Single(outcome.AcceptanceNeeded!);
        Assert.Equal(RevisedSha, p.TermsSha256);
    }

    [Fact]
    public async Task TheFixtureEngine_RefusesWithoutAcceptance_AndInstallsWithIt()
    {
        var engine = new FixtureCatalogEngine(TestData.Path("catalog-list.json"), TimeSpan.Zero);
        var svc = new CatalogService(engine, new NoCli());
        var sr = (await svc.ListAsync()).List!.Find("leia-sr")!;
        var need = LicenceGate.Needed(sr.Prerequisites);
        Assert.Equal("LeiaSR Runtime", Assert.Single(need).Name);

        // Without acceptance: 44, nothing installed, no prompt.
        var refused = await svc.RunAsync(CatalogVerb.Update, sr, _ => { }, default);
        Assert.Equal(CatalogExit.NeedsAcceptance, refused.ExitCode);
        Assert.Single(refused.AcceptanceNeeded!);
        // The wrong text's hash is no acceptance either.
        var wrong = await svc.RunAsync(CatalogVerb.Update, sr, _ => { }, default, new[] { new TermsAcceptance("LeiaSR Runtime", RevisedSha) });
        Assert.Equal(CatalogExit.NeedsAcceptance, wrong.ExitCode);

        // The dialog: the engine fetches and verifies the (fixture) text; the user ticks.
        var read = await svc.ReadTermsAsync("LeiaSR Runtime");
        Assert.True(read.Verified);
        Assert.StartsWith("FIXTURE LICENCE TEXT", read.Text);
        var m = new LicenceDialogModel(sr.Name, need);
        m.SetRead(0, read);
        m.SetTicked(0, true);
        Assert.True((await svc.RunAsync(CatalogVerb.Update, sr, _ => { }, default, m.Result())).Ok);

        // Recorded: the next read asks nothing.
        Assert.Empty(LicenceGate.Needed((await svc.ListAsync()).List!.Find("leia-sr")!.Prerequisites));
    }

    [Fact]
    public async Task TheFixtureEngine_AServedTextThatDoesNotMatch_IsRefused()
    {
        var doc = JsonNode.Parse(File.ReadAllText(TestData.Path("catalog-list.json")))!.AsObject();
        doc["fixture_terms"]!["LeiaSR Runtime"] = RevisedText; // the server now serves another text
        string file = Path.Combine(Path.GetTempPath(), $"catalog-terms-{Guid.NewGuid():N}.json");
        File.WriteAllText(file, doc.ToJsonString());
        try
        {
            var svc = new CatalogService(new FixtureCatalogEngine(file, TimeSpan.Zero), new NoCli());
            var read = await svc.ReadTermsAsync("LeiaSR Runtime");
            Assert.False(read.Verified);
            Assert.Equal(CatalogExit.VerifyFailed, read.ExitCode);
            Assert.Null(read.Text);
        }
        finally { File.Delete(file); }
    }

    [Fact]
    public void Exit44_HasItsOwnWords()
    {
        var o = CatalogExit.Describe(CatalogVerb.Install, CatalogExit.NeedsAcceptance, "Leia SR display processor");
        Assert.False(o.Ok);
        Assert.Contains("Nothing was installed", o.Text);
        Assert.Contains("accept", o.Text);
    }

    private sealed class Engine : ICatalogEngine
    {
        public CliResult First = new(0, "", "", false, null);
        public int ElevatedRuns;
        public EngineAvailability Availability => EngineAvailability.Ready;
        public string Path => "dxr-get.exe";
        public bool AlreadyElevated => false;
        public Task<CliResult> RunAsync(CliArgs args, TimeSpan timeout, CancellationToken cancel) => Task.FromResult(First);
        public Task<ElevatedResult> RunElevatedAsync(CliArgs args, TimeSpan timeout, CancellationToken stopWaiting, Action? started = null)
        {
            ElevatedRuns++;
            return Task.FromResult(new ElevatedResult(ElevatedEnd.Exited, 0));
        }
    }

    private sealed class NoCli : IProcessSource
    {
        public IWatchProcess StartWatch(Action<string> onLine, Action<int?> onExit, Action<string> onNote) => throw new NotSupportedException();
        public Task<CliResult> RunAsync(CliArgs args, TimeSpan timeout, CancellationToken cancel = default) =>
            Task.FromResult(new CliResult(0, "", "", false, null));
    }
}
