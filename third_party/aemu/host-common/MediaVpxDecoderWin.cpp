// Copyright 2026 P0 project. Host VP8/VP9 decoder using Windows Media Foundation.

#include "host-common/MediaVpxDecoderPlugin.h"
#include "host-common/VpxPingInfoParser.h"
#include "MediaMfH264Decoder.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <unordered_map>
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

// VPX_IMG_FMT_I420 value used by libvpx (VPX_IMG_FMT_PLANAR | 2).
constexpr uint32_t kImgFmtI420 = 0x102;

class BitReader {
public:
    BitReader(const uint8_t* data, size_t size) : mData(data), mSize(size) {}
    bool ok() const { return mOk; }
    size_t bitPos() const { return mBit; }
    uint32_t read(int n) {
        if (n < 0 || n > 32) {
            mOk = false;
            return 0;
        }
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) {
            size_t p = mBit >> 3;
            if (p >= mSize) {
                mOk = false;
                return 0;
            }
            uint32_t bit = (mData[p] >> (7 - (mBit & 7))) & 1;
            mBit++;
            v = (v << 1) | bit;
        }
        return v;
    }
    void skip(int n) {
        if (n > 0) read(n);
    }

private:
    const uint8_t* mData;
    size_t mSize;
    size_t mBit = 0;
    bool mOk = true;
};

bool parseVp8Dims(const uint8_t* data, size_t size, int* outW, int* outH) {
    if (size < 10) return false;
    if ((data[0] & 1) != 0) return false;  // keyframe bit
    if (!(data[3] == 0x9d && data[4] == 0x01 && data[5] == 0x2a)) return false;
    int w = ((int)data[6] | ((int)data[7] << 8)) & 0x3FFF;
    int h = ((int)data[8] | ((int)data[9] << 8)) & 0x3FFF;
    if (w <= 0 || h <= 0) return false;
    *outW = w;
    *outH = h;
    return true;
}

bool parseVp9Dims(const uint8_t* data, size_t size, int* outW, int* outH) {
    if (size < 4) return false;
    BitReader br(data, size);
    uint32_t marker = br.read(2);
    if (marker != 2) return false;
    uint32_t profileLow = br.read(1);
    uint32_t profileHigh = br.read(1);
    uint32_t profile = (profileHigh << 1) | profileLow;
    if (profile == 3) br.skip(1);  // reserved_zero
    uint32_t showExisting = br.read(1);
    if (showExisting) return false;
    uint32_t frameType = br.read(1);
    if (frameType != 0) return false;  // KEY_FRAME only
    br.skip(1);                        // show_frame
    br.skip(1);                        // error_resilient_mode
    uint32_t sync = br.read(24);
    if (!br.ok() || sync != 0x498342u) return false;
    if (profile >= 2) br.skip(1);  // ten_or_twelve_bit
    uint32_t colorSpace = br.read(3);
    if (colorSpace != 7) {
        br.skip(1);  // color_range
        if (profile == 1 || profile == 3) {
            br.skip(3);  // subsampling_x, subsampling_y, reserved_zero
        }
    } else {
        if (profile == 1 || profile == 3) br.skip(3);
    }
    int w = (int)br.read(16) + 1;
    int h = (int)br.read(16) + 1;
    if (!br.ok() || w <= 0 || h <= 0) return false;
    *outW = w;
    *outH = h;
    return true;
}

}  // namespace

class MediaVpxDecoderWin : public MediaVpxDecoderPlugin {
public:
    MediaVpxDecoderWin(VpxPingInfoParser parser, MediaCodecType type)
        : mParser(parser), mType(type), mHostOrder(envOrder("P0_MEDIA_YUV_ORDER", 0)) {}

    ~MediaVpxDecoderWin() override { mMf.destroy(); }

    void initVpxContext(void* ptr) override {
        InitContextParam param{};
        mParser.parseInitContextParams(ptr, param);
        mId = param.id;
        mFrames.clear();
        mUserPrivBySeq.clear();
        mPendingUserPriv.clear();
        mNextSampleSeq = 1;
        mMf.destroy();
        mDecodeCount = 0;
        mGetImageCount = 0;
        mLoggedDimFail = false;
        WLOG("allocated Win MF %s decoder %p id=%llu version=%u hostOrder=%s\n",
             mType == MediaCodecType::VP8Codec ? "VP8" : "VP9", (void*)this,
             (unsigned long long)param.id, (unsigned)param.version, orderName(mHostOrder));
    }

    void destroyVpxContext(void* ptr) override {
        (void)ptr;
        mMf.destroy();
        mFrames.clear();
        mUserPrivBySeq.clear();
        mPendingUserPriv.clear();
    }

    void decodeFrame(void* ptr) override {
        DecodeFrameParam param{};
        mParser.parseDecodeFrameParams(ptr, param);
        if (!param.p_data || param.size == 0) return;
        mDecodeCount++;
        if (!mMf.isInitialized()) {
            int w = 0, h = 0;
            bool haveDims = (mType == MediaCodecType::VP8Codec)
                                    ? parseVp8Dims(param.p_data, param.size, &w, &h)
                                    : parseVp9Dims(param.p_data, param.size, &w, &h);
            if (!haveDims) {
                if (!mLoggedDimFail) {
                    mLoggedDimFail = true;
                    WLOG("VPX id=%llu waiting for keyframe with dimensions (first=%02x %02x %02x %02x size=%zu)\n",
                         (unsigned long long)mId, param.size > 0 ? param.p_data[0] : 0,
                         param.size > 1 ? param.p_data[1] : 0, param.size > 2 ? param.p_data[2] : 0,
                         param.size > 3 ? param.p_data[3] : 0, param.size);
                }
                return;
            }
            MfCodecType codec =
                    (mType == MediaCodecType::VP8Codec) ? MfCodecType::VP8 : MfCodecType::VP9;
            bool ok = mMf.init((uint32_t)w, (uint32_t)h, (uint32_t)w, (uint32_t)h, codec);
            WLOG("VPX id=%llu MF init %s %dx%d ok=%d err=%d\n", (unsigned long long)mId,
                 mType == MediaCodecType::VP8Codec ? "VP8" : "VP9", w, h, (int)ok,
                 mMf.lastError());
            if (!ok) {
                mMfInitializationFailed = true;
                return;
            }
            mMfInitializationFailed = false;
        }
        if (mMfInitializationFailed || !mMf.isInitialized()) return;
        // VPX guest passes an opaque pointer (work frameIndex pointer) as user_priv.
        // ARM64 guest pointers can have tagged top bytes, so they must not be used as
        // MF sample times (multiplying by 10 overflows and corrupts the pointer).
        // Give MF a small monotonic sample time and map it back to the guest token.
        const uint64_t seq = mNextSampleSeq++;
        mUserPrivBySeq[seq] = param.user_priv;
        bool ok = mMf.decode(param.p_data, param.size, seq);
        if (ok) {
            mPendingUserPriv.emplace_back(seq, param.user_priv);
        } else {
            mUserPrivBySeq.erase(seq);
        }
        if (mDecodeCount <= 5 || (mDecodeCount % 100) == 0) {
            WLOG("VPX id=%llu decode #%d size=%zu seq=%llu user_priv=0x%llx ok=%d\n",
                 (unsigned long long)mId, mDecodeCount, param.size,
                 (unsigned long long)seq, (unsigned long long)param.user_priv, (int)ok);
        }
        MfDecodedFrame fr;
        while (mMf.popFrame(&fr)) {
            resolveUserPriv(fr);
            mFrames.push_back(std::move(fr));
        }
    }

    void flush(void* ptr) override {
        (void)ptr;
        if (!mMf.isInitialized()) return;
        mMf.flush();
        MfDecodedFrame fr;
        while (mMf.popFrame(&fr)) {
            resolveUserPriv(fr);
            mFrames.push_back(std::move(fr));
        }
    }

    void getImage(void* ptr) override {
        GetImageParam param{};
        mParser.parseGetImageParams(ptr, param);
        mGetImageCount++;
        if (param.p_error) *param.p_error = 1;
        if (mFrames.empty()) {
            if (mGetImageCount <= 5 || (mGetImageCount % 100) == 0) {
                WLOG("VPX id=%llu getImage #%d no frame (queue=%zu)\n", (unsigned long long)mId,
                     mGetImageCount, mFrames.size());
            }
            return;
        }
        MfDecodedFrame frame = std::move(mFrames.front());
        mFrames.pop_front();
        const uint32_t w = (uint32_t)frame.width;
        const uint32_t h = (uint32_t)frame.height;
        if (param.p_fmt) *param.p_fmt = kImgFmtI420;
        if (param.p_d_w) *param.p_d_w = w;
        if (param.p_d_h) *param.p_d_h = h;
        if (param.p_user_priv) *param.p_user_priv = frame.pts;

        if (mParser.version() >= 200 && param.hostColorBufferId >= 0) {
            std::vector<uint8_t> cb = makeHostColorBufferData(frame, mHostOrder);
            int rc = p0_media_update_color_buffer((uint32_t)param.hostColorBufferId, 0, 0, (int)w,
                                                  (int)h, cb.data(), mHostOrder);
            if (mGetImageCount <= 3 || rc != 0) {
                WLOG("VPX id=%llu getImage #%d -> colorbuffer %d %ux%u order=%s rc=%d\n",
                     (unsigned long long)mId, mGetImageCount, param.hostColorBufferId, (unsigned)w,
                     (unsigned)h, orderName(mHostOrder), rc);
            }
        } else if (param.p_dst) {
            memcpy(param.p_dst, frame.data.data(), (size_t)w * h * 3 / 2);
        } else {
            WLOG("VPX id=%llu getImage no destination (cb=%d p_dst=null)\n",
                 (unsigned long long)mId, param.hostColorBufferId);
        }
        if (param.p_error) *param.p_error = 0;
        if (mGetImageCount <= 3) {
            WLOG("VPX id=%llu getImage returned %ux%u pts=%llu err=%d\n", (unsigned long long)mId,
                 (unsigned)w, (unsigned)h, (unsigned long long)frame.pts, 0);
        }
    }

    void sendMetadata(void* ptr) override { (void)ptr; }

    int type() const override { return PLUGIN_TYPE_GENERIC; }
    int vpxtype() const override { return mType == MediaCodecType::VP8Codec ? 8 : 9; }
    int version() const override { return mParser.version(); }

    void save(base::Stream* stream) const override {
        stream->putBe32(mParser.version());
        stream->putBe32(0);  // no snapshot context support in MF backend yet
    }

    bool load(base::Stream* stream) override {
        (void)stream;
        WLOG("VPX load: MF decoder snapshot not supported yet\n");
        return true;
    }

private:
    // VP8 MFT on Windows quantizes small sample times to 0, so its output timestamps
    // cannot identify the guest token. Prefer exact timestamp matches and fall back to
    // decode-order FIFO mapping for outputs whose timestamp was lost or rewritten.
    void resolveUserPriv(MfDecodedFrame& fr) {
        auto it = mUserPrivBySeq.find(fr.pts);
        if (it != mUserPrivBySeq.end()) {
            const uint64_t seq = it->first;
            fr.pts = it->second;
            for (auto qit = mPendingUserPriv.begin(); qit != mPendingUserPriv.end(); ++qit) {
                if (qit->first == seq) {
                    mPendingUserPriv.erase(qit);
                    break;
                }
            }
            mUserPrivBySeq.erase(it);
            return;
        }
        if (!mPendingUserPriv.empty()) {
            const auto p = mPendingUserPriv.front();
            mPendingUserPriv.pop_front();
            mUserPrivBySeq.erase(p.first);
            fr.pts = p.second;
        }
    }

    VpxPingInfoParser mParser;
    MediaCodecType mType = MediaCodecType::VP8Codec;
    int mHostOrder = 0;
    uint64_t mId = 0;
    int mDecodeCount = 0;
    int mGetImageCount = 0;
    bool mLoggedDimFail = false;
    bool mMfInitializationFailed = false;
    MfH264Decoder mMf;
    std::deque<MfDecodedFrame> mFrames;
    std::unordered_map<uint64_t, uint64_t> mUserPrivBySeq;
    std::deque<std::pair<uint64_t, uint64_t>> mPendingUserPriv;
    uint64_t mNextSampleSeq = 1;
};

MediaVpxDecoderPlugin* p0_createMediaVpxDecoderWin(VpxPingInfoParser parser, MediaCodecType type) {
    return new MediaVpxDecoderWin(parser, type);
}

}  // namespace emulation
}  // namespace android
