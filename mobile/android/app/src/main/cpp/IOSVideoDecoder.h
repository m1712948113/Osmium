#pragma once

#include "VideoReassembler.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace osmium::mobile
{
    struct IOSVideoDiag
    {
        uint32_t decodeCalls = 0;
        uint32_t keyFrames = 0;
        uint32_t lastNalCount = 0;
        uint32_t lastParamSets = 0;
        uint32_t formatOk = 0;
        uint32_t sessionOk = 0;
        int32_t lastFormatStatus = 0;
        int32_t lastVtStatus = 0;
        int32_t wireFormat = 0; // 0=unknown 1=annexb 2=avcc
    };

    // iOS counterpart of AndroidVideoDecoder: decodes H.264/HEVC with
    // VideoToolbox and hands every decoded CVPixelBuffer to the render target
    // registered as the current "surface" (an OsmiumTexture owned by
    // OsmiumEnginePlugin.mm, sampled by Flutter through a FlutterTexture).
    class IOSVideoDecoder
    {
    public:
        IOSVideoDecoder() = default;
        ~IOSVideoDecoder();

        IOSVideoDecoder(const IOSVideoDecoder&) = delete;
        IOSVideoDecoder& operator=(const IOSVideoDecoder&) = delete;

        void SetSurface(void* renderTarget);
        void Release();

        uint32_t DecodeAndRender(const AssembledVideoFrame& frame, uint32_t& outDecodeTimeUs,
                                 bool hasBacklog = false, uint64_t* outRenderedCaptureUs = nullptr);

        uint32_t DrainPendingOutput(uint32_t& outDecodeTimeUs, uint64_t* outRenderedCaptureUs = nullptr);

        void RecoverCodec(bool hardRebuild);

        uint32_t GetWidth() const { return m_Width.load(std::memory_order_relaxed); }
        uint32_t GetHeight() const { return m_Height.load(std::memory_order_relaxed); }
        uint8_t GetCodecId() const { return m_CodecId.load(std::memory_order_relaxed); }
        bool IsWaitingForKeyFrame() const { return m_WaitForKeyFrame.load(std::memory_order_relaxed); }
        bool HasSurface() const { return m_HasSurface.load(std::memory_order_acquire); }
        bool HasInFlightFrames() const { return false; }
        bool ConsumeSurfaceStale() { return m_SurfaceStale.exchange(false, std::memory_order_acq_rel); }
        void ResyncAtNextKeyFrame() { m_WaitForKeyFrame.store(true, std::memory_order_relaxed); }

        IOSVideoDiag GetDiag() const;

    private:
        void DestroySessionLocked();
        void DestroyFormatLocked();
        bool EnsureFormatLocked(const AssembledVideoFrame& frame);
        bool EnsureSessionLocked(uint8_t codecId, uint16_t width, uint16_t height);

        std::mutex m_Mutex;
        void* m_Session = nullptr;
        void* m_Format = nullptr;
        void* m_Target = nullptr;

        // Description and session are tracked separately: a session rebuild must
        // never invalidate the format description it was created from.
        uint8_t m_FormatCodec = 0;
        uint32_t m_FormatWidth = 0;
        uint32_t m_FormatHeight = 0;
        uint8_t m_SessionCodec = 0;
        uint32_t m_SessionWidth = 0;
        uint32_t m_SessionHeight = 0;

        std::vector<std::vector<uint8_t>> m_CachedPs;
        uint8_t m_CachedPsCodec = 0;

        std::atomic<bool> m_WaitForKeyFrame{true};
        std::atomic<bool> m_HasSurface{false};
        std::atomic<bool> m_SurfaceStale{false};
        std::atomic<uint8_t> m_CodecId{0};
        std::atomic<uint32_t> m_Width{0};
        std::atomic<uint32_t> m_Height{0};
        std::atomic<uint32_t> m_RenderedFrames{0};

        std::atomic<int32_t> m_DiagDecodeCalls{0};
        std::atomic<int32_t> m_DiagKeyFrames{0};
        std::atomic<int32_t> m_DiagNals{0};
        std::atomic<int32_t> m_DiagPs{0};
        std::atomic<int32_t> m_DiagFormatOk{0};
        std::atomic<int32_t> m_DiagSessionOk{0};
        std::atomic<int32_t> m_DiagFormatStatus{0};
        std::atomic<int32_t> m_DiagVtStatus{0};
        std::atomic<int32_t> m_DiagWireFormat{0};
    };
}
