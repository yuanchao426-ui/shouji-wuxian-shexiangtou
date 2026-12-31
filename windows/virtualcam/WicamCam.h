#pragma once
#include <windows.h>
#include <dshow.h>
#include <atomic>
#include <cstdint>

// {9C3E7B52-4A18-4D6E-8F2B-3A7C1D9E5B10}
DEFINE_GUID(CLSID_WiCamVirtualCamera,
    0x9c3e7b52, 0x4a18, 0x4d6e, 0x8f, 0x2b, 0x3a, 0x7c, 0x1d, 0x9e, 0x5b, 0x10);

static constexpr wchar_t WICAM_FRIENDLY_NAME[] = L"WiCam Camera";

extern std::atomic<long> g_dllRefCount;

struct FormatDesc {
    int width;
    int height;
    bool isYuy2;
    int fps;
};

static const FormatDesc kSupportedFormats[] = {
    { 1080, 1920, true,  30 }, // Portrait 9:16 YUY2 (default)
    { 1080, 1920, false, 30 }, // Portrait 9:16 RGB24
    { 1920, 1080, true,  30 }, // Landscape 16:9 YUY2
    { 1920, 1080, false, 30 }, // Landscape 16:9 RGB24
    { 720,  1280, true,  30 }, // Portrait 720p YUY2
    { 1280, 720,  true,  30 }, // Landscape 720p YUY2
};

static constexpr int kNumSupportedFormats = sizeof(kSupportedFormats) / sizeof(kSupportedFormats[0]);
