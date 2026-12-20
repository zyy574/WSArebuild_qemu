// Copyright 2026 P0 project. Windows Media Foundation H.264 decoder backend.
// Implements a minimal synchronous wrapper around Microsoft's H.264 decoder MFT.

#include "MediaMfH264Decoder.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace android {
namespace emulation {

namespace {

std::mutex& logMutex() {
    static std::mutex m;
    return m;
}

FILE* mediaLogFile() {
    static FILE* f = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        const char* p = getenv("P0_MEDIA_LOG");
        static char path[1024];
        if (!p || !*p) {
            const char* d = getenv("WSAREBUILD_LOG_DIR");
            snprintf(path, sizeof(path), "%s/p0-media-host.txt", (d && *d) ? d : "log");
            p = path;
        }
        f = fopen(p, "w");
    }
    return f;
}

}  // namespace

void p0MediaLogLine(const char* line) {
    std::lock_guard<std::mutex> lock(logMutex());
    FILE* f = mediaLogFile();
    if (f) {
        fprintf(f, "[p0-media] %s", line);
        fflush(f);
    }
    const char* diag = getenv("P0_MEDIA_DIAG");
    if (diag && *diag && strcmp(diag, "0") != 0) {
        fprintf(stderr, "[p0-media] %s", line);
        fflush(stderr);
    }
}

namespace {

void MLOG(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    p0MediaLogLine(buf);
}

void ensureMediaFoundation() {
    static std::once_flag flag;
    std::call_once(flag, []() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
            MLOG("CoInitializeEx failed: 0x%08lX\n", (unsigned long)hr);
        }
        hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        MLOG("MFStartup hr=0x%08lX\n", (unsigned long)hr);
    });
}

const char* fourccName(const GUID& g) {
    // Most MF video subtypes encode a FourCC in Data1 little-endian.
    static thread_local char out[16];
    out[0] = (char)(g.Data1 & 0xFF);
    out[1] = (char)((g.Data1 >> 8) & 0xFF);
    out[2] = (char)((g.Data1 >> 16) & 0xFF);
    out[3] = (char)((g.Data1 >> 24) & 0xFF);
    out[4] = 0;
    for (int i = 0; i < 4; ++i) {
        if (out[i] < 0x20 || out[i] > 0x7E) return "GUID";
    }
    return out;
}

bool isPlanar420(const GUID& g) {
    return IsEqualGUID(g, MFVideoFormat_I420) || IsEqualGUID(g, MFVideoFormat_IYUV) ||
           IsEqualGUID(g, MFVideoFormat_YV12);
}

bool isSupportedOutput(const GUID& g) {
    return IsEqualGUID(g, MFVideoFormat_NV12) || isPlanar420(g);
}

uint32_t readAttrU32(IMFAttributes* attrs, REFGUID key, uint32_t fallback) {
    UINT32 v = 0;
    if (attrs && SUCCEEDED(attrs->GetUINT32(key, &v))) return (uint32_t)v;
    return fallback;
}

}  // namespace

MfH264Decoder::MfH264Decoder() { ensureMediaFoundation(); }

MfH264Decoder::~MfH264Decoder() { destroy(); }

void MfH264Decoder::releaseTransform() {
    if (mTransform) {
        if (mD3DManager || mHardwareDecode) {
            HRESULT hr = mTransform->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
            MLOG("detach D3D manager hr=0x%08lX\n", (unsigned long)hr);
        }
        mTransform->Release();
        mTransform = nullptr;
    }
    mOutStreamInfo = {};
    mOutputSubtype = {};
    mOutputWidth = 0;
    mOutputHeight = 0;
    mDefaultStride = 0;
    mHardwareDecode = false;
}

void MfH264Decoder::releaseD3D() {
    if (mStagingTexture) {
        mStagingTexture->Release();
        mStagingTexture = nullptr;
    }
    mStagingFormat = DXGI_FORMAT_UNKNOWN;
    mStagingWidth = 0;
    mStagingHeight = 0;
    if (mD3DManager) {
        mD3DManager->Release();
        mD3DManager = nullptr;
    }
    if (mD3DContext) {
        mD3DContext->Release();
        mD3DContext = nullptr;
    }
    if (mD3DDevice) {
        mD3DDevice->Release();
        mD3DDevice = nullptr;
    }
    mD3DResetToken = 0;
    mD3DRequested = false;
}

bool MfH264Decoder::initD3D() {
    const char* env = getenv("P0_MEDIA_HWDEC");
    if (env && strcmp(env, "0") == 0) {
        MLOG("D3D11 hardware decode disabled by P0_MEDIA_HWDEC=0\n");
        return false;
    }
    if (!mTransform) return false;

    UINT32 d3dAware = 0;
    IMFAttributes* attrs = nullptr;
    if (SUCCEEDED(mTransform->GetAttributes(&attrs)) && attrs) {
        attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3dAware);
        attrs->Release();
    }
    if (!d3dAware) {
        MLOG("decoder MFT is not MF_SA_D3D11_AWARE; keeping software decode\n");
        return false;
    }

    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT |
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &mD3DDevice, nullptr,
                                   &mD3DContext);
    if (FAILED(hr) || !mD3DDevice || !mD3DContext) {
        MLOG("D3D11CreateDevice(hardware) failed: 0x%08lX\n", (unsigned long)hr);
        releaseD3D();
        return false;
    }
    ID3D10Multithread* mt = nullptr;
    if (SUCCEEDED(mD3DContext->QueryInterface(__uuidof(ID3D10Multithread), (void**)&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }
    IDXGIDevice* dxgiDev = nullptr;
    if (SUCCEEDED(mD3DDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) && dxgiDev) {
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter) {
            DXGI_ADAPTER_DESC desc = {};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                MLOG("D3D11 adapter: %ls (vendor=0x%04X device=0x%04X)\n", desc.Description,
                     (unsigned)desc.VendorId, (unsigned)desc.DeviceId);
            }
            adapter->Release();
        }
        dxgiDev->Release();
    }
    hr = MFCreateDXGIDeviceManager(&mD3DResetToken, &mD3DManager);
    if (FAILED(hr) || !mD3DManager) {
        MLOG("MFCreateDXGIDeviceManager failed: 0x%08lX\n", (unsigned long)hr);
        releaseD3D();
        return false;
    }
    hr = mD3DManager->ResetDevice(mD3DDevice, mD3DResetToken);
    if (FAILED(hr)) {
        MLOG("IMFDXGIDeviceManager::ResetDevice failed: 0x%08lX\n", (unsigned long)hr);
        releaseD3D();
        return false;
    }
    mD3DRequested = true;
    MLOG("D3D11 hardware decode device ready\n");
    return true;
}

void MfH264Decoder::destroy() {
    if (mTransform) {
        mTransform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mTransform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        releaseTransform();
    }
    releaseD3D();
    mFrames.clear();
}

bool MfH264Decoder::createTransform() {
    static const GUID kClsidVpx = {0xE3AAF548, 0xC9A4, 0x4C6E,
                                   {0x23, 0x4D, 0x5A, 0xDA, 0x37, 0x4B, 0x00, 0x00}};
    const char* cname = "H264";
    HRESULT hr = E_FAIL;
    if (mCodec == MfCodecType::HEVC) {
        cname = "HEVC";
        // Microsoft's HEVC decoder is a Store extension with no registered CLSID;
        // it must be discovered and activated through MFTEnumEx.
        MFT_REGISTER_TYPE_INFO ti = {MFMediaType_Video, MFVideoFormat_HEVC};
        IMFActivate** acts = nullptr;
        UINT32 count = 0;
        hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_ALL, &ti, nullptr, &acts,
                       &count);
        if (SUCCEEDED(hr) && acts && count > 0) {
            for (UINT32 i = 0; i < count && !mTransform; ++i) {
                WCHAR* friendly = nullptr;
                UINT32 flen = 0;
                if (SUCCEEDED(acts[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendly,
                                                          &flen)) &&
                    friendly) {
                    MLOG("HEVC candidate[%u]: %ls\n", (unsigned)i, friendly);
                    CoTaskMemFree(friendly);
                }
                acts[i]->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                acts[i]->SetUINT32(MF_LOW_LATENCY, TRUE);
                hr = acts[i]->ActivateObject(__uuidof(IMFTransform), (void**)&mTransform);
                if (FAILED(hr) || !mTransform) {
                    MLOG("activate HEVC candidate[%u] failed: 0x%08lX\n", (unsigned)i,
                         (unsigned long)hr);
                    mTransform = nullptr;
                }
            }
            for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
            CoTaskMemFree(acts);
        }
        if (!mTransform) {
            MLOG("no activatable HEVC decoder MFT (enum hr=0x%08lX count=%u)\n", (unsigned long)hr,
                 (unsigned)count);
            mLastError = FAILED(hr) ? (int)hr : (int)E_FAIL;
            return false;
        }
        IMFAttributes* attrs = nullptr;
        if (SUCCEEDED(mTransform->GetAttributes(&attrs)) && attrs) {
            UINT32 isAsync = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync)) && isAsync) {
                attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            }
            HRESULT lhr = attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            UINT32 llv = 0;
            attrs->GetUINT32(MF_LOW_LATENCY, &llv);
            MLOG("HEVC MF_LOW_LATENCY set hr=0x%08lX val=%u\n", (unsigned long)lhr,
                 (unsigned)llv);
            attrs->Release();
        }
        MLOG("created Microsoft HEVC decoder MFT via MFTEnumEx\n");
        return true;
    }
    const GUID* clsid = &CLSID_MSH264DecoderMFT;
    if (mCodec == MfCodecType::VP8 || mCodec == MfCodecType::VP9) {
        clsid = &kClsidVpx;
        cname = (mCodec == MfCodecType::VP8) ? "VP8" : "VP9";
    }
    hr = CoCreateInstance(*clsid, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IMFTransform),
                          (void**)&mTransform);
    if (FAILED(hr) || !mTransform) {
        MLOG("CoCreateInstance(%s decoder MFT) failed: 0x%08lX\n", cname, (unsigned long)hr);
        mLastError = (int)hr;
        return false;
    }
    IMFAttributes* attrs = nullptr;
    if (SUCCEEDED(mTransform->GetAttributes(&attrs)) && attrs) {
        UINT32 isAsync = 0;
        if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync)) && isAsync) {
            MLOG("MFT is async; unlocking\n");
            attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        }
        attrs->Release();
    }
    IMFAttributes* llattrs = nullptr;
    if (SUCCEEDED(mTransform->GetAttributes(&llattrs)) && llattrs) {
        HRESULT lhr = llattrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        UINT32 llv = 0;
        llattrs->GetUINT32(MF_LOW_LATENCY, &llv);
        MLOG("MF_LOW_LATENCY set hr=0x%08lX val=%u\n", (unsigned long)lhr, (unsigned)llv);
        llattrs->Release();
    }
    MLOG("created Microsoft %s decoder MFT\n", cname);
    return true;
}

bool MfH264Decoder::selectOutputType() {
    IMFMediaType* chosen = nullptr;
    GUID chosenSub = {};
    int chosenScore = -1;
    int chosenW = 0;
    int chosenH = 0;
    int prefW = mOutputWidth;
    int prefH = mOutputHeight;

    for (DWORD i = 0; i < 64; ++i) {
        IMFMediaType* mt = nullptr;
        HRESULT hr = mTransform->GetOutputAvailableType(0, i, &mt);
        if (FAILED(hr) || !mt) break;
        GUID sub = {};
        mt->GetGUID(MF_MT_SUBTYPE, &sub);
        UINT32 w = 0, h = 0;
        MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &w, &h);
        MLOG("output type[%u] %s %ux%u\n", (unsigned)i, fourccName(sub), (unsigned)w, (unsigned)h);
        if (isSupportedOutput(sub)) {
            int score = 1;
            if (IsEqualGUID(sub, MFVideoFormat_NV12)) score = 100;
            else if (IsEqualGUID(sub, MFVideoFormat_I420) || IsEqualGUID(sub, MFVideoFormat_IYUV)) score = 80;
            else if (IsEqualGUID(sub, MFVideoFormat_YV12)) score = 60;
            if (prefW > 0 && prefH > 0 && (int)w == prefW && (int)h == prefH) score += 50;
            if (score > chosenScore) {
                if (chosen) chosen->Release();
                chosen = mt;
                chosenSub = sub;
                chosenScore = score;
                chosenW = (int)w;
                chosenH = (int)h;
                mt = nullptr;  // ownership transferred to chosen
            }
        }
        if (mt) mt->Release();
    }

    if (!chosen) {
        MLOG("no supported output media type (NV12/I420/YV12) available\n");
        mLastError = E_FAIL;
        return false;
    }
    HRESULT hr = mTransform->SetOutputType(0, chosen, 0);
    if (FAILED(hr)) {
        MLOG("SetOutputType(%s %dx%d) failed: 0x%08lX\n", fourccName(chosenSub), chosenW, chosenH,
             (unsigned long)hr);
        chosen->Release();
        mLastError = (int)hr;
        return false;
    }
    mOutputSubtype = chosenSub;
    mDefaultStride = 0;
    UINT32 stride = 0;
    if (SUCCEEDED(chosen->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride))) {
        mDefaultStride = (int32_t)stride;
    }
    mColorPrimaries = readAttrU32(chosen, MF_MT_VIDEO_PRIMARIES, 2);
    uint32_t nominalRange = readAttrU32(chosen, MF_MT_VIDEO_NOMINAL_RANGE, 2);
    mColorRange = (nominalRange == 1) ? 1 : (nominalRange == 2 ? 2 : 2);
    mColorTransfer = readAttrU32(chosen, MF_MT_TRANSFER_FUNCTION, 2);
    mColorSpace = readAttrU32(chosen, MF_MT_YUV_MATRIX, 2);

    IMFMediaType* current = nullptr;
    if (SUCCEEDED(mTransform->GetOutputCurrentType(0, &current)) && current) {
        UINT32 w = 0, h = 0;
        if (SUCCEEDED(MFGetAttributeSize(current, MF_MT_FRAME_SIZE, &w, &h)) && w && h) {
            mOutputWidth = (int)w;
            mOutputHeight = (int)h;
        }
        UINT32 curStride = 0;
        if (SUCCEEDED(current->GetUINT32(MF_MT_DEFAULT_STRIDE, &curStride))) {
            mDefaultStride = (int32_t)curStride;
        }
        current->Release();
    }
    if (mOutputWidth <= 0) mOutputWidth = chosenW;
    if (mOutputHeight <= 0) mOutputHeight = chosenH;
    mCodedWidth = mOutputWidth;
    mCodedHeight = mOutputHeight;
    mVisibleWidth = mCodedWidth;
    mVisibleHeight = mCodedHeight;
    // Prefer decoder-provided aperture/crop rectangle when present.
    MFVideoArea area = {};
    UINT32 areaSize = 0;
    if (SUCCEEDED(chosen->GetBlobSize(MF_MT_MINIMUM_DISPLAY_APERTURE, &areaSize)) &&
        areaSize >= sizeof(MFVideoArea)) {
        if (SUCCEEDED(chosen->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&area, sizeof(area), &areaSize))) {
            MLOG("aperture offset=(%d/%d,%d/%d) %ux%u\n", (int)area.OffsetX.value, (int)area.OffsetX.fract,
                 (int)area.OffsetY.value, (int)area.OffsetY.fract, (unsigned)area.Area.cx,
                 (unsigned)area.Area.cy);
            if ((int)area.Area.cx > 0 && (int)area.Area.cy > 0 &&
                (int)area.Area.cx <= mCodedWidth && (int)area.Area.cy <= mCodedHeight) {
                mVisibleWidth = (int)area.Area.cx;
                mVisibleHeight = (int)area.Area.cy;
            }
        }
    }
    if (mPrefWidth > 0 && mPrefHeight > 0 && mPrefWidth <= mCodedWidth && mPrefHeight <= mCodedHeight &&
        (mPrefWidth != mCodedWidth || mPrefHeight != mCodedHeight)) {
        // Guest-requested output size is the authoritative visible frame size.
        mVisibleWidth = mPrefWidth;
        mVisibleHeight = mPrefHeight;
    }
    mVisibleWidth &= ~1;
    mVisibleHeight &= ~1;
    if (mVisibleWidth <= 0) mVisibleWidth = mCodedWidth;
    if (mVisibleHeight <= 0) mVisibleHeight = mCodedHeight;
    MLOG("selected output %s coded=%dx%d visible=%dx%d defaultStride=%d\n",
         fourccName(mOutputSubtype), mCodedWidth, mCodedHeight, mVisibleWidth, mVisibleHeight,
         mDefaultStride);

    hr = mTransform->GetOutputStreamInfo(0, &mOutStreamInfo);
    if (FAILED(hr)) {
        MLOG("GetOutputStreamInfo failed: 0x%08lX\n", (unsigned long)hr);
        chosen->Release();
        mLastError = (int)hr;
        return false;
    }
    MLOG("output stream info cbSize=%u flags=0x%08lX\n", (unsigned)mOutStreamInfo.cbSize,
         (unsigned long)mOutStreamInfo.dwFlags);
    chosen->Release();
    return true;
}

bool MfH264Decoder::configureTypes(uint32_t inputW, uint32_t inputH, uint32_t prefW, uint32_t prefH) {
    GUID subtype = MFVideoFormat_H264;
    const char* cname = "H264";
    if (mCodec == MfCodecType::HEVC) {
        subtype = MFVideoFormat_HEVC;
        cname = "HEVC";
    } else if (mCodec == MfCodecType::VP8) {
        subtype = MFVideoFormat_VP80;
        cname = "VP8";
    } else if (mCodec == MfCodecType::VP9) {
        subtype = MFVideoFormat_VP90;
        cname = "VP9";
    }
    IMFMediaType* in = nullptr;
    HRESULT hr = MFCreateMediaType(&in);
    if (FAILED(hr) || !in) {
        MLOG("MFCreateMediaType(in) failed: 0x%08lX\n", (unsigned long)hr);
        return false;
    }
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE, subtype);
    if (inputW > 0 && inputH > 0) {
        MFSetAttributeSize(in, MF_MT_FRAME_SIZE, inputW, inputH);
        MFSetAttributeSize(in, MF_MT_FRAME_RATE, 30, 1);
    }
    MFSetAttributeRatio(in, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    hr = mTransform->SetInputType(0, in, 0);
    if (FAILED(hr) && inputW > 0 && inputH > 0) {
        MLOG("SetInputType(%s with %ux%u) failed: 0x%08lX; retry minimal\n", cname,
             (unsigned)inputW, (unsigned)inputH, (unsigned long)hr);
        IMFMediaType* in2 = nullptr;
        if (SUCCEEDED(MFCreateMediaType(&in2)) && in2) {
            in2->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in2->SetGUID(MF_MT_SUBTYPE, subtype);
            hr = mTransform->SetInputType(0, in2, 0);
            in2->Release();
        }
    }
    if (FAILED(hr) && mCodec == MfCodecType::HEVC) {
        MLOG("SetInputType(HEVC) failed: 0x%08lX; retry HEVC_ES\n", (unsigned long)hr);
        IMFMediaType* in3 = nullptr;
        if (SUCCEEDED(MFCreateMediaType(&in3)) && in3) {
            in3->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in3->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_HEVC_ES);
            hr = mTransform->SetInputType(0, in3, 0);
            in3->Release();
        }
    }
    in->Release();
    if (FAILED(hr)) {
        MLOG("SetInputType(%s) failed: 0x%08lX\n", cname, (unsigned long)hr);
        mLastError = (int)hr;
        return false;
    }
    MLOG("input type set %s (hint %ux%u, preferred out %ux%u)\n", cname, (unsigned)inputW,
         (unsigned)inputH, (unsigned)prefW, (unsigned)prefH);
    mPrefWidth = (int)prefW;
    mPrefHeight = (int)prefH;
    mOutputWidth = (int)prefW;
    mOutputHeight = (int)prefH;
    if (prefW > 0 && prefH > 0) {
        if (!selectOutputType()) return false;
    } else {
        // VP8/VP9 guest protocol does not carry dimensions at InitContext; output type is
        // negotiated lazily when the first frame produces MF_E_TRANSFORM_STREAM_CHANGE.
        MLOG("deferring output type selection until first decoded frame\n");
    }

    mTransform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mTransform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

bool MfH264Decoder::init(uint32_t inputW, uint32_t inputH, uint32_t outW, uint32_t outH,
                         MfCodecType codec) {
    destroy();
    mCodec = codec;
    mLastError = 0;
    mFrames.clear();
    if (!createTransform()) return false;
    // Microsoft's VP8 MFT has no D3D11 video decoder profile (no videodecode GPU engine,
    // CPU decode into a DXGI texture); keep it on the software MF path so hardware=0 is honest.
    if (mCodec != MfCodecType::VP8 && initD3D()) {
        HRESULT dhr = mTransform->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                 (ULONG_PTR)mD3DManager);
        MLOG("attach D3D manager before input hr=0x%08lX\n", (unsigned long)dhr);
        if (SUCCEEDED(dhr)) {
            mHardwareDecode = true;
        } else {
            releaseD3D();
        }
    }
    if (mCodec == MfCodecType::VP8) {
        MLOG("VP8 has no MF D3D11 hardware decode profile; using software MF decoder\n");
    }
    if (configureTypes(inputW, inputH, outW, outH)) {
        MLOG("decoder initialized: codec=%d in=%ux%u prefOut=%ux%u actual=%dx%d hardware=%d\n",
             (int)mCodec, (unsigned)inputW, (unsigned)inputH, (unsigned)outW, (unsigned)outH,
             mOutputWidth, mOutputHeight, mHardwareDecode ? 1 : 0);
        return true;
    }
    if (mHardwareDecode || mD3DManager) {
        MLOG("hardware decode init failed; retrying with software MF path\n");
        releaseTransform();
        releaseD3D();
        if (!createTransform()) return false;
        if (!configureTypes(inputW, inputH, outW, outH)) {
            releaseTransform();
            return false;
        }
        MLOG("decoder initialized (software fallback): codec=%d actual=%dx%d\n", (int)mCodec,
             mOutputWidth, mOutputHeight);
        return true;
    }
    releaseTransform();
    return false;
}

bool MfH264Decoder::reset(uint32_t inputW, uint32_t inputH, uint32_t outW, uint32_t outH,
                          MfCodecType codec) {
    return init(inputW, inputH, outW, outH, codec);
}

bool MfH264Decoder::decode(const uint8_t* data, size_t size, uint64_t pts) {
    if (!mTransform) {
        mLastError = E_FAIL;
        return false;
    }
    if (!data || size == 0) {
        mLastError = 0;
        return true;
    }
    mLastInputPts = pts;
    IMFMediaBuffer* buffer = nullptr;
    HRESULT hr = MFCreateMemoryBuffer((DWORD)size, &buffer);
    if (FAILED(hr) || !buffer) {
        MLOG("MFCreateMemoryBuffer(%zu) failed: 0x%08lX\n", size, (unsigned long)hr);
        mLastError = (int)hr;
        return false;
    }
    BYTE* dst = nullptr;
    hr = buffer->Lock(&dst, nullptr, nullptr);
    if (SUCCEEDED(hr) && dst) {
        memcpy(dst, data, size);
        buffer->Unlock();
        buffer->SetCurrentLength((DWORD)size);
    } else {
        MLOG("IMFMediaBuffer::Lock failed: 0x%08lX\n", (unsigned long)hr);
    }
    IMFSample* sample = nullptr;
    hr = MFCreateSample(&sample);
    if (FAILED(hr) || !sample) {
        MLOG("MFCreateSample failed: 0x%08lX\n", (unsigned long)hr);
        buffer->Release();
        mLastError = (int)hr;
        return false;
    }
    sample->AddBuffer(buffer);
    buffer->Release();
    sample->SetSampleTime((LONGLONG)pts * 10);  // guest PTS is microseconds; MF uses 100ns units
    sample->SetSampleDuration(333333);

    hr = E_FAIL;
    for (int attempt = 0; attempt < 2; ++attempt) {
        hr = mTransform->ProcessInput(0, sample, 0);
        if (hr != MF_E_NOTACCEPTING) break;
        drainOutputs();
    }
    sample->Release();
    if (FAILED(hr)) {
        MLOG("ProcessInput failed: 0x%08lX size=%zu pts=%llu\n", (unsigned long)hr, size,
             (unsigned long long)pts);
        mLastError = (int)hr;
    }
    drainOutputs();
    return SUCCEEDED(hr);
}

void MfH264Decoder::drainOutputs() {
    if (!mTransform) return;
    for (int guard = 0; guard < 64; ++guard) {
        MFT_OUTPUT_DATA_BUFFER out = {};
        out.dwStreamID = 0;
        IMFSample* ownSample = nullptr;
        const bool provides = (mOutStreamInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
        if (!provides) {
            size_t need = (size_t)mOutStreamInfo.cbSize;
            size_t fallback = (size_t)mOutputWidth * (size_t)(mOutputHeight > 0 ? mOutputHeight : 720) * 3 / 2;
            if (need < fallback + 4096) need = fallback + 4096;
            if (need < 1024 * 1024) need = 1024 * 1024;
            IMFMediaBuffer* obuf = nullptr;
            HRESULT hr = MFCreateMemoryBuffer((DWORD)need, &obuf);
            if (FAILED(hr) || !obuf) {
                MLOG("MFCreateMemoryBuffer(out %zu) failed: 0x%08lX\n", need, (unsigned long)hr);
                break;
            }
            if (FAILED(MFCreateSample(&ownSample)) || !ownSample) {
                obuf->Release();
                break;
            }
            ownSample->AddBuffer(obuf);
            obuf->Release();
            out.pSample = ownSample;
        }
        DWORD status = 0;
        HRESULT hr = mTransform->ProcessOutput(0, 1, &out, &status);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (ownSample) ownSample->Release();
            break;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            MLOG("MF_E_TRANSFORM_STREAM_CHANGE\n");
            if (ownSample) ownSample->Release();
            if (out.pEvents) out.pEvents->Release();
            if (!selectOutputType()) break;
            continue;
        }
        if (FAILED(hr)) {
            MLOG("ProcessOutput failed: 0x%08lX status=0x%08lX\n", (unsigned long)hr,
                 (unsigned long)status);
            if (ownSample) ownSample->Release();
            if (out.pEvents) out.pEvents->Release();
            mLastError = (int)hr;
            break;
        }
        IMFSample* result = out.pSample;
        if (result) {
            extractFrame(result);
            result->Release();
        } else if (ownSample) {
            ownSample->Release();
        }
        if (out.pEvents) out.pEvents->Release();
    }
}

bool MfH264Decoder::extractD3DFrame(IMFSample* sample, IMFMediaBuffer* buffer,
                                    const uint64_t defaultPts) {
    if (!mD3DDevice || !mD3DContext) {
        MLOG("DXGI output sample but D3D11 device is missing\n");
        return false;
    }
    IMFDXGIBuffer* dxgiBuf = nullptr;
    HRESULT hr = buffer->QueryInterface(__uuidof(IMFDXGIBuffer), (void**)&dxgiBuf);
    if (FAILED(hr) || !dxgiBuf) {
        MLOG("QueryInterface(IMFDXGIBuffer) failed: 0x%08lX\n", (unsigned long)hr);
        return false;
    }
    ID3D11Texture2D* tex = nullptr;
    hr = dxgiBuf->GetResource(__uuidof(ID3D11Texture2D), (void**)&tex);
    UINT subresource = 0;
    dxgiBuf->GetSubresourceIndex(&subresource);
    dxgiBuf->Release();
    if (FAILED(hr) || !tex) {
        MLOG("IMFDXGIBuffer::GetResource failed: 0x%08lX\n", (unsigned long)hr);
        return false;
    }
    D3D11_TEXTURE2D_DESC td = {};
    tex->GetDesc(&td);
    if (td.Format != DXGI_FORMAT_NV12) {
        MLOG("unsupported DXGI decoder output format=%u (%ux%u array=%u)\n",
             (unsigned)td.Format, (unsigned)td.Width, (unsigned)td.Height, (unsigned)td.ArraySize);
        tex->Release();
        return false;
    }
    const int codedW = (int)td.Width;
    const int codedH = (int)td.Height;
    const int width = mVisibleWidth > 0 ? mVisibleWidth : codedW;
    const int height = mVisibleHeight > 0 ? mVisibleHeight : codedH;
    if (width <= 0 || height <= 0 || codedW < width || codedH < height || (width & 1) ||
        (height & 1)) {
        MLOG("invalid DXGI output size visible=%dx%d coded=%dx%d\n", width, height, codedW,
             codedH);
        tex->Release();
        return false;
    }

    if (!mStagingTexture || mStagingWidth != codedW || mStagingHeight != codedH ||
        mStagingFormat != td.Format) {
        if (mStagingTexture) {
            mStagingTexture->Release();
            mStagingTexture = nullptr;
        }
        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        hr = mD3DDevice->CreateTexture2D(&sd, nullptr, &mStagingTexture);
        if (FAILED(hr) || !mStagingTexture) {
            MLOG("CreateTexture2D(staging %dx%d) failed: 0x%08lX\n", codedW, codedH,
                 (unsigned long)hr);
            tex->Release();
            return false;
        }
        mStagingWidth = codedW;
        mStagingHeight = codedH;
        mStagingFormat = td.Format;
    }
    mD3DContext->CopySubresourceRegion(mStagingTexture, 0, 0, 0, 0, tex, subresource, nullptr);
    tex->Release();

    D3D11_MAPPED_SUBRESOURCE map = {};
    hr = mD3DContext->Map(mStagingTexture, 0, D3D11_MAP_READ, 0, &map);
    if (FAILED(hr) || !map.pData) {
        MLOG("Map(staging NV12) failed: 0x%08lX\n", (unsigned long)hr);
        return false;
    }

    MfDecodedFrame frame;
    frame.width = width;
    frame.height = height;
    frame.data.resize((size_t)width * height * 3 / 2);
    frame.colorPrimaries = mColorPrimaries;
    frame.colorRange = mColorRange;
    frame.colorTransfer = mColorTransfer;
    frame.colorSpace = mColorSpace;
    LONGLONG sampleTime = 0;
    if (SUCCEEDED(sample->GetSampleTime(&sampleTime)) && sampleTime >= 0) {
        frame.pts = (uint64_t)(sampleTime / 10);
    } else {
        frame.pts = defaultPts;
    }

    const BYTE* base = (const BYTE*)map.pData;
    const int stride = (int)map.RowPitch;
    if (stride < width) {
        MLOG("invalid DXGI staging stride=%d width=%d\n", stride, width);
        mD3DContext->Unmap(mStagingTexture, 0);
        return false;
    }
    for (int y = 0; y < height; ++y) {
        memcpy(frame.data.data() + (size_t)y * width, base + (ptrdiff_t)y * stride, width);
    }
    const size_t ySize = (size_t)width * height;
    const size_t uvSize = (size_t)(width / 2) * (height / 2);
    uint8_t* dstU = frame.data.data() + ySize;
    uint8_t* dstV = dstU + uvSize;
    const BYTE* uvStart = base + (ptrdiff_t)codedH * stride;
    for (int y = 0; y < height / 2; ++y) {
        const BYTE* src = uvStart + (ptrdiff_t)y * stride;
        for (int x = 0; x < width / 2; ++x) {
            dstU[(size_t)y * (width / 2) + x] = src[2 * x];
            dstV[(size_t)y * (width / 2) + x] = src[2 * x + 1];
        }
    }
    mD3DContext->Unmap(mStagingTexture, 0);

    if (mFrames.size() >= 8) {
        MLOG("frame queue full, dropping oldest\n");
        mFrames.pop_front();
    }
    mFrames.push_back(std::move(frame));
    MLOG("decoded DXGI frame %dx%d coded=%dx%d sub=%u pts=%llu queue=%zu\n", width, height,
         codedW, codedH, subresource, (unsigned long long)mFrames.back().pts, mFrames.size());
    return true;
}

bool MfH264Decoder::extractFrame(IMFSample* sample) {
    if (!sample) return false;
    IMFMediaBuffer* buffer = nullptr;
    HRESULT hr = sample->GetBufferByIndex(0, &buffer);
    if (FAILED(hr) || !buffer) {
        MLOG("GetBufferByIndex failed: 0x%08lX\n", (unsigned long)hr);
        return false;
    }
    const int codedW = mCodedWidth > 0 ? mCodedWidth : mOutputWidth;
    const int codedH = mCodedHeight > 0 ? mCodedHeight : mOutputHeight;
    const int width = mVisibleWidth > 0 ? mVisibleWidth : codedW;
    const int height = mVisibleHeight > 0 ? mVisibleHeight : codedH;
    if (width <= 0 || height <= 0 || codedW < width || codedH < height) {
        MLOG("invalid output size visible=%dx%d coded=%dx%d\n", width, height, codedW, codedH);
        buffer->Release();
        return false;
    }

    IMFDXGIBuffer* dxgiBuf = nullptr;
    if (SUCCEEDED(buffer->QueryInterface(__uuidof(IMFDXGIBuffer), (void**)&dxgiBuf)) &&
        dxgiBuf) {
        bool ok = extractD3DFrame(sample, buffer, mLastInputPts);
        dxgiBuf->Release();
        buffer->Release();
        return ok;
    }

    BYTE* base = nullptr;
    LONG pitch = 0;
    bool locked2d = false;
    bool locked1d = false;
    IMF2DBuffer* buffer2d = nullptr;
    if (SUCCEEDED(buffer->QueryInterface(__uuidof(IMF2DBuffer), (void**)&buffer2d)) && buffer2d) {
        if (SUCCEEDED(buffer2d->Lock2D(&base, &pitch))) {
            locked2d = true;
        }
    }
    if (!locked2d) {
        DWORD maxLen = 0;
        hr = buffer->Lock(&base, &maxLen, nullptr);
        if (FAILED(hr) || !base) {
            MLOG("IMFMediaBuffer::Lock failed: 0x%08lX\n", (unsigned long)hr);
            if (buffer2d) buffer2d->Release();
            buffer->Release();
            return false;
        }
        locked1d = true;
        pitch = mDefaultStride ? mDefaultStride : width;
    }
    if (pitch == 0) pitch = width;
    const bool negativePitch = pitch < 0;
    const int stride = negativePitch ? -(int)pitch : (int)pitch;
    if (stride < width) {
        MLOG("invalid stride %d for width %d\n", (int)pitch, width);
        if (locked2d) buffer2d->Unlock2D();
        if (locked1d) buffer->Unlock();
        if (buffer2d) buffer2d->Release();
        buffer->Release();
        return false;
    }

    MfDecodedFrame frame;
    frame.width = width;
    frame.height = height;
    frame.data.resize((size_t)width * height * 3 / 2);
    frame.colorPrimaries = mColorPrimaries;
    frame.colorRange = mColorRange;
    frame.colorTransfer = mColorTransfer;
    frame.colorSpace = mColorSpace;
    LONGLONG sampleTime = 0;
    if (SUCCEEDED(sample->GetSampleTime(&sampleTime)) && sampleTime >= 0) {
        frame.pts = (uint64_t)(sampleTime / 10);  // 100ns units back to guest microseconds
    } else {
        frame.pts = mLastInputPts;
    }

    auto rowPtr = [&](int y) -> const uint8_t* {
        int sy = negativePitch ? (codedH - 1 - y) : y;
        return base + (ptrdiff_t)sy * stride;
    };

    // Y plane (cropped to visible rect)
    for (int y = 0; y < height; ++y) {
        memcpy(frame.data.data() + (size_t)y * width, rowPtr(y), width);
    }
    const size_t ySize = (size_t)width * height;
    const size_t uvSize = (size_t)(width / 2) * (height / 2);
    uint8_t* dstU = frame.data.data() + ySize;
    uint8_t* dstV = dstU + uvSize;

    if (IsEqualGUID(mOutputSubtype, MFVideoFormat_NV12)) {
        // For NV12 the interleaved UV plane starts right after the coded Y plane.
        const uint8_t* uvStart = base + (ptrdiff_t)(negativePitch ? (codedH - 1) : codedH) * stride;
        int uvSign = negativePitch ? -1 : 1;
        for (int y = 0; y < height / 2; ++y) {
            const uint8_t* src = uvStart + (ptrdiff_t)(uvSign * y) * stride;
            for (int x = 0; x < width / 2; ++x) {
                dstU[(size_t)y * (width / 2) + x] = src[2 * x];
                dstV[(size_t)y * (width / 2) + x] = src[2 * x + 1];
            }
        }
    } else {
        // MF planar output: I420/IYUV = Y,U,V; YV12 = Y,V,U.
        const int cStride = stride / 2;
        const size_t cPlane = (size_t)cStride * (codedH / 2);
        const uint8_t* first = base + (ptrdiff_t)(negativePitch ? (codedH - 1) : codedH) * stride;
        const uint8_t* second = first + (ptrdiff_t)(negativePitch ? -1 : 1) * cPlane;
        int sign = negativePitch ? -1 : 1;
        const bool yv12 = IsEqualGUID(mOutputSubtype, MFVideoFormat_YV12);
        const uint8_t* srcU = yv12 ? second : first;
        const uint8_t* srcV = yv12 ? first : second;
        for (int y = 0; y < height / 2; ++y) {
            memcpy(dstU + (size_t)y * (width / 2), srcU + (ptrdiff_t)(sign * y) * cStride, width / 2);
            memcpy(dstV + (size_t)y * (width / 2), srcV + (ptrdiff_t)(sign * y) * cStride, width / 2);
        }
    }

    if (locked2d) buffer2d->Unlock2D();
    if (locked1d) buffer->Unlock();
    if (buffer2d) buffer2d->Release();
    buffer->Release();

    if (mFrames.size() >= 8) {
        MLOG("frame queue full, dropping oldest\n");
        mFrames.pop_front();
    }
    mFrames.push_back(std::move(frame));
    MLOG("decoded frame %dx%d pts=%llu queue=%zu\n", width, height, (unsigned long long)mFrames.back().pts,
         mFrames.size());
    return true;
}

bool MfH264Decoder::popFrame(MfDecodedFrame* out) {
    if (mFrames.empty()) return false;
    *out = std::move(mFrames.front());
    mFrames.pop_front();
    return true;
}

void MfH264Decoder::flush() {
    if (!mTransform) return;
    // Ask the MFT to drain buffered frames (single-frame clips or the tail of a
    // stream only become available after DRAIN), then reset for the next stream.
    mTransform->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    drainOutputs();
    mTransform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    mTransform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mTransform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    MLOG("flushed decoder queue=%zu\n", mFrames.size());
}

}  // namespace emulation
}  // namespace android
