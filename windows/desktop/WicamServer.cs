using System;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;

namespace WiCam.Desktop;

public sealed class WicamServer : IDisposable
{
    private CancellationTokenSource? _cts;
    private TcpListener? _tcpListener;
    private UdpClient? _udpListener;
    private NetworkStream? _activeStream;
    private readonly object _sendLock = new();

    public event Action<string>? ClientConnected;
    public event Action? ClientDisconnected;
    public event Action<byte[], bool, long>? VideoFrameReceived;
    public event Action<byte[]>? AudioFrameReceived;
    public event Action<string>? DeviceInfoReceived;

    public void Start()
    {
        if (_cts != null) return;
        _cts = new CancellationTokenSource();
        var token = _cts.Token;

        Task.Run(() => RunDiscoveryLoop(token), token);
        Task.Run(() => RunTcpServer(token), token);
    }

    public void Stop()
    {
        _cts?.Cancel();
        try { _udpListener?.Close(); } catch { }
        try { _tcpListener?.Stop(); } catch { }
        _udpListener = null;
        _tcpListener = null;
        _cts = null;
    }

    public void SendControl(object payloadObj)
    {
        try
        {
            byte[] jsonBytes = Encoding.UTF8.GetBytes(JsonSerializer.Serialize(payloadObj));
            byte[] packet = Protocol.BuildPacket(Protocol.TypeControl, 0, DateTimeOffset.UtcNow.ToUnixTimeMilliseconds() * 1000, jsonBytes);
            lock (_sendLock)
            {
                _activeStream?.Write(packet, 0, packet.Length);
                _activeStream?.Flush();
            }
        }
        catch { }
    }

    private async Task RunDiscoveryLoop(CancellationToken token)
    {
        try
        {
            _udpListener = new UdpClient(new IPEndPoint(IPAddress.Any, Protocol.DiscoveryPort));
            _udpListener.EnableBroadcast = true;
            string pcName = Environment.MachineName;
            byte[] responseBytes = Encoding.UTF8.GetBytes($"{Protocol.DiscoveryResponsePrefix}{Protocol.DefaultTcpPort}|{pcName}");

            while (!token.IsCancellationRequested)
            {
                var result = await _udpListener.ReceiveAsync(token);
                string text = Encoding.UTF8.GetString(result.Buffer).Trim();
                if (text == Protocol.DiscoveryRequest)
                {
                    await _udpListener.SendAsync(responseBytes, responseBytes.Length, result.RemoteEndPoint);
                }
            }
        }
        catch { }
    }

    private async Task RunTcpServer(CancellationToken token)
    {
        try
        {
            _tcpListener = new TcpListener(IPAddress.Any, Protocol.DefaultTcpPort);
            _tcpListener.Start();

            while (!token.IsCancellationRequested)
            {
                var client = await _tcpListener.AcceptTcpClientAsync(token);
                client.NoDelay = true;
                client.ReceiveBufferSize = 512 * 1024;
                _ = Task.Run(() => HandleClient(client, token), token);
            }
        }
        catch { }
    }

    private async Task HandleClient(TcpClient client, CancellationToken token)
    {
        string remoteIp = (client.Client.RemoteEndPoint as IPEndPoint)?.Address.ToString() ?? "未知";
        using (client)
        using (var stream = client.GetStream())
        {
            lock (_sendLock) { _activeStream = stream; }
            ClientConnected?.Invoke(remoteIp);

            byte[] headerBuf = new byte[Protocol.HeaderSize];
            try
            {
                while (!token.IsCancellationRequested)
                {
                    if (!await ReadExactAsync(stream, headerBuf, Protocol.HeaderSize, token))
                        break;

                    var header = Protocol.ParseHeader(headerBuf);
                    if (header == null) break;

                    byte[] payload = header.Value.PayloadLength > 0
                        ? new byte[header.Value.PayloadLength]
                        : Array.Empty<byte>();

                    if (payload.Length > 0 && !await ReadExactAsync(stream, payload, payload.Length, token))
                        break;

                    switch (header.Value.Type)
                    {
                        case Protocol.TypeVideo:
                            bool isPortrait = (header.Value.Flags & Protocol.FlagPortrait) != 0;
                            VideoFrameReceived?.Invoke(payload, isPortrait, header.Value.TimestampUs);
                            break;
                        case Protocol.TypeAudio:
                            AudioFrameReceived?.Invoke(payload);
                            break;
                        case Protocol.TypeDeviceInfo:
                            DeviceInfoReceived?.Invoke(Encoding.UTF8.GetString(payload));
                            break;
                    }
                }
            }
            catch { }
            finally
            {
                lock (_sendLock)
                {
                    if (_activeStream == stream) _activeStream = null;
                }
                ClientDisconnected?.Invoke();
            }
        }
    }

    private static async Task<bool> ReadExactAsync(NetworkStream stream, byte[] buf, int count, CancellationToken token)
    {
        int readTotal = 0;
        while (readTotal < count)
        {
            int n = await stream.ReadAsync(buf.AsMemory(readTotal, count - readTotal), token);
            if (n <= 0) return false;
            readTotal += n;
        }
        return true;
    }

    public void Dispose() => Stop();
}
