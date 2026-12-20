// Copyright 2026 P0 project. Windows Media Foundation H.264 decoder backend.
// Internal to aemu-host-common; no third-party runtime dependency.

#pragma once

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <mferror.h>
#include <d3d11.h>
#include <dxgi.h>

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace android {
namespace emulation {

void p0MediaLogLine(const char* line);

enum class MfCodecType { H264, HEVC, VP8, VP9 };

struct MfDecodedFrame {
    std::vector<uint8_t> data;  // tight planar YUV420: Y then U then V
    int width = 0;
    int height = 0;
    uint64_t pts = 0;
    uint32_t colorPrimaries = 2;
    uint32_t colorRange = 2;
    uint32_t colorTransfer = 2;
    uint32_t colorSpace = 2;
};

class MfH264Decoder {
public:
    MfH264Decoder();
    ~MfH264Decoder();

    // inputW/inputH are hints from guest; outW/outH are preferred output size.
    bool init(uint32_t inputW, uint32_t inputH, uint32_t outW, uint32_t outH,
              MfCodecType codec = MfCodecType::H264);
    void destroy();
    bool reset(uint32_t inputW, uint32_t inputH, uint32_t outW, uint32_t outH,
               MfCodecType codec = MfCodecType::H264);

    bool decode(const uint8_t* data, size_t size, uint64_t pts);
    void flush();
    bool popFrame(MfDecodedFrame* out);
    int lastError() const { return mLastError; }
    bool isInitialized() const { return mTransform != nullptr; }
    size_t queuedFrames() const { return mFrames.size(); }

private:
    bool createTransform();
    bool initD3D();
    void releaseD3D();
    bool configureTypes(uint32_t inputW, uint32_t inputH, uint32_t prefW, uint32_t prefH);
    bool selectOutputType();
    void drainOutputs();
    bool extractFrame(IMFSample* sample);
    bool extractD3DFrame(IMFSample* sample, IMFMediaBuffer* buffer, const uint64_t pts);
    void releaseTransform();

    IMFTransform* mTransform = nullptr;
    MfCodecType mCodec = MfCodecType::H264;
    GUID mOutputSubtype = {};
    bool mD3DRequested = false;
    bool mHardwareDecode = false;
    ID3D11Device* mD3DDevice = nullptr;
    ID3D11DeviceContext* mD3DContext = nullptr;
    IMFDXGIDeviceManager* mD3DManager = nullptr;
    UINT mD3DResetToken = 0;
    ID3D11Texture2D* mStagingTexture = nullptr;
    DXGI_FORMAT mStagingFormat = DXGI_FORMAT_UNKNOWN;
    int mStagingWidth = 0;
    int mStagingHeight = 0;
    int mOutputWidth = 0;
    int mOutputHeight = 0;
    int mCodedWidth = 0;
    int mCodedHeight = 0;
    int mVisibleWidth = 0;
    int mVisibleHeight = 0;
    int mPrefWidth = 0;
    int mPrefHeight = 0;
    int mDefaultStride = 0;
    MFT_OUTPUT_STREAM_INFO mOutStreamInfo = {};
    uint32_t mColorPrimaries = 2;
    uint32_t mColorRange = 2;
    uint32_t mColorTransfer = 2;
    uint32_t mColorSpace = 2;
    uint64_t mLastInputPts = 0;
    int mLastError = 0;
    std::deque<MfDecodedFrame> mFrames;
};

}  // namespace emulation
}  // namespace android