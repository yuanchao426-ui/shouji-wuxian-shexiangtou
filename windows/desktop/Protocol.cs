using System;
using System.Buffers.Binary;

namespace WiCam.Desktop;

public static class Protocol
{
    public static readonly byte[] Magic = { 0x57, 0x49, 0x43, 0x4D }; // "WICM"
    public const int HeaderSize = 20;

    public const byte TypeVideo = 0x01;
    public const byte TypeAudio = 0x02;
    public const byte TypeHeartbeat = 0x03;
    public const byte TypeControl = 0x04;
    public const byte TypeDeviceInfo = 0x05;

    public const int FlagKeyFrame = 0x01;
    public const int FlagPortrait = 0x02;

    public const int DiscoveryPort = 19527;
    public const int DefaultTcpPort = 19528;
    public const string DiscoveryRequest = "WICAM_DISCOVER_V1";
    public const string DiscoveryResponsePrefix = "WICAM_SERVER_V1|";

    public readonly record struct PacketHeader(byte Type, int Flags, long TimestampUs, int PayloadLength);

    public static PacketHeader? ParseHeader(ReadOnlySpan<byte> buf)
    {
        if (buf.Length < HeaderSize) return null;
        if (buf[0] != Magic[0] || buf[1] != Magic[1] || buf[2] != Magic[2] || buf[3] != Magic[3])
            return null;

        byte type = buf[4];
        int flags = buf[5];
        long ts = BinaryPrimitives.ReadInt64BigEndian(buf.Slice(8, 8));
        int len = BinaryPrimitives.ReadInt32BigEndian(buf.Slice(16, 4));
        if (len < 0 || len > 16 * 1024 * 1024) return null;

        return new PacketHeader(type, flags, ts, len);
    }

    public static byte[] BuildPacket(byte type, int flags, long timestampUs, ReadOnlySpan<byte> payload)
    {
        byte[] packet = new byte[HeaderSize + payload.Length];
        Magic.CopyTo(packet, 0);
        packet[4] = type;
        packet[5] = (byte)flags;
        BinaryPrimitives.WriteInt16BigEndian(packet.AsSpan(6, 2), 0);
        BinaryPrimitives.WriteInt64BigEndian(packet.AsSpan(8, 8), timestampUs);
        BinaryPrimitives.WriteInt32BigEndian(packet.AsSpan(16, 4), payload.Length);
        if (!payload.IsEmpty)
            payload.CopyTo(packet.AsSpan(HeaderSize));
        return packet;
    }
}
