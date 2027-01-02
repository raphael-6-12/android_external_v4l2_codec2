// Copyright 2023 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_COMPONENTS_ENCODE_INTERFACE_H
#define ANDROID_V4L2_CODEC2_COMPONENTS_ENCODE_INTERFACE_H

#include <optional>
#include <vector>

#include <C2.h>
#include <C2Buffer.h>
#include <C2Config.h>
#include <ui/Size.h>
#include <util/C2InterfaceHelper.h>

#include <v4l2_codec2/common/Common.h>
#include <v4l2_codec2/common/EncodeHelpers.h>
#include <v4l2_codec2/components/VideoEncoder.h>

namespace media {
class V4L2Device;
};

namespace android {

// Vendor parameters, with the names and fields of the QTI Codec2 encoders
// ("vendor.qti-ext-enc-*"), so clients written for those keep working.
enum : uint32_t {
    kParamIndexV4L2EncSlice = C2Param::TYPE_INDEX_VENDOR_START + 0x1102,
    kParamIndexV4L2EncLtrCount = C2Param::TYPE_INDEX_VENDOR_START + 0x1104,
    kParamIndexV4L2EncLtr = C2Param::TYPE_INDEX_VENDOR_START + 0x1105,
    kParamIndexV4L2EncEntropy = C2Param::TYPE_INDEX_VENDOR_START + 0x110C,
    kParamIndexV4L2EncInitQp = C2Param::TYPE_INDEX_VENDOR_START + 0x110D,
    kParamIndexV4L2EncVbvDelay = C2Param::TYPE_INDEX_VENDOR_START + 0x111B,
    kParamIndexV4L2EncFrameQp = C2Param::TYPE_INDEX_VENDOR_START + 0x1120,
};

struct C2V4L2EncSliceStruct {
    int32_t spacing;
    C2V4L2EncSliceStruct(int32_t spacing_ = 0) : spacing(spacing_) {}
    DEFINE_AND_DESCRIBE_C2STRUCT(V4L2EncSlice)
    C2FIELD(spacing, "spacing")
};

struct C2V4L2EncLtrCountStruct {
    int32_t numLtrFrames;
    C2V4L2EncLtrCountStruct(int32_t count_ = 0) : numLtrFrames(count_) {}
    DEFINE_AND_DESCRIBE_C2STRUCT(V4L2EncLtrCount)
    C2FIELD(numLtrFrames, "num-ltr-frames")
};

struct C2V4L2EncLtrStruct {
    int32_t markFrame;
    int32_t useFrame;
    C2V4L2EncLtrStruct(int32_t mark_ = -1, int32_t use_ = -1) : markFrame(mark_), useFrame(use_) {}
    DEFINE_AND_DESCRIBE_C2STRUCT(V4L2EncLtr)
    C2FIELD(markFrame, "mark-frame")
    C2FIELD(useFrame, "use-frame")
};

struct C2V4L2EncInitQpStruct {
    int32_t qpI;
    int32_t qpP;
    int32_t qpB;
    int32_t qpIEnable;
    int32_t qpPEnable;
    int32_t qpBEnable;
    C2V4L2EncInitQpStruct(int32_t i = 0, int32_t p = 0, int32_t b = 0, int32_t ie = 0,
                          int32_t pe = 0, int32_t be = 0)
          : qpI(i), qpP(p), qpB(b), qpIEnable(ie), qpPEnable(pe), qpBEnable(be) {}
    DEFINE_AND_DESCRIBE_C2STRUCT(V4L2EncInitQp)
    C2FIELD(qpI, "qp-i")
    C2FIELD(qpP, "qp-p")
    C2FIELD(qpB, "qp-b")
    C2FIELD(qpIEnable, "qp-i-enable")
    C2FIELD(qpPEnable, "qp-p-enable")
    C2FIELD(qpBEnable, "qp-b-enable")
};

typedef C2GlobalParam<C2Tuning, C2V4L2EncSliceStruct, kParamIndexV4L2EncSlice>
        C2V4L2EncSliceTuning;
typedef C2GlobalParam<C2Tuning, C2V4L2EncLtrCountStruct, kParamIndexV4L2EncLtrCount>
        C2V4L2EncLtrCountTuning;
typedef C2GlobalParam<C2Tuning, C2V4L2EncLtrStruct, kParamIndexV4L2EncLtr> C2V4L2EncLtrTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexV4L2EncEntropy> C2V4L2EncEntropyTuning;
typedef C2GlobalParam<C2Tuning, C2V4L2EncInitQpStruct, kParamIndexV4L2EncInitQp>
        C2V4L2EncInitQpTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexV4L2EncVbvDelay>
        C2V4L2EncVbvDelayTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexV4L2EncFrameQp> C2V4L2EncFrameQpTuning;

class EncodeInterface : public C2InterfaceHelper {
public:
    EncodeInterface(const C2String& name, std::shared_ptr<C2ReflectorHelper> helper,
                    const SupportedCapabilities& caps);

    // Interfaces for the V4L2EncodeInterface
    // Note: these getters are not thread-safe. For dynamic parameters, component should use
    // formal query API for C2ComponentInterface instead.
    c2_status_t status() const { return mInitStatus; }
    const char* getOutputMediaType() const { return mOutputMediaType->m.value; }
    C2Config::profile_t getOutputProfile() const { return mProfileLevel->profile; }
    C2Config::level_t getOutputLevel() const { return mProfileLevel->level; }
    const ui::Size getInputVisibleSize() const {
        return ui::Size(mInputVisibleSize->width, mInputVisibleSize->height);
    }
    C2BlockPool::local_id_t getBlockPoolId() const { return mOutputBlockPoolIds->m.values[0]; }

    // Get sync key-frame period in frames.
    uint32_t getKeyFramePeriod() const;
    // Get the requested bitrate mode.
    C2Config::bitrate_mode_t getBitrateMode() const { return mBitrateMode->value; }
    // Get the requested bitrate.
    uint32_t getBitrate() const { return mBitrate->value; }
    // Get the requested framerate.
    float getFramerate() const { return mFrameRate->value; }

    // Request changing the framerate to the specified value.
    void setFramerate(uint32_t framerate) { mFrameRate->value = framerate; }

    VideoCodec getCodec() const { return mCodec; }
    // The whole static session configuration, as the client left it before start().
    EncoderConfig getEncoderConfig() const;
    // The current regions of interest (C2_PARAMKEY_QP_OFFSET_RECTS).
    std::vector<VideoEncoder::RoiRect> getRoiRects() const;

protected:
    void Initialize(const C2String& name, const SupportedCapabilities& caps);

    // Configurable parameter setters.
    static C2R HevcProfileLevelSetter(bool mayBlock, C2P<C2StreamProfileLevelInfo::output>& info,
                                      const C2P<C2StreamPictureSizeInfo::input>& videosize,
                                      const C2P<C2StreamFrameRateInfo::output>& frameRate,
                                      const C2P<C2StreamBitrateInfo::output>& bitrate);
    static C2R H264ProfileLevelSetter(bool mayBlock, C2P<C2StreamProfileLevelInfo::output>& info,
                                      const C2P<C2StreamPictureSizeInfo::input>& videosize,
                                      const C2P<C2StreamFrameRateInfo::output>& frameRate,
                                      const C2P<C2StreamBitrateInfo::output>& bitrate);
    static C2R VP9ProfileLevelSetter(bool mayBlock, C2P<C2StreamProfileLevelInfo::output>& info,
                                     const C2P<C2StreamPictureSizeInfo::input>& videosize,
                                     const C2P<C2StreamFrameRateInfo::output>& frameRate,
                                     const C2P<C2StreamBitrateInfo::output>& bitrate);

    static C2R SizeSetter(bool mayBlock, const C2P<C2StreamPictureSizeInfo::input>& oldMe,
                          C2P<C2StreamPictureSizeInfo::input>& videoSize);
    static C2R ColorAspectsSetter(bool mayBlock, C2P<C2StreamColorAspectsInfo::input>& me);
    static C2R CodedColorAspectsSetter(bool mayBlock, C2P<C2StreamColorAspectsInfo::output>& me,
                                       const C2P<C2StreamColorAspectsInfo::input>& coded);
    static C2R PictureQuantizationSetter(bool mayBlock,
                                         C2P<C2StreamPictureQuantizationTuning::output>& me);
    static C2R LayeringSetter(bool mayBlock, C2P<C2StreamTemporalLayeringTuning::output>& me);
    static C2R GopSetter(bool mayBlock, C2P<C2StreamGopTuning::output>& me);
    static C2R InputDelaySetter(bool mayBlock, C2P<C2PortActualDelayTuning::input>& me,
                                const C2P<C2StreamGopTuning::output>& gop);
    static C2R RotationSetter(bool mayBlock, C2P<C2StreamRotationInfo::input>& me);
    static C2R TileLayoutSetter(bool mayBlock, C2P<C2StreamTileLayoutInfo::output>& me,
                                const C2P<C2StreamPictureSizeInfo::input>& size);

    static C2R IntraRefreshPeriodSetter(bool mayBlock,
                                        C2P<C2StreamIntraRefreshTuning::output>& period);

    VideoCodec mCodec = VideoCodec::H264;
    // HEVC still images (HEIC): constant quality, a 512x512 tile grid done by the firmware.
    bool mHeic = false;

    // Constant parameters

    // The kind of the component; should be C2Component::KIND_ENCODER.
    std::shared_ptr<C2ComponentKindSetting> mKind;
    // The domain of the component; DOMAIN_IMAGE for HEIC, DOMAIN_VIDEO otherwise.
    std::shared_ptr<C2ComponentDomainSetting> mDomain;
    // The input format kind; should be C2FormatVideo.
    std::shared_ptr<C2StreamBufferTypeSetting::input> mInputFormat;
    // The memory usage flag of input buffer; should be BufferUsage::VIDEO_ENCODER.
    std::shared_ptr<C2StreamUsageTuning::input> mInputMemoryUsage;
    // The output format kind; should be C2FormatCompressed.
    std::shared_ptr<C2StreamBufferTypeSetting::output> mOutputFormat;
    // The MIME type of input port; should be MEDIA_MIMETYPE_VIDEO_RAW.
    std::shared_ptr<C2PortMediaTypeSetting::input> mInputMediaType;
    // The MIME type of output port.
    std::shared_ptr<C2PortMediaTypeSetting::output> mOutputMediaType;

    // The suggested usage of input buffer allocator ID.
    std::shared_ptr<C2PortAllocatorsTuning::input> mInputAllocatorIds;
    // The suggested usage of output buffer allocator ID.
    std::shared_ptr<C2PortAllocatorsTuning::output> mOutputAllocatorIds;

    // Initialization parameters

    // The visible size for input raw video.
    std::shared_ptr<C2StreamPictureSizeInfo::input> mInputVisibleSize;
    // The output codec profile and level.
    std::shared_ptr<C2StreamProfileLevelInfo::output> mProfileLevel;
    // The expected period for key frames in microseconds.
    std::shared_ptr<C2StreamSyncFrameIntervalTuning::output> mKeyFramePeriodUs;
    // Component uses this ID to fetch corresponding output block pool from platform.
    std::shared_ptr<C2PortBlockPoolsTuning::output> mOutputBlockPoolIds;

    // Constant quality (0-100) for BITRATE_IGNORE.
    std::shared_ptr<C2StreamQualityTuning::output> mQuality;
    // The input's colour aspects, and what goes into the VUI.
    std::shared_ptr<C2StreamColorAspectsInfo::input> mColorAspects;
    std::shared_ptr<C2StreamColorAspectsInfo::output> mCodedColorAspects;
    // Parameter sets on every sync frame, or only on the first.
    std::shared_ptr<C2PrependHeaderModeSetting> mPrependHeaderMode;
    // QP bounds per picture type.
    std::shared_ptr<C2StreamPictureQuantizationTuning::output> mPictureQuantization;
    // Temporal layering (hierarchical P).
    std::shared_ptr<C2StreamTemporalLayeringTuning::output> mLayering;
    // GOP structure: B frames between reference frames (max-bframes), and the input delay they
    // cost.
    std::shared_ptr<C2StreamGopTuning::output> mGop;
    std::shared_ptr<C2PortActualDelayTuning::input> mInputDelay;
    // Rotation (counter-clockwise) and horizontal flip of the input.
    std::shared_ptr<C2StreamRotationInfo::input> mRotation;
    // HEIC: the tiles each image is coded as.
    std::shared_ptr<C2StreamTileLayoutInfo::output> mTileLayout;
    // Low-latency mode, operating rate and priority.
    std::shared_ptr<C2GlobalLowLatencyModeTuning> mLowLatency;
    std::shared_ptr<C2OperatingRateTuning> mOperatingRate;
    std::shared_ptr<C2RealTimePriorityTuning> mPriority;
    // QTI vendor parameters.
    std::shared_ptr<C2V4L2EncSliceTuning> mSlice;
    std::shared_ptr<C2V4L2EncLtrCountTuning> mLtrCount;
    std::shared_ptr<C2V4L2EncLtrTuning> mLtr;
    std::shared_ptr<C2V4L2EncEntropyTuning> mEntropy;
    std::shared_ptr<C2V4L2EncInitQpTuning> mInitQp;
    std::shared_ptr<C2V4L2EncVbvDelayTuning> mVbvDelay;
    std::shared_ptr<C2V4L2EncFrameQpTuning> mFrameQp;
    std::shared_ptr<C2StreamQpOffsetRects::output> mQpOffsetRects;

    // Dynamic parameters

    // The requested bitrate of the encoded output stream, in bits per second.
    std::shared_ptr<C2StreamBitrateInfo::output> mBitrate;
    // The requested bitrate mode.
    std::shared_ptr<C2StreamBitrateModeTuning::output> mBitrateMode;
    // The requested framerate, in frames per second.
    std::shared_ptr<C2StreamFrameRateInfo::output> mFrameRate;
    // The switch-type parameter that will be set to true while client requests keyframe. It
    // will be reset once encoder gets the request.
    std::shared_ptr<C2StreamRequestSyncFrameTuning::output> mRequestKeyFrame;
    // The intra-frame refresh period.
    std::shared_ptr<C2StreamIntraRefreshTuning::output> mIntraRefreshPeriod;

    c2_status_t mInitStatus = C2_NO_INIT;
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_COMPONENTS_ENCODE_INTERFACE_H
