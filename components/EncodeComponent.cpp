// Copyright 2023 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file

//#define LOG_NDEBUG 0
#define ATRACE_TAG ATRACE_TAG_VIDEO
#define LOG_TAG "EncodeComponent"

#include <v4l2_codec2/components/EncodeComponent.h>

#include <inttypes.h>

#include <algorithm>
#include <utility>

#include <C2AllocatorGralloc.h>
#include <C2PlatformSupport.h>
#include <C2Work.h>
#include <android/hardware/graphics/common/1.0/types.h>
#include <base/bind.h>
#include <base/bind_helpers.h>
#include <log/log.h>
#include <media/stagefright/MediaDefs.h>
#include <ui/GraphicBuffer.h>
#include <ui/Size.h>
#include <utils/Trace.h>

#include <v4l2_codec2/common/EncodeHelpers.h>
#include <v4l2_codec2/common/FormatConverter.h>
#include <v4l2_codec2/common/H264.h>
#include <v4l2_codec2/components/BitstreamBuffer.h>
#include <v4l2_codec2/components/EncodeInputConverter.h>
#include <v4l2_codec2/components/EncodeInterface.h>
#include <v4l2_codec2/components/VideoEncoder.h>

using android::hardware::graphics::common::V1_0::BufferUsage;

namespace android {


// Get the video frame layout from the specified |inputBlock|.
// TODO(dstaessens): Clean up code extracting layout from a C2GraphicBlock.
std::optional<std::vector<VideoFramePlane>> getVideoFrameLayout(const C2ConstGraphicBlock& block,
                                                                VideoPixelFormat* format) {
    ALOGV("%s()", __func__);

    // Get the C2PlanarLayout from the graphics block. The C2GraphicView returned by block.map()
    // needs to be released before calling getGraphicBlockInfo(), or the lockYCbCr() call will block
    // Indefinitely.
    C2PlanarLayout layout = block.map().get().layout();

    // The above layout() cannot fill layout information and memset 0 instead if the input format is
    // IMPLEMENTATION_DEFINED and its backed format is RGB. We fill the layout by using
    // ImplDefinedToRGBXMap in the case.
    if (layout.type == C2PlanarLayout::TYPE_UNKNOWN) {
        std::unique_ptr<ImplDefinedToRGBXMap> idMap = ImplDefinedToRGBXMap::create(block);
        if (idMap == nullptr) {
            ALOGE("Unable to parse RGBX_8888 from IMPLEMENTATION_DEFINED");
            return std::nullopt;
        }
        layout.type = C2PlanarLayout::TYPE_RGB;
        // These parameters would be used in TYPE_GRB case below.
        layout.numPlanes = 3;   // same value as in C2AllocationGralloc::map()
        layout.rootPlanes = 1;  // same value as in C2AllocationGralloc::map()
        layout.planes[C2PlanarLayout::PLANE_R].offset = idMap->offset();
        layout.planes[C2PlanarLayout::PLANE_R].rowInc = idMap->rowInc();
    }

    std::vector<uint32_t> offsets(layout.numPlanes, 0u);
    std::vector<uint32_t> strides(layout.numPlanes, 0u);
    switch (layout.type) {
    case C2PlanarLayout::TYPE_YUV: {
        android_ycbcr ycbcr = getGraphicBlockInfo(block);
        offsets[C2PlanarLayout::PLANE_Y] =
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ycbcr.y));
        offsets[C2PlanarLayout::PLANE_U] =
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ycbcr.cb));
        offsets[C2PlanarLayout::PLANE_V] =
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ycbcr.cr));
        strides[C2PlanarLayout::PLANE_Y] = static_cast<uint32_t>(ycbcr.ystride);
        strides[C2PlanarLayout::PLANE_U] = static_cast<uint32_t>(ycbcr.cstride);
        strides[C2PlanarLayout::PLANE_V] = static_cast<uint32_t>(ycbcr.cstride);

        bool crcb = false;
        if (offsets[C2PlanarLayout::PLANE_U] > offsets[C2PlanarLayout::PLANE_V]) {
            // Swap offsets, no need to swap strides as they are identical for both chroma planes.
            std::swap(offsets[C2PlanarLayout::PLANE_U], offsets[C2PlanarLayout::PLANE_V]);
            crcb = true;
        }

        bool semiplanar = false;
        if (ycbcr.chroma_step >
            offsets[C2PlanarLayout::PLANE_V] - offsets[C2PlanarLayout::PLANE_U]) {
            semiplanar = true;
        }

        if (!crcb && !semiplanar) {
            *format = VideoPixelFormat::I420;
        } else if (!crcb && semiplanar) {
            *format = VideoPixelFormat::NV12;
        } else if (crcb && !semiplanar) {
            // HACK: pretend YV12 is I420 now since VEA only accepts I420. (YV12 will be used
            //       for input byte-buffer mode).
            // TODO(dstaessens): Is this hack still necessary now we're not using the VEA directly?
            //format = VideoPixelFormat::YV12;
            *format = VideoPixelFormat::I420;
        } else {
            *format = VideoPixelFormat::NV21;
        }
        break;
    }
    case C2PlanarLayout::TYPE_RGB: {
        offsets[C2PlanarLayout::PLANE_R] = layout.planes[C2PlanarLayout::PLANE_R].offset;
        strides[C2PlanarLayout::PLANE_R] =
                static_cast<uint32_t>(layout.planes[C2PlanarLayout::PLANE_R].rowInc);
        *format = VideoPixelFormat::ARGB;
        break;
    }
    default:
        ALOGW("Unknown layout type: %u", static_cast<uint32_t>(layout.type));
        return std::nullopt;
    }

    std::vector<VideoFramePlane> planes;
    for (uint32_t i = 0; i < layout.rootPlanes; ++i) {
        // The mSize field is not used in our case, so we can safely set it to zero.
        planes.push_back({strides[i], offsets[i], 0});
    }
    return planes;
}

// Get the video frame stride for the specified |format| and |size|.
std::optional<uint32_t> getVideoFrameStride(VideoPixelFormat format, ui::Size size) {
    // Fetch a graphic block from the pool to determine the stride.
    std::shared_ptr<C2BlockPool> pool;
    c2_status_t status = GetCodec2BlockPool(C2BlockPool::BASIC_GRAPHIC, nullptr, &pool);
    if (status != C2_OK) {
        ALOGE("Failed to get basic graphic block pool (err=%d)", status);
        return std::nullopt;
    }

    // Android HAL format doesn't have I420, we use YV12 instead and swap the U and V planes when
    // converting to NV12. YCBCR_420_888 will allocate NV12 by minigbm.
    HalPixelFormat halFormat = (format == VideoPixelFormat::I420) ? HalPixelFormat::YV12
                                                                  : HalPixelFormat::YCBCR_420_888;

    std::shared_ptr<C2GraphicBlock> block;
    status = pool->fetchGraphicBlock(size.width, size.height, static_cast<uint32_t>(halFormat),
                                     C2MemoryUsage(C2MemoryUsage::CPU_READ), &block);
    if (status != C2_OK) {
        ALOGE("Failed to fetch graphic block (err=%d)", status);
        return std::nullopt;
    }

    const C2ConstGraphicBlock constBlock = block->share(C2Rect(size.width, size.height), C2Fence());
    VideoPixelFormat pixelFormat;
    std::optional<std::vector<VideoFramePlane>> planes =
            getVideoFrameLayout(constBlock, &pixelFormat);
    if (!planes || planes.value().empty()) {
        ALOGE("Failed to get video frame layout from block");
        return std::nullopt;
    }

    return planes.value()[0].mStride;
}

EncodeComponent::EncodeComponent(C2String name, c2_node_id_t id,
                                 std::shared_ptr<EncodeInterface> interface)
      : mName(name),
        mId(id),
        mInterface(std::move(interface)),
        mComponentState(ComponentState::LOADED) {
    ALOGV("%s(%s)", __func__, name.c_str());
}

EncodeComponent::~EncodeComponent() {
    ALOGV("%s()", __func__);

    // Stop encoder thread and invalidate pointers if component wasn't stopped before destroying.
    if (mEncoderThread.IsRunning() && !mEncoderTaskRunner->RunsTasksInCurrentSequence()) {
        mEncoderTaskRunner->PostTask(
                FROM_HERE, ::base::BindOnce(
                                   [](::base::WeakPtrFactory<EncodeComponent>* weakPtrFactory,
                                      std::unique_ptr<VideoEncoder>* encoder) {
                                       weakPtrFactory->InvalidateWeakPtrs();
                                       encoder->reset();
                                   },
                                   &mWeakThisFactory, &mEncoder));
        mEncoderThread.Stop();
    }

    ALOGV("%s(): done", __func__);
}

c2_status_t EncodeComponent::start() {
    ALOGV("%s()", __func__);

    // Lock while starting, to synchronize start/stop/reset/release calls.
    std::lock_guard<std::mutex> lock(mComponentLock);

    // According to the specification start() should only be called in the LOADED state.
    if (mComponentState != ComponentState::LOADED) {
        return C2_BAD_STATE;
    }

    if (!mEncoderThread.Start()) {
        ALOGE("Failed to start encoder thread");
        return C2_CORRUPTED;
    }
    mEncoderTaskRunner = mEncoderThread.task_runner();
    mWeakThis = mWeakThisFactory.GetWeakPtr();

    // Initialize the encoder on the encoder thread.
    ::base::WaitableEvent done;
    bool success = false;
    mEncoderTaskRunner->PostTask(
            FROM_HERE, ::base::Bind(&EncodeComponent::startTask, mWeakThis, &success, &done));
    done.Wait();

    if (!success) {
        ALOGE("Failed to initialize encoder");
        mEncoderThread.Stop();
        return mStartStatus;
    }

    setComponentState(ComponentState::RUNNING);
    return C2_OK;
}

c2_status_t EncodeComponent::stop() {
    ALOGV("%s()", __func__);

    // Lock while stopping, to synchronize start/stop/reset/release calls.
    std::lock_guard<std::mutex> lock(mComponentLock);

    if (mComponentState != ComponentState::RUNNING && mComponentState != ComponentState::ERROR) {
        return C2_BAD_STATE;
    }

    // Return immediately if the component is already stopped.
    if (!mEncoderThread.IsRunning()) {
        return C2_OK;
    }

    // Wait for the component to stop.
    ::base::WaitableEvent done;
    mEncoderTaskRunner->PostTask(FROM_HERE,
                                 ::base::BindOnce(&EncodeComponent::stopTask, mWeakThis, &done));
    done.Wait();
    mEncoderThread.Stop();

    setComponentState(ComponentState::LOADED);

    ALOGV("%s() - done", __func__);
    return C2_OK;
}

c2_status_t EncodeComponent::reset() {
    ALOGV("%s()", __func__);

    // The interface specification says: "This method MUST be supported in all (including tripped)
    // states other than released".
    if (mComponentState == ComponentState::UNLOADED) {
        return C2_BAD_STATE;
    }

    // TODO(dstaessens): Reset the component's interface to default values.
    stop();

    return C2_OK;
}

c2_status_t EncodeComponent::release() {
    ALOGV("%s()", __func__);

    // The interface specification says: "This method MUST be supported in stopped state.", but the
    // release method seems to be called in other states as well.
    reset();

    setComponentState(ComponentState::UNLOADED);
    return C2_OK;
}

c2_status_t EncodeComponent::queue_nb(std::list<std::unique_ptr<C2Work>>* const items) {
    ALOGV("%s()", __func__);

    if (mComponentState != ComponentState::RUNNING) {
        ALOGE("Trying to queue work item while component is not running");
        return C2_BAD_STATE;
    }

    while (!items->empty()) {
        mEncoderTaskRunner->PostTask(FROM_HERE,
                                     ::base::BindOnce(&EncodeComponent::queueTask, mWeakThis,
                                                      std::move(items->front())));
        items->pop_front();
    }

    return C2_OK;
}

c2_status_t EncodeComponent::drain_nb(drain_mode_t mode) {
    ALOGV("%s()", __func__);

    if (mode == DRAIN_CHAIN) {
        return C2_OMITTED;  // Tunneling is not supported for now.
    }

    if (mComponentState != ComponentState::RUNNING) {
        return C2_BAD_STATE;
    }

    mEncoderTaskRunner->PostTask(FROM_HERE,
                                 ::base::BindOnce(&EncodeComponent::drainTask, mWeakThis, mode));
    return C2_OK;
}

c2_status_t EncodeComponent::flush_sm(flush_mode_t mode,
                                      std::list<std::unique_ptr<C2Work>>* const flushedWork) {
    ALOGV("%s()", __func__);

    if (mode != FLUSH_COMPONENT) {
        return C2_OMITTED;  // Tunneling is not supported by now
    }

    if (mComponentState != ComponentState::RUNNING) {
        return C2_BAD_STATE;
    }

    // Work that can be immediately discarded should be returned in |flushedWork|. This method may
    // be momentarily blocking but must return within 5ms, which should give us enough time to
    // immediately abandon all non-started work on the encoder thread. We can return all work that
    // can't be immediately discarded using onWorkDone() later.
    ::base::WaitableEvent done;
    mEncoderTaskRunner->PostTask(FROM_HERE, ::base::BindOnce(&EncodeComponent::flushTask, mWeakThis,
                                                             &done, flushedWork));
    done.Wait();

    return C2_OK;
}

c2_status_t EncodeComponent::announce_nb(const std::vector<C2WorkOutline>& items) {
    return C2_OMITTED;  // Tunneling is not supported by now
}

c2_status_t EncodeComponent::setListener_vb(const std::shared_ptr<Listener>& listener,
                                            c2_blocking_t mayBlock) {
    ALOG_ASSERT(mComponentState != ComponentState::UNLOADED);

    // Lock so we're sure the component isn't currently starting or stopping.
    std::lock_guard<std::mutex> lock(mComponentLock);

    // If the encoder thread is not running it's safe to update the listener directly.
    if (!mEncoderThread.IsRunning()) {
        mListener = listener;
        return C2_OK;
    }

    // The listener should be updated before exiting this function. If called while the component is
    // currently running we should be allowed to block, as we can only change the listener on the
    // encoder thread.
    ALOG_ASSERT(mayBlock == c2_blocking_t::C2_MAY_BLOCK);

    ::base::WaitableEvent done;
    mEncoderTaskRunner->PostTask(FROM_HERE, ::base::BindOnce(&EncodeComponent::setListenerTask,
                                                             mWeakThis, listener, &done));
    done.Wait();

    return C2_OK;
}

std::shared_ptr<C2ComponentInterface> EncodeComponent::intf() {
    return std::make_shared<SimpleInterface<EncodeInterface>>(mName.c_str(), mId, mInterface);
}

void EncodeComponent::startTask(bool* success, ::base::WaitableEvent* done) {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    *success = initializeEncoder();
    done->Signal();
}

void EncodeComponent::stopTask(::base::WaitableEvent* done) {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    // Flushing the encoder will abort all pending work.
    flush();

    mInputConverter.reset();
    mInputPathChosen = false;
    mDroppedFrames.clear();

    mEncoder.reset();
    mOutputBlockPool.reset();

    // Invalidate all weak pointers so no more functions will be executed on the encoder thread.
    mWeakThisFactory.InvalidateWeakPtrs();

    done->Signal();
}

void EncodeComponent::queueTask(std::unique_ptr<C2Work> work) {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(mEncoder);

    // Currently only a single worklet per work item is supported. An input buffer should always be
    // supplied unless this is a drain or CSD request.
    ALOG_ASSERT(work->input.buffers.size() <= 1u && work->worklets.size() == 1u);

    // Set the default values for the output worklet.
    work->worklets.front()->output.flags = static_cast<C2FrameData::flags_t>(0);
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.ordinal = work->input.ordinal;

    uint64_t index = work->input.ordinal.frameIndex.peeku();
    int64_t timestamp = static_cast<int64_t>(work->input.ordinal.timestamp.peeku());
    bool endOfStream = work->input.flags & C2FrameData::FLAG_END_OF_STREAM;
    ALOGV("Queuing next encode (index: %" PRIu64 ", timestamp: %" PRId64 ", EOS: %d)", index,
          timestamp, endOfStream);

    // If input buffer list is not empty, it means we have some input to process
    // on. However, input could be a null buffer. In such case, clear the buffer
    // list before making call to process().
    if (!work->input.buffers.empty() && !work->input.buffers[0]) {
        ALOGD("Encountered null input buffer. Clearing the input buffer");
        work->input.buffers.clear();
    }

    // The codec 2.0 framework might queue an empty CSD request, but this is currently not
    // supported. We will return the CSD with the first encoded buffer work.
    if (work->input.buffers.empty() && !endOfStream) {
        ALOGV("Discarding empty CSD request");
        reportWork(std::move(work));
        return;
    }

    // By the time we get an input buffer, the output block pool should be configured.
    if (!mOutputBlockPool && !getBlockPool()) {
        reportError(C2_CORRUPTED);
        return;
    }

    // Work waiting for a conversion buffer keeps its place: later work waits behind it.
    if (!mInputConverterQueue.empty()) {
        mInputConverterQueue.push(std::move(work));
        return;
    }

    if (!work->input.buffers.empty()) {
        if (!prepareAndEncode(work)) {
            if (work) mInputConverterQueue.push(std::move(work));
            return;
        }
        mWorkQueue.push_back(std::move(work));
        if (endOfStream) mEncoder->drain();
        return;
    }

    // An empty EOS work: done at once if nothing is in flight, otherwise after the drain.
    if (mWorkQueue.empty()) {
        work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
        reportWork(std::move(work));
        return;
    }
    mWorkQueue.push_back(std::move(work));
    mEncoder->drain();
}

bool EncodeComponent::prepareAndEncode(std::unique_ptr<C2Work>& work) {
    const uint64_t index = work->input.ordinal.frameIndex.peeku();
    const int64_t timestamp = static_cast<int64_t>(work->input.ordinal.timestamp.peeku());
    C2ConstGraphicBlock inputBlock = work->input.buffers.front()->data().graphicBlocks().front();

    // The first frame decides how input gets to the device.
    if (!mInputPathChosen) {
        // UBWC NV12 (a Venus decoder rendering into the input Surface) cannot be read by the CPU,
        // but the device reads it as it is: the encoder, still without frames, is set up again
        // for it.
        const bool ubwc = EncodeInputConverter::isUbwc(inputBlock);
        if (ubwc != mUbwcInput) {
            ALOGI("Input is %s: setting the encoder up again", ubwc ? "UBWC" : "linear");
            mUbwcInput = ubwc;
            mEncoder.reset();
            if (!initializeEncoder()) {
                ALOGE("Failed to set the encoder up for %s input", ubwc ? "UBWC" : "linear");
                reportError(C2_CORRUPTED);
                work.reset();
                return false;
            }
        }
        mInputConverter = EncodeInputConverter::create(
                mEncoder->inputLayout(), mInterface->getInputVisibleSize(),
                mEncoder->inputBufferCount());
        if (!mInputConverter || !mInputConverter->choosePath(inputBlock)) {
            ALOGE("Unsupported input buffer");
            reportError(C2_BAD_VALUE);
            work.reset();
            return false;
        }
        mInputPathChosen = true;
    }

    if (!mInputConverter->isReady()) {
        ALOGV("Waiting for a free conversion buffer (index: %" PRIu64 ")", index);
        return false;
    }

    EncodeInputConverter::Frame frame;
    c2_status_t status = mInputConverter->prepare(inputBlock, index, &frame);
    if (status != C2_OK) {
        ALOGE("Failed to prepare input (index: %" PRIu64 ")", index);
        reportError(status);
        work.reset();
        return false;
    }

    if (!encode(frame.fd, frame.offset, index, timestamp)) {
        mInputConverter->release(index);
        work.reset();
        return false;
    }
    return true;
}

void EncodeComponent::drainTask(drain_mode_t /*drainMode*/) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    // We can only start draining if all work has been queued in the encoder, so we mark the last
    // item waiting for conversion as EOS if required.
    if (!mInputConverterQueue.empty()) {
        C2Work* work = mInputConverterQueue.back().get();
        work->input.flags = static_cast<C2FrameData::flags_t>(work->input.flags |
                                                              C2FrameData::FLAG_END_OF_STREAM);
        return;
    }

    // Mark the last item in the output work queue as EOS, so we will only report it as finished
    // after draining has completed.
    if (!mWorkQueue.empty()) {
        ALOGV("Starting drain and marking last item in output work queue as EOS");
        C2Work* work = mWorkQueue.back().get();
        work->input.flags = static_cast<C2FrameData::flags_t>(work->input.flags |
                                                              C2FrameData::FLAG_END_OF_STREAM);
        mEncoder->drain();
    }
}

void EncodeComponent::onDrainDone(bool success) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    if (!success) {
        ALOGE("draining the encoder failed");
        reportError(C2_CORRUPTED);
        return;
    }

    // Find the first work item marked as EOS. This might not be the first item in the queue, as
    // previous buffers in the queue might still be waiting for their associated input buffers.
    auto it = std::find_if(
            mWorkQueue.begin(), mWorkQueue.end(), [](const std::unique_ptr<C2Work>& work) {
                return ((work->input.flags & C2FrameData::FLAG_END_OF_STREAM) &&
                        !(work->worklets.back()->output.flags & C2FrameData::FLAG_END_OF_STREAM));
            });
    if (it == mWorkQueue.end()) {
        ALOGW("No EOS work item found in queue");
        return;
    }

    // Every frame up to the EOS has come out of the encoder: frames without an output buffer
    // were dropped by the rate control.
    for (auto w = mWorkQueue.begin(); w != std::next(it); ++w) {
        C2Work* work = w->get();
        if (!work->input.buffers.empty() && work->worklets.front()->output.buffers.empty()) {
            mDroppedFrames.insert(work->input.ordinal.frameIndex.peeku());
        }
    }

    // Mark the item in the output work queue as EOS done.
    (*it)->worklets.back()->output.flags = C2FrameData::FLAG_END_OF_STREAM;

    ALOGV("Draining done");
    reportDoneWork();
}

void EncodeComponent::flushTask(::base::WaitableEvent* done,
                                std::list<std::unique_ptr<C2Work>>* const flushedWork) {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    // Move all work that can immediately be aborted to flushedWork, and notify the caller.
    if (flushedWork) {
        while (!mInputConverterQueue.empty()) {
            std::unique_ptr<C2Work> work = std::move(mInputConverterQueue.front());
            work->input.buffers.clear();
            flushedWork->push_back(std::move(work));
            mInputConverterQueue.pop();
        }
    }
    done->Signal();

    flush();
}

void EncodeComponent::setListenerTask(const std::shared_ptr<Listener>& listener,
                                      ::base::WaitableEvent* done) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    mListener = listener;
    done->Signal();
}

bool EncodeComponent::updateEncodingParameters(VideoEncoder::InputFrame::Requests* requests) {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    // Ask device to change bitrate if it's different from the currently configured bitrate. The C2
    // framework doesn't offer a parameter to configure the peak bitrate, so we'll use a multiple of
    // the target bitrate here. The peak bitrate is only used if the bitrate mode is set to VBR.
    uint32_t bitrate = mInterface->getBitrate();
    if (mBitrate != bitrate && mBitrateMode != C2Config::BITRATE_IGNORE) {
        ALOG_ASSERT(bitrate > 0u);
        ALOGV("Setting bitrate to %u", bitrate);
        if (!mEncoder->setBitrate(bitrate)) {
            reportError(C2_CORRUPTED);
            return false;
        }
        mBitrate = bitrate;
    }

    // Ask device to change framerate if the client changed it.
    uint32_t framerate = static_cast<uint32_t>(std::round(mInterface->getFramerate()));
    if (framerate > 0 && mFramerate != framerate) {
        ALOGV("Setting framerate to %u", framerate);
        if (!mEncoder->setFramerate(framerate)) {
            ALOGE("Requesting framerate change failed");
            reportError(C2_CORRUPTED);
            return false;
        }
        mFramerate = framerate;
    }

    // Per-frame requests: key frame, long-term references, frame QP. Each is cleared once taken.
    C2StreamRequestSyncFrameTuning::output requestKeyFrame;
    C2V4L2EncLtrTuning ltr;
    C2V4L2EncFrameQpTuning frameQp;
    std::vector<C2Param*> params = {&requestKeyFrame, &ltr, &frameQp};
    c2_status_t status = mInterface->query(params, {}, C2_DONT_BLOCK, nullptr);
    if (status != C2_OK && status != C2_BAD_INDEX) {
        ALOGE("Failed to query interface for per-frame requests (error code: %d)", status);
        reportError(status);
        return false;
    }
    std::vector<C2Param*> resets;
    if (requestKeyFrame && requestKeyFrame.value == C2_TRUE) {
        requests->keyFrame = true;
        requestKeyFrame.value = C2_FALSE;
        resets.push_back(&requestKeyFrame);
    }
    if (ltr && (ltr.markFrame >= 0 || ltr.useFrame >= 0)) {
        requests->ltrMark = ltr.markFrame;
        requests->ltrUse = ltr.useFrame;
        ltr.markFrame = -1;
        ltr.useFrame = -1;
        resets.push_back(&ltr);
    }
    if (frameQp && frameQp.value > 0) {
        requests->frameQp = frameQp.value;
        frameQp.value = 0;
        resets.push_back(&frameQp);
    }
    if (!resets.empty()) {
        std::vector<std::unique_ptr<C2SettingResult>> failures;
        status = mInterface->config(resets, C2_MAY_BLOCK, &failures);
        if (status != C2_OK) {
            ALOGE("Failed to reset per-frame requests on interface (error code: %d)", status);
            reportError(status);
            return false;
        }
    }

    return true;
}

bool EncodeComponent::encode(int fd, uint32_t offset, uint64_t index, int64_t timestamp) {
    ATRACE_CALL();
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(mEncoder);

    ALOGV("Encoding input (index: %" PRIu64 ", timestamp: %" PRId64 ", fd %d + %u)", index,
          timestamp, fd, offset);

    // Update dynamic encoding parameters (bitrate, framerate) and take this frame's requests (key
    // frame, long-term references, fixed QP).
    VideoEncoder::InputFrame::Requests requests;
    if (!updateEncodingParameters(&requests)) return false;

    const VideoEncoder::InputLayout layout = mEncoder->inputLayout();
    std::vector<VideoFramePlane> planes = {{layout.stride, offset, layout.sizeImage}};
    auto frame = std::make_unique<VideoEncoder::InputFrame>(std::vector<int>{fd}, planes,
                                                            VideoPixelFormat::NV12, index,
                                                            timestamp);
    frame->setRoi(mInterface->getRoiRects());
    frame->setRequests(requests);
    return mEncoder->encode(std::move(frame));
}

void EncodeComponent::flush() {
    ATRACE_CALL();
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    mEncoder->flush();
    if (mInputConverter) mInputConverter->releaseAll();
    mDroppedFrames.clear();
    mTilesDone.clear();

    // Report all queued work items as aborted.
    std::list<std::unique_ptr<C2Work>> abortedWorkItems;
    while (!mInputConverterQueue.empty()) {
        std::unique_ptr<C2Work> work = std::move(mInputConverterQueue.front());
        work->result = C2_NOT_FOUND;
        work->input.buffers.clear();
        abortedWorkItems.push_back(std::move(work));
        mInputConverterQueue.pop();
    }
    while (!mWorkQueue.empty()) {
        std::unique_ptr<C2Work> work = std::move(mWorkQueue.front());
        work->result = C2_NOT_FOUND;
        work->input.buffers.clear();
        abortedWorkItems.push_back(std::move(work));
        mWorkQueue.pop_front();
    }
    if (!abortedWorkItems.empty()) {
        mListener->onWorkDone_nb(weak_from_this(), std::move(abortedWorkItems));
    }
}

void EncodeComponent::fetchOutputBlock(uint32_t size, std::unique_ptr<BitstreamBuffer>* buffer) {
    ATRACE_CALL();
    ALOGV("Fetching linear block (size: %u)", size);
    std::shared_ptr<C2LinearBlock> block;
    c2_status_t status = mOutputBlockPool->fetchLinearBlock(
            size,
            C2MemoryUsage(C2MemoryUsage::CPU_READ |
                          static_cast<uint64_t>(BufferUsage::VIDEO_ENCODER)),
            &block);
    if (status != C2_OK) {
        ALOGE("Failed to fetch linear block (error: %d)", status);
        reportError(status);
    }

    *buffer = std::make_unique<BitstreamBuffer>(std::move(block), 0, size);
}

void EncodeComponent::releaseConversion(uint64_t index) {
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());
    // Return the conversion buffer. Work waiting for one can go now.
    if (mInputConverter) {
        mInputConverter->release(index);
        while (!mInputConverterQueue.empty() && mInputConverter->isReady()) {
            std::unique_ptr<C2Work> next = std::move(mInputConverterQueue.front());
            mInputConverterQueue.pop();
            const bool eos = next->input.flags & C2FrameData::FLAG_END_OF_STREAM;
            if (next->input.buffers.empty()) {
                // An empty EOS work that queued up behind a frame.
                mWorkQueue.push_back(std::move(next));
                mEncoder->drain();
                continue;
            }
            if (!prepareAndEncode(next)) {
                if (next) {
                    mInputConverterQueue.push(std::move(next));
                    // Keep the order: requeue at the front by rotating.
                    for (size_t i = 1; i < mInputConverterQueue.size(); ++i) {
                        mInputConverterQueue.push(std::move(mInputConverterQueue.front()));
                        mInputConverterQueue.pop();
                    }
                }
                break;
            }
            mWorkQueue.push_back(std::move(next));
            if (eos) mEncoder->drain();
        }
    }
}

void EncodeComponent::onInputBufferDone(uint64_t index) {
    ALOGV("%s(): Input buffer done (index: %" PRIu64 ")", __func__, index);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(mEncoder);

    // There are no guarantees the input buffers are returned in order, so we need to find the work
    // item which this buffer belongs to.
    C2Work* work = getWorkByIndex(index);
    if (!work) {
        ALOGE("Failed to find work associated with input buffer %" PRIu64, index);
        reportError(C2_CORRUPTED);
        return;
    }

    // We're done using the input block, release reference to return the block to the client.
    LOG_ASSERT(!work->input.buffers.empty());
    work->input.buffers.front().reset();

    releaseConversion(index);

    reportDoneWork();
}

namespace {
// Length of the parameter sets (H.264 SPS/PPS, HEVC VPS/SPS/PPS) at the start of |data|, start
// codes included; 0 if it does not start with one.
size_t paramSetsLength(VideoCodec codec, const uint8_t* data, size_t size) {
    // Offset of the start code at or after |from|, or |size|.
    auto nextStartCode = [data, size](size_t from) {
        for (size_t i = from; i + 2 < size; ++i) {
            if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
                return (i > 0 && data[i - 1] == 0) ? i - 1 : i;
            }
        }
        return size;
    };
    size_t pos = nextStartCode(0);
    if (pos != 0) return 0;
    while (pos < size) {
        const size_t nal = pos + (data[pos + 2] == 1 ? 3 : 4);
        if (nal >= size) return 0;
        bool ps;
        if (codec == VideoCodec::HEVC) {
            const uint8_t type = (data[nal] >> 1) & 0x3f;
            ps = type >= 32 && type <= 34;
        } else {
            const uint8_t type = data[nal] & 0x1f;
            ps = type == 7 || type == 8;
        }
        if (!ps) return pos;  // the first other NAL ends the parameter sets
        pos = nextStartCode(nal + 1);
    }
    return 0;
}
}  // namespace

void EncodeComponent::onOutputBufferDone(size_t dataSize, int64_t timestamp, bool keyFrame,
                                         std::unique_ptr<BitstreamBuffer> buffer) {
    ALOGV("%s(): output buffer done (timestamp: %" PRId64 ", size: %zu, keyframe: %d)", __func__,
          timestamp, dataSize, keyFrame);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(buffer->dmabuf);

    // Get the work item associated with the timestamp.
    C2Work* work = getWorkByTimestamp(timestamp);
    if (!work) {
        ALOGW("No work for output timestamp %" PRId64 " (size %zu); dropped", timestamp, dataSize);
        return;
    }

    // Without B frames, output comes in input order: earlier frames still without output were
    // dropped by the encoder.
    if (!mReorder) {
        for (auto& w : mWorkQueue) {
            if (w.get() == work) break;
            if (!w->input.buffers.empty() && w->worklets.front()->output.buffers.empty()) {
                ALOGW("Frame %" PRIu64 " was dropped by the encoder",
                      w->input.ordinal.frameIndex.peeku());
                mDroppedFrames.insert(w->input.ordinal.frameIndex.peeku());
            }
        }
    }

    size_t offset = buffer->dmabuf->offset();
    size_t size = dataSize;
    // The codec config (parameter sets) leads the first key frame: hand it to the framework as
    // CSD and drop it from the frame, as the QTI encoders deliver it.
    if (mExtractCSD && keyFrame) {
        C2ConstLinearBlock whole = buffer->dmabuf->share(offset, dataSize, C2Fence());
        C2ReadView view = whole.map().get();
        size_t csdSize = paramSetsLength(mInterface->getCodec(), view.data(), view.capacity());
        if (csdSize > 0 && csdSize < dataSize) {
            auto csd = C2StreamInitDataInfo::output::AllocUnique(csdSize, 0u);
            memcpy(csd->m.value, view.data(), csdSize);
            work->worklets.front()->output.configUpdate.push_back(std::move(csd));
            offset += csdSize;
            size -= csdSize;
            mExtractCSD = false;
            ALOGV("Codec config: %zu bytes", csdSize);
        } else {
            ALOGW("First key frame has no parameter sets");
        }
    }

    // Venus pads H.264 frames with zero bytes. They aren't part of the NAL unit, and the software
    // decoder (c2.android.avc.decoder) loses the following frames on them.
    if (mInterface->getCodec() == VideoCodec::H264) {
        C2ConstLinearBlock frame = buffer->dmabuf->share(offset, size, C2Fence());
        C2ReadView view = frame.map().get();
        if (view.error() == C2_OK) {
            while (size > 1 && view.data()[size - 1] == 0) --size;
        }
    }

    C2ConstLinearBlock constBlock = buffer->dmabuf->share(offset, size, C2Fence());
    std::shared_ptr<C2Buffer> linearBuffer = C2Buffer::CreateLinearBuffer(std::move(constBlock));
    if (!linearBuffer) {
        ALOGE("Failed to create linear buffer from block");
        reportError(C2_CORRUPTED);
        return;
    }

    if (keyFrame) {
        linearBuffer->setInfo(
                std::make_shared<C2StreamPictureTypeMaskInfo::output>(0u, C2Config::SYNC_FRAME));
    }

    // Image grid: every tile but the last goes out on its own as an incomplete work (one buffer
    // per work), the last one completes the frame's work.
    if (mTilesPerFrame > 1) {
        uint32_t& done = mTilesDone[work->input.ordinal.frameIndex.peeku()];
        if (++done < mTilesPerFrame) {
            std::unique_ptr<C2Work> tile(new C2Work);
            tile->input.ordinal = work->input.ordinal;
            tile->worklets.emplace_back(new C2Worklet);
            C2Worklet& w = *tile->worklets.front();
            w.output.ordinal = work->input.ordinal;
            w.output.flags = C2FrameData::FLAG_INCOMPLETE;
            w.output.configUpdate = std::move(work->worklets.front()->output.configUpdate);
            work->worklets.front()->output.configUpdate.clear();
            w.output.buffers.emplace_back(std::move(linearBuffer));
            tile->result = C2_OK;
            tile->workletsProcessed = 1;
            std::list<std::unique_ptr<C2Work>> tiles;
            tiles.emplace_back(std::move(tile));
            mListener->onWorkDone_nb(weak_from_this(), std::move(tiles));
            return;
        }
        mTilesDone.erase(work->input.ordinal.frameIndex.peeku());
    }
    work->worklets.front()->output.buffers.emplace_back(std::move(linearBuffer));

    reportDoneWork();
}

void EncodeComponent::reportDoneWork() {
    // In order. With B frames, outputs come in decode order: a finished frame does not wait for
    // the frames before it, but nothing overtakes an EOS, and an EOS overtakes nothing: it goes
    // out only after every frame before it.
    auto it = mWorkQueue.begin();
    while (it != mWorkQueue.end()) {
        const bool eos = (*it)->input.flags & C2FrameData::FLAG_END_OF_STREAM;
        if (eos && it != mWorkQueue.begin() && isWorkDone(**it)) {
            const C2Work& first = *mWorkQueue.front();
            ALOGW("EOS waits for frame %" PRIu64 " (input %s, output %s)",
                  first.input.ordinal.frameIndex.peeku(),
                  !first.input.buffers.empty() && first.input.buffers.front() ? "held" : "back",
                  first.worklets.front()->output.buffers.empty() ? "none" : "ready");
            break;
        }
        if (isWorkDone(**it)) {
            std::unique_ptr<C2Work> work = std::move(*it);
            it = mWorkQueue.erase(it);
            mDroppedFrames.erase(work->input.ordinal.frameIndex.peeku());
            reportWork(std::move(work));
            continue;
        }
        if (!mReorder || eos) break;
        ++it;
    }
}

C2Work* EncodeComponent::getWorkByIndex(uint64_t index) {
    ALOGV("%s(): getting work item (index: %" PRIu64 ")", __func__, index);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    auto it = std::find_if(mWorkQueue.begin(), mWorkQueue.end(),
                           [index](const std::unique_ptr<C2Work>& w) {
                               return w->input.ordinal.frameIndex.peeku() == index;
                           });
    if (it == mWorkQueue.end()) {
        ALOGE("Failed to find work (index: %" PRIu64 ")", index);
        return nullptr;
    }
    return it->get();
}

C2Work* EncodeComponent::getWorkByTimestamp(int64_t timestamp) {
    ALOGV("%s(): getting work item (timestamp: %" PRId64 ")", __func__, timestamp);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(timestamp >= 0);

    // Find the frame with this timestamp still waiting for its output. Empty EOS work items carry
    // no frame and are skipped, as their timestamp might clash with other work items.
    auto it = std::find_if(
            mWorkQueue.begin(), mWorkQueue.end(), [timestamp](const std::unique_ptr<C2Work>& w) {
                return !w->input.buffers.empty() && w->worklets.front()->output.buffers.empty() &&
                       w->input.ordinal.timestamp.peeku() == static_cast<uint64_t>(timestamp);
            });
    if (it == mWorkQueue.end()) {
        ALOGE("Failed to find work (timestamp: %" PRIu64 ")", timestamp);
        return nullptr;
    }
    return it->get();
}

bool EncodeComponent::isWorkDone(const C2Work& work) const {
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    if ((work.input.flags & C2FrameData::FLAG_END_OF_STREAM) &&
        !(work.worklets.front()->output.flags & C2FrameData::FLAG_END_OF_STREAM)) {
        ALOGV("Work item %" PRIu64 " is marked as EOS but draining has not finished yet",
              work.input.ordinal.frameIndex.peeku());
        return false;
    }

    if (!work.input.buffers.empty() && work.input.buffers.front()) {
        ALOGV("Input buffer associated with work item %" PRIu64 " not returned yet",
              work.input.ordinal.frameIndex.peeku());
        return false;
    }

    // If the work item had an input buffer to be encoded, it should have an output buffer set,
    // unless the encoder dropped the frame.
    if (!work.input.buffers.empty() && work.worklets.front()->output.buffers.empty() &&
        mDroppedFrames.count(work.input.ordinal.frameIndex.peeku()) == 0) {
        ALOGV("Output buffer associated with work item %" PRIu64 " not returned yet",
              work.input.ordinal.frameIndex.peeku());
        return false;
    }

    return true;
}

void EncodeComponent::reportWork(std::unique_ptr<C2Work> work) {
    ATRACE_CALL();
    ALOG_ASSERT(work);
    ALOGV("%s(): Reporting work item as finished (index: %llu, timestamp: %llu)", __func__,
          work->input.ordinal.frameIndex.peekull(), work->input.ordinal.timestamp.peekull());
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    work->result = C2_OK;
    work->workletsProcessed = static_cast<uint32_t>(work->worklets.size());

    std::list<std::unique_ptr<C2Work>> finishedWorkList;
    finishedWorkList.emplace_back(std::move(work));
    mListener->onWorkDone_nb(weak_from_this(), std::move(finishedWorkList));
}

bool EncodeComponent::getBlockPool() {
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    auto sharedThis = weak_from_this().lock();
    if (!sharedThis) {
        ALOGI("%s(): V4L2EncodeComponent instance is already destroyed", __func__);
        return false;
    }

    C2BlockPool::local_id_t poolId = mInterface->getBlockPoolId();
    if (poolId == C2BlockPool::BASIC_LINEAR) {
        ALOGW("Using unoptimized linear block pool");
    }
    c2_status_t status = GetCodec2BlockPool(poolId, std::move(sharedThis), &mOutputBlockPool);
    if (status != C2_OK || !mOutputBlockPool) {
        ALOGE("Failed to get output block pool, error: %d", status);
        return false;
    }
    return true;
}

void EncodeComponent::reportError(c2_status_t error) {
    ALOGV("%s()", __func__);
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());

    // TODO(dstaessens): Report all pending work items as finished upon failure.
    std::lock_guard<std::mutex> lock(mComponentLock);
    if (mComponentState != ComponentState::ERROR) {
        setComponentState(ComponentState::ERROR);
        mListener->onError_nb(weak_from_this(), static_cast<uint32_t>(error));
    }
}

void EncodeComponent::setComponentState(ComponentState state) {
    // Check whether the state change is valid.
    switch (state) {
    case ComponentState::UNLOADED:
        ALOG_ASSERT(mComponentState == ComponentState::LOADED);
        break;
    case ComponentState::LOADED:
        ALOG_ASSERT(mComponentState == ComponentState::UNLOADED ||
                    mComponentState == ComponentState::RUNNING ||
                    mComponentState == ComponentState::ERROR);
        break;
    case ComponentState::RUNNING:
        ALOG_ASSERT(mComponentState == ComponentState::LOADED);
        break;
    case ComponentState::ERROR:
        break;
    }

    ALOGV("Changed component state from %s to %s", componentStateToString(mComponentState),
          componentStateToString(state));
    mComponentState = state;
}

const char* EncodeComponent::componentStateToString(EncodeComponent::ComponentState state) {
    switch (state) {
    case ComponentState::UNLOADED:
        return "UNLOADED";
    case ComponentState::LOADED:
        return "LOADED";
    case ComponentState::RUNNING:
        return "RUNNING";
    case ComponentState::ERROR:
        return "ERROR";
    }
}

}  // namespace android
