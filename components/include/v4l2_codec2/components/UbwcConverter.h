// Copyright 2026 ergdevops
// SPDX-License-Identifier: BSD-3-Clause

#ifndef ANDROID_V4L2_CODEC2_COMPONENTS_UBWC_CONVERTER_H
#define ANDROID_V4L2_CODEC2_COMPONENTS_UBWC_CONVERTER_H

#include <memory>

#include <C2Buffer.h>

namespace android {

// Copies Venus UBWC frames (NV12 or 10-bit TP10) into linear 8-bit YUV 4:2:0
// blocks with the C2D blit API (libC2D2.so), for clients that read the frames
// of a stream the decoder only outputs in UBWC (interlaced H.264, MPEG-2).
// An interlaced frame holds its two fields as separate UBWC images; they are
// woven into alternate lines of the target.
class UbwcConverter {
public:
    // The converter of this process, or nullptr if libC2D2.so is unavailable.
    // It stays loaded: setting up the GPU path takes seconds.
    static std::shared_ptr<UbwcConverter> Get();
    // Sets up the GPU path once per process with a small blit, in the
    // background. |wait| blocks until it is done, so that the first frame of a
    // stream that needs the converter is not seconds late.
    static void Warm(bool wait);
    ~UbwcConverter();

    // |dst| is CPU-mappable, as wide and high as |src|. The two fields of an
    // interlaced frame are woven, or with |bob| the top field alone is scaled to
    // the full height (qti-ext-dec-deinterlace).
    bool convert(const C2ConstGraphicBlock& src, bool tenBit, bool interlaced, bool bob,
                 C2GraphicBlock& dst);

    // Converts a UBWC RGBA/RGBX frame - what Adreno renders into a video encoder's input
    // Surface when nothing reads it with the CPU - to BT.601 limited-range NV12, the alpha
    // ignored. |dst| is a CPU mapping of the first |dstSize| bytes of dma-buf |dstFd|: luma
    // rows |stride| bytes apart, the chroma plane from |stride| * |scanlines|.
    bool convertRgba(const C2ConstGraphicBlock& src, int dstFd, uint8_t* dst, size_t dstSize,
                     uint32_t stride, uint32_t scanlines);

    // Whether |dst| holds RGB pixels: no YUV frame can be copied into it.
    static bool IsRgbTarget(const C2GraphicBlock& dst);

private:
    struct Api;
    static std::unique_ptr<UbwcConverter> Create();
    static void WarmUp();
    // Where the planes of a linear YUV target are, for C2D.
    static bool targetLayout(C2GraphicBlock& dst, uint32_t* format, size_t offset[3],
                             int32_t stride[3], int* planes);
    explicit UbwcConverter(std::unique_ptr<Api> api);

    const std::unique_ptr<Api> mApi;
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_COMPONENTS_UBWC_CONVERTER_H
