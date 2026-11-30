#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>

#include "IOSVideoDecoder.h"
#include "MobilePlatform.h"
#include "MobileTransport.h"
#include "OsmiumFrameSink.h"

#include <cstring>
#include <utility>
#include <vector>

namespace osmium::mobile
{
    namespace
    {
        constexpr uint8_t kCodecH264 = 1;
        constexpr uint8_t kCodecHEVC = 2;

        struct NalUnit
        {
            const uint8_t* data = nullptr;
            size_t size = 0;
        };

        // Splits an Annex-B buffer (00 00 01 / 00 00 00 01 start codes) into NAL units.
        std::vector<NalUnit> SplitAnnexB(const uint8_t* data, size_t size)
        {
            std::vector<NalUnit> out;
            size_t i = 0;
            size_t nalStart = SIZE_MAX;
            while (i + 2 < size)
            {
                if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
                {
                    const size_t scLen = (i > 0 && data[i - 1] == 0) ? 3 : 3;
                    if (nalStart != SIZE_MAX)
                    {
                        size_t end = (i > 0 && data[i - 1] == 0) ? i - 1 : i;
                        if (end > nalStart) out.push_back({data + nalStart, end - nalStart});
                    }
                    (void)scLen;
                    i += 3;
                    nalStart = i;
                }
                else
                {
                    ++i;
                }
            }
            if (nalStart != SIZE_MAX && nalStart < size)
            {
                size_t end = size;
                while (end > nalStart && data[end - 1] == 0) --end;
                if (end > nalStart) out.push_back({data + nalStart, end - nalStart});
            }
            return out;
        }

        int HevcNalType(const NalUnit& nal)
        {
            if (!nal.data || nal.size < 2) return -1;
            return (nal.data[0] >> 1) & 0x3F;
        }

        int H264NalType(const NalUnit& nal)
        {
            if (!nal.data || nal.size < 1) return -1;
            return nal.data[0] & 0x1F;
        }

        void OutputCallback(void* /*decompressionOutputRefCon*/,
                            void* sourceFrameRefCon,
                            OSStatus status,
                            VTDecodeInfoFlags /*infoFlags*/,
                            CVImageBufferRef imageBuffer,
                            CMTime presentationTimeStamp,
                            CMTime /*presentationDuration*/)
        {
            if (status != noErr || !imageBuffer) return;
            auto* self = static_cast<std::pair<void*, uint64_t*>*>(sourceFrameRefCon);
            if (!self) return;
            void* target = self->first;
            uint64_t* rendered = self->second;
            if (rendered) ++(*rendered);
            id<OsmiumFrameSink> sink = (__bridge id<OsmiumFrameSink>)target;
            if (sink && [sink respondsToSelector:@selector(pushPixelBuffer:captureTimeUs:)])
            {
                uint64_t captureUs = 0;
                const int64_t value = presentationTimeStamp.value;
                const int32_t scale = presentationTimeStamp.timescale;
                if (scale > 0 && value > 0)
                {
                    captureUs = static_cast<uint64_t>((static_cast<double>(value) * 1000000.0) / static_cast<double>(scale));
                }
                [sink pushPixelBuffer:imageBuffer captureTimeUs:captureUs];
            }
        }
    }

    IOSVideoDecoder::~IOSVideoDecoder()
    {
        Release();
    }

    void IOSVideoDecoder::SetSurface(void* renderTarget)
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_Target == renderTarget && !m_SurfaceStale.load(std::memory_order_acquire)) return;
        m_Target = renderTarget;
        m_HasSurface.store(renderTarget != nullptr, std::memory_order_release);
        m_SurfaceStale.store(false, std::memory_order_release);
        m_WaitForKeyFrame.store(true, std::memory_order_relaxed);
        DestroySessionLocked();
    }

    void IOSVideoDecoder::Release()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        DestroySessionLocked();
        m_Target = nullptr;
        m_HasSurface.store(false, std::memory_order_release);
    }

    void IOSVideoDecoder::DestroySessionLocked()
    {
        if (m_Session)
        {
            VTDecompressionSessionWaitForAsynchronousFrames(static_cast<VTDecompressionSessionRef>(m_Session));
            VTDecompressionSessionInvalidate(static_cast<VTDecompressionSessionRef>(m_Session));
            CFRelease(static_cast<VTDecompressionSessionRef>(m_Session));
            m_Session = nullptr;
        }
        if (m_Format)
        {
            CFRelease(static_cast<CMVideoFormatDescriptionRef>(m_Format));
            m_Format = nullptr;
        }
    }

    bool IOSVideoDecoder::EnsureFormatLocked(const AssembledVideoFrame& frame)
    {
        const auto nals = SplitAnnexB(frame.payload.data(), frame.payload.size());
        std::vector<const uint8_t*> sets;
        std::vector<size_t> sizes;
        m_ConfigNal.clear();

        if (frame.codecId == kCodecHEVC)
        {
            for (const auto& nal : nals)
            {
                const int type = HevcNalType(nal);
                if (type == 32 || type == 33 || type == 34)
                {
                    // Keep VPS/SPS/PPS in the order VideoToolbox expects: VPS(32), SPS(33), PPS(34).
                    if (type == 32) { sets.insert(sets.begin(), nal.data); sizes.insert(sizes.begin(), nal.size); }
                    else if (type == 33) { sets.insert(sets.begin() + (sets.empty() ? 0 : 1), nal.data); sizes.insert(sizes.begin() + (sizes.empty() ? 0 : 1), nal.size); }
                    else { sets.push_back(nal.data); sizes.push_back(nal.size); }
                }
            }
            if (sets.size() < 2) return false;
            CMFormatDescriptionRef desc = nullptr;
            const OSStatus st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                kCFAllocatorDefault, static_cast<size_t>(sets.size()), sets.data(), sizes.data(), 4, nullptr, &desc);
            if (st != noErr || !desc) return false;
            if (m_Format) CFRelease(static_cast<CMVideoFormatDescriptionRef>(m_Format));
            m_Format = (void*)desc;
        }
        else
        {
            for (const auto& nal : nals)
            {
                const int type = H264NalType(nal);
                if (type == 7 || type == 8)
                {
                    if (type == 7) { sets.insert(sets.begin(), nal.data); sizes.insert(sizes.begin(), nal.size); }
                    else { sets.push_back(nal.data); sizes.push_back(nal.size); }
                }
            }
            if (sets.size() < 2) return false;
            CMFormatDescriptionRef desc = nullptr;
            const OSStatus st = CMVideoFormatDescriptionCreateFromH264ParameterSets(
                kCFAllocatorDefault, static_cast<size_t>(sets.size()), sets.data(), sizes.data(), 4, &desc);
            if (st != noErr || !desc) return false;
            if (m_Format) CFRelease(static_cast<CMVideoFormatDescriptionRef>(m_Format));
            m_Format = (void*)desc;
        }
        return true;
    }

    bool IOSVideoDecoder::EnsureSessionLocked(uint8_t codecId, uint16_t width, uint16_t height)
    {
        if (m_Session && m_Format && m_LastFormatCodec == codecId &&
            m_LastFormatWidth == width && m_LastFormatHeight == height)
        {
            return true;
        }
        if (!m_Format) return false;
        DestroySessionLocked();
        if (!m_Format) return false;

        CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                                                 &kCFTypeDictionaryKeyCallBacks,
                                                                 &kCFTypeDictionaryValueCallBacks);
        // BGRA is the format Flutter's texture pipeline can sample without a
        // colour conversion on every frame; NV12/10-bit HDR is a later optimisation.
        const int32_t pixelFormat = kCVPixelFormatType_32BGRA;
        CFNumberRef formatNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pixelFormat);
        CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, formatNum);
        CFRelease(formatNum);
        CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
                                                                                             &kCFTypeDictionaryKeyCallBacks,
                                                                                             &kCFTypeDictionaryValueCallBacks));

        VTDecompressionOutputCallbackRecord cb{};
        cb.decompressionOutputCallback = OutputCallback;
        cb.decompressionOutputRefCon = nullptr; // per-frame refcon carries the sink

        VTDecompressionSessionRef session = nullptr;
        const OSStatus st = VTDecompressionSessionCreate(kCFAllocatorDefault,
                                                         static_cast<CMVideoFormatDescriptionRef>(m_Format),
                                                         nullptr,
                                                         attrs,
                                                         &cb,
                                                         &session);
        CFRelease(attrs);
        if (st != noErr || !session)
        {
            OSMIUM_LOGE("OsmiumVideoDec", "VTDecompressionSessionCreate failed: %d", static_cast<int>(st));
            m_SurfaceStale.store(true, std::memory_order_release);
            return false;
        }
        VTSessionSetProperty(session, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
        OSMIUM_LOGI("OsmiumVideoDec", "VT session ready: codec=%u %ux%u", static_cast<unsigned>(codecId),
                    static_cast<unsigned>(width), static_cast<unsigned>(height));
        m_Session = session;
        m_LastFormatCodec = codecId;
        m_LastFormatWidth = width;
        m_LastFormatHeight = height;
        return true;
    }

    uint32_t IOSVideoDecoder::DecodeAndRender(const AssembledVideoFrame& frame, uint32_t& outDecodeTimeUs,
                                              bool /*hasBacklog*/, uint64_t* outRenderedCaptureUs)
    {
        outDecodeTimeUs = 0;
        if (outRenderedCaptureUs) *outRenderedCaptureUs = 0;
        if (frame.payload.empty()) return 0;

        std::lock_guard<std::mutex> lock(m_Mutex);
        if (!m_Target)
        {
            static std::atomic<int> s_noTarget{0};
            if (s_noTarget.fetch_add(1) < 8)
            {
                OSMIUM_LOGW("OsmiumVideoDec", "no render target: decoded call without surface");
            }
            m_HasSurface.store(false, std::memory_order_release);
            return 0;
        }

        const uint8_t codec = frame.codecId ? frame.codecId : static_cast<uint8_t>(kCodecH264);
        m_CodecId.store(codec, std::memory_order_relaxed);
        if (frame.width) m_Width.store(frame.width, std::memory_order_relaxed);
        if (frame.height) m_Height.store(frame.height, std::memory_order_relaxed);

        const bool needFormat = frame.isKeyFrame &&
            (m_Format == nullptr || m_LastFormatCodec != codec ||
             m_LastFormatWidth != frame.width || m_LastFormatHeight != frame.height);
        if (needFormat && !EnsureFormatLocked(frame))
        {
            static std::atomic<int> s_formatFailures{0};
            if (s_formatFailures.fetch_add(1) < 8)
            {
                OSMIUM_LOGW("OsmiumVideoDec", "format build failed: codec=%u width=%u height=%u payload=%u bytes",
                            static_cast<unsigned>(codec), static_cast<unsigned>(frame.width),
                            static_cast<unsigned>(frame.height), static_cast<unsigned>(frame.payload.size()));
            }
            m_WaitForKeyFrame.store(true, std::memory_order_relaxed);
            return 0;
        }
        if (!m_Format)
        {
            m_WaitForKeyFrame.store(true, std::memory_order_relaxed);
            return 0;
        }
        if (!EnsureSessionLocked(codec, frame.width, frame.height)) return 0;
        m_WaitForKeyFrame.store(false, std::memory_order_relaxed);

        // Annex-B -> AVCC (4-byte big-endian length before every NAL unit).
        const auto nals = SplitAnnexB(frame.payload.data(), frame.payload.size());
        if (nals.empty()) return 0;

        size_t total = 0;
        for (const auto& nal : nals) total += 4 + nal.size;
        std::vector<uint8_t> avcc(total);
        size_t offset = 0;
        for (const auto& nal : nals)
        {
            const uint32_t len = static_cast<uint32_t>(nal.size);
            avcc[offset + 0] = static_cast<uint8_t>((len >> 24) & 0xFF);
            avcc[offset + 1] = static_cast<uint8_t>((len >> 16) & 0xFF);
            avcc[offset + 2] = static_cast<uint8_t>((len >> 8) & 0xFF);
            avcc[offset + 3] = static_cast<uint8_t>(len & 0xFF);
            std::memcpy(avcc.data() + offset + 4, nal.data, nal.size);
            offset += 4 + nal.size;
        }

        CMBlockBufferRef block = nullptr;
        OSStatus st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, avcc.size(),
                                                         kCFAllocatorDefault, nullptr, 0, avcc.size(),
                                                         0, &block);
        if (st != noErr)
        {
            m_SurfaceStale.store(true, std::memory_order_release);
            return 0;
        }
        st = CMBlockBufferReplaceDataBytes(avcc.data(), block, 0, avcc.size());
        if (st != noErr)
        {
            CFRelease(block);
            m_SurfaceStale.store(true, std::memory_order_release);
            return 0;
        }

        const CMTime pts = CMTimeMake(static_cast<int64_t>(frame.captureTimeUs), 1000000);
        CMSampleTimingInfo timing{pts, pts, kCMTimeInvalid};
        CMSampleBufferRef sample = nullptr;
        st = CMSampleBufferCreateReady(kCFAllocatorDefault, block,
                                       static_cast<CMVideoFormatDescriptionRef>(m_Format),
                                       1, 1, &timing, 0, nullptr, &sample);
        CFRelease(block);
        if (st != noErr)
        {
            m_SurfaceStale.store(true, std::memory_order_release);
            return 0;
        }
        if (frame.isKeyFrame)
        {
            CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, true);
            if (attachments && CFArrayGetCount(attachments) > 0)
            {
                CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
                CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync, kCFBooleanFalse);
            }
        }

        uint64_t rendered = 0;
        std::pair<void*, uint64_t*> refcon{m_Target, &rendered};
        const uint64_t t0 = MobileTransport::NowMicros();
        VTDecodeFrameFlags flags = kVTDecodeFrame_1xRealTimePlayback;
        VTDecodeInfoFlags infoFlags = 0;
        st = VTDecompressionSessionDecodeFrame(static_cast<VTDecompressionSessionRef>(m_Session), sample, flags, &refcon, &infoFlags);
        CFRelease(sample);

        const uint64_t t1 = MobileTransport::NowMicros();
        outDecodeTimeUs = static_cast<uint32_t>(t1 > t0 ? (t1 - t0) : 0);
        if (st != noErr)
        {
            OSMIUM_LOGW("OsmiumVideoDec", "VT decode failed: %d (key=%d %ux%u)", static_cast<int>(st),
                        frame.isKeyFrame ? 1 : 0, frame.width, frame.height);
            m_WaitForKeyFrame.store(true, std::memory_order_relaxed);
            m_SurfaceStale.store(true, std::memory_order_release);
            DestroySessionLocked();
            return 0;
        }
        if (outRenderedCaptureUs && rendered > 0) *outRenderedCaptureUs = frame.captureTimeUs;
        m_RenderedFrames.fetch_add(static_cast<uint32_t>(rendered), std::memory_order_relaxed);
        return static_cast<uint32_t>(rendered);
    }

    uint32_t IOSVideoDecoder::DrainPendingOutput(uint32_t& outDecodeTimeUs, uint64_t* outRenderedCaptureUs)
    {
        outDecodeTimeUs = 0;
        if (outRenderedCaptureUs) *outRenderedCaptureUs = 0;
        return 0; // synchronous decode path: nothing is ever queued
    }

    void IOSVideoDecoder::RecoverCodec(bool /*hardRebuild*/)
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_WaitForKeyFrame.store(true, std::memory_order_relaxed);
        DestroySessionLocked();
        if (m_Format)
        {
            CFRelease(static_cast<CMVideoFormatDescriptionRef>(m_Format));
            m_Format = nullptr;
        }
    }
}
