// Copyright 2023 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//#define LOG_NDEBUG 0
#define LOG_TAG "V4L2EncodeInterface"

#include <v4l2_codec2/components/EncodeInterface.h>

#include <inttypes.h>
#include <algorithm>

#include <C2PlatformSupport.h>
#include <SimpleC2Interface.h>
#include <android/hardware/graphics/common/1.0/types.h>
#include <cutils/properties.h>
#include <media/stagefright/MediaDefs.h>
#include <utils/Log.h>

#include <v4l2_codec2/common/Common.h>
#include <v4l2_codec2/common/H264.h>
#include <v4l2_codec2/common/VideoTypes.h>

using android::hardware::graphics::common::V1_0::BufferUsage;

namespace android {

// Field lists of the vendor parameter structs (declared in EncodeInterface.h).
#define V4L2_ENC_FIELD(S, m, n) C2FieldDescriptor(&((S*)(nullptr))->m, n)
const std::vector<C2FieldDescriptor> C2V4L2EncSliceStruct::FieldList() {
    return {V4L2_ENC_FIELD(C2V4L2EncSliceStruct, spacing, "spacing")};
}
const std::vector<C2FieldDescriptor> C2V4L2EncLtrCountStruct::FieldList() {
    return {V4L2_ENC_FIELD(C2V4L2EncLtrCountStruct, numLtrFrames, "num-ltr-frames")};
}
const std::vector<C2FieldDescriptor> C2V4L2EncLtrStruct::FieldList() {
    return {V4L2_ENC_FIELD(C2V4L2EncLtrStruct, markFrame, "mark-frame"),
            V4L2_ENC_FIELD(C2V4L2EncLtrStruct, useFrame, "use-frame")};
}
const std::vector<C2FieldDescriptor> C2V4L2EncInitQpStruct::FieldList() {
    return {V4L2_ENC_FIELD(C2V4L2EncInitQpStruct, qpI, "qp-i"),
            V4L2_ENC_FIELD(C2V4L2EncInitQpStruct, qpP, "qp-p"),
            V4L2_ENC_FIELD(C2V4L2EncInitQpStruct, qpB, "qp-b"),
            V4L2_ENC_FIELD(C2V4L2EncInitQpStruct, qpIEnable, "qp-i-enable"),
            V4L2_ENC_FIELD(C2V4L2EncInitQpStruct, qpPEnable, "qp-p-enable"),
            V4L2_ENC_FIELD(C2V4L2EncInitQpStruct, qpBEnable, "qp-b-enable")};
}
#undef V4L2_ENC_FIELD

namespace {

// Use basic linear block pool/allocator as default.
constexpr C2BlockPool::local_id_t kDefaultOutputBlockPool = C2BlockPool::BASIC_LINEAR;
// Default input and output allocators.
constexpr C2Allocator::id_t kDefaultInputAllocator = C2PlatformAllocatorStore::GRALLOC;
constexpr C2Allocator::id_t kDefaultOutputAllocator = C2PlatformAllocatorStore::BLOB;

// The default output framerate in frames per second.
constexpr float kDefaultFrameRate = 30.0;
// The default output bitrate in bits per second (CamcorderProfile 1080p).
constexpr uint32_t kDefaultBitrate = 20000000;
// Venus encodes up to 160 Mb/s for H.264 and HEVC, 74 Mb/s for VP8.
constexpr uint32_t kMaxBitrate = 160000000;
constexpr uint32_t kMaxBitrateVP8 = 74000000;
constexpr uint32_t kMinBitrate = 4096;
// The smallest and largest frames Venus encodes as video (HEIC tiles go beyond 4096).
constexpr uint32_t kMinDimension = 96;
constexpr uint32_t kMaxDimension = 4096;
// HEIC: images up to 8192 a side (the firmware's grid goes further), coded as 512x512 tiles.
constexpr uint32_t kMaxHeicDimension = 8192;
constexpr uint32_t kHeicTile = 512;
// Constant quality range and default (msm_vidc COMPRESSION_QUALITY).
constexpr uint32_t kDefaultQuality = 80;
// QP range of H.264 and HEVC; VP8 uses 0-127 in the firmware but the same C2 range.
constexpr int32_t kMinQp = 0;
constexpr int32_t kMaxQp = 51;
// Hierarchical P layers and LTR frames the firmware supports.
constexpr uint32_t kMaxTemporalLayers = 6;
// B frames between reference frames (msm_venc MAX_NUM_B_FRAMES).
constexpr uint32_t kMaxBFrames = 1;
constexpr int32_t kMaxLtrFrames = 2;

// Vendor parameters take any value the field ranges allow.
template <typename T>
C2R AcceptSetter(bool /*mayBlock*/, C2InterfaceHelper::C2P<T>& /*me*/) {
    return C2R::Ok();
}

}  // namespace

// static
C2R EncodeInterface::H264ProfileLevelSetter(bool /*mayBlock*/,
                                            C2P<C2StreamProfileLevelInfo::output>& me,
                                            const C2P<C2StreamPictureSizeInfo::input>& size,
                                            const C2P<C2StreamFrameRateInfo::output>& frameRate,
                                            const C2P<C2StreamBitrateInfo::output>& bitrate) {
    if (!me.F(me.v.profile).supportsAtAll(me.v.profile)) {
        me.set().profile = me.F(me.v.profile).supportsAtAll(
                                   C2Config::PROFILE_AVC_CONSTRAINED_BASELINE)
                                   ? C2Config::PROFILE_AVC_CONSTRAINED_BASELINE
                                   : C2Config::PROFILE_AVC_BASELINE;
    }
    // H.264 Table A-1: MaxMBPS, MaxFS (macroblocks), MaxBR (kbit/s).
    struct Limit {
        C2Config::level_t level;
        uint32_t mbps, fs, br;
    };
    static const Limit kLimits[] = {
            {C2Config::LEVEL_AVC_1, 1485, 99, 64},
            {C2Config::LEVEL_AVC_1B, 1485, 99, 128},
            {C2Config::LEVEL_AVC_1_1, 3000, 396, 192},
            {C2Config::LEVEL_AVC_1_2, 6000, 396, 384},
            {C2Config::LEVEL_AVC_1_3, 11880, 396, 768},
            {C2Config::LEVEL_AVC_2, 11880, 396, 2000},
            {C2Config::LEVEL_AVC_2_1, 19800, 792, 4000},
            {C2Config::LEVEL_AVC_2_2, 20250, 1620, 4000},
            {C2Config::LEVEL_AVC_3, 40500, 1620, 10000},
            {C2Config::LEVEL_AVC_3_1, 108000, 3600, 14000},
            {C2Config::LEVEL_AVC_3_2, 216000, 5120, 20000},
            {C2Config::LEVEL_AVC_4, 245760, 8192, 20000},
            {C2Config::LEVEL_AVC_4_1, 245760, 8192, 50000},
            {C2Config::LEVEL_AVC_4_2, 522240, 8704, 50000},
            {C2Config::LEVEL_AVC_5, 589824, 22080, 135000},
            {C2Config::LEVEL_AVC_5_1, 983040, 36864, 240000},
            {C2Config::LEVEL_AVC_5_2, 2073600, 36864, 240000},
    };
    const uint32_t mbs = ((size.v.width + 15) / 16) * ((size.v.height + 15) / 16);
    const uint32_t mbps = static_cast<uint32_t>(mbs * static_cast<double>(frameRate.v.value));
    const uint32_t kbps = (bitrate.v.value + 999) / 1000;
    const bool levelOk = me.F(me.v.level).supportsAtAll(me.v.level);
    bool reached = false;
    for (const Limit& l : kLimits) {
        if (!me.F(me.v.level).supportsAtAll(l.level)) continue;
        if (levelOk && l.level == me.v.level) reached = true;
        if (mbps <= l.mbps && mbs <= l.fs && kbps <= l.br) {
            // The lowest level that fits, unless the client asked for a higher one.
            if (!levelOk || reached) me.set().level = l.level;
            return C2R::Ok();
        }
    }
    me.set().level = C2Config::LEVEL_AVC_5_2;
    return C2R::Ok();
}

// static
C2R EncodeInterface::HevcProfileLevelSetter(bool /*mayBlock*/,
                                            C2P<C2StreamProfileLevelInfo::output>& me,
                                            const C2P<C2StreamPictureSizeInfo::input>& size,
                                            const C2P<C2StreamFrameRateInfo::output>& frameRate,
                                            const C2P<C2StreamBitrateInfo::output>& bitrate) {
    if (!me.F(me.v.profile).supportsAtAll(me.v.profile)) {
        me.set().profile = C2Config::PROFILE_HEVC_MAIN;
    }
    // H.265 Table A.8 (Main tier): MaxLumaPs, MaxLumaSr, MaxBR (kbit/s).
    struct Limit {
        C2Config::level_t level;
        uint64_t ps, sr;
        uint32_t br;
    };
    static const Limit kLimits[] = {
            {C2Config::LEVEL_HEVC_MAIN_1, 36864, 552960, 128},
            {C2Config::LEVEL_HEVC_MAIN_2, 122880, 3686400, 1500},
            {C2Config::LEVEL_HEVC_MAIN_2_1, 245760, 7372800, 3000},
            {C2Config::LEVEL_HEVC_MAIN_3, 552960, 16588800, 6000},
            {C2Config::LEVEL_HEVC_MAIN_3_1, 983040, 33177600, 10000},
            {C2Config::LEVEL_HEVC_MAIN_4, 2228224, 66846720, 12000},
            {C2Config::LEVEL_HEVC_MAIN_4_1, 2228224, 133693440, 20000},
            {C2Config::LEVEL_HEVC_MAIN_5, 8912896, 267386880, 25000},
            {C2Config::LEVEL_HEVC_MAIN_5_1, 8912896, 534773760, 40000},
            {C2Config::LEVEL_HEVC_MAIN_5_2, 8912896, 1069547520, 60000},
    };
    const uint64_t ps = static_cast<uint64_t>(size.v.width) * size.v.height;
    const uint64_t sr = static_cast<uint64_t>(ps * static_cast<double>(frameRate.v.value));
    const uint32_t kbps = (bitrate.v.value + 999) / 1000;
    const bool levelOk = me.F(me.v.level).supportsAtAll(me.v.level);
    bool reached = false;
    for (const Limit& l : kLimits) {
        if (!me.F(me.v.level).supportsAtAll(l.level)) continue;
        if (levelOk && l.level == me.v.level) reached = true;
        if (ps <= l.ps && sr <= l.sr && kbps <= l.br) {
            if (!levelOk || reached) me.set().level = l.level;
            return C2R::Ok();
        }
    }
    me.set().level = C2Config::LEVEL_HEVC_MAIN_5_2;
    return C2R::Ok();
}

C2R EncodeInterface::VP9ProfileLevelSetter(bool /*mayBlock*/,
                                           C2P<C2StreamProfileLevelInfo::output>& info,
                                           const C2P<C2StreamPictureSizeInfo::input>& /*videoSize*/,
                                           const C2P<C2StreamFrameRateInfo::output>& /*frameRate*/,
                                           const C2P<C2StreamBitrateInfo::output>& /*bitrate*/) {
    // Adopt default minimal profile instead if the requested profile is not supported, or lower
    // than the default minimal one.
    constexpr C2Config::profile_t defaultMinProfile = C2Config::PROFILE_VP9_0;
    if (!info.F(info.v.profile).supportsAtAll(info.v.profile) ||
        info.v.profile < defaultMinProfile) {
        if (info.F(info.v.profile).supportsAtAll(defaultMinProfile)) {
            ALOGV("Set profile to default (%u) instead.", defaultMinProfile);
            info.set().profile = defaultMinProfile;
        } else {
            ALOGE("Unable to set either requested profile (%u) or default profile (%u).",
                  info.v.profile, defaultMinProfile);
            return C2R(C2SettingResultBuilder::BadValue(info.F(info.v.profile)));
        }
    }

    return C2R::Ok();
}

// static
C2R EncodeInterface::SizeSetter(bool /*mayBlock*/,
                                const C2P<C2StreamPictureSizeInfo::input>& oldMe,
                                C2P<C2StreamPictureSizeInfo::input>& me) {
    C2R res = C2R::Ok();
    if (!me.F(me.v.width).supportsAtAll(me.v.width)) {
        res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.width)));
        me.set().width = oldMe.v.width;
    }
    if (!me.F(me.v.height).supportsAtAll(me.v.height)) {
        res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.height)));
        me.set().height = oldMe.v.height;
    }
    return res;
}

// static
C2R EncodeInterface::IntraRefreshPeriodSetter(bool mayBlock,
                                              C2P<C2StreamIntraRefreshTuning::output>& period) {
    (void)mayBlock;
    if (period.v.period < 1) {
        period.set().mode = C2Config::INTRA_REFRESH_DISABLED;
        period.set().period = 0;
    } else {
        // Only support arbitrary mode (cyclic in our case).
        period.set().mode = C2Config::INTRA_REFRESH_ARBITRARY;
    }
    return C2R::Ok();
}

// static
C2R EncodeInterface::ColorAspectsSetter(bool /*mayBlock*/,
                                        C2P<C2StreamColorAspectsInfo::input>& me) {
    if (me.v.range > C2Color::RANGE_OTHER) me.set().range = C2Color::RANGE_OTHER;
    if (me.v.primaries > C2Color::PRIMARIES_OTHER) me.set().primaries = C2Color::PRIMARIES_OTHER;
    if (me.v.transfer > C2Color::TRANSFER_OTHER) me.set().transfer = C2Color::TRANSFER_OTHER;
    if (me.v.matrix > C2Color::MATRIX_OTHER) me.set().matrix = C2Color::MATRIX_OTHER;
    return C2R::Ok();
}

// static
C2R EncodeInterface::CodedColorAspectsSetter(bool /*mayBlock*/,
                                             C2P<C2StreamColorAspectsInfo::output>& me,
                                             const C2P<C2StreamColorAspectsInfo::input>& coded) {
    // What goes into the VUI is what the client said the input is.
    me.set().range = coded.v.range;
    me.set().primaries = coded.v.primaries;
    me.set().transfer = coded.v.transfer;
    me.set().matrix = coded.v.matrix;
    return C2R::Ok();
}

// static
C2R EncodeInterface::PictureQuantizationSetter(bool /*mayBlock*/,
                                               C2P<C2StreamPictureQuantizationTuning::output>& me) {
    for (size_t i = 0; i < me.v.flexCount(); ++i) {
        const C2PictureQuantizationStruct& layer = me.v.m.values[i];
        // Out-of-range values are clamped, min above max is lowered to max.
        int32_t max = std::clamp(layer.max, kMinQp, kMaxQp);
        int32_t min = std::clamp(layer.min, kMinQp, max);
        me.set().m.values[i].max = max;
        me.set().m.values[i].min = min;
    }
    return C2R::Ok();
}

// static
C2R EncodeInterface::LayeringSetter(bool /*mayBlock*/,
                                    C2P<C2StreamTemporalLayeringTuning::output>& me) {
    // Hierarchical P only: B layers are not supported.
    me.set().m.bLayerCount = 0;
    if (me.v.m.layerCount > kMaxTemporalLayers) me.set().m.layerCount = kMaxTemporalLayers;
    // Cumulative bitrate ratios: monotonic, clamped to [0, 1].
    for (size_t ix = 0; ix < me.v.flexCount(); ++ix) {
        me.set().m.bitrateRatios[ix] =
                c2_clamp(ix > 0 ? me.v.m.bitrateRatios[ix - 1] : 0, me.v.m.bitrateRatios[ix], 1.);
    }
    return C2R::Ok();
}

// The B frames between reference frames a GOP asks for (its P|B layer).
static uint32_t gopBFrames(const C2StreamGopTuning::output& gop) {
    for (size_t i = 0; i < gop.flexCount(); ++i) {
        const C2GopLayerStruct& layer = gop.m.values[i];
        if (layer.type_ == C2Config::picture_type_t(C2Config::P_FRAME | C2Config::B_FRAME)) {
            return layer.count;
        }
    }
    return 0;
}

// static
C2R EncodeInterface::GopSetter(bool /*mayBlock*/, C2P<C2StreamGopTuning::output>& me) {
    for (size_t i = 0; i < me.v.flexCount(); ++i) {
        const C2GopLayerStruct& layer = me.v.m.values[i];
        if (layer.type_ == C2Config::picture_type_t(C2Config::P_FRAME | C2Config::B_FRAME) &&
            layer.count > kMaxBFrames) {
            me.set().m.values[i].count = kMaxBFrames;
        }
    }
    return C2R::Ok();
}

// static
C2R EncodeInterface::InputDelaySetter(bool /*mayBlock*/,
                                      C2P<C2PortActualDelayTuning::input>& me,
                                      const C2P<C2StreamGopTuning::output>& gop) {
    me.set().value = std::min(gopBFrames(gop.v), kMaxBFrames);
    return C2R::Ok();
}

// static
C2R EncodeInterface::RotationSetter(bool /*mayBlock*/, C2P<C2StreamRotationInfo::input>& me) {
    // Quarter turns only, normalised to 0-270.
    int32_t v = ((me.v.value % 360) + 360) % 360;
    if (v % 90) v = 0;
    me.set().value = v;
    me.set().flip = me.v.flip ? 1 : 0;
    return C2R::Ok();
}

// static
C2R EncodeInterface::TileLayoutSetter(bool /*mayBlock*/, C2P<C2StreamTileLayoutInfo::output>& me,
                                      const C2P<C2StreamPictureSizeInfo::input>& size) {
    // The firmware's grid: 512x512 tiles over the whole image, left to right then down. An image
    // that fits one tile is coded as it is.
    const uint32_t w = size.v.width, h = size.v.height;
    if (w <= kHeicTile && h <= kHeicTile) {
        me.set().tile.width = w;
        me.set().tile.height = h;
        me.set().columnCount = 1;
        me.set().rowCount = 1;
    } else {
        me.set().tile.width = kHeicTile;
        me.set().tile.height = kHeicTile;
        me.set().columnCount = (w + kHeicTile - 1) / kHeicTile;
        me.set().rowCount = (h + kHeicTile - 1) / kHeicTile;
    }
    me.set().order = C2Config::SCAN_LEFT_TO_RIGHT_THEN_DOWN;
    return C2R::Ok();
}

EncodeInterface::EncodeInterface(const C2String& name, std::shared_ptr<C2ReflectorHelper> helper,
                                 const SupportedCapabilities& caps)
      : C2InterfaceHelper(std::move(helper)) {
    ALOGV("%s(%s)", __func__, name.c_str());

    setDerivedInstance(this);

    Initialize(name, caps);
}

void EncodeInterface::Initialize(const C2String& name, const SupportedCapabilities& caps) {
    mCodec = caps.codec;
    mHeic = caps.codec == VideoCodec::HEVC && name.find(".heic.") != std::string::npos;

    // Note: unsigned int is used here, since std::vector<C2Config::profile_t> cannot convert to
    // std::vector<unsigned int> required by the c2 framework below.
    std::vector<unsigned int> profiles;
    ui::Size maxSize;
    for (const auto& supportedProfile : caps.supportedProfiles) {
        if (!isValidProfileForCodec(caps.codec, supportedProfile.profile)) {
            continue;  // Ignore unrecognizable or unsupported profiles.
        }
        ALOGV("Queried c2_profile = 0x%x : max_size = %d x %d", supportedProfile.profile,
              supportedProfile.max_resolution.width, supportedProfile.max_resolution.height);
        profiles.push_back(static_cast<unsigned int>(supportedProfile.profile));
        maxSize.setWidth(std::max(maxSize.width, supportedProfile.max_resolution.width));
        maxSize.setHeight(std::max(maxSize.height, supportedProfile.max_resolution.height));
    }

    if (profiles.empty()) {
        ALOGE("No supported profiles");
        mInitStatus = C2_BAD_VALUE;
        return;
    }

    // The profiles the encoder is validated with: the driver lists more (Main 10 is disabled in
    // the firmware configuration, the H.264 extended profiles are decode-only).
    auto keepOnly = [&profiles](std::initializer_list<C2Config::profile_t> allowed) {
        profiles.erase(std::remove_if(profiles.begin(), profiles.end(),
                                      [&allowed](unsigned int p) {
                                          return std::find(allowed.begin(), allowed.end(),
                                                           static_cast<C2Config::profile_t>(p)) ==
                                                 allowed.end();
                                      }),
                       profiles.end());
    };
    if (caps.codec == VideoCodec::H264) {
        keepOnly({C2Config::PROFILE_AVC_CONSTRAINED_BASELINE, C2Config::PROFILE_AVC_BASELINE,
                  C2Config::PROFILE_AVC_MAIN, C2Config::PROFILE_AVC_CONSTRAINED_HIGH,
                  C2Config::PROFILE_AVC_HIGH});
        // The driver lists Constrained Baseline under Baseline on some firmware.
        if (std::find(profiles.begin(), profiles.end(), C2Config::PROFILE_AVC_BASELINE) !=
                    profiles.end() &&
            std::find(profiles.begin(), profiles.end(),
                      C2Config::PROFILE_AVC_CONSTRAINED_BASELINE) == profiles.end()) {
            profiles.push_back(C2Config::PROFILE_AVC_CONSTRAINED_BASELINE);
        }
    } else if (caps.codec == VideoCodec::HEVC) {
        keepOnly({C2Config::PROFILE_HEVC_MAIN});
    }
    if (profiles.empty()) {
        ALOGE("No usable profiles");
        mInitStatus = C2_BAD_VALUE;
        return;
    }

    uint32_t maxWidth =
            std::clamp(static_cast<uint32_t>(maxSize.width), kMinDimension, kMaxDimension);
    uint32_t maxHeight =
            std::clamp(static_cast<uint32_t>(maxSize.height), kMinDimension, kMaxDimension);
    if (mHeic) maxWidth = maxHeight = kMaxHeicDimension;

    // Special note: the order of addParameter matters if your setters are dependent on other
    //               parameters. Please make sure the dependent parameters are added prior to the
    //               one needs the setter dependency.

    addParameter(DefineParam(mKind, C2_PARAMKEY_COMPONENT_KIND)
                         .withConstValue(new C2ComponentKindSetting(C2Component::KIND_ENCODER))
                         .build());

    // Without a domain the framework derives one from the raw video input and, for HEIC, does not
    // pass the tile layout on to the client.
    addParameter(DefineParam(mDomain, C2_PARAMKEY_COMPONENT_DOMAIN)
                         .withConstValue(new C2ComponentDomainSetting(
                                 mHeic ? C2Component::DOMAIN_IMAGE : C2Component::DOMAIN_VIDEO))
                         .build());

    addParameter(DefineParam(mInputVisibleSize, C2_PARAMKEY_PICTURE_SIZE)
                         .withDefault(new C2StreamPictureSizeInfo::input(0u, 320, 240))
                         .withFields({
                                 C2F(mInputVisibleSize, width).inRange(kMinDimension, maxWidth, 2),
                                 C2F(mInputVisibleSize, height)
                                         .inRange(kMinDimension, maxHeight, 2),
                         })
                         .withSetter(SizeSetter)
                         .build());

    addParameter(DefineParam(mFrameRate, C2_PARAMKEY_FRAME_RATE)
                         .withDefault(new C2StreamFrameRateInfo::output(0u, kDefaultFrameRate))
                         .withFields({C2F(mFrameRate, value).greaterThan(0.)})
                         .withSetter(Setter<decltype(*mFrameRate)>::StrictValueWithNoDeps)
                         .build());

    const uint32_t maxBitrate = caps.codec == VideoCodec::VP8 ? kMaxBitrateVP8 : kMaxBitrate;
    addParameter(DefineParam(mBitrate, C2_PARAMKEY_BITRATE)
                         .withDefault(new C2StreamBitrateInfo::output(0u, kDefaultBitrate))
                         .withFields({C2F(mBitrate, value).inRange(kMinBitrate, maxBitrate)})
                         .withSetter(Setter<decltype(*mBitrate)>::StrictValueWithNoDeps)
                         .build());

    // Venus does constant quality for HEVC only (msm_venc refuses it for other codecs).
    // HEIC is constant quality only.
    std::vector<uint32_t> modes = {C2Config::BITRATE_CONST,
                                                   C2Config::BITRATE_VARIABLE};
    if (caps.codec == VideoCodec::HEVC) modes.push_back(C2Config::BITRATE_IGNORE);
    if (mHeic) modes = {C2Config::BITRATE_IGNORE};
    addParameter(DefineParam(mBitrateMode, C2_PARAMKEY_BITRATE_MODE)
                         .withDefault(new C2StreamBitrateModeTuning::output(
                                 0u, mHeic ? C2Config::BITRATE_IGNORE
                                           : C2Config::BITRATE_VARIABLE))
                         .withFields({C2F(mBitrateMode, value).oneOf(modes)})
                         .withSetter(Setter<decltype(*mBitrateMode)>::StrictValueWithNoDeps)
                         .build());

    addParameter(DefineParam(mQuality, C2_PARAMKEY_QUALITY)
                         .withDefault(new C2StreamQualityTuning::output(0u, kDefaultQuality))
                         .withFields({C2F(mQuality, value).inRange(0, 100)})
                         .withSetter(Setter<decltype(*mQuality)>::StrictValueWithNoDeps)
                         .build());

    std::string outputMime;
    if (caps.codec == VideoCodec::H264) {
        outputMime = MEDIA_MIMETYPE_VIDEO_AVC;
        std::vector<unsigned int> levels = {
                C2Config::LEVEL_AVC_1,   C2Config::LEVEL_AVC_1B,  C2Config::LEVEL_AVC_1_1,
                C2Config::LEVEL_AVC_1_2, C2Config::LEVEL_AVC_1_3, C2Config::LEVEL_AVC_2,
                C2Config::LEVEL_AVC_2_1, C2Config::LEVEL_AVC_2_2, C2Config::LEVEL_AVC_3,
                C2Config::LEVEL_AVC_3_1, C2Config::LEVEL_AVC_3_2, C2Config::LEVEL_AVC_4,
                C2Config::LEVEL_AVC_4_1, C2Config::LEVEL_AVC_4_2, C2Config::LEVEL_AVC_5,
                C2Config::LEVEL_AVC_5_1, C2Config::LEVEL_AVC_5_2};
        const C2Config::profile_t defaultProfile =
                std::find(profiles.begin(), profiles.end(),
                          C2Config::PROFILE_AVC_CONSTRAINED_BASELINE) != profiles.end()
                        ? C2Config::PROFILE_AVC_CONSTRAINED_BASELINE
                        : static_cast<C2Config::profile_t>(
                                  *std::min_element(profiles.begin(), profiles.end()));
        addParameter(DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                             .withDefault(new C2StreamProfileLevelInfo::output(
                                     0u, defaultProfile, C2Config::LEVEL_AVC_4_1))
                             .withFields({C2F(mProfileLevel, profile).oneOf(profiles),
                                          C2F(mProfileLevel, level).oneOf(levels)})
                             .withSetter(H264ProfileLevelSetter, mInputVisibleSize, mFrameRate,
                                         mBitrate)
                             .build());
    } else if (caps.codec == VideoCodec::HEVC) {
        outputMime = mHeic ? MEDIA_MIMETYPE_IMAGE_ANDROID_HEIC : MEDIA_MIMETYPE_VIDEO_HEVC;
        std::vector<unsigned int> levels = {
                C2Config::LEVEL_HEVC_MAIN_1,   C2Config::LEVEL_HEVC_MAIN_2,
                C2Config::LEVEL_HEVC_MAIN_2_1, C2Config::LEVEL_HEVC_MAIN_3,
                C2Config::LEVEL_HEVC_MAIN_3_1, C2Config::LEVEL_HEVC_MAIN_4,
                C2Config::LEVEL_HEVC_MAIN_4_1, C2Config::LEVEL_HEVC_MAIN_5,
                C2Config::LEVEL_HEVC_MAIN_5_1, C2Config::LEVEL_HEVC_MAIN_5_2};
        addParameter(DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                             .withDefault(new C2StreamProfileLevelInfo::output(
                                     0u, C2Config::PROFILE_HEVC_MAIN,
                                     C2Config::LEVEL_HEVC_MAIN_4_1))
                             .withFields({C2F(mProfileLevel, profile).oneOf(profiles),
                                          C2F(mProfileLevel, level).oneOf(levels)})
                             .withSetter(HevcProfileLevelSetter, mInputVisibleSize, mFrameRate,
                                         mBitrate)
                             .build());
    } else if (caps.codec == VideoCodec::VP8) {
        outputMime = MEDIA_MIMETYPE_VIDEO_VP8;
        // VP8 doesn't have conventional profiles, we'll use profile0 if the VP8 codec is requested.
        addParameter(DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                             .withConstValue(new C2StreamProfileLevelInfo::output(
                                     0u, C2Config::PROFILE_VP8_0, C2Config::LEVEL_UNUSED))
                             .build());
    } else if (caps.codec == VideoCodec::VP9) {
        outputMime = MEDIA_MIMETYPE_VIDEO_VP9;
        C2Config::profile_t minProfile = static_cast<C2Config::profile_t>(
                *std::min_element(profiles.begin(), profiles.end()));
        addParameter(
                DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                        .withDefault(new C2StreamProfileLevelInfo::output(0u, minProfile,
                                                                          C2Config::LEVEL_VP9_1))
                        .withFields(
                                {C2F(mProfileLevel, profile).oneOf(profiles),
                                 C2F(mProfileLevel, level)
                                         .oneOf({C2Config::LEVEL_VP9_1, C2Config::LEVEL_VP9_1_1,
                                                 C2Config::LEVEL_VP9_2, C2Config::LEVEL_VP9_2_1,
                                                 C2Config::LEVEL_VP9_3, C2Config::LEVEL_VP9_3_1,
                                                 C2Config::LEVEL_VP9_4, C2Config::LEVEL_VP9_4_1,
                                                 C2Config::LEVEL_VP9_5, C2Config::LEVEL_VP9_5_1,
                                                 C2Config::LEVEL_VP9_5_2})})
                        .withSetter(VP9ProfileLevelSetter, mInputVisibleSize, mFrameRate, mBitrate)
                        .build());
    } else {
        ALOGE("Unsupported component name: %s", name.c_str());
        mInitStatus = C2_BAD_VALUE;
        return;
    }

    addParameter(
            DefineParam(mInputFormat, C2_PARAMKEY_INPUT_STREAM_BUFFER_TYPE)
                    .withConstValue(new C2StreamBufferTypeSetting::input(0u, C2BufferData::GRAPHIC))
                    .build());

    // No CPU read usage on the input Surface: with SW_READ_OFTEN in the consumer usage the camera
    // HAL never returns the video stream buffers of a high-speed (120/240 fps) session, so slow
    // motion stalls before the first frame. Camera frames still come as linear Venus NV12 and go
    // to the device directly; RGB surfaces (screen recording) are still mapped and converted on
    // the CPU, which QTI gralloc allows without the usage bit.
    const uint64_t inputUsage = static_cast<uint64_t>(BufferUsage::VIDEO_ENCODER);
    addParameter(DefineParam(mInputMemoryUsage, C2_PARAMKEY_INPUT_STREAM_USAGE)
                         .withConstValue(new C2StreamUsageTuning::input(0u, inputUsage))
                         .build());

    addParameter(
            DefineParam(mOutputFormat, C2_PARAMKEY_OUTPUT_STREAM_BUFFER_TYPE)
                    .withConstValue(new C2StreamBufferTypeSetting::output(0u, C2BufferData::LINEAR))
                    .build());

    addParameter(DefineParam(mInputMediaType, C2_PARAMKEY_INPUT_MEDIA_TYPE)
                         .withConstValue(AllocSharedString<C2PortMediaTypeSetting::input>(
                                 MEDIA_MIMETYPE_VIDEO_RAW))
                         .build());

    addParameter(DefineParam(mOutputMediaType, C2_PARAMKEY_OUTPUT_MEDIA_TYPE)
                         .withConstValue(AllocSharedString<C2PortMediaTypeSetting::output>(
                                 outputMime.c_str()))
                         .build());

    addParameter(DefineParam(mIntraRefreshPeriod, C2_PARAMKEY_INTRA_REFRESH)
                         .withDefault(new C2StreamIntraRefreshTuning::output(
                                 0u, C2Config::INTRA_REFRESH_DISABLED, 0.))
                         .withFields({C2F(mIntraRefreshPeriod, mode)
                                              .oneOf({C2Config::INTRA_REFRESH_DISABLED,
                                                      C2Config::INTRA_REFRESH_ARBITRARY}),
                                      C2F(mIntraRefreshPeriod, period).any()})
                         .withSetter(IntraRefreshPeriodSetter)
                         .build());

    addParameter(DefineParam(mRequestKeyFrame, C2_PARAMKEY_REQUEST_SYNC_FRAME)
                         .withDefault(new C2StreamRequestSyncFrameTuning::output(0u, C2_FALSE))
                         .withFields({C2F(mRequestKeyFrame, value).oneOf({C2_FALSE, C2_TRUE})})
                         .withSetter(Setter<decltype(*mRequestKeyFrame)>::NonStrictValueWithNoDeps)
                         .build());

    // The framework maps the client's key frame interval for the VIDEO domain only. Every HEIC
    // image has to be a key frame.
    addParameter(DefineParam(mKeyFramePeriodUs, C2_PARAMKEY_SYNC_FRAME_INTERVAL)
                         .withDefault(new C2StreamSyncFrameIntervalTuning::output(
                                 0u, mHeic ? 0 : 1000000))
                         .withFields({C2F(mKeyFramePeriodUs, value).any()})
                         .withSetter(Setter<decltype(*mKeyFramePeriodUs)>::StrictValueWithNoDeps)
                         .build());

    addParameter(
            DefineParam(mColorAspects, C2_PARAMKEY_COLOR_ASPECTS)
                    .withDefault(new C2StreamColorAspectsInfo::input(
                            0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                            C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
                    .withFields(
                            {C2F(mColorAspects, range)
                                     .inRange(C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                             C2F(mColorAspects, primaries)
                                     .inRange(C2Color::PRIMARIES_UNSPECIFIED,
                                              C2Color::PRIMARIES_OTHER),
                             C2F(mColorAspects, transfer)
                                     .inRange(C2Color::TRANSFER_UNSPECIFIED,
                                              C2Color::TRANSFER_OTHER),
                             C2F(mColorAspects, matrix)
                                     .inRange(C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER)})
                    .withSetter(ColorAspectsSetter)
                    .build());

    addParameter(
            DefineParam(mCodedColorAspects, C2_PARAMKEY_VUI_COLOR_ASPECTS)
                    .withDefault(new C2StreamColorAspectsInfo::output(
                            0u, C2Color::RANGE_LIMITED, C2Color::PRIMARIES_UNSPECIFIED,
                            C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
                    .withFields(
                            {C2F(mCodedColorAspects, range)
                                     .inRange(C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                             C2F(mCodedColorAspects, primaries)
                                     .inRange(C2Color::PRIMARIES_UNSPECIFIED,
                                              C2Color::PRIMARIES_OTHER),
                             C2F(mCodedColorAspects, transfer)
                                     .inRange(C2Color::TRANSFER_UNSPECIFIED,
                                              C2Color::TRANSFER_OTHER),
                             C2F(mCodedColorAspects, matrix)
                                     .inRange(C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER)})
                    .withSetter(CodedColorAspectsSetter, mColorAspects)
                    .build());

    if (caps.codec == VideoCodec::H264 || caps.codec == VideoCodec::HEVC) {
        addParameter(
                DefineParam(mPrependHeaderMode, C2_PARAMKEY_PREPEND_HEADER_MODE)
                        .withDefault(new C2PrependHeaderModeSetting(C2Config::PREPEND_HEADER_TO_NONE))
                        .withFields({C2F(mPrependHeaderMode, value)
                                             .oneOf({C2Config::PREPEND_HEADER_TO_NONE,
                                                     C2Config::PREPEND_HEADER_TO_ALL_SYNC})})
                        .withSetter(Setter<decltype(*mPrependHeaderMode)>::StrictValueWithNoDeps)
                        .build());
    }

    addParameter(
            DefineParam(mPictureQuantization, C2_PARAMKEY_PICTURE_QUANTIZATION)
                    .withDefault(C2StreamPictureQuantizationTuning::output::AllocShared(
                            0 /* flexCount */, 0u /* stream */))
                    .withFields({C2F(mPictureQuantization, m.values[0].type_)
                                         .oneOf({C2Config::picture_type_t(C2Config::I_FRAME),
                                                 C2Config::picture_type_t(C2Config::P_FRAME),
                                                 C2Config::picture_type_t(C2Config::B_FRAME)}),
                                 C2F(mPictureQuantization, m.values[0].min).any(),
                                 C2F(mPictureQuantization, m.values[0].max).any()})
                    .withSetter(PictureQuantizationSetter)
                    .build());

    if (caps.codec == VideoCodec::H264 || caps.codec == VideoCodec::HEVC) {
        addParameter(DefineParam(mLayering, C2_PARAMKEY_TEMPORAL_LAYERING)
                             .withDefault(C2StreamTemporalLayeringTuning::output::AllocShared(
                                     0u, 0, 0, 0))
                             .withFields({C2F(mLayering, m.layerCount).inRange(0, kMaxTemporalLayers),
                                          C2F(mLayering, m.bLayerCount).inRange(0, 0),
                                          C2F(mLayering, m.bitrateRatios).inRange(0., 1.)})
                             .withSetter(LayeringSetter)
                             .build());
        // B frames (MediaFormat max-bframes). The firmware takes one, under VBR, for H.264
        // Main/High and HEVC without layers or LTR, and drops it otherwise.
        addParameter(DefineParam(mGop, C2_PARAMKEY_GOP)
                             .withDefault(C2StreamGopTuning::output::AllocShared(0 /* flexCount */,
                                                                                 0u /* stream */))
                             .withFields({C2F(mGop, m.values[0].type_).any(),
                                          C2F(mGop, m.values[0].count).any()})
                             .withSetter(GopSetter)
                             .build());
        addParameter(DefineParam(mInputDelay, C2_PARAMKEY_INPUT_DELAY)
                             .withDefault(new C2PortActualDelayTuning::input(0))
                             .withFields({C2F(mInputDelay, value).inRange(0, kMaxBFrames)})
                             .calculatedAs(InputDelaySetter, mGop)
                             .build());
    }

    if (mHeic) {
        auto tiles = std::make_shared<C2StreamTileLayoutInfo::output>(0u);
        tiles->tile.width = kHeicTile;
        tiles->tile.height = kHeicTile;
        tiles->columnCount = 1u;
        tiles->rowCount = 1u;
        tiles->order = C2Config::SCAN_LEFT_TO_RIGHT_THEN_DOWN;
        addParameter(DefineParam(mTileLayout, C2_PARAMKEY_TILE_LAYOUT)
                             .withDefault(tiles)
                             .withFields({C2F(mTileLayout, tile.width).any(),
                                          C2F(mTileLayout, tile.height).any(),
                                          C2F(mTileLayout, columnCount).any(),
                                          C2F(mTileLayout, rowCount).any(),
                                          C2F(mTileLayout, order).any()})
                             .withSetter(TileLayoutSetter, mInputVisibleSize)
                             .build());
    }

    // Rotation and mirroring of the input before encoding (MediaFormat rotation-degrees,
    // horizontal flip), done by the hardware.
    addParameter(DefineParam(mRotation, C2_PARAMKEY_ROTATION)
                         .withDefault(new C2StreamRotationInfo::input(0u, 0))
                         .withFields({C2F(mRotation, value).inRange(-360, 360),
                                      C2F(mRotation, flip).inRange(0, 1)})
                         .withSetter(RotationSetter)
                         .build());

    addParameter(DefineParam(mLowLatency, C2_PARAMKEY_LOW_LATENCY_MODE)
                         .withDefault(new C2GlobalLowLatencyModeTuning(false))
                         .withFields({C2F(mLowLatency, value)})
                         .withSetter(Setter<decltype(*mLowLatency)>::NonStrictValueWithNoDeps)
                         .build());

    addParameter(DefineParam(mOperatingRate, C2_PARAMKEY_OPERATING_RATE)
                         .withDefault(new C2OperatingRateTuning(0.))
                         .withFields({C2F(mOperatingRate, value).greaterThan(-1.)})
                         .withSetter(Setter<decltype(*mOperatingRate)>::NonStrictValueWithNoDeps)
                         .build());

    addParameter(DefineParam(mPriority, C2_PARAMKEY_PRIORITY)
                         .withDefault(new C2RealTimePriorityTuning(0))
                         .withFields({C2F(mPriority, value).any()})
                         .withSetter(Setter<decltype(*mPriority)>::NonStrictValueWithNoDeps)
                         .build());

    // QTI vendor extensions.
    if (caps.codec == VideoCodec::H264 || caps.codec == VideoCodec::HEVC) {
        addParameter(DefineParam(mSlice, "qti-ext-enc-slice")
                             .withDefault(new C2V4L2EncSliceTuning(0))
                             .withFields({C2F(mSlice, spacing).any()})
                             .withSetter(AcceptSetter<std::remove_reference_t<decltype(*mSlice)>>)
                             .build());
        addParameter(DefineParam(mLtrCount, "qti-ext-enc-ltr-count")
                             .withDefault(new C2V4L2EncLtrCountTuning(0))
                             .withFields({C2F(mLtrCount, numLtrFrames).inRange(0, kMaxLtrFrames)})
                             .withSetter(AcceptSetter<std::remove_reference_t<decltype(*mLtrCount)>>)
                             .build());
        addParameter(DefineParam(mLtr, "qti-ext-enc-ltr")
                             .withDefault(new C2V4L2EncLtrTuning(-1, -1))
                             .withFields({C2F(mLtr, markFrame).any(), C2F(mLtr, useFrame).any()})
                             .withSetter(AcceptSetter<std::remove_reference_t<decltype(*mLtr)>>)
                             .build());
        addParameter(DefineParam(mInitQp, "qti-ext-enc-initial-qp")
                             .withDefault(new C2V4L2EncInitQpTuning())
                             .withFields({C2F(mInitQp, qpI).inRange(0, kMaxQp),
                                          C2F(mInitQp, qpP).inRange(0, kMaxQp),
                                          C2F(mInitQp, qpB).inRange(0, kMaxQp),
                                          C2F(mInitQp, qpIEnable).inRange(0, 1),
                                          C2F(mInitQp, qpPEnable).inRange(0, 1),
                                          C2F(mInitQp, qpBEnable).inRange(0, 1)})
                             .withSetter(AcceptSetter<std::remove_reference_t<decltype(*mInitQp)>>)
                             .build());
        addParameter(DefineParam(mVbvDelay, "qti-ext-enc-vbv-delay")
                             .withDefault(new C2V4L2EncVbvDelayTuning(0))
                             .withFields({C2F(mVbvDelay, value).any()})
                             .withSetter(AcceptSetter<std::remove_reference_t<decltype(*mVbvDelay)>>)
                             .build());
        addParameter(DefineParam(mFrameQp, "qti-ext-enc-frame-qp")
                             .withDefault(new C2V4L2EncFrameQpTuning(0))
                             .withFields({C2F(mFrameQp, value).inRange(0, kMaxQp)})
                             .withSetter(AcceptSetter<std::remove_reference_t<decltype(*mFrameQp)>>)
                             .build());
        // Regions of interest, applied to every frame until reconfigured.
        addParameter(DefineParam(mQpOffsetRects, C2_PARAMKEY_QP_OFFSET_RECTS)
                             .withDefault(C2StreamQpOffsetRects::output::AllocShared(0, 0u))
                             .withFields({C2F(mQpOffsetRects, m.values[0].qpOffset).inRange(-51, 51),
                                          C2F(mQpOffsetRects, m.values[0].width).any(),
                                          C2F(mQpOffsetRects, m.values[0].height).any(),
                                          C2F(mQpOffsetRects, m.values[0].left).any(),
                                          C2F(mQpOffsetRects, m.values[0].top).any()})
                             .withSetter(AcceptSetter<C2StreamQpOffsetRects::output>)
                             .build());
    }
    if (caps.codec == VideoCodec::H264) {
        addParameter(DefineParam(mEntropy, "qti-ext-enc-entropy-mode")
                             .withDefault(new C2V4L2EncEntropyTuning(-1))
                             .withFields({C2F(mEntropy, value).inRange(-1, 1)})
                             .withSetter(AcceptSetter<std::remove_reference_t<decltype(*mEntropy)>>)
                             .build());
    }

    C2Allocator::id_t inputAllocators[] = {kDefaultInputAllocator};

    C2Allocator::id_t outputAllocators[] = {kDefaultOutputAllocator};

    addParameter(
            DefineParam(mInputAllocatorIds, C2_PARAMKEY_INPUT_ALLOCATORS)
                    .withConstValue(C2PortAllocatorsTuning::input::AllocShared(inputAllocators))
                    .build());

    addParameter(
            DefineParam(mOutputAllocatorIds, C2_PARAMKEY_OUTPUT_ALLOCATORS)
                    .withConstValue(C2PortAllocatorsTuning::output::AllocShared(outputAllocators))
                    .build());

    C2BlockPool::local_id_t outputBlockPools[] = {kDefaultOutputBlockPool};

    addParameter(
            DefineParam(mOutputBlockPoolIds, C2_PARAMKEY_OUTPUT_BLOCK_POOLS)
                    .withDefault(C2PortBlockPoolsTuning::output::AllocShared(outputBlockPools))
                    .withFields({C2F(mOutputBlockPoolIds, m.values[0]).any(),
                                 C2F(mOutputBlockPoolIds, m.values).inRange(0, 1)})
                    .withSetter(Setter<C2PortBlockPoolsTuning::output>::NonStrictValuesWithNoDeps)
                    .build());

    mInitStatus = C2_OK;
}

uint32_t EncodeInterface::getKeyFramePeriod() const {
    if (mKeyFramePeriodUs->value < 0 || mKeyFramePeriodUs->value == INT64_MAX) {
        return 0;
    }
    double period = mKeyFramePeriodUs->value / 1e6 * mFrameRate->value;
    return static_cast<uint32_t>(std::max(std::min(std::round(period), double(UINT32_MAX)), 1.));
}

std::vector<VideoEncoder::RoiRect> EncodeInterface::getRoiRects() const {
    std::vector<VideoEncoder::RoiRect> rects;
    if (!mQpOffsetRects) return rects;
    for (size_t i = 0; i < mQpOffsetRects->flexCount(); ++i) {
        const C2QpOffsetRectStruct& r = mQpOffsetRects->m.values[i];
        if (r.width == 0 || r.height == 0) continue;
        rects.push_back({static_cast<int32_t>(r.left), static_cast<int32_t>(r.top),
                         static_cast<int32_t>(r.width), static_cast<int32_t>(r.height),
                         r.qpOffset});
    }
    return rects;
}

EncoderConfig EncodeInterface::getEncoderConfig() const {
    EncoderConfig c;
    c.roi = mQpOffsetRects != nullptr;
    c.profile = mProfileLevel->profile;
    c.level = mProfileLevel->level;
    c.visibleSize = getInputVisibleSize();
    c.frameRate = mFrameRate->value;
    c.keyFramePeriod = getKeyFramePeriod();
    c.bitrateMode = mBitrateMode->value;
    c.bitrate = mBitrate->value;
    c.quality = mQuality->value;
    c.prependHeaders = mPrependHeaderMode &&
                       mPrependHeaderMode->value == C2Config::PREPEND_HEADER_TO_ALL_SYNC;
    if (mIntraRefreshPeriod->mode != C2Config::INTRA_REFRESH_DISABLED &&
        mIntraRefreshPeriod->period >= 1.f) {
        c.intraRefreshPeriod = static_cast<uint32_t>(std::round(mIntraRefreshPeriod->period));
    }
    for (size_t i = 0; i < mPictureQuantization->flexCount(); ++i) {
        const C2PictureQuantizationStruct& q = mPictureQuantization->m.values[i];
        if (q.type_ == C2Config::I_FRAME) {
            c.minQpI = q.min;
            c.maxQpI = q.max;
        } else if (q.type_ == C2Config::P_FRAME) {
            c.minQpP = q.min;
            c.maxQpP = q.max;
        } else if (q.type_ == C2Config::B_FRAME) {
            c.minQpB = q.min;
            c.maxQpB = q.max;
        }
    }
    if (mHeic && mTileLayout) {
        c.tiles = mTileLayout->columnCount * mTileLayout->rowCount;
        if (c.tiles > 1) c.gridSize = 1;
        c.bitrateMode = C2Config::BITRATE_IGNORE;
    }
    if (mGop) c.bFrames = std::min(gopBFrames(*mGop), kMaxBFrames);
    // C2 rotation is counter-clockwise, the device's is clockwise.
    c.rotation = (360 - mRotation->value) % 360;
    c.hFlip = mRotation->flip != 0;
    if (mLayering && mLayering->m.layerCount > 1) {
        c.temporalLayers = mLayering->m.layerCount;
        for (size_t i = 0; i < mLayering->flexCount(); ++i) {
            c.layerBitrateRatios.push_back(mLayering->m.bitrateRatios[i]);
        }
    }
    c.colorRange = mColorAspects->range;
    c.colorPrimaries = mColorAspects->primaries;
    c.colorTransfer = mColorAspects->transfer;
    c.colorMatrix = mColorAspects->matrix;
    c.lowLatency = mLowLatency->value;
    if (mOperatingRate->value > 0.f) c.operatingRate = mOperatingRate->value;
    // Codec2 inverts MediaFormat's priority: 0 is real time, negative is best effort.
    c.priority = mPriority->value < 0 ? 1 : 0;
    if (mSlice && mSlice->spacing > 0) {
        // QTI semantics: spacing in macroblocks for H.264 and in CTUs for HEVC; MB mode both.
        c.sliceMode = 1;
        c.sliceSize = static_cast<uint32_t>(mSlice->spacing);
    }
    if (mLtrCount && mLtrCount->numLtrFrames > 0) c.ltrCount = mLtrCount->numLtrFrames;
    if (mEntropy) c.entropyMode = mEntropy->value;
    if (mVbvDelay && mVbvDelay->value > 0) c.vbvDelayMs = mVbvDelay->value;
    if (mInitQp) {
        if (mInitQp->qpIEnable) c.initQpI = mInitQp->qpI;
        if (mInitQp->qpPEnable) c.initQpP = mInitQp->qpP;
        if (mInitQp->qpBEnable) c.initQpB = mInitQp->qpB;
    }
    return c;
}

}  // namespace android
