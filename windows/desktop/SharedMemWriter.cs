using System;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Threading;

namespace WiCam.Desktop;

public sealed class SharedMemWriter : IDisposable
{
    private const string MapName = @"Local\WiCam_Video_SharedMem_v1";
    private const uint Magic = 0x5749434D; // "WICM"
    private const uint Version = 1;
    private const int MaxFrameBytes = 1920 * 1080 * 4;
    private const int HeaderSize = 40;
    private const long TotalSize = HeaderSize + MaxFrameBytes;

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    private struct Header
    {
        public uint Magic;
        public uint Version;
        public uint Writing;
        public uint FrameSeq;
        public uint Width;
        public uint Height;
        public uint Stride;
        public uint Reserved;
        public ulong Timestamp100ns;
    }

    private MemoryMappedFile? _mmf;
    private MemoryMappedViewAccessor? _accessor;
    private uint _seq;

    public SharedMemWriter()
    {
        _mmf = MemoryMappedFile.CreateOrOpen(MapName, TotalSize, MemoryMappedFileAccess.ReadWrite);
        _accessor = _mmf.CreateViewAccessor(0, TotalSize, MemoryMappedFileAccess.ReadWrite);

        var hdr = new Header
        {
            Magic = Magic,
            Version = Version,
            Writing = 0,
            FrameSeq = 0
        };
        _accessor.Write(0, ref hdr);
    }

    public void WriteFrame(byte[] bgra, int width, int height, long timestampUs)
    {
        if (_accessor == null) return;
        int stride = width * 4;
        int bytes = stride * height;
        if (bytes <= 0 || bytes > MaxFrameBytes) return;

        // Mark writing=1
        _accessor.Write(8, 1u);
        Thread.MemoryBarrier();

        _accessor.WriteArray(HeaderSize, bgra, 0, bytes);

        _seq++;
        var hdr = new Header
        {
            Magic = Magic,
            Version = Version,
            Writing = 0,
            FrameSeq = _seq,
            Width = (uint)width,
            Height = (uint)height,
            Stride = (uint)stride,
            Reserved = 0,
            Timestamp100ns = (ulong)Math.Max(0, timestampUs) * 10UL
        };

        Thread.MemoryBarrier();
        _accessor.Write(0, ref hdr);
    }

    public void Dispose()
    {
        _accessor?.Dispose();
        _mmf?.Dispose();
        _accessor = null;
        _mmf = null;
    }
}
