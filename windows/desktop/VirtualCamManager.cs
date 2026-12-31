using System;
using System.Diagnostics;
using System.IO;
using Microsoft.Win32;

namespace WiCam.Desktop;

public static class VirtualCamManager
{
    private const string Clsid = "{9C3E7B52-4A18-4D6E-8F2B-3A7C1D9E5B10}";

    public static bool IsRegistered()
    {
        try
        {
            using var key = Registry.ClassesRoot.OpenSubKey($@"CLSID\{Clsid}\InprocServer32");
            return key?.GetValue(null) is string path && !string.IsNullOrEmpty(path) && File.Exists(path);
        }
        catch
        {
            return false;
        }
    }

    public static string GetDllPath()
    {
        return Path.Combine(AppContext.BaseDirectory, "WiCamCam.dll");
    }

    public static (bool ok, string message) Register()
    {
        string dll = GetDllPath();
        if (!File.Exists(dll))
            return (false, $"未找到 {dll}，请确保 WiCamCam.dll 与 WiCam.exe 在同一目录。");

        try
        {
            var psi = new ProcessStartInfo("regsvr32.exe", $"/s \"{dll}\"")
            {
                Verb = "runas",
                UseShellExecute = true
            };
            using var proc = Process.Start(psi);
            proc?.WaitForExit(10000);
            bool ok = IsRegistered();
            return ok
                ? (true, "WiCam Camera 虚拟摄像头已注册成功！请在微信视频号直播伴侣中选择「WiCam Camera」。")
                : (false, "注册未完成或被取消，请确认已允许管理员权限。");
        }
        catch (Exception ex)
        {
            return (false, $"注册失败：{ex.Message}");
        }
    }

    public static (bool ok, string message) Unregister()
    {
        string dll = GetDllPath();
        if (!File.Exists(dll))
            return (false, $"未找到 {dll}。");

        try
        {
            var psi = new ProcessStartInfo("regsvr32.exe", $"/u /s \"{dll}\"")
            {
                Verb = "runas",
                UseShellExecute = true
            };
            using var proc = Process.Start(psi);
            proc?.WaitForExit(10000);
            return (!IsRegistered(), !IsRegistered() ? "WiCam Camera 虚拟摄像头已卸载。" : "卸载未完成，请重试。");
        }
        catch (Exception ex)
        {
            return (false, $"卸载失败：{ex.Message}");
        }
    }
}
