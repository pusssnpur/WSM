using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.IO;
using System.Text.Json;
using System.Threading.Tasks;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Windows.Storage.Pickers;
using WinRT.Interop;

namespace WsmSettings;

public sealed class UsbItem
{
    public string Label { get; init; } = "";
    public int Bus { get; init; }
    public int Address { get; init; }
    public string Product { get; init; } = "";
    public string Vendor { get; init; } = "";
    public bool Attached { get; init; }
    public string ActionText => Attached ? "Detach" : "Attach";
}

public sealed partial class MainWindow : Window
{
    private readonly WsmdClient _api = new();
    private readonly DispatcherTimer _timer = new() { Interval = TimeSpan.FromSeconds(2) };
    private readonly ObservableCollection<UsbItem> _usbItems = new();
    private bool _hydrating;

    public MainWindow()
    {
        InitializeComponent();
        ExtendsContentIntoTitleBar = true;
        SetTitleBar(AppTitleBar);
        TrySetWindowIcon();

        UsbList.ItemsSource = _usbItems;
        _timer.Tick += async (_, _) => await RefreshLiveAsync();
        _timer.Start();

        _ = LoadAllAsync();
    }

    private void TrySetWindowIcon()
    {
        try
        {
            string? dir = Path.GetDirectoryName(Environment.ProcessPath);
            if (string.IsNullOrEmpty(dir)) return;
            string ico = Path.Combine(dir, "Assets", "wsm.ico");
            if (File.Exists(ico))
            {
                AppWindow.SetIcon(ico);
            }
        }
        catch
        {
        }
    }

    private void ShowStatus(string message, InfoBarSeverity severity = InfoBarSeverity.Informational)
    {
        StatusBanner.Message = message;
        StatusBanner.Severity = severity;
        StatusBanner.IsOpen = true;
    }

    private void NavView_SelectionChanged(NavigationView sender, NavigationViewSelectionChangedEventArgs args)
    {
        if (args.SelectedItem is not NavigationViewItem item) return;
        string tag = item.Tag?.ToString() ?? "runtime";
        PageRuntime.Visibility = tag == "runtime" ? Visibility.Visible : Visibility.Collapsed;
        PageResources.Visibility = tag == "resources" ? Visibility.Visible : Visibility.Collapsed;
        PageAudio.Visibility = tag == "audio" ? Visibility.Visible : Visibility.Collapsed;
        PageDevices.Visibility = tag == "devices" ? Visibility.Visible : Visibility.Collapsed;
        PageUpdates.Visibility = tag == "updates" ? Visibility.Visible : Visibility.Collapsed;
    }

    private async Task LoadAllAsync()
    {
        _hydrating = true;
        try
        {
            await RefreshLiveAsync();

            using var autoStart = await _api.GetJsonAsync("/api/settings/auto-start");
            if (autoStart?.RootElement.TryGetProperty("enabled", out var asEl) == true)
                AutoStartToggle.IsOn = asEl.GetBoolean();

            using var idle = await _api.GetJsonAsync("/api/settings/idle-shutdown");
            if (idle?.RootElement.TryGetProperty("enabled", out var idEl) == true)
                IdleShutdownToggle.IsOn = idEl.GetBoolean();

            using var scale = await _api.GetJsonAsync("/api/settings/ui-scale");
            if (scale?.RootElement.TryGetProperty("scale", out var scEl) == true)
            {
                string val = scEl.GetString() ?? "auto";
                SelectComboByTag(UiScaleBox, val);
            }

            using var smf = await _api.GetJsonAsync("/api/settings/start-menu-folder");
            if (smf?.RootElement.TryGetProperty("enabled", out var smEl) == true)
                StartMenuFolderToggle.IsOn = smEl.GetBoolean();

            using var share = await _api.GetJsonAsync("/api/share");
            if (share?.RootElement.TryGetProperty("enabled", out var shEl) == true)
                ShareFolderToggle.IsOn = shEl.GetBoolean();

            await LoadResourcesAndDisplayAsync();
            await LoadAudioAsync();
            await LoadUsbAsync();
            await LoadUpdatesAsync();
        }
        finally
        {
            _hydrating = false;
        }
    }

    private async Task RefreshLiveAsync()
    {
        using var status = await _api.GetJsonAsync("/api/vm/status");
        if (status is not null)
        {
            var root = status.RootElement;
            string state = root.TryGetProperty("state", out var st) ? (st.GetString() ?? "unknown") : "unknown";
            string ver = root.TryGetProperty("macos_version", out var mv) ? (mv.GetString() ?? "macOS") : "macOS";
            RtTitle.Text = string.IsNullOrWhiteSpace(ver) ? "macOS Runtime" : ver;
            RtStateText.Text = $"State: {state}";
            RtToggleBtn.Content = state == "running" ? "Sleep" : "Start";
        }

        using var storage = await _api.GetJsonAsync("/api/system/storage");
        if (storage is not null && storage.RootElement.TryGetProperty("disk_used_gb", out var du))
        {
            double used = du.GetDouble();
            double total = storage.RootElement.TryGetProperty("disk_size_gb", out var ds) ? ds.GetDouble() : 0;
            StorageNote.Text = total > 0 ? $"Using {used:F1} GB of {total:F0} GB virtual disk." : $"Using {used:F1} GB.";
        }

        using var setup = await _api.GetJsonAsync("/api/setup/plan");
        if (setup is not null)
        {
            var r = setup.RootElement;
            bool complete = r.TryGetProperty("setup_complete", out var sc) && sc.GetBoolean();
            if (complete)
            {
                SetupNote.Text = "macOS runtime is installed and ready.";
                StartSetupBtn.Visibility = Visibility.Collapsed;
            }
            else
            {
                SetupNote.Text = "macOS runtime is not installed yet. Click Install macOS Runtime to download and configure it.";
                StartSetupBtn.Visibility = Visibility.Visible;
            }
        }

        using var prog = await _api.GetJsonAsync("/api/setup/progress");
        if (prog is not null && prog.RootElement.TryGetProperty("running", out var runEl) && runEl.GetBoolean())
        {
            int pct = prog.RootElement.TryGetProperty("percent", out var pEl) ? pEl.GetInt32() : 0;
            string stage = prog.RootElement.TryGetProperty("stage", out var sEl) ? (sEl.GetString() ?? "") : "";
            SetupProgress.Visibility = Visibility.Visible;
            SetupProgress.Value = pct;
            SetupNote.Text = $"{stage} ({pct}%)";
        }
        else
        {
            SetupProgress.Visibility = Visibility.Collapsed;
        }
    }

    private async Task LoadResourcesAndDisplayAsync()
    {
        using var res = await _api.GetJsonAsync("/api/settings/resources");
        if (res is not null)
        {
            var r = res.RootElement;
            MemoryBox.Items.Clear();
            if (r.TryGetProperty("memory_options_mib", out var memOpts))
            {
                foreach (var m in memOpts.EnumerateArray())
                {
                    long mib = m.GetInt64();
                    MemoryBox.Items.Add(new ComboBoxItem { Content = $"{mib / 1024} GB", Tag = mib.ToString() });
                }
            }
            if (r.TryGetProperty("memory_mib", out var curMem))
                SelectComboByTag(MemoryBox, curMem.GetInt64().ToString());

            CpuBox.Items.Clear();
            if (r.TryGetProperty("cpu_options", out var cpuOpts))
            {
                foreach (var c in cpuOpts.EnumerateArray())
                {
                    int cpus = c.GetInt32();
                    CpuBox.Items.Add(new ComboBoxItem { Content = $"{cpus} cores", Tag = cpus.ToString() });
                }
            }
            if (r.TryGetProperty("cpus", out var curCpu))
                SelectComboByTag(CpuBox, curCpu.GetInt32().ToString());
            ApplyResourcesBtn.IsEnabled = false;
        }

        using var disp = await _api.GetJsonAsync("/api/settings/display");
        if (disp is not null)
        {
            var r = disp.RootElement;
            DisplayBox.Items.Clear();
            if (r.TryGetProperty("options", out var opts))
            {
                foreach (var o in opts.EnumerateArray())
                {
                    string v = o.GetString() ?? "";
                    DisplayBox.Items.Add(new ComboBoxItem { Content = v, Tag = v });
                }
            }
            if (r.TryGetProperty("current", out var cur))
                SelectComboByTag(DisplayBox, cur.GetString() ?? "");
            ApplyDisplayBtn.IsEnabled = false;
        }

        using var gfx = await _api.GetJsonAsync("/api/settings/graphics");
        if (gfx is not null)
        {
            var r = gfx.RootElement;
            string mode = r.TryGetProperty("mode", out var m) ? (m.GetString() ?? "reims") : "reims";
            string note = r.TryGetProperty("note", out var n) ? (n.GetString() ?? "") : "";
            GraphicsNote.Text = string.IsNullOrWhiteSpace(note) ? $"Active graphics mode: {mode}" : note;
            GraphicsToggleBtn.Content = mode == "compatible" ? "Use Metal-to-Vulkan (reims-vgpu)" : "Use compatible graphics";
        }
    }

    private async Task LoadAudioAsync()
    {
        using var audio = await _api.GetJsonAsync("/api/settings/audio");
        if (audio is null) return;
        var r = audio.RootElement;
        string mode = r.TryGetProperty("mode", out var m) ? (m.GetString() ?? "pro-audio") : "pro-audio";
        SelectComboByTag(AudioModeBox, mode);
        if (r.TryGetProperty("volume", out var v)) AudioVolumeSlider.Value = v.GetInt32();
        if (r.TryGetProperty("muted", out var mu)) AudioMuteBtn.IsChecked = mu.GetBoolean();
        string note = r.TryGetProperty("note", out var n) ? (n.GetString() ?? "") : "";
        AudioNote.Text = string.IsNullOrWhiteSpace(note) ? $"Audio mode: {mode}" : note;
        ApplyAudioBtn.IsEnabled = false;
    }

    private async Task LoadUsbAsync()
    {
        _usbItems.Clear();
        using var usb = await _api.GetJsonAsync("/api/usb/devices");
        if (usb is null || !usb.RootElement.TryGetProperty("devices", out var devs)) return;
        foreach (var d in devs.EnumerateArray())
        {
            string prod = d.TryGetProperty("product", out var p) ? (p.GetString() ?? "USB Device") : "USB Device";
            string vend = d.TryGetProperty("vendor", out var v) ? (v.GetString() ?? "") : "";
            bool att = d.TryGetProperty("attached", out var a) && a.GetBoolean();
            int bus = d.TryGetProperty("bus", out var b) ? b.GetInt32() : 0;
            int addr = d.TryGetProperty("address", out var ad) ? ad.GetInt32() : 0;
            _usbItems.Add(new UsbItem
            {
                Label = string.IsNullOrWhiteSpace(vend) ? prod : $"{vend} {prod}",
                Bus = bus,
                Address = addr,
                Product = prod,
                Vendor = vend,
                Attached = att
            });
        }
    }

    private async Task LoadUpdatesAsync()
    {
        using var upd = await _api.GetJsonAsync("/api/update/status");
        if (upd is null) return;
        var r = upd.RootElement;
        string cur = r.TryGetProperty("current", out var c) ? (c.GetString() ?? "0.2.9") : "0.2.9";
        string latest = r.TryGetProperty("latest", out var l) ? (l.GetString() ?? "") : "";
        bool avail = r.TryGetProperty("available", out var a) && a.GetBoolean();
        VersionBadge.Text = $"v{cur}";
        UpdateNote.Text = avail ? $"Update available: v{latest} (installed: v{cur})." : $"Up to date (v{cur}).";
        InstallUpdateBtn.Visibility = avail ? Visibility.Visible : Visibility.Collapsed;
    }

    private static void SelectComboByTag(ComboBox box, string tag)
    {
        for (int i = 0; i < box.Items.Count; i++)
        {
            if (box.Items[i] is ComboBoxItem ci && string.Equals(ci.Tag?.ToString(), tag, StringComparison.OrdinalIgnoreCase))
            {
                box.SelectedIndex = i;
                return;
            }
        }
    }

    private async void RtToggle_Click(object sender, RoutedEventArgs e)
    {
        string endpoint = RtToggleBtn.Content?.ToString() == "Sleep" ? "/api/vm/sleep" : "/api/vm/start";
        await _api.PostTextAsync(endpoint);
        await RefreshLiveAsync();
    }

    private async void RtStop_Click(object sender, RoutedEventArgs e)
    {
        await _api.PostTextAsync("/api/vm/stop");
        await RefreshLiveAsync();
    }

    private async void AutoStartToggle_Toggled(object sender, RoutedEventArgs e)
    {
        if (_hydrating) return;
        await _api.PostTextAsync("/api/settings/auto-start", AutoStartToggle.IsOn ? "1" : "0");
    }

    private async void IdleShutdownToggle_Toggled(object sender, RoutedEventArgs e)
    {
        if (_hydrating) return;
        await _api.PostTextAsync("/api/settings/idle-shutdown", IdleShutdownToggle.IsOn ? "1" : "0");
    }

    private async void UiScaleBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_hydrating || UiScaleBox.SelectedItem is not ComboBoxItem ci) return;
        await _api.PostTextAsync("/api/settings/ui-scale", ci.Tag?.ToString() ?? "auto");
    }

    private async void StartMenuFolderToggle_Toggled(object sender, RoutedEventArgs e)
    {
        if (_hydrating) return;
        await _api.PostTextAsync("/api/settings/start-menu-folder", StartMenuFolderToggle.IsOn ? "1" : "0");
        ShowStatus("Updated Start Menu shortcut organization.", InfoBarSeverity.Success);
    }

    private async void SyncShortcuts_Click(object sender, RoutedEventArgs e)
    {
        var (ok, _) = await _api.PostTextAsync("/api/apps/relink");
        ShowStatus(ok ? "Synced all installed Mac apps to the Windows Start Menu." : "Could not sync Start Menu shortcuts.",
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    private async void InstallAppFile_Click(object sender, RoutedEventArgs e)
    {
        var picker = new FileOpenPicker();
        InitializeWithWindow.Initialize(picker, WindowNative.GetWindowHandle(this));
        picker.FileTypeFilter.Add(".dmg");
        picker.FileTypeFilter.Add(".pkg");
        picker.FileTypeFilter.Add(".zip");
        picker.FileTypeFilter.Add(".app");
        var file = await picker.PickSingleFileAsync();
        if (file is null) return;
        var (ok, body) = await _api.PostTextAsync("/api/apps/install", file.Path);
        ShowStatus(ok ? $"Installing {file.Name} and adding to Start Menu..." : $"Install failed: {body}",
                   ok ? InfoBarSeverity.Informational : InfoBarSeverity.Error);
    }

    private async void FreeSpace_Click(object sender, RoutedEventArgs e)
    {
        var (ok, _) = await _api.PostTextAsync("/api/vm/compact");
        ShowStatus(ok ? "Disk compaction scheduled." : "Could not schedule compaction.",
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Warning);
    }

    private void ResourcesSelection_Changed(object sender, SelectionChangedEventArgs e)
    {
        if (!_hydrating) ApplyResourcesBtn.IsEnabled = true;
    }

    private async void ApplyResources_Click(object sender, RoutedEventArgs e)
    {
        if (MemoryBox.SelectedItem is not ComboBoxItem m || CpuBox.SelectedItem is not ComboBoxItem c) return;
        var (ok, _) = await _api.PostJsonAsync("/api/settings/resources", new
        {
            memory_mib = long.Parse(m.Tag?.ToString() ?? "5120"),
            cpus = int.Parse(c.Tag?.ToString() ?? "4")
        });
        ApplyResourcesBtn.IsEnabled = !ok;
        ShowStatus(ok ? "Resources updated (takes effect on next runtime start)." : "Failed to update resources.",
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    private void DisplayBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (!_hydrating) ApplyDisplayBtn.IsEnabled = true;
    }

    private async void ApplyDisplay_Click(object sender, RoutedEventArgs e)
    {
        if (DisplayBox.SelectedItem is not ComboBoxItem d) return;
        var (ok, _) = await _api.PostTextAsync("/api/settings/display", d.Tag?.ToString() ?? "");
        ApplyDisplayBtn.IsEnabled = !ok;
        ShowStatus(ok ? "Display size updated." : "Failed to update display size.",
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    private async void GraphicsToggle_Click(object sender, RoutedEventArgs e)
    {
        await _api.PostTextAsync("/api/settings/graphics", "toggle");
        await LoadResourcesAndDisplayAsync();
    }

    private void AudioModeBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (!_hydrating) ApplyAudioBtn.IsEnabled = true;
    }

    private async void ApplyAudio_Click(object sender, RoutedEventArgs e)
    {
        if (AudioModeBox.SelectedItem is not ComboBoxItem a) return;
        var (ok, _) = await _api.PostTextAsync("/api/settings/audio", a.Tag?.ToString() ?? "pro-audio");
        ApplyAudioBtn.IsEnabled = !ok;
        await LoadAudioAsync();
        ShowStatus(ok ? "Audio settings applied." : "Failed to update audio settings.",
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    private async void AudioVolumeSlider_ValueChanged(object sender, RangeBaseValueChangedEventArgs e)
    {
        if (_hydrating) return;
        await _api.PostTextAsync("/api/audio/volume", ((int)e.NewValue).ToString());
    }

    private async void AudioMuteBtn_Click(object sender, RoutedEventArgs e)
    {
        bool muted = AudioMuteBtn.IsChecked == true;
        await _api.PostTextAsync("/api/audio/mute", muted ? "1" : "0");
    }

    private async void ShareFolderToggle_Toggled(object sender, RoutedEventArgs e)
    {
        if (_hydrating) return;
        await _api.PostTextAsync("/api/share", ShareFolderToggle.IsOn ? "1" : "0");
    }

    private async void ShowPassword_Click(object sender, RoutedEventArgs e)
    {
        using var res = await _api.GetJsonAsync("/api/settings/password");
        if (res is not null && res.RootElement.TryGetProperty("password", out var pw))
        {
            CurrentPasswordBox.Password = pw.GetString() ?? "";
            CurrentPasswordBox.PasswordRevealMode = PasswordRevealMode.Visible;
        }
    }

    private async void SavePassword_Click(object sender, RoutedEventArgs e)
    {
        string pw = NewPasswordBox.Password;
        if (pw.Length < 8)
        {
            ShowStatus("Password must be at least 8 characters.", InfoBarSeverity.Warning);
            return;
        }
        var (ok, body) = await _api.PostTextAsync("/api/settings/password", pw);
        ShowStatus(ok ? "macOS runtime password updated." : $"Password change failed: {body}",
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    private async void RefreshUsb_Click(object sender, RoutedEventArgs e) => await LoadUsbAsync();

    private async void UsbAction_Click(object sender, RoutedEventArgs e)
    {
        if (sender is not Button { Tag: UsbItem item }) return;
        string endpoint = item.Attached ? "/api/usb/detach" : "/api/usb/attach";
        await _api.PostJsonAsync(endpoint, new { bus = item.Bus, address = item.Address, product = item.Product, vendor = item.Vendor });
        await LoadUsbAsync();
    }

    private async void StartSetup_Click(object sender, RoutedEventArgs e)
    {
        await _api.PostTextAsync("/api/setup/begin");
        await RefreshLiveAsync();
    }

    private async void RepairSetup_Click(object sender, RoutedEventArgs e)
    {
        await _api.PostTextAsync("/api/setup/repair");
        await RefreshLiveAsync();
    }

    private async void CheckUpdates_Click(object sender, RoutedEventArgs e)
    {
        await _api.PostTextAsync("/api/update/check");
        await LoadUpdatesAsync();
    }

    private async void InstallUpdate_Click(object sender, RoutedEventArgs e)
    {
        await _api.PostTextAsync("/api/update/install");
    }

    private async void ExportDiagnostics_Click(object sender, RoutedEventArgs e)
    {
        var (ok, body) = await _api.PostTextAsync("/api/diagnostics/export");
        ShowStatus(ok ? $"Diagnostics exported: {body}" : "Failed to export diagnostics.",
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }
}
