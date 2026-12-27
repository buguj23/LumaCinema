// LumaCinema VapourSynth 4 plugin: hardware optical-flow interpolation using
// NVIDIA Optical Flow Accelerator (VK_NV_optical_flow).
//
// Filter: nvof.Interpolate(clip, dst_num, dst_den, scene_score)
//   - Computes forward and backward optical flow on the GPU OFA at full resolution
//   - Warps source frame n and n+1 with per-pixel bilinear precision-preserving resampling
//   - Outputs the clip in its original integer format/depth (8/10/12/14/16-bit YUV/Gray/RGB)
//   - Scene-cut guard falls back to the nearest source frame on hard cuts

#include "nvof/NvOpticalFlow.hpp"

#include <vapoursynth/VapourSynth4.h>
#include <vapoursynth/VSHelper4.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <numeric>
#include <string>
#include <vector>

using namespace luma;

namespace {

struct NvOfInstance {
    NvOpticalFlow flow;
    VSNode *sourceNode = nullptr;
    std::mutex mtx;
    int64_t srcFpsNum = 0;
    int64_t srcFpsDen = 0;
    int64_t dstFpsNum = 0;
    int64_t dstFpsDen = 0;
    int64_t srcFrames = 0;
    int sceneScore = 45;
    std::vector<uint8_t> bgraA;
    std::vector<uint8_t> bgraB;
    std::vector<int16_t> fwd;
    std::vector<int16_t> bwd;
};

struct FrameRequest {
    int64_t a = 0;
    int64_t b = 0;
    double t = 0.0;
    bool useB = false;
    bool passthrough = false;
};

void setFrameDuration(VSFrame *frame, int64_t fpsNum, int64_t fpsDen, const VSAPI *vsapi) {
    if (!frame) return;
    VSMap *props = vsapi->getFramePropertiesRW(frame);
    if (!props) return;
    vsapi->mapSetInt(props, "_DurationNum", fpsDen, maReplace);
    vsapi->mapSetInt(props, "_DurationDen", fpsNum, maReplace);
}

bool supportedFormat(const VSVideoFormat *fmt) {
    if (!fmt) return false;
    if (fmt->sampleType != stInteger) return false;
    if (fmt->bytesPerSample != 1 && fmt->bytesPerSample != 2) return false;
    if (fmt->bitsPerSample < 8 || fmt->bitsPerSample > 16) return false;
    if (fmt->numPlanes != 1 && fmt->numPlanes != 3) return false;
    if (fmt->colorFamily != cfGray && fmt->colorFamily != cfYUV && fmt->colorFamily != cfRGB) {
        return false;
    }
    if (fmt->subSamplingW < 0 || fmt->subSamplingW > 2 || fmt->subSamplingH < 0 || fmt->subSamplingH > 2) {
        return false;
    }
    return true;
}

// Converts one frame's luma (or RGB luma) into BGRA8 input for the NVOF engine.
void buildFlowInput(const VSFrame *frame, const VSVideoFormat *fmt, int planeW, int planeH,
                    const VSAPI *vsapi, std::vector<uint8_t> &out) {
    out.resize(size_t(planeW) * size_t(planeH) * 4);
    const bool isRgb = (fmt->colorFamily == cfRGB && fmt->numPlanes == 3);
    const int stride0 = int(vsapi->getStride(frame, 0));
    const uint8_t *p0 = vsapi->getReadPtr(frame, 0);
    if (fmt->bytesPerSample == 1) {
        if (!isRgb) {
            for (int y = 0; y < planeH; ++y) {
                const uint8_t *row = p0 + ptrdiff_t(y) * stride0;
                uint8_t *dst = out.data() + size_t(y) * size_t(planeW) * 4;
                for (int x = 0; x < planeW; ++x) {
                    const uint8_t v = row[x];
                    dst[x * 4 + 0] = v;
                    dst[x * 4 + 1] = v;
                    dst[x * 4 + 2] = v;
                    dst[x * 4 + 3] = 255;
                }
            }
        } else {
            // VapourSynth planar RGB plane order: 0 = G, 1 = B, 2 = R.
            const int stride1 = int(vsapi->getStride(frame, 1));
            const int stride2 = int(vsapi->getStride(frame, 2));
            const uint8_t *p1 = vsapi->getReadPtr(frame, 1);
            const uint8_t *p2 = vsapi->getReadPtr(frame, 2);
            for (int y = 0; y < planeH; ++y) {
                const uint8_t *rg = p0 + ptrdiff_t(y) * stride0;
                const uint8_t *rb = p1 + ptrdiff_t(y) * stride1;
                const uint8_t *rr = p2 + ptrdiff_t(y) * stride2;
                uint8_t *dst = out.data() + size_t(y) * size_t(planeW) * 4;
                for (int x = 0; x < planeW; ++x) {
                    const int luma = (54 * int(rr[x]) + 183 * int(rg[x]) + 19 * int(rb[x]) + 128) >> 8;
                    dst[x * 4 + 0] = uint8_t(luma);
                    dst[x * 4 + 1] = uint8_t(luma);
                    dst[x * 4 + 2] = uint8_t(luma);
                    dst[x * 4 + 3] = 255;
                }
            }
        }
    } else {
        const int shift = fmt->bitsPerSample - 8;
        if (!isRgb) {
            for (int y = 0; y < planeH; ++y) {
                const uint16_t *row = reinterpret_cast<const uint16_t *>(p0 + ptrdiff_t(y) * stride0);
                uint8_t *dst = out.data() + size_t(y) * size_t(planeW) * 4;
                for (int x = 0; x < planeW; ++x) {
                    const uint8_t v = uint8_t(row[x] >> shift);
                    dst[x * 4 + 0] = v;
                    dst[x * 4 + 1] = v;
                    dst[x * 4 + 2] = v;
                    dst[x * 4 + 3] = 255;
                }
            }
        } else {
            const int stride1 = int(vsapi->getStride(frame, 1));
            const int stride2 = int(vsapi->getStride(frame, 2));
            const uint8_t *p1 = vsapi->getReadPtr(frame, 1);
            const uint8_t *p2 = vsapi->getReadPtr(frame, 2);
            for (int y = 0; y < planeH; ++y) {
                const uint16_t *rg = reinterpret_cast<const uint16_t *>(p0 + ptrdiff_t(y) * stride0);
                const uint16_t *rb = reinterpret_cast<const uint16_t *>(p1 + ptrdiff_t(y) * stride1);
                const uint16_t *rr = reinterpret_cast<const uint16_t *>(p2 + ptrdiff_t(y) * stride2);
                uint8_t *dst = out.data() + size_t(y) * size_t(planeW) * 4;
                for (int x = 0; x < planeW; ++x) {
                    const int g = int(rg[x] >> shift);
                    const int b = int(rb[x] >> shift);
                    const int r = int(rr[x] >> shift);
                    const uint8_t v = uint8_t((54 * r + 183 * g + 19 * b + 128) >> 8);
                    dst[x * 4 + 0] = v;
                    dst[x * 4 + 1] = v;
                    dst[x * 4 + 2] = v;
                    dst[x * 4 + 3] = 255;
                }
            }
        }
    }
}

int sceneCutScore(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, int w, int h) {
    // Sparse 4x4 luma sample diff (fast, no extra memory traffic).
    int64_t sum = 0;
    int64_t count = 0;
    for (int y = 1; y < h; y += 4) {
        const uint8_t *ra = a.data() + size_t(y) * size_t(w) * 4;
        const uint8_t *rb = b.data() + size_t(y) * size_t(w) * 4;
        for (int x = 1; x < w; x += 4) {
            sum += std::abs(int(ra[x * 4]) - int(rb[x * 4]));
            ++count;
        }
    }
    return count > 0 ? int(sum / count) : 0;
}

struct PlaneView {
    const uint8_t *ptr = nullptr;
    ptrdiff_t stride = 0;
    int width = 0;
    int height = 0;
    int bytes = 1;
    int maxVal = 255;
};

inline float sampleBilinear(const PlaneView &p, float x, float y) {
    x = std::clamp(x, 0.0f, float(p.width - 1));
    y = std::clamp(y, 0.0f, float(p.height - 1));
    const int x0 = int(std::floor(x));
    const int y0 = int(std::floor(y));
    const int x1 = std::min(x0 + 1, p.width - 1);
    const int y1 = std::min(y0 + 1, p.height - 1);
    const float wx = x - float(x0);
    const float wy = y - float(y0);
    auto at = [&](int px, int py) -> float {
        const uint8_t *row = p.ptr + ptrdiff_t(py) * p.stride;
        if (p.bytes == 1) return float(row[px]);
        return float(reinterpret_cast<const uint16_t *>(row)[px]);
    };
    const float v00 = at(x0, y0);
    const float v10 = at(x1, y0);
    const float v01 = at(x0, y1);
    const float v11 = at(x1, y1);
    const float top = v00 + (v10 - v00) * wx;
    const float bot = v01 + (v11 - v01) * wx;
    return top + (bot - top) * wy;
}

VSFrame *warpFrame(const VSFrame *fa, const VSFrame *fb, const VSVideoFormat *fmt,
                   const int16_t *fwd, const int16_t *bwd, int flowW, int flowH,
                   double t, const VSAPI *vsapi, VSCore *core, VSFrameContext *frameCtx) {
    const int width = vsapi->getFrameWidth(fa, 0);
    const int height = vsapi->getFrameHeight(fa, 0);
    const float tf = float(t);
    VSFrame *out = vsapi->newVideoFrame(fmt, width, height, fa, core);
    if (!out) {
        vsapi->setFilterError("NVOF: newVideoFrame failed", frameCtx);
        return nullptr;
    }
    const bool isRgb = (fmt->colorFamily == cfRGB);
    const int outPlanes = fmt->numPlanes;
    for (int plane = 0; plane < outPlanes; ++plane) {
        const int subW = (plane == 0 || isRgb) ? 0 : fmt->subSamplingW;
        const int subH = (plane == 0 || isRgb) ? 0 : fmt->subSamplingH;
        const int scaleW = 1 << subW;
        const int scaleH = 1 << subH;
        const int pw = vsapi->getFrameWidth(fa, plane);
        const int ph = vsapi->getFrameHeight(fa, plane);
        PlaneView pa, pb;
        pa.ptr = vsapi->getReadPtr(fa, plane);
        pb.ptr = vsapi->getReadPtr(fb, plane);
        pa.stride = vsapi->getStride(fa, plane);
        pb.stride = vsapi->getStride(fb, plane);
        pa.width = pb.width = pw;
        pa.height = pb.height = ph;
        pa.bytes = pb.bytes = fmt->bytesPerSample;
        pa.maxVal = pb.maxVal = (1 << fmt->bitsPerSample) - 1;
        uint8_t *dstBase = vsapi->getWritePtr(out, plane);
        const ptrdiff_t outStride = vsapi->getStride(out, plane);
        const int bytes = fmt->bytesPerSample;
        const int maxVal = pa.maxVal;
#ifdef _OPENMP
#pragma omp parallel for schedule(static)
#endif
        for (int y = 0; y < ph; ++y) {
            const float ly = float(y * scaleH);
            const int fyClamped = std::clamp(int(ly), 0, flowH - 1);
            uint8_t *dstRow = dstBase + ptrdiff_t(y) * outStride;
            for (int x = 0; x < pw; ++x) {
                const float lx = float(x * scaleW);
                const int fxClamped = std::clamp(int(lx), 0, flowW - 1);
                const int64_t idx = (int64_t(fyClamped) * flowW + fxClamped) * 2;
                const float fwdX = float(fwd[idx]) / 32.0f;
                const float fwdY = float(fwd[idx + 1]) / 32.0f;
                const float bwdX = float(bwd[idx]) / 32.0f;
                const float bwdY = float(bwd[idx + 1]) / 32.0f;
                const float srcAx = lx - tf * fwdX;
                const float srcAy = ly - tf * fwdY;
                const float srcBx = lx - (1.0f - tf) * bwdX;
                const float srcBy = ly - (1.0f - tf) * bwdY;
                const float ax = srcAx / float(scaleW);
                const float ay = srcAy / float(scaleH);
                const float bx = srcBx / float(scaleW);
                const float by = srcBy / float(scaleH);
                const float va = sampleBilinear(pa, ax, ay);
                const float vb = sampleBilinear(pb, bx, by);
                float val = va + (vb - va) * tf;
                val = std::clamp(val, 0.0f, float(maxVal));
                const int iv = int(val + 0.5f);
                if (bytes == 1) {
                    dstRow[x] = uint8_t(iv);
                } else {
                    reinterpret_cast<uint16_t *>(dstRow)[x] = uint16_t(iv);
                }
            }
        }
    }
    return out;
}

// ---- VapourSynth filter callbacks ----

const VSFrame *VS_CC getFrame(int n, int activationReason, void *instanceData, void **frameData,
                              VSFrameContext *frameCtx, VSCore *core, const VSAPI *vsapi) {
    auto *inst = static_cast<NvOfInstance *>(instanceData);
    if (activationReason == arInitial) {
        auto *req = new FrameRequest();
        *frameData = req;
        // n * (src_fps / dst_fps), exact rational math.
        __int128 num = (__int128)n * inst->srcFpsNum * inst->dstFpsDen;
        __int128 den = (__int128)inst->srcFpsDen * inst->dstFpsNum;
        __int128 a = num / den;
        __int128 rem = num % den;
        if (a < 0) a = 0;
        if (a >= inst->srcFrames) a = inst->srcFrames - 1;
        req->a = int64_t(a);
        req->t = den > 0 ? double(rem) / double(den) : 0.0;
        if (rem == 0 || req->a >= inst->srcFrames - 1) {
            req->passthrough = true;
            req->useB = false;
        } else {
            req->useB = true;
            req->b = req->a + 1;
        }
        vsapi->requestFrameFilter(int(req->a), inst->sourceNode, frameCtx);
        if (req->useB) {
            vsapi->requestFrameFilter(int(req->b), inst->sourceNode, frameCtx);
        }
        return nullptr;
    }
    if (activationReason == arError) {
        auto *req = static_cast<FrameRequest *>(*frameData);
        if (req) {
            delete req;
            *frameData = nullptr;
        }
        return nullptr;
    }
    if (activationReason != arAllFramesReady) {
        return nullptr;
    }
    auto *req = static_cast<FrameRequest *>(*frameData);
    if (!req) {
        vsapi->setFilterError("NVOF: missing frame request state", frameCtx);
        return nullptr;
    }
    const VSFrame *fa = vsapi->getFrameFilter(int(req->a), inst->sourceNode, frameCtx);
    if (!fa) {
        delete req;
        *frameData = nullptr;
        vsapi->setFilterError("NVOF: failed to retrieve source frame A", frameCtx);
        return nullptr;
    }
    if (req->passthrough) {
        delete req;
        *frameData = nullptr;
        VSFrame *copy = vsapi->copyFrame(fa, core);
        if (!copy) {
            vsapi->setFilterError("NVOF: copyFrame failed", frameCtx);
            return nullptr;
        }
        setFrameDuration(copy, inst->dstFpsNum, inst->dstFpsDen, vsapi);
        return copy;
    }
    const VSFrame *fb = vsapi->getFrameFilter(int(req->b), inst->sourceNode, frameCtx);
    if (!fb) {
        delete req;
        *frameData = nullptr;
        vsapi->setFilterError("NVOF: failed to retrieve source frame B", frameCtx);
        return nullptr;
    }
    const VSVideoFormat *fmt = vsapi->getVideoFrameFormat(fa);
    if (!supportedFormat(fmt)) {
        delete req;
        *frameData = nullptr;
        vsapi->setFilterError("NVOF: unsupported frame format (requires integer 8-16 bit planar YUV/Gray/RGB)", frameCtx);
        return nullptr;
    }
    const int width = vsapi->getFrameWidth(fa, 0);
    const int height = vsapi->getFrameHeight(fa, 0);
    std::lock_guard<std::mutex> lock(inst->mtx);
    buildFlowInput(fa, fmt, width, height, vsapi, inst->bgraA);
    buildFlowInput(fb, fmt, width, height, vsapi, inst->bgraB);
    if (inst->sceneScore > 0 && sceneCutScore(inst->bgraA, inst->bgraB, width, height) > inst->sceneScore) {
        const VSFrame *chosen = (req->t < 0.5) ? fa : fb;
        delete req;
        *frameData = nullptr;
        VSFrame *copy = vsapi->copyFrame(chosen, core);
        if (!copy) {
            vsapi->setFilterError("NVOF: copyFrame failed", frameCtx);
            return nullptr;
        }
        setFrameDuration(copy, inst->dstFpsNum, inst->dstFpsDen, vsapi);
        return copy;
    }
    std::string err;
    if (!inst->flow.computePair(inst->bgraA.data(), inst->bgraB.data(), width, height,
                                inst->fwd, inst->bwd, &err)) {
        const std::string msg = "NVOF: " + err;
        delete req;
        *frameData = nullptr;
        vsapi->setFilterError(msg.c_str(), frameCtx);
        return nullptr;
    }
    VSFrame *out = warpFrame(fa, fb, fmt, inst->fwd.data(), inst->bwd.data(), width, height,
                             req->t, vsapi, core, frameCtx);
    delete req;
    *frameData = nullptr;
    setFrameDuration(out, inst->dstFpsNum, inst->dstFpsDen, vsapi);
    return out;
}

void VS_CC freeFilter(void *instanceData, VSCore *core, const VSAPI *vsapi) {
    (void)core;
    (void)vsapi;
    auto *inst = static_cast<NvOfInstance *>(instanceData);
    if (!inst) return;
    inst->flow.shutdown();
    delete inst;
}

void VS_CC createInterpolate(const VSMap *in, VSMap *out, void *userData,
                             VSCore *core, const VSAPI *vsapi) {
    (void)userData;
    int err = 0;
    VSNode *node = vsapi->mapGetNode(in, "clip", 0, &err);
    if (!node || err) {
        vsapi->mapSetError(out, "NVOF: clip argument is required");
        if (node) vsapi->freeNode(node);
        return;
    }
    const VSVideoInfo *vi = vsapi->getVideoInfo(node);
    if (!vi || vi->fpsNum <= 0 || vi->fpsDen <= 0) {
        vsapi->mapSetError(out, "NVOF: input clip must have a valid constant frame rate");
        vsapi->freeNode(node);
        return;
    }
    if (vi->format.sampleType != stInteger || (vi->format.numPlanes != 1 && vi->format.numPlanes != 3)
        || vi->format.bitsPerSample < 8 || vi->format.bitsPerSample > 16) {
        vsapi->mapSetError(out, "NVOF: input must be integer 8-16 bit planar YUV/Gray/RGB");
        vsapi->freeNode(node);
        return;
    }
    int64_t dstNum = vi->fpsNum * 2;
    int64_t dstDen = vi->fpsDen;
    int e = 0;
    int64_t argNum = vsapi->mapGetInt(in, "dst_num", 0, &e);
    if (e == peSuccess && argNum > 0) dstNum = argNum;
    e = 0;
    int64_t argDen = vsapi->mapGetInt(in, "dst_den", 0, &e);
    if (e == peSuccess && argDen > 0) dstDen = argDen;
    const int64_t g = std::gcd(dstNum, dstDen);
    if (g > 1) {
        dstNum /= g;
        dstDen /= g;
    }
    int64_t sceneScore = 45;
    e = 0;
    int64_t ss = vsapi->mapGetInt(in, "scene_score", 0, &e);
    if (e == peSuccess) sceneScore = std::clamp<int64_t>(ss, 0, 255);

    auto *inst = new NvOfInstance();
    inst->sourceNode = node;
    inst->srcFpsNum = vi->fpsNum;
    inst->srcFpsDen = vi->fpsDen;
    inst->dstFpsNum = dstNum;
    inst->dstFpsDen = dstDen;
    inst->srcFrames = vi->numFrames;
    inst->sceneScore = int(sceneScore);

    std::string devPref;
    if (const char *envDev = std::getenv("LUMA_NVOF_DEVICE")) devPref = envDev;
    const bool fast = std::getenv("LUMA_NVOF_FAST") && std::strcmp(std::getenv("LUMA_NVOF_FAST"), "1") == 0;
    std::string errStr;
    if (!inst->flow.initialize(&errStr, devPref, fast)) {
        const std::string msg = "NVOF: Vulkan optical flow unavailable: " + errStr;
        vsapi->mapSetError(out, msg.c_str());
        delete inst;
        vsapi->freeNode(node);
        return;
    }
    if (vi->width > 0 && vi->height > 0
        && (vi->width > inst->flow.maxWidth() || vi->height > inst->flow.maxHeight())) {
        vsapi->mapSetError(out, "NVOF: frame size exceeds VK_NV_optical_flow limits");
        inst->flow.shutdown();
        delete inst;
        vsapi->freeNode(node);
        return;
    }
    if (vi->numFrames <= 0) {
        vsapi->mapSetError(out, "NVOF: input clip must have a known frame count");
        inst->flow.shutdown();
        delete inst;
        vsapi->freeNode(node);
        return;
    }
    const int64_t outFrames = int64_t(((__int128)(inst->srcFrames - 1) * vi->fpsDen * dstNum)
                                      / ((__int128)vi->fpsNum * dstDen)) + 1;

    VSVideoInfo rvi = *vi;
    rvi.fpsNum = dstNum;
    rvi.fpsDen = dstDen;
    rvi.numFrames = int(outFrames);

    const VSFilterDependency deps[] = {{node, rpGeneral}};
    vsapi->createVideoFilter(out, "NVOFInterpolate", &rvi, getFrame, freeFilter,
                             fmParallelRequests, deps, 1, inst, core);
    vsapi->freeNode(node);
}

} // namespace

VS_EXTERNAL_API(void) VapourSynthPluginInit2(VSPlugin *plugin, const VSPLUGINAPI *vspapi) {
    vspapi->configPlugin("com.lumacinema.nvof", "nvof",
                         "LumaCinema NVIDIA Hardware Optical Flow Interpolation",
                         VS_MAKE_VERSION(1, 0), VAPOURSYNTH_API_VERSION, 0, plugin);
    vspapi->registerFunction("Interpolate",
                             "clip:vnode;dst_num:int:opt;dst_den:int:opt;scene_score:int:opt;",
                             "clip:vnode;", createInterpolate, nullptr, plugin);
}
