using System;
using System.Runtime.InteropServices;

namespace WiCam.Desktop;

public sealed class NativeDecoder : IDisposable
{
    private const string DllName = "WiCamDecoder.dll";

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    private static extern IntPtr WiCamDecoder_Create();

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    private static extern int WiCamDecoder_Decode(
        IntPtr handle,
        byte[] h264Data,
        int h264Len,
        long timestampUs,
        byte[] outBgra,
        int outBgraCapacity,
        out int outWidth,
        out int outHeight);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    private static extern void WiCamDecoder_Destroy(IntPtr handle);

    private IntPtr _handle;
    private bool _disposed;

    public bool IsReady => _handle != IntPtr.Zero;

    public NativeDecoder()
    {
        _handle = WiCamDecoder_Create();
    }

    public bool Decode(byte[] h264Data, int length, long timestampUs, byte[] outBgra, out int width, out int height)
    {
        width = 0;
        height = 0;
        if (_disposed || _handle == IntPtr.Zero) return false;
        int ret = WiCamDecoder_Decode(_handle, h264Data, length, timestampUs, outBgra, outBgra.Length, out width, out height);
        return ret == 1 && width > 0 && height > 0;
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        if (_handle != IntPtr.Zero)
        {
            WiCamDecoder_Destroy(_handle);
            _handle = IntPtr.Zero;
        }
    }
}
