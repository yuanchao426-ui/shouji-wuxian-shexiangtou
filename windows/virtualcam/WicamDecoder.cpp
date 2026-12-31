#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wmcodecdsp.h>
#include <codecapi.h>
#include <cstdint>
#include <cstring>
#include <vector>

struct DecoderCtx {
    IMFTransform* decoder = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    bool initialized = false;
    bool streaming = false;
    std::vector<uint8_t> outNv12;
};

static inline uint8_t ClampU8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static void Nv12ToBgra(const uint8_t* nv12, int width, int srcHeight, int outHeight, uint8_t* bgra) {
    const uint8_t* yPlane = nv12;
    const uint8_t* uvPlane = nv12 + width * srcHeight;
    for (int y = 0; y < outHeight; ++y) {
        const uint8_t* yRow = yPlane + y * width;
        const uint8_t* uvRow = uvPlane + (y / 2) * width;
        uint8_t* dstRow = bgra + y * width * 4;
        for (int x = 0; x < width; ++x) {
            int yy = (int)yRow[x] - 16;
            if (yy < 0) yy = 0;
            int u = (int)uvRow[(x & ~1)] - 128;
            int v = (int)uvRow[(x & ~1) + 1] - 128;

            int c = 298 * yy;
            int r = (c + 409 * v + 128) >> 8;
            int g = (c - 100 * u - 208 * v + 128) >> 8;
            int b = (c + 516 * u + 128) >> 8;

            dstRow[x * 4 + 0] = ClampU8(b);
            dstRow[x * 4 + 1] = ClampU8(g);
            dstRow[x * 4 + 2] = ClampU8(r);
            dstRow[x * 4 + 3] = 255;
        }
    }
}

static HRESULT ConfigureOutputType(DecoderCtx* ctx) {
    for (DWORD i = 0; ; ++i) {
        IMFMediaType* outType = nullptr;
        HRESULT hr = ctx->decoder->GetOutputAvailableType(0, i, &outType);
        if (FAILED(hr)) return hr;

        GUID subtype{};
        if (SUCCEEDED(outType->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_NV12) {
            UINT32 w = 0, h = 0;
            MFGetAttributeSize(outType, MF_MT_FRAME_SIZE, &w, &h);
            hr = ctx->decoder->SetOutputType(0, outType, 0);
            outType->Release();
            if (SUCCEEDED(hr)) {
                ctx->width = w;
                ctx->height = h;
                return S_OK;
            }
        } else {
            outType->Release();
        }
    }
}

extern "C" {

__declspec(dllexport) void* __cdecl WiCamDecoder_Create() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) return nullptr;

    auto* ctx = new DecoderCtx();
    hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER,
        IID_IMFTransform, (void**)&ctx->decoder);
    if (FAILED(hr) || !ctx->decoder) {
        delete ctx;
        MFShutdown();
        return nullptr;
    }

    // Hint low-latency decoding if supported
    ICodecAPI* codecApi = nullptr;
    if (SUCCEEDED(ctx->decoder->QueryInterface(IID_ICodecAPI, (void**)&codecApi)) && codecApi) {
        VARIANT v{};
        v.vt = VT_UI4;
        v.ulVal = 1;
        codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        codecApi->Release();
    }

    // Set H.264 input type
    IMFMediaType* inType = nullptr;
    hr = MFCreateMediaType(&inType);
    if (SUCCEEDED(hr) && inType) {
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        hr = ctx->decoder->SetInputType(0, inType, 0);
        inType->Release();
    }

    if (FAILED(hr)) {
        ctx->decoder->Release();
        delete ctx;
        MFShutdown();
        return nullptr;
    }

    // Try setting output type now (may fail until first SPS/PPS arrives, which is fine)
    ConfigureOutputType(ctx);
    ctx->decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    ctx->decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    ctx->streaming = true;
    ctx->initialized = true;
    return ctx;
}

// Returns: 1 if a frame was decoded into outBgra, 0 if more input needed, <0 on error
__declspec(dllexport) int __cdecl WiCamDecoder_Decode(
    void* handle,
    const uint8_t* h264Data,
    int h264Len,
    int64_t timestampUs,
    uint8_t* outBgra,
    int outBgraCapacity,
    int* outWidth,
    int* outHeight)
{
    if (!handle || !h264Data || h264Len <= 0 || !outBgra || !outWidth || !outHeight) return -1;
    auto* ctx = static_cast<DecoderCtx*>(handle);
    if (!ctx->initialized || !ctx->decoder) return -2;

    IMFMediaBuffer* inBuf = nullptr;
    HRESULT hr = MFCreateMemoryBuffer((DWORD)h264Len, &inBuf);
    if (FAILED(hr) || !inBuf) return -3;

    BYTE* dst = nullptr;
    hr = inBuf->Lock(&dst, nullptr, nullptr);
    if (SUCCEEDED(hr) && dst) {
        memcpy(dst, h264Data, h264Len);
        inBuf->Unlock();
        inBuf->SetCurrentLength((DWORD)h264Len);
    }

    IMFSample* inSample = nullptr;
    hr = MFCreateSample(&inSample);
    if (SUCCEEDED(hr) && inSample) {
        inSample->AddBuffer(inBuf);
        inSample->SetSampleTime(timestampUs * 10);
        inSample->SetSampleDuration(333333);
        ctx->decoder->ProcessInput(0, inSample, 0);
        inSample->Release();
    }
    inBuf->Release();

    // Try draining output
    MFT_OUTPUT_STREAM_INFO streamInfo{};
    ctx->decoder->GetOutputStreamInfo(0, &streamInfo);

    int gotFrame = 0;
    for (int attempt = 0; attempt < 4; ++attempt) {
        MFT_OUTPUT_DATA_BUFFER output{};
        IMFSample* outSample = nullptr;
        IMFMediaBuffer* outBuf = nullptr;
        bool weProvideSample = (streamInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) == 0;

        if (weProvideSample) {
            DWORD bufSize = streamInfo.cbSize > 0 ? streamInfo.cbSize : (1920 * 1088 * 3 / 2);
            if (FAILED(MFCreateMemoryBuffer(bufSize, &outBuf)) || FAILED(MFCreateSample(&outSample))) {
                if (outBuf) outBuf->Release();
                if (outSample) outSample->Release();
                return -4;
            }
            outSample->AddBuffer(outBuf);
            output.pSample = outSample;
        }

        DWORD status = 0;
        hr = ctx->decoder->ProcessOutput(0, 1, &output, &status);

        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (outBuf) outBuf->Release();
            if (outSample) outSample->Release();
            if (output.pEvents) output.pEvents->Release();
            if (FAILED(ConfigureOutputType(ctx))) return -5;
            ctx->decoder->GetOutputStreamInfo(0, &streamInfo);
            continue;
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (outBuf) outBuf->Release();
            if (outSample) outSample->Release();
            if (output.pEvents) output.pEvents->Release();
            break;
        }

        if (SUCCEEDED(hr) && output.pSample) {
            IMFMediaType* curType = nullptr;
            if (SUCCEEDED(ctx->decoder->GetOutputCurrentType(0, &curType)) && curType) {
                UINT32 w = 0, h = 0;
                MFGetAttributeSize(curType, MF_MT_FRAME_SIZE, &w, &h);
                if (w > 0 && h > 0) {
                    ctx->width = w;
                    ctx->height = h;
                }
                curType->Release();
            }

            IMFMediaBuffer* resBuf = nullptr;
            if (SUCCEEDED(output.pSample->ConvertToContiguousBuffer(&resBuf)) && resBuf) {
                BYTE* nv12Ptr = nullptr;
                DWORD curLen = 0;
                if (SUCCEEDED(resBuf->Lock(&nv12Ptr, nullptr, &curLen)) && nv12Ptr) {
                    int w = (int)ctx->width;
                    int h = (int)ctx->height;
                    // H.264 decoders often align 1080p height up to 1088; keep NV12 UV offset at w*h and output 1080 rows
                    int outH = (h == 1088) ? 1080 : h;
                    int needBgra = w * outH * 4;
                    if (w > 0 && h > 0 && needBgra <= outBgraCapacity && (int)curLen >= w * h * 3 / 2) {
                        Nv12ToBgra(nv12Ptr, w, h, outH, outBgra);
                        *outWidth = w;
                        *outHeight = outH;
                        gotFrame = 1;
                    }
                    resBuf->Unlock();
                }
                resBuf->Release();
            }
        }

        if (outBuf) outBuf->Release();
        if (outSample) outSample->Release();
        if (output.pSample && !weProvideSample) output.pSample->Release();
        if (output.pEvents) output.pEvents->Release();
    }

    return gotFrame;
}

__declspec(dllexport) void __cdecl WiCamDecoder_Destroy(void* handle) {
    if (!handle) return;
    auto* ctx = static_cast<DecoderCtx*>(handle);
    if (ctx->decoder) {
        ctx->decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        ctx->decoder->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        ctx->decoder->Release();
        ctx->decoder = nullptr;
    }
    delete ctx;
    MFShutdown();
}

} // extern "C"
