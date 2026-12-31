using System;
using System.Diagnostics;
using System.Linq;
using System.Net;
using System.Net.Sockets;
using System.Text.Json;
using System.Threading;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Imaging;

namespace WiCam.Desktop;

public partial class MainWindow : Window
{
    private readonly WicamServer _server = new();
    private readonly NativeDecoder _decoder = new();
    private readonly SharedMemWriter _shmem = new();
    private readonly AudioPlayer _audio = new();

    private readonly byte[] _decodedBgra = new byte[1920 * 1088 * 4];
    private byte[] _transformedBgra = new byte[1920 * 1088 * 4];
    private readonly byte[] _previewCopy = new byte[1920 * 1088 * 4];
    private int _uiFramePending;
    private int _previewW;
    private int _previewH;
    private WriteableBitmap? _previewBitmap;

    private int _rotationDeg;
    private int _sensorOrientation = 90;
    private bool _mirrorHorizontal;
    private bool _isPortraitMode = true;
    private int _frameCount;
    private DateTime _lastFpsTime = DateTime.UtcNow;
    private int _currentFps;
    private readonly object _decodeLock = new();

    public MainWindow()
    {
        InitializeComponent();
        Loaded += MainWindow_Loaded;
        Closed += MainWindow_Closed;

        BtnSwitchCam.Click += (_, _) => _server.SendControl(new { cmd = "switch_camera" });
        BtnToggleOrient.Click += (_, _) => _server.SendControl(new { cmd = "toggle_orientation" });
        BtnRotate.Click += (_, _) =>
        {
            _rotationDeg = (_rotationDeg + 90) % 360;
            BtnRotate.Content = $"旋转 {_rotationDeg}°";
        };
        BtnMirror.Click += (_, _) =>
        {
            _mirrorHorizontal = !_mirrorHorizontal;
            BtnMirror.Content = _mirrorHorizontal ? "镜像：开" : "镜像：关";
        };

        BtnInstallVcam.Click += (_, _) =>
        {
            var (ok, msg) = VirtualCamManager.Register();
            UpdateVcamStatus();
            MessageBox.Show(msg, ok ? "注册成功" : "注册提示", MessageBoxButton.OK,
                ok ? MessageBoxImage.Information : MessageBoxImage.Warning);
        };
        BtnUninstallVcam.Click += (_, _) =>
        {
            var (ok, msg) = VirtualCamManager.Unregister();
            UpdateVcamStatus();
            MessageBox.Show(msg, ok ? "卸载成功" : "卸载提示", MessageBoxButton.OK,
                ok ? MessageBoxImage.Information : MessageBoxImage.Warning);
        };

        ChkMuteAudio.Checked += (_, _) => _audio.Muted = true;
        ChkMuteAudio.Unchecked += (_, _) => _audio.Muted = false;
        CmbAudioOut.SelectionChanged += CmbAudioOut_SelectionChanged;
        BtnOpenVbCable.Click += (_, _) =>
        {
            try
            {
                Process.Start(new ProcessStartInfo("https://vb-audio.com/Cable/") { UseShellExecute = true });
            }
            catch { }
        };
    }

    private void MainWindow_Loaded(object sender, RoutedEventArgs e)
    {
        TvLocalIps.Text = "本机局域网 IP：" + GetLocalIps();
        UpdateVcamStatus();
        LoadAudioDevices();

        if (!_decoder.IsReady)
        {
            MessageBox.Show("Windows Media Foundation H.264 解码器初始化失败，请确认系统组件完整。",
                "WiCam 警告", MessageBoxButton.OK, MessageBoxImage.Warning);
        }

        _server.ClientConnected += ip => Dispatcher.Invoke(() =>
        {
            TvStatus.Text = $"● 已连接手机：{ip}";
            TvStatus.Foreground = new SolidColorBrush(Color.FromRgb(74, 222, 128));
            TvWaiting.Visibility = Visibility.Collapsed;
        });

        _server.ClientDisconnected += () => Dispatcher.Invoke(() =>
        {
            TvStatus.Text = "● 连接已断开，等待手机重连...";
            TvStatus.Foreground = new SolidColorBrush(Color.FromRgb(250, 204, 21));
            TvWaiting.Visibility = Visibility.Visible;
        });

        _server.DeviceInfoReceived += json =>
        {
            try
            {
                using var doc = JsonDocument.Parse(json);
                if (doc.RootElement.TryGetProperty("sensorOrientation", out var so))
                {
                    _sensorOrientation = so.GetInt32() % 360;
                }
                if (doc.RootElement.TryGetProperty("portrait", out var p))
                {
                    _isPortraitMode = p.GetBoolean();
                }
                if (doc.RootElement.TryGetProperty("rotation", out var r))
                {
                    _rotationDeg = r.GetInt32() % 360;
                    Dispatcher.Invoke(() => BtnRotate.Content = $"旋转 {_rotationDeg}°");
                }
                if (doc.RootElement.TryGetProperty("mirror", out var m))
                {
                    _mirrorHorizontal = m.GetBoolean();
                    Dispatcher.Invoke(() => BtnMirror.Content = _mirrorHorizontal ? "镜像：开" : "镜像：关");
                }
            }
            catch { }
        };

        _server.VideoFrameReceived += OnVideoFrameReceived;
        _server.AudioFrameReceived += pcm => _audio.PushPcm(pcm, 0, pcm.Length);
        _server.Start();
    }

    private void OnVideoFrameReceived(byte[] h264, bool isPortrait, long timestampUs)
    {
        int outW, outH;
        lock (_decodeLock)
        {
            if (!_decoder.Decode(h264, h264.Length, timestampUs, _decodedBgra, out int w, out int h))
                return;

            // Camera2 streams upright-landscape sensor buffers; auto-rotate using sensorOrientation when in portrait mode
            int autoRot = isPortrait ? _sensorOrientation : 0;
            int totalRot = (autoRot + _rotationDeg) % 360;
            FrameTransform.Apply(_decodedBgra, w, h, totalRot, _mirrorHorizontal,
                ref _transformedBgra, out outW, out outH);

            _shmem.WriteFrame(_transformedBgra, outW, outH, timestampUs);
        }

        _frameCount++;
        var now = DateTime.UtcNow;
        if ((now - _lastFpsTime).TotalSeconds >= 1.0)
        {
            _currentFps = _frameCount;
            _frameCount = 0;
            _lastFpsTime = now;
        }

        // Drop stale UI preview updates when UI thread is busy so virtual cam stays real-time
        if (Interlocked.CompareExchange(ref _uiFramePending, 1, 0) == 0)
        {
            int copyBytes = outW * outH * 4;
            Buffer.BlockCopy(_transformedBgra, 0, _previewCopy, 0, copyBytes);
            _previewW = outW;
            _previewH = outH;

            Dispatcher.BeginInvoke(() =>
            {
                try
                {
                    int pw = _previewW;
                    int ph = _previewH;
                    if (_previewBitmap == null || _previewBitmap.PixelWidth != pw || _previewBitmap.PixelHeight != ph)
                    {
                        _previewBitmap = new WriteableBitmap(pw, ph, 96, 96, PixelFormats.Bgra32, null);
                        PreviewImage.Source = _previewBitmap;
                    }
                    _previewBitmap.WritePixels(new Int32Rect(0, 0, pw, ph), _previewCopy, pw * 4, 0);
                    TvStats.Text = $"FPS: {_currentFps} · 分辨率: {pw}×{ph} · 端口: {Protocol.DefaultTcpPort}";
                }
                finally
                {
                    Interlocked.Exchange(ref _uiFramePending, 0);
                }
            });
        }
    }

    private void UpdateVcamStatus()
    {
        bool reg = VirtualCamManager.IsRegistered();
        TvVcamStatus.Text = reg
            ? "状态：✅ 已注册（WiCam Camera）"
            : "状态：⚠️ 尚未注册，请点下方「一键注册」";
        TvVcamStatus.Foreground = reg
            ? new SolidColorBrush(Color.FromRgb(74, 222, 128))
            : new SolidColorBrush(Color.FromRgb(250, 204, 21));
    }

    private void LoadAudioDevices()
    {
        var devices = AudioPlayer.GetOutputDevices();
        CmbAudioOut.ItemsSource = devices;
        CmbAudioOut.DisplayMemberPath = "Name";

        var cable = devices.FirstOrDefault(d => d.IsVbCable);
        if (cable != null)
        {
            CmbAudioOut.SelectedItem = cable;
            TvAudioHint.Text = "✅ 已检测到 VB-Cable！已自动选为输出设备；请在直播伴侣麦克风选择「CABLE Output」。";
            TvAudioHint.Foreground = new SolidColorBrush(Color.FromRgb(74, 222, 128));
        }
        else if (devices.Count > 0)
        {
            CmbAudioOut.SelectedIndex = 0;
        }
    }

    private void CmbAudioOut_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (CmbAudioOut.SelectedItem is AudioDeviceItem item)
        {
            _audio.SelectDevice(item.DeviceNumber);
        }
    }

    private static string GetLocalIps()
    {
        try
        {
            var ips = Dns.GetHostEntry(Dns.GetHostName()).AddressList
                .Where(a => a.AddressFamily == AddressFamily.InterNetwork && !IPAddress.IsLoopback(a))
                .Select(a => a.ToString())
                .ToArray();
            return ips.Length > 0 ? string.Join(" / ", ips) : "未检测到";
        }
        catch
        {
            return "未检测到";
        }
    }

    private void MainWindow_Closed(object? sender, EventArgs e)
    {
        _server.Dispose();
        _audio.Dispose();
        _shmem.Dispose();
        _decoder.Dispose();
    }
}
