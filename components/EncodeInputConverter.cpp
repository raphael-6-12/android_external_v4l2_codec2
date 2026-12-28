// Copyright 2026 The LineageOS Project
// SPDX-License-Identifier: BSD-3-Clause

//#define LOG_NDEBUG 0
#define LOG_TAG "EncodeInputConverter"

#include <v4l2_codec2/components/EncodeInputConverter.h>

#include <inttypes.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <system/graphics.h>

#include <C2AllocatorGralloc.h>
#include <C2PlatformSupport.h>
#include <gr_priv_handle.h>
#include <libyuv.h>
#include <log/log.h>

#include <v4l2_codec2/common/FormatConverter.h>

namespace android {

namespace {

const char* pathName(EncodeInputConverter::Path path) {
    switch (path) {
    case EncodeInputConverter::Path::DIRECT:
        return "direct";
    case EncodeInputConverter::Path::NV12:
        return "NV12 copy";
    case EncodeInputConverter::Path::NV21:
        return "NV21 to NV12";
    case EncodeInputConverter::Path::I420:
        return "I420 to NV12";
    case EncodeInputConverter::Path::YV12:
        return "YV12 to NV12";
    case EncodeInputConverter::Path::ABGR:
        return "RGBA to NV12";
    case EncodeInputConverter::Path::ARGB:
        return "BGRA to NV12";
    case EncodeInputConverter::Path::UBWC_RGBA:
        return "UBWC RGBA to NV12 on the GPU";
    }
    return "?";
}

void dmaBufSync(int fd, uint64_t flags) {
    struct dma_buf_sync sync = {.flags = flags};
    if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) != 0) ALOGW("DMA_BUF_IOCTL_SYNC failed: %d", errno);
}

}  // namespace

// static
std::unique_ptr<EncodeInputConverter> EncodeInputConverter::create(
        const VideoEncoder::InputLayout& layout, const ui::Size& visibleSize, size_t bufferCount) {
    if (layout.stride == 0 || layout.scanlines == 0 || layout.sizeImage == 0) {
        ALOGE("No input layout from the device");
        return nullptr;
    }
    return std::unique_ptr<EncodeInputConverter>(
            new EncodeInputConverter(layout, visibleSize, std::max<size_t>(bufferCount, 2)));
}

// static
bool EncodeInputConverter::isUbwc(const C2ConstGraphicBlock& block) {
    native_handle_t* handle = UnwrapNativeCodec2GrallocHandle(block.handle());
    if (handle == nullptr) return false;
    bool ubwc = false;
    if (private_handle_t::validate(handle) == 0) {
        const auto* ph = reinterpret_cast<const private_handle_t*>(handle);
        const bool rgb = ph->format == HAL_PIXEL_FORMAT_RGBA_8888 ||
                         ph->format == HAL_PIXEL_FORMAT_RGBX_8888 ||
                         ph->format == HAL_PIXEL_FORMAT_BGRA_8888;
        ubwc = !rgb && (ph->flags & (private_handle_t::PRIV_FLAGS_UBWC_ALIGNED |
                                     private_handle_t::PRIV_FLAGS_UBWC_ALIGNED_PI));
        if (ubwc) ALOGI("UBWC input: format %#x, %d bytes", ph->format, ph->size);
    }
    native_handle_delete(handle);
    return ubwc;
}

// static
bool EncodeInputConverter::isUbwcRgba(const C2ConstGraphicBlock& block) {
    native_handle_t* handle = UnwrapNativeCodec2GrallocHandle(block.handle());
    if (handle == nullptr) return false;
    bool ubwcRgba = false;
    if (private_handle_t::validate(handle) == 0) {
        const auto* ph = reinterpret_cast<const private_handle_t*>(handle);
        ubwcRgba = (ph->format == HAL_PIXEL_FORMAT_RGBA_8888 ||
                    ph->format == HAL_PIXEL_FORMAT_RGBX_8888) &&
                   (ph->flags & (private_handle_t::PRIV_FLAGS_UBWC_ALIGNED |
                                 private_handle_t::PRIV_FLAGS_UBWC_ALIGNED_PI));
    }
    native_handle_delete(handle);
    return ubwcRgba;
}

bool EncodeInputConverter::choosePath(const C2ConstGraphicBlock& block) {
    if (mLayout.ubwc) {
        // The device reads the compressed frame as it is: it must be the size it expects.
        const C2Handle* handle = block.handle();
        const off_t size = (handle && handle->numFds > 0) ? lseek(handle->data[0], 0, SEEK_END)
                                                         : -1;
        if (size < static_cast<off_t>(mLayout.sizeImage)) {
            ALOGE("UBWC input of %jd bytes, the device reads %u", static_cast<intmax_t>(size),
                  mLayout.sizeImage);
            return false;
        }
        mPath = Path::DIRECT;
        mDirectOffset = 0;
        ALOGI("input %ux%u UBWC NV12 -> DIRECT", mVisibleSize.width, mVisibleSize.height);
        return true;
    }
    if (isUbwcRgba(block)) {
        // Adreno compresses what it renders into the input Surface when the consumer does not
        // read it with the CPU (slow motion needs that), and Venus takes no compressed RGBA:
        // the GPU decompresses and converts it.
        mGpu = UbwcConverter::Get();
        if (!mGpu) {
            ALOGE("UBWC RGBA input needs the GPU converter (libC2D2)");
            return false;
        }
        UbwcConverter::Warm(/*wait=*/true);
        mPath = Path::UBWC_RGBA;
        ALOGI("input %ux%u -> %s", mVisibleSize.width, mVisibleSize.height, pathName(mPath));
        return allocateStaging();
    }
    const uint32_t w = mVisibleSize.width;
    const uint32_t h = mVisibleSize.height;
    const C2GraphicView view = block.map().get();
    if (view.error() != C2_OK) {
        ALOGE("Cannot map the first input block (%d)", view.error());
        return false;
    }
    const C2PlanarLayout& layout = view.layout();
    if (layout.type == C2PlanarLayout::TYPE_YUV && layout.numPlanes >= 3) {
        const C2PlaneInfo& yp = layout.planes[C2PlanarLayout::PLANE_Y];
        const C2PlaneInfo& up = layout.planes[C2PlanarLayout::PLANE_U];
        const C2PlaneInfo& vp = layout.planes[C2PlanarLayout::PLANE_V];
        const uint8_t* y = view.data()[C2PlanarLayout::PLANE_Y];
        const ptrdiff_t uOff = view.data()[C2PlanarLayout::PLANE_U] - y;
        const ptrdiff_t vOff = view.data()[C2PlanarLayout::PLANE_V] - y;
        const bool semiPlanar = up.colInc == 2 && vp.colInc == 2 && up.rowInc == vp.rowInc;
        const bool nv12 = semiPlanar && vOff == uOff + 1;
        const bool nv21 = semiPlanar && uOff == vOff + 1;
        const bool planar = up.colInc == 1 && vp.colInc == 1;
        const bool venus = nv12 && yp.rowInc == static_cast<int32_t>(mLayout.stride) &&
                           up.rowInc == static_cast<int32_t>(mLayout.stride) &&
                           uOff == static_cast<ptrdiff_t>(mLayout.stride) * mLayout.scanlines;
        // The device reads sizeImage bytes from the luma start.
        bool bigEnough = false;
        const C2Handle* handle = block.handle();
        if (venus && handle && handle->numFds > 0) {
            off_t size = lseek(handle->data[0], 0, SEEK_END);
            bigEnough = size >= static_cast<off_t>(mLayout.sizeImage);
        }
        if (venus && bigEnough) {
            mPath = Path::DIRECT;
        } else if (nv12) {
            mPath = Path::NV12;
        } else if (nv21) {
            mPath = Path::NV21;
        } else if (planar) {
            mPath = uOff < vOff ? Path::I420 : Path::YV12;
        } else {
            ALOGE("Unsupported YUV input layout (colInc %d/%d)", up.colInc, vp.colInc);
            return false;
        }
        ALOGI("input %ux%u YUV: y stride %d, uv stride %d, u at %td, v at %td; device wants "
              "stride %u, scanlines %u -> %s",
              w, h, yp.rowInc, up.rowInc, uOff, vOff, mLayout.stride, mLayout.scanlines,
              pathName(mPath));
    } else if (layout.type == C2PlanarLayout::TYPE_RGB || layout.type == C2PlanarLayout::TYPE_RGBA) {
        const uint8_t* r = view.data()[C2PlanarLayout::PLANE_R];
        const uint8_t* b = view.data()[C2PlanarLayout::PLANE_B];
        mPath = r < b ? Path::ABGR : Path::ARGB;
        ALOGI("input %ux%u RGB (stride %d) -> %s", w, h,
              layout.planes[C2PlanarLayout::PLANE_R].rowInc, pathName(mPath));
    } else if (layout.type == C2PlanarLayout::TYPE_UNKNOWN) {
        // IMPLEMENTATION_DEFINED backed by RGBX.
        mPath = Path::ABGR;
        ALOGI("input %ux%u implementation-defined, read as RGBX", w, h);
    } else {
        ALOGE("Unsupported input layout type %u", static_cast<uint32_t>(layout.type));
        return false;
    }
    if (mPath != Path::DIRECT && !allocateStaging()) return false;
    return true;
}

bool EncodeInputConverter::allocateStaging() {
    std::shared_ptr<C2BlockPool> pool;
    c2_status_t status = GetCodec2BlockPool(C2BlockPool::BASIC_LINEAR, nullptr, &pool);
    if (status != C2_OK || !pool) {
        ALOGE("No linear block pool (%d)", status);
        return false;
    }
    mSlots.resize(mBufferCount);
    for (Slot& slot : mSlots) {
        status = pool->fetchLinearBlock(
                mLayout.sizeImage, C2MemoryUsage(C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE),
                &slot.block);
        if (status != C2_OK || !slot.block) {
            ALOGE("Cannot allocate a %u-byte staging buffer (%d)", mLayout.sizeImage, status);
            mSlots.clear();
            return false;
        }
        slot.view.emplace(slot.block->map().get());
        if (slot.view->error() != C2_OK) {
            ALOGE("Cannot map a staging buffer (%d)", slot.view->error());
            mSlots.clear();
            return false;
        }
        slot.fd = slot.block->handle()->data[0];
        // Padding stays black: chroma 128, luma 16 is not needed as it is cropped away.
        memset(slot.view->data(), 0, mLayout.sizeImage);
    }
    ALOGI("%zu staging buffers of %u bytes", mSlots.size(), mLayout.sizeImage);
    return true;
}

bool EncodeInputConverter::isReady() const {
    if (mPath == Path::DIRECT) return true;
    for (const Slot& slot : mSlots) {
        if (!slot.index) return true;
    }
    return false;
}

c2_status_t EncodeInputConverter::prepare(const C2ConstGraphicBlock& block, uint64_t index,
                                          Frame* frame) {
    if (mPath == Path::DIRECT) {
        const C2Handle* handle = block.handle();
        if (!handle || handle->numFds < 1) return C2_CORRUPTED;
        frame->fd = handle->data[0];
        frame->offset = mDirectOffset;
        return C2_OK;
    }
    for (Slot& slot : mSlots) {
        if (slot.index) continue;
        if (mPath == Path::UBWC_RGBA) {
            // libC2D2 does the cache maintenance around the GPU's writes.
            if (!mGpu->convertRgba(block, slot.fd, slot.view->data(), mLayout.sizeImage,
                                   mLayout.stride, mLayout.scanlines)) {
                return C2_CORRUPTED;
            }
            slot.index = index;
            frame->fd = slot.fd;
            frame->offset = 0;
            return C2_OK;
        }
        dmaBufSync(slot.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
        c2_status_t status = convert(block, slot.view->data());
        dmaBufSync(slot.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
        if (status != C2_OK) return status;
        slot.index = index;
        frame->fd = slot.fd;
        frame->offset = 0;
        return C2_OK;
    }
    ALOGE("No free staging buffer");
    return C2_NO_MEMORY;
}

c2_status_t EncodeInputConverter::convert(const C2ConstGraphicBlock& block, uint8_t* dstY) {
    const int w = mVisibleSize.width;
    const int h = mVisibleSize.height;
    const int dstStride = mLayout.stride;
    uint8_t* dstUV = dstY + static_cast<size_t>(mLayout.stride) * mLayout.scanlines;

    const C2GraphicView view = block.map().get();
    if (view.error() != C2_OK) {
        ALOGE("Cannot map the input block (%d)", view.error());
        return C2_CORRUPTED;
    }
    const C2PlanarLayout& layout = view.layout();
    int rc = 0;
    switch (mPath) {
    case Path::NV12:
    case Path::NV21:
    case Path::I420:
    case Path::YV12: {
        const uint8_t* y = view.data()[C2PlanarLayout::PLANE_Y];
        const uint8_t* u = view.data()[C2PlanarLayout::PLANE_U];
        const uint8_t* v = view.data()[C2PlanarLayout::PLANE_V];
        const int yStride = layout.planes[C2PlanarLayout::PLANE_Y].rowInc;
        const int uStride = layout.planes[C2PlanarLayout::PLANE_U].rowInc;
        const int vStride = layout.planes[C2PlanarLayout::PLANE_V].rowInc;
        if (mPath == Path::NV12) {
            libyuv::CopyPlane(y, yStride, dstY, dstStride, w, h);
            libyuv::CopyPlane(u, uStride, dstUV, dstStride, (w + 1) & ~1, (h + 1) / 2);
        } else if (mPath == Path::NV21) {
            rc = libyuv::NV21ToNV12(y, yStride, v, vStride, dstY, dstStride, dstUV, dstStride, w,
                                    h);
        } else {
            rc = libyuv::I420ToNV12(y, yStride, u, uStride, v, vStride, dstY, dstStride, dstUV,
                                    dstStride, w, h);
        }
        break;
    }
    case Path::ABGR:
    case Path::ARGB: {
        const uint8_t* src = nullptr;
        int srcStride = 0;
        std::unique_ptr<ImplDefinedToRGBXMap> idMap;
        if (layout.type == C2PlanarLayout::TYPE_UNKNOWN) {
            idMap = ImplDefinedToRGBXMap::create(block);
            if (!idMap) {
                ALOGE("Cannot map implementation-defined RGBX input");
                return C2_CORRUPTED;
            }
            src = idMap->addr();
            srcStride = idMap->rowInc();
        } else {
            const uint8_t* r = view.data()[C2PlanarLayout::PLANE_R];
            const uint8_t* b = view.data()[C2PlanarLayout::PLANE_B];
            src = std::min(r, b);
            srcStride = layout.planes[C2PlanarLayout::PLANE_R].rowInc;
        }
        // libyuv names formats by word order: ABGR is R,G,B,A in memory, ARGB is B,G,R,A.
        rc = (mPath == Path::ABGR ? libyuv::ABGRToNV12 : libyuv::ARGBToNV12)(
                src, srcStride, dstY, dstStride, dstUV, dstStride, w, h);
        break;
    }
    case Path::DIRECT:
    case Path::UBWC_RGBA:
        return C2_CORRUPTED;
    }
    if (rc != 0) {
        ALOGE("libyuv conversion (%s) failed: %d", pathName(mPath), rc);
        return C2_CORRUPTED;
    }
    return C2_OK;
}

void EncodeInputConverter::release(uint64_t index) {
    for (Slot& slot : mSlots) {
        if (slot.index && *slot.index == index) {
            slot.index.reset();
            return;
        }
    }
}

void EncodeInputConverter::releaseAll() {
    for (Slot& slot : mSlots) slot.index.reset();
}

}  // namespace android
