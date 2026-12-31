#include <initguid.h>
#include "WicamCam.h"
#include "SharedMem.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

std::atomic<long> g_dllRefCount{ 0 };
static HMODULE g_hModule = nullptr;

// Helper to build AM_MEDIA_TYPE for a given FormatDesc
static HRESULT InitMediaType(AM_MEDIA_TYPE* pmt, const FormatDesc& fmt) {
    if (!pmt) return E_POINTER;
    ZeroMemory(pmt, sizeof(AM_MEDIA_TYPE));

    auto* pvi = (VIDEOINFOHEADER*)CoTaskMemAlloc(sizeof(VIDEOINFOHEADER));
    if (!pvi) return E_OUTOFMEMORY;
    ZeroMemory(pvi, sizeof(VIDEOINFOHEADER));

    const int bpp = fmt.isYuy2 ? 16 : 24;
    const DWORD sampleSize = (DWORD)(fmt.width * fmt.height * (bpp / 8));

    pvi->AvgTimePerFrame = 10000000LL / fmt.fps;
    pvi->dwBitRate = sampleSize * fmt.fps * 8;
    pvi->rcSource = { 0, 0, fmt.width, fmt.height };
    pvi->rcTarget = { 0, 0, fmt.width, fmt.height };

    pvi->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    pvi->bmiHeader.biWidth = fmt.width;
    pvi->bmiHeader.biHeight = fmt.height;
    pvi->bmiHeader.biPlanes = 1;
    pvi->bmiHeader.biBitCount = (WORD)bpp;
    pvi->bmiHeader.biCompression = fmt.isYuy2 ? MAKEFOURCC('Y', 'U', 'Y', '2') : BI_RGB;
    pvi->bmiHeader.biSizeImage = sampleSize;

    pmt->majortype = MEDIATYPE_Video;
    pmt->subtype = fmt.isYuy2 ? MEDIASUBTYPE_YUY2 : MEDIASUBTYPE_RGB24;
    pmt->bFixedSizeSamples = TRUE;
    pmt->bTemporalCompression = FALSE;
    pmt->lSampleSize = sampleSize;
    pmt->formattype = FORMAT_VideoInfo;
    pmt->cbFormat = sizeof(VIDEOINFOHEADER);
    pmt->pbFormat = (BYTE*)pvi;
    return S_OK;
}

static void FreeMediaTypeFields(AM_MEDIA_TYPE& mt) {
    if (mt.cbFormat != 0 && mt.pbFormat != nullptr) {
        CoTaskMemFree(mt.pbFormat);
        mt.cbFormat = 0;
        mt.pbFormat = nullptr;
    }
    if (mt.pUnk != nullptr) {
        mt.pUnk->Release();
        mt.pUnk = nullptr;
    }
}

static HRESULT CopyMediaTypeSimple(AM_MEDIA_TYPE* dst, const AM_MEDIA_TYPE* src) {
    if (!dst || !src) return E_POINTER;
    *dst = *src;
    if (src->cbFormat > 0 && src->pbFormat) {
        dst->pbFormat = (BYTE*)CoTaskMemAlloc(src->cbFormat);
        if (!dst->pbFormat) return E_OUTOFMEMORY;
        memcpy(dst->pbFormat, src->pbFormat, src->cbFormat);
    } else {
        dst->pbFormat = nullptr;
        dst->cbFormat = 0;
    }
    if (src->pUnk) src->pUnk->AddRef();
    return S_OK;
}

static void ClampByte(int& v) {
    if (v < 0) v = 0;
    else if (v > 255) v = 255;
}

// Convert top-down BGRA32 (srcW x srcH) to destination format (dstW x dstH)
// Uses letterbox/scale nearest-neighbor for ultra-low CPU overhead when sizes differ.
static void ConvertFrame(
    const uint8_t* srcBgra, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
    uint8_t* dst, const FormatDesc& fmt)
{
    const int dstW = fmt.width;
    const int dstH = fmt.height;
    const bool hasSrc = (srcBgra != nullptr && srcW > 0 && srcH > 0 && srcStride >= srcW * 4);

    if (!fmt.isYuy2) {
        // RGB24 bottom-up
        const int dstStride = dstW * 3;
        for (int y = 0; y < dstH; ++y) {
            uint8_t* outRow = dst + (dstH - 1 - y) * dstStride;
            if (!hasSrc) {
                // Dark slate waiting frame with subtle horizontal bar
                uint8_t b = 26, g = 22, r = 18;
                if (y >= dstH / 2 - 4 && y <= dstH / 2 + 4) { r = 22; g = 163; b = 74; }
                for (int x = 0; x < dstW; ++x) {
                    outRow[x * 3 + 0] = b;
                    outRow[x * 3 + 1] = g;
                    outRow[x * 3 + 2] = r;
                }
                continue;
            }
            uint32_t sy = (uint32_t)((uint64_t)y * srcH / dstH);
            const uint8_t* inRow = srcBgra + sy * srcStride;
            for (int x = 0; x < dstW; ++x) {
                uint32_t sx = (uint32_t)((uint64_t)x * srcW / dstW);
                const uint8_t* px = inRow + sx * 4;
                outRow[x * 3 + 0] = px[0];
                outRow[x * 3 + 1] = px[1];
                outRow[x * 3 + 2] = px[2];
            }
        }
    } else {
        // YUY2 top-down (BT.601 studio range)
        for (int y = 0; y < dstH; ++y) {
            uint8_t* outRow = dst + y * dstW * 2;
            if (!hasSrc) {
                uint8_t yv = 24, u = 128, v = 128;
                if (y >= dstH / 2 - 4 && y <= dstH / 2 + 4) { yv = 112; u = 94; v = 64; }
                for (int x = 0; x < dstW; x += 2) {
                    outRow[x * 2 + 0] = yv;
                    outRow[x * 2 + 1] = u;
                    outRow[x * 2 + 2] = yv;
                    outRow[x * 2 + 3] = v;
                }
                continue;
            }
            uint32_t sy = (uint32_t)((uint64_t)y * srcH / dstH);
            const uint8_t* inRow = srcBgra + sy * srcStride;
            for (int x = 0; x < dstW; x += 2) {
                uint32_t sx0 = (uint32_t)((uint64_t)x * srcW / dstW);
                uint32_t sx1 = (uint32_t)((uint64_t)(x + 1) * srcW / dstW);
                const uint8_t* p0 = inRow + sx0 * 4;
                const uint8_t* p1 = inRow + sx1 * 4;

                int b0 = p0[0], g0 = p0[1], r0 = p0[2];
                int b1 = p1[0], g1 = p1[1], r1 = p1[2];

                int y0 = ((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16;
                int y1 = ((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16;
                int rAvg = (r0 + r1) >> 1;
                int gAvg = (g0 + g1) >> 1;
                int bAvg = (b0 + b1) >> 1;
                int u = ((-38 * rAvg - 74 * gAvg + 112 * bAvg + 128) >> 8) + 128;
                int v = ((112 * rAvg - 94 * gAvg - 18 * bAvg + 128) >> 8) + 128;

                ClampByte(y0); ClampByte(y1); ClampByte(u); ClampByte(v);

                outRow[x * 2 + 0] = (uint8_t)y0;
                outRow[x * 2 + 1] = (uint8_t)u;
                outRow[x * 2 + 2] = (uint8_t)y1;
                outRow[x * 2 + 3] = (uint8_t)v;
            }
        }
    }
}

class WiCamFilter;
class WiCamOutputPin;

class WiCamEnumMediaTypes : public IEnumMediaTypes {
    std::atomic<long> m_ref{ 1 };
    int m_index;
public:
    explicit WiCamEnumMediaTypes(int startIndex = 0) : m_index(startIndex) { g_dllRefCount++; }
    ~WiCamEnumMediaTypes() { g_dllRefCount--; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumMediaTypes) {
            *ppv = static_cast<IEnumMediaTypes*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        long r = --m_ref;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Next(ULONG cMediaTypes, AM_MEDIA_TYPE** ppMediaTypes, ULONG* pcFetched) override {
        if (!ppMediaTypes) return E_POINTER;
        ULONG fetched = 0;
        while (fetched < cMediaTypes && m_index < kNumSupportedFormats) {
            auto* pmt = (AM_MEDIA_TYPE*)CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE));
            if (!pmt) return E_OUTOFMEMORY;
            HRESULT hr = InitMediaType(pmt, kSupportedFormats[m_index]);
            if (FAILED(hr)) { CoTaskMemFree(pmt); return hr; }
            ppMediaTypes[fetched++] = pmt;
            m_index++;
        }
        if (pcFetched) *pcFetched = fetched;
        return (fetched == cMediaTypes) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG cMediaTypes) override {
        m_index = std::min(m_index + (int)cMediaTypes, kNumSupportedFormats);
        return (m_index < kNumSupportedFormats) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Reset() override { m_index = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumMediaTypes** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new WiCamEnumMediaTypes(m_index);
        return S_OK;
    }
};

class WiCamEnumPins : public IEnumPins {
    std::atomic<long> m_ref{ 1 };
    IPin* m_pin;
    int m_index;
public:
    WiCamEnumPins(IPin* pin, int startIndex = 0) : m_pin(pin), m_index(startIndex) {
        if (m_pin) m_pin->AddRef();
        g_dllRefCount++;
    }
    ~WiCamEnumPins() {
        if (m_pin) m_pin->Release();
        g_dllRefCount--;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumPins) {
            *ppv = static_cast<IEnumPins*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        long r = --m_ref;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Next(ULONG cPins, IPin** ppPins, ULONG* pcFetched) override {
        if (!ppPins) return E_POINTER;
        ULONG fetched = 0;
        if (fetched < cPins && m_index == 0 && m_pin) {
            m_pin->AddRef();
            ppPins[fetched++] = m_pin;
            m_index++;
        }
        if (pcFetched) *pcFetched = fetched;
        return (fetched == cPins) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG cPins) override {
        m_index = std::min(m_index + (int)cPins, 1);
        return (m_index < 1) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Reset() override { m_index = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumPins** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new WiCamEnumPins(m_pin, m_index);
        return S_OK;
    }
};

class WiCamOutputPin : public IPin, public IAMStreamConfig, public IKsPropertySet {
    std::atomic<long> m_ref{ 1 };
    WiCamFilter* m_filter;
    std::mutex m_mutex;

    IPin* m_connectedPin = nullptr;
    IMemInputPin* m_memInputPin = nullptr;
    IMemAllocator* m_allocator = nullptr;

    FormatDesc m_format = kSupportedFormats[0];
    AM_MEDIA_TYPE m_mediaType{};

    std::atomic<bool> m_streaming{ false };
    std::thread m_streamThread;

    HANDLE m_hMapFile = nullptr;
    uint8_t* m_mapView = nullptr;
    std::vector<uint8_t> m_localBgra;

public:
    explicit WiCamOutputPin(WiCamFilter* filter) : m_filter(filter) {
        InitMediaType(&m_mediaType, m_format);
        g_dllRefCount++;
    }

    ~WiCamOutputPin() {
        StopStreaming();
        CloseSharedMem();
        FreeMediaTypeFields(m_mediaType);
        g_dllRefCount--;
    }

    void StartStreaming() {
        if (m_streaming.exchange(true)) return;
        OpenSharedMem();
        m_streamThread = std::thread([this]() { StreamLoop(); });
    }

    void StopStreaming() {
        if (!m_streaming.exchange(false)) return;
        if (m_streamThread.joinable()) {
            m_streamThread.join();
        }
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IPin) {
            *ppv = static_cast<IPin*>(this);
        } else if (riid == IID_IAMStreamConfig) {
            *ppv = static_cast<IAMStreamConfig*>(this);
        } else if (riid == IID_IKsPropertySet) {
            *ppv = static_cast<IKsPropertySet*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        long r = --m_ref;
        if (r == 0) delete this;
        return r;
    }

    // IPin
    HRESULT STDMETHODCALLTYPE Connect(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) override {
        if (!pReceivePin) return E_POINTER;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_connectedPin) return VFW_E_ALREADY_CONNECTED;

        if (pmt) {
            if (!MatchFormat(pmt, m_format)) return VFW_E_TYPE_NOT_ACCEPTED;
            FreeMediaTypeFields(m_mediaType);
            InitMediaType(&m_mediaType, m_format);
        }

        HRESULT hr = pReceivePin->ReceiveConnection(this, &m_mediaType);
        if (FAILED(hr)) return hr;

        IMemInputPin* memIn = nullptr;
        hr = pReceivePin->QueryInterface(IID_IMemInputPin, (void**)&memIn);
        if (FAILED(hr)) {
            pReceivePin->Disconnect();
            return hr;
        }

        IMemAllocator* alloc = nullptr;
        hr = memIn->GetAllocator(&alloc);
        if (FAILED(hr) || !alloc) {
            hr = CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER,
                IID_IMemAllocator, (void**)&alloc);
            if (FAILED(hr)) {
                memIn->Release();
                pReceivePin->Disconnect();
                return hr;
            }
        }

        ALLOCATOR_PROPERTIES req{}, actual{};
        req.cBuffers = 2;
        req.cbBuffer = (long)m_mediaType.lSampleSize;
        req.cbAlign = 1;
        req.cbPrefix = 0;
        hr = alloc->SetProperties(&req, &actual);
        if (FAILED(hr)) {
            alloc->Release();
            memIn->Release();
            pReceivePin->Disconnect();
            return hr;
        }

        hr = memIn->NotifyAllocator(alloc, FALSE);
        if (FAILED(hr)) {
            alloc->Release();
            memIn->Release();
            pReceivePin->Disconnect();
            return hr;
        }

        m_connectedPin = pReceivePin;
        m_connectedPin->AddRef();
        m_memInputPin = memIn;
        m_allocator = alloc;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ReceiveConnection(IPin*, const AM_MEDIA_TYPE*) override {
        return E_UNEXPECTED;
    }

    HRESULT STDMETHODCALLTYPE Disconnect() override {
        StopStreaming();
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_connectedPin) return S_FALSE;
        if (m_allocator) { m_allocator->Decommit(); m_allocator->Release(); m_allocator = nullptr; }
        if (m_memInputPin) { m_memInputPin->Release(); m_memInputPin = nullptr; }
        m_connectedPin->Release();
        m_connectedPin = nullptr;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ConnectedTo(IPin** pPin) override {
        if (!pPin) return E_POINTER;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_connectedPin) { *pPin = nullptr; return VFW_E_NOT_CONNECTED; }
        *pPin = m_connectedPin;
        m_connectedPin->AddRef();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ConnectionMediaType(AM_MEDIA_TYPE* pmt) override {
        if (!pmt) return E_POINTER;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_connectedPin) return VFW_E_NOT_CONNECTED;
        return CopyMediaTypeSimple(pmt, &m_mediaType);
    }

    HRESULT STDMETHODCALLTYPE QueryPinInfo(PIN_INFO* pInfo) override;

    HRESULT STDMETHODCALLTYPE QueryDirection(PIN_DIRECTION* pPinDir) override {
        if (!pPinDir) return E_POINTER;
        *pPinDir = PINDIR_OUTPUT;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryId(LPWSTR* Id) override {
        if (!Id) return E_POINTER;
        const wchar_t* name = L"Capture";
        size_t bytes = (wcslen(name) + 1) * sizeof(wchar_t);
        *Id = (LPWSTR)CoTaskMemAlloc(bytes);
        if (!*Id) return E_OUTOFMEMORY;
        memcpy(*Id, name, bytes);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryAccept(const AM_MEDIA_TYPE* pmt) override {
        FormatDesc f{};
        return MatchFormat(pmt, f) ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE EnumMediaTypes(IEnumMediaTypes** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new WiCamEnumMediaTypes(0);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EndOfStream() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE BeginFlush() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE EndFlush() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override { return S_OK; }

    // IAMStreamConfig
    HRESULT STDMETHODCALLTYPE SetFormat(AM_MEDIA_TYPE* pmt) override {
        if (!pmt) return E_POINTER;
        std::lock_guard<std::mutex> lock(m_mutex);
        FormatDesc f{};
        if (!MatchFormat(pmt, f)) return VFW_E_INVALIDMEDIATYPE;
        m_format = f;
        FreeMediaTypeFields(m_mediaType);
        InitMediaType(&m_mediaType, m_format);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetFormat(AM_MEDIA_TYPE** ppmt) override {
        if (!ppmt) return E_POINTER;
        std::lock_guard<std::mutex> lock(m_mutex);
        *ppmt = (AM_MEDIA_TYPE*)CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE));
        if (!*ppmt) return E_OUTOFMEMORY;
        return CopyMediaTypeSimple(*ppmt, &m_mediaType);
    }

    HRESULT STDMETHODCALLTYPE GetNumberOfCapabilities(int* piCount, int* piSize) override {
        if (!piCount || !piSize) return E_POINTER;
        *piCount = kNumSupportedFormats;
        *piSize = sizeof(VIDEO_STREAM_CONFIG_CAPS);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetStreamCaps(int iIndex, AM_MEDIA_TYPE** ppmt, BYTE* pSCC) override {
        if (!ppmt || !pSCC) return E_POINTER;
        if (iIndex < 0 || iIndex >= kNumSupportedFormats) return S_FALSE;

        const FormatDesc& fmt = kSupportedFormats[iIndex];
        *ppmt = (AM_MEDIA_TYPE*)CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE));
        if (!*ppmt) return E_OUTOFMEMORY;
        HRESULT hr = InitMediaType(*ppmt, fmt);
        if (FAILED(hr)) { CoTaskMemFree(*ppmt); *ppmt = nullptr; return hr; }

        auto* caps = (VIDEO_STREAM_CONFIG_CAPS*)pSCC;
        ZeroMemory(caps, sizeof(VIDEO_STREAM_CONFIG_CAPS));
        caps->guid = FORMAT_VideoInfo;
        caps->InputSize = { fmt.width, fmt.height };
        caps->MinCroppingSize = { fmt.width, fmt.height };
        caps->MaxCroppingSize = { fmt.width, fmt.height };
        caps->CropGranularityX = 1;
        caps->CropGranularityY = 1;
        caps->MinOutputSize = { fmt.width, fmt.height };
        caps->MaxOutputSize = { fmt.width, fmt.height };
        caps->OutputGranularityX = 1;
        caps->OutputGranularityY = 1;
        caps->MinFrameInterval = 10000000LL / fmt.fps;
        caps->MaxFrameInterval = 10000000LL / fmt.fps;
        const int bytesPerFrame = fmt.width * fmt.height * (fmt.isYuy2 ? 2 : 3);
        caps->MinBitsPerSecond = bytesPerFrame * fmt.fps * 8;
        caps->MaxBitsPerSecond = bytesPerFrame * fmt.fps * 8;
        return S_OK;
    }

    // IKsPropertySet
    HRESULT STDMETHODCALLTYPE Set(REFGUID, DWORD, LPVOID, DWORD, LPVOID, DWORD) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE Get(REFGUID guidPropSet, DWORD dwPropID, LPVOID, DWORD,
        LPVOID pPropData, DWORD cbPropData, DWORD* pcbReturned) override {
        if (guidPropSet != AMPROPSETID_Pin) return E_PROP_SET_UNSUPPORTED;
        if (dwPropID != AMPROPERTY_PIN_CATEGORY) return E_PROP_ID_UNSUPPORTED;
        if (!pPropData && !pcbReturned) return E_POINTER;
        if (pcbReturned) *pcbReturned = sizeof(GUID);
        if (!pPropData) return S_OK;
        if (cbPropData < sizeof(GUID)) return E_UNEXPECTED;
        *(GUID*)pPropData = PIN_CATEGORY_CAPTURE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QuerySupported(REFGUID guidPropSet, DWORD dwPropID, DWORD* pTypeSupport) override {
        if (guidPropSet != AMPROPSETID_Pin) return E_PROP_SET_UNSUPPORTED;
        if (dwPropID != AMPROPERTY_PIN_CATEGORY) return E_PROP_ID_UNSUPPORTED;
        if (pTypeSupport) *pTypeSupport = KSPROPERTY_SUPPORT_GET;
        return S_OK;
    }

private:
    bool MatchFormat(const AM_MEDIA_TYPE* pmt, FormatDesc& outFmt) {
        if (!pmt || pmt->majortype != MEDIATYPE_Video || pmt->formattype != FORMAT_VideoInfo) return false;
        if (!pmt->pbFormat || pmt->cbFormat < sizeof(VIDEOINFOHEADER)) return false;
        bool isYuy2 = (pmt->subtype == MEDIASUBTYPE_YUY2);
        bool isRgb24 = (pmt->subtype == MEDIASUBTYPE_RGB24);
        if (!isYuy2 && !isRgb24) return false;
        auto* pvi = (VIDEOINFOHEADER*)pmt->pbFormat;
        int w = pvi->bmiHeader.biWidth;
        int h = abs(pvi->bmiHeader.biHeight);
        for (int i = 0; i < kNumSupportedFormats; ++i) {
            if (kSupportedFormats[i].width == w &&
                kSupportedFormats[i].height == h &&
                kSupportedFormats[i].isYuy2 == isYuy2) {
                outFmt = kSupportedFormats[i];
                return true;
            }
        }
        return false;
    }

    void OpenSharedMem() {
        if (m_mapView) return;
        m_hMapFile = OpenFileMappingW(FILE_MAP_READ, FALSE, WICAM_SHMEM_NAME);
        if (m_hMapFile) {
            m_mapView = (uint8_t*)MapViewOfFile(m_hMapFile, FILE_MAP_READ, 0, 0, WICAM_SHMEM_TOTAL_SIZE);
            if (!m_mapView) {
                CloseHandle(m_hMapFile);
                m_hMapFile = nullptr;
            }
        }
    }

    void CloseSharedMem() {
        if (m_mapView) { UnmapViewOfFile(m_mapView); m_mapView = nullptr; }
        if (m_hMapFile) { CloseHandle(m_hMapFile); m_hMapFile = nullptr; }
    }

    void StreamLoop() {
        timeBeginPeriod(1);
        IMemAllocator* alloc = nullptr;
        IMemInputPin* memIn = nullptr;
        FormatDesc fmt{};

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            alloc = m_allocator;
            memIn = m_memInputPin;
            fmt = m_format;
            if (alloc) alloc->AddRef();
            if (memIn) memIn->AddRef();
        }

        if (!alloc || !memIn) {
            if (alloc) alloc->Release();
            if (memIn) memIn->Release();
            timeEndPeriod(1);
            return;
        }

        alloc->Commit();
        const int64_t frameInterval100ns = 10000000LL / fmt.fps;
        const DWORD frameIntervalMs = 1000 / fmt.fps;
        int64_t streamTime = 0;

        LARGE_INTEGER freq, nextTick;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&nextTick);

        while (m_streaming.load()) {
            if (!m_mapView) {
                OpenSharedMem();
            }

            IMediaSample* sample = nullptr;
            if (SUCCEEDED(alloc->GetBuffer(&sample, nullptr, nullptr, 0)) && sample) {
                BYTE* dstPtr = nullptr;
                if (SUCCEEDED(sample->GetPointer(&dstPtr)) && dstPtr) {
                    uint32_t srcW = 0, srcH = 0, srcStride = 0;
                    bool gotFrame = false;

                    if (m_mapView) {
                        auto* hdr = reinterpret_cast<const WiCamSharedHeader*>(m_mapView);
                        if (hdr->magic == WICAM_SHMEM_MAGIC && hdr->version == WICAM_SHMEM_VERSION) {
                            uint32_t w = hdr->width;
                            uint32_t h = hdr->height;
                            uint32_t stride = hdr->stride;
                            size_t bytes = (size_t)stride * h;
                            if (w > 0 && h > 0 && bytes > 0 && bytes <= WICAM_MAX_FRAME_BYTES) {
                                uint32_t seq1 = hdr->frameSeq;
                                if (hdr->writing == 0) {
                                    if (m_localBgra.size() < bytes) m_localBgra.resize(bytes);
                                    memcpy(m_localBgra.data(), m_mapView + sizeof(WiCamSharedHeader), bytes);
                                    uint32_t seq2 = hdr->frameSeq;
                                    if (seq1 == seq2 && seq2 > 0) {
                                        srcW = w;
                                        srcH = h;
                                        srcStride = stride;
                                        gotFrame = true;
                                    }
                                }
                            }
                        }
                    }

                    ConvertFrame(gotFrame ? m_localBgra.data() : nullptr, srcW, srcH, srcStride, dstPtr, fmt);

                    const long dataSize = fmt.width * fmt.height * (fmt.isYuy2 ? 2 : 3);
                    sample->SetActualDataLength(dataSize);
                    sample->SetSyncPoint(TRUE);
                    REFERENCE_TIME rtStart = streamTime;
                    REFERENCE_TIME rtEnd = streamTime + frameInterval100ns;
                    sample->SetTime(&rtStart, &rtEnd);
                    streamTime = rtEnd;

                    memIn->Receive(sample);
                }
                sample->Release();
            }

            nextTick.QuadPart += (freq.QuadPart / fmt.fps);
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            if (nextTick.QuadPart > now.QuadPart) {
                DWORD sleepMs = (DWORD)((nextTick.QuadPart - now.QuadPart) * 1000 / freq.QuadPart);
                if (sleepMs > 0) Sleep(sleepMs);
            } else {
                // Reset pace if severely behind
                nextTick = now;
                Sleep(1);
            }
        }

        alloc->Decommit();
        alloc->Release();
        memIn->Release();
        timeEndPeriod(1);
    }
};

class WiCamFilter : public IBaseFilter {
    std::atomic<long> m_ref{ 1 };
    FILTER_STATE m_state = State_Stopped;
    IFilterGraph* m_graph = nullptr;
    IReferenceClock* m_clock = nullptr;
    std::wstring m_name = WICAM_FRIENDLY_NAME;
    WiCamOutputPin* m_pin = nullptr;
public:
    WiCamFilter() {
        m_pin = new WiCamOutputPin(this);
        g_dllRefCount++;
    }
    ~WiCamFilter() {
        if (m_clock) m_clock->Release();
        if (m_pin) {
            m_pin->StopStreaming();
            m_pin->Release();
        }
        g_dllRefCount--;
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IPersist ||
            riid == IID_IMediaFilter || riid == IID_IBaseFilter) {
            *ppv = static_cast<IBaseFilter*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        long r = --m_ref;
        if (r == 0) delete this;
        return r;
    }

    // IPersist
    HRESULT STDMETHODCALLTYPE GetClassID(CLSID* pClsID) override {
        if (!pClsID) return E_POINTER;
        *pClsID = CLSID_WiCamVirtualCamera;
        return S_OK;
    }

    // IMediaFilter
    HRESULT STDMETHODCALLTYPE Stop() override {
        m_state = State_Stopped;
        if (m_pin) m_pin->StopStreaming();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Pause() override {
        m_state = State_Paused;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Run(REFERENCE_TIME) override {
        m_state = State_Running;
        if (m_pin) m_pin->StartStreaming();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetState(DWORD, FILTER_STATE* State) override {
        if (!State) return E_POINTER;
        *State = m_state;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSyncSource(IReferenceClock* pClock) override {
        if (m_clock) m_clock->Release();
        m_clock = pClock;
        if (m_clock) m_clock->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSyncSource(IReferenceClock** pClock) override {
        if (!pClock) return E_POINTER;
        *pClock = m_clock;
        if (m_clock) m_clock->AddRef();
        return S_OK;
    }

    // IBaseFilter
    HRESULT STDMETHODCALLTYPE EnumPins(IEnumPins** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new WiCamEnumPins(m_pin, 0);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FindPin(LPCWSTR Id, IPin** ppPin) override {
        if (!ppPin || !Id) return E_POINTER;
        if (wcscmp(Id, L"Capture") == 0) {
            *ppPin = m_pin;
            m_pin->AddRef();
            return S_OK;
        }
        *ppPin = nullptr;
        return VFW_E_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE QueryFilterInfo(FILTER_INFO* pInfo) override {
        if (!pInfo) return E_POINTER;
        wcsncpy_s(pInfo->achName, m_name.c_str(), _TRUNCATE);
        pInfo->pGraph = m_graph;
        if (m_graph) m_graph->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName) override {
        m_graph = pGraph;
        if (pName) m_name = pName;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryVendorInfo(LPWSTR*) override { return E_NOTIMPL; }
};

HRESULT STDMETHODCALLTYPE WiCamOutputPin::QueryPinInfo(PIN_INFO* pInfo) {
    if (!pInfo) return E_POINTER;
    pInfo->pFilter = m_filter;
    if (m_filter) m_filter->AddRef();
    pInfo->dir = PINDIR_OUTPUT;
    wcsncpy_s(pInfo->achName, L"Capture", _TRUNCATE);
    return S_OK;
}

class WiCamClassFactory : public IClassFactory {
    std::atomic<long> m_ref{ 1 };
public:
    WiCamClassFactory() { g_dllRefCount++; }
    ~WiCamClassFactory() { g_dllRefCount--; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        long r = --m_ref;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        auto* filter = new WiCamFilter();
        HRESULT hr = filter->QueryInterface(riid, ppv);
        filter->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) g_dllRefCount++;
        else g_dllRefCount--;
        return S_OK;
    }
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hModule = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (rclsid != CLSID_WiCamVirtualCamera) return CLASS_E_CLASSNOTAVAILABLE;
    auto* factory = new WiCamClassFactory();
    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllCanUnloadNow() {
    return (g_dllRefCount.load() == 0) ? S_OK : S_FALSE;
}

STDAPI DllRegisterServer() {
    wchar_t modulePath[MAX_PATH]{};
    if (!GetModuleFileNameW(g_hModule, modulePath, MAX_PATH)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    // 1. Register COM CLSID
    wchar_t clsidStr[64]{};
    StringFromGUID2(CLSID_WiCamVirtualCamera, clsidStr, 64);

    std::wstring clsidKey = std::wstring(L"CLSID\\") + clsidStr;
    std::wstring inprocKey = clsidKey + L"\\InprocServer32";

    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CLASSES_ROOT, clsidKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS)
        return E_FAIL;
    RegSetValueExW(hKey, nullptr, 0, REG_SZ, (const BYTE*)WICAM_FRIENDLY_NAME,
        (DWORD)((wcslen(WICAM_FRIENDLY_NAME) + 1) * sizeof(wchar_t)));
    RegCloseKey(hKey);

    if (RegCreateKeyExW(HKEY_CLASSES_ROOT, inprocKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS)
        return E_FAIL;
    RegSetValueExW(hKey, nullptr, 0, REG_SZ, (const BYTE*)modulePath,
        (DWORD)((wcslen(modulePath) + 1) * sizeof(wchar_t)));
    const wchar_t* threading = L"Both";
    RegSetValueExW(hKey, L"ThreadingModel", 0, REG_SZ, (const BYTE*)threading,
        (DWORD)((wcslen(threading) + 1) * sizeof(wchar_t)));
    RegCloseKey(hKey);

    // 2. Register into DirectShow Video Input Device Category
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool needUninit = SUCCEEDED(hr);

    IFilterMapper2* mapper = nullptr;
    hr = CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER, IID_IFilterMapper2, (void**)&mapper);
    if (SUCCEEDED(hr) && mapper) {
        REGPINTYPES pinTypes[2]{};
        pinTypes[0].clsMajorType = &MEDIATYPE_Video;
        pinTypes[0].clsMinorType = &MEDIASUBTYPE_YUY2;
        pinTypes[1].clsMajorType = &MEDIATYPE_Video;
        pinTypes[1].clsMinorType = &MEDIASUBTYPE_RGB24;

        REGFILTERPINS2 rfPin{};
        rfPin.dwFlags = REG_PINFLAG_B_OUTPUT;
        rfPin.cInstances = 1;
        rfPin.nMediaTypes = 2;
        rfPin.lpMediaType = pinTypes;
        rfPin.clsPinCategory = &PIN_CATEGORY_CAPTURE;

        REGFILTER2 rf2{};
        rf2.dwVersion = 2;
        rf2.dwMerit = MERIT_DO_NOT_USE;
        rf2.cPins2 = 1;
        rf2.rgPins2 = &rfPin;

        hr = mapper->RegisterFilter(
            CLSID_WiCamVirtualCamera,
            WICAM_FRIENDLY_NAME,
            nullptr,
            &CLSID_VideoInputDeviceCategory,
            WICAM_FRIENDLY_NAME,
            &rf2
        );
        mapper->Release();
    }

    if (needUninit) CoUninitialize();
    return hr;
}

STDAPI DllUnregisterServer() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool needUninit = SUCCEEDED(hr);

    IFilterMapper2* mapper = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER, IID_IFilterMapper2, (void**)&mapper)) && mapper) {
        mapper->UnregisterFilter(&CLSID_VideoInputDeviceCategory, WICAM_FRIENDLY_NAME, CLSID_WiCamVirtualCamera);
        mapper->Release();
    }

    if (needUninit) CoUninitialize();

    wchar_t clsidStr[64]{};
    StringFromGUID2(CLSID_WiCamVirtualCamera, clsidStr, 64);
    std::wstring clsidKey = std::wstring(L"CLSID\\") + clsidStr;
    RegDeleteTreeW(HKEY_CLASSES_ROOT, clsidKey.c_str());
    return S_OK;
}
