// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using DisplayXR.Dashboard.Feed;
using DisplayXR.Dashboard.Model;
using Xunit;

namespace DisplayXR.Dashboard.Tests;

/// <summary>
/// Copy report / Save report…: the CLI builds the report, the dashboard carries
/// it. What must hold: the report is copied only when it is the report; any
/// failure falls back to the status snapshot with a reason; the zip path is one
/// argument; the save outcome comes from the CLI's own result object.
/// </summary>
public class SupportReportTests
{
    private static CliResult Run(int code, string stdout, string stderr = "", bool timedOut = false, string? startError = null) =>
        new(code, stdout, stderr, timedOut, startError);

    private const string Report = "{\"report\":\"displayxr-support-report\",\"schema\":1,\"reporter\":{\"elevated\":false},\"redaction\":{\"user\":\"<user>\"}}";

    [Fact]
    public void Commands_AreTheReportVerb()
    {
        Assert.Equal(new CliArgs("report", "--json"), SupportReport.CopyArgs);
        var save = SupportReport.SaveArgs(@"C:\Users\A B\Desktop\my report.zip");
        Assert.Equal(new[] { "report", "--json", "--zip", @"C:\Users\A B\Desktop\my report.zip" }, save.Args);
    }

    [Fact]
    public void CopyText_IsTheIndentedReport_WithPlaceholdersReadable()
    {
        // A plug-in line around the document does not break it (CliResult.Json).
        string? text = SupportReport.CopyText(Run(0, "WARN [x] noise\n" + Report + "\n"));
        Assert.NotNull(text);
        Assert.Contains("\"report\": \"displayxr-support-report\"", text);
        Assert.Contains("<user>", text); // not \u003Cuser\u003E
        Assert.Contains("\n", text);
    }

    [Theory]
    [InlineData(1)]   // the CLI failed
    [InlineData(2)]   // a usage error
    public void CopyText_NullOnFailure(int code) =>
        Assert.Null(SupportReport.CopyText(Run(code, Report)));

    [Fact]
    public void CopyText_NullWhenNotTheReport()
    {
        Assert.Null(SupportReport.CopyText(Run(0, "{\"screens\":[]}")));
        Assert.Null(SupportReport.CopyText(Run(0, "Usage: displayxr-cli command")));
        Assert.Null(SupportReport.CopyText(Run(0, "", startError: "displayxr-cli.exe was not found")));
        Assert.Null(SupportReport.CopyText(Run(0, Report, timedOut: true)));
    }

    [Fact]
    public void Fallback_IsTheStatusSnapshot()
    {
        Assert.Contains("\"source\": \"service\"", SupportReport.StatusFallback("{\"source\":\"service\"}"));
        Assert.Equal("not json", SupportReport.StatusFallback("not json"));
        Assert.Contains("no status snapshot yet", SupportReport.StatusFallback(null));
    }

    [Fact]
    public void FailureNote_SaysWhy()
    {
        Assert.Contains("was not found", SupportReport.FailureNote(Run(-1, "", startError: "displayxr-cli.exe was not found")));
        Assert.Contains("did not finish", SupportReport.FailureNote(Run(0, "", timedOut: true)));
        Assert.Contains("update the runtime", SupportReport.FailureNote(Run(1, "", "Unknown command 'report'\n\nDisplayXR-CLI 0.0.1")));
    }

    [Fact]
    public void SaveOutcome_ReadsTheResultObject()
    {
        const string path = "/home/u/displayxr-report.zip";
        var ok = SupportReport.SaveOutcome(Run(0, "{\"ok\":true,\"zip\":\"x\",\"report_bytes\":1}"), path);
        Assert.True(ok.Ok);
        Assert.Equal("Report saved: displayxr-report.zip", ok.Message);

        var bad = SupportReport.SaveOutcome(Run(1, "{\"ok\":false,\"error\":\"could not create the zip file\"}"), path);
        Assert.False(bad.Ok);
        Assert.Contains("could not create the zip file", bad.Message);

        var old = SupportReport.SaveOutcome(Run(1, "", "Unknown command 'report'\n"), path);
        Assert.False(old.Ok);
        Assert.Contains("update the runtime", old.Message);

        Assert.False(SupportReport.SaveOutcome(Run(0, "", timedOut: true), path).Ok);
        Assert.False(SupportReport.SaveOutcome(Run(-1, "", startError: "missing"), path).Ok);
    }

    [Fact]
    public void DefaultFileName_IsStampedZip() =>
        Assert.Equal("displayxr-report-20261204-101112.zip",
            SupportReport.DefaultFileName(new DateTime(2026, 12, 4, 10, 11, 12)));
}
