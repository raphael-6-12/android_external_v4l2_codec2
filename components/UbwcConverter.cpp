// Copyright 2026 ergdevops
// SPDX-License-Identifier: BSD-3-Clause

//#define LOG_NDEBUG 0
#define LOG_TAG "UbwcConverter"

#include <v4l2_codec2/components/UbwcConverter.h>

#include <dlfcn.h>
#include <sys/mman.h>

#include <future>
#include <mutex>

#include <C2AllocatorGralloc.h>
#include <C2BlockInternal.h>
#include <C2PlatformSupport.h>
#include <c2d2.h>
#include <gr_priv_handle.h>
#include <log/log.h>
#include <system/graphics.h>
#include <ui/GraphicBufferMapper.h>
#include <aidl/android/hardware/graphics/common/PlaneLayoutComponentType.h>
#include <inttypes.h>
#include <media/msm_media_info.h>

namespace android {

struct UbwcConverter::Api {
    void* lib = nullptr;
    C2D_STATUS (*createSurface)(uint32*, uint32, C2D_SURFACE_TYPE, void*) = nullptr;
    C2D_STATUS (*destroySurface)(uint32) = nullptr;
    C2D_STATUS (*draw)(uint32, uint32, C2D_RECT*, uint32, uint32, C2D_OBJECT*, uint32) = nullptr;
    C2D_STATUS (*finish)(uint32) = nullptr;
    C2D_STATUS (*mapAddr)(int, void*, size_t, size_t, uint32, void**) = nullptr;
    C2D_STATUS (*unmapAddr)(void*) = nullptr;

    ~Api() {
        if (lib) dlclose(lib);
    }
};

namespace {

// libC2D2 has one GPU queue for the process.
std::mutex gBlitLock;

// A gralloc buffer mapped for the blit: C2D needs host and GPU addresses of
// every plane.
class MappedBuffer {
public:
    MappedBuffer(const C2Handle* c2Handle, int prot) {
        mHandle = UnwrapNativeCodec2GrallocHandle(c2Handle);
        if (mHandle == nullptr || private_handle_t::validate(mHandle) != 0) return;
        const auto* priv = reinterpret_cast<const private_handle_t*>(mHandle);
        if (priv->offset != 0) {
            ALOGE("Buffer data at offset %u", priv->offset);
            return;
        }
        mFd = priv->fd;
        mSize = priv->size;
        void* base = mmap(nullptr, mSize, prot, MAP_SHARED, mFd, 0);
        if (base != MAP_FAILED) mBase = static_cast<uint8_t*>(base);
    }
    ~MappedBuffer() {
        if (mBase) munmap(mBase, mSize);
        if (mHandle) native_handle_delete(mHandle);
    }
    bool valid() const { return mBase != nullptr; }
    int fd() const { return mFd; }
    size_t size() const { return mSize; }
    uint8_t* base() const { return mBase; }

private:
    native_handle_t* mHandle = nullptr;
    int mFd = -1;
    size_t mSize = 0;
    uint8_t* mBase = nullptr;
};

}  // namespace

// static
std::unique_ptr<UbwcConverter> UbwcConverter::Create() {
    auto api = std::make_unique<Api>();
    api->lib = dlopen("libC2D2.so", RTLD_NOW);
    if (!api->lib) {
        ALOGE("Cannot load libC2D2.so: %s", dlerror());
        return nullptr;
    }
    api->createSurface = reinterpret_cast<decltype(api->createSurface)>(
            dlsym(api->lib, "c2dCreateSurface"));
    api->destroySurface = reinterpret_cast<decltype(api->destroySurface)>(
            dlsym(api->lib, "c2dDestroySurface"));
    api->draw = reinterpret_cast<decltype(api->draw)>(dlsym(api->lib, "c2dDraw"));
    api->finish = reinterpret_cast<decltype(api->finish)>(dlsym(api->lib, "c2dFinish"));
    api->mapAddr = reinterpret_cast<decltype(api->mapAddr)>(dlsym(api->lib, "c2dMapAddr"));
    api->unmapAddr = reinterpret_cast<decltype(api->unmapAddr)>(dlsym(api->lib, "c2dUnMapAddr"));
    if (!api->createSurface || !api->destroySurface || !api->draw || !api->finish ||
        !api->mapAddr || !api->unmapAddr) {
        ALOGE("libC2D2.so lacks the blit API");
        return nullptr;
    }
    return std::unique_ptr<UbwcConverter>(new UbwcConverter(std::move(api)));
}

// static
std::shared_ptr<UbwcConverter> UbwcConverter::Get() {
    static const std::shared_ptr<UbwcConverter> sConverter(Create().release());
    return sConverter;
}

// static
void UbwcConverter::Warm(bool wait) {
    static std::once_flag sOnce;
    static std::shared_future<void> sDone;
    std::call_once(sOnce, [] { sDone = std::async(std::launch::async, WarmUp).share(); });
    if (wait) sDone.wait();
}

// static
void UbwcConverter::WarmUp() {
    std::shared_ptr<UbwcConverter> converter = Get();
    std::shared_ptr<C2Allocator> allocator;
    if (!converter || GetCodec2PlatformAllocatorStore()->fetchAllocator(
                              C2PlatformAllocatorStore::GRALLOC, &allocator) != C2_OK) {
        return;
    }
    constexpr uint32_t kSize = 64;
    constexpr uint32_t kNv12Ubwc = 0x7FA30C06;  // HAL_PIXEL_FORMAT_YCbCr_420_SP_VENUS_UBWC
    std::shared_ptr<C2GraphicAllocation> srcAlloc, dstAlloc;
    if (allocator->newGraphicAllocation(
                kSize, kSize, kNv12Ubwc,
                C2MemoryUsage(C2AndroidMemoryUsage::HW_CODEC_WRITE |
                              C2AndroidMemoryUsage::HW_TEXTURE_READ),
                &srcAlloc) != C2_OK ||
        allocator->newGraphicAllocation(
                kSize, kSize, HAL_PIXEL_FORMAT_YCBCR_420_888,
                C2MemoryUsage(C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE),
                &dstAlloc) != C2_OK) {
        ALOGW("No buffers to set up the GPU path");
        return;
    }
    std::shared_ptr<C2GraphicBlock> src = _C2BlockFactory::CreateGraphicBlock(srcAlloc);
    std::shared_ptr<C2GraphicBlock> dst = _C2BlockFactory::CreateGraphicBlock(dstAlloc);
    if (!src || !dst) return;
    const bool ok = converter->convert(src->share(C2Rect(kSize, kSize), C2Fence()),
                                       /*tenBit=*/false, /*interlaced=*/false, /*bob=*/false, *dst);
    ALOGI("GPU path set up%s", ok ? "" : " (the blit failed)");
}

UbwcConverter::UbwcConverter(std::unique_ptr<Api> api) : mApi(std::move(api)) {}

UbwcConverter::~UbwcConverter() = default;

namespace {

// Sorts three plane addresses into a C2D YUV format.
bool yuvLayout(uintptr_t y, uintptr_t u, uintptr_t v, int32_t yStride, int32_t uvStride,
               int32_t uvColInc, uint32_t* format, size_t offset[3], int32_t stride[3],
               int* planes) {
    if (u < y || v < y) {
        ALOGE("Unsupported target plane order");
        return false;
    }
    offset[0] = 0;
    stride[0] = yStride;
    if (uvColInc == 2 && v == u + 1) {
        *format = C2D_COLOR_FORMAT_420_NV12;
        offset[1] = u - y;
        stride[1] = uvStride;
        *planes = 2;
    } else if (uvColInc == 2 && u == v + 1) {
        *format = C2D_COLOR_FORMAT_420_NV21;
        offset[1] = v - y;
        stride[1] = uvStride;
        *planes = 2;
    } else if (uvColInc == 1) {
        *format = C2D_COLOR_FORMAT_420_I420;
        offset[1] = u - y;
        offset[2] = v - y;
        stride[1] = stride[2] = uvStride;
        *planes = 3;
    } else {
        ALOGE("Unsupported target chroma layout");
        return false;
    }
    return true;
}

bool layoutFromMapping(C2GraphicBlock& dst, uint32_t* format, size_t offset[3],
                       int32_t stride[3], int* planes) {
    C2GraphicView view = dst.map().get();
    if (view.error() != C2_OK) {
        ALOGW("Cannot map the target (%d)", view.error());
        return false;
    }
    const C2PlanarLayout& layout = view.layout();
    if (layout.type != C2PlanarLayout::TYPE_YUV || layout.numPlanes < 3 ||
        layout.planes[C2PlanarLayout::PLANE_Y].allocatedDepth != 8) {
        ALOGE("The target is not 8-bit YUV");
        return false;
    }
    const C2PlaneInfo& yInfo = layout.planes[C2PlanarLayout::PLANE_Y];
    const C2PlaneInfo& uInfo = layout.planes[C2PlanarLayout::PLANE_U];
    const C2PlaneInfo& vInfo = layout.planes[C2PlanarLayout::PLANE_V];
    if (yInfo.colInc != 1 || uInfo.colInc != vInfo.colInc || uInfo.rowInc != vInfo.rowInc) {
        ALOGE("Unsupported target layout");
        return false;
    }
    return yuvLayout(reinterpret_cast<uintptr_t>(view.data()[C2PlanarLayout::PLANE_Y]),
                     reinterpret_cast<uintptr_t>(view.data()[C2PlanarLayout::PLANE_U]),
                     reinterpret_cast<uintptr_t>(view.data()[C2PlanarLayout::PLANE_V]),
                     yInfo.rowInc, uInfo.rowInc, uInfo.colInc, format, offset, stride, planes);
}

bool layoutFromGralloc(const C2GraphicBlock& dst, uint32_t* format, size_t offset[3],
                       int32_t stride[3], int* planes) {
    using aidl::android::hardware::graphics::common::PlaneLayoutComponentType;
    native_handle_t* raw = UnwrapNativeCodec2GrallocHandle(dst.handle());
    if (raw == nullptr) return false;
    if (private_handle_t::validate(raw) == 0) {
        const auto* priv = reinterpret_cast<const private_handle_t*>(raw);
        ALOGW("Target %dx%d (%dx%d) format 0x%x flags 0x%x usage 0x%" PRIx64 " size %u",
              priv->unaligned_width, priv->unaligned_height, priv->width, priv->height,
              priv->format, priv->flags, priv->usage, priv->size);
    }
    android::GraphicBufferMapper& mapper = android::GraphicBufferMapper::get();
    buffer_handle_t imported = nullptr;
    bool ok = false;
    if (mapper.importBufferNoValidate(raw, &imported) == android::OK) {
        std::vector<android::ui::PlaneLayout> layouts;
        if (mapper.getPlaneLayouts(imported, &layouts) == android::OK) {
            // Byte offsets of Y, Cb and Cr, with the strides that go with them.
            int64_t at[3] = {-1, -1, -1};
            int64_t rowInc[3] = {0, 0, 0};
            int64_t colInc[3] = {0, 0, 0};
            for (const auto& plane : layouts) {
                for (const auto& c : plane.components) {
                    int i = -1;
                    if (c.type.value == static_cast<int64_t>(PlaneLayoutComponentType::Y)) i = 0;
                    if (c.type.value == static_cast<int64_t>(PlaneLayoutComponentType::CB)) i = 1;
                    if (c.type.value == static_cast<int64_t>(PlaneLayoutComponentType::CR)) i = 2;
                    if (i < 0 || c.offsetInBits % 8 || plane.sampleIncrementInBits % 8) continue;
                    at[i] = plane.offsetInBytes + c.offsetInBits / 8;
                    rowInc[i] = plane.strideInBytes;
                    colInc[i] = plane.sampleIncrementInBits / 8;
                }
            }
            if (at[0] >= 0 && at[1] >= 0 && at[2] >= 0 && colInc[0] == 1 &&
                colInc[1] == colInc[2] && rowInc[1] == rowInc[2]) {
                ok = yuvLayout(at[0], at[1], at[2], rowInc[0], rowInc[1], colInc[1], format,
                               offset, stride, planes);
            } else {
                ALOGE("The target has no 8-bit YUV plane layout");
            }
        }
        mapper.freeBuffer(imported);
    }
    native_handle_delete(raw);
    return ok;
}

}  // namespace

bool UbwcConverter::IsRgbTarget(const C2GraphicBlock& dst) {
    native_handle_t* raw = UnwrapNativeCodec2GrallocHandle(dst.handle());
    if (raw == nullptr) return false;
    bool rgb = false;
    if (private_handle_t::validate(raw) == 0) {
        switch (reinterpret_cast<const private_handle_t*>(raw)->format) {
        case HAL_PIXEL_FORMAT_RGBA_8888:
        case HAL_PIXEL_FORMAT_RGBX_8888:
        case HAL_PIXEL_FORMAT_RGB_888:
        case HAL_PIXEL_FORMAT_RGB_565:
        case HAL_PIXEL_FORMAT_BGRA_8888:
        case HAL_PIXEL_FORMAT_RGBA_1010102:
        case HAL_PIXEL_FORMAT_RGBA_FP16:
            rgb = true;
            break;
        default:
            break;
        }
    }
    native_handle_delete(raw);
    return rgb;
}

bool UbwcConverter::targetLayout(C2GraphicBlock& dst, uint32_t* format, size_t offset[3],
                                 int32_t stride[3], int* planes) {
    if (layoutFromMapping(dst, format, offset, stride, planes)) return true;
    if (!layoutFromGralloc(dst, format, offset, stride, planes)) {
        ALOGE("Cannot find the target's layout");
        return false;
    }
    ALOGI("Target layout from gralloc: format 0x%x, chroma at %zu", *format, offset[1]);
    return true;
}

bool UbwcConverter::convert(const C2ConstGraphicBlock& src, bool tenBit, bool interlaced,
                            bool bob, C2GraphicBlock& dst) {
    std::lock_guard<std::mutex> lock(gBlitLock);
    const uint32_t width = src.width();
    const uint32_t height = src.height();
    if (dst.width() < width || dst.height() < height) {
        ALOGE("Target %ux%u is smaller than the frame %ux%u", dst.width(), dst.height(), width,
              height);
        return false;
    }
    // Venus 10-bit UBWC has no field layout.
    if (tenBit && interlaced) {
        ALOGE("Interlaced 10-bit UBWC frames are not supported");
        return false;
    }

    // The target's layout, from its CPU mapping or, for a buffer that cannot
    // be locked for the CPU, from its gralloc plane layouts.
    uint32_t yuvFormat;
    size_t offset[3];
    int32_t stride[3];
    int planes;
    if (!targetLayout(dst, &yuvFormat, offset, stride, &planes)) return false;

    MappedBuffer srcBuf(src.handle(), PROT_READ);
    MappedBuffer dstBuf(dst.handle(), PROT_READ | PROT_WRITE);
    if (!srcBuf.valid() || !dstBuf.valid()) {
        ALOGE("Cannot map the buffers");
        return false;
    }
    void* srcGpu = nullptr;
    void* dstGpu = nullptr;
    if (mApi->mapAddr(srcBuf.fd(), srcBuf.base(), srcBuf.size(), 0, 0, &srcGpu) !=
                C2D_STATUS_OK ||
        mApi->mapAddr(dstBuf.fd(), dstBuf.base(), dstBuf.size(), 0, 0, &dstGpu) !=
                C2D_STATUS_OK) {
        ALOGE("c2dMapAddr failed");
        if (srcGpu) mApi->unmapAddr(srcGpu);
        return false;
    }
    auto srcPhys = [&](size_t off) {
        return static_cast<void*>(static_cast<uint8_t*>(srcGpu) + off);
    };
    auto dstPhys = [&](size_t off) {
        return static_cast<void*>(static_cast<uint8_t*>(dstGpu) + off);
    };

    // An interlaced frame holds a top and a bottom field image, each laid out
    // as a UBWC frame of half the height: Y metadata, Y, UV metadata, UV.
    const unsigned int colorFmt = tenBit ? COLOR_FMT_NV12_BPP10_UBWC : COLOR_FMT_NV12_UBWC;
    const uint32_t fields = interlaced ? 2 : 1;
    // Fields drawn: a bob deinterlace draws the top one only.
    const uint32_t drawn = interlaced && !bob ? 2 : 1;
    const uint32_t fieldHeight = interlaced ? (height + 1) >> 1 : height;
    const size_t yMeta = MSM_MEDIA_ALIGN(VENUS_Y_META_STRIDE(colorFmt, width) *
                                                 VENUS_Y_META_SCANLINES(colorFmt, fieldHeight),
                                         4096);
    const size_t yData = MSM_MEDIA_ALIGN(
            VENUS_Y_STRIDE(colorFmt, width) * VENUS_Y_SCANLINES(colorFmt, fieldHeight), 4096);
    const size_t uvMeta = MSM_MEDIA_ALIGN(VENUS_UV_META_STRIDE(colorFmt, width) *
                                                  VENUS_UV_META_SCANLINES(colorFmt, fieldHeight),
                                          4096);
    const size_t uvData = MSM_MEDIA_ALIGN(
            VENUS_UV_STRIDE(colorFmt, width) * VENUS_UV_SCANLINES(colorFmt, fieldHeight), 4096);
    const size_t fieldSize = yMeta + yData + uvMeta + uvData;
    if (fieldSize * fields > srcBuf.size()) {
        ALOGE("UBWC frame (%zu bytes) larger than its buffer (%zu)", fieldSize * fields,
              srcBuf.size());
        mApi->unmapAddr(dstGpu);
        mApi->unmapAddr(srcGpu);
        return false;
    }

    bool ok = true;
    for (uint32_t field = 0; field < drawn && ok; field++) {
        C2D_YUV_SURFACE_DEF srcDef = {};
        srcDef.format = (tenBit ? C2D_COLOR_FORMAT_420_TP10 : C2D_COLOR_FORMAT_420_NV12) |
                        C2D_FORMAT_UBWC_COMPRESSED;
        srcDef.width = width;
        srcDef.height = fieldHeight;
        const size_t srcY = field * fieldSize;
        const size_t srcUv = srcY + yMeta + yData;
        srcDef.plane0 = srcBuf.base() + srcY;
        srcDef.phys0 = srcPhys(srcY);
        srcDef.stride0 = VENUS_Y_STRIDE(colorFmt, width);
        srcDef.plane1 = srcBuf.base() + srcUv;
        srcDef.phys1 = srcPhys(srcUv);
        srcDef.stride1 = VENUS_UV_STRIDE(colorFmt, width);

        // A woven field goes to every other line of the target, the bottom
        // one starting a line down. A bob field fills the whole target.
        const uint32_t dstHeight = drawn == 2 ? fieldHeight : height;
        C2D_YUV_SURFACE_DEF dstDef = {};
        dstDef.format = yuvFormat;
        dstDef.width = width;
        dstDef.height = dstHeight;
        size_t off[3];
        int32_t st[3];
        for (int p = 0; p < planes; p++) {
            off[p] = offset[p] + field * stride[p];
            st[p] = stride[p] * drawn;
        }
        dstDef.plane0 = dstBuf.base() + off[0];
        dstDef.phys0 = dstPhys(off[0]);
        dstDef.stride0 = st[0];
        dstDef.plane1 = dstBuf.base() + off[1];
        dstDef.phys1 = dstPhys(off[1]);
        dstDef.stride1 = st[1];
        if (planes == 3) {
            dstDef.plane2 = dstBuf.base() + off[2];
            dstDef.phys2 = dstPhys(off[2]);
            dstDef.stride2 = st[2];
        }

        const auto type = static_cast<C2D_SURFACE_TYPE>(C2D_SURFACE_YUV_HOST |
                                                        C2D_SURFACE_WITH_PHYS);
        uint32 srcId = 0, dstId = 0;
        if (mApi->createSurface(&srcId, C2D_SOURCE, type, &srcDef) != C2D_STATUS_OK ||
            mApi->createSurface(&dstId, C2D_TARGET, type, &dstDef) != C2D_STATUS_OK) {
            ALOGE("c2dCreateSurface failed");
            ok = false;
        } else {
            C2D_OBJECT object = {};
            object.surface_id = srcId;
            // A bob field is stretched bilinearly; everything else is a 1:1 copy.
            object.config_mask = C2D_SOURCE_RECT_BIT | C2D_TARGET_RECT_BIT |
                                 (dstHeight == fieldHeight ? C2D_NO_BILINEAR_BIT : 0) |
                                 C2D_NO_ANTIALIASING_BIT | C2D_ALPHA_BLEND_NONE;
            object.source_rect.width = width << 16;
            object.source_rect.height = fieldHeight << 16;
            object.target_rect.width = width << 16;
            object.target_rect.height = dstHeight << 16;
            if (mApi->draw(dstId, C2D_TARGET_ROTATE_0, nullptr, 0, 0, &object, 1) !=
                C2D_STATUS_OK) {
                ALOGE("c2dDraw failed (%ux%u %s field %u)", width, fieldHeight,
                      tenBit ? "TP10" : "NV12", field);
                ok = false;
            } else {
                mApi->finish(dstId);
            }
        }
        if (dstId) mApi->destroySurface(dstId);
        if (srcId) mApi->destroySurface(srcId);
    }

    mApi->unmapAddr(dstGpu);
    mApi->unmapAddr(srcGpu);
    return ok;
}

bool UbwcConverter::convertRgba(const C2ConstGraphicBlock& src, int dstFd, uint8_t* dst,
                                size_t dstSize, uint32_t stride, uint32_t scanlines) {
    std::lock_guard<std::mutex> lock(gBlitLock);
    const uint32_t width = src.width();
    const uint32_t height = src.height();
    if (stride < width || scanlines < height ||
        static_cast<size_t>(stride) * scanlines * 3 / 2 > dstSize) {
        ALOGE("NV12 target (stride %u, %u scanlines, %zu bytes) too small for %ux%u", stride,
              scanlines, dstSize, width, height);
        return false;
    }
    // The row pitch is the width gralloc aligned the buffer to.
    native_handle_t* raw = UnwrapNativeCodec2GrallocHandle(src.handle());
    if (raw == nullptr) return false;
    int alignedWidth = 0;
    if (private_handle_t::validate(raw) == 0) {
        alignedWidth = reinterpret_cast<const private_handle_t*>(raw)->width;
    }
    native_handle_delete(raw);
    if (alignedWidth < static_cast<int>(width)) {
        ALOGE("UBWC RGBA source of aligned width %d for a %u-wide frame", alignedWidth, width);
        return false;
    }

    MappedBuffer srcBuf(src.handle(), PROT_READ);
    if (!srcBuf.valid()) {
        ALOGE("Cannot map the UBWC RGBA source");
        return false;
    }
    void* srcGpu = nullptr;
    void* dstGpu = nullptr;
    if (mApi->mapAddr(srcBuf.fd(), srcBuf.base(), srcBuf.size(), 0, 0, &srcGpu) !=
                C2D_STATUS_OK ||
        mApi->mapAddr(dstFd, dst, dstSize, 0, 0, &dstGpu) != C2D_STATUS_OK) {
        ALOGE("c2dMapAddr failed");
        if (srcGpu) mApi->unmapAddr(srcGpu);
        return false;
    }
    const size_t chroma = static_cast<size_t>(stride) * scanlines;

    // C2D 8888_RGBA with SWAP_ENDIANNESS: bytes R,G,B,A, as gralloc's RGBA_8888.
    C2D_RGB_SURFACE_DEF srcDef = {};
    srcDef.format = C2D_COLOR_FORMAT_8888_RGBA | C2D_FORMAT_SWAP_ENDIANNESS |
                    C2D_FORMAT_DISABLE_ALPHA | C2D_FORMAT_UBWC_COMPRESSED;
    srcDef.width = width;
    srcDef.height = height;
    srcDef.buffer = srcBuf.base();
    srcDef.phys = srcGpu;
    srcDef.stride = alignedWidth * 4;

    C2D_YUV_SURFACE_DEF dstDef = {};
    dstDef.format = C2D_COLOR_FORMAT_420_NV12;
    dstDef.width = width;
    dstDef.height = height;
    dstDef.plane0 = dst;
    dstDef.phys0 = dstGpu;
    dstDef.stride0 = stride;
    dstDef.plane1 = dst + chroma;
    dstDef.phys1 = static_cast<uint8_t*>(dstGpu) + chroma;
    dstDef.stride1 = stride;

    bool ok = false;
    uint32 srcId = 0, dstId = 0;
    if (mApi->createSurface(&srcId, C2D_SOURCE,
                            static_cast<C2D_SURFACE_TYPE>(C2D_SURFACE_RGB_HOST |
                                                          C2D_SURFACE_WITH_PHYS),
                            &srcDef) != C2D_STATUS_OK ||
        mApi->createSurface(&dstId, C2D_TARGET,
                            static_cast<C2D_SURFACE_TYPE>(C2D_SURFACE_YUV_HOST |
                                                          C2D_SURFACE_WITH_PHYS),
                            &dstDef) != C2D_STATUS_OK) {
        ALOGE("c2dCreateSurface failed");
    } else {
        C2D_OBJECT object = {};
        object.surface_id = srcId;
        object.config_mask = C2D_SOURCE_RECT_BIT | C2D_TARGET_RECT_BIT | C2D_NO_BILINEAR_BIT |
                             C2D_NO_ANTIALIASING_BIT | C2D_ALPHA_BLEND_NONE;
        object.source_rect.width = width << 16;
        object.source_rect.height = height << 16;
        object.target_rect.width = width << 16;
        object.target_rect.height = height << 16;
        if (mApi->draw(dstId, C2D_TARGET_ROTATE_0, nullptr, 0, 0, &object, 1) != C2D_STATUS_OK) {
            ALOGE("c2dDraw failed (%ux%u UBWC RGBA)", width, height);
        } else {
            mApi->finish(dstId);
            ok = true;
        }
    }
    if (dstId) mApi->destroySurface(dstId);
    if (srcId) mApi->destroySurface(srcId);
    mApi->unmapAddr(dstGpu);
    mApi->unmapAddr(srcGpu);
    return ok;
}

}  // namespace android
