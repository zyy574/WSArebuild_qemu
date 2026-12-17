// Copyright 2026 P0 project. Host HEVC decoder using Windows Media Foundation.

#include "host-common/MediaHevcDecoder.h"
#include "host-common/HevcPingInfoParser.h"
#include "host-common/GoldfishMediaDefs.h"
#include "MediaMfH264Decoder.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace android {
namespace emulation {

// Implemented in QEMU p0_gfx_host.cpp (bridges to gfxstream virtio-gpu ops).
extern "C" int p0_media_update_color_buffer(uint32_t handle, int x, int y, int width, int height,
                                            const void* pixels, int order);

namespace {

void WLOG(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    p0MediaLogLine(buf);
}

int envOrder(const char* name, int defaultOrder) {
    const char* v = getenv(name);
    if (!v || !*v) return defaultOrder;
    if (!_stricmp(v, "yv12")) return 1;
    if (!_stricmp(v, "nv12")) return 2;
    if (!_stricmp(v, "i420") || !_stricmp(v, "yuv420p") || !_stricmp(v, "yv21")) return 0;
    return defaultOrder;
}

const char* orderName(int o) {
    if (o == 1) return "yv12(Y,V,U)";
    if (o == 2) return "nv12(UV interleaved)";
    return "yv21(Y,U,V)";
}

std::vector<uint8_t> makeHostColorBufferData(const MfDecodedFrame& f, int order) {
    const int w = f.width;
    const int h = f.height;
    const size_t ySize = (size_t)w * h;
    const size_t cSize = (size_t)(w / 2) * (h / 2);
    const uint8_t* srcY = f.data.data();
    const uint8_t* srcU = f.data.data() + ySize;
    const uint8_t* srcV = srcU + cSize;

    if (order == 2) {
        std::vector<uint8_t> out(ySize + cSize * 2, 0);
        memcpy(out.data(), srcY, ySize);
        uint8_t* uv = out.data() + ySize;
        for (size_t i = 0; i < cSize; ++i) {
            uv[2 * i] = srcU[i];
            uv[2 * i + 1] = srcV[i];
        }
        return out;
    }

    // gfxstream YUVConverter layout:
    //  - YV21 (guest flexible YUV_420_888 -> default): tight strides (yStride=w, cStride=w/2)
    //  - YV12: luma stride aligned to 16 pixels (goldfish gralloc), chroma stride aligned to 16 bytes
    const int yStride = (order == 1) ? ((w + 15) & ~15) : w;
    const int cStride = (order == 1) ? (((yStride / 2) + 15) & ~15) : (w / 2);
    const size_t outYSize = (size_t)yStride * h;
    const size_t outCSize = (size_t)cStride * (h / 2);
    std::vector<uint8_t> out(outYSize + outCSize * 2, 0);
    for (int y = 0; y < h; ++y) {
        memcpy(out.data() + (size_t)y * yStride, srcY + (size_t)y * w, w);
    }
    const bool yv12 = (order == 1);
    const uint8_t* firstPlane = yv12 ? srcV : srcU;
    const uint8_t* secondPlane = yv12 ? srcU : srcV;
    uint8_t* dstFirst = out.data() + outYSize;
    uint8_t* dstSecond = dstFirst + outCSize;
    for (int y = 0; y < h / 2; ++y) {
        memcpy(dstFirst + (size_t)y * cStride, firstPlane + (size_t)y * (w / 2), w / 2);
        memcpy(dstSecond + (size_t)y * cStride, secondPlane + (size_t)y * (w / 2), w / 2);
    }
    return out;
}

class MediaHevcDecoderWin : public MediaHevcDecoder {
public:
    MediaHevcDecoderWin(uint64_t id, HevcPingInfoParser parser)
        : mId(id), mParser(parser), mHostOrder(envOrder("P0_MEDIA_YUV_ORDER", 0)),
          mGuestOrder(envOrder("P0_MEDIA_GUEST_ORDER", 0)) {
        WLOG("allocated Win MF HEVC decoder %p id=%llu version=%u hostOrder=%s guestOrder=%s\n",
             (void*)this, (unsigned long long)mId, (unsigned)mParser.version(), orderName(mHostOrder),
             orderName(mGuestOrder));
    }

    ~MediaHevcDecoderWin() override {
        WLOG("destroy Win MF HEVC decoder %p id=%llu\n", (void*)this, (unsigned long long)mId);
        mMf.destroy();
    }

    void handlePing(MediaCodecType type, MediaOperation op, void* ptr) override {
        std::lock_guard<std::mutex> lock(mLock);
        switch (op) {
            case MediaOperation::InitContext: {
                HevcPingInfoParser::InitContextParam param{};
                mParser.parseInitContextParams(ptr, param);
                WLOG("HEVC InitContext: version=%u w=%u h=%u out=%ux%u pixfmt=%u\n",
                     (unsigned)param.version, (unsigned)param.width, (unsigned)param.height,
                     (unsigned)param.outputWidth, (unsigned)param.outputHeight,
                     (unsigned)(uint8_t)param.outputPixelFormat);
                uint64_t id = ++mNextId;
                MediaHevcDecoderWin* dec = new MediaHevcDecoderWin(id, HevcPingInfoParser(param.version));
                mDecoders[id] = dec;
                dec->initHevcContext(ptr);
                if (param.pHostDecoderId) *param.pHostDecoderId = id;
                WLOG("HEVC InitContext assigned id=%llu initOk=%d\n", (unsigned long long)id,
                     (int)dec->mMf.isInitialized());
                break;
            }
            case MediaOperation::DestroyContext: {
                uint64_t id = HevcPingInfoParser::parseHostDecoderId(ptr);
                auto it = mDecoders.find(id);
                if (it == mDecoders.end()) {
                    WLOG("HEVC DestroyContext unknown id=%llu\n", (unsigned long long)id);
                    return;
                }
                delete it->second;
                mDecoders.erase(it);
                break;
            }
            case MediaOperation::DecodeImage: {
                uint64_t id = HevcPingInfoParser::parseHostDecoderId(ptr);
                auto it = mDecoders.find(id);
                if (it == mDecoders.end()) {
                    WLOG("HEVC DecodeImage unknown id=%llu\n", (unsigned long long)id);
                    return;
                }
                it->second->decodeFrame(ptr);
                break;
            }
            case MediaOperation::Flush: {
                uint64_t id = HevcPingInfoParser::parseHostDecoderId(ptr);
                auto it = mDecoders.find(id);
                if (it == mDecoders.end()) return;
                it->second->flush(ptr);
                break;
            }
            case MediaOperation::GetImage: {
                uint64_t id = HevcPingInfoParser::parseHostDecoderId(ptr);
                auto it = mDecoders.find(id);
                if (it == mDecoders.end()) {
                    WLOG("HEVC GetImage unknown id=%llu\n", (unsigned long long)id);
                    return;
                }
                it->second->getImage(ptr);
                break;
            }
            case MediaOperation::Reset: {
                uint64_t id = HevcPingInfoParser::parseHostDecoderId(ptr);
                auto it = mDecoders.find(id);
                if (it == mDecoders.end()) {
                    WLOG("HEVC Reset unknown id=%llu\n", (unsigned long long)id);
                    return;
                }
                MediaHevcDecoderWin* old = it->second;
                MediaHevcDecoderWin* fresh = new MediaHevcDecoderWin(id, old->mParser);
                it->second = fresh;
                delete old;
                fresh->reset(ptr);
                break;
            }
            case MediaOperation::SendMetadata: {
                WLOG("HEVC SendMetadata op (metadata ignored for now)\n");
                break;
            }
            default:
                WLOG("HEVC unknown media op %u\n", (unsigned)op);
                break;
        }
    }

    void save(base::Stream* stream) const override {
        stream->putBe32(mParser.version());
        stream->putBe32(mWidth);
        stream->putBe32(mHeight);
        stream->putBe32((int)mOutPixFmt);
        stream->putBe32(0);  // no snapshot context support in MF backend yet
        WLOG("HEVC save: MF decoder snapshot not supported yet, wrote header only\n");
    }

    bool load(base::Stream* stream) override {
        uint32_t version = stream->getBe32();
        mParser = HevcPingInfoParser(version);
        mWidth = stream->getBe32();
        mHeight = stream->getBe32();
        mOutPixFmt = static_cast<PixelFormat>(stream->getBe32());
        (void)stream->getBe32();
        WLOG("HEVC load: MF decoder snapshot not supported yet, header only\n");
        return true;
    }

private:
    void initHevcContext(void* ptr) {
        HevcPingInfoParser::InitContextParam param{};
        mParser.parseInitContextParams(ptr, param);
        mWidth = param.width;
        mHeight = param.height;
        mOutPixFmt = param.outputPixelFormat;
        bool ok = mMf.init(param.width, param.height, param.outputWidth, param.outputHeight,
                           MfCodecType::HEVC);
        WLOG("initHevcContext id=%llu %ux%u -> %ux%u ok=%d err=%d\n", (unsigned long long)mId,
             (unsigned)mWidth, (unsigned)mHeight, (unsigned)param.outputWidth,
             (unsigned)param.outputHeight, (int)ok, mMf.lastError());
    }

    void reset(void* ptr) {
        HevcPingInfoParser::ResetParam param{};
        mParser.parseResetParams(ptr, param);
        mWidth = param.width;
        mHeight = param.height;
        mOutPixFmt = param.outputPixelFormat;
        bool ok = mMf.reset(param.width, param.height, param.outputWidth, param.outputHeight,
                            MfCodecType::HEVC);
        WLOG("HEVC reset id=%llu %ux%u -> %ux%u ok=%d err=%d\n", (unsigned long long)mId,
             (unsigned)mWidth, (unsigned)mHeight, (unsigned)param.outputWidth,
             (unsigned)param.outputHeight, (int)ok, mMf.lastError());
    }

    void decodeFrame(void* ptr) {
        HevcPingInfoParser::DecodeFrameParam param{};
        mParser.parseDecodeFrameParams(ptr, param);
        const size_t size = param.size;
        const uint64_t pts = param.pts;
        const uint8_t* data = param.pData;
        mDecodeCount++;
        if (mDecodeCount <= 5 || (mDecodeCount % 60) == 0) {
            WLOG("HEVC decode id=%llu #%d size=%zu pts=%llu first=[%02x %02x %02x %02x]\n",
                 (unsigned long long)mId, mDecodeCount, size, (unsigned long long)pts,
                 size > 0 ? data[0] : 0, size > 1 ? data[1] : 0, size > 2 ? data[2] : 0,
                 size > 3 ? data[3] : 0);
        }
        bool ok = mMf.decode(data, size, pts);
        if (param.pConsumedBytes) *param.pConsumedBytes = size;
        if (param.pDecoderErrorCode) {
            *param.pDecoderErrorCode = ok ? 0 : (mMf.lastError() ? mMf.lastError() : -2);
        }
    }

    void flush(void* ptr) {
        (void)ptr;
        mMf.flush();
    }

    void getImage(void* ptr) {
        HevcPingInfoParser::GetImageParam param{};
        mParser.parseGetImageParams(ptr, param);
        mGetImageCount++;
        if (mDecodeCount <= 5 || mGetImageCount <= 5) {
            WLOG("HEVC GetImage id=%llu #%d version=%u cb=%d pFrame=%p queue=%zu\n",
                 (unsigned long long)mId, mGetImageCount, (unsigned)mParser.version(),
                 (int)param.hostColorBufferId, (void*)param.pDecodedFrame, mMf.queuedFrames());
        }
        MfDecodedFrame frame;
        if (!mMf.popFrame(&frame)) {
            if (param.pDecoderErrorCode) {
                *param.pDecoderErrorCode = static_cast<int>(Err::NoDecodedFrame);
            }
            return;
        }
        const uint32_t w = (uint32_t)frame.width;
        const uint32_t h = (uint32_t)frame.height;
        if (param.pRetWidth) *param.pRetWidth = w;
        if (param.pRetHeight) *param.pRetHeight = h;
        if (param.pRetPts) *param.pRetPts = frame.pts;
        if (param.pRetColorPrimaries) *param.pRetColorPrimaries = frame.colorPrimaries;
        if (param.pRetColorRange) *param.pRetColorRange = frame.colorRange;
        if (param.pRetColorTransfer) *param.pRetColorTransfer = frame.colorTransfer;
        if (param.pRetColorSpace) *param.pRetColorSpace = frame.colorSpace;

        const int frameBytes = (int)(w * h * 3 / 2);
        if (mParser.version() >= 200 && param.hostColorBufferId >= 0) {
            std::vector<uint8_t> cb = makeHostColorBufferData(frame, mHostOrder);
            int rc = p0_media_update_color_buffer((uint32_t)param.hostColorBufferId, 0, 0, (int)w,
                                                  (int)h, cb.data(), mHostOrder);
            if (mDecodeCount <= 3 || rc != 0) {
                WLOG("HEVC getImage id=%llu -> colorbuffer %d %ux%u order=%s rc=%d\n",
                     (unsigned long long)mId, param.hostColorBufferId, (unsigned)w, (unsigned)h,
                     orderName(mHostOrder), rc);
            }
        } else if (param.pDecodedFrame) {
            if (mGuestOrder == 0) {
                memcpy(param.pDecodedFrame, frame.data.data(), (size_t)frameBytes);
            } else {
                std::vector<uint8_t> out = makeHostColorBufferData(frame, mGuestOrder == 2 ? 2 : 1);
                if (mGuestOrder == 1) {
                    const size_t ySize = (size_t)w * h;
                    const size_t cSize = ySize / 4;
                    memcpy(out.data(), frame.data.data(), ySize);
                    memcpy(out.data() + ySize, frame.data.data() + ySize + cSize, cSize);
                    memcpy(out.data() + ySize + cSize, frame.data.data() + ySize, cSize);
                    out.resize(ySize + 2 * cSize);
                }
                memcpy(param.pDecodedFrame, out.data(), (size_t)frameBytes);
            }
        } else {
            WLOG("HEVC getImage id=%llu no destination (hostColorBufferId=%d pDecodedFrame=null)\n",
                 (unsigned long long)mId, param.hostColorBufferId);
        }
        if (param.pDecoderErrorCode) *param.pDecoderErrorCode = frameBytes;
        if (mDecodeCount <= 3 || (mFrameCount++ < 3)) {
            WLOG("HEVC getImage returned frame %ux%u pts=%llu err=%d\n", (unsigned)w, (unsigned)h,
                 (unsigned long long)frame.pts, frameBytes);
        }
    }

    uint64_t mId = 0;
    HevcPingInfoParser mParser;
    int mHostOrder = 0;
    int mGuestOrder = 0;
    unsigned int mWidth = 0;
    unsigned int mHeight = 0;
    PixelFormat mOutPixFmt = PixelFormat::YUV420P;
    int mDecodeCount = 0;
    int mFrameCount = 0;
    int mGetImageCount = 0;
    MfH264Decoder mMf;
    std::mutex mLock;
    std::map<uint64_t, MediaHevcDecoderWin*> mDecoders;
    uint64_t mNextId = 0;
};

}  // namespace

MediaHevcDecoder* p0_createMediaHevcDecoderWin() {
    return new MediaHevcDecoderWin(0, HevcPingInfoParser(100));
}

}  // namespace emulation
}  // namespace android