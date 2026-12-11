using System;
using System.Diagnostics;
using System.IO;
using System.Net.Sockets;
using Microsoft.UI.Xaml;

namespace WsmSettings;

public partial class App : Application
{
    private Window? _window;

    public App()
    {
        InitializeComponent();
    }

    protected override void OnLaunched(LaunchActivatedEventArgs args)
    {
        EnsureWsmdRunning();
        _window = new MainWindow();
        _window.Activate();
    }

    private static void EnsureWsmdRunning()
    {
        try
        {
            using var client = new TcpClient();
            var ar = client.BeginConnect("127.0.0.1", 17421, null, null);
            if (ar.AsyncWaitHandle.WaitOne(150) && client.Connected)
            {
                return;
            }
        }
        catch
        {
        }

        try
        {
            string? dir = Path.GetDirectoryName(Environment.ProcessPath);
            if (string.IsNullOrEmpty(dir)) return;
            string wsmd = Path.Combine(dir, "wsmd.exe");
            if (!File.Exists(wsmd)) return;

            Process.Start(new ProcessStartInfo
            {
                FileName = wsmd,
                WorkingDirectory = dir,
                CreateNoWindow = true,
                UseShellExecute = false
            });
        }
        catch
        {
        }
    }
}
