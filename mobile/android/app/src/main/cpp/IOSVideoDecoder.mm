#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>

#include "IOSVideoDecoder.h"
#include "MobilePlatform.h"
#include "MobileTransport.h"
#include "OsmiumFrameSink.h"

#include <atomic>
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

        // Accepts both wire formats: Annex-B (00 00 01 start codes) and AVCC
        // (4-byte big-endian length prefixes).
        bool ParseNals(const uint8_t* data, size_t size, std::vector<NalUnit>& out, bool& outAvcc)
        {
            out.clear();
            outAvcc = false;
            if (!data || size < 4) return false;

            const bool annexb =
                (size >= 3 && data[0] == 0 && data[1] == 0 && data[2] == 1) ||
                (size >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1);
            if (annexb)
            {
                size_t i = 0;
                size_t nalStart = SIZE_MAX;
                while (i + 2 < size)
                {
                    if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
                    {
                        if (nalStart != SIZE_MAX)
                        {
                            size_t end = (i > 0 && data[i - 1] == 0 && i - 1 > nalStart) ? i - 1 : i;
                            if (end > nalStart) out.push_back({data + nalStart, end - nalStart});
                        }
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
                return !out.empty();
            }

            size_t offset = 0;
            while (offset + 4 <= size)
            {
                const uint32_t len = (static_cast<uint32_t>(data[offset]) << 24) |
                                     (static_cast<uint32_t>(data[offset + 1]) << 16) |
                                     (static_cast<uint32_t>(data[offset + 2]) << 8) |
                                     static_cast<uint32_t>(data[offset + 3]);
                if (len == 0 || offset + 4u + len > size) { out.clear(); return false; }
                out.push_back({data + offset + 4, len});
                offset += 4 + len;
            }
            if (offset != size) { out.clear(); return false; }
            outAvcc = true;
            return !out.empty();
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
            auto* pair = static_cast<std::pair<void*, uint64_t*>*>(sourceFrameRefCon);
            if (!pair) return;
            if (pair->second) ++(*pair->second);
            id<OsmiumFrameSink> sink = (__bridge id<OsmiumFrameSink>)pair->first;
            if (sink && [sink respondsToSelector:@selector(pushPixelBuffer:captureTimeUs:)])
            {
                uint64_t captureUs = 0;
                if (presentationTimeStamp.timescale > 0 && presentationTimeStamp.value > 0)
                {
                    captureUs = static_cast<uint64_t>(
                        (static_cast<double>(presentationTimeStamp.value) * 1000000.0) /
                        static_cast<double>(presentationTimeStamp.timescale));
                }
                [sink pushPixelBuffer:imageBuffer captureTimeUs:captureUs];
            }
        }
    }

    IOSVideoDecoder::~IOSVideoDecoder()
    {
        Release();
    }

    IOSVideoDiag IOSVideoDecoder::GetDiag() const
    {
        IOSVideoDiag d;
        d.decodeCalls = static_cast<uint32_t>(m_DiagDecodeCalls.load(std::memory_order_relaxed));
        d.keyFrames = static_cast<uint32_t>(m_DiagKeyFrames.load(std::memory_order_relaxed));
        d.lastNalCount = static_cast<uint32_t>(m_DiagNals.load(std::memory_order_relaxed));
        d.lastParamSets = static_cast<uint32_t>(m_DiagPs.load(std::memory_order_relaxed));
        d.formatOk = static_cast<uint32_t>(m_DiagFormatOk.load(std::memory_order_relaxed));
        d.sessionOk = static_cast<uint32_t>(m_DiagSessionOk.load(std::memory_order_relaxed));
        d.lastFormatStatus = m_DiagFormatStatus.load(std::memory_order_relaxed);
        d.lastVtStatus = m_DiagVtStatus.load(std::memory_order_relaxed);
        d.wireFormat = m_DiagWireFormat.load(std::memory_order_relaxed);
        return d;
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
        DestroyFormatLocked();
        m_Target = nullptr;
        m_HasSurface.store(false, std::memory_order_release);
    }

    // NOTE: only the decompression session. The format description outlives a
    // session rebuild — destroying it here was the bug that made every
    // EnsureSessionLocked() bail out before VTDecompressionSessionCreate().
    void IOSVideoDecoder::DestroySessionLocked()
    {
        if (m_Session)
        {
            VTDecompressionSessionWaitForAsynchronousFrames(static_cast<VTDecompressionSessionRef>(m_Session));
            VTDecompressionSessionInvalidate(static_cast<VTDecompressionSessionRef>(m_Session));
            CFRelease(static_cast<VTDecompressionSessionRef>(m_Session));
            m_Session = nullptr;
        }
        m_SessionCodec = 0;
        m_SessionWidth = 0;
        m_SessionHeight = 0;
    }

    void IOSVideoDecoder::DestroyFormatLocked()
    {
        if (m_Format)
        {
            CFRelease(static_cast<CMVideoFormatDescriptionRef>(m_Format));
            m_Format = nullptr;
        }
        m_FormatCodec = 0;
        m_FormatWidth = 0;
        m_FormatHeight = 0;
    }

    bool IOSVideoDecoder::EnsureFormatLocked(const AssembledVideoFrame& frame)
    {
        std::vector<NalUnit> nals;
        bool avcc = false;
        if (!ParseNals(frame.payload.data(), frame.payload.size(), nals, avcc))
        {
            m_DiagWireFormat.store(0, std::memory_order_relaxed);
            m_DiagNals.store(0, std::memory_order_relaxed);
            return false;
        }
        m_DiagWireFormat.store(avcc ? 2 : 1, std::memory_order_relaxed);
        m_DiagNals.store(static_cast<int32_t>(nals.size()), std::memory_order_relaxed);

        uint8_t codec = frame.codecId;
        if (codec != kCodecH264 && codec != kCodecHEVC)
        {
            int h264Ps = 0, hevcPs = 0;
            for (const auto& n : nals)
            {
                const int t = H264NalType(n);
                if (t == 7 || t == 8) ++h264Ps;
                const int hv = HevcNalType(n);
                if (hv == 32 || hv == 33 || hv == 34) ++hevcPs;
            }
            codec = (hevcPs > h264Ps) ? kCodecHEVC : kCodecH264;
        }

        std::vector<std::vector<uint8_t>> ps;
        if (codec == kCodecHEVC)
        {
            for (int want : {32, 33, 34})
            {
                for (const auto& n : nals)
                {
                    if (HevcNalType(n) == want) { ps.emplace_back(n.data, n.data + n.size); break; }
                }
            }
        }
        else
        {
            for (int want : {7, 8})
            {
                for (const auto& n : nals)
                {
                    if (H264NalType(n) == want) { ps.emplace_back(n.data, n.data + n.size); break; }
                }
            }
        }
        m_DiagPs.store(static_cast<int32_t>(ps.size()), std::memory_order_relaxed);

        if (ps.size() < (codec == kCodecHEVC ? 3u : 2u))
        {
            if (m_CachedPsCodec == codec && !m_CachedPs.empty()) ps = m_CachedPs;
            else return false;
        }
        else
        {
            m_CachedPs = ps;
            m_CachedPsCodec = codec;
        }

        // Reuse an existing description when nothing changed.
        if (m_Format && m_FormatCodec == codec && m_FormatWidth == frame.width && m_FormatHeight == frame.height)
        {
            return true;
        }

        std::vector<const uint8_t*> ptrs;
        std::vector<size_t> sizes;
        for (const auto& p : ps) { ptrs.push_back(p.data()); sizes.push_back(p.size()); }

        CMFormatDescriptionRef desc = nullptr;
        OSStatus st = noErr;
        if (codec == kCodecHEVC)
        {
            st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                kCFAllocatorDefault, ptrs.size(), ptrs.data(), sizes.data(), 4, nullptr, &desc);
        }
        else
        {
            st = CMVideoFormatDescriptionCreateFromH264ParameterSets(
                kCFAllocatorDefault, ptrs.size(), ptrs.data(), sizes.data(), 4, &desc);
        }
        m_DiagFormatStatus.store(static_cast<int32_t>(st), std::memory_order_relaxed);
        if (st != noErr || !desc)
        {
            OSMIUM_LOGW("OsmiumVideoDec", "format build failed: codec=%u ps=%u nals=%u st=%d",
                        static_cast<unsigned>(codec), static_cast<unsigned>(ps.size()),
                        static_cast<unsigned>(nals.size()), static_cast<int>(st));
            return false;
        }

        DestroySessionLocked();   // new description invalidates the old session
        DestroyFormatLocked();
        m_Format = (void*)desc;
        m_FormatCodec = codec;
        m_FormatWidth = frame.width;
        m_FormatHeight = frame.height;
        m_DiagFormatOk.fetch_add(1, std::memory_order_relaxed);
        OSMIUM_LOGI("OsmiumVideoDec", "format ready: codec=%u %ux%u ps=%u wire=%d",
                    static_cast<unsigned>(codec), static_cast<unsigned>(frame.width),
                    static_cast<unsigned>(frame.height), static_cast<unsigned>(ps.size()), avcc ? 2 : 1);
        return true;
    }

    bool IOSVideoDecoder::EnsureSessionLocked(uint8_t codecId, uint16_t width, uint16_t height)
    {
        if (m_Session && m_SessionCodec == codecId && m_SessionWidth == width && m_SessionHeight == height)
        {
            return true;
        }
        if (!m_Format) return false;
        DestroySessionLocked();
        if (!m_Format) return false;

        const int32_t pixelFormat = kCVPixelFormatType_32BGRA;
        VTDecompressionOutputCallbackRecord cb{};
        cb.decompressionOutputCallback = OutputCallback;
        cb.decompressionOutputRefCon = nullptr;

        OSStatus st = noErr;
        VTDecompressionSessionRef session = nullptr;

        for (int attempt = 0; attempt < 2 && session == nullptr; ++attempt)
        {
            CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                                                     &kCFTypeDictionaryKeyCallBacks,
                                                                     &kCFTypeDictionaryValueCallBacks);
            CFNumberRef formatNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pixelFormat);
            CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, formatNum);
            CFRelease(formatNum);
            if (attempt == 0)
            {
                CFMutableDictionaryRef ioSurface = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                                                             &kCFTypeDictionaryKeyCallBacks,
                                                                             &kCFTypeDictionaryValueCallBacks);
                CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, ioSurface);
                CFRelease(ioSurface);
            }

            st = VTDecompressionSessionCreate(kCFAllocatorDefault,
                                              static_cast<CMVideoFormatDescriptionRef>(m_Format),
                                              nullptr, attrs, &cb, &session);
            CFRelease(attrs);
            if (st != noErr || !session)
            {
                OSMIUM_LOGW("OsmiumVideoDec", "VTDecompressionSessionCreate attempt %d failed: %d",
                            attempt, static_cast<int>(st));
                session = nullptr;
            }
        }

        m_DiagVtStatus.store(static_cast<int32_t>(st), std::memory_order_relaxed);
        if (st != noErr || !session)
        {
            m_SurfaceStale.store(true, std::memory_order_release);
            return false;
        }
        VTSessionSetProperty(session, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
        m_Session = session;
        m_SessionCodec = codecId;
        m_SessionWidth = width;
        m_SessionHeight = height;
        m_DiagSessionOk.fetch_add(1, std::memory_order_relaxed);
        OSMIUM_LOGI("OsmiumVideoDec", "VT session ready: codec=%u %ux%u",
                    static_cast<unsigned>(codecId), static_cast<unsigned>(width), static_cast<unsigned>(height));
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
            m_HasSurface.store(false, std::memory_order_release);
            return 0;
        }

        if (frame.width) m_Width.store(frame.width, std::memory_order_relaxed);
        if (frame.height) m_Height.store(frame.height, std::memory_order_relaxed);
        if (frame.codecId) m_CodecId.store(frame.codecId, std::memory_order_relaxed);
        m_DiagDecodeCalls.fetch_add(1, std::memory_order_relaxed);
        if (frame.isKeyFrame) m_DiagKeyFrames.fetch_add(1, std::memory_order_relaxed);

        const bool needFormat = frame.isKeyFrame &&
            (m_Format == nullptr || m_FormatWidth != frame.width || m_FormatHeight != frame.height ||
             (frame.codecId && m_FormatCodec != frame.codecId));
        if (needFormat && !EnsureFormatLocked(frame))
        {
            m_WaitForKeyFrame.store(true, std::memory_order_relaxed);
            return 0;
        }
        if (!m_Format)
        {
            m_WaitForKeyFrame.store(true, std::memory_order_relaxed);
            return 0;
        }

        const uint8_t codec = frame.codecId == kCodecHEVC ? kCodecHEVC
                            : frame.codecId == kCodecH264 ? kCodecH264
                            : m_FormatCodec;
        if (!EnsureSessionLocked(codec, frame.width, frame.height)) return 0;
        m_WaitForKeyFrame.store(false, std::memory_order_relaxed);

        std::vector<NalUnit> nals;
        bool avcc = false;
        if (!ParseNals(frame.payload.data(), frame.payload.size(), nals, avcc) || nals.empty()) return 0;

        size_t total = 0;
        for (const auto& nal : nals) total += 4 + nal.size;
        std::vector<uint8_t> avccBuf(total);
        size_t offset = 0;
        for (const auto& nal : nals)
        {
            const uint32_t len = static_cast<uint32_t>(nal.size);
            avccBuf[offset + 0] = static_cast<uint8_t>((len >> 24) & 0xFF);
            avccBuf[offset + 1] = static_cast<uint8_t>((len >> 16) & 0xFF);
            avccBuf[offset + 2] = static_cast<uint8_t>((len >> 8) & 0xFF);
            avccBuf[offset + 3] = static_cast<uint8_t>(len & 0xFF);
            std::memcpy(avccBuf.data() + offset + 4, nal.data, nal.size);
            offset += 4 + nal.size;
        }

        CMBlockBufferRef block = nullptr;
        OSStatus st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, avccBuf.size(),
                                                         kCFAllocatorDefault, nullptr, 0, avccBuf.size(), 0, &block);
        if (st != noErr) { m_SurfaceStale.store(true, std::memory_order_release); return 0; }
        st = CMBlockBufferReplaceDataBytes(avccBuf.data(), block, 0, avccBuf.size());
        if (st != noErr) { CFRelease(block); m_SurfaceStale.store(true, std::memory_order_release); return 0; }

        const CMTime pts = CMTimeMake(static_cast<int64_t>(frame.captureTimeUs), 1000000);
        CMSampleTimingInfo timing{pts, pts, kCMTimeInvalid};
        CMSampleBufferRef sample = nullptr;
        st = CMSampleBufferCreateReady(kCFAllocatorDefault, block,
                                       static_cast<CMVideoFormatDescriptionRef>(m_Format),
                                       1, 1, &timing, 0, nullptr, &sample);
        CFRelease(block);
        if (st != noErr) { m_SurfaceStale.store(true, std::memory_order_release); return 0; }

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
        VTDecodeInfoFlags infoFlags = 0;
        st = VTDecompressionSessionDecodeFrame(static_cast<VTDecompressionSessionRef>(m_Session), sample,
                                               kVTDecodeFrame_1xRealTimePlayback, &refcon, &infoFlags);
        CFRelease(sample);
        m_DiagVtStatus.store(static_cast<int32_t>(st), std::memory_order_relaxed);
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
        return 0;
    }

    void IOSVideoDecoder::RecoverCodec(bool /*hardRebuild*/)
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_WaitForKeyFrame.store(true, std::memory_order_relaxed);
        DestroySessionLocked();
        DestroyFormatLocked();
    }
}
