// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0

using System;
using System.Collections.Generic;
using System.Threading;
using System.Threading.Tasks;
using Avalonia;
using Avalonia.Automation;
using Avalonia.Controls;
using Avalonia.Layout;
using Avalonia.Media;
using DisplayXR.Dashboard.Feed;
using DisplayXR.Dashboard.Model;

namespace DisplayXR.Dashboard.Ui;

/// <summary>
/// The licence dialog (third-party licence acceptance, dxr-get.md): shown before Install / Update of
/// an item that installs another maker's software under its own licence. For each one: a conspicuous
/// link to the licence, its full text as the engine fetched and VERIFIED it (<c>dxr-get terms</c>; a
/// text that does not hash to the catalog's sha256 is shown as an error, never as the text), and an
/// UNCHECKED "I agree to the &lt;name&gt; licence" box. Install stays disabled until every box is
/// ticked. All the rules are <see cref="LicenceDialogModel"/>'s; this class only draws them.
/// </summary>
public sealed class LicenceWindow : Window
{
    private readonly LicenceDialogModel _model;
    private readonly CatalogService _service;
    private readonly CancellationTokenSource _cts = new();
    private readonly Button _install;
    private readonly List<(Border Body, CheckBox Tick)> _rows = new();

    private LicenceWindow(CatalogService service, CatalogItem item, IReadOnlyList<CatalogPrereq> need)
    {
        _service = service;
        _model = new LicenceDialogModel(item.Name, need, item.Action is CatalogAction.InstallPrerequisite or CatalogAction.UpdatePrerequisite,
                                        item.Action == CatalogAction.UpdatePrerequisite);
        Title = _model.Title;
        Background = Tokens.Brush("WindowBackgroundBrush");
        Width = 720;
        Height = 640;
        MinWidth = 480;
        MinHeight = 360;
        WindowStartupLocation = WindowStartupLocation.CenterOwner;
        ShowInTaskbar = false;

        var head = U.Wrapped("Accept a licence to continue");
        head.FontSize = 18;
        head.FontWeight = FontWeight.SemiBold;
        var col = U.VStack(12, head, U.Wrapped(_model.Intro, "soft"));

        for (int i = 0; i < _model.Entries.Count; i++)
        {
            var e = _model.Entries[i];
            int index = i;
            var name = U.Wrapped(e.Prereq.Name, "value");
            name.FontWeight = FontWeight.SemiBold;
            var block = U.VStack(8, name);
            if (e.Link is { } link)
            {
                var open = U.Button("Open the licence in your browser", () => UrlLauncher.Open(link.AbsoluteUri), "outline", "sm");
                ToolTip.SetTip(open, link.AbsoluteUri);
                AutomationProperties.SetName(open, $"Open the {e.Prereq.Name} licence in your browser");
                block.Children.Add(U.Flow(8, 4, open, U.Wrapped(link.Host, "meta")));
            }
            var body = new Border { Child = U.Wrapped("Fetching the licence text…", "meta") };
            block.Children.Add(body);
            var tick = new CheckBox { Content = U.Wrapped(e.TickText, "value"), IsChecked = false, IsEnabled = false };
            AutomationProperties.SetName(tick, e.TickText);
            tick.IsCheckedChanged += (_, _) =>
            {
                _model.SetTicked(index, tick.IsChecked == true);
                if (tick.IsChecked == true && !_model.Entries[index].Ticked) tick.IsChecked = false;
                Refresh();
            };
            block.Children.Add(tick);
            var box = new Border { Child = block };
            box.Classes.Add("field");
            col.Children.Add(box);
            _rows.Add((body, tick));
        }

        _install = U.Button(_model.InstallText, Accept, "primary");
        _install.IsEnabled = false;
        ToolTip.SetShowOnDisabled(_install, true);
        ToolTip.SetTip(_install, "Tick the box above to accept the licence first.");
        AutomationProperties.SetName(_install, _model.InstallName);
        var cancel = U.Button("Cancel", () => Close(null), "quiet");
        var buttons = U.Flow(10, 6, _install, cancel);
        buttons.HorizontalAlignment = HorizontalAlignment.Right;

        var grid = new Grid { RowDefinitions = new RowDefinitions("*,Auto"), Margin = new Thickness(24, 20) };
        grid.Children.Add(new ScrollViewer { Content = col });
        Grid.SetRow(buttons, 1);
        buttons.Margin = new Thickness(0, 14, 0, 0);
        grid.Children.Add(buttons);
        Content = grid;

        Opened += (_, _) => _ = LoadAsync();
        Closed += (_, _) => _cts.Cancel();
    }

    /// <summary>Show the dialog over <paramref name="owner"/>. What was accepted, or null (Cancel or closed).</summary>
    public static Task<IReadOnlyList<TermsAcceptance>?> AskAsync(Window owner, CatalogService service, CatalogItem item, IReadOnlyList<CatalogPrereq> need)
    {
        var w = new LicenceWindow(service, item, need);
        return w.ShowDialog<IReadOnlyList<TermsAcceptance>?>(owner);
    }

    private async Task LoadAsync()
    {
        for (int i = 0; i < _model.Entries.Count; i++)
        {
            TermsRead read;
            try { read = await _service.ReadTermsAsync(_model.Entries[i].Prereq.Name, _cts.Token); }
            catch (OperationCanceledException) { return; }
            catch (Exception ex)
            {
                DashboardLog.Warn($"terms: {ex.GetType().Name}");
                read = TermsRead.From(-1, "", false, false, ex.Message, _model.Entries[i].Prereq.Name);
            }
            _model.SetRead(i, read);
            Show(i);
            Refresh();
        }
    }

    private void Show(int i)
    {
        var e = _model.Entries[i];
        var (body, tick) = _rows[i];
        if (e.CanTick && e.Read?.Text is { } text)
        {
            var box = new TextBox
            {
                Text = text, IsReadOnly = true, TextWrapping = TextWrapping.Wrap, AcceptsReturn = true,
                MaxHeight = 300, FontSize = 12,
            };
            AutomationProperties.SetName(box, $"Licence text for {e.Prereq.Name}");
            body.Child = box;
        }
        else
        {
            string why = e.Read?.Error ?? "The licence text could not be verified.";
            body.Child = U.Notice(Level.Warn, "This licence cannot be accepted here", $"{why} {e.Prereq.Name} will not be installed.");
        }
        tick.IsEnabled = e.CanTick;
    }

    private void Refresh() => _install.IsEnabled = _model.CanInstall;

    private void Accept()
    {
        if (_model.Result() is { } accepted) Close(accepted);
    }
}
