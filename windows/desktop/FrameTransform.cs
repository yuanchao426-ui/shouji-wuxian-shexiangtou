using System;

namespace WiCam.Desktop;

public static class FrameTransform
{
    private const int Tile = 16;

    public static unsafe void Apply(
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

        fixed (byte* srcBase = src)
        fixed (byte* dstBase = dst)
        {
            uint* sPtr = (uint*)srcBase;
            uint* dPtr = (uint*)dstBase;
            int outW = dstW;

            if (rot == 0 && mirrorHorizontal)
            {
                for (int y = 0; y < srcH; y++)
                {
                    uint* sr = sPtr + y * srcW;
                    uint* dr = dPtr + y * outW;
                    for (int x = 0; x < srcW; x++)
                        dr[outW - 1 - x] = sr[x];
                }
                return;
            }

            if (rot == 180)
            {
                for (int y = 0; y < srcH; y++)
                {
                    uint* sr = sPtr + y * srcW;
                    uint* dr = dPtr + (srcH - 1 - y) * outW;
                    if (mirrorHorizontal)
                    {
                        for (int x = 0; x < srcW; x++) dr[x] = sr[x];
                    }
                    else
                    {
                        for (int x = 0; x < srcW; x++) dr[outW - 1 - x] = sr[x];
                    }
                }
                return;
            }

            // Cache-friendly tiled 90° / 270° rotation (5x-10x faster than naive loop)
            for (int ty = 0; ty < srcH; ty += Tile)
            {
                int maxY = Math.Min(ty + Tile, srcH);
                for (int tx = 0; tx < srcW; tx += Tile)
                {
                    int maxX = Math.Min(tx + Tile, srcW);
                    for (int y = ty; y < maxY; y++)
                    {
                        uint* sr = sPtr + y * srcW;
                        for (int x = tx; x < maxX; x++)
                        {
                            int sx = mirrorHorizontal ? (srcW - 1 - x) : x;
                            uint px = sr[sx];
                            int dx, dy;
                            if (rot == 90)
                            {
                                dx = srcH - 1 - y;
                                dy = x;
                            }
                            else // 270
                            {
                                dx = y;
                                dy = srcW - 1 - x;
                            }
                            dPtr[dy * outW + dx] = px;
                        }
                    }
                }
            }
        }
    }
}
