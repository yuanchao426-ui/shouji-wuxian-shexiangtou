using System;

namespace WiCam.Desktop;

public static class FrameTransform
{
    public static void Apply(
        byte[] src, int srcW, int srcH,
        int rotationDeg, bool mirrorHorizontal,
        ref byte[] dst, out int dstW, out int dstH)
    {
        int rot = ((rotationDeg % 360) + 360) % 360;
        if (rot != 0 && rot != 90 && rot != 180 && rot != 270) rot = 0;

        bool swap = (rot == 90 || rot == 270);
        dstW = swap ? srcH : srcW;
        dstH = swap ? srcW : srcH;

        int need = dstW * dstH * 4;
        if (dst.Length < need) dst = new byte[need];

        if (rot == 0 && !mirrorHorizontal)
        {
            Buffer.BlockCopy(src, 0, dst, 0, need);
            return;
        }

        for (int y = 0; y < srcH; y++)
        {
            int srcRow = y * srcW * 4;
            for (int x = 0; x < srcW; x++)
            {
                int sx = mirrorHorizontal ? (srcW - 1 - x) : x;
                int si = srcRow + sx * 4;

                int dx, dy;
                switch (rot)
                {
                    case 90:
                        dx = srcH - 1 - y;
                        dy = x;
                        break;
                    case 180:
                        dx = srcW - 1 - x;
                        dy = srcH - 1 - y;
                        break;
                    case 270:
                        dx = y;
                        dy = srcW - 1 - x;
                        break;
                    default:
                        dx = x;
                        dy = y;
                        break;
                }

                int di = (dy * dstW + dx) * 4;
                dst[di + 0] = src[si + 0];
                dst[di + 1] = src[si + 1];
                dst[di + 2] = src[si + 2];
                dst[di + 3] = 255;
            }
        }
    }
}
