using System;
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
    private string _graphicsMode = "reims-vgpu";

    public MainWindow()
    {
        InitializeComponent();
        ExtendsContentIntoTitleBar = true;
        SetTitleBar(AppTitleBar);
        TrySetWindowIcon();

        UsbList.ItemsSource = _usbItems;
        _timer.Tick += async (_, _) => await RefreshLiveAsync();
        _timer.Start();

        _ = InitAsync();
    }

    private void TrySetWindowIcon()
    {
        try
        {
            string? dir = Path.GetDirectoryName(Environment.ProcessPath);
            if (string.IsNullOrEmpty(dir)) return;
            string ico = Path.Combine(dir, "Assets", "wsm.ico");
            if (File.Exists(ico)) AppWindow.SetIcon(ico);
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

    private static string ExtractError(string body, string fallback)
    {
        try
        {
            using var doc = JsonDocument.Parse(body);
            if (doc.RootElement.TryGetProperty("error", out var err))
            {
                string? msg = err.GetString();
                if (!string.IsNullOrWhiteSpace(msg)) return msg;
            }
        }
        catch
        {
        }
        return fallback;
    }

    private async Task<bool> EnsureDaemonAsync()
    {
        if (await _api.WaitForDaemonAsync(1200)) return true;

        try
        {
            string? dir = Path.GetDirectoryName(Environment.ProcessPath);
            if (!string.IsNullOrEmpty(dir))
            {
                string wsmd = Path.Combine(dir, "wsmd.exe");
                if (File.Exists(wsmd))
                {
                    Process.Start(new ProcessStartInfo
                    {
                        FileName = wsmd,
                        WorkingDirectory = dir,
                        CreateNoWindow = true,
                        UseShellExecute = false
                    });
                }
            }
        }
        catch
        {
        }

        if (await _api.WaitForDaemonAsync(5000)) return true;
        ShowStatus("Could not connect to WSM background service (wsmd.exe).", InfoBarSeverity.Error);
        return false;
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

    private async Task InitAsync()
    {
        if (!await EnsureDaemonAsync()) return;
        await LoadAllAsync();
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
            if (scale?.RootElement.TryGetProperty("setting", out var scEl) == true)
                SelectComboByTag(UiScaleBox, scEl.GetString() ?? "auto");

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
            string state = root.TryGetProperty("state", out var st) ? (st.GetString() ?? "stopped") : "stopped";
            RtTitle.Text = "macOS Runtime";
            RtStateText.Text = $"State: {state}";
            RtToggleBtn.Content = state == "running" ? "Sleep" : "Start";
        }

        using var storage = await _api.GetJsonAsync("/api/system/storage");
        if (storage is not null && storage.RootElement.TryGetProperty("drive", out var drv))
        {
            string bus = storage.RootElement.TryGetProperty("bus", out var bEl) ? (bEl.GetString() ?? "") : "";
            StorageNote.Text = $"Runtime disk on {drv.GetString()} ({bus}).";
        }

        bool installed = false;
        using (var gfx = await _api.GetJsonAsync("/api/settings/graphics"))
        {
            if (gfx is not null && gfx.RootElement.TryGetProperty("installed", out var instEl))
            {
                installed = instEl.GetBoolean();
            }
        }

        using var prog = await _api.GetJsonAsync("/api/setup/progress");
        bool setupBusy = prog is not null && prog.RootElement.TryGetProperty("busy", out var busyEl) && busyEl.GetBoolean();
        string provState = prog is not null && prog.RootElement.TryGetProperty("state", out var stEl) ? (stEl.GetString() ?? "idle") : "idle";
        string provErr = prog is not null && prog.RootElement.TryGetProperty("error", out var errEl) ? (errEl.GetString() ?? "") : "";

        if (setupBusy && prog is not null)
        {
            int pct = prog.RootElement.TryGetProperty("percent", out var pEl) ? pEl.GetInt32() : 0;
            string title = prog.RootElement.TryGetProperty("title", out var tEl) ? (tEl.GetString() ?? "Installing macOS Runtime...") : "Installing macOS Runtime...";
            string detail = prog.RootElement.TryGetProperty("detail", out var dEl) ? (dEl.GetString() ?? "") : "";

            SetupProgress.Visibility = Visibility.Visible;
            SetupProgress.IsIndeterminate = pct <= 0;
            SetupProgress.Value = pct;
            SetupNote.Text = string.IsNullOrWhiteSpace(detail) ? $"{title} ({pct}%)" : $"{title} ({pct}%) — {detail}";
            StartSetupBtn.IsEnabled = false;

            RuntimeSetupBanner.Title = $"{title} ({pct}%)";
            RuntimeSetupBanner.Message = string.IsNullOrWhiteSpace(detail) ? "Downloading and configuring macOS runtime..." : detail;
            RuntimeSetupBanner.Severity = InfoBarSeverity.Informational;
            BannerSetupDetail.Text = $"{pct}% complete";
            BannerSetupDetail.Visibility = Visibility.Visible;
            BannerSetupProgress.Visibility = Visibility.Visible;
            BannerSetupProgress.IsIndeterminate = pct <= 0;
            BannerSetupProgress.Value = pct;
            BannerInstallRuntimeBtn.IsEnabled = false;
            RuntimeSetupBanner.IsOpen = true;
        }
        else
        {
            SetupProgress.Visibility = Visibility.Collapsed;
            SetupProgress.IsIndeterminate = false;
            BannerSetupProgress.Visibility = Visibility.Collapsed;
            BannerSetupProgress.IsIndeterminate = false;
            BannerSetupDetail.Visibility = Visibility.Collapsed;
            StartSetupBtn.IsEnabled = true;
            BannerInstallRuntimeBtn.IsEnabled = true;

            if (installed)
            {
                SetupNote.Text = "macOS runtime is installed and ready.";
                StartSetupBtn.Visibility = Visibility.Collapsed;
                RuntimeSetupBanner.IsOpen = false;
            }
            else if (provState == "failed" || !string.IsNullOrWhiteSpace(provErr))
            {
                string msg = string.IsNullOrWhiteSpace(provErr) ? "macOS runtime installation failed." : provErr;
                SetupNote.Text = msg;
                StartSetupBtn.Visibility = Visibility.Visible;
                RuntimeSetupBanner.Title = "macOS Runtime Setup Failed";
                RuntimeSetupBanner.Message = msg;
                RuntimeSetupBanner.Severity = InfoBarSeverity.Error;
                RuntimeSetupBanner.IsOpen = true;
            }
            else
            {
                SetupNote.Text = "macOS runtime is not installed yet. Click Install macOS Runtime to download and configure it.";
                StartSetupBtn.Visibility = Visibility.Visible;
                RuntimeSetupBanner.Title = "macOS Runtime Not Installed";
                RuntimeSetupBanner.Message = "Install the macOS runtime to run Mac apps from your Windows Start Menu.";
                RuntimeSetupBanner.Severity = InfoBarSeverity.Warning;
                RuntimeSetupBanner.IsOpen = true;
            }
        }

        using var appInst = await _api.GetJsonAsync("/api/apps/install/status");
        bool appBusy = appInst is not null && appInst.RootElement.TryGetProperty("running", out var arEl) && arEl.GetBoolean();
        if (appBusy && appInst is not null)
        {
            int apct = appInst.RootElement.TryGetProperty("percent", out var apEl) ? apEl.GetInt32() : 0;
            string astage = appInst.RootElement.TryGetProperty("stage", out var asEl) ? (asEl.GetString() ?? "Installing Mac app...") : "Installing Mac app...";
            AppInstallPanel.Visibility = Visibility.Visible;
            AppInstallStatusText.Text = $"{astage} ({apct}%)";
            AppInstallProgress.IsIndeterminate = apct <= 0;
            AppInstallProgress.Value = apct;
        }
        else
        {
            AppInstallPanel.Visibility = Visibility.Collapsed;
        }

        _timer.Interval = (setupBusy || appBusy) ? TimeSpan.FromMilliseconds(500) : TimeSpan.FromSeconds(2);
    }

    private async Task LoadResourcesAndDisplayAsync()
    {
        using var res = await _api.GetJsonAsync("/api/settings/resources");
        if (res is not null)
        {
            var r = res.RootElement;
            long curMem = r.TryGetProperty("memory_mib", out var cm) ? cm.GetInt64() : 5120;
            long maxMem = r.TryGetProperty("max_mib", out var mm) ? mm.GetInt64() : 16384;
            int curCpu = r.TryGetProperty("cpus", out var cc) ? cc.GetInt32() : 4;
            int maxCpu = r.TryGetProperty("max_cpus", out var mc) ? mc.GetInt32() : 8;

            MemoryBox.Items.Clear();
            for (long mib = 4096; mib <= Math.Max(4096, maxMem); mib += 1024)
            {
                MemoryBox.Items.Add(new ComboBoxItem { Content = $"{mib / 1024} GB", Tag = mib.ToString() });
            }
            if (curMem % 1024 != 0)
            {
                MemoryBox.Items.Add(new ComboBoxItem { Content = $"{curMem / 1024.0:F1} GB", Tag = curMem.ToString() });
            }
            SelectComboByTag(MemoryBox, curMem.ToString());

            CpuBox.Items.Clear();
            for (int c = 2; c <= Math.Max(2, maxCpu); c += 2)
            {
                CpuBox.Items.Add(new ComboBoxItem { Content = $"{c} cores", Tag = c.ToString() });
            }
            if (curCpu % 2 != 0)
            {
                CpuBox.Items.Add(new ComboBoxItem { Content = $"{curCpu} cores", Tag = curCpu.ToString() });
            }
            SelectComboByTag(CpuBox, curCpu.ToString());
            ApplyResourcesBtn.IsEnabled = false;
        }

        using var disp = await _api.GetJsonAsync("/api/settings/display");
        if (disp is not null)
        {
            var r = disp.RootElement;
            string current = r.TryGetProperty("resolution", out var cur) ? (cur.GetString() ?? "2560x1440") : "2560x1440";
            DisplayBox.Items.Clear();
            foreach (string size in new[] { "1920x1080", "2560x1440", "3200x1800", "3840x2160" })
            {
                DisplayBox.Items.Add(new ComboBoxItem { Content = size, Tag = size });
            }
            SelectComboByTag(DisplayBox, current);
            ApplyDisplayBtn.IsEnabled = false;
        }

        using var gfx = await _api.GetJsonAsync("/api/settings/graphics");
        if (gfx is not null)
        {
            var r = gfx.RootElement;
            _graphicsMode = r.TryGetProperty("mode", out var m) ? (m.GetString() ?? "reims-vgpu") : "reims-vgpu";
            string gpu = r.TryGetProperty("gpu", out var g) ? (g.GetString() ?? "Vulkan GPU") : "Vulkan GPU";
            string hint = r.TryGetProperty("hint", out var h) ? (h.GetString() ?? "") : "";
            GraphicsNote.Text = string.IsNullOrWhiteSpace(hint) ? $"{gpu} — mode: {_graphicsMode}" : $"{gpu} ({_graphicsMode}) — {hint}";
            GraphicsToggleBtn.Content = _graphicsMode == "vmware-svga" ? "Use Metal-to-Vulkan (reims-vgpu)" : "Use compatible graphics";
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
        if (!await EnsureDaemonAsync()) return;
        string endpoint = RtToggleBtn.Content?.ToString() == "Sleep" ? "/api/vm/sleep" : "/api/vm/start";
        var (ok, body) = await _api.PostTextAsync(endpoint);
        if (!ok) ShowStatus(ExtractError(body, "Failed to change runtime state."), InfoBarSeverity.Error);
        await RefreshLiveAsync();
    }

    private async void RtStop_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        var (ok, body) = await _api.PostTextAsync("/api/vm/stop");
        if (!ok) ShowStatus(ExtractError(body, "Failed to shut down runtime."), InfoBarSeverity.Error);
        await RefreshLiveAsync();
    }

    private async void AutoStartToggle_Toggled(object sender, RoutedEventArgs e)
    {
        if (_hydrating) return;
        if (!await EnsureDaemonAsync()) return;
        var (ok, body) = await _api.PostTextAsync("/api/settings/auto-start", AutoStartToggle.IsOn ? "on" : "off");
        if (!ok) ShowStatus(ExtractError(body, "Failed to update Start with Windows."), InfoBarSeverity.Error);
    }

    private async void IdleShutdownToggle_Toggled(object sender, RoutedEventArgs e)
    {
        if (_hydrating) return;
        if (!await EnsureDaemonAsync()) return;
        var (ok, body) = await _api.PostTextAsync("/api/settings/idle-shutdown", IdleShutdownToggle.IsOn ? "on" : "off");
        if (!ok) ShowStatus(ExtractError(body, "Failed to update idle shutdown."), InfoBarSeverity.Error);
    }

    private async void UiScaleBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_hydrating || UiScaleBox.SelectedItem is not ComboBoxItem ci) return;
        if (!await EnsureDaemonAsync()) return;
        var (ok, body) = await _api.PostTextAsync("/api/settings/ui-scale", ci.Tag?.ToString() ?? "auto");
        if (!ok) ShowStatus(ExtractError(body, "Failed to update Mac app scale."), InfoBarSeverity.Error);
    }

    private async void StartMenuFolderToggle_Toggled(object sender, RoutedEventArgs e)
    {
        if (_hydrating) return;
        if (!await EnsureDaemonAsync()) return;
        var (ok, body) = await _api.PostTextAsync("/api/settings/start-menu-folder", StartMenuFolderToggle.IsOn ? "on" : "off");
        ShowStatus(ok ? "Updated Start Menu shortcut organization." : ExtractError(body, "Failed to update Start Menu folder."),
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    private async void SyncShortcuts_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        var (ok, body) = await _api.PostTextAsync("/api/apps/relink");
        ShowStatus(ok ? "Synced all installed Mac apps to the Windows Start Menu." : ExtractError(body, "Could not sync Start Menu shortcuts."),
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    private async void InstallAppFile_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        var picker = new FileOpenPicker();
        InitializeWithWindow.Initialize(picker, WindowNative.GetWindowHandle(this));
        picker.FileTypeFilter.Add(".dmg");
        picker.FileTypeFilter.Add(".pkg");
        picker.FileTypeFilter.Add(".zip");
        picker.FileTypeFilter.Add(".app");
        var file = await picker.PickSingleFileAsync();
        if (file is null) return;
        var (ok, body) = await _api.PostTextAsync("/api/apps/install", file.Path);
        ShowStatus(ok ? $"Installing {file.Name} and adding to Start Menu..." : ExtractError(body, "App install failed."),
                   ok ? InfoBarSeverity.Informational : InfoBarSeverity.Error);
    }

    private async void FreeSpace_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        var (ok, body) = await _api.PostTextAsync("/api/vm/compact");
        ShowStatus(ok ? "Disk compaction scheduled." : ExtractError(body, "Could not schedule compaction."),
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Warning);
    }

    private void ResourcesSelection_Changed(object sender, SelectionChangedEventArgs e)
    {
        if (!_hydrating) ApplyResourcesBtn.IsEnabled = true;
    }

    private async void ApplyResources_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        if (MemoryBox.SelectedItem is not ComboBoxItem m || CpuBox.SelectedItem is not ComboBoxItem c) return;
        string payload = $"{c.Tag} {m.Tag}";
        var (ok, body) = await _api.PostTextAsync("/api/settings/resources", payload);
        ApplyResourcesBtn.IsEnabled = !ok;
        ShowStatus(ok ? "Resources updated (takes effect on next runtime start)." : ExtractError(body, "Failed to update resources."),
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    private void DisplayBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (!_hydrating) ApplyDisplayBtn.IsEnabled = true;
    }

    private async void ApplyDisplay_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        if (DisplayBox.SelectedItem is not ComboBoxItem d) return;
        var (ok, body) = await _api.PostTextAsync("/api/settings/display", d.Tag?.ToString() ?? "");
        ApplyDisplayBtn.IsEnabled = !ok;
        ShowStatus(ok ? "Display size updated." : ExtractError(body, "Failed to update display size."),
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    private async void GraphicsToggle_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        string want = _graphicsMode == "vmware-svga" ? "reims-vgpu" : "vmware-svga";
        var (ok, body) = await _api.PostTextAsync("/api/settings/graphics", want);
        if (!ok) ShowStatus(ExtractError(body, "Failed to switch graphics mode."), InfoBarSeverity.Error);
        await LoadResourcesAndDisplayAsync();
    }

    private void AudioModeBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (!_hydrating) ApplyAudioBtn.IsEnabled = true;
    }

    private async void ApplyAudio_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        if (AudioModeBox.SelectedItem is not ComboBoxItem a) return;
        var (ok, body) = await _api.PostTextAsync("/api/settings/audio", a.Tag?.ToString() ?? "pro-audio");
        ApplyAudioBtn.IsEnabled = !ok;
        await LoadAudioAsync();
        ShowStatus(ok ? "Audio settings applied." : ExtractError(body, "Failed to update audio settings."),
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    private async void AudioVolumeSlider_ValueChanged(object sender, RangeBaseValueChangedEventArgs e)
    {
        if (_hydrating) return;
        await _api.PostTextAsync("/api/audio/volume", ((int)e.NewValue).ToString());
    }

    private async void AudioMuteBtn_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        bool muted = AudioMuteBtn.IsChecked == true;
        var (ok, body) = await _api.PostTextAsync("/api/audio/mute", muted ? "on" : "off");
        if (!ok) ShowStatus(ExtractError(body, "Failed to toggle mute."), InfoBarSeverity.Error);
    }

    private async void ShareFolderToggle_Toggled(object sender, RoutedEventArgs e)
    {
        if (_hydrating) return;
        if (!await EnsureDaemonAsync()) return;
        var (ok, body) = await _api.PostTextAsync("/api/share", ShareFolderToggle.IsOn ? "on" : "off");
        if (!ok) ShowStatus(ExtractError(body, "Failed to update Windows folder sharing."), InfoBarSeverity.Error);
    }

    private async void ShowPassword_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        using var res = await _api.GetJsonAsync("/api/settings/password");
        if (res is not null && res.RootElement.TryGetProperty("password", out var pw))
        {
            CurrentPasswordBox.Password = pw.GetString() ?? "";
            CurrentPasswordBox.PasswordRevealMode = PasswordRevealMode.Visible;
        }
        else
        {
            ShowStatus("Runtime password is not set yet (install macOS runtime first).", InfoBarSeverity.Warning);
        }
    }

    private async void SavePassword_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        string pw = NewPasswordBox.Password;
        if (pw.Length < 8)
        {
            ShowStatus("Password must be at least 8 characters.", InfoBarSeverity.Warning);
            return;
        }
        var (ok, body) = await _api.PostTextAsync("/api/settings/password", pw);
        ShowStatus(ok ? "macOS runtime password updated." : ExtractError(body, "Password change failed."),
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    private async void RefreshUsb_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        await LoadUsbAsync();
    }

    private async void UsbAction_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        if (sender is not Button { Tag: UsbItem item }) return;
        string endpoint = item.Attached ? "/api/usb/detach" : "/api/usb/attach";
        var (ok, body) = await _api.PostJsonAsync(endpoint, new { bus = item.Bus, address = item.Address, product = item.Product, vendor = item.Vendor });
        if (!ok) ShowStatus(ExtractError(body, "USB action failed."), InfoBarSeverity.Error);
        await LoadUsbAsync();
    }

    private async void StartSetup_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        BannerInstallRuntimeBtn.IsEnabled = false;
        StartSetupBtn.IsEnabled = false;
        BannerSetupProgress.IsIndeterminate = true;
        BannerSetupProgress.Visibility = Visibility.Visible;
        RuntimeSetupBanner.Title = "Starting macOS Runtime Setup...";
        RuntimeSetupBanner.Severity = InfoBarSeverity.Informational;
        var (ok, body) = await _api.PostJsonAsync("/api/setup/begin", new { license_accepted = true });
        if (!ok)
        {
            BannerSetupProgress.Visibility = Visibility.Collapsed;
            BannerInstallRuntimeBtn.IsEnabled = true;
            StartSetupBtn.IsEnabled = true;
            ShowStatus(ExtractError(body, "Could not start macOS setup."), InfoBarSeverity.Error);
        }
        else
        {
            _timer.Interval = TimeSpan.FromMilliseconds(500);
        }
        await RefreshLiveAsync();
    }

    private async void RepairSetup_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        var (ok, body) = await _api.PostTextAsync("/api/setup/repair");
        ShowStatus(ok ? "macOS runtime repair started." : ExtractError(body, "Could not start repair."),
                   ok ? InfoBarSeverity.Informational : InfoBarSeverity.Error);
        await RefreshLiveAsync();
    }

    private async void CheckUpdates_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        await _api.PostTextAsync("/api/update/check");
        await LoadUpdatesAsync();
    }

    private async void InstallUpdate_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        var (ok, body) = await _api.PostTextAsync("/api/update/install");
        if (!ok) ShowStatus(ExtractError(body, "Failed to install update."), InfoBarSeverity.Error);
    }

    private async void ExportDiagnostics_Click(object sender, RoutedEventArgs e)
    {
        if (!await EnsureDaemonAsync()) return;
        var (ok, body) = await _api.PostTextAsync("/api/diagnostics/export");
        ShowStatus(ok ? $"Diagnostics exported: {body}" : ExtractError(body, "Failed to export diagnostics."),
                   ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }
}
