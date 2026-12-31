using System;
using System.Collections.Generic;
using NAudio.Wave;

namespace WiCam.Desktop;

public sealed record AudioDeviceItem(int DeviceNumber, string Name, bool IsVbCable);

public sealed class AudioPlayer : IDisposable
{
    private readonly WaveFormat _format = new(48000, 16, 1);
    private BufferedWaveProvider? _provider;
    private WaveOutEvent? _waveOut;
    private readonly object _lock = new();

    public bool Muted { get; set; }
    public int CurrentDeviceNumber { get; private set; } = -1;

    public static List<AudioDeviceItem> GetOutputDevices()
    {
        var list = new List<AudioDeviceItem>();
        for (int i = 0; i < WaveOut.DeviceCount; i++)
        {
            var caps = WaveOut.GetCapabilities(i);
            bool isCable = caps.ProductName.Contains("CABLE Input", StringComparison.OrdinalIgnoreCase);
            list.Add(new AudioDeviceItem(i, caps.ProductName, isCable));
        }
        return list;
    }

    public void SelectDevice(int deviceNumber)
    {
        lock (_lock)
        {
            StopInternal();
            try
            {
                _provider = new BufferedWaveProvider(_format)
                {
                    BufferDuration = TimeSpan.FromMilliseconds(150),
                    DiscardOnBufferOverflow = true
                };
                _waveOut = new WaveOutEvent
                {
                    DeviceNumber = deviceNumber,
                    DesiredLatency = 40
                };
                _waveOut.Init(_provider);
                _waveOut.Play();
                CurrentDeviceNumber = deviceNumber;
            }
            catch
            {
                StopInternal();
                CurrentDeviceNumber = -1;
            }
        }
    }

    public void PushPcm(byte[] data, int offset, int count)
    {
        if (Muted || count <= 0) return;
        lock (_lock)
        {
            _provider?.AddSamples(data, offset, count);
        }
    }

    private void StopInternal()
    {
        try { _waveOut?.Stop(); } catch { }
        try { _waveOut?.Dispose(); } catch { }
        _waveOut = null;
        _provider = null;
    }

    public void Dispose()
    {
        lock (_lock)
        {
            StopInternal();
        }
    }
}
