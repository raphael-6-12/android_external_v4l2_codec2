// Copyright 2026 The LineageOS Project
// SPDX-License-Identifier: BSD-3-Clause

#ifndef ANDROID_V4L2_CODEC2_COMPONENTS_ENCODE_INPUT_CONVERTER_H
#define ANDROID_V4L2_CODEC2_COMPONENTS_ENCODE_INPUT_CONVERTER_H

#include <stdint.h>

#include <memory>
#include <optional>
#include <vector>

#include <C2Buffer.h>
#include <ui/Size.h>

#include <v4l2_codec2/components/UbwcConverter.h>
#include <v4l2_codec2/components/VideoEncoder.h>

namespace android {

// Gets input frames into the one layout the encoder node reads: single-plane NV12 with the
// device's stride and scanlines (|VideoEncoder::InputLayout|).
//
// A frame that is already laid out that way goes to the device as it is. Anything else - NV12 with
// another stride or chroma offset, NV21, planar YUV 4:2:0, RGBA/RGBX/BGRA - is copied or converted
// with libyuv into one of a ring of staging buffers, one per device input buffer. Compressed
// (UBWC) RGBA, which the device cannot take, is converted on the GPU (UbwcConverter).
class EncodeInputConverter {
public:
    enum class Path {
        DIRECT,   // the block's own buffer
        NV12,     // copy, NV12 in another layout
        NV21,     // swap chroma
        I420,     // planar to semi-planar (U before V)
        YV12,     // planar to semi-planar (V before U)
        ABGR,     // RGBA/RGBX bytes, BT.601 limited range
        ARGB,     // BGRA bytes
        UBWC_RGBA,  // compressed RGBA/RGBX, BT.601 limited range, on the GPU
    };

    // A frame as the device should read it.
    struct Frame {
        int fd = -1;
        uint32_t offset = 0;  // where the luma starts in |fd|
    };

    static std::unique_ptr<EncodeInputConverter> create(const VideoEncoder::InputLayout& layout,
                                                        const ui::Size& visibleSize,
                                                        size_t bufferCount);

    // Whether |block| is a UBWC (compressed) YUV gralloc buffer, which the CPU cannot read.
    static bool isUbwc(const C2ConstGraphicBlock& block);
    // Whether |block| is a UBWC RGBA/RGBX gralloc buffer, which only the GPU can read.
    static bool isUbwcRgba(const C2ConstGraphicBlock& block);

    // Chooses the path from the first input block. Returns false if the format is not handled.
    bool choosePath(const C2ConstGraphicBlock& block);
    Path path() const { return mPath; }

    // Whether a staging buffer is free (always true on the direct path).
    bool isReady() const;
    // Prepares |block| for frame |index|. On the direct path |frame| refers to the block itself.
    c2_status_t prepare(const C2ConstGraphicBlock& block, uint64_t index, Frame* frame);
    // The device is done with frame |index|.
    void release(uint64_t index);
    // All staging buffers are free again (after a flush).
    void releaseAll();

private:
    EncodeInputConverter(const VideoEncoder::InputLayout& layout, const ui::Size& visibleSize,
                         size_t bufferCount)
          : mLayout(layout), mVisibleSize(visibleSize), mBufferCount(bufferCount) {}

    bool allocateStaging();
    c2_status_t convert(const C2ConstGraphicBlock& block, uint8_t* dst);

    struct Slot {
        std::shared_ptr<C2LinearBlock> block;
        std::optional<C2WriteView> view;
        int fd = -1;
        std::optional<uint64_t> index;  // the frame using it
    };

    const VideoEncoder::InputLayout mLayout;
    const ui::Size mVisibleSize;
    const size_t mBufferCount;
    Path mPath = Path::DIRECT;
    std::shared_ptr<UbwcConverter> mGpu;  // the UBWC_RGBA path's converter
    uint32_t mDirectOffset = 0;
    std::vector<Slot> mSlots;
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_COMPONENTS_ENCODE_INPUT_CONVERTER_H
