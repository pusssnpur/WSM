using System;
using System.Net.Http;
using System.Text;
using System.Text.Json;
using System.Threading.Tasks;

namespace WsmSettings;

internal sealed class WsmdClient
{
    private static readonly HttpClient Http = CreateClient();

    private static HttpClient CreateClient()
    {
        var c = new HttpClient
        {
            BaseAddress = new Uri("http://127.0.0.1:17421"),
            Timeout = TimeSpan.FromSeconds(30)
        };
        c.DefaultRequestHeaders.ConnectionClose = true;
        return c;
    }

    public async Task<bool> WaitForDaemonAsync(int timeoutMs = 6000)
    {
        var deadline = Environment.TickCount64 + timeoutMs;
        while (Environment.TickCount64 < deadline)
        {
            try
            {
                using var resp = await Http.GetAsync("/api/health");
                if (resp.IsSuccessStatusCode) return true;
            }
            catch
            {
            }
            await Task.Delay(150);
        }
        return false;
    }

    public async Task<JsonDocument?> GetJsonAsync(string path)
    {
        try
        {
            using var resp = await Http.GetAsync(path);
            string body = await resp.Content.ReadAsStringAsync();
            if (string.IsNullOrWhiteSpace(body)) return null;
            return JsonDocument.Parse(body);
        }
        catch
        {
            return null;
        }
    }

    public async Task<(bool Ok, string Body)> PostTextAsync(string path, string body = "")
    {
        try
        {
            using var content = new StringContent(body, Encoding.UTF8, "text/plain");
            using var resp = await Http.PostAsync(path, content);
            string text = await resp.Content.ReadAsStringAsync();
            return (resp.IsSuccessStatusCode, text);
        }
        catch (Exception ex)
        {
            return (false, ex.Message);
        }
    }

    public async Task<(bool Ok, string Body)> PostJsonAsync(string path, object payload)
    {
        try
        {
            string json = JsonSerializer.Serialize(payload);
            using var content = new StringContent(json, Encoding.UTF8, "application/json");
            using var resp = await Http.PostAsync(path, content);
            string text = await resp.Content.ReadAsStringAsync();
            return (resp.IsSuccessStatusCode, text);
        }
        catch (Exception ex)
        {
            return (false, ex.Message);
        }
    }
}
