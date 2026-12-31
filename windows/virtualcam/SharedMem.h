#pragma once
#include <cstdint>

static constexpr wchar_t WICAM_SHMEM_NAME[] = L"Local\\WiCam_Video_SharedMem_v2";
static constexpr uint32_t WICAM_SHMEM_MAGIC = 0x5749434D; // "WICM"
static constexpr uint32_t WICAM_SHMEM_VERSION = 2;
static constexpr uint32_t WICAM_MAX_WIDTH = 2048;
static constexpr uint32_t WICAM_MAX_HEIGHT = 2048;
// Generous cap so 1080p/1088p aligned or rotated frames are never silently dropped
static constexpr uint32_t WICAM_MAX_FRAME_BYTES = WICAM_MAX_WIDTH * WICAM_MAX_HEIGHT * 4;

#pragma pack(push, 1)
struct WiCamSharedHeader {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t writing;    // 1 while writer is updating frame
    volatile uint32_t frameSeq;   // incremented after each complete frame
    uint32_t width;
    uint32_t height;
    uint32_t stride;              // width * 4 (BGRA)
    uint32_t reserved;
    uint64_t timestamp100ns;
    // Followed immediately by WICAM_MAX_FRAME_BYTES of BGRA32 (top-down)
};
#pragma pack(pop)

static constexpr size_t WICAM_SHMEM_TOTAL_SIZE = sizeof(WiCamSharedHeader) + WICAM_MAX_FRAME_BYTES;
